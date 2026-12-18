#include "pm/vfs/drive/content.hpp"

#include "pm/vfs/error.hpp"
#include "pm/vfs/runtime.hpp"
#include "pm/vfs/store.hpp"
#include "pm/vfs/types.hpp"

#include "fs/disk_info.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cwctype>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace pm::vfs::drive {
namespace {

/// Bound concurrent phone/node ops per peer. Exclusive locks serialized every
/// thumbnail Range; a small gate lets Explorer browse while list/stat still
/// share the same budget. Process-wide fallback for non-vfs URIs.
struct PeerSlot {
    std::mutex mu;
    std::condition_variable cv;
    int inflight = 0;
    static constexpr int k_max = 4;
};

PeerSlot& runtime_peer_slot(std::string_view uri)
{
    static PeerSlot global;
    static std::mutex map_mu;
    static std::unordered_map<std::string, std::unique_ptr<PeerSlot>> peers;

    std::string key;
    constexpr std::string_view kScheme = "vfs://";
    if (uri.size() > kScheme.size() && uri.substr(0, kScheme.size()) == kScheme) {
        auto rest = uri.substr(kScheme.size());
        const auto slash = rest.find('/');
        key = std::string(slash == std::string_view::npos ? rest : rest.substr(0, slash));
    }
    if (key.empty())
        return global;
    std::lock_guard lock(map_mu);
    auto& slot = peers[key];
    if (!slot)
        slot = std::make_unique<PeerSlot>();
    return *slot;
}

struct PeerGate {
    PeerSlot& slot;
    explicit PeerGate(std::string_view uri)
        : slot(runtime_peer_slot(uri))
    {
        std::unique_lock lock(slot.mu);
        slot.cv.wait(lock, [&] { return slot.inflight < PeerSlot::k_max; });
        ++slot.inflight;
    }
    ~PeerGate()
    {
        {
            std::lock_guard lock(slot.mu);
            --slot.inflight;
        }
        slot.cv.notify_one();
    }
    PeerGate(const PeerGate&) = delete;
    PeerGate& operator=(const PeerGate&) = delete;
};

bool starts_with(std::string_view s, std::string_view p)
{
    return s.size() >= p.size() && s.substr(0, p.size()) == p;
}

ContentOp flush_without_stage(const ContentCommit& commit)
{
    // WinFsp may Flush on rename, cleanup or explicitly, even after commit.
    // Only an open existing-file handle can be clean. A path flush or an
    // uncommitted create still requires its stage.
    if (commit.session_id && !commit.create_only)
        return {.status = DriveStatus::Ok};
    return {.status = DriveStatus::NotFound, .detail = "no stage"};
}

std::string strip_prefix(std::string_view uri, std::string_view prefix)
{
    if (!starts_with(uri, prefix))
        return {};
    auto rest = uri.substr(prefix.size());
    while (!rest.empty() && rest.front() == '/')
        rest.remove_prefix(1);
    return std::string(rest);
}

std::string peer_of_uri(std::string_view uri)
{
    constexpr std::string_view kScheme = "vfs://";
    if (uri.size() <= kScheme.size() || uri.substr(0, kScheme.size()) != kScheme)
        return {};
    auto rest = uri.substr(kScheme.size());
    const auto slash = rest.find('/');
    return std::string(slash == std::string_view::npos ? rest : rest.substr(0, slash));
}

DriveStatus status_from_vfs(const Error& err)
{
    if (!err)
        return DriveStatus::Ok;
    const auto code = canonical_vfs_errno(err.code);
    if (code == "ENOENT")
        return DriveStatus::NotFound;
    if (code == "EACCES" || code == "EPERM")
        return DriveStatus::AccessDenied;
    if (code == "ENOTCONN" || code == "ETIMEDOUT" || code == "EHOSTUNREACH" || code == "ENETUNREACH")
        return DriveStatus::NotConnected;
    if (code == "ENOSYS" || code == "EOPNOTSUPP")
        return DriveStatus::NotSupported;
    if (code == "EINVAL" || code == "ENAMETOOLONG")
        return DriveStatus::InvalidName;
    if (code == "EEXIST" || code == "EBUSY")
        return DriveStatus::Conflict;
    if (code == "EIO" || code == "ECONNREFUSED" || code == "ECONNRESET")
        return DriveStatus::NotConnected;
    return DriveStatus::NotConnected;
}

bool node_is_dir(const Node& n)
{
    return n.type == "dir" || n.type == "directory" || n.type == "mount";
}

bool node_absent(const Node& n)
{
    return n.type.empty() && n.name.empty() && (n.metadata_valid & pm::vfs::META_TYPE) == 0;
}

bool path_has_dot_dot_segment(std::string_view norm)
{
    std::size_t i = 0;
    while (i < norm.size()) {
        const auto slash = norm.find('/', i);
        const auto part = norm.substr(i, slash == std::string_view::npos ? std::string_view::npos : slash - i);
        if (part == ".." || part == ".")
            return part == "..";
        if (slash == std::string_view::npos)
            break;
        i = slash + 1;
    }
    return false;
}

bool under_root(const std::filesystem::path& root, const std::filesystem::path& candidate)
{
    std::error_code ec;
    const auto base = std::filesystem::weakly_canonical(root, ec);
    if (ec || base.empty())
        return false;
    const auto abs = std::filesystem::weakly_canonical(candidate, ec);
    if (ec || abs.empty())
        return false;
#if defined(_WIN32)
    auto fold = [](std::filesystem::path p) {
        auto s = p.generic_wstring();
        for (auto& c : s)
            c = static_cast<wchar_t>(std::towlower(c));
        return s;
    };
    const auto b = fold(base);
    const auto a = fold(abs);
    if (a.size() < b.size())
        return false;
    if (a.compare(0, b.size(), b) != 0)
        return false;
    return a.size() == b.size() || a[b.size()] == L'/';
#else
    const auto b = base.generic_string();
    const auto a = abs.generic_string();
    if (a.size() < b.size())
        return false;
    if (a.compare(0, b.size(), b) != 0)
        return false;
    return a.size() == b.size() || a[b.size()] == '/';
#endif
}

std::optional<std::int64_t> local_mtime_ms(const std::filesystem::path& path)
{
    std::error_code ec;
    const auto ft = std::filesystem::last_write_time(path, ec);
    if (ec)
        return std::nullopt;
    const auto sctp = std::chrono::clock_cast<std::chrono::system_clock>(ft);
    return std::chrono::duration_cast<std::chrono::milliseconds>(sctp.time_since_epoch()).count();
}

} // namespace

void LocalTreeContent::bind(std::string uri_prefix, std::filesystem::path root)
{
    while (!uri_prefix.empty() && uri_prefix.back() == '/')
        uri_prefix.pop_back();
    std::error_code ec;
    auto canon = std::filesystem::weakly_canonical(root, ec);
    if (!ec && !canon.empty())
        root = std::move(canon);
    for (auto& b : binds_) {
        if (b.prefix == uri_prefix) {
            b.root = std::move(root);
            return;
        }
    }
    binds_.push_back(Binding{std::move(uri_prefix), std::move(root)});
    std::sort(binds_.begin(), binds_.end(),
              [](const Binding& a, const Binding& b) { return a.prefix.size() > b.prefix.size(); });
}

bool LocalTreeContent::matches_bind(std::string_view uri) const
{
    for (const auto& b : binds_) {
        if (!starts_with(uri, b.prefix))
            continue;
        if (uri.size() > b.prefix.size() && uri[b.prefix.size()] != '/')
            continue;
        return true;
    }
    return false;
}

bool LocalTreeContent::has_bind(std::string_view uri) const
{
    std::filesystem::path path;
    DriveStatus status = DriveStatus::NotFound;
    return resolve(uri, path, status) && status == DriveStatus::Ok;
}

