// Allocation-failure regression test for embedRefinementTail() (C++) and,
// when compiled with -DJPWS_TEST_CSHIM, jpws_embed_refinement_tail() (Rust C shim).
// Interposes global malloc/calloc/realloc/free via dlsym(RTLD_NEXT, ...) so
// allocations inside our code, libstdc++, and libjpeg.so are all exercised,
// verifying zero double-frees and zero leaks on OOM at every allocation point.

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <jpeglib.h>
#include <vector>

#ifdef JPWS_TEST_CSHIM
extern "C" {
    int jpws_embed_refinement_tail(const unsigned char* jpg, std::size_t jpg_size,
                                   unsigned char** out_buf, std::size_t* out_size);
    void jpws_free_buffer(void* ptr);
}
#else
#include "jpeg_warning_check.h"
#endif

namespace {
    using MallocFn  = void* (*)(std::size_t);
    using CallocFn  = void* (*)(std::size_t, std::size_t);
    using ReallocFn = void* (*)(void*, std::size_t);
    using FreeFn    = void  (*)(void*);

    MallocFn  g_real_malloc  = nullptr;
    CallocFn  g_real_calloc  = nullptr;
    ReallocFn g_real_realloc = nullptr;
    FreeFn    g_real_free    = nullptr;
    bool      g_init_done    = false;
    bool      g_in_init      = false;

    alignas(16) unsigned char g_boot_pool[8192];
    std::size_t g_boot_used = 0;

    bool isBootPtr(void* p) noexcept {
        const auto addr = reinterpret_cast<std::uintptr_t>(p);
        const auto base = reinterpret_cast<std::uintptr_t>(g_boot_pool);
        return addr >= base && addr < base + sizeof(g_boot_pool);
    }

    void* bootAlloc(std::size_t size) noexcept {
        const std::size_t aligned = (size + 15U) & ~std::size_t{15};
        if (aligned > sizeof(g_boot_pool) - g_boot_used) return nullptr;
        void* p = g_boot_pool + g_boot_used;
        g_boot_used += aligned;
        std::memset(p, 0, aligned);
        return p;
    }

    void initRealAllocators() noexcept {
        if (g_init_done) return;
        g_in_init = true;
        g_real_malloc  = reinterpret_cast<MallocFn>(dlsym(RTLD_NEXT, "malloc"));
        g_real_calloc  = reinterpret_cast<CallocFn>(dlsym(RTLD_NEXT, "calloc"));
        g_real_realloc = reinterpret_cast<ReallocFn>(dlsym(RTLD_NEXT, "realloc"));
        g_real_free    = reinterpret_cast<FreeFn>(dlsym(RTLD_NEXT, "free"));
        g_in_init = false;
        g_init_done = true;
    }

    constexpr std::size_t TRACK_CAP = 65536;
    static_assert((TRACK_CAP & (TRACK_CAP - 1)) == 0);

    enum SlotState : std::uint8_t { EMPTY = 0, LIVE = 1, FREED = 2 };

    struct TrackSlot {
        void* ptr = nullptr;
        SlotState state = EMPTY;
    };

    TrackSlot g_table[TRACK_CAP]{};
    bool g_tracking = false;
    int g_fail_countdown = -1;
    bool g_injected_failure = false;
    std::size_t g_live_allocs = 0;
    std::size_t g_double_frees = 0;
    std::size_t g_table_overflows = 0;

    std::size_t hashPtr(void* p) noexcept {
        auto v = reinterpret_cast<std::uintptr_t>(p);
        v ^= v >> 33;
        v *= 0xff51afd7ed558ccdULL;
        v ^= v >> 33;
        return static_cast<std::size_t>(v) & (TRACK_CAP - 1);
    }

    void resetTracker() noexcept {
        for (auto& slot : g_table) slot = {};
        g_live_allocs = 0;
        g_double_frees = 0;
        g_table_overflows = 0;
        g_injected_failure = false;
    }

