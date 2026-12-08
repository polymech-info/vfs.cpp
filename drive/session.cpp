#include "pm/vfs/drive/session.hpp"

#include <algorithm>
#include <cctype>

namespace pm::vfs::drive {
namespace {

bool ascii_iequal(std::string_view a, std::string_view b)
{
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const auto x = static_cast<unsigned char>(a[i]);
        const auto y = static_cast<unsigned char>(b[i]);
        if (std::tolower(x) != std::tolower(y))
            return false;
    }
    return true;
}

std::string parent_path(std::string_view path)
{
    const auto slash = path.find_last_of('/');
    if (slash == std::string_view::npos)
        return {};
    return std::string(path.substr(0, slash));
}

std::string leaf_name(std::string_view path)
{
    const auto slash = path.find_last_of('/');
    if (slash == std::string_view::npos)
        return std::string(path);
    return std::string(path.substr(slash + 1));
}

} // namespace

Session::Session()
    : namespace_(&registry_)
{
}

void Session::set_content(std::shared_ptr<DriveContent> content)
{
    content_ = std::move(content);
}

void Session::prune_list_cache_locked() const
{
    const auto now = std::chrono::steady_clock::now();
    for (auto it = list_cache_.begin(); it != list_cache_.end();) {
        if (now - it->second.at > k_list_cache_ttl)
            it = list_cache_.erase(it);
        else
            ++it;
    }
}

void Session::remember_list(std::string_view drive_path, std::vector<DirEntry> entries) const
{
    std::string canon;
    DriveStatus st = DriveStatus::Ok;
    if (!normalize_drive_path(drive_path, canon, st))
        return;
    std::lock_guard lock(mu_);
    prune_list_cache_locked();
    CachedDir cached;
    cached.entries = std::move(entries);
    cached.at = std::chrono::steady_clock::now();
    list_cache_[std::move(canon)] = std::move(cached);
}

void Session::clear_list_cache() const
{
    std::lock_guard lock(mu_);
    list_cache_.clear();
}

std::optional<DirEntry> Session::cached_child(std::string_view drive_path) const
{
    std::string canon;
    DriveStatus st = DriveStatus::Ok;
    if (!normalize_drive_path(drive_path, canon, st))
        return std::nullopt;
    const auto parent = parent_path(canon);
    const auto leaf = leaf_name(canon);
    if (leaf.empty())
        return std::nullopt;

    std::lock_guard lock(mu_);
    prune_list_cache_locked();
    const auto it = list_cache_.find(parent);
    if (it == list_cache_.end())
        return std::nullopt;
    for (const auto& e : it->second.entries) {
        if (ascii_iequal(e.name, leaf)) {
            // Sliding TTL so a long copy keeps the parent listing warm.
            it->second.at = std::chrono::steady_clock::now();
            return e;
        }
    }
    return std::nullopt;
}

void Session::reset_generation()
{
    std::lock_guard lock(mu_);
    ++connection_generation_;
    handles_.clear();
    list_cache_.clear();
}

namespace {

bool access_equal(const MountAccess& a, const MountAccess& b)
{
    return a.list == b.list && a.read == b.read && a.create == b.create && a.overwrite == b.overwrite
        && a.remove == b.remove && a.rename == b.rename && a.set_metadata == b.set_metadata;
}

bool mount_same_target(const MountEntry& a, const MountEntry& b)
{
    return mount_id_equal(a.id, b.id) && a.uri_prefix == b.uri_prefix && a.folder_kind == b.folder_kind;
}

} // namespace