bool LocalTreeContent::resolve(std::string_view uri, std::filesystem::path& out,
                               DriveStatus& status) const
{
    out.clear();
    status = DriveStatus::NotFound;
    for (const auto& b : binds_) {
        if (!starts_with(uri, b.prefix))
            continue;
        if (uri.size() > b.prefix.size() && uri[b.prefix.size()] != '/')
            continue;
        const auto rel = strip_prefix(uri, b.prefix);
        std::filesystem::path candidate = b.root;
        if (!rel.empty()) {
            std::string norm = rel;
            for (char& c : norm) {
                if (c == '\\')
                    c = '/';
            }
            if (!norm.empty() && (norm.front() == '/' || norm.find(':') != std::string::npos)) {
                status = DriveStatus::InvalidName;
                return false;
            }
            if (path_has_dot_dot_segment(norm)) {
                status = DriveStatus::InvalidName;
                return false;
            }
            for (auto part : std::filesystem::path(norm)) {
                if (part == "." || part == "..") {
                    status = DriveStatus::InvalidName;
                    return false;
                }
                candidate /= part;
            }
        }
        if (!under_root(b.root, candidate)) {
            status = DriveStatus::InvalidName;
            return false;
        }
        out = std::move(candidate);
        status = DriveStatus::Ok;
        return true;
    }
    return false;
}

ContentList LocalTreeContent::list(std::string_view uri)
{
    ContentList out;
    std::filesystem::path path;
    if (!resolve(uri, path, out.status))
        return out;
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || ec) {
        out.status = DriveStatus::NotFound;
        return out;
    }
    if (!std::filesystem::is_directory(path, ec) || ec) {
        out.status = DriveStatus::NotSupported;
        return out;
    }
    std::error_code walk_ec;
    for (std::filesystem::directory_iterator it(
             path, std::filesystem::directory_options::skip_permission_denied, walk_ec),
         end;
         !walk_ec && it != end; it.increment(walk_ec)) {
        if (walk_ec)
            break;
        std::error_code st_ec;
        const auto lst = it->symlink_status(st_ec);
        if (st_ec || std::filesystem::is_symlink(lst))
            continue;
        DirEntry d;
#if defined(_WIN32)
        {
            const auto w = it->path().filename().wstring();
            if (!w.empty()) {
                const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                                  nullptr, 0, nullptr, nullptr);
                if (n > 0) {
                    d.name.resize(static_cast<std::size_t>(n));
                    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), d.name.data(),
                                        n, nullptr, nullptr);
                }
            }
        }
#else
        d.name = it->path().filename().string();
#endif
        d.is_dir = std::filesystem::is_directory(lst);
        d.availability = MountAvailability::Online;
        if (!d.is_dir && std::filesystem::is_regular_file(lst)) {
            std::error_code sz_ec;
            const auto sz = std::filesystem::file_size(it->path(), sz_ec);
            if (!sz_ec)
                d.size = sz;
        }
        out.entries.push_back(std::move(d));
    }
    if (walk_ec && out.entries.empty()) {
        out.status = DriveStatus::NotConnected;
        return out;
    }
    // Portable order for Session cache / fixtures — WinFsp sorts again for Windows.
    std::sort(out.entries.begin(), out.entries.end(),
              [](const DirEntry& a, const DirEntry& b) { return a.name < b.name; });
    out.status = DriveStatus::Ok;
    return out;
}

ContentDisk LocalTreeContent::disk(std::string_view uri)
{
    ContentDisk out;
    std::filesystem::path path;
    if (!resolve(uri, path, out.status))
        return out;
    const media::fs::DiskInfo info = media::fs::disk_info(path);
    if (!info.ok || !info.bytes.known || info.bytes.total == 0) {
        out.status = DriveStatus::NotConnected;
        out.detail = info.error.empty() ? "volume capacity was not readable" : info.error;
        return out;
    }
    out.status = DriveStatus::Ok;
    out.known = true;
    out.total = info.bytes.total;
    out.free = info.bytes.free;
    out.available = info.bytes.available;
    out.used = info.bytes.used;
    out.root = info.root;
    out.label = info.label;
    out.file_system = info.file_system;
    out.kind = info.kind;
    return out;
}

ContentStat LocalTreeContent::stat(std::string_view uri)
{
    ContentStat out;
    std::filesystem::path path;
    if (!resolve(uri, path, out.status))
        return out;
    {
        std::lock_guard lock(write_mu_);
        const auto it = stages_.find(std::string(uri));
        if (it != stages_.end() && it->second.state() != WriteState::CommitUnknown) {
            out.exists = true;
            out.is_dir = false;
            out.size = it->second.record().size;
            out.size_known = true;
            out.ok = true;
            out.status = DriveStatus::Ok;
            return out;
        }
    }
    std::error_code ec;
    const auto lst = std::filesystem::symlink_status(path, ec);
    if (ec || !std::filesystem::exists(lst)) {
        out.status = DriveStatus::Ok;
        out.exists = false;
        out.ok = true;
        return out;
    }
    if (std::filesystem::is_symlink(lst)) {
        out.status = DriveStatus::NotFound;
        return out;
    }
    out.exists = true;
    out.is_dir = std::filesystem::is_directory(lst);
    if (!out.is_dir) {
        std::error_code sz_ec;
        const auto sz = std::filesystem::file_size(path, sz_ec);
        if (!sz_ec) {
            out.size = sz;
            out.size_known = true;
        }
        out.mtime_ms = local_mtime_ms(path);
    }
    out.ok = true;
    out.status = DriveStatus::Ok;
    return out;
}

ContentRead LocalTreeContent::read(std::string_view uri, std::uint64_t offset, std::uint64_t length,
                                   const ContentReadHints& /*hints*/)
{
    ContentRead out;
    if (length == 0) {
        out.status = DriveStatus::Ok;
        out.eof = true;
        return out;
    }
    std::filesystem::path path;
    if (!resolve(uri, path, out.status))
        return out;
    std::filesystem::path read_path = path;
    {
        std::lock_guard lock(write_mu_);
        const auto it = stages_.find(std::string(uri));
        if (it != stages_.end() && it->second.state() != WriteState::CommitUnknown)
            read_path = it->second.record().stage_path;
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(read_path, ec) || ec) {
        out.status = DriveStatus::NotFound;
        return out;
    }
    std::ifstream in(read_path, std::ios::binary);
    if (!in) {
        out.status = DriveStatus::NotFound;
        return out;
    }
    in.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!in) {
        out.status = DriveStatus::NotSupported;
        return out;
    }
    if (length > 4u * 1024u * 1024u)
        length = 4u * 1024u * 1024u;
    out.bytes.resize(static_cast<std::size_t>(length));
    in.read(reinterpret_cast<char*>(out.bytes.data()), static_cast<std::streamsize>(length));
    out.bytes.resize(static_cast<std::size_t>(in.gcount()));
    out.eof = in.eof() || out.bytes.size() < length;
    out.status = DriveStatus::Ok;
    return out;
}

void LocalTreeContent::enable_writes(const std::filesystem::path& config_dir)
{
    write_layout_ = DriveWriteLayout::under(config_dir);
    std::lock_guard lock(write_mu_);
    for (auto& stage : load_recoverable_stages(*write_layout_)) {
        const auto key = stage.record().uri;
        if (key.empty() || stages_.count(key))
            continue;
        stages_.emplace(key, std::move(stage));
    }
}

void drop_stage_files(const DriveWriteLayout& layout, const WriteStage& stage);

ContentOp LocalTreeContent::ok_op() const
{
    ContentOp op;
    op.status = DriveStatus::Ok;
    return op;
}

ContentOp LocalTreeContent::fail_op(DriveStatus status, std::string detail) const
{
    ContentOp op;
    op.status = status;
    op.detail = std::move(detail);
    return op;
}

