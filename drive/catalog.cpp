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

enum class JsonKind { Missing, Invalid, Value };

struct JsonFile {
    JsonKind kind = JsonKind::Missing;
    nlohmann::json value;
};

JsonFile read_json_file(const std::filesystem::path& path);

void publish_cms(MountRegistry& registry, CatalogLoadResult& r, const CmsMountOffer& offer,
                 bool at_volume_root)
{
    if (offer.name.empty())
        return;
    MountEntry e;
    e.id = cloud_binding_id(offer.name);
    // A letter that exists only for one CMS mount shows that mount's files
    // at the root. Phones and several cloud mounts keep Cloud/<name>.
    e.path = at_volume_root ? std::string{} : cloud_drive_path(offer.name);
    e.uri_prefix = cloud_uri_prefix(offer.name);
    e.label = offer.name;
    e.availability = MountAvailability::Online;
    e.access.list = true;
    e.access.read = true;
    if (offer.writable && cms_mount_writable(offer.name)) {
        e.access.create = true;
        e.access.overwrite = true;
        e.access.remove = true;
        e.access.rename = true;
    }
    e.folder_kind = true;
    registry.upsert(std::move(e));
    ++r.cms_mounts;
}

bool add_cms(MountRegistry& registry, CatalogLoadResult& r,
             const std::filesystem::path& config_dir, const CatalogOptions& options)
{
    const auto cached = read_json_file(config_dir / "vfs" / "drive" / "cms-mounts.json");
    if (cached.kind == JsonKind::Invalid) {
        r.detail = "cms-mounts.json is malformed";
        return false;
    }
    nlohmann::json rows = nlohmann::json::array();
    if (cached.kind == JsonKind::Value) {
        if (cached.value.is_array())
            rows = cached.value;
        else if (cached.value.is_object() && cached.value.contains("mounts")
                 && cached.value["mounts"].is_array())
            rows = cached.value["mounts"];
    }
    std::vector<CmsMountOffer> offers;
    for (const auto& offer : cms_offers_from_mounts(rows)) {
        if (!options.mount_name.empty() && offer.name != options.mount_name)
            continue;
        offers.push_back(offer);
    }
    const bool at_root = !options.include_phones && !options.include_computers && offers.size() == 1;
    for (const auto& offer : offers)
        publish_cms(registry, r, offer, at_root);
    return true;
}

JsonFile read_json_file(const std::filesystem::path& path)
{
    std::ifstream in(path);
    if (!in)
        return {};
    auto parsed = nlohmann::json::parse(in, nullptr, false);
    if (parsed.is_discarded())
        return JsonFile{JsonKind::Invalid, {}};
    return JsonFile{JsonKind::Value, std::move(parsed)};
}

} // namespace

std::vector<CmsMountOffer> cms_offers_from_mounts(const nlohmann::json& rows)
{
    std::vector<CmsMountOffer> offers;
    bool saw_home = false;
    const auto take = [&](const nlohmann::json& row) {
        std::string name;
        bool shared = false;
        if (row.is_string())
            name = row.get<std::string>();
        else if (row.is_object()) {
            name = row.value("name", "");
            shared = row.value("shared", false);
            if (!shared) {
                const std::string access = row.value("access", "");
                shared = access == "read" || access == "readonly";
            }
        }
        if (name.empty() || name.find('/') != std::string::npos || name.find('\\') != std::string::npos)
            return;
        if (name == "home") {
            if (saw_home)
                return;
            saw_home = true;
            offers.push_back(CmsMountOffer{"home", true});
            return;
        }
        if (shared)
            offers.push_back(CmsMountOffer{std::move(name), false});
    };
    if (rows.is_array()) {
        for (const auto& row : rows)
            take(row);
    }
    if (!saw_home)
        offers.insert(offers.begin(), CmsMountOffer{"home", true});
    return offers;
}

CatalogLoadResult load_catalog_from_profile(MountRegistry& registry,
                                           const std::filesystem::path& config_dir,
                                           CatalogOptions options)
{
    CatalogLoadResult r;
    MountRegistry staging;
    try {
    if (options.include_cms && !add_cms(staging, r, config_dir, options))
        return r;

    const auto cache_file = read_json_file(config_dir / "lan" / "phone-mounts-cache.json");
    if (cache_file.kind == JsonKind::Invalid) {
        r.detail = "phone-mounts-cache.json is malformed";
        return r;
    }
    const auto& cache = cache_file.value;
    const nlohmann::json* peers = nullptr;
    if (cache.is_object() && cache.contains("peers") && cache["peers"].is_object())
        peers = &cache["peers"];
    else if (cache.is_object())
        peers = &cache;

    if (options.include_phones && peers) {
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
                if (row.contains("can") && row["can"].is_array()) {
                    bool can_write = false;
                    bool can_delete = false;
                    bool can_mkdir = false;
                    for (const auto& c : row["can"]) {
                        if (!c.is_string())
                            continue;
                        if (c == "write")
                            can_write = true;
                        else if (c == "mkdir")
                            can_mkdir = true;
                        else if (c == "delete")
                            can_delete = true;
                    }
                    // mkdir is create. overwrite and rename require the write
                    // capability, which the phone node backs with if_size+if_mtime.
                    if (can_write || can_mkdir)
                        e.access.create = true;
                    if (can_write) {
                        e.access.overwrite = true;
                        e.access.rename = true;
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
                staging.upsert(std::move(e));
                ++r.phone_mounts;
            }
        }
    }

    if (options.include_computers) {
        const auto devices_file = read_json_file(config_dir / "lan" / "devices.json");
        if (devices_file.kind == JsonKind::Invalid) {
            r.detail = "devices.json is malformed";
            return r;
        }
        const auto& devices = devices_file.value;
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
                staging.upsert(std::move(e));
                ++r.computers;
            }
        }
    }

    } catch (const std::exception& ex) {
        r.ok = false;
        r.detail = ex.what();
        return r;
    }
    for (auto entry : staging.list())
        registry.upsert(std::move(entry));
    r.ok = true;
    r.detail = "cms=" + std::to_string(r.cms_mounts) + " phones=" + std::to_string(r.phones)
        + " phone_mounts=" + std::to_string(r.phone_mounts)
        + " computers=" + std::to_string(r.computers);
    return r;
}

} // namespace pm::vfs::drive
