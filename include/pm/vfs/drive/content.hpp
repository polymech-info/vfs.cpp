#pragma once

#include "pm/vfs/drive/types.hpp"
#include "pm/vfs/drive/write_stage.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace pm::vfs {
class Runtime;
}

namespace pm::vfs::drive {

struct ContentStat {
    bool ok = false;
    DriveStatus status = DriveStatus::NotFound;
    bool exists = false;
    bool is_dir = false;
    /// Only meaningful when @ref size_known.
    std::uint64_t size = 0;
    bool size_known = false;
    std::optional<std::int64_t> mtime_ms;
};

struct ContentList {
    DriveStatus status = DriveStatus::NotFound;
    std::vector<DirEntry> entries;
};

struct ContentRead {
    DriveStatus status = DriveStatus::NotFound;
    std::vector<std::uint8_t> bytes;
    /// True when @c status is Ok and no more bytes exist at/after the request.
    bool eof = false;
};

/// Hints from Session handles / list cache — avoid redundant phone stats.
struct ContentReadHints {
    std::optional<std::uint64_t> known_size;
    std::optional<std::int64_t> known_mtime_ms;
};

struct ContentOp {
    DriveStatus status = DriveStatus::NotSupported;
    std::string detail;
    /// Authoritative size after a successful write/flush when known.
    std::optional<std::uint64_t> size;
    std::optional<std::int64_t> mtime_ms;
};

/// What a handle observed at open, carried through write/flush into the commit.
/// `session_id` 0 keeps URI-keyed stages for the path API and tests.
struct ContentCommit {
    OpenedVersion expected{};
    bool create_only = false;
    std::uint64_t session_id = 0;
    std::uint64_t authorization_epoch = 0;
};

/// Volume capacity for a mount URI (`disk_info` or phone `/v1/vfs/disk`).
struct ContentDisk {
    DriveStatus status = DriveStatus::NotSupported;
    std::string detail;
    std::uint64_t total = 0;
    std::uint64_t free = 0;
    std::uint64_t available = 0;
    std::uint64_t used = 0;
    std::string root;
    std::string label;
    std::string file_system;
    std::string kind;
    bool known = false;
};

/// Bytes behind a mount. Session talks to this after Namespace resolves a URI.
/// Fixture / Runtime / CMS / phone adapters implement it. Keep WinFsp out.
class DriveContent {
public:
    virtual ~DriveContent() = default;
    [[nodiscard]] virtual ContentList list(std::string_view uri) = 0;
    [[nodiscard]] virtual ContentStat stat(std::string_view uri) = 0;
    [[nodiscard]] virtual ContentRead read(std::string_view uri, std::uint64_t offset,
                                           std::uint64_t length,
                                           const ContentReadHints& hints = {}) = 0;
    /// Drop sticky read streams (grant revoke / catalog change).
    virtual void invalidate_streams(std::string_view /*peer_or_empty*/ = {}) {}

    /// Volume that contains this mount. Default NotSupported (CMS / unknown).
    [[nodiscard]] virtual ContentDisk disk(std::string_view /*uri*/)
    {
        return {};
    }

