#include "pm/vfs/store.hpp"
#include "pm/vfs/native.hpp"
#include "pm/vfs/time.hpp"

#include "path_sanitizer.hpp"
#include "string_utils.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <cerrno>
#include <fstream>
#include <limits>
#include <mutex>
#include <random>
#include <set>
#include <system_error>
#include <unordered_map>
#include <unordered_set>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#if defined(__ANDROID__)
#include <android/log.h>
#endif

namespace pm::vfs {
namespace {

namespace fs = std::filesystem;

void note_list(const char* line)
{
#if defined(__ANDROID__)
    __android_log_print(ANDROID_LOG_INFO, "pm-vfs", "%s", line);
#else
    (void)line;
#endif
}

const char* kDefaultExcludes[] = {
    "vfs-settings.json", ".git", ".svn", ".hg", "node_modules", ".npm", ".yarn",
    ".pnp.cjs", ".pnp.loader.mjs", "Thumbs.db", "desktop.ini", "ehthumbs.db",
    ".DS_Store", ".AppleDouble", ".LSOverride", ".Spotlight-V100", ".Trashes",
    ".fseventsd", ".TemporaryItems", "__MACOSX", ".vscode", ".idea", ".fleet",
    ".env", ".env.local", ".env.production", "zita.json", ".cache", ".turbo",
    ".next", ".nuxt", ".parcel-cache", ".tsbuildinfo", ".angular", ".svelte-kit",
    "__pycache__", ".venv", "venv", ".eggs", ".mypy_cache", ".pytest_cache",
    ".ruff_cache", "target", "coverage", ".nyc_output", "npm-debug.log",
    "yarn-debug.log", "yarn-error.log", ".terraform", ".vagrant", "bower_components",
    "CMakeFiles", "CMakeCache.txt", "cmake_install.cmake", "CMakeScripts", "out",
    "compile_commands.json", ".vs", "Debug", "Release", "x64", "x86", "ipch",
    "packages", "TestResults",
};

bool is_excluded_name(std::string_view name) {
    if (name.empty() || name[0] == '.') return true;
    for (const char* item : kDefaultExcludes)
        if (name == item) return true;
    return false;
}

bool path_excluded(std::string_view rel) {
    std::string seg;
    auto check = [&]() {
        if (!seg.empty() && is_excluded_name(seg)) return true;
        seg.clear();
        return false;
    };
    for (char c : rel) {
        if (c == '/') {
            if (check()) return true;
        } else {
            seg.push_back(c);
        }
    }
    return check();
}

std::string norm_generic(const fs::path& p) {
    std::string s = media::path::path_to_generic_utf8(p);
    while (s.size() > 1 && s.back() == '/') s.pop_back();
#if defined(_WIN32)
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
#endif
    return s;
}

bool inside_root(const fs::path& root, const fs::path& candidate) {
    const auto r = norm_generic(root);
    const auto c = norm_generic(candidate);
    if (r.empty() || c.empty())
        return false;
    if (c == r)
        return true;
    // POSIX filesystem root: every absolute path is a descendant.
    if (r == "/")
        return !c.empty() && c.front() == '/';
    if (r.back() == '/')
        return c.size() > r.size() && c.compare(0, r.size(), r) == 0;
    return c.size() > r.size() && c.compare(0, r.size(), r) == 0 && c[r.size()] == '/';
}

/// Single path component for dynamic user/home mounts (no traversal).
bool user_id_component_ok(std::string_view uid) noexcept
{
    if (uid.empty() || uid.size() > 128 || uid == "." || uid == "..")
        return false;
    for (unsigned char c : uid) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
            || c == '-' || c == '_' || c == '.';
        if (!ok)
            return false;
    }
    if (uid.find('/') != std::string_view::npos || uid.find('\\') != std::string_view::npos)
        return false;
    return true;
}

Error stop_error(OperationContext::Stop reason)
{
    if (reason == OperationContext::Stop::Cancelled)
        return Error::make("ECANCELLED", "Cancelled");
    return Error::make("EGRANT", "the grant changed");
}

bool entry_is_symlink(const fs::path& p, std::error_code& ec)
{
    ec.clear();
    const auto st = fs::symlink_status(p, ec);
    if (ec)
        return false;
    return fs::is_symlink(st);
}

/// Create an empty file only if it does not exist (no truncate race).
bool create_new_empty_file(const fs::path& path, std::error_code& ec)
{
    ec.clear();
#if defined(_WIN32)
    const HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        if (err == ERROR_FILE_EXISTS || err == ERROR_ALREADY_EXISTS)
            ec = std::make_error_code(std::errc::file_exists);
        else
            ec = std::error_code(static_cast<int>(err), std::system_category());
        return false;
    }
    CloseHandle(h);
    return true;
#else
    const int fd = ::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY, 0644);
    if (fd < 0) {
        ec = std::error_code(errno, std::generic_category());
        return false;
    }
    ::close(fd);
    return true;
#endif
}

/// Rename that fails if the destination already exists (no silent replace).
bool rename_noreplace(const fs::path& from, const fs::path& to, std::error_code& ec)
{
    ec.clear();
#if defined(_WIN32)
    if (MoveFileExW(from.c_str(), to.c_str(), 0))
        return true;
    const DWORD err = GetLastError();
    if (err == ERROR_ALREADY_EXISTS || err == ERROR_FILE_EXISTS)
        ec = std::make_error_code(std::errc::file_exists);
    else if (err == ERROR_NOT_SAME_DEVICE)
        ec = std::make_error_code(std::errc::cross_device_link);
    else
        ec = std::error_code(static_cast<int>(err), std::system_category());
    return false;
#else
    // Best-effort no-replace: refuse when the destination exists, then rename.
    struct stat st {};
    if (::lstat(to.c_str(), &st) == 0) {
        ec = std::make_error_code(std::errc::file_exists);
        return false;
    }
    if (errno != ENOENT) {
        ec = std::error_code(errno, std::generic_category());
        return false;
    }
    if (::rename(from.c_str(), to.c_str()) == 0)
        return true;
    ec = std::error_code(errno, std::generic_category());
    return false;
#endif
}

bool is_physical_mount_root(const fs::path& mount_root, const fs::path& abs)
{
    return norm_generic(mount_root) == norm_generic(abs);
}

std::string trim_slashes(std::string s) {
    while (!s.empty() && s.front() == '/') s.erase(s.begin());
    while (!s.empty() && s.back() == '/') s.pop_back();
    return s;
}

std::string join_rel2(std::string a, std::string b) {
    a = trim_slashes(std::move(a));
    b = trim_slashes(std::move(b));
    if (a.empty()) return b;
    if (b.empty()) return a;
    return a + "/" + b;
}

bool is_uuid(std::string_view s) {
    if (s.size() != 36) return false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (s[i] != '-') return false;
            continue;
        }
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (!std::isxdigit(c)) return false;
    }
    return true;
}

std::int64_t mtime_ms(const fs::path& p) {
    std::error_code ec;
    const auto ft = fs::last_write_time(p, ec);
    if (ec) return 0;
    const auto ms = pm::vfs::time::to_unix_millis(pm::vfs::time::from_file_time(ft));
    return ms.value_or(0);
}

std::string mime_for(std::string_view name, bool is_dir) {
    if (is_dir) return "inode/directory";
    const auto ext = media::strutil::path_ext_lower(name);
    if (ext == ".txt" || ext == ".md" || ext == ".log") return "text/plain";
    if (ext == ".json") return "application/json";
    if (ext == ".html" || ext == ".htm") return "text/html";
    if (ext == ".png") return "image/png";
    if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
    if (ext == ".gif") return "image/gif";
    if (ext == ".webp") return "image/webp";
    if (ext == ".zip") return "application/zip";
    if (ext == ".pdf") return "application/pdf";
    return "application/octet-stream";
}

std::string parent_of(const std::string& rel) {
    const auto slash = rel.rfind('/');
    if (slash == std::string::npos) return ".";
    if (slash == 0) return ".";
    return rel.substr(0, slash);
}

Node make_node(const std::string& rel, const fs::path& abs) {
    Node n;
    n.name = media::strutil::path_leaf(rel);
    n.path = rel;
    n.parent = parent_of(rel);
    std::error_code ec;
    const auto st = fs::symlink_status(abs, ec);
    if (ec) {
        n.type = "file";
        n.metadata_valid = META_TYPE;
        n.mime = mime_for(n.name, false);
        n.metadata_valid |= META_MIME;
        return n;
    }
    if (fs::is_symlink(st)) {
        n.type = "file";
        n.mime = "inode/symlink";
        n.mtime = mtime_ms(abs);
        n.metadata_valid = META_TYPE | META_MIME | META_MTIME;
        return n;
    }
    const bool dir = fs::is_directory(st);
    n.type = dir ? "dir" : "file";
    n.mime = mime_for(n.name, dir);
    n.metadata_valid = META_TYPE | META_MIME;
    if (!dir && fs::is_regular_file(st)) {
        const auto sz = fs::file_size(abs, ec);
        if (!ec) {
            n.size = static_cast<std::uint64_t>(sz);
            n.metadata_valid |= META_SIZE;
        }
    } else if (dir) {
        n.metadata_valid |= META_SIZE; // directories report size 0 explicitly
    }
    n.mtime = mtime_ms(abs);
    n.metadata_valid |= META_MTIME;
    return n;
}