Session::CatalogApplyResult Session::apply_catalog(std::vector<MountEntry> next)
{
    CatalogApplyResult out;
    const auto previous = registry_.list();

    std::vector<MountEntry> merged;
    merged.reserve(next.size());
    for (auto& incoming : next) {
        if (!incoming.folder_kind)
            continue;
        std::optional<MountEntry> old;
        for (const auto& p : previous) {
            if (mount_id_equal(p.id, incoming.id)) {
                old = p;
                break;
            }
        }
        if (!old) {
            if (incoming.access.grant_epoch == 0)
                incoming.access.grant_epoch = 1;
            out.changed_mounts.push_back(incoming.id);
            if (!incoming.id.peer_id.empty())
                out.invalidated_peers.push_back(incoming.id.peer_id);
            merged.push_back(std::move(incoming));
            continue;
        }
        if (mount_same_target(*old, incoming) && access_equal(old->access, incoming.access)) {
            // Same folder + grants — keep epoch so open handles survive Places rewrite.
            incoming.access.grant_epoch = old->access.grant_epoch;
            incoming.availability = incoming.availability == MountAvailability::Unknown
                ? old->availability
                : incoming.availability;
            merged.push_back(std::move(incoming));
            continue;
        }
        // Redirected URI or access change — bump epoch; handles see AccessDenied.
        incoming.access.grant_epoch = old->access.grant_epoch + 1;
        out.changed_mounts.push_back(incoming.id);
        if (!incoming.id.peer_id.empty())
            out.invalidated_peers.push_back(incoming.id.peer_id);
        merged.push_back(std::move(incoming));
    }

    for (const auto& p : previous) {
        bool still = false;
        for (const auto& m : merged) {
            if (mount_id_equal(m.id, p.id)) {
                still = true;
                break;
            }
        }
        if (!still) {
            out.changed_mounts.push_back(p.id);
            if (!p.id.peer_id.empty())
                out.invalidated_peers.push_back(p.id.peer_id);
        }
    }

    std::sort(out.invalidated_peers.begin(), out.invalidated_peers.end());
    out.invalidated_peers.erase(
        std::unique(out.invalidated_peers.begin(), out.invalidated_peers.end()),
        out.invalidated_peers.end());

    registry_.replace_all(std::move(merged));

    // Drop list cache for changed mounts / all if anything removed.
    {
        std::lock_guard lock(mu_);
        if (!out.changed_mounts.empty())
            list_cache_.clear();
    }
    out.dropped_handles = invalidate_stale_handles();
    return out;
}

SessionListResult Session::list(std::string_view drive_path) const
{
    SessionListResult out;
    const auto resolved = namespace_.resolve(drive_path);
    if (!resolved.ok) {
        out.status = resolved.status;
        return out;
    }

    // Synthetic roots / peer dirs stay registry-local (no network).
    if (resolved.is_synthetic || resolved.uri.empty()) {
        out.entries = namespace_.list(drive_path);
        out.status = DriveStatus::Ok;
        remember_list(drive_path, out.entries);
        return out;
    }

    const auto entry = registry_.find(resolved.mount);
    if (!entry) {
        out.status = DriveStatus::NotFound;
        return out;
    }
    if (entry->availability == MountAvailability::Offline) {
        out.status = DriveStatus::NotConnected;
        return out;
    }
    if (!entry->access.list) {
        out.status = DriveStatus::AccessDenied;
        return out;
    }

    // Serve a warm directory list from the short-TTL cache — Explorer/PS
    // re-list the same folder repeatedly; avoid re-dialing the phone.
    {
        std::string canon;
        DriveStatus nst = DriveStatus::Ok;
        if (normalize_drive_path(drive_path, canon, nst)) {
            std::lock_guard lock(mu_);
            prune_list_cache_locked();
            const auto it = list_cache_.find(canon);
            if (it != list_cache_.end()) {
                out.entries = it->second.entries;
                out.status = DriveStatus::Ok;
                return out;
            }
        }
    }
    if (!content_) {
        out.status = DriveStatus::Ok;
        out.entries.clear();
        remember_list(drive_path, out.entries);
        return out;
    }
    auto listed = content_->list(resolved.uri);
    out.status = listed.status;
    out.entries = std::move(listed.entries);
    if (out.status == DriveStatus::Ok)
        remember_list(drive_path, out.entries);
    return out;
}

