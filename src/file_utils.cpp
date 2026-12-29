#include "file_utils.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <fcntl.h>
#include <initializer_list>
#include <limits>
#include <optional>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/stat.h>
#if defined(__linux__)
#include <linux/openat2.h>
#include <sys/syscall.h>
#endif
#include <system_error>
#include <unistd.h>
#include <utility>

namespace {
    constexpr std::size_t MIN_COVER_IMAGE_FILE_SIZE = 134;

    class UniqueFd {
    public:
        explicit UniqueFd(int fd = -1) noexcept : fd_(fd) {}
        ~UniqueFd() { reset(); }

        UniqueFd(const UniqueFd&) = delete;
        UniqueFd& operator=(const UniqueFd&) = delete;
        UniqueFd(UniqueFd&& other) noexcept : fd_(other.release()) {}
        UniqueFd& operator=(UniqueFd&&) = delete;

        [[nodiscard]] int get() const noexcept { return fd_; }

        [[nodiscard]] int release() noexcept {
            return std::exchange(fd_, -1);
        }

        void reset(int new_fd = -1) noexcept {
            if (fd_ >= 0) {
                ::close(fd_);
            }
            fd_ = new_fd;
        }

    private:
        int fd_;
    };

    [[noreturn]] void throwPathError(std::string_view action, std::string_view path, int error_code) {
        std::string msg(action);
        msg.append(": ")
           .append(sanitizeForDisplay(path))
           .append(" (")
           .append(std::system_category().message(error_code))
           .push_back(')');
        throw std::runtime_error(msg);
    }

    struct OpenFileResult {
        UniqueFd fd;
        struct stat status{};
    };

    [[nodiscard]] bool hasValidFilename(std::string_view p) {
        const std::string_view filename = pathFilename(p);
        if (filename.empty() || filename == "." || filename == "..") {
            return false;
        }
        return isValidSafeUtf8(p);
    }

    [[nodiscard]] bool hasFileExtension(std::string_view p, std::initializer_list<std::string_view> exts) {
        const std::string_view ext = pathExtension(p);
        const auto ieq = [](char a, char b) static {
            return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
        };
        return std::ranges::any_of(exts, [&](std::string_view expected) {
            return ext.size() == expected.size() &&
                   std::ranges::equal(ext, expected, ieq);
        });
    }

    void validateCoverImageFile(std::string_view path, std::size_t file_size) {
        if (!hasFileExtension(path, {".jpg", ".jpeg", ".jfif"})) {
            throw std::runtime_error("File Type Error: Invalid image extension. Only expecting \".jpg\", \".jpeg\", or \".jfif\".");
        }
        if (file_size < MIN_COVER_IMAGE_FILE_SIZE) {
            throw std::runtime_error("File Error: Invalid image file size.");
        }
        if (file_size > MAX_IMAGE_FILE_SIZE) {
            throw std::runtime_error("Image File Error: Cover image file exceeds maximum size limit.");
        }
    }

    void validateScriptFile(std::string_view path, std::size_t file_size) {
        if (!hasFileExtension(path, {".ps1"})) {
            throw std::runtime_error("File Type Error: Invalid script extension. Only expecting \".ps1\".");
        }
        if (file_size < MIN_SCRIPT_FILE_SIZE) {
            throw std::runtime_error("Script File Error: PowerShell script is below minimum size.");
        }
        // Allow up to 3 extra bytes on disk for an optional UTF-8 BOM that
        // will be stripped before embedding; readFile checks the exact payload
        // size after inspecting the leading bytes.
        if (file_size > MAX_SCRIPT_FILE_SIZE + UTF8_BOM_SIZE) {
            throw std::runtime_error("Script File Error: PowerShell script exceeds maximum size limit.");
        }
    }

