#include "pm/vfs/drive/catalog.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <nlohmann/json.hpp>
#include <vector>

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

/// One path segment Explorer can show. Prefer the human label over a hash id.
std::string phone_folder_segment(std::string_view label, std::string_view name)
{
    const std::string_view raw = label.empty() ? name : label;
    std::string out;
    out.reserve(raw.size());
    for (unsigned char c : raw) {
        if (c < 0x20 || c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"'
            || c == '<' || c == '>' || c == '|')
            continue;
        out.push_back(static_cast<char>(c));
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '.'))
        out.pop_back();
    std::size_t start = 0;
    while (start < out.size() && out[start] == ' ')
        ++start;
    if (start)
        out.erase(0, start);
    if (out.empty() || out == "." || out == "..")
        out.assign(name.begin(), name.end());
    return out;
}

void assign_phone_root_paths(std::vector<MountEntry>& entries)
{
    if (entries.size() == 1) {
        entries[0].path.clear();
        return;
    }
    std::vector<std::string> used;
    for (auto& entry : entries) {
        const auto slash = entry.uri_prefix.rfind('/');
        const std::string mount = slash == std::string::npos ? entry.uri_prefix
                                                             : entry.uri_prefix.substr(slash + 1);
        std::string seg = phone_folder_segment(entry.label, mount);
        std::string key = seg;
        for (char& ch : key)
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        int n = 2;
        while (std::find(used.begin(), used.end(), key) != used.end()) {
            seg = phone_folder_segment(entry.label, mount) + "-" + std::to_string(n++);
            key = seg;
            for (char& ch : key)
                ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        used.push_back(key);
        entry.path = std::move(seg);
    }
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

bool same_mount_name(std::string_view a, std::string_view b)
{
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const auto ca = static_cast<unsigned char>(a[i]);
        const auto cb = static_cast<unsigned char>(b[i]);
        if (std::tolower(ca) != std::tolower(cb))
            return false;
    }
    return true;
}

std::string row_mount_name(const nlohmann::json& row)
{
    if (row.is_string())
        return row.get<std::string>();
    if (row.is_object())
        return row.value("name", "");
    return {};
}

/// Spelling from the server list, when the user named a mount the default
/// offer set would otherwise hide.
std::string spelled_mount_row(const nlohmann::json& rows, std::string_view want)
{
    if (!rows.is_array() || want.empty())
        return {};
    for (const auto& row : rows) {
        auto name = row_mount_name(row);
        if (same_mount_name(name, want))
            return name;
    }
    return {};
}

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
        if (!options.mount_name.empty() && !same_mount_name(offer.name, options.mount_name))
            continue;
        offers.push_back(offer);
    }
    if (!options.mount_name.empty()) {
        bool have = false;
        for (const auto& offer : offers) {
            if (same_mount_name(offer.name, options.mount_name))
                have = true;
        }
        if (!have) {
            auto spelled = spelled_mount_row(rows, options.mount_name);
            if (!spelled.empty())
                offers.push_back(CmsMountOffer{std::move(spelled), false});
        }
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

    std::vector<MountEntry> phone_entries;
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
                const std::string label = row.value("display_name", row.value("label", name));
                if (!options.mount_name.empty() && !same_mount_name(name, options.mount_name)
                    && !same_mount_name(label, options.mount_name))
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
                e.label = label;
                // Places may stamp offline:true when the phone was last seen
                // away. That must not brick the letter — list/read discover
                // reachability live. Runtime set_availability still applies.
                e.availability = MountAvailability::Online;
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
                phone_entries.push_back(std::move(e));
                ++r.phone_mounts;
            }
        }
    }
    // A letter for one phone shows that phone's shared folders at the root.
    // Several phones on one letter keep Devices/<id>/<mount>.
    if (!options.include_cms && !options.include_computers && !options.peer_id.empty())
        assign_phone_root_paths(phone_entries);
    for (auto& entry : phone_entries)
        staging.upsert(std::move(entry));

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
