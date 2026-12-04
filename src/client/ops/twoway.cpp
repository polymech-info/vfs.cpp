#include <pm/vfs/ops/twoway.hpp>

#include "fs/path_sanitizer.hpp"
#include "settings/settings_store.hpp"
#include <pm/vfs/ops/copy.hpp>
#include <pm/vfs/ops/queue.hpp>
#include <pm/vfs/ops/result.hpp>
#include <pm/vfs/ops/pair_archive.hpp>
#include <pm/vfs/ops/reconcile.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <exception>
#include <fstream>
#include <thread>
#include <map>
#include <nlohmann/json.hpp>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace pm::vfs::ops {
namespace {

struct Node {
    Observation observation;
    std::filesystem::path path;
};

using Tree = std::map<std::string, Node>;

bool is_link(const std::filesystem::path& path, const std::filesystem::file_status& status)
{
    if (std::filesystem::is_symlink(status))
        return true;
#if defined(_WIN32)
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
    (void)path;
    return false;
#endif
}

struct Planned {
    std::string rel;
    SyncDecision decision;
    bool have_a = false;
    bool have_b = false;
    Observation a;
    Observation b;
    bool delete_pending = false;
};

bool vcs_name(std::string_view name)
{
    if (name.size() < 3 || name.front() != '.')
        return false;
    std::string lower(name);
    for (char& ch : lower) {
        if (ch >= 'A' && ch <= 'Z')
            ch = static_cast<char>(ch - 'A' + 'a');
    }
    return lower == ".git" || lower == ".svn" || lower == ".hg";
}

bool vcs_path(const std::string& rel, const FilterSpec& filter)
{
    if (!filter.skip_vcs)
        return false;
    std::size_t start = 0;
    while (start < rel.size()) {
        const std::size_t slash = rel.find('/', start);
        const std::string part = rel.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
        if (vcs_name(part))
            return true;
        if (slash == std::string::npos)
            break;
        start = slash + 1;
    }
    return false;
}

bool outside_scope(const std::string& rel, bool is_directory, const FilterSpec& filter)
{
    if (vcs_path(rel, filter))
        return true;
    return !filter_choice(rel, is_directory, filter).take;
}

std::filesystem::path from_utf8(std::string_view text)
{
    return media::path::path_from_utf8(text);
}

std::string to_generic(const std::filesystem::path& path)
{
    return media::path::path_to_generic_utf8(path);
}

bool prepare_root(std::string_view spec, std::filesystem::path& out, std::string& err)
{
    if (spec.empty()) {
        err = "two-way sync takes two folders";
        return false;
    }
    if (spec.find("://") != std::string_view::npos) {
        err = "two-way sync of this location is not available yet";
        return false;
    }
    std::error_code ec;
    out = std::filesystem::absolute(from_utf8(spec), ec);
    if (ec) {
        err = "the folder is missing";
        return false;
    }
    out = out.lexically_normal();
    const auto status = std::filesystem::symlink_status(out, ec);
    if (ec || !std::filesystem::exists(status)) {
        err = "the folder is missing";
        return false;
    }
    if (is_link(out, status)) {
        err = "a link is not followed";
        return false;
    }
    if (!std::filesystem::is_directory(status)) {
        err = "two-way sync needs a folder";
        return false;
    }
    return true;
}

bool observe_file(const std::filesystem::path& path, const std::filesystem::file_status& status, Observation& out, std::string& err)
{
    out = {};
    std::error_code ec;
    if (std::filesystem::is_directory(status))
        out.kind = EntryKind::Directory;
    else if (std::filesystem::is_regular_file(status))
        out.kind = EntryKind::File;
    else {
        out.kind = EntryKind::Other;
        return true;
    }
    const auto stamp = std::filesystem::last_write_time(path, ec);
    if (!ec) {
        out.mtime_known = true;
        out.mtime = static_cast<std::int64_t>(stamp.time_since_epoch().count());
    }
    if (out.kind == EntryKind::File) {
        const auto size = std::filesystem::file_size(path, ec);
        if (ec) {
            err = "the scan did not finish";
            return false;
        }
        out.size_known = true;
        out.size = static_cast<std::uint64_t>(size);
    }
    return true;
}

std::filesystem::path path_identity(const std::filesystem::path& path)
{
    std::error_code ec;
    const std::filesystem::path canon = std::filesystem::weakly_canonical(path, ec);
    if (!ec)
        return canon;
    std::error_code abs_ec;
    std::filesystem::path abs = std::filesystem::absolute(path, abs_ec);
    if (abs_ec)
        abs = path;
    return abs.lexically_normal();
}

bool directory_contains(const std::filesystem::path& parent, const std::filesystem::path& child)
{
    const std::filesystem::path a = path_identity(parent);
    const std::filesystem::path b = path_identity(child);
    if (a == b)
        return true;
    const std::filesystem::path rel = b.lexically_relative(a);
    const std::string text = rel.generic_string();
    return !text.empty() && text != "." && text != ".." && text.rfind("../", 0) != 0;
}

bool roots_overlap(const std::filesystem::path& left, const std::filesystem::path& right, std::string& err)
{
    if (path_identity(left) == path_identity(right)) {
        err = "the folders are the same";
        return true;
    }
    if (directory_contains(left, right) || directory_contains(right, left)) {
        err = "one folder is inside the other";
        return true;
    }
    return false;
}

int checkpoint_stop_after()
{
    const char* text = std::getenv("TANIT_VFS_SYNC_STOP_AFTER");
    if (text == nullptr || *text == '\0')
        return 0;
    int value = 0;
    for (const char* cursor = text; *cursor != '\0'; ++cursor) {
        if (*cursor < '0' || *cursor > '9')
            return 0;
        value = value * 10 + (*cursor - '0');
        if (value > 100000)
            return 0;
    }
    return value;
}

bool crosses_link(const std::filesystem::path& root, const std::filesystem::path& dest)
{
    std::filesystem::path cur = root;
    const std::filesystem::path rel = dest.lexically_relative(root);
    for (const std::filesystem::path& part : rel) {
        if (part.empty() || part == ".")
            continue;
        cur /= part;
        std::error_code ec;
        const auto status = std::filesystem::symlink_status(cur, ec);
        if (ec || !std::filesystem::exists(status))
            return false;
        if (is_link(cur, status))
            return true;
    }
    return false;
}

void publish_progress(bool collecting, std::uint64_t seen, std::uint64_t done,
                      std::uint64_t skipped, std::uint64_t total, const std::filesystem::path& path)
{
    Progress progress;
    progress.collecting = collecting;
    progress.files_seen = seen;
    progress.files_done = done;
    progress.files_skipped = skipped;
    progress.files_total = total;
    progress.current_path = to_generic(path);
    progress.file_name = to_generic(path.filename());
    Queue::instance().report(progress);
}

bool scan_tree(const std::filesystem::path& root, const FilterSpec& filter, Tree& out,
               std::uint64_t& seen, std::string& err)
{
    const auto walk = [&](auto&& self, const std::filesystem::path& dir, int depth) -> bool {
        if (depth > 64) {
            err = "the folder is nested too deep";
            return false;
        }
        std::error_code ec;
        std::filesystem::directory_iterator it(dir, ec);
        if (ec) {
            err = "the scan did not finish";
            return false;
        }
        const std::filesystem::directory_iterator end;
        while (it != end) {
            if (Queue::external_cancel().load()) {
                err = "stopped";
                return false;
            }
            const auto path = it->path();
            const auto status = it->symlink_status(ec);
            if (ec) {
                err = "the scan did not finish";
                return false;
            }
            bool descend = false;
            const std::string rel = to_generic(path.lexically_relative(root));
            if (!rel.empty() && rel != ".") {
                const bool link = is_link(path, status);
                const bool directory = !link && std::filesystem::is_directory(status);
                if (link) {
                    if (!outside_scope(rel, false, filter)) {
                        Node node;
                        node.path = path;
                        node.observation.kind = EntryKind::Link;
                        out.emplace(rel, std::move(node));
                    }
                } else if (!outside_scope(rel, directory, filter)) {
                    Node node;
                    node.path = path;
                    if (!observe_file(path, status, node.observation, err))
                        return false;
                    if (node.observation.kind != EntryKind::Other)
                        out.emplace(rel, std::move(node));
                    const FilterChoice choice = filter_choice(rel, directory, filter);
                    descend = directory && choice.descend;
                } else if (directory && filter_choice(rel, true, filter).descend) {
                    descend = true;
                }
                ++seen;
                publish_progress(true, seen, 0, 0, 0, path);
            }
            if (descend && !self(self, path, depth + 1))
                return false;
            it.increment(ec);
            if (ec) {
                err = "the scan did not finish";
                return false;
            }
        }
        return true;
    };
    return walk(walk, root, 0);
}

Observation from_side(const media::fs::JournalSide& side)
{
    Observation out;
    out.size = side.size;
    out.size_known = side.size_known;
    out.mtime = side.mtime;
    out.mtime_known = side.mtime_known;
    switch (side.kind) {
    case 1:
        out.kind = EntryKind::Directory;
        break;
    case 2:
        out.kind = EntryKind::Link;
        break;
    case 3:
        out.kind = EntryKind::Other;
        break;
    default:
        out.kind = EntryKind::File;
        break;
    }
    return out;
}

media::fs::JournalSide to_side(const Observation& observation)
{
    media::fs::JournalSide side;
    side.size = observation.size;
    side.size_known = observation.size_known;
    side.mtime = observation.mtime;
    side.mtime_known = observation.mtime_known;
    switch (observation.kind) {
    case EntryKind::Directory:
        side.kind = 1;
        break;
    case EntryKind::Link:
        side.kind = 2;
        break;
    case EntryKind::Other:
        side.kind = 3;
        break;
    default:
        side.kind = 0;
        break;
    }
    return side;
}

bool same_bytes(const std::filesystem::path& left, const std::filesystem::path& right)
{
    std::ifstream a(left, std::ios::binary);
    std::ifstream b(right, std::ios::binary);
    if (!a || !b)
        return false;
    char abuf[8192];
    char bbuf[8192];
    for (;;) {
        a.read(abuf, sizeof abuf);
        b.read(bbuf, sizeof bbuf);
        const auto count = a.gcount();
        if (count != b.gcount() || a.bad() || b.bad())
            return false;
        if (count > 0 && std::memcmp(abuf, bbuf, static_cast<std::size_t>(count)) != 0)
            return false;
        if (a.eof() || b.eof())
            return a.eof() && b.eof();
        if (!a || !b)
            return false;
    }
}

bool hold_for_test(const char* phase, const std::string& pair_id, std::string& err)
{
    const char* hold = std::getenv("TANIT_VFS_SYNC_HOLD");
    if (hold == nullptr || std::string(hold) != phase)
        return true;
    const char* release = std::getenv("TANIT_VFS_SYNC_RELEASE");
    const char* note = std::getenv("TANIT_VFS_SYNC_HOLD_FILE");
    if (release == nullptr || *release == '\0' || note == nullptr || *note == '\0') {
        err = "the test hold is missing its files";
        return false;
    }
#if defined(_WIN32)
    const auto pid = static_cast<std::uint64_t>(GetCurrentProcessId());
#else
    const auto pid = static_cast<std::uint64_t>(::getpid());
#endif
    const auto note_path = media::path::path_from_utf8(note);
    {
        std::ofstream out(note_path, std::ios::binary | std::ios::trunc);
        out << nlohmann::json{{"phase", phase}, {"pairId", pair_id}, {"pid", pid}}.dump();
        if (!out) {
            err = "the test hold could not be announced";
            return false;
        }
    }
    const auto release_path = media::path::path_from_utf8(release);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (std::chrono::steady_clock::now() < deadline) {
        std::error_code ec;
        if (std::filesystem::exists(release_path, ec))
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
    }
    err = "the test hold was not released";
    return false;
}

} // namespace

