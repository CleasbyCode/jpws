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
#include <jpeglib.h>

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
        const ImageSize size = readJpegSize(jpg, "Image Error");
        return decodeJpeg(jpg, encoder, size);
    }

    [[nodiscard]] std::optional<DecodedImage> optimizeImageAuto(vBytes& jpg, JpegEncoder& encoder) {
        const JpegHeaderInfo header = readJpegHeader(jpg, "Image Error");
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
        PIPELINE_EXPECT(transformIsPerfect(TJXOP_NONE, {400, 410}, -1, -1));
        PIPELINE_EXPECT(transformIsPerfect(TJXOP_TRANSPOSE, {400, 410}, -1, -1));
        PIPELINE_EXPECT(!transformIsPerfect(TJXOP_HFLIP, {400, 410}, -1, -1));
        PIPELINE_EXPECT(transformIsPerfect(TJXOP_HFLIP, {504, 408}, 8, 8));
        PIPELINE_EXPECT(!transformIsPerfect(TJXOP_HFLIP, {504, 408}, 16, 8));
        PIPELINE_EXPECT(transformIsPerfect(TJXOP_HFLIP, {512, 408}, 16, 8));
        PIPELINE_EXPECT(!transformIsPerfect(TJXOP_VFLIP, {512, 408}, 8, 16));
        PIPELINE_EXPECT(transformIsPerfect(TJXOP_VFLIP, {512, 416}, 8, 16));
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
            const ImageSize actual = readJpegSize(jpg, "test resized header");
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
        CandidateSearchState size_state{ .embed_tail = false };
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
        // Synthetic malformed scan must be rejected during refinement-tail embedding.
        vBytes malformed{0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 'J', 'F', 'I', 'F',
                         0x00, 0x01, 0x01, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00,
                         0xFF, 0xDA, 0x00, 0x02};
        malformed.insert(malformed.end(), {0xFF, 0x00});
        malformed.insert(malformed.end(), 9, 0x11);
        malformed.insert(malformed.end(), {0xFF, 0xD9});
        JpegEncoder enc;
        CandidateSearchState search_state{ .embed_tail = true, .rejections = {} };
        PIPELINE_EXPECT(evaluateCandidate(malformed, enc, search_state) == CandidateStatus::Reject);
        PIPELINE_EXPECT(search_state.rejections.tail_decode_fatal || search_state.rejections.tail_unsuitable);

        // Real cover with tail embedding succeeds and produces a warning-free embedded tail.
        DecodedImage textured{{408, 408}, vBytes(408 * 408 * 3)};
        uint32_t state = 99;
        for (Byte& b : textured.pixels) {
            state = state * 1664525U + 1013904223U;
            b = static_cast<Byte>(state >> 24);
        }
        vBytes cover;
        compressPixelsToJpeg(cover, textured.pixels, textured.size, enc, 90, encodeCandidates(90).front());
        ensureImageCompatible(cover, MAX_IMAGE_FILE_SIZE, true);
        PIPELINE_EXPECT(hasValidEmbeddedTail(cover));
        PIPELINE_EXPECT(!inspectJpegFullDecode(cover).hasUnsafeTailWarning());
    }

    void testFlatTailRejection() {
        for (const int side : {400, 408, 512, 1024}) {
            DecodedImage flat{{side, side}, vBytes(static_cast<std::size_t>(side * side * 3), 128)};
            JpegEncoder encoder;
            vBytes jpg;
            compressPixelsToJpeg(jpg, flat.pixels, flat.size, encoder, 90, encodeCandidates(90).front());

            vBytes with_embed = jpg;
            bool rejected = false;
            try {
                ensureImageCompatible(with_embed, MAX_IMAGE_FILE_SIZE, true);
            } catch (const std::runtime_error&) {
                rejected = true;
            }
            PIPELINE_EXPECT(rejected);

            ensureImageCompatible(jpg, MAX_IMAGE_FILE_SIZE, false);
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
        replaceLeadingMetadataWithCleanJfif(base);
        PIPELINE_EXPECT(findRequiredDqtOffset(base) == CLEAN_JFIF_SIG.size());
        PIPELINE_EXPECT(std::ranges::equal(std::span<const Byte>(base).first(CLEAN_JFIF_SIG.size()), CLEAN_JFIF_SIG));

        // Regime 1: dqt_pos == 20 and already matching CLEAN_JFIF_SIG (no-op fast path).
        vBytes exact = base;
        replaceLeadingMetadataWithCleanJfif(exact);
        PIPELINE_EXPECT(exact == base);

        // Regime 2: dqt_pos > 20 (extra APP1 metadata shrunk in-place).
        vBytes shrunk = base;
        const vBytes extra_app1{0xFF, 0xE1, 0x00, 0x0A, 'T', 'E', 'S', 'T', 0x01, 0x02, 0x03, 0x04};
        shrunk.insert(shrunk.begin() + 2, extra_app1.begin(), extra_app1.end());
        PIPELINE_EXPECT(findRequiredDqtOffset(shrunk) == CLEAN_JFIF_SIG.size() + extra_app1.size());
        replaceLeadingMetadataWithCleanJfif(shrunk);
        PIPELINE_EXPECT(shrunk == base);

        // Regime 3: dqt_pos < 20 (raw SOI + DQT expanded in-place).
        vBytes grown;
        grown.push_back(0xFF);
        grown.push_back(0xD8);
        grown.insert(grown.end(), base.begin() + static_cast<std::ptrdiff_t>(CLEAN_JFIF_SIG.size()), base.end());
        PIPELINE_EXPECT(findRequiredDqtOffset(grown) == 2);
        replaceLeadingMetadataWithCleanJfif(grown);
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

        // Resize attempt stepping and clamp to max_attempts.
        PIPELINE_EXPECT(resizeAttemptStepForEncodedSize(COARSE_STEP_BYTES_LARGE + 1, MAX_IMAGE_FILE_SIZE, 1, 300) == 24);
        PIPELINE_EXPECT(resizeAttemptStepForEncodedSize(COARSE_STEP_BYTES_LARGE + 1, MAX_IMAGE_FILE_SIZE, 290, 300) == 10);
        PIPELINE_EXPECT(resizeAttemptStepForEncodedSize(COARSE_STEP_BYTES_MEDIUM + 1, MAX_IMAGE_FILE_SIZE, 1, 300) == 10);
        PIPELINE_EXPECT(resizeAttemptStepForEncodedSize(COARSE_STEP_BYTES_SMALL + 1, MAX_IMAGE_FILE_SIZE, 1, 300) == 4);
        PIPELINE_EXPECT(resizeAttemptStepForEncodedSize(COARSE_STEP_BYTES_SMALL, MAX_IMAGE_FILE_SIZE, 1, 300) == 1);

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
        ensureImageCompatible(cover, limit, true);
        PIPELINE_EXPECT(cover.size() <= limit);
        PIPELINE_EXPECT(hasValidEmbeddedTail(cover));
        PIPELINE_EXPECT(!inspectJpegFullDecode(cover).hasUnsafeTailWarning());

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

                    ensureImageCompatible(jpg, MAX_IMAGE_FILE_SIZE, true);
                    PIPELINE_EXPECT(!exifOrientation(jpg));
                    PIPELINE_EXPECT(hasValidEmbeddedTail(jpg));

                    const DecodedImage decoded = decodeJpegAuto(jpg, seed_enc);
                    const int expected_w = orientation >= 5 ? dims.height : dims.width;
                    const int expected_h = orientation >= 5 ? dims.width : dims.height;
                    PIPELINE_EXPECT(decoded.size.width == expected_w);
                    PIPELINE_EXPECT(decoded.size.height == expected_h);
                    PIPELINE_EXPECT(!inspectJpegFullDecode(jpg).hasUnsafeTailWarning());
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
                ensureImageCompatible(run, tight_cap, false);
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
        PIPELINE_EXPECT(summary.find("tail embedding") != std::string::npos);
        PIPELINE_EXPECT(summary.find("\"#>") == std::string::npos);
    }

    void testTailEmbeddingInspectionBudgetAndStats() {
        // 1) Refinement-tail embedding must charge W*H pixel work.
        const DecodedImage src = gradientImage({408, 408});
        const std::size_t pixels = 408 * 408;
        JpegEncoder seed_enc;
        vBytes jpg;
        compressPixelsToJpeg(jpg, src.pixels, src.size, seed_enc, 90, encodeCandidates(90).front());

        // Insufficient budget for tail embedding must throw budget exhausted.
        {
            JpegEncoder limited;
            limited.remaining_pixel_work = pixels - 1;
            CandidateSearchState state{ .embed_tail = true, .rejections = {} };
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

        // Exact budget succeeds, embeds the tail cleanly, and deducts W*H.
        {
            JpegEncoder exact;
            exact.remaining_pixel_work = pixels;
            CandidateSearchState state{ .embed_tail = true, .rejections = {} };
            vBytes copy = jpg;
            PIPELINE_EXPECT(evaluateCandidate(copy, exact, state, src.size) == CandidateStatus::AcceptClean);
            PIPELINE_EXPECT(exact.remaining_pixel_work == 0);
            PIPELINE_EXPECT(exact.stats.inspections == 1);
            PIPELINE_EXPECT(hasValidEmbeddedTail(copy));
            PIPELINE_EXPECT(!inspectJpegFullDecode(copy).hasUnsafeTailWarning());
        }

        // 2) Pipeline stats are populated by ensureImageCompatible.
        {
            vBytes cover = jpg;
            JpegPipelineStats stats{};
            ensureImageCompatible(cover, MAX_IMAGE_FILE_SIZE, true, &stats);
            PIPELINE_EXPECT(stats.final_width == 408 && stats.final_height == 408);
            PIPELINE_EXPECT(stats.transforms + stats.encodes >= 1);
            PIPELINE_EXPECT(stats.inspections >= 1);
            PIPELINE_EXPECT(!stats.first_fallback_pos.has_value());
            PIPELINE_EXPECT(hasValidEmbeddedTail(cover));
            PIPELINE_EXPECT(!inspectJpegFullDecode(cover).hasUnsafeTailWarning());
        }
    }

    DecodedImage asymmetricRgbImage(ImageSize size) {
        DecodedImage result{size, vBytes(checkedPixelBufferSize(size.width, size.height, 3))};
        for (int y = 0; y < size.height; ++y) {
            for (int x = 0; x < size.width; ++x) {
                const auto off = (static_cast<std::size_t>(y) * static_cast<std::size_t>(size.width) +
                                  static_cast<std::size_t>(x)) * 3;
                result.pixels[off]     = static_cast<Byte>(30 + x * 180 / size.width);
                result.pixels[off + 1] = static_cast<Byte>(40 + y * 170 / size.height);
                result.pixels[off + 2] = static_cast<Byte>(220 - (x * 90 / size.width) - (y * 90 / size.height));
            }
        }
        return result;
    }

    vBytes encodeCustomSamplingJpeg(
        const DecodedImage& src, int h0, int v0, int h1, int v1, int h2, int v2, bool grayscale = false) {
        jpeg_compress_struct cinfo{};
        jpeg_error_mgr jerr{};
        cinfo.err = jpeg_std_error(&jerr);
        jpeg_create_compress(&cinfo);

        unsigned char* encoded = nullptr;
        unsigned long encoded_size = 0;
        jpeg_mem_dest(&cinfo, &encoded, &encoded_size);

        cinfo.image_width = static_cast<JDIMENSION>(src.size.width);
        cinfo.image_height = static_cast<JDIMENSION>(src.size.height);
        cinfo.input_components = grayscale ? 1 : 3;
        cinfo.in_color_space = grayscale ? JCS_GRAYSCALE : JCS_RGB;
        jpeg_set_defaults(&cinfo);
        if (grayscale) {
            cinfo.comp_info[0].h_samp_factor = h0;
            cinfo.comp_info[0].v_samp_factor = v0;
        } else {
            jpeg_set_colorspace(&cinfo, JCS_YCbCr);
            cinfo.comp_info[0].h_samp_factor = h0;
            cinfo.comp_info[0].v_samp_factor = v0;
            cinfo.comp_info[1].h_samp_factor = h1;
            cinfo.comp_info[1].v_samp_factor = v1;
            cinfo.comp_info[2].h_samp_factor = h2;
            cinfo.comp_info[2].v_samp_factor = v2;
        }
        jpeg_set_quality(&cinfo, 95, TRUE);
        jpeg_start_compress(&cinfo, TRUE);

        std::vector<JSAMPLE> gray_row;
        if (grayscale) gray_row.resize(static_cast<std::size_t>(src.size.width));
        while (cinfo.next_scanline < cinfo.image_height) {
            const auto y = static_cast<std::size_t>(cinfo.next_scanline);
            if (grayscale) {
                for (int x = 0; x < src.size.width; ++x) {
                    gray_row[static_cast<std::size_t>(x)] =
                        src.pixels[(y * static_cast<std::size_t>(src.size.width) + static_cast<std::size_t>(x)) * 3];
                }
                JSAMPROW row_ptr = gray_row.data();
                (void)jpeg_write_scanlines(&cinfo, &row_ptr, 1);
            } else {
                JSAMPROW row_ptr = const_cast<JSAMPROW>(
                    src.pixels.data() + y * static_cast<std::size_t>(src.size.width) * 3);
                (void)jpeg_write_scanlines(&cinfo, &row_ptr, 1);
            }
        }
        jpeg_finish_compress(&cinfo);
        vBytes out(encoded, encoded + encoded_size);
        jpeg_destroy_compress(&cinfo);
        std::free(encoded);
        return out;
    }

    void verifyCornerOrientationMatches(const DecodedImage& actual, const DecodedImage& expected, int tol = 12) {
        PIPELINE_EXPECT(actual.size.width == expected.size.width);
        PIPELINE_EXPECT(actual.size.height == expected.size.height);
        if (actual.size.width != expected.size.width || actual.size.height != expected.size.height) return;
        const int w = actual.size.width;
        const int h = actual.size.height;
        for (const int y : {16, h / 2, h - 17}) {
            for (const int x : {16, w / 2, w - 17}) {
                const auto off = (static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                                  static_cast<std::size_t>(x)) * 3;
                for (std::size_t c = 0; c < 3; ++c) {
                    PIPELINE_EXPECT(std::abs(static_cast<int>(actual.pixels[off + c]) -
                                             static_cast<int>(expected.pixels[off + c])) <= tol);
                }
            }
        }
    }

    void testActualSamplingFactorsDetermineTransformEligibility() {
        JpegEncoder dec_enc;

        // Exact review reproducer: 504x408 vs 512x408 with (1x1,1x1,1x1) and (2x1,2x1,2x1) EXIF 2.
        const DecodedImage img504 = asymmetricRgbImage({504, 408});
        const DecodedImage img512 = asymmetricRgbImage({512, 408});

        {
            vBytes jpg = encodeCustomSamplingJpeg(img504, 1, 1, 1, 1, 1, 1);
            const vBytes exif = makeExifApp1Segment(2);
            jpg.insert(jpg.begin() + 2, exif.begin(), exif.end());
            const auto expected = orientPixels(decodeJpegAuto(jpg, dec_enc), TJXOP_HFLIP);
            JpegPipelineStats stats{};
            ensureImageCompatible(jpg, MAX_IMAGE_FILE_SIZE, true, &stats);
            PIPELINE_EXPECT(stats.transforms == 1);
            verifyCornerOrientationMatches(decodeJpegAuto(jpg, dec_enc), expected);
        }

        {
            // (2x1, 2x1, 2x1) has actual MCU width 16: 504 is not a multiple of 16, so EXIF 2
            // must fall back to pixel orientation rather than failing tjTransform().
            vBytes jpg = encodeCustomSamplingJpeg(img504, 2, 1, 2, 1, 2, 1);
            const vBytes exif = makeExifApp1Segment(2);
            jpg.insert(jpg.begin() + 2, exif.begin(), exif.end());
            const JpegHeaderInfo hdr = readJpegHeader(jpg, "Image Error");
            PIPELINE_EXPECT(hdr.mcu_width == 16 && hdr.mcu_height == 8);
            const auto expected = orientPixels(decodeJpegAuto(jpg, dec_enc), TJXOP_HFLIP);
            JpegPipelineStats stats{};
            ensureImageCompatible(jpg, MAX_IMAGE_FILE_SIZE, true, &stats);
            PIPELINE_EXPECT(stats.transforms == 0 && stats.decodes >= 1);
            PIPELINE_EXPECT(!exifOrientation(jpg));
            PIPELINE_EXPECT(!inspectJpegFullDecode(jpg).hasUnsafeTailWarning());
            verifyCornerOrientationMatches(decodeJpegAuto(jpg, dec_enc), expected);
        }

        {
            // 512x408 with (2x1, 2x1, 2x1) IS aligned to MCU 16x8 and transforms losslessly.
            vBytes jpg = encodeCustomSamplingJpeg(img512, 2, 1, 2, 1, 2, 1);
            const vBytes exif = makeExifApp1Segment(2);
            jpg.insert(jpg.begin() + 2, exif.begin(), exif.end());
            const auto expected = orientPixels(decodeJpegAuto(jpg, dec_enc), TJXOP_HFLIP);
            JpegPipelineStats stats{};
            ensureImageCompatible(jpg, MAX_IMAGE_FILE_SIZE, true, &stats);
            PIPELINE_EXPECT(stats.transforms == 1);
            verifyCornerOrientationMatches(decodeJpegAuto(jpg, dec_enc), expected);
        }

        // Single-component grayscale always transforms with an 8x8 effective MCU
        // regardless of declared sampling factors (504x408 lossless; 505x408 pixel fallback).
        for (const auto& [h0, v0] : std::array<std::pair<int, int>, 2>{{{2, 1}, {4, 2}}}) {
            vBytes gray = encodeCustomSamplingJpeg(img504, h0, v0, 1, 1, 1, 1, true);
            const vBytes exif = makeExifApp1Segment(2);
            gray.insert(gray.begin() + 2, exif.begin(), exif.end());
            const JpegHeaderInfo ghdr = readJpegHeader(gray, "Image Error");
            PIPELINE_EXPECT(ghdr.mcu_width == 8 && ghdr.mcu_height == 8 && ghdr.has_standard_subsamp);
            const auto expected_gray = orientPixels(decodeJpegAuto(gray, dec_enc), TJXOP_HFLIP);
            JpegEncoder opt_enc;
            PIPELINE_EXPECT(!optimizeImageAuto(gray, opt_enc).has_value());
            PIPELINE_EXPECT(opt_enc.stats.transforms == 1 && opt_enc.stats.decodes == 0 && opt_enc.stats.encodes == 0);
            PIPELINE_EXPECT(readJpegHeaderMetadata(gray).color_family == JpegColorFamily::Grayscale);
            verifyCornerOrientationMatches(decodeJpegAuto(gray, dec_enc), expected_gray);
        }
        {
            const DecodedImage img505 = asymmetricRgbImage({505, 408});
            vBytes gray505 = encodeCustomSamplingJpeg(img505, 2, 1, 1, 1, 1, 1, true);
            const vBytes exif = makeExifApp1Segment(2);
            gray505.insert(gray505.begin() + 2, exif.begin(), exif.end());
            JpegEncoder opt_enc;
            PIPELINE_EXPECT(optimizeImageAuto(gray505, opt_enc).has_value());
            PIPELINE_EXPECT(opt_enc.stats.transforms == 0 && opt_enc.stats.decodes == 1 && opt_enc.stats.encodes == 1);
        }

        // Valid scaled-chroma layouts accepted by TurboJPEG ((2x2,1x2,1x2) and (2x2,2x1,2x1))
        // must remain lossless when aligned to their 16x16 MCU, and fall back when unaligned.
        const DecodedImage img512x416 = asymmetricRgbImage({512, 416});
        for (const auto& s : std::array<std::array<int, 6>, 2>{{{2, 2, 1, 2, 1, 2}, {2, 2, 2, 1, 2, 1}}}) {
            const vBytes base_aligned = encodeCustomSamplingJpeg(img512x416, s[0], s[1], s[2], s[3], s[4], s[5]);
            const JpegHeaderInfo hdr_a = readJpegHeader(base_aligned, "Image Error");
            PIPELINE_EXPECT(hdr_a.mcu_width == 16 && hdr_a.mcu_height == 16 && hdr_a.has_standard_subsamp);
            for (const uint16_t orientation : {uint16_t{2}, uint16_t{4}, uint16_t{6}, uint16_t{8}}) {
                vBytes cur = base_aligned;
                const vBytes exif = makeExifApp1Segment(orientation);
                cur.insert(cur.begin() + 2, exif.begin(), exif.end());
                JpegEncoder opt_enc;
                PIPELINE_EXPECT(!optimizeImageAuto(cur, opt_enc).has_value());
                PIPELINE_EXPECT(opt_enc.stats.transforms == 1 && opt_enc.stats.decodes == 0 && opt_enc.stats.encodes == 0);
            }

            // 512x408: HFLIP (width 512 % 16 == 0) is lossless, VFLIP (height 408 % 16 != 0) falls back.
            const vBytes base_half = encodeCustomSamplingJpeg(img512, s[0], s[1], s[2], s[3], s[4], s[5]);
            {
                vBytes hflip = base_half;
                const vBytes exif = makeExifApp1Segment(2);
                hflip.insert(hflip.begin() + 2, exif.begin(), exif.end());
                JpegEncoder enc_h;
                PIPELINE_EXPECT(!optimizeImageAuto(hflip, enc_h).has_value());
                PIPELINE_EXPECT(enc_h.stats.transforms == 1 && enc_h.stats.decodes == 0);
            }
            {
                vBytes vflip = base_half;
                const vBytes exif = makeExifApp1Segment(4);
                vflip.insert(vflip.begin() + 2, exif.begin(), exif.end());
                JpegEncoder enc_v;
                PIPELINE_EXPECT(optimizeImageAuto(vflip, enc_v).has_value());
                PIPELINE_EXPECT(enc_v.stats.transforms == 0 && enc_v.stats.decodes == 1);
            }
        }

        // Non-standard physical sampling factors that share standard nominal subsampling ratios,
        // across all 8 EXIF orientations (plus 2x1 grayscale).
        struct SamplingSpec { int h0, v0, h1, v1, h2, v2; bool gray; };
        const std::array<SamplingSpec, 7> specs{{
            {2, 1, 2, 1, 2, 1, false},
            {1, 2, 1, 2, 1, 2, false},
            {3, 1, 3, 1, 3, 1, false},
            {2, 2, 2, 1, 2, 1, false},
            {2, 2, 1, 2, 1, 2, false},
            {4, 1, 2, 1, 2, 1, false},
            {2, 1, 1, 1, 1, 1, true},
        }};
        for (const auto& s : specs) {
            const vBytes base = encodeCustomSamplingJpeg(img504, s.h0, s.v0, s.h1, s.v1, s.h2, s.v2, s.gray);
            const auto decoded_base = decodeJpegAuto(base, dec_enc);
            for (uint16_t orientation = 1; orientation <= 8; ++orientation) {
                vBytes jpg = base;
                const vBytes exif = makeExifApp1Segment(orientation);
                jpg.insert(jpg.begin() + 2, exif.begin(), exif.end());
                ensureImageCompatible(jpg, MAX_IMAGE_FILE_SIZE, true);
                PIPELINE_EXPECT(!exifOrientation(jpg));
                PIPELINE_EXPECT(hasValidEmbeddedTail(jpg));
                PIPELINE_EXPECT(!inspectJpegFullDecode(jpg).hasUnsafeTailWarning());
                const auto expected = orientPixels(decoded_base, getTransformOp(orientation));
                verifyCornerOrientationMatches(decodeJpegAuto(jpg, dec_enc), expected);
            }
        }
    }

    void testNonStandardSamplingLayoutsAccepted() {
        JpegEncoder dec_enc;
        const DecodedImage img = asymmetricRgbImage({504, 408});
        struct SamplingSpec { int h0, v0, h1, v1, h2, v2; };
        const std::array<SamplingSpec, 7> layouts{{
            {1, 4, 1, 1, 1, 1},
            {1, 3, 1, 1, 1, 1},
            {3, 1, 1, 1, 1, 1},
            {3, 2, 1, 1, 1, 1},
            {2, 3, 1, 1, 1, 1},
            {2, 1, 1, 2, 1, 2},
            {2, 2, 2, 1, 1, 1},
        }};
        for (const auto& l : layouts) {
            const vBytes base = encodeCustomSamplingJpeg(img, l.h0, l.v0, l.h1, l.v1, l.h2, l.v2);
            const JpegHeaderInfo hdr = readJpegHeader(base, "Image Error");
            PIPELINE_EXPECT(!hdr.has_standard_subsamp);
            PIPELINE_EXPECT(hdr.size.width == 504 && hdr.size.height == 408);
            const auto decoded_base = decodeJpegAuto(base, dec_enc);

            for (const uint16_t orientation : {uint16_t{1}, uint16_t{2}, uint16_t{6}}) {
                vBytes jpg = base;
                if (orientation != 1) {
                    const vBytes exif = makeExifApp1Segment(orientation);
                    jpg.insert(jpg.begin() + 2, exif.begin(), exif.end());
                }
                JpegPipelineStats stats{};
                ensureImageCompatible(jpg, MAX_IMAGE_FILE_SIZE, true, &stats);
                PIPELINE_EXPECT(stats.transforms == 0 && stats.decodes >= 1);
                PIPELINE_EXPECT(!exifOrientation(jpg));
                PIPELINE_EXPECT(hasValidEmbeddedTail(jpg));
                PIPELINE_EXPECT(!inspectJpegFullDecode(jpg).hasUnsafeTailWarning());
                const auto expected = orientPixels(decoded_base, getTransformOp(orientation));
                verifyCornerOrientationMatches(decodeJpegAuto(jpg, dec_enc), expected);
            }
        }
    }

    void testLargeScanCoverAppliesExifRotation() {
        // Covers whose compressed scan data is >= SKIP_LOSSLESS_SCAN_BYTES (1 MiB)
        // bypass optimizeImage() and decode/orient directly in ensureImageCompatible().
        // Use a noisy 1200x800 Q100 image (>1 MiB scan) with distinct corner blocks and
        // EXIF 6 (90 CW) so removing orientPixels() fails both aspect and corner checks.
        constexpr int W = 1200;
        constexpr int H = 800;
        constexpr int BLOCK = 96;
        DecodedImage img{{W, H}, vBytes(static_cast<std::size_t>(W) * static_cast<std::size_t>(H) * 3)};
        uint32_t state = 0x51A7BEEFU;
        for (Byte& b : img.pixels) {
            state = state * 1664525U + 1013904223U;
            b = static_cast<Byte>(120U + (state >> 28));
        }
        const auto paint_block = [&](int x0, int y0, Byte r, Byte g, Byte b) {
            for (int y = y0; y < y0 + BLOCK; ++y) {
                for (int x = x0; x < x0 + BLOCK; ++x) {
                    const auto off = (static_cast<std::size_t>(y) * static_cast<std::size_t>(W) +
                                      static_cast<std::size_t>(x)) * 3;
                    img.pixels[off] = r;
                    img.pixels[off + 1] = g;
                    img.pixels[off + 2] = b;
                }
            }
        };
        paint_block(0, 0, 240, 20, 20);                  // top-left: red
        paint_block(W - BLOCK, 0, 20, 240, 20);          // top-right: green
        paint_block(0, H - BLOCK, 20, 20, 240);          // bottom-left: blue
        paint_block(W - BLOCK, H - BLOCK, 240, 240, 20); // bottom-right: yellow

        JpegEncoder seed_enc;
        vBytes cover;
        compressPixelsToJpeg(cover, img.pixels, img.size, seed_enc, 100, encodeCandidates(100).front());
        PIPELINE_EXPECT(compressedScanByteCount(cover) >= SKIP_LOSSLESS_SCAN_BYTES);

        const vBytes exif = makeExifApp1Segment(6); // 90 deg CW: TL->TR, TR->BR, BL->TL, BR->BL
        cover.insert(cover.begin() + 2, exif.begin(), exif.end());

        JpegPipelineStats stats{};
        ensureImageCompatible(cover, MAX_IMAGE_FILE_SIZE - 500, true, &stats);
        PIPELINE_EXPECT(stats.transforms == 0 && stats.decodes >= 1);
        PIPELINE_EXPECT(!exifOrientation(cover));

        const DecodedImage decoded = decodeJpegAuto(cover, seed_enc);
        PIPELINE_EXPECT(decoded.size.width < decoded.size.height);
        const int dw = decoded.size.width;
        const int dh = decoded.size.height;
        const int mx = std::max(8, dw / 40);
        const int my = std::max(8, dh / 40);
        const auto px = [&](int x, int y, int c) {
            return static_cast<int>(decoded.pixels[(static_cast<std::size_t>(y) * static_cast<std::size_t>(dw) +
                                                    static_cast<std::size_t>(x)) * 3 + static_cast<std::size_t>(c)]);
        };
        // After 90 deg CW: TL=blue, TR=red, BR=green, BL=yellow
        PIPELINE_EXPECT(px(mx, my, 2) > 180 && px(mx, my, 0) < 80 && px(mx, my, 1) < 80);
        PIPELINE_EXPECT(px(dw - 1 - mx, my, 0) > 180 && px(dw - 1 - mx, my, 1) < 80 && px(dw - 1 - mx, my, 2) < 80);
        PIPELINE_EXPECT(px(dw - 1 - mx, dh - 1 - my, 1) > 180 && px(dw - 1 - mx, dh - 1 - my, 0) < 80 && px(dw - 1 - mx, dh - 1 - my, 2) < 80);
        PIPELINE_EXPECT(px(mx, dh - 1 - my, 0) > 180 && px(mx, dh - 1 - my, 1) > 180 && px(mx, dh - 1 - my, 2) < 80);
    }

    class StdoutCapture {
    public:
        StdoutCapture() {
            std::fflush(stdout);
            saved_fd_ = ::dup(STDOUT_FILENO);
            tmp_ = std::tmpfile();
            if (saved_fd_ >= 0 && tmp_ != nullptr) {
                (void)::dup2(::fileno(tmp_), STDOUT_FILENO);
            }
        }
        ~StdoutCapture() { restore(); }
        StdoutCapture(const StdoutCapture&) = delete;
        StdoutCapture& operator=(const StdoutCapture&) = delete;

        [[nodiscard]] std::string finish() {
            restore();
            if (tmp_ == nullptr) return {};
            std::rewind(tmp_);
            std::string out;
            char buf[1024];
            while (const std::size_t n = std::fread(buf, 1, sizeof(buf), tmp_)) {
                out.append(buf, n);
            }
            std::fclose(tmp_);
            tmp_ = nullptr;
            return out;
        }

    private:
        void restore() {
            if (saved_fd_ >= 0) {
                std::fflush(stdout);
                (void)::dup2(saved_fd_, STDOUT_FILENO);
                ::close(saved_fd_);
                saved_fd_ = -1;
            }
        }

        int saved_fd_ = -1;
        FILE* tmp_ = nullptr;
    };

    struct ParsedProgress {
        std::string phase;
        std::string chroma;
        std::string mode;
        std::string quality;
        std::string dims;
    };

    [[nodiscard]] std::optional<ParsedProgress> parseLastProgressBlock(std::string_view text) {
        const std::size_t start = text.rfind("Image Status: ");
        if (start == std::string_view::npos) return std::nullopt;
        const std::string_view tail = text.substr(start);
        const auto extract_line = [&](std::string_view prefix) -> std::optional<std::string> {
            const std::size_t pos = tail.find(prefix);
            if (pos == std::string_view::npos) return std::nullopt;
            const std::size_t val = pos + prefix.size();
            const std::size_t end = tail.find_first_of("\r\n", val);
            return std::string(tail.substr(val, end == std::string_view::npos ? std::string_view::npos : end - val));
        };
        const auto phase = extract_line("Image Status: ");
        const auto chroma_mode = extract_line("Chroma Subsampling [");
        const auto quality = extract_line("Quality: ");
        const auto dims = extract_line("Dimensions: ");
        if (!phase || !chroma_mode || !quality || !dims) return std::nullopt;
        const std::size_t sep = chroma_mode->find("] Mode: ");
        if (sep == std::string::npos) return std::nullopt;
        return ParsedProgress{
            .phase = *phase,
            .chroma = chroma_mode->substr(0, sep),
            .mode = chroma_mode->substr(sep + 8),
            .quality = *quality,
            .dims = *dims,
        };
    }

    void testProgressMatchesCommittedOutput() {
        JpegEncoder seed_enc;

        // 1) Verify JpegHeaderMetadata::subsamp_label for all standard subsamplings.
        {
            const DecodedImage src = gradientImage({408, 408});
            for (const auto& [subsamp, expected] : std::array<std::pair<int, std::string_view>, 6>{{
                     {TJSAMP_444, "4:4:4"}, {TJSAMP_422, "4:2:2"}, {TJSAMP_420, "4:2:0"},
                     {TJSAMP_440, "4:4:0"}, {TJSAMP_411, "4:1:1"}, {TJSAMP_GRAY, "Grayscale"},
                 }}) {
                vBytes jpg;
                compressPixelsToJpeg(jpg, src.pixels, src.size, seed_enc, 90,
                                     EncodeCandidate{subsamp, PROGRESSIVE_JPEG_FLAGS, expected, "Default"});
                const JpegHeaderMetadata meta = readJpegHeaderMetadata(jpg);
                PIPELINE_EXPECT(meta.ok && meta.has_standard_subsamp && meta.subsamp_label == expected);
            }
        }

        // 2) Resize phase in both redirected (non-TTY) and live-terminal (TTY) modes
        //    must report the final committed dimensions and produce a warning-free
        //    refinement-embedded tail.
        {
            DecodedImage textured{{520, 460}, vBytes(520uz * 460uz * 3uz)};
            uint32_t state_rng = 0x9E3779B9U;
            for (Byte& b : textured.pixels) {
                state_rng = state_rng * 1664525U + 1013904223U;
                b = static_cast<Byte>(state_rng >> 24);
            }
            vBytes q75_probe;
            compressPixelsToJpeg(q75_probe, textured.pixels, textured.size, seed_enc,
                                 MIN_SAME_DIMENSION_QUALITY, encodeCandidates(MIN_SAME_DIMENSION_QUALITY).front());
            const std::size_t resize_cap = q75_probe.size() - 4096;

            for (const bool is_terminal : {false, true}) {
                JpegEncoder enc;
                enc.terminal = is_terminal;
                enc.max_encoded_size = resize_cap;
                CandidateSearchState state{ .embed_tail = true, .rejections = {} };
                vBytes out;
                std::string captured;
                {
                    StdoutCapture cap;
                    const bool accepted = resizeUntilCommentBlockFree(out, textured, enc, state);
                    PIPELINE_EXPECT(accepted);
                    captured = cap.finish();
                }
                const ImageSize actual = readJpegSize(out, "resize output");
                PIPELINE_EXPECT(enc.stats.final_width == actual.width && enc.stats.final_height == actual.height);
                PIPELINE_EXPECT(!enc.pending_terminal_progress.has_value());
                PIPELINE_EXPECT(enc.stats.resizes >= 1);
                PIPELINE_EXPECT(out.size() <= resize_cap);
                PIPELINE_EXPECT(hasValidEmbeddedTail(out));
                PIPELINE_EXPECT(!inspectJpegFullDecode(out).hasUnsafeTailWarning());
                if (!is_terminal) {
                    PIPELINE_EXPECT(captured.find('\x1b') == std::string::npos);
                }
                const auto parsed = parseLastProgressBlock(captured);
                PIPELINE_EXPECT(parsed.has_value());
                if (parsed) {
                    PIPELINE_EXPECT(parsed->phase == "Resize");
                    PIPELINE_EXPECT(parsed->dims == intToDec(actual.width) + "x" + intToDec(actual.height));
                }
            }
        }

        // 3) Throttled terminal render: a snapshot queued in pending_terminal_progress
        //    must be flushed and cleared by renderFinalProgress on commit.
        {
            JpegEncoder enc;
            enc.terminal = true;
            const ProgressSnapshot first_snap{ "Resize", "4:4:4", "Fast", 85, 1200, 1506 };
            const ProgressSnapshot final_snap{ "Resize", "4:4:4", "Accurate", 83, 1175, 1475 };
            std::string captured;
            {
                StdoutCapture cap;
                printEncodeProgress(enc, first_snap); // renders immediately
                printEncodeProgress(enc, final_snap); // throttled into pending_terminal_progress
                PIPELINE_EXPECT(enc.last_rendered_progress == first_snap);
                PIPELINE_EXPECT(enc.pending_terminal_progress == final_snap);
                renderFinalProgress(enc, final_snap);
                captured = cap.finish();
            }
            PIPELINE_EXPECT(!enc.pending_terminal_progress.has_value());
            PIPELINE_EXPECT(enc.last_rendered_progress == final_snap);
            const auto parsed = parseLastProgressBlock(captured);
            PIPELINE_EXPECT(parsed.has_value());
            if (parsed) {
                PIPELINE_EXPECT(parsed->quality == "83%");
                PIPELINE_EXPECT(parsed->mode == "Accurate");
                PIPELINE_EXPECT(parsed->dims == "1175x1475");
            }
        }

        // 4) Non-terminal clean accept on a non-multiple-of-25 update must still print the
        //    accepted candidate's quality/mode/dimensions instead of stopping at update 0.
        {
            const DecodedImage src = asymmetricRgbImage({408, 408});
            vBytes q97_jpg, q96_jpg;
            compressPixelsToJpeg(q97_jpg, src.pixels, src.size, seed_enc, 97, encodeCandidates(97).front());
            compressPixelsToJpeg(q96_jpg, src.pixels, src.size, seed_enc, 96, encodeCandidates(96).front());
            PIPELINE_EXPECT(q96_jpg.size() < q97_jpg.size());

            JpegEncoder enc;
            enc.terminal = false;
            enc.max_encoded_size = q97_jpg.size() - 1;
            const int expected_q = START_QUALITY - qualityStepForEncodedSize(q97_jpg.size(), enc.max_encoded_size, START_QUALITY);
            PIPELINE_EXPECT(expected_q == 96);
            CandidateSearchState state{ .embed_tail = false, .rejections = {} };
            vBytes out;
            std::string captured;
            {
                StdoutCapture cap;
                const bool accepted = recompressSameDimensionsUntilCommentBlockFree(out, src, enc, state, START_QUALITY);
                PIPELINE_EXPECT(accepted);
                captured = cap.finish();
            }
            PIPELINE_EXPECT(captured.find('\x1b') == std::string::npos);
            const auto parsed = parseLastProgressBlock(captured);
            PIPELINE_EXPECT(parsed.has_value());
            if (parsed) {
                PIPELINE_EXPECT(parsed->phase == "Recompress");
                PIPELINE_EXPECT(parsed->quality == intToDec(expected_q) + "%");
                PIPELINE_EXPECT(parsed->dims == "408x408");
            }
        }

        // 5) Immediate acceptance of the initial lossless candidate must still
        //    emit final progress (Optimize / chroma / Lossless / Original / dims).
        {
            const DecodedImage src = gradientImage({408, 408});
            vBytes cover;
            compressPixelsToJpeg(cover, src.pixels, src.size, seed_enc, 90, encodeCandidates(90).front());
            JpegPipelineStats stats{};
            std::string captured;
            {
                StdoutCapture cap;
                ensureImageCompatible(cover, MAX_IMAGE_FILE_SIZE, true, &stats);
                captured = cap.finish();
            }
            PIPELINE_EXPECT(stats.transforms == 1 && stats.encodes == 0 && stats.inspections == 1);
            PIPELINE_EXPECT(hasValidEmbeddedTail(cover));
            const auto parsed = parseLastProgressBlock(captured);
            PIPELINE_EXPECT(parsed.has_value());
            if (parsed) {
                PIPELINE_EXPECT(parsed->phase == "Optimize");
                PIPELINE_EXPECT(parsed->chroma == "4:4:4");
                PIPELINE_EXPECT(parsed->mode == "Lossless");
                PIPELINE_EXPECT(parsed->quality == "Original");
                PIPELINE_EXPECT(parsed->dims == "408x408");
            }
        }

        // 6) Immediate acceptance of an initial pixel-orientation fallback must
        //    also emit final progress (Recompress / 4:4:4 / Accurate / 97%).
        {
            const DecodedImage src = asymmetricRgbImage({504, 408});
            vBytes cover = encodeCustomSamplingJpeg(src, 2, 1, 2, 1, 2, 1);
            const vBytes exif = makeExifApp1Segment(2);
            cover.insert(cover.begin() + 2, exif.begin(), exif.end());
            JpegPipelineStats stats{};
            std::string captured;
            {
                StdoutCapture cap;
                ensureImageCompatible(cover, MAX_IMAGE_FILE_SIZE, true, &stats);
                captured = cap.finish();
            }
            PIPELINE_EXPECT(stats.transforms == 0 && stats.encodes >= 1);
            PIPELINE_EXPECT(hasValidEmbeddedTail(cover));
            const auto parsed = parseLastProgressBlock(captured);
            PIPELINE_EXPECT(parsed.has_value());
            if (parsed) {
                PIPELINE_EXPECT(parsed->phase == "Recompress");
                PIPELINE_EXPECT(parsed->chroma == "4:4:4");
                PIPELINE_EXPECT(parsed->dims == "504x408");
            }
        }
    }

    void testLowContrastStripesPreserveDetailViaRecompress() {
        // Synthetic 512x512 grayscale vertical stripes at Q=10 where lossless
        // embedding would wipe out nearly every block or distort pixels severely.
        // ensureImageCompatible must reject the lossless Q=10 candidate, recompress
        // cleanly at high quality, and preserve the stripe pattern.
        constexpr int SIDE = 512;
        DecodedImage src{{SIDE, SIDE}, vBytes(static_cast<std::size_t>(SIDE) * SIDE * 3)};
        for (int y = 0; y < SIDE; ++y) {
            for (int x = 0; x < SIDE; ++x) {
                int v = ((x / 4) & 1) ? (128 + 32) : (128 - 32);
                if (y < 16 && x < 64) v = ((x ^ y) & 1) ? 250 : 5;
                const auto off = (static_cast<std::size_t>(y) * SIDE + static_cast<std::size_t>(x)) * 3;
                src.pixels[off] = src.pixels[off + 1] = src.pixels[off + 2] = static_cast<Byte>(v);
            }
        }
        JpegEncoder enc;
        vBytes cover;
        compressPixelsToJpeg(cover, src.pixels, src.size, enc, 10,
                             EncodeCandidate{TJSAMP_GRAY, PROGRESSIVE_JPEG_FLAGS, "Grayscale", "Test"});
        const DecodedImage before = decodeJpegAuto(cover, enc);

        JpegPipelineStats stats{};
        ensureImageCompatible(cover, MAX_IMAGE_FILE_SIZE, true, &stats);
        PIPELINE_EXPECT(stats.encodes >= 1);
        PIPELINE_EXPECT(hasValidEmbeddedTail(cover));
        PIPELINE_EXPECT(!inspectJpegFullDecode(cover).hasUnsafeTailWarning());

        // Verify the stripe contrast in the center of the image is preserved
        // (not wiped flat by zeroing ±1 AC coefficients across the image).
        const DecodedImage after = decodeJpegAuto(cover, enc);
        PIPELINE_EXPECT(after.size.width == SIDE && after.size.height == SIDE);
        std::size_t large_diff_pixels = 0;
        for (std::size_t i = 0; i < before.pixels.size(); i += 3) {
            if (std::abs(static_cast<int>(after.pixels[i]) - static_cast<int>(before.pixels[i])) > 12) {
                ++large_diff_pixels;
            }
        }
        PIPELINE_EXPECT(large_diff_pixels * 100 <= static_cast<std::size_t>(SIDE) * SIDE);
    }

    void testLowEnergyBottomsPreserveFullResolution() {
        JpegEncoder enc;

        // 1) 3000x4000 cover with 1000-row flat white bottom (46,875 trailing zero-AC blocks
        //    > 32,767 single-EOBRUN limit) must preserve full 3000x4000 dimensions without resizing.
        {
            constexpr int W = 3000;
            constexpr int H = 4000;
            DecodedImage img{{W, H}, vBytes(static_cast<std::size_t>(W) * H * 3, 250)};
            for (int y = 0; y < H - 1000; ++y) {
                for (int x = 0; x < W; ++x) {
                    int r = 40 + (x * 160) / W;
                    int g = 50 + (y * 150) / (H - 1000);
                    const int b = 210 - (x * 80) / W - (y * 80) / (H - 1000);
                    if (y >= H - 1032) {
                        const int s = ((x / 4 + y / 4) & 1) ? 36 : -36;
                        r = std::clamp(r + s, 0, 255);
                        g = std::clamp(g - s, 0, 255);
                    }
                    const auto off = (static_cast<std::size_t>(y) * W + static_cast<std::size_t>(x)) * 3;
                    img.pixels[off + 0] = static_cast<Byte>(r);
                    img.pixels[off + 1] = static_cast<Byte>(g);
                    img.pixels[off + 2] = static_cast<Byte>(b);
                }
            }
            vBytes cover;
            compressPixelsToJpeg(cover, img.pixels, img.size, enc, 88,
                                 EncodeCandidate{TJSAMP_420, PROGRESSIVE_JPEG_FLAGS, "4:2:0", "Test"});
            JpegPipelineStats stats{};
            ensureImageCompatible(cover, MAX_IMAGE_FILE_SIZE, true, &stats);
            PIPELINE_EXPECT(stats.final_width == W && stats.final_height == H);
            PIPELINE_EXPECT(stats.resizes == 0);
            PIPELINE_EXPECT(hasValidEmbeddedTail(cover));
            PIPELINE_EXPECT(!inspectJpegFullDecode(cover).hasUnsafeTailWarning());
        }

        // 2) 1200x900 cover with 300px smooth gentle-gradient bottom (thousands of ±1-only AC blocks)
        //    must preserve full 1200x900 dimensions with minimal pixel difference via Strategy 2.
        {
            constexpr int W = 1200;
            constexpr int H = 900;
            DecodedImage img{{W, H}, vBytes(static_cast<std::size_t>(W) * H * 3)};
            for (int y = 0; y < H; ++y) {
                for (int x = 0; x < W; ++x) {
                    const auto off = (static_cast<std::size_t>(y) * W + static_cast<std::size_t>(x)) * 3;
                    if (y < H - 300) {
                        img.pixels[off + 0] = static_cast<Byte>(40 + (x * 160) / W);
                        img.pixels[off + 1] = static_cast<Byte>(50 + (y * 150) / (H - 300));
                        img.pixels[off + 2] = static_cast<Byte>(210 - (x * 80) / W - (y * 80) / (H - 300));
                    } else {
                        const int v = 200 + ((y - (H - 300)) * 20 + 149) / 299;
                        img.pixels[off + 0] = img.pixels[off + 1] = img.pixels[off + 2] = static_cast<Byte>(v);
                    }
                }
            }
            vBytes cover;
            compressPixelsToJpeg(cover, img.pixels, img.size, enc, 85,
                                 EncodeCandidate{TJSAMP_444, PROGRESSIVE_JPEG_FLAGS, "4:4:4", "Test"});
            const DecodedImage before = decodeJpegAuto(cover, enc);
            JpegPipelineStats stats{};
            ensureImageCompatible(cover, MAX_IMAGE_FILE_SIZE, true, &stats);
            PIPELINE_EXPECT(stats.final_width == W && stats.final_height == H);
            PIPELINE_EXPECT(stats.resizes == 0);
            PIPELINE_EXPECT(hasValidEmbeddedTail(cover));
            PIPELINE_EXPECT(!inspectJpegFullDecode(cover).hasUnsafeTailWarning());

            const DecodedImage after = decodeJpegAuto(cover, enc);
            int max_diff = 0;
            std::size_t changed_pixels = 0;
            for (std::size_t i = 0; i < before.pixels.size(); i += 3) {
                const int d = std::abs(static_cast<int>(after.pixels[i]) - static_cast<int>(before.pixels[i]));
                if (d > max_diff) max_diff = d;
                if (d > 0) ++changed_pixels;
            }
            PIPELINE_EXPECT(max_diff <= 8);
            PIPELINE_EXPECT(changed_pixels * 100 <= static_cast<std::size_t>(W) * H);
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
    testActualSamplingFactorsDetermineTransformEligibility();
    testNonStandardSamplingLayoutsAccepted();
    testLargeScanCoverAppliesExifRotation();
    testNoDuplicateQ97EncodingOnPixelOrientationFallback();
    testEntropyScanCountIgnoresTrailingBytes();
    testResizeQualityOffByOneAndBufferCapacityAndRejectionStats();
    testTailEmbeddingInspectionBudgetAndStats();
    testProgressMatchesCommittedOutput();
    testLowContrastStripesPreserveDetailViaRecompress();
    testLowEnergyBottomsPreserveFullResolution();
    return pipeline_failures;
}
