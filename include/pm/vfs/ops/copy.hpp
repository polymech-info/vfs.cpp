#pragma once

#include <pm/vfs/ops/result.hpp>

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace pm::vfs::ops {

struct CopyNode {
    std::string src;
    std::string dest;
    bool is_dir = false;
    /// A directory the filter did not select. A move leaves it in place.
    bool remove_after = true;
    std::uint64_t size = 0;
};

struct CollectFault {
    Issue issue = Issue::Failed;
    std::string src;
    std::string dest;
    std::string detail;
};

struct CollectResult {
    std::vector<CopyNode> nodes;
    std::vector<CollectFault> faults;
    std::string err;
    Issue issue = Issue::None;
    /// User cancelled, or a fault handler stopped the walk.
    bool cancelled = false;
};

/// What the queue wants the walker to do with a listing failure.
enum class CollectAction { Continue, Skip, Retry, Stop };

/// Optional callbacks for a long tree walk. Empty functions keep the old
/// "collect every fault, then return" behaviour.
struct CollectHooks {
    /// false stops the walk between directory entries.
    std::function<bool()> poll;
    /// Current path while a directory is still being listed. Does not count.
    std::function<void(std::string_view path)> touch;
    /// A path accepted into the plan. false stops the walk.
    std::function<bool(std::string_view path, bool is_dir)> visit;
    /// Stat or list failure. Retry repeats that one step.
    std::function<CollectAction(
        Issue issue,
        std::string_view src,
        std::string_view dest,
        std::string_view detail)> fault;
};

[[nodiscard]] Issue issue_from_error(const std::error_code& ec);

using ByteProgress = std::function<void(std::uint64_t have, std::uint64_t total)>;
using CancelCheck = std::function<bool()>;

[[nodiscard]] Result<FileObservation> dest_stat(std::string_view uri);
[[nodiscard]] std::string leaf_name(std::string_view uri);
[[nodiscard]] std::string join_dest(std::string_view dest_folder, std::string_view leaf);
[[nodiscard]] std::string suggest_rename(std::string_view dest_uri);
[[nodiscard]] Result<void> ensure_dir(std::string_view uri);
/// Create an empty file. Parent folders are created. Existing file is overwritten.
[[nodiscard]] Result<void> create_empty_file(std::string_view uri);
/// `take` is this path. `descend` is a directory the walk must still enter
/// so a later include rule can recover a child.
struct FilterChoice {
    bool take = true;
    bool descend = true;
};

/// Include/exclude globs, then project ignores, then ordered rules.
/// Directories still pass an include glob so the walk can reach matching files.
[[nodiscard]] FilterChoice filter_choice(
    std::string_view path,
    bool is_dir,
    const FilterSpec& filter);
[[nodiscard]] bool filter_accepts(
    std::string_view path,
    bool is_dir,
    const FilterSpec& filter);
[[nodiscard]] CollectResult collect_copy_nodes(
    std::string_view src,
    std::string_view dest_folder,
    const FilterSpec& filter = {},
    const CollectHooks& hooks = {});
/// Re-walk one failed src at its planned dest (retry after Skip/Retry consent).
[[nodiscard]] CollectResult collect_copy_at(
    std::string_view src,
    std::string_view dest,
    const FilterSpec& filter = {},
    const CollectHooks& hooks = {});
/// How an existing destination file should be written.
enum class CopyWriteMode {
    /// Write an exclusive temp, then replace the destination (default).
    Replace,
    /// The destination must not exist at commit. A file that appears is left alone.
    Create,
    /// Append the whole source after the existing dest bytes (MC Append).
    Append,
    /// Seek source to dest.size and continue writing (MC Reget).
    Reget,
};

/// Destination observation a remote replace must still match.
/// `mtime_ms` is Unix milliseconds. `check` is false when there is nothing to match.
struct DestExpectation {
    bool check = false;
    std::uint64_t size = 0;
    std::int64_t mtime_ms = 0;
};

/// Source times taken before a transfer. Access time is not kept.
/// Append leaves the destination modification time as now.
struct FileTimes {
    std::optional<std::int64_t> created_ns;
    std::optional<std::int64_t> modified_ns;
};

/// Read creation and modification times where the source reports them.
[[nodiscard]] Result<FileTimes> capture_times(std::string_view src);
/// Write @p times onto a local destination. A remote destination is left unchanged.
/// Fails when a local destination cannot take a time we captured.
[[nodiscard]] Result<void> apply_times(std::string_view dest, const FileTimes& times);

[[nodiscard]] Result<Receipt> copy_file(
    std::string_view src,
    std::string_view dest_file,
    ByteProgress on_progress = {},
    CancelCheck cancel = {},
    CopyWriteMode write_mode = CopyWriteMode::Replace,
    bool verify = false,
    DestExpectation expect = {});
/// Delete one file. A directory is removed only when `recursive` is set.
/// Missing path is success. The caller decides recursion; a directory stat does not.
[[nodiscard]] Result<void> remove_uri(std::string_view uri, bool recursive = false);
/// Same-volume local rename. Other pairs return an error without failing the job.
[[nodiscard]] Result<Receipt> rename_uri(std::string_view src, std::string_view dest);

struct SourceIdentity {
    bool ok = false;
    bool size_known = false;
    std::uint64_t size = 0;
    bool mtime_known = false;
    std::int64_t mtime = 0;
    std::uint64_t volume = 0;
    std::uint64_t index = 0;
    bool have_index = false;
};

[[nodiscard]] SourceIdentity source_identity(std::string_view uri);
[[nodiscard]] bool same_source(const SourceIdentity& before, const SourceIdentity& after);

} // namespace pm::vfs::ops
