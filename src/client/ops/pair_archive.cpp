#include <pm/vfs/ops/pair_archive.hpp>

#include "fs/path_sanitizer.hpp"

#include <chrono>
#include <cstdint>
#include <fstream>
#include <thread>
#include <utility>
#include <vector>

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

std::string trim(std::string_view text)
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t'))
        text.remove_suffix(1);
    return std::string(text);
}

std::string normalize_root(std::string_view root)
{
    std::filesystem::path path = media::path::path_from_utf8(root).lexically_normal();
    std::string out = media::path::path_to_generic_utf8(path);
    const bool drive_root = out.size() == 3 && out[1] == ':' && out[2] == '/';
    if (out != "/" && !drive_root) {
        while (out.size() > 1 && out.back() == '/')
            out.pop_back();
    }
    return out;
}

bool usable(Endpoint& endpoint, std::string& err)
{
    endpoint.backend = trim(endpoint.backend);
    for (char& ch : endpoint.backend) {
        if (ch >= 'A' && ch <= 'Z')
            ch = static_cast<char>(ch - 'A' + 'a');
    }
    endpoint.account = trim(endpoint.account);
    if (endpoint.backend == "vfs") {
        std::string logical;
        logical.reserve(endpoint.root.size());
        for (char ch : endpoint.root) {
            if (ch == '\\')
                ch = '/';
            if (ch == '/' && !logical.empty() && logical.back() == '/')
                continue;
            logical.push_back(ch);
        }
        while (!logical.empty() && logical.front() == '/')
            logical.erase(logical.begin());
        while (logical.size() > 1 && logical.back() == '/')
            logical.pop_back();
        endpoint.root = std::move(logical);
    } else {
        endpoint.root = normalize_root(endpoint.root);
    }
    if (endpoint.backend.empty() || endpoint.root.empty()) {
        err = "a pair endpoint needs a backend and a root";
        return false;
    }
    for (char ch : endpoint.backend) {
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' || ch == '-';
        if (!ok) {
            err = "a pair backend is not usable";
            return false;
        }
    }
    return true;
}

std::string identity_key(const Endpoint& endpoint)
{
    const auto field = [](const std::string& text) {
        return std::to_string(text.size()) + ":" + text;
    };
    return field(endpoint.backend) + field(endpoint.account) + field(endpoint.root);
}

std::uint64_t mix(std::string_view text, std::uint64_t seed)
{
    std::uint64_t hash = seed;
    for (unsigned char ch : text) {
        hash ^= ch;
        hash *= 0x100000001b3ull;
    }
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

} // namespace

bool archive_left_is_a(const Endpoint& left, const Endpoint& right)
{
    Endpoint a = left;
    Endpoint b = right;
    std::string err;
    if (!usable(a, err) || !usable(b, err))
        return true;
    return identity_key(a) <= identity_key(b);
}

std::string pair_id(const Endpoint& left, const Endpoint& right)
{
    Endpoint a = left;
    Endpoint b = right;
    std::string err;
    if (!usable(a, err) || !usable(b, err))
        return {};
    std::string first = identity_key(a);
    std::string second = identity_key(b);
    if (second < first)
        std::swap(first, second);
    const std::string text = first + "\n--\n" + second;
    return hex16(mix(text, 0xcbf29ce484222325ull)) + hex16(mix(text, 0x84222325cbf29ce4ull));
}

PairArchive::PairArchive() = default;

PairArchive::~PairArchive()
{
    if (locked_) {
        std::string ignored;
        journal_.flush(true, ignored);
    }
    release();
}

void PairArchive::release()
{
#if defined(_WIN32)
    if (handle_ == INVALID_HANDLE_VALUE)
        return;
    OVERLAPPED overlapped{};
    UnlockFileEx(static_cast<HANDLE>(handle_), 0, 1, 0, &overlapped);
    CloseHandle(static_cast<HANDLE>(handle_));
    handle_ = INVALID_HANDLE_VALUE;
#else
    if (fd_ < 0)
        return;
    ::flock(fd_, LOCK_UN);
    ::close(fd_);
    fd_ = -1;
#endif
    locked_ = false;
}