/// Name + type only. Uses directory_entry type hints; no size/mtime syscalls.
Node make_basic_node(const std::string& rel, bool is_dir, bool is_symlink)
{
    Node n;
    n.name = media::strutil::path_leaf(rel);
    n.path = rel;
    n.parent = parent_of(rel);
    if (is_symlink) {
        n.type = "file";
        n.mime = "inode/symlink";
        n.metadata_valid = META_TYPE | META_MIME;
        return n;
    }
    n.type = is_dir ? "dir" : "file";
    n.mime = mime_for(n.name, is_dir);
    n.metadata_valid = META_TYPE | META_MIME;
    return n;
}

std::vector<std::string> gitignore_patterns(const fs::path& root, const fs::path& dir) {
    std::vector<std::string> patterns;
    std::vector<fs::path> chain;
    fs::path cur = dir;
    const auto root_n = norm_generic(root);
    while (true) {
        chain.push_back(cur);
        if (norm_generic(cur) == root_n) break;
        auto parent = cur.parent_path();
        if (parent == cur) break;
        cur = parent;
    }
    std::reverse(chain.begin(), chain.end());
    for (const auto& d : chain) {
        std::ifstream in(d / ".gitignore");
        if (!in) continue;
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            std::size_t b = 0;
            while (b < line.size() && (line[b] == ' ' || line[b] == '\t')) ++b;
            if (b >= line.size() || line[b] == '#') continue;
            patterns.push_back(line.substr(b));
        }
    }
    return patterns;
}

bool ignored_by(const std::vector<std::string>& patterns, const std::string& rel, bool is_dir) {
    for (std::string pat : patterns) {
        bool dir_only = false;
        if (!pat.empty() && pat.back() == '/') {
            dir_only = true;
            pat.pop_back();
        }
        if (pat.empty()) continue;
        if (dir_only && !is_dir) continue;
        if (pat.find('/') == std::string::npos && pat.find('*') == std::string::npos && pat.find('?') == std::string::npos) {
            if (rel == pat) return true;
            const auto slash = rel.rfind('/');
            const auto name = slash == std::string::npos ? rel : rel.substr(slash + 1);
            if (name == pat) return true;
            continue;
        }
        if (match_glob(pat, rel)) return true;
    }
    return false;
}

struct FolderBytes {
    std::uint64_t bytes = 0;
    bool ok = true;
};

FolderBytes folder_bytes(const fs::path& root, const std::vector<std::string>& skip_rels) {
    FolderBytes out;
    std::error_code ec;
    if (!fs::exists(root, ec)) {
        if (ec && ec != std::errc::no_such_file_or_directory)
            out.ok = false;
        return out;
    }
    for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec);
         it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) {
            // Permission-denied skips are intentional; other walk errors fail closed.
            if (ec == std::errc::permission_denied) {
                ec.clear();
                continue;
            }
            out.ok = false;
            return out;
        }
        const auto rel = media::path::path_to_generic_utf8(fs::relative(it->path(), root, ec));
        if (ec) {
            out.ok = false;
            return out;
        }
        bool skip = false;
        for (const auto& s : skip_rels) {
            if (rel == s || rel.rfind(s + "/", 0) == 0) {
                skip = true;
                break;
            }
        }
        if (skip) {
            it.disable_recursion_pending();
            continue;
        }
        if (it->is_symlink(ec))
            continue;
        if (ec) {
            out.ok = false;
            return out;
        }
        if (it->is_regular_file(ec)) {
            const auto sz = it->file_size(ec);
            if (ec) {
                out.ok = false;
                return out;
            }
            out.bytes += static_cast<std::uint64_t>(sz);
        } else if (ec) {
            out.ok = false;
            return out;
        }
    }
    return out;
}

FolderBytes entry_bytes(const fs::path& abs) {
    FolderBytes out;
    std::error_code ec;
    const auto st = fs::symlink_status(abs, ec);
    if (ec) {
        out.ok = false;
        return out;
    }
    if (fs::is_symlink(st) || fs::is_regular_file(st)) {
        const auto sz = fs::file_size(abs, ec);
        if (ec && !fs::is_symlink(st)) {
            out.ok = false;
            return out;
        }
        out.bytes = ec ? 0 : static_cast<std::uint64_t>(sz);
        return out;
    }
    if (fs::is_directory(st))
        return folder_bytes(abs, {});
    return out;
}

std::mutex& quota_reserve_mutex() {
    static std::mutex mu;
    return mu;
}

std::unordered_map<std::string, std::uint64_t>& quota_reservations() {
    static std::unordered_map<std::string, std::uint64_t> map;
    return map;
}

void release_quota_reservation(const std::string& owner, std::uint64_t bytes) {
    if (owner.empty() || bytes == 0)
        return;
    std::lock_guard<std::mutex> lock(quota_reserve_mutex());
    auto& map = quota_reservations();
    auto it = map.find(owner);
    if (it == map.end())
        return;
    if (it->second <= bytes)
        map.erase(it);
    else
        it->second -= bytes;
}

std::string env_or(const char* key) {
    const char* v = std::getenv(key);
    return v ? std::string(v) : std::string{};
}

// ── Process-local directory list snapshots (TTL + single-flight) ────────────
// Keyed by caller.user_id + mount + virtual path + glob + abs dir. Never share
// one user's listing with another. Mutations mark the parent dir dirty.

constexpr auto k_list_snap_ttl = std::chrono::seconds(30);
constexpr std::size_t k_list_snap_max_entries = 50'000;
constexpr std::size_t k_list_snap_max_slots = 32;

struct ListSnapEntry {
    std::string name;
    bool is_dir = false;
    bool is_symlink = false;
    bool type_known = false;
    bool size_known = false;
    std::uint64_t size = 0;
    bool mtime_known = false;
    std::int64_t mtime_ms = 0;
    bool virtual_bind = false;
};

struct ListSnapshot {
    std::string id;
    std::string cache_key;
    std::string dir_abs;
    std::vector<ListSnapEntry> entries;
    std::chrono::steady_clock::time_point created {};
    std::chrono::steady_clock::time_point build_started {};
};

struct ListSnapCache {
    std::mutex mu;
    std::condition_variable cv;
    std::unordered_map<std::string, std::shared_ptr<const ListSnapshot>> snaps;
    std::unordered_set<std::string> building;
    /// dir_abs → last dirtied time (invalidate + prevent stale publish).
    std::unordered_map<std::string, std::chrono::steady_clock::time_point> dirtied;
};

ListSnapCache& list_snap_cache()
{
    static ListSnapCache cache;
    return cache;
}

std::string make_list_snap_id()
{
    static std::atomic<std::uint64_t> seq {1};
    const auto n = seq.fetch_add(1, std::memory_order_relaxed);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%llx", static_cast<unsigned long long>(n));
    return buf;
}

std::string list_snap_key(const Caller& caller, std::string_view mount, std::string_view virtual_rel,
                          std::string_view glob, const fs::path& abs)
{
    std::string key;
    key.reserve(caller.user_id.size() + mount.size() + virtual_rel.size() + glob.size() + 64);
    key.append(caller.user_id);
    key.push_back('\0');
    key.append(mount);
    key.push_back('\0');
    key.append(virtual_rel);
    key.push_back('\0');
    key.append(glob);
    key.push_back('\0');
    key.append(norm_generic(abs));
    return key;
}

bool list_snap_fresh(const ListSnapshot& snap, const ListSnapCache& cache)
{
    const auto now = std::chrono::steady_clock::now();
    if (now - snap.created > k_list_snap_ttl)
        return false;
    const auto dit = cache.dirtied.find(snap.dir_abs);
    if (dit != cache.dirtied.end() && dit->second > snap.build_started)
        return false;
    return true;
}

void list_snap_evict_locked(ListSnapCache& cache)
{
    const auto now = std::chrono::steady_clock::now();
    for (auto it = cache.snaps.begin(); it != cache.snaps.end();) {
        if (!it->second || !list_snap_fresh(*it->second, cache))
            it = cache.snaps.erase(it);
        else
            ++it;
    }
    while (cache.snaps.size() > k_list_snap_max_slots) {
        auto oldest = cache.snaps.begin();
        for (auto it = cache.snaps.begin(); it != cache.snaps.end(); ++it) {
            if (it->second->created < oldest->second->created)
                oldest = it;
        }
        cache.snaps.erase(oldest);
    }
}

