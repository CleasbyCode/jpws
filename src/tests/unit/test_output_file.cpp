// Output publication regression tests for writeOutputFile (file_utils.cpp).
// GNU linker wrappers inject filesystem races and I/O failures without adding
// production test hooks, so this is built as its own binary (see
// run_unit_tests.sh):
//
//   -Wl,--wrap=open,--wrap=openat,--wrap=write,--wrap=fsync,--wrap=close,--wrap=linkat,--wrap=renameat2,--wrap=link

#include "file_utils.h"

#include <algorithm>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

extern "C" int __real_open(const char*, int, ...);
extern "C" int __real_openat(int, const char*, int, ...);
extern "C" int __real_fstat(int, struct stat*);
extern "C" int __real_fstatat(int, const char*, struct stat*, int);
extern "C" ssize_t __real_read(int, void*, size_t);
extern "C" ssize_t __real_write(int, const void*, size_t);
extern "C" int __real_fsync(int);
extern "C" int __real_close(int);
extern "C" int __real_linkat(int, const char*, int, const char*, int);
extern "C" int __real_renameat2(int, const char*, int, const char*, unsigned int);
extern "C" int __real_link(const char*, const char*);
extern "C" int __real_unlinkat(int, const char*, int);

namespace {

// How the output is staged before it is published.
enum class Staging {
    anonymous,        // O_TMPFILE, published with linkat
    named,            // hidden temporary, published with renameat2(RENAME_NOREPLACE)
    named_einval,     // O_TMPFILE returns EINVAL (e.g. FUSE / preload wrapper)
    named_enosys,     // O_TMPFILE returns ENOSYS
    no_proc_linkat,   // O_TMPFILE succeeds, but both /proc/self/fd and AT_EMPTY_PATH return ENOENT
    named_link_only   // hidden temporary on a filesystem without RENAME_NOREPLACE
};

enum class Injection {
    none,
    short_write_and_eintr,
    write_error,
    zero_write,
    fsync_eintr,
    fsync_error,
    dir_fsync_eintr,
    dir_fsync_einval,
    dir_fsync_eio,
    unlink_staged_error,
    staged_replaced_at_publish,
    staged_fstat_error,
    fstatat_pre_eintr,
    fstatat_pre_eio,
    fstatat_post_eintr,
    fstatat_post_eio,
    fstatat_cleanup_eintr,
    fstatat_cleanup_eio,
    modify_input_size_during_read,
    modify_input_mtime_during_read,
    close_error,
    publish_error,
    name_taken_at_publish,
    chdir_before_publish
};

struct Interception {
    Staging staging{Staging::anonymous};
    Injection injection{Injection::none};
    bool active{};
    bool injected{};
    int dir_fd{-1};
    int output_fd{-1};
    bool saw_output_fd{};
    unsigned write_calls{};
    unsigned sync_calls{};
    unsigned dir_sync_calls{};
    unsigned close_calls{};
    unsigned publish_calls{};
    bool visible_before_publish{};
    std::string staged_name;
    fs::path sentinel_path;
    fs::path planted_path;
    fs::path chdir_target;
    fs::path read_target;
};

Interception interception;
int failures{};

void expect(bool condition, std::string_view label) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %.*s\n", static_cast<int>(label.size()), label.data());
        ++failures;
    }
}

std::string_view stagingName(Staging staging) {
    switch (staging) {
    case Staging::anonymous: return "O_TMPFILE";
    case Staging::named: return "named temporary";
    case Staging::named_einval: return "named temporary (O_TMPFILE EINVAL)";
    case Staging::named_enosys: return "named temporary (O_TMPFILE ENOSYS)";
    case Staging::no_proc_linkat: return "O_TMPFILE fallback on ENOENT linkat";
    case Staging::named_link_only: return "named temporary, link fallback";
    }
    return "?";
}

class TemporaryDirectory {
public:
    TemporaryDirectory() : previous_(fs::current_path()) {
        std::string pattern = (fs::temp_directory_path() / "jpws-output-XXXXXX").string();
        const char* directory = ::mkdtemp(pattern.data());
        if (!directory) {
            throw std::runtime_error("Cannot create test directory");
        }
        path_ = directory;
        fs::current_path(path_);
    }

    ~TemporaryDirectory() {
        interception.active = false;
        std::error_code ec;
        fs::current_path(previous_, ec);
        fs::remove_all(path_, ec);
    }

