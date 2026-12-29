#include "common.h"
#include "args.h"
#include "file_utils.h"
#include "jpeg_process.h"
#include "jpeg_warning_check.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace {
    constexpr std::size_t JFIF_SIG_LENGTH = 20;
    constexpr std::size_t JFIF_COMMENT_BLOCK_INDEX = 0x0C;
    constexpr std::size_t SEGMENT_SIZE_FIELD_INDEX = 0x16;
    constexpr std::size_t PROFILE_SIZE_FIELD_INDEX = 0x26;
    constexpr std::size_t PWSH_INSERT_INDEX = 6;

    [[nodiscard]] std::size_t checkedAdd(std::size_t lhs, std::size_t rhs, std::string_view context) {
        if (lhs > std::numeric_limits<std::size_t>::max() - rhs) {
            throw std::runtime_error(std::string(context) + " size overflow.");
        }
        return lhs + rhs;
    }

    [[nodiscard]] std::size_t checkedSub(std::size_t lhs, std::size_t rhs, std::string_view context) {
        if (lhs < rhs) {
            throw std::runtime_error(std::string(context) + " size underflow.");
        }
        return lhs - rhs;
    }

    void writeBigEndian(vBytes& vec, std::size_t index, std::size_t value, std::size_t bytes) {
        if (bytes == 0 || bytes > sizeof(std::size_t)) {
            throw std::runtime_error("writeBigEndian: invalid byte count.");
        }
        if (index > vec.size() || bytes > vec.size() - index) {
            throw std::runtime_error("writeBigEndian: index out of bounds.");
        }
        if (bytes < sizeof(std::size_t) && value >= (1uz << (bytes * 8))) {
            throw std::runtime_error("writeBigEndian: value exceeds range for requested byte width.");
        }

        constexpr std::size_t BITS_PER_BYTE = 8;
        for (std::size_t byte_index = 0; byte_index < bytes; ++byte_index) {
            const std::size_t shift = (bytes - byte_index - 1) * BITS_PER_BYTE;
            vec[index + byte_index] = static_cast<Byte>((value >> shift) & 0xFF);
        }
    }

    constexpr auto ICC_PROFILE_TEMPLATE = std::to_array<Byte>({
        0xFF, 0xE2, 0x00, 0x00, 0x49, 0x43, 0x43, 0x5F, 0x50, 0x52, 0x4F, 0x46, 0x49, 0x4C, 0x45, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x5F, 0x6A, 0x70, 0x77,
        0x73, 0x5F, 0x00, 0x00, 0x6D, 0x6E, 0x74, 0x72, 0x52, 0x47, 0x42, 0x20, 0x58, 0x59, 0x5A, 0x20, 0x07, 0xE2, 0x00, 0x03, 0x00, 0x14, 0x00, 0x09, 0x00, 0x0E,
        0x00, 0x1D, 0x61, 0x63, 0x73, 0x70, 0x4D, 0x53, 0x46, 0x54, 0x00, 0x00, 0x00, 0x00, 0x73, 0x61, 0x77, 0x73, 0x63, 0x74, 0x72, 0x6C, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xF6, 0xD6, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0xD3, 0x2D, 0x68, 0x61, 0x6E, 0x64, 0xEB, 0x77,
        0x1F, 0x3C, 0xAA, 0x53, 0x51, 0x02, 0xE9, 0x3E, 0x28, 0x6C, 0x91, 0x46, 0xAE, 0x57, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x09, 0x64, 0x65, 0x73, 0x63, 0x00, 0x00,
        0x00, 0xF0, 0x00, 0x00, 0x00, 0x1C, 0x77, 0x74, 0x70, 0x74, 0x00, 0x00, 0x01, 0x0C, 0x00, 0x00, 0x00, 0x14, 0x72, 0x58, 0x59, 0x5A, 0x00, 0x00, 0x01, 0x20,
        0x00, 0x00, 0x00, 0x14, 0x67, 0x58, 0x59, 0x5A, 0x00, 0x00, 0x01, 0x34, 0x00, 0x00, 0x00, 0x14, 0x62, 0x58, 0x59, 0x5A, 0x00, 0x00, 0x01, 0x48, 0x00, 0x00,
        0x00, 0x14, 0x72, 0x54, 0x52, 0x43, 0x00, 0x00, 0x01, 0x5C, 0x00, 0x00, 0x00, 0x34, 0x67, 0x54, 0x52, 0x43, 0x00, 0x00, 0x01, 0x5C, 0x00, 0x00, 0x00, 0x34,
        0x62, 0x54, 0x52, 0x43, 0x00, 0x00, 0x01, 0x5C, 0x00, 0x00, 0x00, 0x34, 0x63, 0x70, 0x72, 0x74, 0x00, 0x00, 0x01, 0x90, 0x00, 0x00, 0x00, 0x01, 0x64, 0x65,
        0x73, 0x63, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05, 0x6E, 0x52, 0x47, 0x42, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x58, 0x59, 0x5A, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xF3, 0x54, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x16, 0xC9, 0x58, 0x59, 0x5A, 0x20, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x6F, 0xA0, 0x00, 0x00, 0x38, 0xF2, 0x00, 0x00, 0x03, 0x8F, 0x58, 0x59, 0x5A, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x62, 0x96,
        0x00, 0x00, 0xB7, 0x89, 0x00, 0x00, 0x18, 0xDA, 0x58, 0x59, 0x5A, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x24, 0xA0, 0x00, 0x00, 0x0F, 0x85, 0x00, 0x00,
        0xB6, 0xC4, 0x63, 0x75, 0x72, 0x76, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x14, 0x00, 0x00, 0x01, 0x07, 0x02, 0xB5, 0x05, 0x6B, 0x09, 0x36, 0x0E, 0x50,
        0x14, 0xB1, 0x1C, 0x80, 0x25, 0xC8, 0x30, 0xA1, 0x3D, 0x19, 0x4B, 0x40, 0x5B, 0x27, 0x6C, 0xDB, 0x80, 0x6B, 0x95, 0xE3, 0xAD, 0x50, 0xC6, 0xC2, 0xE2, 0x31,
        0xFF, 0xFF, 0x23, 0x3E, 0x63, 0x6C, 0x73, 0x3B, 0x0D, 0x0A, 0x3C, 0x23, 0x0D, 0x0A
    });

    [[nodiscard]] bool startsWith(std::span<const Byte> bytes, std::span<const Byte> prefix) {
        return bytes.size() >= prefix.size() &&
            std::ranges::equal(bytes.first(prefix.size()), prefix);
    }

    void rejectUnsupportedTextEncoding(std::span<const Byte> bytes) {
        // UTF-32 BOMs share a prefix with UTF-16, so check 4-byte BOMs first.
        constexpr auto UTF32_LE_BOM = std::to_array<Byte>({ 0xFF, 0xFE, 0x00, 0x00 });
        constexpr auto UTF32_BE_BOM = std::to_array<Byte>({ 0x00, 0x00, 0xFE, 0xFF });
        constexpr auto UTF16_LE_BOM = std::to_array<Byte>({ 0xFF, 0xFE });
        constexpr auto UTF16_BE_BOM = std::to_array<Byte>({ 0xFE, 0xFF });

        const std::span<const Byte> view(bytes);
        if (startsWith(view, UTF32_LE_BOM) || startsWith(view, UTF32_BE_BOM)) {
            throw std::runtime_error(
                "Script File Error: PowerShell script is UTF-32 encoded. "
                "Re-save the script as UTF-8 (with or without BOM).");
        }
        if (startsWith(view, UTF16_LE_BOM) || startsWith(view, UTF16_BE_BOM)) {
            throw std::runtime_error(
                "Script File Error: PowerShell script is UTF-16 encoded. "
                "Re-save the script as UTF-8 (with or without BOM).");
        }
        if (std::ranges::contains(view, Byte{0x00})) {
            throw std::runtime_error(
                "Script File Error: PowerShell script contains NUL bytes (possible headerless UTF-16/UTF-32 or binary data). "
                "Re-save the script as UTF-8 (with or without BOM).");
        }
        const std::string_view text(reinterpret_cast<const char*>(view.data()), view.size());
        if (!isValidUtf8(text)) {
            throw std::runtime_error(
                "Script File Error: PowerShell script is not valid UTF-8. "
                "Re-save the script as UTF-8 (with or without BOM).");
        }
    }

    enum class LeadingScriptConstruct : std::uint8_t {
        None,
        UsingStatement,
        ScriptAttribute,
        ParamBlock,
    };

    // The embedded script runs after the JPEG header and a leading "cls;" in
    // the polyglot, so constructs that PowerShell requires at the very start
    // of a script break parsing:
    //   - `using namespace/module/assembly/command` fails with UsingMustBeAtStartOfScript
    //   - script-level attributes (`[CmdletBinding()]`, `[OutputType(...)]`, or
    //     any `[...]` attributes before `param()`) cause a syntax error
    //   - a bare `param()` block cannot bind named parameters and may fail at runtime
    [[nodiscard]] LeadingScriptConstruct inspectLeadingScriptConstruct(std::span<const Byte> script) {
        const auto is_space = [](Byte b) static {
            return b == ' ' || b == '\t' || b == '\r' || b == '\n';
        };
        const auto is_ident = [](Byte b) static {
            return (b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z') ||
                   (b >= '0' && b <= '9') || b == '_';
        };
        const auto to_lower = [](Byte b) static -> Byte {
            return (b >= 'A' && b <= 'Z') ? static_cast<Byte>(b + 32) : b;
        };

        const std::size_t n = script.size();
        const auto skip_ws_and_comments = [&](std::size_t& idx) -> bool {
            while (idx < n) {
                if (is_space(script[idx])) {
                    ++idx;
                }
                else if (script[idx] == '<' && idx + 1 < n && script[idx + 1] == '#') {
                    idx += 2;
                    while (idx + 1 < n && !(script[idx] == '#' && script[idx + 1] == '>')) {
                        ++idx;
                    }
                    if (idx + 1 >= n) {
                        return false;
                    }
                    idx += 2;
                }
                else if (script[idx] == '#') {
                    while (idx < n && script[idx] != '\n' && script[idx] != '\r') {
                        ++idx;
                    }
                }
                else {
                    break;
                }
            }
            return true;
        };

        const auto matches_keyword = [&](std::size_t idx, std::string_view keyword) -> bool {
            if (n - idx < keyword.size()) {
                return false;
            }
            for (std::size_t k = 0; k < keyword.size(); ++k) {
                if (to_lower(script[idx + k]) != static_cast<Byte>(keyword[k])) {
                    return false;
                }
            }
            return idx + keyword.size() == n ||
                   (!is_ident(script[idx + keyword.size()]) && script[idx + keyword.size()] != '-');
        };

        const auto skip_attribute_block = [&](std::size_t& idx, bool& is_script_only_attr) -> bool {
            const std::size_t open_pos = idx;
            std::size_t depth = 0;
            while (idx < n) {
                const Byte ch = script[idx++];
                if (ch == '\'') {
                    while (idx < n) {
                        if (script[idx] == '\'') {
                            ++idx;
                            if (idx < n && script[idx] == '\'') {
                                ++idx;
                                continue;
                            }
                            break;
                        }
                        ++idx;
                    }
                }
                else if (ch == '"') {
                    while (idx < n) {
                        if (script[idx] == '`') {
                            idx += (idx + 1 < n) ? 2 : 1;
                            continue;
                        }
                        if (script[idx] == '"') {
                            ++idx;
                            if (idx < n && script[idx] == '"') {
                                ++idx;
                                continue;
                            }
                            break;
                        }
                        ++idx;
                    }
                }
                else if (ch == '[') {
                    ++depth;
                }
                else if (ch == ']') {
                    if (depth == 0) {
                        return false;
                    }
                    --depth;
                    if (depth == 0) {
                        std::size_t name_pos = open_pos + 1;
                        while (name_pos < idx - 1 && is_space(script[name_pos])) {
                            ++name_pos;
                        }
                        if (matches_keyword(name_pos, "cmdletbinding") ||
                            matches_keyword(name_pos, "outputtype")) {
                            is_script_only_attr = true;
                        }
                        return true;
                    }
                }
            }
            return false;
        };

        std::size_t i = 0;
        if (!skip_ws_and_comments(i)) {
            return LeadingScriptConstruct::None;
        }

        bool saw_attribute = false;
        bool saw_script_only_attribute = false;

        while (i < n) {
            if (matches_keyword(i, "using")) {
                std::size_t after = i + 5;
                if (after < n && (is_space(script[after]) || script[after] == '#' ||
                                  (script[after] == '<' && after + 1 < n && script[after + 1] == '#'))) {
                    if (!skip_ws_and_comments(after)) {
                        return LeadingScriptConstruct::None;
                    }
                    if (matches_keyword(after, "namespace") ||
                        matches_keyword(after, "module") ||
                        matches_keyword(after, "assembly") ||
                        matches_keyword(after, "command")) {
                        return LeadingScriptConstruct::UsingStatement;
                    }
                }
            }
            if (script[i] == '[') {
                bool is_script_only_attr = false;
                if (!skip_attribute_block(i, is_script_only_attr)) {
                    return LeadingScriptConstruct::None;
                }
                saw_attribute = true;
                saw_script_only_attribute = saw_script_only_attribute || is_script_only_attr;
                if (!skip_ws_and_comments(i)) {
                    return LeadingScriptConstruct::None;
                }
                continue;
            }
            break;
        }

        if (matches_keyword(i, "param")) {
            i += 5;
            if (skip_ws_and_comments(i) && i < n && script[i] == '(') {
                return saw_attribute
                    ? LeadingScriptConstruct::ScriptAttribute
                    : LeadingScriptConstruct::ParamBlock;
            }
        }

        if (saw_script_only_attribute) {
            return LeadingScriptConstruct::ScriptAttribute;
        }

        return LeadingScriptConstruct::None;
    }

    void rejectUnsupportedLeadingScriptConstruct(LeadingScriptConstruct construct) {
        if (construct == LeadingScriptConstruct::UsingStatement) {
            throw std::runtime_error(
                "Script Compatibility Error: PowerShell script starts with a \"using\" statement "
                "(using namespace/module/assembly/command), which must appear at the start of a script "
                "and fails to parse after the polyglot header (UsingMustBeAtStartOfScript). "
                "Use full type names, Import-Module, or Add-Type instead.");
        }
        if (construct == LeadingScriptConstruct::ScriptAttribute) {
            throw std::runtime_error(
                "Script Compatibility Error: PowerShell script starts with a script-level attribute "
                "(such as [CmdletBinding()] or [OutputType(...)] before param()), which causes a "
                "syntax error after the polyglot header. Remove the script attributes and param() block "
                "and read $args instead.");
        }
    }

    void warnIfScriptStartsWithParamBlock(LeadingScriptConstruct construct) {
        if (construct != LeadingScriptConstruct::ParamBlock) {
            return;
        }
        std::fputs(
            "\nWarning: PowerShell script begins with a param() block.\n"
            "\nparam() cannot be the first statement in the polyglot: the embedded script runs after a leading \"cls;\".\n"
            "\nBest case the script runs but named parameters (e.g. -Music) are ignored.\n"
            "\nWorst case it fails to run at all.\n"
            "\nRead $args instead, e.g.: $Music = $args -contains '-Music'\n"
            "\nGenerating the image anyway.\n",
            stderr);
    }

    struct ProfileSizes {
        std::size_t segment_size = 0;
        std::size_t profile_size = 0;
    };

    [[nodiscard]] ProfileSizes calculateProfileSizes(std::size_t profile_byte_count) {
        const std::size_t segment_size = checkedSub(
            checkedAdd(profile_byte_count, JFIF_SIG_LENGTH, "Profile segment"),
            SEGMENT_SIZE_FIELD_INDEX,
            "Profile segment");

        return ProfileSizes{
            .segment_size = segment_size,
            .profile_size = checkedSub(segment_size, 16, "ICC profile")
        };
    }

    static_assert(ICC_PROFILE_TEMPLATE.size() == ICC_PROFILE_TEMPLATE_SIZE);

    constexpr auto PROFILE_COMMENT_CLOSE = std::to_array<Byte>({ '#', '>' });
    constexpr std::size_t PROFILE_COMMENT_CLOSE_OFFSET = static_cast<std::size_t>(
        std::ranges::search(ICC_PROFILE_TEMPLATE, PROFILE_COMMENT_CLOSE).begin() -
        ICC_PROFILE_TEMPLATE.begin());
    static_assert(PROFILE_COMMENT_CLOSE_OFFSET + PROFILE_COMMENT_CLOSE.size() <= ICC_PROFILE_TEMPLATE.size());

    void validateProfileSizes(const ProfileSizes& sizes) {
        static_assert(MAX_PROFILE_SEGMENT_SIZE <= std::numeric_limits<uint16_t>::max());
        if (sizes.segment_size > MAX_PROFILE_SEGMENT_SIZE) {
            throw std::runtime_error("Segment Size Error: The profile segment (FFE2) exceeds the maximum size limit of 10KB.");
        }
    }

    [[nodiscard]] vBytes buildProfilePayload(std::span<const Byte> script_bytes) {
        if (script_bytes.size() < MIN_SCRIPT_FILE_SIZE) {
            throw std::runtime_error("Script File Error: PowerShell script is below minimum size.");
        }
        if (script_bytes.size() > MAX_SCRIPT_FILE_SIZE) {
            throw std::runtime_error("Script File Error: PowerShell script exceeds maximum size limit.");
        }

        static_assert(ICC_PROFILE_TEMPLATE.size() >= PWSH_INSERT_INDEX);

        constexpr std::size_t INSERT_POS = ICC_PROFILE_TEMPLATE.size() - PWSH_INSERT_INDEX;
        vBytes profile_vec;
        profile_vec.reserve(checkedAdd(ICC_PROFILE_TEMPLATE.size(), script_bytes.size() + 1, "ICC profile"));
        profile_vec.insert(profile_vec.end(), ICC_PROFILE_TEMPLATE.begin(), ICC_PROFILE_TEMPLATE.begin() + static_cast<std::ptrdiff_t>(INSERT_POS));
        profile_vec.insert(profile_vec.end(), script_bytes.begin(), script_bytes.end());
        profile_vec.insert(profile_vec.end(), ICC_PROFILE_TEMPLATE.begin() + static_cast<std::ptrdiff_t>(INSERT_POS), ICC_PROFILE_TEMPLATE.end());

        constexpr std::size_t PROFILE_SEGMENT_SIZE_FIELD = SEGMENT_SIZE_FIELD_INDEX - JFIF_SIG_LENGTH;
        constexpr std::size_t PROFILE_PROFILE_SIZE_FIELD = PROFILE_SIZE_FIELD_INDEX - JFIF_SIG_LENGTH;

        for (;;) {
            const ProfileSizes sizes = calculateProfileSizes(profile_vec.size());
            validateProfileSizes(sizes);
            writeBigEndian(profile_vec, PROFILE_SEGMENT_SIZE_FIELD, sizes.segment_size, 2);
            writeBigEndian(profile_vec, PROFILE_PROFILE_SIZE_FIELD, sizes.profile_size, 4);

            // A serialized size can itself spell "#>" (notably payload sizes
            // 8594 and 8610). Only the template's intended close may terminate
            // the opening comment. Pad inside the reopened trailing comment,
            // preserving both the script bytes and all ICC tag offsets.
            //
            // These collision sizes are fixed and lie well below the maximum
            // profile size, so padding headroom always exists in practice even
            // though MAX_SCRIPT_FILE_SIZE leaves none at the very top of the
            // range. validateProfileSizes() (called above, before any write)
            // still bounds this loop: if padding ever pushed the segment past
            // MAX_PROFILE_SEGMENT_SIZE it would throw rather than loop forever.
            const auto prefix = std::span<const Byte>(profile_vec).first(
                PROFILE_COMMENT_CLOSE_OFFSET + PROFILE_COMMENT_CLOSE.size());
            const auto first_close = std::ranges::search(prefix, PROFILE_COMMENT_CLOSE);
            if (static_cast<std::size_t>(first_close.begin() - prefix.begin()) == PROFILE_COMMENT_CLOSE_OFFSET) {
                break;
            }
            profile_vec.push_back(0);
        }

        return profile_vec;
    }

    void patchImageTail(vBytes& image_file_vec, Option option) {
        constexpr auto JPEG_EOI = std::to_array<Byte>({ 0xFF, 0xD9 });
        constexpr std::size_t TAIL_OFFSET = JPEG_EOI.size();
        static_assert(JFIF_SIG_LENGTH >= TAIL_PATCH_BYTE_COUNT + TAIL_OFFSET);

        const auto tail_bytes = tailBytesForOption(option);

        if (image_file_vec.size() < JFIF_SIG_LENGTH) {
            throw std::runtime_error("Image File Error: Image too small after processing to apply tail patch.");
        }

        if (!std::ranges::equal(
                std::span<const Byte>(image_file_vec).last(JPEG_EOI.size()),
                std::span<const Byte>(JPEG_EOI))) {
            throw std::runtime_error("Image File Error: Image does not end with a JPEG EOI marker.");
        }

        if (!tailPatchFits(image_file_vec, tail_bytes.size())) {
            throw std::runtime_error("Tail Patch Error: Final JPEG scan is too short or unsuitable for a safe tail patch. Try another cover image.");
        }

        std::ranges::copy(
            tail_bytes,
            image_file_vec.end() - static_cast<std::ptrdiff_t>(TAIL_OFFSET + tail_bytes.size()));
    }

    void writeJfifCommentBlock(vBytes& image_file_vec) {
        constexpr auto JFIF_COMMENT_BLOCK = std::to_array<Byte>({ 0x58, 0x54, 0x57, 0x0A, 0x3C, 0x23 });

        if (image_file_vec.size() < JFIF_COMMENT_BLOCK_INDEX + JFIF_COMMENT_BLOCK.size()) {
            throw std::runtime_error("Image File Error: Image too small to write JFIF comment block.");
        }

        std::ranges::copy(JFIF_COMMENT_BLOCK, image_file_vec.begin() + JFIF_COMMENT_BLOCK_INDEX);
    }

    [[nodiscard]] vBytes buildPolyglotOutputBytes(std::span<const Byte> image_file_vec, std::span<const Byte> profile_vec) {
        if (image_file_vec.size() < JFIF_SIG_LENGTH) {
            throw std::runtime_error("Image File Error: Image too small to write output.");
        }

        const auto output_size = checkedAdd(image_file_vec.size(), profile_vec.size(), "Output image");
        if (output_size > MAX_IMAGE_FILE_SIZE) {
            throw std::runtime_error("Image File Error: Output image exceeds the 5 MiB size limit.");
        }
        vBytes output_vec;
        output_vec.reserve(output_size);
        output_vec.insert(output_vec.end(), image_file_vec.begin(), image_file_vec.begin() + static_cast<std::ptrdiff_t>(JFIF_SIG_LENGTH));
        output_vec.insert(output_vec.end(), profile_vec.begin(), profile_vec.end());
        output_vec.insert(output_vec.end(), image_file_vec.begin() + static_cast<std::ptrdiff_t>(JFIF_SIG_LENGTH), image_file_vec.end());
        return output_vec;
    }

    struct ValidatedOutput {
        vBytes bytes;
        bool had_warnings = false;
    };

    [[nodiscard]] ValidatedOutput buildValidatedOutput(
        std::span<const Byte> image,
        std::span<const Byte> profile,
        Option option) {
        vBytes output = buildPolyglotOutputBytes(image, profile);
        patchImageTail(output, option);
        writeJfifCommentBlock(output);
        const JpegWarningSummary warnings = inspectJpegFullDecode(output);
        if (warnings.fatal_error) {
            throw std::runtime_error("Tail Patch Error: Patched JPEG cannot be decoded. Try another cover image.");
        }
        const bool had_warnings = warnings.hasUnsafeTailWarning();
        if (had_warnings) {
            std::fputs(
                "\nNote: No completely warning-free tail candidate was found; using the highest-quality candidate with recoverable JPEG decoding warnings.\n",
                stdout);
        }
        return ValidatedOutput{ .bytes = std::move(output), .had_warnings = had_warnings };
    }

    [[nodiscard]] bool statsEnabled() noexcept {
        const char* setting = std::getenv("JPWS_STATS");
        return setting != nullptr && std::string_view(setting) == "1";
    }

    void printPipelineStats(
        const JpegPipelineStats& stats,
        std::size_t output_bytes,
        bool had_warnings,
        std::string_view status) {
        const std::string fallback_str = stats.first_fallback_pos
            ? intToDec(*stats.first_fallback_pos)
            : std::string("none");
        std::fprintf(
            stderr,
            "jpws-stats: status=%.*s transforms=%zu decodes=%zu encodes=%zu resizes=%zu "
            "inspections=%zu first_fallback=%s dims=%dx%d bytes=%zu warnings=%s\n",
            static_cast<int>(status.size()), status.data(),
            stats.transforms, stats.decodes, stats.encodes, stats.resizes,
            stats.inspections, fallback_str.c_str(),
            stats.final_width, stats.final_height, output_bytes,
            had_warnings ? "yes" : "no");
    }

}

