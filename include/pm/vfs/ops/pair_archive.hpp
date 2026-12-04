#pragma once

#include "fs/journal.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace pm::vfs::ops {

/// Stable endpoint. `account` is a device or login name. `root` is the folder.
/// A password and a current address are not part of this identity.
struct Endpoint {
    std::string backend;
    std::string account;
    std::string root;
};

/// Sorted identity of the two endpoints. Argument order does not change it.
/// Empty when either endpoint is not usable.
std::string pair_id(const Endpoint& left, const Endpoint& right);

/// True when `left` is stored as journal side A. Argument order does not change that.
bool archive_left_is_a(const Endpoint& left, const Endpoint& right);

/// Pair baseline at `config_dir/vfs/sync-pairs/<pair-id>/`.
/// `archive.bin` is the existing task journal. Side A is the sorted endpoint,
/// stored as the journal source. Closing the archive keeps the file.
class PairArchive {
public:
    PairArchive();
    ~PairArchive();
    PairArchive(const PairArchive&) = delete;
    PairArchive& operator=(const PairArchive&) = delete;

    /// `block` waits for another process. A non-blocking open fails at once.
    bool open(const std::filesystem::path& config_dir,
              const Endpoint& left,
              const Endpoint& right,
              std::string& err,
              bool block);

    const std::string& id() const { return id_; }
    const std::filesystem::path& directory() const { return dir_; }
    bool holds_lock() const { return locked_; }

    /// False when the file is damaged or the schema is not this one.
    /// A damaged archive is not an empty baseline.
    /// A schema 1 file loads with `legacy_timestamps` and is not a usable baseline.
    bool load(media::fs::JournalState& state, std::string& err);

    /// Keep `archive.bin.tnj1` and clear the live file so the next records use
    /// Unix nanoseconds. Does not delete synced files.
    bool retire_legacy(std::string& err);

    /// After both scans have succeeded, replace the schema 1 file with the
    /// records queued in this run. Restores the backup if the new file cannot
    /// be written. Does not delete synced files.
    bool replace_legacy(std::string& err);

    /// Observations follow the arguments passed to `open`, not sorted order.
    void record(std::string_view path, const media::fs::JournalSide& left, const media::fs::JournalSide& right);
    void forget(std::string_view path);

    /// Write pending records when the journal batch is due. `force` writes them now.
    bool checkpoint(std::string& err, bool force = false);

    bool flush(std::string& err);

private:
    void release();

    std::filesystem::path dir_;
    std::string id_;
    bool left_is_a_ = true;
    bool locked_ = false;
    media::fs::Journal journal_;
#if defined(_WIN32)
    void* handle_ = reinterpret_cast<void*>(static_cast<std::intptr_t>(-1));
#else
    int fd_ = -1;
#endif
};

bool pair_archive_self_test(const std::filesystem::path& dir, std::string& err);

} // namespace pm::vfs::ops
