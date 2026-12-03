#include <pm/vfs/ops/copy.hpp>

#include "core/settings_store.hpp"

#include <pm/vfs/ops/mtp_adapter.hpp>
#include "cms/pm_cms_http.hpp"
#include "cms/pm_cms_upload.hpp"
#include "fs/glob_paths.hpp"
#include "fs/dir_pattern.hpp"
#include "fs/mask.hpp"
#include "fs/path_sanitizer.hpp"
#include <pm/vfs/ftp/client.hpp>
#include <pm/vfs/ftp/uri.hpp>
#include <pm/vfs/ssh/client.hpp>
#include <pm/vfs/ssh/uri.hpp>
#include <pm/vfs/archive/archive.hpp>
#include "vfs/client.hpp"
#include <pm/node/peer_book.hpp>
#include <pm/node/phone_vfs_client.hpp>
#include <pm/vfs/register_builtins.hpp>
#include <pm/vfs/runtime.hpp>
#include <pm/vfs/uri.hpp>
#include "string/string_utils.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <mutex>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <vector>
#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#if defined(_WIN32)
#include <windows.h>
#endif

namespace pm::vfs::ops {

namespace {
MtpAdapter g_mtp;
} // namespace

void set_mtp_adapter(MtpAdapter adapter)
{
    g_mtp = adapter;
}

const MtpAdapter* mtp_adapter() noexcept
{
    return (g_mtp.dest_stat && g_mtp.copy_file) ? &g_mtp : nullptr;
}

namespace {

namespace fs = std::filesystem;

Issue from_ec(const std::error_code& ec)
{
    if (!ec)
        return Issue::None;
    if (ec == std::errc::permission_denied)
        return Issue::AccessDenied;
    if (ec == std::errc::no_such_file_or_directory)
        return Issue::NotFound;
    if (ec == std::errc::no_space_on_device)
        return Issue::NoSpace;
    if (ec == std::errc::filename_too_long)
        return Issue::PathTooLong;
    if (ec == std::errc::directory_not_empty)
        return Issue::Failed;
    if (ec == std::errc::invalid_argument
        || ec == std::errc::illegal_byte_sequence)
        return Issue::PathInvalid;
    if (ec == std::errc::resource_unavailable_try_again
        || ec == std::errc::device_or_resource_busy
        || ec == std::errc::resource_deadlock_would_occur)
        return Issue::Busy;
#if defined(_WIN32)
    if (ec.category() == std::system_category()) {
        switch (ec.value()) {
        case ERROR_ACCESS_DENIED:
        case ERROR_PRIVILEGE_NOT_HELD:
            return Issue::AccessDenied;
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
            return Issue::NotFound;
        case ERROR_DISK_FULL:
        case ERROR_HANDLE_DISK_FULL:
            return Issue::NoSpace;
        case ERROR_DIR_NOT_EMPTY:
            return Issue::Failed;
        case ERROR_SHARING_VIOLATION:
        case ERROR_LOCK_VIOLATION:
        case ERROR_BUSY:
        case ERROR_PATH_BUSY:
        case ERROR_LOCK_FAILED:
            return Issue::Busy;
        case ERROR_FILENAME_EXCED_RANGE:
            return Issue::PathTooLong;
        case ERROR_INVALID_NAME:
        case ERROR_INVALID_PARAMETER:
        case ERROR_ILLEGAL_CHARACTER:
        case ERROR_NO_UNICODE_TRANSLATION:
            return Issue::PathInvalid;
        default:
            break;
        }
    }
#endif
    return Issue::Failed;
}

Issue from_http(long status)
{
    if (status == 401 || status == 403)
        return Issue::AccessDenied;
    if (status == 404)
        return Issue::NotFound;
    if (status == 413 || status == 507)
        return Issue::NoSpace;
    return Issue::Failed;
}

Issue from_ssh(ssh::FailKind fail)
{
    switch (fail) {
    case ssh::FailKind::Denied:
        return Issue::AccessDenied;
    case ssh::FailKind::Missing:
        return Issue::NotFound;
    case ssh::FailKind::NoSpace:
        return Issue::NoSpace;
    case ssh::FailKind::Other:
        return Issue::Failed;
    case ssh::FailKind::None:
        break;
    }
    return Issue::None;
}

Issue from_ftp(ftp::FailKind fail)
{
    switch (fail) {
    case ftp::FailKind::Denied:
        return Issue::AccessDenied;
    case ftp::FailKind::Missing:
        return Issue::NotFound;
    case ftp::FailKind::NoSpace:
        return Issue::NoSpace;
    case ftp::FailKind::Other:
        return Issue::Failed;
    case ftp::FailKind::None:
        break;
    }
    return Issue::None;
}

std::once_flag g_builtin_backends_flag;
std::once_flag g_vfs_backends_flag;

void ensure_builtin_backends()
{
    std::call_once(g_builtin_backends_flag, [] { ensure_transfer_backends(); });
}

void ensure_panel_backends()
{
    ensure_builtin_backends();
    std::call_once(g_vfs_backends_flag, [] {
        pm::node::register_vfs_backend(default_runtime());
        register_cms_backend(default_runtime());
    });
}

Issue issue_from_vfs_error(const Error& error)
{
    if (!error)
        return Issue::None;
    if (error.code == "EACCES")
        return Issue::AccessDenied;
    if (error.code == "ENOENT")
        return Issue::NotFound;
    if (error.code == "ENOSPC")
        return Issue::NoSpace;
    if (error.code == "EINVAL" || error.code == "ENOTDIR" || error.code == "EISDIR")
        return Issue::PathInvalid;
    return Issue::Failed;
}

void take_vfs_op(CopyResult& out, const OpResult& op)
{
    if (!op.error) {
        out.ok = true;
        return;
    }
    out.ok = false;
    out.err = op.error.message.empty() ? op.error.code : op.error.message;
    out.issue = issue_from_vfs_error(op.error);
}

DestInfo dest_info_from_node(const NodeResult& st)
{
    DestInfo out;
    if (st.error) {
        out.err = st.error.message.empty() ? st.error.code : st.error.message;
        out.issue = issue_from_vfs_error(st.error);
        return out;
    }
    out.ok = true;
    if (st.node.type == "link") {
        out.exists = true;
        out.is_link = true;
        out.size = st.node.size;
        out.size_known = (st.node.metadata_valid & pm::vfs::META_SIZE) != 0;
        out.mtime = st.node.mtime;
        return out;
    }
    if (st.node.type.empty()) {
        out.exists = false;
        return out;
    }
    out.exists = true;
    out.is_dir = st.node.type == "dir";
    out.size = st.node.size;
    out.size_known = (st.node.metadata_valid & pm::vfs::META_SIZE) != 0;
    out.mtime = st.node.mtime;
    return out;
}

std::string parent_path_posix(std::string_view path)
{
    const auto slash = path.find_last_of('/');
    if (slash == std::string_view::npos)
        return {};
    return std::string(path.substr(0, slash));
}

std::string stem_and_ext(std::string_view name, std::string& ext)
{
    const auto dot = name.find_last_of('.');
    if (dot == std::string_view::npos || dot == 0) {
        ext.clear();
        return std::string(name);
    }
    ext = std::string(name.substr(dot));
    return std::string(name.substr(0, dot));
}

const char* kCopyWords[] = {
    "copy",
    "kopie",
    "copia",
    "copie",
    "\u0646\u0633\u062e\u0629",
    "\u526f\u672c",
};

bool suffix_eq(std::string_view text, std::size_t end, std::string_view mark)
{
    if (end < mark.size())
        return false;
    for (std::size_t i = 0; i < mark.size(); ++i) {
        unsigned char a = static_cast<unsigned char>(text[end - mark.size() + i]);
        unsigned char b = static_cast<unsigned char>(mark[i]);
        if (a >= 'A' && a <= 'Z')
            a = static_cast<unsigned char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z')
            b = static_cast<unsigned char>(b - 'A' + 'a');
        if (a != b)
            return false;
    }
    return true;
}

bool strip_marked_number(std::string& stem, std::string_view mark, bool paren)
{
    if (paren) {
        if (stem.empty() || stem.back() != ')')
            return false;
    }
    std::size_t i = paren ? stem.size() - 1 : stem.size();
    const std::size_t digits_end = i;
    while (i > 0 && stem[i - 1] >= '0' && stem[i - 1] <= '9')
        --i;
    if (i == digits_end || i < mark.size() || !suffix_eq(stem, i, mark))
        return false;
    const std::size_t keep = i - mark.size();
    if (keep == 0)
        return false;
    stem.resize(keep);
    return true;
}

void strip_copy_suffixes(std::string& stem)
{
    bool stripped = true;
    while (stripped) {
        stripped = false;
        for (const char* word : kCopyWords) {
            const std::string under = std::string("_") + word + "_";
            const std::string wrapped = std::string(" (") + word + " ";
            if (strip_marked_number(stem, under, false)
                || strip_marked_number(stem, wrapped, true)) {
                stripped = true;
                break;
            }
        }
    }
}

std::string copy_word()
{
    std::string lang = "en";
    nlohmann::json appearance;
    std::string err;
    if (media::settings::load_subtree("appearance", appearance, err)
        && appearance.is_object()
        && appearance.contains("display_language")
        && appearance["display_language"].is_string()) {
        lang = appearance["display_language"].get<std::string>();
    }
    lang = media::strutil::lower_ascii(std::move(lang));
    if (lang.size() > 2)
        lang.resize(2);
    if (lang == "de")
        return "kopie";
    if (lang == "es" || lang == "it")
        return "copia";
    if (lang == "fr")
        return "copie";
    if (lang == "ar")
        return "\u0646\u0633\u062e\u0629";
    if (lang == "zh")
        return "\u526f\u672c";
    return "copy";
}

bool vfs_session(std::string& base, std::string& bearer, std::string& err)
{
    return detail::cms_session(base, bearer, err);
}

bool local_fs_path(std::string_view uri, fs::path& out, std::string& err, Issue& issue)
{
    try {
        out = media::path::path_from_utf8(std::string(uri));
        return true;
    } catch (...) {
        err = "Invalid path encoding.";
        issue = Issue::PathInvalid;
        return false;
    }
}

std::string generic_path(std::string_view spec)
{
    std::string out;
    out.reserve(spec.size());
    for (char c : spec)
        out.push_back(c == '\\' ? '/' : c);
    return out;
}

std::string leaf_of(std::string_view spec)
{
    const std::string g = generic_path(spec);
    const auto slash = g.find_last_of('/');
    if (slash == std::string::npos)
        return g;
    if (slash + 1 >= g.size())
        return {};
    return g.substr(slash + 1);
}

bool glob_hits(std::string_view path, std::string_view pattern)
{
    const std::string path_g = generic_path(path);
    const std::string pat_g = generic_path(pattern);
    if (media::path_matches_path_glob(path_g, pat_g))
        return true;
    const std::string leaf = leaf_of(path_g);
    return !leaf.empty() && media::path_matches_path_glob(leaf, pat_g);
}

bool globs_allow(std::string_view path, bool is_dir, const FilterSpec& filter)
{
    for (const auto& pat : filter.exclude) {
        if (glob_hits(path, pat))
            return false;
    }
    if (is_dir || filter.include.empty())
        return true;
    for (const auto& pat : filter.include) {
        if (glob_hits(path, pat))
            return true;
    }
    return false;
}

bool keep_walk(std::string_view path, bool is_dir, const FilterSpec& filter)
{
    const FilterChoice choice = filter_choice(path, is_dir, filter);
    return is_dir ? choice.descend : choice.take;
}

DestInfo vfs_stat(std::string_view uri)
{
    DestInfo out;
    VfsBrowse address;
    if (!parse_vfs_browse(uri, address)) {
        out.err = "Invalid vfs:// location.";
        return out;
    }
    const auto st = Client::stat(address);
    out.ok = st.ok;
    out.exists = st.exists;
    out.is_dir = st.is_dir;
    out.size = st.size;
    out.size_known = st.ok && st.exists && !st.is_dir;
    out.mtime = st.mtime;
    out.err = st.err;
    if (!st.ok && st.http)
        out.issue = from_http(st.http);
    return out;
}

struct ChildEntry {
    std::string uri;
    std::string name;
    bool is_dir = false;
};

std::vector<ChildEntry> list_children(
    std::string_view folder,
    std::string& err,
    Issue& issue,
    bool& cancelled,
    const CollectHooks& hooks)
{
    std::vector<ChildEntry> out;
    issue = Issue::None;
    cancelled = false;
    if (hooks.poll && !hooks.poll()) {
        cancelled = true;
        return out;
    }
    switch (classify(folder)) {
    case Kind::Ssh:
    case Kind::Ftp:
    case Kind::Archive:
    case Kind::Vfs:
    case Kind::None: {
        if (classify(folder) == Kind::Vfs)
            ensure_panel_backends();
        else
            ensure_builtin_backends();
        OperationContext ctx;
        if (hooks.poll) {
            const auto poll = hooks.poll;
            ctx.cancelled = [poll]() { return !poll(); };
        }
        const auto listed = default_runtime().list(folder, ctx);
        if (listed.error) {
            if (listed.error.code == "ECANCELED") {
                cancelled = true;
                return out;
            }
            err = listed.error.message.empty() ? listed.error.code : listed.error.message;
            issue = issue_from_vfs_error(listed.error);
            return out;
        }
        for (const auto& entry : listed.entries) {
            if (hooks.poll && !hooks.poll()) {
                cancelled = true;
                return out;
            }
            if (entry.name.empty() || entry.name == "." || entry.name == "..")
                continue;
            ChildEntry child;
            child.name = entry.name;
            child.is_dir = entry.type == "dir";
            if (classify(folder) == Kind::None) {
                child.uri = entry.path.empty() ? join_dest(folder, entry.name) : entry.path;
            } else {
                child.uri = join_dest(folder, entry.name);
            }
            if (child.uri.empty()) {
                err = "Could not build a child uri.";
                issue = Issue::Failed;
                return out;
            }
            if (classify(folder) == Kind::None && hooks.touch)
                hooks.touch(child.uri);
            out.push_back(std::move(child));
        }
        return out;
    }
    case Kind::Mtp: {
        if (const MtpAdapter* adapter = mtp_adapter();
            adapter && adapter->list_children) {
            const auto listed = adapter->list_children(folder, err, issue);
            for (const auto& entry : listed) {
                if (entry.name.empty()
                    || entry.name == "."
                    || entry.name == "..") {
                    continue;
                }
                ChildEntry child;
                child.name = entry.name;
                child.is_dir = entry.is_dir;
                child.uri = entry.uri;
                out.push_back(std::move(child));
            }
            return out;
        }
        err = "MTP copy is not available in this build.";
        issue = Issue::Failed;
        return out;
    }
    }
    err = "Unsupported location.";
    issue = Issue::Failed;
    return out;
}

void collect_into(
    std::string_view src,
    std::string dest,
    std::vector<CopyNode>& out,
    std::vector<CollectFault>& faults,
    const FilterSpec& filter,
    int depth,
    const CollectHooks& hooks,
    bool& cancelled,
    std::unordered_set<std::string>& seen)
{
    auto fault = [&](Issue issue, std::string detail) {
        CollectFault row;
        row.issue = issue;
        row.src = std::string(src);
        row.dest = dest;
        row.detail = std::move(detail);
        faults.push_back(std::move(row));
    };
    auto raise = [&](Issue issue, const std::string& detail) -> CollectAction {
        if (!hooks.fault) {
            fault(issue, detail);
            return CollectAction::Skip;
        }
        return hooks.fault(issue, src, dest, detail);
    };
    if (hooks.poll && !hooks.poll()) {
        cancelled = true;
        return;
    }
    if (depth > 64) {
        const CollectAction action = raise(
            Issue::Failed, "Folder is nested too deep to copy.");
        if (action == CollectAction::Stop)
            cancelled = true;
        return;
    }
    DestInfo st;
    for (;;) {
        if (hooks.poll && !hooks.poll()) {
            cancelled = true;
            return;
        }
        st = dest_stat(src);
        if (st.ok && st.exists)
            break;
        const Issue issue = !st.ok
            ? (st.issue != Issue::None ? st.issue : Issue::Failed)
            : Issue::NotFound;
        const std::string detail = !st.ok
            ? (st.err.empty() ? "Unable to read the source." : st.err)
            : "Source not found.";
        const CollectAction action = raise(issue, detail);
        if (action == CollectAction::Retry)
            continue;
        if (action == CollectAction::Stop)
            cancelled = true;
        return;
    }
    if (st.is_link) {
        const CollectAction action = raise(Issue::PathInvalid, "A link is not followed.");
        if (action == CollectAction::Stop)
            cancelled = true;
        return;
    }
    // Optional VCS skip (FilterSpec::skip_vcs, default true). Not the same as
    // `.gitignore` — that file never lists `.git` itself.
    auto is_vcs_dir = [](std::string_view name) {
        if (name.size() < 3 || name.front() != '.')
            return false;
        const std::string lower = media::strutil::lower_ascii(std::string(name));
        return lower == ".git" || lower == ".svn" || lower == ".hg";
    };
    if (filter.skip_vcs && st.is_dir && is_vcs_dir(leaf_name(src)))
        return;
    if (!keep_walk(src, st.is_dir, filter))
        return;
    if (hooks.visit && !hooks.visit(src, st.is_dir)) {
        cancelled = true;
        return;
    }
    if (!st.is_dir) {
        CopyNode node;
        node.src = std::string(src);
        node.dest = std::move(dest);
        node.size = st.size;
        out.push_back(std::move(node));
        return;
    }
    if (classify(src) == Kind::None) {
        if (classify(dest) == Kind::None) {
            const fs::path src_path = media::path::path_from_utf8(std::string(src));
            const fs::path dest_path = media::path::path_from_utf8(dest);
            auto resolved = [](const fs::path& path) {
                std::error_code ec;
                fs::path canon = fs::weakly_canonical(path, ec);
                if (!ec)
                    return canon;
                fs::path abs = fs::absolute(path, ec);
                if (ec)
                    abs = path;
                return abs.lexically_normal();
            };
            const std::string rel = resolved(dest_path).lexically_relative(resolved(src_path)).generic_string();
            if (!rel.empty() && rel != ".." && rel.rfind("../", 0) != 0) {
                const CollectAction action = raise(
                    Issue::PathInvalid, "Cannot copy a folder into itself.");
                if (action == CollectAction::Stop)
                    cancelled = true;
                return;
            }
        }
        const fs::path src_path = media::path::path_from_utf8(std::string(src));
#if defined(_WIN32)
        BY_HANDLE_FILE_INFORMATION info{};
        const HANDLE handle = CreateFileW(
            src_path.c_str(),
            0,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS,
            nullptr);
        if (handle != INVALID_HANDLE_VALUE) {
            if (GetFileInformationByHandle(handle, &info)) {
                const std::string id = std::to_string(info.dwVolumeSerialNumber) + ":"
                    + std::to_string(info.nFileIndexHigh) + ":"
                    + std::to_string(info.nFileIndexLow);
                if (!seen.insert(id).second) {
                    CloseHandle(handle);
                    const CollectAction action = raise(
                        Issue::PathInvalid, "This folder links back to a parent.");
                    if (action == CollectAction::Stop)
                        cancelled = true;
                    return;
                }
            }
            CloseHandle(handle);
        }
#else
        struct stat st {};
        if (::stat(src_path.c_str(), &st) == 0) {
            const std::string id = std::to_string(st.st_dev) + ":" + std::to_string(st.st_ino);
            if (!seen.insert(id).second) {
                const CollectAction action = raise(
                    Issue::PathInvalid, "This folder links back to a parent.");
                if (action == CollectAction::Stop)
                    cancelled = true;
                return;
            }
        }
#endif
    }
    std::vector<ChildEntry> children;
    for (;;) {
        std::string list_err;
        Issue list_issue = Issue::None;
        bool list_cancelled = false;
        children = list_children(src, list_err, list_issue, list_cancelled, hooks);
        if (list_cancelled) {
            cancelled = true;
            return;
        }
        if (list_err.empty())
            break;
        const Issue issue = list_issue != Issue::None ? list_issue : Issue::Failed;
        const CollectAction action = raise(issue, list_err);
        if (action == CollectAction::Retry)
            continue;
        if (action == CollectAction::Stop) {
            cancelled = true;
            return;
        }
        if (children.empty())
            return;
        break;
    }
    CopyNode dir;
    dir.src = std::string(src);
    dir.dest = dest;
    dir.is_dir = true;
    dir.remove_after = filter_choice(src, true, filter).take;
    out.push_back(std::move(dir));
    for (const auto& child : children) {
        if (cancelled)
            return;
        if (filter.skip_vcs && child.is_dir && is_vcs_dir(child.name))
            continue;
        const std::string child_dest = join_dest(dest, child.name);
        if (child_dest.empty()) {
            const CollectAction action = raise(
                Issue::PathInvalid, "The destination is empty.");
            if (action == CollectAction::Stop) {
                cancelled = true;
                return;
            }
            continue;
        }
        collect_into(
            child.uri,
            child_dest,
            out,
            faults,
            filter,
            depth + 1,
            hooks,
            cancelled,
            seen);
    }
}

void discard_owned_temp(const fs::path& part)
{
    std::error_code ec;
    fs::remove(part, ec);
}

/// A name this operation created with CREATE_NEW / O_EXCL. Never a caller's `.part`.
fs::path create_exclusive_temp(const fs::path& dest, std::string& err)
{
    std::error_code ec;
    const fs::path dir = dest.parent_path().empty() ? fs::path(".") : dest.parent_path();
    fs::create_directories(dir, ec);
    if (ec) {
        err = ec.message();
        return {};
    }
    static std::atomic<std::uint64_t> seq{0};
#if defined(_WIN32)
    const auto pid = static_cast<unsigned long>(GetCurrentProcessId());
#else
    const auto pid = static_cast<unsigned long>(::getpid());
#endif
    for (int attempt = 0; attempt < 32; ++attempt) {
        const auto n = seq.fetch_add(1, std::memory_order_relaxed);
        const fs::path part = dir / (".tanit-copy-" + std::to_string(pid) + "-" + std::to_string(n) + ".tmp");
#if defined(_WIN32)
        const HANDLE handle = CreateFileW(
            part.c_str(),
            GENERIC_WRITE,
            0,
            nullptr,
            CREATE_NEW,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (handle == INVALID_HANDLE_VALUE)
            continue;
        CloseHandle(handle);
        return part;
#else
        const int fd = ::open(part.c_str(), O_CREAT | O_EXCL | O_WRONLY, 0600);
        if (fd < 0)
            continue;
        ::close(fd);
        return part;
#endif
    }
    err = "Could not create a temporary file.";
    return {};
}

struct CommitResult {
    bool ok = false;
    bool keep_temp = false;
    Issue issue = Issue::None;
    std::string err;
};

/// Install `part` as `dest`. The previous destination stays until `ok` is set.
CommitResult commit_local_file(
    const fs::path& part,
    const fs::path& dest,
    bool allow_replace)
{
    CommitResult out;
    std::error_code ec;
    if (fs::is_directory(dest, ec)) {
        out.err = "Cannot overwrite directory.";
        out.issue = Issue::PathInvalid;
        return out;
    }
    ec.clear();
    const bool exists = fs::exists(dest, ec) && !ec;
    ec.clear();
    if (exists && !allow_replace) {
        out.err = "The destination appeared during the copy.";
        out.issue = Issue::Exists;
        return out;
    }
#if defined(_WIN32)
    if (exists) {
        if (ReplaceFileW(dest.c_str(), part.c_str(), nullptr, 0, nullptr, nullptr)) {
            out.ok = true;
            return out;
        }
        out.keep_temp = true;
        out.err = "Could not replace the destination (error "
            + std::to_string(GetLastError()) + ").";
        out.issue = Issue::Failed;
        return out;
    }
    if (MoveFileExW(part.c_str(), dest.c_str(), MOVEFILE_WRITE_THROUGH)) {
        out.ok = true;
        return out;
    }
    if (!allow_replace) {
        out.keep_temp = true;
        out.err = "Could not commit the destination (error "
            + std::to_string(GetLastError()) + ").";
        out.issue = Issue::Exists;
        return out;
    }
    if (ReplaceFileW(dest.c_str(), part.c_str(), nullptr, 0, nullptr, nullptr)) {
        out.ok = true;
        return out;
    }
    out.keep_temp = true;
    out.err = "Could not commit the destination (error "
        + std::to_string(GetLastError()) + ").";
    out.issue = Issue::Failed;
    return out;
#else
    if (!allow_replace) {
        if (::link(part.c_str(), dest.c_str()) == 0) {
            std::error_code drop;
            fs::remove(part, drop);
            out.ok = true;
            return out;
        }
        if (errno == EEXIST) {
            out.err = "The destination appeared during the copy.";
            out.issue = Issue::Exists;
            return out;
        }
        out.keep_temp = true;
        out.err = "Could not commit the destination.";
        out.issue = Issue::Failed;
        return out;
    }
    fs::rename(part, dest, ec);
    if (!ec) {
        out.ok = true;
        return out;
    }
    out.keep_temp = true;
    out.err = ec.message().empty() ? "Could not commit the destination." : ec.message();
    out.issue = Issue::Failed;
    return out;
#endif
}

bool stream_closed(std::fstream& file, std::string& err)
{
    file.flush();
    if (!file) {
        err = "Could not finish writing the local destination.";
        return false;
    }
    file.close();
    if (file.fail()) {
        err = "Could not finish writing the local destination.";
        return false;
    }
    return true;
}

bool stream_closed(std::ofstream& file, std::string& err)
{
    file.flush();
    if (!file) {
        err = "Could not finish writing the local destination.";
        return false;
    }
    file.close();
    if (file.fail()) {
        err = "Could not finish writing the local destination.";
        return false;
    }
    return true;
}

bool is_leftover_dir(const std::error_code& ec)
{
    if (ec == std::errc::directory_not_empty)
        return true;
#if defined(_WIN32)
    if (ec.category() == std::system_category() && ec.value() == ERROR_DIR_NOT_EMPTY)
        return true;
#endif
    return false;
}

bool is_cross_device(const std::error_code& ec)
{
    if (ec == std::errc::cross_device_link)
        return true;
#if defined(_WIN32)
    if (ec.category() == std::system_category() && ec.value() == ERROR_NOT_SAME_DEVICE)
        return true;
#endif
    return false;
}

CopyResult write_local_bytes(
    std::string_view dest_file,
    const std::uint8_t* data,
    std::size_t size)
{
    CopyResult out;
    const fs::path path = media::path::path_from_utf8(std::string(dest_file));
    const fs::path part = create_exclusive_temp(path, out.err);
    if (part.empty()) {
        out.issue = Issue::Failed;
        return out;
    }
    std::ofstream file(part, std::ios::binary | std::ios::trunc);
    if (!file) {
        discard_owned_temp(part);
        out.err = "Could not write the local destination.";
        out.issue = Issue::AccessDenied;
        return out;
    }
    if (size > 0 && data != nullptr)
        file.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
    if (!stream_closed(file, out.err)) {
        discard_owned_temp(part);
        out.issue = Issue::Failed;
        return out;
    }
    std::error_code ec;
    const auto got = fs::file_size(part, ec);
    if (ec || got != size) {
        discard_owned_temp(part);
        out.err = ec ? ec.message() : "Could not finish writing the local destination.";
        out.issue = Issue::Failed;
        return out;
    }
    const CommitResult committed = commit_local_file(part, path, true);
    if (!committed.ok) {
        if (!committed.keep_temp)
            discard_owned_temp(part);
        out.err = committed.err;
        out.issue = committed.issue == Issue::None ? Issue::Failed : committed.issue;
        return out;
    }
    out.ok = true;
    out.bytes = size;
    return out;
}

bool leaf_segment_ok(std::string_view leaf)
{
    if (leaf.empty() || leaf == "." || leaf == "..")
        return false;
    for (unsigned char c : leaf) {
        if (c < 0x20 || c == 0x7f || c == '/')
            return false;
#if defined(_WIN32)
        if (c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|')
            return false;
#endif
    }
#if defined(_WIN32)
    if (leaf.back() == '.' || leaf.back() == ' ')
        return false;
    std::string stem(leaf);
    const auto dot = stem.find('.');
    if (dot != std::string::npos)
        stem.resize(dot);
    for (char& c : stem)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul")
        return false;
    if (stem.size() == 4
        && (stem.compare(0, 3, "com") == 0 || stem.compare(0, 3, "lpt") == 0)
        && stem[3] >= '1' && stem[3] <= '9')
        return false;
#endif
    return true;
}

} // namespace

bool rule_matches(const FilterSpec::Rule& rule, std::string_view path, bool is_dir)
{
    if (!rule.enabled || rule.pattern.empty())
        return false;
    const pm::filters::PatternList list = pm::filters::parse_gitignore(rule.pattern);
    if (list.patterns.empty())
        return false;
    const std::string generic = generic_path(path);
    auto hit = [&](std::string_view rel) {
        if (rel.empty())
            return false;
        return pm::filters::last_match(list, rel, is_dir) != nullptr;
    };
    if (hit(generic))
        return true;
    for (std::size_t i = 0; i < generic.size(); ++i) {
        if (generic[i] == '/' && hit(std::string_view(generic).substr(i + 1)))
            return true;
    }
    return false;
}

bool project_ignored(std::string_view path, bool is_dir, const FilterSpec& filter)
{
    bool ignored = false;
    if (filter.mask != pm::filters::MaskKind::None)
        ignored = pm::filters::is_ignored(path, is_dir, filter.mask);
    if (!ignored && filter.use_npmignore)
        ignored = pm::filters::is_ignored_named(path, is_dir, ".npmignore");
    if (!ignored && filter.use_dockerignore)
        ignored = pm::filters::is_ignored_named(path, is_dir, ".dockerignore");
    if (!ignored && filter.use_dotignore)
        ignored = pm::filters::is_ignored_named(path, is_dir, ".ignore");
    return ignored;
}

FilterChoice filter_choice(std::string_view path, bool is_dir, const FilterSpec& filter)
{
    FilterChoice choice;
    if (!globs_allow(path, is_dir, filter))
        return FilterChoice{false, false};
    const bool masks = filter.mask != pm::filters::MaskKind::None
        || filter.use_npmignore
        || filter.use_dockerignore
        || filter.use_dotignore;
    if (!masks && filter.rules.empty())
        return choice;
    const bool ignored = masks && project_ignored(path, is_dir, filter);
    bool take = filter.mask_inverse
        ? (masks ? ignored : true)
        : (masks ? !ignored : true);
    int winner = -1;
    for (std::size_t i = 0; i < filter.rules.size(); ++i) {
        if (!rule_matches(filter.rules[i], path, is_dir))
            continue;
        take = filter.rules[i].include;
        winner = static_cast<int>(i);
    }
    choice.take = take;
    if (!is_dir) {
        choice.descend = false;
        return choice;
    }
    bool later_include = false;
    for (std::size_t j = static_cast<std::size_t>(winner + 1); j < filter.rules.size(); ++j) {
        const FilterSpec::Rule& rule = filter.rules[j];
        if (rule.enabled && rule.include && !rule.pattern.empty())
            later_include = true;
    }
    // Inverse delete removes ignored children of a directory that itself stays.
    choice.descend = take || later_include || filter.mask_inverse;
    return choice;
}

bool filter_accepts(std::string_view path, bool is_dir, const FilterSpec& filter)
{
    return filter_choice(path, is_dir, filter).take;
}

DestInfo dest_stat(std::string_view uri)
{
    switch (classify(uri)) {
    case Kind::Ssh:
    case Kind::Ftp:
    case Kind::Archive:
    case Kind::None: {
        ensure_builtin_backends();
        return dest_info_from_node(default_runtime().stat(uri));
    }
    case Kind::Vfs: {
        // Client::stat already goes through Runtime; keep its mtime (ms→s) conversion.
        return vfs_stat(uri);
    }
    case Kind::Mtp: {
        if (const MtpAdapter* adapter = mtp_adapter();
            adapter && adapter->dest_stat) {
            return adapter->dest_stat(uri);
        }
        DestInfo out;
        out.err = "MTP copy is not available in this build.";
        out.issue = Issue::Failed;
        return out;
    }
    }
    DestInfo out;
    out.err = "Unsupported location.";
    out.issue = Issue::Failed;
    return out;
}

SourceIdentity source_identity(std::string_view uri)
{
    SourceIdentity out;
    const DestInfo st = dest_stat(uri);
    if (!st.ok || !st.exists || st.is_dir || st.is_link)
        return out;
    out.size = st.size;
    out.size_known = st.size_known;
    out.mtime = st.mtime;
    if (classify(uri) != Kind::None) {
        out.mtime_known = st.mtime != 0;
        out.ok = out.size_known || out.mtime_known;
        return out;
    }
    const fs::path path = media::path::path_from_utf8(std::string(uri));
#if defined(_WIN32)
    const HANDLE handle = CreateFileW(
        path.c_str(),
        0,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS,
        nullptr);
    if (handle != INVALID_HANDLE_VALUE) {
        BY_HANDLE_FILE_INFORMATION info{};
        if (GetFileInformationByHandle(handle, &info)) {
            out.have_index = true;
            out.volume = info.dwVolumeSerialNumber;
            out.index = (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32)
                | info.nFileIndexLow;
            out.size = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32)
                | info.nFileSizeLow;
            out.size_known = true;
            ULARGE_INTEGER ticks{};
            ticks.LowPart = info.ftLastWriteTime.dwLowDateTime;
            ticks.HighPart = info.ftLastWriteTime.dwHighDateTime;
            out.mtime = static_cast<std::int64_t>(ticks.QuadPart);
            out.mtime_known = true;
        }
        CloseHandle(handle);
    }
#else
    struct stat st_buf {};
    if (::stat(path.c_str(), &st_buf) == 0) {
        out.have_index = true;
        out.volume = static_cast<std::uint64_t>(st_buf.st_dev);
        out.index = static_cast<std::uint64_t>(st_buf.st_ino);
        out.size = static_cast<std::uint64_t>(st_buf.st_size);
        out.size_known = true;
        out.mtime_known = true;
#if defined(__APPLE__)
        out.mtime = static_cast<std::int64_t>(st_buf.st_mtimespec.tv_sec) * 1000000000LL
            + static_cast<std::int64_t>(st_buf.st_mtimespec.tv_nsec);
#else
        out.mtime = static_cast<std::int64_t>(st_buf.st_mtim.tv_sec) * 1000000000LL
            + static_cast<std::int64_t>(st_buf.st_mtim.tv_nsec);
#endif
    }
#endif
    out.ok = out.have_index;
    return out;
}

bool same_source(const SourceIdentity& before, const SourceIdentity& after)
{
    if (!before.ok || !after.ok)
        return false;
    if (before.size_known && !after.size_known)
        return false;
    if (before.mtime_known && !after.mtime_known)
        return false;
    if (before.have_index && !after.have_index)
        return false;
    const bool size_ok = before.size_known && after.size_known;
    const bool time_ok = before.mtime_known && after.mtime_known;
    const bool index_ok = before.have_index && after.have_index;
    if (!size_ok && !time_ok && !index_ok)
        return false;
    if (size_ok && before.size != after.size)
        return false;
    if (time_ok && before.mtime != after.mtime)
        return false;
    if (before.have_index || after.have_index) {
        if (!index_ok
            || before.volume != after.volume
            || before.index != after.index)
            return false;
    }
    return true;
}

std::string leaf_name(std::string_view uri)
{
    switch (classify(uri)) {
    case Kind::Ssh: {
        ssh::Address address;
        if (!ssh::parse(uri, address) || address.segments.empty())
            return {};
        return address.segments.back();
    }
    case Kind::Ftp: {
        ftp::Address address;
        if (!ftp::parse(uri, address) || address.segments.empty())
            return {};
        return address.segments.back();
    }
    case Kind::Vfs: {
        VfsBrowse address;
        if (!parse_vfs_browse(uri, address) || address.path.empty())
            return {};
        const auto slash = address.path.find_last_of('/');
        return slash == std::string::npos
            ? address.path
            : address.path.substr(slash + 1);
    }
    case Kind::Mtp: {
        std::string text(uri);
        while (!text.empty() && (text.back() == '/' || text.back() == '\\'))
            text.pop_back();
        const auto slash = text.find_last_of('/');
        if (slash == std::string::npos || slash < 6)
            return {};
        return text.substr(slash + 1);
    }
    case Kind::Archive: {
        archive::Location location;
        if (!archive::parse(uri, location))
            return {};
        if (!location.inner.empty()) {
            const auto slash = location.inner.find_last_of('/');
            return slash == std::string::npos
                ? location.inner
                : location.inner.substr(slash + 1);
        }
        return media::path::path_to_utf8(location.archive.filename());
    }
    default:
        return media::path::path_to_utf8(media::path::path_from_utf8(std::string(uri)).filename());
    }
}

std::string join_dest(std::string_view dest_folder, std::string_view leaf)
{
    if (!leaf.empty() && !leaf_segment_ok(leaf))
        return {};
    if (leaf.empty())
        return std::string(dest_folder);
    switch (classify(dest_folder)) {
    case Kind::Ssh: {
        ssh::Address address;
        if (!ssh::parse(dest_folder, address))
            return {};
        ssh::set_remote_path(
            address,
            ssh::join_remote_path(address.path, leaf));
        return ssh::format(address);
    }
    case Kind::Ftp: {
        ftp::Address address;
        if (!ftp::parse(dest_folder, address))
            return {};
        ftp::set_remote_path(
            address,
            ftp::join_remote_path(address.path, leaf));
        return ftp::format(address);
    }
    case Kind::Vfs: {
        VfsBrowse address;
        if (!parse_vfs_browse(dest_folder, address))
            return {};
        if (address.path.empty())
            address.path = std::string(leaf);
        else
            address.path += "/" + std::string(leaf);
        return format_vfs_browse(address);
    }
    case Kind::Mtp: {
        std::string dest(dest_folder);
        while (!dest.empty() && (dest.back() == '/' || dest.back() == '\\'))
            dest.pop_back();
        dest += '/';
        dest += leaf;
        return dest;
    }
    case Kind::Archive: {
        archive::Location location;
        if (!archive::parse(dest_folder, location))
            return {};
        return archive::format(archive::child_of(location, leaf));
    }
    default: {
        fs::path dest = media::path::path_from_utf8(std::string(dest_folder));
        dest /= media::path::path_from_utf8(std::string(leaf));
        return media::path::path_to_utf8(dest);
    }
    }
}

std::string parent_uri(std::string_view uri)
{
    switch (classify(uri)) {
    case Kind::Ssh: {
        ssh::Address address;
        if (!ssh::parse(uri, address))
            return {};
        return ssh::format(ssh::parent_of(address));
    }
    case Kind::Ftp: {
        ftp::Address address;
        if (!ftp::parse(uri, address))
            return {};
        return ftp::format(ftp::parent_of(address));
    }
    case Kind::Vfs: {
        VfsBrowse address;
        if (!parse_vfs_browse(uri, address))
            return {};
        address.path = parent_path_posix(address.path);
        return format_vfs_browse(address);
    }
    case Kind::Mtp: {
        std::string text(uri);
        while (!text.empty()
            && (text.back() == '/' || text.back() == '\\')) {
            text.pop_back();
        }
        const auto slash = text.find_last_of('/');
        if (slash == std::string::npos || slash < 6)
            return {};
        return text.substr(0, slash);
    }
    case Kind::Archive: {
        archive::Location location;
        if (!archive::parse(uri, location))
            return {};
        if (location.inner.empty())
            return media::path::path_to_utf8(location.archive.parent_path());
        return archive::format(archive::parent_of(location));
    }
    default:
        return media::path::path_to_utf8(
            media::path::path_from_utf8(std::string(uri)).parent_path());
    }
}

std::string suggest_rename(std::string_view dest_uri)
{
    const std::string leaf = leaf_name(dest_uri);
    if (leaf.empty())
        return {};
    const std::string parent = parent_uri(dest_uri);
    std::string ext;
    std::string stem = stem_and_ext(leaf, ext);
    strip_copy_suffixes(stem);
    if (stem.empty())
        stem = stem_and_ext(leaf, ext);
    const std::string word = copy_word();
    for (int i = 1; i < 1000; ++i) {
        const std::string candidate = join_dest(
            parent,
            stem + "_" + word + "_" + std::to_string(i) + ext);
        const DestInfo info = dest_stat(candidate);
        if (info.ok && !info.exists)
            return candidate;
    }
    return {};
}

CopyResult ensure_dir(std::string_view uri)
{
    CopyResult out;
    switch (classify(uri)) {
    case Kind::Ssh:
    case Kind::Ftp:
    case Kind::Archive:
    case Kind::None: {
        ensure_builtin_backends();
        take_vfs_op(out, default_runtime().mkdir(uri));
        return out;
    }
    case Kind::Vfs: {
        ensure_panel_backends();
        take_vfs_op(out, default_runtime().mkdir(uri));
        return out;
    }
    case Kind::Mtp:
        if (const MtpAdapter* adapter = mtp_adapter();
            adapter && adapter->ensure_dir) {
            return adapter->ensure_dir(uri);
        }
        out.err = "MTP copy is not available in this build.";
        out.issue = Issue::Failed;
        return out;
    }
    out.err = "Unsupported location.";
    out.issue = Issue::Failed;
    return out;
}

CopyResult create_empty_file(std::string_view uri)
{
    CopyResult out;
    const std::string parent = parent_uri(uri);
    if (!parent.empty()) {
        const CopyResult made = ensure_dir(parent);
        if (!made.ok)
            return made;
    }
    switch (classify(uri)) {
    case Kind::Ssh:
    case Kind::Ftp:
    case Kind::Archive:
    case Kind::None: {
        ensure_builtin_backends();
        take_vfs_op(out, default_runtime().touch(uri));
        return out;
    }
    case Kind::Vfs: {
        ensure_panel_backends();
        take_vfs_op(out, default_runtime().touch(uri));
        return out;
    }
    case Kind::Mtp:
        out.err = "Touch is not available for MTP yet.";
        out.issue = Issue::Failed;
        return out;
    }
    out.err = "Unsupported location.";
    out.issue = Issue::Failed;
    return out;
}

Issue issue_from_error(const std::error_code& ec)
{
    return from_ec(ec);
}

CollectResult collect_copy_at(
    std::string_view src,
    std::string_view dest,
    const FilterSpec& filter,
    const CollectHooks& hooks)
{
    CollectResult out;
    if (dest.empty()) {
        out.err = "The destination is empty.";
        out.issue = Issue::PathInvalid;
        return out;
    }
    std::unordered_set<std::string> seen;
    collect_into(
        src, std::string(dest), out.nodes, out.faults, filter, 0, hooks, out.cancelled, seen);
    return out;
}

CollectResult collect_copy_nodes(
    std::string_view src,
    std::string_view dest_folder,
    const FilterSpec& filter,
    const CollectHooks& hooks)
{
    CollectResult out;
    std::string leaf = leaf_name(src);
    if (leaf.empty() && classify(src) == Kind::None) {
        std::string path_err;
        Issue path_issue = Issue::None;
        fs::path path;
        if (!local_fs_path(src, path, path_err, path_issue)) {
            out.err = path_err.empty() ? "Invalid path encoding." : path_err;
            out.issue = path_issue != Issue::None ? path_issue : Issue::PathInvalid;
            return out;
        }
        leaf = media::path::path_to_utf8(path.filename());
    }
    if (leaf.empty() && classify(src) == Kind::Vfs) {
        VfsBrowse address;
        if (parse_vfs_browse(src, address))
            leaf = address.mount;
    }
    if (leaf.empty() && classify(src) == Kind::Ssh) {
        ssh::Address address;
        if (ssh::parse(src, address))
            leaf = address.host;
    }
    if (leaf.empty() && classify(src) == Kind::Ftp) {
        ftp::Address address;
        if (ftp::parse(src, address))
            leaf = address.host;
    }
    if (leaf.empty()) {
        out.err = "Source has no file name.";
        out.issue = Issue::Failed;
        return out;
    }
    const std::string dest = join_dest(dest_folder, leaf);
    if (dest.empty()) {
        out.err = "Could not build the destination path.";
        out.issue = Issue::Failed;
        return out;
    }
    return collect_copy_at(src, dest, filter, hooks);
}

bool stop_now(const CancelCheck& cancel)
{
    return static_cast<bool>(cancel) && cancel();
}

void take_ssh(CopyResult& out, const ssh::OpResult& put)
{
    out.ok = put.ok;
    out.cancelled = put.cancelled;
    out.err = put.err;
    out.issue = from_ssh(put.fail);
}

void take_ftp(CopyResult& out, const ftp::OpResult& put)
{
    out.ok = put.ok;
    out.cancelled = put.cancelled;
    out.err = put.err;
    out.issue = from_ftp(put.fail);
}

[[nodiscard]] bool same_local_file(const fs::path& a, const fs::path& b)
{
#if defined(_WIN32)
    const auto open_info = [](const fs::path& path, BY_HANDLE_FILE_INFORMATION& info) -> bool {
        const HANDLE handle = CreateFileW(
            path.c_str(),
            0,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS,
            nullptr);
        if (handle == INVALID_HANDLE_VALUE)
            return false;
        const BOOL ok = GetFileInformationByHandle(handle, &info);
        CloseHandle(handle);
        return ok != FALSE;
    };
    BY_HANDLE_FILE_INFORMATION left{};
    BY_HANDLE_FILE_INFORMATION right{};
    if (!open_info(a, left) || !open_info(b, right))
        return false;
    return left.dwVolumeSerialNumber == right.dwVolumeSerialNumber
        && left.nFileIndexHigh == right.nFileIndexHigh
        && left.nFileIndexLow == right.nFileIndexLow;
#else
    std::error_code ec;
    const auto sa = fs::equivalent(a, b, ec);
    return !ec && sa;
#endif
}

namespace {

bool local_bytes_match(
    const fs::path& left,
    const fs::path& right,
    const CancelCheck& cancel,
    bool& cancelled,
    std::string& err)
{
    cancelled = false;
    std::ifstream a(left, std::ios::binary);
    std::ifstream b(right, std::ios::binary);
    if (!a || !b) {
        err = "Could not read the copy back.";
        return false;
    }
    constexpr std::size_t k_buf = 256u * 1024u;
    std::vector<char> left_buf(k_buf);
    std::vector<char> right_buf(k_buf);
    for (;;) {
        if (stop_now(cancel)) {
            cancelled = true;
            err = "Cancelled";
            return false;
        }
        a.read(left_buf.data(), static_cast<std::streamsize>(left_buf.size()));
        b.read(right_buf.data(), static_cast<std::streamsize>(right_buf.size()));
        const auto got_left = a.gcount();
        const auto got_right = b.gcount();
        if (got_left != got_right
            || (got_left > 0 && std::memcmp(left_buf.data(), right_buf.data(), static_cast<std::size_t>(got_left)) != 0)) {
            err = "Destination does not match the source.";
            return false;
        }
        if (got_left <= 0)
            break;
    }
    if (a.bad() || b.bad()) {
        err = "Could not read the copy back.";
        return false;
    }
    return true;
}

bool local_prefix_matches(
    const fs::path& source,
    const fs::path& dest,
    std::uint64_t bytes,
    const CancelCheck& cancel,
    bool& cancelled,
    std::string& err)
{
    cancelled = false;
    std::ifstream src(source, std::ios::binary);
    std::ifstream out(dest, std::ios::binary);
    if (!src || !out) {
        err = "Could not read the existing destination.";
        return false;
    }
    constexpr std::size_t k_buf = 256u * 1024u;
    std::vector<char> left_buf(k_buf);
    std::vector<char> right_buf(k_buf);
    std::uint64_t left = bytes;
    while (left > 0) {
        if (stop_now(cancel)) {
            cancelled = true;
            err = "Cancelled";
            return false;
        }
        const std::size_t want = static_cast<std::size_t>(
            (std::min)(left, static_cast<std::uint64_t>(k_buf)));
        src.read(left_buf.data(), static_cast<std::streamsize>(want));
        out.read(right_buf.data(), static_cast<std::streamsize>(want));
        const auto got_left = src.gcount();
        const auto got_right = out.gcount();
        if (got_left != got_right
            || got_left != static_cast<std::streamsize>(want)
            || std::memcmp(left_buf.data(), right_buf.data(), static_cast<std::size_t>(got_left)) != 0) {
            err = "The existing file does not match the source.";
            return false;
        }
        left -= static_cast<std::uint64_t>(got_left);
    }
    if (src.bad() || out.bad()) {
        err = "Could not read the existing destination.";
        return false;
    }
    return true;
}

bool local_tail_matches(
    const fs::path& source,
    const fs::path& dest,
    std::uint64_t offset,
    const CancelCheck& cancel,
    bool& cancelled,
    std::string& err)
{
    cancelled = false;
    std::ifstream src(source, std::ios::binary);
    std::ifstream out(dest, std::ios::binary);
    if (!src || !out) {
        err = "Could not read the copy back.";
        return false;
    }
    out.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!out) {
        err = "Destination does not match the source.";
        return false;
    }
    constexpr std::size_t k_buf = 256u * 1024u;
    std::vector<char> left_buf(k_buf);
    std::vector<char> right_buf(k_buf);
    for (;;) {
        if (stop_now(cancel)) {
            cancelled = true;
            err = "Cancelled";
            return false;
        }
        src.read(left_buf.data(), static_cast<std::streamsize>(left_buf.size()));
        out.read(right_buf.data(), static_cast<std::streamsize>(right_buf.size()));
        const auto got_left = src.gcount();
        const auto got_right = out.gcount();
        if (got_left != got_right
            || (got_left > 0 && std::memcmp(left_buf.data(), right_buf.data(), static_cast<std::size_t>(got_left)) != 0)) {
            err = "Destination does not match the source.";
            return false;
        }
        if (got_left <= 0)
            break;
    }
    if (src.bad() || out.bad()) {
        err = "Could not read the copy back.";
        return false;
    }
    return true;
}

} // namespace

[[nodiscard]] CopyResult copy_local_resume(
    const fs::path& from,
    const fs::path& to,
    CopyWriteMode write_mode,
    const ByteProgress& on_progress,
    const CancelCheck& cancel,
    bool verify)
{
    CopyResult out;
    std::error_code ec;
    if (fs::is_directory(to, ec)) {
        out.err = "Cannot overwrite directory.";
        out.issue = Issue::PathInvalid;
        return out;
    }
    if (same_local_file(from, to)) {
        out.err = "Source and destination are the same file.";
        out.issue = Issue::PathInvalid;
        return out;
    }
    const bool create_only = write_mode == CopyWriteMode::Create;
    if (create_only) {
        if (fs::exists(to, ec) && !ec) {
            out.err = "The destination appeared during the copy.";
            out.issue = Issue::Exists;
            return out;
        }
        ec.clear();
        write_mode = CopyWriteMode::Replace;
    }

    const std::uint64_t src_size = fs::file_size(from, ec);
    if (ec) {
        out.err = ec.message();
        out.issue = from_ec(ec);
        return out;
    }
    std::uint64_t dest_size = 0;
    if (fs::exists(to, ec) && !ec)
        dest_size = fs::file_size(to, ec);
    ec.clear();

    CopyWriteMode mode = write_mode;
    if (mode == CopyWriteMode::Reget) {
        if (dest_size == 0) {
            mode = CopyWriteMode::Replace;
        } else if (src_size <= dest_size) {
            out.err = "Reget cannot continue. The destination is not a shorter copy of the source.";
            out.issue = Issue::Failed;
            return out;
        } else {
            bool cancelled = false;
            if (!local_prefix_matches(from, to, dest_size, cancel, cancelled, out.err)) {
                out.cancelled = cancelled;
                if (out.err.empty())
                    out.err = "The existing file does not match the source.";
                out.issue = cancelled ? Issue::None : Issue::Failed;
                return out;
            }
        }
    }

    if (mode == CopyWriteMode::Replace) {
        if (stop_now(cancel)) {
            out.cancelled = true;
            out.err = "Cancelled";
            return out;
        }
        const fs::path parent = to.parent_path();
        if (!parent.empty()) {
            ec.clear();
            fs::create_directories(parent, ec);
            if (ec) {
                out.err = ec.message();
                out.issue = from_ec(ec);
                return out;
            }
        }
        const fs::path part = create_exclusive_temp(to, out.err);
        if (part.empty()) {
            out.issue = Issue::Failed;
            return out;
        }
        std::ifstream in(from, std::ios::binary);
        std::ofstream file(part, std::ios::binary | std::ios::trunc);
        if (!in || !file) {
            discard_owned_temp(part);
            out.err = "Could not open the local source.";
            out.issue = Issue::AccessDenied;
            return out;
        }
        constexpr std::size_t k_buf = 256u * 1024u;
        std::vector<char> buf(k_buf);
        std::uint64_t written = 0;
        while (in) {
            if (stop_now(cancel)) {
                file.close();
                discard_owned_temp(part);
                out.cancelled = true;
                out.err = "Cancelled";
                return out;
            }
            in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
            const auto n = in.gcount();
            if (n <= 0)
                break;
            file.write(buf.data(), n);
            if (!file) {
                file.close();
                discard_owned_temp(part);
                out.err = "Could not write the local destination.";
                out.issue = Issue::Failed;
                return out;
            }
            written += static_cast<std::uint64_t>(n);
            if (on_progress)
                on_progress(written, src_size);
        }
        if (in.bad() || !stream_closed(file, out.err) || written != src_size) {
            discard_owned_temp(part);
            if (out.err.empty())
                out.err = "Could not finish writing the local destination.";
            out.issue = Issue::Failed;
            return out;
        }
        const auto got = fs::file_size(part, ec);
        if (ec || got != src_size) {
            discard_owned_temp(part);
            out.err = ec ? ec.message() : "Could not finish writing the local destination.";
            out.issue = Issue::Failed;
            return out;
        }
        if (verify) {
            bool cancelled = false;
            if (!local_bytes_match(from, part, cancel, cancelled, out.err)) {
                discard_owned_temp(part);
                if (cancelled) {
                    out.cancelled = true;
                    out.issue = Issue::None;
                } else {
                    out.issue = Issue::Failed;
                }
                return out;
            }
        }
        if (stop_now(cancel)) {
            discard_owned_temp(part);
            out.cancelled = true;
            out.err = "Cancelled";
            return out;
        }
        const CommitResult committed = commit_local_file(part, to, !create_only);
        if (!committed.ok) {
            if (!committed.keep_temp)
                discard_owned_temp(part);
            out.err = committed.err;
            out.issue = committed.issue == Issue::None ? Issue::Failed : committed.issue;
            return out;
        }
        out.ok = true;
        out.bytes = src_size;
        return out;
    }

    if (mode == CopyWriteMode::Append) {
        const fs::path parent = to.parent_path();
        if (!parent.empty()) {
            ec.clear();
            fs::create_directories(parent, ec);
            if (ec) {
                out.err = ec.message();
                out.issue = from_ec(ec);
                return out;
            }
        }
        const fs::path part = create_exclusive_temp(to, out.err);
        if (part.empty()) {
            out.issue = Issue::Failed;
            return out;
        }
        std::ofstream file(part, std::ios::binary | std::ios::trunc);
        if (!file) {
            discard_owned_temp(part);
            out.err = "Could not write the local destination.";
            out.issue = Issue::AccessDenied;
            return out;
        }
        const std::uint64_t total = dest_size + src_size;
        std::uint64_t written = 0;
        auto pump = [&](const fs::path& piece) -> bool {
            std::ifstream input(piece, std::ios::binary);
            if (!input) {
                out.err = "Could not open the local source.";
                out.issue = Issue::AccessDenied;
                return false;
            }
            constexpr std::size_t k_buf = 256u * 1024u;
            std::vector<char> buf(k_buf);
            while (input) {
                if (stop_now(cancel)) {
                    out.cancelled = true;
                    out.err = "Cancelled";
                    out.issue = Issue::None;
                    return false;
                }
                input.read(buf.data(), static_cast<std::streamsize>(buf.size()));
                const auto n = input.gcount();
                if (n <= 0)
                    break;
                file.write(buf.data(), n);
                if (!file) {
                    out.err = "Could not write the local destination.";
                    out.issue = Issue::Failed;
                    return false;
                }
                written += static_cast<std::uint64_t>(n);
                if (on_progress)
                    on_progress(written, total);
            }
            if (input.bad()) {
                out.err = "Could not read the local source.";
                out.issue = Issue::Failed;
                return false;
            }
            return true;
        };
        ec.clear();
        const bool have_dest = fs::exists(to, ec) && !ec;
        if ((have_dest && !pump(to)) || !pump(from) || !stream_closed(file, out.err) || written != total) {
            file.close();
            discard_owned_temp(part);
            if (!out.cancelled && out.issue == Issue::None)
                out.issue = Issue::Failed;
            if (out.err.empty())
                out.err = "Could not finish writing the local destination.";
            return out;
        }
        const CommitResult committed = commit_local_file(part, to, true);
        if (!committed.ok) {
            if (!committed.keep_temp)
                discard_owned_temp(part);
            out.err = committed.err;
            out.issue = committed.issue == Issue::None ? Issue::Failed : committed.issue;
            return out;
        }
        out.ok = true;
        out.bytes = written;
        return out;
    }

    const fs::path parent = to.parent_path();
    if (!parent.empty()) {
        ec.clear();
        fs::create_directories(parent, ec);
        if (ec) {
            out.err = ec.message();
            out.issue = from_ec(ec);
            return out;
        }
    }
    std::ifstream in(from, std::ios::binary);
    if (!in) {
        out.err = "Could not open the local source.";
        out.issue = Issue::AccessDenied;
        return out;
    }

    std::uint64_t skip = 0;
    std::fstream out_file;
    if (mode == CopyWriteMode::Reget) {
        skip = dest_size;
        in.seekg(static_cast<std::streamoff>(skip), std::ios::beg);
        if (!in) {
            out.err = "Reget failed; source seek missed the resume offset.";
            out.issue = Issue::Failed;
            return out;
        }
        out_file.open(to, std::ios::binary | std::ios::in | std::ios::out);
        if (!out_file) {
            out.err = "Could not open the local destination for reget.";
            out.issue = Issue::AccessDenied;
            return out;
        }
        out_file.seekp(static_cast<std::streamoff>(skip), std::ios::beg);
        if (!out_file) {
            out.err = "Reget failed; destination seek missed the resume offset.";
            out.issue = Issue::Failed;
            return out;
        }
    } else {
        out_file.open(to, std::ios::binary | std::ios::app);
        if (!out_file) {
            out.err = "Could not open the local destination for append.";
            out.issue = Issue::AccessDenied;
            return out;
        }
    }

    constexpr std::size_t k_buf = 256u * 1024u;
    std::vector<char> buf(k_buf);
    std::uint64_t done = mode == CopyWriteMode::Append ? dest_size : skip;
    const std::uint64_t total = mode == CopyWriteMode::Append
        ? (dest_size + src_size)
        : src_size;
    if (on_progress)
        on_progress(done, total);

    while (in) {
        if (stop_now(cancel)) {
            out.cancelled = true;
            out.err = "Cancelled";
            return out;
        }
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const auto got = in.gcount();
        if (got <= 0)
            break;
        out_file.write(buf.data(), got);
        if (!out_file) {
            out.err = "Could not write the local destination.";
            out.issue = Issue::Failed;
            return out;
        }
        done += static_cast<std::uint64_t>(got);
        if (on_progress)
            on_progress(done, total);
    }
    if (in.bad()) {
        out.err = "Could not read the local source.";
        out.issue = Issue::Failed;
        return out;
    }
    if (!stream_closed(out_file, out.err)) {
        out.issue = Issue::Failed;
        return out;
    }
    if (done != total) {
        out.err = "Could not finish writing the local destination.";
        out.issue = Issue::Failed;
        return out;
    }
    if (verify && mode == CopyWriteMode::Reget) {
        bool cancelled = false;
        if (!local_bytes_match(from, to, cancel, cancelled, out.err)) {
            if (cancelled)
                out.cancelled = true;
            else
                out.issue = Issue::Failed;
            return out;
        }
    }
    if (verify && mode == CopyWriteMode::Append) {
        bool cancelled = false;
        if (!local_tail_matches(from, to, dest_size, cancel, cancelled, out.err)) {
            if (cancelled)
                out.cancelled = true;
            else
                out.issue = Issue::Failed;
            return out;
        }
    }
    out.ok = true;
    out.bytes = done;
    return out;
}

namespace {

void confirm_dest_size(CopyResult& out, std::string_view dest_uri, std::uint64_t expected)
{
    if (!out.ok)
        return;
    const DestInfo st = dest_stat(dest_uri);
    if (!st.ok) {
        if (st.issue == Issue::NotFound) {
            out.ok = false;
            out.bytes = 0;
            out.err = "The destination is missing after the copy.";
            out.issue = Issue::NotFound;
        }
        return;
    }
    if (!st.exists) {
        out.ok = false;
        out.bytes = 0;
        out.err = "The destination is missing after the copy.";
        out.issue = Issue::NotFound;
        return;
    }
    if (st.is_dir || st.is_link) {
        out.ok = false;
        out.err = "The destination is not a file.";
        out.issue = Issue::PathInvalid;
        return;
    }
    if (!st.size_known)
        return;
    if (st.size != expected) {
        out.ok = false;
        out.bytes = st.size;
        out.err = "Destination size does not match the source.";
        out.issue = Issue::Failed;
    }
}

fs::path stage_file(std::string& err)
{
    std::error_code ec;
    const fs::path dir = fs::temp_directory_path(ec);
    if (ec) {
        err = ec.message();
        return {};
    }
    return create_exclusive_temp(dir / "stage.bin", err);
}

CopyResult deliver_local_to_vfs(
    const VfsBrowse& dest,
    const fs::path& local,
    std::uint64_t expected,
    const ByteProgress& on_progress,
    const CancelCheck& cancel,
    CopyWriteMode write_mode)
{
    CopyResult out;
    if (write_mode == CopyWriteMode::Create) {
        const DestInfo existing = dest_stat(format_vfs_browse(dest));
        if (!existing.ok && existing.issue != Issue::NotFound) {
            out.err = existing.err.empty() ? "Could not check the destination." : existing.err;
            out.issue = existing.issue == Issue::None ? Issue::Failed : existing.issue;
            return out;
        }
        if (existing.ok && existing.exists) {
            out.err = "The destination appeared during the copy.";
            out.issue = Issue::Exists;
            return out;
        }
    }
    if (stop_now(cancel)) {
        out.cancelled = true;
        out.err = "Cancelled";
        return out;
    }
    if (pm::node::is_device_mount(dest.mount)) {
        const auto put = pm::vfs::phone::write_file(
            dest.mount,
            dest.path,
            local,
            [&](std::uint64_t have, std::uint64_t total) {
                if (on_progress)
                    on_progress(have, total);
            },
            cancel);
        out.ok = put.ok;
        out.err = put.err;
        if (!put.ok) {
            if (cancel && cancel()) {
                out.cancelled = true;
                out.err = "Cancelled";
            } else {
                out.issue = Issue::Failed;
            }
            return out;
        }
        out.bytes = expected;
        confirm_dest_size(out, format_vfs_browse(dest), expected);
        return out;
    }
    std::string base;
    std::string bearer;
    if (!vfs_session(base, bearer, out.err))
        return out;
    if (bearer.empty()) {
        out.err = "Sign in to upload to Tanit VFS.";
        return out;
    }
    if (stop_now(cancel)) {
        out.cancelled = true;
        out.err = "Cancelled";
        return out;
    }
    const auto upload = pm::cms::upload_vfs_file(
        base, bearer, local, dest.mount, dest.path);
    out.ok = upload.ok;
    out.err = upload.err;
    if (!upload.ok)
        out.issue = from_http(upload.http_status);
    else {
        out.bytes = expected;
        confirm_dest_size(out, format_vfs_browse(dest), expected);
    }
    return out;
}

} // namespace

CopyResult copy_file(
    std::string_view src,
    std::string_view dest_file,
    ByteProgress on_progress,
    CancelCheck cancel,
    CopyWriteMode write_mode,
    bool verify)
{
    CopyResult out;
    if (dest_file.empty()) {
        out.err = "The destination is empty.";
        out.issue = Issue::PathInvalid;
        return out;
    }
    if (stop_now(cancel)) {
        out.cancelled = true;
        out.err = "Cancelled";
        return out;
    }
    const auto same_place = [](std::string_view uri) {
        std::string folded(uri);
        while (folded.size() > 1 && (folded.back() == '/' || folded.back() == '\\'))
            folded.pop_back();
        for (char& ch : folded) {
            if (ch == '\\')
                ch = '/';
        }
        return folded;
    };
    if (!src.empty() && same_place(src) == same_place(dest_file)) {
        out.err = "Source and destination are the same file.";
        out.issue = Issue::PathInvalid;
        return out;
    }
    if (write_mode == CopyWriteMode::Create) {
        const DestInfo existing = dest_stat(dest_file);
        if (!existing.ok && existing.issue != Issue::NotFound) {
            out.err = existing.err.empty() ? "Could not check the destination." : existing.err;
            out.issue = existing.issue == Issue::None ? Issue::Failed : existing.issue;
            return out;
        }
        if (existing.ok && existing.exists) {
            out.err = "The destination appeared during the copy.";
            out.issue = Issue::Exists;
            return out;
        }
    }
    const Kind src_kind = classify(src);
    const Kind dest_kind = classify(dest_file);
    const bool resume = write_mode == CopyWriteMode::Append
        || write_mode == CopyWriteMode::Reget;
    if (src_kind == Kind::Mtp || dest_kind == Kind::Mtp) {
        if (resume) {
            out.err = "Append/Reget is only available for local files.";
            out.issue = Issue::Failed;
            return out;
        }
        if (src_kind == Kind::Ssh || dest_kind == Kind::Ssh
            || src_kind == Kind::Ftp || dest_kind == Kind::Ftp
            || src_kind == Kind::Vfs || dest_kind == Kind::Vfs
            || src_kind == Kind::Archive || dest_kind == Kind::Archive) {
            out.err = "Copy between the phone and SSH/FTP/VFS is not available yet.";
            out.issue = Issue::Failed;
            return out;
        }
        if (const MtpAdapter* adapter = mtp_adapter();
            adapter && adapter->copy_file) {
            return adapter->copy_file(src, dest_file, on_progress, cancel);
        }
        out.err = "MTP copy is not available in this build.";
        out.issue = Issue::Failed;
        return out;
    }

    if (src_kind == Kind::None && dest_kind == Kind::None) {
        const fs::path from = media::path::path_from_utf8(std::string(src));
        const fs::path to = media::path::path_from_utf8(std::string(dest_file));
        return copy_local_resume(from, to, write_mode, on_progress, cancel, verify);
    }

    if (resume) {
        out.err = "Append/Reget is only available for local files.";
        out.issue = Issue::Failed;
        return out;
    }

    if (src_kind == Kind::None && dest_kind == Kind::Ssh) {
        ssh::Address dest;
        if (!ssh::parse(dest_file, dest)) {
            out.err = "Invalid ssh:// destination.";
            return out;
        }
        const auto put = ssh::Client::instance().put_path(
            dest,
            src,
            on_progress,
            cancel);
        take_ssh(out, put);
        if (out.ok) {
            std::error_code ec;
            const auto size = fs::file_size(media::path::path_from_utf8(std::string(src)), ec);
            if (ec) {
                out.ok = false;
                out.err = ec.message();
                out.issue = from_ec(ec);
                return out;
            }
            out.bytes = size;
            confirm_dest_size(out, dest_file, size);
        }
        return out;
    }

    if (src_kind == Kind::None && dest_kind == Kind::Ftp) {
        ftp::Address dest;
        if (!ftp::parse(dest_file, dest)) {
            out.err = "Invalid ftp:// destination.";
            return out;
        }
        const auto put = ftp::Client::instance().put_path(
            dest,
            src,
            on_progress,
            cancel);
        take_ftp(out, put);
        if (out.ok) {
            std::error_code ec;
            const auto size = fs::file_size(media::path::path_from_utf8(std::string(src)), ec);
            if (ec) {
                out.ok = false;
                out.err = ec.message();
                out.issue = from_ec(ec);
                return out;
            }
            out.bytes = size;
            confirm_dest_size(out, dest_file, size);
        }
        return out;
    }

    if (src_kind == Kind::None && dest_kind == Kind::Vfs) {
        VfsBrowse dest;
        if (!parse_vfs_browse(dest_file, dest)) {
            out.err = "Invalid vfs:// destination.";
            return out;
        }
        if (stop_now(cancel)) {
            out.cancelled = true;
            out.err = "Cancelled";
            return out;
        }
        const fs::path local = media::path::path_from_utf8(std::string(src));
        std::error_code ec;
        const auto size = fs::file_size(local, ec);
        if (ec) {
            out.err = "Could not open the local file.";
            out.issue = from_ec(ec);
            return out;
        }
        return deliver_local_to_vfs(dest, local, static_cast<std::uint64_t>(size), on_progress, cancel, write_mode);
    }

    if (src_kind == Kind::Ssh) {
        ssh::Address source;
        if (!ssh::parse(src, source)) {
            out.err = "Invalid ssh:// source.";
            return out;
        }
        if (dest_kind == Kind::None) {
            const auto got = ssh::Client::instance().get_to_path(
                source, dest_file, on_progress, cancel);
            take_ssh(out, got);
            if (out.ok) {
                std::error_code ec;
                const auto sz = fs::file_size(media::path::path_from_utf8(std::string(dest_file)), ec);
                if (ec) {
                    out.ok = false;
                    out.err = ec.message();
                    out.issue = from_ec(ec);
                    return out;
                }
                out.bytes = sz;
                confirm_dest_size(out, dest_file, static_cast<std::uint64_t>(sz));
            }
            return out;
        }
        if (dest_kind == Kind::Ssh) {
            ssh::Address dest;
            if (!ssh::parse(dest_file, dest)) {
                out.err = "Invalid ssh:// destination.";
                return out;
            }
            const auto copied = ssh::Client::instance().copy_remote(
                source, dest, on_progress, cancel);
            take_ssh(out, copied);
            if (out.ok) {
                const auto src_st = ssh::Client::instance().stat(source);
                const auto dst_st = ssh::Client::instance().stat(dest);
                if (!dst_st.ok || !dst_st.exists) {
                    out.ok = false;
                    out.err = "The destination is missing after the copy.";
                    out.issue = Issue::NotFound;
                    return out;
                }
                if (src_st.ok && src_st.exists && src_st.size != dst_st.size) {
                    out.ok = false;
                    out.err = "Destination size does not match the source.";
                    out.issue = Issue::Failed;
                    return out;
                }
                out.bytes = dst_st.size;
            }
            return out;
        }
        if (stop_now(cancel)) {
            out.cancelled = true;
            out.err = "Cancelled";
            return out;
        }
        std::string stage_err;
        const fs::path stage = stage_file(stage_err);
        if (stage.empty()) {
            out.err = stage_err.empty() ? "Could not create a temporary file." : stage_err;
            out.issue = Issue::Failed;
            return out;
        }
        const auto staged = ssh::Client::instance().get_to_path(
            source, media::path::path_to_utf8(stage), on_progress, cancel);
        take_ssh(out, staged);
        if (!out.ok) {
            discard_owned_temp(stage);
            return out;
        }
        out.ok = false;
        std::error_code stage_ec;
        const auto staged_size = fs::file_size(stage, stage_ec);
        if (stage_ec) {
            discard_owned_temp(stage);
            out.ok = false;
            out.err = stage_ec.message();
            out.issue = from_ec(stage_ec);
            return out;
        }
        {
            const auto src_st = ssh::Client::instance().stat(source);
            if (src_st.ok && src_st.exists && src_st.size != static_cast<std::uint64_t>(staged_size)) {
                discard_owned_temp(stage);
                out.err = "The downloaded file does not match the source.";
                out.issue = Issue::Failed;
                return out;
            }
        }
        if (dest_kind == Kind::Ftp) {
            ftp::Address dest;
            if (!ftp::parse(dest_file, dest)) {
                discard_owned_temp(stage);
                out.ok = false;
                out.err = "Invalid ftp:// destination.";
                return out;
            }
            const auto put = ftp::Client::instance().put_path(
                dest, media::path::path_to_utf8(stage), on_progress, cancel);
            take_ftp(out, put);
            discard_owned_temp(stage);
            if (out.ok) {
                out.bytes = staged_size;
                confirm_dest_size(out, dest_file, staged_size);
            }
            return out;
        }
        if (dest_kind == Kind::Vfs) {
            VfsBrowse dest;
            if (!parse_vfs_browse(dest_file, dest)) {
                discard_owned_temp(stage);
                out.ok = false;
                out.err = "Invalid vfs:// destination.";
                return out;
            }
            out = deliver_local_to_vfs(dest, stage, staged_size, on_progress, cancel, write_mode);
            discard_owned_temp(stage);
            return out;
        }
        discard_owned_temp(stage);
        out.ok = false;
        out.err = "Unsupported copy pair.";
        out.issue = Issue::Failed;
        return out;
    }

    if (src_kind == Kind::Vfs) {
        VfsBrowse source;
        if (!parse_vfs_browse(src, source)) {
            out.err = "Invalid vfs:// source.";
            return out;
        }
        if (dest_kind == Kind::None) {
            fs::path dest = media::path::path_from_utf8(std::string(dest_file));
            std::error_code dest_ec;
            if (fs::is_directory(dest, dest_ec)) {
                out.err = "The destination is a folder.";
                out.issue = Issue::PathInvalid;
                return out;
            }
            GetOptions options;
            options.overwrite = write_mode != CopyWriteMode::Create;
            options.skip_existing = false;
            options.keep_partial = false;
            options.on_progress = on_progress;
            options.cancel = cancel;
            const auto got = Client::read_to_file(source, dest, std::move(options));
            out.ok = got.ok;
            out.err = got.err;
            out.bytes = got.bytes;
            if (!got.ok) {
                if (got.err.find("cancel") != std::string::npos)
                    out.cancelled = true;
                else if (got.http)
                    out.issue = from_http(got.http);
            }
            return out;
        }
        if (stop_now(cancel)) {
            out.cancelled = true;
            out.err = "Cancelled";
            return out;
        }
        std::string stage_err;
        const fs::path stage = stage_file(stage_err);
        if (stage.empty()) {
            out.err = stage_err.empty() ? "Could not create a temporary file." : stage_err;
            out.issue = Issue::Failed;
            return out;
        }
        GetOptions options;
        options.overwrite = true;
        options.keep_partial = false;
        options.on_progress = on_progress;
        options.cancel = cancel;
        const auto raw = Client::read_to_file(source, stage, std::move(options));
        if (!raw.ok) {
            discard_owned_temp(stage);
            out.err = raw.err.empty() ? "Unable to read the VFS file." : raw.err;
            if (raw.err.find("cancel") != std::string::npos) {
                out.cancelled = true;
            } else {
                out.issue = raw.http ? from_http(raw.http) : Issue::Failed;
            }
            return out;
        }
        out.ok = false;
        std::error_code stage_ec;
        const auto staged_size = fs::file_size(stage, stage_ec);
        if (stage_ec) {
            discard_owned_temp(stage);
            out.err = stage_ec.message();
            out.issue = from_ec(stage_ec);
            return out;
        }
        if (static_cast<std::uint64_t>(staged_size) != raw.bytes) {
            discard_owned_temp(stage);
            out.err = "The downloaded file does not match the source.";
            out.issue = Issue::Failed;
            return out;
        }
        if (dest_kind == Kind::Ssh) {
            ssh::Address dest;
            if (!ssh::parse(dest_file, dest)) {
                discard_owned_temp(stage);
                out.err = "Invalid ssh:// destination.";
                return out;
            }
            const auto put = ssh::Client::instance().put_path(
                dest, media::path::path_to_utf8(stage), on_progress, cancel);
            take_ssh(out, put);
            discard_owned_temp(stage);
            if (out.ok) {
                out.bytes = staged_size;
                confirm_dest_size(out, dest_file, staged_size);
            }
            return out;
        }
        if (dest_kind == Kind::Ftp) {
            ftp::Address dest;
            if (!ftp::parse(dest_file, dest)) {
                discard_owned_temp(stage);
                out.err = "Invalid ftp:// destination.";
                return out;
            }
            const auto put = ftp::Client::instance().put_path(
                dest, media::path::path_to_utf8(stage), on_progress, cancel);
            take_ftp(out, put);
            discard_owned_temp(stage);
            if (out.ok) {
                out.bytes = staged_size;
                confirm_dest_size(out, dest_file, staged_size);
            }
            return out;
        }
        VfsBrowse dest;
        if (!parse_vfs_browse(dest_file, dest)) {
            discard_owned_temp(stage);
            out.err = "Invalid vfs:// destination.";
            return out;
        }
        out = deliver_local_to_vfs(dest, stage, staged_size, on_progress, cancel, write_mode);
        discard_owned_temp(stage);
        return out;
    }

    if (src_kind == Kind::Ftp) {
        ftp::Address source;
        if (!ftp::parse(src, source)) {
            out.err = "Invalid ftp:// source.";
            return out;
        }
        if (dest_kind == Kind::None) {
            const auto got = ftp::Client::instance().get_to_path(
                source, dest_file, on_progress, cancel);
            take_ftp(out, got);
            if (out.ok) {
                std::error_code ec;
                const auto sz = fs::file_size(media::path::path_from_utf8(std::string(dest_file)), ec);
                if (ec) {
                    out.ok = false;
                    out.err = ec.message();
                    out.issue = from_ec(ec);
                    return out;
                }
                out.bytes = sz;
                confirm_dest_size(out, dest_file, static_cast<std::uint64_t>(sz));
            }
            return out;
        }
        if (stop_now(cancel)) {
            out.cancelled = true;
            out.err = "Cancelled";
            return out;
        }
        std::string stage_err;
        const fs::path stage = stage_file(stage_err);
        if (stage.empty()) {
            out.err = stage_err.empty() ? "Could not create a temporary file." : stage_err;
            out.issue = Issue::Failed;
            return out;
        }
        const auto staged = ftp::Client::instance().get_to_path(
            source, media::path::path_to_utf8(stage), on_progress, cancel);
        take_ftp(out, staged);
        if (!out.ok) {
            discard_owned_temp(stage);
            return out;
        }
        out.ok = false;
        std::error_code stage_ec;
        const auto staged_size = fs::file_size(stage, stage_ec);
        if (stage_ec) {
            discard_owned_temp(stage);
            out.ok = false;
            out.err = stage_ec.message();
            out.issue = from_ec(stage_ec);
            return out;
        }
        {
            const auto src_st = ftp::Client::instance().stat(source);
            if (src_st.ok && src_st.exists && src_st.size != static_cast<std::uint64_t>(staged_size)) {
                discard_owned_temp(stage);
                out.err = "The downloaded file does not match the source.";
                out.issue = Issue::Failed;
                return out;
            }
        }
        if (dest_kind == Kind::Ftp) {
            ftp::Address dest;
            if (!ftp::parse(dest_file, dest)) {
                discard_owned_temp(stage);
                out.ok = false;
                out.err = "Invalid ftp:// destination.";
                return out;
            }
            const auto put = ftp::Client::instance().put_path(
                dest, media::path::path_to_utf8(stage), on_progress, cancel);
            take_ftp(out, put);
            discard_owned_temp(stage);
            if (out.ok) {
                out.bytes = staged_size;
                confirm_dest_size(out, dest_file, staged_size);
            }
            return out;
        }
        if (dest_kind == Kind::Ssh) {
            ssh::Address dest;
            if (!ssh::parse(dest_file, dest)) {
                discard_owned_temp(stage);
                out.ok = false;
                out.err = "Invalid ssh:// destination.";
                return out;
            }
            const auto put = ssh::Client::instance().put_path(
                dest, media::path::path_to_utf8(stage), on_progress, cancel);
            take_ssh(out, put);
            discard_owned_temp(stage);
            if (out.ok) {
                out.bytes = staged_size;
                confirm_dest_size(out, dest_file, staged_size);
            }
            return out;
        }
        if (dest_kind == Kind::Vfs) {
            VfsBrowse dest;
            if (!parse_vfs_browse(dest_file, dest)) {
                discard_owned_temp(stage);
                out.ok = false;
                out.err = "Invalid vfs:// destination.";
                return out;
            }
            out = deliver_local_to_vfs(dest, stage, staged_size, on_progress, cancel, write_mode);
            discard_owned_temp(stage);
            return out;
        }
        discard_owned_temp(stage);
        out.ok = false;
        out.err = "Unsupported copy pair.";
        out.issue = Issue::Failed;
        return out;
    }

    if (src_kind == Kind::Archive && dest_kind == Kind::None) {
        const auto extracted = archive::extract_file(
            src, media::path::path_from_utf8(std::string(dest_file)));
        out.ok = extracted.ok;
        out.err = extracted.err;
        out.bytes = extracted.bytes;
        if (!extracted.ok)
            out.issue = Issue::Failed;
        return out;
    }
    if (src_kind == Kind::None && dest_kind == Kind::Archive) {
        const auto added = archive::add_file(
            dest_file, media::path::path_from_utf8(std::string(src)));
        out.ok = added.ok;
        out.err = added.err;
        out.bytes = added.bytes;
        if (!added.ok)
            out.issue = Issue::Failed;
        return out;
    }
    if (src_kind == Kind::Archive || dest_kind == Kind::Archive) {
        out.err = "Copy that archive through a local folder.";
        out.issue = Issue::Failed;
        return out;
    }

    out.err = "Unsupported copy pair.";
    return out;
}

CopyResult remove_uri(std::string_view uri, bool recursive)
{
    CopyResult out;
    if (uri.empty()) {
        out.err = "The path is empty.";
        out.issue = Issue::PathInvalid;
        return out;
    }
    const Kind kind = classify(uri);
    const DestInfo st = dest_stat(uri);
    // Local only: a negative stat is enough. Remote SIZE/MDTM often return
    // 550 for files that LIST and DELE still see — do not skip the delete.
    if (kind == Kind::None && st.ok && !st.exists) {
        out.ok = true;
        return out;
    }

    switch (kind) {
    case Kind::None:
    case Kind::Ssh:
    case Kind::Ftp:
    case Kind::Archive: {
        ensure_builtin_backends();
        take_vfs_op(out, default_runtime().remove(uri, recursive));
        if (out.ok)
            return out;
        if (out.issue == Issue::NotFound) {
            const DestInfo again = dest_stat(uri);
            if (again.ok && !again.exists) {
                out.ok = true;
                out.err.clear();
                out.issue = Issue::None;
            }
        }
        return out;
    }
    case Kind::Vfs: {
        ensure_panel_backends();
        take_vfs_op(out, default_runtime().remove(uri, recursive));
        return out;
    }
    case Kind::Mtp:
        out.err = "Delete is not available for MTP yet.";
        out.issue = Issue::Failed;
        return out;
    }
    out.err = "Unsupported location.";
    out.issue = Issue::Failed;
    return out;
}

CopyResult rename_uri(std::string_view src, std::string_view dest)
{
    CopyResult out;
    if (src.empty() || dest.empty()) {
        out.err = "The path is empty.";
        out.issue = Issue::PathInvalid;
        return out;
    }
    const Kind src_kind = classify(src);
    const Kind dest_kind = classify(dest);
    if (src_kind != dest_kind) {
        if (src_kind != Kind::None || dest_kind != Kind::None) {
            out.err = "Rename must stay on the same location.";
            out.issue = Issue::PathInvalid;
        }
        return out;
    }
    if (src_kind == Kind::Ssh || src_kind == Kind::Ftp || src_kind == Kind::Archive
        || src_kind == Kind::None) {
        ensure_builtin_backends();
        const DestInfo before = src_kind == Kind::None ? dest_stat(src) : DestInfo{};
        take_vfs_op(out, default_runtime().relocate(src, dest));
        if (out.ok && before.ok && !before.is_dir)
            out.bytes = before.size;
        return out;
    }
    if (src_kind == Kind::Vfs) {
        VfsBrowse from;
        VfsBrowse to;
        if (!parse_vfs_browse(src, from) || !parse_vfs_browse(dest, to)) {
            out.err = "Invalid vfs:// path.";
            out.issue = Issue::PathInvalid;
            return out;
        }
        if (from.mount != to.mount) {
            out.err = "Rename must stay on the same mount.";
            out.issue = Issue::PathInvalid;
            return out;
        }
        if (pm::node::is_device_mount(from.mount)) {
            ensure_panel_backends();
            take_vfs_op(out, default_runtime().relocate(src, dest));
            return out;
        }
        out.err = "Rename is not available for Tanit VFS yet.";
        out.issue = Issue::Failed;
        return out;
    }
    out.err = "Unsupported location.";
    out.issue = Issue::Failed;
    return out;
}

} // namespace pm::vfs::ops
