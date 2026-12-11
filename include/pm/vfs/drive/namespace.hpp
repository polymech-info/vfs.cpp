#pragma once

#include "pm/vfs/drive/mount_registry.hpp"
#include "pm/vfs/drive/types.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace pm::vfs::drive {

/// Catalog-driven path ↔ URI map. No hardcoded Devices/Computers/Tanit facets.
class Namespace {
public:
    explicit Namespace(const MountRegistry* registry);

    [[nodiscard]] ResolvedPath resolve(std::string_view drive_path) const;
    [[nodiscard]] std::vector<DirEntry> list(std::string_view drive_path) const;

    /// Append relative path under an authoritative mount URI prefix.
    [[nodiscard]] static std::string join_uri_prefix(std::string_view uri_prefix,
                                                     std::string_view rel);

private:
    const MountRegistry* registry_ = nullptr;
};

/// Normalize separators, reject `..` / NUL / controls. Idempotent.
/// Optional CLI shorthand: `phone-…[/mount[/rel]]` and `vfs://…` expand to catalog
/// paths when Places used the by-device layout (`Devices/<peer>/<mount>/…`).
[[nodiscard]] bool normalize_drive_path(std::string_view in, std::string& out, DriveStatus& status);

/// WinFsp / FUSE path form — no CLI shorthand rewrite.
[[nodiscard]] bool normalize_filesystem_path(std::string_view in, std::string& out,
                                             DriveStatus& status);

/// Optional peer/mount filter for `tanit-drive mount` / catalog (CLI language).
struct MountSelector {
    std::string peer;
    std::string mount;
    std::string rel;
    /// `home`, `vfs://home`, or `Cloud/home` — a CMS offer, not a phone.
    bool cms = false;
    bool ok = false;
    std::string err;
};

[[nodiscard]] MountSelector parse_mount_selector(std::string_view raw);

} // namespace pm::vfs::drive