ContentOp LocalTreeContent::ensure_stage_locked(std::string_view uri, const ContentCommit& commit,
                                                   std::optional<std::uint64_t> final_size)
{
    if (!write_layout_)
        return fail_op(DriveStatus::NotSupported, "writes disabled");
    const auto key = std::string(uri);
    if (auto it = stages_.find(key); it != stages_.end()) {
        if (it->second.state() == WriteState::CommitUnknown)
            return fail_op(DriveStatus::Conflict, "commit unknown");
        if (commit.session_id && it->second.record().session_id
            && it->second.record().session_id != commit.session_id)
            return fail_op(DriveStatus::Conflict, "write session");
        if (commit.session_id && !it->second.record().session_id) {
            std::string err;
            if (!it->second.adopt(commit.session_id, commit.authorization_epoch, commit.expected,
                                  commit.create_only, err))
                return fail_op(DriveStatus::Conflict, err);
        }
        return ok_op();
    }

    std::filesystem::path path;
    DriveStatus st = DriveStatus::NotFound;
    if (!resolve(uri, path, st))
        return fail_op(st);

    std::error_code ec;
    const bool exists = std::filesystem::is_regular_file(path, ec) && !ec;
    bool create_only = commit.create_only;
    if (create_only && exists)
        return fail_op(DriveStatus::Conflict, "exists");
    if (!exists && !create_only) {
        // Path API may stage a missing file as a create. A handle overwrite must not.
        if (commit.session_id || commit.expected.size_known)
            return fail_op(DriveStatus::NotFound, "missing");
        create_only = true;
    }
    if (exists && (commit.expected.size_known || commit.expected.mtime_known)) {
        if (commit.expected.size_known) {
            const auto sz = std::filesystem::file_size(path, ec);
            if (ec || sz != *commit.expected.size)
                return fail_op(DriveStatus::Conflict, "destination size changed");
        }
        if (commit.expected.mtime_known && commit.expected.mtime_ms) {
            const auto mt = local_mtime_ms(path);
            if (!mt || *mt != *commit.expected.mtime_ms)
                return fail_op(DriveStatus::Conflict, "destination mtime changed");
        }
    }

    JournalRecord seed;
    seed.uri = key;
    seed.create_only = create_only && !exists;
    seed.session_id = commit.session_id;
    seed.authorization_epoch = commit.authorization_epoch;
    if (exists && (commit.expected.size_known || commit.expected.mtime_known)) {
        seed.opened = commit.expected;
        seed.opened.expected_exists = true;
    } else if (exists) {
        seed.opened.expected_exists = true;
        const auto sz = std::filesystem::file_size(path, ec);
        if (!ec) {
            seed.opened.size = sz;
            seed.opened.size_known = true;
        }
        if (const auto mt = local_mtime_ms(path)) {
            seed.opened.mtime_ms = *mt;
            seed.opened.mtime_known = true;
        }
    } else {
        seed.opened.expected_exists = false;
    }

    std::string err;
    auto stage = WriteStage::create(*write_layout_, std::move(seed), err, !exists);
    if (!stage)
        return fail_op(DriveStatus::NotSupported, err);

    if (exists) {
        std::optional<std::uint64_t> keep;
        if (stage->record().opened.size_known)
            keep = *stage->record().opened.size;
        if (final_size && (!keep || *final_size < *keep))
            keep = *final_size;
        if (!keep) {
            std::filesystem::copy_file(path, stage->record().stage_path,
                                       std::filesystem::copy_options::overwrite_existing, ec);
            if (ec) {
                drop_stage_files(*write_layout_, *stage);
                return fail_op(DriveStatus::NotSupported, ec.message());
            }
            const auto copied = std::filesystem::file_size(stage->record().stage_path, ec);
            if (ec || !stage->note_seeded(copied, err)) {
                drop_stage_files(*write_layout_, *stage);
                return fail_op(DriveStatus::NotSupported, err.empty() ? "stage size" : err);
            }
        } else if (*keep > 0) {
            std::ifstream in(path, std::ios::binary);
            std::ofstream out(stage->record().stage_path, std::ios::binary | std::ios::trunc);
            std::vector<char> buf(64 * 1024);
            auto left = *keep;
            while (left > 0 && in && out) {
                const auto chunk =
                    static_cast<std::size_t>((std::min)(static_cast<std::uint64_t>(buf.size()), left));
                in.read(buf.data(), static_cast<std::streamsize>(chunk));
                const auto n = static_cast<std::uint64_t>(in.gcount());
                if (n == 0)
                    break;
                out.write(buf.data(), static_cast<std::streamsize>(n));
                left -= n;
            }
            if (left != 0 || !out) {
                drop_stage_files(*write_layout_, *stage);
                return fail_op(DriveStatus::NotSupported, "stage copy");
            }
            if (!stage->note_seeded(*keep, err)) {
                drop_stage_files(*write_layout_, *stage);
                return fail_op(DriveStatus::NotSupported, err.empty() ? "stage size" : err);
            }
        } else if (!stage->note_seeded(0, err)) {
            drop_stage_files(*write_layout_, *stage);
            return fail_op(DriveStatus::NotSupported, err.empty() ? "stage size" : err);
        }
    }

    stages_.emplace(key, std::move(*stage));
    return ok_op();
}

ContentOp LocalTreeContent::create_file(std::string_view uri, bool exclusive)
{
    std::lock_guard lock(write_mu_);
    ContentCommit commit;
    commit.create_only = exclusive;
    return ensure_stage_locked(uri, commit);
}

ContentOp LocalTreeContent::create_directory(std::string_view uri)
{
    std::lock_guard lock(write_mu_);
    if (!write_layout_)
        return fail_op(DriveStatus::NotSupported, "writes disabled");
    std::filesystem::path path;
    DriveStatus status = DriveStatus::NotFound;
    if (!resolve(uri, path, status))
        return fail_op(status);
    std::error_code ec;
    if (std::filesystem::exists(path, ec) && !ec)
        return fail_op(DriveStatus::Conflict, "exists");
    const auto parent = path.parent_path();
    if (!parent.empty() && !std::filesystem::is_directory(parent, ec))
        return fail_op(DriveStatus::NotFound, "parent");
    if (!std::filesystem::create_directory(path, ec) || ec)
        return fail_op(DriveStatus::NotSupported, ec ? ec.message() : "mkdir");
    return ok_op();
}

ContentOp LocalTreeContent::write(std::string_view uri, std::uint64_t offset, const void* data,
                                 std::size_t n, const ContentCommit& commit)
{
    std::lock_guard lock(write_mu_);
    auto op = ensure_stage_locked(uri, commit);
    if (op.status != DriveStatus::Ok)
        return op;
    auto it = stages_.find(std::string(uri));
    if (it == stages_.end())
        return fail_op(DriveStatus::NotFound);
    // UINT64_MAX = append at current stage EOF (WriteToEndOfFile).
    if (offset == std::numeric_limits<std::uint64_t>::max())
        offset = it->second.record().size;
    std::string err;
    if (!it->second.write_at(offset, data, n, err))
        return fail_op(DriveStatus::NotSupported, err);
    return ok_op();
}

ContentOp LocalTreeContent::set_size(std::string_view uri, std::uint64_t size,
                                     const ContentCommit& commit)
{
    std::lock_guard lock(write_mu_);
    const auto key = std::string(uri);
    const bool have = stages_.find(key) != stages_.end();
    auto op = ensure_stage_locked(
        uri, commit, have ? std::nullopt : std::optional<std::uint64_t>(size));
    if (op.status != DriveStatus::Ok)
        return op;
    auto it = stages_.find(key);
    if (it == stages_.end())
        return fail_op(DriveStatus::NotFound);
    std::string err;
    if (!it->second.set_size(size, err))
        return fail_op(DriveStatus::NotSupported, err);
    return ok_op();
}

ContentOp LocalTreeContent::flush(std::string_view uri, const ContentCommit& commit)
{
    std::lock_guard lock(write_mu_);
    if (!write_layout_)
        return fail_op(DriveStatus::NotSupported, "writes disabled");
    auto it = stages_.find(std::string(uri));
    if (it == stages_.end())
        return flush_without_stage(commit);
    if (it->second.state() == WriteState::CommitUnknown)
        return fail_op(DriveStatus::Conflict, "commit unknown");

    std::string err;
    if (commit.session_id || commit.expected.size_known || commit.expected.mtime_known
        || commit.create_only) {
        if (!it->second.adopt(commit.session_id, commit.authorization_epoch, commit.expected,
                              commit.create_only, err))
            return fail_op(err == "write session" ? DriveStatus::Conflict : DriveStatus::NotSupported,
                           err);
    }

    std::filesystem::path path;
    DriveStatus st = DriveStatus::NotFound;
    if (!resolve(uri, path, st))
        return fail_op(st);

    if (!it->second.mark(WriteState::Staged, err))
        return fail_op(DriveStatus::NotSupported, err);
    const auto staged_size = it->second.record().size;
    if (!it->second.commit_replace(path, err)) {
        const auto state = it->second.state();
        if (state == WriteState::Conflict)
            return fail_op(DriveStatus::Conflict, err);
        return fail_op(DriveStatus::NotSupported, err);
    }
    stages_.erase(it);
    ContentOp op = ok_op();
    op.size = staged_size;
    if (const auto ms = local_mtime_ms(path))
        op.mtime_ms = *ms;
    return op;
}

