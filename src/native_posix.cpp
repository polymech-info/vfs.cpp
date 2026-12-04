#if defined(_WIN32)
#error "native_posix.cpp is for POSIX hosts"
#endif

#include "pm/vfs/native.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#ifndef UTIME_OMIT
#define UTIME_OMIT ((1l << 30) - 2l)
#endif

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <limits>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace pm::vfs {
namespace {

int open_root_dir(const std::filesystem::path& root, Error& err)
{
    const int fd = ::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        err = Error::make(errno == ENOENT ? "ENOENT" : "EIO",
                          errno == ENOENT ? "Not found" : std::strerror(errno));
        return -1;
    }
    return fd;
}

std::vector<std::string> split_rel(std::string_view rel)
{
    std::vector<std::string> parts;
    std::string cur;
    for (char c : rel) {
        if (c == '/') {
            if (!cur.empty()) {
                parts.push_back(std::move(cur));
                cur.clear();
            }
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty())
        parts.push_back(std::move(cur));
    return parts;
}

Error map_errno(int e)
{
    if (e == ELOOP || e == EMLINK)
        return Error::make("ELOOP", "symbolic links are not allowed");
    if (e == ENOENT)
        return Error::make("ENOENT", "Not found");
    if (e == ENOTDIR)
        return Error::make("ENOTDIR", "Not a directory");
    if (e == EISDIR)
        return Error::make("EISDIR", "Path is a directory");
    if (e == EEXIST)
        return Error::make("EEXIST", "already exists");
    if (e == ENOTEMPTY)
        return Error::make("ENOTEMPTY", "Directory not empty");
    if (e == EXDEV)
        return Error::make("EXDEV", "move the file onto the same drive");
    return Error::make("EIO", std::strerror(e));
}

bool bad_name(std::string_view name)
{
    return name.empty() || name == "." || name == ".." || name.find('/') != std::string_view::npos;
}

} // namespace

NativeFile::NativeFile(NativeFile&& other) noexcept : fd_(other.fd_)
{
    other.fd_ = -1;
}

NativeFile& NativeFile::operator=(NativeFile&& other) noexcept
{
    if (this == &other)
        return *this;
    close();
    fd_ = other.fd_;
    other.fd_ = -1;
    return *this;
}

NativeFile::~NativeFile()
{
    close();
}

NativeFile::operator bool() const noexcept
{
    return fd_ >= 0;
}

void NativeFile::close()
{
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

NativeFile NativeFile::open_read(const std::filesystem::path& root, std::string_view rel, Error& err)
{
    err = Error::ok();
    NativeDir parent = NativeDir::open_parent(root, rel, false, err);
    if (err || !parent)
        return {};
    return parent.open_file_read(NativeDir::leaf_name(rel), err);
}

std::uint64_t NativeFile::size() const
{
    if (fd_ < 0)
        return 0;
    struct stat st {};
    if (::fstat(fd_, &st) != 0)
        return 0;
    return st.st_size < 0 ? 0 : static_cast<std::uint64_t>(st.st_size);
}

bool NativeFile::seek(std::uint64_t offset)
{
    if (fd_ < 0)
        return false;
    if (offset > static_cast<std::uint64_t>((std::numeric_limits<off_t>::max)()))
        return false;
    return ::lseek(fd_, static_cast<off_t>(offset), SEEK_SET) >= 0;
}

std::size_t NativeFile::read(void* buf, std::size_t n, Error& err)
{
    err = Error::ok();
    if (fd_ < 0) {
        err = Error::make("EIO", "file is closed");
        return 0;
    }
    const ssize_t got = ::read(fd_, buf, n);
    if (got < 0) {
        err = map_errno(errno);
        return 0;
    }
    return static_cast<std::size_t>(got);
}

std::size_t NativeFile::write(const void* buf, std::size_t n, Error& err)
{
    err = Error::ok();
    if (fd_ < 0) {
        err = Error::make("EIO", "file is closed");
        return 0;
    }
    const ssize_t got = ::write(fd_, buf, n);
    if (got < 0) {
        err = map_errno(errno);
        return 0;
    }
    return static_cast<std::size_t>(got);
}

NativeDir::NativeDir(NativeDir&& other) noexcept : fd_(other.fd_)
{
    other.fd_ = -1;
}

NativeDir& NativeDir::operator=(NativeDir&& other) noexcept
{
    if (this == &other)
        return *this;
    close();
    fd_ = other.fd_;
    other.fd_ = -1;
    return *this;
}

NativeDir::~NativeDir()
{
    close();
}

NativeDir::operator bool() const noexcept
{
    return fd_ >= 0;
}

void NativeDir::close()
{
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

NativeDir NativeDir::open_root(const std::filesystem::path& root, Error& err)
{
    NativeDir out;
    err = Error::ok();
    out.fd_ = open_root_dir(root, err);
    return out;
}

std::string NativeDir::leaf_name(std::string_view rel)
{
    const auto parts = split_rel(rel);
    return parts.empty() ? std::string{} : parts.back();
}

NativeDir NativeDir::open_parent(const std::filesystem::path& root, std::string_view rel,
                                 bool create_parents, Error& err, bool /*mutate*/)
{
    NativeDir out;
    err = Error::ok();
    const auto parts = split_rel(rel);
    if (parts.empty()) {
        err = Error::make("EINVAL", "path is required");
        return out;
    }
    for (const auto& p : parts) {
        if (bad_name(p)) {
            err = Error::make("EACCES", "path traversal");
            return out;
        }
    }
    int cur = open_root_dir(root, err);
    if (cur < 0)
        return out;
    for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
        int next = ::openat(cur, parts[i].c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (next < 0 && errno == ENOENT && create_parents) {
            if (::mkdirat(cur, parts[i].c_str(), 0755) != 0 && errno != EEXIST) {
                err = map_errno(errno);
                ::close(cur);
                return out;
            }
            next = ::openat(cur, parts[i].c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        }
        const int saved = errno;
        ::close(cur);
        cur = -1;
        if (next < 0) {
            err = map_errno(saved);
            return out;
        }
        cur = next;
    }
    out.fd_ = cur;
    return out;
}

Error NativeDir::mkdir(std::string_view name)
{
    if (fd_ < 0)
        return Error::make("EIO", "directory is closed");
    if (bad_name(name))
        return Error::make("EACCES", "path traversal");
    if (::mkdirat(fd_, std::string(name).c_str(), 0755) != 0) {
        if (errno == EEXIST) {
            struct stat st {};
            if (::fstatat(fd_, std::string(name).c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0
                && S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode))
                return Error::ok();
            if (S_ISLNK(st.st_mode))
                return Error::make("ELOOP", "symbolic links are not allowed");
        }
        return map_errno(errno);
    }
    return Error::ok();
}

Error NativeDir::unlink(std::string_view name)
{
    if (fd_ < 0)
        return Error::make("EIO", "directory is closed");
    if (bad_name(name))
        return Error::make("EACCES", "path traversal");
    if (::unlinkat(fd_, std::string(name).c_str(), 0) != 0)
        return map_errno(errno);
    return Error::ok();
}

Error NativeDir::rmdir(std::string_view name)
{
    if (fd_ < 0)
        return Error::make("EIO", "directory is closed");
    if (bad_name(name))
        return Error::make("EACCES", "path traversal");
    struct stat st {};
    if (::fstatat(fd_, std::string(name).c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0)
        return map_errno(errno);
    if (S_ISLNK(st.st_mode))
        return Error::make("ELOOP", "symbolic links are not allowed");
    if (!S_ISDIR(st.st_mode))
        return Error::make("ENOTDIR", "Not a directory");
    if (::unlinkat(fd_, std::string(name).c_str(), AT_REMOVEDIR) != 0)
        return map_errno(errno);
    return Error::ok();
}

NativeFile NativeDir::create_exclusive(std::string_view name, Error& err)
{
    NativeFile out;
    err = Error::ok();
    if (fd_ < 0) {
        err = Error::make("EIO", "directory is closed");
        return out;
    }
    if (bad_name(name)) {
        err = Error::make("EACCES", "path traversal");
        return out;
    }
    const int next =
        ::openat(fd_, std::string(name).c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0644);
    if (next < 0) {
        err = map_errno(errno);
        return out;
    }
    out.fd_ = next;
    return out;
}

NativeFile NativeDir::open_file_read(std::string_view name, Error& err)
{
    NativeFile out;
    err = Error::ok();
    if (fd_ < 0) {
        err = Error::make("EIO", "directory is closed");
        return out;
    }
    if (bad_name(name)) {
        err = Error::make("EACCES", "path traversal");
        return out;
    }
    const int next = ::openat(fd_, std::string(name).c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (next < 0) {
        err = map_errno(errno);
        return out;
    }
    struct stat st {};
    if (::fstat(next, &st) != 0) {
        err = map_errno(errno);
        ::close(next);
        return out;
    }
    if (S_ISLNK(st.st_mode)) {
        err = Error::make("ELOOP", "symbolic links are not allowed");
        ::close(next);
        return out;
    }
    if (S_ISDIR(st.st_mode)) {
        err = Error::make("EISDIR", "Path is a directory");
        ::close(next);
        return out;
    }
    if (!S_ISREG(st.st_mode)) {
        err = Error::make("EINVAL", "unsupported file type");
        ::close(next);
        return out;
    }
    out.fd_ = next;
    return out;
}

Error NativeDir::bump_mtime(std::string_view name)
{
    if (fd_ < 0)
        return Error::make("EIO", "directory is closed");
    if (bad_name(name))
        return Error::make("EACCES", "path traversal");
    struct stat st {};
    if (::fstatat(fd_, std::string(name).c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0)
        return map_errno(errno);
    if (S_ISLNK(st.st_mode))
        return Error::make("ELOOP", "symbolic links are not allowed");
    if (::utimensat(fd_, std::string(name).c_str(), nullptr, AT_SYMLINK_NOFOLLOW) != 0)
        return map_errno(errno);
    return Error::ok();
}

Error NativeDir::set_mtime(std::string_view name, std::int64_t unix_ms)
{
    if (fd_ < 0)
        return Error::make("EIO", "directory is closed");
    if (unix_ms <= 0)
        return Error::make("EINVAL", "mtime is required");
    if (bad_name(name))
        return Error::make("EACCES", "path traversal");
    struct stat st {};
    if (::fstatat(fd_, std::string(name).c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0)
        return map_errno(errno);
    if (S_ISLNK(st.st_mode))
        return Error::make("ELOOP", "symbolic links are not allowed");
    struct timespec spec[2] {};
    spec[0].tv_nsec = UTIME_OMIT;
    spec[1].tv_sec = static_cast<time_t>(unix_ms / 1000);
    spec[1].tv_nsec = static_cast<long>((unix_ms % 1000) * 1000000L);
    if (::utimensat(fd_, std::string(name).c_str(), spec, AT_SYMLINK_NOFOLLOW) != 0)
        return map_errno(errno);
    return Error::ok();
}

Error NativeDir::replace_file(std::string_view name, std::string_view bytes,
                              const std::function<bool()>& still_ok)
{
    return replace_file_stream(
        name,
        [&](const std::function<bool(const char*, std::size_t)>& accept) {
            constexpr std::size_t k_chunk = 1024u * 1024u;
            std::size_t at = 0;
            while (at < bytes.size()) {
                const auto n = (std::min)(k_chunk, bytes.size() - at);
                if (!accept(bytes.data() + at, n))
                    return false;
                at += n;
            }
            return true;
        },
        still_ok);
}

Error NativeDir::replace_file_stream(
    std::string_view name,
    const std::function<bool(const std::function<bool(const char*, std::size_t)>& accept)>& feed,
    const std::function<bool()>& still_ok)
{
    if (fd_ < 0)
        return Error::make("EIO", "directory is closed");
    if (!feed)
        return Error::make("EINVAL", "write feed is required");
    if (bad_name(name))
        return Error::make("EACCES", "path traversal");

    std::string temp;
    NativeFile staged;
    for (int attempt = 0; attempt < 64; ++attempt) {
        temp = ".pm-vfs-" + std::to_string(std::random_device{}()) + ".partial";
        Error err;
        staged = create_exclusive(temp, err);
        if (!err && staged)
            break;
        if (err.code != "EEXIST")
            return err;
        staged.close();
        temp.clear();
    }
    if (!staged)
        return Error::make("EIO", "could not open a partial file");

    Error write_err;
    bool aborted = false;
    const bool fed = feed([&](const char* data, std::size_t n) -> bool {
        if (still_ok && !still_ok()) {
            write_err = Error::make("EGRANT", "Folder access was revoked");
            aborted = true;
            return false;
        }
        if (n == 0)
            return true;
        std::size_t at = 0;
        while (at < n) {
            Error err;
            const auto got = staged.write(data + at, n - at, err);
            if (err) {
                write_err = err;
                aborted = true;
                return false;
            }
            if (got == 0) {
                write_err = Error::make("EIO", "write failed");
                aborted = true;
                return false;
            }
            at += got;
        }
        return true;
    });
    if (!fed || aborted) {
        staged.close();
        (void)unlink(temp);
        return write_err ? write_err : Error::make("ECANCELED", "write aborted");
    }
    staged.close();
    if (::renameat(fd_, temp.c_str(), fd_, std::string(name).c_str()) != 0) {
        const auto e = map_errno(errno);
        (void)unlink(temp);
        return e;
    }
    return Error::ok();
}

Error NativeDir::rename_into(std::string_view from_name, NativeDir& dest, std::string_view to_name)
{
    if (fd_ < 0 || !dest)
        return Error::make("EIO", "directory is closed");
    if (bad_name(from_name) || bad_name(to_name))
        return Error::make("EACCES", "path traversal");
    if (::renameat(fd_, std::string(from_name).c_str(), dest.fd_, std::string(to_name).c_str()) != 0)
        return map_errno(errno);
    return Error::ok();
}

Error native_mkdir_p(const std::filesystem::path& root, std::string_view rel)
{
    if (rel.empty())
        return Error::ok();
    Error err;
    NativeDir parent = NativeDir::open_parent(root, rel, true, err);
    if (err)
        return err;
    return parent.mkdir(NativeDir::leaf_name(rel));
}

Error native_enumerate(const std::filesystem::path& dir, std::vector<NativeDirEntry>& out)
{
    out.clear();
    DIR* dp = ::opendir(dir.c_str());
    if (!dp) {
        if (errno == ENOENT)
            return Error::make("ENOENT", "Not found");
        if (errno == ENOTDIR)
            return Error::make("ENOTDIR", "Not a directory");
        return map_errno(errno);
    }

    out.reserve(256);
    while (true) {
        errno = 0;
        const dirent* ent = ::readdir(dp);
        if (!ent) {
            if (errno != 0) {
                const auto e = map_errno(errno);
                ::closedir(dp);
                return e;
            }
            break;
        }
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0)
            continue;
        NativeDirEntry row;
        row.name = ent->d_name;
#if defined(_DIRENT_HAVE_D_TYPE) || defined(DT_UNKNOWN)
        switch (ent->d_type) {
        case DT_DIR:
            row.is_dir = true;
            row.type_known = true;
            break;
        case DT_LNK:
            row.is_symlink = true;
            row.type_known = true;
            break;
        case DT_REG:
            row.type_known = true;
            break;
        case DT_UNKNOWN:
        default:
            break;
        }
#endif
        // Size/mtime require fstatat — left for Store Details pass.
        out.push_back(std::move(row));
    }
    ::closedir(dp);
    return Error::ok();
}

} // namespace pm::vfs
