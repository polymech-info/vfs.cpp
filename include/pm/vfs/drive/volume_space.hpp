#pragma once

/// Aggregate free space for the Tanit Drive letter and Settings.
/// Per-mount numbers come from commons `disk_info` (local/fixture) or phone
/// `GET /v1/vfs/disk` (same route Android already uses against the desktop).
/// Multiple mounts on one volume are deduped by peer+root before summing.

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace pm::vfs::drive {

struct VolumeBytes {
    std::uint64_t total = 0;
    std::uint64_t free = 0;
    std::uint64_t available = 0;
    std::uint64_t used = 0;
    bool known = false;
};

struct MountSpace {
    std::string peer;
    std::string mount;
    std::string label;
    std::string root;
    std::string file_system;
    std::string kind;
    std::string error;
    VolumeBytes bytes;
};

struct VolumeSpace {
    VolumeBytes aggregate;
    std::vector<MountSpace> mounts;
    /// True when aggregate fell back to the synthetic 1 TiB letter policy.
    bool synthetic = true;
};

inline constexpr std::uint64_t k_synthetic_volume_bytes =
    1024ull * 1024ull * 1024ull * 1024ull;

/// Deduplicate by peer+root (same phone volume under several folders), then
/// sum totals/available. Empty input → unknown (caller may apply synthetic).
[[nodiscard]] inline VolumeBytes aggregate_volume_bytes(const std::vector<MountSpace>& mounts)
{
    struct Acc {
        VolumeBytes bytes;
    };
    std::unordered_map<std::string, Acc> unique;
    for (const auto& row : mounts) {
        if (!row.bytes.known || row.bytes.total == 0)
            continue;
        std::string key = row.peer;
        key.push_back('\0');
        key += row.root.empty() ? (row.mount.empty() ? row.label : row.mount) : row.root;
        auto& slot = unique[key];
        if (slot.bytes.known)
            continue;
        slot.bytes = row.bytes;
        slot.bytes.known = true;
    }
    if (unique.empty())
        return {};

    VolumeBytes out;
    out.known = true;
    for (const auto& [_, slot] : unique) {
        out.total += slot.bytes.total;
        out.free += slot.bytes.free;
        out.available += slot.bytes.available;
        out.used += slot.bytes.used;
    }
    if (out.available > out.total)
        out.available = out.total;
    if (out.free > out.total)
        out.free = out.total;
    if (out.used == 0 && out.total >= out.available)
        out.used = out.total - out.available;
    return out;
}

[[nodiscard]] inline VolumeSpace make_volume_space(std::vector<MountSpace> mounts)
{
    VolumeSpace out;
    out.mounts = std::move(mounts);
    out.aggregate = aggregate_volume_bytes(out.mounts);
    out.synthetic = !out.aggregate.known;
    if (!out.aggregate.known) {
        out.aggregate.total = k_synthetic_volume_bytes;
        out.aggregate.free = k_synthetic_volume_bytes;
        out.aggregate.available = k_synthetic_volume_bytes;
        out.aggregate.used = 0;
        out.aggregate.known = false;
    }
    return out;
}

} // namespace pm::vfs::drive