ContentStat Session::stat(std::string_view drive_path) const
{
    ContentStat out;
    const auto resolved = namespace_.resolve(drive_path);
    if (!resolved.ok) {
        out.status = resolved.status;
        return out;
    }
    if (resolved.is_synthetic || resolved.uri.empty()) {
        out.ok = true;
        out.exists = true;
        out.is_dir = true;
        out.status = DriveStatus::Ok;
        return out;
    }
    const auto entry = registry_.find(resolved.mount);
    if (!entry) {
        out.status = DriveStatus::NotFound;
        return out;
    }
    if (entry->availability == MountAvailability::Offline && !resolved.rel.empty()) {
        out.status = DriveStatus::NotConnected;
        return out;
    }
    if (resolved.rel.empty()) {
        out.ok = true;
        out.exists = true;
        out.is_dir = true;
        out.status = DriveStatus::Ok;
        return out;
    }
    if (const auto cached = cached_child(drive_path)) {
        out.ok = true;
        out.exists = true;
        out.is_dir = cached->is_dir;
        if (cached->size) {
            out.size = *cached->size;
            out.size_known = true;
        }
        out.mtime_ms = cached->mtime_ms;
        out.status = DriveStatus::Ok;
        return out;
    }
    if (!content_) {
        out.status = DriveStatus::NotFound;
        return out;
    }
    return content_->stat(resolved.uri);
}

ContentRead Session::read(std::string_view drive_path, std::uint64_t offset,
                          std::uint64_t length) const
{
    ContentRead out;
    const auto resolved = namespace_.resolve(drive_path);
    if (!resolved.ok) {
        out.status = resolved.status;
        return out;
    }
    if (resolved.is_synthetic || resolved.rel.empty()) {
        out.status = DriveStatus::NotSupported;
        return out;
    }
    const auto entry = registry_.find(resolved.mount);
    if (!entry) {
        out.status = DriveStatus::NotFound;
        return out;
    }
    if (entry->availability == MountAvailability::Offline) {
        out.status = DriveStatus::NotConnected;
        return out;
    }
    if (!entry->access.read) {
        out.status = DriveStatus::AccessDenied;
        return out;
    }
    if (!content_) {
        out.status = DriveStatus::NotFound;
        return out;
    }
    ContentReadHints hints;
    if (const auto cached = cached_child(drive_path)) {
        if (cached->size)
            hints.known_size = *cached->size;
        hints.known_mtime_ms = cached->mtime_ms;
    }
    return content_->read(resolved.uri, offset, length, hints);
}

void Session::bump_handles_size_locked(std::string_view drive_path, std::uint64_t size)
{
    for (auto& [_, h] : handles_) {
        if (h.drive_path == drive_path && !h.is_dir) {
            h.size = size;
            h.size_known = true;
        }
    }
}

bool Session::any_mount_writable() const
{
    for (const auto& e : registry_.list()) {
        if (e.access.create || e.access.overwrite || e.access.remove || e.access.rename)
            return true;
    }
    return false;
}

DriveStatus Session::open_resolved(const ResolvedPath& resolved, bool is_dir,
                                   std::optional<std::uint64_t> size,
                                   std::optional<std::int64_t> mtime_ms,
                                   std::string_view drive_path, bool want_write, HandleId& out)
{
    out = 0;
    std::uint64_t grant = 0;
    bool readable = true;
    bool writable = false;
    if (!resolved.is_synthetic && !resolved.uri.empty()) {
        const auto entry = registry_.find(resolved.mount);
        if (!entry)
            return DriveStatus::NotFound;
        if (entry->availability == MountAvailability::Offline && !resolved.rel.empty())
            return DriveStatus::NotConnected;
        if (!is_dir && !entry->access.read)
            return DriveStatus::AccessDenied;
        if (is_dir && !entry->access.read && !entry->access.list && !resolved.rel.empty())
            return DriveStatus::AccessDenied;
        if (want_write) {
            // File content writes need create/overwrite. Parent-dir WRITE_DATA
            // (create/rename/delete children) needs any mutate grant.
            const bool can_mutate = entry->access.overwrite || entry->access.create
                || entry->access.remove || entry->access.rename;
            if (!can_mutate)
                return DriveStatus::AccessDenied;
            writable = !is_dir && (entry->access.overwrite || entry->access.create);
        }
        grant = entry->access.grant_epoch;
        readable = entry->access.read || (is_dir && entry->access.list);
    } else if (want_write) {
        return DriveStatus::AccessDenied;
    }

    std::string canon;
    DriveStatus st = DriveStatus::Ok;
    if (!normalize_drive_path(drive_path, canon, st))
        return st;

    std::lock_guard lock(mu_);
    DriveFileHandle h;
    h.id = next_id_++;
    h.mount = resolved.mount;
    h.drive_path = std::move(canon);
    h.uri = resolved.uri;
    h.rel = resolved.rel;
    h.authorization_epoch = grant;
    h.connection_generation = connection_generation_;
    h.readable = readable;
    h.writable = writable;
    h.is_dir = is_dir;
    if (size) {
        h.size = *size;
        h.size_known = true;
    }
    h.mtime_ms = mtime_ms;
    out = h.id;
    handles_.emplace(h.id, h);
    return DriveStatus::Ok;
}