ContentOp LocalTreeContent::remove(std::string_view uri)
{
    std::lock_guard lock(write_mu_);
    std::filesystem::path path;
    DriveStatus st = DriveStatus::NotFound;
    if (!resolve(uri, path, st))
        return fail_op(st);

    const auto key = std::string(uri);
    if (auto it = stages_.find(key); it != stages_.end()) {
        if (it->second.state() == WriteState::CommitUnknown)
            return fail_op(DriveStatus::Conflict, "commit unknown");
        std::error_code ec;
        std::filesystem::remove(it->second.record().stage_path, ec);
        stages_.erase(it);
    }

    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || ec)
        return ok_op();
    if (std::filesystem::is_directory(path, ec)) {
        std::filesystem::remove(path, ec);
        if (ec)
            return fail_op(DriveStatus::NotSupported, ec.message());
        return ok_op();
    }
    std::filesystem::remove(path, ec);
    if (ec)
        return fail_op(DriveStatus::NotSupported, ec.message());
    return ok_op();
}

ContentOp LocalTreeContent::rename(std::string_view from, std::string_view to, bool replace)
{
    std::lock_guard lock(write_mu_);
    std::filesystem::path src;
    std::filesystem::path dst;
    DriveStatus st = DriveStatus::NotFound;
    if (!resolve(from, src, st))
        return fail_op(st);
    if (!resolve(to, dst, st))
        return fail_op(st);

    // Different bind roots → not same device (Office must copy).
    std::string from_prefix;
    std::string to_prefix;
    for (const auto& b : binds_) {
        if (from_prefix.empty() && starts_with(from, b.prefix)
            && (from.size() == b.prefix.size() || from[b.prefix.size()] == '/'))
            from_prefix = b.prefix;
        if (to_prefix.empty() && starts_with(to, b.prefix)
            && (to.size() == b.prefix.size() || to[b.prefix.size()] == '/'))
            to_prefix = b.prefix;
    }
    if (from_prefix.empty() || to_prefix.empty() || from_prefix != to_prefix)
        return fail_op(DriveStatus::NotSameDevice);

    const auto from_key = std::string(from);
    const auto to_key = std::string(to);
    if (auto dst_stage = stages_.find(to_key);
        dst_stage != stages_.end() && dst_stage->second.state() == WriteState::CommitUnknown)
        return fail_op(DriveStatus::Conflict, "commit unknown");
    if (auto it = stages_.find(from_key); it != stages_.end()) {
        // Office: write temp → rename without a separate Flush IRP.
        std::string err;
        if (!it->second.mark(WriteState::Staged, err))
            return fail_op(DriveStatus::NotSupported, err);
        if (!it->second.commit_replace(src, err)) {
            if (it->second.state() == WriteState::Conflict)
                return fail_op(DriveStatus::Conflict, err);
            return fail_op(DriveStatus::NotSupported, err);
        }
        stages_.erase(it);
    }

    std::error_code ec;
    if (!std::filesystem::exists(src, ec) || ec)
        return fail_op(DriveStatus::NotFound);
    if (std::filesystem::exists(dst, ec) && !ec) {
        if (!replace)
            return fail_op(DriveStatus::Conflict, "destination exists");
        std::filesystem::remove(dst, ec);
        if (ec)
            return fail_op(DriveStatus::NotSupported, ec.message());
    }
    const auto parent = dst.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec)
            return fail_op(DriveStatus::NotSupported, ec.message());
    }
    std::filesystem::rename(src, dst, ec);
    if (ec)
        return fail_op(DriveStatus::NotSupported, ec.message());

    if (auto it = stages_.find(to_key); it != stages_.end())
        stages_.erase(it);
    return ok_op();
}

struct RuntimeDriveContent::StreamCache {
    /// Explorer thumbnail storms open many small files; keep more sticky streams.
    static constexpr std::size_t k_max_streams = 32;
    static constexpr std::size_t k_max_bytes = 128u * 1024u * 1024u;
    static constexpr auto k_ttl = std::chrono::seconds(90);

    struct Entry {
        std::mutex io;
        std::shared_ptr<OpenedRead> file;
        std::uint64_t size = 0;
        std::int64_t mtime = 0;
        std::uint32_t meta_valid = 0;
        std::chrono::steady_clock::time_point opened_at{};
        std::size_t budget_bytes = 0;
    };

    std::mutex mu;
    struct Epoch {};
    using Ticket = std::shared_ptr<Epoch>;
    std::unordered_map<std::string, Ticket> epochs;
    std::unordered_map<std::string, std::shared_ptr<Entry>> by_uri;
    std::vector<std::string> lru;
    std::size_t bytes_held = 0;

    void touch_locked(const std::string& uri)
    {
        lru.erase(std::remove(lru.begin(), lru.end(), uri), lru.end());
        lru.push_back(uri);
    }

    void erase_locked(const std::string& uri)
    {
        const auto it = by_uri.find(uri);
        if (it == by_uri.end())
            return;
        if (bytes_held >= it->second->budget_bytes)
            bytes_held -= it->second->budget_bytes;
        else
            bytes_held = 0;
        by_uri.erase(it);
        lru.erase(std::remove(lru.begin(), lru.end(), uri), lru.end());
    }

    void trim_locked()
    {
        while ((!lru.empty())
               && (by_uri.size() > k_max_streams || bytes_held > k_max_bytes)) {
            erase_locked(lru.front());
        }
    }

    std::shared_ptr<Entry> get(const std::string& uri, const std::string& peer, Ticket& ticket)
    {
        std::lock_guard lock(mu);
        auto& current = epochs[peer];
        if (!current)
            current = std::make_shared<Epoch>();
        ticket = current;
        const auto it = by_uri.find(uri);
        if (it == by_uri.end())
            return nullptr;
        const auto age = std::chrono::steady_clock::now() - it->second->opened_at;
        if (age > k_ttl) {
            erase_locked(uri);
            return nullptr;
        }
        touch_locked(uri);
        return it->second;
    }

    bool put(std::string uri, std::shared_ptr<Entry> entry, const std::string& peer,
             const Ticket& ticket)
    {
        std::lock_guard lock(mu);
        if (!current_locked(peer, ticket))
            return false;
        erase_locked(uri);
        bytes_held += entry->budget_bytes;
        touch_locked(uri);
        by_uri[uri] = std::move(entry);
        trim_locked();
        return true;
    }

    bool current_locked(const std::string& peer, const Ticket& ticket) const
    {
        const auto it = epochs.find(peer);
        return it != epochs.end() && it->second == ticket;
    }

    bool current(const std::string& peer, const Ticket& ticket)
    {
        std::lock_guard lock(mu);
        return current_locked(peer, ticket);
    }

    void drop(const std::string& uri, const std::shared_ptr<Entry>& entry)
    {
        std::lock_guard lock(mu);
        if (const auto it = by_uri.find(uri); it != by_uri.end() && it->second == entry)
            erase_locked(uri);
    }

    void drop_uri(const std::string& uri)
    {
        std::lock_guard lock(mu);
        erase_locked(uri);
    }

    void drop_peer(std::string_view peer)
    {
        std::lock_guard lock(mu);
        if (peer.empty()) {
            epochs.clear();
            by_uri.clear();
            lru.clear();
            bytes_held = 0;
            return;
        }
        std::vector<std::string> kill;
        epochs.erase(std::string(peer));
        for (const auto& [uri, _] : by_uri) {
            if (peer_of_uri(uri) == peer)
                kill.push_back(uri);
        }
        for (const auto& uri : kill)
            erase_locked(uri);
    }
};