    /// P1 mutations — default NotSupported (phone Runtime stays RO until wired).
    [[nodiscard]] virtual ContentOp create_file(std::string_view /*uri*/, bool /*exclusive*/)
    {
        return {};
    }
    [[nodiscard]] virtual ContentOp create_directory(std::string_view /*uri*/)
    {
        return {};
    }
    [[nodiscard]] virtual ContentOp write(std::string_view /*uri*/, std::uint64_t /*offset*/,
                                          const void* /*data*/, std::size_t /*n*/,
                                          const ContentCommit& /*commit*/ = {})
    {
        return {};
    }
    [[nodiscard]] virtual ContentOp set_size(std::string_view /*uri*/, std::uint64_t /*size*/,
                                             const ContentCommit& /*commit*/ = {})
    {
        return {};
    }
    /// A committed stage returns its logical size (including zero). A clean
    /// existing-file handle succeeds without a size: nothing was published.
    [[nodiscard]] virtual ContentOp flush(std::string_view /*uri*/,
                                          const ContentCommit& /*commit*/ = {})
    {
        return {};
    }
    [[nodiscard]] virtual ContentOp remove(std::string_view /*uri*/) { return {}; }
    [[nodiscard]] virtual ContentOp rename(std::string_view /*from*/, std::string_view /*to*/,
                                           bool /*replace*/)
    {
        return {};
    }
};

/// Map `vfs://…` URI prefixes to local directories (P0 fixture / tests).
/// With @ref enable_writes, mutations stage under config_dir then commit locally.
class LocalTreeContent final : public DriveContent {
public:
    void bind(std::string uri_prefix, std::filesystem::path root);
    /// Enable sparse staging + local commit (fixture P1). @p config_dir → vfs/drive/.
    void enable_writes(const std::filesystem::path& config_dir);
    /// True when a bind prefix matches @p uri (does not validate the local path).
    [[nodiscard]] bool matches_bind(std::string_view uri) const;
    /// True when @p uri resolves inside a bound root (jailed).
    [[nodiscard]] bool has_bind(std::string_view uri) const;
    [[nodiscard]] ContentList list(std::string_view uri) override;
    [[nodiscard]] ContentStat stat(std::string_view uri) override;
    [[nodiscard]] ContentRead read(std::string_view uri, std::uint64_t offset,
                                   std::uint64_t length,
                                   const ContentReadHints& hints = {}) override;
    [[nodiscard]] ContentDisk disk(std::string_view uri) override;
    [[nodiscard]] ContentOp create_file(std::string_view uri, bool exclusive) override;
    [[nodiscard]] ContentOp create_directory(std::string_view uri) override;
    [[nodiscard]] ContentOp write(std::string_view uri, std::uint64_t offset, const void* data,
                                  std::size_t n, const ContentCommit& commit = {}) override;
    [[nodiscard]] ContentOp set_size(std::string_view uri, std::uint64_t size,
                                     const ContentCommit& commit = {}) override;
    [[nodiscard]] ContentOp flush(std::string_view uri, const ContentCommit& commit = {}) override;
    [[nodiscard]] ContentOp remove(std::string_view uri) override;
    [[nodiscard]] ContentOp rename(std::string_view from, std::string_view to, bool replace) override;

private:
    struct Binding {
        std::string prefix;
        std::filesystem::path root;
    };
    [[nodiscard]] bool resolve(std::string_view uri, std::filesystem::path& out,
                               DriveStatus& status) const;
    /// @p final_size, when set on a new stage, is how many source bytes to keep.
    /// Zero does not copy the source file.
    [[nodiscard]] ContentOp ensure_stage_locked(std::string_view uri, const ContentCommit& commit,
                                                std::optional<std::uint64_t> final_size = std::nullopt);
    [[nodiscard]] ContentOp ok_op() const;
    [[nodiscard]] ContentOp fail_op(DriveStatus status, std::string detail = {}) const;
    std::vector<Binding> binds_;
    std::optional<DriveWriteLayout> write_layout_;
    mutable std::mutex write_mu_;
    std::unordered_map<std::string, WriteStage> stages_;
};

/// Optional phone `/v1/vfs/disk` hook (installed by tanit-drive host). Keeps
/// `phone_vfs_client` out of the portable drive library link.
using PhoneDiskQuery = ContentDisk (*)(std::string_view uri);
void set_phone_disk_query(PhoneDiskQuery fn);
[[nodiscard]] PhoneDiskQuery phone_disk_query() noexcept;

/// Live backends through @ref pm::vfs::Runtime (node / CMS / builtins).
/// Holds shared ownership of Runtime so HostState destruction order is safe.
class RuntimeDriveContent final : public DriveContent {
public:
    explicit RuntimeDriveContent(std::shared_ptr<Runtime> runtime);
    ~RuntimeDriveContent() override;
    RuntimeDriveContent(const RuntimeDriveContent&) = delete;
    RuntimeDriveContent& operator=(const RuntimeDriveContent&) = delete;

    /// Stage under config_dir then Flush→Runtime open_write (phone if_size+if_mtime).
    void enable_writes(const std::filesystem::path& config_dir);

    [[nodiscard]] ContentList list(std::string_view uri) override;
    [[nodiscard]] ContentStat stat(std::string_view uri) override;
    [[nodiscard]] ContentRead read(std::string_view uri, std::uint64_t offset,
                                   std::uint64_t length,
                                   const ContentReadHints& hints = {}) override;
    [[nodiscard]] ContentDisk disk(std::string_view uri) override;

