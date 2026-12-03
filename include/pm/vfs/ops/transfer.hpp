#pragma once

#include "core/command_variables.hpp"
#include <pm/vfs/ops/job.hpp>

#include <string>
#include <string_view>
#include <vector>

namespace pm::vfs::ops {

// Hosts leave src / dest / filter globs as `${…}` templates. plan_transfer
// expands them with `context` + `extra` (same vocabulary as command_variables
// / xblox: ${CWD}, ${KNOWNFOLDER:Desktop}, ${ENV:…}, ${PREVIOUS}, …).
struct TransferRequest {
    Op op = Op::Copy;
    std::vector<std::string> sources;
    std::string dest;
    ConflictMode mode = ConflictMode::Auto;
    ConflictStrategy strategy = ConflictStrategy::Error;
    FilterSpec filter;
    /// `skip_errors` continues after a file that cannot be read or written.
    TransferPolicy policy;
    /// Directory sources copy their children into dest.
    bool into_dest = false;
    /// False keeps the task in memory. True writes config_dir/vfs/sync or vfs/op.
    bool persist = true;
    /// True selects config_dir/vfs/sync. A copy or move uses vfs/op.
    bool sync_task = false;
    /// Print scanning and per-file progress on stderr while the queue runs.
    bool progress = false;
    media::commands::VariableContext context;
    media::commands::VariableMap extra;
    std::string user;
};

struct TransferReport {
    bool ok = false;
    bool dry_run = false;
    Op op = Op::Copy;
    std::uint64_t batch = 0;
    std::vector<std::string> sources;
    std::string dest;
    std::vector<Job> jobs;
    std::vector<NodeReport> nodes;
    TransferTotals total;
    std::string err;
};

[[nodiscard]] bool parse_conflict_strategy(
    std::string_view text,
    ConflictStrategy& out,
    std::string& err);

/// `include:GLOB` or `exclude:GLOB`. A later rule wins over an earlier one
/// and over a project ignore. It does not override `--include` / `--exclude`.
[[nodiscard]] bool parse_filter_rule(
    std::string_view text,
    FilterSpec::Rule& out,
    std::string& err);

[[nodiscard]] std::string normalize_copy_uri(std::string_view spec, std::string& err);

[[nodiscard]] std::vector<std::string> expand_sources(
    const std::vector<std::string>& specs,
    const FilterSpec& filter,
    std::string& err);

// Deep-resolve `${…}` on sources, dest, and filter globs. Sources expand
// first; dest / filters then see SRC_* from the first resolved source.
[[nodiscard]] bool apply_transfer_variables(TransferRequest& req, std::string& err);

[[nodiscard]] TransferReport plan_transfer(TransferRequest req);
[[nodiscard]] TransferReport run_transfer(TransferRequest req);

[[nodiscard]] std::string transfer_report_to_json(const TransferReport& report);

} // namespace pm::vfs::ops
