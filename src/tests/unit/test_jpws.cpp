#include "args.h"
#include "file_utils.h"
#include "jpeg_process.h"
#include "jpeg_warning_check.h"

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <jpeglib.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;

int runJpegWarningTests();
int runJpegPipelineTests();
int runProfileTests();

namespace {
    int g_failures = 0;

    void expect(bool cond, const char* expr, const char* file, int line) {
        if (!cond) {
            std::fprintf(stderr, "FAIL %s:%d: %s\n", file, line, expr);
            ++g_failures;
        }
    }

#define EXPECT(cond) expect(static_cast<bool>(cond), #cond, __FILE__, __LINE__)

    vBytes readAll(const fs::path& path) {
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            std::fprintf(stderr, "unable to open %s\n", path.c_str());
            std::exit(2);
        }
        return vBytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }

    vBytes makeCmykJpeg() {
        constexpr JDIMENSION WIDTH = 400;
        constexpr JDIMENSION HEIGHT = 400;
        constexpr std::size_t COMPONENTS = 4;

        jpeg_compress_struct cinfo{};
        jpeg_error_mgr error_manager{};
        cinfo.err = jpeg_std_error(&error_manager);
        jpeg_create_compress(&cinfo);

        unsigned char* encoded = nullptr;
        unsigned long encoded_size = 0;
        jpeg_mem_dest(&cinfo, &encoded, &encoded_size);

        cinfo.image_width = WIDTH;
        cinfo.image_height = HEIGHT;
        cinfo.input_components = static_cast<int>(COMPONENTS);
        cinfo.in_color_space = JCS_CMYK;
        jpeg_set_defaults(&cinfo);
        jpeg_set_quality(&cinfo, 90, TRUE);
        jpeg_start_compress(&cinfo, TRUE);

        std::vector<JSAMPLE> row(static_cast<std::size_t>(WIDTH) * COMPONENTS);
        for (std::size_t x = 0; x < static_cast<std::size_t>(WIDTH); ++x) {
            row[x * COMPONENTS] = static_cast<JSAMPLE>(x % 256);
            row[x * COMPONENTS + 1] = static_cast<JSAMPLE>((x * 3) % 256);
            row[x * COMPONENTS + 2] = static_cast<JSAMPLE>((x * 7) % 256);
            row[x * COMPONENTS + 3] = 32;
        }

        while (cinfo.next_scanline < cinfo.image_height) {
            JSAMPROW row_ptr = row.data();
            (void)jpeg_write_scanlines(&cinfo, &row_ptr, 1);
        }

        jpeg_finish_compress(&cinfo);
        vBytes result(encoded, encoded + encoded_size);
        jpeg_destroy_compress(&cinfo);
        std::free(encoded);
        return result;
    }

    vBytes makeRgbColorspaceJpeg() {
        constexpr JDIMENSION WIDTH = 400;
        constexpr JDIMENSION HEIGHT = 400;
        constexpr std::size_t COMPONENTS = 3;

        jpeg_compress_struct cinfo{};
        jpeg_error_mgr error_manager{};
        cinfo.err = jpeg_std_error(&error_manager);
        jpeg_create_compress(&cinfo);

        unsigned char* encoded = nullptr;
        unsigned long encoded_size = 0;
        jpeg_mem_dest(&cinfo, &encoded, &encoded_size);

        cinfo.image_width = WIDTH;
        cinfo.image_height = HEIGHT;
        cinfo.input_components = static_cast<int>(COMPONENTS);
        cinfo.in_color_space = JCS_RGB;
        jpeg_set_defaults(&cinfo);
        jpeg_set_colorspace(&cinfo, JCS_RGB);
        jpeg_set_quality(&cinfo, 90, TRUE);
        jpeg_start_compress(&cinfo, TRUE);

        std::vector<JSAMPLE> row(static_cast<std::size_t>(WIDTH) * COMPONENTS);
        for (std::size_t x = 0; x < static_cast<std::size_t>(WIDTH); ++x) {
            row[x * COMPONENTS] = static_cast<JSAMPLE>(x % 256);
            row[x * COMPONENTS + 1] = static_cast<JSAMPLE>((x * 3) % 256);
            row[x * COMPONENTS + 2] = static_cast<JSAMPLE>((x * 7) % 256);
        }

        while (cinfo.next_scanline < cinfo.image_height) {
            JSAMPROW row_ptr = row.data();
            (void)jpeg_write_scanlines(&cinfo, &row_ptr, 1);
        }

        jpeg_finish_compress(&cinfo);
        vBytes result(encoded, encoded + encoded_size);
        jpeg_destroy_compress(&cinfo);
        std::free(encoded);
        return result;
    }
}

