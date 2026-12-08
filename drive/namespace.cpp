#include "pm/vfs/drive/namespace.hpp"

#include "pm/vfs/uri.hpp"

#include <algorithm>
#include <cctype>

namespace pm::vfs::drive {
namespace {

bool is_dot_dot(std::string_view seg)
{
    return seg == ".." || seg == ".";
}

void ascii_lower_inplace(std::string& s)
{
    for (char& ch : s) {
        if (ch >= 'A' && ch <= 'Z')
            ch = static_cast<char>(ch - 'A' + 'a');
    }
}

[[nodiscard]] bool starts_with_ci(std::string_view text, std::string_view prefix)
{
    if (text.size() < prefix.size())
        return false;
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        const auto a = static_cast<unsigned char>(text[i]);
        const auto b = static_cast<unsigned char>(prefix[i]);
        if (std::tolower(a) != std::tolower(b))
            return false;
    }
    return true;
}

[[nodiscard]] bool is_phone_authority(std::string_view seg)
{
    return starts_with_ci(seg, "phone-");
}

[[nodiscard]] bool is_facet_root(std::string_view seg)
{
    return starts_with_ci(seg, "Devices") || starts_with_ci(seg, "Computers")
        || starts_with_ci(seg, "Tanit");
}

/// Map node-style / vfs:// targets onto the letter namespace before segment walk.
void rewrite_user_location(std::string& buf)
{
    if (buf.empty())
        return;

    if (pm::vfs::is_vfs_uri(buf)) {
        pm::vfs::VfsBrowse address;
        if (!pm::vfs::parse_vfs_browse(buf, address) || address.mount.empty())
            return;
        if (is_phone_authority(address.mount)) {
            buf = "Devices/" + address.mount;
            if (!address.path.empty()) {
                const auto slash = address.path.find('/');
                std::string mount = slash == std::string::npos ? address.path
                                                               : address.path.substr(0, slash);
                ascii_lower_inplace(mount);
                buf.push_back('/');
                buf.append(mount);
                if (slash != std::string::npos && slash + 1 < address.path.size()) {
                    buf.push_back('/');
                    buf.append(address.path.substr(slash + 1));
                }
            }
            return;
        }
        // CMS / other vfs mounts live under Tanit\ when catalog includes them.
        buf = "Tanit/" + address.mount;
        if (!address.path.empty()) {
            buf.push_back('/');
            buf.append(address.path);
        }
        return;
    }

    const auto slash = buf.find('/');
    const std::string_view head = slash == std::string::npos ? std::string_view(buf)
                                                             : std::string_view(buf).substr(0, slash);
    if (!is_phone_authority(head) || is_facet_root(head))
        return;

    // phone-<id>[/<mount>[/<rel>]] — same shorthand as tanit-cli node ls.
    std::string peer(head);
    ascii_lower_inplace(peer);
    std::string rebuilt = "Devices/" + peer;
    if (slash == std::string::npos) {
        buf = std::move(rebuilt);
        return;
    }
    std::string rest = buf.substr(slash + 1);
    while (!rest.empty() && rest.front() == '/')
        rest.erase(rest.begin());
    const auto slash2 = rest.find('/');
    std::string mount = slash2 == std::string::npos ? rest : rest.substr(0, slash2);
    ascii_lower_inplace(mount);
    rebuilt.push_back('/');
    rebuilt.append(mount);
    if (slash2 != std::string::npos && slash2 + 1 < rest.size()) {
        rebuilt.push_back('/');
        rebuilt.append(rest.substr(slash2 + 1));
    }
    buf = std::move(rebuilt);
}

} // namespace

