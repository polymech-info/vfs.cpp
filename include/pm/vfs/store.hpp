#pragma once

#include "pm/vfs/native.hpp"
#include "pm/vfs/types.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pm::vfs {

struct Mount {
    std::string name;
    std::string type;
    std::filesystem::path root;
    bool is_public = false;
    bool searchable = false;
};

struct Bind {
    std::string id;
    std::string source_mount;
    std::string source_subpath;
    std::string target_mount;
    std::string target_path;
    bool readonly = false;
    std::string acl;
};

/// Open file retained after nofollow open under the mount root. Prefer
/// @ref seek / @ref read so remote backends can stream without a NativeFile.
struct OpenedRead {
    NativeFile file;
    Node node;
    std::uint64_t size = 0;

    /// When set, @ref seek / @ref read use these instead of @c file.
    std::function<bool(std::uint64_t offset)> on_seek;
    std::function<std::size_t(void* buf, std::size_t n, Error& err)> on_read;

    bool seek(std::uint64_t offset)
    {
        if (on_seek)
            return on_seek(offset);
        return static_cast<bool>(file) && file.seek(offset);
    }

    std::size_t read(void* buf, std::size_t n, Error& err)
    {
        if (on_read)
            return on_read(buf, n, err);
        if (!file) {
            err = Error::make("EIO", "file is closed");
            return 0;
        }
        return file.read(buf, n, err);
    }
};

struct OpenReadResult {
    Error error;
    std::shared_ptr<OpenedRead> file;
};

/// Local filesystem path for a remote (or local) object. When @c ephemeral is
/// set, the file is removed when the last shared_ptr is destroyed — use for
/// cache staging. Local paths are never ephemeral.
struct MaterializedFile {
    std::filesystem::path path;
    Node node;
    std::uint64_t size = 0;
    bool ephemeral = false;

    MaterializedFile() = default;
    MaterializedFile(const MaterializedFile&) = delete;
    MaterializedFile& operator=(const MaterializedFile&) = delete;
    MaterializedFile(MaterializedFile&& other) noexcept { *this = std::move(other); }
    MaterializedFile& operator=(MaterializedFile&& other) noexcept
    {
        if (this == &other)
            return *this;
        reset();
        path = std::move(other.path);
        node = std::move(other.node);
        size = other.size;
        ephemeral = other.ephemeral;
        other.ephemeral = false;
        other.path.clear();
        other.size = 0;
        return *this;
    }
    ~MaterializedFile() { reset(); }

    /// Keep the file on disk after this handle is destroyed.
    void release() noexcept { ephemeral = false; }

    void reset() noexcept
    {
        if (ephemeral && !path.empty()) {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
        path.clear();
        ephemeral = false;
        size = 0;
        node = {};
    }
};

struct MaterializeResult {
    Error error;
    std::shared_ptr<MaterializedFile> file;
};

/// Open a seekable @ref OpenedRead over a materialized path; keeps @p staged alive.
[[nodiscard]] inline OpenReadResult opened_from_materialized(std::shared_ptr<MaterializedFile> staged)
{
    OpenReadResult out;
    if (!staged || staged->path.empty()) {
        out.error = Error::make("EINVAL", "no materialized file");
        return out;
    }
    struct Hold final : OpenedRead {
        std::shared_ptr<MaterializedFile> keep;
    };
    const auto parent = staged->path.parent_path().empty() ? std::filesystem::path(".")
                                                          : staged->path.parent_path();
#if defined(__cpp_char8_t)
    const auto leaf_u8 = staged->path.filename().u8string();
    const std::string leaf(reinterpret_cast<const char*>(leaf_u8.data()), leaf_u8.size());
#else
    const std::string leaf = staged->path.filename().string();
#endif
    Error nerr;
    auto native = NativeFile::open_read(parent, leaf, nerr);
    if (!native) {
        out.error = nerr;
        return out;
    }
    auto opened = std::make_shared<Hold>();
    opened->keep = std::move(staged);
    opened->file = std::move(native);
    opened->size = opened->keep->size;
    if (opened->size == 0)
        opened->size = opened->file.size();
    opened->node = opened->keep->node;
    opened->node.size = opened->size;
    out.file = std::move(opened);
    return out;
}

/// What a write is allowed to do to a path that may have changed since the scan.
/// `Any` is for in-process `Store::write` only. The node write route refuses it:
/// remote writers must pass `MustNotExist` or `MustMatchVersion`.
enum class CommitCondition {
    Any,
    MustNotExist,
    MustMatchVersion,
};

/// `size` and `mtime_ms` are the destination observation from the scan.
/// `mtime_ms` is Unix milliseconds. Used only for `MustMatchVersion`.
/// `apply_mtime_ms` is applied to the committed file before success returns.
struct CommitGuard {
    CommitCondition condition = CommitCondition::Any;
    std::uint64_t size = 0;
    std::int64_t mtime_ms = 0;
    std::optional<std::int64_t> apply_mtime_ms;
};

class Store {
public:
    static Store open(const std::filesystem::path& config_path,
                      const std::filesystem::path& binds_path,
                      Error& err);