void note_listing_changed(const fs::path& entry_abs)
{
    if (entry_abs.empty())
        return;
    std::error_code ec;
    const auto canon = fs::weakly_canonical(entry_abs, ec);
    const fs::path& path = ec ? entry_abs : canon;
    const std::string self = norm_generic(path);
    const std::string parent = norm_generic(path.parent_path());
    const auto now = std::chrono::steady_clock::now();
    auto& cache = list_snap_cache();
    std::lock_guard<std::mutex> lock(cache.mu);
    cache.dirtied[self] = now;
    if (!parent.empty())
        cache.dirtied[parent] = now;
    for (auto it = cache.snaps.begin(); it != cache.snaps.end();) {
        if (!it->second) {
            it = cache.snaps.erase(it);
            continue;
        }
        const auto& d = it->second->dir_abs;
        if (d == self || d == parent)
            it = cache.snaps.erase(it);
        else
            ++it;
    }
}

} // namespace

QuotaConfig quota_config_from_env() {
    QuotaConfig cfg;
    const auto raw = env_or("VFS_QUOTA_DEFAULT_MB");
    if (!raw.empty()) {
        try {
            const double n = std::stod(raw);
            if (n >= 0) cfg.default_mb = n;
        } catch (...) {
        }
    }
    cfg.unlimited = cfg.default_mb == 0;
    if (cfg.unlimited) cfg.default_bytes = 0;
    else cfg.default_bytes = static_cast<std::uint64_t>(std::llround(cfg.default_mb * 1024.0 * 1024.0));
    return cfg;
}

bool would_exceed_quota(std::uint64_t used, std::uint64_t incoming, std::uint64_t limit, std::uint64_t replacing) {
    if (limit == 0 || incoming <= replacing)
        return false;
    const auto growth = incoming - replacing;
    return used >= limit || growth > (limit - used);
}

bool is_home_quota_target(std::string_view mount, std::string_view user_id, bool is_bind) {
    // Bind targets store bytes on another mount; they are not the home ledger.
    if (is_bind || user_id.empty())
        return false;
    return mount == "home" || media::strutil::starts_with_ascii_ci(mount, "user:") || is_uuid(mount);
}

bool is_default_admin_id(std::string_view user_id) {
    if (user_id.empty()) return false;
    auto env = env_or("DEFAULT_ADMIN_ID");
    while (!env.empty() && (env.front() == ' ' || env.front() == '"')) env.erase(env.begin());
    while (!env.empty() && (env.back() == ' ' || env.back() == '"' || env.back() == '\'')) env.pop_back();
    while (!env.empty() && env.front() == '\'') env.erase(env.begin());
    return !env.empty() && env == user_id;
}

const Mount* Store::find_mount(std::string_view name) const {
    for (const auto& m : mounts_)
        if (m.name == name) return &m;
    return nullptr;
}

std::filesystem::path Store::jail(const fs::path& root, std::string_view rel, Error& err,
                                  bool allow_final_symlink, bool allow_missing) const
{
    const auto clean = sanitize_subpath(rel, err);
    if (err)
        return {};
    if (path_excluded(clean)) {
        err = Error::make("EACCES", "Forbidden");
        return {};
    }
    std::error_code ec;
    fs::path cur = fs::weakly_canonical(root, ec);
    if (ec || cur.empty()) {
        // New home directories may not exist until the first write.
        auto abs_root = fs::absolute(root, ec);
        if (ec || abs_root.empty()) {
            err = Error::make("EIO", ec ? ec.message() : "mount root is invalid");
            return {};
        }
        abs_root = abs_root.lexically_normal();
        const auto parent = abs_root.parent_path();
        auto parent_canon = fs::weakly_canonical(parent, ec);
        if (ec || parent_canon.empty()) {
            err = Error::make("EIO", ec ? ec.message() : "mount root is invalid");
            return {};
        }
        cur = parent_canon / abs_root.filename();
        if (cur.filename() != abs_root.filename() || !inside_root(parent_canon, cur)) {
            err = Error::make("EFORBIDDEN", "path escapes mount root");
            return {};
        }
    }
    const fs::path trusted_root = cur;
    if (clean.empty())
        return trusted_root;

    std::size_t i = 0;
    while (i < clean.size()) {
        const auto slash = clean.find('/', i);
        const auto end = slash == std::string::npos ? clean.size() : slash;
        const auto part = clean.substr(i, end - i);
        const bool last = end == clean.size();
        const fs::path next = cur / fs::path(part);
        const auto st = fs::symlink_status(next, ec);
        if (ec) {
            if (ec == std::errc::no_such_file_or_directory) {
                if (!last && !allow_missing) {
                    err = Error::make("ENOENT", "Not found");
                    return {};
                }
                std::error_code parent_ec;
                const auto parent_st = fs::symlink_status(cur, parent_ec);
                if (parent_ec == std::errc::no_such_file_or_directory) {
                    // Parent also missing: nested create under a pending path, or
                    // the mount root itself before the first write.
                    if (!allow_missing && cur != trusted_root) {
                        err = Error::make("ENOENT", "Not found");
                        return {};
                    }
                    if (!inside_root(trusted_root, next)
                        && norm_generic(trusted_root) != norm_generic(next)) {
                        err = Error::make("EFORBIDDEN", "path escapes mount root");
                        return {};
                    }
                    if (last)
                        return next;
                    cur = next;
                    i = end + 1;
                    continue;
                }
                if (parent_ec || !fs::is_directory(parent_st) || fs::is_symlink(parent_st)) {
                    err = Error::make(parent_ec ? "EIO" : "ENOTDIR",
                                      parent_ec ? parent_ec.message() : "Not a directory");
                    return {};
                }
                if (!inside_root(trusted_root, cur)) {
                    err = Error::make("EFORBIDDEN", "path escapes mount root");
                    return {};
                }
                if (last)
                    return next;
                // Nested create: keep walking lexically under the mount root.
                cur = next;
                i = end + 1;
                continue;
            }
            err = Error::make("EIO", ec.message());
            return {};
        }
        if (fs::is_symlink(st)) {
            if (!(allow_final_symlink && last)) {
                err = Error::make("ELOOP", "symbolic links are not allowed");
                return {};
            }
            if (!inside_root(trusted_root, cur)) {
                err = Error::make("EFORBIDDEN", "path escapes mount root");
                return {};
            }
            return next;
        }
        if (last) {
            if (!inside_root(trusted_root, next) && norm_generic(trusted_root) != norm_generic(next)) {
                // Resolve real directories without following a final file.
                if (fs::is_directory(st)) {
                    auto canon = fs::weakly_canonical(next, ec);
                    if (ec || !inside_root(trusted_root, canon)) {
                        err = Error::make("EFORBIDDEN", "path escapes mount root");
                        return {};
                    }
                    return canon;
                }
                if (!inside_root(trusted_root, cur)) {
                    err = Error::make("EFORBIDDEN", "path escapes mount root");
                    return {};
                }
                return next;
            }
            if (fs::is_directory(st)) {
                auto canon = fs::weakly_canonical(next, ec);
                if (!ec)
                    return canon;
            }
            return next;
        }
        if (!fs::is_directory(st)) {
            err = Error::make("ENOTDIR", "Not a directory");
            return {};
        }
        auto canon = fs::weakly_canonical(next, ec);
        if (ec || !inside_root(trusted_root, canon)) {
            err = Error::make(ec ? "EIO" : "EFORBIDDEN",
                              ec ? ec.message() : "path escapes mount root");
            return {};
        }
        cur = std::move(canon);
        i = end + 1;
    }
    return cur;
}