bool PairArchive::open(const std::filesystem::path& config_dir,
                       const Endpoint& left,
                       const Endpoint& right,
                       std::string& err,
                       bool block)
{
    release();
    Endpoint a = left;
    Endpoint b = right;
    if (!usable(a, err) || !usable(b, err))
        return false;
    left_is_a_ = identity_key(a) <= identity_key(b);
    id_ = pair_id(left, right);
    if (id_.empty()) {
        err = "a pair id could not be made";
        return false;
    }
    dir_ = config_dir / "vfs" / "sync-pairs" / id_;
    std::error_code ec;
    std::filesystem::create_directories(dir_, ec);
    if (ec) {
        err = "the pair folder could not be created";
        return false;
    }
    const auto lock_path = dir_ / "pair.lock";
#if defined(_WIN32)
    handle_ = CreateFileW(lock_path.c_str(), GENERIC_READ | GENERIC_WRITE,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle_ == INVALID_HANDLE_VALUE) {
        err = "the pair lock could not be opened";
        return false;
    }
    OVERLAPPED overlapped{};
    DWORD flags = LOCKFILE_EXCLUSIVE_LOCK;
    if (!block)
        flags |= LOCKFILE_FAIL_IMMEDIATELY;
    if (!LockFileEx(static_cast<HANDLE>(handle_), flags, 0, 1, 0, &overlapped)) {
        CloseHandle(static_cast<HANDLE>(handle_));
        handle_ = INVALID_HANDLE_VALUE;
        err = "this pair is already open";
        return false;
    }
#else
    fd_ = ::open(lock_path.c_str(), O_RDWR | O_CREAT, 0600);
    if (fd_ < 0) {
        err = "the pair lock could not be opened";
        return false;
    }
    const int op = block ? LOCK_EX : (LOCK_EX | LOCK_NB);
    if (::flock(fd_, op) != 0) {
        ::close(fd_);
        fd_ = -1;
        err = "this pair is already open";
        return false;
    }
#endif
    locked_ = true;
    journal_.open(dir_ / "archive.bin", id_, 1);
    return true;
}

bool PairArchive::load(media::fs::JournalState& state, std::string& err)
{
    if (!locked_) {
        err = "the pair archive is not open";
        return false;
    }
    if (!journal_.load(state, err) || state.corrupt) {
        if (err.empty())
            err = "the pair archive is damaged";
        return false;
    }
    return true;
}

bool PairArchive::retire_legacy(std::string& err)
{
    if (!locked_) {
        err = "the pair archive is not open";
        return false;
    }
    const auto live = dir_ / "archive.bin";
    const auto backup = dir_ / "archive.bin.tnj1";
    std::error_code ec;
    if (!std::filesystem::exists(backup, ec)) {
        std::filesystem::copy_file(live, backup, ec);
        if (ec) {
            err = "the old pair archive could not be kept";
            return false;
        }
    }
    return journal_.reset_empty(err);
}

bool PairArchive::replace_legacy(std::string& err)
{
    if (!locked_) {
        err = "the pair archive is not open";
        return false;
    }
    const auto live = dir_ / "archive.bin";
    const auto backup = dir_ / "archive.bin.tnj1";
    std::error_code ec;
    if (!std::filesystem::exists(backup, ec)) {
        std::filesystem::copy_file(live, backup, ec);
        if (ec) {
            err = "the old pair archive could not be kept";
            return false;
        }
    }
    if (!journal_.discard_stored(err))
        return false;
    if (!journal_.flush(true, err)) {
        std::error_code restore_ec;
        std::filesystem::copy_file(
            backup, live, std::filesystem::copy_options::overwrite_existing, restore_ec);
        if (err.empty())
            err = "the old pair archive was kept";
        return false;
    }
    return true;
}

void PairArchive::record(std::string_view path, const media::fs::JournalSide& left, const media::fs::JournalSide& right)
{
    if (!locked_)
        return;
    if (left_is_a_)
        journal_.put(path, left, right);
    else
        journal_.put(path, right, left);
}

void PairArchive::forget(std::string_view path)
{
    if (!locked_)
        return;
    journal_.remove(path);
}

bool PairArchive::checkpoint(std::string& err, bool force)
{
    if (!locked_) {
        err = "the pair archive is not open";
        return false;
    }
    if (!journal_.pending())
        return true;
    if (!force && !journal_.due(std::chrono::steady_clock::now()))
        return true;
    return journal_.flush(true, err);
}

bool PairArchive::flush(std::string& err)
{
    if (!locked_) {
        err = "the pair archive is not open";
        return false;
    }
    return journal_.flush(true, err);
}

