#include "jpeg_warning_check.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <jpeglib.h>
#include <vector>

namespace {
    int failures = 0;

    void expect(bool condition, const char* expression, int line) {
        if (!condition) {
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, line, expression);
            ++failures;
        }
    }

#define EXPECT_WARNING(condition) expect(static_cast<bool>(condition), #condition, __LINE__)

    vBytes makeGradientJpeg() {
        constexpr JDIMENSION SIDE = 408;
        constexpr std::size_t COMPONENTS = 3;

        jpeg_compress_struct compressor{};
        jpeg_error_mgr error_manager{};
        compressor.err = jpeg_std_error(&error_manager);
        jpeg_create_compress(&compressor);

        unsigned char* encoded = nullptr;
        unsigned long encoded_size = 0;
        jpeg_mem_dest(&compressor, &encoded, &encoded_size);

        compressor.image_width = SIDE;
        compressor.image_height = SIDE;
        compressor.input_components = static_cast<int>(COMPONENTS);
        compressor.in_color_space = JCS_RGB;
        jpeg_set_defaults(&compressor);
        for (int component = 0; component < compressor.num_components; ++component) {
            compressor.comp_info[component].h_samp_factor = 1;
            compressor.comp_info[component].v_samp_factor = 1;
        }
        jpeg_set_quality(&compressor, 90, TRUE);
        jpeg_simple_progression(&compressor);
        jpeg_start_compress(&compressor, TRUE);

        std::vector<JSAMPLE> row(static_cast<std::size_t>(SIDE) * COMPONENTS);
        while (compressor.next_scanline < compressor.image_height) {
            for (std::size_t x = 0; x < SIDE; ++x) {
                row[x * COMPONENTS] = static_cast<JSAMPLE>(x % 256);
                row[x * COMPONENTS + 1] = static_cast<JSAMPLE>(compressor.next_scanline % 256);
                row[x * COMPONENTS + 2] = static_cast<JSAMPLE>((x + compressor.next_scanline) % 256);
            }
            JSAMPROW row_pointer = row.data();
            (void)jpeg_write_scanlines(&compressor, &row_pointer, 1);
        }

        jpeg_finish_compress(&compressor);
        vBytes result(encoded, encoded + encoded_size);
        jpeg_destroy_compress(&compressor);
        std::free(encoded);
        return result;
    }

    vBytes makeSolidJpeg(Byte fill) {
        constexpr JDIMENSION SIDE = 408;
        constexpr std::size_t COMPONENTS = 3;

        jpeg_compress_struct compressor{};
        jpeg_error_mgr error_manager{};
        compressor.err = jpeg_std_error(&error_manager);
        jpeg_create_compress(&compressor);

        unsigned char* encoded = nullptr;
        unsigned long encoded_size = 0;
        jpeg_mem_dest(&compressor, &encoded, &encoded_size);

        compressor.image_width = SIDE;
        compressor.image_height = SIDE;
        compressor.input_components = static_cast<int>(COMPONENTS);
        compressor.in_color_space = JCS_RGB;
        jpeg_set_defaults(&compressor);
        jpeg_set_quality(&compressor, 90, TRUE);
        jpeg_simple_progression(&compressor);
        jpeg_start_compress(&compressor, TRUE);

        std::vector<JSAMPLE> row(static_cast<std::size_t>(SIDE) * COMPONENTS, fill);
        while (compressor.next_scanline < compressor.image_height) {
            JSAMPROW row_pointer = row.data();
            (void)jpeg_write_scanlines(&compressor, &row_pointer, 1);
        }

        jpeg_finish_compress(&compressor);
        vBytes result(encoded, encoded + encoded_size);
        jpeg_destroy_compress(&compressor);
        std::free(encoded);
        return result;
    }

    // Synthetic 512x512 grayscale vertical stripes with a tiny high-contrast
    // top-left patch: at low JPEG quality, almost every block has ±1 AC
    // coefficients or large quantization steps.
    vBytes makeLowContrastStripesJpeg(int quality, int amplitude) {
        constexpr JDIMENSION SIDE = 512;
        jpeg_compress_struct cinfo{};
        jpeg_error_mgr jerr{};
        cinfo.err = jpeg_std_error(&jerr);
        jpeg_create_compress(&cinfo);

        unsigned char* encoded = nullptr;
        unsigned long encoded_size = 0;
        jpeg_mem_dest(&cinfo, &encoded, &encoded_size);

        cinfo.image_width = SIDE;
        cinfo.image_height = SIDE;
        cinfo.input_components = 1;
        cinfo.in_color_space = JCS_GRAYSCALE;
        jpeg_set_defaults(&cinfo);
        jpeg_set_quality(&cinfo, quality, TRUE);
        jpeg_simple_progression(&cinfo);
        jpeg_start_compress(&cinfo, TRUE);

        std::vector<JSAMPLE> row(SIDE);
        while (cinfo.next_scanline < cinfo.image_height) {
            const JDIMENSION y = cinfo.next_scanline;
            for (JDIMENSION x = 0; x < SIDE; ++x) {
                int v = ((x / 4) & 1) ? (128 + amplitude) : (128 - amplitude);
                if (y < 16 && x < 64) v = ((x ^ y) & 1) ? 250 : 5;
                row[x] = static_cast<JSAMPLE>(std::clamp(v, 0, 255));
            }
            JSAMPROW row_ptr = row.data();
            (void)jpeg_write_scanlines(&cinfo, &row_ptr, 1);
        }

        jpeg_finish_compress(&cinfo);
        vBytes result(encoded, encoded + encoded_size);
        jpeg_destroy_compress(&cinfo);
        std::free(encoded);
        return result;
    }

    vBytes losslessProgressiveRoundTrip(std::span<const Byte> jpg) {
        jpeg_decompress_struct dinfo{};
        jpeg_error_mgr djerr{};
        dinfo.err = jpeg_std_error(&djerr);
        jpeg_create_decompress(&dinfo);
        jpeg_mem_src(&dinfo, jpg.data(), static_cast<unsigned long>(jpg.size()));
        (void)jpeg_read_header(&dinfo, TRUE);
        jvirt_barray_ptr* const coeffs = jpeg_read_coefficients(&dinfo);

        jpeg_compress_struct cinfo{};
        jpeg_error_mgr cjerr{};
        cinfo.err = jpeg_std_error(&cjerr);
        jpeg_create_compress(&cinfo);
        unsigned char* out = nullptr;
        unsigned long out_sz = 0;
        jpeg_mem_dest(&cinfo, &out, &out_sz);
        jpeg_copy_critical_parameters(&dinfo, &cinfo);
        cinfo.optimize_coding = TRUE;
        jpeg_simple_progression(&cinfo);
        jpeg_write_coefficients(&cinfo, coeffs);
        jpeg_finish_compress(&cinfo);
        jpeg_destroy_compress(&cinfo);
        (void)jpeg_finish_decompress(&dinfo);
        jpeg_destroy_decompress(&dinfo);

        vBytes result(out, out + out_sz);
        std::free(out);
        return result;
    }

    // Minimal valid SOI + SOF0 + SOS + EOI header to test dimension/component
    // bounds in inspectJpegFullDecode before decompression allocates.
    vBytes makeMinimalSofHeaderJpeg(uint16_t width, uint16_t height, uint8_t components) {
        vBytes jpg{0xFF, 0xD8};
        const uint16_t sof_len = static_cast<uint16_t>(8 + 3 * components);
        jpg.push_back(0xFF);
        jpg.push_back(0xC0);
        jpg.push_back(static_cast<Byte>(sof_len >> 8));
        jpg.push_back(static_cast<Byte>(sof_len & 0xFF));
        jpg.push_back(8); // 8-bit sample precision
        jpg.push_back(static_cast<Byte>(height >> 8));
        jpg.push_back(static_cast<Byte>(height & 0xFF));
        jpg.push_back(static_cast<Byte>(width >> 8));
        jpg.push_back(static_cast<Byte>(width & 0xFF));
        jpg.push_back(components);
        for (uint8_t c = 1; c <= components; ++c) {
            jpg.push_back(c);
            jpg.push_back(0x11); // 1x1 sampling
            jpg.push_back(0);
        }
        const uint16_t sos_len = static_cast<uint16_t>(6 + 2 * components);
        jpg.push_back(0xFF);
        jpg.push_back(0xDA);
        jpg.push_back(static_cast<Byte>(sos_len >> 8));
        jpg.push_back(static_cast<Byte>(sos_len & 0xFF));
        jpg.push_back(components);
        for (uint8_t c = 1; c <= components; ++c) {
            jpg.push_back(c);
            jpg.push_back(0);
        }
        jpg.push_back(0);
        jpg.push_back(63);
        jpg.push_back(0);
        jpg.push_back(0xFF);
        jpg.push_back(0xD9);
        return jpg;
    }
    // Photo-like textured upper region above a smooth low-energy or flat bottom.
    vBytes makeLowEnergyBottomJpeg(JDIMENSION w, JDIMENSION h, JDIMENSION grad_h,
                                   int grad_span, JDIMENSION flat_h, int quality, bool sub420) {
        jpeg_compress_struct cinfo{};
        jpeg_error_mgr jerr{};
        cinfo.err = jpeg_std_error(&jerr);
        jpeg_create_compress(&cinfo);

        unsigned char* encoded = nullptr;
        unsigned long encoded_size = 0;
        jpeg_mem_dest(&cinfo, &encoded, &encoded_size);

        cinfo.image_width = w;
        cinfo.image_height = h;
        cinfo.input_components = 3;
        cinfo.in_color_space = JCS_RGB;
        jpeg_set_defaults(&cinfo);
        if (!sub420) {
            for (int c = 0; c < cinfo.num_components; ++c) {
                cinfo.comp_info[c].h_samp_factor = 1;
                cinfo.comp_info[c].v_samp_factor = 1;
            }
        }
        jpeg_set_quality(&cinfo, quality, TRUE);
        cinfo.optimize_coding = TRUE;
        jpeg_simple_progression(&cinfo);
        jpeg_start_compress(&cinfo, TRUE);

        std::vector<JSAMPLE> row(static_cast<std::size_t>(w) * 3);
        while (cinfo.next_scanline < cinfo.image_height) {
            const JDIMENSION y = cinfo.next_scanline;
            if (y >= h - flat_h) {
                std::fill(row.begin(), row.end(), JSAMPLE{250});
            } else if (y >= h - flat_h - grad_h) {
                const JDIMENSION dy = y - (h - flat_h - grad_h);
                const int denom = static_cast<int>(grad_h > 1 ? grad_h - 1 : 1);
                const int v = std::clamp(200 + (static_cast<int>(dy) * grad_span + denom / 2) / denom, 0, 255);
                std::fill(row.begin(), row.end(), static_cast<JSAMPLE>(v));
            } else {
                const JDIMENSION top_h = (h > flat_h + grad_h) ? (h - flat_h - grad_h) : 1;
                for (JDIMENSION x = 0; x < w; ++x) {
                    int r = 40 + static_cast<int>((x * 160U) / w);
                    int g = 50 + static_cast<int>((y * 150U) / top_h);
                    const int b = 210 - static_cast<int>((x * 80U) / w) - static_cast<int>((y * 80U) / top_h);
                    if (flat_h > 0 && top_h > 32 && y >= top_h - 32) {
                        const int s = (((x / 4U) + (y / 4U)) & 1U) ? 36 : -36;
                        r = std::clamp(r + s, 0, 255);
                        g = std::clamp(g - s, 0, 255);
                    }
                    row[static_cast<std::size_t>(x) * 3 + 0] = static_cast<JSAMPLE>(r);
                    row[static_cast<std::size_t>(x) * 3 + 1] = static_cast<JSAMPLE>(g);
                    row[static_cast<std::size_t>(x) * 3 + 2] = static_cast<JSAMPLE>(b);
                }
            }
            JSAMPROW row_ptr = row.data();
            (void)jpeg_write_scanlines(&cinfo, &row_ptr, 1);
        }

        jpeg_finish_compress(&cinfo);
        vBytes result(encoded, encoded + encoded_size);
        jpeg_destroy_compress(&cinfo);
        std::free(encoded);
        return result;
    }
}

