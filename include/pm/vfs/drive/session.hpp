#pragma once

#include "pm/vfs/drive/content.hpp"
#include "pm/vfs/drive/mount_registry.hpp"
#include "pm/vfs/drive/namespace.hpp"
#include "pm/vfs/drive/types.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace pm::vfs::drive {

using HandleId = std::uint64_t;

/// Writable-open mode captured at open/create. Create-only never upgrades to overwrite.
enum class HandleWriteKind {
    None,
    CreateOnly, // populate the object created under a create grant
    Overwrite,  // modify an existing object
};

struct DriveFileHandle {
    HandleId id = 0;
    /// Stable catalog binding id (not the presentation path).
    std::string mount_id;
    std::string drive_path;
    std::string uri;
    std::string rel;
    std::uint64_t authorization_epoch = 0;
    std::uint64_t connection_generation = 0;
    OpenedVersion opened{};
    std::uint64_t write_session = 0;
    bool readable = true;
    bool writable = false;
    HandleWriteKind write_kind = HandleWriteKind::None;
    bool is_dir = false;
    std::uint64_t size = 0;
    bool size_known = false;
    std::optional<std::int64_t> mtime_ms;
    std::shared_ptr<const std::vector<DirEntry>> dir_snapshot;
};

struct SessionListResult {
    DriveStatus status = DriveStatus::NotFound;
    /// Immutable directory listing shared by cache, handles, and callers.
    std::shared_ptr<const std::vector<DirEntry>> snapshot;

    [[nodiscard]] const std::vector<DirEntry>& entries() const
    {
        static const std::vector<DirEntry> k_empty;
        return snapshot ? *snapshot : k_empty;
    }
};

enum class LookupState {
    Found,
    ConfirmedMissing,
    CacheMiss,
    Expired,
};

struct LookupResult {
    LookupState state = LookupState::CacheMiss;
    std::optional<DirEntry> entry;
};

/// Snapshot of mount grants used for one operation (avoids catalog ABA mid-flight).
struct MountLease {
    std::string id;
    std::string uri_prefix;
    std::uint64_t authorization_epoch = 0;
    std::uint64_t connection_generation = 0;
    MountAccess access{};
    MountAvailability availability = MountAvailability::Unknown;
};

/// Portable drive session: namespace, handles, short-TTL directory cache.
class Session {
public:
    /// Metadata freshness (not sliding on child hits).
    static constexpr auto k_list_fresh_ttl = std::chrono::seconds(10);
    /// Idle eviction budget.
    static constexpr auto k_list_idle_ttl = std::chrono::seconds(120);
    /// Kept for older call sites / docs; equals freshness TTL.
    static constexpr auto k_list_cache_ttl = k_list_fresh_ttl;

    Session();

    MountRegistry& registry() noexcept { return registry_; }
    const MountRegistry& registry() const noexcept { return registry_; }
    Namespace& names() noexcept { return namespace_; }
    const Namespace& names() const noexcept { return namespace_; }

    void set_content(std::shared_ptr<DriveContent> content);
    [[nodiscard]] DriveContent* content() const noexcept { return content_.get(); }

    void set_connection_generation(std::uint64_t g) noexcept { connection_generation_ = g; }
    [[nodiscard]] std::uint64_t connection_generation() const noexcept
    {
        return connection_generation_;
    }
    /// Bump generation and drop all handles (hard revoke / tests).
    void reset_generation();

    /// Diff @p next against the live catalog: preserve grant epochs for
    /// unchanged mounts, bump epochs (and drop handles/streams) only for
    /// removed or redirected mounts. Does not bump connection_generation.
    struct CatalogApplyResult {
        std::size_t dropped_handles = 0;
        std::vector<std::string> invalidated_peers;
        std::vector<std::string> changed_mounts; // binding ids
    };
    [[nodiscard]] CatalogApplyResult apply_catalog(std::vector<MountEntry> next);

    [[nodiscard]] SessionListResult list(std::string_view drive_path) const;
    [[nodiscard]] ContentStat stat(std::string_view drive_path) const;
    [[nodiscard]] ContentRead read(std::string_view drive_path, std::uint64_t offset,
                                   std::uint64_t length) const;

    [[nodiscard]] DriveStatus open(std::string_view drive_path, bool want_write, HandleId& out);
    [[nodiscard]] DriveStatus open_cached(std::string_view drive_path, const DirEntry& listed,
                                          HandleId& out, bool want_write = false);
    [[nodiscard]] ContentRead read_handle(HandleId id, std::uint64_t offset,
                                          std::uint64_t length) const;
    [[nodiscard]] ContentStat stat_handle(HandleId id) const;
    [[nodiscard]] SessionListResult list_handle(HandleId id);
    [[nodiscard]] DriveStatus close(HandleId id);
    [[nodiscard]] std::optional<DriveFileHandle> get(HandleId id) const;

    [[nodiscard]] ContentOp write_handle(HandleId id, std::uint64_t offset, const void* data,
                                         std::size_t n);
    [[nodiscard]] ContentOp set_size_handle(HandleId id, std::uint64_t size);
    [[nodiscard]] ContentOp flush_handle(HandleId id);

    /// True when any catalog mount grants create/overwrite/remove/rename.
    [[nodiscard]] bool any_mount_writable() const;

    /// Catalog and listed-directory spelling for @p drive_path. Unknown components
    /// keep the spelling that was passed in. Empty when the path is not a drive path.
    [[nodiscard]] std::string spelled_path(std::string_view drive_path) const;