    // Fallback component-by-component openat(O_NOFOLLOW) walk when openat2()
    // is unavailable (ENOSYS) or on non-Linux POSIX. Rejects symlinks in every
    // intermediate directory component as well as the final leaf with ELOOP.
    // Precondition: caller has validated a non-empty leaf filename (no trailing '/').
    [[nodiscard]] int openNoFollowPathWalk(const char* path, int flags) {
        if (path == nullptr || path[0] == '\0') {
            errno = ENOENT;
            return -1;
        }
        const std::string_view sv(path);
        UniqueFd owned_dir;
        int dir_fd = AT_FDCWD;
        std::size_t pos = 0;

        if (sv[0] == '/') {
            int root_fd = -1;
            do {
                root_fd = ::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            } while (root_fd < 0 && errno == EINTR);
            if (root_fd < 0) {
                return -1;
            }
            owned_dir.reset(root_fd);
            dir_fd = owned_dir.get();
            while (pos < sv.size() && sv[pos] == '/') {
                ++pos;
            }
            if (pos == sv.size()) {
                errno = EISDIR;
                return -1;
            }
        }

        for (;;) {
            const std::size_t slash = sv.find('/', pos);
            const bool is_last = (slash == std::string_view::npos);
            const std::string_view comp = is_last ? sv.substr(pos) : sv.substr(pos, slash - pos);
            const std::string comp_str(comp);

            if (is_last) {
                int raw_fd = -1;
                do {
                    raw_fd = ::openat(dir_fd, comp_str.c_str(), flags);
                } while (raw_fd < 0 && errno == EINTR);
                return raw_fd;
            }

            std::size_t next_pos = slash + 1;
            while (next_pos < sv.size() && sv[next_pos] == '/') {
                ++next_pos;
            }
            if (next_pos == sv.size()) {
                errno = EISDIR;
                return -1;
            }

#if defined(O_PATH)
            int next_fd = -1;
            do {
                next_fd = ::openat(dir_fd, comp_str.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC);
            } while (next_fd < 0 && errno == EINTR);
            if (next_fd < 0) {
                return -1;
            }
            struct stat st{};
            if (::fstat(next_fd, &st) != 0) {
                const int err = errno;
                ::close(next_fd);
                errno = err;
                return -1;
            }
            if (S_ISLNK(st.st_mode)) {
                ::close(next_fd);
                errno = ELOOP;
                return -1;
            }
            if (!S_ISDIR(st.st_mode)) {
                ::close(next_fd);
                errno = ENOTDIR;
                return -1;
            }
#else
            int next_fd = -1;
            do {
                next_fd = ::openat(dir_fd, comp_str.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            } while (next_fd < 0 && errno == EINTR);
            if (next_fd < 0) {
                return -1;
            }
#endif
            owned_dir.reset(next_fd);
            dir_fd = owned_dir.get();
            pos = next_pos;
        }
    }

    [[nodiscard]] int openNoFollowNoSymlinks(const char* path, int flags) {
#if defined(__linux__) && defined(SYS_openat2) && !defined(JPWS_DISABLE_OPENAT2)
        int raw_fd = -1;
        open_how how{};
        how.flags = static_cast<unsigned long long>(flags);
        how.resolve = RESOLVE_NO_SYMLINKS;
        do {
            raw_fd = static_cast<int>(::syscall(SYS_openat2, AT_FDCWD, path, &how, sizeof(how)));
        } while (raw_fd < 0 && errno == EINTR);
        if (raw_fd >= 0 || errno != ENOSYS) {
            return raw_fd;
        }
#endif
        return openNoFollowPathWalk(path, flags);
    }

    [[nodiscard]] OpenFileResult openRegularFileNoFollow(const std::string& path) {
        // Opening a FIFO for reading normally blocks until a writer connects.
        // Open non-blocking first so that fstat() can reject every non-regular
        // file without allowing an untrusted input path to hang the process.
        // O_NONBLOCK has no effect on subsequent I/O for regular files.
        // RESOLVE_NO_SYMLINKS (via openat2 on Linux) rejects symlinks in any
        // intermediate directory component as well as the final leaf.
        constexpr int OPEN_FLAGS = O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;

        const int raw_fd = openNoFollowNoSymlinks(path.c_str(), OPEN_FLAGS);

        OpenFileResult result{ .fd = UniqueFd(raw_fd) };

        if (result.fd.get() < 0) {
            const int error_code = errno;

            if (error_code == ENOENT) {
                throw std::runtime_error("Error: File \"" + sanitizeForDisplay(path) + "\" not found.");
            }
            if (error_code == ELOOP) {
                throw std::runtime_error("Error: Symbolic links are not permitted.");
            }

            throwPathError("Failed to open file", path, error_code);
        }

        if (::fstat(result.fd.get(), &result.status) != 0) {
            throwPathError("Failed to stat file", path, errno);
        }

        if (!S_ISREG(result.status.st_mode)) {
            throw std::runtime_error("Error: \"" + sanitizeForDisplay(path) + "\" is not a regular file.");
        }

        return result;
    }

    [[nodiscard]] std::size_t fileSizeFromStat(std::string_view path, const struct stat& status) {
        if (status.st_size <= 0) {
            throw std::runtime_error("Error: File is empty.");
        }

        const auto raw_size = static_cast<std::uintmax_t>(status.st_size);
        if (raw_size > static_cast<std::uintmax_t>(std::numeric_limits<std::size_t>::max())) {
            throw std::runtime_error("Error: File \"" + sanitizeForDisplay(path) + "\" is too large to process on this platform.");
        }

        return static_cast<std::size_t>(raw_size);
    }

    void validateFileType(std::string_view path, std::size_t file_size, FileTypeCheck file_type) {
        if (file_type == FileTypeCheck::cover_image) {
            validateCoverImageFile(path, file_size);
        } else {
            validateScriptFile(path, file_size);
        }
    }

    void readExact(std::string_view path, int fd, std::span<Byte> buffer) {
        while (!buffer.empty()) {
            const auto chunk_size = std::min<std::size_t>(buffer.size(), static_cast<std::size_t>(std::numeric_limits<ssize_t>::max()));
            const auto bytes_read = ::read(fd, buffer.data(), chunk_size);

            if (bytes_read > 0) {
                buffer = buffer.subspan(static_cast<std::size_t>(bytes_read));
                continue;
            }
            if (bytes_read == 0) {
                throw std::runtime_error("Failed to read full file: unexpected EOF.");
            }
            if (errno != EINTR) {
                throwPathError("Failed to read file", path, errno);
            }
        }
    }

    [[nodiscard]] bool sameTimestamp(const timespec& lhs, const timespec& rhs) {
        return lhs.tv_sec == rhs.tv_sec && lhs.tv_nsec == rhs.tv_nsec;
    }

    void verifyFileUnchanged(std::string_view path, int fd, const struct stat& expected_status, std::size_t expected_size) {
        struct stat current_status{};

        if (::fstat(fd, &current_status) != 0) {
            throwPathError("Failed to stat file after read", path, errno);
        }

        if (!S_ISREG(current_status.st_mode)) {
            throw std::runtime_error("Error: \"" + sanitizeForDisplay(path) + "\" is no longer a regular file.");
        }

        if (current_status.st_dev != expected_status.st_dev ||
            current_status.st_ino != expected_status.st_ino ||
            current_status.st_mode != expected_status.st_mode ||
            current_status.st_size < 0 ||
            static_cast<std::uintmax_t>(current_status.st_size) != static_cast<std::uintmax_t>(expected_size) ||
            !sameTimestamp(current_status.st_mtim, expected_status.st_mtim) ||
            !sameTimestamp(current_status.st_ctim, expected_status.st_ctim)) {
            throw std::runtime_error("Error: File \"" + sanitizeForDisplay(path) + "\" changed while it was being read.");
        }
    }

    void validateJpegSoiMarker(std::span<const Byte> bytes) {
        if (bytes.size() < 2 || bytes[0] != 0xFF || bytes[1] != 0xD8) {
            throw std::runtime_error("File Type Error: Not a valid JPEG file (missing SOI marker).");
        }
    }
}

vBytes readFile(const std::string& path, FileTypeCheck file_type) {
    if (!hasValidFilename(path)) {
        throw std::runtime_error("Invalid Input Error: Unsupported characters in filename arguments.");
    }

    auto open_file = openRegularFileNoFollow(path);
    const std::size_t file_size = fileSizeFromStat(path, open_file.status);
    validateFileType(path, file_size, file_type);

    vBytes vec(file_size);
    readExact(path, open_file.fd.get(), vec);
    verifyFileUnchanged(path, open_file.fd.get(), open_file.status, file_size);

    if (file_type == FileTypeCheck::cover_image) {
        validateJpegSoiMarker(vec);
    } else {
        const std::size_t payload_size = stripUtf8Bom(vec).size();
        if (payload_size < MIN_SCRIPT_FILE_SIZE) {
            throw std::runtime_error("Script File Error: PowerShell script is below minimum size.");
        }
        if (payload_size > MAX_SCRIPT_FILE_SIZE) {
            throw std::runtime_error("Script File Error: PowerShell script exceeds maximum size limit.");
        }
    }

    return vec;
}

namespace {
    [[noreturn]] void throwWriteError(std::string_view prefix, int error_code) {
        throw std::runtime_error(std::string(prefix) + ": " + std::system_category().message(error_code));
    }