bool normalize_drive_path(std::string_view in, std::string& out, DriveStatus& status)
{
    out.clear();
    status = DriveStatus::Ok;
    std::string buf;
    buf.reserve(in.size() + 16);
    for (char c : in) {
        if (c == '\\')
            buf.push_back('/');
        else
            buf.push_back(c);
    }
    // Strip drive letter prefix if present (T:/… or T:…).
    if (buf.size() >= 2 && std::isalpha(static_cast<unsigned char>(buf[0])) && buf[1] == ':') {
        buf.erase(0, 2);
    }
    while (!buf.empty() && buf.front() == '/')
        buf.erase(buf.begin());
    while (!buf.empty() && buf.back() == '/')
        buf.pop_back();

    rewrite_user_location(buf);

    std::string normalized;
    std::size_t i = 0;
    while (i < buf.size()) {
        while (i < buf.size() && buf[i] == '/')
            ++i;
        const std::size_t start = i;
        while (i < buf.size() && buf[i] != '/')
            ++i;
        const std::string_view seg(buf.data() + start, i - start);
        if (seg.empty())
            continue;
        if (seg == ".")
            continue;
        if (seg == "..") {
            status = DriveStatus::InvalidName;
            return false;
        }
        if (!normalized.empty())
            normalized.push_back('/');
        normalized.append(seg);
    }
    out = std::move(normalized);
    return true;
}

MountSelector parse_mount_selector(std::string_view raw)
{
    MountSelector sel;
    sel.ok = true;
    if (raw.empty())
        return sel;

    std::string path;
    DriveStatus st = DriveStatus::Ok;
    if (!normalize_drive_path(raw, path, st) || path.empty()) {
        sel.ok = false;
        sel.err = st == DriveStatus::InvalidName ? "invalid path" : "empty path";
        return sel;
    }

    // Expect Devices/<peer>[/<mount>[/<rel>]] after rewrite.
    std::string peer;
    std::string mount;
    std::string rel;
    std::size_t i = 0;
    int part = 0;
    while (i < path.size()) {
        while (i < path.size() && path[i] == '/')
            ++i;
        const std::size_t start = i;
        while (i < path.size() && path[i] != '/')
            ++i;
        const std::string seg = path.substr(start, i - start);
        if (seg.empty())
            continue;
        if (part == 0) {
            if (!starts_with_ci(seg, "Devices")) {
                sel.ok = false;
                sel.err = "expected phone-…, vfs://phone-…/…, or Devices/phone-…";
                return sel;
            }
        } else if (part == 1) {
            peer = seg;
            ascii_lower_inplace(peer);
        } else if (part == 2) {
            mount = seg;
            ascii_lower_inplace(mount);
        } else {
            if (!rel.empty())
                rel.push_back('/');
            rel.append(seg);
        }
        ++part;
    }

    if (peer.empty() || !is_phone_authority(peer)) {
        sel.ok = false;
        sel.err = "expected phone-… authority";
        return sel;
    }
    sel.peer = std::move(peer);
    sel.mount = std::move(mount);
    sel.rel = std::move(rel);
    return sel;
}

Namespace::Namespace(const MountRegistry* registry)
    : registry_(registry)
{
}

std::string Namespace::to_uri(const MountId& id, std::string_view rel)
{
    std::string uri = "vfs://";
    if (id.root == RootKind::Tanit) {
        uri.append(id.mount);
    } else if (!id.peer_id.empty()) {
        uri.append(id.peer_id);
        uri.push_back('/');
        uri.append(id.mount);
    } else {
        uri.append(id.mount);
    }
    if (!rel.empty()) {
        uri.push_back('/');
        uri.append(rel);
    }
    return uri;
}

