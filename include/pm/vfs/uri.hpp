#pragma once

#if defined(PM_COMMONS_PROVIDES_IS_HTTP_URL)
#include "string/string_utils.hpp"
#else
#include "string_utils.hpp"
#endif

#include <cctype>
#include <string>
#include <string_view>
#include <vector>

namespace pm::vfs {

namespace detail {

[[nodiscard]] inline std::string lower_ascii_mount(std::string text)
{
    for (char& ch : text) {
        if (ch >= 'A' && ch <= 'Z')
            ch = static_cast<char>(ch - 'A' + 'a');
    }
    return text;
}

} // namespace detail

/// Virtual location scheme. `None` is a local path, `http(s)`, or anything else.
enum class Kind { None, Vfs, Mtp, Ssh, Ftp, Archive };

[[nodiscard]] inline Kind classify(std::string_view uri) noexcept
{
    if (media::strutil::starts_with_ascii_ci(uri, "ssh://")
        || media::strutil::starts_with_ascii_ci(uri, "sftp://"))
        return Kind::Ssh;
    if (media::strutil::starts_with_ascii_ci(uri, "ftp://")
        || media::strutil::starts_with_ascii_ci(uri, "ftps://"))
        return Kind::Ftp;
    if (media::strutil::starts_with_ascii_ci(uri, "mtp://"))
        return Kind::Mtp;
    if (media::strutil::starts_with_ascii_ci(uri, "vfs://"))
        return Kind::Vfs;
    if (media::strutil::starts_with_ascii_ci(uri, "archive:"))
        return Kind::Archive;
    return Kind::None;
}

[[nodiscard]] inline Kind classify(std::wstring_view uri) noexcept
{
    if (media::strutil::starts_with_ascii_ci(uri, "ssh://")
        || media::strutil::starts_with_ascii_ci(uri, "sftp://"))
        return Kind::Ssh;
    if (media::strutil::starts_with_ascii_ci(uri, "ftp://")
        || media::strutil::starts_with_ascii_ci(uri, "ftps://"))
        return Kind::Ftp;
    if (media::strutil::starts_with_ascii_ci(uri, "mtp://"))
        return Kind::Mtp;
    if (media::strutil::starts_with_ascii_ci(uri, "vfs://"))
        return Kind::Vfs;
    if (media::strutil::starts_with_ascii_ci(uri, "archive:"))
        return Kind::Archive;
    return Kind::None;
}

[[nodiscard]] inline bool is_vfs_uri(std::string_view uri) noexcept
{
    return classify(uri) == Kind::Vfs;
}
[[nodiscard]] inline bool is_vfs_uri(std::wstring_view uri) noexcept
{
    return classify(uri) == Kind::Vfs;
}
[[nodiscard]] inline bool is_mtp_uri(std::string_view uri) noexcept
{
    return classify(uri) == Kind::Mtp;
}
[[nodiscard]] inline bool is_mtp_uri(std::wstring_view uri) noexcept
{
    return classify(uri) == Kind::Mtp;
}
[[nodiscard]] inline bool is_ssh_uri(std::string_view uri) noexcept
{
    return classify(uri) == Kind::Ssh;
}
[[nodiscard]] inline bool is_ssh_uri(std::wstring_view uri) noexcept
{
    return classify(uri) == Kind::Ssh;
}
[[nodiscard]] inline bool is_ftp_uri(std::string_view uri) noexcept
{
    return classify(uri) == Kind::Ftp;
}
[[nodiscard]] inline bool is_ftp_uri(std::wstring_view uri) noexcept
{
    return classify(uri) == Kind::Ftp;
}

/// vfs | mtp | ssh | ftp | archive — paste / drop must not treat as a local path.
[[nodiscard]] inline bool is_remote_uri(std::string_view uri) noexcept
{
    return classify(uri) != Kind::None;
}
[[nodiscard]] inline bool is_remote_uri(std::wstring_view uri) noexcept
{
    return classify(uri) != Kind::None;
}

/// Recycle Bin is a local Windows Shell operation. vfs, ssh, ftp, mtp, and
/// archive URIs unlink; the queue refuses recycle for those sources.
[[nodiscard]] inline bool can_recycle(std::string_view uri) noexcept
{
#if defined(_WIN32)
    return classify(uri) == Kind::None;
#else
    (void)uri;
    return false;
#endif
}
[[nodiscard]] inline bool can_recycle(std::wstring_view uri) noexcept
{
#if defined(_WIN32)
    return classify(uri) == Kind::None;
#else
    (void)uri;
    return false;
#endif
}

/// `vfs:` found at the start, or after a slash (`cwd\vfs:\mount\file`).
/// Returns the index of `v`, or npos.
template <typename Char>
[[nodiscard]] inline std::size_t find_vfs_scheme(std::basic_string_view<Char> text) noexcept
{
    for (std::size_t i = 0; i + 4 <= text.size(); ++i) {
        const auto a = text[i];
        const auto b = text[i + 1];
        const auto c = text[i + 2];
        if ((a != 'v' && a != 'V') || (b != 'f' && b != 'F') || (c != 's' && c != 'S')
            || text[i + 3] != ':')
            continue;
        if (i == 0 || text[i - 1] == '\\' || text[i - 1] == '/')
            return i;
    }
    return std::basic_string_view<Char>::npos;
}

/// `vfs://mount/path`, including a cwd-joined `...\vfs:\mount\path`.
/// Empty when `text` is not a vfs location.
template <typename Char>
[[nodiscard]] inline std::basic_string<Char> repair_vfs_location(std::basic_string_view<Char> text)
{
    const std::size_t at = find_vfs_scheme(text);
    if (at == std::basic_string_view<Char>::npos)
        return {};
    std::basic_string<Char> rest(text.substr(at + 4));
    for (Char& ch : rest) {
        if (ch == '\\')
            ch = '/';
    }
    while (!rest.empty() && rest.front() == '/')
        rest.erase(rest.begin());
    std::basic_string<Char> uri;
    uri.reserve(6 + rest.size());
    uri.append(1, 'v');
    uri.append(1, 'f');
    uri.append(1, 's');
    uri.append(1, ':');
    uri.append(1, '/');
    uri.append(1, '/');
    uri += rest;
    return uri;
}

/// ssh | ftp | vfs — portable `FILECONTENTS` / queue backends. MTP is Shell-backed.
[[nodiscard]] inline bool is_portable_remote_uri(std::string_view uri) noexcept
{
    const Kind kind = classify(uri);
    return kind == Kind::Ssh || kind == Kind::Ftp || kind == Kind::Vfs;
}
[[nodiscard]] inline bool is_portable_remote_uri(std::wstring_view uri) noexcept
{
    const Kind kind = classify(uri);
    return kind == Kind::Ssh || kind == Kind::Ftp || kind == Kind::Vfs;
}

/// vfs | mtp only — Shell-backed virtual panel. SSH is `FilePanelProviderKind::Ssh`.
[[nodiscard]] inline bool is_virtual_panel_uri(std::string_view uri) noexcept
{
    const Kind kind = classify(uri);
    return kind == Kind::Vfs || kind == Kind::Mtp;
}
[[nodiscard]] inline bool is_virtual_panel_uri(std::wstring_view uri) noexcept
{
    const Kind kind = classify(uri);
    return kind == Kind::Vfs || kind == Kind::Mtp;
}

/// Keep filesystem / HDROP paths. Remote URIs go through `operations::Queue`.
[[nodiscard]] inline std::vector<std::wstring> take_local_paths(
    const std::vector<std::wstring>& paths)
{
    std::vector<std::wstring> local;
    local.reserve(paths.size());
    for (const auto& path : paths) {
        if (!is_remote_uri(std::wstring_view(path)))
            local.push_back(path);
    }
    return local;
}

/// File-panel browse form: `vfs://{mount}/{path}`. No host, no `@`, no globs.
/// Installer `vfs_spec` still accepts those; fold later.
struct VfsBrowse {
    std::string mount;
    std::string path;
};

[[nodiscard]] inline std::string format_vfs_browse(const VfsBrowse& address)
{
    std::string uri = "vfs://" + address.mount + "/";
    uri += address.path;
    if (!address.path.empty() && uri.back() == '/')
        uri.pop_back();
    return uri;
}

[[nodiscard]] inline bool parse_vfs_browse(
    std::string_view uri,
    VfsBrowse& out)
{
    out = {};
    if (!is_vfs_uri(uri) || uri.size() < 6)
        return false;
    std::string remainder(uri.substr(6));
    for (char& ch : remainder) {
        if (ch == '\\')
            ch = '/';
    }
    while (!remainder.empty() && remainder.front() == '/')
        remainder.erase(remainder.begin());
    const auto slash = remainder.find('/');
    out.mount =
        slash == std::string::npos ? remainder : remainder.substr(0, slash);
    out.mount = detail::lower_ascii_mount(std::move(out.mount));
    out.path = slash == std::string::npos
        ? std::string{}
        : remainder.substr(slash + 1);
    while (!out.path.empty() && out.path.front() == '/')
        out.path.erase(out.path.begin());
    while (!out.path.empty() && out.path.back() == '/')
        out.path.pop_back();
    if (out.mount.empty()
        || out.path == ".."
        || out.path.starts_with("../")
        || out.path.find("/../") != std::string::npos) {
        return false;
    }
    return true;
}

/// Last path segment of a remote URI (`ssh://host/a/b` → `b`).
[[nodiscard]] inline std::string remote_leaf(std::string_view uri)
{
    if (uri.empty())
        return {};
    auto end = uri.size();
    while (end > 0 && uri[end - 1] == '/')
        --end;
    const auto slash = uri.find_last_of('/', end ? end - 1 : 0);
    if (slash == std::string_view::npos)
        return std::string(uri.substr(0, end));
    return std::string(uri.substr(slash + 1, end - slash - 1));
}

/// Parent of a remote URI (`ssh://host/a/b` → `ssh://host/a`).
[[nodiscard]] inline std::string remote_parent(std::string_view uri)
{
    if (!is_remote_uri(uri))
        return {};
    const auto scheme = uri.find("://");
    if (scheme == std::string_view::npos)
        return {};
    const auto pathStart = scheme + 3;
    auto end = uri.size();
    while (end > pathStart && uri[end - 1] == '/')
        --end;
    const auto slash = uri.find_last_of('/', end ? end - 1 : 0);
    if (slash == std::string_view::npos || slash < pathStart)
        return std::string(uri.substr(0, end));
    return std::string(uri.substr(0, slash));
}

} // namespace pm::vfs