    [[nodiscard]] std::string randomOutputSuffix(std::random_device& rd) {
        constexpr std::uint64_t OUTPUT_SUFFIX_MASK = (std::uint64_t{1} << 52) - 1;
        std::uniform_int_distribution<std::uint64_t> dist(0, OUTPUT_SUFFIX_MASK);
        std::uint64_t val = dist(rd);
        static constexpr char HEX[] = "0123456789abcdef";
        std::string out(13, '0');
        for (int i = 12; i >= 0; --i) {
            out[static_cast<std::size_t>(i)] = HEX[val & 0xFU];
            val >>= 4U;
        }
        return out;
    }

    [[nodiscard]] bool isProcfsUnavailableErrno(int err) noexcept {
        return err == ENOENT || err == ENOTDIR || err == EACCES || err == EPERM || err == ELOOP;
    }

    [[nodiscard]] bool isEmptyPathLinkUnsupportedErrno(int err) noexcept {
        return err == ENOENT || err == EPERM || err == EACCES ||
               err == EINVAL || err == EOPNOTSUPP || err == ENOSYS;
    }

    enum class PublishResult { Published, NameTaken, AnonymousLinkUnsupported };

    // The finished image is staged where no other process can see it under its
    // final name. Where the filesystem supports O_TMPFILE the staged file has no
    // name at all, so an interrupted or killed run (jpws installs no signal
    // handlers, so Ctrl-C included) leaves nothing behind. Otherwise it is
    // written under a hidden ".jpws_tmp_<13 hex digits>" name, removed on every
    // path that unwinds; there, Ctrl-C, SIGKILL, a crash or power loss mid-write
    // can leave that hidden 0600 file behind. A partial image never appears
    // under the final name.
    class StagedOutput {
    public:
        StagedOutput(int dir_fd, std::random_device& rd, bool allow_tmpfile = true)
            : dir_fd_(dir_fd) {
            constexpr mode_t OUTPUT_MODE = S_IRUSR | S_IWUSR;
            if (allow_tmpfile) {
                int raw_fd = -1;
                do {
                    raw_fd = ::openat(dir_fd_, ".", O_TMPFILE | O_WRONLY | O_CLOEXEC, OUTPUT_MODE);
                } while (raw_fd < 0 && errno == EINTR);
                if (raw_fd >= 0) {
                    fd_.reset(raw_fd);
                    return;
                }
                // EOPNOTSUPP: filesystem has no O_TMPFILE. EISDIR: pre-3.11
                // kernel that saw only O_DIRECTORY. EINVAL/ENOSYS: FUSE,
                // network/VM mounts, or preload layers rejecting O_TMPFILE.
                if (errno != EOPNOTSUPP && errno != EISDIR && errno != EINVAL && errno != ENOSYS) {
                    throwWriteError("Write Error: Unable to create output file", errno);
                }
            }

            constexpr int OUTPUT_FLAGS = O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW;
            constexpr int MAX_TEMP_ATTEMPTS = 64;
            for (int attempt = 0; attempt < MAX_TEMP_ATTEMPTS; ++attempt) {
                std::string candidate = ".jpws_tmp_" + randomOutputSuffix(rd);
                int raw_fd = -1;
                do {
                    raw_fd = ::openat(dir_fd_, candidate.c_str(), OUTPUT_FLAGS, OUTPUT_MODE);
                } while (raw_fd < 0 && errno == EINTR);
                if (raw_fd >= 0) {
                    fd_.reset(raw_fd);
                    struct UnlinkGuard {
                        int dir_fd;
                        const char* path;
                        bool armed = true;
                        ~UnlinkGuard() {
                            if (armed) {
                                (void)::unlinkat(dir_fd, path, 0);
                            }
                        }
                    } unlink_guard{dir_fd_, candidate.c_str()};

                    struct stat st{};
                    if (::fstat(fd_.get(), &st) != 0) {
                        const int err = errno;
                        fd_.reset();
                        throwWriteError("Write Error: Unable to stat temporary output file", err);
                    }
                    staged_dev_ = st.st_dev;
                    staged_ino_ = st.st_ino;
                    staged_path_ = std::move(candidate);
                    unlink_guard.armed = false;
                    return;
                }
                if (errno != EEXIST) {
                    throwWriteError("Write Error: Unable to create output file", errno);
                }
            }
            throw std::runtime_error("Write Error: Unable to create a unique temporary output file.");
        }