Store::Resolved Store::resolve(const Caller& caller, std::string_view mount_name, std::string_view subpath,
                               bool for_write, Error& err) const {
    Resolved out;
    out.requested_mount = std::string(mount_name);
    std::string sub(subpath);
    const auto clean = sanitize_subpath(sub, err);
    if (err) return {};
    sub = clean;

    const Mount* named = find_mount(mount_name);
    std::string owner;
    Mount host;
    std::string host_name(mount_name);
    if (named) {
        // Internal account root is not externally browsable unless marked public
        // or the caller is the default admin.
        if (named->name == "root" && !named->is_public && !is_default_admin_id(caller.user_id)) {
            err = Error::make("EACCES", "Forbidden");
            return {};
        }
        host = *named;
    } else if (mount_name == "home" || media::strutil::starts_with_ascii_ci(mount_name, "user:") || is_uuid(mount_name)) {
        if (caller.user_id.empty()) {
            err = Error::make("auth_required", "home mount requires authentication");
            err.status = 401;
            return {};
        }
        std::string uid = caller.user_id;
        if (media::strutil::starts_with_ascii_ci(mount_name, "user:"))
            uid = std::string(mount_name.substr(5));
        else if (is_uuid(mount_name))
            uid = std::string(mount_name);
        if (!user_id_component_ok(uid)) {
            err = Error::make("EINVAL", "invalid user id");
            return {};
        }
        // Cross-user access requires an explicit admin identity.
        if (uid != caller.user_id && !is_default_admin_id(caller.user_id)) {
            err = Error::make("EACCES", "Forbidden");
            return {};
        }
        const Mount* root = find_mount("root");
        if (!root) {
            err = Error::make("ENOENT", "root mount is required for home");
            return {};
        }
        host = *root;
        host.name = host_name;
        host.root = root->root / fs::path(uid);
        if (!inside_root(root->root, host.root) && norm_generic(root->root / uid) != norm_generic(host.root)) {
            // Derived user root must stay under the configured account root.
            std::error_code ec;
            const auto parent = fs::weakly_canonical(root->root, ec);
            const auto child = parent / uid;
            if (ec || !inside_root(parent, child)) {
                err = Error::make("EFORBIDDEN", "user root escapes account root");
                return {};
            }
            host.root = child;
        }
        owner = uid;
    } else {
        err = Error::make("ENOENT", "Mount '" + std::string(mount_name) + "' not found");
        return {};
    }

    std::set<std::string> visited;
    std::string current_mount = host_name;
    Mount current = host;
    std::string current_sub = sub;
    std::string current_owner = owner;
    bool is_bind = false;
    bool readonly = false;

    for (int depth = 0; depth < 9; ++depth) {
        const Bind* best = nullptr;
        std::size_t best_len = 0;
        bool have = false;
        for (const auto& b : binds_) {
            if (b.target_mount != current_mount) continue;
            const auto bind_path = trim_slashes(b.target_path);
            // Empty target path binds the whole mount (including descendants).
            const bool match = bind_path.empty()
                || current_sub == bind_path
                || current_sub.rfind(bind_path + "/", 0) == 0;
            if (!match)
                continue;
            if (!have || bind_path.size() > best_len) {
                best = &b;
                best_len = bind_path.size();
                have = true;
            }
        }
        if (!best) break;
        if (visited.count(best->source_mount)) {
            err = Error::make("ELOOP", "ELOOP: Bind mount cycle detected");
            return {};
        }
        if (visited.size() >= 8) {
            err = Error::make("EMLINK", "EMLINK: Maximum bind mount depth exceeded");
            return {};
        }
        visited.insert(best->source_mount);
        const Mount* src = nullptr;
        Mount src_mount;
        std::string src_owner = current_owner;
        if (best->source_mount == "home" || media::strutil::starts_with_ascii_ci(best->source_mount, "user:")) {
            std::string uid = best->source_mount == "home" ? current_owner : best->source_mount.substr(5);
            if (!user_id_component_ok(uid)) {
                err = Error::make("EINVAL", "invalid bind source user id");
                return {};
            }
            if (uid != caller.user_id && !is_default_admin_id(caller.user_id)
                && uid != current_owner) {
                err = Error::make("EACCES", "Forbidden");
                return {};
            }
            const Mount* root = find_mount("root");
            if (!root) {
                err = Error::make("ENOENT", "Bind source mount not found: " + best->source_mount);
                return {};
            }
            src_mount = *root;
            src_mount.root = root->root / fs::path(uid);
            if (!inside_root(root->root, src_mount.root)) {
                err = Error::make("EFORBIDDEN", "bind source escapes account root");
                return {};
            }
            src_mount.name = best->source_mount;
            src = &src_mount;
            src_owner = uid;
        } else {
            src = find_mount(best->source_mount);
            if (!src) {
                err = Error::make("ENOENT", "Bind source mount not found: " + best->source_mount);
                return {};
            }
            src_mount = *src;
            src = &src_mount;
        }
        const auto bind_path = trim_slashes(best->target_path);
        std::string remaining;
        if (bind_path.empty())
            remaining = current_sub;
        else if (current_sub.size() == bind_path.size())
            remaining.clear();
        else
            remaining = current_sub.substr(bind_path.size() + 1);
        current_sub = join_rel2(best->source_subpath, remaining);
        current = src_mount;
        current_mount = best->source_mount;
        if (best->acl == "inherit") current_owner = owner;
        else current_owner = src_owner;
        is_bind = true;
        readonly = readonly || best->readonly;
        (void)src;
    }

    if (for_write && is_bind && readonly) {
        err = Error::make("EACCES", "readonly bind");
        return {};
    }
    out.mount = current;
    out.mount_name = current_mount;
    out.rel = current_sub;
    out.virtual_rel = sub;
    out.owner_id = current_owner.empty() ? caller.user_id : current_owner;
    out.is_bind = is_bind;
    out.readonly = readonly;
    out.requested_mount = std::string(mount_name);
    return out;
}

Store::QuotaHold::QuotaHold(QuotaHold&& other) noexcept
    : owner(std::move(other.owner)), bytes(other.bytes)
{
    other.bytes = 0;
}

Store::QuotaHold& Store::QuotaHold::operator=(QuotaHold&& other) noexcept {
    if (this == &other)
        return *this;
    release();
    owner = std::move(other.owner);
    bytes = other.bytes;
    other.bytes = 0;
    return *this;
}

Store::QuotaHold::~QuotaHold() {
    release();
}

void Store::QuotaHold::release() {
    if (bytes == 0)
        return;
    release_quota_reservation(owner, bytes);
    bytes = 0;
    owner.clear();
}

Error Store::check_quota(const Caller& caller, const Resolved& resolved, std::uint64_t incoming,
                         std::uint64_t replacing, QuotaHold* reserve_out) const {
    const std::string owner = resolved.owner_id.empty() ? caller.user_id : resolved.owner_id;
    if (!user_id_component_ok(owner))
        return Error::ok();
    if (!is_home_quota_target(resolved.requested_mount, owner, resolved.is_bind)
        && !is_home_quota_target(resolved.mount_name, owner, resolved.is_bind))
        return Error::ok();
    if (is_default_admin_id(owner) || is_default_admin_id(caller.user_id))
        return Error::ok();
    const auto cfg = quota_config_from_env();
    if (cfg.unlimited)
        return Error::ok();
    std::vector<std::string> skip;
    for (const auto& b : binds_) {
        if (b.target_mount == "home" || b.target_mount == owner
            || media::strutil::starts_with_ascii_ci(b.target_mount, "user:"))
            skip.push_back(trim_slashes(b.target_path));
    }
    // Quota follows the storage owner, not the URI used to reach the bytes.
    const Mount* root = find_mount("root");
    if (!root)
        return Error::make("EIO", "quota root is unavailable");
    const fs::path measure = root->root / fs::path(owner);
    const auto measured = folder_bytes(measure, skip);
    if (!measured.ok)
        return Error::make("EIO", "quota usage is unavailable");
    const std::uint64_t growth =
        (incoming > replacing) ? (incoming - replacing) : 0;
    {
        std::lock_guard<std::mutex> lock(quota_reserve_mutex());
        const std::uint64_t reserved = [&]() -> std::uint64_t {
            const auto it = quota_reservations().find(owner);
            return it == quota_reservations().end() ? 0 : it->second;
        }();
        if (would_exceed_quota(measured.bytes + reserved, incoming, cfg.default_bytes, replacing))
            return Error::make("EDQUOT", "Quota exceeded");
        if (reserve_out && growth > 0) {
            quota_reservations()[owner] = reserved + growth;
            reserve_out->release();
            reserve_out->owner = owner;
            reserve_out->bytes = growth;
        }
    }
    return Error::ok();
}

std::vector<MountInfo> Store::mounts() const {
    std::vector<MountInfo> out;
    out.reserve(mounts_.size());
    for (const auto& m : mounts_) out.push_back(MountInfo{m.name});
    return out;
}

