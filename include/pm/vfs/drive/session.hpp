#pragma once

#include "pm/vfs/drive/content.hpp"
#include "pm/vfs/drive/mount_registry.hpp"
#include "pm/vfs/drive/namespace.hpp"
#include "pm/vfs/drive/types.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace pm::vfs::drive {

using HandleId = std::uint64_t;

struct DriveFileHandle {
    HandleId id = 0;
    MountId mount{};
    std::string drive_path;
    std::string uri;
    std::string rel;
    std::uint64_t authorization_epoch = 0;
    std::uint64_t connection_generation = 0;
    bool readable = true;
    bool writable = false;
    bool is_dir = false;
    std::uint64_t size = 0;
    bool size_known = false;
    std::optional<std::int64_t> mtime_ms;
    std::shared_ptr<std::vector<DirEntry>> dir_snapshot;
};

struct SessionListResult {
    DriveStatus status = DriveStatus::NotFound;
    std::vector<DirEntry> entries;
};

/// Portable drive session: namespace, handles, short-TTL directory cache.
class Session {
public:
    /// Long enough for Explorer/robocopy of a phone folder; sliding refresh on hit.
    static constexpr auto k_list_cache_ttl = std::chrono::minutes(5);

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
        std::vector<MountId> changed_mounts;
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

    /// Look up a child name from a recently listed parent (case-insensitive).
    [[nodiscard]] std::optional<DirEntry> cached_child(std::string_view drive_path) const;
    void remember_list(std::string_view drive_path, std::vector<DirEntry> entries) const;
    void clear_list_cache() const;

    std::size_t invalidate_stale_handles();

    /// Soft volume RO for callers that still gate on a single flag (prefer MountAccess).
    [[nodiscard]] DriveStatus mutate_rejected() const noexcept { return DriveStatus::AccessDenied; }

    /// Content mutations (MountAccess gated). WinFsp letter uses these when mounts are writable.
    [[nodiscard]] ContentOp create_file(std::string_view drive_path, bool exclusive);
    [[nodiscard]] ContentOp write_path(std::string_view drive_path, std::uint64_t offset,
                                       const void* data, std::size_t n);
    [[nodiscard]] ContentOp set_size(std::string_view drive_path, std::uint64_t size);
    [[nodiscard]] ContentOp flush(std::string_view drive_path);
    [[nodiscard]] ContentOp remove_path(std::string_view drive_path);
    [[nodiscard]] ContentOp rename_path(std::string_view from, std::string_view to, bool replace);

    [[nodiscard]] std::vector<HandleId> open_handles() const;

private:
    struct CachedDir {
        std::vector<DirEntry> entries;
        std::chrono::steady_clock::time_point at{};
    };

    [[nodiscard]] DriveStatus open_resolved(const ResolvedPath& resolved, bool is_dir,
                                            std::optional<std::uint64_t> size,
                                            std::optional<std::int64_t> mtime_ms,
                                            std::string_view drive_path, bool want_write,
                                            HandleId& out);
    void prune_list_cache_locked() const;
    void bump_handles_size_locked(std::string_view drive_path, std::uint64_t size);

    MountRegistry registry_;
    Namespace namespace_;
    std::shared_ptr<DriveContent> content_;
    mutable std::mutex mu_;
    HandleId next_id_ = 1;
    std::uint64_t connection_generation_ = 1;
    std::unordered_map<HandleId, DriveFileHandle> handles_;
    mutable std::unordered_map<std::string, CachedDir> list_cache_;
};

} // namespace pm::vfs::drive
