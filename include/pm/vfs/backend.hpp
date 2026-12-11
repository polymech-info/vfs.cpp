#pragma once

#include "pm/vfs/error.hpp"
#include "pm/vfs/store.hpp"
#include "pm/vfs/types.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pm::vfs {

struct Location {
    std::string uri;
    std::string scheme;
    std::string authority;
    std::string path;
};

struct Capabilities {
    bool list = false;
    bool stat = false;
    bool read = false;
    bool write = false;
    bool mkdir = false;
    bool touch = false;
    bool remove = false;
    bool relocate = false;
};

struct WriteOptions {
    bool overwrite = false;
    bool exclusive = false;
    /// P1.0 conditional replace (`if_size` + `if_mtime`). Both or neither.
    std::optional<std::uint64_t> if_size;
    std::optional<std::int64_t> if_mtime_ms;
    /// When set, stream this local stage file instead of the @c bytes argument.
    std::string stage_path;
    /// Client operation id for server ledger dedupe (`X-Tanit-Op`).
    std::string operation_id;
};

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