ListResult Store::list(const Caller& caller, std::string_view mount, std::string_view subpath,
                       std::string_view glob, std::size_t limit, std::string_view after,
                       ListDetail detail) const {
    ListResult result;
    Error err;
    auto resolved = resolve(caller, mount, subpath, false, err);
    if (err) {
        result.error = err;
        return result;
    }
    auto abs = jail(resolved.mount.root, resolved.rel, err);
    if (err) {
        result.error = err;
        return result;
    }
    std::error_code ec;
    const auto dir_st = fs::symlink_status(abs, ec);
    if (ec) {
        result.error = Error::make(ec == std::errc::no_such_file_or_directory ? "ENOENT" : "EIO",
                                   ec == std::errc::no_such_file_or_directory ? "Not found" : ec.message());
        return result;
    }
    if (fs::is_symlink(dir_st)) {
        result.error = Error::make("ELOOP", "symbolic links are not allowed");
        return result;
    }
    if (!fs::is_directory(dir_st)) {
        result.error = Error::make("ENOTDIR", "Not found");
        return result;
    }

    const std::string dir_abs = norm_generic(abs);
    const std::string cache_key =
        list_snap_key(caller, mount, resolved.virtual_rel, glob, abs);
    std::shared_ptr<const ListSnapshot> snap;

    {
        auto& cache = list_snap_cache();
        std::unique_lock<std::mutex> lock(cache.mu);
        list_snap_evict_locked(cache);
        for (;;) {
            const auto hit = cache.snaps.find(cache_key);
            if (hit != cache.snaps.end() && hit->second && list_snap_fresh(*hit->second, cache)) {
                snap = hit->second;
                break;
            }
            if (!cache.building.count(cache_key))
                break;
            cache.cv.wait(lock);
        }
        if (!snap)
            cache.building.insert(cache_key);
    }

    if (!snap) {
        auto built = std::make_shared<ListSnapshot>();
        built->cache_key = cache_key;
        built->dir_abs = dir_abs;
        built->build_started = std::chrono::steady_clock::now();
        built->id = make_list_snap_id();

        // Pass 1: native enumeration. resolve() already jailed this caller.
        std::vector<NativeDirEntry> native_rows;
        Error enum_err = native_enumerate(abs, native_rows);
        if (enum_err) {
            auto& cache = list_snap_cache();
            std::lock_guard<std::mutex> lock(cache.mu);
            cache.building.erase(cache_key);
            cache.cv.notify_all();
            result.error = enum_err;
            note_list(("list walk fail " + enum_err.code + " " + enum_err.message).c_str());
            return result;
        }
        built->entries.reserve(native_rows.size());
        std::size_t excluded = 0;
        std::size_t walk_dirs = 0;
        std::size_t walk_files = 0;
        std::size_t walk_untyped = 0;
        for (auto& ne : native_rows) {
            if (is_excluded_name(ne.name)) {
                ++excluded;
                continue;
            }
            if (!glob.empty() && !match_glob(glob, ne.name))
                continue;
            ListSnapEntry row;
            row.name = std::move(ne.name);
            row.is_dir = ne.is_dir;
            row.is_symlink = ne.is_symlink;
            row.type_known = ne.type_known;
            row.size_known = ne.size_known;
            row.size = ne.size;
            row.mtime_known = ne.mtime_known;
            row.mtime_ms = ne.mtime_ms;
            if (!row.type_known) {
                std::error_code sec;
                const auto st = fs::symlink_status(abs / row.name, sec);
                if (!sec) {
                    row.is_symlink = fs::is_symlink(st);
                    row.is_dir = !row.is_symlink && fs::is_directory(st);
                    row.type_known = true;
                }
            }
            if (!row.type_known)
                ++walk_untyped;
            else if (row.is_dir)
                ++walk_dirs;
            else
                ++walk_files;
            built->entries.push_back(std::move(row));
        }
        {
            std::string rel(resolved.virtual_rel);
            if (rel.size() > 160)
                rel.resize(160);
            char line[384];
            std::snprintf(line, sizeof(line),
                          "list walk mount=%.*s rel=%s native=%zu kept=%zu excluded=%zu dirs=%zu files=%zu untyped=%zu",
                          static_cast<int>(mount.size()), mount.data(), rel.c_str(), native_rows.size(),
                          built->entries.size(), excluded, walk_dirs, walk_files, walk_untyped);
            note_list(line);
        }
        if (!resolved.is_bind) {
            std::set<std::string> names;
            for (const auto& L : built->entries)
                names.insert(L.name);
            const auto here = trim_slashes(resolved.virtual_rel);
            for (const auto& b : binds_) {
                if (b.target_mount != std::string(mount) && b.target_mount != resolved.requested_mount)
                    continue;
                const auto bind_path = trim_slashes(b.target_path);
                std::string child;
                if (here.empty()) {
                    if (bind_path.empty())
                        continue;
                    child = bind_path.substr(0, bind_path.find('/'));
                } else if (bind_path.rfind(here + "/", 0) == 0) {
                    auto rest = bind_path.substr(here.size() + 1);
                    child = rest.substr(0, rest.find('/'));
                }
                if (child.empty() || names.count(child))
                    continue;
                if (!glob.empty() && !match_glob(glob, child))
                    continue;
                ListSnapEntry row;
                row.name = child;
                row.is_dir = true;
                row.type_known = true;
                row.virtual_bind = true;
                built->entries.push_back(std::move(row));
                names.insert(child);
            }
        }
        std::sort(built->entries.begin(), built->entries.end(),
                  [](const ListSnapEntry& a, const ListSnapEntry& b) { return a.name < b.name; });
        built->created = std::chrono::steady_clock::now();

        auto& cache = list_snap_cache();
        std::lock_guard<std::mutex> lock(cache.mu);
        cache.building.erase(cache_key);
        const bool too_large = built->entries.size() > k_list_snap_max_entries;
        const auto dit = cache.dirtied.find(dir_abs);
        const bool stale =
            dit != cache.dirtied.end() && dit->second > built->build_started;
        if (!too_large && !stale) {
            cache.snaps[cache_key] = built;
            list_snap_evict_locked(cache);
        }
        snap = std::move(built);
        cache.cv.notify_all();
    }

    result.snapshot = snap->id;
    result.total = snap->entries.size();

    // Page from the snapshot (no re-walk).
    std::size_t begin = 0;
    if (!after.empty()) {
        // First name strictly greater than @p after (same as erase name <= after).
        const auto it = std::upper_bound(
            snap->entries.begin(), snap->entries.end(), after,
            [](std::string_view cursor, const ListSnapEntry& e) { return cursor < e.name; });
        begin = static_cast<std::size_t>(it - snap->entries.begin());
    }
    std::size_t end = snap->entries.size();
    if (limit > 0 && begin + limit < end) {
        end = begin + limit;
        result.next = snap->entries[end - 1].name;
    }

    // Pass 2: enrich only the page.
    const auto here = trim_slashes(resolved.virtual_rel);
    result.entries.reserve(end - begin);
    for (std::size_t i = begin; i < end; ++i) {
        const auto& L = snap->entries[i];
        const std::string rel = join_rel2(resolved.virtual_rel, L.name);
        if (L.virtual_bind) {
            Node n;
            n.name = L.name;
            n.path = join_rel2(here, L.name);
            n.parent = here.empty() ? "." : here;
            n.type = "dir";
            n.mime = "inode/directory";
            n.metadata_valid = META_TYPE | META_MIME | META_SIZE;
            result.entries.push_back(std::move(n));
            continue;
        }
        if (detail == ListDetail::Basic) {
            result.entries.push_back(make_basic_node(rel, L.is_dir, L.is_symlink));
            continue;
        }
        const fs::path child_abs = abs / L.name;
        if (L.is_symlink || !L.type_known || !L.size_known || !L.mtime_known) {
            result.entries.push_back(make_node(rel, child_abs));
            continue;
        }
        Node n = make_basic_node(rel, L.is_dir, false);
        n.size = L.size;
        n.mtime = L.mtime_ms;
        n.metadata_valid |= META_SIZE | META_MTIME;
        result.entries.push_back(std::move(n));
    }
    {
        std::size_t dirs = 0;
        std::size_t files = 0;
        for (const auto& node : result.entries) {
            if (node.type == "dir")
                ++dirs;
            else
                ++files;
        }
        std::string rel(resolved.virtual_rel);
        if (rel.size() > 160)
            rel.resize(160);
        char line[384];
        std::snprintf(line, sizeof(line),
                      "list page mount=%.*s rel=%s total=%zu page=%zu dirs=%zu files=%zu more=%d",
                      static_cast<int>(mount.size()), mount.data(), rel.c_str(), result.total,
                      result.entries.size(), dirs, files, result.next.empty() ? 0 : 1);
        note_list(line);
    }
    return result;
}

NodeResult Store::stat(const Caller& caller, std::string_view mount, std::string_view subpath) const {
    NodeResult result;
    Error err;
    auto resolved = resolve(caller, mount, subpath, false, err);
    if (err) {
        result.error = std::move(err);
        return result;
    }
    auto abs = jail(resolved.mount.root, resolved.rel, err);
    if (err) {
        result.error = std::move(err);
        return result;
    }
    std::error_code ec;
    if (!fs::exists(abs, ec)) {
        result.error = Error::make("ENOENT", "Not found");
        return result;
    }
    const auto display = resolved.virtual_rel.empty() ? std::string(resolved.requested_mount)
                                                      : resolved.virtual_rel;
    result.node = make_node(display, abs);
    if (resolved.virtual_rel.empty())
        result.node.name = resolved.requested_mount;
    return result;
}