static void test_jpeg_segment_fits_rejects_length_past_buffer() {
    // Classic underflow: 16-bit max length vs a 100-byte JPEG. The old
    // `pos > size - length` form wraps and incorrectly accepts this.
    EXPECT(!jpegSegmentFits(4, 65535, 100));
    EXPECT(!jpegSegmentFits(2, 11, 12));
    EXPECT(!jpegSegmentFits(13, 2, 12));
    EXPECT(!jpegSegmentFits(2, 1, 100));
    EXPECT(jpegSegmentFits(2, 2, 4));
    EXPECT(jpegSegmentFits(2, 10, 12));
}

static fs::path testdataCover() {
    return fs::path(__FILE__).parent_path().parent_path() / "testdata" / "covers" / "cover.jpg";
}

static void test_inspect_jpeg_full_decode_fatal_truncated_cover() {
    vBytes jpg = readAll(testdataCover());
    EXPECT(jpg.size() > 256);
    jpg.resize(jpg.size() / 4);
    const JpegWarningSummary summary = inspectJpegFullDecode(jpg);
    EXPECT(summary.hasUnsafeTailWarning());
}

static void test_inspect_jpeg_full_decode_empty_is_fatal() {
    const JpegWarningSummary summary = inspectJpegFullDecode({});
    EXPECT(summary.fatal_error);
    EXPECT(summary.hasUnsafeTailWarning());
}

static void test_compatible_header_cannot_bypass_canonicalization() {
    vBytes jpg = readAll(testdataCover());
    EXPECT(jpg.size() >= 20);

    // This was the old externally forgeable "already compatible" signature.
    jpg[11] = 0x01;
    jpg[12] = 0x01;
    jpg[13] = 0x19;
    constexpr std::string_view TRAILER = "TRAILING-DATA";
    jpg.insert(jpg.end(), TRAILER.begin(), TRAILER.end());

    ensureImageCompatible(jpg);  // void: returns on success, throws on failure
    EXPECT(jpg.size() >= 2);
    EXPECT(jpg[jpg.size() - 2] == 0xFF);
    EXPECT(jpg[jpg.size() - 1] == 0xD9);
    EXPECT(hasValidEmbeddedTail(jpg));
    EXPECT(!inspectJpegFullDecode(jpg).hasUnsafeTailWarning());
}

static void test_cmyk_cover_is_rejected_before_processing() {
    vBytes jpg = makeCmykJpeg();
    const vBytes original = jpg;
    bool rejected_for_colorspace = false;

    try {
        (void)ensureImageCompatible(jpg);
    }
    catch (const std::runtime_error& error) {
        const std::string_view message(error.what());
        rejected_for_colorspace = message.find("color") != std::string_view::npos ||
                                  message.find("Color") != std::string_view::npos ||
                                  message.find("CMYK") != std::string_view::npos;
    }

    EXPECT(rejected_for_colorspace);
    EXPECT(jpg == original);
}

static void test_rgb_colorspace_cover_is_rejected_before_processing() {
    vBytes jpg = makeRgbColorspaceJpeg();
    const vBytes original = jpg;
    bool rejected_for_colorspace = false;

    try {
        (void)ensureImageCompatible(jpg);
    }
    catch (const std::runtime_error& error) {
        const std::string_view message(error.what());
        rejected_for_colorspace = message.find("Unsupported JPEG colorspace") != std::string_view::npos;
    }

    EXPECT(rejected_for_colorspace);
    EXPECT(jpg == original);
}

