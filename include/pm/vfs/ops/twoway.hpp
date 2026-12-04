#pragma once

#include <pm/vfs/ops/transfer.hpp>

#include <filesystem>
#include <string>

namespace pm::vfs::ops {

struct TwoWayReport {
    bool ok = false;
    bool dry_run = false;
    bool archive_saved = false;
    int copied_a_to_b = 0;
    int copied_b_to_a = 0;
    int unchanged = 0;
    int recorded = 0;
    int deletions_pending = 0;
    int deferred = 0;
    int conflicts = 0;
    int failed = 0;
    std::string pair_id;
    std::string err;
};

/// Scan both folders through the VFS runtime, then copy one-sided changes.
/// A vfs:// folder is allowed. Any other remote scheme is refused.
/// A failed or incomplete scan writes nothing. Deletes are left pending.
[[nodiscard]] TwoWayReport run_two_way(TransferRequest req, bool dry_run, bool conflict_newer);

[[nodiscard]] std::string two_way_report_to_json(const TwoWayReport& report);

[[nodiscard]] bool same_bytes_self_test(const std::filesystem::path& dir, std::string& err);

} // namespace pm::vfs::ops
