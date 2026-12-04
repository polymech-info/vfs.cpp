#if !defined(_WIN32)
#error "native_win.cpp is for Windows hosts"
#endif

#include "pm/vfs/native.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winternl.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <random>
#include <string>
#include <utility>
#include <vector>

#pragma comment(lib, "ntdll.lib")

extern "C" __declspec(dllimport) NTSTATUS NTAPI NtSetInformationFile(
    HANDLE FileHandle,
    PIO_STATUS_BLOCK IoStatusBlock,
    PVOID FileInformation,
    ULONG Length,
    FILE_INFORMATION_CLASS FileInformationClass);

#ifndef FILE_OPEN
#define FILE_OPEN 0x00000001
#endif
#ifndef FILE_CREATE
#define FILE_CREATE 0x00000002
#endif
#ifndef FILE_OPEN_IF
#define FILE_OPEN_IF 0x00000003
#endif
#ifndef FILE_OVERWRITE_IF
#define FILE_OVERWRITE_IF 0x00000005
#endif
#ifndef FILE_OPEN_REPARSE_POINT
#define FILE_OPEN_REPARSE_POINT 0x00200000
#endif
#ifndef FILE_NON_DIRECTORY_FILE
#define FILE_NON_DIRECTORY_FILE 0x00000040
#endif
#ifndef FILE_DIRECTORY_FILE
#define FILE_DIRECTORY_FILE 0x00000001
#endif
#ifndef FILE_SYNCHRONOUS_IO_NONALERT
#define FILE_SYNCHRONOUS_IO_NONALERT 0x00000020
#endif
#ifndef FILE_DELETE_ON_CLOSE
#define FILE_DELETE_ON_CLOSE 0x00001000
#endif
#ifndef OBJ_CASE_INSENSITIVE
#define OBJ_CASE_INSENSITIVE 0x00000040L
#endif
#ifndef STATUS_OBJECT_NAME_NOT_FOUND
#define STATUS_OBJECT_NAME_NOT_FOUND ((NTSTATUS)0xC0000034L)
#endif
#ifndef STATUS_OBJECT_PATH_NOT_FOUND
#define STATUS_OBJECT_PATH_NOT_FOUND ((NTSTATUS)0xC000003AL)
#endif
#ifndef STATUS_OBJECT_NAME_COLLISION
#define STATUS_OBJECT_NAME_COLLISION ((NTSTATUS)0xC0000035L)
#endif
#ifndef STATUS_NOT_A_DIRECTORY
#define STATUS_NOT_A_DIRECTORY ((NTSTATUS)0xC0000103L)
#endif
#ifndef STATUS_STOPPED_ON_SYMLINK
#define STATUS_STOPPED_ON_SYMLINK ((NTSTATUS)0x8000002DL)
#endif
#ifndef STATUS_REPARSE_POINT_NOT_RESOLVED
#define STATUS_REPARSE_POINT_NOT_RESOLVED ((NTSTATUS)0xC0000280L)
#endif
#ifndef STATUS_FILE_IS_A_DIRECTORY
#define STATUS_FILE_IS_A_DIRECTORY ((NTSTATUS)0xC00000BAL)
#endif
#ifndef STATUS_DIRECTORY_NOT_EMPTY
#define STATUS_DIRECTORY_NOT_EMPTY ((NTSTATUS)0xC0000101L)
#endif
#ifndef STATUS_ACCESS_DENIED
#define STATUS_ACCESS_DENIED ((NTSTATUS)0xC0000022L)
#endif
#ifndef FileRenameInformation
#define FileRenameInformation 10
#endif
#ifndef FileDispositionInformation
#define FileDispositionInformation 13
#endif
#ifndef FileBasicInformation
#define FileBasicInformation 4
#endif

