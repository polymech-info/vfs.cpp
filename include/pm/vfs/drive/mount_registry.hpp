#pragma once

#include "pm/vfs/drive/types.hpp"

#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pm::vfs::drive {

/// Local catalog of mounts that may appear under T:\. Enumerating the drive
/// root must not dial peers — this registry is the only source for that list.
class MountRegistry {
public:
    void clear();
    void upsert(MountEntry entry);
    /// Replace the entire catalog under one lock (immutable snapshot swap).
    void replace_all(std::vector<MountEntry> mounts);
    bool erase(const MountId& id);
    void bump_grant_epoch(const MountId& id, std::uint64_t epoch, MountAccess access);
    void set_availability(const MountId& id, MountAvailability availability);

    [[nodiscard]] std::vector<MountEntry> list() const;
    [[nodiscard]] std::vector<MountEntry> list_root(RootKind root) const;
    [[nodiscard]] std::optional<MountEntry> find(const MountId& id) const;
    [[nodiscard]] std::vector<std::string> peer_ids(RootKind root) const;

private:
    mutable std::mutex mu_;
    std::vector<MountEntry> mounts_;
};

[[nodiscard]] bool mount_id_equal(const MountId& a, const MountId& b) noexcept;

} // namespace pm::vfs::drive