TwoWayReport run_two_way(TransferRequest req, bool dry_run, bool conflict_newer)
{
    TwoWayReport out;
    out.dry_run = dry_run;
    if (req.sources.size() != 1 || req.dest.empty()) {
        out.err = "two-way sync takes two folders";
        return out;
    }
    std::filesystem::path root_a;
    std::filesystem::path root_b;
    if (!prepare_root(req.sources.front(), root_a, out.err) || !prepare_root(req.dest, root_b, out.err))
        return out;

    Endpoint left{"file", "", to_generic(root_a)};
    Endpoint right{"file", "", to_generic(root_b)};
    out.pair_id = pair_id(left, right);
    if (out.pair_id.empty()) {
        out.err = "a pair id could not be made";
        return out;
    }
    if (conflict_newer) {
        out.err = "keeping the older file is not available yet";
        return out;
    }
    if (roots_overlap(root_a, root_b, out.err))
        return out;

    std::filesystem::path config_dir;
    try {
        config_dir = media::settings::get_config_dir();
    } catch (const std::exception& ex) {
        out.err = ex.what();
        return out;
    }
    if (directory_contains(root_a, config_dir) || directory_contains(root_b, config_dir)) {
        out.err = "the archive sits inside a synced folder";
        return out;
    }
    media::fs::JournalState baseline;
    const auto archive_file = config_dir / "vfs" / "sync-pairs" / out.pair_id / "archive.bin";
    PairArchive archive;
    if (!dry_run) {
        if (!archive.open(config_dir, left, right, out.err, true))
            return out;
        if (!archive.load(baseline, out.err))
            return out;
    } else if (std::filesystem::exists(archive_file)) {
        media::fs::Journal journal;
        journal.open(archive_file, out.pair_id, 1);
        if (!journal.load(baseline, out.err, false) || baseline.corrupt) {
            if (out.err.empty())
                out.err = "the pair archive is damaged";
            return out;
        }
    }

    Tree side_a;
    Tree side_b;
    std::uint64_t seen = 0;
    if (!scan_tree(root_a, req.filter, side_a, seen, out.err)
        || !scan_tree(root_b, req.filter, side_b, seen, out.err))
        return out;
    if (!hold_for_test("after_scan", out.pair_id, out.err))
        return out;

    SyncPolicy policy;
    policy.allow_delete = false;
    policy.conflict_newer = conflict_newer;
    policy.verify = req.policy.verify_dest;
    policy.scans_ok = true;

    std::map<std::string, Planned> plan;
    for (const auto& [rel, node] : side_a)
        plan.emplace(rel, Planned{});
    for (const auto& [rel, node] : side_b)
        plan.emplace(rel, Planned{});
    for (const auto& [rel, entry] : baseline.entries) {
        const Observation stored = from_side(entry.src);
        if (stored.kind == EntryKind::Link || outside_scope(rel, stored.kind == EntryKind::Directory, req.filter))
            continue;
        plan.emplace(rel, Planned{});
    }

    for (auto& [rel, item] : plan) {
        item.rel = rel;
        const auto found_a = side_a.find(rel);
        const auto found_b = side_b.find(rel);
        item.have_a = found_a != side_a.end();
        item.have_b = found_b != side_b.end();
        if (item.have_a)
            item.a = found_a->second.observation;
        if (item.have_b)
            item.b = found_b->second.observation;
        ArchiveEntry stored;
        const ArchiveEntry* previous = nullptr;
        const auto prior = baseline.entries.find(rel);
        if (prior != baseline.entries.end()) {
            const bool left_is_a = archive_left_is_a(left, right);
            stored.a = from_side(left_is_a ? prior->second.src : prior->second.dst);
            stored.b = from_side(left_is_a ? prior->second.dst : prior->second.src);
            previous = &stored;
        }
        const Presence presence_a = item.have_a ? Presence::Present : Presence::Absent;
        const Presence presence_b = item.have_b ? Presence::Present : Presence::Absent;
        item.decision = reconcile(presence_a, item.have_a ? &item.a : nullptr, presence_b,
                                  item.have_b ? &item.b : nullptr, previous, policy);
        if (item.decision.content_check && item.have_a && item.have_b && item.a.kind == EntryKind::File) {
            if (same_bytes(found_a->second.path, found_b->second.path)) {
                item.decision.action = Action::Record;
                item.decision.assumed_equal = false;
                item.decision.content_check = false;
            } else {
                item.decision.action = Action::Conflict;
            }
        }
        item.delete_pending = item.decision.action == Action::Deferred
            && ((presence_a == Presence::Absent) != (presence_b == Presence::Absent))
            && previous != nullptr;
    }

    std::uint64_t copy_total = 0;
    for (const auto& [rel, item] : plan) {
        (void)rel;
        if (item.decision.action == Action::CopyToA || item.decision.action == Action::CopyToB)
            ++copy_total;
    }
    std::uint64_t copied_n = 0;
    std::uint64_t skipped_n = 0;
    publish_progress(false, seen, 0, 0, copy_total, root_b);

    const int stop_after = dry_run ? 0 : checkpoint_stop_after();
    int since_checkpoint = 0;
    auto persist = [&](std::string& err) {
        if (dry_run)
            return true;
        ++since_checkpoint;
        const bool force = since_checkpoint >= 8;
        if (!archive.checkpoint(err, force))
            return false;
        if (force)
            since_checkpoint = 0;
        return true;
    };
    for (auto& [rel, item] : plan) {
        if (Queue::external_cancel().load()) {
            out.err = "stopped";
            return out;
        }
        switch (item.decision.action) {
        case Action::None:
            ++out.unchanged;
            break;
        case Action::Conflict:
            ++out.conflicts;
            break;
        case Action::Deferred:
            if (item.delete_pending)
                ++out.deletions_pending;
            break;
        case Action::Forget:
            if (!dry_run)
                archive.forget(rel);
            if (!persist(out.err)) {
                ++out.failed;
                if (out.err.empty())
                    out.err = "the folders changed and the archive was not saved";
                return out;
            }
            break;
        case Action::Record:
            if (!dry_run)
                archive.record(rel, to_side(item.a), to_side(item.b));
            if (!persist(out.err)) {
                ++out.failed;
                if (out.err.empty())
                    out.err = "the folders changed and the archive was not saved";
                return out;
            }
            ++out.recorded;
            break;
        case Action::CopyToA:
        case Action::CopyToB: {
            const bool to_b = item.decision.action == Action::CopyToB;
            const Node* source = nullptr;
            if (to_b && item.have_a)
                source = &side_a.at(rel);
            if (!to_b && item.have_b)
                source = &side_b.at(rel);
            if (item.decision.preserve_loser || !source || source->observation.kind == EntryKind::Link
                || source->observation.kind == EntryKind::Other) {
                ++out.conflicts;
                break;
            }
            const std::filesystem::path dest = (to_b ? root_b : root_a) / from_utf8(rel);
            const std::filesystem::path path_a = to_b ? source->path : dest;
            const std::filesystem::path path_b = to_b ? dest : source->path;
            const bool dest_was_absent = to_b ? !item.have_b : !item.have_a;
            const Observation planned_dest = to_b ? item.b : item.a;
            if (crosses_link(to_b ? root_b : root_a, dest)) {
                ++out.conflicts;
                break;
            }
            if (dry_run) {
                if (to_b)
                    ++out.copied_a_to_b;
                else
                    ++out.copied_b_to_a;
                break;
            }
            std::error_code fresh_ec;
            const auto fresh_source_status = std::filesystem::symlink_status(source->path, fresh_ec);
            Observation fresh_source;
            std::string stat_err;
            if (fresh_ec || is_link(source->path, fresh_source_status)
                || !observe_file(source->path, fresh_source_status, fresh_source, stat_err)
                || compare(fresh_source, source->observation) != Comparison::Same) {
                ++out.conflicts;
                break;
            }
            const auto dest_status = std::filesystem::symlink_status(dest, fresh_ec);
            const bool dest_exists = !fresh_ec && std::filesystem::exists(dest_status);
            if (is_link(dest, dest_status) || (dest_was_absent && dest_exists)) {
                ++out.conflicts;
                break;
            }
            if (!dest_was_absent) {
                Observation fresh_dest;
                if (fresh_ec || !dest_exists || !observe_file(dest, dest_status, fresh_dest, stat_err)
                    || compare(fresh_dest, planned_dest) != Comparison::Same) {
                    ++out.conflicts;
                    break;
                }
            }
            if (source->observation.kind == EntryKind::Directory) {
                std::error_code ec;
                std::filesystem::create_directories(dest, ec);
                if (ec) {
                    ++out.failed;
                    out.err = "the folder could not be created";
                    break;
                }
            } else {
                publish_progress(false, seen, copied_n, skipped_n, copy_total, source->path);
                const auto copied = copy_file(
                    media::path::path_to_utf8(source->path),
                    media::path::path_to_utf8(dest),
                    [&](std::uint64_t have, std::uint64_t total_bytes) {
                        Progress progress;
                        progress.files_seen = seen;
                        progress.files_done = copied_n;
                        progress.files_skipped = skipped_n;
                        progress.files_total = copy_total;
                        progress.file_bytes = have;
                        progress.file_bytes_total = total_bytes;
                        progress.current_path = to_generic(source->path);
                        progress.file_name = to_generic(source->path.filename());
                        Queue::instance().report(progress);
                    },
                    [] { return Queue::external_cancel().load(); },
                    dest_was_absent ? CopyWriteMode::Create : CopyWriteMode::Replace,
                    req.policy.verify_dest);
                if (!copied) {
                    if (issue_code(copied.error()) == Issue::Exists) {
                        ++out.conflicts;
                        ++skipped_n;
                    } else {
                        ++out.failed;
                        out.err = copied.error().message.empty() ? "the copy failed" : copied.error().message;
                    }
                    break;
                }
            }
            Observation now_a;
            Observation now_b;
            std::error_code stat_a;
            std::error_code stat_b;
            const auto status_a = std::filesystem::symlink_status(path_a, stat_a);
            const auto status_b = std::filesystem::symlink_status(path_b, stat_b);
            if (stat_a || stat_b || is_link(path_a, status_a) || is_link(path_b, status_b)
                || !observe_file(path_a, status_a, now_a, stat_err)
                || !observe_file(path_b, status_b, now_b, stat_err)) {
                ++out.conflicts;
                break;
            }
            if (source->observation.kind == EntryKind::File) {
                const Observation& copied_source = to_b ? now_a : now_b;
                const Observation& copied_dest = to_b ? now_b : now_a;
                if (compare(copied_source, source->observation) != Comparison::Same
                    || !copied_dest.size_known || copied_dest.size != source->observation.size) {
                    ++out.conflicts;
                    break;
                }
            }
            archive.record(rel, to_side(now_a), to_side(now_b));
            if (!persist(out.err)) {
                ++out.failed;
                if (out.err.empty())
                    out.err = "the folders changed and the archive was not saved";
                return out;
            }
            if (to_b)
                ++out.copied_a_to_b;
            else
                ++out.copied_b_to_a;
            ++copied_n;
            publish_progress(false, seen, copied_n, skipped_n, copy_total, dest);
            if (stop_after > 0 && out.copied_a_to_b + out.copied_b_to_a >= stop_after) {
                if (!archive.checkpoint(out.err, true)) {
                    ++out.failed;
                    out.archive_saved = false;
                    if (out.err.empty())
                        out.err = "the folders changed and the archive was not saved";
                    return out;
                }
                out.archive_saved = true;
                out.err = "stopped after a checkpoint";
                return out;
            }
            break;
        }
        case Action::DeleteA:
        case Action::DeleteB:
            ++out.deletions_pending;
            break;
        }
    }

    if (!hold_for_test("before_archive_flush", out.pair_id, out.err))
        return out;

    if (!dry_run) {
        std::string flush_err;
        if (!archive.flush(flush_err)) {
            out.archive_saved = false;
            out.err = flush_err.empty() ? "the folders changed and the archive was not saved" : flush_err;
            return out;
        }
        out.archive_saved = true;
    }
    out.ok = out.failed == 0 && out.err.empty() && out.conflicts == 0;
    return out;
}

