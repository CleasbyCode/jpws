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
        char error_text[JMSG_LENGTH_MAX]{};
    };

    static_assert(std::is_standard_layout_v<JpegErrorManager>);
    static_assert(offsetof(JpegErrorManager, pub) == 0);

    extern "C" void outputMessage(j_common_ptr) {}

    extern "C" void errorExit(j_common_ptr cinfo) {
        auto* manager = reinterpret_cast<JpegErrorManager*>(cinfo->err);
        manager->summary.fatal_error = true;
        (*cinfo->err->format_message)(cinfo, manager->error_text);
        longjmp(manager->jump, 1);
    }

    extern "C" void progressMonitor(j_common_ptr cinfo) {
        if (reinterpret_cast<j_decompress_ptr>(cinfo)->input_scan_number > MAX_PROGRESSIVE_SCANS) {
            cinfo->err->error_exit(cinfo);
        }
    }

    extern "C" void emitMessage(j_common_ptr cinfo, int msg_level) {
        if (msg_level < 0) {
            reinterpret_cast<JpegErrorManager*>(cinfo->err)->summary.has_warning = true;
        }
    }

    [[nodiscard]] JpegWarningSummary inspectJpegImpl(std::span<const Byte> jpg, bool full_pixel_decode) {
        if (jpg.empty() || jpg.size() > static_cast<std::size_t>(std::numeric_limits<unsigned long>::max())) {
            return JpegWarningSummary{ .fatal_error = true };
        }

        // Heap-allocate objects mutated after setjmp so longjmp never observes indeterminate locals.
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

        bool ok = cinfo->image_width > 0 && cinfo->image_height > 0 &&
                  cinfo->image_width <= static_cast<JDIMENSION>(MAX_COVER_IMAGE_DIMENSION) &&
                  cinfo->image_height <= static_cast<JDIMENSION>(MAX_COVER_IMAGE_DIMENSION) &&
                  static_cast<std::size_t>(cinfo->image_width) * static_cast<std::size_t>(cinfo->image_height) <= MAX_COVER_IMAGE_PIXELS &&
                  cinfo->num_components > 0 && cinfo->num_components <= MAX_JPEG_COMPONENTS;

        if (ok) {
            if (full_pixel_decode) {
                (void)jpeg_start_decompress(cinfo.get());
                const auto comps = static_cast<std::size_t>(cinfo->output_components);
                ok = cinfo->output_width > 0 && cinfo->output_height > 0 && comps > 0 &&
                     static_cast<std::size_t>(cinfo->output_width) <=
                         static_cast<std::size_t>(std::numeric_limits<JDIMENSION>::max()) / comps;
                if (ok) {
                    const auto stride = static_cast<JDIMENSION>(static_cast<std::size_t>(cinfo->output_width) * comps);
                    const JSAMPARRAY row = cinfo->mem->alloc_sarray(
                        reinterpret_cast<j_common_ptr>(cinfo.get()), JPOOL_IMAGE, stride, 1);
                    while (ok && cinfo->output_scanline < cinfo->output_height) {
                        ok = jpeg_read_scanlines(cinfo.get(), row, 1) == 1;
                    }
                }
            } else {
                ok = jpeg_read_coefficients(cinfo.get()) != nullptr;
            }
            if (ok) {
                ok = jpeg_finish_decompress(cinfo.get()) != FALSE;
            }
        }

        if (!ok) {
            manager->summary.fatal_error = true;
        }
        jpeg_destroy_decompress(cinfo.get());
        return manager->summary;
    }
}

