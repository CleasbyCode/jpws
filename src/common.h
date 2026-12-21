#pragma once

// ---------------------------------------------------------------------------
// Toolchain floor. jpws is distributed as source and built by each user, so
// fail early with a clear message rather than a wall of template errors when
// the compiler is too old. C++23 features used throughout include std::out_ptr,
// std::inout_ptr, std::ranges::contains, static operator(), and size_t literals
// (1uz), which require GCC 14+ or Clang 18+ with libstdc++ 14+.
// ---------------------------------------------------------------------------
#if defined(__GNUC__) && !defined(__clang__) && __GNUC__ < 14
#  error "jpws requires GCC >= 14 (for C++23 library support). Please upgrade your compiler."
#elif defined(__clang__) && __clang_major__ < 18
#  error "jpws requires Clang >= 18 with libstdc++ 14+. Please upgrade your compiler."
#endif

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <memory>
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

// The script is embedded inside the ICC profile segment, which is capped at
// MAX_PROFILE_SEGMENT_SIZE. The segment size field is measured from just after
// the 2-byte length field, so the full segment is (segment_size + 2) bytes; the
// fixed ICC_PROFILE_TEMPLATE contributes ICC_PROFILE_TEMPLATE_SIZE of that. What
// remains is the largest script that still fits: (10240 + 2) - 430 = 9812 bytes.
// NOTE: this leaves no headroom for the profile-size-field padding in
// buildProfilePayload (jpws.cpp); that is safe only because the byte patterns
// that trigger padding occur at fixed sizes well below this maximum. See the
// comment on that padding loop before changing this value or the template.
constexpr std::size_t MIN_SCRIPT_FILE_SIZE = 10;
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

using Byte   = std::uint8_t;
using vBytes = std::vector<Byte, DefaultInitAllocator<Byte>>;

constexpr std::array<Byte, UTF8_BOM_SIZE> UTF8_BOM_SIG{ 0xEF, 0xBB, 0xBF };

[[nodiscard]] constexpr bool hasUtf8Bom(std::span<const Byte> bytes) noexcept {
    return bytes.size() >= UTF8_BOM_SIZE &&
           bytes[0] == UTF8_BOM_SIG[0] &&
           bytes[1] == UTF8_BOM_SIG[1] &&
           bytes[2] == UTF8_BOM_SIG[2];
}

[[nodiscard]] constexpr std::span<const Byte> stripUtf8Bom(std::span<const Byte> bytes) noexcept {
    return hasUtf8Bom(bytes) ? bytes.subspan(UTF8_BOM_SIZE) : bytes;
}

// Code points unsafe in terminal diagnostics or filenames: ASCII C0/DEL,
// Unicode C1 controls (e.g. U+009B CSI, U+009D OSC), BiDi directional overrides
// and isolates (Trojan-Source / extension spoofing), and line/paragraph breaks.
[[nodiscard]] constexpr bool isUnsafeDisplayCodepoint(char32_t cp) noexcept {
    return cp < 0x20U || cp == 0x7FU ||
           (cp >= 0x80U && cp <= 0x9FU) ||
           cp == 0x061CU ||
           cp == 0x200EU || cp == 0x200FU ||
           (cp >= 0x202AU && cp <= 0x202EU) ||
           cp == 0x2028U || cp == 0x2029U ||
           (cp >= 0x2066U && cp <= 0x2069U);
}

struct Utf8Step {
    char32_t codepoint = 0;
    std::size_t advance = 1;
    bool valid = false;
};

