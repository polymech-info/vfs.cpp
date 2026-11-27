#pragma once

#include <pm/vfs/backend.hpp>

#include <memory>

namespace pm::vfs::local {

[[nodiscard]] std::shared_ptr<Backend> make_backend();

} // namespace pm::vfs::local
