#pragma once

#include "pm/vfs/drive/mount_registry.hpp"

#include <filesystem>
#include <string>

namespace pm::vfs::drive {

struct CatalogLoadResult {
    bool ok = false;
    int phones = 0;
    int phone_mounts = 0;
    int cms_mounts = 0;
    int computers = 0;
    std::string detail;
};

struct CatalogOptions {
    /// Include Tanit home/models/software stubs (CMS Runtime not in letter yet).
    bool include_cms = true;
    /// Include Computers\* desktop peer stubs.
    bool include_computers = true;
    /// When set, only this dial-book phone appears under Devices\.
    std::string peer_id;
    /// When set (with or without peer_id), only this Places mount name is kept.
    std::string mount_name;
};

/// Seed registry from the Tanit profile (no network):
/// - optional: Tanit home / models / software
/// - `lan/phone-mounts-cache.json` when present (Places cache)
/// - optional `lan/devices.json` peer rows with role desktop → Computers stubs
[[nodiscard]] CatalogLoadResult load_catalog_from_profile(
    MountRegistry& registry, const std::filesystem::path& config_dir,
    CatalogOptions options = {});

} // namespace pm::vfs::drive