DriveStatus Session::open(std::string_view drive_path, bool want_write, HandleId& out)
{
    out = 0;

    if (const auto cached = cached_child(drive_path))
        return open_cached(drive_path, *cached, out, want_write);

    const auto resolved = namespace_.resolve(drive_path);
    if (!resolved.ok)
        return resolved.status;

    if (resolved.is_synthetic || resolved.uri.empty())
        return open_resolved(resolved, true, std::nullopt, std::nullopt, drive_path, want_write, out);

    const auto entry = registry_.find(resolved.mount);
    if (!entry)
        return DriveStatus::NotFound;
    if (entry->availability == MountAvailability::Offline && !resolved.rel.empty())
        return DriveStatus::NotConnected;
    if (!entry->access.read && !resolved.rel.empty())
        return DriveStatus::AccessDenied;

    if (resolved.rel.empty())
        return open_resolved(resolved, true, std::nullopt, std::nullopt, drive_path, want_write, out);
    if (!content_)
        return DriveStatus::NotFound;
    const auto st = content_->stat(resolved.uri);
    if (st.status == DriveStatus::NotConnected)
        return DriveStatus::NotConnected;
    if (!st.ok || !st.exists)
        return DriveStatus::NotFound;
    std::optional<std::uint64_t> size;
    if (!st.is_dir && st.size_known)
        size = st.size;
    return open_resolved(resolved, st.is_dir, size, st.mtime_ms, drive_path, want_write, out);
}

DriveStatus Session::open_cached(std::string_view drive_path, const DirEntry& listed, HandleId& out,
                                 bool want_write)
{
    out = 0;
    const auto resolved = namespace_.resolve(drive_path);
    if (!resolved.ok)
        return resolved.status;
    if (resolved.is_synthetic || resolved.uri.empty())
        return open_resolved(resolved, true, std::nullopt, std::nullopt, drive_path, want_write, out);

    const auto entry = registry_.find(resolved.mount);
    if (!entry)
        return DriveStatus::NotFound;
    if (entry->availability == MountAvailability::Offline && !resolved.rel.empty())
        return DriveStatus::NotConnected;
    // Cached open must still honor grants — list-only mounts cannot open files.
    if (!listed.is_dir && !entry->access.read)
        return DriveStatus::AccessDenied;
    if (listed.is_dir && !entry->access.list && !entry->access.read)
        return DriveStatus::AccessDenied;

    std::optional<std::uint64_t> size;
    if (!listed.is_dir && listed.size)
        size = *listed.size;
    return open_resolved(resolved, listed.is_dir || resolved.rel.empty(), size, listed.mtime_ms,
                         drive_path, want_write, out);
}

ContentRead Session::read_handle(HandleId id, std::uint64_t offset, std::uint64_t length) const
{
    ContentRead out;
    std::string uri;
    std::uint64_t grant = 0;
    MountId mount{};
    ContentReadHints hints;
    {
        std::lock_guard lock(mu_);
        const auto it = handles_.find(id);
        if (it == handles_.end()) {
            out.status = DriveStatus::NotFound;
            return out;
        }
        if (it->second.is_dir) {
            out.status = DriveStatus::NotSupported;
            return out;
        }
        if (!it->second.readable) {
            out.status = DriveStatus::AccessDenied;
            return out;
        }
        uri = it->second.uri;
        grant = it->second.authorization_epoch;
        mount = it->second.mount;
        if (it->second.size_known) {
            hints.known_size = it->second.size;
            if (offset >= it->second.size) {
                out.status = DriveStatus::Ok;
                return out; // empty = EOF at/past end
            }
        }
        hints.known_mtime_ms = it->second.mtime_ms;
    }

    const auto entry = registry_.find(mount);
    if (!entry) {
        out.status = DriveStatus::NotFound;
        return out;
    }
    if (entry->access.grant_epoch != grant || !entry->access.read) {
        out.status = DriveStatus::AccessDenied;
        return out;
    }
    if (entry->availability == MountAvailability::Offline) {
        out.status = DriveStatus::NotConnected;
        return out;
    }
    if (!content_ || uri.empty()) {
        out.status = DriveStatus::NotFound;
        return out;
    }
    return content_->read(uri, offset, length, hints);
}