int main(int argc, char** argv) {
    const bool report_stats = statsEnabled();
    JpegPipelineStats stats{};
    bool ran_pipeline = false;
    bool had_warnings = false;
    try {
        auto args_opt = ProgramArgs::parse(argc, argv);
        if (!args_opt) {
            return 0;
        }

        const auto& args = *args_opt;

        // Validate and package the small script first so invalid scripts fail
        // fast without reading up to 5 MiB of cover image data.
        const vBytes pwsh_file_vec = readFile(args.pwsh_file_path, FileTypeCheck::script_file);
        rejectUnsupportedTextEncoding(pwsh_file_vec);
        const std::span<const Byte> script_bytes = stripUtf8Bom(pwsh_file_vec);
        const LeadingScriptConstruct leading_construct = inspectLeadingScriptConstruct(script_bytes);
        rejectUnsupportedLeadingScriptConstruct(leading_construct);
        const vBytes profile_vec = buildProfilePayload(script_bytes);

        vBytes image_file_vec = readFile(args.image_file_path, FileTypeCheck::cover_image);
        warnIfScriptStartsWithParamBlock(leading_construct);

        // ensureImageCompatible always re-encodes the cover (or throws), so the
        // image is unconditionally modified on return.
        ran_pipeline = true;
        ensureImageCompatible(image_file_vec, MAX_IMAGE_FILE_SIZE - profile_vec.size(), args.option, &stats);
        std::fputs("\n", stdout);

        const auto validated = buildValidatedOutput(image_file_vec, profile_vec, args.option);
        had_warnings = validated.had_warnings;

        const std::size_t total_output_size = validated.bytes.size();
        const std::string output_filename = writeOutputFile(validated.bytes);

        if (report_stats) {
            printPipelineStats(stats, total_output_size, had_warnings, "ok");
        }

        std::fprintf(stdout, "\nSaved JPG-PowerShell polyglot image: %s (%zu bytes).\n", output_filename.c_str(), total_output_size);

        std::fputs("\nComment-block close sequences successfully removed from image.\n", stdout);
        std::fputs("\nPlease check to make sure size & quality of cover image is acceptable.\n", stdout);
        std::fputs("\nComplete!\n\n", stdout);
        return 0;
    }
    catch (const std::runtime_error& e) {
        if (report_stats && ran_pipeline) {
            printPipelineStats(stats, 0, had_warnings, "error");
        }
        std::fprintf(stderr, "\n%s\n\n", e.what());
        return 1;
    }
    catch (const std::exception& e) {
        if (report_stats && ran_pipeline) {
            printPipelineStats(stats, 0, had_warnings, "error");
        }
        std::fprintf(stderr, "\nUnexpected error: %s\n\n", e.what());
        return 1;
    }
}