static void test_utf8_display_and_filename_sanitization() {
    const std::string valid_utf8 = "caf\xC3\xA9_\xE5\x86\x99\xE7\x9C\x9F_\xF0\x9F\x90\xB1.jpg";
    EXPECT(isValidSafeUtf8(valid_utf8));
    EXPECT(sanitizeForDisplay(valid_utf8) == valid_utf8);

    // C0, DEL, UTF-8 C1 controls (CSI U+009B, OSC U+009D), BiDi overrides/isolates,
    // and line/paragraph separators must all be neutralized to '?'.
    EXPECT(sanitizeForDisplay(std::string_view("a\x1b" "b\x7f" "c", 5)) == "a?b?c");
    EXPECT(sanitizeForDisplay("a\xC2\x9B" "31m") == "a?31m");
    EXPECT(sanitizeForDisplay("a\xC2\x9D" "0;title") == "a?0;title");
    EXPECT(sanitizeForDisplay("pay\xE2\x80\xAE" "gpj.ps1") == "pay?gpj.ps1");
    EXPECT(sanitizeForDisplay("\xE2\x81\xA6" "x\xE2\x81\xA9") == "?x?");
    EXPECT(sanitizeForDisplay("\xD8\x9C\xE2\x80\x8E\xE2\x80\xA8\xE2\x80\xA9") == "????");

    // Overlong UTF-8, UTF-16 surrogates, truncated sequences, and raw 8-bit bytes
    // must follow Unicode maximal ill-formed subpart replacement.
    EXPECT(sanitizeForDisplay("\xC0\xAF") == "??");
    EXPECT(sanitizeForDisplay("\xE0\x80\xAF") == "???");
    EXPECT(sanitizeForDisplay("\xF0\x80\x80\xAF") == "????");
    EXPECT(sanitizeForDisplay("\xED\xA0\x80") == "???");
    EXPECT(sanitizeForDisplay("\xE2\x82") == "?");
    EXPECT(sanitizeForDisplay("\xF0\x9F\x90") == "?");
    EXPECT(sanitizeForDisplay("\x9B\xFF") == "??");

    EXPECT(!isValidSafeUtf8("a\xC2\x9B" "b.ps1"));
    EXPECT(!isValidSafeUtf8("pay\xE2\x80\xAE" "gpj.ps1"));
    EXPECT(!isValidSafeUtf8("bad\xFF.ps1"));

    // pathFilename / pathExtension / intToDec helper checks.
    EXPECT(pathFilename("") == "");
    EXPECT(pathFilename("/") == "");
    EXPECT(pathFilename("foo.jpg") == "foo.jpg");
    EXPECT(pathFilename("/usr/bin/jpws") == "jpws");
    EXPECT(pathFilename("dir/foo.ps1/") == "");
    EXPECT(pathFilename(".") == ".");
    EXPECT(pathFilename("..") == "..");
    EXPECT(pathExtension("") == "");
    EXPECT(pathExtension("/") == "");
    EXPECT(pathExtension("dir/foo.ps1/") == "");
    EXPECT(pathExtension(".") == "");
    EXPECT(pathExtension("..") == "");
    EXPECT(pathExtension(".jpg") == "");
    EXPECT(pathExtension("..jpg") == ".jpg");
    EXPECT(pathExtension("/a/b/c.JPEG") == ".JPEG");
    EXPECT(intToDec(0) == "0");
    EXPECT(intToDec(9812UZ) == "9812");

    // readFile must reject C1/BiDi/invalid-UTF-8 paths and allow valid UTF-8 paths.
    for (const std::string& bad_name : {
             std::string("/tmp/bad\xC2\x9B" "csi.ps1"),
             std::string("/tmp/evil\xE2\x80\xAE" "gpj.ps1"),
             std::string("/tmp/raw\xFF" "byte.ps1")}) {
        bool rejected = false;
        try {
            (void)readFile(bad_name, FileTypeCheck::script_file);
        }
        catch (const std::runtime_error& e) {
            rejected = std::string_view(e.what()) ==
                "Invalid Input Error: Unsupported characters in filename arguments.";
        }
        EXPECT(rejected);
    }

    std::string pattern = (fs::temp_directory_path() / "jpws-sec-XXXXXX").string();
    const char* dir_cstr = ::mkdtemp(pattern.data());
    EXPECT(dir_cstr != nullptr);
    if (dir_cstr == nullptr) {
        return;
    }
    const fs::path tmp_dir(dir_cstr);
    const fs::path utf8_script = tmp_dir / "caf\xC3\xA9_\xE5\x86\x99\xE7\x9C\x9F.ps1";
    {
        std::ofstream out(utf8_script, std::ios::binary);
        out << "Write-Host 'utf8 ok'\n";
    }
    const vBytes loaded = readFile(utf8_script.string(), FileTypeCheck::script_file);
    EXPECT(loaded.size() == std::string_view("Write-Host 'utf8 ok'\n").size());

    // Intermediate directory symlinks must be rejected with the symlink error.
    const fs::path real_dir = tmp_dir / "real_dir";
    const fs::path sym_dir = tmp_dir / "sym_dir";
    fs::create_directory(real_dir);
    const fs::path real_script = real_dir / "script.ps1";
    {
        std::ofstream out(real_script, std::ios::binary);
        out << "Write-Host 'symlink check'\n";
    }
    fs::create_directory_symlink(real_dir, sym_dir);

    EXPECT(!readFile(real_script.string(), FileTypeCheck::script_file).empty());
    bool symlink_rejected = false;
    try {
        (void)readFile((sym_dir / "script.ps1").string(), FileTypeCheck::script_file);
    }
    catch (const std::runtime_error& e) {
        symlink_rejected = std::string_view(e.what()) == "Error: Symbolic links are not permitted.";
    }
    EXPECT(symlink_rejected);

    std::error_code ec;
    fs::remove_all(tmp_dir, ec);
}

