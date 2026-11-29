#pragma once

#include "pm/vfs/backend.hpp"

#include <memory>
#include <mutex>

namespace pm::vfs {

struct RuntimeOptions {
    /// Reserved for feature / profile selection.
    bool enable_transfers = true;
};

/// Owned VFS runtime (backends + future transfer queue). Prefer this over
/// process globals; Tanit may keep one instance as an app choice.
class Runtime {
public:
    explicit Runtime(RuntimeOptions options = {});
    ~Runtime();

    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;

    BackendRegistry& backends() noexcept;
    const BackendRegistry& backends() const noexcept;

    [[nodiscard]] ListResult list(std::string_view uri, const OperationContext& ctx = {});
    [[nodiscard]] NodeResult stat(std::string_view uri, const OperationContext& ctx = {});
    [[nodiscard]] OpenReadResult open_read(std::string_view uri, const OperationContext& ctx = {});
    [[nodiscard]] MaterializeResult materialize(std::string_view uri,
                                                const OperationContext& ctx = {});
    [[nodiscard]] OpResult mkdir(std::string_view uri, const OperationContext& ctx = {});
    [[nodiscard]] OpResult touch(std::string_view uri, const OperationContext& ctx = {});
    [[nodiscard]] OpResult remove(std::string_view uri, bool recursive,
                                  const OperationContext& ctx = {});
    [[nodiscard]] OpResult relocate(std::string_view from, std::string_view to,
                                    const OperationContext& ctx = {});
    [[nodiscard]] OpResult open_write(std::string_view uri, const WriteOptions& options,
                                      std::string_view bytes, const OperationContext& ctx = {});

    void shutdown();

private:
    RuntimeOptions options_;
    BackendRegistry backends_;
    mutable std::mutex mu_;
    bool shutdown_ = false;
};

/// Migration facade — returns a process-wide Runtime created on first use.
Runtime& default_runtime();

} // namespace pm::vfs