ContentStat Session::stat_handle(HandleId id) const
{
    ContentStat out;
    std::lock_guard lock(mu_);
    const auto it = handles_.find(id);
    if (it == handles_.end()) {
        out.status = DriveStatus::NotFound;
        return out;
    }
    out.ok = true;
    out.exists = true;
    out.is_dir = it->second.is_dir;
    if (it->second.size_known) {
        out.size = it->second.size;
        out.size_known = true;
    }
    out.mtime_ms = it->second.mtime_ms;
    out.status = DriveStatus::Ok;
    return out;
}

SessionListResult Session::list_handle(HandleId id)
{
    SessionListResult out;
    std::string drive_path;
    {
        std::lock_guard lock(mu_);
        const auto it = handles_.find(id);
        if (it == handles_.end()) {
            out.status = DriveStatus::NotFound;
            return out;
        }
        if (!it->second.is_dir) {
            out.status = DriveStatus::NotSupported;
            return out;
        }
        if (it->second.dir_snapshot) {
            out.entries = *it->second.dir_snapshot;
            out.status = DriveStatus::Ok;
            return out;
        }
        drive_path = it->second.drive_path;
    }

    out = list(drive_path);
    if (out.status != DriveStatus::Ok)
        return out;

    std::lock_guard lock(mu_);
    const auto it = handles_.find(id);
    if (it == handles_.end())
        return out;
    it->second.dir_snapshot = std::make_shared<std::vector<DirEntry>>(out.entries);
    return out;
}

DriveStatus Session::close(HandleId id)
{
    std::lock_guard lock(mu_);
    return handles_.erase(id) ? DriveStatus::Ok : DriveStatus::NotFound;
}

std::optional<DriveFileHandle> Session::get(HandleId id) const
{
    std::lock_guard lock(mu_);
    const auto it = handles_.find(id);
    if (it == handles_.end())
        return std::nullopt;
    return it->second;
}

std::size_t Session::invalidate_stale_handles()
{
    std::lock_guard lock(mu_);
    std::size_t n = 0;
    for (auto it = handles_.begin(); it != handles_.end();) {
        bool drop = false;
        if (it->second.connection_generation != connection_generation_) {
            drop = true;
        } else if (!it->second.mount.mount.empty() || it->second.mount.root == RootKind::Tanit) {
            const auto entry = registry_.find(it->second.mount);
            if (!entry) {
                drop = true;
            } else if (entry->access.grant_epoch != it->second.authorization_epoch) {
                drop = true;
            } else if (!entry->access.read && !entry->access.list) {
                drop = true;
            }
        }
        if (drop) {
            it = handles_.erase(it);
            ++n;
        } else {
            ++it;
        }
    }
    return n;
}

std::vector<HandleId> Session::open_handles() const
{
    std::lock_guard lock(mu_);
    std::vector<HandleId> out;
    out.reserve(handles_.size());
    for (const auto& [id, _] : handles_)
        out.push_back(id);
    return out;
}

