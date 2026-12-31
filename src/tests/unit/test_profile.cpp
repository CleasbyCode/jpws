// Exercise the serialized profile produced by the application, including every
// allowed payload length. Keep these implementation details out of its API.
#define main jpwsApplicationMainForTests
#include "../../jpws.cpp"
#undef main

#include <cstdio>

int runProfileTests() {
    constexpr std::size_t SCRIPT_OFFSET = 424;
    constexpr std::size_t EXPECTED_CLOSE_OFFSET = 418;
    constexpr std::array<Byte, 6> TRAILER{ '\r', '\n', '<', '#', '\r', '\n' };
    int failures = 0;

    for (std::size_t length = 10; length <= MAX_SCRIPT_FILE_SIZE; ++length) {
        const vBytes script(length, 'A');
        const vBytes profile = buildProfilePayload(script);
        const auto bytes = std::span<const Byte>(profile);
        const auto first_close = std::ranges::search(bytes, PROFILE_COMMENT_CLOSE);
        const std::size_t segment_length =
            (static_cast<std::size_t>(profile[2]) << 8) | profile[3];
        std::size_t profile_length = 0;
        for (std::size_t index = 18; index < 22; ++index) {
            profile_length = (profile_length << 8) | profile[index];
        }
        const std::size_t expected_padding = (length == 8594 || length == 8610) ? 1 : 0;

        const bool valid =
            static_cast<std::size_t>(first_close.begin() - bytes.begin()) == EXPECTED_CLOSE_OFFSET &&
            segment_length == profile.size() - 2 &&
            segment_length <= MAX_PROFILE_SEGMENT_SIZE &&
            profile_length == profile.size() - 18 &&
            profile.size() == ICC_PROFILE_TEMPLATE_SIZE + script.size() + expected_padding &&
            std::ranges::equal(bytes.subspan(SCRIPT_OFFSET, script.size()), script) &&
            std::ranges::equal(bytes.subspan(SCRIPT_OFFSET + script.size(), TRAILER.size()), TRAILER) &&
            (expected_padding == 0 || profile.back() == 0);
        if (!valid) {
            std::fprintf(stderr, "Invalid serialized ICC profile for %zu-byte script\n", length);
            ++failures;
            break;
        }
    }

    try {
        (void)buildProfilePayload(vBytes(MAX_SCRIPT_FILE_SIZE + 1, 'A'));
        std::fprintf(stderr, "Oversized script was accepted by profile builder\n");
        ++failures;
    }
    catch (const std::runtime_error&) {
    }

    auto as_bytes = [](std::string_view s) {
        return std::span<const Byte>(reinterpret_cast<const Byte*>(s.data()), s.size());
    };
    const auto expect_construct = [&](std::string_view script, LeadingScriptConstruct expected) {
        if (inspectLeadingScriptConstruct(as_bytes(script)) != expected) {
            std::fprintf(stderr, "Unexpected leading-construct detection for: %.*s\n",
                         static_cast<int>(script.size()), script.data());
            ++failures;
        }
    };
    expect_construct("param([switch]$Music)", LeadingScriptConstruct::ParamBlock);
    expect_construct("# cr-only comment\rparam($x)", LeadingScriptConstruct::ParamBlock);
    expect_construct("param <# comment #> ($x)", LeadingScriptConstruct::ParamBlock);

    expect_construct("using namespace System.IO\nWrite-Output 'hi'", LeadingScriptConstruct::UsingStatement);
    expect_construct("USING MODULE MyMod\nWrite-Output 'hi'", LeadingScriptConstruct::UsingStatement);
    expect_construct("  # comment\nusing assembly System.Drawing\nWrite-Output 'hi'", LeadingScriptConstruct::UsingStatement);
    expect_construct("using <# comment #> command Get-Date\nWrite-Output 'hi'", LeadingScriptConstruct::UsingStatement);
    expect_construct("using namespace System.IO\n[ValidatePattern('[a-z]')] param($x)", LeadingScriptConstruct::UsingStatement);

    expect_construct("[CmdletBinding()]\nparam([switch]$Music)", LeadingScriptConstruct::ScriptAttribute);
    expect_construct("[CmdletBinding(SupportsShouldProcess=$true)]\n[OutputType([string])]\nPARAM ($x)", LeadingScriptConstruct::ScriptAttribute);
    expect_construct("[ValidatePattern('[a-z]')] param($x)", LeadingScriptConstruct::ScriptAttribute);
    expect_construct("[ValidatePattern(\"a`\"]b\")] param($x)", LeadingScriptConstruct::ScriptAttribute);
    expect_construct("[ValidatePattern('a`')] param($x)", LeadingScriptConstruct::ScriptAttribute);
    expect_construct("[ValidatePattern('a'']b')] param($x)", LeadingScriptConstruct::ScriptAttribute);
    expect_construct("[CmdletBinding()]\nWrite-Host 'hi'", LeadingScriptConstruct::ScriptAttribute);
    expect_construct("[OutputType([string])]\nWrite-Host 'hi'", LeadingScriptConstruct::ScriptAttribute);

    expect_construct("[Console]::Clear()", LeadingScriptConstruct::None);
    expect_construct("[int]$x = 5", LeadingScriptConstruct::None);
    expect_construct("[ValidateRange(1,10)]$x = 5", LeadingScriptConstruct::None);
    expect_construct("parameter(1)", LeadingScriptConstruct::None);
    expect_construct("param-check($x)\nWrite-Host 'hello'", LeadingScriptConstruct::None);
    expect_construct("using namespace-x\nWrite-Host 'hello'", LeadingScriptConstruct::None);
    expect_construct("using-tool namespace System.IO\nWrite-Host 'hello'", LeadingScriptConstruct::None);
    expect_construct("# using namespace System.IO\nWrite-Host 'hello'", LeadingScriptConstruct::None);
    expect_construct("function Foo { param($x) }\nWrite-Host 'hello'", LeadingScriptConstruct::None);
    expect_construct("Write-Host 'hello'", LeadingScriptConstruct::None);

    const auto reject_leading = [](std::span<const Byte> script) {
        rejectUnsupportedLeadingScriptConstruct(inspectLeadingScriptConstruct(script));
    };
    const auto expect_leading_rejected = [&](std::string_view script, std::string_view substr) {
        bool matched = false;
        try {
            reject_leading(as_bytes(script));
        }
        catch (const std::runtime_error& e) {
            matched = std::string_view(e.what()).find(substr) != std::string_view::npos;
        }
        if (!matched) {
            std::fprintf(stderr, "Expected leading-construct rejection containing '%.*s' for: %.*s\n",
                         static_cast<int>(substr.size()), substr.data(),
                         static_cast<int>(script.size()), script.data());
            ++failures;
        }
    };
    expect_leading_rejected("using namespace System.IO\nWrite-Output 'hi'", "UsingMustBeAtStartOfScript");
    expect_leading_rejected("using module Foo\nWrite-Output 'hi'", "UsingMustBeAtStartOfScript");
    expect_leading_rejected("using assembly System.Drawing\nWrite-Output 'hi'", "UsingMustBeAtStartOfScript");
    expect_leading_rejected("[CmdletBinding()]\nparam($x)\nWrite-Output $x", "script-level attribute");
    expect_leading_rejected("[OutputType([string])]\nparam($x)\nWrite-Output $x", "script-level attribute");
    expect_leading_rejected("[OutputType([string])]\nWrite-Output 'hi'", "script-level attribute");
    expect_leading_rejected("[ValidatePattern(\"a`\"]b\")] param($x)\nWrite-Output $x", "script-level attribute");
    try {
        reject_leading(as_bytes("param([switch]$Music)\nWrite-Host 'ok'"));
        reject_leading(as_bytes("using namespace-x\nWrite-Host 'ok'"));
        reject_leading(as_bytes("[Console]::Clear()\nWrite-Host 'ok'"));
        reject_leading(as_bytes("[ValidateRange(1,10)]$x = 5"));
    }
    catch (const std::runtime_error& e) {
        std::fprintf(stderr, "Allowed script unexpectedly rejected: %s\n", e.what());
        ++failures;
    }

    // Headerless UTF-16/UTF-32 or binary scripts containing NUL bytes must be rejected.
    const auto expect_encoding_error = [&](const vBytes& bytes, std::string_view substr) {
        bool matched = false;
        try {
            rejectUnsupportedTextEncoding(bytes);
        }
        catch (const std::runtime_error& e) {
            matched = std::string_view(e.what()).find(substr) != std::string_view::npos;
        }
        if (!matched) {
            std::fprintf(stderr, "Expected encoding rejection containing '%.*s'\n",
                         static_cast<int>(substr.size()), substr.data());
            ++failures;
        }
    };
    expect_encoding_error(vBytes{0xFF, 0xFE, 0x00, 0x00, 'h', 0, 0, 0}, "UTF-32 encoded");
    expect_encoding_error(vBytes{0x00, 0x00, 0xFE, 0xFF, 0, 0, 0, 'h'}, "UTF-32 encoded");
    expect_encoding_error(vBytes{0xFF, 0xFE, 'h', 0, 'i', 0}, "UTF-16 encoded");
    expect_encoding_error(vBytes{0xFE, 0xFF, 0, 'h', 0, 'i'}, "UTF-16 encoded");
    expect_encoding_error(vBytes{'W', 0, 'r', 0, 'i', 0, 't', 0, 'e', 0}, "NUL bytes");
    expect_encoding_error(vBytes{0, 'W', 0, 'r', 0, 'i', 0, 't', 0, 'e'}, "NUL bytes");
    expect_encoding_error(vBytes{'W', 'r', 'i', 't', 'e', 0, 'H', 'o', 's', 't'}, "NUL bytes");
    // Malformed UTF-8 (raw 0xFF, overlong, surrogate, truncated multi-byte) must be rejected.
    expect_encoding_error(vBytes{'W', 'r', 'i', 't', 'e', ' ', 0xFF, '\n'}, "not valid UTF-8");
    expect_encoding_error(vBytes{'W', 'r', 'i', 't', 'e', ' ', 0xC0, 0xAF, '\n'}, "not valid UTF-8");
    expect_encoding_error(vBytes{'W', 'r', 'i', 't', 'e', ' ', 0xED, 0xA0, 0x80, '\n'}, "not valid UTF-8");
    expect_encoding_error(vBytes{'W', 'r', 'i', 't', 'e', ' ', 0xE2, 0x82}, "not valid UTF-8");
    try {
        rejectUnsupportedTextEncoding(vBytes{0xEF, 0xBB, 0xBF, 'W', 'r', 'i', 't', 'e', '-', 'H', 'o', 's', 't'});
        rejectUnsupportedTextEncoding(vBytes{'W', 'r', 'i', 't', 'e', '-', 'H', 'o', 's', 't'});
        // Valid UTF-8 with tabs, CR/LF, and multi-byte Unicode is permitted.
        rejectUnsupportedTextEncoding(as_bytes("Write-Host\t'caf\xC3\xA9 \xE5\x86\x99\xE7\x9C\x9F'\r\n"));
    }
    catch (const std::runtime_error& e) {
        std::fprintf(stderr, "Valid UTF-8 script unexpectedly rejected: %s\n", e.what());
        ++failures;
    }

    return failures;
}

