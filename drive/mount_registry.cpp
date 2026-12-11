#include "pm/vfs/drive/mount_registry.hpp"

#include "string/string_utils.hpp"

#include <algorithm>

namespace pm::vfs::drive {
namespace {

using media::strutil::ascii_fold;
using media::strutil::equals_ascii_ci;
using media::strutil::starts_with_ascii_ci;

bool access_equal(const MountAccess& a, const MountAccess& b)
{
    return a.list == b.list && a.read == b.read && a.create == b.create && a.overwrite == b.overwrite
        && a.remove == b.remove && a.rename == b.rename && a.set_metadata == b.set_metadata;
}

std::string ascii_fold_key(std::string_view s)
{
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s)
        out.push_back(static_cast<char>(ascii_fold(c)));
    return out;
}

bool path_components_equal_ci(std::string_view a, std::string_view b)
{
    return equals_ascii_ci(a, b);
}

} // namespace

bool uri_prefix_valid(std::string_view uri_prefix, std::string& err)
{
    if (uri_prefix.empty() || !starts_with_ascii_ci(uri_prefix, "vfs://")) {
        err = "uri_prefix must be a vfs:// URI";
        return false;
    }
    for (unsigned char c : uri_prefix) {
        if (c == 0 || c < 0x20 || c == ' ') {
            err = "uri_prefix contains control or space";
            return false;
        }
    }
    return true;
}

bool drive_path_valid(std::string_view path, std::string& err)
{
    // Empty path is the volume root. A letter that publishes one mount uses it
    // so the files sit on the letter itself.
    if (path.empty())
        return true;
    if (path.front() == '/' || path.back() == '/') {
        err = "drive path must not be absolute or trailing-slash";
        return false;
    }
    std::size_t i = 0;
    while (i < path.size()) {
        while (i < path.size() && path[i] == '/')
            ++i;
        const std::size_t start = i;
        while (i < path.size() && path[i] != '/')
            ++i;
        const auto seg = path.substr(start, i - start);
        if (seg.empty() || seg == "." || seg == "..") {
            err = "invalid path component";
            return false;
        }
        for (unsigned char c : seg) {
            if (c == 0 || c < 0x20 || c == ':' || c == '\\') {
                err = "invalid path character";
                return false;
            }
        }
    }
    return true;
}

bool path_is_strict_prefix(std::string_view a, std::string_view b)
{
    // The volume root contains every other path. A longer binding still wins
    // in longest_prefix, so a root mount does not steal Devices\… or Cloud\….
    if (a.empty())
        return !b.empty();
    if (b.size() <= a.size())
        return false;
    if (!equals_ascii_ci(b.substr(0, a.size()), a))
        return false;
    return b[a.size()] == '/';
}

bool mount_entry_valid(const MountEntry& e, std::string& err)
{
    if (e.id.empty()) {
        err = "empty mount id";
        return false;
    }
    for (unsigned char c : e.id) {
        if (c == 0 || c < 0x20 || c == '/' || c == '\\') {
            err = "invalid mount id";
            return false;
        }
    }
    if (!drive_path_valid(e.path, err) || !uri_prefix_valid(e.uri_prefix, err))
        return false;
    return true;
}

std::uint64_t MountRegistry::alloc_epoch_locked()
{
    return ++next_epoch_;
}

std::uint64_t MountRegistry::catalog_generation() const
{
    std::lock_guard lock(mu_);
    return catalog_generation_;
}

void MountRegistry::clear()
{
    std::lock_guard lock(mu_);
    mounts_.clear();
    ++catalog_generation_;
}

void MountRegistry::upsert(MountEntry entry)
{
    std::lock_guard lock(mu_);
    if (!entry.folder_kind) {
        mounts_.erase(std::remove_if(mounts_.begin(), mounts_.end(),
                                     [&](const MountEntry& m) { return m.id == entry.id; }),
                      mounts_.end());
        ++catalog_generation_;
        return;
    }
    std::string err;
    if (!mount_entry_valid(entry, err))
        return;
    for (auto& m : mounts_) {
        if (m.id == entry.id) {
            // Presentation path/label renames keep the same grant epoch.
            const bool same_target = m.uri_prefix == entry.uri_prefix;
            const bool same_access = access_equal(m.access, entry.access);
            if (!same_target || !same_access)
                entry.access.grant_epoch = alloc_epoch_locked();
            else {
                entry.access.grant_epoch = m.access.grant_epoch;
                if (entry.availability == MountAvailability::Unknown)
                    entry.availability = m.availability;
            }
            m = std::move(entry);
            ++catalog_generation_;
            return;
        }
        if (path_components_equal_ci(m.path, entry.path) || path_is_strict_prefix(m.path, entry.path)
            || path_is_strict_prefix(entry.path, m.path))
            return; // overlapping presentation paths — keep previous
    }
    if (entry.access.grant_epoch == 0)
        entry.access.grant_epoch = alloc_epoch_locked();
    else if (entry.access.grant_epoch > next_epoch_)
        next_epoch_ = entry.access.grant_epoch;
    mounts_.push_back(std::move(entry));
    ++catalog_generation_;
}

bool MountRegistry::replace_all(std::vector<MountEntry> mounts, std::string* err)
{
    auto result = reconcile(std::move(mounts));
    if (!result.ok && err)
        *err = result.err;
    return result.ok;
}

bool MountRegistry::erase(std::string_view id)
{
    std::lock_guard lock(mu_);
    const auto it = std::remove_if(mounts_.begin(), mounts_.end(),
                                   [&](const MountEntry& m) { return m.id == id; });
    if (it == mounts_.end())
        return false;
    mounts_.erase(it, mounts_.end());
    ++catalog_generation_;
    return true;
}

