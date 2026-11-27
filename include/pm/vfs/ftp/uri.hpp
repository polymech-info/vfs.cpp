#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace pm::vfs::ftp {

/// `ftp://user:pw@host/pub` · `ftps://user@host:21/inbox`
struct Address {
    std::string scheme = "ftp";
    std::string host;
    std::string user;
    std::string password;
    int port = 0;
    std::string path;
    std::vector<std::string> segments;
};

[[nodiscard]] bool is_ftp_uri(std::string_view uri) noexcept;
[[nodiscard]] bool is_ftp_uri(std::wstring_view uri) noexcept;
[[nodiscard]] bool parse(std::string_view uri, Address& out);
[[nodiscard]] std::string format(const Address& address);
[[nodiscard]] bool is_filesystem_root(const Address& address) noexcept;
void set_remote_path(Address& address, std::string_view remote_path);
[[nodiscard]] Address parent_of(const Address& address);
[[nodiscard]] std::string join_remote_path(
    std::string_view parent,
    std::string_view child);

} // namespace pm::vfs::ftp
