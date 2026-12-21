#include <pm/vfs/ops/copy.hpp>
#include <pm/vfs/time.hpp>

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
#if defined(__APPLE__)
#include <sys/attr.h>
#endif
#ifndef UTIME_OMIT
#define UTIME_OMIT ((1l << 30) - 2l)
#endif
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

Issue issue_from_vfs_error(const pm::vfs::Error& error)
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

std::string vfs_error_text(const pm::vfs::Error& error)
{
    return error.message.empty() ? error.code : error.message;
}

Result<void> from_vfs_op(const OpResult& op)
{
    if (!op.error)
        return {};
    return failure(issue_from_vfs_error(op.error), vfs_error_text(op.error));
}

Result<FileObservation> dest_info_from_node(const NodeResult& st)
{
    if (st.error)
        return failure(issue_from_vfs_error(st.error), vfs_error_text(st.error));
    FileObservation out;
    if (st.node.type == "link") {
        out.exists = true;
        out.is_link = true;
        out.size = st.node.size;
        out.size_known = (st.node.metadata_valid & pm::vfs::META_SIZE) != 0;
        out.mtime = st.node.mtime;
        return out;
    }
    if (st.node.type.empty())
        return out;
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

Result<FileObservation> vfs_stat(std::string_view uri)
{
    VfsBrowse address;
    if (!parse_vfs_browse(uri, address))
        return failure(Issue::PathInvalid, "Invalid vfs:// location.");
    const auto st = Client::stat(address);
    if (!st.ok) {
        const Issue code = st.http ? from_http(st.http) : Issue::Failed;
        return failure(code, st.err);
    }
    FileObservation out;
    out.exists = st.exists;
    out.is_dir = st.is_dir;
    out.size = st.size;
    out.size_known = st.exists && !st.is_dir;
    out.mtime = st.mtime;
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
    Result<FileObservation> st;
    for (;;) {
        if (hooks.poll && !hooks.poll()) {
            cancelled = true;
            return;
        }
        st = dest_stat(src);
        if (st && st->exists)
            break;
        const Issue issue = !st ? issue_code(st.error()) : Issue::NotFound;
        const std::string detail = !st
            ? (st.error().message.empty() ? "Unable to read the source." : st.error().message)
            : "Source not found.";
        const CollectAction action = raise(issue, detail);
        if (action == CollectAction::Retry)
            continue;
        if (action == CollectAction::Stop)
            cancelled = true;
        return;
    }
    if (st->is_link) {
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
    if (filter.skip_vcs && st->is_dir && is_vcs_dir(leaf_name(src)))
        return;
    if (!keep_walk(src, st->is_dir, filter))
        return;
    if (hooks.visit && !hooks.visit(src, st->is_dir)) {
        cancelled = true;
        return;
    }
    if (!st->is_dir) {
        CopyNode node;
        node.src = std::string(src);
        node.dest = std::move(dest);
        node.size = st->size;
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

/// Install `part` as `dest`. The previous destination stays until this returns success.
/// A failed replace calls keep() so the temp is still there for the caller to inspect.
Result<void> commit_local_file(TempFile& part, const fs::path& dest, bool allow_replace)
{
    std::error_code ec;
    if (fs::is_directory(dest, ec))
        return failure(Issue::PathInvalid, "Cannot overwrite directory.");
    ec.clear();
    const bool exists = fs::exists(dest, ec) && !ec;
    ec.clear();
    if (exists && !allow_replace)
        return failure(Issue::Exists, "The destination appeared during the copy.");
#if defined(_WIN32)
    if (exists) {
        if (ReplaceFileW(dest.c_str(), part.path().c_str(), nullptr, 0, nullptr, nullptr)) {
            part.keep();
            return {};
        }
        part.keep();
        return failure(
            Issue::Failed,
            "Could not replace the destination (error " + std::to_string(GetLastError()) + ").");
    }
    if (MoveFileExW(part.path().c_str(), dest.c_str(), MOVEFILE_WRITE_THROUGH)) {
        part.keep();
        return {};
    }
    if (!allow_replace) {
        part.keep();
        return failure(
            Issue::Exists,
            "Could not commit the destination (error " + std::to_string(GetLastError()) + ").");
    }
    if (ReplaceFileW(dest.c_str(), part.path().c_str(), nullptr, 0, nullptr, nullptr)) {
        part.keep();
        return {};
    }
    part.keep();
    return failure(
        Issue::Failed,
        "Could not commit the destination (error " + std::to_string(GetLastError()) + ").");
#else
    if (!allow_replace) {
        if (::link(part.path().c_str(), dest.c_str()) == 0) {
            std::error_code drop;
            fs::remove(part.path(), drop);
            part.keep();
            return {};
        }
        if (errno == EEXIST)
            return failure(Issue::Exists, "The destination appeared during the copy.");
        // Android denies link() for an untrusted app's own files. rename() is
        // allowed in the same directory and still refuses to clobber a file
        // that appeared after the check.
        if (errno == EPERM || errno == EACCES) {
            std::error_code exists_ec;
            if (fs::exists(dest, exists_ec) && !exists_ec)
                return failure(Issue::Exists, "The destination appeared during the copy.");
            fs::rename(part.path(), dest, ec);
            if (!ec) {
                part.keep();
                return {};
            }
        }
        part.keep();
        return failure(Issue::Failed, "Could not commit the destination.");
    }
    fs::rename(part.path(), dest, ec);
    if (!ec) {
        part.keep();
        return {};
    }
    part.keep();
    return failure(
        Issue::Failed,
        ec.message().empty() ? "Could not commit the destination." : ec.message());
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

Result<Receipt> write_local_bytes(
    std::string_view dest_file,
    const std::uint8_t* data,
    std::size_t size)
{
    const fs::path path = media::path::path_from_utf8(std::string(dest_file));
    auto part = TempFile::create(path);
    if (!part)
        return part.error();
    if (auto wrote = part->write(data, size); !wrote)
        return wrote.error();
    part->close_handle();
    std::error_code ec;
    const auto got = fs::file_size(part->path(), ec);
    if (ec || got != size)
        return failure(Issue::Failed, ec ? ec.message() : "Could not finish writing the local destination.");
    if (auto committed = commit_local_file(*part, path, true); !committed)
        return committed.error();
    return Receipt{size};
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

Result<TempFile> TempFile::create(const std::filesystem::path& beside)
{
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path dir = beside.parent_path().empty() ? fs::path(".") : beside.parent_path();
    fs::create_directories(dir, ec);
    if (ec)
        return failure(issue_from_error(ec), ec.message());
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
        return TempFile(part, reinterpret_cast<std::intptr_t>(handle));
#else
        const int fd = ::open(part.c_str(), O_CREAT | O_EXCL | O_WRONLY, 0600);
        if (fd < 0)
            continue;
        return TempFile(part, static_cast<std::intptr_t>(fd));
#endif
    }
    return failure(Issue::Failed, "Could not create a temporary file.");
}

Result<void> TempFile::write(const void* data, std::size_t size)
{
    if (handle_ < 0)
        return failure(Issue::Failed, "Could not write the local destination.");
    if (size == 0 || data == nullptr)
        return {};
    const auto* bytes = static_cast<const char*>(data);
#if defined(_WIN32)
    std::size_t left = size;
    while (left > 0) {
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(left, 1u << 20));
        DWORD wrote = 0;
        if (!WriteFile(reinterpret_cast<HANDLE>(handle_), bytes, chunk, &wrote, nullptr) || wrote == 0)
            return failure(Issue::Failed, "Could not write the local destination.");
        bytes += wrote;
        left -= wrote;
    }
#else
    std::size_t left = size;
    while (left > 0) {
        const ssize_t wrote = ::write(static_cast<int>(handle_), bytes, left);
        if (wrote < 0) {
            if (errno == EINTR)
                continue;
            return failure(Issue::Failed, "Could not write the local destination.");
        }
        if (wrote == 0)
            return failure(Issue::Failed, "Could not write the local destination.");
        bytes += wrote;
        left -= static_cast<std::size_t>(wrote);
    }
#endif
    return {};
}

void TempFile::close_handle() noexcept
{
    if (handle_ < 0)
        return;
#if defined(_WIN32)
    FlushFileBuffers(reinterpret_cast<HANDLE>(handle_));
    CloseHandle(reinterpret_cast<HANDLE>(handle_));
#else
    ::fsync(static_cast<int>(handle_));
    ::close(static_cast<int>(handle_));
#endif
    handle_ = -1;
}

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

Result<FileObservation> dest_stat(std::string_view uri)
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
        return failure(Issue::Failed, "MTP copy is not available in this build.");
    }
    }
    return failure(Issue::Failed, "Unsupported location.");
}

SourceIdentity source_identity(std::string_view uri)
{
    SourceIdentity out;
    const auto st = dest_stat(uri);
    if (!st || !st->exists || st->is_dir || st->is_link)
        return out;
    out.size = st->size;
    out.size_known = st->size_known;
    out.mtime = st->mtime;
    if (classify(uri) != Kind::None) {
        out.mtime_known = st->mtime != 0;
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
            const pm::vfs::time::Timestamp written = pm::vfs::time::from_filetime(ticks.QuadPart);
            if (written.known) {
                out.mtime = written.unix_ns;
                out.mtime_known = true;
            }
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
        const auto info = dest_stat(candidate);
        if (info && !info->exists)
            return candidate;
    }
    return {};
}

Result<void> ensure_dir(std::string_view uri)
{
    const auto existing = dest_stat(uri);
    if (existing && existing->exists && existing->is_dir)
        return {};
    switch (classify(uri)) {
    case Kind::Ssh:
    case Kind::Ftp:
    case Kind::Archive:
    case Kind::None: {
        ensure_builtin_backends();
        return from_vfs_op(default_runtime().mkdir(uri));
    }
    case Kind::Vfs: {
        ensure_panel_backends();
        return from_vfs_op(default_runtime().mkdir(uri));
    }
    case Kind::Mtp:
        if (const MtpAdapter* adapter = mtp_adapter();
            adapter && adapter->ensure_dir) {
            return adapter->ensure_dir(uri);
        }
        return failure(Issue::Failed, "MTP copy is not available in this build.");
    }
    return failure(Issue::Failed, "Unsupported location.");
}

Result<void> create_empty_file(std::string_view uri)
{
    const std::string parent = parent_uri(uri);
    if (!parent.empty()) {
        if (auto made = ensure_dir(parent); !made)
            return made.error();
    }
    switch (classify(uri)) {
    case Kind::Ssh:
    case Kind::Ftp:
    case Kind::Archive:
    case Kind::None: {
        ensure_builtin_backends();
        return from_vfs_op(default_runtime().touch(uri));
    }
    case Kind::Vfs: {
        ensure_panel_backends();
        return from_vfs_op(default_runtime().touch(uri));
    }
    case Kind::Mtp:
        return failure(Issue::Failed, "Touch is not available for MTP yet.");
    }
    return failure(Issue::Failed, "Unsupported location.");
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

Result<Receipt> from_ssh_op(const ssh::OpResult& put)
{
    if (put.cancelled)
        return cancelled(put.err.empty() ? "Cancelled" : put.err);
    if (!put.ok)
        return failure(from_ssh(put.fail), put.err);
    return Receipt{};
}

Result<Receipt> from_ftp_op(const ftp::OpResult& put)
{
    if (put.cancelled)
        return cancelled(put.err.empty() ? "Cancelled" : put.err);
    if (!put.ok)
        return failure(from_ftp(put.fail), put.err);
    return Receipt{};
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

/// Mutable accumulator for the long copy paths. The public functions return Result.
struct Attempt {
    bool ok = false;
    bool cancelled = false;
    std::string err;
    std::uint64_t bytes = 0;
    Issue issue = Issue::None;

    [[nodiscard]] Result<Receipt> finish() const
    {
        if (cancelled)
            return Error{Issue::None, err.empty() ? std::string("Cancelled") : err, {}, true};
        if (!ok)
            return failure(issue, err);
        return Receipt{bytes};
    }
};

namespace {

constexpr std::int64_t k_ns_per_sec = 1'000'000'000LL;

#if defined(_WIN32)
constexpr std::uint64_t k_unix_epoch_filetime = 116444736000000000ULL;

std::int64_t filetime_to_unix_ns(const FILETIME& ft)
{
    const std::uint64_t ticks =
        (static_cast<std::uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    return (static_cast<std::int64_t>(ticks) - static_cast<std::int64_t>(k_unix_epoch_filetime)) * 100;
}

FILETIME unix_ns_to_filetime(std::int64_t unix_ns)
{
    const std::uint64_t ticks = static_cast<std::uint64_t>(unix_ns / 100)
        + k_unix_epoch_filetime;
    FILETIME ft{};
    ft.dwLowDateTime = static_cast<DWORD>(ticks);
    ft.dwHighDateTime = static_cast<DWORD>(ticks >> 32);
    return ft;
}

struct AttrHandle {
    HANDLE value = INVALID_HANDLE_VALUE;
    AttrHandle() = default;
    AttrHandle(const AttrHandle&) = delete;
    AttrHandle& operator=(const AttrHandle&) = delete;
    AttrHandle(AttrHandle&& other) noexcept
        : value(other.value)
    {
        other.value = INVALID_HANDLE_VALUE;
    }
    AttrHandle& operator=(AttrHandle&& other) noexcept
    {
        if (this != &other) {
            if (value != INVALID_HANDLE_VALUE)
                CloseHandle(value);
            value = other.value;
            other.value = INVALID_HANDLE_VALUE;
        }
        return *this;
    }
    ~AttrHandle()
    {
        if (value != INVALID_HANDLE_VALUE)
            CloseHandle(value);
    }
};

AttrHandle open_attributes(const fs::path& path, DWORD access)
{
    AttrHandle handle;
    handle.value = CreateFileW(
        path.c_str(),
        access,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS,
        nullptr);
    return handle;
}

Error time_error(const char* what)
{
    const auto ec = std::error_code(static_cast<int>(GetLastError()), std::system_category());
    return failure(from_ec(ec), std::string(what) + ": " + ec.message());
}
#else
Error time_error(const char* what)
{
    const auto ec = std::error_code(errno, std::generic_category());
    return failure(from_ec(ec), std::string(what) + ": " + ec.message());
}
#endif

Result<FileTimes> capture_local_times(const fs::path& path)
{
#if defined(_WIN32)
    AttrHandle handle = open_attributes(path, FILE_READ_ATTRIBUTES);
    if (handle.value == INVALID_HANDLE_VALUE)
        return time_error("Could not read the source timestamps");
    FILETIME created{};
    FILETIME modified{};
    if (!GetFileTime(handle.value, &created, nullptr, &modified))
        return time_error("Could not read the source timestamps");
    FileTimes times;
    times.created_ns = filetime_to_unix_ns(created);
    times.modified_ns = filetime_to_unix_ns(modified);
    return times;
#else
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0)
        return time_error("Could not read the source timestamps");
    FileTimes times;
#if defined(__APPLE__)
    times.created_ns = static_cast<std::int64_t>(st.st_birthtimespec.tv_sec) * k_ns_per_sec
        + static_cast<std::int64_t>(st.st_birthtimespec.tv_nsec);
    times.modified_ns = static_cast<std::int64_t>(st.st_mtimespec.tv_sec) * k_ns_per_sec
        + static_cast<std::int64_t>(st.st_mtimespec.tv_nsec);
#elif defined(__linux__)
    times.modified_ns = static_cast<std::int64_t>(st.st_mtim.tv_sec) * k_ns_per_sec
        + static_cast<std::int64_t>(st.st_mtim.tv_nsec);
#else
    times.modified_ns = static_cast<std::int64_t>(st.st_mtime) * k_ns_per_sec;
#endif
    return times;
#endif
}

Result<void> apply_local_times(const fs::path& path, const FileTimes& times)
{
    if (times.modified_ns && *times.modified_ns < 0)
        return failure(Issue::Failed, "Could not keep the source timestamps.");
    if (times.created_ns && *times.created_ns < 0)
        return failure(Issue::Failed, "Could not keep the source timestamps.");
#if defined(_WIN32)
    AttrHandle handle = open_attributes(path, FILE_WRITE_ATTRIBUTES);
    if (handle.value == INVALID_HANDLE_VALUE)
        return time_error("Could not keep the source timestamps");
    FILETIME created{};
    FILETIME modified{};
    const FILETIME* created_ptr = nullptr;
    const FILETIME* modified_ptr = nullptr;
    if (times.created_ns) {
        created = unix_ns_to_filetime(*times.created_ns);
        created_ptr = &created;
    }
    if (times.modified_ns) {
        modified = unix_ns_to_filetime(*times.modified_ns);
        modified_ptr = &modified;
    }
    if (!SetFileTime(handle.value, created_ptr, nullptr, modified_ptr))
        return time_error("Could not keep the source timestamps");
    return {};
#else
    if (times.modified_ns) {
        struct timespec spec[2] {};
        spec[0].tv_nsec = UTIME_OMIT;
        spec[1].tv_sec = static_cast<time_t>(*times.modified_ns / k_ns_per_sec);
        spec[1].tv_nsec = static_cast<long>(*times.modified_ns % k_ns_per_sec);
        if (::utimensat(AT_FDCWD, path.c_str(), spec, 0) != 0)
            return time_error("Could not keep the source timestamps");
    }
#if defined(__APPLE__)
    if (times.created_ns) {
        struct timespec birth {};
        birth.tv_sec = static_cast<time_t>(*times.created_ns / k_ns_per_sec);
        birth.tv_nsec = static_cast<long>(*times.created_ns % k_ns_per_sec);
        struct attrlist attr {};
        attr.bitmapcount = ATTR_BIT_MAP_COUNT;
        attr.commonattr = ATTR_CMN_CRTIME;
        if (::setattrlist(path.c_str(), &attr, &birth, sizeof(birth), 0) != 0)
            return time_error("Could not keep the source timestamps");
    }
#endif
    return {};
#endif
}

} // namespace

Result<FileTimes> capture_times(std::string_view src)
{
    if (classify(src) == Kind::None)
        return capture_local_times(media::path::path_from_utf8(std::string(src)));
    const auto info = dest_stat(src);
    if (!info)
        return info.error();
    FileTimes times;
    // dest_stat reports Unix seconds. The unit is the stat contract, not a guess from the magnitude.
    if (info->mtime > 0) {
        const pm::vfs::time::Timestamp written = pm::vfs::time::from_unix_seconds(info->mtime);
        if (written.known)
            times.modified_ns = written.unix_ns;
    }
    return times;
}

Result<void> apply_times(std::string_view dest, const FileTimes& times)
{
    if (!times.created_ns && !times.modified_ns)
        return {};
    if (classify(dest) == Kind::None)
        return apply_local_times(media::path::path_from_utf8(std::string(dest)), times);
    if (classify(dest) != Kind::Vfs || !times.modified_ns)
        return {};
    VfsBrowse browse;
    if (!parse_vfs_browse(dest, browse) || !pm::vfs::phone::client_authority(browse.mount))
        return {};
    const auto ms = *times.modified_ns / 1'000'000LL;
    if (ms <= 0)
        return {};
    const auto stamped = pm::vfs::phone::set_mtime(browse.mount, browse.path, ms);
    if (stamped.ok)
        return {};
    return failure(
        Issue::Failed,
        stamped.err.empty() ? "Could not keep the source timestamps." : stamped.err);
}

namespace {

Result<FileTimes> capture_for_local_dest(
    std::string_view src,
    Kind dest_kind,
    CopyWriteMode mode)
{
    if (mode == CopyWriteMode::Append || dest_kind != Kind::None)
        return FileTimes{};
    return capture_times(src);
}

bool kept_times(Attempt& out, std::string_view dest, const FileTimes& times)
{
    const auto applied = apply_times(dest, times);
    if (applied)
        return true;
    out.ok = false;
    out.err = applied.error().message.empty()
        ? "Could not keep the source timestamps."
        : applied.error().message;
    out.issue = issue_code(applied.error());
    return false;
}

} // namespace

void adopt(Attempt& out, const Result<Receipt>& result)
{
    if (!result) {
        out.ok = false;
        out.cancelled = result.error().cancelled;
        out.err = result.error().message;
        out.issue = result.error().code;
        out.bytes = 0;
        return;
    }
    out.ok = true;
    out.cancelled = false;
    out.err.clear();
    out.issue = Issue::None;
    out.bytes = result->bytes;
}

[[nodiscard]] Attempt copy_local_resume(
    const fs::path& from,
    const fs::path& to,
    CopyWriteMode write_mode,
    const ByteProgress& on_progress,
    const CancelCheck& cancel,
    bool verify)
{
    Attempt out;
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

    FileTimes source_times;
    if (mode != CopyWriteMode::Append) {
        const auto captured = capture_times(media::path::path_to_utf8(from));
        if (!captured) {
            out.err = captured.error().message.empty()
                ? "Could not read the source timestamps."
                : captured.error().message;
            out.issue = issue_code(captured.error());
            return out;
        }
        source_times = *captured;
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
        auto part = TempFile::create(to);
        if (!part) {
            out.err = part.error().message;
            out.issue = issue_code(part.error());
            return out;
        }
        std::ifstream in(from, std::ios::binary);
        if (!in) {
            out.err = "Could not open the local source.";
            out.issue = Issue::AccessDenied;
            return out;
        }
        constexpr std::size_t k_buf = 256u * 1024u;
        std::vector<char> buf(k_buf);
        std::uint64_t written = 0;
        while (in) {
            if (stop_now(cancel)) {
                out.cancelled = true;
                out.err = "Cancelled";
                return out;
            }
            in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
            const auto n = in.gcount();
            if (n <= 0)
                break;
            if (auto wrote = part->write(buf.data(), static_cast<std::size_t>(n)); !wrote) {
                out.err = wrote.error().message;
                out.issue = issue_code(wrote.error());
                return out;
            }
            written += static_cast<std::uint64_t>(n);
            if (on_progress)
                on_progress(written, src_size);
        }
        if (in.bad() || written != src_size) {
            out.err = "Could not finish writing the local destination.";
            out.issue = Issue::Failed;
            return out;
        }
        part->close_handle();
        const auto got = fs::file_size(part->path(), ec);
        if (ec || got != src_size) {
            out.err = ec ? ec.message() : "Could not finish writing the local destination.";
            out.issue = Issue::Failed;
            return out;
        }
        if (verify) {
            bool cancelled = false;
            if (!local_bytes_match(from, part->path(), cancel, cancelled, out.err)) {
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
            out.cancelled = true;
            out.err = "Cancelled";
            return out;
        }
        if (auto committed = commit_local_file(*part, to, !create_only); !committed) {
            out.err = committed.error().message;
            out.issue = issue_code(committed.error());
            return out;
        }
        out.ok = true;
        out.bytes = src_size;
        if (!kept_times(out, media::path::path_to_utf8(to), source_times))
            return out;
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
        auto part = TempFile::create(to);
        if (!part) {
            out.err = part.error().message;
            out.issue = issue_code(part.error());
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
                if (auto wrote = part->write(buf.data(), static_cast<std::size_t>(n)); !wrote) {
                    out.err = wrote.error().message;
                    out.issue = issue_code(wrote.error());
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
        if ((have_dest && !pump(to)) || !pump(from) || written != total) {
            if (!out.cancelled && out.issue == Issue::None)
                out.issue = Issue::Failed;
            if (out.err.empty())
                out.err = "Could not finish writing the local destination.";
            return out;
        }
        part->close_handle();
        if (auto committed = commit_local_file(*part, to, true); !committed) {
            out.err = committed.error().message;
            out.issue = issue_code(committed.error());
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
    if (mode != CopyWriteMode::Append
        && !kept_times(out, media::path::path_to_utf8(to), source_times))
        return out;
    return out;
}

namespace {

void confirm_dest_size(Attempt& out, std::string_view dest_uri, std::uint64_t expected)
{
    if (!out.ok)
        return;
    const auto st = dest_stat(dest_uri);
    if (!st) {
        if (st.error().code == Issue::NotFound) {
            out.ok = false;
            out.bytes = 0;
            out.err = "The destination is missing after the copy.";
            out.issue = Issue::NotFound;
        }
        return;
    }
    if (!st->exists) {
        out.ok = false;
        out.bytes = 0;
        out.err = "The destination is missing after the copy.";
        out.issue = Issue::NotFound;
        return;
    }
    if (st->is_dir || st->is_link) {
        out.ok = false;
        out.err = "The destination is not a file.";
        out.issue = Issue::PathInvalid;
        return;
    }
    if (!st->size_known)
        return;
    if (st->size != expected) {
        out.ok = false;
        out.bytes = st->size;
        out.err = "Destination size does not match the source.";
        out.issue = Issue::Failed;
    }
}

Result<TempFile> stage_file()
{
    std::error_code ec;
    const fs::path dir = fs::temp_directory_path(ec);
    if (ec)
        return failure(from_ec(ec), ec.message());
    auto file = TempFile::create(dir / "stage.bin");
    if (!file)
        return file.error();
    file->close_handle();
    return std::move(*file);
}

Attempt deliver_local_to_vfs(
    const VfsBrowse& dest,
    const fs::path& local,
    std::uint64_t expected,
    const ByteProgress& on_progress,
    const CancelCheck& cancel,
    CopyWriteMode write_mode,
    DestExpectation expect = {})
{
    Attempt out;
    if (write_mode == CopyWriteMode::Create) {
        const auto existing = dest_stat(format_vfs_browse(dest));
        if (!existing && existing.error().code != Issue::NotFound) {
            out.err = existing.error().message.empty()
                ? "Could not check the destination."
                : existing.error().message;
            out.issue = issue_code(existing.error());
            return out;
        }
        if (existing && existing->exists) {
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
    if (pm::vfs::phone::client_authority(dest.mount)) {
        std::int64_t mtime_ms = 0;
        if (write_mode != CopyWriteMode::Append) {
            const auto captured = capture_times(media::path::path_to_utf8(local));
            if (!captured) {
                out.err = captured.error().message.empty()
                    ? "Could not read the source timestamps."
                    : captured.error().message;
                out.issue = issue_code(captured.error());
                return out;
            }
            if (captured->modified_ns && *captured->modified_ns > 0)
                mtime_ms = *captured->modified_ns / 1'000'000LL;
        }
        const auto put = pm::vfs::phone::write_file(
            dest.mount,
            dest.path,
            local,
            [&](std::uint64_t have, std::uint64_t total) {
                if (on_progress)
                    on_progress(have, total);
            },
            cancel,
            mtime_ms,
            write_mode == CopyWriteMode::Create,
            expect.check,
            expect.size,
            expect.mtime_ms);
        out.ok = put.ok;
        out.err = put.err;
        if (!put.ok) {
            if (cancel && cancel()) {
                out.cancelled = true;
                out.err = "Cancelled";
            } else {
                out.issue = put.http == 409 ? Issue::Exists : Issue::Failed;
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
    const auto upload = detail::cms_upload(base, bearer, local, dest);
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

Result<Receipt> copy_file(
    std::string_view src,
    std::string_view dest_file,
    ByteProgress on_progress,
    CancelCheck cancel,
    CopyWriteMode write_mode,
    bool verify,
    DestExpectation expect)
{
    Attempt out;
    if (dest_file.empty()) {
        out.err = "The destination is empty.";
        out.issue = Issue::PathInvalid;
        return out.finish();
    }
    if (stop_now(cancel)) {
        out.cancelled = true;
        out.err = "Cancelled";
        return out.finish();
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
        return out.finish();
    }
    if (write_mode == CopyWriteMode::Create) {
        const auto existing = dest_stat(dest_file);
        if (!existing && existing.error().code != Issue::NotFound) {
            out.err = existing.error().message.empty()
                ? "Could not check the destination."
                : existing.error().message;
            out.issue = issue_code(existing.error());
            return out.finish();
        }
        if (existing && existing->exists) {
            out.err = "The destination appeared during the copy.";
            out.issue = Issue::Exists;
            return out.finish();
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
            return out.finish();
        }
        if (src_kind == Kind::Ssh || dest_kind == Kind::Ssh
            || src_kind == Kind::Ftp || dest_kind == Kind::Ftp
            || src_kind == Kind::Vfs || dest_kind == Kind::Vfs
            || src_kind == Kind::Archive || dest_kind == Kind::Archive) {
            out.err = "Copy between the phone and SSH/FTP/VFS is not available yet.";
            out.issue = Issue::Failed;
            return out.finish();
        }
        if (const MtpAdapter* adapter = mtp_adapter();
            adapter && adapter->copy_file) {
            return adapter->copy_file(src, dest_file, on_progress, cancel);
        }
        out.err = "MTP copy is not available in this build.";
        out.issue = Issue::Failed;
        return out.finish();
    }

    if (src_kind == Kind::None && dest_kind == Kind::None) {
        const fs::path from = media::path::path_from_utf8(std::string(src));
        const fs::path to = media::path::path_from_utf8(std::string(dest_file));
        return copy_local_resume(from, to, write_mode, on_progress, cancel, verify).finish();
    }

    if (resume) {
        out.err = "Append/Reget is only available for local files.";
        out.issue = Issue::Failed;
        return out.finish();
    }

    if (src_kind == Kind::None && dest_kind == Kind::Ssh) {
        ssh::Address dest;
        if (!ssh::parse(dest_file, dest)) {
            out.err = "Invalid ssh:// destination.";
            return out.finish();
        }
        const auto put = ssh::Client::instance().put_path(
            dest,
            src,
            on_progress,
            cancel);
        adopt(out, from_ssh_op(put));
        if (out.ok) {
            std::error_code ec;
            const auto size = fs::file_size(media::path::path_from_utf8(std::string(src)), ec);
            if (ec) {
                out.ok = false;
                out.err = ec.message();
                out.issue = from_ec(ec);
                return out.finish();
            }
            out.bytes = size;
            confirm_dest_size(out, dest_file, size);
        }
        return out.finish();
    }

    if (src_kind == Kind::None && dest_kind == Kind::Ftp) {
        ftp::Address dest;
        if (!ftp::parse(dest_file, dest)) {
            out.err = "Invalid ftp:// destination.";
            return out.finish();
        }
        const auto put = ftp::Client::instance().put_path(
            dest,
            src,
            on_progress,
            cancel);
        adopt(out, from_ftp_op(put));
        if (out.ok) {
            std::error_code ec;
            const auto size = fs::file_size(media::path::path_from_utf8(std::string(src)), ec);
            if (ec) {
                out.ok = false;
                out.err = ec.message();
                out.issue = from_ec(ec);
                return out.finish();
            }
            out.bytes = size;
            confirm_dest_size(out, dest_file, size);
        }
        return out.finish();
    }

    if (src_kind == Kind::None && dest_kind == Kind::Vfs) {
        VfsBrowse dest;
        if (!parse_vfs_browse(dest_file, dest)) {
            out.err = "Invalid vfs:// destination.";
            return out.finish();
        }
        if (stop_now(cancel)) {
            out.cancelled = true;
            out.err = "Cancelled";
            return out.finish();
        }
        const fs::path local = media::path::path_from_utf8(std::string(src));
        std::error_code ec;
        const auto size = fs::file_size(local, ec);
        if (ec) {
            out.err = "Could not open the local file.";
            out.issue = from_ec(ec);
            return out.finish();
        }
        return deliver_local_to_vfs(dest, local, static_cast<std::uint64_t>(size), on_progress, cancel, write_mode, expect).finish();
    }

    if (src_kind == Kind::Ssh) {
        ssh::Address source;
        if (!ssh::parse(src, source)) {
            out.err = "Invalid ssh:// source.";
            return out.finish();
        }
        if (dest_kind == Kind::None) {
            const auto times = capture_for_local_dest(src, dest_kind, write_mode);
            if (!times) {
                out.err = times.error().message.empty()
                    ? "Could not read the source timestamps."
                    : times.error().message;
                out.issue = issue_code(times.error());
                return out.finish();
            }
            const auto got = ssh::Client::instance().get_to_path(
                source, dest_file, on_progress, cancel);
            adopt(out, from_ssh_op(got));
            if (out.ok) {
                if (!kept_times(out, dest_file, *times))
                    return out.finish();
                std::error_code ec;
                const auto sz = fs::file_size(media::path::path_from_utf8(std::string(dest_file)), ec);
                if (ec) {
                    out.ok = false;
                    out.err = ec.message();
                    out.issue = from_ec(ec);
                    return out.finish();
                }
                out.bytes = sz;
                confirm_dest_size(out, dest_file, static_cast<std::uint64_t>(sz));
            }
            return out.finish();
        }
        if (dest_kind == Kind::Ssh) {
            ssh::Address dest;
            if (!ssh::parse(dest_file, dest)) {
                out.err = "Invalid ssh:// destination.";
                return out.finish();
            }
            const auto copied = ssh::Client::instance().copy_remote(
                source, dest, on_progress, cancel);
            adopt(out, from_ssh_op(copied));
            if (out.ok) {
                const auto src_st = ssh::Client::instance().stat(source);
                const auto dst_st = ssh::Client::instance().stat(dest);
                if (!dst_st.ok || !dst_st.exists) {
                    out.ok = false;
                    out.err = "The destination is missing after the copy.";
                    out.issue = Issue::NotFound;
                    return out.finish();
                }
                if (src_st.ok && src_st.exists && src_st.size != dst_st.size) {
                    out.ok = false;
                    out.err = "Destination size does not match the source.";
                    out.issue = Issue::Failed;
                    return out.finish();
                }
                out.bytes = dst_st.size;
            }
            return out.finish();
        }
        if (stop_now(cancel)) {
            out.cancelled = true;
            out.err = "Cancelled";
            return out.finish();
        }
        auto stage = stage_file();
        if (!stage) {
            out.err = stage.error().message.empty()
                ? "Could not create a temporary file."
                : stage.error().message;
            out.issue = issue_code(stage.error());
            return out.finish();
        }
        const auto staged = ssh::Client::instance().get_to_path(
            source, media::path::path_to_utf8(stage->path()), on_progress, cancel);
        adopt(out, from_ssh_op(staged));
        if (!out.ok) {
            return out.finish();
        }
        out.ok = false;
        std::error_code stage_ec;
        const auto staged_size = fs::file_size(stage->path(), stage_ec);
        if (stage_ec) {
            out.ok = false;
            out.err = stage_ec.message();
            out.issue = from_ec(stage_ec);
            return out.finish();
        }
        {
            const auto src_st = ssh::Client::instance().stat(source);
            if (src_st.ok && src_st.exists && src_st.size != static_cast<std::uint64_t>(staged_size)) {
                    out.err = "The downloaded file does not match the source.";
                out.issue = Issue::Failed;
                return out.finish();
            }
        }
        if (dest_kind == Kind::Ftp) {
            ftp::Address dest;
            if (!ftp::parse(dest_file, dest)) {
                    out.ok = false;
                out.err = "Invalid ftp:// destination.";
                return out.finish();
            }
            const auto put = ftp::Client::instance().put_path(
                dest, media::path::path_to_utf8(stage->path()), on_progress, cancel);
            adopt(out, from_ftp_op(put));
            if (out.ok) {
                out.bytes = staged_size;
                confirm_dest_size(out, dest_file, staged_size);
            }
            return out.finish();
        }
        if (dest_kind == Kind::Vfs) {
            VfsBrowse dest;
            if (!parse_vfs_browse(dest_file, dest)) {
                    out.ok = false;
                out.err = "Invalid vfs:// destination.";
                return out.finish();
            }
            out = deliver_local_to_vfs(dest, stage->path(), staged_size, on_progress, cancel, write_mode, expect);
            return out.finish();
        }
        out.ok = false;
        out.err = "Unsupported copy pair.";
        out.issue = Issue::Failed;
        return out.finish();
    }

    if (src_kind == Kind::Vfs) {
        VfsBrowse source;
        if (!parse_vfs_browse(src, source)) {
            out.err = "Invalid vfs:// source.";
            return out.finish();
        }
        if (dest_kind == Kind::None) {
            fs::path dest = media::path::path_from_utf8(std::string(dest_file));
            std::error_code dest_ec;
            if (fs::is_directory(dest, dest_ec)) {
                out.err = "The destination is a folder.";
                out.issue = Issue::PathInvalid;
                return out.finish();
            }
            const auto times = capture_for_local_dest(src, dest_kind, write_mode);
            if (!times) {
                out.err = times.error().message.empty()
                    ? "Could not read the source timestamps."
                    : times.error().message;
                out.issue = issue_code(times.error());
                return out.finish();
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
            } else if (!kept_times(out, dest_file, *times)) {
                return out.finish();
            }
            return out.finish();
        }
        if (stop_now(cancel)) {
            out.cancelled = true;
            out.err = "Cancelled";
            return out.finish();
        }
        auto stage = stage_file();
        if (!stage) {
            out.err = stage.error().message.empty()
                ? "Could not create a temporary file."
                : stage.error().message;
            out.issue = issue_code(stage.error());
            return out.finish();
        }
        GetOptions options;
        options.overwrite = true;
        options.keep_partial = false;
        options.on_progress = on_progress;
        options.cancel = cancel;
        const auto raw = Client::read_to_file(source, stage->path(), std::move(options));
        if (!raw.ok) {
            out.err = raw.err.empty() ? "Unable to read the VFS file." : raw.err;
            if (raw.err.find("cancel") != std::string::npos) {
                out.cancelled = true;
            } else {
                out.issue = raw.http ? from_http(raw.http) : Issue::Failed;
            }
            return out.finish();
        }
        out.ok = false;
        std::error_code stage_ec;
        const auto staged_size = fs::file_size(stage->path(), stage_ec);
        if (stage_ec) {
            out.err = stage_ec.message();
            out.issue = from_ec(stage_ec);
            return out.finish();
        }
        if (static_cast<std::uint64_t>(staged_size) != raw.bytes) {
            out.err = "The downloaded file does not match the source.";
            out.issue = Issue::Failed;
            return out.finish();
        }
        if (dest_kind == Kind::Ssh) {
            ssh::Address dest;
            if (!ssh::parse(dest_file, dest)) {
                    out.err = "Invalid ssh:// destination.";
                return out.finish();
            }
            const auto put = ssh::Client::instance().put_path(
                dest, media::path::path_to_utf8(stage->path()), on_progress, cancel);
            adopt(out, from_ssh_op(put));
            if (out.ok) {
                out.bytes = staged_size;
                confirm_dest_size(out, dest_file, staged_size);
            }
            return out.finish();
        }
        if (dest_kind == Kind::Ftp) {
            ftp::Address dest;
            if (!ftp::parse(dest_file, dest)) {
                    out.err = "Invalid ftp:// destination.";
                return out.finish();
            }
            const auto put = ftp::Client::instance().put_path(
                dest, media::path::path_to_utf8(stage->path()), on_progress, cancel);
            adopt(out, from_ftp_op(put));
            if (out.ok) {
                out.bytes = staged_size;
                confirm_dest_size(out, dest_file, staged_size);
            }
            return out.finish();
        }
        VfsBrowse dest;
        if (!parse_vfs_browse(dest_file, dest)) {
            out.err = "Invalid vfs:// destination.";
            return out.finish();
        }
        out = deliver_local_to_vfs(dest, stage->path(), staged_size, on_progress, cancel, write_mode, expect);
        return out.finish();
    }

    if (src_kind == Kind::Ftp) {
        ftp::Address source;
        if (!ftp::parse(src, source)) {
            out.err = "Invalid ftp:// source.";
            return out.finish();
        }
        if (dest_kind == Kind::None) {
            const auto times = capture_for_local_dest(src, dest_kind, write_mode);
            if (!times) {
                out.err = times.error().message.empty()
                    ? "Could not read the source timestamps."
                    : times.error().message;
                out.issue = issue_code(times.error());
                return out.finish();
            }
            const auto got = ftp::Client::instance().get_to_path(
                source, dest_file, on_progress, cancel);
            adopt(out, from_ftp_op(got));
            if (out.ok) {
                if (!kept_times(out, dest_file, *times))
                    return out.finish();
                std::error_code ec;
                const auto sz = fs::file_size(media::path::path_from_utf8(std::string(dest_file)), ec);
                if (ec) {
                    out.ok = false;
                    out.err = ec.message();
                    out.issue = from_ec(ec);
                    return out.finish();
                }
                out.bytes = sz;
                confirm_dest_size(out, dest_file, static_cast<std::uint64_t>(sz));
            }
            return out.finish();
        }
        if (stop_now(cancel)) {
            out.cancelled = true;
            out.err = "Cancelled";
            return out.finish();
        }
        auto stage = stage_file();
        if (!stage) {
            out.err = stage.error().message.empty()
                ? "Could not create a temporary file."
                : stage.error().message;
            out.issue = issue_code(stage.error());
            return out.finish();
        }
        const auto staged = ftp::Client::instance().get_to_path(
            source, media::path::path_to_utf8(stage->path()), on_progress, cancel);
        adopt(out, from_ftp_op(staged));
        if (!out.ok) {
            return out.finish();
        }
        out.ok = false;
        std::error_code stage_ec;
        const auto staged_size = fs::file_size(stage->path(), stage_ec);
        if (stage_ec) {
            out.ok = false;
            out.err = stage_ec.message();
            out.issue = from_ec(stage_ec);
            return out.finish();
        }
        {
            const auto src_st = ftp::Client::instance().stat(source);
            if (src_st.ok && src_st.exists && src_st.size != static_cast<std::uint64_t>(staged_size)) {
                    out.err = "The downloaded file does not match the source.";
                out.issue = Issue::Failed;
                return out.finish();
            }
        }
        if (dest_kind == Kind::Ftp) {
            ftp::Address dest;
            if (!ftp::parse(dest_file, dest)) {
                    out.ok = false;
                out.err = "Invalid ftp:// destination.";
                return out.finish();
            }
            const auto put = ftp::Client::instance().put_path(
                dest, media::path::path_to_utf8(stage->path()), on_progress, cancel);
            adopt(out, from_ftp_op(put));
            if (out.ok) {
                out.bytes = staged_size;
                confirm_dest_size(out, dest_file, staged_size);
            }
            return out.finish();
        }
        if (dest_kind == Kind::Ssh) {
            ssh::Address dest;
            if (!ssh::parse(dest_file, dest)) {
                    out.ok = false;
                out.err = "Invalid ssh:// destination.";
                return out.finish();
            }
            const auto put = ssh::Client::instance().put_path(
                dest, media::path::path_to_utf8(stage->path()), on_progress, cancel);
            adopt(out, from_ssh_op(put));
            if (out.ok) {
                out.bytes = staged_size;
                confirm_dest_size(out, dest_file, staged_size);
            }
            return out.finish();
        }
        if (dest_kind == Kind::Vfs) {
            VfsBrowse dest;
            if (!parse_vfs_browse(dest_file, dest)) {
                    out.ok = false;
                out.err = "Invalid vfs:// destination.";
                return out.finish();
            }
            out = deliver_local_to_vfs(dest, stage->path(), staged_size, on_progress, cancel, write_mode, expect);
            return out.finish();
        }
        out.ok = false;
        out.err = "Unsupported copy pair.";
        out.issue = Issue::Failed;
        return out.finish();
    }

    if (src_kind == Kind::Archive && dest_kind == Kind::None) {
        const auto extracted = archive::extract_file(
            src, media::path::path_from_utf8(std::string(dest_file)));
        out.ok = extracted.ok;
        out.err = extracted.err;
        out.bytes = extracted.bytes;
        if (!extracted.ok)
            out.issue = Issue::Failed;
        return out.finish();
    }
    if (src_kind == Kind::None && dest_kind == Kind::Archive) {
        const auto added = archive::add_file(
            dest_file, media::path::path_from_utf8(std::string(src)));
        out.ok = added.ok;
        out.err = added.err;
        out.bytes = added.bytes;
        if (!added.ok)
            out.issue = Issue::Failed;
        return out.finish();
    }
    if (src_kind == Kind::Archive || dest_kind == Kind::Archive) {
        out.err = "Copy that archive through a local folder.";
        out.issue = Issue::Failed;
        return out.finish();
    }

    out.err = "Unsupported copy pair.";
    return out.finish();
}

Result<void> remove_uri(std::string_view uri, bool recursive)
{
    if (uri.empty())
        return failure(Issue::PathInvalid, "The path is empty.");
    const Kind kind = classify(uri);
    const auto st = dest_stat(uri);
    // Local only: a negative stat is enough. Remote SIZE/MDTM often return
    // 550 for files that LIST and DELE still see — do not skip the delete.
    if (kind == Kind::None && st && !st->exists)
        return {};

    switch (kind) {
    case Kind::None:
    case Kind::Ssh:
    case Kind::Ftp:
    case Kind::Archive: {
        ensure_builtin_backends();
        auto gone = from_vfs_op(default_runtime().remove(uri, recursive));
        if (gone)
            return {};
        if (gone.error().code == Issue::NotFound) {
            const auto again = dest_stat(uri);
            if (again && !again->exists)
                return {};
        }
        return gone;
    }
    case Kind::Vfs: {
        ensure_panel_backends();
        return from_vfs_op(default_runtime().remove(uri, recursive));
    }
    case Kind::Mtp:
        return failure(Issue::Failed, "Delete is not available for MTP yet.");
    }
    return failure(Issue::Failed, "Unsupported location.");
}

Result<Receipt> rename_uri(std::string_view src, std::string_view dest)
{
    if (src.empty() || dest.empty())
        return failure(Issue::PathInvalid, "The path is empty.");
    const Kind src_kind = classify(src);
    const Kind dest_kind = classify(dest);
    if (src_kind != dest_kind)
        return failure(Issue::PathInvalid, "Rename must stay on the same location.");
    if (src_kind == Kind::Ssh || src_kind == Kind::Ftp || src_kind == Kind::Archive
        || src_kind == Kind::None) {
        ensure_builtin_backends();
        const auto before = src_kind == Kind::None
            ? dest_stat(src)
            : Result<FileObservation>{};
        auto moved = from_vfs_op(default_runtime().relocate(src, dest));
        if (!moved)
            return moved.error();
        if (before && !before->is_dir)
            return Receipt{before->size};
        return Receipt{};
    }
    if (src_kind == Kind::Vfs) {
        VfsBrowse from;
        VfsBrowse to;
        if (!parse_vfs_browse(src, from) || !parse_vfs_browse(dest, to))
            return failure(Issue::PathInvalid, "Invalid vfs:// path.");
        if (from.mount != to.mount)
            return failure(Issue::PathInvalid, "Rename must stay on the same mount.");
        if (pm::vfs::phone::client_authority(from.mount)) {
            ensure_panel_backends();
            auto moved = from_vfs_op(default_runtime().relocate(src, dest));
            if (!moved)
                return moved.error();
            return Receipt{};
        }
        return failure(Issue::Failed, "Rename is not available for Tanit VFS yet.");
    }
    return failure(Issue::Failed, "Unsupported location.");
}

} // namespace pm::vfs::ops