    void invalidate_streams(std::string_view peer_or_empty = {}) override;
    [[nodiscard]] ContentOp create_file(std::string_view uri, bool exclusive) override;
    [[nodiscard]] ContentOp create_directory(std::string_view uri) override;
    [[nodiscard]] ContentOp write(std::string_view uri, std::uint64_t offset, const void* data,
                                  std::size_t n, const ContentCommit& commit = {}) override;
    [[nodiscard]] ContentOp set_size(std::string_view uri, std::uint64_t size,
                                     const ContentCommit& commit = {}) override;
    [[nodiscard]] ContentOp flush(std::string_view uri, const ContentCommit& commit = {}) override;
    [[nodiscard]] ContentOp remove(std::string_view uri) override;
    [[nodiscard]] ContentOp rename(std::string_view from, std::string_view to, bool replace) override;

private:
    struct StreamCache;
    /// One file. Network work holds this mutex and not `write_mu_`.
    struct StageSlot {
        std::mutex mu;
        std::optional<WriteStage> stage;
        std::atomic<bool> has_stage{false};
    };
    [[nodiscard]] std::shared_ptr<StageSlot> claim_slot(const std::string& key);
    [[nodiscard]] std::shared_ptr<StageSlot> find_slot(const std::string& key) const;
    void release_if_idle(const std::string& key, const std::shared_ptr<StageSlot>& slot);
    [[nodiscard]] std::uint64_t stream_generation(const std::string& key) const;
    void bump_stream(const std::string& key);
    [[nodiscard]] ContentOp flush_locked(StageSlot& slot, std::string_view uri,
                                         const ContentCommit& commit);
    /// @p final_size, when set on a new stage, is how many existing bytes to keep.
    /// Zero skips the remote read. CommitUnknown is never retired here.
    /// Caller holds `slot.mu`.
    [[nodiscard]] ContentOp ensure_stage_locked(StageSlot& slot, std::string_view uri,
                                                const ContentCommit& commit,
                                                std::optional<std::uint64_t> final_size = std::nullopt);
    [[nodiscard]] ContentOp ok_op() const;
    [[nodiscard]] ContentOp fail_op(DriveStatus status, std::string detail = {}) const;
    /// Copy exactly @p expect remote bytes into the stage file. No journal write.
    [[nodiscard]] bool seed_stage_from_remote(WriteStage& stage, std::string_view uri,
                                              std::uint64_t expect, std::string& err);
    std::shared_ptr<Runtime> runtime_;
    /// Sticky OpenedRead streams — own mutex; not covered by PeerGate alone.
    std::unique_ptr<StreamCache> streams_;
    std::optional<DriveWriteLayout> write_layout_;
    mutable std::mutex write_mu_;
    std::unordered_map<std::string, std::shared_ptr<StageSlot>> stages_;
    mutable std::mutex stream_gen_mu_;
    std::unordered_map<std::string, std::uint64_t> stream_gen_;
};

/// Fixture binds win; otherwise @p fallback (usually RuntimeDriveContent).
/// Production mounts must not construct this with live Runtime + fixture binds.
class OverlayContent final : public DriveContent {
public:
    OverlayContent(std::shared_ptr<LocalTreeContent> local,
                   std::shared_ptr<DriveContent> fallback);
    [[nodiscard]] LocalTreeContent* local() const noexcept { return local_.get(); }
    [[nodiscard]] ContentList list(std::string_view uri) override;
    [[nodiscard]] ContentStat stat(std::string_view uri) override;
    [[nodiscard]] ContentRead read(std::string_view uri, std::uint64_t offset,
                                   std::uint64_t length,
                                   const ContentReadHints& hints = {}) override;
    [[nodiscard]] ContentDisk disk(std::string_view uri) override;
    void invalidate_streams(std::string_view peer_or_empty = {}) override;
    [[nodiscard]] ContentOp create_file(std::string_view uri, bool exclusive) override;
    [[nodiscard]] ContentOp create_directory(std::string_view uri) override;
    [[nodiscard]] ContentOp write(std::string_view uri, std::uint64_t offset, const void* data,
                                  std::size_t n, const ContentCommit& commit = {}) override;
    [[nodiscard]] ContentOp set_size(std::string_view uri, std::uint64_t size,
                                     const ContentCommit& commit = {}) override;
    [[nodiscard]] ContentOp flush(std::string_view uri, const ContentCommit& commit = {}) override;
    [[nodiscard]] ContentOp remove(std::string_view uri) override;
    [[nodiscard]] ContentOp rename(std::string_view from, std::string_view to, bool replace) override;

private:
    std::shared_ptr<LocalTreeContent> local_;
    std::shared_ptr<DriveContent> fallback_;
};

} // namespace pm::vfs::drive
