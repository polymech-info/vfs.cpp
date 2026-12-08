#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace pm::vfs::drive {

enum class RootKind { Devices, Computers, Tanit };

enum class MountAvailability { Online, Offline, Unknown };

enum class DriveStatus {
    Ok = 0,
    NotFound,
    NotSameDevice,
    AccessDenied,
    NotConnected,
    NotSupported,
    InvalidName,
    Conflict,
};

struct MountAccess {
    bool list = true;
    bool read = true;
    bool create = false;
    bool overwrite = false;
    bool remove = false;
    bool rename = false;
    bool set_metadata = false;
    std::uint64_t grant_epoch = 1;
};

struct MountId {
    RootKind root = RootKind::Devices;
    std::string peer_id;   // phone-<id> / peer host id; empty for Tanit
    std::string mount;     // mount id (dcim, home, …)
};

struct MountEntry {
    MountId id;
    std::string uri_prefix; // vfs://…
    std::string label;      // diagnostic only; path uses stable ids
    MountAvailability availability = MountAvailability::Unknown;
    MountAccess access{};
    bool folder_kind = true; // false → never published into the drive
};

struct ResolvedPath {
    bool ok = false;
    DriveStatus status = DriveStatus::NotFound;
    /// Empty when the path is a synthetic root or peer directory.
    MountId mount{};
    std::string rel; // relative path inside the mount (forward slashes)
    std::string uri; // full vfs:// URI when at/under a mount
    bool is_synthetic = false;
    bool is_dir = true;
};

struct DirEntry {
    std::string name;
    bool is_dir = true;
    MountAvailability availability = MountAvailability::Online;
    /// Set when the backend listed real size (including empty files).
    std::optional<std::uint64_t> size;
    /// Unix milliseconds when known.
    std::optional<std::int64_t> mtime_ms;
};

[[nodiscard]] inline const char* root_name(RootKind k) noexcept
{
    switch (k) {
    case RootKind::Devices:
        return "Devices";
    case RootKind::Computers:
        return "Computers";
    case RootKind::Tanit:
        return "Tanit";
    }
    return "Devices";
}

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
    }
    return "error";
}

} // namespace pm::vfs::drive