    TemporaryDirectory(const TemporaryDirectory&) = delete;
    TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;

private:
    fs::path previous_;
    fs::path path_;
};

vBytes readBytes(const fs::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        throw std::runtime_error("Cannot read test output");
    }
    return vBytes(std::istreambuf_iterator<char>(stream), {});
}

mode_t permissions(const fs::path& path) {
    struct stat status{};
    if (::stat(path.c_str(), &status) != 0) {
        throw std::runtime_error("Cannot stat test output");
    }
    return status.st_mode & 07777;
}

// Regular jpws_*.jpg files in the working directory (planted symlinks excluded).
std::vector<fs::path> outputPaths() {
    std::vector<fs::path> paths;
    for (const auto& entry : fs::directory_iterator(fs::current_path())) {
        const std::string name = entry.path().filename().string();
        if (name.starts_with("jpws_") && !entry.is_symlink()) {
            paths.push_back(entry.path());
        }
    }
    return paths;
}

bool hasStagingLeftover() {
    return std::ranges::any_of(fs::directory_iterator(fs::current_path()), [](const auto& entry) {
        return entry.path().filename().string().starts_with(".jpws_tmp_");
    });
}

// Includes zero and high bytes, and spans many injected short writes.
vBytes payload() {
    vBytes bytes(1027);
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        bytes[i] = static_cast<Byte>((i * 31) & 0xff);
    }
    return bytes;
}

void begin(Staging staging, Injection injection) {
    interception = {};
    interception.staging = staging;
    interception.injection = injection;
    interception.active = true;
}

void testSuccessfulOutput(Staging staging, Injection injection) {
    TemporaryDirectory directory;
    begin(staging, injection);
    const vBytes bytes = payload();
    std::string returned_name;
    try {
        returned_name = writeOutputFile(bytes);
    }
    catch (const std::exception& error) {
        expect(false, std::format("[{}] successful output threw: {}", stagingName(staging), error.what()));
    }
    interception.active = false;
    const auto paths = outputPaths();
    expect(paths.size() == 1, "successful write creates exactly one output");
    if (paths.size() == 1) {
        const std::string name = paths[0].filename().string();
        expect(name == returned_name, "the returned name is the published file");
        expect(name.size() == std::string_view("jpws_0123456789abc.jpg").size() && name.ends_with(".jpg"),
            "output keeps the jpws_<13 hex>.jpg naming");
        expect(readBytes(paths[0]) == bytes, "all output bytes survive interrupted and short writes");
        expect(permissions(paths[0]) == 0600, "output is private (0600)");
    }
    if (injection != Injection::none) {
        expect(interception.injected, "requested success-path fault was exercised");
    }
    expect(interception.saw_output_fd, "staged output descriptor was observed");
    expect(!interception.visible_before_publish, "no output name exists before publication");
    expect(!hasStagingLeftover(), "no hidden staging file is left behind");
    expect(interception.sync_calls >= 1, "successful output was fsynced");
    if (injection == Injection::short_write_and_eintr) {
        expect(interception.write_calls > 2, "short writes were completed through repeated writes");
    }
}

void testFailure(Staging staging, Injection injection) {
    TemporaryDirectory directory;
    begin(staging, injection);
    bool threw{};
    try {
        (void)writeOutputFile(payload());
    }
    catch (const std::runtime_error&) {
        threw = true;
    }
    interception.active = false;
    expect(interception.injected, std::format("[{}] requested output failure was exercised", stagingName(staging)));
    expect(threw, "output failure is reported to the caller");
    expect(outputPaths().empty(), "failed output is removed");
    expect(!hasStagingLeftover(), "failed output leaves no hidden staging file");
    if (injection == Injection::close_error) {
        expect(interception.close_calls == 1, "failed close is never retried on a released descriptor");
    }
}