// Decode one UTF-8 scalar value at `text[i]` per RFC 3629. On ill-formed bytes,
// `advance` equals the Unicode maximal ill-formed subpart length (1..3),
// matching Rust's `slice::utf8_chunks()` one-to-one.
[[nodiscard]] constexpr Utf8Step decodeUtf8Step(std::string_view text, std::size_t i) noexcept {
    const std::size_t n = text.size();
    const auto is_cont = [](std::uint32_t b) static noexcept {
        return (b & 0xC0U) == 0x80U;
    };
    const std::uint32_t b0 = static_cast<unsigned char>(text[i]);

    if (b0 < 0x80U) {
        return Utf8Step{ .codepoint = static_cast<char32_t>(b0), .advance = 1, .valid = true };
    }
    if (b0 >= 0xC2U && b0 <= 0xDFU) {
        if (i + 1 < n) {
            const std::uint32_t b1 = static_cast<unsigned char>(text[i + 1]);
            if (is_cont(b1)) {
                return Utf8Step{
                    .codepoint = static_cast<char32_t>(((b0 & 0x1FU) << 6) | (b1 & 0x3FU)),
                    .advance = 2,
                    .valid = true
                };
            }
        }
        return Utf8Step{ .codepoint = 0, .advance = 1, .valid = false };
    }
    if (b0 >= 0xE0U && b0 <= 0xEFU) {
        const std::uint32_t lo = (b0 == 0xE0U) ? 0xA0U : 0x80U;
        const std::uint32_t hi = (b0 == 0xEDU) ? 0x9FU : 0xBFU;
        if (i + 1 >= n) {
            return Utf8Step{ .codepoint = 0, .advance = 1, .valid = false };
        }
        const std::uint32_t b1 = static_cast<unsigned char>(text[i + 1]);
        if (b1 < lo || b1 > hi) {
            return Utf8Step{ .codepoint = 0, .advance = 1, .valid = false };
        }
        if (i + 2 >= n) {
            return Utf8Step{ .codepoint = 0, .advance = 2, .valid = false };
        }
        const std::uint32_t b2 = static_cast<unsigned char>(text[i + 2]);
        if (!is_cont(b2)) {
            return Utf8Step{ .codepoint = 0, .advance = 2, .valid = false };
        }
        return Utf8Step{
            .codepoint = static_cast<char32_t>(((b0 & 0x0FU) << 12) | ((b1 & 0x3FU) << 6) | (b2 & 0x3FU)),
            .advance = 3,
            .valid = true
        };
    }
    if (b0 >= 0xF0U && b0 <= 0xF4U) {
        const std::uint32_t lo = (b0 == 0xF0U) ? 0x90U : 0x80U;
        const std::uint32_t hi = (b0 == 0xF4U) ? 0x8FU : 0xBFU;
        if (i + 1 >= n) {
            return Utf8Step{ .codepoint = 0, .advance = 1, .valid = false };
        }
        const std::uint32_t b1 = static_cast<unsigned char>(text[i + 1]);
        if (b1 < lo || b1 > hi) {
            return Utf8Step{ .codepoint = 0, .advance = 1, .valid = false };
        }
        if (i + 2 >= n) {
            return Utf8Step{ .codepoint = 0, .advance = 2, .valid = false };
        }
        const std::uint32_t b2 = static_cast<unsigned char>(text[i + 2]);
        if (!is_cont(b2)) {
            return Utf8Step{ .codepoint = 0, .advance = 2, .valid = false };
        }
        if (i + 3 >= n) {
            return Utf8Step{ .codepoint = 0, .advance = 3, .valid = false };
        }
        const std::uint32_t b3 = static_cast<unsigned char>(text[i + 3]);
        if (!is_cont(b3)) {
            return Utf8Step{ .codepoint = 0, .advance = 3, .valid = false };
        }
        return Utf8Step{
            .codepoint = static_cast<char32_t>(
                ((b0 & 0x07U) << 18) | ((b1 & 0x3FU) << 12) | ((b2 & 0x3FU) << 6) | (b3 & 0x3FU)),
            .advance = 4,
            .valid = true
        };
    }
    return Utf8Step{ .codepoint = 0, .advance = 1, .valid = false };
}

[[nodiscard]] constexpr bool isValidUtf8(std::string_view text) noexcept {
    std::size_t i = 0;
    while (i < text.size()) {
        const Utf8Step step = decodeUtf8Step(text, i);
        if (!step.valid) {
            return false;
        }
        i += step.advance;
    }
    return true;
}

[[nodiscard]] constexpr bool isValidSafeUtf8(std::string_view text) noexcept {
    std::size_t i = 0;
    while (i < text.size()) {
        const Utf8Step step = decodeUtf8Step(text, i);
        if (!step.valid || isUnsafeDisplayCodepoint(step.codepoint)) {
            return false;
        }
        i += step.advance;
    }
    return true;
}

// Neutralize C0/C1 control characters, DEL, BiDi directional overrides/isolates,
// line/paragraph separators, and ill-formed UTF-8 bytes in untrusted text before
// embedding it in a diagnostic. Valid safe multi-byte UTF-8 displays intact.
[[nodiscard]] inline std::string sanitizeForDisplay(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    std::size_t i = 0;
    while (i < text.size()) {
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

// Locale-free decimal integer formatting without pulling in <format>/<locale>.
template <typename Int>
[[nodiscard]] inline std::string intToDec(Int value) {
    char buf[32];
    const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), value);
    return ec == std::errc{} ? std::string(buf, ptr) : std::string{};
}

// Zero-allocation POSIX filename and extension extraction matching C++17
// std::filesystem::path::filename() and extension() without heap component lists.
[[nodiscard]] constexpr std::string_view pathFilename(std::string_view path) noexcept {
    const std::size_t slash = path.rfind('/');
    return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

[[nodiscard]] constexpr std::string_view pathExtension(std::string_view path) noexcept {
    const std::string_view filename = pathFilename(path);
    if (filename.empty() || filename == "." || filename == "..") {
        return {};
    }
    const std::size_t dot = filename.rfind('.');
    if (dot == std::string_view::npos || dot == 0) {
        return {};
    }
    return filename.substr(dot);
}