int runJpegWarningTests() {
    failures = 0;
    const vBytes original = makeGradientJpeg();

    // This scan is clean before replacing the ten bytes immediately before
    // EOI. The patch produces JWRN_HIT_MARKER ("premature end of data
    // segment"), which must be flagged by inspectJpegFullDecode.
    vBytes patched = original;
    constexpr std::array<Byte, 10> DEFAULT_TAIL{
        0x9E, 0x23, 0x3E, 0x0D, 0x23, 0x00, 0x00, 0x20, 0x20, 0x00
    };
    std::copy(DEFAULT_TAIL.begin(), DEFAULT_TAIL.end(), patched.end() - 12);

    // Missing the actual EOI marker also sets the warning flag.
    vBytes truncated = original;
    truncated.resize(truncated.size() - 2);

    // Full scanline pixel decode (final output validation) must flag clean,
    // warning-bearing, truncated, empty, and oversized inputs accurately.
    EXPECT_WARNING(!inspectJpegFullDecode(original).hasUnsafeTailWarning());
    const JpegWarningSummary full_patched = inspectJpegFullDecode(patched);
    EXPECT_WARNING(!full_patched.fatal_error);
    EXPECT_WARNING(full_patched.has_warning);
    EXPECT_WARNING(full_patched.hasUnsafeTailWarning());
    const JpegWarningSummary full_truncated = inspectJpegFullDecode(truncated);
    EXPECT_WARNING(full_truncated.has_warning);
    EXPECT_WARNING(full_truncated.hasUnsafeTailWarning());
    EXPECT_WARNING(inspectJpegFullDecode({}).fatal_error);
    EXPECT_WARNING(inspectJpegFullDecode(makeMinimalSofHeaderJpeg(65535, 65535, 3)).fatal_error);
    EXPECT_WARNING(inspectJpegFullDecode(makeMinimalSofHeaderJpeg(8193, 400, 3)).fatal_error);
    EXPECT_WARNING(inspectJpegFullDecode(makeMinimalSofHeaderJpeg(5001, 5000, 3)).fatal_error);
    EXPECT_WARNING(inspectJpegFullDecode(makeMinimalSofHeaderJpeg(400, 400, 5)).fatal_error);

    // Dynamic AC refinement-bit embedding must produce a warning-free JPEG
    // containing a single "#>\r#" tail that is byte-for-byte idempotent under a
    // lossless libjpeg progressive coefficient round-trip.
    const JpegTailEmbedResult embedded = embedRefinementTail(original);
    EXPECT_WARNING(embedded.status == TailEmbedStatus::Ok);
    EXPECT_WARNING(embedded.bytes.size() >= 8);
    if (embedded.status == TailEmbedStatus::Ok) {
        EXPECT_WARNING(!inspectJpegFullDecode(embedded.bytes).hasUnsafeTailWarning());
        EXPECT_WARNING(embedded.bytes[embedded.bytes.size() - 2] == 0xFF);
        EXPECT_WARNING(embedded.bytes[embedded.bytes.size() - 1] == 0xD9);

        std::size_t close_count = 0;
        std::size_t close_pos = 0;
        for (std::size_t i = 0; i + 1 < embedded.bytes.size() - 2; ++i) {
            if (embedded.bytes[i] == 0x23 && embedded.bytes[i + 1] == 0x3E) {
                ++close_count;
                close_pos = i;
            }
        }
        EXPECT_WARNING(close_count == 1);
        EXPECT_WARNING(close_pos + 4 <= embedded.bytes.size() - 2);
        if (close_count == 1 && close_pos + 4 <= embedded.bytes.size() - 2) {
            EXPECT_WARNING(embedded.bytes[close_pos + 2] == 0x0D);
            EXPECT_WARNING(embedded.bytes[close_pos + 3] == 0x23);
            bool trailer_clean = true;
            for (std::size_t i = close_pos + 4; i < embedded.bytes.size() - 2; ++i) {
                if (embedded.bytes[i] == 0x0A || embedded.bytes[i] == 0x0D) {
                    trailer_clean = false;
                }
            }
            EXPECT_WARNING(trailer_clean);
        }

        const vBytes round_tripped = losslessProgressiveRoundTrip(embedded.bytes);
        EXPECT_WARNING(round_tripped == embedded.bytes);
    }

    // Large flat bottom exceeding JPEG's 32,767-block single-EOBRUN limit
    // (3000x4000 with bottom 1000 white rows = 46,875 trailing zero-AC blocks)
    // must embed cleanly without hitting a trailing-block walk cap.
    {
        const vBytes flat_bottom = makeLowEnergyBottomJpeg(3000, 4000, 0, 0, 1000, 88, true);
        const JpegTailEmbedResult fb_emb = embedRefinementTail(flat_bottom);
        EXPECT_WARNING(fb_emb.status == TailEmbedStatus::Ok);
        if (fb_emb.status == TailEmbedStatus::Ok) {
            EXPECT_WARNING(!inspectJpegFullDecode(fb_emb.bytes).hasUnsafeTailWarning());
            EXPECT_WARNING(losslessProgressiveRoundTrip(fb_emb.bytes) == fb_emb.bytes);
        }
    }

    // Gentle-gradient bottom (1200x900 with 300px smooth ±1-only bottom at Q=85
    // and Q=75) must succeed via fine-quantized ±1 promotion without exhausting
    // the 256-block cap, and remain a warning-free round-trip fixed point.
    for (const int q : {85, 75}) {
        const vBytes gentle = makeLowEnergyBottomJpeg(1200, 900, 300, 20, 0, q, false);
        const JpegTailEmbedResult g_emb = embedRefinementTail(gentle);
        EXPECT_WARNING(g_emb.status == TailEmbedStatus::Ok);
        if (g_emb.status == TailEmbedStatus::Ok) {
            EXPECT_WARNING(!inspectJpegFullDecode(g_emb.bytes).hasUnsafeTailWarning());
            EXPECT_WARNING(losslessProgressiveRoundTrip(g_emb.bytes) == g_emb.bytes);
        }
    }

    // Flat cover with zero AC energy has no |c| >= 2 coefficients to carry the tail.
    const vBytes solid = makeSolidJpeg(128);
    EXPECT_WARNING(embedRefinementTail(solid).status == TailEmbedStatus::Unsuitable);

    // Low-contrast and low-quality striped covers whose embedding would wipe out
    // extensive AC detail (AC == ±1 across ~99% of blocks) or exceed the per-block
    // pixel distortion limit must be rejected as Unsuitable rather than silently
    // degrading the image.
    for (const auto& [q, amp] : std::array<std::pair<int, int>, 8>{{
             {50, 2}, {25, 3}, {10, 8}, {5, 16}, {2, 36},
             {10, 32}, {5, 64}, {2, 110},
         }}) {
        const vBytes stripes = makeLowContrastStripesJpeg(q, amp);
        EXPECT_WARNING(embedRefinementTail(stripes).status == TailEmbedStatus::Unsuitable);
    }

    // Empty and oversized headers fail cleanly as fatal.
    EXPECT_WARNING(embedRefinementTail({}).status == TailEmbedStatus::FatalError);
    EXPECT_WARNING(embedRefinementTail(makeMinimalSofHeaderJpeg(8193, 400, 3)).status == TailEmbedStatus::FatalError);
    return failures;
}