// Another process takes the chosen name -- here with a symlink to a private
// file -- between the name being picked and the file being published. The
// publish must not follow or replace it, and must move on to another name.
void testNameTakenAtPublish(Staging staging) {
    TemporaryDirectory directory;
    begin(staging, Injection::name_taken_at_publish);
    interception.sentinel_path = fs::current_path() / "private.txt";
    const vBytes private_bytes{'p', 'r', 'i', 'v', 'a', 't', 'e'};
    {
        std::ofstream sentinel(interception.sentinel_path, std::ios::binary);
        sentinel.write(reinterpret_cast<const char*>(private_bytes.data()),
            static_cast<std::streamsize>(private_bytes.size()));
    }
    if (::chmod(interception.sentinel_path.c_str(), 0600) != 0) {
        throw std::runtime_error("Cannot protect test sentinel");
    }
    const vBytes bytes = payload();
    bool threw{};
    try {
        (void)writeOutputFile(bytes);
    }
    catch (const std::runtime_error&) {
        threw = true;
    }
    interception.active = false;
    expect(!threw, std::format("[{}] a taken name is retried, not fatal", stagingName(staging)));
    expect(interception.injected, "output name was taken during publication");
    expect(interception.publish_calls >= 2, "publication moved on to another name");
    expect(fs::is_symlink(interception.planted_path), "the entry that took the name is not replaced");
    expect(permissions(interception.sentinel_path) == 0600, "planted symlink cannot change private target permissions");
    expect(readBytes(interception.sentinel_path) == private_bytes, "private target bytes are unchanged");
    const auto paths = outputPaths();
    expect(paths.size() == 1, "exactly one output is published under a free name");
    if (paths.size() == 1) {
        expect(readBytes(paths[0]) == bytes, "published output retains all requested bytes");
    }
    expect(!hasStagingLeftover(), "no hidden staging file is left behind");
}

void testDirectoryPinningOnChdir(Staging staging) {
    TemporaryDirectory directory;
    const fs::path original_dir = fs::current_path();
    const fs::path other_dir = original_dir / "other";
    fs::create_directory(other_dir);

    begin(staging, Injection::chdir_before_publish);
    interception.chdir_target = other_dir;
    const vBytes bytes = payload();
    std::string returned_name;
    try {
        returned_name = writeOutputFile(bytes);
    }
    catch (const std::exception& error) {
        expect(false, std::format("[{}] chdir-pinned output threw: {}", stagingName(staging), error.what()));
    }
    interception.active = false;
    expect(interception.injected, "chdir occurred before publication");
    expect(fs::current_path() == other_dir, "process CWD actually changed mid-publish");
    expect(fs::directory_iterator(other_dir) == fs::directory_iterator(),
        "switched CWD receives no published or temporary files");
    const fs::path expected_path = original_dir / returned_name;
    expect(fs::exists(expected_path), "output was published into the original pinned directory");
    if (fs::exists(expected_path)) {
        expect(readBytes(expected_path) == bytes, "pinned output bytes match payload");
        expect(permissions(expected_path) == 0600, "pinned output retains 0600 permissions");
    }
    fs::current_path(original_dir);
    expect(!hasStagingLeftover(), "no hidden staging file left in original directory");
}

void testDirFsyncFailurePreservesOutput(Staging staging) {
    TemporaryDirectory directory;
    begin(staging, Injection::dir_fsync_eio);
    const vBytes bytes = payload();
    std::string err_msg;
    bool threw{};
    try {
        (void)writeOutputFile(bytes);
    }
    catch (const std::runtime_error& e) {
        threw = true;
        err_msg = e.what();
    }
    interception.active = false;
    expect(interception.injected, std::format("[{}] dir fsync EIO was exercised", stagingName(staging)));
    expect(threw, std::format("[{}] dir fsync EIO is reported to caller", stagingName(staging)));
    expect(err_msg.find("was published, but failed to sync output directory") != std::string::npos,
        "dir fsync error reports that output was published");
    const auto paths = outputPaths();
    expect(paths.size() == 1, "dir fsync EIO preserves published output");
    if (paths.size() == 1) {
        expect(err_msg.find(paths[0].filename().string()) != std::string::npos,
            "dir fsync error names the published output file");
        expect(readBytes(paths[0]) == bytes, "preserved output retains all bytes");
        expect(permissions(paths[0]) == 0600, "preserved output retains 0600 permissions");
    }
    expect(!hasStagingLeftover(), "no hidden staging file left behind");
}

void testUnlinkStagedFailurePreservesOutput() {
    TemporaryDirectory directory;
    begin(Staging::named_link_only, Injection::unlink_staged_error);
    const vBytes bytes = payload();
    std::string err_msg;
    bool threw{};
    try {
        (void)writeOutputFile(bytes);
    }
    catch (const std::runtime_error& e) {
        threw = true;
        err_msg = e.what();
    }
    interception.active = false;
    expect(interception.injected, "unlinkat EIO was exercised on hard-link staging cleanup");
    expect(threw, "hard-link staging cleanup failure is reported to caller");
    expect(err_msg.find("was published, but failed to remove temporary staging file") != std::string::npos,
        "cleanup error reports both publication and leftover staging file");
    const auto paths = outputPaths();
    expect(paths.size() == 1, "cleanup failure preserves published output");
    if (paths.size() == 1) {
        expect(readBytes(paths[0]) == bytes, "preserved output retains all bytes");
    }
}