std::string two_way_report_to_json(const TwoWayReport& report)
{
    const char* status = "complete";
    if (report.failed != 0 || !report.err.empty())
        status = "failed";
    else if (report.conflicts != 0)
        status = "conflict";
    return nlohmann::json{
        {"ok", report.ok},
        {"status", status},
        {"dryRun", report.dry_run},
        {"pairId", report.pair_id},
        {"archiveSaved", report.archive_saved},
        {"copiedAtoB", report.copied_a_to_b},
        {"copiedBtoA", report.copied_b_to_a},
        {"unchanged", report.unchanged},
        {"recorded", report.recorded},
        {"deletionsPending", report.deletions_pending},
        {"conflicts", report.conflicts},
        {"failed", report.failed},
        {"error", report.err},
    }.dump();
}

bool same_bytes_self_test(const std::filesystem::path& dir, std::string& err)
{
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        err = "the byte-compare fixture could not be created";
        return false;
    }
    const int sizes[] = {0, 1, 8191, 8192, 8193};
    for (int size : sizes) {
        const std::string bytes(static_cast<std::size_t>(size), 'a');
        const auto left = dir / ("a-" + std::to_string(size));
        const auto right = dir / ("b-" + std::to_string(size));
        std::ofstream a(left, std::ios::binary);
        std::ofstream b(right, std::ios::binary);
        a.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        b.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        a.close();
        b.close();
        if (!same_bytes(left, right)) {
            err = "identical files compared different";
            return false;
        }
    }
    const auto left = dir / "a-1";
    const auto other = dir / "c-1";
    std::ofstream changed(other, std::ios::binary);
    changed << "b";
    changed.close();
    if (same_bytes(left, other)) {
        err = "different files compared equal";
        return false;
    }
    return true;
}

} // namespace pm::vfs::ops
