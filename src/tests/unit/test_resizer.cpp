// Standalone pixel-level regression suite for the trimmed stb_image_resize2.h.
// Exercises all retained horizontal/vertical gather kernels, rational polyphase
// sharing, L2 column slicing, sRGB lookup/tail paths, padded/negative strides,
// arena reuse, OOM cleanup, and error guards against upstream v2.50 digests.

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {
    struct AllocTracker {
        void* arena_buf = nullptr;
        std::size_t arena_cap = 0;
        bool arena_in_use = false;
        bool use_arena = false;
        int fail_on_call = 0; // 1-based allocation index to fail, 0 = never fail
        int call_count = 0;
        int outstanding_heap = 0;
    };

    AllocTracker g_alloc{};

    void* testStbirMalloc(std::size_t size, void* user_data) {
        AllocTracker* t = user_data ? static_cast<AllocTracker*>(user_data) : &g_alloc;
        ++t->call_count;
        if (t->fail_on_call > 0 && t->call_count == t->fail_on_call) {
            return nullptr;
        }
        const std::size_t req = (size == 0) ? 1u : size;
        if (t->use_arena && !t->arena_in_use) {
            if (req > t->arena_cap) {
                void* grown = std::realloc(t->arena_buf, req);
                if (!grown) {
                    return nullptr;
                }
                t->arena_buf = grown;
                t->arena_cap = req;
            }
            t->arena_in_use = true;
            return t->arena_buf;
        }
        void* p = std::malloc(req);
        if (p) {
            ++t->outstanding_heap;
        }
        return p;
    }

    void testStbirFree(void* ptr, void* user_data) {
        if (!ptr) {
            return;
        }
        AllocTracker* t = user_data ? static_cast<AllocTracker*>(user_data) : &g_alloc;
        if (t->use_arena && ptr == t->arena_buf) {
            t->arena_in_use = false;
            return;
        }
        --t->outstanding_heap;
        std::free(ptr);
    }
}

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC push_options
#endif
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#define STB_IMAGE_RESIZE_STATIC
#if defined(__GNUC__) || defined(__clang__)
#define STBIR_ASSERT(x) ((x) ? (void)0 : __builtin_trap())
#else
#define STBIR_ASSERT(x) ((x) ? (void)0 : std::abort())
#endif
#define STBIR_MALLOC(size, user_data) testStbirMalloc((size), (user_data))
#define STBIR_FREE(ptr, user_data)    testStbirFree((ptr), (user_data))
#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include "stb_image/include/stb_image_resize2.h"
#pragma GCC diagnostic pop
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC pop_options
#endif

namespace {
    int g_failures = 0;

    void check(bool cond, const char* expr, int line) {
        if (!cond) {
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, line, expr);
            ++g_failures;
        }
    }

