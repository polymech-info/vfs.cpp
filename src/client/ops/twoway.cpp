#include <pm/vfs/ops/twoway.hpp>

#include "fs/path_sanitizer.hpp"
#include "settings/settings_store.hpp"
#include <pm/vfs/ops/copy.hpp>
#include <pm/vfs/ops/queue.hpp>
#include <pm/vfs/ops/result.hpp>
#include <pm/vfs/ops/pair_archive.hpp>
#include <pm/vfs/ops/reconcile.hpp>
#include <pm/vfs/register_builtins.hpp>
#include <pm/vfs/runtime.hpp>
#include <pm/vfs/time.hpp>
#include <pm/vfs/uri.hpp>
#include <pm/node/vfs_backend.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <ctime>
#include <exception>
#include <fstream>
#include <thread>
#include <map>
#include <vector>
#include <nlohmann/json.hpp>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace pm::vfs::ops {
namespace {

struct Node {
    Observation observation;
    std::string uri;
};

using Tree = std::map<std::string, Node>;

bool same_bytes(const std::filesystem::path& left, const std::filesystem::path& right);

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
    bool hold_onesided = false;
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

void use_backends();
bool skip_conflict_copy(std::string_view rel, const FilterSpec& filter);

bool prepare_root(std::string_view spec, std::string& uri, Endpoint& endpoint, std::string& err)
{
    if (spec.empty()) {
        err = "two-way sync takes two folders";
        return false;
    }
    const pm::vfs::Kind kind = pm::vfs::classify(spec);
    if (kind != pm::vfs::Kind::None && kind != pm::vfs::Kind::Vfs) {
        err = "two-way sync of this location is not available yet";
        return false;
    }
    if (kind == pm::vfs::Kind::Vfs) {
        use_backends();
        VfsBrowse browse;
        if (!parse_vfs_browse(spec, browse) || browse.mount.empty() || browse.path.empty()) {
            err = "two-way sync needs a folder";
            return false;
        }
        const pm::vfs::NodeResult st = pm::vfs::default_runtime().stat(spec);
        if (st.error) {
            err = st.error.message.empty() ? "the folder is missing" : st.error.message;
            return false;
        }
        if (st.node.type == "link" || st.node.mime == "inode/symlink") {
            err = "a link is not followed";
            return false;
        }
        if (st.node.type != "dir") {
            err = "two-way sync needs a folder";
            return false;
        }
        uri = format_vfs_browse(browse);
        endpoint.backend = "vfs";
        endpoint.account = browse.mount;
        endpoint.root = browse.path;
        return true;
    }
    std::error_code ec;
    std::filesystem::path out = std::filesystem::absolute(from_utf8(spec), ec);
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
    uri = to_generic(out);
    endpoint.backend = "file";
    endpoint.account.clear();
    endpoint.root = uri;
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
        const pm::vfs::time::Timestamp written = pm::vfs::time::from_file_time(stamp);
        if (written.known) {
            out.mtime_known = true;
            out.mtime = written.unix_ns;
            out.resolution_ns = written.resolution_ns;
        }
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
                      std::uint64_t skipped, std::uint64_t total, std::string_view uri,
                      std::string_view phase = "scanning")
{
    static auto last = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    static std::string last_phase;
    const auto now = std::chrono::steady_clock::now();
    const bool phase_changed = last_phase != phase;
    if (!phase_changed && now - last < std::chrono::milliseconds(150))
        return;
    last = now;
    last_phase = std::string(phase);
    Progress progress;
    progress.collecting = collecting;
    progress.files_seen = seen;
    progress.files_done = done;
    progress.files_skipped = skipped;
    progress.files_total = total;
    progress.phase = std::string(phase);
    progress.current_path = std::string(uri);
    const auto slash = uri.find_last_of("/\\");
    progress.file_name = std::string(slash == std::string_view::npos ? uri : uri.substr(slash + 1));
    Queue::instance().report(progress);
}

void use_backends()
{
    pm::vfs::ensure_transfer_backends();
    pm::node::register_vfs_backend(pm::vfs::default_runtime());
}

bool remote_spec(std::string_view spec)
{
    return pm::vfs::classify(spec) != pm::vfs::Kind::None;
}

bool safe_rel(std::string_view rel)
{
    if (rel.empty() || rel.front() == '/' || rel.back() == '/')
        return false;
    std::size_t start = 0;
    while (start <= rel.size()) {
        const auto slash = rel.find('/', start);
        const auto part = rel.substr(start, slash == std::string_view::npos ? std::string_view::npos : slash - start);
        if (!media::path::is_safe_path_component(part))
            return false;
        if (slash == std::string_view::npos)
            return true;
        start = slash + 1;
    }
    return false;
}

std::string fold_key(std::string_view rel)
{
    std::string out(rel);
    for (char& ch : out) {
        if (ch >= 'A' && ch <= 'Z')
            ch = static_cast<char>(ch - 'A' + 'a');
    }
    return out;
}

std::string join_child(std::string_view dir, std::string_view name)
{
    if (!media::path::is_safe_path_component(name))
        return {};
    if (!remote_spec(dir)) {
        const std::filesystem::path child = from_utf8(dir) / from_utf8(name);
        return to_generic(child);
    }
    std::string out(dir);
    if (out.empty() || out.back() != '/')
        out.push_back('/');
    out.append(name);
    return out;
}

void apply_listed(const pm::vfs::Node& listed, Observation& out)
{
    out = {};
    if (listed.type == "link" || listed.mime == "inode/symlink") {
        out.kind = EntryKind::Link;
        return;
    }
    if (listed.type == "dir") {
        out.kind = EntryKind::Directory;
        out.size = 0;
        out.size_known = true;
        return;
    }
    if (!listed.type.empty() && listed.type != "file") {
        out.kind = EntryKind::Other;
        return;
    }
    out.kind = EntryKind::File;
    if ((listed.metadata_valid & pm::vfs::META_SIZE) != 0) {
        out.size = listed.size;
        out.size_known = true;
    }
    if ((listed.metadata_valid & pm::vfs::META_MTIME) != 0) {
        const pm::vfs::time::Timestamp written = pm::vfs::time::from_unix_millis(listed.mtime);
        if (written.known) {
            out.mtime = written.unix_ns;
            out.mtime_known = true;
            out.resolution_ns = written.resolution_ns;
        }
    }
}

bool fill_remote(std::string_view uri, const pm::vfs::Node& listed, Observation& out, std::string& err)
{
    apply_listed(listed, out);
    if (out.kind != EntryKind::File || (out.size_known && out.mtime_known))
        return true;
    pm::vfs::OperationContext ctx;
    ctx.cancelled = [] { return Queue::external_cancel().load(); };
    const pm::vfs::NodeResult st = pm::vfs::default_runtime().stat(uri, ctx);
    if (st.error) {
        err = st.error.message.empty() ? "the scan did not finish" : st.error.message;
        return false;
    }
    if (st.node.type.empty()) {
        err = "the scan did not finish";
        return false;
    }
    apply_listed(st.node, out);
    if (out.kind == EntryKind::File && !out.size_known) {
        err = "the scan did not finish";
        return false;
    }
    return true;
}

struct ObservedEntry {
    Presence presence = Presence::Unknown;
    Observation observation;
    std::string error;
};

ObservedEntry observe_entry(std::string_view uri)
{
    ObservedEntry out;
    if (!remote_spec(uri)) {
        const std::filesystem::path path = from_utf8(uri);
        std::error_code ec;
        const auto status = std::filesystem::symlink_status(path, ec);
        if (ec) {
            if (ec == std::errc::no_such_file_or_directory) {
                out.presence = Presence::Absent;
                return out;
            }
            out.error = "the scan did not finish";
            return out;
        }
        if (!std::filesystem::status_known(status) || !std::filesystem::exists(status)
            || status.type() == std::filesystem::file_type::unknown) {
#if defined(_WIN32)
            const DWORD attrs = GetFileAttributesW(path.c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES) {
                const DWORD gle = GetLastError();
                if (gle == ERROR_FILE_NOT_FOUND || gle == ERROR_PATH_NOT_FOUND) {
                    out.presence = Presence::Absent;
                    return out;
                }
            }
#endif
            if (!std::filesystem::exists(status)) {
                out.presence = Presence::Absent;
                return out;
            }
            out.error = "the scan did not finish";
            return out;
        }
        if (is_link(path, status)) {
            out.presence = Presence::Present;
            out.observation.kind = EntryKind::Link;
            return out;
        }
        if (!observe_file(path, status, out.observation, out.error))
            return out;
        out.presence = Presence::Present;
        return out;
    }
    pm::vfs::OperationContext ctx;
    ctx.cancelled = [] { return Queue::external_cancel().load(); };
    const pm::vfs::NodeResult st = pm::vfs::default_runtime().stat(uri, ctx);
    if (st.error) {
        if (st.error.code == "ENOENT") {
            out.presence = Presence::Absent;
            return out;
        }
        out.error = st.error.message.empty() ? "the scan did not finish" : st.error.message;
        return out;
    }
    if (st.node.type.empty()) {
        out.presence = Presence::Absent;
        return out;
    }
    if (!fill_remote(uri, st.node, out.observation, out.error))
        return out;
    out.presence = Presence::Present;
    return out;
}

bool scan_tree(const std::string& root, const FilterSpec& filter, Tree& out,
               std::uint64_t& seen, std::string& err)
{
    use_backends();
    std::map<std::string, std::string> folded;
    const auto walk = [&](auto&& self, const std::string& dir, const std::string& prefix, int depth) -> bool {
        if (depth > 64) {
            err = "the folder is nested too deep";
            return false;
        }
        if (Queue::external_cancel().load()) {
            err = "stopped";
            return false;
        }
        pm::vfs::OperationContext ctx;
        ctx.cancelled = [] { return Queue::external_cancel().load(); };
        const pm::vfs::ListResult listed = pm::vfs::default_runtime().list(dir, ctx);
        if (listed.error) {
            err = listed.error.code == "ECANCELED" ? "stopped"
                : (listed.error.message.empty() ? "the scan did not finish" : listed.error.message);
            return false;
        }
        if (!listed.next.empty()) {
            err = "the scan did not finish";
            return false;
        }
        for (const pm::vfs::Node& entry : listed.entries) {
            if (Queue::external_cancel().load()) {
                err = "stopped";
                return false;
            }
            if (!media::path::is_safe_path_component(entry.name)) {
                err = "a file name cannot be used";
                return false;
            }
            const std::string uri = join_child(dir, entry.name);
            const std::string rel = prefix.empty() ? entry.name : prefix + "/" + entry.name;
            if (uri.empty() || !safe_rel(rel)) {
                err = "a file name cannot be used";
                return false;
            }
            if (skip_conflict_copy(rel, filter))
                continue;
            const auto placed = folded.emplace(fold_key(rel), rel);
            if (!placed.second && placed.first->second != rel) {
                err = "a file name cannot be used";
                return false;
            }
            const bool link = entry.type == "link" || entry.mime == "inode/symlink";
            const bool directory = !link && entry.type == "dir";
            bool descend = false;
            if (link) {
                if (!outside_scope(rel, false, filter)) {
                    Node node;
                    node.uri = uri;
                    node.observation.kind = EntryKind::Link;
                    if (!out.emplace(rel, std::move(node)).second) {
                        err = "a file name cannot be used";
                        return false;
                    }
                }
            } else if (!outside_scope(rel, directory, filter)) {
                Node node;
                node.uri = uri;
                if (!remote_spec(uri)) {
                    std::error_code ec;
                    const auto path = from_utf8(uri);
                    const auto status = std::filesystem::symlink_status(path, ec);
                    if (ec) {
                        err = "the scan did not finish";
                        return false;
                    }
                    if (is_link(path, status)) {
                        node.observation.kind = EntryKind::Link;
                    } else if (!observe_file(path, status, node.observation, err)) {
                        if (err.empty())
                            err = "the scan did not finish";
                        return false;
                    }
                } else if (!fill_remote(uri, entry, node.observation, err)) {
                    return false;
                }
                const EntryKind kind = node.observation.kind;
                if (!out.emplace(rel, std::move(node)).second) {
                    err = "a file name cannot be used";
                    return false;
                }
                const bool as_dir = directory || kind == EntryKind::Directory;
                const FilterChoice choice = filter_choice(rel, as_dir, filter);
                descend = kind != EntryKind::Other && kind != EntryKind::Link
                    && as_dir && choice.descend;
            } else if (directory && filter_choice(rel, true, filter).descend) {
                descend = true;
            }
            ++seen;
            publish_progress(true, seen, 0, 0, 0, uri);
            if (descend && !self(self, uri, rel, depth + 1))
                return false;
        }
        return true;
    };
    return walk(walk, root, {}, 0);
}

enum class ContentVerdict { Same, Different, Unavailable };

ContentVerdict read_equal(const std::filesystem::path& left, const std::filesystem::path& right)
{
    if (Queue::external_cancel().load())
        return ContentVerdict::Unavailable;
    std::ifstream a(left, std::ios::binary);
    std::ifstream b(right, std::ios::binary);
    if (!a || !b)
        return ContentVerdict::Unavailable;
    char abuf[8192];
    char bbuf[8192];
    for (;;) {
        if (Queue::external_cancel().load())
            return ContentVerdict::Unavailable;
        a.read(abuf, sizeof abuf);
        b.read(bbuf, sizeof bbuf);
        const auto count = a.gcount();
        if (count != b.gcount() || a.bad() || b.bad())
            return ContentVerdict::Unavailable;
        if (count > 0 && std::memcmp(abuf, bbuf, static_cast<std::size_t>(count)) != 0)
            return ContentVerdict::Different;
        if (a.eof() || b.eof())
            return a.eof() && b.eof() ? ContentVerdict::Same : ContentVerdict::Different;
        if (!a || !b)
            return ContentVerdict::Unavailable;
    }
}

ContentVerdict compare_content(std::string_view left, std::string_view right)
{
    publish_progress(false, 0, 0, 0, 0, left, "comparing");
    if (Queue::external_cancel().load())
        return ContentVerdict::Unavailable;
    if (!remote_spec(left) && !remote_spec(right))
        return read_equal(from_utf8(left), from_utf8(right));
    use_backends();
    pm::vfs::OperationContext ctx;
    ctx.cancelled = [] { return Queue::external_cancel().load(); };
    const pm::vfs::MaterializeResult a = pm::vfs::default_runtime().materialize(left, ctx);
    const pm::vfs::MaterializeResult b = pm::vfs::default_runtime().materialize(right, ctx);
    if (Queue::external_cancel().load() || a.error || b.error || !a.file || !b.file)
        return ContentVerdict::Unavailable;
    return read_equal(a.file->path, b.file->path);
}

Observation from_side(const media::fs::JournalSide& side)
{
    Observation out;
    out.size = side.size;
    out.size_known = side.size_known;
    out.mtime = side.mtime;
    out.mtime_known = side.mtime_known;
    out.resolution_ns = side.resolution_ns;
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
    side.resolution_ns = observation.resolution_ns;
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

bool skip_conflict_copy(std::string_view rel, const FilterSpec& filter)
{
    const auto slash = rel.find_last_of('/');
    const std::string_view leaf = slash == std::string_view::npos ? rel : rel.substr(slash + 1);
    if (leaf.find(".sync-conflict-") == std::string_view::npos)
        return false;
    const bool asked = !filter.include.empty()
        || std::any_of(filter.rules.begin(), filter.rules.end(), [](const FilterSpec::Rule& rule) {
               return rule.enabled && rule.include;
           });
    if (!asked)
        return true;
    return !filter_choice(rel, false, filter).take;
}

std::string child_uri(const std::string& root, const std::string& rel)
{
    if (remote_spec(root)) {
        std::string dest = root;
        if (dest.empty() || dest.back() != '/')
            dest.push_back('/');
        dest.append(rel);
        return dest;
    }
    return to_generic(from_utf8(root) / from_utf8(rel));
}

std::string utc_stamp()
{
    const std::time_t now = std::time(nullptr);
    std::tm fields{};
#if defined(_WIN32)
    if (gmtime_s(&fields, &now) != 0)
        return "00000000T000000Z";
#else
    if (gmtime_r(&now, &fields) == nullptr)
        return "00000000T000000Z";
#endif
    char buf[32];
    if (std::strftime(buf, sizeof buf, "%Y%m%dT%H%M%SZ", &fields) == 0)
        return "00000000T000000Z";
    return buf;
}

std::string conflict_leaf(std::string_view rel, char side, std::string_view stamp, int extra)
{
    const auto slash = rel.find_last_of('/');
    const std::string base(slash == std::string_view::npos ? rel : rel.substr(slash + 1));
    std::string stem = base;
    std::string ext;
    const auto dot = base.find_last_of('.');
    if (dot != std::string::npos && dot != 0) {
        stem = base.substr(0, dot);
        ext = base.substr(dot);
    }
    std::string name = stem + ".sync-conflict-";
    name.push_back(side);
    name.push_back('-');
    name.append(stamp);
    if (extra > 0)
        name += "-" + std::to_string(extra);
    name += ext;
    return name;
}

std::string trim_line(std::string text)
{
    if (!text.empty() && text.back() == '\r')
        text.pop_back();
    return text;
}

bool write_reservation(const std::filesystem::path& note, const std::string& rel, char side, const std::string& name)
{
    std::ofstream out(note, std::ios::binary | std::ios::trunc);
    if (!out)
        return false;
    out << rel << '\n' << side << '\n' << name << '\n';
    out.flush();
    return static_cast<bool>(out);
}

void clear_reservation(const std::filesystem::path& config_dir, const std::string& pair)
{
    std::error_code ec;
    std::filesystem::remove(config_dir / "vfs" / "sync-pairs" / pair / "conflict.txt", ec);
}

bool park_loser(const std::filesystem::path& config_dir, const std::string& pair,
                const std::string& loser_root, const std::string& rel, char side, std::string& err)
{
    const auto note = config_dir / "vfs" / "sync-pairs" / pair / "conflict.txt";
    std::string reserved;
    {
        std::ifstream in(note);
        std::string saved_rel;
        std::string saved_side;
        std::string saved_name;
        if (std::getline(in, saved_rel) && std::getline(in, saved_side) && std::getline(in, saved_name)) {
            saved_rel = trim_line(std::move(saved_rel));
            saved_side = trim_line(std::move(saved_side));
            saved_name = trim_line(std::move(saved_name));
            if (saved_rel == rel && saved_side.size() == 1 && saved_side[0] == side && safe_rel(saved_name))
                reserved = std::move(saved_name);
        }
    }
    const std::string loser = child_uri(loser_root, rel);
    const auto place = [&](const std::string& name) { return child_uri(loser_root, name); };
    const auto keep = [&](const std::string& name) {
        const auto copied = copy_file(
            loser, place(name), {}, [] { return Queue::external_cancel().load(); },
            CopyWriteMode::Create, false, {});
        if (copied)
            return 1;
        if (copied.error().cancelled)
            err = "stopped";
        if (issue_code(copied.error()) == Issue::Exists)
            return 0;
        return -1;
    };
    if (!reserved.empty()) {
        const ObservedEntry parked = observe_entry(place(reserved));
        if (parked.presence == Presence::Present)
            return true;
        if (parked.presence == Presence::Unknown)
            return false;
        return keep(reserved) == 1;
    }
    const std::string stamp = utc_stamp();
    const auto slash = rel.find_last_of('/');
    const std::string parent = slash == std::string::npos ? std::string{} : rel.substr(0, slash);
    for (int extra = 0; extra < 16; ++extra) {
        const std::string leaf = conflict_leaf(rel, side, stamp, extra);
        const std::string name = parent.empty() ? leaf : parent + "/" + leaf;
        if (!safe_rel(name))
            continue;
        const ObservedEntry there = observe_entry(place(name));
        if (there.presence == Presence::Present)
            continue;
        if (there.presence == Presence::Unknown)
            return false;
        if (!write_reservation(note, rel, side, name))
            return false;
        const int kept = keep(name);
        if (kept == 1)
            return true;
        std::error_code ec;
        std::filesystem::remove(note, ec);
        if (kept == 0)
            continue;
        return false;
    }
    return false;
}

std::uint64_t mix_text(std::string_view text)
{
    std::uint64_t hash = 14695981039346656037ull;
    for (unsigned char ch : text)
        hash = (hash ^ ch) * 0x100000001b3ull;
    return hash;
}

std::string hex16(std::uint64_t value)
{
    static constexpr char k_digits[] = "0123456789abcdef";
    std::string out(16, '0');
    for (int i = 15; i >= 0; --i) {
        out[static_cast<std::size_t>(i)] = k_digits[value & 0xf];
        value >>= 4;
    }
    return out;
}

enum class LockTake { Held, Busy, Failed };

struct HeldLock;
void unlock_held(HeldLock& held);

struct HeldLock {
#if defined(_WIN32)
    HANDLE handle = INVALID_HANDLE_VALUE;
#else
    int fd = -1;
#endif
    std::filesystem::path path_file;

    HeldLock() = default;
    HeldLock(const HeldLock&) = delete;
    HeldLock& operator=(const HeldLock&) = delete;
    HeldLock(HeldLock&& other) noexcept
        : path_file(std::move(other.path_file))
    {
#if defined(_WIN32)
        handle = other.handle;
        other.handle = INVALID_HANDLE_VALUE;
#else
        fd = other.fd;
        other.fd = -1;
#endif
    }
    HeldLock& operator=(HeldLock&& other) noexcept
    {
        if (this == &other)
            return *this;
        unlock_held(*this);
        path_file = std::move(other.path_file);
#if defined(_WIN32)
        handle = other.handle;
        other.handle = INVALID_HANDLE_VALUE;
#else
        fd = other.fd;
        other.fd = -1;
#endif
        return *this;
    }
};

void unlock_held(HeldLock& held)
{
#if defined(_WIN32)
    if (held.handle == INVALID_HANDLE_VALUE)
        return;
    OVERLAPPED overlapped{};
    UnlockFileEx(held.handle, 0, 1, 0, &overlapped);
    CloseHandle(held.handle);
    held.handle = INVALID_HANDLE_VALUE;
#else
    if (held.fd < 0)
        return;
    ::flock(held.fd, LOCK_UN);
    ::close(held.fd);
    held.fd = -1;
#endif
}

LockTake take_lock(const std::filesystem::path& file, bool block, HeldLock& held, std::string& err)
{
#if defined(_WIN32)
    held.handle = CreateFileW(file.c_str(), GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (held.handle == INVALID_HANDLE_VALUE) {
        err = "a folder lock could not be opened";
        return LockTake::Failed;
    }
    OVERLAPPED overlapped{};
    DWORD flags = LOCKFILE_EXCLUSIVE_LOCK;
    if (!block)
        flags |= LOCKFILE_FAIL_IMMEDIATELY;
    if (LockFileEx(held.handle, flags, 0, 1, 0, &overlapped))
        return LockTake::Held;
    const DWORD code = GetLastError();
    CloseHandle(held.handle);
    held.handle = INVALID_HANDLE_VALUE;
    if (!block && code == ERROR_LOCK_VIOLATION)
        return LockTake::Busy;
    err = "a folder lock could not be opened";
    return LockTake::Failed;
#else
    held.fd = ::open(file.c_str(), O_RDWR | O_CREAT, 0600);
    if (held.fd < 0) {
        err = "a folder lock could not be opened";
        return LockTake::Failed;
    }
    const int op = block ? LOCK_EX : (LOCK_EX | LOCK_NB);
    if (::flock(held.fd, op) == 0)
        return LockTake::Held;
    const int code = errno;
    ::close(held.fd);
    held.fd = -1;
    if (!block && (code == EWOULDBLOCK || code == EAGAIN))
        return LockTake::Busy;
    err = "a folder lock could not be opened";
    return LockTake::Failed;
#endif
}

struct RootLocks {
    std::filesystem::path gate;
    HeldLock guard;
    bool guard_held = false;
    std::vector<HeldLock> roots;

    RootLocks() = default;
    RootLocks(const RootLocks&) = delete;
    RootLocks& operator=(const RootLocks&) = delete;

    ~RootLocks() { release(); }

    void release_guard()
    {
        if (!guard_held)
            return;
        unlock_held(guard);
        guard_held = false;
    }

    void release()
    {
        if (!roots.empty() || guard_held) {
            if (!gate.empty() && !guard_held) {
                std::string ignored;
                if (take_lock(gate / "guard.lock", true, guard, ignored) == LockTake::Held)
                    guard_held = true;
            }
            for (HeldLock& held : roots) {
                std::error_code ec;
                if (!held.path_file.empty())
                    std::filesystem::remove(held.path_file, ec);
                unlock_held(held);
            }
            roots.clear();
        }
        release_guard();
    }

    bool acquire(const std::filesystem::path& config_dir,
                 const std::filesystem::path& left,
                 const std::filesystem::path& right,
                 std::string& err)
    {
        std::vector<std::filesystem::path> ours;
        const auto add = [&](const std::filesystem::path& path) {
            if (path.empty())
                return;
            const std::filesystem::path id = path_identity(path);
            if (std::find(ours.begin(), ours.end(), id) == ours.end())
                ours.push_back(id);
        };
        add(left);
        add(right);
        if (ours.empty())
            return true;
        std::sort(ours.begin(), ours.end());
        gate = config_dir / "vfs" / "sync-roots";
        std::error_code ec;
        std::filesystem::create_directories(gate, ec);
        if (ec) {
            err = "a folder lock could not be opened";
            return false;
        }
        for (;;) {
            if (Queue::external_cancel().load()) {
                err = "stopped";
                return false;
            }
            if (take_lock(gate / "guard.lock", true, guard, err) != LockTake::Held)
                return false;
            guard_held = true;
            bool blocked = false;
            std::filesystem::directory_iterator it(gate, ec);
            const std::filesystem::directory_iterator end;
            if (ec) {
                err = "a folder lock could not be opened";
                release();
                return false;
            }
            for (; !ec && it != end; it.increment(ec)) {
                const std::filesystem::directory_entry& entry = *it;
                std::error_code kind_ec;
                if (!entry.is_directory(kind_ec) || kind_ec)
                    continue;
                const auto path_file = entry.path() / "path.txt";
                const auto lock_file = entry.path() / "root.lock";
                std::error_code exists_ec;
                if (!std::filesystem::exists(path_file, exists_ec))
                    continue;
                HeldLock probe;
                const LockTake took = take_lock(lock_file, false, probe, err);
                if (took == LockTake::Failed) {
                    release();
                    return false;
                }
                if (took == LockTake::Held) {
                    unlock_held(probe);
                    continue;
                }
                std::ifstream in(path_file);
                std::string text;
                std::getline(in, text);
                text = trim_line(std::move(text));
                if (text.empty()) {
                    blocked = true;
                    break;
                }
                const std::filesystem::path theirs = path_identity(from_utf8(text));
                for (const std::filesystem::path& mine : ours) {
                    if (directory_contains(mine, theirs) || directory_contains(theirs, mine)) {
                        blocked = true;
                        break;
                    }
                }
                if (blocked)
                    break;
            }
            if (ec) {
                err = "a folder lock could not be opened";
                release();
                return false;
            }
            if (!blocked)
                break;
            release_guard();
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
        }
        for (const std::filesystem::path& mine : ours) {
            const std::string id = hex16(mix_text(mine.generic_string()));
            const auto dir = gate / id;
            std::filesystem::create_directories(dir, ec);
            if (ec) {
                err = "a folder lock could not be opened";
                release();
                return false;
            }
            HeldLock held;
            const LockTake took = take_lock(dir / "root.lock", false, held, err);
            if (took != LockTake::Held) {
                if (err.empty())
                    err = "another sync is using this folder";
                release();
                return false;
            }
            const auto path_file = dir / "path.txt";
            std::ofstream out(path_file, std::ios::binary | std::ios::trunc);
            out << mine.generic_string() << '\n';
            out.flush();
            if (!out) {
                unlock_held(held);
                err = "a folder lock could not be opened";
                release();
                return false;
            }
            held.path_file = path_file;
            roots.push_back(std::move(held));
        }
        release_guard();
        return true;
    }
};

} // namespace

TwoWayReport run_two_way(TransferRequest req, const TwoWayOptions& options)
{
    const bool dry_run = options.dry_run;
    const bool conflict_newer = options.conflict_newer;
    TwoWayReport out;
    out.dry_run = dry_run;
    if (req.sources.size() != 1 || req.dest.empty()) {
        out.err = "two-way sync takes two folders";
        return out;
    }
    std::string root_a;
    std::string root_b;
    Endpoint left;
    Endpoint right;
    if (!prepare_root(req.sources.front(), root_a, left, out.err)
        || !prepare_root(req.dest, root_b, right, out.err))
        return out;
    out.pair_id = pair_id(left, right);
    if (out.pair_id.empty()) {
        out.err = "a pair id could not be made";
        return out;
    }
    if (remote_spec(root_a) || remote_spec(root_b)) {
        if (pm::vfs::classify(root_a) == pm::vfs::Kind::Vfs && pm::vfs::classify(root_b) == pm::vfs::Kind::Vfs) {
            VfsBrowse left_browse;
            VfsBrowse right_browse;
            if (parse_vfs_browse(root_a, left_browse) && parse_vfs_browse(root_b, right_browse)
                && left_browse.mount == right_browse.mount) {
                const auto inside = [](std::string parent, const std::string& child) {
                    if (parent == child)
                        return true;
                    if (!parent.empty() && parent.back() != '/')
                        parent.push_back('/');
                    return child.rfind(parent, 0) == 0;
                };
                if (inside(left_browse.path, right_browse.path) || inside(right_browse.path, left_browse.path)) {
                    out.err = left_browse.path == right_browse.path ? "the folders are the same"
                                                                    : "one folder is inside the other";
                    return out;
                }
            }
        }
    } else if (roots_overlap(from_utf8(root_a), from_utf8(root_b), out.err)) {
        return out;
    }

    std::filesystem::path config_dir;
    try {
        config_dir = media::settings::get_config_dir();
    } catch (const std::exception& ex) {
        out.err = ex.what();
        return out;
    }
    if ((!remote_spec(root_a) && directory_contains(from_utf8(root_a), config_dir))
        || (!remote_spec(root_b) && directory_contains(from_utf8(root_b), config_dir))) {
        out.err = "the archive sits inside a synced folder";
        return out;
    }
    RootLocks root_locks;
    const auto local_root = [](const std::string& root) {
        return remote_spec(root) ? std::filesystem::path{} : from_utf8(root);
    };
    if (!root_locks.acquire(config_dir, local_root(root_a), local_root(root_b), out.err))
        return out;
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
    policy.allow_delete = options.allow_delete;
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
        if (!safe_rel(rel) || stored.kind == EntryKind::Link
            || outside_scope(rel, stored.kind == EntryKind::Directory, req.filter)) {
            if (!safe_rel(rel))
                ++out.deferred;
            continue;
        }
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
        const bool legacy = baseline.legacy_timestamps;
        const bool in_old = previous != nullptr;
        if (legacy && in_old && item.have_a != item.have_b) {
            item.decision.action = Action::Deferred;
            item.hold_onesided = true;
        } else if (legacy && in_old && !item.have_a && !item.have_b) {
            item.decision.action = Action::Forget;
        } else {
            item.decision = reconcile(presence_a, item.have_a ? &item.a : nullptr, presence_b,
                                      item.have_b ? &item.b : nullptr, legacy ? nullptr : previous, policy);
        }
        if (item.decision.content_check && item.have_a && item.have_b && item.a.kind == EntryKind::File) {
            switch (compare_content(found_a->second.uri, found_b->second.uri)) {
            case ContentVerdict::Same: {
                const ObservedEntry left_now = observe_entry(found_a->second.uri);
                const ObservedEntry right_now = observe_entry(found_b->second.uri);
                if (left_now.presence != Presence::Present || right_now.presence != Presence::Present
                    || compare_observation(left_now.observation, item.a) != Comparison::Same
                    || compare_observation(right_now.observation, item.b) != Comparison::Same) {
                    item.decision.action = Action::Deferred;
                    item.decision.content_check = false;
                    break;
                }
                item.a = left_now.observation;
                item.b = right_now.observation;
                item.decision.action = Action::Record;
                item.decision.assumed_equal = false;
                item.decision.content_check = false;
                break;
            }
            case ContentVerdict::Different:
                item.decision.action = Action::Conflict;
                break;
            case ContentVerdict::Unavailable:
                item.decision.action = Action::Deferred;
                item.decision.content_check = false;
                break;
            }
        }
        item.delete_pending = item.decision.action == Action::Deferred
            && ((presence_a == Presence::Absent) != (presence_b == Presence::Absent))
            && previous != nullptr;
    }
    int delete_count = 0;
    for (const auto& [rel, item] : plan) {
        (void)rel;
        if (item.decision.action == Action::DeleteA || item.decision.action == Action::DeleteB)
            ++delete_count;
    }
    const int delete_cap = options.max_delete < 0 ? 0 : options.max_delete;
    if (!options.allow_delete || delete_count > delete_cap) {
        for (auto& [rel, item] : plan) {
            (void)rel;
            if (item.decision.action != Action::DeleteA && item.decision.action != Action::DeleteB)
                continue;
            item.decision.action = Action::Deferred;
            item.delete_pending = true;
        }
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
        if (dry_run || baseline.legacy_timestamps)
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
            if (item.hold_onesided && !dry_run) {
                const Observation live = item.have_a ? item.a : item.b;
                archive.record(rel, to_side(live), to_side(live));
            }
            if (item.delete_pending)
                ++out.deletions_pending;
            else if ((item.have_a && item.a.kind == EntryKind::Link && !item.have_b)
                || (item.have_b && item.b.kind == EntryKind::Link && !item.have_a))
                ++skipped_n;
            else
                ++out.deferred;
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
            if (item.decision.preserve_loser && !dry_run) {
                if (!source || source->observation.kind != EntryKind::File) {
                    ++out.conflicts;
                    break;
                }
                const char side = to_b ? 'b' : 'a';
                const std::string& loser_root = to_b ? root_b : root_a;
                if (!park_loser(config_dir, out.pair_id, loser_root, rel, side, out.err)) {
                    if (out.err == "stopped")
                        return out;
                    ++out.conflicts;
                    out.err.clear();
                    break;
                }
            }
            if (!source || source->observation.kind == EntryKind::Link
                || source->observation.kind == EntryKind::Other) {
                ++out.conflicts;
                break;
            }
            if (!safe_rel(rel)) {
                ++out.deferred;
                break;
            }
            const std::string dest_root = to_b ? root_b : root_a;
            std::string dest = dest_root;
            if (!remote_spec(dest_root)) {
                dest = to_generic(from_utf8(dest_root) / from_utf8(rel));
                const auto relative = to_generic(from_utf8(dest).lexically_relative(from_utf8(dest_root)));
                if (relative.empty() || relative == ".." || relative.rfind("../", 0) == 0) {
                    ++out.conflicts;
                    break;
                }
            } else {
                if (dest.empty() || dest.back() != '/')
                    dest.push_back('/');
                dest.append(rel);
            }
            const std::string path_a = to_b ? source->uri : dest;
            const std::string path_b = to_b ? dest : source->uri;
            const bool dest_was_absent = to_b ? !item.have_b : !item.have_a;
            const Observation planned_dest = to_b ? item.b : item.a;
            if (!remote_spec(dest) && crosses_link(from_utf8(dest_root), from_utf8(dest))) {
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
            const ObservedEntry fresh_source = observe_entry(source->uri);
            if (fresh_source.presence != Presence::Present
                || fresh_source.observation.kind == EntryKind::Link
                || fresh_source.observation.kind == EntryKind::Other
                || compare_observation(fresh_source.observation, source->observation) != Comparison::Same) {
                if (fresh_source.presence == Presence::Unknown)
                    ++out.deferred;
                else
                    ++out.conflicts;
                break;
            }
            const ObservedEntry dest_now = observe_entry(dest);
            if (dest_now.presence == Presence::Unknown) {
                ++out.deferred;
                break;
            }
            // Absent observations keep the default kind. That is not a file type.
            if (dest_now.presence == Presence::Present
                && (dest_now.observation.kind == EntryKind::Link
                    || dest_now.observation.kind == EntryKind::Other)) {
                ++out.conflicts;
                break;
            }
            if (dest_was_absent) {
                if (dest_now.presence != Presence::Absent) {
                    ++out.conflicts;
                    break;
                }
            } else if (dest_now.presence != Presence::Present
                || compare_observation(dest_now.observation, planned_dest) != Comparison::Same) {
                ++out.conflicts;
                break;
            }
            DestExpectation expect;
            if (!dest_was_absent && remote_spec(dest) && planned_dest.size_known && planned_dest.mtime_known) {
                pm::vfs::time::Timestamp written;
                written.unix_ns = planned_dest.mtime;
                written.resolution_ns = planned_dest.resolution_ns;
                written.known = true;
                const auto millis = pm::vfs::time::to_unix_millis(written);
                if (!millis) {
                    ++out.deferred;
                    break;
                }
                expect.check = true;
                expect.size = planned_dest.size;
                expect.mtime_ms = *millis;
            }
            if (source->observation.kind == EntryKind::Directory) {
                use_backends();
                const pm::vfs::OpResult made = pm::vfs::default_runtime().mkdir(dest);
                if (made.error) {
                    ++out.failed;
                    out.err = made.error.message.empty() ? "the folder could not be created" : made.error.message;
                    break;
                }
            } else {
                publish_progress(false, seen, copied_n, skipped_n, copy_total, source->uri, "transferring");
                const auto copied = copy_file(
                    source->uri,
                    dest,
                    [&](std::uint64_t have, std::uint64_t total_bytes) {
                        Progress progress;
                        progress.phase = "transferring";
                        progress.files_seen = seen;
                        progress.files_done = copied_n;
                        progress.files_skipped = skipped_n;
                        progress.files_total = copy_total;
                        progress.file_bytes = have;
                        progress.file_bytes_total = total_bytes;
                        progress.current_path = source->uri;
                        const auto slash = source->uri.find_last_of("/\\");
                        progress.file_name = slash == std::string::npos ? source->uri : source->uri.substr(slash + 1);
                        Queue::instance().report(progress);
                    },
                    [] { return Queue::external_cancel().load(); },
                    dest_was_absent ? CopyWriteMode::Create : CopyWriteMode::Replace,
                    req.policy.verify_dest,
                    expect);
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
            const ObservedEntry now_a = observe_entry(path_a);
            const ObservedEntry now_b = observe_entry(path_b);
            if (now_a.presence != Presence::Present || now_b.presence != Presence::Present
                || now_a.observation.kind == EntryKind::Link || now_b.observation.kind == EntryKind::Link
                || now_a.observation.kind == EntryKind::Other || now_b.observation.kind == EntryKind::Other) {
                ++out.conflicts;
                break;
            }
            if (source->observation.kind == EntryKind::File) {
                const Observation& copied_source = to_b ? now_a.observation : now_b.observation;
                const Observation& copied_dest = to_b ? now_b.observation : now_a.observation;
                if (compare_observation(copied_source, source->observation) != Comparison::Same
                    || !copied_dest.size_known || copied_dest.size != source->observation.size) {
                    ++out.conflicts;
                    break;
                }
            }
            archive.record(rel, to_side(now_a.observation), to_side(now_b.observation));
            if (item.decision.preserve_loser)
                clear_reservation(config_dir, out.pair_id);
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
                if (baseline.legacy_timestamps) {
                    out.err = "stopped after a checkpoint";
                    return out;
                }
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
            break;
        }
    }

    for (auto it = plan.rbegin(); it != plan.rend(); ++it) {
        const std::string& rel = it->first;
        Planned& item = it->second;
        if (item.decision.action != Action::DeleteA && item.decision.action != Action::DeleteB)
            continue;
        if (Queue::external_cancel().load()) {
            out.err = "stopped";
            return out;
        }
        const bool on_a = item.decision.action == Action::DeleteA;
        const std::string& target_root = on_a ? root_a : root_b;
        const std::string& other_root = on_a ? root_b : root_a;
        const Observation expected = on_a ? item.a : item.b;
        if (remote_spec(target_root) || remote_spec(other_root)) {
            ++out.deletions_pending;
            continue;
        }
        const std::string target = child_uri(target_root, rel);
        const std::string other = child_uri(other_root, rel);
        if (dry_run) {
            ++out.deleted;
            continue;
        }
        const ObservedEntry now = observe_entry(target);
        if (now.presence == Presence::Unknown) {
            ++out.deletions_pending;
            continue;
        }
        if (now.presence == Presence::Absent) {
            archive.forget(rel);
            if (!persist(out.err)) {
                ++out.failed;
                if (out.err.empty())
                    out.err = "the folders changed and the archive was not saved";
                return out;
            }
            ++out.deleted;
            continue;
        }
        if (compare_observation(now.observation, expected) != Comparison::Same) {
            ++out.conflicts;
            continue;
        }
        const ObservedEntry other_now = observe_entry(other);
        if (other_now.presence != Presence::Absent) {
            ++out.conflicts;
            continue;
        }
        if (expected.kind != EntryKind::File && expected.kind != EntryKind::Directory) {
            ++out.conflicts;
            continue;
        }
        std::error_code remove_ec;
        if (expected.kind == EntryKind::Directory && !std::filesystem::is_empty(from_utf8(target), remove_ec)) {
            ++out.deletions_pending;
            continue;
        }
        std::filesystem::remove(from_utf8(target), remove_ec);
        if (remove_ec) {
            if (expected.kind == EntryKind::Directory) {
                ++out.deletions_pending;
                continue;
            }
            ++out.failed;
            out.err = remove_ec.message().empty() ? "the file could not be deleted" : remove_ec.message();
            return out;
        }
        archive.forget(rel);
        if (!persist(out.err)) {
            ++out.failed;
            if (out.err.empty())
                out.err = "the folders changed and the archive was not saved";
            return out;
        }
        ++out.deleted;
    }

    if (!hold_for_test("before_archive_flush", out.pair_id, out.err))
        return out;

    if (!dry_run && baseline.legacy_timestamps) {
        if (!archive.replace_legacy(out.err)) {
            out.archive_saved = false;
            if (out.err.empty())
                out.err = "the old pair archive was kept";
            return out;
        }
        out.archive_saved = true;
    } else if (!dry_run) {
        std::string flush_err;
        if (!archive.flush(flush_err)) {
            out.archive_saved = false;
            out.err = flush_err.empty() ? "the folders changed and the archive was not saved" : flush_err;
            return out;
        }
        out.archive_saved = true;
    }
    if (out.failed == 0 && out.conflicts == 0 && out.deferred > 0 && out.err.empty())
        out.err = "some files were left for the next run";
    out.ok = out.failed == 0 && out.err.empty() && out.conflicts == 0;
    return out;
}

std::string two_way_report_to_json(const TwoWayReport& report)
{
    const char* status = "complete";
    if (report.failed != 0)
        status = "failed";
    else if (report.deferred != 0)
        status = "partial";
    else if (!report.err.empty())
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
        {"deleted", report.deleted},
        {"deletionsPending", report.deletions_pending},
        {"deferred", report.deferred},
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
