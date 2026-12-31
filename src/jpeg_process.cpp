#include "jpeg_process.h"
#include "jpeg_warning_check.h"

#include <turbojpeg.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>

namespace {
    struct StbirScratchArena {
        void* buffer = nullptr;
        std::size_t capacity = 0;
        bool in_use = false;

        ~StbirScratchArena() { std::free(buffer); }
        StbirScratchArena() = default;
        StbirScratchArena(const StbirScratchArena&) = delete;
        StbirScratchArena& operator=(const StbirScratchArena&) = delete;

        void* allocate(std::size_t size) noexcept {
            const std::size_t req = size == 0 ? 1 : size;
            if (in_use) return std::malloc(req);
            if (req > capacity) {
                void* grown = std::realloc(buffer, req);
                if (grown == nullptr) return nullptr;
                buffer = grown;
                capacity = req;
            }
            in_use = true;
            return buffer;
        }

        void deallocate(void* ptr) noexcept {
            if (ptr == nullptr) return;
            if (ptr == buffer) { in_use = false; return; }
            std::free(ptr);
        }
    };

    void* jpwsStbirMalloc(std::size_t size, void* ud) noexcept {
        return ud ? static_cast<StbirScratchArena*>(ud)->allocate(size) : std::malloc(size ? size : 1);
    }

    void jpwsStbirFree(void* ptr, void* ud) noexcept {
        if (ud) static_cast<StbirScratchArena*>(ud)->deallocate(ptr);
        else std::free(ptr);
    }
}

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC push_options
#endif
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wunused-function"
#define STB_IMAGE_RESIZE_STATIC
#if defined(__GNUC__) || defined(__clang__)
#define STBIR_ASSERT(x) ((x) ? static_cast<void>(0) : __builtin_trap())
#else
#define STBIR_ASSERT(x) ((x) ? static_cast<void>(0) : std::abort())
#endif
#define STBIR_MALLOC(size, user_data) jpwsStbirMalloc((size), (user_data))
#define STBIR_FREE(ptr, user_data)    jpwsStbirFree((ptr), (user_data))
#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include "stb_image/include/stb_image_resize2.h"
#pragma GCC diagnostic pop
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC pop_options
#endif

namespace {
    constexpr int MIN_COVER_IMAGE_DIMENSION = 400;
    constexpr std::size_t DEFAULT_MAX_PIXEL_WORK = 2'000'000'000;
    constexpr std::size_t MIN_PROCESSABLE_JPEG_SIZE = 0x0E;
    constexpr int START_QUALITY = 97;
    constexpr int MIN_SAME_DIMENSION_QUALITY = 75;
    constexpr int MIN_JPEG_QUALITY = 1;
    constexpr int MAX_JPEG_QUALITY = 100;
    constexpr int MAX_RESIZE_ATTEMPTS = 300;
    constexpr auto TERMINAL_PROGRESS_MIN_INTERVAL = std::chrono::milliseconds(100);
    constexpr std::size_t SKIP_LOSSLESS_SCAN_BYTES = 1'048'576;
    constexpr std::size_t COARSE_STEP_BYTES_LARGE  = 1'572'864;
    constexpr std::size_t COARSE_STEP_BYTES_MEDIUM =   786'432;
    constexpr std::size_t COARSE_STEP_BYTES_SMALL  =   524'288;
    constexpr int PROGRESSIVE_JPEG_FLAGS = TJFLAG_PROGRESSIVE;
    constexpr int DECODE_BYTES_PER_PIXEL = 3;
    constexpr Byte JPEG_MARKER_SOS = 0xDA;
    constexpr Byte JPEG_MARKER_DQT = 0xDB;
    constexpr Byte JPEG_MARKER_APP1 = 0xE1;

    constexpr auto CLEAN_JFIF_SIG = std::to_array<Byte>({
        0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 0x4A, 0x46, 0x49, 0x46,
        0x00, 0x01, 0x01, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00
    });

    struct ImageSize { int width = 0; int height = 0; };
    struct JpegSegment { Byte marker = 0; std::size_t marker_offset = 0; std::size_t payload_offset = 0; std::size_t payload_size = 0; };
    struct JpegMarkerToken { std::size_t marker_offset = 0; Byte marker = 0; };

    [[nodiscard]] bool containsCommentBlockClose(std::span<const Byte> jpg) {
        if (jpg.size() < 2) return false;
        const Byte* cur = jpg.data();
        const Byte* const end = jpg.data() + jpg.size() - 1;
        while (cur < end) {
            const void* hit = std::memchr(cur, 0x23, static_cast<std::size_t>(end - cur));
            if (hit == nullptr) return false;
            const auto* pos = static_cast<const Byte*>(hit);
            if (pos[1] == 0x3E) return true;
            cur = pos + 1;
        }
        return false;
    }

    [[nodiscard]] std::optional<uint16_t> readBigEndian16(std::span<const Byte> bytes, std::size_t offset) noexcept {
        if (offset > bytes.size() || bytes.size() - offset < 2) return std::nullopt;
        return static_cast<uint16_t>((static_cast<uint16_t>(bytes[offset]) << 8) | bytes[offset + 1]);
    }

