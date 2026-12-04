#pragma once

#include "fs/mask.hpp"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace pm::vfs::ops {

enum class Op { Copy, Move, Delete, Mkdir, Touch, Compress };

enum class ConflictMode { Auto, Manual };

enum class ConflictStrategy {
    Error,
    Overwrite,
    Skip,
    Rename,
    IfNewer,
    /// Keep dest bytes and append the full source (MC Append).
    Append,
    /// Keep dest bytes and continue from dest.size (MC Reget; requires src > dest).
    Reget,
};

/// Why the queue paused. `Exists` is overwrite; the rest are skip/retry.
enum class Issue {
    None,
    Exists,
    AccessDenied,
    NotFound,
    NoSpace,
    Failed,
    Busy,
    PathTooLong,
    PathInvalid,
};

[[nodiscard]] inline unsigned issue_bit(Issue issue) noexcept
{
    return 1u << static_cast<unsigned>(issue);
}

[[nodiscard]] inline bool is_skippable(Issue issue) noexcept
{
    return issue == Issue::AccessDenied
        || issue == Issue::NotFound
        || issue == Issue::NoSpace
        || issue == Issue::Failed
        || issue == Issue::Busy
        || issue == Issue::PathTooLong
        || issue == Issue::PathInvalid;
}

enum class Decision {
    Overwrite,
    OverwriteAll,
    Skip,
    SkipAll,
    Retry,
    Rename,
    IfNewer,
    IfNewerAll,
    Append,
    Reget,
    Cancel,
    Error,
};

enum class IoAction { Skip, Retry, Stop };

enum class NodeStatus { Ok, Skipped, Failed, Cancelled };

/// One walked file/dir outcome. `extra` is the VFS bag (etag, ftp code, …).
struct NodeReport {
    NodeStatus status = NodeStatus::Ok;
    std::string src;
    std::string dst;
    Issue err = Issue::None;
    std::string user;
    std::map<std::string, std::string> extra;
};

struct TransferTotals {
    std::int64_t start = 0;
    std::int64_t end = 0;
    std::string user;
};

struct FilterSpec {
    std::vector<std::string> include;
    std::vector<std::string> exclude;
    /// `.gitignore` by default. `Ignore` reads `.ignore`. `None` skips that one file.
    pm::filters::MaskKind mask = pm::filters::MaskKind::Gitignore;
    /// Delete flips the mask: ignored paths are the ones removed.
    bool mask_inverse = false;
    /// Extra project ignore files. Same pattern syntax as `.gitignore`.
    bool use_npmignore = false;
    bool use_dockerignore = false;
    bool use_dotignore = false;
    /// Skip `.git` / `.svn` / `.hg` trees (default). Independent of mask —
    /// `.gitignore` does not ignore `.git` itself. Set false / CLI `--include-vcs`
    /// to copy VCS metadata.
    bool skip_vcs = true;
    /// Ordered overrides. A later matching rule wins over project ignores.
    struct Rule {
        bool enabled = true;
        bool include = false;
        std::string pattern;
    };
    std::vector<Rule> rules;
};

enum class State {
    Queued,
    Running,
    Paused,
    PausedForConflict,
    Done,
    Failed,
    Cancelled,
};

[[nodiscard]] inline bool is_terminal(State state) noexcept
{
    return state == State::Done
        || state == State::Failed
        || state == State::Cancelled;
}

[[nodiscard]] inline bool is_active(State state) noexcept
{
    return state == State::Queued
        || state == State::Running
        || state == State::Paused
        || state == State::PausedForConflict;
}

struct Conflict {
    Issue issue = Issue::Exists;
    std::string source;
    std::string destination;
    std::string suggested;
    std::string detail;
    /// Sizes for Exists conflicts so the UI can offer Append / Reget.
    std::uint64_t source_size = 0;
    std::uint64_t destination_size = 0;
    bool destination_is_dir = false;
};

struct Progress {
    std::uint64_t files_done = 0;
    std::uint64_t files_skipped = 0;
    std::uint64_t files_total = 0;
    std::uint64_t bytes = 0;
    std::uint64_t file_bytes = 0;
    std::uint64_t file_bytes_total = 0;
    std::string file_name;
    /// True while the tree is being listed, before any file is copied or deleted.
    bool collecting = false;
    /// Paths visited during collection. The total is unknown until the walk ends.
    std::uint64_t files_seen = 0;
    /// Full path currently being listed or transferred. Empty keeps the dest column.
    std::string current_path;
    /// connecting, scanning, comparing, transferring, checkpointing, or complete.
    std::string phase;
};

