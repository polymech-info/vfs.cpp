#include <pm/vfs/ftp/client.hpp>

#include "core/net_online.hpp"
#include "logging/logger.h"
#include "policy/app_policy.hpp"

#include <curl/curl.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <mutex>
#include <sstream>
#include <vector>
#include "string/string_utils.hpp"

namespace pm::vfs::ftp {
namespace {

void ftp_log(const std::string& msg)
{
    logger::info(std::string("[ftp] ") + msg);
}

void ensure_curl()
{
    static std::once_flag once;
    std::call_once(once, []() { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

bool policy_blocks(std::string& err, FailKind& fail)
{
    if (pm::policy::ftp_access_allowed())
        return false;
    err = "FTP access is disabled by policy.";
    fail = FailKind::Denied;
    return true;
}

bool stop_now(const Client::CancelCheck& cancel)
{
    return static_cast<bool>(cancel) && cancel();
}

void mark_cancelled(OpResult& out)
{
    out.cancelled = true;
    out.err = "Cancelled";
}

std::string pct_path_seg(std::string_view in)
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

std::string encoded_path(const Address& address, bool dir)
{
    std::string path;
    if (address.path.empty() || address.path == "/") {
        path = "/";
    } else {
        path = "/";
        for (size_t i = 0; i < address.segments.size(); ++i) {
            if (i > 0)
                path += '/';
            path += pct_path_seg(address.segments[i]);
        }
        if (path.size() == 1 && address.path != "/") {
            std::string rest = address.path;
            if (rest.front() == '/')
                rest.erase(rest.begin());
            path += pct_path_seg(rest);
        }
    }
    if (dir && path.back() != '/')
        path += '/';
    return path;
}

std::string curl_url(const Address& address, bool dir)
{
    std::string url = address.scheme == "ftps" ? "ftps://" : "ftp://";
    url += address.host;
    if (address.port > 0) {
        url += ':';
        url += std::to_string(address.port);
    }
    url += encoded_path(address, dir);
    return url;
}

FailKind fail_from_ftp(long code)
{
    if (code == 530 || code == 532 || code == 550)
        return code == 550 ? FailKind::Missing : FailKind::Denied;
    if (code == 452)
        return FailKind::NoSpace;
    return FailKind::Other;
}

size_t write_string(char* ptr, size_t size, size_t nmemb, void* user)
{
    auto* out = static_cast<std::string*>(user);
    out->append(ptr, size * nmemb);
    return size * nmemb;
}

size_t write_vec(char* ptr, size_t size, size_t nmemb, void* user)
{
    auto* out = static_cast<std::vector<std::uint8_t>*>(user);
    const auto n = size * nmemb;
    out->insert(out->end(), ptr, ptr + n);
    return n;
}

size_t write_file(char* ptr, size_t size, size_t nmemb, void* user)
{
    auto* file = static_cast<std::FILE*>(user);
    return std::fwrite(ptr, size, nmemb, file);
}

size_t read_file(char* ptr, size_t size, size_t nmemb, void* user)
{
    auto* file = static_cast<std::FILE*>(user);
    return std::fread(ptr, size, nmemb, file);
}

struct ByteSrc {
    const char* data = nullptr;
    std::size_t left = 0;
};

size_t read_bytes(char* ptr, size_t size, size_t nmemb, void* user)
{
    auto* src = static_cast<ByteSrc*>(user);
    const std::size_t want = size * nmemb;
    const std::size_t n = (std::min)(want, src->left);
    if (n)
        std::memcpy(ptr, src->data, n);
    src->data += n;
    src->left -= n;
    return n;
}

struct ProgressState {
    Client::GetProgress on_progress;
    Client::CancelCheck cancel;
};

int xfer_progress(void* user, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow)
{
    auto* st = static_cast<ProgressState*>(user);
    if (st && stop_now(st->cancel))
        return 1;
    if (st && st->on_progress) {
        if (dltotal > 0 || dlnow > 0)
            st->on_progress(static_cast<std::uint64_t>(dlnow), static_cast<std::uint64_t>(dltotal));
        else
            st->on_progress(static_cast<std::uint64_t>(ulnow), static_cast<std::uint64_t>(ultotal));
    }
    return 0;
}

bool apply_auth(CURL* easy, const Address& address, std::string& err)
{
    if (pm::net::remote_host_should_skip(address.host)) {
        err = pm::net::k_no_internet_err;
        return false;
    }
    if (!address.user.empty())
        curl_easy_setopt(easy, CURLOPT_USERNAME, address.user.c_str());
    if (!address.password.empty())
        curl_easy_setopt(easy, CURLOPT_PASSWORD, address.password.c_str());
    curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT_MS, pm::net::k_fail_fast_connect_ms);
    curl_easy_setopt(easy, CURLOPT_TIMEOUT, 0L);
    curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(easy, CURLOPT_FTP_FILEMETHOD, (long)CURLFTPMETHOD_SINGLECWD);
    if (address.scheme == "ftps")
        curl_easy_setopt(easy, CURLOPT_USE_SSL, (long)CURLUSESSL_ALL);
    return true;
}

void take_curl_fail(std::string& err, FailKind& fail, CURL* easy, CURLcode rc, const char* fallback)
{
    long code = 0;
    curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &code);
    fail = fail_from_ftp(code);
    if (rc == CURLE_ABORTED_BY_CALLBACK) {
        err = "Cancelled";
        return;
    }
    const char* curl_err = curl_easy_strerror(rc);
    err = fallback ? fallback : "FTP failed";
    if (curl_err && *curl_err) {
        err += ": ";
        err += curl_err;
    }
    if (code > 0)
        err += " (" + std::to_string(code) + ")";
}

int month_num(std::string_view name)
{
    static constexpr const char* k[] = {
        "jan", "feb", "mar", "apr", "may", "jun",
        "jul", "aug", "sep", "oct", "nov", "dec"};
    std::string lower(name);
    lower = media::strutil::lower_ascii(std::move(lower));
    for (int i = 0; i < 12; ++i) {
        if (lower.rfind(k[i], 0) == 0)
            return i;
    }
    return -1;
}

std::int64_t unix_from_ymdhms(int y, int mo, int d, int h, int mi, int s)
{
    std::tm tm{};
    tm.tm_year = y - 1900;
    tm.tm_mon = mo;
    tm.tm_mday = d;
    tm.tm_hour = h;
    tm.tm_min = mi;
    tm.tm_sec = s;
#if defined(_WIN32)
    return static_cast<std::int64_t>(_mkgmtime(&tm));
#else
    return static_cast<std::int64_t>(timegm(&tm));
#endif
}

bool parse_mlsd_line(std::string_view line, Entry& out)
{
    const auto space = line.find(' ');
    if (space == std::string_view::npos || space + 1 >= line.size())
        return false;
    out.name = std::string(line.substr(space + 1));
    if (out.name.empty() || out.name == "." || out.name == "..")
        return false;
    std::string_view facts = line.substr(0, space);
    while (!facts.empty()) {
        const auto semi = facts.find(';');
        const std::string_view fact = facts.substr(0, semi);
        const auto eq = fact.find('=');
        if (eq != std::string_view::npos) {
            const auto key = fact.substr(0, eq);
            const auto val = fact.substr(eq + 1);
            if (key == "type")
                out.is_dir = val == "dir" || val == "cdir" || val == "pdir";
            else if (key == "size") {
                try {
                    out.size = std::stoull(std::string(val));
                } catch (...) {
                }
            } else if (key == "modify" && val.size() >= 14) {
                try {
                    const int y = std::stoi(std::string(val.substr(0, 4)));
                    const int mo = std::stoi(std::string(val.substr(4, 2))) - 1;
                    const int d = std::stoi(std::string(val.substr(6, 2)));
                    const int h = std::stoi(std::string(val.substr(8, 2)));
                    const int mi = std::stoi(std::string(val.substr(10, 2)));
                    const int s = std::stoi(std::string(val.substr(12, 2)));
                    out.mtime = unix_from_ymdhms(y, mo, d, h, mi, s);
                } catch (...) {
                }
            }
        }
        if (semi == std::string_view::npos)
            break;
        facts.remove_prefix(semi + 1);
    }
    return !out.name.empty();
}

bool parse_unix_list_line(std::string_view line, Entry& out)
{
    if (line.empty())
        return false;
    const char kind = line.front();
    if (kind != '-' && kind != 'd' && kind != 'l')
        return false;
    out.is_dir = kind == 'd';
    std::vector<std::string> cols;
    std::string cur;
    for (char ch : line) {
        if (ch == ' ' || ch == '\t') {
            if (!cur.empty()) {
                cols.push_back(std::move(cur));
                cur.clear();
            }
        } else {
            cur.push_back(ch);
        }
    }
    if (!cur.empty())
        cols.push_back(std::move(cur));
    if (cols.size() < 8)
        return false;
    try {
        out.size = std::stoull(cols[4]);
    } catch (...) {
    }
    const int mo = month_num(cols[5]);
    if (mo >= 0) {
        try {
            const int d = std::stoi(cols[6]);
            int y = 0;
            int h = 0;
            int mi = 0;
            if (cols[7].find(':') != std::string::npos) {
                const auto colon = cols[7].find(':');
                h = std::stoi(cols[7].substr(0, colon));
                mi = std::stoi(cols[7].substr(colon + 1));
                y = static_cast<int>(std::time(nullptr) / 31536000) + 1970;
            } else {
                y = std::stoi(cols[7]);
            }
            out.mtime = unix_from_ymdhms(y, mo, d, h, mi, 0);
        } catch (...) {
        }
    }
    std::size_t name_off = 0;
    int skipped = 0;
    for (std::size_t i = 0; i < line.size() && skipped < 8; ++i) {
        if (line[i] != ' ' && (i == 0 || line[i - 1] == ' '))
            ++skipped;
        if (skipped == 8) {
            name_off = i;
            break;
        }
    }
    while (name_off < line.size() && line[name_off] == ' ')
        ++name_off;
    out.name = std::string(line.substr(name_off));
    const auto arrow = out.name.find(" -> ");
    if (arrow != std::string::npos)
        out.name.resize(arrow);
    return !out.name.empty() && out.name != "." && out.name != "..";
}

bool parse_windows_list_line(std::string_view line, Entry& out)
{
    // 01-15-26  07:32PM       <DIR>          folder
    // 01-15-26  07:32PM                  123 file.txt
    if (line.size() < 20)
        return false;
    const bool dir = line.find("<DIR>") != std::string_view::npos;
    out.is_dir = dir;
    std::vector<std::string> cols;
    std::string cur;
    for (char ch : line) {
        if (ch == ' ' || ch == '\t') {
            if (!cur.empty()) {
                cols.push_back(std::move(cur));
                cur.clear();
            }
        } else {
            cur.push_back(ch);
        }
    }
    if (!cur.empty())
        cols.push_back(std::move(cur));
    if (cols.size() < 4)
        return false;
    if (!dir) {
        try {
            out.size = std::stoull(cols[2]);
        } catch (...) {
        }
        out.name = cols.back();
    } else {
        out.name = cols.back();
    }
    return !out.name.empty() && out.name != "." && out.name != "..";
}

std::vector<Entry> parse_listing(const std::string& body, const Address& folder)
{
    std::vector<Entry> out;
    std::string line;
    std::istringstream in(body);
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
            line.pop_back();
        if (line.empty())
            continue;
        Entry entry;
        if (line.find("type=") != std::string::npos && line.find(';') != std::string::npos)
            (void)parse_mlsd_line(line, entry);
        else if (!parse_unix_list_line(line, entry))
            (void)parse_windows_list_line(line, entry);
        if (entry.name.empty())
            continue;
        entry.path = join_remote_path(
            folder.path.empty() ? "/" : folder.path,
            entry.name);
        out.push_back(std::move(entry));
    }
    return out;
}

struct Easy {
    CURL* h = nullptr;
    Easy()
        : h(curl_easy_init())
    {
    }
    ~Easy()
    {
        if (h)
            curl_easy_cleanup(h);
    }
    Easy(const Easy&) = delete;
    Easy& operator=(const Easy&) = delete;
};

} // namespace

Client& Client::instance()
{
    static Client client;
    return client;
}

std::string Client::cache_key(const Address& address, std::string_view resolved)
{
    std::string key = address.scheme;
    key += '\n';
    key += address.user;
    key += '@';
    key += address.host;
    key += ':';
    key += std::to_string(address.port);
    key += '\n';
    if (!resolved.empty())
        key.append(resolved.data(), resolved.size());
    return key;
}

bool Client::cache_lookup(const std::string& key, ListResult& out)
{
    std::lock_guard lock(m_cache_mu);
    const auto it = m_list_cache.find(key);
    if (it == m_list_cache.end())
        return false;
    if (std::chrono::steady_clock::now() - it->second.at > k_list_ttl)
        return false;
    out.ok = true;
    out.from_cache = true;
    out.entries = it->second.entries;
    out.resolved_path = it->second.resolved_path;
    return true;
}

void Client::put_cache(const std::string& key, CacheRow row)
{
    std::lock_guard lock(m_cache_mu);
    row.at = std::chrono::steady_clock::now();
    m_list_cache[key] = std::move(row);
    while (m_list_cache.size() > k_list_cache_max)
        m_list_cache.erase(m_list_cache.begin());
}

void Client::invalidate_host_cache(const Address& address)
{
    std::lock_guard lock(m_cache_mu);
    const std::string prefix = address.scheme + "\n" + address.user + "@"
        + address.host + ":" + std::to_string(address.port) + "\n";
    for (auto it = m_list_cache.begin(); it != m_list_cache.end();) {
        if (it->first.rfind(prefix, 0) == 0)
            it = m_list_cache.erase(it);
        else
            ++it;
    }
}

void Client::invalidate(const Address& address)
{
    invalidate_host_cache(address);
}

ListResult Client::list(const Address& address, bool force)
{
    ListResult out;
    if (policy_blocks(out.err, out.fail))
        return out;
    const std::string open_path = address.path.empty() ? "/" : address.path;
    const std::string request_key = cache_key(address, open_path);
    ftp_log(
        std::string("list host=") + address.host
        + " path=\"" + open_path + "\" force=" + (force ? "1" : "0"));
    if (!force && cache_lookup(request_key, out))
        return out;

    std::lock_guard lock(m_mu);
    if (!force && cache_lookup(request_key, out))
        return out;

    ensure_curl();
    Easy easy;
    if (!easy.h) {
        out.err = "Could not start FTP.";
        return out;
    }
    const std::string url = curl_url(address, true);
    std::string body;
    if (!apply_auth(easy.h, address, out.err))
        return out;
    curl_easy_setopt(easy.h, CURLOPT_URL, url.c_str());
    curl_easy_setopt(easy.h, CURLOPT_WRITEFUNCTION, write_string);
    curl_easy_setopt(easy.h, CURLOPT_WRITEDATA, &body);
    curl_easy_setopt(easy.h, CURLOPT_CUSTOMREQUEST, "MLSD");
    CURLcode rc = curl_easy_perform(easy.h);
    if (rc != CURLE_OK) {
        body.clear();
        curl_easy_setopt(easy.h, CURLOPT_CUSTOMREQUEST, nullptr);
        rc = curl_easy_perform(easy.h);
    }
    if (rc != CURLE_OK) {
        take_curl_fail(out.err, out.fail, easy.h, rc, "Unable to list this FTP folder");
        ftp_log(std::string("list fail ") + out.err);
        return out;
    }
    out.entries = parse_listing(body, address);
    out.ok = true;
    out.resolved_path = open_path;
    put_cache(request_key, CacheRow{out.entries, out.resolved_path, {}});
    ftp_log(
        std::string("list ok host=") + address.host
        + " n=" + std::to_string(out.entries.size()));
    return out;
}

StatResult Client::stat(const Address& address)
{
    StatResult out;
    if (policy_blocks(out.err, out.fail))
        return out;
    if (address.path.empty() || address.path == "/") {
        out.ok = true;
        out.exists = true;
        out.is_dir = true;
        return out;
    }
    const auto listed = list(parent_of(address), false);
    if (!listed.ok) {
        // 550 on the parent LIST is common when the folder is not there
        // yet (copy into /test before MKD). Treat as "dest missing".
        if (listed.fail == FailKind::Missing) {
            out.ok = true;
            out.exists = false;
            return out;
        }
        out.err = listed.err;
        out.fail = listed.fail;
        return out;
    }
    out.ok = true;
    const std::string leaf = address.segments.empty()
        ? std::string{}
        : address.segments.back();
    for (const auto& entry : listed.entries) {
        if (entry.name != leaf)
            continue;
        out.exists = true;
        out.is_dir = entry.is_dir;
        out.size = entry.size;
        out.mtime = entry.mtime;
        return out;
    }
    return out;
}

BytesResult Client::get(
    const Address& address,
    std::uint64_t max_bytes,
    GetProgress on_progress)
{
    BytesResult out;
    if (policy_blocks(out.err, out.fail))
        return out;
    ensure_curl();
    Easy easy;
    if (!easy.h) {
        out.err = "Could not start FTP.";
        return out;
    }
    std::lock_guard lock(m_mu);
    const std::string url = curl_url(address, false);
    if (!apply_auth(easy.h, address, out.err))
        return out;
    curl_easy_setopt(easy.h, CURLOPT_URL, url.c_str());
    curl_easy_setopt(easy.h, CURLOPT_WRITEFUNCTION, write_vec);
    curl_easy_setopt(easy.h, CURLOPT_WRITEDATA, &out.bytes);
    curl_easy_setopt(easy.h, CURLOPT_MAXFILESIZE_LARGE, static_cast<curl_off_t>(max_bytes));
    ProgressState progress{std::move(on_progress), {}};
    curl_easy_setopt(easy.h, CURLOPT_XFERINFOFUNCTION, xfer_progress);
    curl_easy_setopt(easy.h, CURLOPT_XFERINFODATA, &progress);
    curl_easy_setopt(easy.h, CURLOPT_NOPROGRESS, 0L);
    const CURLcode rc = curl_easy_perform(easy.h);
    if (rc != CURLE_OK) {
        take_curl_fail(out.err, out.fail, easy.h, rc, "FTP download failed");
        out.bytes.clear();
        return out;
    }
    if (out.bytes.size() > max_bytes) {
        out.err = "Remote file is too large to open in memory.";
        out.bytes.clear();
        return out;
    }
    out.ok = true;
    return out;
}

OpResult Client::get_to_path(
    const Address& address,
    std::string_view local_path,
    GetProgress on_progress,
    CancelCheck cancel)
{
    OpResult out;
    if (policy_blocks(out.err, out.fail))
        return out;
    if (stop_now(cancel)) {
        mark_cancelled(out);
        return out;
    }
    ensure_curl();
    Easy easy;
    if (!easy.h) {
        out.err = "Could not start FTP.";
        return out;
    }
    std::FILE* file = std::fopen(std::string(local_path).c_str(), "wb");
    if (!file) {
        out.err = "Could not write the local destination.";
        out.fail = FailKind::Denied;
        return out;
    }
    std::lock_guard lock(m_mu);
    const std::string url = curl_url(address, false);
    if (!apply_auth(easy.h, address, out.err)) {
        std::fclose(file);
        std::remove(std::string(local_path).c_str());
        return out;
    }
    curl_easy_setopt(easy.h, CURLOPT_URL, url.c_str());
    curl_easy_setopt(easy.h, CURLOPT_WRITEFUNCTION, write_file);
    curl_easy_setopt(easy.h, CURLOPT_WRITEDATA, file);
    ProgressState progress{std::move(on_progress), cancel};
    curl_easy_setopt(easy.h, CURLOPT_XFERINFOFUNCTION, xfer_progress);
    curl_easy_setopt(easy.h, CURLOPT_XFERINFODATA, &progress);
    curl_easy_setopt(easy.h, CURLOPT_NOPROGRESS, 0L);
    const CURLcode rc = curl_easy_perform(easy.h);
    std::fclose(file);
    if (rc == CURLE_ABORTED_BY_CALLBACK) {
        mark_cancelled(out);
        std::remove(std::string(local_path).c_str());
        return out;
    }
    if (rc != CURLE_OK) {
        take_curl_fail(out.err, out.fail, easy.h, rc, "FTP download failed");
        std::remove(std::string(local_path).c_str());
        return out;
    }
    out.ok = true;
    return out;
}

OpResult Client::mkdir_p(const Address& address)
{
    OpResult out;
    if (policy_blocks(out.err, out.fail))
        return out;
    if (address.path.empty() || address.path == "/") {
        out.ok = true;
        return out;
    }
    ensure_curl();
    Easy easy;
    if (!easy.h) {
        out.err = "Could not start FTP.";
        return out;
    }
    std::lock_guard lock(m_mu);
    const std::string url = curl_url(address, true);
    if (!apply_auth(easy.h, address, out.err))
        return out;
    curl_easy_setopt(easy.h, CURLOPT_URL, url.c_str());
    curl_easy_setopt(easy.h, CURLOPT_NOBODY, 1L);
    curl_easy_setopt(easy.h, CURLOPT_FTP_CREATE_MISSING_DIRS, (long)CURLFTP_CREATE_DIR_RETRY);
    curl_easy_setopt(easy.h, CURLOPT_WRITEFUNCTION, write_string);
    std::string sink;
    curl_easy_setopt(easy.h, CURLOPT_WRITEDATA, &sink);
    const CURLcode rc = curl_easy_perform(easy.h);
    if (rc != CURLE_OK) {
        take_curl_fail(out.err, out.fail, easy.h, rc, "Could not create the FTP folder");
        return out;
    }
    invalidate_host_cache(address);
    out.ok = true;
    return out;
}

OpResult Client::put_path(
    const Address& dest_file,
    std::string_view local_path,
    PutProgress on_progress,
    CancelCheck cancel)
{
    OpResult out;
    if (policy_blocks(out.err, out.fail))
        return out;
    if (stop_now(cancel)) {
        mark_cancelled(out);
        return out;
    }
    std::FILE* file = std::fopen(std::string(local_path).c_str(), "rb");
    if (!file) {
        out.err = "Could not read the local file.";
        out.fail = FailKind::Missing;
        return out;
    }
    std::fseek(file, 0, SEEK_END);
    const long sz = std::ftell(file);
    std::fseek(file, 0, SEEK_SET);
    ensure_curl();
    Easy easy;
    if (!easy.h) {
        std::fclose(file);
        out.err = "Could not start FTP.";
        return out;
    }
    std::lock_guard lock(m_mu);
    const std::string url = curl_url(dest_file, false);
    if (!apply_auth(easy.h, dest_file, out.err)) {
        std::fclose(file);
        return out;
    }
    curl_easy_setopt(easy.h, CURLOPT_URL, url.c_str());
    curl_easy_setopt(easy.h, CURLOPT_UPLOAD, 1L);
    curl_easy_setopt(easy.h, CURLOPT_READFUNCTION, read_file);
    curl_easy_setopt(easy.h, CURLOPT_READDATA, file);
    if (sz > 0)
        curl_easy_setopt(easy.h, CURLOPT_INFILESIZE_LARGE, static_cast<curl_off_t>(sz));
    curl_easy_setopt(easy.h, CURLOPT_FTP_CREATE_MISSING_DIRS, (long)CURLFTP_CREATE_DIR_RETRY);
    ProgressState progress{std::move(on_progress), cancel};
    curl_easy_setopt(easy.h, CURLOPT_XFERINFOFUNCTION, xfer_progress);
    curl_easy_setopt(easy.h, CURLOPT_XFERINFODATA, &progress);
    curl_easy_setopt(easy.h, CURLOPT_NOPROGRESS, 0L);
    const CURLcode rc = curl_easy_perform(easy.h);
    std::fclose(file);
    if (rc == CURLE_ABORTED_BY_CALLBACK) {
        mark_cancelled(out);
        return out;
    }
    if (rc != CURLE_OK) {
        take_curl_fail(out.err, out.fail, easy.h, rc, "FTP upload failed");
        return out;
    }
    invalidate_host_cache(dest_file);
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
    if (policy_blocks(out.err, out.fail))
        return out;
    if (stop_now(cancel)) {
        mark_cancelled(out);
        return out;
    }
    ensure_curl();
    Easy easy;
    if (!easy.h) {
        out.err = "Could not start FTP.";
        return out;
    }
    ByteSrc src{bytes.data(), bytes.size()};
    std::lock_guard lock(m_mu);
    const std::string url = curl_url(dest_file, false);
    if (!apply_auth(easy.h, dest_file, out.err))
        return out;
    curl_easy_setopt(easy.h, CURLOPT_URL, url.c_str());
    curl_easy_setopt(easy.h, CURLOPT_UPLOAD, 1L);
    curl_easy_setopt(easy.h, CURLOPT_READFUNCTION, read_bytes);
    curl_easy_setopt(easy.h, CURLOPT_READDATA, &src);
    curl_easy_setopt(easy.h, CURLOPT_INFILESIZE_LARGE, static_cast<curl_off_t>(bytes.size()));
    curl_easy_setopt(easy.h, CURLOPT_FTP_CREATE_MISSING_DIRS, (long)CURLFTP_CREATE_DIR_RETRY);
    ProgressState progress{std::move(on_progress), cancel};
    curl_easy_setopt(easy.h, CURLOPT_XFERINFOFUNCTION, xfer_progress);
    curl_easy_setopt(easy.h, CURLOPT_XFERINFODATA, &progress);
    curl_easy_setopt(easy.h, CURLOPT_NOPROGRESS, 0L);
    const CURLcode rc = curl_easy_perform(easy.h);
    if (rc == CURLE_ABORTED_BY_CALLBACK) {
        mark_cancelled(out);
        return out;
    }
    if (rc != CURLE_OK) {
        take_curl_fail(out.err, out.fail, easy.h, rc, "FTP upload failed");
        return out;
    }
    invalidate_host_cache(dest_file);
    out.ok = true;
    return out;
}

OpResult Client::remove(const Address& address)
{
    OpResult out;
    if (policy_blocks(out.err, out.fail))
        return out;
    ensure_curl();
    Easy easy;
    if (!easy.h) {
        out.err = "Could not start FTP.";
        return out;
    }
    const std::string leaf = address.segments.empty()
        ? std::string{}
        : address.segments.back();
    if (leaf.empty()) {
        out.err = "Cannot delete the FTP root.";
        return out;
    }
    Address parent = parent_of(address);
    const std::string url = curl_url(parent, true);
    const std::string abs = address.path.empty() || address.path.front() == '/'
        ? address.path
        : ("/" + address.path);
    const std::string dele = "DELE " + leaf;
    const std::string dele_abs = abs.empty() ? dele : ("DELE " + abs);
    const std::string rmd = "RMD " + leaf;
    // POSTQUOTE runs after CWD to the parent. CURLOPT_QUOTE is too early
    // (login cwd), so DELE name left /test/file in place.
    curl_slist* quote = curl_slist_append(nullptr, dele.c_str());
    std::lock_guard lock(m_mu);
    if (!apply_auth(easy.h, address, out.err))
        return out;
    curl_easy_setopt(easy.h, CURLOPT_URL, url.c_str());
    curl_easy_setopt(easy.h, CURLOPT_NOBODY, 1L);
    curl_easy_setopt(easy.h, CURLOPT_POSTQUOTE, quote);
    std::string sink;
    curl_easy_setopt(easy.h, CURLOPT_WRITEFUNCTION, write_string);
    curl_easy_setopt(easy.h, CURLOPT_WRITEDATA, &sink);
    CURLcode rc = curl_easy_perform(easy.h);
    curl_slist_free_all(quote);
    if (rc != CURLE_OK && dele_abs != dele) {
        quote = curl_slist_append(nullptr, dele_abs.c_str());
        curl_easy_setopt(easy.h, CURLOPT_POSTQUOTE, quote);
        rc = curl_easy_perform(easy.h);
        curl_slist_free_all(quote);
    }
    if (rc != CURLE_OK) {
        quote = curl_slist_append(nullptr, rmd.c_str());
        curl_easy_setopt(easy.h, CURLOPT_POSTQUOTE, quote);
        rc = curl_easy_perform(easy.h);
        curl_slist_free_all(quote);
    }
    if (rc != CURLE_OK) {
        take_curl_fail(out.err, out.fail, easy.h, rc, "FTP delete failed");
        return out;
    }
    invalidate_host_cache(address);
    out.ok = true;
    return out;
}

OpResult Client::rename(const Address& src, const Address& dest)
{
    OpResult out;
    if (policy_blocks(out.err, out.fail))
        return out;
    if (src.host != dest.host) {
        out.err = "FTP rename must stay on the same host.";
        return out;
    }
    const std::string from_leaf = src.segments.empty()
        ? std::string{}
        : src.segments.back();
    const std::string to_leaf = dest.segments.empty()
        ? std::string{}
        : dest.segments.back();
    if (from_leaf.empty() || to_leaf.empty()) {
        out.err = "Cannot rename the FTP root.";
        return out;
    }
    ensure_curl();
    Easy easy;
    if (!easy.h) {
        out.err = "Could not start FTP.";
        return out;
    }
    Address parent = parent_of(src);
    const std::string url = curl_url(parent, true);
    const std::string dest_path = dest.path.empty() || dest.path.front() == '/'
        ? dest.path
        : ("/" + dest.path);
    const std::string rnfr = "RNFR " + from_leaf;
    const std::string rnto = dest_path.empty()
        ? ("RNTO " + to_leaf)
        : ("RNTO " + dest_path);
    curl_slist* quote = curl_slist_append(nullptr, rnfr.c_str());
    quote = curl_slist_append(quote, rnto.c_str());
    std::lock_guard lock(m_mu);
    if (!apply_auth(easy.h, src, out.err))
        return out;
    curl_easy_setopt(easy.h, CURLOPT_URL, url.c_str());
    curl_easy_setopt(easy.h, CURLOPT_NOBODY, 1L);
    curl_easy_setopt(easy.h, CURLOPT_POSTQUOTE, quote);
    std::string sink;
    curl_easy_setopt(easy.h, CURLOPT_WRITEFUNCTION, write_string);
    curl_easy_setopt(easy.h, CURLOPT_WRITEDATA, &sink);
    const CURLcode rc = curl_easy_perform(easy.h);
    curl_slist_free_all(quote);
    if (rc != CURLE_OK) {
        take_curl_fail(out.err, out.fail, easy.h, rc, "FTP rename failed");
        return out;
    }
    invalidate_host_cache(src);
    out.ok = true;
    return out;
}

} // namespace pm::vfs::ftp