ReadResult Store::read(const Caller& caller, std::string_view mount, std::string_view subpath, const Range& range) const {
    constexpr std::uint64_t k_max_buffered = 32ull * 1024ull * 1024ull;
    ReadResult result;
    const auto opened = open_read(caller, mount, subpath);
    if (opened.error || !opened.file) {
        result.error = opened.error;
        result.status = result.error.status ? result.error.status : vfs_errno_status(result.error.code);
        return result;
    }
    const auto file_size = opened.file->size;
    result.mime = opened.file->node.mime.empty() ? mime_for(opened.file->node.name, false)
                                                 : opened.file->node.mime;
    result.accept_ranges = "bytes";

    std::uint64_t start = 0;
    std::uint64_t end = 0;
    std::uint64_t want64 = 0;
    if (range.active) {
        if (range.unsatisfiable || file_size == 0) {
            result.error = Error::make("EINVAL", "Range not satisfiable");
            result.error.status = 416;
            result.status = 416;
            result.content_range = "bytes */" + std::to_string(file_size);
            return result;
        }
        // Out-of-bounds start must 416 — do not clamp into the last byte.
        if (range.start >= file_size) {
            result.error = Error::make("EINVAL", "Range not satisfiable");
            result.error.status = 416;
            result.status = 416;
            result.content_range = "bytes */" + std::to_string(file_size);
            return result;
        }
        start = range.start;
        end = (std::min)(range.end, file_size - 1);
        if (start > end) {
            result.error = Error::make("EINVAL", "Range not satisfiable");
            result.error.status = 416;
            result.status = 416;
            result.content_range = "bytes */" + std::to_string(file_size);
            return result;
        }
        want64 = end - start + 1;
        result.status = 206;
        result.content_range =
            "bytes " + std::to_string(start) + "-" + std::to_string(end) + "/" + std::to_string(file_size);
    } else {
        result.status = 200;
        if (file_size == 0) {
            result.content_length = 0;
            return result;
        }
        start = 0;
        end = file_size - 1;
        want64 = file_size;
    }
    if (want64 > k_max_buffered) {
        result.error = Error::make("EFBIG", "buffered read is larger than 32 MiB; use open_read");
        result.status = 413;
        return result;
    }
    if (want64 > static_cast<std::uint64_t>((std::numeric_limits<std::size_t>::max)())) {
        result.error = Error::make("EFBIG", "read exceeds addressable size");
        result.status = 413;
        return result;
    }
    const auto want = static_cast<std::size_t>(want64);
    if (!opened.file->seek(start)) {
        result.error = Error::make("EIO", "seek failed");
        result.status = 500;
        return result;
    }
    result.body.assign(want, '\0');
    Error read_err;
    std::size_t got = 0;
    while (got < want) {
        const auto n = opened.file->read(result.body.data() + got, want - got, read_err);
        if (read_err) {
            result.error = std::move(read_err);
            result.status = 500;
            result.body.clear();
            return result;
        }
        if (n == 0)
            break;
        got += n;
    }
    if (got != want) {
        result.error = Error::make("EIO", "short read");
        result.status = 500;
        result.body.clear();
        return result;
    }
    result.content_length = got;
    return result;
}

OpenReadResult Store::open_read(const Caller& caller, std::string_view mount, std::string_view subpath,
                                const OperationContext& ctx) const
{
    OpenReadResult result;
    if (const auto stop = ctx.stop_reason(); stop != OperationContext::Stop::None) {
        result.error = stop_error(stop);
        return result;
    }
    Error err;
    auto resolved = resolve(caller, mount, subpath, false, err);
    if (err) {
        result.error = std::move(err);
        return result;
    }
    if (path_excluded(resolved.rel)) {
        result.error = Error::make("EACCES", "Forbidden");
        return result;
    }
    if (const auto stop = ctx.stop_reason(); stop != OperationContext::Stop::None) {
        result.error = stop_error(stop);
        return result;
    }
    // Nofollow component walk + retained OS handle (no pathname reopen).
    auto native = NativeFile::open_read(resolved.mount.root, resolved.rel, err);
    if (err || !native) {
        result.error = std::move(err);
        return result;
    }
    auto file = std::make_shared<OpenedRead>();
    file->size = native.size();
    file->file = std::move(native);
    // Metadata path for mime/mtime only; bytes come from the retained handle.
    Error meta_err;
    auto abs = jail(resolved.mount.root, resolved.rel, meta_err);
    if (!meta_err)
        file->node = make_node(resolved.virtual_rel, abs);
    else {
        file->node.path = resolved.virtual_rel;
        file->node.name = media::strutil::path_leaf(resolved.virtual_rel);
        file->node.parent = parent_of(resolved.virtual_rel);
        file->node.type = "file";
        file->node.mime = mime_for(file->node.name, false);
    }
    file->node.size = file->size;
    result.file = std::move(file);
    return result;
}

NodeResult Store::write(const Caller& caller, std::string_view mount, std::string_view subpath,
                        std::string_view bytes, const OperationContext& ctx) const
{
    return write_stream(
        caller, mount, subpath, bytes.size(),
        [&](const std::function<bool(const char*, std::size_t)>& accept) {
            constexpr std::size_t k_chunk = 1024u * 1024u;
            std::size_t at = 0;
            while (at < bytes.size()) {
                const auto n = (std::min)(k_chunk, bytes.size() - at);
                if (!accept(bytes.data() + at, n))
                    return false;
                at += n;
            }
            return true;
        },
        ctx);
}

NodeResult Store::write_stream(const Caller& caller, std::string_view mount, std::string_view subpath,
                               std::uint64_t size, WriteFeed feed, const OperationContext& ctx,
                               CommitGuard guard) const
{
    NodeResult result;
    if (const auto stop = ctx.stop_reason(); stop != OperationContext::Stop::None) {
        result.error = stop_error(stop);
        return result;
    }
    if (!feed) {
        result.error = Error::make("EINVAL", "write feed is required");
        return result;
    }
    Error err;
    const auto clean = sanitize_subpath(subpath, err);
    if (err) {
        result.error = err;
        return result;
    }
    const auto written = sanitize_write_path(clean, false);
    auto resolved = resolve(caller, mount, written, true, err);
    if (err) {
        result.error = std::move(err);
        return result;
    }
    if (resolved.rel.empty()) {
        result.error = Error::make("EISDIR", "cannot write the shared-folder root");
        return result;
    }
    if (path_excluded(resolved.rel)) {
        result.error = Error::make("EACCES", "Forbidden");
        return result;
    }
    std::error_code ec;
    fs::create_directories(resolved.mount.root, ec);
    if (ec) {
        result.error = Error::make("EIO", ec.message());
        return result;
    }
    auto parent = NativeDir::open_parent(resolved.mount.root, resolved.rel, true, err, true);
    if (err || !parent) {
        result.error = std::move(err);
        return result;
    }
    const auto leaf = NativeDir::leaf_name(resolved.rel);
    const bool create_only = guard.condition == CommitCondition::MustNotExist;
    std::uint64_t replacing = 0;
    {
        Error ignore;
        auto existing = parent.open_file_read(leaf, ignore);
        if (existing) {
            if (create_only) {
                result.error = Error::make("EEXIST", "already exists");
                return result;
            }
            replacing = existing.size();
            if (guard.condition == CommitCondition::MustMatchVersion) {
                Error jail_err;
                const auto abs = jail(resolved.mount.root, resolved.rel, jail_err);
                const auto written_ms = jail_err ? static_cast<std::int64_t>(-1) : mtime_ms(abs);
                if (jail_err || replacing != guard.size || written_ms != guard.mtime_ms) {
                    result.error = Error::make("EEXIST", "the destination changed");
                    return result;
                }
            }
        } else if (guard.condition == CommitCondition::MustMatchVersion) {
            result.error = Error::make("EEXIST", "the destination changed");
            return result;
        }
    }
    QuotaHold hold;
    if (const auto qerr = check_quota(caller, resolved, size, replacing, &hold)) {
        result.error = qerr;
        return result;
    }
    auto still = [&]() {
        return ctx.stop_reason() == OperationContext::Stop::None;
    };
    std::uint64_t got = 0;
    if (create_only) {
        Error create_err;
        auto created = parent.create_exclusive(leaf, create_err);
        if (create_err) {
            result.error = std::move(create_err);
            return result;
        }
        Error write_err;
        const bool fed = feed([&](const char* data, std::size_t n) {
            std::size_t off = 0;
            while (off < n) {
                if (got + static_cast<std::uint64_t>(n - off) > size) {
                    write_err = Error::make("EINVAL", "write exceeded its size");
                    return false;
                }
                const auto wrote = created.write(data + off, n - off, write_err);
                if (write_err || wrote == 0)
                    return false;
                off += wrote;
                got += wrote;
            }
            return still();
        });
        created.close();
        if (!fed || write_err || got != size) {
            Error ignore;
            parent.unlink(leaf);
            result.error = write_err ? write_err : Error::make("EIO", "the copy did not finish");
            return result;
        }
    } else {
        if (guard.condition == CommitCondition::MustMatchVersion) {
            Error ignore;
            auto again = parent.open_file_read(leaf, ignore);
            Error jail_err;
            const auto abs = jail(resolved.mount.root, resolved.rel, jail_err);
            const auto written_ms = jail_err ? static_cast<std::int64_t>(-1) : mtime_ms(abs);
            if (!again || jail_err || again.size() != guard.size || written_ms != guard.mtime_ms) {
                result.error = Error::make("EEXIST", "the destination changed");
                return result;
            }
        }
        if (const auto werr = parent.replace_file_stream(
            leaf,
            [&](const std::function<bool(const char*, std::size_t)>& accept) {
                if (!feed([&](const char* data, std::size_t n) {
                        if (got + static_cast<std::uint64_t>(n) > size)
                            return false;
                        if (!accept(data, n))
                            return false;
                        got += n;
                        return true;
                    })) {
                    return false;
                }
                // Refuse rename when the body was truncated.
                return got == size;
            },
            still)) {
            result.error = werr;
            return result;
        }
    }
    // Stamp before building the result node so the returned version matches
    // disk. Failure is best-effort: bytes are already committed (HTTP must not
    // treat a post-commit stamp miss as "retry the whole write").
    if (guard.apply_mtime_ms && *guard.apply_mtime_ms > 0)
        (void)parent.set_mtime(leaf, *guard.apply_mtime_ms);
    Error meta_err;
    auto abs = jail(resolved.mount.root, resolved.rel, meta_err);
    if (!meta_err) {
        result.node = make_node(resolved.virtual_rel, abs);
        note_listing_changed(abs);
    } else {
        result.node.path = resolved.virtual_rel;
        result.node.name = media::strutil::path_leaf(resolved.virtual_rel);
        result.node.parent = parent_of(resolved.virtual_rel);
        result.node.type = "file";
        result.node.mime = mime_for(result.node.name, false);
        result.node.size = size;
        note_listing_changed(resolved.mount.root / resolved.rel);
    }
    result.node.size = size;
    return result;
}

