#pragma once

#include <pm/vfs/ssh/uri.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace pm::vfs::ssh {

struct Entry {
    std::string name;
    std::string path;
    bool is_dir = false;
    std::uint64_t size = 0;
    std::int64_t mtime = 0;
};

enum class FailKind : std::uint8_t {
    None,
    Denied,
    Missing,
    NoSpace,
    Other,
};

struct ListResult {
    bool ok = false;
    bool from_cache = false;
    std::string err;
    std::string resolved_path;
    std::vector<Entry> entries;
    // Last: older .obj files still line up on the strings/vector.
    FailKind fail = FailKind::None;
};

struct BytesResult {
    bool ok = false;
    std::string err;
    std::vector<std::uint8_t> bytes;
    FailKind fail = FailKind::None;
};

struct OpResult {
    bool ok = false;
    bool cancelled = false;
    std::string err;
    FailKind fail = FailKind::None;
};

struct StatResult {
    bool ok = false;
    bool exists = false;
    bool is_dir = false;
    std::uint64_t size = 0;
    std::int64_t mtime = 0;
    std::string err;
    FailKind fail = FailKind::None;
};

/// Process-wide SFTP. Each host has a browse session (list/stat/preview) and a
/// transfer session (put/get-to-path). libssh sessions are not thread-safe, so
/// the lanes run in parallel and browsing is not blocked by an upload.
/// Directory listings are cached in RAM only (short TTL). File bodies are
/// never written to disk.
class Client {
public:
    static Client& instance();

    static constexpr std::chrono::seconds k_list_ttl{45};
    static constexpr std::size_t k_list_cache_max = 64;
    static constexpr std::uint64_t k_get_max_bytes = 32ull * 1024 * 1024;

    using GetProgress = std::function<void(std::uint64_t have, std::uint64_t total)>;
    using PutProgress = GetProgress;
    using CancelCheck = std::function<bool()>;

    ListResult list(const Address& address, bool force = false);
    BytesResult get(
        const Address& address,
        std::uint64_t max_bytes = k_get_max_bytes,
        GetProgress on_progress = {});
    /// Stream a remote file to an explicit local path. No RAM cap.
    OpResult get_to_path(
        const Address& address,
        std::string_view local_path,
        GetProgress on_progress = {},
        CancelCheck cancel = {});
    /// Create `address.path` and parents. Existing dirs are fine.
    OpResult mkdir_p(const Address& address);
    /// Chunked SFTP→SFTP copy. No whole-file RAM buffer.
    OpResult copy_remote(
        const Address& src,
        const Address& dest,
        GetProgress on_progress = {},
        CancelCheck cancel = {});
    StatResult stat(const Address& address);
    OpResult put_file(
        const Address& dest_dir,
        std::string_view local_path,
        PutProgress on_progress = {});
    /// Write a local file to an explicit remote file path (rename / join dest).
    OpResult put_path(
        const Address& dest_file,
        std::string_view local_path,
        PutProgress on_progress = {},
        CancelCheck cancel = {});
    /// Write in-process bytes to an existing remote file path. No local file.
    OpResult put_bytes(
        const Address& dest_file,
        std::string_view bytes,
        PutProgress on_progress = {},
        CancelCheck cancel = {});
    OpResult remove(const Address& address);
    /// File unlink only (no recursive delete).
    OpResult unlink(const Address& address);
    /// Empty-directory rmdir only (no recursive delete).
    OpResult rmdir(const Address& address);
    /// Same-host rename / move (SFTP rename).
    OpResult rename(const Address& src, const Address& dest);
    void invalidate(const Address& address);

    [[nodiscard]] std::vector<std::string> config_hosts() const;

    /// Sequential SFTP read for Explorer `FILECONTENTS`. Holds the transfer
    /// lane until `close()`. Does not write a local cache file.
    class RemoteRead {
    public:
        RemoteRead();
        ~RemoteRead();
        RemoteRead(RemoteRead&& other) noexcept;
        RemoteRead& operator=(RemoteRead&& other) noexcept;
        RemoteRead(const RemoteRead&) = delete;
        RemoteRead& operator=(const RemoteRead&) = delete;

        bool open(const Address& address, std::string& err);
        [[nodiscard]] bool is_open() const noexcept;
        [[nodiscard]] std::uint64_t size() const noexcept;
        /// Bytes read, `0` on EOF, `-1` on error.
        std::int64_t read(void* buf, std::size_t n, std::string& err);
        void close();

    private:
        struct Impl;
        std::unique_ptr<Impl> m_impl;
    };

private:
    Client() = default;
    friend class RemoteRead;

    struct Conn {
        void* session = nullptr;
        void* sftp = nullptr;
        std::string host;
    };

    struct HostLane {
        Conn conn;
        std::mutex mu;
    };

    struct HostConns {
        std::string name;
        HostLane browse;
        HostLane xfer;
    };

    struct CacheRow {
        std::vector<Entry> entries;
        std::string resolved_path;
        std::chrono::steady_clock::time_point at{};
    };

    bool ensure_ready(std::string& err);
    HostConns& host_of(const std::string& host);
    Conn* connect_lane(
        HostLane& lane,
        const Address& address,
        const char* lane_name,
        std::string& err);
    void drop_lane(HostLane& lane);
    bool cache_lookup(const std::string& key, ListResult& out);
    void put_cache(const std::string& key, CacheRow row);
    void invalidate_host_cache(const std::string& host);
    static std::string cache_key(const Address& address, std::string_view resolved);

    mutable std::mutex m_map_mu;
    std::unordered_map<std::string, std::unique_ptr<HostConns>> m_hosts;
    mutable std::mutex m_cache_mu;
    std::unordered_map<std::string, CacheRow> m_list_cache;
};

[[nodiscard]] std::vector<std::string> list_ssh_config_hosts();

} // namespace pm::vfs::ssh
