#include "jpeg_warning_check.h"

#include <algorithm>
#include <array>
#include <csetjmp>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <jpeglib.h>
#include <limits>
#include <memory>
#include <new>
#include <type_traits>
#include <vector>

namespace {
    constexpr int MAX_PROGRESSIVE_SCANS = 100;
    constexpr int MAX_JPEG_COMPONENTS = 4;
    constexpr long MAX_LIBJPEG_MEMORY_BYTES = 256L * 1024L * 1024L;
    constexpr std::size_t MIN_REFINEMENT_BITS = 48;
    constexpr std::size_t MIN_REQUIRED_REFINEMENT_BITS = 39;
    constexpr std::size_t MAX_REFINEMENT_MODIFIED_BLOCKS = 256;
    constexpr std::size_t MAX_REFINEMENT_MODIFIED_BLOCK_PCT = 5;
    constexpr std::size_t MAX_REFINEMENT_ZEROED_ONES = 512;
    constexpr int MAX_REFINEMENT_LOW_FREQ_QUANT = 16;
    constexpr int MAX_REFINEMENT_PROMOTE_QUANT = 6;
    constexpr int MAX_REFINEMENT_PROMOTED_PER_BLOCK = 8;
    constexpr int MAX_REFINEMENT_PIXEL_DIFF = 20;
    constexpr int MAX_REFINEMENT_PROMOTE_PIXEL_DIFF = 8;
    constexpr std::size_t JPEG_DEST_CHUNK_SIZE = 16384;
    constexpr std::array<Byte, 4> TAIL_EMBED_PAYLOAD{ 0x23, 0x3E, 0x0D, 0x23 }; // #>\r#

    constexpr std::array<std::array<std::int32_t, 8>, 8> IDCT_BASIS_Q14{{
        {  5793,   8035,   7568,   6811,   5793,   4551,   3135,   1598 },
        {  5793,   6811,   3135,  -1598,  -5793,  -8035,  -7568,  -4551 },
        {  5793,   4551,  -3135,  -8035,  -5793,   1598,   7568,   6811 },
        {  5793,   1598,  -7568,  -4551,   5793,   6811,  -3135,  -8035 },
        {  5793,  -1598,  -7568,   4551,   5793,  -6811,  -3135,   8035 },
        {  5793,  -4551,  -3135,   8035,  -5793,  -1598,   7568,  -6811 },
        {  5793,  -6811,   3135,   1598,  -5793,   8035,  -7568,   4551 },
        {  5793,  -8035,   7568,  -6811,   5793,  -4551,   3135,  -1598 },
    }};

    constexpr std::array<int, 64> JPEG_ZIGZAG_TO_NATURAL{
         0,  1,  8, 16,  9,  2,  3, 10,
        17, 24, 32, 25, 18, 11,  4,  5,
        12, 19, 26, 33, 40, 48, 41, 34,
        27, 20, 13,  6,  7, 14, 21, 28,
        35, 42, 49, 56, 57, 50, 43, 36,
        29, 22, 15, 23, 30, 37, 44, 51,
        58, 59, 52, 45, 38, 31, 39, 46,
        53, 60, 61, 54, 47, 55, 62, 63
    };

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
        meta.subsamp_label = "Grayscale";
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
            if (s444) meta.subsamp_label = "4:4:4";
            else if (s422) meta.subsamp_label = "4:2:2";
            else if (s420) meta.subsamp_label = "4:2:0";
            else if (s440) meta.subsamp_label = "4:4:0";
            else if (s411) meta.subsamp_label = "4:1:1";
        }
    }

    jpeg_destroy_decompress(cinfo.get());
    return meta;
}