NodeResult Store::touch(const Caller& caller, std::string_view mount, std::string_view subpath,
                        const OperationContext& ctx) const
{
    NodeResult result;
    if (const auto stop = ctx.stop_reason(); stop != OperationContext::Stop::None) {
        result.error = stop_error(stop);
        return result;
    }
    Error err;
    const auto clean = sanitize_subpath(subpath, err);
    if (err) {
        result.error = err;
        return result;
    }
    const auto written = sanitize_write_path(clean, false);
    auto resolved = resolve(caller, mount, written, true, err);
    if (err) {
        result.error = std::move(err);
        return result;
    }
    if (resolved.rel.empty()) {
        result.error = Error::make("EPERM", "cannot touch shared-folder root");
        return result;
    }
    if (path_excluded(resolved.rel)) {
        result.error = Error::make("EACCES", "Forbidden");
        return result;
    }
    std::error_code ec;
    fs::create_directories(resolved.mount.root, ec);
    if (ec) {
        result.error = Error::make("EIO", ec.message());
        return result;
    }
    auto parent = NativeDir::open_parent(resolved.mount.root, resolved.rel, true, err, true);
    if (err || !parent) {
        result.error = std::move(err);
        return result;
    }
    const auto leaf = NativeDir::leaf_name(resolved.rel);
    if (const auto bump = parent.bump_mtime(leaf); !bump) {
        // existed — done
    } else if (bump.code == "ENOENT") {
        QuotaHold hold;
        if (const auto qerr = check_quota(caller, resolved, 0, 0, &hold)) {
            result.error = qerr;
            return result;
        }
        if (const auto stop = ctx.stop_reason(); stop != OperationContext::Stop::None) {
            result.error = stop_error(stop);
            return result;
        }
        Error create_err;
        auto created = parent.create_exclusive(leaf, create_err);
        if (create_err) {
            if (create_err.code == "EEXIST") {
                if (const auto again = parent.bump_mtime(leaf)) {
                    result.error = again;
                    return result;
                }
            } else {
                result.error = std::move(create_err);
                return result;
            }
        }
    } else {
        result.error = bump;
        return result;
    }
    Error meta_err;
    auto abs = jail(resolved.mount.root, resolved.rel, meta_err);
    if (!meta_err) {
        result.node = make_node(resolved.virtual_rel, abs);
        note_listing_changed(abs);
    } else {
        result.node.path = resolved.virtual_rel;
        result.node.name = media::strutil::path_leaf(resolved.virtual_rel);
        result.node.parent = parent_of(resolved.virtual_rel);
        result.node.type = "file";
        result.node.mime = mime_for(result.node.name, false);
        note_listing_changed(resolved.mount.root / resolved.rel);
    }
    return result;
}

NodeResult Store::set_mtime(const Caller& caller, std::string_view mount, std::string_view subpath,
                            std::int64_t unix_ms, const OperationContext& ctx) const
{
    NodeResult result;
    if (unix_ms <= 0) {
        result.error = Error::make("EINVAL", "mtime is required");
        return result;
    }
    if (const auto stop = ctx.stop_reason(); stop != OperationContext::Stop::None) {
        result.error = stop_error(stop);
        return result;
    }
    Error err;
    const auto clean = sanitize_subpath(subpath, err);
    if (err) {
        result.error = err;
        return result;
    }
    const auto written = sanitize_write_path(clean, false);
    auto resolved = resolve(caller, mount, written, true, err);
    if (err) {
        result.error = std::move(err);
        return result;
    }
    if (resolved.rel.empty()) {
        result.error = Error::make("EPERM", "cannot set a time on the shared-folder root");
        return result;
    }
    if (path_excluded(resolved.rel)) {
        result.error = Error::make("EACCES", "Forbidden");
        return result;
    }
    auto parent = NativeDir::open_parent(resolved.mount.root, resolved.rel, false, err);
    if (err || !parent) {
        result.error = err ? std::move(err) : Error::make("ENOENT", "path is missing");
        return result;
    }
    if (const auto stamped = parent.set_mtime(NativeDir::leaf_name(resolved.rel), unix_ms)) {
        result.error = stamped;
        return result;
    }
    Error meta_err;
    auto abs = jail(resolved.mount.root, resolved.rel, meta_err);
    if (!meta_err) {
        result.node = make_node(resolved.virtual_rel, abs);
        note_listing_changed(abs);
    }
    return result;
}

NodeResult Store::mkdir(const Caller& caller, std::string_view mount, std::string_view subpath,
                        const OperationContext& ctx) const
{
    NodeResult result;
    if (const auto stop = ctx.stop_reason(); stop != OperationContext::Stop::None) {
        result.error = stop_error(stop);
        return result;
    }
    Error err;
    auto clean_in = sanitize_subpath(subpath, err);
    if (err) {
        result.error = std::move(err);
        return result;
    }
    const auto written = sanitize_write_path(clean_in, true);
    auto resolved = resolve(caller, mount, written, true, err);
    if (err) {
        result.error = std::move(err);
        return result;
    }
    if (resolved.rel.empty()) {
        result.error = Error::make("EPERM", "cannot mkdir shared-folder root");
        return result;
    }
    if (path_excluded(resolved.rel)) {
        result.error = Error::make("EACCES", "Forbidden");
        return result;
    }
    std::error_code ec;
    fs::create_directories(resolved.mount.root, ec);
    if (ec) {
        result.error = Error::make("EIO", ec.message());
        return result;
    }
    if (const auto mk = native_mkdir_p(resolved.mount.root, resolved.rel)) {
        result.error = mk;
        return result;
    }
    Error meta_err;
    auto abs = jail(resolved.mount.root, resolved.rel, meta_err);
    if (!meta_err) {
        result.node = make_node(resolved.virtual_rel, abs);
        note_listing_changed(abs);
    } else {
        result.node.path = resolved.virtual_rel;
        result.node.name = media::strutil::path_leaf(resolved.virtual_rel);
        result.node.parent = parent_of(resolved.virtual_rel);
        result.node.type = "dir";
        result.node.mime = "inode/directory";
        note_listing_changed(resolved.mount.root / resolved.rel);
    }
    return result;
}

