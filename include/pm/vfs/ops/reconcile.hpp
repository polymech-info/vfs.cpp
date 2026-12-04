#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace pm::vfs::ops {

enum class EntryKind { File, Directory, Link, Other };
enum class Comparison { Same, Different, Unknown };
enum class Change { Unchanged, Modified, Deleted, Unknown };
enum class Presence { Present, Absent, Unknown };

enum class Action {
    None,
    Record,
    CopyToA,
    CopyToB,
    DeleteA,
    DeleteB,
    Forget,
    Conflict,
    Deferred
};

struct Observation {
    std::uint64_t size = 0;
    std::int64_t mtime = 0;
    bool size_known = false;
    bool mtime_known = false;
    EntryKind kind = EntryKind::Other;
};

struct ArchiveEntry {
    Observation a;
    Observation b;
};

struct SyncPolicy {
    bool allow_delete = false;
    bool conflict_newer = false;
    bool verify = false;
    bool scans_ok = true;
};

struct SyncDecision {
    Action action = Action::None;
    bool preserve_loser = false;
    bool content_check = false;
    bool assumed_equal = false;
};

Comparison compare(const Observation& left, const Observation& right);

Change classify(Presence presence, const Observation* live, const Observation* archived);

SyncDecision reconcile(Presence presence_a,
                   const Observation* live_a,
                   Presence presence_b,
                   const Observation* live_b,
                   const ArchiveEntry* previous,
                   const SyncPolicy& policy);

void apply_delete_cap(std::vector<SyncDecision>& plan, int max_delete);

bool reconcile_self_test(std::string& err);

} // namespace pm::vfs::ops