JpegWarningSummary inspectJpegFullDecode(std::span<const Byte> jpg) {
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

namespace {
    struct RefinementBitLoc {
        JDIMENSION by = 0;
        JDIMENSION bx = 0;
        int nat_idx = 0;
    };

    struct ModifiedBlockSnapshot {
        JDIMENSION by = 0;
        JDIMENSION bx = 0;
        JCOEF orig[64]{};
    };

    struct VectorJpegDest {
        jpeg_destination_mgr pub{};
        vBytes* out = nullptr;
        JOCTET chunk[JPEG_DEST_CHUNK_SIZE]{};
    };

    static_assert(std::is_standard_layout_v<VectorJpegDest>);
    static_assert(offsetof(VectorJpegDest, pub) == 0);

    extern "C" void vectorDestInit(j_compress_ptr cinfo) {
        auto* dest = reinterpret_cast<VectorJpegDest*>(cinfo->dest);
        dest->out->clear();
        dest->pub.next_output_byte = dest->chunk;
        dest->pub.free_in_buffer = JPEG_DEST_CHUNK_SIZE;
    }

    extern "C" boolean vectorDestEmpty(j_compress_ptr cinfo) {
        auto* dest = reinterpret_cast<VectorJpegDest*>(cinfo->dest);
        bool ok = false;
        try {
            dest->out->insert(dest->out->end(), dest->chunk, dest->chunk + JPEG_DEST_CHUNK_SIZE);
            ok = true;
        } catch (...) {
            ok = false;
        }
        if (!ok) {
            cinfo->err->error_exit(reinterpret_cast<j_common_ptr>(cinfo));
            return FALSE;
        }
        dest->pub.next_output_byte = dest->chunk;
        dest->pub.free_in_buffer = JPEG_DEST_CHUNK_SIZE;
        return TRUE;
    }

    extern "C" void vectorDestTerm(j_compress_ptr cinfo) {
        auto* dest = reinterpret_cast<VectorJpegDest*>(cinfo->dest);
        const std::size_t used = JPEG_DEST_CHUNK_SIZE - dest->pub.free_in_buffer;
        if (used == 0) return;
        bool ok = false;
        try {
            dest->out->insert(dest->out->end(), dest->chunk, dest->chunk + used);
            ok = true;
        } catch (...) {
            ok = false;
        }
        if (!ok) {
            cinfo->err->error_exit(reinterpret_cast<j_common_ptr>(cinfo));
        }
    }

    [[nodiscard]] int maxBlockIdctDiff(const int (&delta)[64]) noexcept {
        std::int64_t tmp[8][8]{};
        for (std::size_t v = 0; v < 8; ++v) {
            for (std::size_t x = 0; x < 8; ++x) {
                std::int64_t sum = 0;
                for (std::size_t u = 0; u < 8; ++u) {
                    const int d = delta[v * 8 + u];
                    if (d != 0) sum += static_cast<std::int64_t>(d) * IDCT_BASIS_Q14[x][u];
                }
                tmp[v][x] = sum;
            }
        }
        std::int64_t max_abs = 0;
        for (std::size_t y = 0; y < 8; ++y) {
            for (std::size_t x = 0; x < 8; ++x) {
                std::int64_t sum = 0;
                for (std::size_t v = 0; v < 8; ++v) {
                    sum += tmp[v][x] * IDCT_BASIS_Q14[y][v];
                }
                const std::int64_t mag = sum < 0 ? -sum : sum;
                if (mag > max_abs) max_abs = mag;
            }
        }
        return static_cast<int>((max_abs + (1LL << 27)) >> 28);
    }

    struct RefinementEmbedState {
        jpeg_decompress_struct dinfo{};
        jpeg_compress_struct cinfo{};
        JpegErrorManager dman{};
        JpegErrorManager cman{};
        VectorJpegDest dest{};
        bool d_created = false;
        bool c_created = false;
        std::vector<RefinementBitLoc> locs;
        std::vector<ModifiedBlockSnapshot> mod_blocks;
        vBytes base0;
        vBytes base1;
        vBytes candidate;

        ~RefinementEmbedState() {
            if (c_created) jpeg_destroy_compress(&cinfo);
            if (d_created) jpeg_destroy_decompress(&dinfo);
        }
    };

    [[nodiscard]] bool writeProgressiveCoeffsTo(
        RefinementEmbedState& st, jvirt_barray_ptr* coeffs, vBytes& out) {
        out.clear();
        st.cman.summary = {};
        st.cman.error_text[0] = '\0';
        st.cinfo = {};
        st.cinfo.err = jpeg_std_error(&st.cman.pub);
        st.cman.pub.error_exit = errorExit;
        st.cman.pub.emit_message = emitMessage;
        st.cman.pub.output_message = outputMessage;

        if (setjmp(st.cman.jump) != 0) {
            if (st.c_created) {
                jpeg_destroy_compress(&st.cinfo);
                st.c_created = false;
            }
            out.clear();
            return false;
        }

        jpeg_create_compress(&st.cinfo);
        st.c_created = true;
        st.cinfo.mem->max_memory_to_use = MAX_LIBJPEG_MEMORY_BYTES;
        st.dest.pub.init_destination = vectorDestInit;
        st.dest.pub.empty_output_buffer = vectorDestEmpty;
        st.dest.pub.term_destination = vectorDestTerm;
        st.dest.out = &out;
        st.cinfo.dest = &st.dest.pub;

        jpeg_copy_critical_parameters(&st.dinfo, &st.cinfo);
        st.cinfo.optimize_coding = TRUE;
        jpeg_simple_progression(&st.cinfo);
        jpeg_write_coefficients(&st.cinfo, coeffs);
        jpeg_finish_compress(&st.cinfo);
        jpeg_destroy_compress(&st.cinfo);
        st.c_created = false;

        return !out.empty() && !st.cman.summary.hasUnsafeTailWarning();
    }

    [[nodiscard]] bool hasCloseBefore(std::span<const Byte> bytes, std::size_t limit) noexcept {
        const std::size_t end = std::min(limit, bytes.size() > 0 ? bytes.size() - 1 : 0);
        for (std::size_t i = 0; i < end; ++i) {
            if (bytes[i] == 0x23 && bytes[i + 1] == 0x3E) return true;
        }
        return false;
    }

    [[nodiscard]] bool hasForbiddenTrailerAfter(std::span<const Byte> bytes, std::size_t start) noexcept {
        for (std::size_t i = start; i < bytes.size(); ++i) {
            if (bytes[i] == 0x0A || bytes[i] == 0x0D) return true;
            if (i + 1 < bytes.size() && bytes[i] == 0x23 && bytes[i + 1] == 0x3E) return true;
        }
        return false;
    }
}

JpegTailEmbedResult embedRefinementTail(std::span<const Byte> jpg) {
    if (jpg.empty() || jpg.size() > static_cast<std::size_t>(std::numeric_limits<unsigned long>::max())) {
        return { .status = TailEmbedStatus::FatalError, .bytes = {} };
    }

    try {
        auto st = std::make_unique<RefinementEmbedState>();
        st->dinfo.err = jpeg_std_error(&st->dman.pub);
        st->dman.pub.error_exit = errorExit;
        st->dman.pub.emit_message = emitMessage;
        st->dman.pub.output_message = outputMessage;

        if (setjmp(st->dman.jump) != 0) {
            return { .status = TailEmbedStatus::FatalError, .bytes = {} };
        }

        jpeg_create_decompress(&st->dinfo);
        st->d_created = true;
        st->dinfo.mem->max_memory_to_use = MAX_LIBJPEG_MEMORY_BYTES;
        st->dman.progress.progress_monitor = progressMonitor;
        st->dinfo.progress = &st->dman.progress;

        jpeg_mem_src(&st->dinfo, jpg.data(), static_cast<unsigned long>(jpg.size()));
        (void)jpeg_read_header(&st->dinfo, TRUE);

        const bool header_ok =
            st->dinfo.image_width > 0 && st->dinfo.image_height > 0 &&
            st->dinfo.image_width <= static_cast<JDIMENSION>(MAX_COVER_IMAGE_DIMENSION) &&
            st->dinfo.image_height <= static_cast<JDIMENSION>(MAX_COVER_IMAGE_DIMENSION) &&
            static_cast<std::size_t>(st->dinfo.image_width) * static_cast<std::size_t>(st->dinfo.image_height) <= MAX_COVER_IMAGE_PIXELS &&
            (st->dinfo.num_components == 1 || st->dinfo.num_components == 3) &&
            st->dinfo.comp_info != nullptr;
        if (!header_ok) {
            return { .status = TailEmbedStatus::FatalError, .bytes = {} };
        }

        const int qno = st->dinfo.comp_info[0].quant_tbl_no;
        if (qno < 0 || qno >= NUM_QUANT_TBLS || st->dinfo.quant_tbl_ptrs[qno] == nullptr) {
            return { .status = TailEmbedStatus::FatalError, .bytes = {} };
        }
        const JQUANT_TBL* const qtbl = st->dinfo.quant_tbl_ptrs[qno];
        if (static_cast<int>(qtbl->quantval[1]) > MAX_REFINEMENT_LOW_FREQ_QUANT ||
            static_cast<int>(qtbl->quantval[8]) > MAX_REFINEMENT_LOW_FREQ_QUANT) {
            return { .status = TailEmbedStatus::Unsuitable, .bytes = {} };
        }

        jvirt_barray_ptr* const coeffs = jpeg_read_coefficients(&st->dinfo);
        if (coeffs == nullptr || st->dman.summary.hasUnsafeTailWarning()) {
            return { .status = TailEmbedStatus::FatalError, .bytes = {} };
        }

        const JDIMENSION wb = st->dinfo.comp_info[0].width_in_blocks;
        const JDIMENSION hb = st->dinfo.comp_info[0].height_in_blocks;
        if (wb == 0 || hb == 0) {
            return { .status = TailEmbedStatus::Unsuitable, .bytes = {} };
        }
        const std::size_t total_blocks = static_cast<std::size_t>(wb) * static_cast<std::size_t>(hb);
        const std::size_t max_mod_blocks = std::min(
            MAX_REFINEMENT_MODIFIED_BLOCKS,
            (total_blocks * MAX_REFINEMENT_MODIFIED_BLOCK_PCT) / 100);
        if (max_mod_blocks == 0) {
            return { .status = TailEmbedStatus::Unsuitable, .bytes = {} };
        }

        const auto restore_modified_blocks = [&]() {
            for (const ModifiedBlockSnapshot& snap : st->mod_blocks) {
                const JBLOCKARRAY row = (*st->dinfo.mem->access_virt_barray)(
                    reinterpret_cast<j_common_ptr>(&st->dinfo), coeffs[0], snap.by, 1, TRUE);
                std::memcpy(row[0][snap.bx], snap.orig, sizeof(snap.orig));
            }
            st->mod_blocks.clear();
            st->locs.clear();
        };

        const auto collect_refinement_locs = [&](bool promote_ones) -> bool {
            std::size_t zeroed_ones = 0;
            for (std::size_t step = 0; step < total_blocks; ++step) {
                const std::size_t b = total_blocks - 1 - step;
                const auto by = static_cast<JDIMENSION>(b / wb);
                const auto bx = static_cast<JDIMENSION>(b % wb);
                const JBLOCKARRAY row = (*st->dinfo.mem->access_virt_barray)(
                    reinterpret_cast<j_common_ptr>(&st->dinfo), coeffs[0], by, 1, TRUE);
                JCOEF* const blk = row[0][bx];

                bool block_touched = false;
                for (int k = 1; k < 64; ++k) {
                    if (blk[JPEG_ZIGZAG_TO_NATURAL[static_cast<std::size_t>(k)]] != 0) {
                        block_touched = true;
                        break;
                    }
                }
                if (!block_touched) continue;

                if (st->mod_blocks.size() >= max_mod_blocks) {
                    return false;
                }
                ModifiedBlockSnapshot snap{};
                snap.by = by;
                snap.bx = bx;
                std::memcpy(snap.orig, blk, sizeof(snap.orig));
                st->mod_blocks.push_back(snap);

                int promoted_in_block = 0;
                for (int k = 1; k < 64; ++k) {
                    const int nat = JPEG_ZIGZAG_TO_NATURAL[static_cast<std::size_t>(k)];
                    JCOEF& c = blk[nat];
                    if (c == 1 || c == -1) {
                        if (promote_ones &&
                            static_cast<int>(qtbl->quantval[static_cast<std::size_t>(nat)]) <= MAX_REFINEMENT_PROMOTE_QUANT &&
                            promoted_in_block < MAX_REFINEMENT_PROMOTED_PER_BLOCK) {
                            c = static_cast<JCOEF>((c > 0) ? 2 : -2);
                            ++promoted_in_block;
                        } else {
                            c = 0;
                            if (++zeroed_ones > MAX_REFINEMENT_ZEROED_ONES) {
                                return false;
                            }
                        }
                    }
                }
                for (int k = 63; k >= 1; --k) {
                    const int nat = JPEG_ZIGZAG_TO_NATURAL[static_cast<std::size_t>(k)];
                    const JCOEF c = blk[nat];
                    if (c >= 2 || c <= -2) {
                        st->locs.push_back(RefinementBitLoc{ by, bx, nat });
                    }
                }
                if (st->locs.size() >= MIN_REFINEMENT_BITS) break;
            }
            return st->locs.size() >= MIN_REQUIRED_REFINEMENT_BITS;
        };

        st->locs.reserve(MIN_REFINEMENT_BITS + 64);
        st->mod_blocks.reserve(std::min<std::size_t>(max_mod_blocks, 64));

        bool used_promotion = false;
        if (!collect_refinement_locs(false)) {
            restore_modified_blocks();
            if (static_cast<int>(qtbl->quantval[1]) <= MAX_REFINEMENT_PROMOTE_QUANT &&
                static_cast<int>(qtbl->quantval[8]) <= MAX_REFINEMENT_PROMOTE_QUANT &&
                collect_refinement_locs(true)) {
                used_promotion = true;
            } else {
                return { .status = TailEmbedStatus::Unsuitable, .bytes = {} };
            }
        }
        std::ranges::reverse(st->locs);

        const auto set_bit = [&](std::size_t idx, int bit) {
            const RefinementBitLoc& loc = st->locs[idx];
            const JBLOCKARRAY row = (*st->dinfo.mem->access_virt_barray)(
                reinterpret_cast<j_common_ptr>(&st->dinfo), coeffs[0], loc.by, 1, TRUE);
            JCOEF& c = row[0][loc.bx][loc.nat_idx];
            int mag = (c >= 0) ? static_cast<int>(c) : -static_cast<int>(c);
            mag = (mag & ~1) | (bit & 1);
            c = static_cast<JCOEF>((c >= 0) ? mag : -mag);
        };

        const auto exceeds_pixel_distortion = [&]() -> bool {
            for (const ModifiedBlockSnapshot& snap : st->mod_blocks) {
                const JBLOCKARRAY row = (*st->dinfo.mem->access_virt_barray)(
                    reinterpret_cast<j_common_ptr>(&st->dinfo), coeffs[0], snap.by, 1, FALSE);
                const JCOEF* const cur = row[0][snap.bx];
                int delta[64]{};
                std::int64_t orig_ac_energy = 0;
                std::int64_t delta_ac_energy = 0;
                bool any_diff = false;
                for (std::size_t nat = 1; nat < 64; ++nat) {
                    const auto qv = static_cast<std::int64_t>(qtbl->quantval[nat]);
                    const auto orig_deq = static_cast<std::int64_t>(snap.orig[nat]) * qv;
                    orig_ac_energy += orig_deq * orig_deq;
                    const int diff = static_cast<int>(cur[nat]) - static_cast<int>(snap.orig[nat]);
                    if (diff != 0) {
                        const auto d_deq = static_cast<std::int64_t>(diff) * qv;
                        delta[nat] = static_cast<int>(d_deq);
                        delta_ac_energy += d_deq * d_deq;
                        any_diff = true;
                    }
                }
                if (any_diff) {
                    const int block_diff = maxBlockIdctDiff(delta);
                    if (used_promotion) {
                        if (block_diff > MAX_REFINEMENT_PIXEL_DIFF ||
                            (block_diff > MAX_REFINEMENT_PROMOTE_PIXEL_DIFF && delta_ac_energy * 4 > orig_ac_energy)) {
                            return true;
                        }
                    } else if (block_diff > MAX_REFINEMENT_PIXEL_DIFF &&
                               delta_ac_energy * 4 > orig_ac_energy) {
                        return true;
                    }
                }
            }
            return false;
        };

        for (std::size_t i = 0; i < st->locs.size(); ++i) set_bit(i, 0);
        if (!writeProgressiveCoeffsTo(*st, coeffs, st->base0)) {
            return { .status = TailEmbedStatus::FatalError, .bytes = {} };
        }
        set_bit(0, 1);
        if (!writeProgressiveCoeffsTo(*st, coeffs, st->base1)) {
            return { .status = TailEmbedStatus::FatalError, .bytes = {} };
        }
        set_bit(0, 0);

        std::size_t diff_byte = 0;
        const std::size_t min_len = std::min(st->base0.size(), st->base1.size());
        while (diff_byte < min_len && st->base0[diff_byte] == st->base1[diff_byte]) ++diff_byte;
        if (diff_byte >= min_len) {
            return { .status = TailEmbedStatus::Unsuitable, .bytes = {} };
        }

        const Byte xor_mask = static_cast<Byte>(st->base0[diff_byte] ^ st->base1[diff_byte]);
        if (xor_mask == 0 || (xor_mask & static_cast<Byte>(xor_mask - 1)) != 0) {
            return { .status = TailEmbedStatus::Unsuitable, .bytes = {} };
        }
        int bit_in_byte = 0;
        while (bit_in_byte < 8 && ((xor_mask >> (7 - bit_in_byte)) & 1) == 0) ++bit_in_byte;
        const std::size_t align_skip = (bit_in_byte == 0) ? 0 : static_cast<std::size_t>(8 - bit_in_byte);
        const std::size_t base_payload_byte = diff_byte + (align_skip > 0 ? 1 : 0);

        bool saw_close_collision = false;
        for (std::size_t extra_bytes = 0; extra_bytes <= 1; ++extra_bytes) {
            const std::size_t start_bit = align_skip + extra_bytes * 8;
            if (start_bit + TAIL_EMBED_PAYLOAD.size() * 8 > st->locs.size()) break;

            for (std::size_t i = 0; i < st->locs.size(); ++i) set_bit(i, 0);
            if (align_skip > 0 && diff_byte > 0 &&
                st->base0[diff_byte - 1] == 0x23 && st->base0[diff_byte] == 0x3E) {
                set_bit(align_skip - 1, 1);
            }
            for (std::size_t b = 0; b < TAIL_EMBED_PAYLOAD.size(); ++b) {
                for (int k = 0; k < 8; ++k) {
                    set_bit(start_bit + b * 8 + static_cast<std::size_t>(k),
                            (TAIL_EMBED_PAYLOAD[b] >> (7 - k)) & 1);
                }
            }
            if (exceeds_pixel_distortion()) {
                continue;
            }
            if (!writeProgressiveCoeffsTo(*st, coeffs, st->candidate)) {
                return { .status = TailEmbedStatus::FatalError, .bytes = {} };
            }

            const std::size_t expected_pos = base_payload_byte + extra_bytes;
            const auto cand = std::span<const Byte>(st->candidate);
            if (cand.size() < expected_pos + TAIL_EMBED_PAYLOAD.size() + 2 ||
                cand[cand.size() - 2] != 0xFF || cand[cand.size() - 1] != 0xD9) {
                continue;
            }
            if (!std::ranges::equal(cand.subspan(expected_pos, TAIL_EMBED_PAYLOAD.size()), TAIL_EMBED_PAYLOAD)) {
                continue;
            }
            if (hasCloseBefore(cand, expected_pos)) {
                saw_close_collision = true;
                continue;
            }
            if (hasForbiddenTrailerAfter(cand, expected_pos + TAIL_EMBED_PAYLOAD.size())) {
                continue;
            }

            if (jpeg_finish_decompress(&st->dinfo) == FALSE || st->dman.summary.hasUnsafeTailWarning()) {
                return { .status = TailEmbedStatus::FatalError, .bytes = {} };
            }
            return { .status = TailEmbedStatus::Ok, .bytes = std::move(st->candidate) };
        }

        return {
            .status = saw_close_collision ? TailEmbedStatus::CommentCloseCollision : TailEmbedStatus::Unsuitable,
            .bytes = {}
        };
    } catch (const std::bad_alloc&) {
        return { .status = TailEmbedStatus::FatalError, .bytes = {} };
    }
}
