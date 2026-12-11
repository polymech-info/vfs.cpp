#pragma once

#include "pm/vfs/drive/mount_registry.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace pm::vfs::drive {

struct CatalogLoadResult {
    bool ok = false;
    int phones = 0;
    int phone_mounts = 0;
    int cms_mounts = 0;
    int computers = 0;
    std::string detail;
};

/// One CMS mount the letter may publish. `writable` is the user home only.
/// A shared mount from the server is listed and read, and stays read-only.
struct CmsMountOffer {
    std::string name;
    bool writable = false;
};

/// `GET /api/vfs/mounts` rows. `home` is the user mount. A row with
/// `shared: true` or `access: "read"` is a shared read-only mount. Bare names
/// from the server vfs config (models, software, machines, ...) are not
/// offered on a letter that did not ask for them. An explicit mount name
/// publishes that one row, read-only unless it is home. `home` is always
/// included when no name was requested.
[[nodiscard]] std::vector<CmsMountOffer> cms_offers_from_mounts(const nlohmann::json& rows);

[[nodiscard]] inline bool cms_mount_writable(std::string_view name)
{
    return name == "home";
}

struct CatalogOptions {
    /// Publish CMS offers (user home, plus any shared read-only mounts).
    bool include_cms = true;
    /// Include Computers\* desktop peer stubs (by-device layout preset).
    bool include_computers = true;
    /// Include Places phone rows. A CMS-only selector turns this off.
    bool include_phones = true;
    /// When set, only this dial-book phone appears.
    std::string peer_id;
    /// When set, only this Places or CMS mount name is kept.
    std::string mount_name;
};

/// Seed registry from the Tanit profile (no network). Default layout is the
/// by-device preset (`Devices/…`, `Computers/…`, `Cloud/…`). A letter that
/// publishes exactly one CMS mount and no phones puts that mount at the
/// volume root. Places rows may override with `drive_path` / `mount_id`.
[[nodiscard]] CatalogLoadResult load_catalog_from_profile(
    MountRegistry& registry, const std::filesystem::path& config_dir,
    CatalogOptions options = {});

} // namespace pm::vfs::drive
