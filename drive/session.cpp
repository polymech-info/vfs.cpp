#include "pm/vfs/drive/session.hpp"

#include "string/string_utils.hpp"

#include <algorithm>
#include <limits>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace pm::vfs::drive {
namespace {

using media::strutil::ascii_fold;
using media::strutil::equals_ascii_ci;

/// Offline and Suspect both fail-fast for remote I/O. Suspect means a dial is
/// already scheduled; Offline means dials failed or the peer is known down.
[[nodiscard]] bool transport_down(MountAvailability a) noexcept
{
    return a == MountAvailability::Offline || a == MountAvailability::Suspect;
}

std::string ascii_lower(std::string_view s)
{
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s)
        out.push_back(static_cast<char>(ascii_fold(c)));
    return out;
}

/// Directory-entry fold. Windows uses invariant uppercase so it matches
/// CompareStringOrdinal(ignore-case). Catalog ids stay on ascii_fold.
std::string filename_fold_key(std::string_view name)
{
    bool ascii = true;
    for (unsigned char c : name) {
        if (c >= 0x80) {
            ascii = false;
            break;
        }
    }
    if (ascii)
        return ascii_lower(name);
#if defined(_WIN32)
    const int wide_n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(),
                                            static_cast<int>(name.size()), nullptr, 0);
    if (wide_n <= 0)
        return ascii_lower(name);
    std::wstring wide(static_cast<std::size_t>(wide_n), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(),
                            static_cast<int>(name.size()), wide.data(), wide_n) <= 0)
        return ascii_lower(name);
    const int upper_n = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, wide.data(), wide_n,
                                       nullptr, 0, nullptr, nullptr, 0);
    if (upper_n <= 0)
        return ascii_lower(name);
    std::wstring upper(static_cast<std::size_t>(upper_n), L'\0');
    if (LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, wide.data(), wide_n, upper.data(),
                      upper_n, nullptr, nullptr, 0) <= 0)
        return ascii_lower(name);
    const int utf8_n = WideCharToMultiByte(CP_UTF8, 0, upper.data(), upper_n, nullptr, 0, nullptr,
                                            nullptr);
    if (utf8_n <= 0)
        return ascii_lower(name);
    std::string out(static_cast<std::size_t>(utf8_n), '\0');
    if (WideCharToMultiByte(CP_UTF8, 0, upper.data(), upper_n, out.data(), utf8_n, nullptr,
                            nullptr) <= 0)
        return ascii_lower(name);
    return out;
#else
    return ascii_lower(name);
#endif
}

