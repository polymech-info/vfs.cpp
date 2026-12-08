#include "pm/vfs/drive/mount_registry.hpp"

#include <algorithm>

namespace pm::vfs::drive {

bool mount_id_equal(const MountId& a, const MountId& b) noexcept
{
    return a.root == b.root && a.peer_id == b.peer_id && a.mount == b.mount;
}

void MountRegistry::clear()
{
    std::lock_guard lock(mu_);
    mounts_.clear();
}

void MountRegistry::upsert(MountEntry entry)
{
    if (!entry.folder_kind)
        return;
    std::lock_guard lock(mu_);
    for (auto& m : mounts_) {
        if (mount_id_equal(m.id, entry.id)) {
            m = std::move(entry);
            return;
        }
    }
    mounts_.push_back(std::move(entry));
}

void MountRegistry::replace_all(std::vector<MountEntry> mounts)
{
    std::vector<MountEntry> next;
    next.reserve(mounts.size());
    for (auto& e : mounts) {
        if (e.folder_kind)
            next.push_back(std::move(e));
    }
    std::lock_guard lock(mu_);
    mounts_.swap(next);
}

bool MountRegistry::erase(const MountId& id)
{
    std::lock_guard lock(mu_);
    const auto it = std::remove_if(mounts_.begin(), mounts_.end(),
                                   [&](const MountEntry& m) { return mount_id_equal(m.id, id); });
    if (it == mounts_.end())
        return false;
    mounts_.erase(it, mounts_.end());
    return true;
}

void MountRegistry::bump_grant_epoch(const MountId& id, std::uint64_t epoch, MountAccess access)
{
    std::lock_guard lock(mu_);
    for (auto& m : mounts_) {
        if (!mount_id_equal(m.id, id))
            continue;
        m.access = access;
        m.access.grant_epoch = epoch;
        return;
    }
}

void MountRegistry::set_availability(const MountId& id, MountAvailability availability)
{
    std::lock_guard lock(mu_);
    for (auto& m : mounts_) {
        if (!mount_id_equal(m.id, id))
            continue;
        m.availability = availability;
        return;
    }
}

std::vector<MountEntry> MountRegistry::list() const
{
    std::lock_guard lock(mu_);
    return mounts_;
}

std::vector<MountEntry> MountRegistry::list_root(RootKind root) const
{
    std::lock_guard lock(mu_);
    std::vector<MountEntry> out;
    for (const auto& m : mounts_) {
        if (m.id.root == root)
            out.push_back(m);
    }
    return out;
}

std::optional<MountEntry> MountRegistry::find(const MountId& id) const
{
    std::lock_guard lock(mu_);
    for (const auto& m : mounts_) {
        if (mount_id_equal(m.id, id))
            return m;
    }
    return std::nullopt;
}

std::vector<std::string> MountRegistry::peer_ids(RootKind root) const
{
    std::lock_guard lock(mu_);
    std::vector<std::string> out;
    for (const auto& m : mounts_) {
        if (m.id.root != root || m.id.peer_id.empty())
            continue;
        if (std::find(out.begin(), out.end(), m.id.peer_id) == out.end())
            out.push_back(m.id.peer_id);
    }
    std::sort(out.begin(), out.end());
    return out;
}

} // namespace pm::vfs::drive
