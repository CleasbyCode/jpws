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
        [[nodiscard]] int release() noexcept { return std::exchange(fd_, -1); }
        void reset(int new_fd = -1) noexcept {
            if (fd_ >= 0) ::close(fd_);
            fd_ = new_fd;
        }
    private:
        int fd_;
    };

    template <typename Fn>
    [[nodiscard]] auto eintrRetry(Fn&& fn) {
        for (;;) {
            const auto rc = fn();
            if (rc >= 0 || errno != EINTR) return rc;
        }
    }

    [[nodiscard]] std::string errnoMessage(int err) {
        return std::system_category().message(err);
    }

    [[noreturn]] void throwPathError(std::string_view action, std::string_view path, int err) {
        throw std::runtime_error(
            std::string(action) + ": " + sanitizeForDisplay(path) + " (" + errnoMessage(err) + ")");
    }

    [[noreturn]] void throwWriteError(std::string_view prefix, int err) {
        throw std::runtime_error(std::string(prefix) + ": " + errnoMessage(err));
    }

    [[nodiscard]] bool hasFileExtension(std::string_view p, std::initializer_list<std::string_view> exts) {
        const std::string_view ext = pathExtension(p);
        const auto ieq = [](char a, char b) static {
            return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
        };
        return std::ranges::any_of(exts, [&](std::string_view expected) {
            return ext.size() == expected.size() && std::ranges::equal(ext, expected, ieq);
        });
    }

    [[nodiscard]] int openNoFollowPathWalk(const char* path, int flags) {
        if (path == nullptr || path[0] == '\0') { errno = ENOENT; return -1; }
        const std::string_view sv(path);
        UniqueFd owned_dir;
        int dir_fd = AT_FDCWD;
        std::size_t pos = 0;

        if (sv[0] == '/') {
            const int root_fd = eintrRetry([] { return ::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC); });
            if (root_fd < 0) return -1;
            owned_dir.reset(root_fd);
            dir_fd = owned_dir.get();
            while (pos < sv.size() && sv[pos] == '/') ++pos;
            if (pos == sv.size()) { errno = EISDIR; return -1; }
        }

        for (;;) {
            const std::size_t slash = sv.find('/', pos);
            const bool is_last = (slash == std::string_view::npos);
            const std::string comp(is_last ? sv.substr(pos) : sv.substr(pos, slash - pos));
            if (is_last) {
                return eintrRetry([&] { return ::openat(dir_fd, comp.c_str(), flags); });
            }

            std::size_t next_pos = slash + 1;
            while (next_pos < sv.size() && sv[next_pos] == '/') ++next_pos;
            if (next_pos == sv.size()) { errno = EISDIR; return -1; }

#if defined(O_PATH)
            UniqueFd next(eintrRetry([&] { return ::openat(dir_fd, comp.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC); }));
            if (next.get() < 0) return -1;
            struct stat st{};
            if (::fstat(next.get(), &st) != 0) return -1;
            if (S_ISLNK(st.st_mode)) { errno = ELOOP; return -1; }
            if (!S_ISDIR(st.st_mode)) { errno = ENOTDIR; return -1; }
#else
            UniqueFd next(eintrRetry([&] { return ::openat(dir_fd, comp.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC); }));
            if (next.get() < 0) return -1;
#endif
            owned_dir.reset(next.release());
            dir_fd = owned_dir.get();
            pos = next_pos;
        }
    }

    [[nodiscard]] int openNoFollowNoSymlinks(const char* path, int flags) {
#if defined(__linux__) && defined(SYS_openat2) && !defined(JPWS_DISABLE_OPENAT2)
        open_how how{};
        how.flags = static_cast<unsigned long long>(flags);
        how.resolve = RESOLVE_NO_SYMLINKS;
        const int fd = eintrRetry([&] {
            return static_cast<int>(::syscall(SYS_openat2, AT_FDCWD, path, &how, sizeof(how)));
        });
        if (fd >= 0 || errno != ENOSYS) return fd;
#endif
        return openNoFollowPathWalk(path, flags);
    }

    void readExact(std::string_view path, int fd, std::span<Byte> buffer) {
        while (!buffer.empty()) {
            const auto chunk = std::min<std::size_t>(buffer.size(), static_cast<std::size_t>(std::numeric_limits<ssize_t>::max()));
            const auto n = ::read(fd, buffer.data(), chunk);
            if (n > 0) { buffer = buffer.subspan(static_cast<std::size_t>(n)); continue; }
            if (n == 0) throw std::runtime_error("Failed to read full file: unexpected EOF.");
            if (errno != EINTR) throwPathError("Failed to read file", path, errno);
        }
    }

    void verifyFileUnchanged(std::string_view path, int fd, const struct stat& expected, std::size_t expected_size) {
        struct stat cur{};
        if (::fstat(fd, &cur) != 0) throwPathError("Failed to stat file after read", path, errno);
        if (!S_ISREG(cur.st_mode)) {
            throw std::runtime_error("Error: \"" + sanitizeForDisplay(path) + "\" is no longer a regular file.");
        }
        if (cur.st_dev != expected.st_dev || cur.st_ino != expected.st_ino ||
            cur.st_mode != expected.st_mode || cur.st_size < 0 ||
            static_cast<std::uintmax_t>(cur.st_size) != static_cast<std::uintmax_t>(expected_size) ||
            cur.st_mtim.tv_sec != expected.st_mtim.tv_sec || cur.st_mtim.tv_nsec != expected.st_mtim.tv_nsec ||
            cur.st_ctim.tv_sec != expected.st_ctim.tv_sec || cur.st_ctim.tv_nsec != expected.st_ctim.tv_nsec) {
            throw std::runtime_error("Error: File \"" + sanitizeForDisplay(path) + "\" changed while it was being read.");
        }
    }

    [[nodiscard]] std::string randomOutputSuffix(std::random_device& rd) {
        std::uniform_int_distribution<std::uint64_t> dist(0, (std::uint64_t{1} << 52) - 1);
        std::uint64_t val = dist(rd);
        static constexpr char HEX[] = "0123456789abcdef";
        std::string out(13, '0');
        for (int i = 12; i >= 0; --i) {
            out[static_cast<std::size_t>(i)] = HEX[val & 0xFU];
            val >>= 4U;
        }
        return out;
    }

    enum class PublishResult { Published, NameTaken, AnonymousLinkUnsupported };

    class StagedOutput {
    public:
        StagedOutput(int dir_fd, std::random_device& rd, bool allow_tmpfile) : dir_fd_(dir_fd) {
            constexpr mode_t MODE = S_IRUSR | S_IWUSR;
            if (allow_tmpfile) {
                const int raw = eintrRetry([&] {
                    return ::openat(dir_fd_, ".", O_TMPFILE | O_WRONLY | O_CLOEXEC, MODE);
                });
                if (raw >= 0) { fd_.reset(raw); return; }
                if (errno != EOPNOTSUPP && errno != EISDIR && errno != EINVAL && errno != ENOSYS) {
                    throwWriteError("Write Error: Unable to create output file", errno);
                }
            }

            constexpr int FLAGS = O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW;
            for (int attempt = 0; attempt < 64; ++attempt) {
                std::string candidate = ".jpws_tmp_" + randomOutputSuffix(rd);
                const int raw = eintrRetry([&] { return ::openat(dir_fd_, candidate.c_str(), FLAGS, MODE); });
                if (raw >= 0) {
                    fd_.reset(raw);
                    struct stat st{};
                    if (eintrRetry([&] { return ::fstat(fd_.get(), &st); }) != 0) {
                        const int err = errno;
                        fd_.reset();
                        (void)eintrRetry([&] { return ::unlinkat(dir_fd_, candidate.c_str(), 0); });
                        throwWriteError("Write Error: Unable to stat temporary output file", err);
                    }
                    staged_dev_ = st.st_dev;
                    staged_ino_ = st.st_ino;
                    staged_path_ = std::move(candidate);
                    return;
                }
                if (errno != EEXIST) throwWriteError("Write Error: Unable to create output file", errno);
            }
            throw std::runtime_error("Write Error: Unable to create a unique temporary output file.");
        }

        ~StagedOutput() {
            fd_.reset();
            if (!published_ && checkStagedIdentity(staged_path_.c_str()).status == IdentityStatus::Match) {
                (void)eintrRetry([&] { return ::unlinkat(dir_fd_, staged_path_.c_str(), 0); });
            }
        }

        StagedOutput(const StagedOutput&) = delete;
        StagedOutput& operator=(const StagedOutput&) = delete;

        [[nodiscard]] int fd() const noexcept { return fd_.get(); }
        [[nodiscard]] int cleanupError() const noexcept { return cleanup_error_; }
        [[nodiscard]] const std::string& stagedPath() const noexcept { return staged_path_; }

        [[nodiscard]] PublishResult publish(const std::string& name) {
            int rc = 0, err = 0;
            bool used_link_fallback = false;

            if (staged_path_.empty()) {
                const std::string proc_path = "/proc/self/fd/" + intToDec(fd_.get());
                rc = ::linkat(AT_FDCWD, proc_path.c_str(), dir_fd_, name.c_str(), AT_SYMLINK_FOLLOW);
                if (rc != 0) {
                    err = errno;
                    if (err == ENOENT || err == ENOTDIR || err == EACCES || err == EPERM || err == ELOOP) {
                        rc = ::linkat(fd_.get(), "", dir_fd_, name.c_str(), AT_EMPTY_PATH);
                        if (rc != 0) {
                            err = errno;
                            if (err == ENOENT || err == EPERM || err == EACCES ||
                                err == EINVAL || err == EOPNOTSUPP || err == ENOSYS) {
                                return PublishResult::AnonymousLinkUnsupported;
                            }
                        }
                    }
                }
            } else {
                const auto pre = checkStagedIdentity(staged_path_.c_str());
                if (pre.status == IdentityStatus::Error) {
                    throwWriteError("Write Error: Unable to verify temporary output file before publication", pre.err);
                }
                if (pre.status != IdentityStatus::Match) {
                    throw std::runtime_error("Write Error: Staged output file was modified or replaced before publication.");
                }
                rc = ::renameat2(dir_fd_, staged_path_.c_str(), dir_fd_, name.c_str(), RENAME_NOREPLACE);
                if (rc != 0) {
                    err = errno;
                    if (err == EINVAL || err == ENOSYS || err == EOPNOTSUPP) {
                        used_link_fallback = true;
                        rc = ::linkat(dir_fd_, staged_path_.c_str(), dir_fd_, name.c_str(), 0);
                        if (rc != 0) err = errno;
                    }
                }
            }

            if (rc == 0) {
                if (!staged_path_.empty()) {
                    const auto post = checkStagedIdentity(name.c_str());
                    if (post.status == IdentityStatus::Error) {
                        published_ = true;
                        bool staging_removed = !used_link_fallback;
                        if (used_link_fallback) {
                            const auto staged = checkStagedIdentity(staged_path_.c_str());
                            if (staged.status == IdentityStatus::Missing || staged.status == IdentityStatus::Mismatch) {
                                staging_removed = true;
                            } else if (staged.status == IdentityStatus::Match) {
                                staging_removed =
                                    (eintrRetry([&] { return ::unlinkat(dir_fd_, staged_path_.c_str(), 0); }) == 0 ||
                                     errno == ENOENT);
                            }
                        }
                        std::string msg =
                            "Write Error: Output file \"" + name +
                            "\" was published, but failed to verify published output file: " + errnoMessage(post.err);
                        if (!staging_removed) {
                            msg += " (temporary staging file \"" + staged_path_ + "\" may remain)";
                        }
                        throw std::runtime_error(std::move(msg));
                    }
                    if (post.status != IdentityStatus::Match) {
                        throw std::runtime_error("Write Error: Staged output file was replaced concurrently during publication.");
                    }
                }
                published_ = true;
                if (used_link_fallback) {
                    const auto staged = checkStagedIdentity(staged_path_.c_str());
                    if (staged.status == IdentityStatus::Error) {
                        cleanup_error_ = staged.err;
                    } else if (staged.status == IdentityStatus::Match &&
                               eintrRetry([&] { return ::unlinkat(dir_fd_, staged_path_.c_str(), 0); }) != 0 &&
                               errno != ENOENT) {
                        cleanup_error_ = errno;
                    }
                }
                return PublishResult::Published;
            }
            if (err == EEXIST) return PublishResult::NameTaken;
            throwWriteError("Write Error: Failed to publish output file", err);
        }

        [[nodiscard]] int close() noexcept {
            const int closing_fd = fd_.release();
            return closing_fd >= 0 ? ::close(closing_fd) : 0;
        }

    private:
        enum class IdentityStatus { Match, Mismatch, Missing, Error };
        struct IdentityCheck {
            IdentityStatus status{IdentityStatus::Missing};
            int err{0};
        };

        [[nodiscard]] IdentityCheck checkStagedIdentity(const char* entry_name) const noexcept {
            if (staged_path_.empty()) return { IdentityStatus::Missing, 0 };
            struct stat st{};
            if (eintrRetry([&] { return ::fstatat(dir_fd_, entry_name, &st, AT_SYMLINK_NOFOLLOW); }) != 0) {
                const int err = errno;
                if (err == ENOENT) return { IdentityStatus::Missing, 0 };
                return { IdentityStatus::Error, err };
            }
            if (st.st_dev == staged_dev_ && st.st_ino == staged_ino_) {
                return { IdentityStatus::Match, 0 };
            }
            return { IdentityStatus::Mismatch, 0 };
        }

        int dir_fd_{-1};
        UniqueFd fd_{};
        std::string staged_path_{};
        dev_t staged_dev_{0};
        ino_t staged_ino_{0};
        bool published_{false};
        int cleanup_error_{0};
    };

    void writeAllBytes(int fd, std::span<const Byte> bytes) {
        while (!bytes.empty()) {
            const auto chunk = std::min<std::size_t>(bytes.size(), static_cast<std::size_t>(std::numeric_limits<ssize_t>::max()));
            const auto n = ::write(fd, bytes.data(), chunk);
            if (n > 0) { bytes = bytes.subspan(static_cast<std::size_t>(n)); continue; }
            if (n == 0) throw std::runtime_error("Write Error: Failed to write complete output file.");
            if (errno != EINTR) throwWriteError("Write Error: Failed to write output file", errno);
        }
    }

    [[nodiscard]] std::optional<std::string> tryWriteOutputFile(
        std::span<const Byte> bytes, int dir_fd, std::random_device& rd, bool allow_tmpfile) {
        StagedOutput output(dir_fd, rd, allow_tmpfile);
        writeAllBytes(output.fd(), bytes);
        if (eintrRetry([&] { return ::fsync(output.fd()); }) != 0) {
            throwWriteError("Write Error: Failed to sync output file", errno);
        }

        std::string filename;
        for (int attempt = 0; attempt < 64 && filename.empty(); ++attempt) {
            std::string candidate = "jpws_" + randomOutputSuffix(rd) + ".jpg";
            const auto status = output.publish(candidate);
            if (status == PublishResult::Published) filename = std::move(candidate);
            else if (status == PublishResult::AnonymousLinkUnsupported) return std::nullopt;
        }
        if (filename.empty()) {
            throw std::runtime_error("Write Error: Unable to create a unique output filename after multiple attempts.");
        }

        struct stat published{};
        const bool have_id = eintrRetry([&] { return ::fstat(output.fd(), &published); }) == 0;
        if (output.close() != 0) {
            const int err = errno;
            struct stat cur{};
            if (have_id &&
                eintrRetry([&] { return ::fstatat(dir_fd, filename.c_str(), &cur, AT_SYMLINK_NOFOLLOW); }) == 0 &&
                cur.st_dev == published.st_dev && cur.st_ino == published.st_ino) {
                (void)eintrRetry([&] { return ::unlinkat(dir_fd, filename.c_str(), 0); });
            }
            throwWriteError("Write Error: Failed to close output file", err);
        }

        if (eintrRetry([&] { return ::fsync(dir_fd); }) != 0) {
            const int err = errno;
            if (err != EINVAL && err != EOPNOTSUPP) {
                throw std::runtime_error(
                    "Write Error: Output file \"" + filename +
                    "\" was published, but failed to sync output directory: " + errnoMessage(err));
            }
        }
        if (output.cleanupError() != 0) {
            throw std::runtime_error(
                "Write Error: Output file \"" + filename +
                "\" was published, but failed to remove temporary staging file \"" +
                output.stagedPath() + "\": " + errnoMessage(output.cleanupError()));
        }
        return filename;
    }
}