std::string path_fold_key(std::string_view canon)
{
    std::string out;
    std::size_t i = 0;
    while (i <= canon.size()) {
        const auto slash = canon.find('/', i);
        const auto n = slash == std::string_view::npos ? canon.size() - i : slash - i;
        const auto part = canon.substr(i, n);
        if (!out.empty())
            out.push_back('/');
        out += filename_fold_key(part);
        if (slash == std::string_view::npos)
            break;
        i = slash + 1;
    }
    return out;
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

bool path_is_under(std::string_view path, std::string_view prefix)
{
    if (path == prefix)
        return true;
    if (path.size() <= prefix.size())
        return false;
    return path.starts_with(prefix) && path[prefix.size()] == '/';
}

ContentOp session_fail(DriveStatus status, std::string detail = {})
{
    ContentOp op;
    op.status = status;
    op.detail = std::move(detail);
    return op;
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

void Session::prune_idle_cache_locked() const
{
    const auto now = std::chrono::steady_clock::now();
    for (auto it = list_cache_.begin(); it != list_cache_.end();) {
        if (now - it->second.last_access > k_list_idle_ttl)
            it = list_cache_.erase(it);
        else
            ++it;
    }
}

void Session::reindex_cache_locked(CachedDir& cached) const
{
    cached.by_name.clear();
    if (!cached.snapshot)
        return;
    cached.by_name.reserve(cached.snapshot->size());
    for (std::size_t i = 0; i < cached.snapshot->size(); ++i)
        cached.by_name.emplace(filename_fold_key((*cached.snapshot)[i].name), i);
}

void Session::erase_listing_locked(std::string_view canon) const
{
    const auto key = path_fold_key(canon);
    const std::string prefix = key.empty() ? std::string() : key + "/";
    bool erased = false;
    for (auto it = list_cache_.begin(); it != list_cache_.end();) {
        const bool self = it->first == key;
        const bool nested = !prefix.empty() && it->first.starts_with(prefix);
        if (self || nested) {
            erased = true;
            it = list_cache_.erase(it);
        } else {
            ++it;
        }
    }
    if (erased)
        ++list_epoch_;
}

void Session::invalidate_path_cache_locked(std::string_view drive_path) const
{
    std::string canon;
    DriveStatus st = DriveStatus::Ok;
    if (!normalize_drive_path(drive_path, canon, st))
        canon = std::string(drive_path);
    erase_listing_locked(canon);
    const auto parent_key = path_fold_key(parent_path(canon));
    if (list_cache_.erase(parent_key))
        ++list_epoch_;
}

void Session::note_file_size_locked(std::string_view canon, std::uint64_t size, bool exact) const
{
    erase_listing_locked(canon);
    const auto leaf = leaf_name(canon);
    if (leaf.empty())
        return;
    const auto it = list_cache_.find(path_fold_key(parent_path(canon)));
    if (it == list_cache_.end() || !it->second.snapshot)
        return;
    const auto key = filename_fold_key(leaf);
    DirMetaDelta delta;
    delta.kind = it->second.by_name.count(key) || it->second.deltas.count(key)
        ? DirMetaDelta::Kind::Size
        : DirMetaDelta::Kind::File;
    delta.size = size;
    delta.exact = exact;
    delta.name = std::string(leaf);
    if (!exact) {
        if (const auto dit = it->second.deltas.find(key); dit != it->second.deltas.end()
            && dit->second.size && *dit->second.size > size) {
            delta.size = *dit->second.size;
        } else if (const auto hit = it->second.by_name.find(key);
                   hit != it->second.by_name.end() && hit->second < it->second.snapshot->size()) {
            const auto& base = (*it->second.snapshot)[hit->second];
            if (base.size && *base.size > size)
                delta.size = *base.size;
        }
    }
    it->second.deltas[key] = std::move(delta);
    ++it->second.content_revision;
    ++list_epoch_;
}

void Session::note_directory_locked(std::string_view canon) const
{
    erase_listing_locked(canon);
    const auto leaf = leaf_name(canon);
    if (leaf.empty())
        return;
    const auto it = list_cache_.find(path_fold_key(parent_path(canon)));
    if (it == list_cache_.end() || !it->second.snapshot)
        return;
    const auto key = filename_fold_key(leaf);
    DirMetaDelta delta;
    delta.kind = DirMetaDelta::Kind::Dir;
    delta.name = std::string(leaf);
    it->second.deltas[key] = std::move(delta);
    ++it->second.content_revision;
    ++list_epoch_;
}

void Session::drop_child_locked(std::string_view canon) const
{
    erase_listing_locked(canon);
    const auto leaf = leaf_name(canon);
    if (leaf.empty())
        return;
    const auto it = list_cache_.find(path_fold_key(parent_path(canon)));
    if (it == list_cache_.end() || !it->second.snapshot)
        return;
    const auto key = filename_fold_key(leaf);
    DirMetaDelta delta;
    delta.kind = DirMetaDelta::Kind::Removed;
    it->second.deltas[key] = std::move(delta);
    ++it->second.content_revision;
    ++list_epoch_;
}

void Session::move_child_locked(std::string_view from_canon, std::string_view to_canon) const
{
    std::optional<DirEntry> moved;
    const auto from_leaf = leaf_name(from_canon);
    if (!from_leaf.empty()) {
        const auto it = list_cache_.find(path_fold_key(parent_path(from_canon)));
        if (it != list_cache_.end() && it->second.snapshot) {
            const auto key = filename_fold_key(from_leaf);
            std::vector<DirEntry> next;
            next.reserve(it->second.snapshot->size());
            for (const auto& entry : *it->second.snapshot) {
                if (filename_fold_key(entry.name) == key)
                    moved = entry;
                else
                    next.push_back(entry);
            }
            it->second.snapshot = std::make_shared<const std::vector<DirEntry>>(std::move(next));
            reindex_cache_locked(it->second);
        }
    }

    const auto from_key = path_fold_key(from_canon);
    const auto to_key = path_fold_key(to_canon);
    const std::string prefix = from_key.empty() ? std::string() : from_key + "/";
    std::vector<std::pair<std::string, CachedDir>> relocated;
    for (auto it = list_cache_.begin(); it != list_cache_.end();) {
        const bool self = it->first == from_key;
        const bool nested = !prefix.empty() && it->first.starts_with(prefix);
        if (!self && !nested) {
            ++it;
            continue;
        }
        const auto rest = it->first.substr(from_key.size());
        relocated.emplace_back(to_key + std::string(rest), std::move(it->second));
        it = list_cache_.erase(it);
    }
    for (auto& item : relocated)
        list_cache_[std::move(item.first)] = std::move(item.second);

    const auto dest_parent = path_fold_key(parent_path(to_canon));
    if (!moved) {
        list_cache_.erase(dest_parent);
        return;
    }
    moved->name = leaf_name(to_canon);
    const auto it = list_cache_.find(dest_parent);
    if (it == list_cache_.end() || !it->second.snapshot)
        return;
    std::vector<DirEntry> next(*it->second.snapshot);
    const auto key = filename_fold_key(moved->name);
    bool replaced = false;
    for (auto& entry : next) {
        if (filename_fold_key(entry.name) == key) {
            entry = *moved;
            replaced = true;
            break;
        }
    }
    if (!replaced)
        next.push_back(*moved);
    it->second.snapshot = std::make_shared<const std::vector<DirEntry>>(std::move(next));
    reindex_cache_locked(it->second);
}

void Session::note_pending_create_locked(std::string drive_path, PendingCreate pending)
{
    pending_creates_[std::move(drive_path)] = std::move(pending);
}

void Session::remember_list(std::string_view drive_path, std::vector<DirEntry> entries) const
{
    auto snap = std::make_shared<const std::vector<DirEntry>>(std::move(entries));
    remember_list(drive_path, std::move(snap), 0);
}

void Session::remember_list(std::string_view drive_path,
                            std::shared_ptr<const std::vector<DirEntry>> snapshot,
                            std::uint64_t authorization_epoch) const
{
    std::string canon;
    DriveStatus st = DriveStatus::Ok;
    if (!normalize_drive_path(drive_path, canon, st) || !snapshot)
        return;
    CachedDir cached;
    cached.snapshot = std::move(snapshot);
    cached.authorization_epoch = authorization_epoch;
    cached.complete = true;
    const auto now = std::chrono::steady_clock::now();
    cached.fetched_at = now;
    cached.last_access = now;
    std::lock_guard lock(mu_);
    prune_idle_cache_locked();
    auto& slot = list_cache_[path_fold_key(canon)];
    slot = std::move(cached);
    reindex_cache_locked(slot);
}

void Session::clear_list_cache() const
{
    std::lock_guard lock(mu_);
    list_cache_.clear();
    list_inflight_.clear();
}

std::size_t Session::list_flights() const
{
    std::lock_guard lock(mu_);
    return list_inflight_.size();
}

std::string Session::spelled_path(std::string_view drive_path) const
{
    std::string normalized;
    DriveStatus status = DriveStatus::Ok;
    if (!normalize_filesystem_path(drive_path, normalized, status) || normalized.empty())
        return {};
    std::string spelled;
    std::size_t i = 0;
    while (i < normalized.size()) {
        const auto slash = normalized.find('/', i);
        const auto part = normalized.substr(
            i, slash == std::string::npos ? std::string::npos : slash - i);
        i = slash == std::string::npos ? normalized.size() : slash + 1;
        if (part.empty())
            return {};
        const std::string probe = spelled.empty() ? std::string(part) : spelled + "/" + std::string(part);
        if (const auto mount = registry_.find_path(probe)) {
            spelled = mount->path;
            continue;
        }
        if (const auto child = cached_child(probe)) {
            spelled = spelled.empty() ? child->name : spelled + "/" + child->name;
            continue;
        }
        spelled = probe;
    }
    return spelled;
}

LookupResult Session::lookup_child(std::string_view drive_path) const
{
    LookupResult out;
    std::string canon;
    DriveStatus st = DriveStatus::Ok;
    if (!normalize_drive_path(drive_path, canon, st))
        return out;
    const auto parent = parent_path(canon);
    const auto leaf = leaf_name(canon);
    if (leaf.empty())
        return out;

    std::lock_guard lock(mu_);
    const auto it = list_cache_.find(path_fold_key(parent));
    if (it == list_cache_.end() || !it->second.snapshot) {
        out.state = LookupState::CacheMiss;
        return out;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - it->second.fetched_at > k_list_fresh_ttl) {
        out.state = LookupState::Expired;
        return out;
    }
    it->second.last_access = now;
    const auto fold = filename_fold_key(leaf);
    if (const auto dit = it->second.deltas.find(fold); dit != it->second.deltas.end()) {
        if (dit->second.kind == DirMetaDelta::Kind::Removed) {
            out.state = it->second.complete ? LookupState::ConfirmedMissing : LookupState::CacheMiss;
            return out;
        }
        DirEntry entry;
        if (const auto hit = it->second.by_name.find(fold);
            hit != it->second.by_name.end() && hit->second < it->second.snapshot->size()) {
            entry = (*it->second.snapshot)[hit->second];
        } else {
            entry.name = dit->second.name.empty() ? std::string(leaf) : dit->second.name;
        }
        if (dit->second.kind == DirMetaDelta::Kind::Dir) {
            entry.is_dir = true;
            entry.size.reset();
        } else {
            entry.is_dir = false;
            if (dit->second.size)
                entry.size = *dit->second.size;
            entry.mtime_ms.reset();
        }
        out.state = LookupState::Found;
        out.entry = std::move(entry);
        return out;
    }
    const auto hit = it->second.by_name.find(fold);
    if (hit != it->second.by_name.end() && hit->second < it->second.snapshot->size()) {
        out.state = LookupState::Found;
        out.entry = (*it->second.snapshot)[hit->second];
        return out;
    }
    out.state = it->second.complete ? LookupState::ConfirmedMissing : LookupState::CacheMiss;
    return out;
}

std::optional<DirEntry> Session::cached_child(std::string_view drive_path) const
{
    const auto looked = lookup_child(drive_path);
    if (looked.state == LookupState::Found)
        return looked.entry;
    return std::nullopt;
}

void Session::reset_generation()
{
    std::lock_guard lock(mu_);
    ++connection_generation_;
    handles_.clear();
    list_cache_.clear();
    list_inflight_.clear();
    pending_creates_.clear();
}

std::optional<MountLease> Session::lease_mount(std::string_view id) const
{
    const auto entry = registry_.find(id);
    if (!entry)
        return std::nullopt;
    MountLease lease;
    lease.id = entry->id;
    lease.uri_prefix = entry->uri_prefix;
    lease.authorization_epoch = entry->access.grant_epoch;
    lease.connection_generation = connection_generation_;
    lease.access = entry->access;
    lease.availability = entry->availability;
    return lease;
}

bool Session::lease_still_valid(const MountLease& lease) const
{
    if (lease.connection_generation != connection_generation_)
        return false;
    const auto entry = registry_.find(lease.id);
    if (!entry)
        return false;
    if (entry->access.grant_epoch != lease.authorization_epoch)
        return false;
    if (entry->uri_prefix != lease.uri_prefix)
        return false;
    return true;
}

Session::CatalogApplyResult Session::apply_catalog(std::vector<MountEntry> next)
{
    CatalogApplyResult out;
    const auto reconciled = registry_.reconcile(std::move(next));
    if (!reconciled.ok) {
        // Previous catalog retained � do not drop handles/caches on a bad Places rewrite.
        return out;
    }
    out.changed_mounts = reconciled.changed_mounts;
    out.invalidated_peers = reconciled.invalidated_peers;
    {
        std::lock_guard lock(mu_);
        if (!out.changed_mounts.empty() || !out.invalidated_peers.empty()) {
            ++list_epoch_;
            list_cache_.clear();
            list_inflight_.clear();
            pending_creates_.clear();
        }
    }
    out.dropped_handles = invalidate_stale_handles();
    if (content_) {
        for (const auto& peer : out.invalidated_peers)
            content_->invalidate_streams(peer);
    }
    return out;
}

namespace {

std::string peer_from_uri_prefix(std::string_view uri_prefix)
{
    constexpr std::string_view kScheme = "vfs://";
    if (uri_prefix.size() <= kScheme.size() || uri_prefix.substr(0, kScheme.size()) != kScheme)
        return {};
    auto rest = uri_prefix.substr(kScheme.size());
    const auto slash = rest.find('/');
    return std::string(slash == std::string_view::npos ? rest : rest.substr(0, slash));
}

void mark_handles_deleted_under(std::unordered_map<HandleId, DriveFileHandle>& handles,
                                std::string_view canon)
{
    for (auto& [_, h] : handles) {
        if (!path_is_under(h.drive_path, canon))
            continue;
        // Keep the handle id alive for WinFsp Close. Clear write so Cleanup/Flush
        // cannot commit a stage against a path that no longer exists as this object.
        h.deleted = true;
        h.writable = false;
        h.write_kind = HandleWriteKind::None;
    }
}

} // namespace

void Session::set_mount_availability(std::string_view mount_id, MountAvailability availability)
{
    if (mount_id.empty())
        return;
    const auto before = registry_.find(mount_id);
    if (!before)
        return;
    const std::string peer = peer_from_uri_prefix(before->uri_prefix);
    const std::string mount_path = before->path;
    if (!registry_.set_availability(mount_id, availability))
        return;
    {
        std::lock_guard lock(mu_);
        // Offline: drop listings so Explorer cannot reuse ConfirmedMissing /
        // Found answers from when the phone was up. Online (reconnect): same �
        // transport may have new folder contents; force a fresh list.
        if (!mount_path.empty()) {
            const auto key = path_fold_key(mount_path);
            list_cache_.erase(key);
            // Children cached under this mount (Downloads/� keys).
            for (auto it = list_cache_.begin(); it != list_cache_.end();) {
                if (it->first == key || it->first.rfind(key + "/", 0) == 0)
                    it = list_cache_.erase(it);
                else
                    ++it;
            }
        }
    }
    if (content_ && !peer.empty())
        content_->invalidate_streams(peer);
}

void Session::set_peer_availability(std::string_view peer, MountAvailability availability)
{
    if (peer.empty())
        return;
    for (const auto& entry : registry_.list()) {
        if (peer_from_uri_prefix(entry.uri_prefix) == peer)
            set_mount_availability(entry.id, availability);
    }
}

SessionListResult Session::list(std::string_view drive_path) const
{
    SessionListResult out;
    const auto resolved = namespace_.resolve(drive_path);
    if (!resolved.ok) {
        out.status = resolved.status;
        return out;
    }

    if (resolved.is_synthetic || resolved.uri.empty()) {
        auto snap = std::make_shared<const std::vector<DirEntry>>(namespace_.list(drive_path));
        out.snapshot = snap;
        out.status = DriveStatus::Ok;
        remember_list(drive_path, std::move(snap), 0);
        return out;
    }

    const auto lease = lease_mount(resolved.mount_id);
    if (!lease) {
        out.status = DriveStatus::NotFound;
        return out;
    }
    if (transport_down(lease->availability)) {
        out.status = DriveStatus::NotConnected;
        return out;
    }
    if (!lease->access.list) {
        out.status = DriveStatus::AccessDenied;
        return out;
    }

    std::string canon;
    DriveStatus nst = DriveStatus::Ok;
    if (!normalize_drive_path(drive_path, canon, nst)) {
        out.status = nst;
        return out;
    }
    const auto key = path_fold_key(canon);

    std::shared_ptr<ListFlight> flight;
    bool leader = false;
    std::uint64_t flight_epoch = 0;
    {
        std::lock_guard lock(mu_);
        const auto it = list_cache_.find(key);
        if (it != list_cache_.end() && it->second.snapshot && it->second.deltas.empty()) {
            const auto now = std::chrono::steady_clock::now();
            if (now - it->second.fetched_at <= k_list_fresh_ttl
                && (it->second.authorization_epoch == 0
                    || it->second.authorization_epoch == lease->authorization_epoch)) {
                it->second.last_access = now;
                out.snapshot = it->second.snapshot;
                out.status = DriveStatus::Ok;
                return out;
            }
        }
        if (!content_) {
            // Do not pretend the folder is empty — callers may treat that as deletion.
            out.status = DriveStatus::NotConnected;
            return out;
        }
        const auto inf = list_inflight_.find(key);
        if (inf != list_inflight_.end()) {
            flight = inf->second;
        } else {
            flight = std::make_shared<ListFlight>();
            flight->authorization_epoch = lease->authorization_epoch;
            flight->connection_generation = connection_generation_;
            flight->content_revision = list_epoch_;
            flight_epoch = list_epoch_;
            list_inflight_.emplace(key, flight);
            leader = true;
        }
    }
    if (!leader) {
        std::unique_lock wait(flight->mu);
        flight->cv.wait(wait, [&] { return flight->done; });
        auto result = flight->result;
        // Waiters must not trust a listing captured under a revoked lease.
        if (!lease_still_valid(*lease) || !lease->access.list) {
            result.status = DriveStatus::AccessDenied;
            result.snapshot.reset();
        }
        return result;
    }

    SessionListResult produced;
    produced.status = DriveStatus::NotConnected;
    try {
        auto listed = content_->list(resolved.uri);
        if (!lease_still_valid(*lease) || !lease->access.list) {
            produced.status = DriveStatus::AccessDenied;
        } else {
            produced.status = listed.status;
            if (produced.status == DriveStatus::Ok) {
                auto snap = std::make_shared<const std::vector<DirEntry>>(std::move(listed.entries));
                produced.snapshot = snap;
                // Publish only when no mutation invalidated listings mid-flight.
                std::lock_guard lock(mu_);
                if (flight_epoch == list_epoch_
                    && flight->authorization_epoch == lease->authorization_epoch
                    && flight->connection_generation == connection_generation_) {
                    CachedDir cached;
                    cached.snapshot = snap;
                    cached.authorization_epoch = lease->authorization_epoch;
                    cached.complete = true;
                    cached.content_revision = list_epoch_;
                    const auto now = std::chrono::steady_clock::now();
                    cached.fetched_at = now;
                    cached.last_access = now;
                    prune_idle_cache_locked();
                    auto& slot = list_cache_[key];
                    slot = std::move(cached);
                    reindex_cache_locked(slot);
                }
            }
        }
    } catch (...) {
        produced.status = DriveStatus::NotConnected;
        produced.snapshot.reset();
    }
    {
        std::lock_guard lock(flight->mu);
        flight->result = produced;
        flight->done = true;
    }
    flight->cv.notify_all();
    {
        std::lock_guard lock(mu_);
        const auto inf = list_inflight_.find(key);
        if (inf != list_inflight_.end() && inf->second == flight)
            list_inflight_.erase(inf);
    }
    return produced;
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
    const auto lease = lease_mount(resolved.mount_id);
    if (!lease) {
        out.status = DriveStatus::NotFound;
        return out;
    }
    if (transport_down(lease->availability) && !resolved.rel.empty()) {
        out.status = DriveStatus::NotConnected;
        return out;
    }
    if (!lease->access.read && !lease->access.list) {
        out.status = DriveStatus::AccessDenied;
        return out;
    }
    if (resolved.rel.empty()) {
        out.ok = true;
        out.exists = true;
        out.is_dir = true;
        out.status = DriveStatus::Ok;
        return out;
    }
    const auto looked = lookup_child(drive_path);
    if (looked.state == LookupState::Found && looked.entry) {
        // A file with no mtime is not a complete observation � the next overwrite
        // needs both. Listings and size patches omit mtime; content stat fills it.
        const bool file_without_mtime = !looked.entry->is_dir && !looked.entry->mtime_ms;
        if (!file_without_mtime) {
            out.ok = true;
            out.exists = true;
            out.is_dir = looked.entry->is_dir;
            if (looked.entry->size) {
                out.size = *looked.entry->size;
                out.size_known = true;
            }
            out.mtime_ms = looked.entry->mtime_ms;
            out.status = DriveStatus::Ok;
            return out;
        }
    }
    if (looked.state == LookupState::ConfirmedMissing) {
        out.ok = true;
        out.exists = false;
        out.status = DriveStatus::NotFound;
        return out;
    }
    if (!content_) {
        out.status = DriveStatus::NotFound;
        return out;
    }
    auto st = content_->stat(resolved.uri);
    if (!lease_still_valid(*lease)) {
        out.status = DriveStatus::AccessDenied;
        return out;
    }
    return st;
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
    const auto lease = lease_mount(resolved.mount_id);
    if (!lease) {
        out.status = DriveStatus::NotFound;
        return out;
    }
    if (transport_down(lease->availability)) {
        out.status = DriveStatus::NotConnected;
        return out;
    }
    if (!lease->access.read) {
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
    out = content_->read(resolved.uri, offset, length, hints);
    if (!lease_still_valid(*lease) || !lease->access.read) {
        ContentRead denied;
        denied.status = DriveStatus::AccessDenied;
        return denied;
    }
    return out;
}

void Session::bump_handle_size_locked(HandleId id, std::uint64_t size)
{
    const auto it = handles_.find(id);
    if (it == handles_.end() || it->second.is_dir)
        return;
    it->second.size = size;
    it->second.size_known = true;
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
                                   std::string_view drive_path, bool want_write, bool known_missing,
                                   HandleId& out)
{
    out = 0;
    std::uint64_t grant = 0;
    bool readable = true;
    bool writable = false;
    HandleWriteKind write_kind = HandleWriteKind::None;
    std::optional<PendingCreate> pending;
    std::string canon;
    DriveStatus st = DriveStatus::Ok;
    if (!normalize_drive_path(drive_path, canon, st))
        return st;

    if (!resolved.is_synthetic && !resolved.uri.empty()) {
        const auto lease = lease_mount(resolved.mount_id);
        if (!lease)
            return DriveStatus::NotFound;
        if (transport_down(lease->availability) && !resolved.rel.empty())
            return DriveStatus::NotConnected;
        if (!is_dir && !lease->access.read)
            return DriveStatus::AccessDenied;
        if (is_dir && !lease->access.read && !lease->access.list && !resolved.rel.empty())
            return DriveStatus::AccessDenied;
        if (want_write) {
            const bool can_parent_mutate = lease->access.create || lease->access.remove
                || lease->access.rename;
            if (is_dir) {
                if (!can_parent_mutate)
                    return DriveStatus::AccessDenied;
            } else {
                {
                    std::lock_guard lock(mu_);
                    const auto it = pending_creates_.find(canon);
                    if (it != pending_creates_.end())
                        pending = it->second;
                }
                if (pending) {
                    if (!lease->access.create)
                        return DriveStatus::AccessDenied;
                    write_kind = HandleWriteKind::CreateOnly;
                    writable = true;
                } else if (known_missing) {
                    if (!lease->access.create)
                        return DriveStatus::AccessDenied;
                    write_kind = HandleWriteKind::CreateOnly;
                    writable = true;
                } else if (lease->access.overwrite) {
                    write_kind = HandleWriteKind::Overwrite;
                    writable = true;
                } else {
                    // Create-only must not open existing files for write.
                    return DriveStatus::AccessDenied;
                }
            }
        }
        grant = lease->authorization_epoch;
        readable = lease->access.read || (is_dir && lease->access.list);
    } else if (want_write) {
        return DriveStatus::AccessDenied;
    }

    std::lock_guard lock(mu_);
    if (pending)
        pending_creates_.erase(canon);
    DriveFileHandle h;
    h.id = next_id_++;
    h.mount_id = resolved.mount_id;
    h.drive_path = std::move(canon);
    h.uri = pending ? pending->uri : resolved.uri;
    h.rel = resolved.rel;
    h.authorization_epoch = grant;
    h.connection_generation = connection_generation_;
    h.readable = readable;
    h.writable = writable;
    h.write_kind = write_kind;
    h.is_dir = is_dir;
    if (size) {
        h.size = *size;
        h.size_known = true;
    }
    h.mtime_ms = mtime_ms;
    if (size) {
        h.opened.size = *size;
        h.opened.size_known = true;
    } else if (write_kind == HandleWriteKind::CreateOnly) {
        h.opened.size = 0;
        h.opened.size_known = true;
    }
    if (mtime_ms) {
        h.opened.mtime_ms = *mtime_ms;
        h.opened.mtime_known = true;
    }
    if (writable)
        h.write_session = next_write_session_++;
    // Path hash at open � rename rewrites drive_path but keeps IndexNumber stable.
    {
        std::uint64_t hash = 1469598103934665603ull;
        for (unsigned char c : h.drive_path) {
            hash ^= c;
            hash *= 1099511628211ull;
        }
        h.index_number = hash ? hash : 1;
    }
    out = h.id;
    handles_.emplace(h.id, h);
    return DriveStatus::Ok;
}

DriveStatus Session::open(std::string_view drive_path, bool want_write, HandleId& out)
{
    out = 0;

    const auto looked = lookup_child(drive_path);
    if (looked.state == LookupState::Found && looked.entry)
        return open_cached(drive_path, *looked.entry, out, want_write);
    if (looked.state == LookupState::ConfirmedMissing && want_write) {
        const auto resolved = namespace_.resolve(drive_path);
        if (!resolved.ok)
            return resolved.status;
        return open_resolved(resolved, false, std::nullopt, std::nullopt, drive_path, want_write,
                             true, out);
    }

    const auto resolved = namespace_.resolve(drive_path);
    if (!resolved.ok)
        return resolved.status;

    if (resolved.is_synthetic || resolved.uri.empty())
        return open_resolved(resolved, true, std::nullopt, std::nullopt, drive_path, want_write,
                             false, out);

    const auto lease = lease_mount(resolved.mount_id);
    if (!lease)
        return DriveStatus::NotFound;
    if (transport_down(lease->availability) && !resolved.rel.empty())
        return DriveStatus::NotConnected;
    if (!lease->access.read && !resolved.rel.empty())
        return DriveStatus::AccessDenied;

    if (resolved.rel.empty())
        return open_resolved(resolved, true, std::nullopt, std::nullopt, drive_path, want_write,
                             false, out);
    if (!content_)
        return DriveStatus::NotFound;
    const auto st = content_->stat(resolved.uri);
    if (st.status == DriveStatus::NotConnected)
        return DriveStatus::NotConnected;
    if (st.status == DriveStatus::AccessDenied)
        return DriveStatus::AccessDenied;
    if (!st.ok || !st.exists) {
        if (want_write)
            return open_resolved(resolved, false, std::nullopt, std::nullopt, drive_path, want_write,
                                 true, out);
        return DriveStatus::NotFound;
    }
    std::optional<std::uint64_t> size;
    if (!st.is_dir && st.size_known)
        size = st.size;
    return open_resolved(resolved, st.is_dir, size, st.mtime_ms, drive_path, want_write, false, out);
}

DriveStatus Session::open_cached(std::string_view drive_path, const DirEntry& listed, HandleId& out,
                                 bool want_write)
{
    out = 0;
    const auto resolved = namespace_.resolve(drive_path);
    if (!resolved.ok)
        return resolved.status;
    if (resolved.is_synthetic || resolved.uri.empty())
        return open_resolved(resolved, true, std::nullopt, std::nullopt, drive_path, want_write,
                             false, out);

    const auto lease = lease_mount(resolved.mount_id);
    if (!lease)
        return DriveStatus::NotFound;
    if (transport_down(lease->availability) && !resolved.rel.empty())
        return DriveStatus::NotConnected;
    if (!listed.is_dir && !lease->access.read)
        return DriveStatus::AccessDenied;
    if (listed.is_dir && !lease->access.list && !lease->access.read)
        return DriveStatus::AccessDenied;

    std::optional<std::uint64_t> size;
    if (!listed.is_dir && listed.size)
        size = *listed.size;
    return open_resolved(resolved, listed.is_dir || resolved.rel.empty(), size, listed.mtime_ms,
                         drive_path, want_write, false, out);
}

ContentRead Session::read_handle(HandleId id, std::uint64_t offset, std::uint64_t length) const
{
    ContentRead out;
    std::string uri;
    std::uint64_t grant = 0;
    std::string mount_id;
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
        // Unlinked handle must not read a replacement at the same URI.
        if (it->second.deleted) {
            out.status = DriveStatus::NotFound;
            return out;
        }
        if (!it->second.readable) {
            out.status = DriveStatus::AccessDenied;
            return out;
        }
        uri = it->second.uri;
        grant = it->second.authorization_epoch;
        mount_id = it->second.mount_id;
        if (it->second.size_known)
            hints.known_size = it->second.size;
        hints.known_mtime_ms = it->second.mtime_ms;
    }

    const auto lease = lease_mount(mount_id);
    if (!lease || lease->authorization_epoch != grant || !lease->access.read) {
        out.status = DriveStatus::AccessDenied;
        return out;
    }
    if (transport_down(lease->availability)) {
        out.status = DriveStatus::NotConnected;
        return out;
    }
    if (hints.known_size && offset >= *hints.known_size) {
        out.status = DriveStatus::Ok;
        out.eof = true;
        return out;
    }
    if (!content_ || uri.empty()) {
        out.status = DriveStatus::NotFound;
        return out;
    }
    out = content_->read(uri, offset, length, hints);
    if (!lease_still_valid(*lease) || !lease->access.read) {
        out = {};
        out.status = DriveStatus::AccessDenied;
        return out;
    }
    if (out.status == DriveStatus::Ok && hints.known_size
        && offset + out.bytes.size() >= *hints.known_size)
        out.eof = true;
    return out;
}

ContentStat Session::stat_handle(HandleId id) const
{
    ContentStat out;
    std::string mount_id;
    std::uint64_t grant = 0;
    DriveFileHandle snap;
    {
        std::lock_guard lock(mu_);
        const auto it = handles_.find(id);
        if (it == handles_.end()) {
            out.status = DriveStatus::NotFound;
            return out;
        }
        snap = it->second;
        mount_id = it->second.mount_id;
        grant = it->second.authorization_epoch;
    }
    const auto lease = lease_mount(mount_id);
    if (!lease || lease->authorization_epoch != grant) {
        out.status = DriveStatus::AccessDenied;
        return out;
    }
    if (!lease->access.read && !(snap.is_dir && lease->access.list)) {
        out.status = DriveStatus::AccessDenied;
        return out;
    }
    out.ok = true;
    out.exists = true;
    out.is_dir = snap.is_dir;
    if (snap.size_known) {
        out.size = snap.size;
        out.size_known = true;
    }
    out.mtime_ms = snap.mtime_ms;
    out.status = DriveStatus::Ok;
    return out;
}

SessionListResult Session::list_handle(HandleId id)
{
    SessionListResult out;
    std::string drive_path;
    std::string mount_id;
    std::uint64_t grant = 0;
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
        mount_id = it->second.mount_id;
        grant = it->second.authorization_epoch;
        drive_path = it->second.drive_path;
        // Volume root and catalog folders (Devices, phone id) have no mount
        // lease. A frozen snapshot there also hides mounts that appear after open.
        if (!mount_id.empty() && it->second.dir_snapshot) {
            const auto lease = registry_.find(mount_id);
            if (!lease || lease->access.grant_epoch != grant
                || (!lease->access.list && !lease->access.read)) {
                out.status = DriveStatus::AccessDenied;
                return out;
            }
            out.snapshot = it->second.dir_snapshot;
            out.status = DriveStatus::Ok;
            return out;
        }
    }

    if (mount_id.empty())
        return list(drive_path);

    // One snapshot per mounted directory handle. Marker resumes and later
    // ReadDirectory calls reuse it; a new Open lists again.
    const auto lease = lease_mount(mount_id);
    if (!lease || lease->authorization_epoch != grant) {
        out.status = DriveStatus::AccessDenied;
        return out;
    }
    if (!lease->access.list && !lease->access.read) {
        out.status = DriveStatus::AccessDenied;
        return out;
    }

    out = list(drive_path);
    if (out.status != DriveStatus::Ok)
        return out;
    if (!lease_still_valid(*lease)) {
        out = {};
        out.status = DriveStatus::AccessDenied;
        return out;
    }

    std::lock_guard lock(mu_);
    const auto it = handles_.find(id);
    if (it == handles_.end())
        return out;
    if (it->second.authorization_epoch != grant) {
        out = {};
        out.status = DriveStatus::AccessDenied;
        return out;
    }
    it->second.dir_snapshot = out.snapshot;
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
        } else if (!it->second.mount_id.empty()) {
            const auto entry = registry_.find(it->second.mount_id);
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

ContentOp Session::gate_path_mutate(std::string_view drive_path, bool need_create,
                                    bool need_overwrite, bool need_remove, bool need_rename,
                                    ResolvedPath& resolved, MountLease& lease) const
{
    resolved = namespace_.resolve(drive_path);
    if (!resolved.ok)
        return session_fail(resolved.status);
    if (resolved.is_synthetic || resolved.uri.empty())
        return session_fail(DriveStatus::AccessDenied, "synthetic");
    // Mount / volume facet roots are management boundaries, not remote files.
    if (resolved.kind == NodeKind::MountRoot) {
        if (need_remove || need_rename || need_overwrite || need_create)
            return session_fail(DriveStatus::AccessDenied, "mount_root");
    }
    auto got = lease_mount(resolved.mount_id);
    if (!got)
        return session_fail(DriveStatus::NotFound);
    lease = std::move(*got);
    if (transport_down(lease.availability))
        return session_fail(DriveStatus::NotConnected);
    if (need_create && !lease.access.create)
        return session_fail(DriveStatus::AccessDenied, "create");
    if (need_overwrite && !lease.access.overwrite)
        return session_fail(DriveStatus::AccessDenied, "overwrite");
    if (need_remove && !lease.access.remove)
        return session_fail(DriveStatus::AccessDenied, "remove");
    if (need_rename && !lease.access.rename)
        return session_fail(DriveStatus::AccessDenied, "rename");
    return session_fail(DriveStatus::Ok);
}

ContentOp Session::create_file(std::string_view drive_path, bool exclusive)
{
    ResolvedPath resolved;
    MountLease lease;
    auto gate = gate_path_mutate(drive_path, true, false, false, false, resolved, lease);
    if (gate.status != DriveStatus::Ok)
        return gate;
    if (!content_)
        return session_fail(DriveStatus::NotFound);
    // Always exclusive at Session - create-or-truncate would bypass overwrite grants.
    (void)exclusive;
    auto op = content_->create_file(resolved.uri, true);
    if (op.status == DriveStatus::Ok) {
        std::string canon;
        DriveStatus st = DriveStatus::Ok;
        if (normalize_drive_path(drive_path, canon, st)) {
            std::lock_guard lock(mu_);
            note_pending_create_locked(canon,
                                       PendingCreate{resolved.uri, resolved.mount_id,
                                                     lease.authorization_epoch});
            note_file_size_locked(canon, 0, true);
        }
    }
    return op;
}

void Session::rollback_orphan_create(std::string_view drive_path)
{
    std::string canon;
    DriveStatus st = DriveStatus::Ok;
    if (!normalize_drive_path(drive_path, canon, st))
        return;
    PendingCreate pending;
    {
        std::lock_guard lock(mu_);
        const auto it = pending_creates_.find(canon);
        if (it == pending_creates_.end())
            return;
        pending = it->second;
        pending_creates_.erase(it);
        drop_child_locked(canon);
    }
    // URI-bound only � never remove_path by presentation spelling after a race.
    if (content_ && !pending.uri.empty())
        (void)content_->remove(pending.uri);
}

ContentOp Session::create_and_open(std::string_view drive_path, bool directory, HandleId& out)
{
    out = 0;
    if (directory) {
        const auto created = create_directory(drive_path);
        if (created.status != DriveStatus::Ok)
            return created;
        const auto opened = open(drive_path, true, out);
        if (opened == DriveStatus::Ok) {
            ContentOp ok;
            ok.status = DriveStatus::Ok;
            return ok;
        }
        // Directory mkdir is not versioned on CMS/phone yet � prefer orphan over
        // pathname delete that could remove a peer's replacement.
        return session_fail(opened, "create_directory open failed");
    }

    const auto created = create_file(drive_path, true);
    if (created.status != DriveStatus::Ok)
        return created;
    const auto opened = open(drive_path, true, out);
    if (opened == DriveStatus::Ok) {
        ContentOp ok;
        ok.status = DriveStatus::Ok;
        return ok;
    }
    rollback_orphan_create(drive_path);
    return session_fail(opened, "create_file open failed");
}

ContentOp Session::create_directory(std::string_view drive_path)
{
    ResolvedPath resolved;
    MountLease lease;
    auto gate = gate_path_mutate(drive_path, true, false, false, false, resolved, lease);
    if (gate.status != DriveStatus::Ok)
        return gate;
    if (!content_)
        return session_fail(DriveStatus::NotFound);
    auto op = content_->create_directory(resolved.uri);
    if (op.status == DriveStatus::Ok) {
        std::string canon;
        DriveStatus status = DriveStatus::Ok;
        if (normalize_drive_path(drive_path, canon, status)) {
            std::lock_guard lock(mu_);
            note_directory_locked(canon);
        }
    }
    return op;
}

ContentCommit Session::commit_from(const MutateTarget& target)
{
    ContentCommit commit;
    commit.expected = target.opened;
    commit.create_only = target.write_kind == HandleWriteKind::CreateOnly;
    commit.session_id = target.write_session;
    commit.authorization_epoch = target.authorization_epoch;
    return commit;
}

ContentOp Session::mutate_via_uri(const MutateTarget& target, std::uint64_t offset, const void* data,
                                  std::size_t n)
{
    const bool append = offset == std::numeric_limits<std::uint64_t>::max();
    if (!append && n > 0 && offset > std::numeric_limits<std::uint64_t>::max() - n)
        return session_fail(DriveStatus::NotSupported, "overflow");
    const auto lease = lease_mount(target.mount_id);
    if (!lease || lease->authorization_epoch != target.authorization_epoch)
        return session_fail(DriveStatus::AccessDenied, "lease");
    if (transport_down(lease->availability))
        return session_fail(DriveStatus::NotConnected);
    if (target.write_kind == HandleWriteKind::CreateOnly) {
        if (!lease->access.create)
            return session_fail(DriveStatus::AccessDenied, "create");
    } else if (target.write_kind == HandleWriteKind::Overwrite) {
        if (!lease->access.overwrite)
            return session_fail(DriveStatus::AccessDenied, "overwrite");
    } else {
        return session_fail(DriveStatus::AccessDenied, "write");
    }
    if (!content_ || target.uri.empty())
        return session_fail(DriveStatus::NotFound);
    auto op = content_->write(target.uri, offset, data, n, commit_from(target));
    if (op.status == DriveStatus::Ok) {
        // Append resolves EOF inside content's write_mu_; re-stat the stage for size.
        std::uint64_t end = 0;
        bool end_known = false;
        if (append) {
            const auto stt = content_->stat(target.uri);
            if (stt.status == DriveStatus::Ok && stt.exists && stt.size_known) {
                end = stt.size;
                end_known = true;
            }
        } else {
            end = offset + n;
            end_known = true;
        }
        if (end_known) {
            std::lock_guard lock(mu_);
            if (target.handle_id) {
                const auto it = handles_.find(target.handle_id);
                if (it != handles_.end()
                    && it->second.authorization_epoch == target.authorization_epoch) {
                    if (!it->second.size_known || end > it->second.size)
                        it->second.size = end;
                    it->second.size_known = true;
                }
            }
            if (!target.drive_path.empty())
                note_file_size_locked(target.drive_path, end, false);
        }
    }
    if (!lease_still_valid(*lease))
        return session_fail(DriveStatus::AccessDenied, "stale");
    return op;
}

ContentOp Session::set_size_via_uri(const MutateTarget& target, std::uint64_t size)
{
    const auto lease = lease_mount(target.mount_id);
    if (!lease || lease->authorization_epoch != target.authorization_epoch)
        return session_fail(DriveStatus::AccessDenied, "lease");
    if (transport_down(lease->availability))
        return session_fail(DriveStatus::NotConnected);
    if (target.write_kind == HandleWriteKind::CreateOnly) {
        if (!lease->access.create)
            return session_fail(DriveStatus::AccessDenied, "create");
    } else if (target.write_kind == HandleWriteKind::Overwrite) {
        if (!lease->access.overwrite)
            return session_fail(DriveStatus::AccessDenied, "overwrite");
    } else {
        return session_fail(DriveStatus::AccessDenied, "set_size");
    }
    if (!content_ || target.uri.empty())
        return session_fail(DriveStatus::NotFound);
    auto op = content_->set_size(target.uri, size, commit_from(target));
    if (op.status == DriveStatus::Ok) {
        std::lock_guard lock(mu_);
        if (target.handle_id)
            bump_handle_size_locked(target.handle_id, size);
        if (!target.drive_path.empty())
            note_file_size_locked(target.drive_path, size, true);
    }
    if (!lease_still_valid(*lease))
        return session_fail(DriveStatus::AccessDenied, "stale");
    return op;
}

ContentOp Session::flush_via_uri(const MutateTarget& target)
{
    const auto lease = lease_mount(target.mount_id);
    if (!lease || lease->authorization_epoch != target.authorization_epoch)
        return session_fail(DriveStatus::AccessDenied, "lease");
    if (transport_down(lease->availability))
        return session_fail(DriveStatus::NotConnected);
    if (target.write_kind == HandleWriteKind::CreateOnly) {
        if (!lease->access.create)
            return session_fail(DriveStatus::AccessDenied, "create");
    } else if (target.write_kind == HandleWriteKind::Overwrite) {
        if (!lease->access.overwrite)
            return session_fail(DriveStatus::AccessDenied, "overwrite");
    } else {
        return session_fail(DriveStatus::AccessDenied, "flush");
    }
    if (!content_ || target.uri.empty())
        return session_fail(DriveStatus::NotFound);
    auto op = content_->flush(target.uri, commit_from(target));
    // A clean-handle flush has no committed size. Keep its listing and
    // open-time version intact; there is no publication to reconcile.
    if (op.status == DriveStatus::Ok && op.size) {
        const auto size = *op.size;
        auto mtime = op.mtime_ms;
        if (!mtime) {
            // Observe committed mtime outside Session::mu_ (content may lock).
            const auto stt = content_->stat(target.uri);
            if (stt.status == DriveStatus::Ok && stt.exists && stt.mtime_ms)
                mtime = *stt.mtime_ms;
        }
        std::lock_guard lock(mu_);
        invalidate_path_cache_locked(target.drive_path);
        // Advance the handle's opened version so a second Flush does not
        // conflict with the size/mtime we just committed.
        if (target.handle_id) {
            const auto it = handles_.find(target.handle_id);
            if (it != handles_.end()
                && it->second.authorization_epoch == target.authorization_epoch) {
                it->second.size = size;
                it->second.size_known = true;
                it->second.opened.size = size;
                it->second.opened.size_known = true;
                if (mtime) {
                    it->second.mtime_ms = *mtime;
                    it->second.opened.mtime_ms = *mtime;
                    it->second.opened.mtime_known = true;
                } else {
                    it->second.opened.mtime_known = false;
                    it->second.mtime_ms.reset();
                }
                if (it->second.write_kind == HandleWriteKind::CreateOnly)
                    it->second.write_kind = HandleWriteKind::Overwrite;
            }
        }
    }
    if (!lease_still_valid(*lease))
        return session_fail(DriveStatus::AccessDenied, "stale");
    return op;
}

ContentOp Session::write_path(std::string_view drive_path, std::uint64_t offset, const void* data,
                              std::size_t n)
{
    std::string canon;
    DriveStatus st = DriveStatus::Ok;
    if (!normalize_drive_path(drive_path, canon, st))
        return session_fail(st);

    MutateTarget target;
    target.drive_path = canon;
    {
        std::lock_guard lock(mu_);
        const auto pending = pending_creates_.find(canon);
        if (pending != pending_creates_.end()) {
            target.uri = pending->second.uri;
            target.mount_id = pending->second.mount_id;
            target.authorization_epoch = pending->second.authorization_epoch;
            target.write_kind = HandleWriteKind::CreateOnly;
        }
    }
    if (target.write_kind == HandleWriteKind::CreateOnly)
        return mutate_via_uri(target, offset, data, n);

    ResolvedPath resolved;
    MountLease lease;
    auto gate = gate_path_mutate(drive_path, false, true, false, false, resolved, lease);
    if (gate.status != DriveStatus::Ok)
        return gate;
    target.uri = resolved.uri;
    target.mount_id = resolved.mount_id;
    target.authorization_epoch = lease.authorization_epoch;
    target.write_kind = HandleWriteKind::Overwrite;
    return mutate_via_uri(target, offset, data, n);
}

ContentOp Session::set_size(std::string_view drive_path, std::uint64_t size)
{
    std::string canon;
    DriveStatus st = DriveStatus::Ok;
    if (!normalize_drive_path(drive_path, canon, st))
        return session_fail(st);

    MutateTarget target;
    target.drive_path = canon;
    {
        std::lock_guard lock(mu_);
        const auto pending = pending_creates_.find(canon);
        if (pending != pending_creates_.end()) {
            target.uri = pending->second.uri;
            target.mount_id = pending->second.mount_id;
            target.authorization_epoch = pending->second.authorization_epoch;
            target.write_kind = HandleWriteKind::CreateOnly;
        }
    }
    if (target.write_kind == HandleWriteKind::CreateOnly)
        return set_size_via_uri(target, size);

    ResolvedPath resolved;
    MountLease lease;
    auto gate = gate_path_mutate(drive_path, false, true, false, false, resolved, lease);
    if (gate.status != DriveStatus::Ok)
        return gate;
    target.uri = resolved.uri;
    target.mount_id = resolved.mount_id;
    target.authorization_epoch = lease.authorization_epoch;
    target.write_kind = HandleWriteKind::Overwrite;
    return set_size_via_uri(target, size);
}

ContentOp Session::flush(std::string_view drive_path)
{
    std::string canon;
    DriveStatus st = DriveStatus::Ok;
    if (!normalize_drive_path(drive_path, canon, st))
        return session_fail(st);

    MutateTarget target;
    target.drive_path = canon;
    {
        std::lock_guard lock(mu_);
        const auto pending = pending_creates_.find(canon);
        if (pending != pending_creates_.end()) {
            target.uri = pending->second.uri;
            target.mount_id = pending->second.mount_id;
            target.authorization_epoch = pending->second.authorization_epoch;
            target.write_kind = HandleWriteKind::CreateOnly;
        }
    }
    if (target.write_kind == HandleWriteKind::None) {
        ResolvedPath resolved;
        MountLease lease;
        auto gate = gate_path_mutate(drive_path, false, true, false, false, resolved, lease);
        if (gate.status != DriveStatus::Ok)
            return gate;
        target.uri = resolved.uri;
        target.mount_id = resolved.mount_id;
        target.authorization_epoch = lease.authorization_epoch;
        target.write_kind = HandleWriteKind::Overwrite;
    }
    auto op = flush_via_uri(target);
    if (op.status == DriveStatus::Ok) {
        std::lock_guard lock(mu_);
        pending_creates_.erase(canon);
    }
    return op;
}

ContentOp Session::write_handle(HandleId id, std::uint64_t offset, const void* data, std::size_t n)
{
    MutateTarget target;
    {
        std::lock_guard lock(mu_);
        const auto it = handles_.find(id);
        if (it == handles_.end())
            return session_fail(DriveStatus::NotFound, "handle");
        if (it->second.deleted)
            return session_fail(DriveStatus::NotFound, "deleted");
        if (!it->second.writable || it->second.write_kind == HandleWriteKind::None)
            return session_fail(DriveStatus::AccessDenied, "handle");
        target.uri = it->second.uri;
        target.drive_path = it->second.drive_path;
        target.mount_id = it->second.mount_id;
        target.authorization_epoch = it->second.authorization_epoch;
        target.opened = it->second.opened;
        target.write_session = it->second.write_session;
        target.write_kind = it->second.write_kind;
        target.handle_id = id;
    }
    return mutate_via_uri(target, offset, data, n);
}

ContentOp Session::set_size_handle(HandleId id, std::uint64_t size)
{
    MutateTarget target;
    {
        std::lock_guard lock(mu_);
        const auto it = handles_.find(id);
        if (it == handles_.end())
            return session_fail(DriveStatus::NotFound, "handle");
        if (it->second.deleted)
            return session_fail(DriveStatus::NotFound, "deleted");
        if (!it->second.writable || it->second.write_kind == HandleWriteKind::None)
            return session_fail(DriveStatus::AccessDenied, "handle");
        target.uri = it->second.uri;
        target.drive_path = it->second.drive_path;
        target.mount_id = it->second.mount_id;
        target.authorization_epoch = it->second.authorization_epoch;
        target.opened = it->second.opened;
        target.write_session = it->second.write_session;
        target.write_kind = it->second.write_kind;
        target.handle_id = id;
    }
    return set_size_via_uri(target, size);
}

ContentOp Session::flush_handle(HandleId id)
{
    MutateTarget target;
    {
        std::lock_guard lock(mu_);
        const auto it = handles_.find(id);
        if (it == handles_.end())
            return session_fail(DriveStatus::NotFound, "handle");
        if (it->second.deleted)
            return session_fail(DriveStatus::NotFound, "deleted");
        if (!it->second.writable || it->second.write_kind == HandleWriteKind::None)
            return session_fail(DriveStatus::AccessDenied, "handle");
        target.uri = it->second.uri;
        target.drive_path = it->second.drive_path;
        target.mount_id = it->second.mount_id;
        target.authorization_epoch = it->second.authorization_epoch;
        target.opened = it->second.opened;
        target.write_session = it->second.write_session;
        target.write_kind = it->second.write_kind;
        target.handle_id = id;
    }
    return flush_via_uri(target);
}

ContentOp Session::remove_path(std::string_view drive_path)
{
    ResolvedPath resolved;
    MountLease lease;
    auto gate = gate_path_mutate(drive_path, false, false, true, false, resolved, lease);
    if (gate.status != DriveStatus::Ok)
        return gate;
    // Mount roots are catalog bindings, not remote delete targets. CanDelete is
    // not always called; enforce here too.
    if (resolved.rel.empty() && resolved.kind == NodeKind::MountRoot)
        return session_fail(DriveStatus::AccessDenied, "mount root");
    if (!content_)
        return session_fail(DriveStatus::NotFound);
    auto op = content_->remove(resolved.uri);
    if (op.status == DriveStatus::Ok) {
        std::string canon;
        DriveStatus st = DriveStatus::Ok;
        if (normalize_drive_path(drive_path, canon, st)) {
            std::lock_guard lock(mu_);
            pending_creates_.erase(canon);
            drop_child_locked(canon);
            // Do not erase open handles � WinFsp still owns FileContext until Close.
            mark_handles_deleted_under(handles_, canon);
        }
    }
    if (!lease_still_valid(lease))
        return session_fail(DriveStatus::AccessDenied, "stale");
    return op;
}

ContentOp Session::remove_handle(HandleId id)
{
    MutateTarget target;
    {
        std::lock_guard lock(mu_);
        const auto it = handles_.find(id);
        if (it == handles_.end())
            return session_fail(DriveStatus::NotFound, "handle");
        if (it->second.deleted)
            return session_fail(DriveStatus::Ok); // already unlinked for this handle
        if (it->second.rel.empty())
            return session_fail(DriveStatus::AccessDenied, "mount root");
        const auto entry = registry_.find(it->second.mount_id);
        if (!entry || !entry->access.remove)
            return session_fail(DriveStatus::AccessDenied, "remove");
        if (transport_down(entry->availability))
            return session_fail(DriveStatus::NotConnected);
        if (entry->access.grant_epoch != it->second.authorization_epoch)
            return session_fail(DriveStatus::AccessDenied, "stale");
        target.uri = it->second.uri;
        target.drive_path = it->second.drive_path;
        target.mount_id = it->second.mount_id;
        target.authorization_epoch = it->second.authorization_epoch;
        target.opened = it->second.opened;
        target.handle_id = id;
    }
    if (!content_)
        return session_fail(DriveStatus::NotFound);
    // Prefer URI identity from the open; pathname remove races with remote rename.
    auto op = content_->remove(target.uri);
    if (op.status == DriveStatus::Ok || op.status == DriveStatus::NotFound) {
        std::string canon;
        DriveStatus st = DriveStatus::Ok;
        if (normalize_drive_path(target.drive_path, canon, st)) {
            std::lock_guard lock(mu_);
            pending_creates_.erase(canon);
            drop_child_locked(canon);
            mark_handles_deleted_under(handles_, canon);
        }
        // NotFound after we held the object is a successful delete-on-close from
        // Windows' perspective (already gone); still keep the handle until Close.
        op.status = DriveStatus::Ok;
        op.detail.clear();
    }
    return op;
}

void Session::rewrite_handles_after_rename_locked(std::string_view from_canon,
                                                  std::string_view to_canon,
                                                  const ResolvedPath& dst)
{
    for (auto& [_, h] : handles_) {
        if (!path_is_under(h.drive_path, from_canon))
            continue;
        if (h.drive_path == from_canon) {
            h.drive_path = std::string(to_canon);
            h.uri = dst.uri;
            h.rel = dst.rel;
            continue;
        }
        const auto suffix = h.drive_path.substr(from_canon.size());
        h.drive_path = std::string(to_canon) + suffix;
        if (!dst.uri.empty()) {
            // Keep object URI in sync when the path prefix was the mount-relative leaf.
            const auto slash = h.uri.find_last_of('/');
            if (slash != std::string::npos && equals_ascii_ci(h.uri.substr(slash + 1), leaf_name(from_canon))) {
                // directory rename: rebuild from dst.uri + remaining relative
                h.uri = dst.uri + suffix;
            } else if (h.uri.size() >= from_canon.size()) {
                // Prefer rewriting the trailing drive-relative segment on the URI when possible.
                h.uri = dst.uri;
                if (!suffix.empty())
                    h.uri += suffix;
            }
            if (h.rel.size() >= leaf_name(from_canon).size()) {
                const auto leaf = leaf_name(from_canon);
                if (h.rel.size() >= leaf.size()
                    && equals_ascii_ci(h.rel.substr(h.rel.size() - leaf.size()), leaf)) {
                    h.rel = dst.rel + suffix;
                }
            }
        }
    }
}

ContentOp Session::rename_path(std::string_view from, std::string_view to, bool replace)
{
    ResolvedPath src;
    MountLease lease;
    auto gate = gate_path_mutate(from, false, false, false, true, src, lease);
    if (gate.status != DriveStatus::Ok)
        return gate;
    ResolvedPath dst = namespace_.resolve(to);
    if (!dst.ok)
        return session_fail(dst.status);
    if (dst.is_synthetic || dst.uri.empty())
        return session_fail(DriveStatus::AccessDenied, "synthetic");
    if (src.mount_id != dst.mount_id)
        return session_fail(DriveStatus::NotSameDevice);
    const auto dst_lease = lease_mount(dst.mount_id);
    if (!dst_lease)
        return session_fail(DriveStatus::NotFound);
    if (replace && !dst_lease->access.overwrite && !dst_lease->access.remove)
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
            rewrite_handles_after_rename_locked(from_canon, to_canon, dst);
            pending_creates_.erase(from_canon);
            move_child_locked(from_canon, to_canon);
        }
    }
    if (!lease_still_valid(lease))
        return session_fail(DriveStatus::AccessDenied, "stale");
    return op;
}

} // namespace pm::vfs::drive
