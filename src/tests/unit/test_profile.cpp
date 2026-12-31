// Exercise the serialized profile produced by the application, including every
// allowed payload length. Keep these implementation details out of its API.
#define main jpwsApplicationMainForTests
#include "../../jpws.cpp"
#undef main

#include <cstdio>
#include <jpeglib.h>

namespace {
    vBytes makeValidEmbeddedTestCover() {
        constexpr JDIMENSION SIDE = 408;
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
        jpeg_set_quality(&cinfo, 90, TRUE);
        jpeg_simple_progression(&cinfo);
        jpeg_start_compress(&cinfo, TRUE);

        std::vector<JSAMPLE> row(static_cast<std::size_t>(SIDE) * 3);
        while (cinfo.next_scanline < cinfo.image_height) {
            const std::size_t y = cinfo.next_scanline;
            for (std::size_t x = 0; x < SIDE; ++x) {
                row[x * 3 + 0] = static_cast<JSAMPLE>(x % 256);
                row[x * 3 + 1] = static_cast<JSAMPLE>(y % 256);
                row[x * 3 + 2] = static_cast<JSAMPLE>((x + y) % 256);
            }
            JSAMPROW row_ptr = row.data();
            (void)jpeg_write_scanlines(&cinfo, &row_ptr, 1);
        }

        jpeg_finish_compress(&cinfo);
        vBytes base(encoded, encoded + encoded_size);
        jpeg_destroy_compress(&cinfo);
        std::free(encoded);

        JpegTailEmbedResult embedded = embedRefinementTail(base);
        return embedded.status == TailEmbedStatus::Ok ? std::move(embedded.bytes) : vBytes{};
    }

    vBytes roundTripCompletedPolyglot(std::span<const Byte> jpg, bool preserve_app_markers) {
        jpeg_decompress_struct dinfo{};
        jpeg_error_mgr djerr{};
        dinfo.err = jpeg_std_error(&djerr);
        jpeg_create_decompress(&dinfo);
        if (preserve_app_markers) {
            jpeg_save_markers(&dinfo, JPEG_APP0, 0xFFFF);
            jpeg_save_markers(&dinfo, JPEG_APP0 + 2, 0xFFFF);
        }
        jpeg_mem_src(&dinfo, jpg.data(), static_cast<unsigned long>(jpg.size()));
        (void)jpeg_read_header(&dinfo, TRUE);
        jvirt_barray_ptr* const coeffs = jpeg_read_coefficients(&dinfo);

        jpeg_compress_struct cinfo{};
        jpeg_error_mgr cjerr{};
        cinfo.err = jpeg_std_error(&cjerr);
        jpeg_create_compress(&cinfo);
        unsigned char* out = nullptr;
        unsigned long out_sz = 0;
        jpeg_mem_dest(&cinfo, &out, &out_sz);
        jpeg_copy_critical_parameters(&dinfo, &cinfo);
        if (preserve_app_markers) {
            cinfo.write_JFIF_header = FALSE;
        }
        cinfo.optimize_coding = TRUE;
        jpeg_simple_progression(&cinfo);
        jpeg_write_coefficients(&cinfo, coeffs);
        if (preserve_app_markers) {
            for (jpeg_saved_marker_ptr m = dinfo.marker_list; m != nullptr; m = m->next) {
                jpeg_write_marker(&cinfo, m->marker, m->data, m->data_length);
            }
        }
        jpeg_finish_compress(&cinfo);
        jpeg_destroy_compress(&cinfo);
        (void)jpeg_finish_decompress(&dinfo);
        jpeg_destroy_decompress(&dinfo);

        vBytes result(out, out + out_sz);
        std::free(out);
        return result;
    }

