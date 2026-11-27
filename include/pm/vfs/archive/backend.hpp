#pragma once

#include <pm/vfs/backend.hpp>

#include <memory>

namespace pm::vfs::archive {

[[nodiscard]] std::shared_ptr<Backend> make_backend();

} // namespace pm::vfs::archive