#pragma once

#if defined(__GNUC__) && !defined(__clang__) && __GNUC__ < 14
#  error "jpws requires GCC >= 14 (for C++23 library support). Please upgrade your compiler."
#elif defined(__clang__) && __clang_major__ < 18
#  error "jpws requires Clang >= 18 with libstdc++ 14+. Please upgrade your compiler."
#endif

#include <array>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

constexpr std::size_t MAX_IMAGE_FILE_SIZE = 5 * 1024 * 1024;
constexpr int MAX_COVER_IMAGE_DIMENSION = 8'192;
constexpr std::size_t MAX_COVER_IMAGE_PIXELS = 25'000'000;

constexpr std::size_t ICC_PROFILE_TEMPLATE_SIZE = 430;
constexpr std::size_t MAX_PROFILE_SEGMENT_SIZE = 10 * 1024;
constexpr std::size_t MIN_SCRIPT_FILE_SIZE = 10;
// X-Twitter caps the APP2 (FFE2) ICC profile segment length field at 10 KiB
// (segment_size = profile_size - 2 = 428 + script_size + padding). Leaving no
// spare room here is safe because the only lengths whose unpadded big-endian
// sizes contain "#>" (8594 and 8610 bytes) sit well below 9812, so their
// 1-byte neutral padding cannot overflow MAX_PROFILE_SEGMENT_SIZE.
constexpr std::size_t MAX_SCRIPT_FILE_SIZE = MAX_PROFILE_SEGMENT_SIZE + 2 - ICC_PROFILE_TEMPLATE_SIZE;
constexpr std::size_t UTF8_BOM_SIZE = 3;
constexpr std::size_t TAIL_PATCH_BYTE_COUNT = 10;

enum class Option : unsigned char { None, Alt };

template <typename T>
struct DefaultInitAllocator : std::allocator<T> {
    using std::allocator<T>::allocator;

    template <typename U>
    void construct(U* ptr) noexcept(std::is_nothrow_default_constructible_v<U>) {
        ::new (static_cast<void*>(ptr)) U;
    }

    template <typename U, typename... Args>
    void construct(U* ptr, Args&&... args) {
        std::allocator_traits<std::allocator<T>>::construct(
            static_cast<std::allocator<T>&>(*this), ptr, std::forward<Args>(args)...);
    }
};

using Byte = std::uint8_t;
using vBytes = std::vector<Byte, DefaultInitAllocator<Byte>>;

constexpr std::array<Byte, UTF8_BOM_SIZE> UTF8_BOM_SIG{ 0xEF, 0xBB, 0xBF };

[[nodiscard]] constexpr bool hasUtf8Bom(std::span<const Byte> bytes) noexcept {
    return bytes.size() >= UTF8_BOM_SIZE &&
           bytes[0] == UTF8_BOM_SIG[0] && bytes[1] == UTF8_BOM_SIG[1] && bytes[2] == UTF8_BOM_SIG[2];
}

[[nodiscard]] constexpr std::span<const Byte> stripUtf8Bom(std::span<const Byte> bytes) noexcept {
    return hasUtf8Bom(bytes) ? bytes.subspan(UTF8_BOM_SIZE) : bytes;
}

[[nodiscard]] constexpr bool isUnsafeDisplayCodepoint(char32_t cp) noexcept {
    return cp < 0x20U || cp == 0x7FU || (cp >= 0x80U && cp <= 0x9FU) ||
           cp == 0x061CU || cp == 0x200EU || cp == 0x200FU ||
           (cp >= 0x202AU && cp <= 0x202EU) || cp == 0x2028U || cp == 0x2029U ||
           (cp >= 0x2066U && cp <= 0x2069U);
}

struct Utf8Step {
    char32_t codepoint = 0;
    std::size_t advance = 1;
    bool valid = false;
};

