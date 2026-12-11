#pragma once

#include <pm/vfs/archive/archive.hpp>
#include <pm/vfs/types.hpp>

#include <cstdio>

namespace pm::vfs::archive::detail {

struct MemberRead {
    const char* error_code = nullptr;
    std::string message;
    std::uint64_t size = 0;
    std::int64_t mtime = 0;
};

inline const char* stop_code(const OperationContext& ctx)
{
    switch (ctx.stop_reason()) {
    case OperationContext::Stop::Cancelled: return "ECANCELLED";
    case OperationContext::Stop::Revoked: return "EGRANT";
    default: return nullptr;
    }
}

/// Read one regular member into an already-owned file; never extracts archive paths.
MemberRead read_member(const Location& location, std::FILE* sink, const OperationContext& ctx);

} // namespace pm::vfs::archive::detail