#define RESIZER_EXPECT(cond) check(static_cast<bool>(cond), #cond, __LINE__)

    std::uint64_t fnv1a64(const std::vector<std::uint8_t>& buf) {
        std::uint64_t h = 14695981039346656037ULL;
        for (const std::uint8_t b : buf) {
            h ^= b;
            h *= 1099511628211ULL;
        }
        return h;
    }

    std::vector<std::uint8_t> makePattern(int w, int h, std::uint32_t seed) {
        std::vector<std::uint8_t> buf(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 3u);
        if (seed == 1u) {
            for (int y = 0; y < h; ++y) {
                for (int x = 0; x < w; ++x) {
                    const std::size_t idx =
                        (static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                         static_cast<std::size_t>(x)) * 3u;
                    const bool hi = ((x ^ y) & 1) != 0;
                    buf[idx + 0] = hi ? 255u : 0u;
                    buf[idx + 1] = ((x + y) % 3 == 0) ? 254u : (((x + y) % 3 == 1) ? 1u : 128u);
                    buf[idx + 2] = static_cast<std::uint8_t>((x * 29 + y * 53) & 255);
                }
            }
            return buf;
        }
        std::uint32_t s = seed;
        for (std::uint8_t& b : buf) {
            s = s * 1664525u + 1013904223u;
            b = static_cast<std::uint8_t>(s >> 24);
        }
        return buf;
    }

    struct DigestCase {
        const char* name;
        int iw, ih, ow, oh;
        std::uint32_t seed;
        std::uint64_t expected_v250_fnv1a;
        std::uint64_t expected_v250_fma_fnv1a;
    };

    // Exact 64-bit FNV-1a digests generated from untrimmed upstream stb_image_resize2 v2.50
    // for the strict downscale contract (1 <= output < input <= 8192). Verified across SSE2,
    // scalar, non-FMA AVX2, and AVX2+FMA; exercises all reachable horizontal kernels (2..17,
    // mod0..3, period-1 8/11/16), shared_period > 1, all reachable vertical kernels (vg_2..8
    // and vg_1_cont..8_cont), L2 column slicing, and both H-first and V-first resize orders.
    constexpr DigestCase kReferenceCases[] = {
        { "tail_w1_extremes",            7,    5,    1,    3, 0x0001u, 0xc5ffcf0e09268fe4ULL, 0xc5ffcf0e09268fe4ULL },
        { "tail_w2_extremes",            9,    7,    2,    5, 0x0001u, 0x042519297abb5495ULL, 0x042519297abb5495ULL },
        { "tail_w3_extremes",           11,    9,    3,    7, 0x0001u, 0x78a784d542a0760dULL, 0x78a784d542a0760dULL },
        { "tail_w5_extremes",           13,   11,    5,    7, 0x0001u, 0xa7c35361b92fe795ULL, 0xa7c35361b92fe795ULL },
        { "tail_w7_extremes",           19,   13,    7,    9, 0x0001u, 0x0e05b83d74daca1cULL, 0x0e05b83d74daca1cULL },
        { "tail_w17_extremes",          35,   19,   17,   13, 0x0001u, 0xdb70932ca88c5cefULL, 0xdb70932ca88c5cefULL },
        { "tail_w21_extremes",          43,   23,   21,   17, 0x0001u, 0xc8620db8a2e2fee2ULL, 0xc8620db8a2e2fee2ULL },
        { "period1_2to1",              128,   48,   64,   24, 0x0301u, 0xb98df4a88f03a57cULL, 0xb98df4a88f03a57cULL },
        { "period1_3to1",              150,   45,   50,   15, 0x0302u, 0xcc88b4712ee928c4ULL, 0xcc88b4712ee928c4ULL },
        { "period1_4to1",              200,   40,   50,   10, 0x0303u, 0xf89d7f88dbe2f680ULL, 0xf89d7f88dbe2f680ULL },
        { "period1_5to1",              250,   50,   50,   10, 0x0304u, 0x2318ce5cc253b3c5ULL, 0x2318ce5cc253b3c5ULL },
        { "rational_3to2_shared",      540,   24,  360,   16, 0x0305u, 0x5ca514bc712d2a2cULL, 0x5ca514bc712d2a2cULL },
        { "rational_5to3_shared",      600,   25,  360,   15, 0x0306u, 0xf24d689465013c39ULL, 0xf24d689465013c39ULL },
        { "coprime_193x127_to_131x89", 193,  127,  131,   89, 0x0401u, 0xda66fb76448b719bULL, 0xda66fb76448b719bULL },
        { "jpws_1px_shrink_512_511",   512,   32,  511,   31, 0x0402u, 0xe4b2b315d9668814ULL, 0xe4b2b315d9668814ULL },
        { "htaps_2_down",                2,    3,    1,    2, 0x0512u, 0x7f1d01d31662fa0eULL, 0x7f1d01d31662fa0eULL },
        { "htaps_3_down",                3,    4,    2,    3, 0x0513u, 0x5b5da2c52c05bb57ULL, 0x5b5da2c52c05bb57ULL },
        { "htaps_4_down",                4,    5,    3,    4, 0x0514u, 0xfdfbcc07d536bc54ULL, 0xfdfbcc07d536bc54ULL },
        { "htaps_5",                    37,   11,   31,    9, 0x0515u, 0x86470507af28258cULL, 0x86470507af28258cULL },
        { "htaps_6",                    45,   11,   31,    9, 0x0516u, 0xdef1fc05fa3e6e7dULL, 0xdef1fc05fa3e6e7dULL },
        { "htaps_7",                    51,   11,   31,    9, 0x0517u, 0xdd455b2ec88866e2ULL, 0xdd455b2ec88866e2ULL },
        { "htaps_8",                    61,   11,   31,    9, 0x0518u, 0x6949cf705515685cULL, 0x6949cf705515685cULL },
        { "htaps_9",                    67,   11,   31,    9, 0x0519u, 0xd1d4d1cf70bbdee8ULL, 0xd1d4d1cf70bbdee8ULL },
        { "htaps_10",                   75,   11,   31,    9, 0x051au, 0xfa9d80f8d0a21525ULL, 0xfa9d80f8d0a21525ULL },
        { "htaps_11",                   83,   11,   31,    9, 0x051bu, 0xa9cd873f69e17729ULL, 0xa9cd873f69e17729ULL },
        { "htaps_12",                   91,   11,   31,    9, 0x051cu, 0x4fc1d17b2c18727aULL, 0x4fc1d17b2c18727aULL },
        { "htaps_13",                   97,   11,   31,    9, 0x051du, 0x7ab49a2a72477a6cULL, 0x7ab49a2a72477a6cULL },
        { "htaps_14",                  105,   11,   31,    9, 0x051eu, 0x350271c09afe67bdULL, 0x350271c09afe67bdULL },
        { "htaps_15",                  113,   11,   31,    9, 0x051fu, 0xf41e2a5d5ab1528eULL, 0xf41e2a5d5ab1528eULL },
        { "htaps_16",                  121,   11,   31,    9, 0x0520u, 0x3b09e910e4df27ceULL, 0x3b09e910e4df27ceULL },
        { "htaps_17",                  129,   11,   31,    9, 0x0521u, 0x2edcdff8bf20fa70ULL, 0x2edcdff8bf20fa70ULL },
        { "htaps_21_mod1",             257,   16,   50,   15, 0x0502u, 0xde463d96bd3c5f84ULL, 0xde463d96bd3c5f84ULL },
        { "htaps_22_mod2",             275,   16,   50,   15, 0x0503u, 0x745544ab111157afULL, 0x745544ab111157afULL },
        { "htaps_23_mod3",             287,   16,   50,   15, 0x0504u, 0xf9adcbe6f0d3f8e6ULL, 0xf9adcbe6f0d3f8e6ULL },
        { "htaps_24_mod0",             300,   16,   50,   15, 0x0505u, 0xb8c4dee056bfd6ccULL, 0xb8c4dee056bfd6ccULL },
        { "vg2_down",                    3,    2,    2,    1, 0x0600u, 0x65fed67f86810d6eULL, 0x65fed67f86810d6eULL },
        { "vgather_multibatch_16to1",   48,  320,   45,   20, 0x0601u, 0x231210c35b019d51ULL, 0x231210c35b019d51ULL },
        { "vgather_multibatch_9taps",   64,  113,   60,   51, 0x0602u, 0x076d89e161291cbaULL, 0x076d89e161291cbaULL },
        { "vgather_cont5_13taps",       24,  161,   23,   50, 0x0603u, 0x91e289b9ab44d7e8ULL, 0x91e289b9ab44d7e8ULL },
        { "vgather_cont7_15taps",       24,  187,   23,   50, 0x0604u, 0x701db18401326b72ULL, 0x701db18401326b72ULL },
        { "l2_column_slicing",        2400,   48, 1201,   12, 0x0701u, 0x18ead1816b79e8caULL, 0x18ead1816b79e8caULL },
        { "jpws_max_ratio_20x",        820,  410,   40,   20, 0x0801u, 0x7b6cc686ce0ee012ULL, 0x7b6cc686ce0ee012ULL },
        // Sensitive to vertical_first vs horizontal_first resize ordering, plus sampler-match edges.
        { "jpws_order_800x600_760x570", 800, 600,  760,  570, 0x0901u, 0xfefdd4819c34e00eULL, 0x9d6c5ff128f6f2f9ULL },
        { "hfirst_order_618x60_263x59", 618,  60,  263,   59, 0x0943u, 0x4f92f25ddfb27347ULL, 0x4f92f25ddfb27347ULL },
        { "nearly_square_79x78_to_24x24", 79, 78,   24,   24, 0x0903u, 0xb2b92f3f64e4d45cULL, 0xb2b92f3f64e4d45cULL },
        { "square_41x41_to_20x19",       41,  41,   20,   19, 0x0904u, 0xcb01f20bf86bf8caULL, 0xcb01f20bf86bf8caULL },
    };

    void testReferenceDigestsAndArenaReuse() {
        g_alloc.use_arena = true;
        g_alloc.fail_on_call = 0;

        for (const DigestCase& c : kReferenceCases) {
            const auto in = makePattern(c.iw, c.ih, c.seed);
            std::vector<std::uint8_t> out(
                static_cast<std::size_t>(c.ow) * static_cast<std::size_t>(c.oh) * 3u, 0xCCu);

            STBIR_RESIZE r{};
            stbir_resize_init(&r, in.data(), c.iw, c.ih, 0, out.data(), c.ow, c.oh, 0,
                              STBIR_RGB, STBIR_TYPE_UINT8_SRGB);
            stbir_set_user_data(&r, &g_alloc);
            const int ok = stbir_resize_extended(&r);
            RESIZER_EXPECT(ok == 1);
            RESIZER_EXPECT(!g_alloc.arena_in_use);
            RESIZER_EXPECT(g_alloc.outstanding_heap == 0);

            if (c.iw == c.ow && c.ih == c.oh) {
                RESIZER_EXPECT(out == in);
            }
#ifdef STBIR_USE_FMA
            const std::uint64_t expected_digest = c.expected_v250_fma_fnv1a;
#else
            const std::uint64_t expected_digest = c.expected_v250_fnv1a;
#endif
            const std::uint64_t digest = fnv1a64(out);
            if (digest != expected_digest) {
                std::fprintf(stderr, "FAIL digest mismatch on %s: got 0x%016llx, expected 0x%016llx\n",
                             c.name,
                             static_cast<unsigned long long>(digest),
                             static_cast<unsigned long long>(expected_digest));
                ++g_failures;
            }
        }

        std::free(g_alloc.arena_buf);
        g_alloc.arena_buf = nullptr;
        g_alloc.arena_cap = 0;
        g_alloc.use_arena = false;
    }

    void testPaddedAndNegativeStridesFor(int iw, int ih, int ow, int oh) {
        const auto packed_in = makePattern(iw, ih, 0x999u);
        std::vector<std::uint8_t> packed_out(
            static_cast<std::size_t>(ow) * static_cast<std::size_t>(oh) * 3u, 0xEEu);

        STBIR_RESIZE r_packed{};
        stbir_resize_init(&r_packed, packed_in.data(), iw, ih, 0, packed_out.data(), ow, oh, 0,
                          STBIR_RGB, STBIR_TYPE_UINT8_SRGB);
        stbir_set_user_data(&r_packed, &g_alloc);
        RESIZER_EXPECT(stbir_resize_extended(&r_packed) == 1);

        // Positive padded strides with canary bytes in the row padding and minimal final row.
        const std::size_t in_row_bytes = static_cast<std::size_t>(iw) * 3u;
        const std::size_t out_row_bytes = static_cast<std::size_t>(ow) * 3u;
        const std::size_t in_pad = 11u;
        const std::size_t out_pad = 13u;
        const std::size_t in_stride = in_row_bytes + in_pad;
        const std::size_t out_stride = out_row_bytes + out_pad;

        // Allocate minimally sized buffers (no trailing pad after the final row)
        // to stress out-of-bounds pointer arithmetic on the final row.
        const std::size_t padded_in_size =
            static_cast<std::size_t>(ih - 1) * in_stride + in_row_bytes;
        const std::size_t padded_out_size =
            static_cast<std::size_t>(oh - 1) * out_stride + out_row_bytes;
        std::vector<std::uint8_t> padded_in(padded_in_size, 0xA5u);
        std::vector<std::uint8_t> padded_out(padded_out_size, 0x5Au);

        for (int y = 0; y < ih; ++y) {
            std::memcpy(padded_in.data() + static_cast<std::size_t>(y) * in_stride,
                        packed_in.data() + static_cast<std::size_t>(y) * in_row_bytes,
                        in_row_bytes);
        }

        STBIR_RESIZE r_pad{};
        stbir_resize_init(&r_pad,
                          padded_in.data(), iw, ih, static_cast<stbir_int64>(in_stride),
                          padded_out.data(), ow, oh, static_cast<stbir_int64>(out_stride),
                          STBIR_RGB, STBIR_TYPE_UINT8_SRGB);
        stbir_set_user_data(&r_pad, &g_alloc);
        RESIZER_EXPECT(stbir_resize_extended(&r_pad) == 1);

        for (int y = 0; y < oh; ++y) {
            const std::uint8_t* actual_row =
                padded_out.data() + static_cast<std::size_t>(y) * out_stride;
            const std::uint8_t* expected_row =
                packed_out.data() + static_cast<std::size_t>(y) * out_row_bytes;
            RESIZER_EXPECT(std::memcmp(actual_row, expected_row, out_row_bytes) == 0);
            if (y + 1 < oh) {
                for (std::size_t p = 0; p < out_pad; ++p) {
                    RESIZER_EXPECT(actual_row[out_row_bytes + p] == 0x5Au);
                }
            }
        }

        // Negative strides: both input and output start on the bottom row and step upward.
        std::vector<std::uint8_t> neg_out(padded_out_size, 0x5Au);
        const std::uint8_t* in_last_row =
            padded_in.data() + static_cast<std::size_t>(ih - 1) * in_stride;
        std::uint8_t* out_last_row =
            neg_out.data() + static_cast<std::size_t>(oh - 1) * out_stride;

        STBIR_RESIZE r_neg{};
        stbir_resize_init(&r_neg,
                          in_last_row, iw, ih, -static_cast<stbir_int64>(in_stride),
                          out_last_row, ow, oh, -static_cast<stbir_int64>(out_stride),
                          STBIR_RGB, STBIR_TYPE_UINT8_SRGB);
        stbir_set_user_data(&r_neg, &g_alloc);
        RESIZER_EXPECT(stbir_resize_extended(&r_neg) == 1);
        RESIZER_EXPECT(neg_out == padded_out);
        RESIZER_EXPECT(g_alloc.outstanding_heap == 0);
    }

    void testAllocationFailureCleanup() {
        const auto in = makePattern(120, 96, 0x777u);
        std::vector<std::uint8_t> out(64u * 48u * 3u, 0u);

        g_alloc.use_arena = false;
        g_alloc.fail_on_call = 0;
        g_alloc.call_count = 0;
        {
            STBIR_RESIZE probe{};
            stbir_resize_init(&probe, in.data(), 120, 96, 0, out.data(), 64, 48, 0,
                              STBIR_RGB, STBIR_TYPE_UINT8_SRGB);
            stbir_set_user_data(&probe, &g_alloc);
            RESIZER_EXPECT(stbir_resize_extended(&probe) == 1);
            RESIZER_EXPECT(g_alloc.outstanding_heap == 0);
        }

        const int total_allocs = g_alloc.call_count;
        RESIZER_EXPECT(total_allocs >= 1);
        for (int fail_idx = 1; fail_idx <= total_allocs; ++fail_idx) {
            g_alloc.call_count = 0;
            g_alloc.fail_on_call = fail_idx;
            STBIR_RESIZE r{};
            stbir_resize_init(&r, in.data(), 120, 96, 0, out.data(), 64, 48, 0,
                              STBIR_RGB, STBIR_TYPE_UINT8_SRGB);
            stbir_set_user_data(&r, &g_alloc);
            RESIZER_EXPECT(stbir_resize_extended(&r) == 0);
            RESIZER_EXPECT(g_alloc.outstanding_heap == 0);
        }
        g_alloc.fail_on_call = 0;
    }

    void testErrorGuards() {
        std::uint8_t dummy_in[16 * 3]{};
        std::uint8_t dummy_out[16 * 3]{};
        STBIR_RESIZE r{};

        RESIZER_EXPECT(stbir_resize_extended(nullptr) == 0);

        stbir_resize_init(&r, nullptr, 4, 4, 0, dummy_out, 2, 2, 0, STBIR_RGB, STBIR_TYPE_UINT8_SRGB);
        RESIZER_EXPECT(stbir_resize_extended(&r) == 0);

        stbir_resize_init(&r, dummy_in, 4, 4, 0, nullptr, 2, 2, 0, STBIR_RGB, STBIR_TYPE_UINT8_SRGB);
        RESIZER_EXPECT(stbir_resize_extended(&r) == 0);

        stbir_resize_init(&r, dummy_in, 0, 4, 0, dummy_out, 2, 2, 0, STBIR_RGB, STBIR_TYPE_UINT8_SRGB);
        RESIZER_EXPECT(stbir_resize_extended(&r) == 0);

        stbir_resize_init(&r, dummy_in, 4, -1, 0, dummy_out, 2, 2, 0, STBIR_RGB, STBIR_TYPE_UINT8_SRGB);
        RESIZER_EXPECT(stbir_resize_extended(&r) == 0);

        stbir_resize_init(&r, dummy_in, 4, 4, 0, dummy_out, 0, 2, 0, STBIR_RGB, STBIR_TYPE_UINT8_SRGB);
        RESIZER_EXPECT(stbir_resize_extended(&r) == 0);

        stbir_resize_init(&r, dummy_in, 4, 4, 0, dummy_out, 2, 2, 0,
                          static_cast<stbir_pixel_layout>(0), STBIR_TYPE_UINT8_SRGB);
        RESIZER_EXPECT(stbir_resize_extended(&r) == 0);

        stbir_resize_init(&r, dummy_in, 4, 4, 0, dummy_out, 2, 2, 0,
                          STBIR_RGB, static_cast<stbir_datatype>(0));
        RESIZER_EXPECT(stbir_resize_extended(&r) == 0);

        // Out-of-contract dimensions: 1:1 copy, same-size single axis, enlarging, and > 8192 px.
        stbir_resize_init(&r, dummy_in, 4, 4, 0, dummy_out, 4, 4, 0, STBIR_RGB, STBIR_TYPE_UINT8_SRGB);
        RESIZER_EXPECT(stbir_resize_extended(&r) == 0);

        stbir_resize_init(&r, dummy_in, 4, 4, 0, dummy_out, 4, 2, 0, STBIR_RGB, STBIR_TYPE_UINT8_SRGB);
        RESIZER_EXPECT(stbir_resize_extended(&r) == 0);

        stbir_resize_init(&r, dummy_in, 4, 4, 0, dummy_out, 2, 4, 0, STBIR_RGB, STBIR_TYPE_UINT8_SRGB);
        RESIZER_EXPECT(stbir_resize_extended(&r) == 0);

        stbir_resize_init(&r, dummy_in, 2, 2, 0, dummy_out, 4, 4, 0, STBIR_RGB, STBIR_TYPE_UINT8_SRGB);
        RESIZER_EXPECT(stbir_resize_extended(&r) == 0);

        stbir_resize_init(&r, dummy_in, 8193, 4, 0, dummy_out, 4, 2, 0, STBIR_RGB, STBIR_TYPE_UINT8_SRGB);
        RESIZER_EXPECT(stbir_resize_extended(&r) == 0);

        // Use output_h=4000 (~2:1) so this tests the >8192 height limit rather than the 32:1 vertical gather cap.
        stbir_resize_init(&r, dummy_in, 4, 8193, 0, dummy_out, 2, 4000, 0, STBIR_RGB, STBIR_TYPE_UINT8_SRGB);
        RESIZER_EXPECT(stbir_resize_extended(&r) == 0);

        // Vertical gather limit guard (40:1 Mitchell width ~161 > 128 scatter threshold, with ow < iw).
        std::vector<std::uint8_t> tall_in(16u * 4000u * 3u, 128u);
        std::vector<std::uint8_t> short_out(8u * 100u * 3u, 0u);
        stbir_resize_init(&r, tall_in.data(), 16, 4000, 0, short_out.data(), 8, 100, 0,
                          STBIR_RGB, STBIR_TYPE_UINT8_SRGB);
        stbir_set_user_data(&r, &g_alloc);
        RESIZER_EXPECT(stbir_resize_extended(&r) == 0);
        RESIZER_EXPECT(g_alloc.outstanding_heap == 0);
    }
}

int main() {
    testReferenceDigestsAndArenaReuse();
    testPaddedAndNegativeStridesFor(37, 29, 23, 19);
    testAllocationFailureCleanup();
    testErrorGuards();

    if (g_failures != 0) {
        std::fprintf(stderr, "Resizer tests: %d failure(s)\n", g_failures);
        return 1;
    }
    std::puts("Resizer tests: ok");
    return 0;
}