/// Dialog options for a copy/move/delete batch. Speed and attribute flags are
/// stored with the job; skip and wait are applied by the queue.
struct TransferPolicy {
    bool wait_for_others = false;
    bool skip_errors = false;
    /// Read both files and compare every byte. Off keeps the size check.
    bool verify_dest = false;
    bool limit_speed = false;
    int speed_mb_s = 1;
    bool preserve_attributes = false;
    bool preserve_times = false;
    bool preserve_archive_encrypted = false;
};

struct EnqueueOptions {
    Op op = Op::Copy;
    ConflictMode mode = ConflictMode::Manual;
    ConflictStrategy strategy = ConflictStrategy::Error;
    FilterSpec filter;
    TransferPolicy policy;
    std::string user;
    /// Delete only: true = permanent unlink (default, CLI / script-safe).
    /// false = Windows Recycle Bin for local paths (file-panel dialog default).
    bool permanent = true;
    /// A directory source's children land in dest. A file source still uses its name.
    bool into_dest = false;
    /// Write the task under config_dir/vfs so a later launch can resume it.
    /// False keeps the task in this process only.
    bool persist = true;
    /// True stores the task in vfs/sync. False stores it in vfs/op.
    bool sync_task = false;
};

struct Job {
    std::uint64_t id = 0;
    /// Shared by every source from one drop/paste so Overwrite all / Skip all
    /// still apply while each source is its own queue row.
    std::uint64_t batch = 0;
    Op op = Op::Copy;
    ConflictMode mode = ConflictMode::Manual;
    ConflictStrategy strategy = ConflictStrategy::Error;
    FilterSpec filter;
    TransferPolicy policy;
    std::string user;
    /// See EnqueueOptions::permanent.
    bool permanent = true;
    /// See EnqueueOptions::into_dest.
    bool into_dest = false;
    /// See EnqueueOptions::persist.
    bool persist = true;
    /// See EnqueueOptions::sync_task.
    bool sync_task = false;
    /// Sources whose copy, and move deletion, already finished. A resumed
    /// task skips these and continues with the rest.
    std::vector<std::string> done_src;
    /// Skip-all bits, one per `Issue` (Busy vs AccessDenied vs PathInvalid…).
    std::uint32_t skip_issue_mask = 0;
    bool pause_requested = false;
    std::vector<std::string> src;
    std::string dest;
    State state = State::Queued;
    Progress progress;
    Conflict conflict;
    std::string error;
    std::vector<NodeReport> nodes;
};

[[nodiscard]] inline const char* op_label(Op op) noexcept
{
    switch (op) {
    case Op::Copy:
        return "Copy";
    case Op::Move:
        return "Move";
    case Op::Delete:
        return "Delete";
    case Op::Mkdir:
        return "Mkdir";
    case Op::Touch:
        return "Touch";
    case Op::Compress:
        return "Compress";
    }
    return "Copy";
}

[[nodiscard]] inline const char* issue_label(Issue issue) noexcept
{
    switch (issue) {
    case Issue::Exists:
        return "exists";
    case Issue::AccessDenied:
        return "access denied";
    case Issue::NotFound:
        return "not found";
    case Issue::NoSpace:
        return "no space";
    case Issue::Failed:
        return "failed";
    case Issue::Busy:
        return "busy";
    case Issue::PathTooLong:
        return "path too long";
    case Issue::PathInvalid:
        return "invalid path";
    case Issue::None:
        break;
    }
    return "error";
}

[[nodiscard]] inline const char* issue_code(Issue issue) noexcept
{
    switch (issue) {
    case Issue::Exists:
        return "exists";
    case Issue::AccessDenied:
        return "access_denied";
    case Issue::NotFound:
        return "not_found";
    case Issue::NoSpace:
        return "no_space";
    case Issue::Failed:
        return "failed";
    case Issue::Busy:
        return "busy";
    case Issue::PathTooLong:
        return "path_too_long";
    case Issue::PathInvalid:
        return "path_invalid";
    case Issue::None:
        break;
    }
    return "";
}

[[nodiscard]] inline const char* node_status_label(NodeStatus status) noexcept
{
    switch (status) {
    case NodeStatus::Ok:
        return "ok";
    case NodeStatus::Skipped:
        return "skipped";
    case NodeStatus::Failed:
        return "failed";
    case NodeStatus::Cancelled:
        return "cancelled";
    }
    return "failed";
}

} // namespace pm::vfs::ops
