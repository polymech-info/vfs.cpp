#pragma once

#include <pm/vfs/backend.hpp>

#include <memory>

namespace pm::vfs::ssh {

[[nodiscard]] std::shared_ptr<Backend> make_backend();

} // namespace pm::vfs::ssh