    /// Look up a child name from a recently listed parent (case-insensitive).
    [[nodiscard]] LookupResult lookup_child(std::string_view drive_path) const;
    [[nodiscard]] std::optional<DirEntry> cached_child(std::string_view drive_path) const;
    void remember_list(std::string_view drive_path, std::vector<DirEntry> entries) const;
    void remember_list(std::string_view drive_path,
                       std::shared_ptr<const std::vector<DirEntry>> snapshot,
                       std::uint64_t authorization_epoch) const;
    void clear_list_cache() const;
    /// Directory fetches currently sharing one `list()` (tests / diagnostics).
    [[nodiscard]] std::size_t list_flights() const;

    std::size_t invalidate_stale_handles();

    /// Soft volume RO for callers that still gate on a single flag (prefer MountAccess).
    [[nodiscard]] DriveStatus mutate_rejected() const noexcept { return DriveStatus::AccessDenied; }

    /// Content mutations (MountAccess gated). WinFsp letter uses these when mounts are writable.
    [[nodiscard]] ContentOp create_file(std::string_view drive_path, bool exclusive);
    [[nodiscard]] ContentOp create_directory(std::string_view drive_path);
    [[nodiscard]] ContentOp write_path(std::string_view drive_path, std::uint64_t offset,
                                       const void* data, std::size_t n);
    [[nodiscard]] ContentOp set_size(std::string_view drive_path, std::uint64_t size);
    [[nodiscard]] ContentOp flush(std::string_view drive_path);
    [[nodiscard]] ContentOp remove_path(std::string_view drive_path);
    [[nodiscard]] ContentOp rename_path(std::string_view from, std::string_view to, bool replace);

    [[nodiscard]] std::vector<HandleId> open_handles() const;

private:
    struct CachedDir {
        std::shared_ptr<const std::vector<DirEntry>> snapshot;
        std::unordered_map<std::string, std::size_t> by_name;
        std::chrono::steady_clock::time_point fetched_at{};
        std::chrono::steady_clock::time_point last_access{};
        std::uint64_t authorization_epoch = 0;
        bool complete = false;
    };

    struct PendingCreate {
        std::string uri;
        std::string mount_id;
        std::uint64_t authorization_epoch = 0;
    };

    struct MutateTarget {
        std::string uri;
        std::string drive_path;
        std::string mount_id;
        std::uint64_t authorization_epoch = 0;
        OpenedVersion opened{};
        std::uint64_t write_session = 0;
        HandleWriteKind write_kind = HandleWriteKind::None;
        HandleId handle_id = 0;
    };

    [[nodiscard]] DriveStatus open_resolved(const ResolvedPath& resolved, bool is_dir,
                                            std::optional<std::uint64_t> size,
                                            std::optional<std::int64_t> mtime_ms,
                                            std::string_view drive_path, bool want_write,
                                            bool known_missing, HandleId& out);
    /// One in-flight `content->list` shared by concurrent misses of the same folder.
    struct ListFlight {
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        SessionListResult result;
    };

    void prune_idle_cache_locked() const;
    void bump_handle_size_locked(HandleId id, std::uint64_t size);
    void reindex_cache_locked(CachedDir& cached) const;
    void erase_listing_locked(std::string_view canon) const;
    void invalidate_path_cache_locked(std::string_view drive_path) const;
    /// Copy the parent snapshot and set this file's size. Clears mtime so stat refetches it.
    void note_file_size_locked(std::string_view canon, std::uint64_t size, bool exact) const;
    void note_directory_locked(std::string_view canon) const;
    void drop_child_locked(std::string_view canon) const;
    void move_child_locked(std::string_view from_canon, std::string_view to_canon) const;
    void note_pending_create_locked(std::string drive_path, PendingCreate pending);
    [[nodiscard]] std::optional<MountLease> lease_mount(std::string_view id) const;
    [[nodiscard]] bool lease_still_valid(const MountLease& lease) const;
    [[nodiscard]] ContentOp mutate_via_uri(const MutateTarget& target, std::uint64_t offset,
                                           const void* data, std::size_t n);
    [[nodiscard]] ContentOp set_size_via_uri(const MutateTarget& target, std::uint64_t size);
    [[nodiscard]] ContentOp flush_via_uri(const MutateTarget& target);
    [[nodiscard]] static ContentCommit commit_from(const MutateTarget& target);
    [[nodiscard]] ContentOp gate_path_mutate(std::string_view drive_path, bool need_create,
                                             bool need_overwrite, bool need_remove, bool need_rename,
                                             ResolvedPath& resolved, MountLease& lease) const;
    void rewrite_handles_after_rename_locked(std::string_view from_canon, std::string_view to_canon,
                                             const ResolvedPath& dst);

    MountRegistry registry_;
    Namespace namespace_;
    std::shared_ptr<DriveContent> content_;
    mutable std::mutex mu_;
    HandleId next_id_ = 1;
    std::uint64_t next_write_session_ = 1;
    std::uint64_t connection_generation_ = 1;
    std::unordered_map<HandleId, DriveFileHandle> handles_;
    mutable std::unordered_map<std::string, CachedDir> list_cache_;
    mutable std::unordered_map<std::string, std::shared_ptr<ListFlight>> list_inflight_;
    std::unordered_map<std::string, PendingCreate> pending_creates_;
};

} // namespace pm::vfs::drive
