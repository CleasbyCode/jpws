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
    // Reusable single-block scratch arena for stb_image_resize2. Under normal
    // builds, stbir makes a single allocation per resize; reusing one grow-only
    // buffer eliminates repeated mmap/munmap churn across the resize ladder.
    // Under ASan (STBIR__SEPARATE_ALLOCATIONS), extra concurrent allocations
    // fall back to std::malloc/std::free transparently.
    struct StbirScratchArena {
        void* buffer = nullptr;
        std::size_t capacity = 0;
        bool in_use = false;

        StbirScratchArena() = default;
        ~StbirScratchArena() { std::free(buffer); }
        StbirScratchArena(const StbirScratchArena&) = delete;
        StbirScratchArena& operator=(const StbirScratchArena&) = delete;

        void* allocate(std::size_t size) noexcept {
            const std::size_t req = size == 0 ? 1 : size;
            if (!in_use) {
                if (req > capacity) {
                    void* grown = std::realloc(buffer, req);
                    if (grown == nullptr) {
                        return nullptr;
                    }
                    buffer = grown;
                    capacity = req;
                }
                in_use = true;
                return buffer;
            }
            return std::malloc(req);
        }

        void deallocate(void* ptr) noexcept {
            if (ptr == nullptr) {
                return;
            }
            if (ptr == buffer) {
                in_use = false;
                return;
            }
            std::free(ptr);
        }
    };

    void* jpwsStbirMalloc(std::size_t size, void* user_data) noexcept {
        if (user_data != nullptr) {
            return static_cast<StbirScratchArena*>(user_data)->allocate(size);
        }
        return std::malloc(size == 0 ? 1 : size);
    }

    void jpwsStbirFree(void* ptr, void* user_data) noexcept {
        if (user_data != nullptr) {
            static_cast<StbirScratchArena*>(user_data)->deallocate(ptr);
            return;
        }
        std::free(ptr);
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
    constexpr int MAX_WARNING_FREE_RECOMPRESS_LOOKAHEAD = 8;
    constexpr int MAX_WARNING_FREE_RESIZE_LOOKAHEAD = 16;
    constexpr auto TERMINAL_PROGRESS_MIN_INTERVAL = std::chrono::milliseconds(100);
    // Performance heuristics for large/noisy covers: when entropy-coded scan
    // data is already large, lossless progressive re-coding or fine quality/size
    // steps are unlikely to avoid "#>" quickly, so we skip lossless re-coding or
    // widen search steps. These are heuristic trade-offs, not guarantees that a
    // smaller-step or lossless candidate could not exist.
    constexpr std::size_t SKIP_LOSSLESS_SCAN_BYTES = 1'048'576; // 1 MiB heuristic threshold
    constexpr std::size_t COARSE_STEP_BYTES_LARGE  = 1'572'864; // 1.5 MiB heuristic threshold
    constexpr std::size_t COARSE_STEP_BYTES_MEDIUM =   786'432; // 768 KiB heuristic threshold
    constexpr std::size_t COARSE_STEP_BYTES_SMALL  =   524'288; // 512 KiB heuristic threshold
    constexpr int PROGRESSIVE_JPEG_FLAGS = TJFLAG_PROGRESSIVE;
    constexpr int DECODE_PIXEL_FORMAT = TJPF_RGB;
    constexpr int DECODE_BYTES_PER_PIXEL = 3;
    constexpr stbir_pixel_layout RESIZE_PIXEL_LAYOUT = STBIR_RGB;
    constexpr auto COMMENT_BLOCK_CLOSE_SIG = std::to_array<Byte>({ 0x23, 0x3E });
    constexpr auto DEFAULT_TAIL_BYTES = std::to_array<Byte>({
        0x9e, 0x23, 0x3e, 0x0d, 0x23, 0x00, 0x00, 0x20, 0x20, 0x00
    });
    constexpr auto ALT_TAIL_BYTES = std::to_array<Byte>({
        0x00, 0x20, 0x20, 0x00, 0x00, 0x23, 0x3E, 0x0D, 0x23, 0x9e
    });
    constexpr auto CLEAN_JFIF_SIG = std::to_array<Byte>({
        0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 0x4A, 0x46, 0x49, 0x46,
        0x00, 0x01, 0x01, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00
    });

    struct ImageSize {
        int width = 0;
        int height = 0;
    };

    struct JpegSegment {
        Byte marker = 0;
        std::size_t marker_offset = 0;
        std::size_t payload_offset = 0;
        std::size_t payload_size = 0;
    };

    constexpr Byte JPEG_MARKER_SOS = 0xDA;
    constexpr Byte JPEG_MARKER_DQT = 0xDB;
    constexpr Byte JPEG_MARKER_APP1 = 0xE1;

    [[nodiscard]] bool containsCommentBlockClose(std::span<const Byte> jpg) {
        if (jpg.size() < 2) {
            return false;
        }

        const Byte* cursor = jpg.data();
        const Byte* const last_candidate = jpg.data() + (jpg.size() - 1);

        while (cursor < last_candidate) {
            const auto remaining = static_cast<std::size_t>(last_candidate - cursor);
            const void* hit = std::memchr(cursor, COMMENT_BLOCK_CLOSE_SIG[0], remaining);
            if (hit == nullptr) {
                return false;
            }

            const auto* pos = static_cast<const Byte*>(hit);
            if (pos[1] == COMMENT_BLOCK_CLOSE_SIG[1]) {
                return true;
            }

            cursor = pos + 1;
        }

        return false;
    }

    [[nodiscard]] std::optional<uint16_t> readBigEndian16(std::span<const Byte> bytes, std::size_t offset) {
        if (offset > bytes.size() || bytes.size() - offset < 2) {
            return std::nullopt;
        }

        return static_cast<uint16_t>((static_cast<uint16_t>(bytes[offset]) << 8) |
                                     static_cast<uint16_t>(bytes[offset + 1]));
    }

    // TEM (0x01) and RST0..RST7 (0xD0..0xD7) carry no length field.
    // SOI (0xD8) and EOI (0xD9) are intentionally excluded so header walking
    // stops on an early EOI or rejects a stray SOI inside the header.
    [[nodiscard]] bool markerHasNoPayload(Byte marker) noexcept {
        return marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7);
    }

    struct JpegMarkerToken {
        std::size_t marker_offset = 0;
        Byte marker = 0;
    };

    // Consume a 0xFF marker prefix (including any 0xFF fill bytes) at `pos`
    // and return the marker byte plus its starting offset.
    [[nodiscard]] std::optional<JpegMarkerToken> nextJpegMarker(std::span<const Byte> jpg, std::size_t& pos) noexcept {
        if (pos >= jpg.size() || jpg[pos] != 0xFF) {
            return std::nullopt;
        }
        const std::size_t marker_offset = pos;
        while (pos < jpg.size() && jpg[pos] == 0xFF) {
            ++pos;
        }
        if (pos >= jpg.size()) {
            return std::nullopt;
        }
        return JpegMarkerToken{ .marker_offset = marker_offset, .marker = jpg[pos++] };
    }

    template <typename Predicate>
    [[nodiscard]] std::optional<JpegSegment> findJpegHeaderSegment(std::span<const Byte> jpg, Predicate predicate) {
        if (jpg.size() < 2 || jpg[0] != 0xFF || jpg[1] != 0xD8) {
            return std::nullopt;
        }

        std::size_t pos = 2;

        while (pos < jpg.size()) {
            const auto token = nextJpegMarker(jpg, pos);
            if (!token) {
                return std::nullopt;
            }
            const Byte marker = token->marker;

            if (marker == 0x00 || marker == 0xD8 || marker == 0xD9) {
                return std::nullopt;
            }

            if (markerHasNoPayload(marker)) {
                continue;
            }

            const auto segment_length_opt = readBigEndian16(jpg, pos);
            if (!segment_length_opt) {
                return std::nullopt;
            }

            const std::size_t segment_length = *segment_length_opt;
            if (!jpegSegmentFits(pos, segment_length, jpg.size())) {
                return std::nullopt;
            }

            const std::size_t payload_offset = pos + 2;
            const JpegSegment segment{
                .marker = marker,
                .marker_offset = token->marker_offset,
                .payload_offset = payload_offset,
                .payload_size = segment_length - 2
            };

            if (predicate(segment)) {
                return segment;
            }

            if (marker == JPEG_MARKER_SOS) {
                return std::nullopt;
            }

            pos += segment_length;
        }

        return std::nullopt;
    }

    [[nodiscard]] std::size_t checkedPixelCount(int width, int height) {
        if (width <= 0 || height <= 0) {
            throw std::runtime_error("Image Error: Invalid image dimensions.");
        }

        const auto pixel_count = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
        if (pixel_count > MAX_COVER_IMAGE_PIXELS) {
            throw std::runtime_error("Image Error: Pixel count exceeds the supported maximum of 25 megapixels.");
        }

        return pixel_count;
    }

    void validateImageDimensions(int width, int height) {
        if (width < MIN_COVER_IMAGE_DIMENSION || height < MIN_COVER_IMAGE_DIMENSION) {
            throw std::runtime_error("Image Error: Dimensions are too small.\nFor platform compatibility, cover image must be at least 400px for both width and height.");
        }

        if (width > MAX_COVER_IMAGE_DIMENSION || height > MAX_COVER_IMAGE_DIMENSION) {
            throw std::runtime_error(
                "Image Error: Dimensions exceed the supported maximum of " + intToDec(MAX_COVER_IMAGE_DIMENSION) + "px.");
        }

        (void)checkedPixelCount(width, height);
    }

    [[nodiscard]] std::size_t checkedPixelBufferSize(int width, int height, int bytes_per_pixel) {
        if (bytes_per_pixel <= 0) {
            throw std::runtime_error("Image Error: Invalid pixel format.");
        }

        const auto pixel_count = checkedPixelCount(width, height);
        if (pixel_count > std::numeric_limits<std::size_t>::max() / static_cast<std::size_t>(bytes_per_pixel)) {
            throw std::runtime_error("Image dimensions too large for pixel buffer allocation.");
        }

        return pixel_count * static_cast<std::size_t>(bytes_per_pixel);
    }

    struct TiffReader {
        std::span<const Byte> bytes;
        bool little_endian = false;

        [[nodiscard]] std::optional<uint16_t> read16(std::size_t offset) const {
            if (offset > bytes.size() || bytes.size() - offset < 2) {
                return std::nullopt;
            }

            if (little_endian) {
                return static_cast<uint16_t>(static_cast<uint16_t>(bytes[offset]) |
                                             (static_cast<uint16_t>(bytes[offset + 1]) << 8));
            }

            return static_cast<uint16_t>((static_cast<uint16_t>(bytes[offset]) << 8) |
                                         static_cast<uint16_t>(bytes[offset + 1]));
        }

        [[nodiscard]] std::optional<uint32_t> read32(std::size_t offset) const {
            if (offset > bytes.size() || bytes.size() - offset < 4) {
                return std::nullopt;
            }

            if (little_endian) {
                return static_cast<uint32_t>(bytes[offset]) |
                       (static_cast<uint32_t>(bytes[offset + 1]) << 8) |
                       (static_cast<uint32_t>(bytes[offset + 2]) << 16) |
                       (static_cast<uint32_t>(bytes[offset + 3]) << 24);
            }

            return (static_cast<uint32_t>(bytes[offset]) << 24) |
                   (static_cast<uint32_t>(bytes[offset + 1]) << 16) |
                   (static_cast<uint32_t>(bytes[offset + 2]) << 8) |
                   static_cast<uint32_t>(bytes[offset + 3]);
        }
    };

    [[nodiscard]] std::optional<bool> tiffIsLittleEndian(std::span<const Byte> tiff_data) {
        if (tiff_data.size() < 2) {
            return std::nullopt;
        }
        if (tiff_data[0] == 'I' && tiff_data[1] == 'I') {
            return true;
        }
        if (tiff_data[0] == 'M' && tiff_data[1] == 'M') {
            return false;
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<uint16_t> exifOrientation(std::span<const Byte> jpg) {
        constexpr std::size_t EXIF_HEADER_SIZE = 6;
        constexpr auto EXIF_SIG = std::to_array<Byte>({'E', 'x', 'i', 'f', '\0', '\0'});

        const auto exif_segment = findJpegHeaderSegment(jpg, [&](const JpegSegment& segment) {
            return segment.marker == JPEG_MARKER_APP1 &&
                   segment.payload_size >= EXIF_HEADER_SIZE &&
                   std::ranges::equal(jpg.subspan(segment.payload_offset, EXIF_HEADER_SIZE), EXIF_SIG);
        });

        if (!exif_segment) {
            return std::nullopt;
        }

        std::span<const Byte> payload = jpg.subspan(exif_segment->payload_offset, exif_segment->payload_size);
        std::span<const Byte> tiff_data = payload.subspan(EXIF_HEADER_SIZE);

        if (tiff_data.size() < 8) return std::nullopt;

        // byte_order_opt is empty only when the TIFF byte-order mark is neither
        // "II" nor "MM"; both endiannesses are otherwise supported. (Testing the
        // optional here, not the bool it holds.)
        const auto byte_order_opt = tiffIsLittleEndian(tiff_data);
        if (!byte_order_opt) return std::nullopt;

        const TiffReader tiff{ .bytes = tiff_data, .little_endian = *byte_order_opt };

        if (tiff.read16(2) != 0x002A) return std::nullopt;

        const auto ifd_offset = tiff.read32(4);
        if (!ifd_offset) return std::nullopt;

        if (*ifd_offset < 8 ||
            static_cast<std::size_t>(*ifd_offset) > tiff_data.size() ||
            tiff_data.size() - static_cast<std::size_t>(*ifd_offset) < 2) {
            return std::nullopt;
        }

        const auto entry_count = tiff.read16(*ifd_offset);
        if (!entry_count) return std::nullopt;

        const std::size_t entries_offset = static_cast<std::size_t>(*ifd_offset) + 2;

        constexpr uint16_t TAG_ORIENTATION = 0x0112;
        constexpr uint16_t TIFF_TYPE_SHORT = 3;
        constexpr std::size_t ENTRY_SIZE = 12;

        // Bound the loop to the number of entries that actually fit — guards
        // against a malicious entry_count larger than the payload allows.
        const std::size_t max_entries =
            (tiff_data.size() - entries_offset) / ENTRY_SIZE;
        const std::size_t bounded_count =
            std::min<std::size_t>(*entry_count, max_entries);

        for (std::size_t i = 0, current_entry = entries_offset; i < bounded_count; ++i, current_entry += ENTRY_SIZE) {
            const auto tag_id = tiff.read16(current_entry);
            if (tag_id == TAG_ORIENTATION) {
                const auto type = tiff.read16(current_entry + 2);
                const auto count = tiff.read32(current_entry + 4);
                const auto value = tiff.read16(current_entry + 8);

                if (!type || !count || !value ||
                    *type != TIFF_TYPE_SHORT || *count != 1) {
                    return std::nullopt;
                }
                return value;
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] int getTransformOp(uint16_t orientation) {
        switch (orientation) {
            case 2: return TJXOP_HFLIP;
            case 3: return TJXOP_ROT180;
            case 4: return TJXOP_VFLIP;
            case 5: return TJXOP_TRANSPOSE;
            case 6: return TJXOP_ROT90;
            case 7: return TJXOP_TRANSVERSE;
            case 8: return TJXOP_ROT270;
            default: return TJXOP_NONE;
        }
    }

    // Move-only owner of a TurboJPEG instance (tjhandle is void*).
    struct TJHandleDeleter {
        static void operator()(tjhandle handle) noexcept { (void)tjDestroy(handle); }
    };
    using TJHandle = std::unique_ptr<void, TJHandleDeleter>;

    [[nodiscard]] TJHandle makeHandle(tjhandle raw_handle, std::string_view init_name) {
        if (!raw_handle) {
            throw std::runtime_error(std::string(init_name) + " failed.");
        }
        return TJHandle(raw_handle);
    }

    [[nodiscard]] unsigned long toTurboJpegSize(std::size_t size) {
        if (size == 0 || size > static_cast<std::size_t>(std::numeric_limits<unsigned long>::max())) {
            throw std::runtime_error("Image Error: JPEG buffer size is unsupported by TurboJPEG.");
        }
        return static_cast<unsigned long>(size);
    }

    [[nodiscard]] ImageSize readJpegSize(
        tjhandle handle,
        std::span<const Byte> jpg,
        std::string_view error_prefix,
        int* subsamp_out = nullptr) {
        ImageSize size{};
        int jpeg_subsamp = 0;
        int jpeg_colorspace = 0;

        if (tjDecompressHeader3(
                handle,
                jpg.data(),
                toTurboJpegSize(jpg.size()),
                &size.width,
                &size.height,
                &jpeg_subsamp,
                &jpeg_colorspace) != 0) {
            throw std::runtime_error(std::string(error_prefix) + ": " + tjGetErrorStr2(handle));
        }

        if (jpeg_colorspace != TJCS_YCbCr && jpeg_colorspace != TJCS_GRAY) {
            throw std::runtime_error(
                "Image Error: Unsupported JPEG colorspace. Only YCbCr and grayscale JPEG images are supported.");
        }

        validateImageDimensions(size.width, size.height);
        if (subsamp_out != nullptr) {
            *subsamp_out = jpeg_subsamp;
        }
        return size;
    }

    struct TJFreeDeleter {
        static void operator()(unsigned char* buffer) noexcept { tjFree(buffer); }
    };

    // TurboJPEG takes its output buffer as unsigned char**: std::out_ptr hands
    // it an empty buffer to fill, std::inout_ptr one it may reuse or replace.
    struct TJBuffer {
        std::unique_ptr<unsigned char, TJFreeDeleter> data;
        unsigned long capacity = 0;

        void reserve(unsigned long required) {
            if (required == 0 || required > static_cast<unsigned long>(std::numeric_limits<int>::max())) {
                throw std::runtime_error("Image Error: JPEG output buffer size is unsupported.");
            }
            if (required <= capacity) {
                return;
            }
            unsigned char* replacement = tjAlloc(static_cast<int>(required));
            if (replacement == nullptr) {
                throw std::runtime_error("Image Error: Unable to allocate JPEG output buffer.");
            }
            data.reset(replacement);
            capacity = required;
        }
    };

    [[nodiscard]] std::optional<std::size_t> pixelWorkLimit(const char* setting) {
        if (setting == nullptr) return DEFAULT_MAX_PIXEL_WORK;
        const std::string_view text(setting);
        std::size_t limit = 0;
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), limit);
        if (error != std::errc{} || end != text.data() + text.size()) {
            throw std::runtime_error("JPWS_MAX_PIXEL_WORK must be a non-negative integer (0 disables the limit).");
        }
        return limit == 0 ? std::nullopt : std::optional<std::size_t>(limit);
    }

    struct JpegHeaderInfo {
        ImageSize size{};
        int subsamp = 0;
    };

    struct ProgressSnapshot {
        std::string_view phase;
        std::string_view chroma;
        std::string_view mode;
        int quality = 0;
        int width = 0;
        int height = 0;
    };

    struct JpegEncoder {
        TJHandle compressor{};
        TJHandle decompressor{};
        TJBuffer buffer;
        StbirScratchArena resize_arena;
        std::size_t max_encoded_size = MAX_IMAGE_FILE_SIZE;
        // Weighted pixel-operation work limit (decode, transform, orient, encode,
        // resize, and candidate coefficient inspection).
        std::optional<std::size_t> remaining_pixel_work;
        JpegPipelineStats stats{};
        std::size_t candidates_evaluated = 0;
        unsigned progress_updates = 0;
        std::chrono::steady_clock::time_point last_terminal_render{};
        std::optional<ProgressSnapshot> pending_terminal_progress;
        bool terminal = ::isatty(STDOUT_FILENO) == 1;
        bool terminal_rendered = false;

        [[nodiscard]] tjhandle compressorHandle() {
            if (!compressor) {
                compressor = makeHandle(tjInitCompress(), "tjInitCompress()");
            }
            return compressor.get();
        }

        [[nodiscard]] tjhandle decompressorHandle() {
            if (!decompressor) {
                decompressor = makeHandle(tjInitDecompress(), "tjInitDecompress()");
            }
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

        return std::span<Byte>(buffer.data.get(), static_cast<std::size_t>(byte_count));
    }

    struct DecodedImage {
        ImageSize size{};
        vBytes pixels;
    };

    struct EncodeCandidate {
        int subsamp = TJSAMP_444;
        int flags = PROGRESSIVE_JPEG_FLAGS;
        std::string_view chroma;
        std::string_view mode;
    };

    constexpr auto ENCODE_CANDIDATES = std::to_array<EncodeCandidate>({
        EncodeCandidate{ .subsamp = TJSAMP_444, .flags = PROGRESSIVE_JPEG_FLAGS | TJFLAG_FASTDCT, .chroma = "4:4:4", .mode = "Fast" },
        EncodeCandidate{ .subsamp = TJSAMP_444, .flags = PROGRESSIVE_JPEG_FLAGS | TJFLAG_ACCURATEDCT, .chroma = "4:4:4", .mode = "Accurate" }
    });

    [[nodiscard]] std::span<const EncodeCandidate> encodeCandidates(int quality_val) {
        // libjpeg-turbo uses accurate DCT for quality >= 96, even when FASTDCT
        // is requested. Below that, default DCT duplicates explicit FASTDCT.
        const std::span<const EncodeCandidate> candidates(ENCODE_CANDIDATES);
        return quality_val >= 96 ? candidates.subspan(1) : candidates;
    }

    void validateJpegQuality(int quality_val) {
        if (quality_val < MIN_JPEG_QUALITY || quality_val > MAX_JPEG_QUALITY) {
            throw std::runtime_error("Image Error: JPEG quality value is outside the supported range.");
        }
    }

    void renderEncodeProgress(JpegEncoder& encoder, const ProgressSnapshot& snap) {
        // Leave the cursor on the seventh row; subsequent terminal updates
        // return to the first row. State belongs to this image's encoder.
        if (encoder.terminal && encoder.terminal_rendered) {
            std::fputs("\x1b[6A", stdout);
        }
        const char* const clear = encoder.terminal ? "\r\x1b[K" : "";
        const char* const suffix = encoder.terminal ? "" : "\n\n";
        std::fprintf(
            stdout,
            "%sImage Status: %.*s\n\n"
            "%sChroma Subsampling [%.*s] Mode: %.*s\n\n"
            "%sQuality: %d%%\n\n"
            "%sDimensions: %dx%d%s",
            clear, static_cast<int>(snap.phase.size()), snap.phase.data(),
            clear, static_cast<int>(snap.chroma.size()), snap.chroma.data(),
            static_cast<int>(snap.mode.size()), snap.mode.data(),
            clear, snap.quality,
            clear, snap.width, snap.height, suffix);
        if (encoder.terminal) {
            encoder.terminal_rendered = true;
            std::fflush(stdout);
        }
    }

    void printEncodeProgress(JpegEncoder& encoder, std::string_view phase,
                             const EncodeCandidate& candidate, int quality, int width, int height) {
        const auto update = encoder.progress_updates++;
        const ProgressSnapshot snap{
            .phase = phase,
            .chroma = candidate.chroma,
            .mode = candidate.mode,
            .quality = quality,
            .width = width,
            .height = height
        };
        if (!encoder.terminal) {
            if (update % 25 != 0) return;
            renderEncodeProgress(encoder, snap);
            return;
        }

        const auto now = std::chrono::steady_clock::now();
        if (!encoder.terminal_rendered ||
            (now - encoder.last_terminal_render) >= TERMINAL_PROGRESS_MIN_INTERVAL) {
            encoder.last_terminal_render = now;
            encoder.pending_terminal_progress.reset();
            renderEncodeProgress(encoder, snap);
        } else {
            encoder.pending_terminal_progress = snap;
        }
    }

    void flushPendingProgress(JpegEncoder& encoder) {
        if (encoder.terminal && encoder.pending_terminal_progress.has_value()) {
            const ProgressSnapshot snap = *encoder.pending_terminal_progress;
            encoder.pending_terminal_progress.reset();
            renderEncodeProgress(encoder, snap);
        }
    }

    [[nodiscard]] std::span<Byte> compressPixelsToEncoderBuffer(
        std::span<const Byte> pixels,
        ImageSize size,
        JpegEncoder& encoder,
        int quality_val,
        const EncodeCandidate& candidate) {

        validateJpegQuality(quality_val);

        if (pixels.size() != checkedPixelBufferSize(size.width, size.height, DECODE_BYTES_PER_PIXEL)) {
            throw std::runtime_error("Image Error: Pixel buffer does not match image dimensions.");
        }
        if ((candidate.flags & TJFLAG_PROGRESSIVE) == 0) {
            throw std::runtime_error("Internal Error: JPEG compression candidate is not progressive.");
        }

        encoder.charge(checkedPixelCount(size.width, size.height));
        ++encoder.stats.encodes;

        // Reuse the largest output allocation across all qualities and sizes.
        encoder.buffer.reserve(tjBufSize(size.width, size.height, candidate.subsamp));
        unsigned long jpegSize = encoder.buffer.capacity;
        const tjhandle handle = encoder.compressorHandle();

        if (tjCompress2(
                handle,
                pixels.data(),
                size.width,
                0,
                size.height,
                DECODE_PIXEL_FORMAT,
                std::inout_ptr(encoder.buffer.data),
                &jpegSize,
                candidate.subsamp,
                quality_val,
                candidate.flags | TJFLAG_NOREALLOC) != 0) {
            throw std::runtime_error(std::string("tjCompress2: ") + tjGetErrorStr2(handle));
        }

        return checkedTJBufferSpan(encoder.buffer, jpegSize);
    }

    void compressPixelsToJpeg(
        vBytes& image_file_vec,
        std::span<const Byte> pixels,
        ImageSize size,
        JpegEncoder& encoder,
        int quality_val,
        const EncodeCandidate& candidate) {

        const auto encoded = compressPixelsToEncoderBuffer(pixels, size, encoder, quality_val, candidate);
        image_file_vec.assign(encoded.begin(), encoded.end());
    }

    [[nodiscard]] DecodedImage decodeJpeg(
        std::span<const Byte> jpg,
        JpegEncoder& encoder,
        ImageSize image_size) {
        const tjhandle handle = encoder.decompressorHandle();

        encoder.charge(checkedPixelCount(image_size.width, image_size.height));
        ++encoder.stats.decodes;

        vBytes decoded_image_vec(checkedPixelBufferSize(image_size.width, image_size.height, DECODE_BYTES_PER_PIXEL));

        if (tjDecompress2(
                handle,
                jpg.data(),
                toTurboJpegSize(jpg.size()),
                decoded_image_vec.data(),
                image_size.width,
                0,
                image_size.height,
                DECODE_PIXEL_FORMAT,
                TJFLAG_LIMITSCANS | TJFLAG_STOPONWARNING) != 0) {
            throw std::runtime_error(std::string("tjDecompress2: ") + tjGetErrorStr2(handle));
        }

        return DecodedImage{
            .size = image_size,
            .pixels = std::move(decoded_image_vec)
        };
    }

    [[nodiscard]] bool isAxisSwappingTransform(int operation) noexcept {
        return operation == TJXOP_TRANSPOSE || operation == TJXOP_ROT90 ||
               operation == TJXOP_TRANSVERSE || operation == TJXOP_ROT270;
    }

    // Swapping axes of a 4:1:1 (4x1) JPEG yields a 4:4:1 (1x4) subsampling
    // layout that TurboJPEG 2.x cannot identify in tjDecompressHeader3().
    // Fall back to pixel orientation for axis-swapping 4:1:1 transforms so
    // behavior is consistent across TurboJPEG versions and decoders.
    [[nodiscard]] bool transformSubsamplingSupported(int operation, int subsamp) noexcept {
        if (subsamp == TJSAMP_411 && isAxisSwappingTransform(operation)) {
            return false;
        }
        return true;
    }

    [[nodiscard]] bool transformIsPerfect(int operation, ImageSize size, int subsamp) {
        if (operation == TJXOP_NONE || operation == TJXOP_TRANSPOSE) {
            return true;
        }
        // A legal JPEG can use sampling factors outside TurboJPEG's named
        // presets. Preserve those images and use pixel transforms when needed.
        if (subsamp < 0 || subsamp >= TJ_NUMSAMP) {
            return false;
        }
        const bool complete_columns = size.width % tjMCUWidth[subsamp] == 0;
        const bool complete_rows = size.height % tjMCUHeight[subsamp] == 0;
        switch (operation) {
            case TJXOP_HFLIP:
            case TJXOP_ROT270: return complete_columns;
            case TJXOP_VFLIP:
            case TJXOP_ROT90: return complete_rows;
            case TJXOP_ROT180:
            case TJXOP_TRANSVERSE: return complete_columns && complete_rows;
            default: return true;
        }
    }

    [[nodiscard]] DecodedImage orientPixels(DecodedImage source, int operation) {
        if (operation == TJXOP_NONE) {
            return source;
        }

        const auto width = static_cast<std::size_t>(source.size.width);
        const auto height = static_cast<std::size_t>(source.size.height);
        constexpr std::size_t BPP = DECODE_BYTES_PER_PIXEL;

        // Non-transposing orientations run in-place with zero extra allocation.
        if (operation == TJXOP_VFLIP) {
            const std::size_t row_bytes = width * BPP;
            Byte* const data = source.pixels.data();
            for (std::size_t y = 0; y < height / 2; ++y) {
                std::swap_ranges(data + y * row_bytes,
                                 data + (y + 1) * row_bytes,
                                 data + (height - 1 - y) * row_bytes);
            }
            return source;
        }
        if (operation == TJXOP_HFLIP) {
            const std::size_t row_bytes = width * BPP;
            Byte* const data = source.pixels.data();
            for (std::size_t y = 0; y < height; ++y) {
                Byte* const row = data + y * row_bytes;
                for (std::size_t x = 0; x < width / 2; ++x) {
                    Byte* const lhs = row + x * BPP;
                    Byte* const rhs = row + (width - 1 - x) * BPP;
                    std::swap(lhs[0], rhs[0]);
                    std::swap(lhs[1], rhs[1]);
                    std::swap(lhs[2], rhs[2]);
                }
            }
            return source;
        }
        if (operation == TJXOP_ROT180) {
            const std::size_t total_pixels = width * height;
            Byte* const data = source.pixels.data();
            for (std::size_t idx = 0; idx < total_pixels / 2; ++idx) {
                Byte* const lhs = data + idx * BPP;
                Byte* const rhs = data + (total_pixels - 1 - idx) * BPP;
                std::swap(lhs[0], rhs[0]);
                std::swap(lhs[1], rhs[1]);
                std::swap(lhs[2], rhs[2]);
            }
            return source;
        }

        bool flip_x = false;
        bool flip_y = false;
        switch (operation) {
            case TJXOP_TRANSPOSE:  break;
            case TJXOP_ROT90:      flip_x = true; break;
            case TJXOP_TRANSVERSE: flip_x = true; flip_y = true; break;
            case TJXOP_ROT270:     flip_y = true; break;
            default: throw std::runtime_error("Internal Error: Invalid image orientation transform.");
        }

        const ImageSize target_size{source.size.height, source.size.width};
        const auto target_width = static_cast<std::size_t>(target_size.width);
        DecodedImage result{target_size, vBytes(source.pixels.size())};
        const Byte* const src_data = source.pixels.data();
        Byte* const dst_data = result.pixels.data();

        // Tile transposes in 32x32 pixel blocks to keep strided destination
        // writes resident in L1 cache and avoid TLB thrashing on large images.
        constexpr int TILE_DIM = 32;
        for (int tile_y = 0; tile_y < source.size.height; tile_y += TILE_DIM) {
            const int y_end = std::min(tile_y + TILE_DIM, source.size.height);
            for (int tile_x = 0; tile_x < source.size.width; tile_x += TILE_DIM) {
                const int x_end = std::min(tile_x + TILE_DIM, source.size.width);
                for (int y = tile_y; y < y_end; ++y) {
                    const int target_x = flip_x ? target_size.width - 1 - y : y;
                    const std::size_t src_row = static_cast<std::size_t>(y) * width;
                    for (int x = tile_x; x < x_end; ++x) {
                        const int target_y = flip_y ? target_size.height - 1 - x : x;
                        const std::size_t src_off = (src_row + static_cast<std::size_t>(x)) * BPP;
                        const std::size_t dst_off =
                            (static_cast<std::size_t>(target_y) * target_width +
                             static_cast<std::size_t>(target_x)) * BPP;
                        dst_data[dst_off]     = src_data[src_off];
                        dst_data[dst_off + 1] = src_data[src_off + 1];
                        dst_data[dst_off + 2] = src_data[src_off + 2];
                    }
                }
            }
        }
        return result;
    }

    [[nodiscard]] std::optional<DecodedImage> optimizeImage(
        vBytes& jpg_vec,
        JpegEncoder& encoder,
        JpegHeaderInfo header,
        int xform_op) {
        if (jpg_vec.empty()) {
            throw std::runtime_error("JPG image is empty!");
        }

        tjtransform xform{};
        xform.op = xform_op;
        xform.options = TJXOPT_COPYNONE | TJXOPT_PERFECT | TJXOPT_PROGRESSIVE;

        const auto pixel_fallback = [&]() -> DecodedImage {
            DecodedImage decoded = decodeJpeg(jpg_vec, encoder, header.size);
            if (xform.op != TJXOP_NONE) {
                encoder.charge(checkedPixelCount(decoded.size.width, decoded.size.height));
            }
            DecodedImage oriented = orientPixels(std::move(decoded), xform.op);
            compressPixelsToJpeg(jpg_vec, oriented.pixels, oriented.size, encoder,
                                 START_QUALITY, encodeCandidates(START_QUALITY).front());
            return oriented;
        };

        // Moving a partial MCU from the right/bottom to the left/top cannot be
        // lossless, and some axis-swapping transforms (e.g. 4:1:1 -> 4:4:1)
        // produce subsampling layouts unsupported by TurboJPEG 2.x. Transform
        // decoded pixels instead of cropping edges or emitting unreadable JPEGs.
        if (!transformIsPerfect(xform.op, header.size, header.subsamp) ||
            !transformSubsamplingSupported(xform.op, header.subsamp)) {
            return pixel_fallback();
        }

        encoder.charge(checkedPixelCount(header.size.width, header.size.height));
        ++encoder.stats.transforms;

        auto transformer = makeHandle(tjInitTransform(), "tjInitTransform()");
        TJBuffer dstBuffer;
        unsigned long dstSize = 0;

        if (tjTransform(
                transformer.get(),
                jpg_vec.data(),
                toTurboJpegSize(jpg_vec.size()),
                1,
                std::out_ptr(dstBuffer.data),
                &dstSize,
                &xform,
                TJFLAG_LIMITSCANS | TJFLAG_STOPONWARNING) != 0) {
            throw std::runtime_error(std::string("Image Error: ") + tjGetErrorStr2(transformer.get()));
        }

        // Validate that the transformed candidate's header and subsampling are
        // readable by TurboJPEG before overwriting `jpg_vec`; if not (e.g. an
        // exotic subsampling layout after transpose), fall back to orienting
        // the preserved original pixels.
        const auto transformed = checkedTJBufferSpan(dstBuffer, dstSize);
        ImageSize transformed_size{};
        int transformed_subsamp = 0;
        int transformed_colorspace = 0;
        if (tjDecompressHeader3(
                encoder.decompressorHandle(),
                transformed.data(),
                toTurboJpegSize(transformed.size()),
                &transformed_size.width,
                &transformed_size.height,
                &transformed_subsamp,
                &transformed_colorspace) != 0 ||
            (transformed_colorspace != TJCS_YCbCr && transformed_colorspace != TJCS_GRAY) ||
            transformed_size.width < MIN_COVER_IMAGE_DIMENSION ||
            transformed_size.height < MIN_COVER_IMAGE_DIMENSION) {
            return pixel_fallback();
        }

        jpg_vec.assign(transformed.begin(), transformed.end());
        return std::nullopt;
    }

    [[nodiscard]] std::optional<ImageSize> resizedImageSize(ImageSize source, int decrease_dims_val) {
        const int short_dimension = std::min(source.width, source.height);
        if (decrease_dims_val < 0 || decrease_dims_val > short_dimension - MIN_COVER_IMAGE_DIMENSION) {
            return std::nullopt;
        }

        // Scale both axes by the same ratio, reducing the shorter axis by the
        // requested amount. Round the other axis to its nearest whole pixel.
        const std::int64_t scaled_short = short_dimension - decrease_dims_val;
        return ImageSize{
            static_cast<int>((source.width * scaled_short + short_dimension / 2) / short_dimension),
            static_cast<int>((source.height * scaled_short + short_dimension / 2) / short_dimension)
        };
    }

    [[nodiscard]] std::span<Byte> resizeImageToEncoderBuffer(
        const DecodedImage& source,
        ImageSize target_size,
        vBytes& resize_scratch,
        JpegEncoder& encoder,
        int quality_val,
        const EncodeCandidate& candidate) {

        validateJpegQuality(quality_val);
        const auto [new_width, new_height] = target_size;

        printEncodeProgress(encoder, "Resize", candidate, quality_val, new_width, new_height);

        encoder.charge(checkedPixelCount(source.size.width, source.size.height) +
                       checkedPixelCount(new_width, new_height));
        ++encoder.stats.resizes;
        resize_scratch.resize(checkedPixelBufferSize(new_width, new_height, DECODE_BYTES_PER_PIXEL));

        STBIR_RESIZE resize;
        stbir_resize_init(
            &resize,
            source.pixels.data(), source.size.width, source.size.height, 0,
            resize_scratch.data(), new_width, new_height, 0,
            RESIZE_PIXEL_LAYOUT, STBIR_TYPE_UINT8_SRGB);
        stbir_set_user_data(&resize, &encoder.resize_arena);
        if (!stbir_resize_extended(&resize)) {
            throw std::runtime_error("stbir_resize_uint8_srgb failed.");
        }

        return compressPixelsToEncoderBuffer(
            resize_scratch,
            target_size,
            encoder,
            quality_val,
            candidate);
    }

    [[nodiscard]] std::size_t findRequiredDqtOffset(std::span<const Byte> jpg) {
        const auto dqt = findJpegHeaderSegment(jpg, [](const JpegSegment& segment) static {
            return segment.marker == JPEG_MARKER_DQT;
        });

        if (!dqt) {
            throw std::runtime_error("Image File Error: No DQT segment found (corrupt or unsupported JPG).");
        }

        return dqt->marker_offset;
    }

    // Count actual entropy-coded scan bytes across all scans up to EOI,
    // excluding marker segments, inter-scan headers/tables, restart markers,
    // EOI itself, and any trailing bytes after EOI.
    [[nodiscard]] std::size_t compressedScanByteCount(std::span<const Byte> jpg) noexcept {
        if (jpg.size() < 4 || jpg[0] != 0xFF || jpg[1] != 0xD8) {
            return 0;
        }

        std::size_t pos = 2;
        std::size_t entropy_bytes = 0;
        bool in_scan = false;

        while (pos < jpg.size()) {
            if (in_scan) {
                const void* next_ff = std::memchr(jpg.data() + pos, 0xFF, jpg.size() - pos);
                if (next_ff == nullptr) {
                    entropy_bytes += jpg.size() - pos;
                    break;
                }
                const std::size_t ff_pos = static_cast<std::size_t>(
                    static_cast<const Byte*>(next_ff) - jpg.data());
                entropy_bytes += ff_pos - pos;
                pos = ff_pos;
            }

            const auto token = nextJpegMarker(jpg, pos);
            if (!token) {
                break;
            }
            const Byte marker = token->marker;
            if (in_scan && marker == 0x00) {
                // Stuffed 0xFF 0x00 belongs to the entropy-coded stream.
                entropy_bytes += pos - token->marker_offset;
                continue;
            }
            if (in_scan && marker >= 0xD0 && marker <= 0xD7) {
                continue;
            }
            if (marker == 0x00 || marker == 0xD8 || marker == 0xD9) {
                break;
            }
            const bool was_in_scan = in_scan;
            in_scan = false;
            if (markerHasNoPayload(marker)) {
                if (was_in_scan) {
                    break;
                }
                continue;
            }
            const auto length_opt = readBigEndian16(jpg, pos);
            if (!length_opt || !jpegSegmentFits(pos, *length_opt, jpg.size())) {
                break;
            }
            pos += *length_opt;
            if (marker == JPEG_MARKER_SOS) {
                in_scan = true;
            }
        }

        return entropy_bytes;
    }

    // Replaces everything before the first DQT segment with a minimal JFIF header,
    // discarding APPn metadata (EXIF/ICC/etc.), in-place without allocating a
    // second multi-megabyte buffer. PRECONDITION: the DQT must precede SOF/DHT.
    void replaceLeadingMetadataWithCleanJfif(vBytes& image_file_vec, tjhandle decompressor) {
        const std::size_t dqt_pos = findRequiredDqtOffset(image_file_vec);

        if (dqt_pos == CLEAN_JFIF_SIG.size() &&
            std::ranges::equal(
                std::span<const Byte>(image_file_vec).first(CLEAN_JFIF_SIG.size()),
                CLEAN_JFIF_SIG)) {
            return;
        }

        if (dqt_pos >= CLEAN_JFIF_SIG.size()) {
            const std::size_t tail_bytes = image_file_vec.size() - dqt_pos;
            if (dqt_pos > CLEAN_JFIF_SIG.size()) {
                std::memmove(
                    image_file_vec.data() + CLEAN_JFIF_SIG.size(),
                    image_file_vec.data() + dqt_pos,
                    tail_bytes);
                image_file_vec.resize(CLEAN_JFIF_SIG.size() + tail_bytes);
            }
            std::ranges::copy(CLEAN_JFIF_SIG, image_file_vec.begin());
        } else {
            const std::size_t old_size = image_file_vec.size();
            const std::size_t tail_bytes = old_size - dqt_pos;
            const std::size_t delta = CLEAN_JFIF_SIG.size() - dqt_pos;
            image_file_vec.resize(old_size + delta);
            std::memmove(
                image_file_vec.data() + CLEAN_JFIF_SIG.size(),
                image_file_vec.data() + dqt_pos,
                tail_bytes);
            std::ranges::copy(CLEAN_JFIF_SIG, image_file_vec.begin());
        }

        (void)readJpegSize(decompressor, image_file_vec, "Image Error");
    }

    [[nodiscard]] int maxResizeAttemptsForSource(ImageSize source) noexcept {
        const int max_decrease = std::min(source.width, source.height) - MIN_COVER_IMAGE_DIMENSION;
        if (max_decrease <= 0) {
            return 0;
        }
        return std::min(max_decrease, MAX_RESIZE_ATTEMPTS);
    }

    [[nodiscard]] int decreaseDimsForResizeAttempt(ImageSize source, int attempt) noexcept {
        const int max_decrease = std::min(source.width, source.height) - MIN_COVER_IMAGE_DIMENSION;
        if (max_decrease <= MAX_RESIZE_ATTEMPTS) {
            return attempt;
        }
        // Span [1 .. max_decrease] monotonically across [1 .. MAX_RESIZE_ATTEMPTS]
        // so high-resolution covers can shrink all the way to the 400px floor.
        return 1 + static_cast<int>(
            (static_cast<std::int64_t>(attempt - 1) * (max_decrease - 1)) / (MAX_RESIZE_ATTEMPTS - 1));
    }

    // Overflow-free equivalent of `encoded_size > cap + extra`.
    [[nodiscard]] constexpr bool exceedsCapBy(
        std::size_t encoded_size,
        std::size_t cap,
        std::size_t extra) noexcept {
        return encoded_size > cap && encoded_size - cap > extra;
    }

    [[nodiscard]] bool shouldSkipAlternateDct(std::size_t encoded_size, std::size_t max_encoded_size) noexcept {
        return exceedsCapBy(encoded_size, max_encoded_size, max_encoded_size / 20) ||
               encoded_size > COARSE_STEP_BYTES_MEDIUM;
    }

    [[nodiscard]] int qualityStepForEncodedSize(
        std::size_t encoded_size,
        std::size_t max_encoded_size,
        int current_quality) noexcept {
        int step = 1;
        if (exceedsCapBy(encoded_size, max_encoded_size, max_encoded_size) ||
            encoded_size > COARSE_STEP_BYTES_LARGE) {
            step = 6;
        } else if (exceedsCapBy(encoded_size, max_encoded_size, (max_encoded_size / 20) * 3) ||
                   encoded_size > COARSE_STEP_BYTES_MEDIUM) {
            step = 3;
        }

        // Always test MIN_SAME_DIMENSION_QUALITY before leaving original dimensions.
        if (current_quality > MIN_SAME_DIMENSION_QUALITY &&
            current_quality - step < MIN_SAME_DIMENSION_QUALITY) {
            return current_quality - MIN_SAME_DIMENSION_QUALITY;
        }
        return step;
    }

    [[nodiscard]] int resizeAttemptStepForEncodedSize(
        std::size_t encoded_size,
        std::size_t max_encoded_size,
        int current_attempt,
        int max_attempts,
        bool have_fallback) noexcept {
        if (have_fallback) {
            return 1;
        }

        int step = 1;
        if (exceedsCapBy(encoded_size, max_encoded_size, max_encoded_size) ||
            encoded_size > COARSE_STEP_BYTES_LARGE) {
            step = 24;
        } else if (exceedsCapBy(encoded_size, max_encoded_size, (max_encoded_size / 20) * 3) ||
                   encoded_size > COARSE_STEP_BYTES_MEDIUM) {
            step = 10;
        } else if (encoded_size > COARSE_STEP_BYTES_SMALL) {
            step = 4;
        }

        // Never jump past the final attempt (400px floor) before testing it.
        if (current_attempt < max_attempts && current_attempt + step > max_attempts) {
            return max_attempts - current_attempt;
        }
        return step;
    }

    enum class CandidateStatus { Reject, FallbackSaved, AcceptClean };

    struct CandidateRejectionFlags {
        bool over_size_limit = false;
        bool comment_block_close = false;
        bool tail_unsuitable = false;
        bool tail_decode_fatal = false;

        [[nodiscard]] std::string formatSummary() const {
            std::string reasons;
            const auto append_reason = [&](bool seen, std::string_view label) {
                if (!seen) return;
                if (!reasons.empty()) reasons.append(", ");
                reasons.append(label);
            };
            append_reason(over_size_limit, "exceeded output size limit");
            append_reason(comment_block_close, "contained \"#>\" sequence");
            append_reason(tail_unsuitable, "final scan unsuitable for tail patch");
            append_reason(tail_decode_fatal, "fatal JPEG decode error after tail patch");
            if (reasons.empty()) {
                return "no valid candidates were produced";
            }
            return reasons;
        }
    };

    struct FallbackCandidate {
        vBytes bytes;
        ImageSize size{};
    };

    struct CandidateSearchState {
        std::optional<Option> tail_option;
        std::optional<FallbackCandidate> fallback;
        CandidateRejectionFlags rejections{};
    };

    struct FallbackLookahead {
        int limit = 0;
        int remaining = -1;

        explicit FallbackLookahead(int max_lookahead, bool already_have_fallback) noexcept
            : limit(max_lookahead), remaining(already_have_fallback ? max_lookahead : -1) {}

        [[nodiscard]] bool advance(CandidateStatus status) noexcept {
            if (status == CandidateStatus::FallbackSaved && remaining < 0) {
                remaining = limit;
                return false;
            }
            if (remaining > 0) {
                return --remaining == 0;
            }
            return false;
        }
    };

    [[nodiscard]] CandidateStatus evaluateCandidateSpan(
        std::span<Byte> candidate_span,
        ImageSize candidate_size,
        vBytes& accepted_out,
        JpegEncoder& encoder,
        CandidateSearchState& state) {

        const std::size_t eval_pos = encoder.candidates_evaluated++;

        if (candidate_span.size() > encoder.max_encoded_size) {
            state.rejections.over_size_limit = true;
            return CandidateStatus::Reject;
        }
        if (containsCommentBlockClose(candidate_span)) {
            state.rejections.comment_block_close = true;
            return CandidateStatus::Reject;
        }

        vBytes cleaned_storage;
        std::span<Byte> active_span = candidate_span;
        if (active_span.size() < CLEAN_JFIF_SIG.size() ||
            !std::ranges::equal(active_span.first(CLEAN_JFIF_SIG.size()), CLEAN_JFIF_SIG)) {
            cleaned_storage.assign(active_span.begin(), active_span.end());
            replaceLeadingMetadataWithCleanJfif(cleaned_storage, encoder.decompressorHandle());
            active_span = cleaned_storage;
            if (active_span.size() > encoder.max_encoded_size) {
                state.rejections.over_size_limit = true;
                return CandidateStatus::Reject;
            }
            if (containsCommentBlockClose(active_span)) {
                state.rejections.comment_block_close = true;
                return CandidateStatus::Reject;
            }
        }

        const auto commit_accepted = [&] {
            encoder.stats.final_width = candidate_size.width;
            encoder.stats.final_height = candidate_size.height;
            if (!cleaned_storage.empty()) {
                accepted_out = std::move(cleaned_storage);
            } else if (accepted_out.data() != active_span.data() || accepted_out.size() != active_span.size()) {
                accepted_out.assign(active_span.begin(), active_span.end());
            }
        };

        if (!state.tail_option.has_value()) {
            commit_accepted();
            return CandidateStatus::AcceptClean;
        }

        const auto tail_bytes = tailBytesForOption(*state.tail_option);
        if (!tailPatchFits(active_span, tail_bytes.size())) {
            state.rejections.tail_unsuitable = true;
            return CandidateStatus::Reject;
        }

        encoder.charge(checkedPixelCount(candidate_size.width, candidate_size.height));
        ++encoder.stats.inspections;

        constexpr std::size_t EOI_SIZE = 2;
        const std::size_t patch_offset = active_span.size() - EOI_SIZE - tail_bytes.size();
        std::array<Byte, TAIL_PATCH_BYTE_COUNT> saved{};
        std::copy_n(active_span.data() + patch_offset, tail_bytes.size(), saved.data());
        std::ranges::copy(tail_bytes, active_span.data() + patch_offset);
        const JpegWarningSummary warnings = inspectJpegWarnings(active_span);
        std::ranges::copy(saved, active_span.data() + patch_offset);

        if (warnings.fatal_error) {
            state.rejections.tail_decode_fatal = true;
            return CandidateStatus::Reject;
        }
        if (!warnings.hasUnsafeTailWarning()) {
            commit_accepted();
            return CandidateStatus::AcceptClean;
        }
        if (!state.fallback.has_value()) {
            if (!encoder.stats.first_fallback_pos.has_value()) {
                encoder.stats.first_fallback_pos = eval_pos;
            }
            if (!cleaned_storage.empty()) {
                state.fallback = FallbackCandidate{ .bytes = std::move(cleaned_storage), .size = candidate_size };
            } else {
                state.fallback.emplace(FallbackCandidate{
                    .bytes = vBytes(active_span.begin(), active_span.end()),
                    .size = candidate_size
                });
            }
        }
        return CandidateStatus::FallbackSaved;
    }

    void commitFallbackCandidate(vBytes& image_file_vec, JpegEncoder& encoder, FallbackCandidate& fallback) {
        encoder.stats.final_width = fallback.size.width;
        encoder.stats.final_height = fallback.size.height;
        image_file_vec = std::move(fallback.bytes);
    }

    [[nodiscard]] bool recompressSameDimensionsUntilCommentBlockFree(
        vBytes& image_file_vec,
        const DecodedImage& source,
        JpegEncoder& encoder,
        CandidateSearchState& state,
        int start_quality = START_QUALITY) {

        FallbackLookahead lookahead(MAX_WARNING_FREE_RECOMPRESS_LOOKAHEAD, state.fallback.has_value());

        for (int quality_val = start_quality; quality_val >= MIN_SAME_DIMENSION_QUALITY; ) {
            std::size_t last_encoded_size = 0;
            for (const auto& candidate : encodeCandidates(quality_val)) {
                printEncodeProgress(encoder, "Recompress", candidate, quality_val, source.size.width, source.size.height);

                const auto encoded = compressPixelsToEncoderBuffer(
                    source.pixels,
                    source.size,
                    encoder,
                    quality_val,
                    candidate);
                last_encoded_size = encoded.size();

                const CandidateStatus status = evaluateCandidateSpan(
                    encoded, source.size, image_file_vec, encoder, state);
                if (status == CandidateStatus::AcceptClean) {
                    return true;
                }
                if (lookahead.advance(status) && state.fallback.has_value()) {
                    commitFallbackCandidate(image_file_vec, encoder, *state.fallback);
                    return true;
                }

                if (shouldSkipAlternateDct(last_encoded_size, encoder.max_encoded_size)) {
                    break;
                }
            }
            quality_val -= qualityStepForEncodedSize(last_encoded_size, encoder.max_encoded_size, quality_val);
        }
        return false;
    }

    [[nodiscard]] int resizeQualityForAttempt(int attempt) noexcept {
        return std::clamp(
            START_QUALITY - (((attempt - 1) / 15) * 2),
            MIN_JPEG_QUALITY,
            MAX_JPEG_QUALITY);
    }

    [[nodiscard]] bool resizeUntilCommentBlockFree(
        vBytes& image_file_vec,
        const DecodedImage& source,
        JpegEncoder& encoder,
        CandidateSearchState& state) {

        const int max_attempts = maxResizeAttemptsForSource(source.size);
        vBytes resize_scratch;
        FallbackLookahead lookahead(MAX_WARNING_FREE_RESIZE_LOOKAHEAD, false);

        for (int attempt = 1; attempt <= max_attempts; ) {
            const int decrease_dims_val = decreaseDimsForResizeAttempt(source.size, attempt);
            const auto target_size = resizedImageSize(source.size, decrease_dims_val);
            if (!target_size) {
                throw std::runtime_error("Image Compatibility Error: Unable to remove close-comment block sequences within the output size limit without shrinking below the 400px minimum.");
            }
            const int quality_val = resizeQualityForAttempt(attempt);
            const auto candidates = encodeCandidates(quality_val);
            const auto& candidate = candidates[static_cast<std::size_t>(attempt - 1) % candidates.size()];

            const auto encoded = resizeImageToEncoderBuffer(
                source, *target_size, resize_scratch, encoder, quality_val, candidate);

            const CandidateStatus status = evaluateCandidateSpan(
                encoded, *target_size, image_file_vec, encoder, state);
            if (status == CandidateStatus::AcceptClean) {
                return true;
            }
            if (lookahead.advance(status) && state.fallback.has_value()) {
                commitFallbackCandidate(image_file_vec, encoder, *state.fallback);
                return true;
            }

            attempt += resizeAttemptStepForEncodedSize(
                encoded.size(), encoder.max_encoded_size, attempt, max_attempts, state.fallback.has_value());
        }

        if (state.fallback.has_value()) {
            commitFallbackCandidate(image_file_vec, encoder, *state.fallback);
            return true;
        }

        return false;
    }
}

std::span<const Byte, TAIL_PATCH_BYTE_COUNT> tailBytesForOption(Option option) noexcept {
    return option == Option::Alt
        ? std::span<const Byte, TAIL_PATCH_BYTE_COUNT>(ALT_TAIL_BYTES)
        : std::span<const Byte, TAIL_PATCH_BYTE_COUNT>(DEFAULT_TAIL_BYTES);
}

bool tailPatchFits(std::span<const Byte> jpg, std::size_t count) noexcept {
    if (jpg.size() < 4 || jpg[0] != 0xFF || jpg[1] != 0xD8) return false;
    std::size_t pos = 2;
    std::size_t entropy_start = 0;
    bool in_scan = false;
    while (pos < jpg.size()) {
        if (in_scan && jpg[pos] != 0xFF) {
            ++pos;
            continue;
        }
        const auto token = nextJpegMarker(jpg, pos);
        if (!token) return false;
        const Byte marker = token->marker;
        if (in_scan && marker == 0x00) continue;
        if (in_scan && marker >= 0xD0 && marker <= 0xD7) {
            entropy_start = pos;
            continue;
        }
        if (marker == 0xD9) {
            if (!in_scan || pos != jpg.size() || pos - token->marker_offset != 2 ||
                token->marker_offset - entropy_start < count) return false;
            const std::size_t patch_start = token->marker_offset - count;
            // Do not leave half of an FF/00 stuffed pair before the patch.
            return patch_start == entropy_start || jpg[patch_start - 1] != 0xFF;
        }
        in_scan = false;
        if (marker == 0x00 || marker == 0xD8 || markerHasNoPayload(marker)) return false;
        const auto length_opt = readBigEndian16(jpg, pos);
        if (!length_opt || !jpegSegmentFits(pos, *length_opt, jpg.size())) return false;
        pos += *length_opt;
        if (marker == JPEG_MARKER_SOS) {
            in_scan = true;
            entropy_start = pos;
        }
    }
    return false;
}

void ensureImageCompatible(
    vBytes& image_file_vec,
    std::size_t max_encoded_size,
    std::optional<Option> tail_option,
    JpegPipelineStats* stats_out) {
    if (image_file_vec.size() < MIN_PROCESSABLE_JPEG_SIZE) {
        throw std::runtime_error("Image File Error: Image too small to process.");
    }

    JpegEncoder encoder;
    encoder.max_encoded_size = max_encoded_size;
    encoder.remaining_pixel_work = pixelWorkLimit(std::getenv("JPWS_MAX_PIXEL_WORK"));

    struct StatsFlusher {
        JpegEncoder& encoder;
        JpegPipelineStats* stats_out;
        ~StatsFlusher() {
            flushPendingProgress(encoder);
            if (stats_out != nullptr) {
                *stats_out = encoder.stats;
            }
        }
    } flusher{encoder, stats_out};

    JpegHeaderInfo initial_header{};
    initial_header.size = readJpegSize(
        encoder.decompressorHandle(), image_file_vec, "Image Error", &initial_header.subsamp);

    std::fputs("\nChecking cover image for comment-block close sequences \"#>\" (0x23, 0x3E).\n\n", stdout);
    std::fputs("Image will be progressively recompressed first; dimensions will only be reduced if needed.\n\n", stdout);

    const int xform_op = getTransformOp(exifOrientation(image_file_vec).value_or(1));
    const ImageSize oriented_size = isAxisSwappingTransform(xform_op)
        ? ImageSize{ .width = initial_header.size.height, .height = initial_header.size.width }
        : initial_header.size;
    const std::size_t scan_bytes = compressedScanByteCount(image_file_vec);

    CandidateSearchState search_state{ .tail_option = tail_option, .fallback = std::nullopt, .rejections = {} };
    std::optional<DecodedImage> source_opt;
    int recompress_start_quality = START_QUALITY;

    if (scan_bytes >= SKIP_LOSSLESS_SCAN_BYTES) {
        // Performance heuristic: when entropy-coded scan data reaches 1 MiB,
        // skip the initial lossless progressive tjTransform and decode the
        // original cover once for direct lossy progressive recompression.
        DecodedImage decoded = decodeJpeg(image_file_vec, encoder, initial_header.size);
        if (xform_op != TJXOP_NONE) {
            encoder.charge(checkedPixelCount(decoded.size.width, decoded.size.height));
            decoded = orientPixels(std::move(decoded), xform_op);
        }
        source_opt = std::move(decoded);
    } else {
        auto oriented_source = optimizeImage(image_file_vec, encoder, initial_header, xform_op);
        replaceLeadingMetadataWithCleanJfif(image_file_vec, encoder.decompressorHandle());

        if (evaluateCandidateSpan(image_file_vec, oriented_size, image_file_vec, encoder, search_state) ==
            CandidateStatus::AcceptClean) {
            return;
        }
        if (oriented_source) {
            // optimizeImage already encoded and evaluated the START_QUALITY
            // accurate-DCT candidate (the sole candidate at START_QUALITY).
            // Advance past it using its encoded size to avoid duplicate work.
            recompress_start_quality = START_QUALITY - qualityStepForEncodedSize(
                image_file_vec.size(), encoder.max_encoded_size, START_QUALITY);
            source_opt = std::move(*oriented_source);
        } else {
            source_opt = decodeJpeg(image_file_vec, encoder, oriented_size);
        }
    }

    const DecodedImage& source = *source_opt;

    if (recompressSameDimensionsUntilCommentBlockFree(
            image_file_vec, source, encoder, search_state, recompress_start_quality)) {
        return;
    }

    if (search_state.fallback.has_value()) {
        commitFallbackCandidate(image_file_vec, encoder, *search_state.fallback);
        return;
    }

    if (resizeUntilCommentBlockFree(image_file_vec, source, encoder, search_state)) {
        return;
    }

    const std::string rejection_summary = search_state.rejections.formatSummary();
    std::fprintf(
        stderr,
        "\n\nImage Compatibility Error:\n\nNo cover candidate passed all compatibility checks (%s).\n",
        rejection_summary.c_str());
    throw std::runtime_error("Try another image or use an editor such as GIMP to manually reduce (scale) image dimensions.");
}
