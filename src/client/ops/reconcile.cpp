#include <pm/vfs/ops/reconcile.hpp>

#include <pm/vfs/time.hpp>

namespace pm::vfs::ops {
namespace {

SyncDecision deferred() {
    SyncDecision out;
    out.action = Action::Deferred;
    return out;
}

SyncDecision conflict() {
    SyncDecision out;
    out.action = Action::Conflict;
    return out;
}

SyncDecision both_modified(const Observation* a, const Observation* b, const SyncPolicy& policy) {
    if (!a || !b)
        return conflict();
    if (a->kind != b->kind || a->kind == EntryKind::Other)
        return conflict();
    const Comparison now = compare(*a, *b);
    if (now == Comparison::Unknown)
        return deferred();
    if (now == Comparison::Same) {
        SyncDecision out;
        if (a->kind == EntryKind::Directory || !policy.verify) {
            out.action = a->kind == EntryKind::Directory ? Action::Record : Action::Conflict;
        } else {
            out.action = Action::Deferred;
            out.content_check = true;
        }
        return out;
    }
    if (policy.conflict_newer && a->kind == EntryKind::File && a->mtime_known && b->mtime_known &&
        a->mtime != b->mtime) {
        SyncDecision out;
        out.action = a->mtime > b->mtime ? Action::CopyToB : Action::CopyToA;
        out.preserve_loser = true;
        return out;
    }
    return conflict();
}

SyncDecision from_changes(Change change_a,
                      Change change_b,
                      const Observation* live_a,
                      const Observation* live_b,
                      const SyncPolicy& policy) {
    if (change_a == Change::Unknown || change_b == Change::Unknown)
        return deferred();
    if (live_a && live_b && live_a->kind != live_b->kind)
        return conflict();
    if (change_a == Change::Unchanged && change_b == Change::Unchanged) {
        SyncDecision out;
        out.action = Action::None;
        return out;
    }
    if (change_a == Change::Modified && change_b == Change::Unchanged) {
        if (live_a && live_a->kind == EntryKind::Link)
            return deferred();
        SyncDecision out;
        out.action = Action::CopyToB;
        return out;
    }
    if (change_a == Change::Unchanged && change_b == Change::Modified) {
        if (live_b && live_b->kind == EntryKind::Link)
            return deferred();
        SyncDecision out;
        out.action = Action::CopyToA;
        return out;
    }
    if (change_a == Change::Deleted && change_b == Change::Deleted) {
        SyncDecision out;
        out.action = Action::Forget;
        return out;
    }
    if ((change_a == Change::Deleted && change_b == Change::Modified) ||
        (change_a == Change::Modified && change_b == Change::Deleted))
        return conflict();
    if (change_a == Change::Deleted && change_b == Change::Unchanged) {
        SyncDecision out;
        out.action = policy.allow_delete ? Action::DeleteB : Action::Deferred;
        return out;
    }
    if (change_a == Change::Unchanged && change_b == Change::Deleted) {
        SyncDecision out;
        out.action = policy.allow_delete ? Action::DeleteA : Action::Deferred;
        return out;
    }
    if (change_a == Change::Modified && change_b == Change::Modified)
        return both_modified(live_a, live_b, policy);
    return deferred();
}

SyncDecision fresh_pair(Presence presence_a,
                    const Observation* live_a,
                    Presence presence_b,
                    const Observation* live_b,
                    const SyncPolicy& policy) {
    if (presence_a == Presence::Unknown || presence_b == Presence::Unknown)
        return deferred();
    if (presence_a == Presence::Absent && presence_b == Presence::Absent) {
        SyncDecision out;
        out.action = Action::None;
        return out;
    }
    if (presence_a == Presence::Present && presence_b == Presence::Absent) {
        if (!live_a || live_a->kind == EntryKind::Other || live_a->kind == EntryKind::Link)
            return deferred();
        SyncDecision out;
        out.action = Action::CopyToB;
        return out;
    }
    if (presence_a == Presence::Absent && presence_b == Presence::Present) {
        if (!live_b || live_b->kind == EntryKind::Other || live_b->kind == EntryKind::Link)
            return deferred();
        SyncDecision out;
        out.action = Action::CopyToA;
        return out;
    }
    if (!live_a || !live_b)
        return deferred();
    if (live_a->kind != live_b->kind || live_a->kind == EntryKind::Other)
        return live_a->kind == EntryKind::Other || live_b->kind == EntryKind::Other ? deferred()
                                                                                    : conflict();
    if (live_a->kind == EntryKind::Directory) {
        SyncDecision out;
        out.action = Action::Record;
        return out;
    }
    if (live_a->kind != EntryKind::File)
        return deferred();
    if (live_a->size_known != live_b->size_known)
        return deferred();
    if (live_a->size_known && live_a->size != live_b->size)
        return conflict();
    if (!live_a->size_known)
        return deferred();
    const Comparison replicas = compare_replicas(*live_a, *live_b);
    if (replicas == Comparison::Different)
        return conflict();
    if (replicas == Comparison::Unknown) {
        if (live_a->size_known && live_b->size_known && live_a->size == live_b->size) {
            SyncDecision out;
            out.action = Action::Deferred;
            out.content_check = true;
            return out;
        }
        return deferred();
    }
    if (policy.verify) {
        SyncDecision out;
        out.action = Action::Deferred;
        out.content_check = true;
        return out;
    }
    SyncDecision out;
    out.action = Action::Record;
    out.assumed_equal = true;
    return out;
}

} // namespace

Comparison compare_observation(const Observation& left, const Observation& right) {
    if (left.kind != right.kind)
        return Comparison::Different;
    if (left.kind == EntryKind::Directory)
        return Comparison::Same;
    if (left.kind != EntryKind::File)
        return Comparison::Unknown;
    bool comparable = false;
    if (left.size_known && right.size_known) {
        comparable = true;
        if (left.size != right.size)
            return Comparison::Different;
    } else if (left.size_known != right.size_known && left.kind == EntryKind::File) {
        return Comparison::Unknown;
    }
    if (!(left.mtime_known && right.mtime_known))
        return Comparison::Unknown;
    if (left.mtime != right.mtime)
        return Comparison::Different;
    return comparable ? Comparison::Same : Comparison::Unknown;
}

Comparison compare_replicas(const Observation& left, const Observation& right) {
    if (left.kind != right.kind)
        return Comparison::Different;
    if (left.kind == EntryKind::Directory)
        return Comparison::Same;
    if (left.kind != EntryKind::File)
        return Comparison::Unknown;
    if (!left.size_known || !right.size_known)
        return Comparison::Unknown;
    if (left.size != right.size)
        return Comparison::Different;
    pm::vfs::time::Timestamp a;
    a.unix_ns = left.mtime;
    a.resolution_ns = left.resolution_ns;
    a.known = left.mtime_known;
    pm::vfs::time::Timestamp b;
    b.unix_ns = right.mtime;
    b.resolution_ns = right.resolution_ns;
    b.known = right.mtime_known;
    if (pm::vfs::time::timestamps_compatible(a, b))
        return Comparison::Same;
    return Comparison::Unknown;
}

Comparison compare(const Observation& left, const Observation& right) {
    return compare_observation(left, right);
}

Change classify(Presence presence, const Observation* live, const Observation* archived) {
    if (presence == Presence::Unknown || !archived)
        return Change::Unknown;
    if (presence == Presence::Absent)
        return Change::Deleted;
    if (!live)
        return Change::Unknown;
    switch (compare_observation(*live, *archived)) {
    case Comparison::Same:
        return Change::Unchanged;
    case Comparison::Different:
        return Change::Modified;
    case Comparison::Unknown:
        return Change::Unknown;
    }
    return Change::Unknown;
}

SyncDecision reconcile(Presence presence_a,
                   const Observation* live_a,
                   Presence presence_b,
                   const Observation* live_b,
                   const ArchiveEntry* previous,
                   const SyncPolicy& policy) {
    if (!policy.scans_ok)
        return deferred();
    if (!previous)
        return fresh_pair(presence_a, live_a, presence_b, live_b, policy);
    const Change change_a = classify(presence_a, live_a, &previous->a);
    const Change change_b = classify(presence_b, live_b, &previous->b);
    return from_changes(change_a, change_b, live_a, live_b, policy);
}

void apply_delete_cap(std::vector<SyncDecision>& plan, int max_delete) {
    if (max_delete < 0)
        max_delete = 0;
    int deletes = 0;
    for (const SyncDecision& item : plan) {
        if (item.action == Action::DeleteA || item.action == Action::DeleteB)
            ++deletes;
    }
    if (deletes <= max_delete)
        return;
    for (SyncDecision& item : plan) {
        if (item.action == Action::DeleteA || item.action == Action::DeleteB)
            item.action = Action::Deferred;
    }
}

bool reconcile_self_test(std::string& err) {
    if (!pm::vfs::time::self_test(err))
        return false;
    const auto file = [](std::uint64_t size, std::int64_t mtime) {
        return Observation{size, mtime, true, true, EntryKind::File};
    };
    const auto check = [&](const SyncDecision& got, Action want, const char* name) {
        if (got.action == want)
            return true;
        err = name;
        return false;
    };

    SyncPolicy policy;
    const Observation only = file(4, 10);
    if (!check(reconcile(Presence::Present, &only, Presence::Absent, nullptr, nullptr, policy),
               Action::CopyToB, "new file on A is copied to B"))
        return false;
    if (!check(reconcile(Presence::Absent, nullptr, Presence::Present, &only, nullptr, policy),
               Action::CopyToA, "new file on B is copied to A"))
        return false;

    const Observation same = file(4, 10);
    SyncDecision recorded =
        reconcile(Presence::Present, &same, Presence::Present, &same, nullptr, policy);
    if (!check(recorded, Action::Record, "matching new files are recorded"))
        return false;
    if (!recorded.assumed_equal) {
        err = "matching new files are assumed equal until bytes are read";
        return false;
    }

    const Observation other = file(9, 10);
    if (!check(reconcile(Presence::Present, &same, Presence::Present, &other, nullptr, policy),
               Action::Conflict, "different new files conflict"))
        return false;

    const Observation shifted = file(4, 99);
    const SyncDecision read_first =
        reconcile(Presence::Present, &same, Presence::Present, &shifted, nullptr, policy);
    if (!read_first.content_check || read_first.action != Action::Deferred) {
        err = "same size and a different time is read before it is a conflict";
        return false;
    }
    Observation fine = file(4, 5'123'456'789LL);
    fine.resolution_ns = 1;
    Observation coarse = file(4, 5'123'000'000LL);
    coarse.resolution_ns = 1'000'000;
    const SyncDecision rounded =
        reconcile(Presence::Present, &fine, Presence::Present, &coarse, nullptr, policy);
    if (rounded.action != Action::Record || !rounded.assumed_equal) {
        err = "times that match at the coarser precision are recorded";
        return false;
    }

    Observation dir{0, 10, false, true, EntryKind::Directory};
    if (!check(reconcile(Presence::Present, &dir, Presence::Absent, nullptr, nullptr, policy),
               Action::CopyToB, "a new directory is created on the other side"))
        return false;
    if (!check(reconcile(Presence::Present, &only, Presence::Present, &dir, nullptr, policy),
               Action::Conflict, "a file and a directory conflict"))
        return false;

    Observation link{0, 10, false, true, EntryKind::Link};
    if (!check(reconcile(Presence::Present, &link, Presence::Present, &only, nullptr, policy),
               Action::Conflict, "a link and a file conflict"))
        return false;

    if (!check(reconcile(Presence::Unknown, nullptr, Presence::Present, &only, nullptr, policy),
               Action::Deferred, "unknown absence is not a missing file"))
        return false;
    policy.scans_ok = false;
    if (!check(reconcile(Presence::Present, &only, Presence::Absent, nullptr, nullptr, policy),
               Action::Deferred, "a failed scan plans nothing"))
        return false;
    policy.scans_ok = true;

    ArchiveEntry prior;
    prior.a = file(4, 10);
    prior.b = file(4, 30);
    const Observation live_a = prior.a;
    const Observation live_b = prior.b;
    if (!check(reconcile(Presence::Present, &live_a, Presence::Present, &live_b, &prior, policy),
               Action::None, "a newer mtime that still matches its archive is unchanged"))
        return false;

    const Observation edited = file(4, 40);
    if (classify(Presence::Present, &edited, &prior.b) != Change::Modified) {
        err = "a changed mtime with the same size is a modification";
        return false;
    }
    if (!check(reconcile(Presence::Present, &live_a, Presence::Present, &edited, &prior, policy),
               Action::CopyToA, "a one-sided edit is copied"))
        return false;

    const Observation edited_a = file(8, 11);
    if (!check(reconcile(Presence::Present, &edited_a, Presence::Present, &edited, &prior, policy),
               Action::Conflict, "both sides edited is a conflict"))
        return false;

    const Observation twin = file(4, 50);
    ArchiveEntry twins;
    twins.a = file(4, 10);
    twins.b = file(4, 20);
    SyncDecision hidden =
        reconcile(Presence::Present, &twin, Presence::Present, &twin, &twins, policy);
    if (!check(hidden, Action::Conflict, "equal metadata after both changed is not agreement"))
        return false;
    policy.verify = true;
    hidden = reconcile(Presence::Present, &twin, Presence::Present, &twin, &twins, policy);
    if (!hidden.content_check) {
        err = "equal metadata after both changed asks for a byte compare";
        return false;
    }
    policy.verify = false;

    policy.conflict_newer = true;
    const Observation newer = file(8, 90);
    const Observation older = file(3, 12);
    SyncDecision picked =
        reconcile(Presence::Present, &newer, Presence::Present, &older, &prior, policy);
    if (!check(picked, Action::CopyToB, "newer mtime wins only when both sides changed"))
        return false;
    if (!picked.preserve_loser) {
        err = "the losing copy is kept";
        return false;
    }
    const Observation tied_a = file(8, 15);
    const Observation tied_b = file(3, 15);
    if (!check(reconcile(Presence::Present, &tied_a, Presence::Present, &tied_b, &prior, policy),
               Action::Conflict, "equal mtimes stay a conflict"))
        return false;
    policy.conflict_newer = false;

    if (!check(reconcile(Presence::Absent, nullptr, Presence::Present, &live_b, &prior, policy),
               Action::Deferred, "a delete stays pending until deletes are enabled"))
        return false;
    if (reconcile(Presence::Absent, nullptr, Presence::Present, &live_b, &prior, policy).action ==
        Action::CopyToA) {
        err = "a pending delete is not copied back";
        return false;
    }
    policy.allow_delete = true;
    if (!check(reconcile(Presence::Absent, nullptr, Presence::Present, &live_b, &prior, policy),
               Action::DeleteB, "an unchanged survivor is deleted only when deletes are enabled"))
        return false;
    if (!check(reconcile(Presence::Absent, nullptr, Presence::Present, &edited, &prior, policy),
               Action::Conflict, "delete versus modify keeps the modified file"))
        return false;
    policy.conflict_newer = true;
    if (!check(reconcile(Presence::Absent, nullptr, Presence::Present, &edited, &prior, policy),
               Action::Conflict, "newer does not resolve delete versus modify"))
        return false;
    policy.conflict_newer = false;
    if (!check(reconcile(Presence::Absent, nullptr, Presence::Absent, nullptr, &prior, policy),
               Action::Forget, "a path gone from both sides drops the archive entry"))
        return false;

    policy.allow_delete = true;
    SyncDecision copy_one =
        reconcile(Presence::Present, &edited_a, Presence::Present, &live_b, &prior, policy);
    SyncDecision drop_b =
        reconcile(Presence::Present, &live_a, Presence::Absent, nullptr, &prior, policy);
    SyncDecision drop_a =
        reconcile(Presence::Absent, nullptr, Presence::Present, &live_b, &prior, policy);
    std::vector<SyncDecision> plan{copy_one, drop_b, drop_a};
    apply_delete_cap(plan, 1);
    if (plan[0].action != Action::CopyToB || plan[1].action != Action::Deferred ||
        plan[2].action != Action::Deferred) {
        err = "a delete cap keeps the copies and drops every delete";
        return false;
    }
    plan = {drop_a};
    apply_delete_cap(plan, 0);
    if (plan[0].action != Action::Deferred) {
        err = "the default delete cap allows no deletes";
        return false;
    }
    Observation left_dir{0, 10, false, true, EntryKind::Directory};
    Observation right_dir{0, 99, false, true, EntryKind::Directory};
    policy.verify = true;
    const SyncDecision dirs =
        reconcile(Presence::Present, &left_dir, Presence::Present, &right_dir, nullptr, policy);
    if (dirs.action != Action::Record || dirs.content_check) {
        err = "directories are not compared by time or bytes";
        return false;
    }
    policy.verify = false;
    Observation one_link{0, 10, false, true, EntryKind::Link};
    if (!check(reconcile(Presence::Present, &one_link, Presence::Absent, nullptr, nullptr, policy),
               Action::Deferred, "a link is not copied"))
        return false;
    return true;
}

} // namespace pm::vfs::ops
