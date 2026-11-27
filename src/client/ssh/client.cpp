#include <pm/vfs/ssh/client.hpp>
#include "fs/path_sanitizer.hpp"

#include "core/net_online.hpp"
#include "logging/logger.h"
#include "policy/app_policy.hpp"

#if defined(FEATURE_SSH) && FEATURE_SSH
#include <libssh/libssh.h>
#include <libssh/callbacks.h>
#include <libssh/sftp.h>

#include <fcntl.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <system_error>
#include "string/string_utils.hpp"
#endif

namespace pm::vfs::ssh {
namespace {

#if defined(FEATURE_SSH) && FEATURE_SSH

std::string ssh_err(ssh_session session, const std::string& fallback)
{
    const char* err = session ? ssh_get_error(session) : nullptr;
    return (err && *err) ? std::string(err) : fallback;
}

struct MappedFail {
    FailKind kind = FailKind::Other;
    std::string text;
};

MappedFail map_sftp(
    ssh_session session,
    sftp_session sftp,
    const char* fallback)
{
    MappedFail out;
    const int fx = sftp ? static_cast<int>(sftp_get_error(sftp)) : SSH_FX_OK;
    switch (fx) {
    case SSH_FX_NO_SUCH_FILE:
#ifdef SSH_FX_NO_SUCH_PATH
    case SSH_FX_NO_SUCH_PATH:
#endif
        out.kind = FailKind::Missing;
        out.text = "The file or folder does not exist.";
        return out;
    case SSH_FX_PERMISSION_DENIED:
#ifdef SSH_FX_WRITE_PROTECT
    case SSH_FX_WRITE_PROTECT:
#endif
        out.kind = FailKind::Denied;
        out.text = "Permission denied.";
        return out;
#ifdef SSH_FX_NO_SPACE_ON_FILESYSTEM
    case SSH_FX_NO_SPACE_ON_FILESYSTEM:
#endif
#ifdef SSH_FX_QUOTA_EXCEEDED
    case SSH_FX_QUOTA_EXCEEDED:
#endif
#if defined(SSH_FX_NO_SPACE_ON_FILESYSTEM) || defined(SSH_FX_QUOTA_EXCEEDED)
        out.kind = FailKind::NoSpace;
        out.text = "The remote disk is full or over quota.";
        return out;
#endif
    default:
        break;
    }
    out.text = ssh_err(session, fallback ? fallback : "SFTP failed");
    if (fx != SSH_FX_OK && fx != SSH_FX_EOF)
        out.text += " (SFTP " + std::to_string(fx) + ")";
    return out;
}

template <typename Result>
void fail_out(
    Result& out,
    ssh_session session,
    sftp_session sftp,
    const char* fallback)
{
    const auto mapped = map_sftp(session, sftp, fallback);
    out.err = mapped.text;
    out.fail = mapped.kind;
}

std::string with_part_suffix(std::string_view path)
{
    if (path.empty() || path == "/" || path == ".")
        return {};
    return std::string(path) + ".part";
}

void sftp_discard(sftp_session sftp, const std::string& path)
{
    if (sftp && !path.empty())
        (void)sftp_unlink(sftp, path.c_str());
}

/// Close-to-atomic replace: dest stays readable until this succeeds.
bool stop_now(const Client::CancelCheck& cancel)
{
    return static_cast<bool>(cancel) && cancel();
}

void mark_cancelled(OpResult& out)
{
    out.cancelled = true;
    out.err = "Cancelled";
}

bool sftp_promote_part(
    OpResult& out,
    ssh_session session,
    sftp_session sftp,
    const std::string& part,
    const std::string& dest)
{
    if (sftp_rename(sftp, part.c_str(), dest.c_str()) == SSH_OK)
        return true;
    sftp_discard(sftp, dest);
    if (sftp_rename(sftp, part.c_str(), dest.c_str()) == SSH_OK)
        return true;
    fail_out(out, session, sftp, "SFTP rename failed");
    return false;
}

void ssh_log(const std::string& msg)
{
    logger::info(std::string("[ssh] ") + msg);
}

std::string option_str(ssh_session session, enum ssh_options_e opt)
{
    char* value = nullptr;
    if (!session || ssh_options_get(session, opt, &value) != SSH_OK || !value)
        return {};
    std::string out(value);
    ssh_string_free_char(value);
    return out;
}

const char* known_hosts_name(int known) noexcept
{
    switch (known) {
    case SSH_KNOWN_HOSTS_OK: return "ok";
    case SSH_KNOWN_HOSTS_CHANGED: return "changed";
    case SSH_KNOWN_HOSTS_OTHER: return "other";
    case SSH_KNOWN_HOSTS_UNKNOWN: return "unknown";
    case SSH_KNOWN_HOSTS_NOT_FOUND: return "not-found";
    case SSH_KNOWN_HOSTS_ERROR: return "error";
    default: return "other";
    }
}

const char* auth_name(int auth) noexcept
{
    switch (auth) {
    case SSH_AUTH_SUCCESS: return "success";
    case SSH_AUTH_DENIED: return "denied";
    case SSH_AUTH_PARTIAL: return "partial";
    case SSH_AUTH_INFO: return "info";
    case SSH_AUTH_AGAIN: return "again";
    case SSH_AUTH_ERROR: return "error";
    default: return "other";
    }
}

std::filesystem::path user_ssh_config_path()
{
#if defined(_WIN32)
    const char* profile = std::getenv("USERPROFILE");
    if (profile && *profile)
        return media::path::path_from_utf8(profile) / ".ssh" / "config";
#endif
    const char* home = std::getenv("HOME");
    if (home && *home)
        return media::path::path_from_utf8(home) / ".ssh" / "config";
    return {};
}

extern "C" void libssh_log_cb(int priority, const char* function, const char* buffer, void*)
{
    const char* level = "trace";
    if (priority <= SSH_LOG_WARNING)
        level = "warn";
    else if (priority <= SSH_LOG_PROTOCOL)
        level = "info";
    logger::info(
        std::string("[ssh:lib] ") + level
        + " fn=" + (function ? function : "")
        + " " + (buffer ? buffer : ""));
}

bool ensure_libssh(std::string& err)
{
    static std::once_flag once;
    static int rc = SSH_ERROR;
    std::call_once(once, [] {
        ssh_threads_set_callbacks(ssh_threads_get_noop());
        ssh_set_log_callback(libssh_log_cb);
        ssh_set_log_level(SSH_LOG_PROTOCOL);
        rc = ssh_init();
        const char* home = std::getenv("HOME");
        const char* profile = std::getenv("USERPROFILE");
        const auto cfg = user_ssh_config_path();
        std::error_code ec;
        const bool cfg_exists = !cfg.empty() && std::filesystem::exists(cfg, ec);
        ssh_log(
            std::string("libssh init rc=") + (rc == SSH_OK ? "ok" : "fail")
            + " HOME=" + (home && *home ? home : "-")
            + " USERPROFILE=" + (profile && *profile ? profile : "-")
            + " config=\"" + media::path::path_to_utf8(cfg) + "\" exists="
            + (cfg_exists ? "1" : "0"));
    });
    if (rc == SSH_OK)
        return true;
    err = "libssh initialization failed";
    return false;
}

std::string remote_open_path(const Address& address)
{
    if (address.path.empty())
        return ".";
    return address.path;
}

void parse_host_aliases(const std::filesystem::path& file, std::vector<std::string>& out)
{
    std::ifstream in(file);
    if (!in)
        return;
    std::string line;
    while (std::getline(in, line)) {
        auto hash = line.find('#');
        if (hash != std::string::npos)
            line.resize(hash);
        auto begin = line.find_first_not_of(" \t");
        if (begin == std::string::npos)
            continue;
        auto end = line.find_last_not_of(" \t\r");
        line = line.substr(begin, end == std::string::npos ? std::string::npos : end - begin + 1);
        if (line.size() < 5)
            continue;
        std::string key;
        std::string rest;
        const auto sp = line.find_first_of(" \t");
        if (sp == std::string::npos)
            continue;
        key = line.substr(0, sp);
        rest = line.substr(sp + 1);
        key = media::strutil::lower_ascii(std::move(key));
        if (key != "host")
            continue;
        std::string token;
        for (char ch : rest) {
            if (ch == ' ' || ch == '\t') {
                if (!token.empty()) {
                    if (token.find_first_of("*?!") == std::string::npos)
                        out.push_back(token);
                    token.clear();
                }
                continue;
            }
            token.push_back(ch);
        }
        if (!token.empty() && token.find_first_of("*?!") == std::string::npos)
            out.push_back(token);
    }
}

#endif

} // namespace

Client& Client::instance()
{
    static Client client;
    return client;
}

#if defined(FEATURE_SSH) && FEATURE_SSH

bool Client::ensure_ready(std::string& err)
{
    return ensure_libssh(err);
}

std::string Client::cache_key(const Address& address, std::string_view resolved)
{
    std::string key = address.host;
    key += '\n';
    if (!resolved.empty())
        key.append(resolved.data(), resolved.size());
    return key;
}

Client::HostConns& Client::host_of(const std::string& host)
{
    std::lock_guard lock(m_map_mu);
    auto& slot = m_hosts[host];
    if (!slot) {
        slot = std::make_unique<HostConns>();
        slot->name = host;
    }
    return *slot;
}

bool Client::cache_lookup(const std::string& key, ListResult& out)
{
    std::lock_guard lock(m_cache_mu);
    const auto cached = m_list_cache.find(key);
    if (cached == m_list_cache.end()
        || std::chrono::steady_clock::now() - cached->second.at >= k_list_ttl) {
        return false;
    }
    out.ok = true;
    out.from_cache = true;
    out.entries = cached->second.entries;
    out.resolved_path = cached->second.resolved_path;
    return true;
}

void Client::put_cache(const std::string& key, CacheRow row)
{
    std::lock_guard lock(m_cache_mu);
    if (m_list_cache.size() >= k_list_cache_max) {
        auto oldest = m_list_cache.begin();
        for (auto it = m_list_cache.begin(); it != m_list_cache.end(); ++it) {
            if (it->second.at < oldest->second.at)
                oldest = it;
        }
        if (oldest != m_list_cache.end())
            m_list_cache.erase(oldest);
    }
    m_list_cache[key] = std::move(row);
}

void Client::drop_lane(HostLane& lane)
{
    if (lane.conn.sftp)
        sftp_free(static_cast<sftp_session>(lane.conn.sftp));
    if (lane.conn.session) {
        auto* session = static_cast<ssh_session>(lane.conn.session);
        ssh_disconnect(session);
        ssh_free(session);
    }
    lane.conn = {};
}

Client::Conn* Client::connect_lane(
    HostLane& lane,
    const Address& address,
    const char* lane_name,
    std::string& err)
{
    ssh_log(
        std::string("connect begin host=") + address.host
        + " lane=" + (lane_name ? lane_name : "-")
        + " user=" + (address.user.empty() ? "-" : address.user)
        + " port=" + std::to_string(address.port)
        + " path=\"" + address.path + "\"");
    if (!pm::policy::ssh_access_allowed()) {
        err = "SSH access is disabled by policy.";
        ssh_log("connect fail policy");
        return nullptr;
    }
    if (!ensure_ready(err)) {
        ssh_log(std::string("connect fail init ") + err);
        return nullptr;
    }

    if (lane.conn.session
        && ssh_is_connected(static_cast<ssh_session>(lane.conn.session))) {
        ssh_log(
            std::string("connect reuse host=") + address.host
            + " lane=" + (lane_name ? lane_name : "-"));
        return &lane.conn;
    }
    if (lane.conn.session) {
        ssh_log(
            std::string("connect drop stale host=") + address.host
            + " lane=" + (lane_name ? lane_name : "-"));
        drop_lane(lane);
    }

    if (pm::net::remote_host_should_skip(address.host)) {
        err = pm::net::k_no_internet_err;
        ssh_log("connect fail offline");
        return nullptr;
    }

    ssh_session session = ssh_new();
    if (!session) {
        err = "failed to allocate SSH session";
        ssh_log("connect fail allocate");
        return nullptr;
    }
    if (ssh_options_set(session, SSH_OPTIONS_HOST, address.host.c_str()) != SSH_OK) {
        err = ssh_err(session, "failed to set SSH host");
        ssh_log(std::string("connect fail set-host ") + err);
        ssh_free(session);
        return nullptr;
    }
    if (ssh_options_parse_config(session, nullptr) != SSH_OK) {
        err = ssh_err(session, "failed to parse ~/.ssh/config");
        ssh_log(std::string("connect fail parse-config ") + err);
        ssh_free(session);
        return nullptr;
    }
    if (!address.user.empty()
        && ssh_options_set(session, SSH_OPTIONS_USER, address.user.c_str()) != SSH_OK) {
        err = ssh_err(session, "failed to set SSH user");
        ssh_log(std::string("connect fail set-user ") + err);
        ssh_free(session);
        return nullptr;
    }
    if (address.port > 0) {
        const unsigned int port = static_cast<unsigned int>(address.port);
        if (ssh_options_set(session, SSH_OPTIONS_PORT, &port) != SSH_OK) {
            err = ssh_err(session, "failed to set SSH port");
            ssh_log(std::string("connect fail set-port ") + err);
            ssh_free(session);
            return nullptr;
        }
    }
    const long timeout_sec = pm::net::host_may_be_local(address.host) ? 20L : 2L;
    (void)ssh_options_set(session, SSH_OPTIONS_TIMEOUT, &timeout_sec);

    unsigned int resolved_port = 0;
    (void)ssh_options_get_port(session, &resolved_port);
    const std::string resolved_host = option_str(session, SSH_OPTIONS_HOST);
    const std::string resolved_user = option_str(session, SSH_OPTIONS_USER);
    const std::string resolved_id = option_str(session, SSH_OPTIONS_IDENTITY);
    const std::string resolved_proxy = option_str(session, SSH_OPTIONS_PROXYCOMMAND);
    ssh_log(
        std::string("connect options host=") + resolved_host
        + " user=" + (resolved_user.empty() ? "-" : resolved_user)
        + " port=" + std::to_string(resolved_port)
        + " identity=\"" + resolved_id + "\""
        + " proxy=\"" + resolved_proxy + "\"");

    if (ssh_connect(session) != SSH_OK) {
        err = ssh_err(session, "SSH connect failed");
        ssh_log(std::string("connect fail tcp ") + err);
        ssh_free(session);
        return nullptr;
    }
    ssh_log(std::string("connect tcp ok host=") + address.host);

    const int known = ssh_session_is_known_server(session);
    ssh_log(std::string("connect known-hosts ") + known_hosts_name(known));
    if (known != SSH_KNOWN_HOSTS_OK
        && known != SSH_KNOWN_HOSTS_UNKNOWN
        && known != SSH_KNOWN_HOSTS_NOT_FOUND) {
        err = ssh_err(session, "SSH host key verification failed");
        ssh_log(std::string("connect fail known-hosts ") + err);
        ssh_disconnect(session);
        ssh_free(session);
        return nullptr;
    }

    int auth = SSH_AUTH_DENIED;
    if (!address.password.empty()) {
        auth = ssh_userauth_password(
            session, nullptr, address.password.c_str());
        ssh_log(
            std::string("connect auth password ") + auth_name(auth)
            + " user=" + (address.user.empty() ? "-" : address.user));
    }
    if (auth != SSH_AUTH_SUCCESS) {
        auth = ssh_userauth_publickey_auto(session, nullptr, nullptr);
        ssh_log(
            std::string("connect auth ") + auth_name(auth)
            + " methods=" + std::to_string(ssh_userauth_list(session, nullptr)));
    }
    if (auth != SSH_AUTH_SUCCESS) {
        err = ssh_err(
            session,
            address.password.empty()
                ? "SSH authentication failed (need a key in ~/.ssh or sftp://user:pw@host)"
                : "SSH password was rejected");
        ssh_log(std::string("connect fail auth ") + err);
        ssh_disconnect(session);
        ssh_free(session);
        return nullptr;
    }

    sftp_session sftp = sftp_new(session);
    if (!sftp || sftp_init(sftp) != SSH_OK) {
        err = ssh_err(session, "SFTP init failed");
        ssh_log(std::string("connect fail sftp ") + err);
        if (sftp)
            sftp_free(sftp);
        ssh_disconnect(session);
        ssh_free(session);
        return nullptr;
    }

    lane.conn.session = session;
    lane.conn.sftp = sftp;
    lane.conn.host = address.host;
    ssh_log(
        std::string("connect ok host=") + address.host
        + " lane=" + (lane_name ? lane_name : "-"));
    return &lane.conn;
}

ListResult Client::list(const Address& address, bool force)
{
    ListResult out;
    const std::string open_path = remote_open_path(address);
    const std::string request_key = cache_key(address, open_path);
    ssh_log(
        std::string("list begin host=") + address.host
        + " path=\"" + open_path + "\" force=" + (force ? "1" : "0"));
    if (!pm::policy::ssh_access_allowed()) {
        out.err = "SSH access is disabled by policy.";
        out.fail = FailKind::Denied;
        ssh_log("list fail policy");
        return out;
    }
    if (!force && cache_lookup(request_key, out)) {
        ssh_log(
            std::string("list cache-hit host=") + address.host
            + " resolved=\"" + out.resolved_path + "\" n="
            + std::to_string(out.entries.size()));
        return out;
    }

    HostConns& host = host_of(address.host);
    std::lock_guard lock(host.browse.mu);
    if (!force && cache_lookup(request_key, out)) {
        ssh_log(
            std::string("list cache-hit host=") + address.host
            + " resolved=\"" + out.resolved_path + "\" n="
            + std::to_string(out.entries.size()));
        return out;
    }

    std::string err;
    Conn* conn = connect_lane(host.browse, address, "browse", err);
    if (!conn) {
        out.err = std::move(err);
        ssh_log(std::string("list fail connect ") + out.err);
        return out;
    }

    auto* sftp = static_cast<sftp_session>(conn->sftp);
    // REALPATH("/") on some servers (macOS SFTP) returns the user's home.
    // `ssh://host/` means filesystem root — list `/` as asked.
    std::string resolved = open_path;
    if (open_path != "/") {
        char* canon = sftp_canonicalize_path(sftp, open_path.c_str());
        if (canon) {
            resolved = canon;
            ssh_string_free_char(canon);
        }
    }
    out.resolved_path = resolved;
    ssh_log(
        std::string("list open host=") + address.host
        + " asked=\"" + open_path + "\" resolved=\"" + resolved + "\"");

    sftp_dir dir = sftp_opendir(sftp, resolved.c_str());
    if (!dir) {
        fail_out(
            out,
            static_cast<ssh_session>(conn->session),
            static_cast<sftp_session>(conn->sftp),
            "SFTP opendir failed");
        ssh_log(
            std::string("list fail opendir resolved=\"") + resolved + "\" "
            + out.err);
        return out;
    }
    while (sftp_attributes attr = sftp_readdir(sftp, dir)) {
        const char* name = attr->name ? attr->name : "";
        if (std::strcmp(name, ".") == 0 || std::strcmp(name, "..") == 0) {
            sftp_attributes_free(attr);
            continue;
        }
        Entry entry;
        entry.name = name;
        entry.path = join_remote_path(resolved, name);
        entry.is_dir = (attr->type == SSH_FILEXFER_TYPE_DIRECTORY);
        entry.size = attr->size;
        entry.mtime = static_cast<std::int64_t>(attr->mtime);
        out.entries.push_back(std::move(entry));
        sftp_attributes_free(attr);
    }
    if (!sftp_dir_eof(dir)) {
        fail_out(
            out,
            static_cast<ssh_session>(conn->session),
            static_cast<sftp_session>(conn->sftp),
            "SFTP readdir failed");
        ssh_log(std::string("list fail readdir ") + out.err);
        sftp_closedir(dir);
        return out;
    }
    sftp_closedir(dir);
    std::sort(out.entries.begin(), out.entries.end(), [](const Entry& a, const Entry& b) {
        if (a.is_dir != b.is_dir)
            return a.is_dir;
        return a.name < b.name;
    });
    CacheRow row;
    row.entries = out.entries;
    row.resolved_path = resolved;
    row.at = std::chrono::steady_clock::now();
    put_cache(request_key, std::move(row));
    out.ok = true;
    ssh_log(
        std::string("list ok host=") + address.host
        + " resolved=\"" + resolved + "\" n="
        + std::to_string(out.entries.size()));
    return out;
}

BytesResult Client::get(
    const Address& address,
    std::uint64_t max_bytes,
    GetProgress on_progress)
{
    BytesResult out;
    HostConns& host = host_of(address.host);
    std::lock_guard lock(host.browse.mu);
    const std::string path = remote_open_path(address);
    ssh_log(
        std::string("get begin host=") + address.host
        + " path=\"" + path + "\"");
    std::string err;
    Conn* conn = connect_lane(host.browse, address, "browse", err);
    if (!conn) {
        out.err = std::move(err);
        ssh_log(std::string("get fail connect ") + out.err);
        return out;
    }
    auto* sftp = static_cast<sftp_session>(conn->sftp);
    sftp_file file = sftp_open(sftp, path.c_str(), O_RDONLY, 0);
    if (!file) {
        fail_out(
            out,
            static_cast<ssh_session>(conn->session),
            static_cast<sftp_session>(conn->sftp),
            "SFTP open failed");
        ssh_log(std::string("get fail open path=\"") + path + "\" " + out.err);
        return out;
    }
    sftp_attributes attr = sftp_fstat(file);
    const std::uint64_t size = attr ? attr->size : 0;
    if (attr)
        sftp_attributes_free(attr);
    if (size > max_bytes) {
        sftp_close(file);
        out.err = "Remote file is larger than the in-memory preview cap";
        ssh_log(
            std::string("get fail cap size=") + std::to_string(size)
            + " max=" + std::to_string(max_bytes));
        return out;
    }
    out.bytes.resize(static_cast<std::size_t>(size));
    std::size_t off = 0;
    if (on_progress)
        on_progress(0, size);
    while (off < out.bytes.size()) {
        const ssize_t n = sftp_read(
            file,
            out.bytes.data() + off,
            out.bytes.size() - off);
        if (n < 0) {
            out.bytes.clear();
            fail_out(
                out,
                static_cast<ssh_session>(conn->session),
                static_cast<sftp_session>(conn->sftp),
                "SFTP read failed");
            ssh_log(std::string("get fail read ") + out.err);
            sftp_close(file);
            return out;
        }
        if (n == 0)
            break;
        off += static_cast<std::size_t>(n);
        if (on_progress)
            on_progress(off, size);
    }
    out.bytes.resize(off);
    sftp_close(file);
    out.ok = true;
    ssh_log(
        std::string("get ok path=\"") + path + "\" bytes="
        + std::to_string(out.bytes.size()));
    return out;
}

OpResult Client::get_to_path(
    const Address& address,
    std::string_view local_path,
    GetProgress on_progress,
    CancelCheck cancel)
{
    OpResult out;
    const std::filesystem::path dest =
        media::path::path_from_utf8(std::string(local_path));
    std::filesystem::path part = dest;
    part += ".part";

    HostConns& host = host_of(address.host);
    std::lock_guard lock(host.xfer.mu);
    std::string err;
    Conn* conn = connect_lane(host.xfer, address, "xfer", err);
    if (!conn) {
        out.err = std::move(err);
        return out;
    }
    auto* sftp = static_cast<sftp_session>(conn->sftp);
    const std::string path = remote_open_path(address);
    sftp_file remote = sftp_open(sftp, path.c_str(), O_RDONLY, 0);
    if (!remote) {
        fail_out(
            out,
            static_cast<ssh_session>(conn->session),
            static_cast<sftp_session>(conn->sftp),
            "SFTP open failed");
        return out;
    }

    std::error_code ec;
    std::filesystem::create_directories(dest.parent_path(), ec);
    std::ofstream file(part, std::ios::binary | std::ios::trunc);
    if (!file) {
        sftp_close(remote);
        out.err = "Could not write the local destination.";
        return out;
    }
    sftp_attributes attr = sftp_fstat(remote);
    const std::uint64_t size = attr ? attr->size : 0;
    if (attr)
        sftp_attributes_free(attr);
    if (on_progress)
        on_progress(0, size);
    char buf[64 * 1024];
    std::uint64_t have = 0;
    for (;;) {
        if (stop_now(cancel)) {
            sftp_close(remote);
            file.close();
            std::filesystem::remove(part, ec);
            mark_cancelled(out);
            return out;
        }
        const ssize_t n = sftp_read(remote, buf, sizeof(buf));
        if (n < 0) {
            fail_out(
                out,
                static_cast<ssh_session>(conn->session),
                static_cast<sftp_session>(conn->sftp),
                "SFTP read failed");
            sftp_close(remote);
            file.close();
            std::filesystem::remove(part, ec);
            return out;
        }
        if (n == 0)
            break;
        file.write(buf, static_cast<std::streamsize>(n));
        if (!file) {
            sftp_close(remote);
            file.close();
            std::filesystem::remove(part, ec);
            out.err = "Could not finish writing the local destination.";
            return out;
        }
        have += static_cast<std::uint64_t>(n);
        if (on_progress)
            on_progress(have, size);
    }
    sftp_close(remote);
    file.close();
    std::filesystem::remove(dest, ec);
    ec.clear();
    std::filesystem::rename(part, dest, ec);
    if (ec) {
        out.err = "Could not finish writing the local destination.";
        return out;
    }
    out.ok = true;
    return out;
}

OpResult Client::mkdir_p(const Address& address)
{
    OpResult out;
    HostConns& host = host_of(address.host);
    std::lock_guard lock(host.xfer.mu);
    std::string err;
    Conn* conn = connect_lane(host.xfer, address, "xfer", err);
    if (!conn) {
        out.err = std::move(err);
        return out;
    }
    auto* sftp = static_cast<sftp_session>(conn->sftp);
    const std::string path = remote_open_path(address);
    if (path.empty() || path == "." || path == "/") {
        out.ok = true;
        return out;
    }
    std::string cur;
    if (path.front() == '/')
        cur = "/";
    std::string rest = path;
    if (!rest.empty() && rest.front() == '/')
        rest.erase(rest.begin());
    while (!rest.empty() && rest.back() == '/')
        rest.pop_back();
    std::size_t pos = 0;
    while (pos < rest.size()) {
        const auto slash = rest.find('/', pos);
        const std::string part = rest.substr(
            pos,
            slash == std::string::npos ? std::string::npos : slash - pos);
        pos = slash == std::string::npos ? rest.size() : slash + 1;
        if (part.empty() || part == ".")
            continue;
        if (cur.empty() || cur == "/")
            cur = (path.front() == '/' ? "/" : "") + part;
        else {
            if (cur.back() != '/')
                cur += '/';
            cur += part;
        }
        const int rc = sftp_mkdir(sftp, cur.c_str(), 0755);
        if (rc != SSH_OK) {
            sftp_attributes attr = sftp_stat(sftp, cur.c_str());
            const bool exists = attr != nullptr;
            if (attr)
                sftp_attributes_free(attr);
            if (!exists) {
                fail_out(
                    out,
                    static_cast<ssh_session>(conn->session),
                    sftp,
                    "SFTP mkdir failed");
                return out;
            }
        }
    }
    invalidate_host_cache(address.host);
    out.ok = true;
    return out;
}

OpResult Client::copy_remote(
    const Address& src,
    const Address& dest,
    GetProgress on_progress,
    CancelCheck cancel)
{
    OpResult out;
    HostConns& src_host = host_of(src.host);
    HostConns& dest_host = host_of(dest.host);
    std::unique_lock<std::mutex> src_lock;
    std::unique_lock<std::mutex> dest_lock;
    if (&src_host == &dest_host) {
        src_lock = std::unique_lock<std::mutex>(src_host.xfer.mu);
    } else if (src.host < dest.host) {
        src_lock = std::unique_lock<std::mutex>(src_host.xfer.mu);
        dest_lock = std::unique_lock<std::mutex>(dest_host.xfer.mu);
    } else {
        dest_lock = std::unique_lock<std::mutex>(dest_host.xfer.mu);
        src_lock = std::unique_lock<std::mutex>(src_host.xfer.mu);
    }
    std::string err;
    Conn* src_conn = connect_lane(src_host.xfer, src, "xfer", err);
    if (!src_conn) {
        out.err = std::move(err);
        return out;
    }
    Conn* dest_conn = connect_lane(dest_host.xfer, dest, "xfer", err);
    if (!dest_conn) {
        out.err = std::move(err);
        return out;
    }
    auto* src_sftp = static_cast<sftp_session>(src_conn->sftp);
    auto* dest_sftp = static_cast<sftp_session>(dest_conn->sftp);
    const std::string src_path = remote_open_path(src);
    const std::string dest_path = remote_open_path(dest);
    const std::string part_path = with_part_suffix(dest_path);
    if (dest_path.empty() || dest_path == "." || part_path.empty()) {
        out.err = "SSH copy path has no file name";
        return out;
    }
    sftp_file in = sftp_open(src_sftp, src_path.c_str(), O_RDONLY, 0);
    if (!in) {
        fail_out(
            out,
            static_cast<ssh_session>(src_conn->session),
            src_sftp,
            "SFTP open failed");
        return out;
    }
    sftp_file remote = sftp_open(
        dest_sftp,
        part_path.c_str(),
        O_WRONLY | O_CREAT | O_TRUNC,
        0644);
    if (!remote) {
        fail_out(
            out,
            static_cast<ssh_session>(dest_conn->session),
            dest_sftp,
            "SFTP create failed");
        sftp_close(in);
        return out;
    }
    sftp_attributes attr = sftp_fstat(in);
    const std::uint64_t size = attr ? attr->size : 0;
    if (attr)
        sftp_attributes_free(attr);
    if (on_progress)
        on_progress(0, size);
    char buf[64 * 1024];
    std::uint64_t have = 0;
    for (;;) {
        if (stop_now(cancel)) {
            sftp_close(remote);
            sftp_close(in);
            sftp_discard(dest_sftp, part_path);
            mark_cancelled(out);
            return out;
        }
        const ssize_t n = sftp_read(in, buf, sizeof(buf));
        if (n < 0) {
            fail_out(
                out,
                static_cast<ssh_session>(src_conn->session),
                src_sftp,
                "SFTP read failed");
            sftp_close(remote);
            sftp_close(in);
            sftp_discard(dest_sftp, part_path);
            return out;
        }
        if (n == 0)
            break;
        std::size_t off = 0;
        while (off < static_cast<std::size_t>(n)) {
            const ssize_t w = sftp_write(
                remote,
                buf + off,
                static_cast<std::size_t>(n) - off);
            if (w < 0) {
                fail_out(
                    out,
                    static_cast<ssh_session>(dest_conn->session),
                    dest_sftp,
                    "SFTP write failed");
                sftp_close(remote);
                sftp_close(in);
                sftp_discard(dest_sftp, part_path);
                return out;
            }
            off += static_cast<std::size_t>(w);
            have += static_cast<std::uint64_t>(w);
            if (on_progress)
                on_progress(have, size);
        }
    }
    sftp_close(remote);
    sftp_close(in);
    if (!sftp_promote_part(
            out,
            static_cast<ssh_session>(dest_conn->session),
            dest_sftp,
            part_path,
            dest_path))
        return out;
    invalidate_host_cache(dest.host);
    out.ok = true;
    return out;
}

StatResult Client::stat(const Address& address)
{
    StatResult out;
    HostConns& host = host_of(address.host);
    std::lock_guard lock(host.browse.mu);
    std::string err;
    Conn* conn = connect_lane(host.browse, address, "browse", err);
    if (!conn) {
        out.err = std::move(err);
        return out;
    }
    auto* sftp = static_cast<sftp_session>(conn->sftp);
    const std::string path = remote_open_path(address);
    sftp_attributes attr = sftp_stat(sftp, path.c_str());
    if (!attr) {
        const auto mapped = map_sftp(
            static_cast<ssh_session>(conn->session),
            sftp,
            "SFTP stat failed");
        if (mapped.kind == FailKind::Missing) {
            out.ok = true;
            out.exists = false;
            return out;
        }
        out.err = mapped.text;
        out.fail = mapped.kind;
        return out;
    }
    out.ok = true;
    out.exists = true;
    out.is_dir = attr->type == SSH_FILEXFER_TYPE_DIRECTORY;
    out.size = static_cast<std::uint64_t>(attr->size);
    out.mtime = static_cast<std::int64_t>(attr->mtime);
    sftp_attributes_free(attr);
    return out;
}

OpResult Client::put_file(
    const Address& dest_dir,
    std::string_view local_path,
    PutProgress on_progress)
{
    Address dest_file = dest_dir;
    const std::string name = media::path::path_to_utf8(media::path::path_from_utf8(local_path).filename());
    if (name.empty()) {
        OpResult out;
        out.err = "Upload path has no file name";
        return out;
    }
    set_remote_path(dest_file, join_remote_path(remote_open_path(dest_dir), name));
    return put_path(dest_file, local_path, std::move(on_progress));
}

OpResult Client::put_path(
    const Address& dest_file,
    std::string_view local_path,
    PutProgress on_progress,
    CancelCheck cancel)
{
    OpResult out;
    std::ifstream in(media::path::path_from_utf8(local_path), std::ios::binary);
    if (!in) {
        out.err = "Could not read the local file to upload";
        return out;
    }
    in.seekg(0, std::ios::end);
    const auto total = static_cast<std::uint64_t>(std::max<std::streamoff>(0, in.tellg()));
    in.seekg(0);

    HostConns& host = host_of(dest_file.host);
    std::lock_guard lock(host.xfer.mu);
    std::string err;
    Conn* conn = connect_lane(host.xfer, dest_file, "xfer", err);
    if (!conn) {
        out.err = std::move(err);
        return out;
    }
    auto* sftp = static_cast<sftp_session>(conn->sftp);
    const std::string dest = remote_open_path(dest_file);
    const std::string part = with_part_suffix(dest);
    if (dest.empty() || dest == "." || part.empty()) {
        out.err = "SSH upload path has no file name";
        return out;
    }
    sftp_file file = sftp_open(sftp, part.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (!file) {
        fail_out(
            out,
            static_cast<ssh_session>(conn->session),
            static_cast<sftp_session>(conn->sftp),
            "SFTP create failed");
        return out;
    }
    char buf[64 * 1024];
    std::uint64_t have = 0;
    while (in) {
        if (stop_now(cancel)) {
            sftp_close(file);
            sftp_discard(sftp, part);
            mark_cancelled(out);
            return out;
        }
        in.read(buf, sizeof(buf));
        const std::streamsize got = in.gcount();
        if (got <= 0)
            break;
        std::size_t off = 0;
        while (off < static_cast<std::size_t>(got)) {
            const ssize_t n = sftp_write(file, buf + off, static_cast<std::size_t>(got) - off);
            if (n < 0) {
                fail_out(
                    out,
                    static_cast<ssh_session>(conn->session),
                    static_cast<sftp_session>(conn->sftp),
                    "SFTP write failed");
                sftp_close(file);
                sftp_discard(sftp, part);
                return out;
            }
            off += static_cast<std::size_t>(n);
            have += static_cast<std::uint64_t>(n);
            if (on_progress)
                on_progress(have, total);
        }
    }
    sftp_close(file);
    if (!sftp_promote_part(
            out,
            static_cast<ssh_session>(conn->session),
            sftp,
            part,
            dest))
        return out;
    invalidate_host_cache(dest_file.host);
    out.ok = true;
    return out;
}

OpResult Client::put_bytes(
    const Address& dest_file,
    std::string_view bytes,
    PutProgress on_progress,
    CancelCheck cancel)
{
    OpResult out;
    HostConns& host = host_of(dest_file.host);
    std::lock_guard lock(host.xfer.mu);
    std::string err;
    Conn* conn = connect_lane(host.xfer, dest_file, "xfer", err);
    if (!conn) {
        out.err = std::move(err);
        ssh_log(std::string("put-bytes fail connect ") + out.err);
        return out;
    }
    auto* sftp = static_cast<sftp_session>(conn->sftp);
    const std::string dest = remote_open_path(dest_file);
    const std::string part = with_part_suffix(dest);
    if (dest.empty() || dest == "." || part.empty()) {
        out.err = "SSH save path has no file name";
        return out;
    }
    ssh_log(
        std::string("put-bytes begin host=") + dest_file.host
        + " path=\"" + dest + "\" part=\"" + part + "\" bytes="
        + std::to_string(bytes.size()));
    sftp_file file = sftp_open(sftp, part.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (!file) {
        fail_out(
            out,
            static_cast<ssh_session>(conn->session),
            static_cast<sftp_session>(conn->sftp),
            "SFTP create failed");
        ssh_log(std::string("put-bytes fail open ") + out.err);
        return out;
    }
    std::size_t off = 0;
    while (off < bytes.size()) {
        if (stop_now(cancel)) {
            sftp_close(file);
            sftp_discard(sftp, part);
            mark_cancelled(out);
            return out;
        }
        const ssize_t n = sftp_write(
            file,
            bytes.data() + off,
            bytes.size() - off);
        if (n < 0) {
            fail_out(
                out,
                static_cast<ssh_session>(conn->session),
                static_cast<sftp_session>(conn->sftp),
                "SFTP write failed");
            ssh_log(std::string("put-bytes fail write ") + out.err);
            sftp_close(file);
            sftp_discard(sftp, part);
            return out;
        }
        off += static_cast<std::size_t>(n);
        if (on_progress)
            on_progress(static_cast<std::uint64_t>(off), static_cast<std::uint64_t>(bytes.size()));
    }
    sftp_close(file);
    if (!sftp_promote_part(
            out,
            static_cast<ssh_session>(conn->session),
            sftp,
            part,
            dest))
        return out;
    invalidate_host_cache(dest_file.host);
    out.ok = true;
    ssh_log(std::string("put-bytes ok path=\"") + dest + "\"");
    return out;
}

OpResult remove_tree(
    sftp_session sftp,
    ssh_session session,
    const std::string& path,
    int depth)
{
    OpResult out;
    if (depth > 48) {
        out.err = "Folder is too deep to delete.";
        return out;
    }
    if (path.empty() || path == "." || path == "/") {
        out.err = "Refusing to delete the SSH root.";
        return out;
    }
    sftp_attributes attr = sftp_stat(sftp, path.c_str());
    if (!attr) {
        out.ok = true;
        return out;
    }
    const bool is_dir = attr->type == SSH_FILEXFER_TYPE_DIRECTORY;
    sftp_attributes_free(attr);
    if (!is_dir) {
        if (sftp_unlink(sftp, path.c_str()) != SSH_OK) {
            fail_out(out, session, sftp, "SFTP remove failed");
            return out;
        }
        out.ok = true;
        return out;
    }

    sftp_dir dir = sftp_opendir(sftp, path.c_str());
    if (!dir) {
        fail_out(out, session, sftp, "SFTP opendir failed");
        return out;
    }
    std::vector<std::string> children;
    while (sftp_attributes child = sftp_readdir(sftp, dir)) {
        const char* name = child->name ? child->name : "";
        if (std::strcmp(name, ".") != 0 && std::strcmp(name, "..") != 0)
            children.push_back(join_remote_path(path, name));
        sftp_attributes_free(child);
    }
    const bool eof = sftp_dir_eof(dir) != 0;
    sftp_closedir(dir);
    if (!eof) {
        fail_out(out, session, sftp, "SFTP readdir failed");
        return out;
    }
    for (const auto& child : children) {
        const auto nested = remove_tree(sftp, session, child, depth + 1);
        if (!nested.ok)
            return nested;
    }
    if (sftp_rmdir(sftp, path.c_str()) != SSH_OK) {
        fail_out(out, session, sftp, "SFTP rmdir failed");
        return out;
    }
    out.ok = true;
    return out;
}

OpResult Client::remove(const Address& address)
{
    OpResult out;
    if (is_filesystem_root(address)) {
        out.err = "Refusing to delete the SSH root.";
        return out;
    }
    HostConns& host = host_of(address.host);
    std::lock_guard lock(host.xfer.mu);
    std::string err;
    Conn* conn = connect_lane(host.xfer, address, "xfer", err);
    if (!conn) {
        out.err = std::move(err);
        return out;
    }
    auto* sftp = static_cast<sftp_session>(conn->sftp);
    auto* session = static_cast<ssh_session>(conn->session);
    out = remove_tree(sftp, session, remote_open_path(address), 0);
    if (out.ok)
        invalidate_host_cache(address.host);
    return out;
}

OpResult Client::rmdir(const Address& address)
{
    OpResult out;
    if (is_filesystem_root(address)) {
        out.err = "Refusing to delete the SSH root.";
        return out;
    }
    HostConns& host = host_of(address.host);
    std::lock_guard lock(host.xfer.mu);
    std::string err;
    Conn* conn = connect_lane(host.xfer, address, "xfer", err);
    if (!conn) {
        out.err = std::move(err);
        return out;
    }
    auto* sftp = static_cast<sftp_session>(conn->sftp);
    auto* session = static_cast<ssh_session>(conn->session);
    const std::string path = remote_open_path(address);
    if (sftp_rmdir(sftp, path.c_str()) != SSH_OK) {
        fail_out(out, session, sftp, "SFTP rmdir failed");
        return out;
    }
    invalidate_host_cache(address.host);
    out.ok = true;
    return out;
}

OpResult Client::unlink(const Address& address)
{
    OpResult out;
    if (is_filesystem_root(address)) {
        out.err = "Refusing to delete the SSH root.";
        return out;
    }
    HostConns& host = host_of(address.host);
    std::lock_guard lock(host.xfer.mu);
    std::string err;
    Conn* conn = connect_lane(host.xfer, address, "xfer", err);
    if (!conn) {
        out.err = std::move(err);
        return out;
    }
    auto* sftp = static_cast<sftp_session>(conn->sftp);
    auto* session = static_cast<ssh_session>(conn->session);
    const std::string path = remote_open_path(address);
    if (sftp_unlink(sftp, path.c_str()) != SSH_OK) {
        fail_out(out, session, sftp, "SFTP unlink failed");
        return out;
    }
    invalidate_host_cache(address.host);
    out.ok = true;
    return out;
}

OpResult Client::rename(const Address& src, const Address& dest)
{
    OpResult out;
    if (src.host != dest.host) {
        out.err = "SSH rename must stay on the same host.";
        return out;
    }
    if (is_filesystem_root(src) || is_filesystem_root(dest)) {
        out.err = "Refusing to rename the SSH root.";
        return out;
    }
    HostConns& host = host_of(src.host);
    std::lock_guard lock(host.xfer.mu);
    std::string err;
    Conn* conn = connect_lane(host.xfer, src, "xfer", err);
    if (!conn) {
        out.err = std::move(err);
        return out;
    }
    auto* sftp = static_cast<sftp_session>(conn->sftp);
    auto* session = static_cast<ssh_session>(conn->session);
    const std::string from = remote_open_path(src);
    const std::string to = remote_open_path(dest);
    if (sftp_rename(sftp, from.c_str(), to.c_str()) != SSH_OK) {
        fail_out(out, session, sftp, "SFTP rename failed");
        return out;
    }
    invalidate_host_cache(src.host);
    out.ok = true;
    return out;
}

struct Client::RemoteRead::Impl {
    HostConns* host = nullptr;
    std::unique_lock<std::mutex> lock;
    void* file = nullptr;
    std::uint64_t size = 0;
};

Client::RemoteRead::RemoteRead() = default;

Client::RemoteRead::~RemoteRead()
{
    close();
}

Client::RemoteRead::RemoteRead(RemoteRead&& other) noexcept
    : m_impl(std::move(other.m_impl))
{
}

Client::RemoteRead& Client::RemoteRead::operator=(RemoteRead&& other) noexcept
{
    if (this != &other) {
        close();
        m_impl = std::move(other.m_impl);
    }
    return *this;
}

bool Client::RemoteRead::open(const Address& address, std::string& err)
{
    close();
    auto impl = std::make_unique<Impl>();
    auto& client = Client::instance();
    impl->host = &client.host_of(address.host);
    impl->lock = std::unique_lock<std::mutex>(impl->host->xfer.mu);
    Conn* conn = client.connect_lane(impl->host->xfer, address, "xfer", err);
    if (!conn) {
        impl->lock.unlock();
        return false;
    }
    auto* sftp = static_cast<sftp_session>(conn->sftp);
    const std::string path = remote_open_path(address);
    sftp_file file = sftp_open(sftp, path.c_str(), O_RDONLY, 0);
    if (!file) {
        const auto mapped = map_sftp(
            static_cast<ssh_session>(conn->session),
            sftp,
            "SFTP open failed");
        err = mapped.text;
        impl->lock.unlock();
        return false;
    }
    sftp_attributes attr = sftp_fstat(file);
    impl->size = attr ? attr->size : 0;
    if (attr)
        sftp_attributes_free(attr);
    impl->file = file;
    m_impl = std::move(impl);
    return true;
}

bool Client::RemoteRead::is_open() const noexcept
{
    return m_impl && m_impl->file;
}

std::uint64_t Client::RemoteRead::size() const noexcept
{
    return m_impl ? m_impl->size : 0;
}

std::int64_t Client::RemoteRead::read(void* buf, std::size_t n, std::string& err)
{
    if (!is_open() || !buf) {
        err = "SSH read is not open.";
        return -1;
    }
    const ssize_t got = sftp_read(
        static_cast<sftp_file>(m_impl->file),
        buf,
        n);
    if (got < 0) {
        err = "SFTP read failed";
        return -1;
    }
    return static_cast<std::int64_t>(got);
}

void Client::RemoteRead::close()
{
    if (!m_impl)
        return;
    if (m_impl->file) {
        sftp_close(static_cast<sftp_file>(m_impl->file));
        m_impl->file = nullptr;
    }
    m_impl.reset();
}

void Client::invalidate_host_cache(const std::string& host)
{
    std::lock_guard lock(m_cache_mu);
    const std::string prefix = host + "\n";
    for (auto it = m_list_cache.begin(); it != m_list_cache.end();) {
        if (it->first.rfind(prefix, 0) == 0)
            it = m_list_cache.erase(it);
        else
            ++it;
    }
}

void Client::invalidate(const Address& address)
{
    invalidate_host_cache(address.host);
}

std::vector<std::string> Client::config_hosts() const
{
    return list_ssh_config_hosts();
}

std::vector<std::string> list_ssh_config_hosts()
{
    std::vector<std::string> hosts;
    const auto cfg = user_ssh_config_path();
    parse_host_aliases(cfg, hosts);
    std::sort(hosts.begin(), hosts.end());
    hosts.erase(std::unique(hosts.begin(), hosts.end()), hosts.end());
    std::string joined;
    for (const auto& host : hosts) {
        if (!joined.empty())
            joined += ',';
        joined += host;
    }
    ssh_log(
        std::string("config-hosts file=\"") + media::path::path_to_utf8(cfg)
        + "\" n=" + std::to_string(hosts.size())
        + " hosts=" + joined);
    return hosts;
}

#else

ListResult Client::list(const Address&, bool)
{
    ListResult out;
    out.err = "SSH support is not built";
    return out;
}

BytesResult Client::get(const Address&, std::uint64_t, GetProgress)
{
    BytesResult out;
    out.err = "SSH support is not built";
    return out;
}

StatResult Client::stat(const Address&)
{
    StatResult out;
    out.err = "SSH support is not built";
    return out;
}

OpResult Client::put_file(const Address&, std::string_view, PutProgress)
{
    OpResult out;
    out.err = "SSH support is not built";
    return out;
}

OpResult Client::put_path(const Address&, std::string_view, PutProgress, CancelCheck)
{
    OpResult out;
    out.err = "SSH support is not built";
    return out;
}

OpResult Client::put_bytes(const Address&, std::string_view, PutProgress, CancelCheck)
{
    OpResult out;
    out.err = "SSH support is not built";
    return out;
}

OpResult Client::get_to_path(const Address&, std::string_view, GetProgress, CancelCheck)
{
    OpResult out;
    out.err = "SSH support is not built";
    return out;
}

OpResult Client::mkdir_p(const Address&)
{
    OpResult out;
    out.err = "SSH support is not built";
    return out;
}

OpResult Client::copy_remote(const Address&, const Address&, GetProgress, CancelCheck)
{
    OpResult out;
    out.err = "SSH support is not built";
    return out;
}

OpResult Client::remove(const Address&)
{
    OpResult out;
    out.err = "SSH support is not built";
    return out;
}

OpResult Client::rmdir(const Address&)
{
    OpResult out;
    out.err = "SSH support is not built";
    return out;
}

OpResult Client::unlink(const Address&)
{
    OpResult out;
    out.err = "SSH support is not built";
    return out;
}

OpResult Client::rename(const Address&, const Address&)
{
    OpResult out;
    out.err = "SSH support is not built";
    return out;
}

void Client::invalidate(const Address&) {}

struct Client::RemoteRead::Impl {};

Client::RemoteRead::RemoteRead() = default;
Client::RemoteRead::~RemoteRead() = default;
Client::RemoteRead::RemoteRead(RemoteRead&&) noexcept = default;
Client::RemoteRead& Client::RemoteRead::operator=(RemoteRead&&) noexcept = default;

bool Client::RemoteRead::open(const Address&, std::string& err)
{
    err = "SSH support is not built";
    return false;
}

bool Client::RemoteRead::is_open() const noexcept
{
    return false;
}

std::uint64_t Client::RemoteRead::size() const noexcept
{
    return 0;
}

std::int64_t Client::RemoteRead::read(void*, std::size_t, std::string& err)
{
    err = "SSH support is not built";
    return -1;
}

void Client::RemoteRead::close() {}

std::vector<std::string> Client::config_hosts() const
{
    return {};
}

std::vector<std::string> list_ssh_config_hosts()
{
    return {};
}

#endif

} // namespace pm::vfs::ssh