JpegHeaderMetadata readJpegHeaderMetadata(std::span<const Byte> jpg) {
    if (jpg.empty() || jpg.size() > static_cast<std::size_t>(std::numeric_limits<unsigned long>::max())) {
        return JpegHeaderMetadata{ .ok = false, .error_message = "JPEG buffer size is unsupported." };
    }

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
        return JpegHeaderMetadata{
            .ok = false,
            .error_message = manager->error_text[0] != '\0' ? std::string(manager->error_text)
                                                            : std::string("Invalid JPEG header")
        };
    }

    jpeg_create_decompress(cinfo.get());
    decompressor_created = true;
    cinfo->mem->max_memory_to_use = MAX_LIBJPEG_MEMORY_BYTES;

    jpeg_mem_src(cinfo.get(), jpg.data(), static_cast<unsigned long>(jpg.size()));
    (void)jpeg_read_header(cinfo.get(), TRUE);

    if (cinfo->image_width == 0 || cinfo->image_height == 0 ||
        cinfo->image_width > static_cast<JDIMENSION>(std::numeric_limits<int>::max()) ||
        cinfo->image_height > static_cast<JDIMENSION>(std::numeric_limits<int>::max()) ||
        cinfo->num_components <= 0 || cinfo->num_components > MAX_JPEG_COMPONENTS ||
        cinfo->max_h_samp_factor <= 0 || cinfo->max_v_samp_factor <= 0) {
        jpeg_destroy_decompress(cinfo.get());
        return JpegHeaderMetadata{ .ok = false, .error_message = "Invalid JPEG header dimensions or components" };
    }

    JpegHeaderMetadata meta{};
    meta.ok = true;
    meta.width = static_cast<int>(cinfo->image_width);
    meta.height = static_cast<int>(cinfo->image_height);
    meta.num_components = cinfo->num_components;
    meta.max_h_samp_factor = cinfo->max_h_samp_factor;
    meta.max_v_samp_factor = cinfo->max_v_samp_factor;

    if (cinfo->jpeg_color_space == JCS_YCbCr) {
        meta.color_family = JpegColorFamily::YCbCr;
    } else if (cinfo->jpeg_color_space == JCS_GRAYSCALE) {
        meta.color_family = JpegColorFamily::Grayscale;
    } else {
        meta.color_family = JpegColorFamily::Unsupported;
    }

    if (meta.color_family == JpegColorFamily::Grayscale && cinfo->num_components == 1) {
        meta.has_standard_subsamp = true;
    } else if (meta.color_family == JpegColorFamily::YCbCr && cinfo->num_components == 3 &&
               cinfo->comp_info != nullptr) {
        const int h0 = cinfo->comp_info[0].h_samp_factor;
        const int v0 = cinfo->comp_info[0].v_samp_factor;
        const int h1 = cinfo->comp_info[1].h_samp_factor;
        const int v1 = cinfo->comp_info[1].v_samp_factor;
        const int h2 = cinfo->comp_info[2].h_samp_factor;
        const int v2 = cinfo->comp_info[2].v_samp_factor;
        if (h0 > 0 && h0 <= 4 && v0 > 0 && v0 <= 4 &&
            h1 > 0 && h1 <= 4 && v1 > 0 && v1 <= 4 &&
            h1 == h2 && v1 == v2 &&
            h0 * v0 + h1 * v1 + h2 * v2 <= 10) {
            const bool s444 = (h0 == h1 && v0 == v1);
            const bool s422 = (h0 == 2 && h1 == 1 && v0 == v1);
            const bool s420 = (h0 == 2 && h1 == 1 && v0 == 2 && v1 == 1);
            const bool s440 = (h0 == h1 && v0 == 2 && v1 == 1);
            const bool s411 = (h0 == 4 && h1 == 1 && v0 == v1);
            meta.has_standard_subsamp = s444 || s422 || s420 || s440 || s411;
            meta.is_411 = s411;
        }
    }

    jpeg_destroy_decompress(cinfo.get());
    return meta;
}

JpegWarningSummary inspectJpegWarnings(std::span<const Byte> jpg) {
    return inspectJpegImpl(jpg, false);
}

JpegWarningSummary inspectJpegFullDecode(std::span<const Byte> jpg) {
    return inspectJpegImpl(jpg, true);
}