RuntimeDriveContent::RuntimeDriveContent(std::shared_ptr<Runtime> runtime)
    : runtime_(std::move(runtime))
    , streams_(std::make_unique<StreamCache>())
{
}

RuntimeDriveContent::~RuntimeDriveContent() = default;

void RuntimeDriveContent::enable_writes(const std::filesystem::path& config_dir)
{
    write_layout_ = DriveWriteLayout::under(config_dir);
    std::lock_guard lock(write_mu_);
    for (auto& stage : load_recoverable_stages(*write_layout_)) {
        const auto key = stage.record().uri;
        if (key.empty() || stages_.count(key))
            continue;
        auto slot = std::make_shared<StageSlot>();
        slot->has_stage.store(true);
        slot->stage = std::move(stage);
        stages_.emplace(key, std::move(slot));
    }
}

std::shared_ptr<RuntimeDriveContent::StageSlot> RuntimeDriveContent::claim_slot(const std::string& key)
{
    std::lock_guard lock(write_mu_);
    auto& slot = stages_[key];
    if (!slot)
        slot = std::make_shared<StageSlot>();
    return slot;
}

std::shared_ptr<RuntimeDriveContent::StageSlot> RuntimeDriveContent::find_slot(const std::string& key) const
{
    std::lock_guard lock(write_mu_);
    const auto it = stages_.find(key);
    return it == stages_.end() ? nullptr : it->second;
}

void RuntimeDriveContent::release_if_idle(const std::string& key, const std::shared_ptr<StageSlot>& slot)
{
    if (!slot || slot->has_stage.load())
        return;
    std::lock_guard lock(write_mu_);
    const auto it = stages_.find(key);
    if (it == stages_.end() || it->second != slot || slot->has_stage.load())
        return;
    if (slot.use_count() != 2)
        return;
    stages_.erase(it);
}

std::uint64_t RuntimeDriveContent::stream_generation(const std::string& key) const
{
    std::lock_guard lock(stream_gen_mu_);
    const auto it = stream_gen_.find(key);
    return it == stream_gen_.end() ? 0 : it->second;
}

void RuntimeDriveContent::bump_stream(const std::string& key)
{
    std::lock_guard lock(stream_gen_mu_);
    ++stream_gen_[key];
}

ContentOp RuntimeDriveContent::ok_op() const
{
    ContentOp op;
    op.status = DriveStatus::Ok;
    return op;
}

ContentOp RuntimeDriveContent::fail_op(DriveStatus status, std::string detail) const
{
    ContentOp op;
    op.status = status;
    op.detail = std::move(detail);
    return op;
}

bool RuntimeDriveContent::seed_stage_from_remote(WriteStage& stage, std::string_view uri,
                                                 std::uint64_t expect, std::string& err)
{
    if (expect > 64ull * 1024ull * 1024ull) {
        err = "seed exceeds 64 MiB P1 cap";
        return false;
    }
    if (expect == 0)
        return true;
    if (!runtime_) {
        err = "no runtime";
        return false;
    }
    // Caller holds the file slot, not write_mu_. Do not nest PeerGate via read().
    PeerGate lock(uri);
    auto opened = runtime_->open_read(uri);
    if (opened.error) {
        err = opened.error.message;
        return false;
    }
    if (!opened.file) {
        err = "no read stream";
        return false;
    }
    std::fstream out(stage.record().stage_path, std::ios::binary | std::ios::in | std::ios::out);
    if (!out) {
        err = "open stage failed";
        return false;
    }
    std::uint64_t offset = 0;
    std::vector<std::uint8_t> buf(1024u * 1024u);
    while (offset < expect) {
        if (offset > 0 && !opened.file->seek(offset)) {
            err = "seek failed";
            return false;
        }
        pm::vfs::Error read_err;
        const auto want = static_cast<std::size_t>(
            (std::min<std::uint64_t>)(buf.size(), expect - offset));
        const auto n = opened.file->read(buf.data(), want, read_err);
        if (read_err) {
            err = read_err.message;
            return false;
        }
        if (n == 0 || n > want) {
            err = n == 0 ? "short read" : "read past end";
            return false;
        }
        out.seekp(static_cast<std::streamoff>(offset), std::ios::beg);
        out.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(n));
        if (!out) {
            err = "write failed";
            return false;
        }
        offset += n;
    }
    out.flush();
    if (!out) {
        err = "write failed";
        return false;
    }
    return true;
}

void drop_stage_files(const DriveWriteLayout& layout, const WriteStage& stage)
{
    std::error_code ec;
    std::filesystem::remove(stage.record().stage_path, ec);
    std::filesystem::remove(layout.journal_pending / (stage.record().operation_id + ".json"), ec);
}

ContentOp RuntimeDriveContent::ensure_stage_locked(RuntimeDriveContent::StageSlot& slot, std::string_view uri,
                                                    const ContentCommit& commit,
                                                    std::optional<std::uint64_t> final_size)
{
    if (!write_layout_)
        return fail_op(DriveStatus::NotSupported, "writes disabled");
    if (!runtime_)
        return fail_op(DriveStatus::NotSupported, "no runtime");
    const auto key = std::string(uri);
    if (slot.stage) {
        if (slot.stage->state() == WriteState::CommitUnknown
            || slot.stage->state() == WriteState::Uploading)
            return fail_op(DriveStatus::Conflict, "commit unknown");
        if (commit.session_id && slot.stage->record().session_id
            && slot.stage->record().session_id != commit.session_id)
            return fail_op(DriveStatus::Conflict, "write session");
        if (commit.session_id && !slot.stage->record().session_id) {
            std::string err;
            if (!slot.stage->adopt(commit.session_id, commit.authorization_epoch, commit.expected,
                                   commit.create_only, err))
                return fail_op(DriveStatus::Conflict, err);
        }
        return ok_op();
    }

    ContentStat remote;
    {
        // Stat takes a peer slot. The file mutex is held; the map mutex is not.
        PeerGate lock(uri);
        const auto st = runtime_->stat(uri);
        if (st.error && canonical_vfs_errno(st.error.code) != "ENOENT")
            return fail_op(status_from_vfs(st.error), st.error.message);
        if (!st.error && node_absent(st.node)) {
            remote.ok = true;
            remote.exists = false;
            remote.status = DriveStatus::Ok;
        } else if (!st.error) {
            remote.ok = true;
            remote.exists = true;
            remote.is_dir = node_is_dir(st.node);
            if ((st.node.metadata_valid & pm::vfs::META_SIZE) != 0) {
                remote.size = st.node.size;
                remote.size_known = true;
            }
            if ((st.node.metadata_valid & pm::vfs::META_MTIME) != 0)
                remote.mtime_ms = st.node.mtime;
        } else {
            remote.ok = true;
            remote.exists = false;
            remote.status = DriveStatus::Ok;
        }
    }
    if (remote.is_dir)
        return fail_op(DriveStatus::NotSupported, "directory");
    bool create_only = commit.create_only;
    if (create_only && remote.exists)
        return fail_op(DriveStatus::Conflict, "exists");
    if (!remote.exists && !create_only) {
        if (commit.session_id || commit.expected.size_known)
            return fail_op(DriveStatus::NotFound, "missing");
        create_only = true;
    }
    if (remote.exists && (commit.expected.size_known || commit.expected.mtime_known)) {
        if (commit.expected.size_known && remote.size_known && remote.size != *commit.expected.size)
            return fail_op(DriveStatus::Conflict, "destination size changed");
        if (commit.expected.mtime_known && commit.expected.mtime_ms && remote.mtime_ms
            && *remote.mtime_ms != *commit.expected.mtime_ms)
            return fail_op(DriveStatus::Conflict, "destination mtime changed");
    }

    JournalRecord seed;
    seed.uri = key;
    seed.create_only = create_only && !remote.exists;
    seed.session_id = commit.session_id;
    seed.authorization_epoch = commit.authorization_epoch;
    if (remote.exists && (commit.expected.size_known || commit.expected.mtime_known)) {
        seed.opened = commit.expected;
        seed.opened.expected_exists = true;
        if (!seed.create_only && !(seed.opened.size_known && seed.opened.mtime_known))
            return fail_op(DriveStatus::AccessDenied, "overwrite needs size+mtime");
    } else if (remote.exists) {
        seed.opened.expected_exists = true;
        if (remote.size_known) {
            seed.opened.size = remote.size;
            seed.opened.size_known = true;
        }
        if (remote.mtime_ms) {
            seed.opened.mtime_ms = *remote.mtime_ms;
            seed.opened.mtime_known = true;
        }
        // Overwrite without a full opened version stays RO (capability gate).
        if (!seed.create_only && !(seed.opened.size_known && seed.opened.mtime_known)) {
            return fail_op(DriveStatus::AccessDenied, "overwrite needs size+mtime");
        }
    } else {
        seed.opened.expected_exists = false;
    }

    std::string err;
    auto stage = WriteStage::create(*write_layout_, std::move(seed), err, !remote.exists);
    if (!stage)
        return fail_op(DriveStatus::NotSupported, err);
    if (remote.exists) {
        if (!remote.size_known) {
            drop_stage_files(*write_layout_, *stage);
            return fail_op(DriveStatus::NotConnected, "seed needs size");
        }
        auto expect = remote.size;
        if (final_size && *final_size < expect)
            expect = *final_size;
        constexpr std::uint64_t k_seed_cap = 64ull * 1024ull * 1024ull;
        if (expect > k_seed_cap) {
            drop_stage_files(*write_layout_, *stage);
            return fail_op(DriveStatus::TooLarge, "seed exceeds 64 MiB P1 cap");
        }
        if (!seed_stage_from_remote(*stage, uri, expect, err)) {
            drop_stage_files(*write_layout_, *stage);
            const bool local = err == "open stage failed" || err == "write failed";
            return fail_op(local ? DriveStatus::NotSupported : DriveStatus::NotConnected, err);
        }
        if (!stage->note_seeded(expect, err)) {
            drop_stage_files(*write_layout_, *stage);
            return fail_op(DriveStatus::NotSupported, err);
        }
    }
    slot.has_stage.store(true);
    slot.stage = std::move(*stage);
    return ok_op();
}

