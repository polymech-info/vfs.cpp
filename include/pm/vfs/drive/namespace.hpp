#pragma once

#include "pm/vfs/drive/mount_registry.hpp"
#include "pm/vfs/drive/types.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace pm::vfs::drive {

/// Path ↔ URI map for the synthetic volume. Stable ids only (no friendly
/// display-name aliases in P0).
class Namespace {
public:
    explicit Namespace(const MountRegistry* registry);

    [[nodiscard]] ResolvedPath resolve(std::string_view drive_path) const;
    [[nodiscard]] std::vector<DirEntry> list(std::string_view drive_path) const;

    /// Map a drive-relative path under a mount to a vfs:// URI.
    [[nodiscard]] static std::string to_uri(const MountId& id, std::string_view rel);

private:
    const MountRegistry* registry_ = nullptr;
};

/// Normalize separators to `/`, strip leading/trailing slashes, reject `..`.
/// Also accepts the same targets as `tanit-cli node ls`:
/// `vfs://phone-…/mount[/rel]`, `phone-…[/mount[/rel]]`, or drive form
/// `Devices/phone-…/mount[/rel]` (and Tanit/Computers facet paths).
[[nodiscard]] bool normalize_drive_path(std::string_view in, std::string& out, DriveStatus& status);

/// Optional peer/mount filter for `tanit-drive mount` / catalog (same path language).
struct MountSelector {
    std::string peer;  // empty = all phones
    std::string mount; // empty = all mounts for selected peer(s)
    std::string rel;   // path under the mount (browse hint only)
    bool ok = false;
    std::string err;
};

/// Parse `vfs://phone-…[/mount[/rel]]`, `phone-…[/…]`, or `Devices/phone-…[/…]`.
/// Empty input → ok with empty filters (all Places shares).
[[nodiscard]] MountSelector parse_mount_selector(std::string_view raw);

} // namespace pm::vfs::drive