// RFC 3629 UTF-8 decoder with Unicode maximal ill-formed subpart length (1..3).
[[nodiscard]] constexpr Utf8Step decodeUtf8Step(std::string_view text, std::size_t i) noexcept {
    const std::size_t n = text.size();
    const auto at = [&](std::size_t k) noexcept {
        return static_cast<std::uint32_t>(static_cast<unsigned char>(text[k]));
    };
    const std::uint32_t b0 = at(i);
    if (b0 < 0x80U) return { static_cast<char32_t>(b0), 1, true };

    std::size_t len = 0;
    std::uint32_t lo = 0x80U, hi = 0xBFU, mask = 0;
    if (b0 >= 0xC2U && b0 <= 0xDFU) {
        len = 2; mask = 0x1FU;
    } else if (b0 >= 0xE0U && b0 <= 0xEFU) {
        len = 3; mask = 0x0FU;
        lo = (b0 == 0xE0U) ? 0xA0U : 0x80U;
        hi = (b0 == 0xEDU) ? 0x9FU : 0xBFU;
    } else if (b0 >= 0xF0U && b0 <= 0xF4U) {
        len = 4; mask = 0x07U;
        lo = (b0 == 0xF0U) ? 0x90U : 0x80U;
        hi = (b0 == 0xF4U) ? 0x8FU : 0xBFU;
    } else {
        return { 0, 1, false };
    }

    if (i + 1 >= n) return { 0, 1, false };
    const std::uint32_t b1 = at(i + 1);
    if (b1 < lo || b1 > hi) return { 0, 1, false };

    char32_t cp = static_cast<char32_t>(((b0 & mask) << 6) | (b1 & 0x3FU));
    for (std::size_t k = 2; k < len; ++k) {
        if (i + k >= n || (at(i + k) & 0xC0U) != 0x80U) return { 0, k, false };
        cp = static_cast<char32_t>((cp << 6) | (at(i + k) & 0x3FU));
    }
    return { cp, len, true };
}

[[nodiscard]] constexpr bool isValidUtf8(std::string_view text) noexcept {
    for (std::size_t i = 0; i < text.size(); ) {
        const Utf8Step step = decodeUtf8Step(text, i);
        if (!step.valid) return false;
        i += step.advance;
    }
    return true;
}

[[nodiscard]] constexpr bool isValidSafeUtf8(std::string_view text) noexcept {
    for (std::size_t i = 0; i < text.size(); ) {
        const Utf8Step step = decodeUtf8Step(text, i);
        if (!step.valid || isUnsafeDisplayCodepoint(step.codepoint)) return false;
        i += step.advance;
    }
    return true;
}

[[nodiscard]] inline std::string sanitizeForDisplay(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ) {
        const Utf8Step step = decodeUtf8Step(text, i);
        if (!step.valid || isUnsafeDisplayCodepoint(step.codepoint)) {
            out.push_back('?');
        } else {
            out.append(text.data() + i, step.advance);
        }
        i += step.advance;
    }
    return out;
}

template <typename Int>
[[nodiscard]] inline std::string intToDec(Int value) {
    char buf[32];
    const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), value);
    return ec == std::errc{} ? std::string(buf, ptr) : std::string{};
}

[[nodiscard]] constexpr std::string_view pathFilename(std::string_view path) noexcept {
    const std::size_t slash = path.rfind('/');
    return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

[[nodiscard]] constexpr std::string_view pathExtension(std::string_view path) noexcept {
    const std::string_view filename = pathFilename(path);
    if (filename.empty() || filename == "." || filename == "..") return {};
    const std::size_t dot = filename.rfind('.');
    return (dot == std::string_view::npos || dot == 0) ? std::string_view{} : filename.substr(dot);
}

[[nodiscard]] inline std::optional<int> flushStdoutErrno(int write_errno = 0) noexcept {
    errno = 0;
    const int rc = std::fflush(stdout);
    const int flush_err = errno;
    if (rc == 0 && std::ferror(stdout) == 0 && write_errno == 0) {
        return std::nullopt;
    }
    if (flush_err != 0) return flush_err;
    if (write_errno != 0) return write_errno;
    return EIO;
}