    static Store open_json(std::string_view mounts_json,
                           std::string_view binds_json,
                           const std::filesystem::path& base_dir,
                           Error& err);

    /// Programmatic mounts without a JSON round-trip. Roots are canonicalized;
    /// failure fails closed.
    static Store open_mounts(std::vector<Mount> mounts, Error& err);

    std::vector<MountInfo> mounts() const;

    /// @p limit 0 means no page cap. @p after skips names lexicographically
    /// less than or equal to the cursor (from a prior @c ListResult::next).
    /// Names are collected and sorted before metadata enrichment; only the
    /// returned page is detailed when @p detail is Details. Process-local
    /// snapshot cache (TTL + single-flight) avoids re-walking for later pages;
    /// keyed by caller + mount + path + glob (never shared across users).
    ListResult list(const Caller& caller, std::string_view mount, std::string_view subpath,
                    std::string_view glob = {}, std::size_t limit = 0,
                    std::string_view after = {}, ListDetail detail = ListDetail::Details) const;
    NodeResult stat(const Caller& caller, std::string_view mount, std::string_view subpath) const;
    ReadResult read(const Caller& caller, std::string_view mount, std::string_view subpath,
                    const Range& range = {}) const;
    /// Resolve, open and validate as one step. Caller streams from the handle.
    OpenReadResult open_read(const Caller& caller, std::string_view mount, std::string_view subpath,
                             const OperationContext& ctx = {}) const;
    NodeResult write(const Caller& caller, std::string_view mount, std::string_view subpath,
                     std::string_view bytes, const OperationContext& ctx = {}) const;
    /// Stream a write of known @p size. @p feed pushes body chunks into accept;
    /// return false to abort. Quota uses @p size (Content-Length).
    using WriteFeed = std::function<bool(const std::function<bool(const char*, std::size_t)>&)>;
    NodeResult write_stream(const Caller& caller, std::string_view mount, std::string_view subpath,
                            std::uint64_t size, WriteFeed feed,
                            const OperationContext& ctx = {},
                            CommitGuard guard = {}) const;
    /// Create an empty file if missing, or bump mtime on an existing file or
    /// directory. Never truncates existing file contents. Exclusive create.
    NodeResult touch(const Caller& caller, std::string_view mount, std::string_view subpath,
                     const OperationContext& ctx = {}) const;
    /// Set mtime on an existing file or directory. Unix milliseconds. Does not create.
    NodeResult set_mtime(const Caller& caller, std::string_view mount, std::string_view subpath,
                         std::int64_t unix_ms, const OperationContext& ctx = {}) const;
    NodeResult mkdir(const Caller& caller, std::string_view mount, std::string_view subpath,
                     const OperationContext& ctx = {}) const;
    Error remove(const Caller& caller, std::string_view mount, std::string_view subpath,
                 bool recursive, const OperationContext& ctx = {}) const;
    /// Rename or move within the jailed mounts. Same-volume rename; no byte copy.
    NodeResult relocate(const Caller& caller, std::string_view from_mount, std::string_view from_path,
                        std::string_view to_mount, std::string_view to_path,
                        const OperationContext& ctx = {}) const;
    CopyResult copy(const Caller& caller, const CopyRequest& request) const;