    void recordAlloc(void* p) noexcept {
        if (!p) return;
        const std::size_t start = hashPtr(p);
        std::size_t first_freed = TRACK_CAP;
        for (std::size_t i = 0; i < TRACK_CAP; ++i) {
            const std::size_t idx = (start + i) & (TRACK_CAP - 1);
            if (g_table[idx].state == EMPTY) {
                const std::size_t dst = (first_freed != TRACK_CAP) ? first_freed : idx;
                g_table[dst].ptr = p;
                g_table[dst].state = LIVE;
                ++g_live_allocs;
                return;
            }
            if (g_table[idx].ptr == p) {
                g_table[idx].state = LIVE;
                ++g_live_allocs;
                return;
            }
            if (g_table[idx].state == FREED && first_freed == TRACK_CAP) {
                first_freed = idx;
            }
        }
        ++g_table_overflows;
    }

    void recordFree(void* p) noexcept {
        if (!p) return;
        const std::size_t start = hashPtr(p);
        for (std::size_t i = 0; i < TRACK_CAP; ++i) {
            const std::size_t idx = (start + i) & (TRACK_CAP - 1);
            if (g_table[idx].state == EMPTY) return; // allocated before tracking began
            if (g_table[idx].ptr == p) {
                if (g_table[idx].state == FREED) {
                    ++g_double_frees;
                } else {
                    g_table[idx].state = FREED;
                    --g_live_allocs;
                }
                return;
            }
        }
    }

    bool shouldFailNow() noexcept {
        if (!g_tracking || g_fail_countdown < 0) return false;
        if (g_fail_countdown == 0) {
            g_fail_countdown = -1;
            g_injected_failure = true;
            return true;
        }
        --g_fail_countdown;
        return false;
    }
}

extern "C" {
    void* malloc(std::size_t size) {
        if (!g_init_done) {
            if (g_in_init) return bootAlloc(size);
            initRealAllocators();
        }
        if (shouldFailNow()) return nullptr;
        void* p = g_real_malloc(size);
        if (g_tracking && p) recordAlloc(p);
        return p;
    }

    void* calloc(std::size_t nmemb, std::size_t size) {
        if (!g_init_done) {
            if (g_in_init) return bootAlloc(nmemb * size);
            initRealAllocators();
        }
        if (shouldFailNow()) return nullptr;
        void* p = g_real_calloc(nmemb, size);
        if (g_tracking && p) recordAlloc(p);
        return p;
    }

    void* realloc(void* ptr, std::size_t size) {
        if (!g_init_done) {
            if (g_in_init) return bootAlloc(size);
            initRealAllocators();
        }
        if (shouldFailNow()) return nullptr;
        if (!g_tracking) return g_real_realloc(ptr, size);
        if (ptr && size == 0) {
            recordFree(ptr);
            return g_real_realloc(ptr, size);
        }
        void* p = g_real_realloc(ptr, size);
        if (p) {
            if (ptr) recordFree(ptr);
            recordAlloc(p);
        }
        return p;
    }

    void free(void* ptr) {
        if (!ptr || isBootPtr(ptr)) return;
        if (!g_init_done) initRealAllocators();
        if (g_tracking) recordFree(ptr);
        g_real_free(ptr);
    }
}

