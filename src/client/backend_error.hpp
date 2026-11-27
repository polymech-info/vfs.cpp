#pragma once

#include <pm/vfs/error.hpp>
#include <pm/vfs/ftp/client.hpp>
#include <pm/vfs/ssh/client.hpp>

#include <string>
#include <string_view>

namespace pm::vfs::detail {

[[nodiscard]] inline Error error_from_ssh(ssh::FailKind fail, std::string_view message)
{
    switch (fail) {
    case ssh::FailKind::Denied:
        return Error::make("EACCES", std::string(message));
    case ssh::FailKind::Missing:
        return Error::make("ENOENT", std::string(message));
    case ssh::FailKind::NoSpace:
        return Error::make("ENOSPC", std::string(message));
    case ssh::FailKind::Other:
    case ssh::FailKind::None:
        break;
    }
  return Error::make("EIO", message.empty() ? "ssh operation failed" : std::string(message));
}

[[nodiscard]] inline Error error_from_ftp(ftp::FailKind fail, std::string_view message)
{
    switch (fail) {
    case ftp::FailKind::Denied:
        return Error::make("EACCES", std::string(message));
    case ftp::FailKind::Missing:
        return Error::make("ENOENT", std::string(message));
    case ftp::FailKind::NoSpace:
        return Error::make("ENOSPC", std::string(message));
    case ftp::FailKind::Other:
    case ftp::FailKind::None:
        break;
    }
    return Error::make("EIO", message.empty() ? "ftp operation failed" : std::string(message));
}

[[nodiscard]] inline OpResult op_from_ssh(const ssh::OpResult& op)
{
    OpResult out;
    if (op.ok)
        return out;
    out.error = error_from_ssh(op.fail, op.err);
    return out;
}

[[nodiscard]] inline OpResult op_from_ftp(const ftp::OpResult& op)
{
    OpResult out;
    if (op.ok)
        return out;
    out.error = error_from_ftp(op.fail, op.err);
    return out;
}

[[nodiscard]] inline NodeResult node_from_ssh_stat(const ssh::StatResult& st)
{
    NodeResult out;
    if (!st.ok) {
        out.error = error_from_ssh(st.fail, st.err);
        return out;
    }
    if (!st.exists)
        return out;
    out.node.type = st.is_dir ? "dir" : "file";
    out.node.size = st.size;
    out.node.mtime = st.mtime;
    return out;
}

[[nodiscard]] inline NodeResult node_from_ftp_stat(const ftp::StatResult& st)
{
    NodeResult out;
    if (!st.ok) {
        out.error = error_from_ftp(st.fail, st.err);
        return out;
    }
    if (!st.exists)
        return out;
    out.node.type = st.is_dir ? "dir" : "file";
    out.node.size = st.size;
    out.node.mtime = st.mtime;
    return out;
}

} // namespace pm::vfs::detail