static void test_program_args_parse() {
    const auto parse = [](std::initializer_list<const char*> items) {
        std::vector<std::string> storage(items.begin(), items.end());
        std::vector<char*> argv;
        argv.reserve(storage.size());
        for (auto& s : storage) argv.push_back(s.data());
        return ProgramArgs::parse(static_cast<int>(argv.size()), argv.data());
    };

    const auto expect_usage = [&](std::initializer_list<const char*> items) {
        bool got_usage = false;
        try {
            (void)parse(items);
        }
        catch (const std::runtime_error& e) {
            got_usage = std::string_view(e.what()).starts_with("Usage: ");
        }
        EXPECT(got_usage);
    };

    expect_usage({"jpws"});
    expect_usage({"jpws", "-alt"});
    expect_usage({"jpws", "-alt", "cover.jpg"});
    expect_usage({"jpws", "-alt", "cover.jpg", "script.ps1"});
    expect_usage({"jpws", "-alt", "cover.jpg", "script.ps1", "extra"});
    expect_usage({"jpws", "--info", "extra"});
    expect_usage({"jpws", "-x", "cover.jpg", "script.ps1"});
    expect_usage({"jpws", "cover.jpg", "script.ps1", "extra"});

    const auto parsed_default = parse({"jpws", "cover.jpg", "script.ps1"});
    EXPECT(parsed_default.has_value());
    if (parsed_default) {
        EXPECT(parsed_default->image_file_path == "cover.jpg");
        EXPECT(parsed_default->pwsh_file_path == "script.ps1");
    }

    // Leading-hyphen positional filenames (e.g. "-photo.jpg") must be accepted.
    const auto parsed_hyphen = parse({"jpws", "-photo.jpg", "-script.ps1"});
    EXPECT(parsed_hyphen.has_value());
    if (parsed_hyphen) {
        EXPECT(parsed_hyphen->image_file_path == "-photo.jpg");
        EXPECT(parsed_hyphen->pwsh_file_path == "-script.ps1");
    }
}

int main() {
    test_jpeg_segment_fits_rejects_length_past_buffer();
    test_inspect_jpeg_full_decode_empty_is_fatal();
    test_inspect_jpeg_full_decode_fatal_truncated_cover();
    test_compatible_header_cannot_bypass_canonicalization();
    test_cmyk_cover_is_rejected_before_processing();
    test_rgb_colorspace_cover_is_rejected_before_processing();
    test_utf8_display_and_filename_sanitization();
    test_program_args_parse();
    g_failures += runJpegWarningTests();
    g_failures += runJpegPipelineTests();
    g_failures += runProfileTests();

    if (g_failures != 0) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::puts("ok");
    return 0;
}
