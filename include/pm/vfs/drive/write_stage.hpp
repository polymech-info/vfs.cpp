#pragma once

/// Local sparse staging + journal (portable; no WinFsp types).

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
    /// Crash or disconnect while Uploading — must reconcile before retry.
    CommitUnknown,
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
    /// True when open observed an existing object (including empty files).
    bool expected_exists = false;
};

struct CommitOptions {
    OpenedVersion expected;
    bool create_only = false;
    bool replace = false;
    std::string operation_id;
};

struct JournalRecord {
    static constexpr std::uint32_t k_schema_version = 2;

    std::uint32_t schema_version = k_schema_version;
    std::string operation_id;
    std::string mount_id;
    std::string uri;
    std::string drive_path;
    OpenedVersion opened{};
    /// Handle that owns this stage. Zero means a path-API stage (tests).
    std::uint64_t session_id = 0;
    std::uint64_t authorization_epoch = 0;
    WriteState state = WriteState::Dirty;
    /// Derived as layout.cache_write / (operation_id + ".stage") — not authoritative
    /// from journal absolute paths on reopen.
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
    /// @p publish_journal false keeps the stage file private until `note_seeded`.
    /// A crash before that leaves no recoverable edit.
    [[nodiscard]] static std::optional<WriteStage> create(const DriveWriteLayout& layout,
                                                          JournalRecord seed, std::string& err,
                                                          bool publish_journal = true);
    /// Record a finished seed and publish its journal. Size is the verified length.
    [[nodiscard]] bool note_seeded(std::uint64_t size, std::string& err);
    /// Reload a pending journal + stage file after crash / process restart.
    [[nodiscard]] static std::optional<WriteStage> reopen(const DriveWriteLayout& layout,
                                                          const std::filesystem::path& journal_path,
                                                          std::string& err);

    [[nodiscard]] const JournalRecord& record() const noexcept { return record_; }
    [[nodiscard]] WriteState state() const noexcept { return record_.state; }

    [[nodiscard]] bool write_at(std::uint64_t offset, const void* data, std::size_t n,
                                std::string& err);
    [[nodiscard]] bool set_size(std::uint64_t size, std::string& err);
    /// Bind this stage to the handle that opened it. A different session id conflicts.
    /// Does not replace an already-set opened version or create_only flag casually.
    [[nodiscard]] bool adopt(std::uint64_t session_id, std::uint64_t authorization_epoch,
                             const OpenedVersion& opened, bool create_only, std::string& err);
    [[nodiscard]] bool mark(WriteState next, std::string& err);
    /// Record the acknowledgement before releasing its stage and pending journal.
    [[nodiscard]] bool finish_commit(std::string& err);
    [[nodiscard]] bool persist_journal(std::string& err) const;
    /// Force a durable journal checkpoint (Flush / close).
    [[nodiscard]] bool checkpoint(std::string& err);
    /// Copy stage over @p dest (optional size/mtime match). Marks Committed or Conflict/Failed.
    [[nodiscard]] bool commit_replace(const std::filesystem::path& dest, std::string& err);

private:
    JournalRecord record_{};
    std::filesystem::path journal_path_;
    std::filesystem::path layout_cache_write_;
    /// Bytes written since last journal persist — avoids rewriting JSON every IRP.
    mutable std::uint64_t dirty_since_checkpoint_ = 0;
    static constexpr std::uint64_t k_checkpoint_bytes = 16ull * 1024ull * 1024ull;

    [[nodiscard]] bool writable_state(std::string& err) const;
    [[nodiscard]] bool persist_journal_now(std::string& err) const;
};

[[nodiscard]] const char* write_state_name(WriteState s) noexcept;

/// Outstanding / failed drive journals (tray / diagnostics surface).
struct WriteIssue {
    std::string operation_id;
    std::string uri;
    std::string drive_path;
    WriteState state = WriteState::Failed;
    std::string error;
};

/// Scan journal/pending for Conflict/Failed/Blocked/Uploading/CommitUnknown/Dirty/Staged.
[[nodiscard]] std::vector<WriteIssue> scan_write_issues(const DriveWriteLayout& layout);

/// Dirty / Staged journals can resume; CommitUnknown reserves the URI against replay.
[[nodiscard]] std::vector<WriteStage> load_recoverable_stages(const DriveWriteLayout& layout);

} // namespace pm::vfs::drive