namespace {
    // Build a 640x640 progressive JPEG whose encoded output is > 40 KiB (so the
    // destination buffer grows multiple times across 16 KiB chunks) and contains
    // no "#>" so baseline embedRefinementTail() returns Ok.
    std::vector<unsigned char> makeTexturedProgressiveJpeg() {
        constexpr JDIMENSION SIDE = 640;
        for (int quality = 92; quality >= 75; --quality) {
            jpeg_compress_struct cinfo{};
            jpeg_error_mgr jerr{};
            cinfo.err = jpeg_std_error(&jerr);
            jpeg_create_compress(&cinfo);

            unsigned char* encoded = nullptr;
            unsigned long encoded_size = 0;
            jpeg_mem_dest(&cinfo, &encoded, &encoded_size);

            cinfo.image_width = SIDE;
            cinfo.image_height = SIDE;
            cinfo.input_components = 3;
            cinfo.in_color_space = JCS_RGB;
            jpeg_set_defaults(&cinfo);
            for (int c = 0; c < cinfo.num_components; ++c) {
                cinfo.comp_info[c].h_samp_factor = 1;
                cinfo.comp_info[c].v_samp_factor = 1;
            }
            jpeg_set_quality(&cinfo, quality, TRUE);
            jpeg_simple_progression(&cinfo);
            jpeg_start_compress(&cinfo, TRUE);

            std::vector<JSAMPLE> row(static_cast<std::size_t>(SIDE) * 3);
            while (cinfo.next_scanline < cinfo.image_height) {
                const std::size_t y = cinfo.next_scanline;
                for (std::size_t x = 0; x < SIDE; ++x) {
                    row[x * 3 + 0] = static_cast<JSAMPLE>((x * 255 / SIDE + ((x / 8 + y / 8) % 2) * 18) & 255);
                    row[x * 3 + 1] = static_cast<JSAMPLE>((y * 255 / SIDE + ((x / 16) % 2) * 14) & 255);
                    row[x * 3 + 2] = static_cast<JSAMPLE>(((x + y) * 127 / SIDE + ((y / 12) % 2) * 16) & 255);
                }
                JSAMPROW row_ptr = row.data();
                (void)jpeg_write_scanlines(&cinfo, &row_ptr, 1);
            }

            jpeg_finish_compress(&cinfo);
            std::vector<unsigned char> result(encoded, encoded + encoded_size);
            jpeg_destroy_compress(&cinfo);
            std::free(encoded);

            if (result.size() < 40000) continue;
#ifdef JPWS_TEST_CSHIM
            unsigned char* probe = nullptr;
            std::size_t probe_sz = 0;
            const int rc = jpws_embed_refinement_tail(result.data(), result.size(), &probe, &probe_sz);
            jpws_free_buffer(probe);
            if (rc == 0) return result;
#else
            if (embedRefinementTail(result).status == TailEmbedStatus::Ok) return result;
#endif
        }
        return {};
    }

    // Build a 640x640 progressive JPEG with a 160px gentle gradient bottom
    // so Strategy 1 hits the 256-block cap and restores before Strategy 2
    // promotes fine-quantized ±1 coefficients, exercising both paths under OOM.
    std::vector<unsigned char> makeGentleBottomProgressiveJpeg() {
        constexpr JDIMENSION SIDE = 640;
        for (int quality = 85; quality >= 75; --quality) {
            jpeg_compress_struct cinfo{};
            jpeg_error_mgr jerr{};
            cinfo.err = jpeg_std_error(&jerr);
            jpeg_create_compress(&cinfo);

            unsigned char* encoded = nullptr;
            unsigned long encoded_size = 0;
            jpeg_mem_dest(&cinfo, &encoded, &encoded_size);

            cinfo.image_width = SIDE;
            cinfo.image_height = SIDE;
            cinfo.input_components = 3;
            cinfo.in_color_space = JCS_RGB;
            jpeg_set_defaults(&cinfo);
            for (int c = 0; c < cinfo.num_components; ++c) {
                cinfo.comp_info[c].h_samp_factor = 1;
                cinfo.comp_info[c].v_samp_factor = 1;
            }
            jpeg_set_quality(&cinfo, quality, TRUE);
            jpeg_simple_progression(&cinfo);
            jpeg_start_compress(&cinfo, TRUE);

            std::vector<JSAMPLE> row(static_cast<std::size_t>(SIDE) * 3);
            while (cinfo.next_scanline < cinfo.image_height) {
                const std::size_t y = cinfo.next_scanline;
                if (y >= SIDE - 160) {
                    const int v = 200 + static_cast<int>(((y - (SIDE - 160)) * 20 + 79) / 159);
                    std::fill(row.begin(), row.end(), static_cast<JSAMPLE>(v));
                } else {
                    for (std::size_t x = 0; x < SIDE; ++x) {
                        row[x * 3 + 0] = static_cast<JSAMPLE>((x * 255 / SIDE + ((x / 8 + y / 8) % 2) * 18) & 255);
                        row[x * 3 + 1] = static_cast<JSAMPLE>((y * 255 / SIDE + ((x / 16) % 2) * 14) & 255);
                        row[x * 3 + 2] = static_cast<JSAMPLE>(((x + y) * 127 / SIDE + ((y / 12) % 2) * 16) & 255);
                    }
                }
                JSAMPROW row_ptr = row.data();
                (void)jpeg_write_scanlines(&cinfo, &row_ptr, 1);
            }

            jpeg_finish_compress(&cinfo);
            std::vector<unsigned char> result(encoded, encoded + encoded_size);
            jpeg_destroy_compress(&cinfo);
            std::free(encoded);

            if (result.size() < 20000) continue;
#ifdef JPWS_TEST_CSHIM
            unsigned char* probe = nullptr;
            std::size_t probe_sz = 0;
            const int rc = jpws_embed_refinement_tail(result.data(), result.size(), &probe, &probe_sz);
            jpws_free_buffer(probe);
            if (rc == 0) return result;
#else
            if (embedRefinementTail(result).status == TailEmbedStatus::Ok) return result;
#endif
        }
        return {};
    }