namespace {

ContentOp session_fail(DriveStatus status, std::string detail = {})
{
    ContentOp op;
    op.status = status;
    op.detail = std::move(detail);
    return op;
}

ContentOp gate_mutate(Session& session, std::string_view drive_path, bool need_create,
                      bool need_overwrite, bool need_remove, bool need_rename, ResolvedPath& resolved)
{
    resolved = session.names().resolve(drive_path);
    if (!resolved.ok)
        return session_fail(resolved.status);
    if (resolved.is_synthetic || resolved.uri.empty())
        return session_fail(DriveStatus::AccessDenied, "synthetic");
    const auto entry = session.registry().find(resolved.mount);
    if (!entry)
        return session_fail(DriveStatus::NotFound);
    if (entry->availability == MountAvailability::Offline)
        return session_fail(DriveStatus::NotConnected);
    if (need_create && !entry->access.create)
        return session_fail(DriveStatus::AccessDenied, "create");
    if (need_overwrite && !entry->access.overwrite)
        return session_fail(DriveStatus::AccessDenied, "overwrite");
    if (need_remove && !entry->access.remove)
        return session_fail(DriveStatus::AccessDenied, "remove");
    if (need_rename && !entry->access.rename)
        return session_fail(DriveStatus::AccessDenied, "rename");
    return session_fail(DriveStatus::Ok);
}

} // namespace

ContentOp Session::create_file(std::string_view drive_path, bool exclusive)
{
    ResolvedPath resolved;
    auto gate = gate_mutate(*this, drive_path, true, false, false, false, resolved);
    if (gate.status != DriveStatus::Ok)
        return gate;
    if (!content_)
        return session_fail(DriveStatus::NotFound);
    auto op = content_->create_file(resolved.uri, exclusive);
    if (op.status == DriveStatus::Ok)
        clear_list_cache();
    return op;
}

ContentOp Session::write_path(std::string_view drive_path, std::uint64_t offset, const void* data,
                              std::size_t n)
{
    ResolvedPath resolved;
    // Create-or-overwrite: allow if either grant is present.
    resolved = namespace_.resolve(drive_path);
    if (!resolved.ok)
        return session_fail(resolved.status);
    if (resolved.is_synthetic || resolved.uri.empty())
        return session_fail(DriveStatus::AccessDenied, "synthetic");
    const auto entry = registry_.find(resolved.mount);
    if (!entry)
        return session_fail(DriveStatus::NotFound);
    if (entry->availability == MountAvailability::Offline)
        return session_fail(DriveStatus::NotConnected);
    if (!entry->access.overwrite && !entry->access.create)
        return session_fail(DriveStatus::AccessDenied, "write");
    if (!content_)
        return session_fail(DriveStatus::NotFound);
    auto op = content_->write(resolved.uri, offset, data, n);
    if (op.status == DriveStatus::Ok) {
        std::string canon;
        DriveStatus st = DriveStatus::Ok;
        if (normalize_drive_path(drive_path, canon, st)) {
            const auto end = offset + n;
            std::lock_guard lock(mu_);
            for (auto& [_, h] : handles_) {
                if (h.drive_path == canon && !h.is_dir) {
                    if (!h.size_known || end > h.size)
                        h.size = end;
                    h.size_known = true;
                }
            }
        }
    }
    return op;
}

ContentOp Session::set_size(std::string_view drive_path, std::uint64_t size)
{
    ResolvedPath resolved;
    auto gate = gate_mutate(*this, drive_path, false, true, false, false, resolved);
    if (gate.status != DriveStatus::Ok) {
        // Empty create + truncate: allow create grant alone.
        if (gate.status == DriveStatus::AccessDenied && gate.detail == "overwrite") {
            gate = gate_mutate(*this, drive_path, true, false, false, false, resolved);
            if (gate.status != DriveStatus::Ok)
                return gate;
        } else {
            return gate;
        }
    }
    if (!content_)
        return session_fail(DriveStatus::NotFound);
    auto op = content_->set_size(resolved.uri, size);
    if (op.status == DriveStatus::Ok) {
        std::string canon;
        DriveStatus st = DriveStatus::Ok;
        if (normalize_drive_path(drive_path, canon, st)) {
            std::lock_guard lock(mu_);
            bump_handles_size_locked(canon, size);
        }
    }
    return op;
}