namespace {

Error remove_tree(const fs::path& abs, const fs::path& mount_root, const OperationContext& ctx)
{
    if (const auto stop = ctx.stop_reason(); stop != OperationContext::Stop::None)
        return stop_error(stop);
    std::error_code ec;
    const auto st = fs::symlink_status(abs, ec);
    if (ec)
        return Error::make(ec == std::errc::no_such_file_or_directory ? "ENOENT" : "EIO",
                           ec == std::errc::no_such_file_or_directory ? "Not found" : ec.message());
    // Never follow links: delete the link itself.
    if (fs::is_symlink(st) || !fs::is_directory(st)) {
        fs::remove(abs, ec);
        if (ec)
            return Error::make("EACCES", ec.message());
        return Error::ok();
    }
    for (fs::directory_iterator it(abs, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
        if (const auto stop = ctx.stop_reason(); stop != OperationContext::Stop::None)
            return stop_error(stop);
        if (ec)
            break;
        const auto child = it->path();
        if (!inside_root(mount_root, child) && !entry_is_symlink(child, ec))
            return Error::make("EFORBIDDEN", "path escapes mount root");
        const auto child_err = remove_tree(child, mount_root, ctx);
        if (child_err)
            return child_err;
    }
    if (ec && ec != std::errc::no_such_file_or_directory)
        return Error::make("EIO", ec.message());
    if (const auto stop = ctx.stop_reason(); stop != OperationContext::Stop::None)
        return stop_error(stop);
    fs::remove(abs, ec);
    if (ec)
        return Error::make("EACCES", ec.message());
    return Error::ok();
}

} // namespace

Error Store::remove(const Caller& caller, std::string_view mount, std::string_view subpath, bool recursive,
                    const OperationContext& ctx) const
{
    if (const auto stop = ctx.stop_reason(); stop != OperationContext::Stop::None)
        return stop_error(stop);
    Error err;
    auto resolved = resolve(caller, mount, subpath, true, err);
    if (err)
        return err;
    if (resolved.rel.empty())
        return Error::make("EPERM", "cannot delete shared-folder root");
    if (path_excluded(resolved.rel))
        return Error::make("EACCES", "Forbidden");
    if (const auto stop = ctx.stop_reason(); stop != OperationContext::Stop::None)
        return stop_error(stop);
    auto parent = NativeDir::open_parent(resolved.mount.root, resolved.rel, false, err);
    if (err)
        return err;
    const auto leaf = NativeDir::leaf_name(resolved.rel);
    Error jail_err;
    auto abs = jail(resolved.mount.root, resolved.rel, jail_err, /*allow_final_symlink=*/true);
    // Symlinks and files: unlink without following.
    const auto u = parent.unlink(leaf);
    if (!u) {
        if (!jail_err)
            note_listing_changed(abs);
        else
            note_listing_changed(resolved.mount.root / resolved.rel);
        return Error::ok();
    }
    if (u.code == "ENOENT")
        return u;
    const auto r = parent.rmdir(leaf);
    if (!r) {
        if (!jail_err)
            note_listing_changed(abs);
        else
            note_listing_changed(resolved.mount.root / resolved.rel);
        return Error::ok();
    }
    if (!recursive) {
        if (r.code == "ENOTEMPTY")
            return r;
        return u.code == "EISDIR" ? r : u;
    }
    // Recursive: path walk after nofollow jail of the directory.
    if (jail_err)
        return jail_err;
    if (is_physical_mount_root(resolved.mount.root, abs))
        return Error::make("EPERM", "cannot delete shared-folder root");
    const auto tree_err = remove_tree(abs, resolved.mount.root, ctx);
    if (!tree_err)
        note_listing_changed(abs);
    return tree_err;
}

NodeResult Store::relocate(const Caller& caller, std::string_view from_mount, std::string_view from_path,
                           std::string_view to_mount, std::string_view to_path,
                           const OperationContext& ctx) const
{
    NodeResult result;
    if (const auto stop = ctx.stop_reason(); stop != OperationContext::Stop::None) {
        result.error = stop_error(stop);
        return result;
    }
    Error err;
    if (trim_slashes(std::string(from_path)).empty() || trim_slashes(std::string(to_path)).empty()) {
        result.error = Error::make("EINVAL", "path is required");
        return result;
    }
    auto src = resolve(caller, from_mount, from_path, true, err);
    if (err) {
        result.error = std::move(err);
        return result;
    }
    if (src.rel.empty()) {
        result.error = Error::make("EPERM", "cannot move shared-folder root");
        return result;
    }
    if (path_excluded(src.rel)) {
        result.error = Error::make("EACCES", "Forbidden");
        return result;
    }
    auto dst = resolve(caller, to_mount, to_path, true, err);
    if (err) {
        result.error = std::move(err);
        return result;
    }
    if (dst.rel.empty()) {
        result.error = Error::make("EPERM", "cannot replace shared-folder root");
        return result;
    }
    if (path_excluded(dst.rel)) {
        result.error = Error::make("EACCES", "Forbidden");
        return result;
    }
    if (const auto stop = ctx.stop_reason(); stop != OperationContext::Stop::None) {
        result.error = stop_error(stop);
        return result;
    }
    std::error_code ec;
    fs::create_directories(dst.mount.root, ec);
    if (ec) {
        result.error = Error::make("EIO", ec.message());
        return result;
    }
    auto src_parent = NativeDir::open_parent(src.mount.root, src.rel, false, err);
    if (err || !src_parent) {
        result.error = std::move(err);
        return result;
    }
    auto dst_parent = NativeDir::open_parent(dst.mount.root, dst.rel, true, err, true);
    if (err || !dst_parent) {
        result.error = std::move(err);
        return result;
    }
    const auto src_leaf = NativeDir::leaf_name(src.rel);
    const auto dst_leaf = NativeDir::leaf_name(dst.rel);
    // Self-nesting check via jail paths (display/measure only).
    Error jail_err;
    auto src_abs = jail(src.mount.root, src.rel, jail_err, /*allow_final_symlink=*/true);
    auto dst_abs = jail(dst.mount.root, dst.rel, jail_err, /*allow_final_symlink=*/false,
                        /*allow_missing=*/true);
    if (!jail_err) {
        const auto src_key = norm_generic(src_abs);
        const auto dst_key = norm_generic(dst_abs);
        if (src_key != dst_key && dst_key.rfind(src_key + "/", 0) == 0) {
            result.error = Error::make("EINVAL", "cannot move a folder into itself");
            return result;
        }
    }
    // Bytes entering a home ledger (new owner or from non-home storage) count.
    const std::string src_owner = src.owner_id.empty() ? caller.user_id : src.owner_id;
    const std::string dst_owner = dst.owner_id.empty() ? caller.user_id : dst.owner_id;
    const bool src_home = is_home_quota_target(src.requested_mount, src_owner, src.is_bind)
        || is_home_quota_target(src.mount_name, src_owner, src.is_bind);
    const bool dst_home = is_home_quota_target(dst.requested_mount, dst_owner, dst.is_bind)
        || is_home_quota_target(dst.mount_name, dst_owner, dst.is_bind);
    QuotaHold hold;
    if (dst_home && !(src_home && src_owner == dst_owner)) {
        if (jail_err) {
            result.error = Error::make("EIO", "quota usage is unavailable");
            return result;
        }
        const auto sized = entry_bytes(src_abs);
        if (!sized.ok) {
            result.error = Error::make("EIO", "quota usage is unavailable");
            return result;
        }
        if (const auto qerr = check_quota(caller, dst, sized.bytes, 0, &hold)) {
            result.error = qerr;
            return result;
        }
    }
    const bool case_only = src.mount.root == dst.mount.root && src.rel != dst.rel
        && norm_generic(src.mount.root / src.rel) == norm_generic(dst.mount.root / dst.rel);
    if (case_only) {
        const auto temp = ".pm-vfs-case-" + std::to_string(std::random_device{}());
        if (const auto e1 = src_parent.rename_into(src_leaf, src_parent, temp)) {
            result.error = e1;
            return result;
        }
        if (const auto e2 = src_parent.rename_into(temp, dst_parent, dst_leaf)) {
            (void)src_parent.rename_into(temp, src_parent, src_leaf);
            result.error = e2;
            return result;
        }
    } else if (const auto moved = src_parent.rename_into(src_leaf, dst_parent, dst_leaf)) {
        result.error = moved;
        if (moved.code == "EEXIST")
            result.error.status = 409;
        return result;
    }
    Error meta_err;
    auto final_abs = jail(dst.mount.root, dst.rel, meta_err);
    if (!meta_err)
        result.node = make_node(dst.virtual_rel, final_abs);
    else {
        result.node.path = dst.virtual_rel;
        result.node.name = media::strutil::path_leaf(dst.virtual_rel);
        result.node.parent = parent_of(dst.virtual_rel);
        result.node.type = "file";
        result.node.mime = mime_for(result.node.name, false);
    }
    if (!jail_err) {
        note_listing_changed(src_abs);
        note_listing_changed(final_abs.empty() ? dst_abs : final_abs);
    } else {
        note_listing_changed(src.mount.root / src.rel);
        note_listing_changed(dst.mount.root / dst.rel);
    }
    return result;
}

} // namespace pm::vfs
