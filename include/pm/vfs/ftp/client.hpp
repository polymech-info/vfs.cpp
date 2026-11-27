#pragma once

#include <pm/vfs/ftp/uri.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace pm::vfs::ftp {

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

/// Process-wide FTP/FTPS via libcurl. Listings stay in RAM (~45 s).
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
    OpResult get_to_path(
        const Address& address,
        std::string_view local_path,
        GetProgress on_progress = {},
        CancelCheck cancel = {});
    OpResult mkdir_p(const Address& address);
    StatResult stat(const Address& address);
    OpResult put_path(
        const Address& dest_file,
        std::string_view local_path,
        PutProgress on_progress = {},
        CancelCheck cancel = {});
    OpResult put_bytes(
        const Address& dest_file,
        std::string_view bytes,
        PutProgress on_progress = {},
        CancelCheck cancel = {});
    OpResult remove(const Address& address);
    OpResult rename(const Address& src, const Address& dest);
    void invalidate(const Address& address);

private:
    Client() = default;

    struct CacheRow {
        std::vector<Entry> entries;
        std::string resolved_path;
        std::chrono::steady_clock::time_point at{};
    };

    bool cache_lookup(const std::string& key, ListResult& out);
    void put_cache(const std::string& key, CacheRow row);
    void invalidate_host_cache(const Address& address);
    static std::string cache_key(const Address& address, std::string_view resolved);

    mutable std::mutex m_mu;
    mutable std::mutex m_cache_mu;
    std::unordered_map<std::string, CacheRow> m_list_cache;
};

} // namespace pm::vfs::ftp