void testStagedEntryReplacedConcurrently(Staging staging) {
    TemporaryDirectory directory;
    begin(staging, Injection::staged_replaced_at_publish);
    const vBytes bytes = payload();
    std::string err_msg;
    bool threw{};
    try {
        (void)writeOutputFile(bytes);
    }
    catch (const std::runtime_error& e) {
        threw = true;
        err_msg = e.what();
    }
    interception.active = false;
    expect(interception.injected, std::format("[{}] concurrent staged replacement was exercised", stagingName(staging)));
    expect(threw, std::format("[{}] concurrent staged replacement is rejected", stagingName(staging)));
    expect(err_msg.find("replaced concurrently") != std::string::npos,
        "concurrent staged replacement reports actionable error");
}

void testStagedFstatFailureCleansUp() {
    TemporaryDirectory directory;
    begin(Staging::named, Injection::staged_fstat_error);
    std::string err_msg;
    bool threw{};
    try {
        (void)writeOutputFile(payload());
    }
    catch (const std::runtime_error& e) {
        threw = true;
        err_msg = e.what();
    }
    interception.active = false;
    expect(interception.injected, "staged fstat EIO was exercised");
    expect(threw, "staged fstat failure is reported to caller");
    expect(err_msg.find("Unable to stat temporary output file") != std::string::npos,
        "staged fstat failure produces expected diagnostic");
    expect(outputPaths().empty(), "staged fstat failure publishes no output");
    expect(!hasStagingLeftover(), "staged fstat failure cleans up temporary file");
}

void testFstatatPrePublishEioReportsSystemError(Staging staging) {
    TemporaryDirectory directory;
    begin(staging, Injection::fstatat_pre_eio);
    std::string err_msg;
    bool threw{};
    try {
        (void)writeOutputFile(payload());
    }
    catch (const std::runtime_error& e) {
        threw = true;
        err_msg = e.what();
    }
    interception.active = false;
    expect(interception.injected, std::format("[{}] pre-publish fstatat EIO was exercised", stagingName(staging)));
    expect(threw, std::format("[{}] pre-publish fstatat EIO throws", stagingName(staging)));
    expect(err_msg.find("Unable to verify temporary output file before publication") != std::string::npos,
        "pre-publish fstatat EIO is reported as verification error, not concurrent replacement");
    expect(err_msg.find("replaced") == std::string::npos,
        "pre-publish fstatat EIO does not misreport replacement");
    expect(outputPaths().empty(), "pre-publish fstatat EIO publishes no output");
    expect(!hasStagingLeftover(), "pre-publish fstatat EIO cleans up temporary file");
}

void testFstatatPostPublishEioPreservesOutput(Staging staging) {
    TemporaryDirectory directory;
    begin(staging, Injection::fstatat_post_eio);
    const vBytes bytes = payload();
    std::string err_msg;
    bool threw{};
    try {
        (void)writeOutputFile(bytes);
    }
    catch (const std::runtime_error& e) {
        threw = true;
        err_msg = e.what();
    }
    interception.active = false;
    expect(interception.injected, std::format("[{}] post-publish fstatat EIO was exercised", stagingName(staging)));
    expect(threw, std::format("[{}] post-publish fstatat EIO throws", stagingName(staging)));
    expect(err_msg.find("was published, but failed to verify published output file") != std::string::npos,
        "post-publish fstatat EIO reports publication and verification failure");
    expect(err_msg.find("replaced") == std::string::npos,
        "post-publish fstatat EIO does not misreport concurrent replacement");
    const auto paths = outputPaths();
    expect(paths.size() == 1, "post-publish fstatat EIO preserves published output");
    if (paths.size() == 1) {
        expect(err_msg.find(paths[0].filename().string()) != std::string::npos,
            "post-publish fstatat EIO names the published file");
        expect(readBytes(paths[0]) == bytes, "preserved output retains all bytes");
    }
    expect(!hasStagingLeftover(), "post-publish fstatat EIO still removes temporary staging file");
}

