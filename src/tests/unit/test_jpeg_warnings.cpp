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

    // Minimal valid SOI + SOF0 + SOS + EOI header to test dimension/component
    // bounds in inspectJpegWarnings before jpeg_read_coefficients allocates.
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
}

int runJpegWarningTests() {
    failures = 0;
    const vBytes original = makeGradientJpeg();
    EXPECT_WARNING(!inspectJpegWarnings(original).hasUnsafeTailWarning());

    // This scan is clean before replacing the ten bytes immediately before
    // EOI. The patch produces JWRN_HIT_MARKER ("premature end of data
    // segment"), which used to be discarded by the warning inspector.
    vBytes patched = original;
    constexpr std::array<Byte, 10> DEFAULT_TAIL{
        0x9E, 0x23, 0x3E, 0x0D, 0x23, 0x00, 0x00, 0x20, 0x20, 0x00
    };
    std::copy(DEFAULT_TAIL.begin(), DEFAULT_TAIL.end(), patched.end() - 12);
    const JpegWarningSummary patched_summary = inspectJpegWarnings(patched);
    EXPECT_WARNING(!patched_summary.fatal_error);
    EXPECT_WARNING(patched_summary.has_warning);
    EXPECT_WARNING(patched_summary.hasUnsafeTailWarning());

    // Missing the actual EOI marker also sets the warning flag.
    vBytes truncated = original;
    truncated.resize(truncated.size() - 2);
    const JpegWarningSummary truncated_summary = inspectJpegWarnings(truncated);
    EXPECT_WARNING(truncated_summary.has_warning);
    EXPECT_WARNING(truncated_summary.hasUnsafeTailWarning());

    // Oversized headers must be rejected immediately as fatal before
    // jpeg_read_coefficients or jpeg_start_decompress allocates memory.
    EXPECT_WARNING(inspectJpegWarnings(makeMinimalSofHeaderJpeg(65535, 65535, 3)).fatal_error);
    EXPECT_WARNING(inspectJpegWarnings(makeMinimalSofHeaderJpeg(8193, 400, 3)).fatal_error);
    EXPECT_WARNING(inspectJpegWarnings(makeMinimalSofHeaderJpeg(5001, 5000, 3)).fatal_error);
    EXPECT_WARNING(inspectJpegWarnings(makeMinimalSofHeaderJpeg(400, 400, 5)).fatal_error);

    // Full scanline pixel decode (final output validation) must match on clean,
    // warning-bearing, truncated, empty, and oversized inputs.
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
    return failures;
}
