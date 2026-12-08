#pragma once

/// P1 local sparse staging + journal (portable; no WinFsp types).
/// Letter host stays ReadOnlyVolume until Flush→commit is wired for a mount.

#include "pm/vfs/drive/types.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pm::vfs::drive {

enum class WriteState : std::uint8_t {
    Dirty = 0,
    Staged,
    Uploading,
    Committed,
    Conflict,
    Blocked,
    Failed,
};

/// Weak opened_version for P1.0 — mesh if_size + if_mtime (not a content id).
struct OpenedVersion {
    std::optional<std::uint64_t> size;
    std::optional<std::int64_t> mtime_ms;
    bool size_known = false;
    bool mtime_known = false;
};

struct CommitOptions {
    OpenedVersion expected;
    bool create_only = false;
    bool replace = false;
    std::string operation_id;
};

struct JournalRecord {
    std::string operation_id;
    MountId mount{};
    std::string uri;
    std::string drive_path;
    OpenedVersion opened{};
    WriteState state = WriteState::Dirty;
    std::filesystem::path stage_path;
    std::uint64_t size = 0;
    bool create_only = false;
    std::string error;
};

/// Layout under config_dir/vfs/drive/.
struct DriveWriteLayout {
    std::filesystem::path root;
    std::filesystem::path cache_read;
    std::filesystem::path cache_write;
    std::filesystem::path journal_pending;

    [[nodiscard]] static DriveWriteLayout under(const std::filesystem::path& config_dir);
    [[nodiscard]] bool ensure(std::string& err) const;
};

/// Sparse local stage for one open write session (fixture / later phone commit).
class WriteStage {
public:
    [[nodiscard]] static std::optional<WriteStage> create(const DriveWriteLayout& layout,
                                                          JournalRecord seed, std::string& err);

    [[nodiscard]] const JournalRecord& record() const noexcept { return record_; }
    [[nodiscard]] WriteState state() const noexcept { return record_.state; }

    [[nodiscard]] bool write_at(std::uint64_t offset, const void* data, std::size_t n,
                                std::string& err);
    [[nodiscard]] bool set_size(std::uint64_t size, std::string& err);
    [[nodiscard]] bool mark(WriteState next, std::string& err);
    [[nodiscard]] bool persist_journal(std::string& err) const;
    /// Copy stage over @p dest (optional size/mtime match). Marks Committed or Conflict/Failed.
    [[nodiscard]] bool commit_replace(const std::filesystem::path& dest, std::string& err);

private:
    JournalRecord record_{};
    std::filesystem::path journal_path_;
};

[[nodiscard]] const char* write_state_name(WriteState s) noexcept;

} // namespace pm::vfs::drive
