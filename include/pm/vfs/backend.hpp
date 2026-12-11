#pragma once

#include "pm/vfs/error.hpp"
#include "pm/vfs/store.hpp"
#include "pm/vfs/types.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace pm::vfs {

struct Location {
    std::string uri;
    std::string scheme;
    std::string authority;
    std::string path;
};

/// Where a destination condition is checked. A receiver check is not a
/// filesystem CAS against unrelated writers; a client preflight races upload.
enum class WriteCheck { Unsupported, ClientPreflight, Receiver };
/// BoundedPeerLedger is retry of the same request while the peer retains its
/// result, not durable exactly-once delivery or verification of body identity.
enum class WriteReplay { None, BoundedPeerLedger };

struct WriteCapabilities {
    bool unconditional = false;
    WriteCheck create = WriteCheck::Unsupported;
    WriteCheck replace_if_version = WriteCheck::Unsupported;
    bool stage_file = false;
    WriteReplay replay = WriteReplay::None;
};

inline constexpr WriteCapabilities unconditional_bytes{true};
inline constexpr WriteCapabilities preflight_upload{
    true, WriteCheck::ClientPreflight, WriteCheck::ClientPreflight, true};
inline constexpr WriteCapabilities conditional_peer_upload{
    false, WriteCheck::Receiver, WriteCheck::Receiver, true, WriteReplay::BoundedPeerLedger};

struct Capabilities {
    bool list = false;
    bool stat = false;
    bool read = false;
    bool write = false;
    bool mkdir = false;
    bool touch = false;
    bool remove = false;
    bool relocate = false;
    /// Only explicitly advertised guarantees; `write` alone implies none.
    WriteCapabilities writes;
};

struct WriteOptions {
    bool overwrite = false;
    bool exclusive = false;
    /// P1.0 conditional replace (`if_size` + `if_mtime`). Both or neither.
    std::optional<std::uint64_t> if_size;
    std::optional<std::int64_t> if_mtime_ms;
    /// When set, stream this local stage file instead of the @c bytes argument.
    std::string stage_path;
    /// Advisory client id. Only a backend advertising replay can deduplicate it.
    std::string operation_id;
};

/// Convert legacy flags once. Historically empty options mean upsert for
/// unconditional backends, but create-only for a conditional peer.
[[nodiscard]] inline std::variant<CommitGuard, Error>
resolve_write(const WriteOptions& opts, const WriteCapabilities& support)
{
    if (opts.if_size.has_value() != opts.if_mtime_ms.has_value())
        return Error::make("EINVAL", "if_size and if_mtime must both be set");
    if (opts.exclusive && (opts.overwrite || opts.if_size))
        return Error::make("EINVAL", "exclusive create cannot overwrite or match a version");
    if (!opts.stage_path.empty() && !support.stage_file)
        return Error::make("ENOSYS", "staged write is not supported");
    if (opts.if_size) {
        if (support.replace_if_version == WriteCheck::Unsupported)
            return Error::make("ENOSYS", "version-checked replace is not supported");
        return CommitGuard{CommitCondition::MustMatchVersion, *opts.if_size, *opts.if_mtime_ms, {}};
    }
    if (opts.exclusive || (!opts.overwrite && !support.unconditional)) {
        if (support.create == WriteCheck::Unsupported)
            return Error::make("ENOSYS", "create-only write is not supported");
        return CommitGuard{CommitCondition::MustNotExist, 0, 0, {}};
    }
    if (!support.unconditional)
        return Error::make("EACCES", "overwrite requires a destination version");
    return CommitGuard{};
}

/// For preflight-only backends: stat must return ENOENT on absence and mtime
/// in Unix milliseconds. Never use this as a substitute for a receiver guard.
[[nodiscard]] inline Error check_write_preflight(const CommitGuard& guard, const NodeResult& stat)
{
    if (guard.condition == CommitCondition::Any)
        return {};
    if (guard.condition == CommitCondition::MustNotExist) {
        if (!stat.error)
            return Error::make("EEXIST", "file exists");
        return stat.error.code == "ENOENT" ? Error{} : stat.error;
    }
    if (stat.error)
        return stat.error;
    constexpr auto version_fields = META_SIZE | META_MTIME;
    if ((stat.node.metadata_valid & version_fields) != version_fields
        || stat.node.size != guard.size || stat.node.mtime != guard.mtime_ms)
        return Error::make("ESTALE", "the file changed since it was opened");
    return {};
}

struct OpResult {
    Error error;
    Node node;
};

/// Storage backend. Unsupported ops return a clear error — do not fake success.
class Backend {
public:
    virtual ~Backend() = default;

    [[nodiscard]] virtual std::string_view name() const noexcept = 0;
    /// True when this backend owns @p location.
    [[nodiscard]] virtual bool accepts(const Location& location) const = 0;

    [[nodiscard]] virtual Capabilities capabilities(const Location&) = 0;
    [[nodiscard]] virtual ListResult list(const Location&, const OperationContext& = {}) = 0;
    [[nodiscard]] virtual NodeResult stat(const Location&, const OperationContext& = {}) = 0;
    [[nodiscard]] virtual OpenReadResult open_read(const Location&,
                                                   const OperationContext& = {}) = 0;
    /// Stage a local filesystem path for callers that cannot stream (external
    /// viewers, codecs that need a path). Default is unsupported — backends
    /// that can only stream must not fake this via repeated Range GETs.
    [[nodiscard]] virtual MaterializeResult materialize(const Location&,
                                                        const OperationContext& = {})
    {
        MaterializeResult r;
        r.error = Error::make("ENOSYS", "materialize is not supported");
        return r;
    }
    [[nodiscard]] virtual OpResult open_write(const Location&, const WriteOptions&,
                                              std::string_view /*bytes*/,
                                              const OperationContext& = {})
    {
        OpResult r;
        r.error = Error::make("ENOSYS", "write is not supported");
        return r;
    }
    [[nodiscard]] virtual OpResult mkdir(const Location&, const OperationContext& = {})
    {
        OpResult r;
        r.error = Error::make("ENOSYS", "mkdir is not supported");
        return r;
    }
    [[nodiscard]] virtual OpResult touch(const Location&, const OperationContext& = {})
    {
        OpResult r;
        r.error = Error::make("ENOSYS", "touch is not supported");
        return r;
    }
    [[nodiscard]] virtual OpResult remove(const Location&, bool /*recursive*/,
                                          const OperationContext& = {})
    {
        OpResult r;
        r.error = Error::make("ENOSYS", "remove is not supported");
        return r;
    }
    [[nodiscard]] virtual OpResult relocate(const Location& /*from*/, const Location& /*to*/,
                                            const OperationContext& = {})
    {
        OpResult r;
        r.error = Error::make("ENOSYS", "relocate is not supported");
        return r;
    }
};

class BackendRegistry {
public:
    void add(std::shared_ptr<Backend> backend);
    [[nodiscard]] Backend* resolve(const Location& location) const;
    [[nodiscard]] const std::vector<std::shared_ptr<Backend>>& all() const noexcept;

private:
    std::vector<std::shared_ptr<Backend>> backends_;
};

[[nodiscard]] Location location_from_uri(std::string_view uri);

} // namespace pm::vfs
