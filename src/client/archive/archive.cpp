#include <pm/vfs/archive/archive.hpp>
#include "fs/path_sanitizer.hpp"
#include "member_reader.hpp"

#include <archive.h>
#include <archive_entry.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <utility>
#include "string/string_utils.hpp"

namespace pm::vfs::archive {
namespace {

namespace fs = std::filesystem;

std::mutex g_archive_mu;


bool ends_with(std::string_view text, std::string_view suffix)
{
    return text.size() >= suffix.size()
        && text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string filename_lower(const fs::path& path)
{
#if defined(__cpp_char8_t)
    auto u8 = path.filename().generic_u8string();
    return media::strutil::lower_ascii(std::string(reinterpret_cast<const char*>(u8.data()), u8.size()));
#else
    return media::strutil::lower_ascii(path.filename().generic_u8string());
#endif
}

std::string path_to_utf8(const fs::path& path)
{
#if defined(__cpp_char8_t)
    auto u8 = path.generic_u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
#else
    return path.generic_u8string();
#endif
}

bool safe_inner(std::string_view inner)
{
    if (inner.empty())
        return true;
    if (inner.front() == '/' || inner.front() == '\\')
        return false;
    std::size_t start = 0;
    while (start <= inner.size()) {
        const auto slash = inner.find('/', start);
        const auto part = inner.substr(
            start,
            slash == std::string_view::npos ? std::string_view::npos : slash - start);
        if (part.empty() || part == "." || part == "..")
            return false;
        if (part.find('\\') != std::string_view::npos || part.find(':') != std::string_view::npos)
            return false;
        if (slash == std::string_view::npos)
            break;
        start = slash + 1;
    }
    return true;
}

std::string normalize_member(std::string path)
{
    for (char& ch : path) {
        if (ch == '\\')
            ch = '/';
    }
    while (!path.empty() && path.front() == '/')
        path.erase(path.begin());
    while (path.size() > 1 && path.back() == '/')
        path.pop_back();
    if (path == ".")
        path.clear();
    return path;
}

bool member_is_dir(archive_entry* entry, const std::string& raw_path)
{
    const auto type = archive_entry_filetype(entry);
    if (type == AE_IFDIR)
        return true;
    return !raw_path.empty() && raw_path.back() == '/';
}

std::string member_path_raw(archive_entry* entry)
{
    const char* utf8 = archive_entry_pathname_utf8(entry);
    const char* raw = utf8 ? utf8 : archive_entry_pathname(entry);
    if (!raw)
        return {};
    std::string path = raw;
    for (char& ch : path) {
        if (ch == '\\')
            ch = '/';
    }
    while (!path.empty() && path.front() == '/')
        path.erase(path.begin());
    return path;
}

std::string member_key(std::string path)
{
    while (!path.empty() && path.back() == '/')
        path.pop_back();
    if (path == ".")
        path.clear();
    return path;
}

int open_reader(::archive* reader, const fs::path& path)
{
#if defined(_WIN32)
    return archive_read_open_filename_w(reader, path.c_str(), 65536);
#else
    return archive_read_open_filename(reader, path_to_utf8(path).c_str(), 65536);
#endif
}

int open_writer(::archive* writer, const fs::path& path)
{
#if defined(_WIN32)
    return archive_write_open_filename_w(writer, path.c_str());
#else
    return archive_write_open_filename(writer, path_to_utf8(path).c_str());
#endif
}

const char* arch_err(::archive* handle)
{
    const char* text = archive_error_string(handle);
    return (text && text[0]) ? text : "archive operation failed";
}

bool configure_writer(::archive* writer, const fs::path& archive_path, std::string& err)
{
    const std::string name = filename_lower(archive_path);
    int status = ARCHIVE_FAILED;
    if (ends_with(name, ".zip")) {
        status = archive_write_set_format_zip(writer);
        archive_write_set_format_option(writer, "zip", "hdrcharset", "UTF-8");
    } else if (ends_with(name, ".tar.gz") || ends_with(name, ".tgz")) {
        status = archive_write_set_format_pax_restricted(writer);
        if (status == ARCHIVE_OK)
            status = archive_write_add_filter_gzip(writer);
    } else if (ends_with(name, ".tar")) {
        status = archive_write_set_format_pax_restricted(writer);
    } else {
        err = "This archive can be browsed and extracted. Adding files is available for zip and tar.";
        return false;
    }
    if (status != ARCHIVE_OK) {
        err = arch_err(writer);
        return false;
    }
    return true;
}

bool copy_member(::archive* reader, ::archive* writer, archive_entry* entry, std::string& err)
{
    if (archive_write_header(writer, entry) != ARCHIVE_OK) {
        err = arch_err(writer);
        return false;
    }
    const void* block = nullptr;
    size_t size = 0;
    la_int64_t offset = 0;
    for (;;) {
        const int status = archive_read_data_block(reader, &block, &size, &offset);
        if (status == ARCHIVE_EOF)
            return true;
        if (status != ARCHIVE_OK && status != ARCHIVE_WARN) {
            err = arch_err(reader);
            return false;
        }
        if (size > 0 && archive_write_data(writer, block, size) < 0) {
            err = arch_err(writer);
            return false;
        }
    }
}

struct NewMember {
    std::string inner;
    bool is_dir = false;
    fs::path file;
};

bool write_new_member(
    ::archive* writer,
    const NewMember& member,
    std::string& err,
    std::uint64_t* bytes,
    const std::function<bool(std::uint64_t, std::uint64_t)>& pump = {})
{
    archive_entry* entry = archive_entry_new();
    if (!entry) {
        err = "Out of memory.";
        return false;
    }
    const std::string stored = member.is_dir ? (member.inner + "/") : member.inner;
    archive_entry_set_pathname_utf8(entry, stored.c_str());
    archive_entry_set_perm(entry, member.is_dir ? 0755 : 0644);
    archive_entry_set_filetype(entry, member.is_dir ? AE_IFDIR : AE_IFREG);
    std::uint64_t size = 0;
    std::ifstream in;
    if (!member.is_dir) {
        if (!member.file.empty()) {
            in.open(member.file, std::ios::binary);
            if (!in) {
                archive_entry_free(entry);
                err = "Could not read " + path_to_utf8(member.file);
                return false;
            }
            in.seekg(0, std::ios::end);
            const auto n = in.tellg();
            in.seekg(0, std::ios::beg);
            if (n < 0) {
                archive_entry_free(entry);
                err = "Could not size " + path_to_utf8(member.file);
                return false;
            }
            size = static_cast<std::uint64_t>(n);
        }
        archive_entry_set_size(entry, static_cast<la_int64_t>(size));
    }
    if (archive_write_header(writer, entry) != ARCHIVE_OK) {
        archive_entry_free(entry);
        err = arch_err(writer);
        return false;
    }
    archive_entry_free(entry);
    if (!member.is_dir && size > 0) {
        char buffer[65536];
        std::uint64_t have = 0;
        while (in && have < size) {
            in.read(buffer, sizeof(buffer));
            const auto got = in.gcount();
            if (got <= 0)
                break;
            if (archive_write_data(writer, buffer, static_cast<size_t>(got)) < 0) {
                err = arch_err(writer);
                return false;
            }
            have += static_cast<std::uint64_t>(got);
            if (pump && !pump(have, size)) {
                err = "Cancelled.";
                return false;
            }
        }
    }
    if (bytes)
        *bytes = size;
    return true;
}

bool replace_archive(const fs::path& archive_path, const fs::path& temp, std::string& err)
{
    std::error_code ec;
    const fs::path backup = archive_path.wstring() + L".tanit-bak";
    fs::remove(backup, ec);
    ec.clear();
    fs::rename(archive_path, backup, ec);
    if (ec) {
        err = "Could not replace the archive: " + ec.message();
        fs::remove(temp, ec);
        return false;
    }
    ec.clear();
    fs::rename(temp, archive_path, ec);
    if (ec) {
        std::error_code restore;
        fs::rename(backup, archive_path, restore);
        err = "Could not replace the archive: " + ec.message();
        fs::remove(temp, restore);
        return false;
    }
    fs::remove(backup, ec);
    return true;
}

bool rewrite(
    const fs::path& archive_path,
    const std::function<bool(const std::string& path, bool is_dir)>& keep,
    const std::vector<NewMember>& extra,
    std::string& err,
    std::uint64_t* written_bytes)
{
    if (!is_writable_file(archive_path)) {
        err = "This archive can be browsed and extracted. Adding files is available for zip and tar.";
        return false;
    }
    std::error_code ec;
    if (!fs::is_regular_file(archive_path, ec)) {
        err = "Archive file was not found.";
        return false;
    }

    ::archive* reader = archive_read_new();
    archive_read_support_filter_all(reader);
    archive_read_support_format_all(reader);
    if (open_reader(reader, archive_path) != ARCHIVE_OK) {
        err = arch_err(reader);
        archive_read_free(reader);
        return false;
    }

    const fs::path temp = archive_path.wstring() + L".tanit-writing";
    fs::remove(temp, ec);
    ::archive* writer = archive_write_new();
    if (!configure_writer(writer, archive_path, err) || open_writer(writer, temp) != ARCHIVE_OK) {
        if (err.empty())
            err = arch_err(writer);
        archive_read_free(reader);
        archive_write_free(writer);
        fs::remove(temp, ec);
        return false;
    }

    bool failed = false;
    for (;;) {
        archive_entry* entry = nullptr;
        const int status = archive_read_next_header(reader, &entry);
        if (status == ARCHIVE_EOF)
            break;
        if (status != ARCHIVE_OK && status != ARCHIVE_WARN) {
            err = arch_err(reader);
            failed = true;
            break;
        }
        const std::string raw = member_path_raw(entry);
        const bool is_dir = member_is_dir(entry, raw);
        const std::string key = member_key(raw);
        if (!safe_inner(key) || (keep && !keep(key, is_dir))) {
            archive_read_data_skip(reader);
            continue;
        }
        if (!copy_member(reader, writer, entry, err)) {
            failed = true;
            break;
        }
    }

    std::uint64_t bytes = 0;
    if (!failed) {
        for (const NewMember& member : extra) {
            std::uint64_t added = 0;
            if (!write_new_member(writer, member, err, &added)) {
                failed = true;
                break;
            }
            bytes += added;
        }
    }

    archive_read_free(reader);
    if (!failed && archive_write_close(writer) != ARCHIVE_OK) {
        err = arch_err(writer);
        failed = true;
    }
    archive_write_free(writer);
    if (failed) {
        fs::remove(temp, ec);
        return false;
    }
    if (!replace_archive(archive_path, temp, err))
        return false;
    if (written_bytes)
        *written_bytes = bytes;
    return true;
}

struct ScanHit {
    bool found = false;
    bool is_dir = false;
    std::uint64_t size = 0;
    std::int64_t mtime = 0;
};

bool scan(const fs::path& archive_path, const std::function<bool(const std::string&, archive_entry*)>& visit, std::string& err)
{
    std::error_code ec;
    if (!fs::is_regular_file(archive_path, ec)) {
        err = "Archive file was not found.";
        return false;
    }
    ::archive* reader = archive_read_new();
    archive_read_support_filter_all(reader);
    archive_read_support_format_all(reader);
    if (open_reader(reader, archive_path) != ARCHIVE_OK) {
        err = arch_err(reader);
        archive_read_free(reader);
        return false;
    }
    bool failed = false;
    for (;;) {
        archive_entry* entry = nullptr;
        const int status = archive_read_next_header(reader, &entry);
        if (status == ARCHIVE_EOF)
            break;
        if (status != ARCHIVE_OK && status != ARCHIVE_WARN) {
            err = arch_err(reader);
            failed = true;
            break;
        }
        const std::string path = member_key(member_path_raw(entry));
        const bool cont = !safe_inner(path) || visit(path, entry);
        archive_read_data_skip(reader);
        if (!cont)
            break;
    }
    archive_read_free(reader);
    return !failed;
}

bool under_inner(const std::string& path, const std::string& inner, std::string& rest)
{
    if (inner.empty()) {
        rest = path;
        return !path.empty();
    }
    if (path == inner) {
        rest.clear();
        return true;
    }
    const std::string prefix = inner + "/";
    if (path.size() <= prefix.size() || path.compare(0, prefix.size(), prefix) != 0)
        return false;
    rest = path.substr(prefix.size());
    return true;
}

} // namespace

bool is_uri(std::string_view uri) noexcept
{
    return uri.size() >= 8
        && (uri[0] == 'a' || uri[0] == 'A')
        && (uri[1] == 'r' || uri[1] == 'R')
        && (uri[2] == 'c' || uri[2] == 'C')
        && (uri[3] == 'h' || uri[3] == 'H')
        && (uri[4] == 'i' || uri[4] == 'I')
        && (uri[5] == 'v' || uri[5] == 'V')
        && (uri[6] == 'e' || uri[6] == 'E')
        && uri[7] == ':';
}

bool is_uri(std::wstring_view uri) noexcept
{
    return uri.size() >= 8
        && (uri[0] == L'a' || uri[0] == L'A')
        && (uri[1] == L'r' || uri[1] == L'R')
        && (uri[2] == L'c' || uri[2] == L'C')
        && (uri[3] == L'h' || uri[3] == L'H')
        && (uri[4] == L'i' || uri[4] == L'I')
        && (uri[5] == L'v' || uri[5] == L'V')
        && (uri[6] == L'e' || uri[6] == L'E')
        && uri[7] == L':';
}

bool is_browseable_file(const fs::path& path)
{
    const std::string name = filename_lower(path);
    static constexpr std::string_view k_suffixes[] = {
        ".zip", ".tar", ".tgz", ".tar.gz",
        ".tbz", ".tbz2", ".tar.bz2",
        ".txz", ".tar.xz",
        ".tzst", ".tar.zst",
        ".rar", ".7z", ".cab", ".iso",
    };
    for (const auto suffix : k_suffixes) {
        if (ends_with(name, suffix))
            return true;
    }
    return false;
}

bool is_browseable_file(std::wstring_view path)
{
    return is_browseable_file(std::filesystem::path(path));
}

bool is_writable_file(const fs::path& path)
{
    const std::string name = filename_lower(path);
    return ends_with(name, ".zip")
        || ends_with(name, ".tar")
        || ends_with(name, ".tar.gz")
        || ends_with(name, ".tgz");
}

bool parse(std::string_view uri, Location& out)
{
    out = {};
    if (!is_uri(uri) || uri.find('\0') != uri.npos)
        return false;
    const std::string_view rest = uri.substr(8);
    const auto bang = rest.find("!/");
    if (bang == std::string_view::npos)
        return false;
    const std::string archive_text(rest.substr(0, bang));
    std::string inner = normalize_member(std::string(rest.substr(bang + 2)));
    if (archive_text.empty() || !safe_inner(inner))
        return false;
    try {
        out.archive = media::path::path_from_utf8(archive_text);
    } catch (const std::system_error&) {
        return false;
    }
    out.inner = std::move(inner);
    return true;
}

std::string format(const Location& location)
{
    return "archive:" + path_to_utf8(location.archive) + "!/" + location.inner;
}

std::string root_uri(const fs::path& archive)
{
    Location location;
    location.archive = archive;
    return format(location);
}

Location parent_of(Location location)
{
    const auto slash = location.inner.find_last_of('/');
    if (slash == std::string::npos)
        location.inner.clear();
    else
        location.inner.resize(slash);
    return location;
}

Location child_of(Location location, std::string_view name)
{
    if (!location.inner.empty())
        location.inner.push_back('/');
    location.inner.append(name);
    return location;
}

Stat stat(std::string_view uri)
{
    Stat out;
    Location location;
    if (!parse(uri, location)) {
        out.err = "Invalid archive location.";
        return out;
    }
    std::lock_guard<std::mutex> lock(g_archive_mu);
    if (location.inner.empty()) {
        std::error_code ec;
        out.ok = true;
        out.exists = fs::is_regular_file(location.archive, ec);
        out.is_dir = out.exists;
        if (!out.exists)
            out.err = "Archive file was not found.";
        return out;
    }
    ScanHit hit;
    const bool scanned = scan(location.archive, [&](const std::string& path, archive_entry* entry) {
        std::string rest;
        if (!under_inner(path, location.inner, rest))
            return true;
        if (rest.empty()) {
            hit.found = true;
            hit.is_dir = member_is_dir(entry, member_path_raw(entry));
            if (!hit.is_dir && archive_entry_size_is_set(entry) && archive_entry_size(entry) > 0)
                hit.size = static_cast<std::uint64_t>(archive_entry_size(entry));
            hit.mtime = archive_entry_mtime(entry);
            return hit.is_dir;
        }
        hit.found = true;
        hit.is_dir = true;
        return false;
    }, out.err);
    if (!scanned)
        return out;
    out.ok = true;
    out.exists = hit.found;
    out.is_dir = hit.is_dir;
    out.size = hit.size;
    out.mtime = hit.mtime;
    return out;
}

ListResult list(std::string_view folder_uri)
{
    ListResult out;
    Location location;
    if (!parse(folder_uri, location)) {
        out.err = "Invalid archive location.";
        return out;
    }
    std::lock_guard<std::mutex> lock(g_archive_mu);
    std::map<std::string, Child> children;
    const bool scanned = scan(location.archive, [&](const std::string& path, archive_entry* entry) {
        std::string rest;
        if (!under_inner(path, location.inner, rest) || rest.empty())
            return true;
        const auto slash = rest.find('/');
        const std::string name = slash == std::string::npos ? rest : rest.substr(0, slash);
        if (name.empty())
            return true;
        Child& child = children[name];
        child.name = name;
        if (slash != std::string::npos || member_is_dir(entry, member_path_raw(entry))) {
            child.is_dir = true;
        } else if (!child.is_dir) {
            if (archive_entry_size_is_set(entry) && archive_entry_size(entry) > 0)
                child.size = static_cast<std::uint64_t>(archive_entry_size(entry));
            child.mtime = archive_entry_mtime(entry);
        }
        return true;
    }, out.err);
    if (!scanned)
        return out;
    out.ok = true;
    out.children.reserve(children.size());
    for (auto& [name, child] : children) {
        (void)name;
        out.children.push_back(std::move(child));
    }
    return out;
}

detail::MemberRead detail::read_member(const Location& location, std::FILE* sink, const OperationContext& ctx)
{
    using Reader = std::unique_ptr<::archive, decltype(&archive_read_free)>;
    Reader reader(archive_read_new(), &archive_read_free);
    if (!reader)
        return {"EIO", "Could not allocate an archive reader."};
    archive_read_support_filter_all(reader.get());
    archive_read_support_format_all(reader.get());
    {
        // Synchronize pathname lookup with archive replacement. The open reader
        // then owns its input; user progress/cancellation callbacks must not hold the lock.
        std::lock_guard lock(g_archive_mu);
        std::error_code ec;
        if (!fs::is_regular_file(location.archive, ec))
            return {(!ec || ec == std::errc::no_such_file_or_directory) ? "ENOENT" : "EIO",
                    "Archive file was not found or is not readable."};
        if (open_reader(reader.get(), location.archive) != ARCHIVE_OK)
            return {"EIO", arch_err(reader.get())};
    }

    const auto prefix = location.inner + "/";
    archive_entry* entry = nullptr;
    for (;;) {
        if (const auto* code = stop_code(ctx))
            return {code};
        const int status = archive_read_next_header(reader.get(), &entry);
        if (status == ARCHIVE_EOF)
            return {"ENOENT", "File was not found in the archive."};
        if (status != ARCHIVE_OK && status != ARCHIVE_WARN)
            return {"EIO", arch_err(reader.get())};
        const auto raw = member_path_raw(entry);
        const auto key = member_key(raw);
        if (key == location.inner) {
            if (member_is_dir(entry, raw))
                return {"EISDIR"};
            if (archive_entry_filetype(entry) != AE_IFREG || archive_entry_hardlink(entry))
                return {"EINVAL", "Only regular archive files can be materialized."};
            break;
        }
        if (key.compare(0, prefix.size(), prefix) == 0 && safe_inner(key))
            return {"EISDIR"}; // archives need not contain explicit directory entries
    }

    const bool known_size = archive_entry_size_is_set(entry) && archive_entry_size(entry) >= 0;
    const auto total = known_size ? static_cast<std::uint64_t>(archive_entry_size(entry)) : 0;
    MemberRead result;
    result.mtime = archive_entry_mtime(entry);
    char buffer[64 * 1024];
    for (;;) {
        if (const auto* code = stop_code(ctx))
            return {code};
        const auto n = archive_read_data(reader.get(), buffer, sizeof(buffer));
        if (n < 0)
            return {"EIO", arch_err(reader.get())};
        if (!n)
            break;
        const auto count = static_cast<std::size_t>(n);
        if (std::fwrite(buffer, 1, count, sink) != count)
            return {"EIO", "Could not write the archive preview."};
        result.size += count;
        if (ctx.on_progress)
            ctx.on_progress(result.size, total);
    }
    if (known_size && total != result.size)
        return {"EIO", "Incomplete archive member."};
    return result;
}

Result extract_file(std::string_view uri, const fs::path& dest)
{
    Result out;
    Location location;
    if (!parse(uri, location) || location.inner.empty()) {
        out.err = "Choose a file inside the archive.";
        return out;
    }
    std::lock_guard<std::mutex> lock(g_archive_mu);
    std::error_code ec;
    fs::create_directories(dest.parent_path(), ec);
    const fs::path part = dest.wstring() + L".part";
    bool found = false;
    bool failed = false;
    ::archive* reader = archive_read_new();
    archive_read_support_filter_all(reader);
    archive_read_support_format_all(reader);
    if (open_reader(reader, location.archive) != ARCHIVE_OK) {
        out.err = arch_err(reader);
        archive_read_free(reader);
        return out;
    }
    std::ofstream file;
    for (;;) {
        archive_entry* entry = nullptr;
        const int status = archive_read_next_header(reader, &entry);
        if (status == ARCHIVE_EOF)
            break;
        if (status != ARCHIVE_OK && status != ARCHIVE_WARN) {
            out.err = arch_err(reader);
            failed = true;
            break;
        }
        const std::string raw = member_path_raw(entry);
        const std::string path = member_key(raw);
        if (path != location.inner || member_is_dir(entry, raw)) {
            archive_read_data_skip(reader);
            continue;
        }
        found = true;
        file.open(part, std::ios::binary | std::ios::trunc);
        if (!file) {
            out.err = "Could not write the extracted file.";
            failed = true;
            break;
        }
        const void* block = nullptr;
        size_t size = 0;
        la_int64_t offset = 0;
        for (;;) {
            const int data = archive_read_data_block(reader, &block, &size, &offset);
            if (data == ARCHIVE_EOF)
                break;
            if (data != ARCHIVE_OK && data != ARCHIVE_WARN) {
                out.err = arch_err(reader);
                failed = true;
                break;
            }
            if (size > 0)
                file.write(static_cast<const char*>(block), static_cast<std::streamsize>(size));
            out.bytes += size;
        }
        break;
    }
    archive_read_free(reader);
    if (file.is_open())
        file.close();
    if (failed || !found) {
        fs::remove(part, ec);
        if (!found && out.err.empty())
            out.err = "File was not found in the archive.";
        return out;
    }
    fs::remove(dest, ec);
    ec.clear();
    fs::rename(part, dest, ec);
    if (ec) {
        fs::remove(part, ec);
        out.err = "Could not finish writing the extracted file.";
        out.bytes = 0;
        return out;
    }
    out.ok = true;
    return out;
}

Result add_file(std::string_view dest_uri, const fs::path& src)
{
    Result out;
    Location location;
    if (!parse(dest_uri, location) || location.inner.empty()) {
        out.err = "Choose a file inside the archive.";
        return out;
    }
    std::error_code ec;
    if (!fs::is_regular_file(src, ec)) {
        out.err = "Source file was not found.";
        return out;
    }
    std::lock_guard<std::mutex> lock(g_archive_mu);
    NewMember member;
    member.inner = location.inner;
    member.file = src;
    if (!rewrite(location.archive, [&](const std::string& path, bool) {
            return path != location.inner;
        }, {member}, out.err, &out.bytes)) {
        return out;
    }
    out.ok = true;
    return out;
}

Result add_empty_file(std::string_view dest_uri)
{
    Result out;
    Location location;
    if (!parse(dest_uri, location) || location.inner.empty()) {
        out.err = "Choose a file inside the archive.";
        return out;
    }
    std::lock_guard<std::mutex> lock(g_archive_mu);
    NewMember member;
    member.inner = location.inner;
    if (!rewrite(location.archive, [&](const std::string& path, bool) {
            return path != location.inner;
        }, {member}, out.err, &out.bytes)) {
        return out;
    }
    out.ok = true;
    return out;
}

namespace {

std::string path_key(const fs::path& path)
{
    std::error_code ec;
    fs::path abs = fs::absolute(path, ec);
    if (ec)
        abs = path;
    while (!abs.empty() && abs.filename().empty())
        abs = abs.parent_path();
    std::string key = path_to_utf8(abs);
#if defined(_WIN32)
    key = media::strutil::lower_ascii(key);
#endif
    while (!key.empty() && (key.back() == '/' || key.back() == '\\'))
        key.pop_back();
    return key;
}

} // namespace

static std::string_view member_leaf(std::string_view inner)
{
    const auto slash = inner.find_last_of('/');
    if (slash == std::string_view::npos)
        return inner;
    return inner.substr(slash + 1);
}

Result create(
    const fs::path& dest,
    const std::vector<fs::path>& sources,
    const CreateControl& control,
    const WalkGate& gate)
{
    Result out;
    if (sources.empty()) {
        out.err = "Select files or folders.";
        return out;
    }
    if (!is_writable_file(dest)) {
        out.err = "This archive can be browsed and extracted. Adding files is available for zip and tar.";
        return out;
    }

    const std::string dest_key = path_key(dest);
    std::vector<NewMember> members;
    std::uint64_t files_total = 0;
    std::map<std::string, char> used;
    auto push = [&](std::string inner, bool is_dir, const fs::path& file) -> bool {
        inner = normalize_member(std::move(inner));
        if (inner.empty() || !safe_inner(inner)) {
            out.err = "A selected name cannot be stored in the archive.";
            return false;
        }
        if (!used.emplace(inner, 0).second) {
            out.err = "Two items would be stored as " + inner + ".";
            return false;
        }
        NewMember member;
        member.inner = std::move(inner);
        member.is_dir = is_dir;
        member.file = file;
        if (!member.is_dir)
            ++files_total;
        members.push_back(std::move(member));
        return true;
    };
    auto yield = [&](std::string_view name) -> bool {
        if (!control)
            return true;
        CreateTick tick;
        tick.name = name;
        if (control(tick))
            return true;
        out.cancelled = true;
        out.err = "Cancelled.";
        return false;
    };

    for (fs::path src : sources) {
        while (!src.empty() && src.filename().empty())
            src = src.parent_path();
        if (src.empty() || path_key(src) == dest_key)
            continue;
        std::error_code ec;
        if (fs::is_regular_file(src, ec)) {
            if (gate && !gate(src, false).take)
                continue;
            const std::string shown = path_to_utf8(src.filename());
            if (!push(shown, false, src) || !yield(shown))
                return out;
            continue;
        }
        if (!fs::is_directory(src, ec)) {
            out.err = "Not a file or folder: " + path_to_utf8(src);
            return out;
        }
        const std::string root = path_to_utf8(src.filename());
        if (root.empty() || root == "." || root == "..") {
            out.err = "Cannot compress this folder.";
            return out;
        }
        WalkChoice root_choice;
        if (gate)
            root_choice = gate(src, true);
        if (!root_choice.take && !root_choice.descend)
            continue;
        if (root_choice.take && !push(root, true, {}))
            return out;
        if (!root_choice.descend)
            continue;

        fs::recursive_directory_iterator it(
            src,
            fs::directory_options::skip_permission_denied,
            ec);
        const fs::recursive_directory_iterator end;
        for (; !ec && it != end; it.increment(ec)) {
            const fs::path child = it->path();
            if (path_key(child) == dest_key)
                continue;
            std::error_code rec;
            if (it->is_symlink(rec))
                continue;
            const fs::path rel = fs::relative(child, src, rec);
            if (rec) {
                out.err = "Could not read " + path_to_utf8(child);
                return out;
            }
            const std::string inner = root + "/" + path_to_utf8(rel);
            if (it->is_directory(rec)) {
                WalkChoice choice;
                if (gate)
                    choice = gate(child, true);
                if (!choice.descend)
                    it.disable_recursion_pending();
                if (!choice.take)
                    continue;
                if (!push(inner, true, {}))
                    return out;
            } else if (it->is_regular_file(rec)) {
                if (gate && !gate(child, false).take)
                    continue;
                if (!push(inner, false, child))
                    return out;
            } else {
                continue;
            }
            if (!yield(member_leaf(inner)))
                return out;
        }
        if (ec) {
            out.err = "Could not read " + path_to_utf8(src) + ": " + ec.message();
            return out;
        }
    }

    if (members.empty()) {
        out.err = "Nothing to compress.";
        return out;
    }

    std::unique_lock<std::mutex> lock(g_archive_mu);
    std::error_code ec;
    if (fs::exists(dest, ec)) {
        out.err = "Already exists.";
        return out;
    }
    ::archive* writer = archive_write_new();
    if (!writer) {
        out.err = "Out of memory.";
        return out;
    }
    if (!configure_writer(writer, dest, out.err)
        || open_writer(writer, dest) != ARCHIVE_OK) {
        if (out.err.empty())
            out.err = arch_err(writer);
        archive_write_free(writer);
        fs::remove(dest, ec);
        return out;
    }
    bool failed = false;
    bool cancelled = false;
    std::uint64_t file_i = 0;
    auto stop_requested = [&](const NewMember& member, std::uint64_t index, std::uint64_t have, std::uint64_t total) {
        if (!control)
            return false;
        CreateTick tick;
        tick.name = member_leaf(member.inner);
        tick.file_index = index;
        tick.files_total = files_total;
        tick.file_bytes = have;
        tick.file_bytes_total = total;
        lock.unlock();
        const bool go = control(tick);
        lock.lock();
        if (!go) {
            cancelled = true;
            out.err = "Cancelled.";
        }
        return !go;
    };
    for (const NewMember& member : members) {
        if (!member.is_dir && stop_requested(member, file_i, 0, 0)) {
            failed = true;
            break;
        }
        std::function<bool(std::uint64_t, std::uint64_t)> pump;
        if (!member.is_dir && control) {
            const std::uint64_t index = file_i;
            pump = [&, index](std::uint64_t have, std::uint64_t total) {
                return !stop_requested(member, index, have, total);
            };
        }
        std::uint64_t bytes = 0;
        if (!write_new_member(writer, member, out.err, &bytes, pump)) {
            if (out.err == "Cancelled.")
                cancelled = true;
            failed = true;
            break;
        }
        out.bytes += bytes;
        if (!member.is_dir)
            ++file_i;
    }
    if (!failed && archive_write_close(writer) != ARCHIVE_OK) {
        out.err = arch_err(writer);
        failed = true;
    }
    archive_write_free(writer);
    if (failed) {
        fs::remove(dest, ec);
        out.bytes = 0;
        out.cancelled = cancelled;
        return out;
    }
    out.ok = true;
    return out;
}

Result ensure_dir(std::string_view uri)
{
    Result out;
    Location location;
    if (!parse(uri, location)) {
        out.err = "Invalid archive location.";
        return out;
    }
    if (location.inner.empty()) {
        out.ok = true;
        return out;
    }
    const Stat existing = stat(uri);
    if (!existing.ok) {
        out.err = existing.err;
        return out;
    }
    if (existing.exists && existing.is_dir) {
        out.ok = true;
        return out;
    }
    if (existing.exists) {
        out.err = "A file with that name is already in the archive.";
        return out;
    }
    std::lock_guard<std::mutex> lock(g_archive_mu);
    NewMember member;
    member.inner = location.inner;
    member.is_dir = true;
    if (!rewrite(location.archive, [](const std::string&, bool) { return true; }, {member}, out.err, nullptr))
        return out;
    out.ok = true;
    return out;
}

Result remove(std::string_view uri)
{
    Result out;
    Location location;
    if (!parse(uri, location) || location.inner.empty()) {
        out.err = "Choose an item inside the archive.";
        return out;
    }
    const std::string prefix = location.inner + "/";
    std::lock_guard<std::mutex> lock(g_archive_mu);
    if (!rewrite(location.archive, [&](const std::string& path, bool) {
            return path != location.inner && path.compare(0, prefix.size(), prefix) != 0;
        }, {}, out.err, nullptr)) {
        return out;
    }
    out.ok = true;
    return out;
}

Result rename(std::string_view from_uri, std::string_view to_uri)
{
    Result out;
    Location from;
    Location to;
    if (!parse(from_uri, from) || !parse(to_uri, to)
        || from.inner.empty() || to.inner.empty()) {
        out.err = "Choose an item inside the archive.";
        return out;
    }
    if (path_to_utf8(from.archive) != path_to_utf8(to.archive)) {
        out.err = "Rename must stay inside the same archive.";
        return out;
    }
    const std::string prefix = from.inner + "/";
    std::lock_guard<std::mutex> lock(g_archive_mu);
    ::archive* reader = archive_read_new();
    archive_read_support_filter_all(reader);
    archive_read_support_format_all(reader);
    if (open_reader(reader, from.archive) != ARCHIVE_OK) {
        out.err = arch_err(reader);
        archive_read_free(reader);
        return out;
    }
    std::error_code ec;
    const fs::path temp = from.archive.wstring() + L".tanit-writing";
    fs::remove(temp, ec);
    ::archive* writer = archive_write_new();
    if (!configure_writer(writer, from.archive, out.err) || open_writer(writer, temp) != ARCHIVE_OK) {
        if (out.err.empty())
            out.err = arch_err(writer);
        archive_read_free(reader);
        archive_write_free(writer);
        fs::remove(temp, ec);
        return out;
    }
    bool failed = false;
    for (;;) {
        archive_entry* entry = nullptr;
        const int status = archive_read_next_header(reader, &entry);
        if (status == ARCHIVE_EOF)
            break;
        if (status != ARCHIVE_OK && status != ARCHIVE_WARN) {
            out.err = arch_err(reader);
            failed = true;
            break;
        }
        const std::string raw = member_path_raw(entry);
        std::string path = member_key(raw);
        if (!safe_inner(path)) {
            archive_read_data_skip(reader);
            continue;
        }
        const bool is_dir = member_is_dir(entry, raw);
        if (path == from.inner)
            path = to.inner;
        else if (path.compare(0, prefix.size(), prefix) == 0)
            path = to.inner + path.substr(from.inner.size());
        const std::string stored = is_dir ? (path + "/") : path;
        archive_entry_set_pathname_utf8(entry, stored.c_str());
        if (!copy_member(reader, writer, entry, out.err)) {
            failed = true;
            break;
        }
    }
    archive_read_free(reader);
    if (!failed && archive_write_close(writer) != ARCHIVE_OK) {
        out.err = arch_err(writer);
        failed = true;
    }
    archive_write_free(writer);
    if (failed) {
        fs::remove(temp, ec);
        return out;
    }
    if (!replace_archive(from.archive, temp, out.err))
        return out;
    out.ok = true;
    return out;
}

} // namespace pm::vfs::archive