bool MountRegistry::bump_access(std::string_view id, MountAccess access)
{
    std::lock_guard lock(mu_);
    for (auto& m : mounts_) {
        if (m.id != id)
            continue;
        m.access = access;
        m.access.grant_epoch = alloc_epoch_locked();
        ++catalog_generation_;
        return true;
    }
    return false;
}

void MountRegistry::bump_grant_epoch(std::string_view id, std::uint64_t /*epoch*/, MountAccess access)
{
    (void)bump_access(id, access);
}

bool MountRegistry::set_availability(std::string_view id, MountAvailability availability)
{
    std::lock_guard lock(mu_);
    for (auto& m : mounts_) {
        if (m.id != id)
            continue;
        m.availability = availability;
        ++catalog_generation_;
        return true;
    }
    return false;
}

CatalogReconcileResult MountRegistry::reconcile(std::vector<MountEntry> incoming)
{
    CatalogReconcileResult out;
    std::vector<MountEntry> candidates;
    candidates.reserve(incoming.size());
    for (auto& e : incoming) {
        if (!e.folder_kind)
            continue;
        std::string err;
        if (!mount_entry_valid(e, err)) {
            out.err = err;
            return out;
        }
        candidates.push_back(std::move(e));
    }

    for (std::size_t i = 0; i < candidates.size(); ++i) {
        for (std::size_t j = i + 1; j < candidates.size(); ++j) {
            if (candidates[i].id == candidates[j].id) {
                out.err = "duplicate mount id";
                return out;
            }
            if (path_components_equal_ci(candidates[i].path, candidates[j].path)) {
                out.err = "duplicate drive path";
                return out;
            }
            if (path_is_strict_prefix(candidates[i].path, candidates[j].path)
                || path_is_strict_prefix(candidates[j].path, candidates[i].path)) {
                out.err = "overlapping drive paths";
                return out;
            }
        }
    }

    std::lock_guard lock(mu_);
    const auto previous = mounts_;
    const auto invalidate = [&](const MountEntry& mount) {
        const auto authority = mount.uri_prefix.substr(6, mount.uri_prefix.find('/', 6) - 6);
        if (!authority.empty() && std::ranges::find(out.invalidated_peers, authority)
                                      == out.invalidated_peers.end())
            out.invalidated_peers.push_back(authority);
    };
    std::vector<MountEntry> merged;
    merged.reserve(candidates.size());

    for (auto& incoming : candidates) {
        std::optional<MountEntry> old;
        for (const auto& p : previous) {
            if (p.id == incoming.id) {
                old = p;
                break;
            }
        }
        if (!old) {
            incoming.access.grant_epoch = alloc_epoch_locked();
            out.added.push_back(incoming.id);
            out.changed_mounts.push_back(incoming.id);
            merged.push_back(std::move(incoming));
            continue;
        }
        const bool same_target = old->uri_prefix == incoming.uri_prefix;
        const bool same_access = access_equal(old->access, incoming.access);
        const bool path_moved = !path_components_equal_ci(old->path, incoming.path);
        if (same_target && same_access) {
            incoming.access.grant_epoch = old->access.grant_epoch;
            // Path spelling: prefer incoming (rename/move) without bumping epoch.
            if (incoming.availability == MountAvailability::Unknown)
                incoming.availability = old->availability;
            else if (incoming.availability != old->availability) {
                out.availability_changed.push_back(incoming.id);
                invalidate(*old);
            }
            if (path_moved)
                out.changed_mounts.push_back(incoming.id); // Explorer notify only
            merged.push_back(std::move(incoming));
            continue;
        }
        incoming.access.grant_epoch = alloc_epoch_locked();
        invalidate(*old);
        if (!same_target)
            invalidate(incoming);
        if (!same_target)
            out.redirected.push_back(incoming.id);
        if (!same_access)
            out.permissions_changed.push_back(incoming.id);
        out.changed_mounts.push_back(incoming.id);
        if (incoming.availability == MountAvailability::Unknown)
            incoming.availability = old->availability;
        merged.push_back(std::move(incoming));
    }

    for (const auto& p : previous) {
        bool still = false;
        for (const auto& m : merged) {
            if (m.id == p.id) {
                still = true;
                break;
            }
        }
        if (!still) {
            invalidate(p);
            out.removed.push_back(p.id);
            out.changed_mounts.push_back(p.id);
        }
    }

    mounts_.swap(merged);
    ++catalog_generation_;
    out.catalog_generation = catalog_generation_;
    out.ok = true;
    return out;
}

std::vector<MountEntry> MountRegistry::list() const
{
    std::lock_guard lock(mu_);
    return mounts_;
}

std::optional<MountEntry> MountRegistry::find(std::string_view id) const
{
    std::lock_guard lock(mu_);
    for (const auto& m : mounts_) {
        if (m.id == id)
            return m;
    }
    return std::nullopt;
}

std::optional<MountEntry> MountRegistry::find_path(std::string_view path) const
{
    std::lock_guard lock(mu_);
    const MountEntry* hit = nullptr;
    for (const auto& m : mounts_) {
        if (!path_components_equal_ci(m.path, path))
            continue;
        if (hit)
            return std::nullopt;
        hit = &m;
    }
    if (!hit)
        return std::nullopt;
    return *hit;
}

std::optional<MountEntry> MountRegistry::longest_prefix(std::string_view path) const
{
    std::lock_guard lock(mu_);
    const MountEntry* best = nullptr;
    for (const auto& m : mounts_) {
        if (path_components_equal_ci(m.path, path) || path_is_strict_prefix(m.path, path)) {
            if (!best || m.path.size() > best->path.size())
                best = &m;
        }
    }
    if (!best)
        return std::nullopt;
    return *best;
}

} // namespace pm::vfs::drive