    [[nodiscard]] bool markerHasNoPayload(Byte marker) noexcept {
        return marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7);
    }

    [[nodiscard]] std::optional<JpegMarkerToken> nextJpegMarker(std::span<const Byte> jpg, std::size_t& pos) noexcept {
        if (pos >= jpg.size() || jpg[pos] != 0xFF) return std::nullopt;
        const std::size_t marker_offset = pos;
        while (pos < jpg.size() && jpg[pos] == 0xFF) ++pos;
        if (pos >= jpg.size()) return std::nullopt;
        return JpegMarkerToken{ marker_offset, jpg[pos++] };
    }

    template <typename Predicate>
    [[nodiscard]] std::optional<JpegSegment> findJpegHeaderSegment(std::span<const Byte> jpg, Predicate predicate) {
        if (jpg.size() < 2 || jpg[0] != 0xFF || jpg[1] != 0xD8) return std::nullopt;
        std::size_t pos = 2;
        while (pos < jpg.size()) {
            const auto token = nextJpegMarker(jpg, pos);
            if (!token || token->marker == 0x00 || token->marker == 0xD8 || token->marker == 0xD9) return std::nullopt;
            if (markerHasNoPayload(token->marker)) continue;
            const auto len = readBigEndian16(jpg, pos);
            if (!len || !jpegSegmentFits(pos, *len, jpg.size())) return std::nullopt;
            const JpegSegment seg{ token->marker, token->marker_offset, pos + 2, static_cast<std::size_t>(*len) - 2 };
            if (predicate(seg)) return seg;
            if (token->marker == JPEG_MARKER_SOS) return std::nullopt;
            pos += *len;
        }
        return std::nullopt;
    }

    [[nodiscard]] std::size_t checkedPixelCount(int width, int height) {
        if (width <= 0 || height <= 0) throw std::runtime_error("Image Error: Invalid image dimensions.");
        const auto pixels = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
        if (pixels > MAX_COVER_IMAGE_PIXELS) {
            throw std::runtime_error("Image Error: Pixel count exceeds the supported maximum of 25 megapixels.");
        }
        return pixels;
    }

    void validateImageDimensions(int width, int height) {
        if (width < MIN_COVER_IMAGE_DIMENSION || height < MIN_COVER_IMAGE_DIMENSION) {
            throw std::runtime_error("Image Error: Dimensions are too small.\nFor platform compatibility, cover image must be at least 400px for both width and height.");
        }
        if (width > MAX_COVER_IMAGE_DIMENSION || height > MAX_COVER_IMAGE_DIMENSION) {
            throw std::runtime_error("Image Error: Dimensions exceed the supported maximum of " + intToDec(MAX_COVER_IMAGE_DIMENSION) + "px.");
        }
        (void)checkedPixelCount(width, height);
    }

    [[nodiscard]] std::size_t checkedPixelBufferSize(int width, int height, int bpp) {
        if (bpp <= 0) throw std::runtime_error("Image Error: Invalid pixel format.");
        const auto pixels = checkedPixelCount(width, height);
        if (pixels > std::numeric_limits<std::size_t>::max() / static_cast<std::size_t>(bpp)) {
            throw std::runtime_error("Image dimensions too large for pixel buffer allocation.");
        }
        return pixels * static_cast<std::size_t>(bpp);
    }

    [[nodiscard]] std::optional<uint16_t> exifOrientation(std::span<const Byte> jpg) {
        constexpr auto EXIF_SIG = std::to_array<Byte>({ 'E', 'x', 'i', 'f', '\0', '\0' });
        const auto seg = findJpegHeaderSegment(jpg, [&](const JpegSegment& s) {
            return s.marker == JPEG_MARKER_APP1 && s.payload_size >= EXIF_SIG.size() &&
                   std::ranges::equal(jpg.subspan(s.payload_offset, EXIF_SIG.size()), EXIF_SIG);
        });
        if (!seg) return std::nullopt;

        const auto tiff = jpg.subspan(seg->payload_offset + EXIF_SIG.size(), seg->payload_size - EXIF_SIG.size());
        if (tiff.size() < 8) return std::nullopt;
        bool le = false;
        if (tiff[0] == 'I' && tiff[1] == 'I') le = true;
        else if (!(tiff[0] == 'M' && tiff[1] == 'M')) return std::nullopt;

        const auto r16 = [&](std::size_t o) -> std::optional<uint16_t> {
            if (o > tiff.size() || tiff.size() - o < 2) return std::nullopt;
            return le ? static_cast<uint16_t>(tiff[o] | (static_cast<uint16_t>(tiff[o + 1]) << 8))
                      : static_cast<uint16_t>((static_cast<uint16_t>(tiff[o]) << 8) | tiff[o + 1]);
        };
        const auto r32 = [&](std::size_t o) -> std::optional<uint32_t> {
            if (o > tiff.size() || tiff.size() - o < 4) return std::nullopt;
            const auto a = static_cast<uint32_t>(tiff[o]), b = static_cast<uint32_t>(tiff[o + 1]),
                       c = static_cast<uint32_t>(tiff[o + 2]), d = static_cast<uint32_t>(tiff[o + 3]);
            return le ? (a | (b << 8) | (c << 16) | (d << 24)) : ((a << 24) | (b << 16) | (c << 8) | d);
        };

        if (r16(2) != 0x002A) return std::nullopt;
        const auto ifd = r32(4);
        if (!ifd || *ifd < 8 || *ifd > tiff.size() || tiff.size() - *ifd < 2) return std::nullopt;
        const auto count = r16(*ifd);
        if (!count) return std::nullopt;

        const std::size_t entries_off = static_cast<std::size_t>(*ifd) + 2;
        const std::size_t limit = std::min<std::size_t>(*count, (tiff.size() - entries_off) / 12);
        for (std::size_t i = 0, off = entries_off; i < limit; ++i, off += 12) {
            if (r16(off) == 0x0112) {
                const auto type = r16(off + 2), val = r16(off + 8);
                const auto cnt = r32(off + 4);
                return (type == 3 && cnt == 1) ? val : std::nullopt;
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] int getTransformOp(uint16_t orientation) noexcept {
        constexpr std::array<int, 9> OPS{
            TJXOP_NONE, TJXOP_NONE, TJXOP_HFLIP, TJXOP_ROT180, TJXOP_VFLIP,
            TJXOP_TRANSPOSE, TJXOP_ROT90, TJXOP_TRANSVERSE, TJXOP_ROT270
        };
        return orientation < OPS.size() ? OPS[orientation] : TJXOP_NONE;
    }

    struct TJHandleDeleter { static void operator()(tjhandle h) noexcept { (void)tjDestroy(h); } };
    using TJHandle = std::unique_ptr<void, TJHandleDeleter>;
    struct TJFreeDeleter { static void operator()(unsigned char* b) noexcept { tjFree(b); } };

    [[nodiscard]] TJHandle makeHandle(tjhandle raw, std::string_view name) {
        if (!raw) throw std::runtime_error(std::string(name) + " failed.");
        return TJHandle(raw);
    }

    [[nodiscard]] unsigned long toTurboJpegSize(std::size_t size) {
        if (size == 0 || size > static_cast<std::size_t>(std::numeric_limits<unsigned long>::max())) {
            throw std::runtime_error("Image Error: JPEG buffer size is unsupported by TurboJPEG.");
        }
        return static_cast<unsigned long>(size);
    }

    struct JpegHeaderInfo {
        ImageSize size{};
        int mcu_width = 0;
        int mcu_height = 0;
        bool has_standard_subsamp = false;
        bool is_411 = false;
    };

    [[nodiscard]] JpegHeaderInfo readJpegHeader(std::span<const Byte> jpg, std::string_view error_prefix) {
        const JpegHeaderMetadata meta = readJpegHeaderMetadata(jpg);
        if (!meta.ok) {
            throw std::runtime_error(std::string(error_prefix) + ": " + meta.error_message);
        }
        if (meta.color_family == JpegColorFamily::Unsupported) {
            throw std::runtime_error("Image Error: Unsupported JPEG colorspace. Only YCbCr and grayscale JPEG images are supported.");
        }
        validateImageDimensions(meta.width, meta.height);
        const bool single_component = (meta.num_components == 1);
        return JpegHeaderInfo{
            .size = { meta.width, meta.height },
            .mcu_width = single_component ? 8 : meta.max_h_samp_factor * 8,
            .mcu_height = single_component ? 8 : meta.max_v_samp_factor * 8,
            .has_standard_subsamp = meta.has_standard_subsamp,
            .is_411 = meta.is_411,
        };
    }

    [[nodiscard]] ImageSize readJpegSize(std::span<const Byte> jpg, std::string_view error_prefix) {
        return readJpegHeader(jpg, error_prefix).size;
    }

    struct TJBuffer {
        std::unique_ptr<unsigned char, TJFreeDeleter> data;
        unsigned long capacity = 0;

        void reserve(unsigned long required) {
            if (required == 0 || required > static_cast<unsigned long>(std::numeric_limits<int>::max())) {
                throw std::runtime_error("Image Error: JPEG output buffer size is unsupported.");
            }
            if (required <= capacity) return;
            unsigned char* next = tjAlloc(static_cast<int>(required));
            if (!next) throw std::runtime_error("Image Error: Unable to allocate JPEG output buffer.");
            data.reset(next);
            capacity = required;
        }
    };

    [[nodiscard]] std::optional<std::size_t> pixelWorkLimit(const char* setting) {
        if (!setting) return DEFAULT_MAX_PIXEL_WORK;
        const std::string_view text(setting);
        std::size_t limit = 0;
        const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), limit);
        if (ec != std::errc{} || end != text.data() + text.size()) {
            throw std::runtime_error("JPWS_MAX_PIXEL_WORK must be a non-negative integer (0 disables the limit).");
        }
        return limit == 0 ? std::nullopt : std::optional<std::size_t>(limit);
    }

    struct ProgressSnapshot {
        std::string_view phase{};
        std::string_view chroma{};
        std::string_view mode{};
        std::optional<int> quality = std::nullopt;
        int width = 0;
        int height = 0;

        [[nodiscard]] bool operator==(const ProgressSnapshot&) const = default;
    };

    struct JpegEncoder {
        TJHandle compressor{};
        TJHandle decompressor{};
        TJBuffer buffer;
        StbirScratchArena resize_arena;
        std::size_t max_encoded_size = MAX_IMAGE_FILE_SIZE;
        std::optional<std::size_t> remaining_pixel_work;
        JpegPipelineStats stats{};
        unsigned progress_updates = 0;
        std::chrono::steady_clock::time_point last_terminal_render{};
        std::optional<ProgressSnapshot> pending_terminal_progress;
        std::optional<ProgressSnapshot> last_rendered_progress;
        bool terminal = ::isatty(STDOUT_FILENO) == 1;
        bool terminal_rendered = false;

        [[nodiscard]] tjhandle compressorHandle() {
            if (!compressor) compressor = makeHandle(tjInitCompress(), "tjInitCompress()");
            return compressor.get();
        }
        [[nodiscard]] tjhandle decompressorHandle() {
            if (!decompressor) decompressor = makeHandle(tjInitDecompress(), "tjInitDecompress()");
            return decompressor.get();
        }
        void charge(std::size_t pixels) {
            if (!remaining_pixel_work) return;
            if (pixels > *remaining_pixel_work) {
                throw std::runtime_error("Image Compatibility Error: Processing budget exhausted. Increase JPWS_MAX_PIXEL_WORK (or set JPWS_MAX_PIXEL_WORK=0 to disable the limit).");
            }
            *remaining_pixel_work -= pixels;
        }
    };

    [[nodiscard]] std::span<Byte> checkedTJBufferSpan(const TJBuffer& buffer, unsigned long byte_count) {
        if (!buffer.data || byte_count == 0) {
            throw std::runtime_error("Image Error: TurboJPEG produced an empty output buffer.");
        }
        if (buffer.capacity > 0 && byte_count > buffer.capacity) {
            throw std::runtime_error("Internal Error: TurboJPEG output exceeded allocated buffer capacity.");
        }
        if (byte_count > static_cast<unsigned long>(std::numeric_limits<std::size_t>::max()) ||
            byte_count > static_cast<unsigned long>(std::numeric_limits<std::ptrdiff_t>::max())) {
            throw std::runtime_error("Image Error: TurboJPEG output is too large to store on this platform.");
        }
        return { buffer.data.get(), static_cast<std::size_t>(byte_count) };
    }

    struct DecodedImage { ImageSize size{}; vBytes pixels; };
    struct EncodeCandidate { int subsamp = TJSAMP_444; int flags = PROGRESSIVE_JPEG_FLAGS; std::string_view chroma; std::string_view mode; };

    constexpr auto ENCODE_CANDIDATES = std::to_array<EncodeCandidate>({
        { TJSAMP_444, PROGRESSIVE_JPEG_FLAGS | TJFLAG_FASTDCT, "4:4:4", "Fast" },
        { TJSAMP_444, PROGRESSIVE_JPEG_FLAGS | TJFLAG_ACCURATEDCT, "4:4:4", "Accurate" }
    });

    [[nodiscard]] std::span<const EncodeCandidate> encodeCandidates(int quality_val) noexcept {
        // libjpeg-turbo automatically falls back from TJFLAG_FASTDCT to the
        // accurate integer DCT at quality >= 96, so Fast and Accurate produce
        // identical bytes there; skip Fast to avoid duplicate work.
        const std::span<const EncodeCandidate> all(ENCODE_CANDIDATES);
        return quality_val >= 96 ? all.subspan(1) : all;
    }

    void renderEncodeProgress(JpegEncoder& encoder, const ProgressSnapshot& s) {
        if (encoder.terminal && encoder.terminal_rendered) std::fputs("\x1b[6A", stdout);
        const char* const clr = encoder.terminal ? "\r\x1b[K" : "";
        const char* const end = encoder.terminal ? "" : "\n\n";
        if (s.quality) {
            std::fprintf(
                stdout,
                "%sImage Status: %.*s\n\n%sChroma Subsampling [%.*s] Mode: %.*s\n\n%sQuality: %d%%\n\n%sDimensions: %dx%d%s",
                clr, static_cast<int>(s.phase.size()), s.phase.data(),
                clr, static_cast<int>(s.chroma.size()), s.chroma.data(), static_cast<int>(s.mode.size()), s.mode.data(),
                clr, *s.quality, clr, s.width, s.height, end);
        } else {
            std::fprintf(
                stdout,
                "%sImage Status: %.*s\n\n%sChroma Subsampling [%.*s] Mode: %.*s\n\n%sQuality: Original\n\n%sDimensions: %dx%d%s",
                clr, static_cast<int>(s.phase.size()), s.phase.data(),
                clr, static_cast<int>(s.chroma.size()), s.chroma.data(), static_cast<int>(s.mode.size()), s.mode.data(),
                clr, clr, s.width, s.height, end);
        }
        encoder.last_rendered_progress = s;
        if (encoder.terminal) { encoder.terminal_rendered = true; std::fflush(stdout); }
    }

    void printEncodeProgress(JpegEncoder& encoder, const ProgressSnapshot& snap) {
        const auto update = encoder.progress_updates++;
        if (!encoder.terminal) {
            if (update % 25 == 0) renderEncodeProgress(encoder, snap);
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (!encoder.terminal_rendered || (now - encoder.last_terminal_render) >= TERMINAL_PROGRESS_MIN_INTERVAL) {
            encoder.last_terminal_render = now;
            encoder.pending_terminal_progress.reset();
            renderEncodeProgress(encoder, snap);
        } else {
            encoder.pending_terminal_progress = snap;
        }
    }

    void renderFinalProgress(JpegEncoder& encoder, const ProgressSnapshot& final_snap) {
        encoder.pending_terminal_progress.reset();
        if (encoder.last_rendered_progress == final_snap) return;
        renderEncodeProgress(encoder, final_snap);
    }

    [[nodiscard]] std::span<Byte> compressPixelsToEncoderBuffer(
        std::span<const Byte> pixels, ImageSize size, JpegEncoder& encoder, int quality_val, const EncodeCandidate& candidate) {
        if (quality_val < MIN_JPEG_QUALITY || quality_val > MAX_JPEG_QUALITY) {
            throw std::runtime_error("Image Error: JPEG quality value is outside the supported range.");
        }
        if (pixels.size() != checkedPixelBufferSize(size.width, size.height, DECODE_BYTES_PER_PIXEL)) {
            throw std::runtime_error("Image Error: Pixel buffer does not match image dimensions.");
        }
        if ((candidate.flags & TJFLAG_PROGRESSIVE) == 0) {
            throw std::runtime_error("Internal Error: JPEG compression candidate is not progressive.");
        }

        encoder.charge(checkedPixelCount(size.width, size.height));
        ++encoder.stats.encodes;
        encoder.buffer.reserve(tjBufSize(size.width, size.height, candidate.subsamp));
        unsigned long jpeg_size = encoder.buffer.capacity;
        const tjhandle handle = encoder.compressorHandle();

        if (tjCompress2(handle, pixels.data(), size.width, 0, size.height, TJPF_RGB,
                        std::inout_ptr(encoder.buffer.data), &jpeg_size,
                        candidate.subsamp, quality_val, candidate.flags | TJFLAG_NOREALLOC) != 0) {
            throw std::runtime_error(std::string("tjCompress2: ") + tjGetErrorStr2(handle));
        }
        return checkedTJBufferSpan(encoder.buffer, jpeg_size);
    }

    void compressPixelsToJpeg(
        vBytes& out, std::span<const Byte> pixels, ImageSize size,
        JpegEncoder& encoder, int quality_val, const EncodeCandidate& candidate) {
        const auto encoded = compressPixelsToEncoderBuffer(pixels, size, encoder, quality_val, candidate);
        out.assign(encoded.begin(), encoded.end());
    }

    [[nodiscard]] DecodedImage decodeJpeg(std::span<const Byte> jpg, JpegEncoder& encoder, ImageSize size) {
        const tjhandle handle = encoder.decompressorHandle();
        encoder.charge(checkedPixelCount(size.width, size.height));
        ++encoder.stats.decodes;
        vBytes pixels(checkedPixelBufferSize(size.width, size.height, DECODE_BYTES_PER_PIXEL));
        if (tjDecompress2(handle, jpg.data(), toTurboJpegSize(jpg.size()), pixels.data(),
                          size.width, 0, size.height, TJPF_RGB, TJFLAG_LIMITSCANS | TJFLAG_STOPONWARNING) != 0) {
            throw std::runtime_error(std::string("tjDecompress2: ") + tjGetErrorStr2(handle));
        }
        return { size, std::move(pixels) };
    }

    [[nodiscard]] bool isAxisSwappingTransform(int op) noexcept {
        return op == TJXOP_TRANSPOSE || op == TJXOP_ROT90 || op == TJXOP_TRANSVERSE || op == TJXOP_ROT270;
    }

    [[nodiscard]] bool transformIsPerfect(int op, ImageSize size, int mcu_width, int mcu_height) noexcept {
        if (op == TJXOP_NONE || op == TJXOP_TRANSPOSE) return true;
        if (mcu_width <= 0 || mcu_height <= 0) return false;
        const bool cols = size.width % mcu_width == 0;
        const bool rows = size.height % mcu_height == 0;
        switch (op) {
            case TJXOP_HFLIP:
            case TJXOP_ROT270: return cols;
            case TJXOP_VFLIP:
            case TJXOP_ROT90: return rows;
            case TJXOP_ROT180:
            case TJXOP_TRANSVERSE: return cols && rows;
            default: return true;
        }
    }

    [[nodiscard]] DecodedImage orientPixels(DecodedImage source, int op) {
        if (op == TJXOP_NONE) return source;
        constexpr std::size_t BPP = DECODE_BYTES_PER_PIXEL;
        const auto w = static_cast<std::size_t>(source.size.width);
        const auto h = static_cast<std::size_t>(source.size.height);
        const auto swap_px = [](Byte* a, Byte* b) static noexcept {
            std::swap(a[0], b[0]); std::swap(a[1], b[1]); std::swap(a[2], b[2]);
        };

        if (op == TJXOP_VFLIP) {
            const std::size_t row_bytes = w * BPP;
            Byte* const data = source.pixels.data();
            for (std::size_t y = 0; y < h / 2; ++y) {
                std::swap_ranges(data + y * row_bytes, data + (y + 1) * row_bytes, data + (h - 1 - y) * row_bytes);
            }
            return source;
        }
        if (op == TJXOP_HFLIP) {
            Byte* const data = source.pixels.data();
            for (std::size_t y = 0; y < h; ++y) {
                Byte* const row = data + y * w * BPP;
                for (std::size_t x = 0; x < w / 2; ++x) swap_px(row + x * BPP, row + (w - 1 - x) * BPP);
            }
            return source;
        }
        if (op == TJXOP_ROT180) {
            const std::size_t total = w * h;
            Byte* const data = source.pixels.data();
            for (std::size_t i = 0; i < total / 2; ++i) swap_px(data + i * BPP, data + (total - 1 - i) * BPP);
            return source;
        }

        const bool flip_x = (op == TJXOP_ROT90 || op == TJXOP_TRANSVERSE);
        const bool flip_y = (op == TJXOP_ROT270 || op == TJXOP_TRANSVERSE);
        if (!isAxisSwappingTransform(op)) throw std::runtime_error("Internal Error: Invalid image orientation transform.");

        const ImageSize target_size{ source.size.height, source.size.width };
        const auto tw = static_cast<std::size_t>(target_size.width);
        DecodedImage result{ target_size, vBytes(source.pixels.size()) };
        const Byte* const src = source.pixels.data();
        Byte* const dst = result.pixels.data();

        constexpr int TILE = 32;
        for (int ty = 0; ty < source.size.height; ty += TILE) {
            const int ye = std::min(ty + TILE, source.size.height);
            for (int tx = 0; tx < source.size.width; tx += TILE) {
                const int xe = std::min(tx + TILE, source.size.width);
                for (int y = ty; y < ye; ++y) {
                    const int dx = flip_x ? target_size.width - 1 - y : y;
                    const std::size_t srow = static_cast<std::size_t>(y) * w;
                    for (int x = tx; x < xe; ++x) {
                        const int dy = flip_y ? target_size.height - 1 - x : x;
                        const std::size_t so = (srow + static_cast<std::size_t>(x)) * BPP;
                        const std::size_t doff = (static_cast<std::size_t>(dy) * tw + static_cast<std::size_t>(dx)) * BPP;
                        dst[doff] = src[so]; dst[doff + 1] = src[so + 1]; dst[doff + 2] = src[so + 2];
                    }
                }
            }
        }
        return result;
    }

    [[nodiscard]] std::optional<DecodedImage> optimizeImage(
        vBytes& jpg_vec, JpegEncoder& encoder, JpegHeaderInfo header, int xform_op,
        std::string_view* lossless_subsamp_out = nullptr) {
        if (jpg_vec.empty()) throw std::runtime_error("JPG image is empty!");

        tjtransform xform{};
        xform.op = xform_op;
        xform.options = TJXOPT_COPYNONE | TJXOPT_PERFECT | TJXOPT_PROGRESSIVE;

        const auto pixel_fallback = [&]() -> DecodedImage {
            DecodedImage decoded = decodeJpeg(jpg_vec, encoder, header.size);
            if (xform.op != TJXOP_NONE) encoder.charge(checkedPixelCount(decoded.size.width, decoded.size.height));
            DecodedImage oriented = orientPixels(std::move(decoded), xform.op);
            compressPixelsToJpeg(jpg_vec, oriented.pixels, oriented.size, encoder,
                                 START_QUALITY, encodeCandidates(START_QUALITY).front());
            return oriented;
        };

        // Axis-swapping transforms (transpose/90/transverse/270) turn 4:1:1
        // (4x1) into 1x4 sampling, which TurboJPEG does not classify as a
        // standard subsampling and downstream decoders handle poorly; fall back
        // to pixel orientation to normalize to progressive 4:4:4.
        if (!header.has_standard_subsamp ||
            !transformIsPerfect(xform.op, header.size, header.mcu_width, header.mcu_height) ||
            (header.is_411 && isAxisSwappingTransform(xform.op))) {
            return pixel_fallback();
        }

        encoder.charge(checkedPixelCount(header.size.width, header.size.height));
        ++encoder.stats.transforms;

        auto transformer = makeHandle(tjInitTransform(), "tjInitTransform()");
        TJBuffer dst_buf;
        unsigned long dst_size = 0;
        if (tjTransform(transformer.get(), jpg_vec.data(), toTurboJpegSize(jpg_vec.size()),
                        1, std::out_ptr(dst_buf.data), &dst_size, &xform,
                        TJFLAG_LIMITSCANS | TJFLAG_STOPONWARNING) != 0) {
            throw std::runtime_error(std::string("Image Error: ") + tjGetErrorStr2(transformer.get()));
        }

        const auto transformed = checkedTJBufferSpan(dst_buf, dst_size);
        const JpegHeaderMetadata tmeta = readJpegHeaderMetadata(transformed);
        if (!tmeta.ok ||
            !tmeta.has_standard_subsamp ||
            tmeta.color_family == JpegColorFamily::Unsupported ||
            tmeta.width < MIN_COVER_IMAGE_DIMENSION || tmeta.height < MIN_COVER_IMAGE_DIMENSION ||
            tmeta.width > MAX_COVER_IMAGE_DIMENSION || tmeta.height > MAX_COVER_IMAGE_DIMENSION) {
            return pixel_fallback();
        }

        jpg_vec.assign(transformed.begin(), transformed.end());
        if (lossless_subsamp_out) {
            *lossless_subsamp_out = tmeta.subsamp_label.empty() ? std::string_view("Unknown") : tmeta.subsamp_label;
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<ImageSize> resizedImageSize(ImageSize source, int decrease_dims) noexcept {
        const int short_dim = std::min(source.width, source.height);
        if (decrease_dims < 0 || decrease_dims > short_dim - MIN_COVER_IMAGE_DIMENSION) return std::nullopt;
        const std::int64_t scaled = short_dim - decrease_dims;
        return ImageSize{
            static_cast<int>((source.width * scaled + short_dim / 2) / short_dim),
            static_cast<int>((source.height * scaled + short_dim / 2) / short_dim)
        };
    }

    [[nodiscard]] std::span<Byte> resizeImageToEncoderBuffer(
        const DecodedImage& source, ImageSize target_size, vBytes& resize_scratch,
        JpegEncoder& encoder, int quality_val, const EncodeCandidate& candidate) {
        if (quality_val < MIN_JPEG_QUALITY || quality_val > MAX_JPEG_QUALITY) {
            throw std::runtime_error("Image Error: JPEG quality value is outside the supported range.");
        }
        const auto [nw, nh] = target_size;
        printEncodeProgress(encoder, ProgressSnapshot{ "Resize", candidate.chroma, candidate.mode, quality_val, nw, nh });
        encoder.charge(checkedPixelCount(source.size.width, source.size.height) + checkedPixelCount(nw, nh));
        ++encoder.stats.resizes;
        resize_scratch.resize(checkedPixelBufferSize(nw, nh, DECODE_BYTES_PER_PIXEL));

        STBIR_RESIZE resize;
        stbir_resize_init(&resize, source.pixels.data(), source.size.width, source.size.height, 0,
                          resize_scratch.data(), nw, nh, 0, STBIR_RGB, STBIR_TYPE_UINT8_SRGB);
        stbir_set_user_data(&resize, &encoder.resize_arena);
        if (!stbir_resize_extended(&resize)) throw std::runtime_error("stbir_resize_uint8_srgb failed.");

        return compressPixelsToEncoderBuffer(resize_scratch, target_size, encoder, quality_val, candidate);
    }

    [[nodiscard]] std::size_t findRequiredDqtOffset(std::span<const Byte> jpg) {
        const auto dqt = findJpegHeaderSegment(jpg, [](const JpegSegment& s) static { return s.marker == JPEG_MARKER_DQT; });
        if (!dqt) throw std::runtime_error("Image File Error: No DQT segment found (corrupt or unsupported JPG).");
        return dqt->marker_offset;
    }

    [[nodiscard]] std::size_t compressedScanByteCount(std::span<const Byte> jpg) noexcept {
        if (jpg.size() < 4 || jpg[0] != 0xFF || jpg[1] != 0xD8) return 0;
        std::size_t pos = 2, entropy = 0;
        bool in_scan = false;

        while (pos < jpg.size()) {
            if (in_scan) {
                const void* ff = std::memchr(jpg.data() + pos, 0xFF, jpg.size() - pos);
                if (!ff) { entropy += jpg.size() - pos; break; }
                const auto ff_pos = static_cast<std::size_t>(static_cast<const Byte*>(ff) - jpg.data());
                entropy += ff_pos - pos;
                pos = ff_pos;
            }
            const auto token = nextJpegMarker(jpg, pos);
            if (!token) break;
            const Byte m = token->marker;
            if (in_scan && m == 0x00) { entropy += pos - token->marker_offset; continue; }
            if (in_scan && m >= 0xD0 && m <= 0xD7) continue;
            if (m == 0x00 || m == 0xD8 || m == 0xD9) break;
            const bool was_in_scan = in_scan;
            in_scan = false;
            if (markerHasNoPayload(m)) { if (was_in_scan) break; continue; }
            const auto len = readBigEndian16(jpg, pos);
            if (!len || !jpegSegmentFits(pos, *len, jpg.size())) break;
            pos += *len;
            if (m == JPEG_MARKER_SOS) in_scan = true;
        }
        return entropy;
    }

    void replaceLeadingMetadataWithCleanJfif(vBytes& image) {
        const std::size_t dqt_pos = findRequiredDqtOffset(image);
        if (dqt_pos == CLEAN_JFIF_SIG.size() &&
            std::ranges::equal(std::span<const Byte>(image).first(CLEAN_JFIF_SIG.size()), CLEAN_JFIF_SIG)) {
            return;
        }
        const std::size_t tail_bytes = image.size() - dqt_pos;
        if (dqt_pos < CLEAN_JFIF_SIG.size()) image.resize(CLEAN_JFIF_SIG.size() + tail_bytes);
        if (dqt_pos != CLEAN_JFIF_SIG.size()) {
            std::memmove(image.data() + CLEAN_JFIF_SIG.size(), image.data() + dqt_pos, tail_bytes);
            image.resize(CLEAN_JFIF_SIG.size() + tail_bytes);
        }
        std::ranges::copy(CLEAN_JFIF_SIG, image.begin());
        (void)readJpegSize(image, "Image Error");
    }

    [[nodiscard]] int maxResizeAttemptsForSource(ImageSize source) noexcept {
        const int max_dec = std::min(source.width, source.height) - MIN_COVER_IMAGE_DIMENSION;
        return max_dec <= 0 ? 0 : std::min(max_dec, MAX_RESIZE_ATTEMPTS);
    }

    [[nodiscard]] int decreaseDimsForResizeAttempt(ImageSize source, int attempt) noexcept {
        const int max_dec = std::min(source.width, source.height) - MIN_COVER_IMAGE_DIMENSION;
        if (max_dec <= MAX_RESIZE_ATTEMPTS) return attempt;
        return 1 + static_cast<int>((static_cast<std::int64_t>(attempt - 1) * (max_dec - 1)) / (MAX_RESIZE_ATTEMPTS - 1));
    }

    [[nodiscard]] constexpr bool exceedsCapBy(std::size_t sz, std::size_t cap, std::size_t extra) noexcept {
        return sz > cap && sz - cap > extra;
    }

    [[nodiscard]] bool shouldSkipAlternateDct(std::size_t sz, std::size_t cap) noexcept {
        return exceedsCapBy(sz, cap, cap / 20) || sz > COARSE_STEP_BYTES_MEDIUM;
    }

    [[nodiscard]] int qualityStepForEncodedSize(std::size_t sz, std::size_t cap, int q) noexcept {
        int step = 1;
        if (exceedsCapBy(sz, cap, cap) || sz > COARSE_STEP_BYTES_LARGE) step = 6;
        else if (exceedsCapBy(sz, cap, (cap / 20) * 3) || sz > COARSE_STEP_BYTES_MEDIUM) step = 3;
        return (q > MIN_SAME_DIMENSION_QUALITY && q - step < MIN_SAME_DIMENSION_QUALITY)
            ? (q - MIN_SAME_DIMENSION_QUALITY) : step;
    }

    [[nodiscard]] int resizeAttemptStepForEncodedSize(
        std::size_t sz, std::size_t cap, int attempt, int max_attempts) noexcept {
        int step = 1;
        if (exceedsCapBy(sz, cap, cap) || sz > COARSE_STEP_BYTES_LARGE) step = 24;
        else if (exceedsCapBy(sz, cap, (cap / 20) * 3) || sz > COARSE_STEP_BYTES_MEDIUM) step = 10;
        else if (sz > COARSE_STEP_BYTES_SMALL) step = 4;
        return (attempt < max_attempts && attempt + step > max_attempts) ? (max_attempts - attempt) : step;
    }

    enum class CandidateStatus { Reject, AcceptClean };

    struct CandidateRejectionFlags {
        bool over_size_limit = false;
        bool comment_block_close = false;
        bool tail_unsuitable = false;
        bool tail_decode_fatal = false;

        [[nodiscard]] std::string formatSummary() const {
            std::string reasons;
            for (const auto& [seen, label] : std::array<std::pair<bool, std::string_view>, 4>{{
                     { over_size_limit, "exceeded output size limit" },
                     { comment_block_close, "contained \"#>\" sequence" },
                     { tail_unsuitable, "final scan unsuitable for tail embedding" },
                     { tail_decode_fatal, "fatal JPEG decode error during tail embedding" },
                 }}) {
                if (!seen) continue;
                if (!reasons.empty()) reasons.append(", ");
                reasons.append(label);
            }
            return reasons.empty() ? "no valid candidates were produced" : reasons;
        }
    };

    struct CandidateSearchState {
        bool embed_tail = true;
        CandidateRejectionFlags rejections{};
    };

    [[nodiscard]] CandidateStatus evaluateCandidateSpan(
        std::span<Byte> candidate_span, ImageSize candidate_size,
        vBytes& accepted_out, JpegEncoder& encoder, CandidateSearchState& state,
        std::optional<ProgressSnapshot> candidate_progress = std::nullopt) {
        const auto check_basic = [&](std::span<const Byte> s) -> bool {
            if (s.size() > encoder.max_encoded_size) { state.rejections.over_size_limit = true; return false; }
            if (containsCommentBlockClose(s)) { state.rejections.comment_block_close = true; return false; }
            return true;
        };
        if (!check_basic(candidate_span)) return CandidateStatus::Reject;

        vBytes cleaned;
        std::span<Byte> active = candidate_span;
        if (active.size() < CLEAN_JFIF_SIG.size() || !std::ranges::equal(active.first(CLEAN_JFIF_SIG.size()), CLEAN_JFIF_SIG)) {
            cleaned.assign(active.begin(), active.end());
            replaceLeadingMetadataWithCleanJfif(cleaned);
            active = cleaned;
            if (!check_basic(active)) return CandidateStatus::Reject;
        }

        const auto commit = [&](vBytes&& owned_bytes) {
            encoder.stats.final_width = candidate_size.width;
            encoder.stats.final_height = candidate_size.height;
            if (!owned_bytes.empty()) accepted_out = std::move(owned_bytes);
            else if (accepted_out.data() != active.data() || accepted_out.size() != active.size()) {
                accepted_out.assign(active.begin(), active.end());
            }
            if (candidate_progress) renderFinalProgress(encoder, *candidate_progress);
        };

        if (!state.embed_tail) {
            commit(std::move(cleaned));
            return CandidateStatus::AcceptClean;
        }

        encoder.charge(checkedPixelCount(candidate_size.width, candidate_size.height));
        ++encoder.stats.inspections;

        JpegTailEmbedResult embedded = embedRefinementTail(active);
        if (embedded.status == TailEmbedStatus::FatalError) {
            state.rejections.tail_decode_fatal = true;
            return CandidateStatus::Reject;
        }
        if (embedded.status == TailEmbedStatus::CommentCloseCollision) {
            state.rejections.comment_block_close = true;
            return CandidateStatus::Reject;
        }
        if (embedded.status != TailEmbedStatus::Ok) {
            state.rejections.tail_unsuitable = true;
            return CandidateStatus::Reject;
        }

        replaceLeadingMetadataWithCleanJfif(embedded.bytes);
        if (embedded.bytes.size() > encoder.max_encoded_size) {
            state.rejections.over_size_limit = true;
            return CandidateStatus::Reject;
        }
        if (!hasValidEmbeddedTail(embedded.bytes)) {
            state.rejections.tail_unsuitable = true;
            return CandidateStatus::Reject;
        }

        commit(std::move(embedded.bytes));
        return CandidateStatus::AcceptClean;
    }

    [[nodiscard]] bool recompressSameDimensionsUntilCommentBlockFree(
        vBytes& image, const DecodedImage& source, JpegEncoder& encoder,
        CandidateSearchState& state, int start_quality = START_QUALITY) {
        for (int q = start_quality; q >= MIN_SAME_DIMENSION_QUALITY; ) {
            std::size_t last_size = 0;
            for (const auto& cand : encodeCandidates(q)) {
                const ProgressSnapshot snap{ "Recompress", cand.chroma, cand.mode, q, source.size.width, source.size.height };
                printEncodeProgress(encoder, snap);
                const auto encoded = compressPixelsToEncoderBuffer(source.pixels, source.size, encoder, q, cand);
                last_size = encoded.size();
                if (evaluateCandidateSpan(encoded, source.size, image, encoder, state, snap) == CandidateStatus::AcceptClean) {
                    return true;
                }
                if (shouldSkipAlternateDct(last_size, encoder.max_encoded_size)) break;
            }
            q -= qualityStepForEncodedSize(last_size, encoder.max_encoded_size, q);
        }
        return false;
    }

    [[nodiscard]] int resizeQualityForAttempt(int attempt) noexcept {
        return std::clamp(START_QUALITY - (((attempt - 1) / 15) * 2), MIN_JPEG_QUALITY, MAX_JPEG_QUALITY);
    }

    [[nodiscard]] bool resizeUntilCommentBlockFree(
        vBytes& image, const DecodedImage& source, JpegEncoder& encoder, CandidateSearchState& state) {
        const int max_attempts = maxResizeAttemptsForSource(source.size);
        vBytes scratch;

        for (int attempt = 1; attempt <= max_attempts; ) {
            const auto target = resizedImageSize(source.size, decreaseDimsForResizeAttempt(source.size, attempt));
            if (!target) {
                throw std::runtime_error("Image Compatibility Error: Unable to remove close-comment block sequences within the output size limit without shrinking below the 400px minimum.");
            }
            const int q = resizeQualityForAttempt(attempt);
            const auto cands = encodeCandidates(q);
            const auto& cand = cands[static_cast<std::size_t>(attempt - 1) % cands.size()];
            const ProgressSnapshot snap{ "Resize", cand.chroma, cand.mode, q, target->width, target->height };
            const auto encoded = resizeImageToEncoderBuffer(source, *target, scratch, encoder, q, cand);
            if (evaluateCandidateSpan(encoded, *target, image, encoder, state, snap) == CandidateStatus::AcceptClean) {
                return true;
            }
            attempt += resizeAttemptStepForEncodedSize(encoded.size(), encoder.max_encoded_size, attempt, max_attempts);
        }
        return false;
    }
}

bool hasValidEmbeddedTail(std::span<const Byte> jpg) noexcept {
    if (jpg.size() < 8 || jpg[0] != 0xFF || jpg[1] != 0xD8) return false;
    std::size_t pos = 2;
    std::size_t entropy_start = 0;
    bool in_scan = false;
    std::optional<std::size_t> eoi_offset;

    while (pos < jpg.size()) {
        if (in_scan) {
            const void* ff = std::memchr(jpg.data() + pos, 0xFF, jpg.size() - pos);
            if (!ff) return false;
            pos = static_cast<std::size_t>(static_cast<const Byte*>(ff) - jpg.data());
        }
        const auto token = nextJpegMarker(jpg, pos);
        if (!token) return false;
        const Byte m = token->marker;
        if (in_scan && m == 0x00) continue;
        if (in_scan && m >= 0xD0 && m <= 0xD7) { entropy_start = pos; continue; }
        if (m == 0xD9) {
            if (!in_scan || pos != jpg.size() || pos - token->marker_offset != 2) return false;
            eoi_offset = token->marker_offset;
            break;
        }
        in_scan = false;
        if (m == 0x00 || m == 0xD8 || markerHasNoPayload(m)) return false;
        const auto len = readBigEndian16(jpg, pos);
        if (!len || !jpegSegmentFits(pos, *len, jpg.size())) return false;
        pos += *len;
        if (m == JPEG_MARKER_SOS) { in_scan = true; entropy_start = pos; }
    }
    if (!eoi_offset || *eoi_offset < entropy_start || *eoi_offset - entropy_start < 4) return false;

    std::optional<std::size_t> close_offset;
    for (std::size_t i = 0; i + 1 < *eoi_offset; ++i) {
        if (jpg[i] == 0x23 && jpg[i + 1] == 0x3E) {
            if (close_offset) return false;
            close_offset = i;
        }
    }
    if (!close_offset) return false;
    const std::size_t tail_off = *close_offset;
    if (tail_off < entropy_start || *eoi_offset - tail_off < 4) return false;
    if (tail_off > entropy_start && jpg[tail_off - 1] == 0xFF) return false;
    if (jpg[tail_off] != 0x23 || jpg[tail_off + 1] != 0x3E ||
        jpg[tail_off + 2] != 0x0D || jpg[tail_off + 3] != 0x23) {
        return false;
    }
    for (std::size_t i = tail_off + 4; i < *eoi_offset; ++i) {
        if (jpg[i] == 0x0A || jpg[i] == 0x0D) return false;
    }
    return true;
}

void ensureImageCompatible(
    vBytes& image_file_vec, std::size_t max_encoded_size,
    bool embed_tail, JpegPipelineStats* stats_out) {
    if (image_file_vec.size() < MIN_PROCESSABLE_JPEG_SIZE) {
        throw std::runtime_error("Image File Error: Image too small to process.");
    }

    JpegEncoder encoder;
    encoder.max_encoded_size = max_encoded_size;
    encoder.remaining_pixel_work = pixelWorkLimit(std::getenv("JPWS_MAX_PIXEL_WORK"));

    struct StatsFlusher {
        JpegEncoder& enc;
        JpegPipelineStats* out;
        ~StatsFlusher() {
            if (enc.terminal && enc.pending_terminal_progress) {
                const auto snap = *enc.pending_terminal_progress;
                enc.pending_terminal_progress.reset();
                renderEncodeProgress(enc, snap);
            }
            if (out) *out = enc.stats;
        }
    } flusher{ encoder, stats_out };

    const JpegHeaderInfo initial = readJpegHeader(image_file_vec, "Image Error");

    std::fputs("\nChecking cover image for comment-block close sequences \"#>\" (0x23, 0x3E).\n\n"
               "Image will be progressively recompressed first; dimensions will only be reduced if needed.\n\n", stdout);

    const int xform_op = getTransformOp(exifOrientation(image_file_vec).value_or(1));
    const ImageSize oriented_size = isAxisSwappingTransform(xform_op)
        ? ImageSize{ initial.size.height, initial.size.width } : initial.size;

    CandidateSearchState search_state{ embed_tail, {} };
    std::optional<DecodedImage> source_opt;
    int recompress_start_quality = START_QUALITY;

    if (compressedScanByteCount(image_file_vec) >= SKIP_LOSSLESS_SCAN_BYTES) {
        DecodedImage decoded = decodeJpeg(image_file_vec, encoder, initial.size);
        if (xform_op != TJXOP_NONE) {
            encoder.charge(checkedPixelCount(decoded.size.width, decoded.size.height));
            decoded = orientPixels(std::move(decoded), xform_op);
        }
        source_opt = std::move(decoded);
    } else {
        std::string_view lossless_subsamp = "Unknown";
        auto oriented_source = optimizeImage(image_file_vec, encoder, initial, xform_op, &lossless_subsamp);
        replaceLeadingMetadataWithCleanJfif(image_file_vec);
        const ProgressSnapshot initial_snap = oriented_source
            ? [&] {
                const auto& cand = encodeCandidates(START_QUALITY).front();
                return ProgressSnapshot{
                    "Recompress", cand.chroma, cand.mode, START_QUALITY,
                    oriented_size.width, oriented_size.height
                };
            }()
            : ProgressSnapshot{
                "Optimize", lossless_subsamp, "Lossless", std::nullopt,
                oriented_size.width, oriented_size.height
            };
        if (evaluateCandidateSpan(image_file_vec, oriented_size, image_file_vec, encoder, search_state, initial_snap) ==
            CandidateStatus::AcceptClean) {
            return;
        }
        if (oriented_source) {
            recompress_start_quality = START_QUALITY - qualityStepForEncodedSize(
                image_file_vec.size(), encoder.max_encoded_size, START_QUALITY);
            source_opt = std::move(*oriented_source);
        } else {
            source_opt = decodeJpeg(image_file_vec, encoder, oriented_size);
        }
    }

    if (recompressSameDimensionsUntilCommentBlockFree(image_file_vec, *source_opt, encoder, search_state, recompress_start_quality)) return;
    if (resizeUntilCommentBlockFree(image_file_vec, *source_opt, encoder, search_state)) return;

    if (encoder.terminal && encoder.pending_terminal_progress) {
        const auto snap = *encoder.pending_terminal_progress;
        encoder.pending_terminal_progress.reset();
        renderEncodeProgress(encoder, snap);
    }
    const std::string summary = search_state.rejections.formatSummary();
    std::fprintf(stderr, "\n\nImage Compatibility Error:\n\nNo cover candidate passed all compatibility checks (%s).\n", summary.c_str());
    throw std::runtime_error("Try another image or use an editor such as GIMP to manually reduce (scale) image dimensions.");
}