    const std::vector<Mount>& mount_table() const { return mounts_; }
    const std::vector<Bind>& bind_table() const { return binds_; }

private:
    struct Resolved {
        Mount mount;
        std::string mount_name;
        /// Physical path under the resolved mount (after bind rewrite).
        std::string rel;
        /// Caller-visible path under the requested mount (never rewritten by binds).
        std::string virtual_rel;
        std::string owner_id;
        bool is_bind = false;
        bool readonly = false;
        std::string requested_mount;
    };

    Resolved resolve(const Caller& caller, std::string_view mount, std::string_view subpath,
                     bool for_write, Error& err) const;
    /// Lexical jail under @p root. Rejects symbolic links and reparse points
    /// unless @p allow_final_symlink (delete/rename the link itself).
    /// Does not follow links; missing leaf returns parent/filename when the
    /// parent is a real directory inside the root.
    /// @p allow_missing lets write/copy create nested paths whose parents do
    /// not exist yet (still confined under @p root; no symlink follow).
    std::filesystem::path jail(const std::filesystem::path& root, std::string_view rel, Error& err,
                               bool allow_final_symlink = false, bool allow_missing = false) const;
    const Mount* find_mount(std::string_view name) const;
    /// Process-local growth reservation. Releases on destroy.
    struct QuotaHold {
        QuotaHold() = default;
        QuotaHold(const QuotaHold&) = delete;
        QuotaHold& operator=(const QuotaHold&) = delete;
        QuotaHold(QuotaHold&& other) noexcept;
        QuotaHold& operator=(QuotaHold&& other) noexcept;
        ~QuotaHold();
        void release();
        std::string owner;
        std::uint64_t bytes = 0;
    };

    /// Empty Error means allow. EDQUOT when over the cap; EIO when usage
    /// cannot be measured (fail closed). When @p reserve_out is set, holds a
    /// process-local reservation until the caller releases it.
    Error check_quota(const Caller& caller, const Resolved& resolved, std::uint64_t incoming,
                      std::uint64_t replacing, QuotaHold* reserve_out = nullptr) const;

    std::vector<Mount> mounts_;
    std::vector<Bind> binds_;
};

QuotaConfig quota_config_from_env();
bool would_exceed_quota(std::uint64_t used, std::uint64_t incoming, std::uint64_t limit,
                        std::uint64_t replacing = 0);
bool is_home_quota_target(std::string_view mount, std::string_view user_id, bool is_bind);
bool is_default_admin_id(std::string_view user_id);

std::string sanitize_subpath(std::string_view input, Error& err);
std::string sanitize_write_path(std::string_view subpath, bool is_directory);

bool mount_name_ok(std::string_view name);
std::string object_filename(std::string_view scope, std::string_view mount, std::string_view relative);
std::filesystem::path cache_root(const std::filesystem::path& profile);
std::filesystem::path workspace_root(const std::filesystem::path& profile);
std::filesystem::path confine_local(const std::filesystem::path& root, std::string_view key, Error& err);
std::filesystem::path make_cache_temp(const std::filesystem::path& directory);
bool publish_local(const std::filesystem::path& incoming, const std::filesystem::path& dest, Error& err);
void discard_incoming(const std::filesystem::path& incoming);
bool match_glob(std::string_view pattern, std::string_view text);

Range parse_range(std::string_view text, std::uint64_t size);

} // namespace pm::vfs