void testFstatatCleanupEioReportsLeftover() {
    TemporaryDirectory directory;
    begin(Staging::named_link_only, Injection::fstatat_cleanup_eio);
    const vBytes bytes = payload();
    std::string err_msg;
    bool threw{};
    try {
        (void)writeOutputFile(bytes);
    }
    catch (const std::runtime_error& e) {
        threw = true;
        err_msg = e.what();
    }
    interception.active = false;
    expect(interception.injected, "hard-link cleanup fstatat EIO was exercised");
    expect(threw, "hard-link cleanup fstatat EIO is reported as error (not silent success)");
    expect(err_msg.find("was published, but failed to remove temporary staging file") != std::string::npos,
        "hard-link cleanup fstatat EIO reports publication and leftover staging file");
    expect(!interception.staged_name.empty() && err_msg.find(interception.staged_name) != std::string::npos,
        "hard-link cleanup fstatat EIO names the temporary staging file");
    const auto paths = outputPaths();
    expect(paths.size() == 1, "hard-link cleanup fstatat EIO preserves published output");
    if (paths.size() == 1) {
        expect(err_msg.find(paths[0].filename().string()) != std::string::npos,
            "hard-link cleanup fstatat EIO names the published output file");
        expect(readBytes(paths[0]) == bytes, "preserved output retains all bytes");
    }
    expect(hasStagingLeftover(), "hard-link cleanup fstatat EIO leaves staging file untouched when stat fails");
}

void testPermissiveUmaskProduces0600(Staging staging) {
    struct UmaskGuard {
        mode_t prev;
        explicit UmaskGuard(mode_t next) noexcept : prev(::umask(next)) {}
        ~UmaskGuard() { (void)::umask(prev); }
    };
    TemporaryDirectory directory;
    UmaskGuard permissive(0);
    begin(staging, Injection::none);
    const std::string name = writeOutputFile(payload());
    interception.active = false;
    expect(permissions(fs::current_path() / name) == 0600,
        std::format("[{}] output retains 0600 permissions under umask 000", stagingName(staging)));
}

void testOpenatFallbackSymlinkRejection() {
    // This binary is compiled with -DJPWS_DISABLE_OPENAT2 so readFile() exercises
    // the component-by-component openat(O_PATH|O_NOFOLLOW) fallback directly.
    TemporaryDirectory directory;
    const fs::path base = fs::current_path();
    const fs::path real_dir = base / "nested" / "real_dir";
    const fs::path sym_dir = base / "nested" / "sym_dir";
    fs::create_directories(real_dir);
    const fs::path real_script = real_dir / "script.ps1";
    const fs::path leaf_sym = real_dir / "leaf_sym.ps1";
    {
        std::ofstream out(real_script, std::ios::binary);
        out << "Write-Host 'fallback ok'\n";
    }
    fs::create_directory_symlink(real_dir, sym_dir);
    fs::create_symlink(real_script, leaf_sym);

    // Absolute and relative regular paths succeed.
    expect(!readFile(real_script.string(), FileTypeCheck::script_file).empty(),
        "openat fallback reads absolute nested regular file");
    expect(!readFile("nested/real_dir/script.ps1", FileTypeCheck::script_file).empty(),
        "openat fallback reads relative nested regular file");

    // Intermediate and leaf symlinks are rejected with the symlink error.
    for (const std::string& bad : {
             (sym_dir / "script.ps1").string(),
             std::string("nested/sym_dir/script.ps1"),
             leaf_sym.string(),
             std::string("nested/real_dir/leaf_sym.ps1")}) {
        bool rejected = false;
        try {
            (void)readFile(bad, FileTypeCheck::script_file);
        }
        catch (const std::runtime_error& e) {
            rejected = std::string_view(e.what()) == "Error: Symbolic links are not permitted.";
        }
        expect(rejected, std::format("openat fallback rejects symlink path: {}", bad));
    }
}

void testReadFileRejectsModifiedDuringRead() {
    for (const Injection mode : {Injection::modify_input_size_during_read, Injection::modify_input_mtime_during_read}) {
        TemporaryDirectory directory;
        const fs::path script = fs::current_path() / "changing.ps1";
        {
            std::ofstream out(script, std::ios::binary);
            out << "Write-Host 'initial-script'\n";
        }
        begin(Staging::anonymous, mode);
        interception.read_target = script;
        std::string err_msg;
        bool threw = false;
        try {
            (void)readFile(script.string(), FileTypeCheck::script_file);
        }
        catch (const std::runtime_error& e) {
            threw = true;
            err_msg = e.what();
        }
        interception.active = false;
        expect(interception.injected, "readFile mid-read mutation was injected");
        expect(threw, "readFile rejects file modified while being read");
        expect(err_msg.find("changed while it was being read") != std::string::npos,
            std::format("readFile reports concurrent modification (got: {})", err_msg));
    }
}

