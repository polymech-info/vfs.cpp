#include "pm/vfs/drive/namespace.hpp"

#include "pm/vfs/uri.hpp"
#include "string/string_utils.hpp"

#include <algorithm>
#include <cctype>
#include <unordered_set>

namespace pm::vfs::drive {
namespace {

using media::strutil::ascii_fold;
using media::strutil::equals_ascii_ci;
using media::strutil::starts_with_ascii_ci;

void ascii_lower_inplace(std::string& s)
{
    for (char& ch : s)
        ch = static_cast<char>(ascii_fold(static_cast<unsigned char>(ch)));
}

[[nodiscard]] bool is_phone_authority(std::string_view seg)
{
    constexpr std::string_view k = "phone-";
    if (seg.size() <= k.size() || !starts_with_ascii_ci(seg, k))
        return false;
    for (std::size_t i = k.size(); i < seg.size(); ++i) {
        const auto c = static_cast<unsigned char>(seg[i]);
        if (!(std::isalnum(c) || c == '-' || c == '_'))
            return false;
    }
    return true;
}

[[nodiscard]] bool segment_valid(std::string_view seg, DriveStatus& status)
{
    if (seg.empty() || seg == "..") {
        status = DriveStatus::InvalidName;
        return false;
    }
    for (unsigned char c : seg) {
        if (c == 0 || c < 0x20 || c == ':') {
            status = DriveStatus::InvalidName;
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool collapse_segments(std::string_view in, std::string& out, DriveStatus& status)
{
    out.clear();
    status = DriveStatus::Ok;
    std::size_t i = 0;
    while (i < in.size()) {
        while (i < in.size() && in[i] == '/')
            ++i;
        const std::size_t start = i;
        while (i < in.size() && in[i] != '/')
            ++i;
        const std::string_view seg(in.data() + start, i - start);
        if (seg.empty() || seg == ".")
            continue;
        if (!segment_valid(seg, status))
            return false;
        if (!out.empty())
            out.push_back('/');
        out.append(seg);
    }
    return true;
}

/// CLI / UI convenience only — expands onto the default by-device layout paths.
void rewrite_cli_shorthand(std::string& buf)
{
    if (buf.empty())
        return;

    if (pm::vfs::is_vfs_uri(buf)) {
        pm::vfs::VfsBrowse address;
        if (!pm::vfs::parse_vfs_browse(buf, address) || address.mount.empty())
            return;
        if (is_phone_authority(address.mount)) {
            std::string peer = address.mount;
            ascii_lower_inplace(peer);
            buf = "Devices/" + peer;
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
        // Non-phone vfs:// → Cloud/<authority>[/rel] (CMS / home layout preset).
        buf = "Cloud/" + address.mount;
        if (!address.path.empty()) {
            buf.push_back('/');
            buf.append(address.path);
        }
        return;
    }

    const auto slash = buf.find('/');
    const std::string_view head =
        slash == std::string::npos ? std::string_view(buf) : std::string_view(buf).substr(0, slash);
    if (!is_phone_authority(head))
        return;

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

[[nodiscard]] bool normalize_path_impl(std::string_view in, std::string& out, DriveStatus& status,
                                       bool allow_cli_shorthand)
{
    out.clear();
    status = DriveStatus::Ok;
    std::string buf;
    buf.reserve(in.size() + 16);
    for (char c : in) {
        if (static_cast<unsigned char>(c) == 0) {
            status = DriveStatus::InvalidName;
            return false;
        }
        buf.push_back(c == '\\' ? '/' : c);
    }

    if (buf.size() >= 2 && std::isalpha(static_cast<unsigned char>(buf[0])) && buf[1] == ':') {
        // Windows drive letter — not a vfs:// scheme.
        if (!(buf.size() >= 4 && starts_with_ascii_ci(buf, "vfs:"))) {
            if (buf.size() >= 3 && buf[2] != '/' && buf[2] != '\\') {
                status = DriveStatus::InvalidName;
                return false;
            }
            buf.erase(0, 2);
        }
    }
    while (!buf.empty() && buf.front() == '/')
        buf.erase(buf.begin());
    while (!buf.empty() && buf.back() == '/')
        buf.pop_back();

    // vfs:// must expand before segment validation (scheme contains ':').
    if (allow_cli_shorthand && starts_with_ascii_ci(buf, "vfs:"))
        rewrite_cli_shorthand(buf);

    std::string collapsed;
    if (!collapse_segments(buf, collapsed, status))
        return false;

    if (allow_cli_shorthand) {
        // phone-… shorthand after '.' collapse so ./phone-…/mount works.
        rewrite_cli_shorthand(collapsed);
        std::string again;
        if (!collapse_segments(collapsed, again, status))
            return false;
        collapsed = std::move(again);
    }

    out = std::move(collapsed);
    return true;
}

[[nodiscard]] std::string rel_after_prefix(std::string_view full, std::string_view prefix)
{
    if (equals_ascii_ci(full, prefix))
        return {};
    // Volume-root mount: the whole drive path is the remote relative path.
    if (prefix.empty())
        return std::string(full);
    if (full.size() <= prefix.size() || full[prefix.size()] != '/')
        return {};
    return std::string(full.substr(prefix.size() + 1));
}

} // namespace

bool normalize_drive_path(std::string_view in, std::string& out, DriveStatus& status)
{
    return normalize_path_impl(in, out, status, true);
}

bool normalize_filesystem_path(std::string_view in, std::string& out, DriveStatus& status)
{
    return normalize_path_impl(in, out, status, false);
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

    // vfs://home and Cloud/home are CMS offers. A bare home is the user mount.
    // Phone selectors stay Devices/phone-… after the CLI rewrite.
    if (equals_ascii_ci(path, "home") || equals_ascii_ci(path, "Cloud")
        || path.size() > 6 && equals_ascii_ci(path.substr(0, 6), "Cloud/")) {
        sel.cms = true;
        std::string rest = equals_ascii_ci(path, "home") ? std::string("home")
            : (equals_ascii_ci(path, "Cloud") ? std::string() : path.substr(6));
        std::string mount;
        std::string rel;
        std::size_t i = 0;
        int part = 0;
        while (i < rest.size()) {
            while (i < rest.size() && rest[i] == '/')
                ++i;
            const std::size_t start = i;
            while (i < rest.size() && rest[i] != '/')
                ++i;
            if (start == i)
                continue;
            const std::string seg = rest.substr(start, i - start);
            if (part == 0) {
                mount = seg;
                ascii_lower_inplace(mount);
            } else {
                if (!rel.empty())
                    rel.push_back('/');
                rel.append(seg);
            }
            ++part;
        }
        sel.mount = std::move(mount);
        sel.rel = std::move(rel);
        return sel;
    }

    // Accept Devices/<peer>[/<mount>[/<rel>]] after CLI rewrite.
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
            if (!equals_ascii_ci(seg, "Devices")) {
                sel.ok = false;
                sel.err = "expected --cms <name>, --phone <id>, phone-<id>, or vfs://phone-<id>/<mount>";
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
        sel.err = "expected a phone-<id>";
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

std::string Namespace::join_uri_prefix(std::string_view uri_prefix, std::string_view rel)
{
    std::string uri(uri_prefix);
    while (!uri.empty() && uri.back() == '/')
        uri.pop_back();
    std::string_view path = rel;
    while (!path.empty() && path.front() == '/')
        path.remove_prefix(1);
    if (path.empty())
        return uri;
    uri.push_back('/');
    uri.append(path);
    return uri;
}

ResolvedPath Namespace::resolve(std::string_view drive_path) const
{
    ResolvedPath r;
    std::string path;
    if (!normalize_drive_path(drive_path, path, r.status))
        return r;

    if (path.empty()) {
        if (registry_) {
            if (const auto exact = registry_->find_path("")) {
                r.ok = true;
                r.status = DriveStatus::Ok;
                r.kind = NodeKind::MountRoot;
                r.mount_id = exact->id;
                r.uri_prefix = exact->uri_prefix;
                r.uri = exact->uri_prefix;
                r.authorization_epoch = exact->access.grant_epoch;
                r.is_dir = true;
                return r;
            }
        }
        r.ok = true;
        r.status = DriveStatus::Ok;
        r.kind = NodeKind::SyntheticDirectory;
        r.is_synthetic = true;
        r.is_dir = true;
        return r;
    }

    if (!registry_) {
        r.status = DriveStatus::NotFound;
        return r;
    }

    if (const auto exact = registry_->find_path(path)) {
        r.ok = true;
        r.status = DriveStatus::Ok;
        r.kind = NodeKind::MountRoot;
        r.mount_id = exact->id;
        r.uri_prefix = exact->uri_prefix;
        r.uri = exact->uri_prefix;
        r.authorization_epoch = exact->access.grant_epoch;
        r.is_dir = true;
        return r;
    }

    if (const auto binding = registry_->longest_prefix(path)) {
        r.ok = true;
        r.status = DriveStatus::Ok;
        r.kind = NodeKind::MountedContent;
        r.mount_id = binding->id;
        r.uri_prefix = binding->uri_prefix;
        r.rel = rel_after_prefix(path, binding->path);
        r.uri = join_uri_prefix(binding->uri_prefix, r.rel);
        r.authorization_epoch = binding->access.grant_epoch;
        r.is_dir = false; // unknown until content stats; Session may refine
        return r;
    }

    // Synthetic intermediate: some binding path is a strict child of @p path.
    for (const auto& m : registry_->list()) {
        if (path_is_strict_prefix(path, m.path)) {
            r.ok = true;
            r.status = DriveStatus::Ok;
            r.kind = NodeKind::SyntheticDirectory;
            r.is_synthetic = true;
            r.is_dir = true;
            return r;
        }
    }

    r.status = DriveStatus::NotFound;
    return r;
}

std::vector<DirEntry> Namespace::list(std::string_view drive_path) const
{
    std::vector<DirEntry> out;
    if (!registry_)
        return out;

    std::string path;
    DriveStatus st = DriveStatus::Ok;
    if (!normalize_drive_path(drive_path, path, st))
        return out;

    const auto resolved = resolve(drive_path);
    if (!resolved.ok)
        return out;

    // Under a mount root or content: Session/content lists remote children.
    if (resolved.kind == NodeKind::MountRoot || resolved.kind == NodeKind::MountedContent)
        return out;

    // Volume root or synthetic directory: next path component from bindings.
    std::unordered_set<std::string> seen;
    for (const auto& m : registry_->list()) {
        // Copy. string::substr returns a temporary, and a string_view to it
        // dies before the child name is built — short names like "home" come out empty.
        std::string rest(m.path);
        if (!path.empty()) {
            if (!path_is_strict_prefix(path, m.path) && !equals_ascii_ci(path, m.path))
                continue;
            if (equals_ascii_ci(path, m.path))
                continue; // mount root itself — content layer lists
            rest = m.path.substr(path.size() + 1);
        }
        const auto slash = rest.find('/');
        const std::string child =
            slash == std::string_view::npos ? std::string(rest) : std::string(rest.substr(0, slash));
        if (child.empty())
            continue;
        const auto key = std::string([&] {
            std::string k;
            for (unsigned char c : child)
                k.push_back(static_cast<char>(ascii_fold(c)));
            return k;
        }());
        if (!seen.insert(key).second)
            continue;

        DirEntry d;
        d.name = child;
        d.is_dir = true;
        if (slash == std::string_view::npos) {
            d.availability = m.availability;
        } else {
            // Intermediate synthetic — offline only when every descendant is offline.
            const std::string prefix = path.empty() ? child : (path + "/" + child);
            bool any = false;
            bool any_online = false;
            for (const auto& o : registry_->list()) {
                if (!(path_is_strict_prefix(prefix, o.path) || equals_ascii_ci(prefix, o.path)))
                    continue;
                any = true;
                if (o.availability != MountAvailability::Offline)
                    any_online = true;
            }
            d.availability = (!any || any_online) ? MountAvailability::Online
                                                  : MountAvailability::Offline;
        }
        out.push_back(std::move(d));
    }
    std::sort(out.begin(), out.end(),
              [](const DirEntry& a, const DirEntry& b) { return a.name < b.name; });
    return out;
}

} // namespace pm::vfs::drive