ContentOp RuntimeDriveContent::create_file(std::string_view uri, bool exclusive)
{
    auto slot = claim_slot(std::string(uri));
    std::lock_guard file(slot->mu);
    ContentCommit commit;
    commit.create_only = exclusive;
    return ensure_stage_locked(*slot, uri, commit);
}

ContentOp RuntimeDriveContent::create_directory(std::string_view uri)
{
    if (!runtime_)
        return fail_op(DriveStatus::NotSupported);
    PeerGate gate(uri);
    const auto made = runtime_->mkdir(uri);
    if (made.error)
        return fail_op(status_from_vfs(made.error), made.error.message);
    if (streams_)
        streams_->drop_uri(std::string(uri));
    bump_stream(std::string(uri));
    return ok_op();
}

ContentOp RuntimeDriveContent::write(std::string_view uri, std::uint64_t offset, const void* data,
                                     std::size_t n, const ContentCommit& commit)
{
    auto slot = claim_slot(std::string(uri));
    std::lock_guard file(slot->mu);
    auto op = ensure_stage_locked(*slot, uri, commit);
    if (op.status != DriveStatus::Ok)
        return op;
    if (!slot->stage)
        return fail_op(DriveStatus::NotFound);
    // UINT64_MAX = append at current stage EOF (WriteToEndOfFile).
    if (offset == std::numeric_limits<std::uint64_t>::max())
        offset = slot->stage->record().size;
    std::string err;
    if (!slot->stage->write_at(offset, data, n, err))
        return fail_op(DriveStatus::NotSupported, err);
    return ok_op();
}

ContentOp RuntimeDriveContent::set_size(std::string_view uri, std::uint64_t size,
                                        const ContentCommit& commit)
{
    auto slot = claim_slot(std::string(uri));
    std::lock_guard file(slot->mu);
    const bool have = slot->stage.has_value();
    auto op = ensure_stage_locked(*slot, uri, commit,
                                  have ? std::nullopt : std::optional<std::uint64_t>(size));
    if (op.status != DriveStatus::Ok)
        return op;
    if (!slot->stage)
        return fail_op(DriveStatus::NotFound);
    std::string err;
    if (!slot->stage->set_size(size, err))
        return fail_op(DriveStatus::NotSupported, err);
    return ok_op();
}

ContentOp RuntimeDriveContent::flush(std::string_view uri, const ContentCommit& commit)
{
    const auto key = std::string(uri);
    auto slot = find_slot(key);
    if (!slot)
        return flush_without_stage(commit);
    ContentOp result;
    {
        std::lock_guard file(slot->mu);
        result = flush_locked(*slot, uri, commit);
    }
    if (result.status == DriveStatus::Ok)
        release_if_idle(key, slot);
    return result;
}

ContentOp RuntimeDriveContent::flush_locked(RuntimeDriveContent::StageSlot& slot, std::string_view uri,
                                            const ContentCommit& commit)
{
    if (!write_layout_ || !runtime_)
        return fail_op(DriveStatus::NotSupported, "writes disabled");
    if (!slot.stage)
        return flush_without_stage(commit);
    if (slot.stage->state() == WriteState::CommitUnknown
        || slot.stage->state() == WriteState::Uploading)
        return fail_op(DriveStatus::Conflict, "commit unknown");

    std::string err;
    {
        std::error_code sec;
        const auto on_disk = std::filesystem::file_size(slot.stage->record().stage_path, sec);
        if (sec || on_disk < slot.stage->record().size) {
            (void)slot.stage->mark(WriteState::Failed, err);
            return fail_op(DriveStatus::NotSupported, "stage is shorter than its journal");
        }
    }
    if (commit.session_id || commit.expected.size_known || commit.expected.mtime_known
        || commit.create_only) {
        if (!slot.stage->adopt(commit.session_id, commit.authorization_epoch, commit.expected,
                               commit.create_only, err))
            return fail_op(DriveStatus::Conflict, err);
    }
    if (!slot.stage->mark(WriteState::Staged, err))
        return fail_op(DriveStatus::NotSupported, err);
    if (!slot.stage->mark(WriteState::Uploading, err))
        return fail_op(DriveStatus::NotSupported, err);

    pm::vfs::WriteOptions opts;
    opts.stage_path = slot.stage->record().stage_path.string();
    opts.operation_id = slot.stage->record().operation_id;
    opts.exclusive = slot.stage->record().create_only;
    opts.overwrite = !opts.exclusive;
    if (!opts.exclusive) {
        if (!(slot.stage->record().opened.size_known && slot.stage->record().opened.mtime_known)) {
            (void)slot.stage->mark(WriteState::Failed, err);
            return fail_op(DriveStatus::AccessDenied, "missing opened version");
        }
        opts.if_size = *slot.stage->record().opened.size;
        opts.if_mtime_ms = *slot.stage->record().opened.mtime_ms;
    }

    PeerGate gate(uri);
    const auto staged_size = slot.stage->record().size;
    const auto written = runtime_->open_write(uri, opts, {});
    if (written.error) {
        const auto st = status_from_vfs(written.error);
        if (st == DriveStatus::Conflict)
            (void)slot.stage->mark(WriteState::Conflict, err);
        else if (st == DriveStatus::NotConnected) {
            (void)slot.stage->mark(WriteState::CommitUnknown, err);
            invalidate_streams(peer_of_uri(uri));
        } else
            (void)slot.stage->mark(WriteState::Failed, err);
        return fail_op(st, written.error.message);
    }
    if (!slot.stage->finish_commit(err))
        return fail_op(DriveStatus::NotSupported, err);
    slot.stage.reset();
    slot.has_stage.store(false);
    if (streams_)
        streams_->drop_uri(std::string(uri));
    bump_stream(std::string(uri));
    ContentOp op = ok_op();
    op.size = staged_size;
    if ((written.node.metadata_valid & pm::vfs::META_MTIME) != 0)
        op.mtime_ms = written.node.mtime;
    else if ((written.node.metadata_valid & pm::vfs::META_SIZE) != 0)
        op.size = written.node.size;
    return op;
}