bool isOutputDescriptor(int fd) {
    return interception.active && fd > STDERR_FILENO && fd == interception.output_fd;
}

bool isDirDescriptor(int fd) {
    return interception.active && fd > STDERR_FILENO && fd == interception.dir_fd;
}

void replaceStagedEntryWithForeignFile() {
    const fs::path staged = fs::current_path() / interception.staged_name;
    const fs::path foreign = fs::current_path() / ".foreign_tmp";
    {
        std::ofstream out(foreign, std::ios::binary);
        out << "attacker";
    }
    fs::rename(foreign, staged);
}

// Shared by the three publish primitives: plant a symlink at the target name
// first, or fail outright, when the test asks for it.
bool interceptPublish(const char* name, int& result) {
    if (!interception.active) {
        return false;
    }
    ++interception.publish_calls;
    if (interception.injection == Injection::staged_replaced_at_publish && !interception.injected
        && !interception.staged_name.empty()) {
        replaceStagedEntryWithForeignFile();
        interception.injected = true;
    }
    if (interception.injection == Injection::name_taken_at_publish && !interception.injected) {
        interception.planted_path = fs::current_path() / name;
        fs::create_symlink(interception.sentinel_path, interception.planted_path);
        interception.injected = true;
    }
    if (interception.injection == Injection::chdir_before_publish && !interception.injected) {
        fs::current_path(interception.chdir_target);
        interception.injected = true;
    }
    if (interception.injection == Injection::publish_error && !interception.injected) {
        interception.injected = true;
        errno = EIO;
        result = -1;
        return true;
    }
    return false;
}

} // namespace

extern "C" int __wrap_open(const char* path, int flags, ...) {
    mode_t mode = 0;
    const bool is_tmpfile = (flags & O_TMPFILE) == O_TMPFILE;
    if ((flags & O_CREAT) != 0 || is_tmpfile) {
        va_list args;
        va_start(args, flags);
        mode = static_cast<mode_t>(va_arg(args, int));
        va_end(args);
    }
    if (interception.active && is_tmpfile
        && interception.staging != Staging::anonymous
        && interception.staging != Staging::no_proc_linkat) {
        if (interception.staging == Staging::named_einval) {
            errno = EINVAL;
        } else if (interception.staging == Staging::named_enosys) {
            errno = ENOSYS;
        } else {
            errno = EOPNOTSUPP; // this "filesystem" has no O_TMPFILE
        }
        return -1;
    }
    const int fd = __real_open(path, flags, mode);
    if (interception.active && fd >= 0) {
        if ((flags & O_DIRECTORY) != 0 && std::string_view(path) == ".") {
            interception.dir_fd = fd;
        }
        if (is_tmpfile || std::string_view(path).starts_with(".jpws_tmp_")) {
            interception.output_fd = fd;
            interception.saw_output_fd = true;
            if (!is_tmpfile) {
                interception.staged_name = path;
            }
        }
    }
    return fd;
}

extern "C" int __wrap_openat(int dirfd, const char* path, int flags, ...) {
    mode_t mode = 0;
    const bool is_tmpfile = (flags & O_TMPFILE) == O_TMPFILE;
    if ((flags & O_CREAT) != 0 || is_tmpfile) {
        va_list args;
        va_start(args, flags);
        mode = static_cast<mode_t>(va_arg(args, int));
        va_end(args);
    }
    if (interception.active && is_tmpfile
        && interception.staging != Staging::anonymous
        && interception.staging != Staging::no_proc_linkat) {
        if (interception.staging == Staging::named_einval) {
            errno = EINVAL;
        } else if (interception.staging == Staging::named_enosys) {
            errno = ENOSYS;
        } else {
            errno = EOPNOTSUPP; // this "filesystem" has no O_TMPFILE
        }
        return -1;
    }
    const int fd = __real_openat(dirfd, path, flags, mode);
    if (interception.active && fd >= 0
        && (is_tmpfile || std::string_view(path).starts_with(".jpws_tmp_"))) {
        interception.output_fd = fd;
        interception.saw_output_fd = true;
        if (!is_tmpfile) {
            interception.staged_name = path;
        }
    }
    return fd;
}

extern "C" int __wrap_fstat(int fd, struct stat* st) {
    if (isOutputDescriptor(fd) && interception.injection == Injection::staged_fstat_error && !interception.injected) {
        interception.injected = true;
        errno = EIO;
        return -1;
    }
    return __real_fstat(fd, st);
}