    std::size_t findDqtPos(std::span<const Byte> jpg) noexcept {
        for (std::size_t i = 2; i + 1 < jpg.size(); ++i) {
            if (jpg[i] == 0xFF && jpg[i + 1] == 0xDB) return i;
        }
        return jpg.size();
    }
}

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
    expect(!hasValidEmbeddedTail(flat_cover));
    bool rejected = false;
    try { (void)buildValidatedOutput(flat_cover, profile); }
    catch (const std::runtime_error&) { rejected = true; }
    expect(rejected);

    // Marker-walking boundaries: APP payloads may contain fake SOS/EOI;
    // the single "#>\r#" tail must reside in the final entropy segment after
    // any restart marker, with no CR/LF or duplicate "#>" after it.
    vBytes scan{0xFF,0xD8, 0xFF,0xE1,0,6,0xFF,0xDA,0xFF,0xD9,
                0xFF,0xDA,0,2, 0x11,0x22, 0x23,0x3E,0x0D,0x23, 0x00,0x00,0x07,
                0xFF,0xD9};
    expect(hasValidEmbeddedTail(scan));

    // Duplicate "#>" in an earlier segment or in the same scan must be rejected.
    auto dup_app = scan;
    dup_app[6] = 0x23; dup_app[7] = 0x3E;
    expect(!hasValidEmbeddedTail(dup_app));

    // Restart marker after the tail invalidates the tail.
    auto restart_after = scan;
    restart_after[20] = 0xFF; restart_after[21] = 0xD0;
    expect(!hasValidEmbeddedTail(restart_after));

    // CR or LF after "#>\r#" before EOI must be rejected.
    auto lf_after = scan;
    lf_after[21] = 0x0A;
    expect(!hasValidEmbeddedTail(lf_after));
    auto cr_after = scan;
    cr_after[21] = 0x0D;
    expect(!hasValidEmbeddedTail(cr_after));

    // Wrong tail bytes ("#>\n#") must be rejected.
    auto bad_tail = scan;
    bad_tail[18] = 0x0A;
    expect(!hasValidEmbeddedTail(bad_tail));

    // Missing final EOI byte must be rejected.
    auto truncated = scan;
    truncated.pop_back();
    expect(!hasValidEmbeddedTail(truncated));

    // A structurally valid tail alone is insufficient: this has no frame header.
    // Build a valid APP0-sized prefix so assembly does not split a marker.
    vBytes invalid{0xFF,0xD8,0xFF,0xE0,0,16};
    invalid.resize(20, 0);
    invalid.insert(invalid.end(), scan.begin() + 10, scan.end());
    expect(hasValidEmbeddedTail(invalid));
    rejected = false;
    try { (void)buildValidatedOutput(invalid, profile); }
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

    // Completed-polyglot round-trip & warning-bearing final validation rejection.
    const vBytes valid_cover = makeValidEmbeddedTestCover();
    expect(!valid_cover.empty() && hasValidEmbeddedTail(valid_cover));
    if (!valid_cover.empty()) {
        const ValidatedOutput built = buildValidatedOutput(valid_cover, profile);
        expect(!built.had_warnings);

        // 1) Coefficient round-trip without copying APP markers preserves DQT..EOI
        //    (and regenerates an identical 20-byte JFIF APP0 header) while discarding APP2.
        const vBytes stripped_rt = roundTripCompletedPolyglot(built.bytes, false);
        const std::size_t dqt_orig = findDqtPos(built.bytes);
        const std::size_t dqt_rt = findDqtPos(stripped_rt);
        expect(dqt_orig < built.bytes.size() && dqt_rt < stripped_rt.size());
        expect(stripped_rt != built.bytes);
        expect(std::ranges::equal(
            std::span<const Byte>(built.bytes).first(JFIF_SIG_LENGTH),
            std::span<const Byte>(stripped_rt).first(JFIF_SIG_LENGTH)));
        expect(std::ranges::equal(
            std::span<const Byte>(built.bytes).subspan(dqt_orig),
            std::span<const Byte>(stripped_rt).subspan(dqt_rt)));

        // 2) Coefficient round-trip preserving APP0 and APP2 reproduces the
        //    entire completed polyglot byte-for-byte identically.
        const vBytes full_rt = roundTripCompletedPolyglot(built.bytes, true);
        expect(full_rt == built.bytes);

        // 3) Final validation must reject warning-bearing (non-fatal) JPEGs.
        //    Shorten the first scan's entropy segment so libjpeg emits a
        //    recoverable premature-end warning while the final scan tail stays valid.
        vBytes degraded = valid_cover;
        std::size_t first_sos_end = 0;
        std::size_t second_marker = 0;
        for (std::size_t pos = 2; pos + 3 < degraded.size(); ) {
            if (degraded[pos] != 0xFF) break;
            const Byte marker = degraded[pos + 1];
            const std::size_t len = (static_cast<std::size_t>(degraded[pos + 2]) << 8) | degraded[pos + 3];
            pos += 2 + len;
            if (marker == 0xDA) {
                first_sos_end = pos;
                for (std::size_t scan = pos; scan + 1 < degraded.size(); ++scan) {
                    if (degraded[scan] == 0xFF && degraded[scan + 1] != 0x00) {
                        second_marker = scan;
                        break;
                    }
                }
                break;
            }
        }
        expect(first_sos_end > 0 && second_marker > first_sos_end + 32);
        if (first_sos_end > 0 && second_marker > first_sos_end + 32) {
            degraded.erase(
                degraded.begin() + static_cast<std::ptrdiff_t>(first_sos_end + 16),
                degraded.begin() + static_cast<std::ptrdiff_t>(second_marker));
            expect(hasValidEmbeddedTail(degraded));
            const JpegWarningSummary warn = inspectJpegFullDecode(degraded);
            expect(!warn.fatal_error && warn.has_warning);

            bool warn_rejected = false;
            bool reported_warnings = false;
            try {
                (void)buildValidatedOutput(degraded, profile, &reported_warnings);
            } catch (const std::runtime_error& e) {
                warn_rejected = std::string_view(e.what()).find("decoding warnings") != std::string_view::npos;
            }
            expect(warn_rejected && reported_warnings);
        }
    }
    return failures;
}