        ~StagedOutput() {
            fd_.reset();
            if (!published_ && !staged_path_.empty() && matchesStagedIdentity(staged_path_.c_str())) {
                (void)::unlinkat(dir_fd_, staged_path_.c_str(), 0);
            }
        }

        StagedOutput(const StagedOutput&) = delete;
        StagedOutput& operator=(const StagedOutput&) = delete;

        [[nodiscard]] int fd() const noexcept { return fd_.get(); }
        [[nodiscard]] int cleanupError() const noexcept { return cleanup_error_; }
        [[nodiscard]] const std::string& stagedPath() const noexcept { return staged_path_; }

        // Give the staged file `name` inside `dir_fd_` without ever replacing
        // an existing entry. Returns NameTaken when `name` exists, or
        // AnonymousLinkUnsupported when an O_TMPFILE inode cannot be linked
        // because /proc is unavailable and AT_EMPTY_PATH is unprivileged/unsupported.
        [[nodiscard]] PublishResult publish(const std::string& name) {
            int rc = 0;
            int err = 0;
            bool used_link_fallback = false;
            if (staged_path_.empty()) {
                // The supported way to name an O_TMPFILE inode. link() never
                // replaces an entry. The /proc route needs no privilege;
                // AT_EMPTY_PATH covers a system without /proc mounted.
                const std::string proc_path = "/proc/self/fd/" + intToDec(fd_.get());
                rc = ::linkat(AT_FDCWD, proc_path.c_str(), dir_fd_, name.c_str(), AT_SYMLINK_FOLLOW);
                if (rc != 0) {
                    err = errno;
                    if (isProcfsUnavailableErrno(err)) {
                        rc = ::linkat(fd_.get(), "", dir_fd_, name.c_str(), AT_EMPTY_PATH);
                        if (rc != 0) {
                            err = errno;
                            if (isEmptyPathLinkUnsupportedErrno(err)) {
                                return PublishResult::AnonymousLinkUnsupported;
                            }
                        }
                    }
                }
            } else {
                // Named-temporary fallback: verify the staged directory entry still
                // refers to our open inode before and after publishing. This catches
                // concurrent replacement in a shared directory, though running in a
                // private trusted output directory is still required when O_TMPFILE
                // is unavailable.
                if (!matchesStagedIdentity(staged_path_.c_str())) {
                    throw std::runtime_error("Write Error: Staged output file was modified or replaced before publication.");
                }
                rc = ::renameat2(dir_fd_, staged_path_.c_str(), dir_fd_, name.c_str(), RENAME_NOREPLACE);
                if (rc != 0) {
                    err = errno;
                    if (err == EINVAL || err == ENOSYS || err == EOPNOTSUPP) {
                        // No RENAME_NOREPLACE here: linkat() is the other no-replace primitive.
                        used_link_fallback = true;
                        rc = ::linkat(dir_fd_, staged_path_.c_str(), dir_fd_, name.c_str(), 0);
                        if (rc != 0) {
                            err = errno;
                        }
                    }
                }
            }
            if (rc == 0) {
                if (!staged_path_.empty()) {
                    if (!matchesStagedIdentity(name.c_str())) {
                        throw std::runtime_error("Write Error: Staged output file was replaced concurrently during publication.");
                    }
                }
                published_ = true;
                if (used_link_fallback && matchesStagedIdentity(staged_path_.c_str())) {
                    if (::unlinkat(dir_fd_, staged_path_.c_str(), 0) != 0 && errno != ENOENT) {
                        cleanup_error_ = errno;
                    }
                }
                return PublishResult::Published;
            }
            if (err == EEXIST) {
                return PublishResult::NameTaken;
            }
            throwWriteError("Write Error: Failed to publish output file", err);
        }

