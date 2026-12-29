#include "jpeg_warning_check.h"

#include <csetjmp>
#include <cstddef>
#include <cstdio>
#include <jpeglib.h>
#include <limits>
#include <memory>
#include <type_traits>

namespace {
    constexpr int MAX_PROGRESSIVE_SCANS = 100;
    constexpr int MAX_JPEG_COMPONENTS = 4;
    constexpr long MAX_LIBJPEG_MEMORY_BYTES = 256L * 1024L * 1024L;

    struct JpegErrorManager {
        jpeg_error_mgr pub{};
        jpeg_progress_mgr progress{};
        jmp_buf jump{};
        JpegWarningSummary summary{};
    };

    static_assert(std::is_standard_layout_v<JpegErrorManager>);
    static_assert(offsetof(JpegErrorManager, pub) == 0);

    extern "C" void outputMessage(j_common_ptr) {}

    extern "C" void errorExit(j_common_ptr cinfo) {
        auto* manager = reinterpret_cast<JpegErrorManager*>(cinfo->err);
        manager->summary.fatal_error = true;
        longjmp(manager->jump, 1);
    }

    extern "C" void progressMonitor(j_common_ptr cinfo) {
        auto* decomp = reinterpret_cast<j_decompress_ptr>(cinfo);
        if (decomp->input_scan_number > MAX_PROGRESSIVE_SCANS) {
            cinfo->err->error_exit(cinfo);
        }
    }

    extern "C" void emitMessage(j_common_ptr cinfo, int msg_level) {
        if (msg_level < 0) {
            auto* manager = reinterpret_cast<JpegErrorManager*>(cinfo->err);
            manager->summary.has_warning = true;
        }
    }
    [[nodiscard]] JpegWarningSummary inspectJpegImpl(std::span<const Byte> jpg, bool full_pixel_decode) {
        if (jpg.empty() || jpg.size() > static_cast<std::size_t>(std::numeric_limits<unsigned long>::max())) {
            return JpegWarningSummary{ .fatal_error = true };
        }

        // libjpeg reports fatal errors with longjmp. Keep every object that is
        // mutated after setjmp in stable heap storage; otherwise those automatic
        // objects would have indeterminate values after longjmp.
        auto cinfo = std::make_unique<jpeg_decompress_struct>();
        auto manager = std::make_unique<JpegErrorManager>();
        volatile bool decompressor_created = false;

        cinfo->err = jpeg_std_error(&manager->pub);
        manager->pub.error_exit = errorExit;
        manager->pub.emit_message = emitMessage;
        manager->pub.output_message = outputMessage;

        if (setjmp(manager->jump) != 0) {
            if (decompressor_created) {
                jpeg_destroy_decompress(cinfo.get());
            }
            return manager->summary;
        }

        jpeg_create_decompress(cinfo.get());
        decompressor_created = true;
        cinfo->mem->max_memory_to_use = MAX_LIBJPEG_MEMORY_BYTES;

        manager->progress.progress_monitor = progressMonitor;
        cinfo->progress = &manager->progress;

        jpeg_mem_src(cinfo.get(), jpg.data(), static_cast<unsigned long>(jpg.size()));
        (void)jpeg_read_header(cinfo.get(), TRUE);
        if (cinfo->image_width == 0 || cinfo->image_height == 0 ||
            cinfo->image_width > static_cast<JDIMENSION>(MAX_COVER_IMAGE_DIMENSION) ||
            cinfo->image_height > static_cast<JDIMENSION>(MAX_COVER_IMAGE_DIMENSION) ||
            static_cast<std::size_t>(cinfo->image_width) * static_cast<std::size_t>(cinfo->image_height) > MAX_COVER_IMAGE_PIXELS ||
            cinfo->num_components <= 0 || cinfo->num_components > MAX_JPEG_COMPONENTS) {
            jpeg_destroy_decompress(cinfo.get());
            return JpegWarningSummary{ .fatal_error = true };
        }

        if (full_pixel_decode) {
            // Perform a complete scanline decode (Huffman, IDCT, upsampling,
            // and color conversion) for final output validation.
            (void)jpeg_start_decompress(cinfo.get());
            const auto out_components = static_cast<std::size_t>(cinfo->output_components);
            if (cinfo->output_width == 0 || cinfo->output_height == 0 ||
                out_components == 0 ||
                static_cast<std::size_t>(cinfo->output_width) >
                    static_cast<std::size_t>(std::numeric_limits<JDIMENSION>::max()) / out_components) {
                manager->summary.fatal_error = true;
                jpeg_destroy_decompress(cinfo.get());
                return manager->summary;
            }
            const auto row_stride = static_cast<JDIMENSION>(
                static_cast<std::size_t>(cinfo->output_width) * out_components);
            const JSAMPARRAY row_buf = cinfo->mem->alloc_sarray(
                reinterpret_cast<j_common_ptr>(cinfo.get()), JPOOL_IMAGE, row_stride, 1);
            while (cinfo->output_scanline < cinfo->output_height) {
                if (jpeg_read_scanlines(cinfo.get(), row_buf, 1) != 1) {
                    manager->summary.fatal_error = true;
                    jpeg_destroy_decompress(cinfo.get());
                    return manager->summary;
                }
            }
        } else {
            // Candidate screening: consume all Huffman scans and markers via
            // jpeg_read_coefficients without running IDCT or color conversion
            // on discarded pixels.
            if (jpeg_read_coefficients(cinfo.get()) == nullptr) {
                manager->summary.fatal_error = true;
                jpeg_destroy_decompress(cinfo.get());
                return manager->summary;
            }
        }

        if (jpeg_finish_decompress(cinfo.get()) == FALSE) {
            manager->summary.fatal_error = true;
        }
        jpeg_destroy_decompress(cinfo.get());

        return manager->summary;
    }
}

JpegWarningSummary inspectJpegWarnings(std::span<const Byte> jpg) {
    return inspectJpegImpl(jpg, /*full_pixel_decode=*/false);
}

JpegWarningSummary inspectJpegFullDecode(std::span<const Byte> jpg) {
    return inspectJpegImpl(jpg, /*full_pixel_decode=*/true);
}