extern "C" int __wrap_fstatat(int dirfd, const char* pathname, struct stat* st, int flags) {
    if (isDirDescriptor(dirfd) && !interception.injected && pathname != nullptr) {
        const std::string_view name(pathname);
        const bool is_staged = name.starts_with(".jpws_tmp_");
        const bool is_published = name.starts_with("jpws_");
        if (is_staged && interception.publish_calls == 0) {
            if (interception.injection == Injection::fstatat_pre_eintr) {
                interception.injected = true;
                errno = EINTR;
                return -1;
            }
            if (interception.injection == Injection::fstatat_pre_eio) {
                interception.injected = true;
                errno = EIO;
                return -1;
            }
        } else if (is_published && interception.publish_calls > 0) {
            if (interception.injection == Injection::fstatat_post_eintr) {
                interception.injected = true;
                errno = EINTR;
                return -1;
            }
            if (interception.injection == Injection::fstatat_post_eio) {
                interception.injected = true;
                errno = EIO;
                return -1;
            }
        } else if (is_staged && interception.publish_calls > 0) {
            if (interception.injection == Injection::fstatat_cleanup_eintr) {
                interception.injected = true;
                errno = EINTR;
                return -1;
            }
            if (interception.injection == Injection::fstatat_cleanup_eio) {
                interception.injected = true;
                errno = EIO;
                return -1;
            }
        }
    }
    return __real_fstatat(dirfd, pathname, st, flags);
}

extern "C" ssize_t __wrap_read(int fd, void* buffer, size_t count) {
    const ssize_t n = __real_read(fd, buffer, count);
    if (interception.active && !interception.injected && n > 0 && !interception.read_target.empty()) {
        if (interception.injection == Injection::modify_input_size_during_read) {
            interception.injected = true;
            const int wfd = __real_open(interception.read_target.c_str(), O_WRONLY | O_APPEND | O_CLOEXEC, 0);
            if (wfd >= 0) {
                constexpr char extra[] = "# modified\n";
                (void)__real_write(wfd, extra, sizeof(extra) - 1);
                (void)__real_close(wfd);
            }
        } else if (interception.injection == Injection::modify_input_mtime_during_read) {
            interception.injected = true;
            struct stat st{};
            if (__real_fstat(fd, &st) == 0) {
                struct timespec times[2]{ st.st_atim, st.st_mtim };
                times[1].tv_sec += 2;
                (void)::utimensat(AT_FDCWD, interception.read_target.c_str(), times, AT_SYMLINK_NOFOLLOW);
            }
        }
    }
    return n;
}

extern "C" ssize_t __wrap_write(int fd, const void* buffer, size_t count) {
    if (!isOutputDescriptor(fd)) {
        return __real_write(fd, buffer, count);
    }
    ++interception.write_calls;
    if (!outputPaths().empty()) {
        interception.visible_before_publish = true;
    }
    if (interception.injection == Injection::short_write_and_eintr) {
        if (!interception.injected) {
            interception.injected = true;
            errno = EINTR;
            return -1;
        }
        return __real_write(fd, buffer, std::min<std::size_t>(count, 7));
    }
    if (interception.injection == Injection::write_error || interception.injection == Injection::zero_write) {
        if (interception.write_calls == 1) {
            return __real_write(fd, buffer, std::min<std::size_t>(count, 7));
        }
        interception.injected = true;
        errno = EIO;
        return interception.injection == Injection::zero_write ? 0 : -1;
    }
    return __real_write(fd, buffer, count);
}

extern "C" int __wrap_fsync(int fd) {
    if (isDirDescriptor(fd)) {
        ++interception.dir_sync_calls;
        if (!interception.injected) {
            if (interception.injection == Injection::dir_fsync_eintr) {
                interception.injected = true;
                errno = EINTR;
                return -1;
            }
            if (interception.injection == Injection::dir_fsync_einval) {
                interception.injected = true;
                errno = EINVAL;
                return -1;
            }
            if (interception.injection == Injection::dir_fsync_eio) {
                interception.injected = true;
                errno = EIO;
                return -1;
            }
        }
        return __real_fsync(fd);
    }
    if (!isOutputDescriptor(fd)) {
        return __real_fsync(fd);
    }
    ++interception.sync_calls;
    if (!outputPaths().empty()) {
        interception.visible_before_publish = true;
    }
    if (!interception.injected && (interception.injection == Injection::fsync_eintr
        || interception.injection == Injection::fsync_error)) {
        interception.injected = true;
        errno = interception.injection == Injection::fsync_eintr ? EINTR : EIO;
        return -1;
    }
    return __real_fsync(fd);
}

