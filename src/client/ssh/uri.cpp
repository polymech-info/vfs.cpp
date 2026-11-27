#include <pm/vfs/ssh/uri.hpp>

#include "string/string_utils.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>

namespace pm::vfs::ssh {
namespace {


void split_segments(std::string_view text, std::vector<std::string>& out)
{
    std::string current;
    for (char ch : text) {
        if (ch == '/' || ch == '\\') {
            if (!current.empty() && current != "." && current != "..")
                out.push_back(std::move(current));
            current.clear();
            continue;
        }
        current.push_back(ch);
    }
    if (!current.empty() && current != "." && current != "..")
        out.push_back(std::move(current));
}

std::string pct_decode(std::string_view in)
{
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            const auto hex = [](char c) -> int {
                if (c >= '0' && c <= '9')
                    return c - '0';
                if (c >= 'a' && c <= 'f')
                    return c - 'a' + 10;
                if (c >= 'A' && c <= 'F')
                    return c - 'A' + 10;
                return -1;
            };
            const int hi = hex(in[i + 1]);
            const int lo = hex(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(in[i]);
    }
    return out;
}

std::string pct_encode(std::string_view in)
{
    constexpr char k_hex[] = "0123456789ABCDEF";
    std::string out;
    for (const unsigned char c : in) {
        const bool keep = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
            || (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_'
            || c == '~';
        if (keep) {
            out.push_back(static_cast<char>(c));
            continue;
        }
        out.push_back('%');
        out.push_back(k_hex[c >> 4]);
        out.push_back(k_hex[c & 0x0f]);
    }
    return out;
}

void apply_segments_to_path(Address& address)
{
    address.path.clear();
    if (address.segments.empty())
        return;
    address.path = "/";
    for (size_t i = 0; i < address.segments.size(); ++i) {
        if (i > 0)
            address.path += '/';
        address.path += address.segments[i];
    }
}

} // namespace

void set_remote_path(Address& address, std::string_view remote_path)
{
    address.segments.clear();
    address.path.clear();
    if (remote_path.empty() || remote_path == ".")
        return;

    std::string norm;
    norm.append(remote_path.data(), remote_path.size());
    for (char& ch : norm) {
        if (ch == '\\')
            ch = '/';
    }
    while (norm.size() > 1 && norm.back() == '/')
        norm.pop_back();
    if (norm == "/") {
        address.path = "/";
        return;
    }
    split_segments(norm, address.segments);
    apply_segments_to_path(address);
}

bool is_filesystem_root(const Address& address) noexcept
{
    return address.path == "/" && address.segments.empty();
}

bool is_ssh_uri(std::string_view uri) noexcept
{
    return media::strutil::starts_with_ascii_ci(uri, "ssh://")
        || media::strutil::starts_with_ascii_ci(uri, "sftp://");
}

bool is_ssh_uri(std::wstring_view uri) noexcept
{
    return media::strutil::starts_with_ascii_ci(uri, "ssh://")
        || media::strutil::starts_with_ascii_ci(uri, "sftp://");
}

bool parse(std::string_view uri, Address& out)
{
    out = {};
    if (media::strutil::starts_with_ascii_ci(uri, "sftp://")) {
        out.scheme = "sftp";
        uri.remove_prefix(7);
    } else if (media::strutil::starts_with_ascii_ci(uri, "ssh://")) {
        out.scheme = "ssh";
        uri.remove_prefix(6);
    } else {
        return false;
    }

    std::string remainder(uri);
    if (remainder.empty())
        return false;

    // `ssh:///var` — empty host, absolute remote path (address bar).
    if (remainder.front() == '/' || remainder.front() == '\\') {
        set_remote_path(out, remainder);
        return !out.path.empty();
    }

    const auto slash = remainder.find_first_of("/\\");
    std::string authority = slash == std::string::npos
        ? remainder
        : remainder.substr(0, slash);
    const bool rooted = slash != std::string::npos;
    std::string tail = slash == std::string::npos
        ? std::string{}
        : remainder.substr(slash + 1);
    while (!tail.empty() && (tail.back() == '/' || tail.back() == '\\'))
        tail.pop_back();

    const auto at = authority.rfind('@');
    if (at != std::string::npos) {
        const std::string userinfo = authority.substr(0, at);
        authority = authority.substr(at + 1);
        const auto colon = userinfo.find(':');
        if (colon == std::string::npos) {
            out.user = pct_decode(userinfo);
        } else {
            out.user = pct_decode(userinfo.substr(0, colon));
            out.password = pct_decode(userinfo.substr(colon + 1));
        }
    }
    const auto colon = authority.rfind(':');
    if (colon != std::string::npos && colon + 1 < authority.size()) {
        try {
            const unsigned long port = std::stoul(authority.substr(colon + 1));
            if (port >= 1 && port <= 65535) {
                out.port = static_cast<int>(port);
                authority.resize(colon);
            }
        } catch (...) {
        }
    }
    out.host = media::strutil::lower_ascii(std::move(authority));
    if (out.host.empty())
        return false;

    if (rooted)
        set_remote_path(out, tail.empty() ? "/" : "/" + tail);
    return true;
}

std::string format(const Address& address)
{
    std::string uri = address.scheme == "sftp" ? "sftp://" : "ssh://";
    if (!address.user.empty()) {
        uri += pct_encode(address.user);
        if (!address.password.empty()) {
            uri += ':';
            uri += pct_encode(address.password);
        }
        uri += '@';
    }
    uri += address.host;
    if (address.port > 0 && address.port != 22) {
        uri += ':';
        uri += std::to_string(address.port);
    }
    if (address.path == "/") {
        uri += '/';
    } else if (!address.path.empty()) {
        if (address.path.front() != '/')
            uri += '/';
        uri += address.path;
    }
    return uri;
}

bool looks_like_file(const Address& address) noexcept
{
    (void)address;
    // Do not treat “has a dot” as a file. Vhost dirs are `foo.org`.
    // Folder vs file comes from SFTP `is_dir`. Address-bar file leaves use
    // `is_centre_preview_path` in the UI.
    return false;
}

Address parent_of(const Address& address)
{
    Address parent = address;
    if (parent.segments.empty()) {
        set_remote_path(parent, "/");
        return parent;
    }
    parent.segments.pop_back();
    if (parent.segments.empty())
        set_remote_path(parent, "/");
    else
        apply_segments_to_path(parent);
    return parent;
}

std::string join_remote_path(std::string_view parent, std::string_view child)
{
    std::string out;
    if (!parent.empty())
        out.append(parent.data(), parent.size());
    if (child.empty())
        return out;
    if (!out.empty() && out.back() != '/')
        out += '/';
    out.append(child.data(), child.size());
    return out;
}

} // namespace pm::vfs::ssh
