#include <pm/vfs/register_builtins.hpp>

#include <pm/vfs/archive/backend.hpp>
#include <pm/vfs/ftp/backend.hpp>
#include <pm/vfs/local/backend.hpp>
#include <pm/vfs/runtime.hpp>
#include <pm/vfs/ssh/backend.hpp>

#include <mutex>
#include <string_view>

namespace pm::vfs {
namespace {

std::mutex& registration_mutex()
{
    static std::mutex mu;
    return mu;
}

bool has_backend(const Runtime& runtime, std::string_view name)
{
    for (const auto& backend : runtime.backends().all()) {
        if (backend && backend->name() == name)
            return true;
    }
    return false;
}

} // namespace

void register_builtin_backends(Runtime& runtime)
{
    std::lock_guard lock(registration_mutex());
    if (!has_backend(runtime, "ftp"))
        runtime.backends().add(ftp::make_backend());
    if (!has_backend(runtime, "ssh"))
        runtime.backends().add(ssh::make_backend());
    if (!has_backend(runtime, "archive"))
        runtime.backends().add(archive::make_backend());
    // Local last: accepts empty / file schemes as a catch-all for Kind::None.
    if (!has_backend(runtime, "local"))
        runtime.backends().add(local::make_backend());
}

void ensure_transfer_backends()
{
    register_builtin_backends(default_runtime());
}

} // namespace pm::vfs