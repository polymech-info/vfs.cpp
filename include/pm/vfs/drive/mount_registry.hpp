#pragma once

#include "pm/vfs/drive/types.hpp"

#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pm::vfs::drive {

struct CatalogReconcileResult {
    bool ok = false;
    std::string err;
    std::uint64_t catalog_generation = 0;
    std::vector<std::string> added;
    std::vector<std::string> removed;
    std::vector<std::string> redirected;
    std::vector<std::string> permissions_changed;
    std::vector<std::string> availability_changed;
    std::vector<std::string> changed_mounts; // ids
    std::vector<std::string> invalidated_peers; // optional peer tags from uri/path
};

/// Catalog of drive bindings. Namespace resolves against paths; Runtime uses uri_prefix.
class MountRegistry {
public:
    void upsert(MountEntry entry);
    bool erase(std::string_view id);
    bool bump_access(std::string_view id, MountAccess access);
    void bump_grant_epoch(std::string_view id, std::uint64_t epoch, MountAccess access);
    bool set_availability(std::string_view id, MountAvailability availability);

    [[nodiscard]] CatalogReconcileResult reconcile(std::vector<MountEntry> incoming);
    [[nodiscard]] bool replace_all(std::vector<MountEntry> mounts, std::string* err = nullptr);
    void clear();

    [[nodiscard]] std::uint64_t catalog_generation() const;

    [[nodiscard]] std::vector<MountEntry> list() const;
    [[nodiscard]] std::optional<MountEntry> find(std::string_view id) const;
    /// Case-insensitive exact path match.
    [[nodiscard]] std::optional<MountEntry> find_path(std::string_view path) const;
    /// Longest whole-component path prefix (case-insensitive).
    [[nodiscard]] std::optional<MountEntry> longest_prefix(std::string_view path) const;

private:
    mutable std::mutex mu_;
    std::vector<MountEntry> mounts_;
    std::uint64_t next_epoch_ = 1;
    std::uint64_t catalog_generation_ = 0;

    [[nodiscard]] std::uint64_t alloc_epoch_locked();
};

[[nodiscard]] bool mount_entry_valid(const MountEntry& e, std::string& err);
[[nodiscard]] bool uri_prefix_valid(std::string_view uri_prefix, std::string& err);
[[nodiscard]] bool drive_path_valid(std::string_view path, std::string& err);
/// True when @p a is a strict ancestor path of @p b (whole components).
[[nodiscard]] bool path_is_strict_prefix(std::string_view a, std::string_view b);

} // namespace pm::vfs::drive
