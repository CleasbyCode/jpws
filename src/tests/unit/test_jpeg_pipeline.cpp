// Compile this translation unit instead of a separate jpeg_process.cpp in the
// unit test binary so internal image transforms can be checked without exposing
// test-only production APIs or compiling the STB implementation twice.
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
// GCC treats this .cpp inclusion as a header and warns about the private pimpl's
// local types. The implementation is still defined in exactly one translation unit.
#pragma GCC diagnostic ignored "-Wsubobject-linkage"
#endif
#include "../../jpeg_process.cpp"
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

#include <cstdlib>

int runTailSafetyTests(const vBytes& flat_cover);

namespace {
    int pipeline_failures = 0;

    void checkPipeline(bool condition, const char* expression, int line) {
        if (!condition) {
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, line, expression);
            ++pipeline_failures;
        }
    }

#define PIPELINE_EXPECT(condition) checkPipeline(static_cast<bool>(condition), #condition, __LINE__)

    [[nodiscard]] DecodedImage decodeJpegAuto(std::span<const Byte> jpg, JpegEncoder& encoder) {
        const ImageSize size = readJpegSize(encoder.decompressorHandle(), jpg, "tjDecompressHeader3");
        return decodeJpeg(jpg, encoder, size);
    }

    [[nodiscard]] std::optional<DecodedImage> optimizeImageAuto(vBytes& jpg, JpegEncoder& encoder) {
        JpegHeaderInfo header{};
        header.size = readJpegSize(encoder.decompressorHandle(), jpg, "Image Error", &header.subsamp);
        const int xop = getTransformOp(exifOrientation(jpg).value_or(1));
        return optimizeImage(jpg, encoder, header, xop);
    }

    void resizeImage(
        vBytes& image_file_vec,
        const DecodedImage& source,
        vBytes& resize_scratch,
        JpegEncoder& encoder,
        int quality_val,
        int decrease_dims_val,
        const EncodeCandidate& candidate) {
        const auto target_size = resizedImageSize(source.size, decrease_dims_val);
        if (!target_size) {
            throw std::runtime_error("Image Compatibility Error: invalid resize dimensions.");
        }
        const auto encoded = resizeImageToEncoderBuffer(
            source, *target_size, resize_scratch, encoder, quality_val, candidate);
        image_file_vec.assign(encoded.begin(), encoded.end());
    }

    [[nodiscard]] CandidateStatus evaluateCandidate(
        vBytes& candidate_jpg,
        JpegEncoder& encoder,
        CandidateSearchState& state,
        ImageSize size = {400, 400}) {
        return evaluateCandidateSpan(candidate_jpg, size, candidate_jpg, encoder, state);
    }

    DecodedImage gradientImage(ImageSize size) {
        DecodedImage result{size, vBytes(checkedPixelBufferSize(size.width, size.height, 3))};
        for (int y = 0; y < size.height; ++y) {
            for (int x = 0; x < size.width; ++x) {
                const Byte value = static_cast<Byte>(20 + x * 100 / size.width + y * 80 / size.height);
                const auto offset = (static_cast<std::size_t>(y) * static_cast<std::size_t>(size.width) +
                                     static_cast<std::size_t>(x)) * 3;
                std::fill_n(result.pixels.data() + offset, 3, value);
            }
        }
        return result;
    }

    void testAllOrientationMappings() {
        PIPELINE_EXPECT(transformIsPerfect(TJXOP_NONE, {400, 410}, -1));
        PIPELINE_EXPECT(transformIsPerfect(TJXOP_TRANSPOSE, {400, 410}, -1));
        PIPELINE_EXPECT(!transformIsPerfect(TJXOP_HFLIP, {400, 410}, -1));
        const std::array<std::array<Byte, 6>, 8> expected{{
            {{1, 2, 3, 4, 5, 6}}, {{3, 2, 1, 6, 5, 4}},
            {{6, 5, 4, 3, 2, 1}}, {{4, 5, 6, 1, 2, 3}},
            {{1, 4, 2, 5, 3, 6}}, {{4, 1, 5, 2, 6, 3}},
            {{6, 3, 5, 2, 4, 1}}, {{3, 6, 2, 5, 1, 4}}
        }};
        DecodedImage source{{3, 2}, {}};
        for (Byte pixel = 1; pixel <= 6; ++pixel) {
            source.pixels.insert(source.pixels.end(), 3, pixel);
        }
        for (uint16_t orientation = 1; orientation <= 8; ++orientation) {
            const DecodedImage oriented = orientPixels(source, getTransformOp(orientation));
            PIPELINE_EXPECT(oriented.size.width == (orientation >= 5 ? 2 : 3));
            PIPELINE_EXPECT(oriented.size.height == (orientation >= 5 ? 3 : 2));
            for (std::size_t pixel = 0; pixel < 6; ++pixel) {
                for (std::size_t channel = 0; channel < 3; ++channel) {
                    PIPELINE_EXPECT(oriented.pixels[pixel * 3 + channel] == expected[orientation - 1][pixel]);
                }
            }
        }
    }

    void testExifFallbackPreservesMinimumAndEdgePixels() {
        const DecodedImage source = gradientImage({400, 410});
        JpegEncoder encoder;
        vBytes jpg;
        const EncodeCandidate subsampled{TJSAMP_411, PROGRESSIVE_JPEG_FLAGS, "4:1:1", "Default"};
        compressPixelsToJpeg(jpg, source.pixels, source.size, encoder, 97, subsampled);
        // Little-endian EXIF Orientation=2 (horizontal reflection). A lossless
        // 4:1:1 transform previously trimmed width 400 down to 384.
        const vBytes exif{
            0xFF, 0xE1, 0x00, 0x22, 'E', 'x', 'i', 'f', 0, 0,
            'I', 'I', 0x2A, 0, 8, 0, 0, 0, 1, 0,
            0x12, 1, 3, 0, 1, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0
        };
        jpg.insert(jpg.begin() + 2, exif.begin(), exif.end());
        const auto expected_pixels = orientPixels(decodeJpegAuto(jpg, encoder), TJXOP_HFLIP);
        vBytes optimized = jpg;
        const auto retained = optimizeImageAuto(optimized, encoder);
        PIPELINE_EXPECT(retained.has_value());
        PIPELINE_EXPECT(retained && retained->pixels == expected_pixels.pixels);
        ensureImageCompatible(jpg);  // void: returns on success, throws on failure
        PIPELINE_EXPECT(!exifOrientation(jpg));
        const DecodedImage transformed = decodeJpegAuto(jpg, encoder);
        PIPELINE_EXPECT(transformed.size.width == 400);
        PIPELINE_EXPECT(transformed.size.height == 410);
        for (const int y : {0, 100, 409}) {
            for (const int x : {0, 50, 399}) {
                const auto actual = static_cast<std::size_t>((y * 400 + x) * 3);
                const auto original = static_cast<std::size_t>((y * 400 + 399 - x) * 3);
                PIPELINE_EXPECT(std::abs(static_cast<int>(transformed.pixels[actual]) -
                                         static_cast<int>(source.pixels[original])) <= 4);
            }
        }
    }

    void testAspectRatioAndMinimum() {
        JpegEncoder encoder;
        vBytes scratch;
        vBytes jpg;
        auto decompressor = makeHandle(tjInitDecompress(), "tjInitDecompress()");
        for (const ImageSize original : {ImageSize{1200, 700}, ImageSize{700, 1200}}) {
            for (const int decrease : {1, 222, 300}) {
                const auto resized = resizedImageSize(original, decrease);
                PIPELINE_EXPECT(resized.has_value());
                if (!resized) {
                    continue;
                }
                PIPELINE_EXPECT(std::min(resized->width, resized->height) == 700 - decrease);
                PIPELINE_EXPECT(std::abs(resized->width * original.height - resized->height * original.width) <= 350);
            }
            PIPELINE_EXPECT(!resizedImageSize(original, 301));
            const DecodedImage source = gradientImage(original);
            resizeImage(jpg, source, scratch, encoder, 90, 300, encodeCandidates(90).front());
            const ImageSize actual = readJpegSize(decompressor.get(), jpg, "test resized header");
            PIPELINE_EXPECT(actual.width == (original.width > original.height ? 686 : 400));
            PIPELINE_EXPECT(actual.height == (original.width > original.height ? 400 : 686));
        }
        PIPELINE_EXPECT(!resizedImageSize({400, 410}, 1));
    }

    void testDistinctModesRetainAllPreviousCandidates() {
        // A small textured fixture makes DCT differences visible while keeping
        // all-quality coverage inexpensive. Compare against the old three-mode
        // search so dropping duplicate settings cannot lose an effective mode.
        DecodedImage source{{32, 24}, vBytes(32 * 24 * 3)};
        uint32_t state = 7;
        for (Byte& value : source.pixels) {
            state = state * 1664525U + 1013904223U;
            value = static_cast<Byte>(state >> 24);
        }
        JpegEncoder encoder;
        int count = 0;
        for (int quality = 97; quality >= 75; --quality) {
            std::vector<vBytes> retained;
            for (const EncodeCandidate& candidate : encodeCandidates(quality)) {
                vBytes jpg;
                compressPixelsToJpeg(jpg, source.pixels, source.size, encoder, quality, candidate);
                PIPELINE_EXPECT(std::ranges::find(retained, jpg) == retained.end());
                retained.push_back(std::move(jpg));
                ++count;
            }
            for (const int flag : {0, TJFLAG_ACCURATEDCT, TJFLAG_FASTDCT}) {
                vBytes old_candidate;
                const EncodeCandidate candidate{TJSAMP_444, PROGRESSIVE_JPEG_FLAGS | flag, "4:4:4", "Previous"};
                compressPixelsToJpeg(old_candidate, source.pixels, source.size, encoder, quality, candidate);
                PIPELINE_EXPECT(std::ranges::find(retained, old_candidate) != retained.end());
            }
        }
        PIPELINE_EXPECT(count == 44);
    }


    void testWorkBudgetAndOutputSize() {
        PIPELINE_EXPECT(pixelWorkLimit(nullptr) == DEFAULT_MAX_PIXEL_WORK);
        PIPELINE_EXPECT(!pixelWorkLimit("0"));
        PIPELINE_EXPECT(pixelWorkLimit("250000000") == 250'000'000);
        for (const auto setting : {"", "-1", "1x", " 1", "184467440737095516160"}) {
            bool rejected = false;
            try { (void)pixelWorkLimit(setting); }
            catch (const std::runtime_error&) { rejected = true; }
            PIPELINE_EXPECT(rejected);
        }
        JpegEncoder unrestricted;
        unrestricted.charge(std::numeric_limits<std::size_t>::max());
        unrestricted.charge(1);
        PIPELINE_EXPECT(!unrestricted.remaining_pixel_work);
        const auto source = gradientImage({400, 400});
        JpegEncoder encoder;
        vBytes out{1, 2, 3};
        const vBytes before = out;
        encoder.remaining_pixel_work = 159999;
        bool rejected = false;
        try { compressPixelsToJpeg(out, source.pixels, source.size, encoder, 90, encodeCandidates(90).front()); }
        catch (const std::runtime_error& e) {
            rejected = std::string_view(e.what()).find("budget exhausted") != std::string_view::npos;
        }
        PIPELINE_EXPECT(rejected && out == before);
        encoder.remaining_pixel_work = 160000;
        compressPixelsToJpeg(out, source.pixels, source.size, encoder, 90, encodeCandidates(90).front());
        PIPELINE_EXPECT(encoder.remaining_pixel_work == 0);
        const auto encoded = out;
        rejected = false;
        try { compressPixelsToJpeg(out, source.pixels, source.size, encoder, 90, encodeCandidates(90).front()); }
        catch (const std::runtime_error&) { rejected = true; }
        PIPELINE_EXPECT(rejected && out == encoded);
        out = before;
        // Resizing must charge its source and destination before allocating.
        encoder.remaining_pixel_work = 160000;
        vBytes scratch;
        rejected = false;
        try { resizeImage(out, source, scratch, encoder, 90, 0, encodeCandidates(90).front()); }
        catch (const std::runtime_error&) { rejected = true; }
        PIPELINE_EXPECT(rejected && scratch.empty() && out == before);

        // A comment-free candidate must still be rejected when over the limit.
        encoder.remaining_pixel_work = 250'000'000;
        encoder.max_encoded_size = 1;
        CandidateSearchState size_state{};
        PIPELINE_EXPECT(!recompressSameDimensionsUntilCommentBlockFree(out, source, encoder, size_state));
    }

    void testFindHeaderSegmentStopsOnEoiAndStraySoi() {
        const vBytes early_eoi{0xFF, 0xD8, 0xFF, 0xD9, 0xFF, 0xDB, 0x00, 0x04, 0x00, 0x00};
        PIPELINE_EXPECT(!findJpegHeaderSegment(early_eoi, [](const JpegSegment& s) static {
            return s.marker == JPEG_MARKER_DQT;
        }));

        const vBytes stray_soi{0xFF, 0xD8, 0xFF, 0xD8, 0xFF, 0xDB, 0x00, 0x04, 0x00, 0x00};
        PIPELINE_EXPECT(!findJpegHeaderSegment(stray_soi, [](const JpegSegment& s) static {
            return s.marker == JPEG_MARKER_DQT;
        }));
    }

    void testHighResResizeStepping() {
        PIPELINE_EXPECT(maxResizeAttemptsForSource({400, 410}) == 0);
        PIPELINE_EXPECT(maxResizeAttemptsForSource({512, 512}) == 112);
        PIPELINE_EXPECT(decreaseDimsForResizeAttempt({512, 512}, 1) == 1);
        PIPELINE_EXPECT(decreaseDimsForResizeAttempt({512, 512}, 112) == 112);

        const ImageSize high_res{4000, 3000};
        PIPELINE_EXPECT(maxResizeAttemptsForSource(high_res) == MAX_RESIZE_ATTEMPTS);
        PIPELINE_EXPECT(decreaseDimsForResizeAttempt(high_res, 1) == 1);
        PIPELINE_EXPECT(decreaseDimsForResizeAttempt(high_res, MAX_RESIZE_ATTEMPTS) == 2600);
        int prev = 0;
        for (int attempt = 1; attempt <= MAX_RESIZE_ATTEMPTS; ++attempt) {
            const int cur = decreaseDimsForResizeAttempt(high_res, attempt);
            PIPELINE_EXPECT(cur > prev);
            prev = cur;
        }
        const auto floor_size = resizedImageSize(high_res, decreaseDimsForResizeAttempt(high_res, MAX_RESIZE_ATTEMPTS));
        PIPELINE_EXPECT(floor_size && floor_size->height == MIN_COVER_IMAGE_DIMENSION);
    }

    void testPixelWorkChargesOptimizeAndDecode() {
        const DecodedImage source = gradientImage({400, 410});
        JpegEncoder seed_encoder;
        vBytes jpg;
        compressPixelsToJpeg(jpg, source.pixels, source.size, seed_encoder, 90, encodeCandidates(90).front());

        // Lossless optimizeImage charges W*H before tjTransform.
        {
            JpegEncoder limited;
            limited.remaining_pixel_work = 400 * 410 - 1;
            vBytes copy = jpg;
            bool rejected = false;
            try { (void)optimizeImageAuto(copy, limited); }
            catch (const std::runtime_error& e) {
                rejected = std::string_view(e.what()).find("budget exhausted") != std::string_view::npos;
            }
            PIPELINE_EXPECT(rejected);
        }

        // decodeJpeg charges W*H before allocating decoded buffer.
        {
            JpegEncoder limited;
            limited.remaining_pixel_work = 400 * 410 - 1;
            bool rejected = false;
            try { (void)decodeJpegAuto(jpg, limited); }
            catch (const std::runtime_error& e) {
                rejected = std::string_view(e.what()).find("budget exhausted") != std::string_view::npos;
            }
            PIPELINE_EXPECT(rejected);
        }

        // Imperfect-MCU EXIF transform charges decode + orient + compress (3 * W * H).
        {
            vBytes sub_jpg;
            const EncodeCandidate subsampled{TJSAMP_411, PROGRESSIVE_JPEG_FLAGS, "4:1:1", "Default"};
            compressPixelsToJpeg(sub_jpg, source.pixels, source.size, seed_encoder, 97, subsampled);
            const vBytes exif{
                0xFF, 0xE1, 0x00, 0x22, 'E', 'x', 'i', 'f', 0, 0,
                'I', 'I', 0x2A, 0, 8, 0, 0, 0, 1, 0,
                0x12, 1, 3, 0, 1, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0
            };
            sub_jpg.insert(sub_jpg.begin() + 2, exif.begin(), exif.end());

            JpegEncoder limited;
            limited.remaining_pixel_work = 2 * 400 * 410; // enough for decode + orient, not compress
            bool rejected = false;
            try { (void)optimizeImageAuto(sub_jpg, limited); }
            catch (const std::runtime_error& e) {
                rejected = std::string_view(e.what()).find("budget exhausted") != std::string_view::npos;
            }
            PIPELINE_EXPECT(rejected);
        }
    }

    void testCandidateScreeningPrefersCleanAndSkipsBadTail() {
        // Synthetic candidate ending with 0xFF at size - 13 must be rejected when tail_option is set.
        vBytes stuffed_tail{0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 'J', 'F', 'I', 'F',
                            0x00, 0x01, 0x01, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00,
                            0xFF, 0xDA, 0x00, 0x02};
        stuffed_tail.insert(stuffed_tail.end(), {0xFF, 0x00});
        stuffed_tail.insert(stuffed_tail.end(), 9, 0x11);
        stuffed_tail.insert(stuffed_tail.end(), {0xFF, 0xD9});
        JpegEncoder enc;
        CandidateSearchState search_state{ .tail_option = Option::None, .fallback = std::nullopt, .rejections = {} };
        PIPELINE_EXPECT(evaluateCandidate(stuffed_tail, enc, search_state) == CandidateStatus::Reject);
        PIPELINE_EXPECT(!search_state.fallback.has_value());

        // Real cover with tail_option succeeds and produces a tail-patchable, non-fatal output.
        DecodedImage textured{{408, 408}, vBytes(408 * 408 * 3)};
        uint32_t state = 99;
        for (Byte& b : textured.pixels) {
            state = state * 1664525U + 1013904223U;
            b = static_cast<Byte>(state >> 24);
        }
        vBytes cover;
        compressPixelsToJpeg(cover, textured.pixels, textured.size, enc, 90, encodeCandidates(90).front());
        ensureImageCompatible(cover, MAX_IMAGE_FILE_SIZE, Option::None);
        PIPELINE_EXPECT(tailPatchFits(cover, TAIL_PATCH_BYTE_COUNT));
        const auto tail = tailBytesForOption(Option::None);
        vBytes patched = cover;
        std::ranges::copy(tail, patched.end() - static_cast<std::ptrdiff_t>(2 + tail.size()));
        PIPELINE_EXPECT(!inspectJpegWarnings(patched).fatal_error);
    }

    void testFlatTailRejection() {
        for (const int side : {400, 408, 512, 1024}) {
            DecodedImage flat{{side, side}, vBytes(static_cast<std::size_t>(side * side * 3), 128)};
            JpegEncoder encoder;
            vBytes jpg;
            compressPixelsToJpeg(jpg, flat.pixels, flat.size, encoder, 90, encodeCandidates(90).front());
            ensureImageCompatible(jpg);
            pipeline_failures += runTailSafetyTests(jpg);
        }
    }

    void testOrientPixelsNonTileAligned() {
        constexpr int W = 73;
        constexpr int H = 47;
        DecodedImage source{{W, H}, vBytes(static_cast<std::size_t>(W * H * 3))};
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                const auto off = static_cast<std::size_t>((y * W + x) * 3);
                source.pixels[off]     = static_cast<Byte>((x * 3 + y) % 251);
                source.pixels[off + 1] = static_cast<Byte>((y * 5 + x) % 241);
                source.pixels[off + 2] = static_cast<Byte>((x * 7 + y * 11) % 239);
            }
        }

        for (uint16_t orientation = 1; orientation <= 8; ++orientation) {
            const int op = getTransformOp(orientation);
            const bool swap_axes = orientation >= 5;
            const int dst_w = swap_axes ? H : W;
            const int dst_h = swap_axes ? W : H;
            const DecodedImage actual = orientPixels(source, op);
            PIPELINE_EXPECT(actual.size.width == dst_w);
            PIPELINE_EXPECT(actual.size.height == dst_h);

            bool all_match = true;
            for (int y = 0; y < H && all_match; ++y) {
                for (int x = 0; x < W; ++x) {
                    int tx = x;
                    int ty = y;
                    switch (op) {
                        case TJXOP_NONE:       tx = x;         ty = y;         break;
                        case TJXOP_HFLIP:      tx = W - 1 - x; ty = y;         break;
                        case TJXOP_ROT180:     tx = W - 1 - x; ty = H - 1 - y; break;
                        case TJXOP_VFLIP:      tx = x;         ty = H - 1 - y; break;
                        case TJXOP_TRANSPOSE:  tx = y;         ty = x;         break;
                        case TJXOP_ROT90:      tx = H - 1 - y; ty = x;         break;
                        case TJXOP_TRANSVERSE: tx = H - 1 - y; ty = W - 1 - x; break;
                        case TJXOP_ROT270:     tx = y;         ty = W - 1 - x; break;
                        default: all_match = false; break;
                    }
                    const auto src_off = static_cast<std::size_t>((y * W + x) * 3);
                    const auto dst_off = static_cast<std::size_t>((ty * dst_w + tx) * 3);
                    if (actual.pixels[dst_off] != source.pixels[src_off] ||
                        actual.pixels[dst_off + 1] != source.pixels[src_off + 1] ||
                        actual.pixels[dst_off + 2] != source.pixels[src_off + 2]) {
                        all_match = false;
                        break;
                    }
                }
            }
            PIPELINE_EXPECT(all_match);
        }
    }

    void testInPlaceCleanJfifAllRegimes() {
        const DecodedImage source = gradientImage({400, 400});
        JpegEncoder encoder;
        vBytes base;
        compressPixelsToJpeg(base, source.pixels, source.size, encoder, 90, encodeCandidates(90).front());

        // Establish canonical clean output.
        replaceLeadingMetadataWithCleanJfif(base, encoder.decompressorHandle());
        PIPELINE_EXPECT(findRequiredDqtOffset(base) == CLEAN_JFIF_SIG.size());
        PIPELINE_EXPECT(std::ranges::equal(std::span<const Byte>(base).first(CLEAN_JFIF_SIG.size()), CLEAN_JFIF_SIG));

        // Regime 1: dqt_pos == 20 and already matching CLEAN_JFIF_SIG (no-op fast path).
        vBytes exact = base;
        replaceLeadingMetadataWithCleanJfif(exact, encoder.decompressorHandle());
        PIPELINE_EXPECT(exact == base);

        // Regime 2: dqt_pos > 20 (extra APP1 metadata shrunk in-place).
        vBytes shrunk = base;
        const vBytes extra_app1{0xFF, 0xE1, 0x00, 0x0A, 'T', 'E', 'S', 'T', 0x01, 0x02, 0x03, 0x04};
        shrunk.insert(shrunk.begin() + 2, extra_app1.begin(), extra_app1.end());
        PIPELINE_EXPECT(findRequiredDqtOffset(shrunk) == CLEAN_JFIF_SIG.size() + extra_app1.size());
        replaceLeadingMetadataWithCleanJfif(shrunk, encoder.decompressorHandle());
        PIPELINE_EXPECT(shrunk == base);

        // Regime 3: dqt_pos < 20 (raw SOI + DQT expanded in-place).
        vBytes grown;
        grown.push_back(0xFF);
        grown.push_back(0xD8);
        grown.insert(grown.end(), base.begin() + static_cast<std::ptrdiff_t>(CLEAN_JFIF_SIG.size()), base.end());
        PIPELINE_EXPECT(findRequiredDqtOffset(grown) == 2);
        replaceLeadingMetadataWithCleanJfif(grown, encoder.decompressorHandle());
        PIPELINE_EXPECT(grown == base);
    }

    void testAdaptiveSteppingAndHighResCover() {
        // Alternate-DCT skipping checks.
        PIPELINE_EXPECT(!shouldSkipAlternateDct(400'000, MAX_IMAGE_FILE_SIZE));
        PIPELINE_EXPECT(shouldSkipAlternateDct(COARSE_STEP_BYTES_MEDIUM + 1, MAX_IMAGE_FILE_SIZE));
        PIPELINE_EXPECT(shouldSkipAlternateDct(220'000, 200'000));
        PIPELINE_EXPECT(!shouldSkipAlternateDct(205'000, 200'000));

        // Quality stepping and clamp to MIN_SAME_DIMENSION_QUALITY (75).
        PIPELINE_EXPECT(qualityStepForEncodedSize(COARSE_STEP_BYTES_LARGE + 1, MAX_IMAGE_FILE_SIZE, 97) == 6);
        PIPELINE_EXPECT(qualityStepForEncodedSize(COARSE_STEP_BYTES_LARGE + 1, MAX_IMAGE_FILE_SIZE, 78) == 3);
        PIPELINE_EXPECT(qualityStepForEncodedSize(COARSE_STEP_BYTES_MEDIUM + 1, MAX_IMAGE_FILE_SIZE, 90) == 3);
        PIPELINE_EXPECT(qualityStepForEncodedSize(COARSE_STEP_BYTES_MEDIUM + 1, MAX_IMAGE_FILE_SIZE, 77) == 2);
        PIPELINE_EXPECT(qualityStepForEncodedSize(300'000, MAX_IMAGE_FILE_SIZE, 90) == 1);
        PIPELINE_EXPECT(qualityStepForEncodedSize(300'000, 100'000, 90) == 6);

        // Resize attempt stepping, fallback override, and clamp to max_attempts.
        PIPELINE_EXPECT(resizeAttemptStepForEncodedSize(COARSE_STEP_BYTES_LARGE + 1, MAX_IMAGE_FILE_SIZE, 1, 300, true) == 1);
        PIPELINE_EXPECT(resizeAttemptStepForEncodedSize(COARSE_STEP_BYTES_LARGE + 1, MAX_IMAGE_FILE_SIZE, 1, 300, false) == 24);
        PIPELINE_EXPECT(resizeAttemptStepForEncodedSize(COARSE_STEP_BYTES_LARGE + 1, MAX_IMAGE_FILE_SIZE, 290, 300, false) == 10);
        PIPELINE_EXPECT(resizeAttemptStepForEncodedSize(COARSE_STEP_BYTES_MEDIUM + 1, MAX_IMAGE_FILE_SIZE, 1, 300, false) == 10);
        PIPELINE_EXPECT(resizeAttemptStepForEncodedSize(COARSE_STEP_BYTES_SMALL + 1, MAX_IMAGE_FILE_SIZE, 1, 300, false) == 4);
        PIPELINE_EXPECT(resizeAttemptStepForEncodedSize(COARSE_STEP_BYTES_SMALL, MAX_IMAGE_FILE_SIZE, 1, 300, false) == 1);

        // DefaultInitAllocator preserves explicit fill-init semantics.
        const vBytes filled(16, 0x5A);
        PIPELINE_EXPECT(filled.size() == 16 && std::ranges::all_of(filled, [](Byte b) static { return b == 0x5A; }));
        vBytes resized;
        resized.resize(16, 0xA5);
        PIPELINE_EXPECT(resized.size() == 16 && std::ranges::all_of(resized, [](Byte b) static { return b == 0xA5; }));
        vBytes uninit(16);
        PIPELINE_EXPECT(uninit.size() == 16);
        std::ranges::fill(uninit, Byte{0x33});
        PIPELINE_EXPECT(std::ranges::all_of(uninit, [](Byte b) static { return b == 0x33; }));

        // End-to-end noisy high-res cover exercises SKIP_LOSSLESS_SCAN_BYTES and adaptive stepping.
        DecodedImage noisy{{2400, 1800}, vBytes(2400ULL * 1800ULL * 3ULL)};
        uint32_t state = 0x12345678U;
        for (Byte& b : noisy.pixels) {
            state = state * 1664525U + 1013904223U;
            b = static_cast<Byte>(state >> 24);
        }
        JpegEncoder seed_encoder;
        vBytes cover;
        compressPixelsToJpeg(cover, noisy.pixels, noisy.size, seed_encoder, 95, encodeCandidates(95).front());
        PIPELINE_EXPECT(compressedScanByteCount(cover) >= SKIP_LOSSLESS_SCAN_BYTES);

        const std::size_t limit = MAX_IMAGE_FILE_SIZE - 500;
        ensureImageCompatible(cover, limit, Option::None);
        PIPELINE_EXPECT(cover.size() <= limit);
        PIPELINE_EXPECT(!containsCommentBlockClose(cover));
        PIPELINE_EXPECT(tailPatchFits(cover, TAIL_PATCH_BYTE_COUNT));
        const auto tail = tailBytesForOption(Option::None);
        vBytes patched = cover;
        std::ranges::copy(tail, patched.end() - static_cast<std::ptrdiff_t>(2 + tail.size()));
        PIPELINE_EXPECT(!inspectJpegWarnings(patched).fatal_error);

        // Truncated scan claiming larger dimensions must abort cleanly on warning.
        {
            const DecodedImage small_src = gradientImage({400, 400});
            JpegEncoder enc;
            vBytes truncated;
            compressPixelsToJpeg(truncated, small_src.pixels, small_src.size, enc, 90, encodeCandidates(90).front());
            // Patch SOF2 height/width to 2000x2000 so the short scan triggers premature EOF.
            const auto sof = findJpegHeaderSegment(truncated, [](const JpegSegment& s) static {
                return s.marker == 0xC0 || s.marker == 0xC2;
            });
            PIPELINE_EXPECT(sof.has_value() && sof->payload_size >= 5);
            if (sof && sof->payload_size >= 5) {
                truncated[sof->payload_offset + 1] = static_cast<Byte>(2000 >> 8);
                truncated[sof->payload_offset + 2] = static_cast<Byte>(2000 & 0xFF);
                truncated[sof->payload_offset + 3] = static_cast<Byte>(2000 >> 8);
                truncated[sof->payload_offset + 4] = static_cast<Byte>(2000 & 0xFF);
                bool decode_rejected = false;
                try { (void)decodeJpegAuto(truncated, enc); }
                catch (const std::runtime_error&) { decode_rejected = true; }
                PIPELINE_EXPECT(decode_rejected);

                vBytes xform_copy = truncated;
                bool xform_rejected = false;
                try { (void)optimizeImageAuto(xform_copy, enc); }
                catch (const std::runtime_error&) { xform_rejected = true; }
                PIPELINE_EXPECT(xform_rejected);
            }
        }
    }

    vBytes makeExifApp1Segment(uint16_t orientation) {
        return vBytes{
            0xFF, 0xE1, 0x00, 0x22, 'E', 'x', 'i', 'f', 0, 0,
            'I', 'I', 0x2A, 0, 8, 0, 0, 0, 1, 0,
            0x12, 1, 3, 0, 1, 0, 0, 0,
            static_cast<Byte>(orientation & 0xFF), static_cast<Byte>(orientation >> 8),
            0, 0, 0, 0, 0, 0
        };
    }

    void testAllExifOrientationsAcrossSubsamplings() {
        // Test all 8 EXIF orientations across 4:4:4, 4:2:2, 4:2:0, 4:4:0, 4:1:1, and GRAY,
        // including 512x512 (MCU-aligned for 4:1:1 where lossless transpose/rot90/rot270
        // previously produced 4:4:1 unreadable by TurboJPEG 2.1.5) and non-aligned 510x511.
        for (const int subsamp : {TJSAMP_444, TJSAMP_422, TJSAMP_420, TJSAMP_440, TJSAMP_411, TJSAMP_GRAY}) {
            for (const ImageSize dims : {ImageSize{512, 512}, ImageSize{510, 511}}) {
                const DecodedImage src = gradientImage(dims);
                JpegEncoder seed_enc;
                vBytes base_jpg;
                const EncodeCandidate cand{subsamp, PROGRESSIVE_JPEG_FLAGS, "test", "Default"};
                compressPixelsToJpeg(base_jpg, src.pixels, src.size, seed_enc, 92, cand);

                for (uint16_t orientation = 1; orientation <= 8; ++orientation) {
                    vBytes jpg = base_jpg;
                    const vBytes exif = makeExifApp1Segment(orientation);
                    jpg.insert(jpg.begin() + 2, exif.begin(), exif.end());

                    ensureImageCompatible(jpg, MAX_IMAGE_FILE_SIZE, Option::None);
                    PIPELINE_EXPECT(!exifOrientation(jpg));
                    PIPELINE_EXPECT(!containsCommentBlockClose(jpg));
                    PIPELINE_EXPECT(tailPatchFits(jpg, TAIL_PATCH_BYTE_COUNT));

                    const DecodedImage decoded = decodeJpegAuto(jpg, seed_enc);
                    const int expected_w = orientation >= 5 ? dims.height : dims.width;
                    const int expected_h = orientation >= 5 ? dims.width : dims.height;
                    PIPELINE_EXPECT(decoded.size.width == expected_w);
                    PIPELINE_EXPECT(decoded.size.height == expected_h);
                    PIPELINE_EXPECT(!inspectJpegFullDecode(jpg).fatal_error);
                }
            }
        }
    }

    void testNoDuplicateQ97EncodingOnPixelOrientationFallback() {
        // Build a textured 510x511 EXIF-6 cover whose initial pixel-fallback Q97
        // candidate contains "#>" or needs further recompression. Verify that
        // recompressSameDimensionsUntilCommentBlockFree does not re-encode Q97.
        const ImageSize dims{510, 511};
        const std::size_t pixels_per_op = static_cast<std::size_t>(dims.width) * static_cast<std::size_t>(dims.height);
        DecodedImage textured{dims, vBytes(pixels_per_op * 3)};
        uint32_t state = 0xCAFEBABEU;
        for (Byte& b : textured.pixels) {
            state = state * 1664525U + 1013904223U;
            b = static_cast<Byte>(state >> 24);
        }

        JpegEncoder seed_enc;
        vBytes base_jpg;
        compressPixelsToJpeg(base_jpg, textured.pixels, textured.size, seed_enc, 95,
                             EncodeCandidate{TJSAMP_420, PROGRESSIVE_JPEG_FLAGS, "4:2:0", "Default"});
        const vBytes exif = makeExifApp1Segment(6);
        base_jpg.insert(base_jpg.begin() + 2, exif.begin(), exif.end());

        // Confirm the initial pixel-fallback Q97 candidate is rejected when we
        // cap max_encoded_size slightly below its size, forcing Q96 next.
        vBytes probe = base_jpg;
        JpegEncoder probe_enc;
        const auto oriented = optimizeImageAuto(probe, probe_enc);
        PIPELINE_EXPECT(oriented.has_value());
        const std::size_t q97_size = probe.size();
        PIPELINE_EXPECT(q97_size > 1024);

        // Set cap just below Q97 size (so Q97 fails, Q96 fits or smaller fits).
        // Compute exact Q96 size on the oriented pixels so we know the exact
        // budget needed WITHOUT duplicate Q97 encoding:
        // decode (1) + orient (1) + initial Q97 encode (1) + Q96 encode (1) = 4 * W * H.
        vBytes q96_probe;
        compressPixelsToJpeg(q96_probe, oriented->pixels, oriented->size, probe_enc, 96,
                             encodeCandidates(96).front());
        PIPELINE_EXPECT(q96_probe.size() < q97_size);
        const std::size_t tight_cap = q96_probe.size();
        // Ensure Q96 itself is "#>"-free or find the first quality below 97 that passes.
        // Instead, simply verify via exact pixel budget that only 4 * W * H is used if
        // Q96 passes, or more generally measure total charges directly.
        if (!containsCommentBlockClose(q96_probe)) {
            const std::string budget_str = intToDec(4 * pixels_per_op);
            ::setenv("JPWS_MAX_PIXEL_WORK", budget_str.c_str(), 1);
            vBytes run = base_jpg;
            bool succeeded = true;
            try {
                ensureImageCompatible(run, tight_cap, std::nullopt);
            } catch (const std::runtime_error&) {
                succeeded = false;
            }
            ::unsetenv("JPWS_MAX_PIXEL_WORK");
            PIPELINE_EXPECT(succeeded);
            PIPELINE_EXPECT(run == q96_probe);
        }
    }

    void testEntropyScanCountIgnoresTrailingBytes() {
        const DecodedImage src = gradientImage({408, 408});
        JpegEncoder enc;
        vBytes jpg;
        compressPixelsToJpeg(jpg, src.pixels, src.size, enc, 90, encodeCandidates(90).front());
        const std::size_t base_count = compressedScanByteCount(jpg);
        PIPELINE_EXPECT(base_count > 0 && base_count < jpg.size());

        // Appending 2 MiB of trailing data after EOI must not change the count.
        vBytes with_trailer = jpg;
        with_trailer.insert(with_trailer.end(), 2 * 1024 * 1024, 0x55);
        PIPELINE_EXPECT(compressedScanByteCount(with_trailer) == base_count);
    }

    void testResizeQualityOffByOneAndBufferCapacityAndRejectionStats() {
        // Exactly 15 attempts per quality level (1..15 -> 97, 16..30 -> 95, 31 -> 93).
        PIPELINE_EXPECT(resizeQualityForAttempt(1) == 97);
        PIPELINE_EXPECT(resizeQualityForAttempt(15) == 97);
        PIPELINE_EXPECT(resizeQualityForAttempt(16) == 95);
        PIPELINE_EXPECT(resizeQualityForAttempt(30) == 95);
        PIPELINE_EXPECT(resizeQualityForAttempt(31) == 93);

        // checkedTJBufferSpan must reject byte_count exceeding reserved capacity.
        TJBuffer buf;
        buf.reserve(64);
        PIPELINE_EXPECT(checkedTJBufferSpan(buf, 64).size() == 64);
        bool overflow_rejected = false;
        try {
            (void)checkedTJBufferSpan(buf, 65);
        } catch (const std::runtime_error& e) {
            overflow_rejected = std::string_view(e.what()).find("buffer capacity") != std::string_view::npos;
        }
        PIPELINE_EXPECT(overflow_rejected);

        // CandidateRejectionFlags summarizes exact reasons.
        CandidateRejectionFlags stats;
        stats.over_size_limit = true;
        stats.tail_unsuitable = true;
        const std::string summary = stats.formatSummary();
        PIPELINE_EXPECT(summary.find("output size limit") != std::string::npos);
        PIPELINE_EXPECT(summary.find("tail patch") != std::string::npos);
        PIPELINE_EXPECT(summary.find("\"#>") == std::string::npos);
    }

    void testBoundedRecompressLookaheadAndInspectionBudget() {
        // 1) Coefficient inspection during tail screening must charge W*H pixel work.
        const DecodedImage src = gradientImage({408, 408});
        const std::size_t pixels = 408 * 408;
        JpegEncoder seed_enc;
        vBytes jpg;
        compressPixelsToJpeg(jpg, src.pixels, src.size, seed_enc, 90, encodeCandidates(90).front());

        // Insufficient budget for coefficient inspection must throw budget exhausted.
        {
            JpegEncoder limited;
            limited.remaining_pixel_work = pixels - 1;
            CandidateSearchState state{ .tail_option = Option::None, .fallback = std::nullopt, .rejections = {} };
            vBytes copy = jpg;
            bool exhausted = false;
            try {
                (void)evaluateCandidate(copy, limited, state, src.size);
            } catch (const std::runtime_error& e) {
                exhausted = std::string_view(e.what()).find("budget exhausted") != std::string_view::npos;
            }
            PIPELINE_EXPECT(exhausted);
            PIPELINE_EXPECT(limited.stats.inspections == 0);
        }

        // Exact budget succeeds and deducts W*H for the inspection.
        {
            JpegEncoder exact;
            exact.remaining_pixel_work = pixels;
            CandidateSearchState state{ .tail_option = Option::None, .fallback = std::nullopt, .rejections = {} };
            vBytes copy = jpg;
            (void)evaluateCandidate(copy, exact, state, src.size);
            PIPELINE_EXPECT(exact.remaining_pixel_work == 0);
            PIPELINE_EXPECT(exact.stats.inspections == 1);
        }

        // 2) Bounded same-dimension lookahead: when a fallback already exists,
        // recompressSameDimensionsUntilCommentBlockFree must stop after at most
        // MAX_WARNING_FREE_RECOMPRESS_LOOKAHEAD encodes instead of exhausting all 44.
        {
            JpegEncoder bounded;
            CandidateSearchState state{
                .tail_option = Option::None,
                .fallback = FallbackCandidate{ .bytes = jpg, .size = src.size },
                .rejections = {}
            };
            vBytes out;
            const bool accepted = recompressSameDimensionsUntilCommentBlockFree(
                out, src, bounded, state, START_QUALITY);
            PIPELINE_EXPECT(accepted);
            PIPELINE_EXPECT(bounded.stats.encodes <= static_cast<std::size_t>(MAX_WARNING_FREE_RECOMPRESS_LOOKAHEAD));
        }

        // 3) Pipeline stats are populated by ensureImageCompatible.
        {
            vBytes cover = jpg;
            JpegPipelineStats stats{};
            ensureImageCompatible(cover, MAX_IMAGE_FILE_SIZE, Option::None, &stats);
            PIPELINE_EXPECT(stats.final_width == 408 && stats.final_height == 408);
            PIPELINE_EXPECT(stats.transforms + stats.encodes >= 1);
            PIPELINE_EXPECT(stats.inspections >= 1);
        }
    }

}

int runJpegPipelineTests() {
    testFindHeaderSegmentStopsOnEoiAndStraySoi();
    testHighResResizeStepping();
    testPixelWorkChargesOptimizeAndDecode();
    testCandidateScreeningPrefersCleanAndSkipsBadTail();
    testWorkBudgetAndOutputSize();
    testFlatTailRejection();
    testAllOrientationMappings();
    testExifFallbackPreservesMinimumAndEdgePixels();
    testAspectRatioAndMinimum();
    testDistinctModesRetainAllPreviousCandidates();
    testOrientPixelsNonTileAligned();
    testInPlaceCleanJfifAllRegimes();
    testAdaptiveSteppingAndHighResCover();
    testAllExifOrientationsAcrossSubsamplings();
    testNoDuplicateQ97EncodingOnPixelOrientationFallback();
    testEntropyScanCountIgnoresTrailingBytes();
    testResizeQualityOffByOneAndBufferCapacityAndRejectionStats();
    testBoundedRecompressLookaheadAndInspectionBudget();
    return pipeline_failures;
}