ContentOp RuntimeDriveContent::remove(std::string_view uri)
{
    if (!runtime_)
        return fail_op(DriveStatus::NotSupported);
    const auto key = std::string(uri);
    auto slot = find_slot(key);
    bool staged = false;
    if (slot) {
        std::lock_guard file(slot->mu);
        if (slot->stage) {
            const auto state = slot->stage->state();
            if (state == WriteState::CommitUnknown || state == WriteState::Uploading
                || state == WriteState::Conflict || state == WriteState::Failed)
                return fail_op(DriveStatus::Conflict, "unresolved stage");
            if (!slot->stage->record().create_only) {
                PeerGate gate(uri);
                const auto removed = runtime_->remove(uri, false);
                if (removed.error && canonical_vfs_errno(removed.error.code) != "ENOENT")
                    return fail_op(status_from_vfs(removed.error), removed.error.message);
            }
            if (write_layout_)
                drop_stage_files(*write_layout_, *slot->stage);
            slot->stage.reset();
            slot->has_stage.store(false);
            staged = true;
        }
    }
    if (staged) {
        if (streams_)
            streams_->drop_uri(key);
        bump_stream(key);
        release_if_idle(key, slot);
        return ok_op();
    }
    if (slot)
        release_if_idle(key, slot);
    PeerGate gate(uri);
    const auto removed = runtime_->remove(uri, false);
    if (removed.error) {
        if (canonical_vfs_errno(removed.error.code) == "ENOENT")
            return ok_op();
        return fail_op(status_from_vfs(removed.error), removed.error.message);
    }
    if (streams_)
        streams_->drop_uri(key);
    bump_stream(key);
    return ok_op();
}

ContentOp RuntimeDriveContent::rename(std::string_view from, std::string_view to, bool /*replace*/)
{
    {
        const auto from_key = std::string(from);
        const auto to_key = std::string(to);
        auto from_slot = find_slot(from_key);
        auto to_slot = from_key == to_key ? from_slot : find_slot(to_key);
        std::unique_lock<std::mutex> first;
        std::unique_lock<std::mutex> second;
        if (from_slot && to_slot && from_key > to_key) {
            first = std::unique_lock<std::mutex>(to_slot->mu);
            second = std::unique_lock<std::mutex>(from_slot->mu);
        } else {
            if (from_slot)
                first = std::unique_lock<std::mutex>(from_slot->mu);
            if (to_slot && to_slot != from_slot)
                second = std::unique_lock<std::mutex>(to_slot->mu);
        }
        if (to_slot && to_slot != from_slot && to_slot->has_stage.load())
            return fail_op(DriveStatus::Conflict, "pending destination");
        if (from_slot && from_slot->has_stage.load()) {
            auto result = flush_locked(*from_slot, from, {});
            if (result.status != DriveStatus::Ok)
                return result;
        }
        if (first.owns_lock())
            first.unlock();
        if (second.owns_lock())
            second.unlock();
        if (from_slot)
            release_if_idle(from_key, from_slot);
    }
    if (!runtime_)
        return fail_op(DriveStatus::NotSupported);
    // Same peer only — Runtime relocate enforces authority match.
    PeerGate gate(from);
    const auto moved = runtime_->relocate(from, to);
    if (moved.error) {
        const auto code = canonical_vfs_errno(moved.error.code);
        if (code == "EXDEV")
            return fail_op(DriveStatus::NotSameDevice, moved.error.message);
        return fail_op(status_from_vfs(moved.error), moved.error.message);
    }
    if (streams_) {
        streams_->drop_uri(std::string(from));
        streams_->drop_uri(std::string(to));
    }
    bump_stream(std::string(from));
    bump_stream(std::string(to));
    return ok_op();
}

void RuntimeDriveContent::invalidate_streams(std::string_view peer_or_empty)
{
    if (streams_)
        streams_->drop_peer(peer_or_empty);
}

ContentList RuntimeDriveContent::list(std::string_view uri)
{
    ContentList out;
    if (!runtime_) {
        out.status = DriveStatus::NotSupported;
        return out;
    }
    PeerGate lock(uri);
    // Node backend already exhausts phone list pages.
    const auto listed = runtime_->list(uri);
    if (listed.error) {
        out.status = status_from_vfs(listed.error);
        return out;
    }
    out.entries.reserve(listed.entries.size());
    for (const auto& n : listed.entries) {
        DirEntry d;
        d.name = n.name.empty() ? n.path : n.name;
        d.is_dir = node_is_dir(n);
        d.availability = MountAvailability::Online;
        if ((n.metadata_valid & pm::vfs::META_SIZE) != 0)
            d.size = n.size;
        if ((n.metadata_valid & pm::vfs::META_MTIME) != 0)
            d.mtime_ms = n.mtime;
        out.entries.push_back(std::move(d));
    }
    // Keep Runtime order (backend already sorted); avoid a second O(n log n).
    out.status = DriveStatus::Ok;
    return out;
}

namespace {
PhoneDiskQuery g_phone_disk_query = nullptr;
} // namespace

void set_phone_disk_query(PhoneDiskQuery fn)
{
    g_phone_disk_query = fn;
}

PhoneDiskQuery phone_disk_query() noexcept
{
    return g_phone_disk_query;
}

ContentDisk RuntimeDriveContent::disk(std::string_view uri)
{
    ContentDisk out;
    if (!runtime_ || uri.empty()) {
        out.status = DriveStatus::NotFound;
        return out;
    }
    if (!g_phone_disk_query) {
        out.status = DriveStatus::NotSupported;
        return out;
    }
    PeerGate gate(uri);
    return g_phone_disk_query(uri);
}

ContentStat RuntimeDriveContent::stat(std::string_view uri)
{
    ContentStat out;
    if (const auto slot = find_slot(std::string(uri))) {
        std::lock_guard file(slot->mu);
        if (slot->stage && slot->stage->state() != WriteState::CommitUnknown) {
            out.exists = true;
            out.is_dir = false;
            out.size = slot->stage->record().size;
            out.size_known = true;
            out.ok = true;
            out.status = DriveStatus::Ok;
            return out;
        }
    }
    if (!runtime_) {
        out.status = DriveStatus::NotSupported;
        return out;
    }
    PeerGate lock(uri);
    const auto st = runtime_->stat(uri);
    if (st.error) {
        if (canonical_vfs_errno(st.error.code) == "ENOENT") {
            out.ok = true;
            out.exists = false;
            out.status = DriveStatus::Ok;
            return out;
        }
        out.status = status_from_vfs(st.error);
        return out;
    }
    if (st.node.type.empty() && st.node.name.empty()
        && (st.node.metadata_valid & pm::vfs::META_TYPE) == 0) {
        out.ok = true;
        out.exists = false;
        out.status = DriveStatus::Ok;
        return out;
    }
    out.ok = true;
    out.exists = true;
    out.is_dir = node_is_dir(st.node);
    if ((st.node.metadata_valid & pm::vfs::META_SIZE) != 0) {
        out.size = st.node.size;
        out.size_known = true;
    }
    if ((st.node.metadata_valid & pm::vfs::META_MTIME) != 0)
        out.mtime_ms = st.node.mtime;
    out.status = DriveStatus::Ok;
    return out;
}