        // Linux releases the descriptor even when close reports an error, so it
        // is never retried and the destructor will not close a reused number.
        [[nodiscard]] int close() noexcept {
            const int closing_fd = fd_.release();
            return closing_fd >= 0 ? ::close(closing_fd) : 0;
        }

    private:
        [[nodiscard]] bool matchesStagedIdentity(const char* entry_name) const noexcept {
            if (staged_path_.empty()) {
                return false;
            }
            struct stat st{};
            return ::fstatat(dir_fd_, entry_name, &st, AT_SYMLINK_NOFOLLOW) == 0 &&
                   st.st_dev == staged_dev_ &&
                   st.st_ino == staged_ino_;
        }

        int dir_fd_{-1};
        UniqueFd fd_{};
        std::string staged_path_{}; // empty for an unnamed O_TMPFILE file
        dev_t staged_dev_{0};
        ino_t staged_ino_{0};
        bool published_{false};
        int cleanup_error_{0};
    };

    void writeAllBytes(int fd, std::span<const Byte> bytes) {
        while (!bytes.empty()) {
            const auto chunk_size = std::min<std::size_t>(bytes.size(), static_cast<std::size_t>(std::numeric_limits<ssize_t>::max()));
            const auto bytes_written = ::write(fd, bytes.data(), chunk_size);

            if (bytes_written > 0) {
                bytes = bytes.subspan(static_cast<std::size_t>(bytes_written));
                continue;
            }
            if (bytes_written == 0) {
                throw std::runtime_error("Write Error: Failed to write complete output file.");
            }
            if (errno != EINTR) {
                throwWriteError("Write Error: Failed to write output file", errno);
            }
        }
    }

