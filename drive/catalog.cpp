#include "pm/vfs/drive/catalog.hpp"

#include <fstream>
#include <nlohmann/json.hpp>

namespace pm::vfs::drive {
namespace {

/// Default by-device layout paths are presentation only — the resolver is generic.
std::string phone_binding_id(std::string_view peer, std::string_view mount)
{
    return std::string(peer) + ":" + std::string(mount);
}

std::string phone_drive_path(std::string_view peer, std::string_view mount)
{
    return "Devices/" + std::string(peer) + "/" + std::string(mount);
}

std::string phone_uri_prefix(std::string_view peer, std::string_view mount)
{
    return "vfs://" + std::string(peer) + "/" + std::string(mount);
}

std::string cloud_binding_id(std::string_view name)
{
    return "cloud:" + std::string(name);
}

std::string cloud_drive_path(std::string_view name)
{
    return "Cloud/" + std::string(name);
}

std::string cloud_uri_prefix(std::string_view name)
{
    return "vfs://" + std::string(name);
}

std::string computer_binding_id(std::string_view peer)
{
    return "computer:" + std::string(peer) + ":share";
}

std::string computer_drive_path(std::string_view peer)
{
    return "Computers/" + std::string(peer) + "/share";
}

std::string computer_uri_prefix(std::string_view peer)
{
    return "vfs://" + std::string(peer) + "/share";
}

void add_cms(MountRegistry& registry, CatalogLoadResult& r)
{
    for (const char* name : {"home", "models", "software"}) {
        MountEntry e;
        e.id = cloud_binding_id(name);
        e.path = cloud_drive_path(name);
        e.uri_prefix = cloud_uri_prefix(name);
        e.label = name;
        e.availability = MountAvailability::Online;
        e.access.list = true;
        e.access.read = true;
        e.folder_kind = true;
        registry.upsert(std::move(e));
        ++r.cms_mounts;
    }
}

nlohmann::json read_json(const std::filesystem::path& path)
{
    std::ifstream in(path);
    if (!in)
        return {};
    auto j = nlohmann::json::parse(in, nullptr, false);
    return j.is_discarded() ? nlohmann::json{} : j;
}

} // namespace

CatalogLoadResult load_catalog_from_profile(MountRegistry& registry,
                                           const std::filesystem::path& config_dir,
                                           CatalogOptions options)
{
    CatalogLoadResult r;
    if (options.include_cms)
        add_cms(registry, r);

    const auto cache = read_json(config_dir / "lan" / "phone-mounts-cache.json");
    const nlohmann::json* peers = nullptr;
    if (cache.is_object() && cache.contains("peers") && cache["peers"].is_object())
        peers = &cache["peers"];
    else if (cache.is_object())
        peers = &cache;

    if (peers) {
        for (auto it = peers->begin(); it != peers->end(); ++it) {
            const std::string peer_id = it.key();
            if (peer_id.rfind("phone-", 0) != 0)
                continue;
            if (!options.peer_id.empty() && peer_id != options.peer_id)
                continue;
            if (!it.value().is_array())
                continue;
            ++r.phones;
            for (const auto& row : it.value()) {
                if (!row.is_object())
                    continue;
                const std::string name = row.value("name", "");
                if (name.empty())
                    continue;
                if (!options.mount_name.empty() && name != options.mount_name)
                    continue;
                const std::string kind = row.value("kind", "folder");
                if (!kind.empty() && kind != "folder")
                    continue;

                // Optional Places drive-layout fields (defaults = by-device preset).
                const bool expose = row.value("expose_in_drive", true);
                if (!expose)
                    continue;
                std::string drive_path = row.value("drive_path", "");
                if (drive_path.empty())
                    drive_path = phone_drive_path(peer_id, name);
                std::string mount_id = row.value("mount_id", "");
                if (mount_id.empty())
                    mount_id = phone_binding_id(peer_id, name);

                MountEntry e;
                e.id = std::move(mount_id);
                e.path = std::move(drive_path);
                e.uri_prefix = phone_uri_prefix(peer_id, name);
                e.label = row.value("display_name", row.value("label", name));
                e.availability = row.value("offline", false) ? MountAvailability::Offline
                                                             : MountAvailability::Online;
                e.access.list = true;
                e.access.read = true;
                // Phone node advertises conditional replace (if_size+if_mtime).
                // Overwrite is gated on that; CMS stays RO until it does too.
                if (row.contains("can") && row["can"].is_array()) {
                    bool can_write = false;
                    bool can_delete = false;
                    for (const auto& c : row["can"]) {
                        if (c == "write" || c == "mkdir")
                            can_write = true;
                        if (c == "delete" || c == "write")
                            can_delete = true;
                    }
                    if (can_write) {
                        e.access.create = true;
                        e.access.overwrite = true; // phone CommitGuard MustMatchVersion
                        e.access.rename = true;    // same-peer relocate
                    }
                    if (can_delete)
                        e.access.remove = true;
                }
                if (row.value("read_only", false)) {
                    e.access.create = false;
                    e.access.overwrite = false;
                    e.access.remove = false;
                    e.access.rename = false;
                    e.access.set_metadata = false;
                }
                e.folder_kind = true;
                registry.upsert(std::move(e));
                ++r.phone_mounts;
            }
        }
    }

    if (options.include_computers) {
        const auto devices = read_json(config_dir / "lan" / "devices.json");
        if (devices.is_object() && devices.contains("devices") && devices["devices"].is_array()) {
            for (const auto& row : devices["devices"]) {
                if (!row.is_object())
                    continue;
                const std::string id = row.value("id", "");
                const std::string role = row.value("role", "");
                const std::string name = row.value("name", id);
                if (id.empty())
                    continue;
                // Phones already covered by mounts cache. Desktop peers get a
                // placeholder share mount so Computers\ appears until live refresh.
                if (id.rfind("phone-", 0) == 0)
                    continue;
                if (!role.empty() && role != "desktop" && role != "peer")
                    continue;
                if (!row.value("expose_in_drive", true))
                    continue;
                std::string drive_path = row.value("drive_path", "");
                if (drive_path.empty())
                    drive_path = computer_drive_path(id);
                std::string mount_id = row.value("mount_id", "");
                if (mount_id.empty())
                    mount_id = computer_binding_id(id);

                MountEntry e;
                e.id = std::move(mount_id);
                e.path = std::move(drive_path);
                e.uri_prefix = computer_uri_prefix(id);
                e.label = row.value("display_name", name);
                e.availability = MountAvailability::Unknown;
                e.access.list = true;
                e.access.read = true;
                if (row.value("read_only", false)) {
                    e.access.create = false;
                    e.access.overwrite = false;
                    e.access.remove = false;
                    e.access.rename = false;
                }
                e.folder_kind = true;
                registry.upsert(std::move(e));
                ++r.computers;
            }
        }
    }

    r.ok = true;
    r.detail = "cms=" + std::to_string(r.cms_mounts) + " phones=" + std::to_string(r.phones)
        + " phone_mounts=" + std::to_string(r.phone_mounts)
        + " computers=" + std::to_string(r.computers);
    return r;
}

} // namespace pm::vfs::drive
