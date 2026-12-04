#pragma once

#include "pm/vfs/error.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace pm::vfs {

/// Retained OS file handle opened under a mount root without following
/// symbolic links or reparse points on any relative component. The configured
/// mount root itself may resolve once; everything under it is nofollow.
class NativeFile {
public:
    NativeFile() = default;
    NativeFile(const NativeFile&) = delete;
    NativeFile& operator=(const NativeFile&) = delete;
    NativeFile(NativeFile&& other) noexcept;
    NativeFile& operator=(NativeFile&& other) noexcept;
    ~NativeFile();

    explicit operator bool() const noexcept;
    void close();

    /// Open a regular file under @p root / @p rel. Rejects symlinks, directories,
    /// and path escape. @p rel must already be sanitized (no `..`).
    static NativeFile open_read(const std::filesystem::path& root, std::string_view rel, Error& err);

    [[nodiscard]] std::uint64_t size() const;
    bool seek(std::uint64_t offset);
    std::size_t read(void* buf, std::size_t n, Error& err);
    /// Append/write from the current position (or start after create).
    std::size_t write(const void* buf, std::size_t n, Error& err);

private:
    friend class NativeDir;
#if defined(_WIN32)
    void* handle_ = reinterpret_cast<void*>(static_cast<std::intptr_t>(-1));
#else
    int fd_ = -1;
#endif
};

/// Directory handle under a mount root. Child ops use openat-style nofollow.
class NativeDir {
public:
    NativeDir() = default;
    NativeDir(const NativeDir&) = delete;
    NativeDir& operator=(const NativeDir&) = delete;
    NativeDir(NativeDir&& other) noexcept;
    NativeDir& operator=(NativeDir&& other) noexcept;
    ~NativeDir();

    explicit operator bool() const noexcept;
    void close();

    static NativeDir open_root(const std::filesystem::path& root, Error& err);
    /// Walk every component of @p rel except the leaf. When @p create_parents
    /// is set, missing intermediate directories are created (nofollow).
    /// @p mutate requests the right to add children. Delete and rename are
    /// requested on the child, not on the share root. A read leaves it false
    /// so a folder that can be listed can still be opened.
    static NativeDir open_parent(const std::filesystem::path& root, std::string_view rel,
                                 bool create_parents, Error& err, bool mutate = false);
    static std::string leaf_name(std::string_view rel);

    /// Create @p name as a directory; ok if it already exists as a real dir.
    Error mkdir(std::string_view name);
    /// Remove a non-directory entry (file or symlink). Symlinks are not followed.
    Error unlink(std::string_view name);
    /// Remove an empty directory (not a symlink).
    Error rmdir(std::string_view name);
    /// Exclusive empty-file create. Fails with EEXIST if the name is taken.
    NativeFile create_exclusive(std::string_view name, Error& err);
    /// Open an existing regular file for reading (nofollow).
    NativeFile open_file_read(std::string_view name, Error& err);
    /// Bump mtime on an existing real file or directory; rejects symlinks.
    Error bump_mtime(std::string_view name);
    /// Set mtime to Unix milliseconds. Does not create the entry. Rejects symlinks.
    Error set_mtime(std::string_view name, std::int64_t unix_ms);
    /// Stage @p bytes into a temp child, then rename over @p name (atomic replace).
    /// @p still_ok is polled during the write; empty means no live check.
    Error replace_file(std::string_view name, std::string_view bytes,
                       const std::function<bool()>& still_ok);
    /// Same as @ref replace_file, but @p feed pushes chunks into @p accept.
    /// Return false from @p feed or @p accept to abort (temp is removed).
    Error replace_file_stream(
        std::string_view name,
        const std::function<bool(const std::function<bool(const char*, std::size_t)>& accept)>& feed,
        const std::function<bool()>& still_ok);
    /// Same-volume rename of a child into @p dest (may be *this).
    Error rename_into(std::string_view from_name, NativeDir& dest, std::string_view to_name);

private:
#if defined(_WIN32)
    void* handle_ = reinterpret_cast<void*>(static_cast<std::intptr_t>(-1));
#else
    int fd_ = -1;
#endif
};

/// Create every directory along @p rel (nofollow). Equivalent to mkdir -p.
Error native_mkdir_p(const std::filesystem::path& root, std::string_view rel);

/// One child from @ref native_enumerate. Windows FindFirstFileEx often fills
/// size/mtime for free; POSIX readdir usually only type (via d_type).
struct NativeDirEntry {
    std::string name;
    bool is_dir = false;
    bool is_symlink = false;
    bool type_known = false;
    bool size_known = false;
    std::uint64_t size = 0;
    bool mtime_known = false;
    std::int64_t mtime_ms = 0;
};

/// Lightweight directory enumeration. Skips `.` / `..`. Does not follow the
/// directory itself — caller must have jailed/verified @p dir.
Error native_enumerate(const std::filesystem::path& dir, std::vector<NativeDirEntry>& out);

} // namespace pm::vfs
