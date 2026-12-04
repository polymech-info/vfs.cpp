#pragma once

#include <pm/vfs/ops/job.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>

namespace pm::vfs::ops {

/// One operational failure. Success is the other side of Result, never a flag on this object.
struct Error {
    Issue code = Issue::None;
    std::string message;
    std::string path;
    bool cancelled = false;
};

[[nodiscard]] inline Error failure(Issue code, std::string message, std::string path = {})
{
    if (code == Issue::None)
        code = Issue::Failed;
    return Error{code, std::move(message), std::move(path), false};
}

[[nodiscard]] inline Error cancelled(std::string message = "Cancelled")
{
    return Error{Issue::None, std::move(message), {}, true};
}

[[nodiscard]] inline Issue issue_code(const Error& error) noexcept
{
    if (error.cancelled)
        return Issue::None;
    return error.code == Issue::None ? Issue::Failed : error.code;
}

/// What a successful stat observed. A missing path is an observation with exists == false.
struct FileObservation {
    bool exists = false;
    bool is_dir = false;
    bool is_link = false;
    /// False means the backend did not report a size. Zero is a real empty file.
    bool size_known = false;
    std::uint64_t size = 0;
    std::int64_t mtime = 0;
};

/// Bytes a successful copy, rename, or write put in place.
struct Receipt {
    std::uint64_t bytes = 0;
};

template<class T>
class Result {
public:
    Result() = default;
    Result(T value)
        : value_(std::move(value))
        , ok_(true)
    {
    }
    Result(const Error& error)
        : error_(error)
    {
    }
    Result(Error&& error)
        : error_(std::move(error))
    {
    }

    [[nodiscard]] explicit operator bool() const noexcept { return ok_; }
    [[nodiscard]] T& operator*() & { return *value_; }
    [[nodiscard]] const T& operator*() const& { return *value_; }
    [[nodiscard]] T* operator->() { return &*value_; }
    [[nodiscard]] const T* operator->() const { return &*value_; }
    [[nodiscard]] const Error& error() const noexcept { return error_; }

private:
    std::optional<T> value_;
    Error error_{};
    bool ok_ = false;
};

template<>
class Result<void> {
public:
    Result() = default;
    Result(const Error& error)
        : error_(error)
        , ok_(false)
    {
    }
    Result(Error&& error)
        : error_(std::move(error))
        , ok_(false)
    {
    }

    [[nodiscard]] explicit operator bool() const noexcept { return ok_; }
    [[nodiscard]] const Error& error() const noexcept { return error_; }

private:
    Error error_{};
    bool ok_ = true;
};

/// Exclusive temp beside a destination. The destructor removes it unless keep() was called.
class TempFile {
public:
    TempFile() = default;
    TempFile(const TempFile&) = delete;
    TempFile& operator=(const TempFile&) = delete;
    TempFile(TempFile&& other) noexcept
        : path_(std::move(other.path_))
        , own_(other.own_)
        , handle_(other.handle_)
    {
        other.own_ = false;
        other.handle_ = -1;
    }
    TempFile& operator=(TempFile&& other) noexcept
    {
        if (this != &other) {
            reset();
            path_ = std::move(other.path_);
            own_ = other.own_;
            handle_ = other.handle_;
            other.own_ = false;
            other.handle_ = -1;
        }
        return *this;
    }
    ~TempFile() { reset(); }

    [[nodiscard]] static Result<TempFile> create(const std::filesystem::path& beside);

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
    /// Append to the exclusive handle opened by create. Fails once that handle is closed.
    [[nodiscard]] Result<void> write(const void* data, std::size_t size);
    /// Flush and close the create handle. The path stays owned until keep() or destruction.
    void close_handle() noexcept;
    void keep() noexcept { own_ = false; }

private:
    explicit TempFile(std::filesystem::path path, std::intptr_t handle)
        : path_(std::move(path))
        , own_(true)
        , handle_(handle)
    {
    }

    void reset() noexcept
    {
        close_handle();
        if (own_ && !path_.empty()) {
            std::error_code ec;
            std::filesystem::remove(path_, ec);
        }
        own_ = false;
        path_.clear();
    }

    std::filesystem::path path_;
    bool own_ = false;
    /// Windows HANDLE or POSIX fd. -1 means closed.
    std::intptr_t handle_ = -1;
};

} // namespace pm::vfs::ops