bool pair_archive_self_test(const std::filesystem::path& dir, std::string& err)
{
    Endpoint local{"file", "", "C:\\Photos\\"};
    Endpoint phone{"phone", "phone-abc", "pictures"};
    Endpoint swapped_root{"File", "", "C:/Photos/../Photos"};
    const std::string id = pair_id(phone, local);
    if (id.empty() || id != pair_id(local, phone) || id != pair_id(swapped_root, phone)) {
        err = "argument order and slash form share one pair";
        return false;
    }
    Endpoint other{"file", "", "C:/Other"};
    if (pair_id(local, other) == id || pair_id(local, Endpoint{"file", "other-account", "C:/Photos"}) == id) {
        err = "a different root or account is a new pair";
        return false;
    }

    const auto absent = std::filesystem::current_path() / "tanit-pair-archive-absent";
    const bool had_absent = std::filesystem::exists(absent);
    {
        PairArchive held;
        if (!held.open(dir, phone, local, err, true))
            return false;
        if (held.id() != id) {
            err = "the archive folder uses the sorted pair";
            return false;
        }
        PairArchive second;
        if (second.open(dir, local, phone, err, false)) {
            err = "a second opener took the pair lock";
            return false;
        }
        err.clear();
        media::fs::JournalSide phone_side;
        phone_side.size_known = true;
        phone_side.size = 4;
        phone_side.mtime_known = true;
        phone_side.mtime = 30;
        media::fs::JournalSide local_side;
        local_side.size_known = true;
        local_side.size = 4;
        local_side.mtime_known = true;
        local_side.mtime = 10;
        held.record("a.jpg", phone_side, local_side);
        held.record("tanit-pair-archive-absent/report.pdf", phone_side, local_side);
        if (!held.flush(err))
            return false;
    }
    if (!std::filesystem::exists(dir / "vfs" / "sync-pairs" / id / "archive.bin")) {
        err = "closing the archive removes the baseline";
        return false;
    }
    if (!had_absent && std::filesystem::exists(absent)) {
        err = "replaying the archive created a folder";
        std::error_code ec;
        std::filesystem::remove_all(absent, ec);
        return false;
    }
    {
        PairArchive again;
        if (!again.open(dir, local, phone, err, true))
            return false;
        media::fs::JournalState state;
        if (!again.load(state, err))
            return false;
        const auto found = state.entries.find("a.jpg");
        if (found == state.entries.end() || found->second.src.mtime != 10 || found->second.dst.mtime != 30) {
            err = "both observations stay on the sorted sides";
            return false;
        }
    }
    {
        const auto file = dir / "vfs" / "sync-pairs" / id / "archive.bin";
        PairArchive held;
        if (!held.open(dir, local, phone, err, true))
            return false;
        media::fs::JournalState loaded;
        if (!held.load(loaded, err))
            return false;
        media::fs::JournalSide side;
        side.size_known = true;
        side.size = 1;
        side.mtime_known = true;
        side.mtime = 1;
        side.kind = 0;
        held.record("checkpoint.txt", side, side);
        std::this_thread::sleep_for(std::chrono::milliseconds(700));
        if (!held.checkpoint(err, false))
            return false;
        auto stored = [&](const std::string& path, bool& present) {
            media::fs::Journal reader;
            reader.open(file, id, 1);
            media::fs::JournalState state;
            if (!reader.load(state, err, false) || state.corrupt) {
                if (err.empty())
                    err = "the checkpoint could not be read";
                return false;
            }
            present = state.entries.find(path) != state.entries.end();
            return true;
        };
        bool present = false;
        if (!stored("checkpoint.txt", present))
            return false;
        if (!present) {
            err = "a checkpoint was not on disk";
            return false;
        }
        held.record("later.txt", side, side);
        if (!stored("later.txt", present))
            return false;
        if (present) {
            err = "a record was stored before its checkpoint";
            return false;
        }
        if (!held.checkpoint(err, true))
            return false;
        if (!stored("later.txt", present))
            return false;
        if (!present) {
            err = "a forced checkpoint missed a record";
            return false;
        }
#if defined(_WIN32)
        if (!SetFileAttributesW(file.c_str(), FILE_ATTRIBUTE_READONLY)) {
            err = "the archive could not be made read-only";
            return false;
        }
        held.record("full.txt", side, side);
        const bool wrote = held.checkpoint(err, true);
        SetFileAttributesW(file.c_str(), FILE_ATTRIBUTE_NORMAL);
        if (wrote) {
            err = "a read-only archive accepted a record";
            return false;
        }
        err.clear();
        if (!stored("full.txt", present))
            return false;
        if (present) {
            err = "a failed checkpoint left a record on disk";
            return false;
        }
#endif
    }
    {
        const auto file = dir / "vfs" / "sync-pairs" / id / "archive.bin";
        std::ifstream in(file, std::ios::binary);
        std::vector<char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (bytes.size() < 24) {
            err = "the archive file is too small to damage";
            return false;
        }
        bytes[20] = static_cast<char>(static_cast<unsigned char>(bytes[20]) ^ 0x5au);
        bytes.push_back('Z');
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        if (!out) {
            err = "the archive file could not be rewritten";
            return false;
        }
    }
    {
        PairArchive damaged;
        if (!damaged.open(dir, local, phone, err, true))
            return false;
        media::fs::JournalState state;
        std::string damage;
        if (damaged.load(state, damage) || !state.corrupt) {
            err = "a damaged archive was treated as empty";
            return false;
        }
    }
    return true;
}

} // namespace pm::vfs::ops