ResolvedPath Namespace::resolve(std::string_view drive_path) const
{
    ResolvedPath r;
    std::string path;
    if (!normalize_drive_path(drive_path, path, r.status))
        return r;

    if (path.empty()) {
        r.ok = true;
        r.status = DriveStatus::Ok;
        r.is_synthetic = true;
        r.is_dir = true;
        return r;
    }

    const auto slash1 = path.find('/');
    const std::string root_s = slash1 == std::string::npos ? path : path.substr(0, slash1);
    const std::string rest1 = slash1 == std::string::npos ? std::string{} : path.substr(slash1 + 1);

    RootKind root = RootKind::Devices;
    if (root_s == "Devices")
        root = RootKind::Devices;
    else if (root_s == "Computers")
        root = RootKind::Computers;
    else if (root_s == "Tanit")
        root = RootKind::Tanit;
    else {
        r.status = DriveStatus::NotFound;
        return r;
    }

    if (rest1.empty()) {
        r.ok = true;
        r.status = DriveStatus::Ok;
        r.is_synthetic = true;
        r.is_dir = true;
        r.mount.root = root;
        return r;
    }

    if (root == RootKind::Tanit) {
        const auto slash2 = rest1.find('/');
        const std::string mount = slash2 == std::string::npos ? rest1 : rest1.substr(0, slash2);
        const std::string rel = slash2 == std::string::npos ? std::string{} : rest1.substr(slash2 + 1);
        MountId id{RootKind::Tanit, {}, mount};
        if (!registry_) {
            r.status = DriveStatus::NotFound;
            return r;
        }
        const auto entry = registry_->find(id);
        if (!entry) {
            r.status = DriveStatus::NotFound;
            return r;
        }
        r.ok = true;
        r.status = DriveStatus::Ok;
        r.mount = id;
        r.rel = rel;
        r.uri = to_uri(id, rel);
        r.is_dir = rel.empty();
        if (entry->availability == MountAvailability::Offline && !rel.empty()) {
            // Directory of the mount itself stays listable; open of children fails later.
        }
        return r;
    }

    // Devices / Computers: peer_id / mount / rel
    const auto slash2 = rest1.find('/');
    const std::string peer = slash2 == std::string::npos ? rest1 : rest1.substr(0, slash2);
    const std::string rest2 = slash2 == std::string::npos ? std::string{} : rest1.substr(slash2 + 1);

    if (rest2.empty()) {
        if (!registry_) {
            r.status = DriveStatus::NotFound;
            return r;
        }
        const auto peers = registry_->peer_ids(root);
        if (std::find(peers.begin(), peers.end(), peer) == peers.end()) {
            r.status = DriveStatus::NotFound;
            return r;
        }
        r.ok = true;
        r.status = DriveStatus::Ok;
        r.is_synthetic = true;
        r.is_dir = true;
        r.mount.root = root;
        r.mount.peer_id = peer;
        return r;
    }

    const auto slash3 = rest2.find('/');
    const std::string mount = slash3 == std::string::npos ? rest2 : rest2.substr(0, slash3);
    const std::string rel = slash3 == std::string::npos ? std::string{} : rest2.substr(slash3 + 1);
    MountId id{root, peer, mount};
    if (!registry_) {
        r.status = DriveStatus::NotFound;
        return r;
    }
    const auto entry = registry_->find(id);
    if (!entry) {
        r.status = DriveStatus::NotFound;
        return r;
    }
    r.ok = true;
    r.status = DriveStatus::Ok;
    r.mount = id;
    r.rel = rel;
    r.uri = to_uri(id, rel);
    r.is_dir = rel.empty();
    return r;
}

std::vector<DirEntry> Namespace::list(std::string_view drive_path) const
{
    std::vector<DirEntry> out;
    const auto r = resolve(drive_path);
    if (!r.ok || !registry_)
        return out;

    std::string path;
    DriveStatus st = DriveStatus::Ok;
    if (!normalize_drive_path(drive_path, path, st))
        return out;

    if (path.empty()) {
        // Only advertise roots that currently have mounts — empty Computers/Tanit
        // confused Explorer and offered dead CMS stubs on the letter.
        if (!registry_->list_root(RootKind::Devices).empty())
            out.push_back({"Devices", true, MountAvailability::Online});
        if (!registry_->list_root(RootKind::Computers).empty())
            out.push_back({"Computers", true, MountAvailability::Online});
        if (!registry_->list_root(RootKind::Tanit).empty())
            out.push_back({"Tanit", true, MountAvailability::Online});
        return out;
    }

    if (path == "Devices" || path == "Computers") {
        const RootKind root = path == "Devices" ? RootKind::Devices : RootKind::Computers;
        for (const auto& peer : registry_->peer_ids(root))
            out.push_back({peer, true, MountAvailability::Online});
        return out;
    }

    if (path == "Tanit") {
        for (const auto& m : registry_->list_root(RootKind::Tanit))
            out.push_back({m.id.mount, true, m.availability});
        return out;
    }

    // Devices/<peer> or Computers/<peer>
    if (r.is_synthetic && !r.mount.peer_id.empty() && r.mount.mount.empty()) {
        for (const auto& m : registry_->list_root(r.mount.root)) {
            if (m.id.peer_id == r.mount.peer_id)
                out.push_back({m.id.mount, true, m.availability});
        }
        return out;
    }

    // Under a mount: facade does not invent children — empty until Runtime is wired.
    return out;
}

} // namespace pm::vfs::drive