    int runOomSweep(const std::vector<unsigned char>& cover, int& injected_cases, int& fatal_cases) {
        int failures = 0;
        constexpr int MAX_ALLOC_POINTS = 1000;

        for (int fail_at = 0; fail_at < MAX_ALLOC_POINTS; ++fail_at) {
            resetTracker();
            g_fail_countdown = fail_at;
            g_tracking = true;

#ifdef JPWS_TEST_CSHIM
            unsigned char* out_buf = nullptr;
            std::size_t out_size = 0;
            const int rc = jpws_embed_refinement_tail(cover.data(), cover.size(), &out_buf, &out_size);
            const bool ok = (rc == 0);
            const bool fatal = (rc == 3);
            jpws_free_buffer(out_buf);
#else
            bool ok = false;
            bool fatal = false;
            {
                const JpegTailEmbedResult res = embedRefinementTail(cover);
                ok = (res.status == TailEmbedStatus::Ok);
                fatal = (res.status == TailEmbedStatus::FatalError);
            }
#endif

            g_tracking = false;
            g_fail_countdown = -1;

            if (g_table_overflows != 0) {
                std::fprintf(stderr, "FAIL fail_at=%d: tracker table overflowed\n", fail_at);
                ++failures;
                break;
            }
            if (g_double_frees != 0) {
                std::fprintf(stderr, "FAIL fail_at=%d: detected %zu double-free(s)\n", fail_at, g_double_frees);
                ++failures;
            }
            if (g_live_allocs != 0) {
                std::fprintf(stderr, "FAIL fail_at=%d: detected %zu leaked allocation(s)\n", fail_at, g_live_allocs);
                ++failures;
            }

            if (g_injected_failure) {
                ++injected_cases;
                if (fatal) {
                    ++fatal_cases;
                } else if (!ok) {
                    // libjpeg's memory manager may gracefully recover from a single slab
                    // allocation failure by shrinking its chunk request and still succeed (Ok),
                    // but it must never misclassify OOM as Unsuitable or CommentCloseCollision.
                    std::fprintf(stderr, "FAIL fail_at=%d: injected OOM returned neither FatalError nor Ok\n", fail_at);
                    ++failures;
                }
            } else {
                if (!ok) {
                    std::fprintf(stderr, "FAIL fail_at=%d: baseline embed unexpectedly failed\n", fail_at);
                    ++failures;
                }
                break;
            }
        }
        return failures;
    }
}

int main() {
    initRealAllocators();
    const std::vector<unsigned char> cover = makeTexturedProgressiveJpeg();
    if (cover.size() < 40000) {
        std::fprintf(stderr, "Expected valid cover > 40 KiB to force destination growth, got %zu\n", cover.size());
        return 1;
    }
    const std::vector<unsigned char> gentle = makeGentleBottomProgressiveJpeg();
    if (gentle.size() < 20000) {
        std::fprintf(stderr, "Expected valid gentle-bottom cover > 20 KiB, got %zu\n", gentle.size());
        return 1;
    }

    int injected_cases = 0;
    int fatal_cases = 0;
    int failures = runOomSweep(cover, injected_cases, fatal_cases);
    failures += runOomSweep(gentle, injected_cases, fatal_cases);

    if (injected_cases < 50 || fatal_cases < 20) {
        std::fprintf(stderr, "FAIL: expected >= 50 injected OOM points and >= 20 fatal paths, saw %d/%d\n",
                     injected_cases, fatal_cases);
        ++failures;
    }

#ifdef JPWS_TEST_CSHIM
    const char* label = "Rust C-shim";
#else
    const char* label = "C++";
#endif
    std::printf("%s OOM embed tests (%d injected points, %d fatal): %d failure(s).\n",
                label, injected_cases, fatal_cases, failures);
    return failures == 0 ? 0 : 1;
}