    [[nodiscard]] std::optional<std::string> tryWriteOutputFile(
        std::span<const Byte> bytes,
        int dir_fd,
        std::random_device& rd,
        bool allow_tmpfile) {
        constexpr int MAX_OUTPUT_ATTEMPTS = 64;

        StagedOutput output(dir_fd, rd, allow_tmpfile);
        writeAllBytes(output.fd(), bytes);

        // Publishing is the commit, so the data must be durable first.
        while (::fsync(output.fd()) != 0) {
            const int error_code = errno;
            if (error_code == EINTR) {
                continue;
            }
            throwWriteError("Write Error: Failed to sync output file", error_code);
        }

        std::string output_filename;
        for (int attempt = 0; attempt < MAX_OUTPUT_ATTEMPTS && output_filename.empty(); ++attempt) {
            std::string candidate = "jpws_" + randomOutputSuffix(rd) + ".jpg";
            const PublishResult status = output.publish(candidate);
            if (status == PublishResult::Published) {
                output_filename = std::move(candidate);
            } else if (status == PublishResult::AnonymousLinkUnsupported) {
                return std::nullopt;
            }
        }
        if (output_filename.empty()) {
            throw std::runtime_error("Write Error: Unable to create a unique output filename after multiple attempts.");
        }

        struct stat published_file{};
        const bool have_identity = ::fstat(output.fd(), &published_file) == 0;
        if (output.close() != 0) {
            const int error_code = errno;
            // Best-effort cleanup of the name just published: skip a path that has
            // already been replaced. This identity check and unlink are not atomic.
            struct stat current_file{};
            if (have_identity && ::fstatat(dir_fd, output_filename.c_str(), &current_file, AT_SYMLINK_NOFOLLOW) == 0
                && current_file.st_dev == published_file.st_dev
                && current_file.st_ino == published_file.st_ino) {
                (void)::unlinkat(dir_fd, output_filename.c_str(), 0);
            }
            throwWriteError("Write Error: Failed to close output file", error_code);
        }
        // Directory durability: sync the parent directory so the new entry is
        // durable across crashes. Ignore EINVAL/EOPNOTSUPP on filesystems that
        // do not support syncing directory descriptors, and preserve the
        // successfully published output file if syncing fails.
        int dir_sync_error = 0;
        while (::fsync(dir_fd) != 0) {
            const int error_code = errno;
            if (error_code == EINTR) {
                continue;
            }
            if (error_code == EINVAL || error_code == EOPNOTSUPP) {
                break;
            }
            dir_sync_error = error_code;
            break;
        }
        if (dir_sync_error != 0) {
            throw std::runtime_error(
                "Write Error: Output file \"" + output_filename +
                "\" was published, but failed to sync output directory: " +
                std::system_category().message(dir_sync_error));
        }
        if (output.cleanupError() != 0) {
            throw std::runtime_error(
                "Write Error: Output file \"" + output_filename +
                "\" was published, but failed to remove temporary staging file \"" +
                output.stagedPath() + "\": " +
                std::system_category().message(output.cleanupError()));
        }
        return output_filename;
    }
}

std::string writeOutputFile(std::span<const Byte> bytes) {
    if (bytes.empty()) {
        throw std::runtime_error("Image File Error: Output image is empty.");
    }

    int raw_dir_fd = -1;
    do {
        raw_dir_fd = ::open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    } while (raw_dir_fd < 0 && errno == EINTR);
    if (raw_dir_fd < 0) {
        throwWriteError("Write Error: Unable to open current directory", errno);
    }
    UniqueFd dir_fd(raw_dir_fd);

    std::random_device rd;
    if (auto published = tryWriteOutputFile(bytes, dir_fd.get(), rd, /*allow_tmpfile=*/true)) {
        return std::move(*published);
    }
    // With allow_tmpfile=false, StagedOutput always creates a named temporary
    // file whose publish() never returns AnonymousLinkUnsupported.
    return tryWriteOutputFile(bytes, dir_fd.get(), rd, /*allow_tmpfile=*/false).value();
}