ContentRead RuntimeDriveContent::read(std::string_view uri, std::uint64_t offset,
                                      std::uint64_t length, const ContentReadHints& hints)
{
    ContentRead out;
    if (length == 0) {
        out.status = DriveStatus::Ok;
        out.eof = true;
        return out;
    }
    if (const auto slot = find_slot(std::string(uri))) {
        std::lock_guard file(slot->mu);
        if (slot->stage && slot->stage->state() != WriteState::CommitUnknown) {
            std::ifstream in(slot->stage->record().stage_path, std::ios::binary);
            if (!in) {
                out.status = DriveStatus::NotFound;
                return out;
            }
            in.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
            if (length > 4u * 1024u * 1024u)
                length = 4u * 1024u * 1024u;
            out.bytes.resize(static_cast<std::size_t>(length));
            in.read(reinterpret_cast<char*>(out.bytes.data()), static_cast<std::streamsize>(length));
            out.bytes.resize(static_cast<std::size_t>(in.gcount()));
            out.eof = in.eof() || out.bytes.size() < length;
            out.status = DriveStatus::Ok;
            return out;
        }
    }
    if (!runtime_ || !streams_) {
        out.status = DriveStatus::NotSupported;
        return out;
    }

    const std::string key(uri);
    const auto peer_id = peer_of_uri(uri);
    StreamCache::Ticket ticket;
    auto entry = streams_->get(key, peer_id, ticket);
    if (entry) {
        const bool hint_mtime = hints.known_mtime_ms
            && (entry->meta_valid & pm::vfs::META_MTIME) != 0
            && entry->mtime != *hints.known_mtime_ms;
        const bool hint_size = hints.known_size && (entry->meta_valid & pm::vfs::META_SIZE) != 0
            && entry->size != *hints.known_size;
        if (hint_mtime || hint_size) {
            streams_->drop(key, entry);
            entry.reset();
        }
    }
    const auto bound_gen = stream_generation(key);
    if (!entry) {
        PeerGate lock(uri);
        OperationContext ctx;
        ctx.known_size = hints.known_size;
        ctx.known_mtime_ms = hints.known_mtime_ms;
        auto opened = runtime_->open_read(uri, ctx);
        if (stream_generation(key) != bound_gen) {
            out.status = DriveStatus::Conflict;
            return out;
        }
        if (opened.error || !opened.file) {
            const auto st = status_from_vfs(opened.error);
            if (st == DriveStatus::AccessDenied)
                streams_->drop_peer(peer_of_uri(uri));
            out.status = opened.error ? st : DriveStatus::NotConnected;
            return out;
        }
        entry = std::make_shared<StreamCache::Entry>();
        entry->file = std::move(opened.file);
        entry->size = entry->file->size;
        entry->mtime = entry->file->node.mtime;
        entry->meta_valid = entry->file->node.metadata_valid;
        entry->opened_at = std::chrono::steady_clock::now();
        entry->budget_bytes =
            entry->size > 0 && entry->size < 4u * 1024u * 1024u
                ? static_cast<std::size_t>(entry->size)
                : 4u * 1024u * 1024u;
        if (!streams_->put(key, entry, peer_id, ticket)) {
            out.status = DriveStatus::NotConnected;
            return out;
        }
    }

    if (length > 4u * 1024u * 1024u)
        length = 4u * 1024u * 1024u;

    // Take the stream lock before a peer slot so waiters do not fill the peer.
    std::lock_guard io(entry->io);
    PeerGate peer(uri);
    if (!entry->file) {
        streams_->drop(key, entry);
        out.status = DriveStatus::NotConnected;
        return out;
    }
    // Retained OpenedRead carries open-time size/mtime; mismatch ⇒ replaced object.
    if ((entry->meta_valid & META_SIZE) != 0 && entry->file->size != entry->size) {
        streams_->drop(key, entry);
        out.status = DriveStatus::Conflict;
        return out;
    }
    if (!entry->file->seek(offset)) {
        streams_->drop(key, entry);
        out.status = DriveStatus::NotSupported;
        return out;
    }
    out.bytes.resize(static_cast<std::size_t>(length));
    Error err = Error::ok();
    const auto n = entry->file->read(out.bytes.data(), out.bytes.size(), err);
    out.bytes.resize(n);
    if (err) {
        streams_->drop(key, entry);
        const auto st = status_from_vfs(err);
        if (st == DriveStatus::AccessDenied)
            streams_->drop_peer(peer_of_uri(uri));
        out.bytes.clear();
        out.status = st;
        return out;
    }
    if (!streams_->current(peer_id, ticket)) {
        out.bytes.clear();
        out.status = DriveStatus::NotConnected;
        return out;
    }
    if (stream_generation(key) != bound_gen) {
        streams_->drop(key, entry);
        out.bytes.clear();
        out.status = DriveStatus::Conflict;
        return out;
    }
    if (entry->size > 0 && (offset >= entry->size || n >= entry->size - offset))
        out.eof = true;
    out.status = DriveStatus::Ok;
    return out;
}

OverlayContent::OverlayContent(std::shared_ptr<LocalTreeContent> local,
                               std::shared_ptr<DriveContent> fallback)
    : local_(std::move(local))
    , fallback_(std::move(fallback))
{
}

void OverlayContent::invalidate_streams(std::string_view peer_or_empty)
{
    if (fallback_)
        fallback_->invalidate_streams(peer_or_empty);
}

ContentList OverlayContent::list(std::string_view uri)
{
    if (local_ && local_->matches_bind(uri))
        return local_->list(uri);
    if (fallback_)
        return fallback_->list(uri);
    ContentList out;
    out.status = DriveStatus::NotFound;
    return out;
}

ContentStat OverlayContent::stat(std::string_view uri)
{
    if (local_ && local_->matches_bind(uri))
        return local_->stat(uri);
    if (fallback_)
        return fallback_->stat(uri);
    ContentStat out;
    out.status = DriveStatus::NotFound;
    return out;
}

ContentDisk OverlayContent::disk(std::string_view uri)
{
    if (local_ && local_->matches_bind(uri))
        return local_->disk(uri);
    if (fallback_)
        return fallback_->disk(uri);
    ContentDisk out;
    out.status = DriveStatus::NotFound;
    return out;
}

ContentRead OverlayContent::read(std::string_view uri, std::uint64_t offset,
                                 std::uint64_t length, const ContentReadHints& hints)
{
    if (local_ && local_->matches_bind(uri))
        return local_->read(uri, offset, length, hints);
    if (fallback_)
        return fallback_->read(uri, offset, length, hints);
    ContentRead out;
    out.status = DriveStatus::NotFound;
    return out;
}

ContentOp OverlayContent::create_file(std::string_view uri, bool exclusive)
{
    if (local_ && local_->matches_bind(uri))
        return local_->create_file(uri, exclusive);
    if (fallback_)
        return fallback_->create_file(uri, exclusive);
    return {};
}

ContentOp OverlayContent::create_directory(std::string_view uri)
{
    if (local_ && local_->matches_bind(uri))
        return local_->create_directory(uri);
    if (fallback_)
        return fallback_->create_directory(uri);
    return {};
}

ContentOp OverlayContent::write(std::string_view uri, std::uint64_t offset, const void* data,
                                std::size_t n, const ContentCommit& commit)
{
    if (local_ && local_->matches_bind(uri))
        return local_->write(uri, offset, data, n, commit);
    if (fallback_)
        return fallback_->write(uri, offset, data, n, commit);
    return {};
}

ContentOp OverlayContent::set_size(std::string_view uri, std::uint64_t size, const ContentCommit& commit)
{
    if (local_ && local_->matches_bind(uri))
        return local_->set_size(uri, size, commit);
    if (fallback_)
        return fallback_->set_size(uri, size, commit);
    return {};
}

ContentOp OverlayContent::flush(std::string_view uri, const ContentCommit& commit)
{
    if (local_ && local_->matches_bind(uri))
        return local_->flush(uri, commit);
    if (fallback_)
        return fallback_->flush(uri, commit);
    return {};
}

ContentOp OverlayContent::remove(std::string_view uri)
{
    if (local_ && local_->matches_bind(uri))
        return local_->remove(uri);
    if (fallback_)
        return fallback_->remove(uri);
    return {};
}

ContentOp OverlayContent::rename(std::string_view from, std::string_view to, bool replace)
{
    if (local_ && local_->matches_bind(from) && local_->matches_bind(to))
        return local_->rename(from, to, replace);
    if (local_ && (local_->matches_bind(from) || local_->matches_bind(to))) {
        ContentOp op;
        op.status = DriveStatus::NotSameDevice;
        return op;
    }
    if (fallback_)
        return fallback_->rename(from, to, replace);
    return {};
}

} // namespace pm::vfs::drive