namespace pm::vfs {
namespace {

bool is_invalid(void* h) noexcept
{
    return h == nullptr || h == INVALID_HANDLE_VALUE;
}

std::wstring path_w(const std::filesystem::path& p)
{
    return p.wstring();
}

std::vector<std::wstring> split_rel_w(std::string_view rel)
{
    std::vector<std::wstring> parts;
    std::string cur;
    auto flush = [&] {
        if (cur.empty())
            return;
        parts.push_back(std::filesystem::path(cur).wstring());
        cur.clear();
    };
    for (char c : rel) {
        if (c == '/')
            flush();
        else
            cur.push_back(c);
    }
    flush();
    return parts;
}

bool bad_name_w(const std::wstring& name)
{
    return name.empty() || name == L"." || name == L".." || name.find(L'\\') != std::wstring::npos
        || name.find(L'/') != std::wstring::npos;
}

bool handle_is_reparse(HANDLE h)
{
    BY_HANDLE_FILE_INFORMATION info {};
    if (!GetFileInformationByHandle(h, &info))
        return true;
    return (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

bool handle_is_directory(HANDLE h)
{
    BY_HANDLE_FILE_INFORMATION info {};
    if (!GetFileInformationByHandle(h, &info))
        return false;
    return (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

Error map_status(NTSTATUS st)
{
    if (st == STATUS_OBJECT_NAME_NOT_FOUND || st == STATUS_OBJECT_PATH_NOT_FOUND)
        return Error::make("ENOENT", "Not found");
    if (st == STATUS_OBJECT_NAME_COLLISION)
        return Error::make("EEXIST", "already exists");
    if (st == STATUS_NOT_A_DIRECTORY)
        return Error::make("ENOTDIR", "Not a directory");
    if (st == STATUS_FILE_IS_A_DIRECTORY)
        return Error::make("EISDIR", "Path is a directory");
    if (st == STATUS_DIRECTORY_NOT_EMPTY)
        return Error::make("ENOTEMPTY", "Directory not empty");
    if (st == STATUS_ACCESS_DENIED)
        return Error::make("EACCES", "Forbidden");
    if (st == STATUS_STOPPED_ON_SYMLINK || st == STATUS_REPARSE_POINT_NOT_RESOLVED)
        return Error::make("ELOOP", "symbolic links are not allowed");
    return Error::make("EIO", "open failed");
}

HANDLE open_root_once(const std::wstring& path, DWORD access, DWORD& win_err)
{
    const HANDLE h = CreateFileW(
        path.c_str(),
        access,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS,
        nullptr);
    win_err = h == INVALID_HANDLE_VALUE ? GetLastError() : 0;
    return h;
}

HANDLE open_root_dir(const std::filesystem::path& root, bool mutate, Error& err)
{
    const std::wstring w = path_w(root);
    const DWORD read = FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | FILE_TRAVERSE | SYNCHRONIZE;
    // The share root is only a parent. Adding a target folder needs
    // FILE_ADD_SUBDIRECTORY. DELETE here means "delete this folder", which
    // fails while an editor has the share open. Rename and unlink ask for
    // DELETE on the child handle, not on the root.
    const DWORD access = mutate ? (read | FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY) : read;
    DWORD win_err = 0;
    const HANDLE h = open_root_once(w, access, win_err);
    if (h == INVALID_HANDLE_VALUE) {
        if (win_err == ERROR_FILE_NOT_FOUND || win_err == ERROR_PATH_NOT_FOUND)
            err = Error::make("ENOENT", "Not found");
        else if (win_err == ERROR_ACCESS_DENIED)
            err = Error::make("EACCES", "cannot open the shared folder");
        else if (win_err == ERROR_SHARING_VIOLATION)
            err = Error::make("EBUSY", "the shared folder is in use");
        else
            err = Error::make("EIO", "mount root is invalid");
        return INVALID_HANDLE_VALUE;
    }
    if (!handle_is_directory(h)) {
        CloseHandle(h);
        err = Error::make("ENOTDIR", "mount root is not a directory");
        return INVALID_HANDLE_VALUE;
    }
    return h;
}

struct OpenOpts {
    bool directory = false;
    bool create = false;
    bool exclusive = false;
    bool write = false;
    bool delete_access = false;
    /// FILE_WRITE_ATTRIBUTES only. SetFileTime does not need delete or write-data.
    bool attributes = false;
    /// Right to add children under this directory. Delete stays on delete_access.
    bool mutate = false;
    /// Open the reparse point itself (for unlink). Default rejects links.
    bool allow_reparse = false;
};

HANDLE open_relative(HANDLE parent, const std::wstring& name, OpenOpts opts, Error& err)
{
    UNICODE_STRING uname {};
    uname.Buffer = const_cast<WCHAR*>(name.c_str());
    uname.Length = static_cast<USHORT>(name.size() * sizeof(WCHAR));
    uname.MaximumLength = uname.Length;

    OBJECT_ATTRIBUTES oa {};
    InitializeObjectAttributes(&oa, &uname, OBJ_CASE_INSENSITIVE, parent, nullptr);

    IO_STATUS_BLOCK iosb {};
    HANDLE child = INVALID_HANDLE_VALUE;
    ULONG options = FILE_OPEN_REPARSE_POINT | FILE_SYNCHRONOUS_IO_NONALERT;
    options |= opts.directory ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE;

    ACCESS_MASK access = FILE_READ_ATTRIBUTES | SYNCHRONIZE;
    if (opts.directory) {
        access |= FILE_LIST_DIRECTORY | FILE_TRAVERSE;
        if (opts.mutate)
            access |= FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY;
        if (opts.delete_access)
            access |= FILE_DELETE_CHILD | DELETE;
    }
    if (opts.attributes)
        access |= FILE_WRITE_ATTRIBUTES;
    if (opts.write)
        // DELETE is required for NtSetInformationFile FileRenameInformation
        // on this handle. Timestamp updates use attributes instead.
        access |= FILE_GENERIC_WRITE | FILE_GENERIC_READ | DELETE;
    else if (!opts.directory && !opts.attributes)
        access |= FILE_GENERIC_READ;
    if (opts.delete_access)
        access |= DELETE;

    ULONG disposition = FILE_OPEN;
    if (opts.create && opts.exclusive)
        disposition = FILE_CREATE;
    else if (opts.create)
        disposition = FILE_OPEN_IF;

    const NTSTATUS st = NtCreateFile(
        &child,
        access,
        &oa,
        &iosb,
        nullptr,
        opts.directory ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        disposition,
        options,
        nullptr,
        0);
    if (!NT_SUCCESS(st) || child == INVALID_HANDLE_VALUE) {
        err = map_status(st);
        return INVALID_HANDLE_VALUE;
    }
    if (!opts.allow_reparse && handle_is_reparse(child)) {
        CloseHandle(child);
        err = Error::make("ELOOP", "symbolic links are not allowed");
        return INVALID_HANDLE_VALUE;
    }
    return child;
}

struct FILE_DISPOSITION_INFORMATION {
    BOOLEAN DeleteFile;
};

struct FILE_BASIC_INFORMATION {
    LARGE_INTEGER CreationTime;
    LARGE_INTEGER LastAccessTime;
    LARGE_INTEGER LastWriteTime;
    LARGE_INTEGER ChangeTime;
    ULONG FileAttributes;
};

struct FILE_RENAME_INFORMATION {
    BOOLEAN ReplaceIfExists;
    HANDLE RootDirectory;
    ULONG FileNameLength;
    WCHAR FileName[1];
};

} // namespace

NativeFile::NativeFile(NativeFile&& other) noexcept : handle_(other.handle_)
{
    other.handle_ = INVALID_HANDLE_VALUE;
}

NativeFile& NativeFile::operator=(NativeFile&& other) noexcept
{
    if (this == &other)
        return *this;
    close();
    handle_ = other.handle_;
    other.handle_ = INVALID_HANDLE_VALUE;
    return *this;
}

NativeFile::~NativeFile()
{
    close();
}

NativeFile::operator bool() const noexcept
{
    return !is_invalid(handle_);
}

void NativeFile::close()
{
    if (!is_invalid(handle_)) {
        CloseHandle(static_cast<HANDLE>(handle_));
        handle_ = INVALID_HANDLE_VALUE;
    }
}

NativeFile NativeFile::open_read(const std::filesystem::path& root, std::string_view rel, Error& err)
{
    NativeFile out;
    err = Error::ok();
    NativeDir parent = NativeDir::open_parent(root, rel, false, err, false);
    if (err || !parent)
        return out;
    return parent.open_file_read(NativeDir::leaf_name(rel), err);
}

std::uint64_t NativeFile::size() const
{
    if (is_invalid(handle_))
        return 0;
    LARGE_INTEGER li {};
    if (!GetFileSizeEx(static_cast<HANDLE>(handle_), &li) || li.QuadPart < 0)
        return 0;
    return static_cast<std::uint64_t>(li.QuadPart);
}

bool NativeFile::seek(std::uint64_t offset)
{
    if (is_invalid(handle_))
        return false;
    if (offset > static_cast<std::uint64_t>((std::numeric_limits<LONGLONG>::max)()))
        return false;
    LARGE_INTEGER move {};
    move.QuadPart = static_cast<LONGLONG>(offset);
    LARGE_INTEGER neu {};
    return SetFilePointerEx(static_cast<HANDLE>(handle_), move, &neu, FILE_BEGIN) != 0;
}

std::size_t NativeFile::read(void* buf, std::size_t n, Error& err)
{
    err = Error::ok();
    if (is_invalid(handle_)) {
        err = Error::make("EIO", "file is closed");
        return 0;
    }
    if (n > static_cast<std::size_t>((std::numeric_limits<DWORD>::max)()))
        n = static_cast<std::size_t>((std::numeric_limits<DWORD>::max)());
    DWORD got = 0;
    if (!ReadFile(static_cast<HANDLE>(handle_), buf, static_cast<DWORD>(n), &got, nullptr)) {
        err = Error::make("EIO", "read failed");
        return 0;
    }
    return static_cast<std::size_t>(got);
}

std::size_t NativeFile::write(const void* buf, std::size_t n, Error& err)
{
    err = Error::ok();
    if (is_invalid(handle_)) {
        err = Error::make("EIO", "file is closed");
        return 0;
    }
    if (n > static_cast<std::size_t>((std::numeric_limits<DWORD>::max)()))
        n = static_cast<std::size_t>((std::numeric_limits<DWORD>::max)());
    DWORD got = 0;
    if (!WriteFile(static_cast<HANDLE>(handle_), buf, static_cast<DWORD>(n), &got, nullptr)) {
        err = Error::make("EIO", "write failed");
        return 0;
    }
    return static_cast<std::size_t>(got);
}

NativeDir::NativeDir(NativeDir&& other) noexcept : handle_(other.handle_)
{
    other.handle_ = INVALID_HANDLE_VALUE;
}

NativeDir& NativeDir::operator=(NativeDir&& other) noexcept
{
    if (this == &other)
        return *this;
    close();
    handle_ = other.handle_;
    other.handle_ = INVALID_HANDLE_VALUE;
    return *this;
}

NativeDir::~NativeDir()
{
    close();
}

NativeDir::operator bool() const noexcept
{
    return !is_invalid(handle_);
}

void NativeDir::close()
{
    if (!is_invalid(handle_)) {
        CloseHandle(static_cast<HANDLE>(handle_));
        handle_ = INVALID_HANDLE_VALUE;
    }
}

NativeDir NativeDir::open_root(const std::filesystem::path& root, Error& err)
{
    NativeDir out;
    err = Error::ok();
    out.handle_ = open_root_dir(root, true, err);
    return out;
}

std::string NativeDir::leaf_name(std::string_view rel)
{
    const auto parts = split_rel_w(rel);
    if (parts.empty())
        return {};
    return std::filesystem::path(parts.back()).string();
}

NativeDir NativeDir::open_parent(const std::filesystem::path& root, std::string_view rel,
                                 bool create_parents, Error& err, bool mutate)
{
    NativeDir out;
    err = Error::ok();
    const auto parts = split_rel_w(rel);
    if (parts.empty()) {
        err = Error::make("EINVAL", "path is required");
        return out;
    }
    for (const auto& p : parts) {
        if (bad_name_w(p)) {
            err = Error::make("EACCES", "path traversal");
            return out;
        }
    }
    HANDLE cur = open_root_dir(root, mutate, err);
    if (cur == INVALID_HANDLE_VALUE)
        return out;
    for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
        OpenOpts opts;
        opts.directory = true;
        opts.mutate = mutate;
        HANDLE next = open_relative(cur, parts[i], opts, err);
        if (next == INVALID_HANDLE_VALUE && err.code == "ENOENT" && create_parents) {
            err = Error::ok();
            opts.create = true;
            opts.exclusive = true;
            next = open_relative(cur, parts[i], opts, err);
            if (next == INVALID_HANDLE_VALUE && err.code == "EEXIST") {
                err = Error::ok();
                opts.create = false;
                opts.exclusive = false;
                next = open_relative(cur, parts[i], opts, err);
            }
        }
        CloseHandle(cur);
        cur = INVALID_HANDLE_VALUE;
        if (next == INVALID_HANDLE_VALUE)
            return out;
        cur = next;
    }
    out.handle_ = cur;
    return out;
}

Error NativeDir::mkdir(std::string_view name)
{
    if (is_invalid(handle_))
        return Error::make("EIO", "directory is closed");
    const auto w = std::filesystem::path(std::string(name)).wstring();
    if (bad_name_w(w))
        return Error::make("EACCES", "path traversal");
    Error err;
    OpenOpts opts;
    opts.directory = true;
    opts.create = true;
    opts.exclusive = true;
    opts.mutate = true;
    HANDLE child = open_relative(static_cast<HANDLE>(handle_), w, opts, err);
    if (child != INVALID_HANDLE_VALUE) {
        CloseHandle(child);
        return Error::ok();
    }
    if (err.code == "EEXIST") {
        err = Error::ok();
        opts.create = false;
        opts.exclusive = false;
        child = open_relative(static_cast<HANDLE>(handle_), w, opts, err);
        if (child == INVALID_HANDLE_VALUE)
            return err;
        const bool ok = handle_is_directory(child) && !handle_is_reparse(child);
        CloseHandle(child);
        return ok ? Error::ok() : Error::make("EEXIST", "already exists");
    }
    return err;
}

Error NativeDir::unlink(std::string_view name)
{
    if (is_invalid(handle_))
        return Error::make("EIO", "directory is closed");
    const auto w = std::filesystem::path(std::string(name)).wstring();
    if (bad_name_w(w))
        return Error::make("EACCES", "path traversal");
    Error err;
    OpenOpts opts;
    opts.delete_access = true;
    opts.allow_reparse = true; // delete the link itself, do not follow
    // Prefer non-directory; if that fails as EISDIR, caller should use rmdir.
    HANDLE child = open_relative(static_cast<HANDLE>(handle_), w, opts, err);
    if (child == INVALID_HANDLE_VALUE) {
        return err;
    }
    FILE_DISPOSITION_INFORMATION disp {};
    disp.DeleteFile = TRUE;
    IO_STATUS_BLOCK iosb {};
    const NTSTATUS st =
        NtSetInformationFile(child, &iosb, &disp, sizeof disp, (FILE_INFORMATION_CLASS)FileDispositionInformation);
    CloseHandle(child);
    if (!NT_SUCCESS(st))
        return map_status(st);
    return Error::ok();
}

Error NativeDir::rmdir(std::string_view name)
{
    if (is_invalid(handle_))
        return Error::make("EIO", "directory is closed");
    const auto w = std::filesystem::path(std::string(name)).wstring();
    if (bad_name_w(w))
        return Error::make("EACCES", "path traversal");
    Error err;
    OpenOpts opts;
    opts.directory = true;
    opts.delete_access = true;
    HANDLE child = open_relative(static_cast<HANDLE>(handle_), w, opts, err);
    if (child == INVALID_HANDLE_VALUE)
        return err;
    if (handle_is_reparse(child)) {
        CloseHandle(child);
        return Error::make("ELOOP", "symbolic links are not allowed");
    }
    FILE_DISPOSITION_INFORMATION disp {};
    disp.DeleteFile = TRUE;
    IO_STATUS_BLOCK iosb {};
    const NTSTATUS st =
        NtSetInformationFile(child, &iosb, &disp, sizeof disp, (FILE_INFORMATION_CLASS)FileDispositionInformation);
    CloseHandle(child);
    if (!NT_SUCCESS(st))
        return map_status(st);
    return Error::ok();
}

NativeFile NativeDir::create_exclusive(std::string_view name, Error& err)
{
    NativeFile out;
    err = Error::ok();
    if (is_invalid(handle_)) {
        err = Error::make("EIO", "directory is closed");
        return out;
    }
    const auto w = std::filesystem::path(std::string(name)).wstring();
    if (bad_name_w(w)) {
        err = Error::make("EACCES", "path traversal");
        return out;
    }
    OpenOpts opts;
    opts.create = true;
    opts.exclusive = true;
    opts.write = true;
    HANDLE child = open_relative(static_cast<HANDLE>(handle_), w, opts, err);
    if (child == INVALID_HANDLE_VALUE)
        return out;
    out.handle_ = child;
    return out;
}

NativeFile NativeDir::open_file_read(std::string_view name, Error& err)
{
    NativeFile out;
    err = Error::ok();
    if (is_invalid(handle_)) {
        err = Error::make("EIO", "directory is closed");
        return out;
    }
    const auto w = std::filesystem::path(std::string(name)).wstring();
    if (bad_name_w(w)) {
        err = Error::make("EACCES", "path traversal");
        return out;
    }
    OpenOpts opts;
    HANDLE child = open_relative(static_cast<HANDLE>(handle_), w, opts, err);
    if (child == INVALID_HANDLE_VALUE)
        return out;
    if (handle_is_directory(child)) {
        CloseHandle(child);
        err = Error::make("EISDIR", "Path is a directory");
        return out;
    }
    out.handle_ = child;
    return out;
}

Error NativeDir::bump_mtime(std::string_view name)
{
    if (is_invalid(handle_))
        return Error::make("EIO", "directory is closed");
    const auto w = std::filesystem::path(std::string(name)).wstring();
    if (bad_name_w(w))
        return Error::make("EACCES", "path traversal");
    Error err;
    OpenOpts opts;
    opts.directory = false;
    opts.attributes = true;
    HANDLE child = open_relative(static_cast<HANDLE>(handle_), w, opts, err);
    if (child == INVALID_HANDLE_VALUE) {
        // Try as directory.
        err = Error::ok();
        opts.directory = true;
        child = open_relative(static_cast<HANDLE>(handle_), w, opts, err);
        if (child == INVALID_HANDLE_VALUE)
            return err;
    }
    FILETIME now {};
    GetSystemTimeAsFileTime(&now);
    const BOOL ok = SetFileTime(child, nullptr, nullptr, &now);
    CloseHandle(child);
    return ok ? Error::ok() : Error::make("EACCES", "could not update mtime");
}

Error NativeDir::set_mtime(std::string_view name, std::int64_t unix_ms)
{
    if (is_invalid(handle_))
        return Error::make("EIO", "directory is closed");
    if (unix_ms <= 0)
        return Error::make("EINVAL", "mtime is required");
    const auto w = std::filesystem::path(std::string(name)).wstring();
    if (bad_name_w(w))
        return Error::make("EACCES", "path traversal");
    Error err;
    OpenOpts opts;
    opts.directory = false;
    opts.attributes = true;
    HANDLE child = open_relative(static_cast<HANDLE>(handle_), w, opts, err);
    if (child == INVALID_HANDLE_VALUE) {
        err = Error::ok();
        opts.directory = true;
        child = open_relative(static_cast<HANDLE>(handle_), w, opts, err);
        if (child == INVALID_HANDLE_VALUE)
            return err;
    }
    const auto ticks = static_cast<std::uint64_t>(unix_ms) * 10000ULL + 116444736000000000ULL;
    FILETIME written {};
    written.dwLowDateTime = static_cast<DWORD>(ticks);
    written.dwHighDateTime = static_cast<DWORD>(ticks >> 32);
    const BOOL ok = SetFileTime(child, nullptr, nullptr, &written);
    CloseHandle(child);
    return ok ? Error::ok() : Error::make("EACCES", "could not update mtime");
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
    if (is_invalid(handle_))
        return Error::make("EIO", "directory is closed");
    if (!feed)
        return Error::make("EINVAL", "write feed is required");
    const auto leaf = std::filesystem::path(std::string(name)).wstring();
    if (bad_name_w(leaf))
        return Error::make("EACCES", "path traversal");

    std::wstring temp;
    NativeFile staged;
    for (int attempt = 0; attempt < 64; ++attempt) {
        temp = L".pm-vfs-" + std::to_wstring(std::random_device{}()) + L".partial";
        Error err;
        OpenOpts opts;
        opts.create = true;
        opts.exclusive = true;
        opts.write = true;
        HANDLE child = open_relative(static_cast<HANDLE>(handle_), temp, opts, err);
        if (child != INVALID_HANDLE_VALUE) {
            staged.handle_ = child;
            break;
        }
        if (err.code != "EEXIST")
            return err;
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
        (void)unlink(std::filesystem::path(temp).string());
        return write_err ? write_err : Error::make("ECANCELED", "write aborted");
    }

    // Rename temp -> name with replace.
    // Length = offset of FileName + name bytes (FileName[1] is already counted once in sizeof).
    const auto name_bytes = leaf.size() * sizeof(WCHAR);
    const auto rename_size =
        offsetof(FILE_RENAME_INFORMATION, FileName) + (name_bytes == 0 ? sizeof(WCHAR) : name_bytes);
    std::vector<char> buf(rename_size, 0);
    auto* ren = reinterpret_cast<FILE_RENAME_INFORMATION*>(buf.data());
    ren->ReplaceIfExists = TRUE;
    ren->RootDirectory = static_cast<HANDLE>(handle_);
    ren->FileNameLength = static_cast<ULONG>(name_bytes);
    if (name_bytes)
        std::memcpy(ren->FileName, leaf.c_str(), name_bytes);
    IO_STATUS_BLOCK iosb {};
    const NTSTATUS st = NtSetInformationFile(static_cast<HANDLE>(staged.handle_), &iosb, ren,
                                             static_cast<ULONG>(rename_size),
                                             (FILE_INFORMATION_CLASS)FileRenameInformation);
    staged.close();
    if (!NT_SUCCESS(st)) {
        (void)unlink(std::filesystem::path(temp).string());
        return map_status(st);
    }
    return Error::ok();
}

Error NativeDir::rename_into(std::string_view from_name, NativeDir& dest, std::string_view to_name)
{
    if (is_invalid(handle_) || !dest)
        return Error::make("EIO", "directory is closed");
    const auto from_w = std::filesystem::path(std::string(from_name)).wstring();
    const auto to_w = std::filesystem::path(std::string(to_name)).wstring();
    if (bad_name_w(from_w) || bad_name_w(to_w))
        return Error::make("EACCES", "path traversal");
    Error err;
    OpenOpts opts;
    opts.delete_access = true;
    opts.write = true;
    // Try file first, then directory.
    HANDLE child = open_relative(static_cast<HANDLE>(handle_), from_w, opts, err);
    if (child == INVALID_HANDLE_VALUE) {
        err = Error::ok();
        opts.directory = true;
        child = open_relative(static_cast<HANDLE>(handle_), from_w, opts, err);
        if (child == INVALID_HANDLE_VALUE)
            return err;
    }
    const auto name_bytes = to_w.size() * sizeof(WCHAR);
    const auto rename_size =
        offsetof(FILE_RENAME_INFORMATION, FileName) + (name_bytes == 0 ? sizeof(WCHAR) : name_bytes);
    std::vector<char> buf(rename_size, 0);
    auto* ren = reinterpret_cast<FILE_RENAME_INFORMATION*>(buf.data());
    ren->ReplaceIfExists = FALSE;
    ren->RootDirectory = static_cast<HANDLE>(dest.handle_);
    ren->FileNameLength = static_cast<ULONG>(name_bytes);
    if (name_bytes)
        std::memcpy(ren->FileName, to_w.c_str(), name_bytes);
    IO_STATUS_BLOCK iosb {};
    const NTSTATUS st = NtSetInformationFile(child, &iosb, ren, static_cast<ULONG>(rename_size),
                                             (FILE_INFORMATION_CLASS)FileRenameInformation);
    CloseHandle(child);
    if (!NT_SUCCESS(st))
        return map_status(st);
    return Error::ok();
}

Error native_mkdir_p(const std::filesystem::path& root, std::string_view rel)
{
    if (rel.empty())
        return Error::ok();
    Error err;
    NativeDir parent = NativeDir::open_parent(root, rel, true, err, true);
    if (err)
        return err;
    return parent.mkdir(NativeDir::leaf_name(rel));
}

Error native_enumerate(const std::filesystem::path& dir, std::vector<NativeDirEntry>& out)
{
    out.clear();
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(dir, ec);
    if (ec)
        return Error::make(ec == std::errc::no_such_file_or_directory ? "ENOENT" : "EIO",
                           ec == std::errc::no_such_file_or_directory ? "Not found" : ec.message());
    if (std::filesystem::is_symlink(status))
        return Error::make("ELOOP", "symbolic links are not allowed");
    if (!std::filesystem::is_directory(status))
        return Error::make("ENOTDIR", "Not a directory");

    const auto pattern = (dir / "*").wstring();
    WIN32_FIND_DATAW data {};
    const HANDLE find = FindFirstFileExW(
        pattern.c_str(),
        FindExInfoBasic,
        &data,
        FindExSearchNameMatch,
        nullptr,
        FIND_FIRST_EX_LARGE_FETCH);
    if (find == INVALID_HANDLE_VALUE) {
        const DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_NO_MORE_FILES)
            return Error::ok();
        return Error::make("EIO", "FindFirstFileExW failed");
    }

    out.reserve(256);
    do {
        if (data.cFileName[0] == L'.'
            && (data.cFileName[1] == L'\0'
                || (data.cFileName[1] == L'.' && data.cFileName[2] == L'\0')))
            continue;
        NativeDirEntry row;
        {
            const auto u8 = std::filesystem::path(data.cFileName).u8string();
            row.name.assign(reinterpret_cast<const char*>(u8.data()), u8.size());
        }
        const DWORD attrs = data.dwFileAttributes;
        row.is_dir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
        row.is_symlink = (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
        row.type_known = true;
        if (!row.is_dir) {
            const auto hi = static_cast<std::uint64_t>(data.nFileSizeHigh);
            const auto lo = static_cast<std::uint64_t>(data.nFileSizeLow);
            row.size = (hi << 32) | lo;
            row.size_known = true;
        } else {
            row.size = 0;
            row.size_known = true;
        }
        ULARGE_INTEGER ticks {};
        ticks.LowPart = data.ftLastWriteTime.dwLowDateTime;
        ticks.HighPart = data.ftLastWriteTime.dwHighDateTime;
        // FILETIME → Unix ms: subtract 1601–1970 epoch and convert 100ns → ms.
        if (ticks.QuadPart >= 116444736000000000ULL) {
            row.mtime_ms =
                static_cast<std::int64_t>((ticks.QuadPart - 116444736000000000ULL) / 10000ULL);
            row.mtime_known = true;
        }
        out.push_back(std::move(row));
    } while (FindNextFileW(find, &data));

    const DWORD end = GetLastError();
    FindClose(find);
    if (end != ERROR_NO_MORE_FILES && end != ERROR_SUCCESS)
        return Error::make("EIO", "FindNextFileW failed");
    return Error::ok();
}

} // namespace pm::vfs
