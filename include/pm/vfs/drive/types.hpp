#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace pm::vfs::drive {

enum class MountAvailability {
    Online,
    /// Transport just failed; background dial in flight. Fail-fast like Offline.
    Suspect,
    Offline,
    Unknown,
};

/// Catalog-driven tree node (no hardcoded Devices/Computers/Tanit facets).
enum class NodeKind {
    SyntheticDirectory, // intermediate path synthesized from bindings
    MountRoot,          // registered binding root — not a remote delete/rename target
    MountedContent,     // under a binding
};

enum class DriveStatus {
    Ok = 0,
    NotFound,
    NotSameDevice,
    AccessDenied,
    NotConnected,
    NotSupported,
    InvalidName,
    Conflict,
    /// Local limit, not a transport failure. A seed above the cap uses this.
    TooLarge,
};

struct MountAccess {
    bool list = true;
    bool read = true;
    bool create = false;
    bool overwrite = false;
    bool remove = false;
    bool rename = false;
    bool set_metadata = false;
    /// Local registry generation — owned by MountRegistry (monotonic).
    std::uint64_t grant_epoch = 1;
};

/// One Places/share binding published into the drive letter namespace.
struct MountEntry {
    /// Stable internal identity (survives path/label renames).
    std::string id;
    /// Visible namespace path using `/` (e.g. `Pictures` or `Workshop/Drawings`).
    std::string path;
    /// Authoritative VFS target for the binding root.
    std::string uri_prefix;
    std::string label;
    MountAvailability availability = MountAvailability::Unknown;
    MountAccess access{};
    bool folder_kind = true; // false → never published
};

struct ResolvedPath {
    bool ok = false;
    DriveStatus status = DriveStatus::NotFound;
    NodeKind kind = NodeKind::MountedContent;
    /// Empty when synthetic / unresolved.
    std::string mount_id;
    std::string uri_prefix;
    /// Relative path inside the binding (forward slashes).
    std::string rel;
    /// Full vfs:// URI when under a mount.
    std::string uri;
    std::uint64_t authorization_epoch = 0;
    bool is_synthetic = false;
    bool is_dir = true;
};

struct DirEntry {
    std::string name;
    bool is_dir = true;
    MountAvailability availability = MountAvailability::Online;
    std::optional<std::uint64_t> size;
    std::optional<std::int64_t> mtime_ms;
};

[[nodiscard]] inline const char* status_name(DriveStatus s) noexcept
{
    switch (s) {
    case DriveStatus::Ok:
        return "ok";
    case DriveStatus::NotFound:
        return "not_found";
    case DriveStatus::NotSameDevice:
        return "not_same_device";
    case DriveStatus::AccessDenied:
        return "access_denied";
    case DriveStatus::NotConnected:
        return "not_connected";
    case DriveStatus::NotSupported:
        return "not_supported";
    case DriveStatus::InvalidName:
        return "invalid_name";
    case DriveStatus::Conflict:
        return "conflict";
    case DriveStatus::TooLarge:
        return "too_large";
    }
    return "error";
}

[[nodiscard]] inline bool mount_id_equal(const MountEntry& a, const MountEntry& b) noexcept
{
    return a.id == b.id;
}

} // namespace pm::vfs::drive
