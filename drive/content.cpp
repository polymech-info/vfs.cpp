#include "pm/vfs/drive/content.hpp"

#include "pm/vfs/error.hpp"
#include "pm/vfs/runtime.hpp"
#include "pm/vfs/store.hpp"
#include "pm/vfs/types.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cwctype>
#include <fstream>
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

ContentStat LocalTreeContent::stat(std::string_view uri)
{
    ContentStat out;
    std::filesystem::path path;
    if (!resolve(uri, path, out.status))
        return out;
    {
        std::lock_guard lock(write_mu_);
        const auto it = stages_.find(std::string(uri));
        if (it != stages_.end()) {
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
        if (it != stages_.end())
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
}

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

ContentOp LocalTreeContent::ensure_stage_locked(std::string_view uri, bool create_exclusive)
{
    if (!write_layout_)
        return fail_op(DriveStatus::NotSupported, "writes disabled");
    const auto key = std::string(uri);
    if (auto it = stages_.find(key); it != stages_.end())
        return ok_op();

    std::filesystem::path path;
    DriveStatus st = DriveStatus::NotFound;
    if (!resolve(uri, path, st))
        return fail_op(st);

    std::error_code ec;
    const bool exists = std::filesystem::is_regular_file(path, ec) && !ec;
    if (create_exclusive && exists)
        return fail_op(DriveStatus::Conflict, "exists");
    if (!exists && !create_exclusive) {
        // Overwrite path with no file yet — treat as create.
        create_exclusive = true;
    }

    JournalRecord seed;
    seed.uri = key;
    seed.create_only = create_exclusive && !exists;
    if (exists) {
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
        seed.opened.size = 0;
        seed.opened.size_known = true;
    }

    std::string err;
    auto stage = WriteStage::create(*write_layout_, std::move(seed), err);
    if (!stage)
        return fail_op(DriveStatus::NotSupported, err);

    if (exists) {
        std::filesystem::copy_file(path, stage->record().stage_path,
                                   std::filesystem::copy_options::overwrite_existing, ec);
        if (ec)
            return fail_op(DriveStatus::NotSupported, ec.message());
        if (stage->record().opened.size_known && stage->record().opened.size) {
            if (!stage->set_size(*stage->record().opened.size, err))
                return fail_op(DriveStatus::NotSupported, err);
        }
    }

    stages_.emplace(key, std::move(*stage));
    return ok_op();
}

ContentOp LocalTreeContent::create_file(std::string_view uri, bool exclusive)
{
    std::lock_guard lock(write_mu_);
    return ensure_stage_locked(uri, exclusive);
}

ContentOp LocalTreeContent::write(std::string_view uri, std::uint64_t offset, const void* data,
                                 std::size_t n)
{
    std::lock_guard lock(write_mu_);
    auto op = ensure_stage_locked(uri, false);
    if (op.status != DriveStatus::Ok)
        return op;
    auto it = stages_.find(std::string(uri));
    if (it == stages_.end())
        return fail_op(DriveStatus::NotFound);
    std::string err;
    if (!it->second.write_at(offset, data, n, err))
        return fail_op(DriveStatus::NotSupported, err);
    return ok_op();
}

ContentOp LocalTreeContent::set_size(std::string_view uri, std::uint64_t size)
{
    std::lock_guard lock(write_mu_);
    auto op = ensure_stage_locked(uri, false);
    if (op.status != DriveStatus::Ok)
        return op;
    auto it = stages_.find(std::string(uri));
    if (it == stages_.end())
        return fail_op(DriveStatus::NotFound);
    std::string err;
    if (!it->second.set_size(size, err))
        return fail_op(DriveStatus::NotSupported, err);
    return ok_op();
}

ContentOp LocalTreeContent::flush(std::string_view uri)
{
    std::lock_guard lock(write_mu_);
    if (!write_layout_)
        return fail_op(DriveStatus::NotSupported, "writes disabled");
    auto it = stages_.find(std::string(uri));
    if (it == stages_.end())
        return fail_op(DriveStatus::NotFound, "no stage");

    std::filesystem::path path;
    DriveStatus st = DriveStatus::NotFound;
    if (!resolve(uri, path, st))
        return fail_op(st);

    std::string err;
    if (!it->second.mark(WriteState::Staged, err))
        return fail_op(DriveStatus::NotSupported, err);
    if (!it->second.commit_replace(path, err)) {
        const auto state = it->second.state();
        if (state == WriteState::Conflict)
            return fail_op(DriveStatus::Conflict, err);
        return fail_op(DriveStatus::NotSupported, err);
    }
    stages_.erase(it);
    return ok_op();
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

    std::shared_ptr<Entry> get(const std::string& uri)
    {
        std::lock_guard lock(mu);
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

    void put(std::string uri, std::shared_ptr<Entry> entry)
    {
        std::lock_guard lock(mu);
        erase_locked(uri);
        bytes_held += entry->budget_bytes;
        touch_locked(uri);
        by_uri[uri] = std::move(entry);
        trim_locked();
    }

    void drop(const std::string& uri)
    {
        std::lock_guard lock(mu);
        erase_locked(uri);
    }

    void drop_peer(std::string_view peer)
    {
        std::lock_guard lock(mu);
        if (peer.empty()) {
            by_uri.clear();
            lru.clear();
            bytes_held = 0;
            return;
        }
        std::vector<std::string> kill;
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

ContentStat RuntimeDriveContent::stat(std::string_view uri)
{
    ContentStat out;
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
    if (!runtime_ || !streams_) {
        out.status = DriveStatus::NotSupported;
        return out;
    }

    const std::string key(uri);
    auto entry = streams_->get(key);
    if (!entry) {
        PeerGate lock(uri);
        OperationContext ctx;
        ctx.known_size = hints.known_size;
        ctx.known_mtime_ms = hints.known_mtime_ms;
        auto opened = runtime_->open_read(uri, ctx);
        if (opened.error || !opened.file) {
            const auto st = status_from_vfs(opened.error);
            if (st == DriveStatus::AccessDenied)
                streams_->drop_peer(peer_of_uri(uri));
            out.status = st;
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
        streams_->put(key, entry);
    }

    if (length > 4u * 1024u * 1024u)
        length = 4u * 1024u * 1024u;

    // Concurrent peers/files via PeerGate; same stream still serialized.
    PeerGate peer(uri);
    std::lock_guard io(entry->io);
    if (!entry->file) {
        streams_->drop(key);
        out.status = DriveStatus::NotConnected;
        return out;
    }
    // Retained OpenedRead carries open-time size/mtime; mismatch ⇒ replaced object.
    if ((entry->meta_valid & META_SIZE) != 0 && entry->file->size != entry->size) {
        streams_->drop(key);
        out.status = DriveStatus::Conflict;
        return out;
    }
    if (!entry->file->seek(offset)) {
        streams_->drop(key);
        out.status = DriveStatus::NotSupported;
        return out;
    }
    out.bytes.resize(static_cast<std::size_t>(length));
    Error err = Error::ok();
    const auto n = entry->file->read(out.bytes.data(), out.bytes.size(), err);
    out.bytes.resize(n);
    if (err) {
        streams_->drop(key);
        const auto st = status_from_vfs(err);
        if (st == DriveStatus::AccessDenied)
            streams_->drop_peer(peer_of_uri(uri));
        out.bytes.clear();
        out.status = st;
        return out;
    }
    if (entry->size > 0 && offset + n >= entry->size)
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

ContentOp OverlayContent::write(std::string_view uri, std::uint64_t offset, const void* data,
                                std::size_t n)
{
    if (local_ && local_->matches_bind(uri))
        return local_->write(uri, offset, data, n);
    if (fallback_)
        return fallback_->write(uri, offset, data, n);
    return {};
}

ContentOp OverlayContent::set_size(std::string_view uri, std::uint64_t size)
{
    if (local_ && local_->matches_bind(uri))
        return local_->set_size(uri, size);
    if (fallback_)
        return fallback_->set_size(uri, size);
    return {};
}

ContentOp OverlayContent::flush(std::string_view uri)
{
    if (local_ && local_->matches_bind(uri))
        return local_->flush(uri);
    if (fallback_)
        return fallback_->flush(uri);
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