ContentOp Session::flush(std::string_view drive_path)
{
    ResolvedPath resolved;
    resolved = namespace_.resolve(drive_path);
    if (!resolved.ok)
        return session_fail(resolved.status);
    if (resolved.is_synthetic || resolved.uri.empty())
        return session_fail(DriveStatus::AccessDenied, "synthetic");
    const auto entry = registry_.find(resolved.mount);
    if (!entry)
        return session_fail(DriveStatus::NotFound);
    if (entry->availability == MountAvailability::Offline)
        return session_fail(DriveStatus::NotConnected);
    if (!entry->access.overwrite && !entry->access.create)
        return session_fail(DriveStatus::AccessDenied, "flush");
    if (!content_)
        return session_fail(DriveStatus::NotFound);
    auto op = content_->flush(resolved.uri);
    if (op.status == DriveStatus::Ok)
        clear_list_cache();
    return op;
}

ContentOp Session::write_handle(HandleId id, std::uint64_t offset, const void* data, std::size_t n)
{
    std::string path;
    {
        std::lock_guard lock(mu_);
        const auto it = handles_.find(id);
        if (it == handles_.end())
            return session_fail(DriveStatus::NotFound, "handle");
        if (!it->second.writable)
            return session_fail(DriveStatus::AccessDenied, "handle");
        path = it->second.drive_path;
    }
    return write_path(path, offset, data, n);
}

ContentOp Session::set_size_handle(HandleId id, std::uint64_t size)
{
    std::string path;
    {
        std::lock_guard lock(mu_);
        const auto it = handles_.find(id);
        if (it == handles_.end())
            return session_fail(DriveStatus::NotFound, "handle");
        if (!it->second.writable)
            return session_fail(DriveStatus::AccessDenied, "handle");
        path = it->second.drive_path;
    }
    return set_size(path, size);
}

ContentOp Session::flush_handle(HandleId id)
{
    std::string path;
    {
        std::lock_guard lock(mu_);
        const auto it = handles_.find(id);
        if (it == handles_.end())
            return session_fail(DriveStatus::NotFound, "handle");
        if (!it->second.writable)
            return session_fail(DriveStatus::AccessDenied, "handle");
        path = it->second.drive_path;
    }
    return flush(path);
}

ContentOp Session::remove_path(std::string_view drive_path)
{
    ResolvedPath resolved;
    auto gate = gate_mutate(*this, drive_path, false, false, true, false, resolved);
    if (gate.status != DriveStatus::Ok)
        return gate;
    if (!content_)
        return session_fail(DriveStatus::NotFound);
    auto op = content_->remove(resolved.uri);
    if (op.status == DriveStatus::Ok)
        clear_list_cache();
    return op;
}

ContentOp Session::rename_path(std::string_view from, std::string_view to, bool replace)
{
    ResolvedPath src;
    ResolvedPath dst;
    auto gate = gate_mutate(*this, from, false, false, false, true, src);
    if (gate.status != DriveStatus::Ok)
        return gate;
    dst = namespace_.resolve(to);
    if (!dst.ok)
        return session_fail(dst.status);
    if (dst.is_synthetic || dst.uri.empty())
        return session_fail(DriveStatus::AccessDenied, "synthetic");
    if (src.mount.root != dst.mount.root || src.mount.peer_id != dst.mount.peer_id
        || src.mount.mount != dst.mount.mount)
        return session_fail(DriveStatus::NotSameDevice);
    const auto entry = registry_.find(dst.mount);
    if (!entry)
        return session_fail(DriveStatus::NotFound);
    if (replace && !entry->access.overwrite && !entry->access.remove)
        return session_fail(DriveStatus::AccessDenied, "replace");
    if (!content_)
        return session_fail(DriveStatus::NotFound);
    auto op = content_->rename(src.uri, dst.uri, replace);
    if (op.status == DriveStatus::Ok) {
        std::string from_canon;
        std::string to_canon;
        DriveStatus st = DriveStatus::Ok;
        if (normalize_drive_path(from, from_canon, st) && normalize_drive_path(to, to_canon, st)) {
            std::lock_guard lock(mu_);
            for (auto& [_, h] : handles_) {
                if (h.drive_path == from_canon) {
                    h.drive_path = to_canon;
                    h.uri = dst.uri;
                    h.rel = dst.rel;
                }
            }
        }
        clear_list_cache();
    }
    return op;
}

} // namespace pm::vfs::drive