vBytes readFile(const std::string& path, FileTypeCheck file_type) {
    const std::string_view leaf = pathFilename(path);
    if (leaf.empty() || leaf == "." || leaf == ".." || !isValidSafeUtf8(path)) {
        throw std::runtime_error("Invalid Input Error: Unsupported characters in filename arguments.");
    }

    // O_NONBLOCK prevents open() from blocking indefinitely on a FIFO or
    // blocking device node before fstat() can enforce S_ISREG.
    UniqueFd fd(openNoFollowNoSymlinks(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (fd.get() < 0) {
        const int err = errno;
        if (err == ENOENT) throw std::runtime_error("Error: File \"" + sanitizeForDisplay(path) + "\" not found.");
        if (err == ELOOP) throw std::runtime_error("Error: Symbolic links are not permitted.");
        throwPathError("Failed to open file", path, err);
    }

    struct stat st{};
    if (::fstat(fd.get(), &st) != 0) throwPathError("Failed to stat file", path, errno);
    if (!S_ISREG(st.st_mode)) {
        throw std::runtime_error("Error: \"" + sanitizeForDisplay(path) + "\" is not a regular file.");
    }
    if (st.st_size <= 0) throw std::runtime_error("Error: File is empty.");
    const auto raw_size = static_cast<std::uintmax_t>(st.st_size);
    if (raw_size > static_cast<std::uintmax_t>(std::numeric_limits<std::size_t>::max())) {
        throw std::runtime_error("Error: File \"" + sanitizeForDisplay(path) + "\" is too large to process on this platform.");
    }
    const auto file_size = static_cast<std::size_t>(raw_size);

    if (file_type == FileTypeCheck::cover_image) {
        if (!hasFileExtension(path, {".jpg", ".jpeg", ".jfif"})) {
            throw std::runtime_error("File Type Error: Invalid image extension. Only expecting \".jpg\", \".jpeg\", or \".jfif\".");
        }
        if (file_size < MIN_COVER_IMAGE_FILE_SIZE) throw std::runtime_error("File Error: Invalid image file size.");
        if (file_size > MAX_IMAGE_FILE_SIZE) throw std::runtime_error("Image File Error: Cover image file exceeds maximum size limit.");
    } else {
        if (!hasFileExtension(path, {".ps1"})) {
            throw std::runtime_error("File Type Error: Invalid script extension. Only expecting \".ps1\".");
        }
        if (file_size < MIN_SCRIPT_FILE_SIZE) throw std::runtime_error("Script File Error: PowerShell script is below minimum size.");
        if (file_size > MAX_SCRIPT_FILE_SIZE + UTF8_BOM_SIZE) {
            throw std::runtime_error("Script File Error: PowerShell script exceeds maximum size limit.");
        }
    }

    vBytes vec(file_size);
    readExact(path, fd.get(), vec);
    verifyFileUnchanged(path, fd.get(), st, file_size);

    if (file_type == FileTypeCheck::cover_image) {
        if (vec.size() < 2 || vec[0] != 0xFF || vec[1] != 0xD8) {
            throw std::runtime_error("File Type Error: Not a valid JPEG file (missing SOI marker).");
        }
    } else {
        const std::size_t payload_size = stripUtf8Bom(vec).size();
        if (payload_size < MIN_SCRIPT_FILE_SIZE) throw std::runtime_error("Script File Error: PowerShell script is below minimum size.");
        if (payload_size > MAX_SCRIPT_FILE_SIZE) throw std::runtime_error("Script File Error: PowerShell script exceeds maximum size limit.");
    }
    return vec;
}

std::string writeOutputFile(std::span<const Byte> bytes) {
    if (bytes.empty()) throw std::runtime_error("Image File Error: Output image is empty.");
    UniqueFd dir_fd(eintrRetry([] { return ::open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC); }));
    if (dir_fd.get() < 0) throwWriteError("Write Error: Unable to open current directory", errno);

    std::random_device rd;
    if (auto published = tryWriteOutputFile(bytes, dir_fd.get(), rd, true)) {
        return std::move(*published);
    }
    return tryWriteOutputFile(bytes, dir_fd.get(), rd, false).value();
}
