#pragma once

#include <pm/vfs/backend.hpp>

#include <memory>

namespace pm::vfs::ftp {

[[nodiscard]] std::shared_ptr<Backend> make_backend();

} // namespace pm::vfs::ftp