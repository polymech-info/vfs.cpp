#include "pm/vfs/drive/catalog.hpp"

#include "pm/vfs/drive/namespace.hpp"

#include <fstream>
#include <nlohmann/json.hpp>

namespace pm::vfs::drive {
namespace {

void add_cms(MountRegistry& registry, CatalogLoadResult& r)
{
    for (const char* name : {"home", "models", "software"}) {
        MountEntry e;
        e.id = {RootKind::Tanit, {}, name};
        e.uri_prefix = Namespace::to_uri(e.id, {});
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
                MountEntry e;
                e.id = {RootKind::Devices, peer_id, name};
                e.uri_prefix = Namespace::to_uri(e.id, {});
                e.label = row.value("label", name);
                e.availability = row.value("offline", false) ? MountAvailability::Offline
                                                             : MountAvailability::Online;
                e.access.list = true;
                e.access.read = true;
                if (row.contains("can") && row["can"].is_array()) {
                    for (const auto& c : row["can"]) {
                        if (c == "write" || c == "delete" || c == "mkdir") {
                            e.access.create = true;
                            e.access.overwrite = true;
                            e.access.remove = true;
                        }
                    }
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
                MountEntry e;
                e.id = {RootKind::Computers, id, "share"};
                e.uri_prefix = Namespace::to_uri(e.id, {});
                e.label = name;
                e.availability = MountAvailability::Unknown;
                e.access.list = true;
                e.access.read = true;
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