int runTailSafetyTests(const vBytes& flat_cover) {
    int failures = 0;
    const auto expect = [&](bool ok) {
        if (!ok) { std::fprintf(stderr, "Tail/output safety regression failed\n"); ++failures; }
    };
    const vBytes profile = buildProfilePayload(vBytes(10, 'A'));
    for (const auto option : {Option::None, Option::Alt}) {
        vBytes candidate = flat_cover;
        bool rejected = false;
        try { patchImageTail(candidate, option); }
        catch (const std::runtime_error&) { rejected = true; }
        expect(rejected && candidate == flat_cover);
        rejected = false;
        try { (void)buildValidatedOutput(flat_cover, profile, option); }
        catch (const std::runtime_error&) { rejected = true; }
        expect(rejected);
    }

    // Marker-walking boundaries: APP payloads may contain fake SOS/EOI;
    // entropy stuffing is data, but restart markers must not be overwritten.
    vBytes scan{0xFF,0xD8, 0xFF,0xE1,0,6,0xFF,0xDA,0xFF,0xD9,
                0xFF,0xDA,0,2};
    scan.insert(scan.end(), 10, 0x11);
    scan.insert(scan.end(), {0xFF,0xD9});
    expect(tailPatchFits(scan, 10));
    expect(!tailPatchFits(scan, 11));
    auto stuffed = scan;
    stuffed[14] = 0xFF; stuffed[15] = 0;
    expect(tailPatchFits(stuffed, 10));
    expect(!tailPatchFits(stuffed, 9));
    auto restart = scan;
    restart[14] = 0xFF; restart[15] = 0xD0;
    expect(!tailPatchFits(restart, 10));
    expect(tailPatchFits(restart, 8));
    auto truncated = scan;
    truncated.pop_back();
    expect(!tailPatchFits(truncated, 10));

    // A patchable tail alone is insufficient: this has no frame header.
    // Build a valid APP0-sized prefix so assembly does not split a marker.
    vBytes invalid{0xFF,0xD8,0xFF,0xE0,0,16};
    invalid.resize(20, 0);
    invalid.insert(invalid.end(), scan.begin() + 10, scan.end());
    expect(tailPatchFits(invalid, 10));
    bool rejected = false;
    try { (void)buildValidatedOutput(invalid, profile, Option::None); }
    catch (const std::runtime_error& e) {
        rejected = std::string_view(e.what()).find("cannot be decoded") != std::string_view::npos;
    }
    expect(rejected);

    vBytes large(MAX_IMAGE_FILE_SIZE - profile.size(), 0);
    expect(buildPolyglotOutputBytes(large, profile).size() == MAX_IMAGE_FILE_SIZE);
    large.push_back(0);
    rejected = false;
    try { (void)buildPolyglotOutputBytes(large, profile); }
    catch (const std::runtime_error&) { rejected = true; }
    expect(rejected);
    return failures;
}