extern "C" int __wrap_close(int fd) {
    if (isDirDescriptor(fd)) {
        interception.dir_fd = -1;
    }
    if (isOutputDescriptor(fd)) {
        ++interception.close_calls;
        // The number may be reused (e.g. by the directory fsync) once closed.
        interception.output_fd = -1;
        if (!interception.injected && interception.injection == Injection::close_error) {
            interception.injected = true;
            // Linux releases the descriptor even when close reports an error.
            (void)__real_close(fd);
            errno = EIO;
            return -1;
        }
    }
    return __real_close(fd);
}

extern "C" int __wrap_linkat(int olddirfd, const char* oldpath, int newdirfd, const char* newpath, int flags) {
    if (interception.active && interception.staging == Staging::no_proc_linkat
        && (oldpath[0] == '\0' || std::string_view(oldpath).starts_with("/proc/"))) {
        errno = ENOENT;
        return -1;
    }
    int result = 0;
    if (interceptPublish(newpath, result)) {
        return result;
    }
    return __real_linkat(olddirfd, oldpath, newdirfd, newpath, flags);
}

extern "C" int __wrap_renameat2(int olddirfd, const char* oldpath, int newdirfd, const char* newpath, unsigned int flags) {
    if (interception.active && interception.staging == Staging::named_link_only) {
        errno = EINVAL; // RENAME_NOREPLACE unsupported here
        return -1;
    }
    int result = 0;
    if (interceptPublish(newpath, result)) {
        return result;
    }
    return __real_renameat2(olddirfd, oldpath, newdirfd, newpath, flags);
}

extern "C" int __wrap_link(const char* oldpath, const char* newpath) {
    int result = 0;
    if (interceptPublish(newpath, result)) {
        return result;
    }
    return __real_link(oldpath, newpath);
}

extern "C" int __wrap_unlinkat(int dirfd, const char* pathname, int flags) {
    if (interception.active && interception.injection == Injection::unlink_staged_error
        && !interception.injected && std::string_view(pathname).starts_with(".jpws_tmp_")) {
        interception.injected = true;
        errno = EIO;
        return -1;
    }
    return __real_unlinkat(dirfd, pathname, flags);
}

int main() {
    try {
        for (Staging staging : {Staging::anonymous, Staging::named, Staging::named_link_only}) {
            for (Injection injection : {Injection::none, Injection::short_write_and_eintr,
                Injection::fsync_eintr, Injection::dir_fsync_eintr, Injection::dir_fsync_einval}) {
                testSuccessfulOutput(staging, injection);
            }
            for (Injection injection : {Injection::write_error, Injection::zero_write,
                Injection::fsync_error, Injection::close_error, Injection::publish_error}) {
                testFailure(staging, injection);
            }
            testDirFsyncFailurePreservesOutput(staging);
            testNameTakenAtPublish(staging);
            testDirectoryPinningOnChdir(staging);
            testPermissiveUmaskProduces0600(staging);
        }
        testUnlinkStagedFailurePreservesOutput();
        testStagedFstatFailureCleansUp();
        for (Staging named_staging : {Staging::named, Staging::named_link_only}) {
            testStagedEntryReplacedConcurrently(named_staging);
            testSuccessfulOutput(named_staging, Injection::fstatat_pre_eintr);
            testSuccessfulOutput(named_staging, Injection::fstatat_post_eintr);
            testFstatatPrePublishEioReportsSystemError(named_staging);
            testFstatatPostPublishEioPreservesOutput(named_staging);
        }
        testSuccessfulOutput(Staging::named_link_only, Injection::fstatat_cleanup_eintr);
        testFstatatCleanupEioReportsLeftover();
        for (Staging fallback_staging : {Staging::named_einval, Staging::named_enosys, Staging::no_proc_linkat}) {
            testSuccessfulOutput(fallback_staging, Injection::none);
        }
        testOpenatFallbackSymlinkRejection();
        testReadFileRejectsModifiedDuringRead();
    }
    catch (const std::exception& error) {
        interception.active = false;
        expect(false, std::string("test fixture failed: ") + error.what());
    }
    std::printf("Output publication tests: %d failure(s).\n", failures);
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
