#include <pm/vfs/local/backend.hpp>

#include <pm/vfs/native.hpp>
#include <pm/vfs/store.hpp>
#include <pm/vfs/time.hpp>
#include <pm/vfs/uri.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <system_error>
#if defined(_WIN32)
#include <windows.h>
#endif

namespace {

namespace fs = std::filesystem;

[[nodiscard]] bool is_link_path(const fs::path& path)
{
    std::error_code ec;
    if (fs::is_symlink(path, ec))
        return true;
#if defined(_WIN32)
    const DWORD attr = GetFileAttributesW(path.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
        return true;
#endif
    return false;
}

[[nodiscard]] std::string path_to_utf8(const fs::path& path)
{
    // Prefer native separators so local panel / CLI paths round-trip on Windows.
#if defined(__cpp_char8_t)
    auto u8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
#else
    return path.u8string();
#endif
}

[[nodiscard]] fs::path path_from_utf8(std::string_view text)
{
#if defined(__cpp_char8_t)
    return fs::path(std::u8string(reinterpret_cast<const char8_t*>(text.data()), text.size()));
#else
    return fs::u8path(std::string(text));
#endif
}

[[nodiscard]] std::string location_path(const pm::vfs::Location& loc)
{
    if (!loc.path.empty())
        return loc.path;
    return loc.uri;
}

[[nodiscard]] pm::vfs::Error error_from_ec(const std::error_code& ec)
{
    if (!ec)
        return {};
    if (ec == std::errc::permission_denied)
        return pm::vfs::Error::make("EACCES", ec.message());
    if (ec == std::errc::no_such_file_or_directory)
        return pm::vfs::Error::make("ENOENT", ec.message());
    if (ec == std::errc::no_space_on_device)
        return pm::vfs::Error::make("ENOSPC", ec.message());
    if (ec == std::errc::invalid_argument || ec == std::errc::illegal_byte_sequence
        || ec == std::errc::not_a_directory || ec == std::errc::is_a_directory)
        return pm::vfs::Error::make("EINVAL", ec.message());
#if defined(_WIN32)
    if (ec.category() == std::system_category()) {
        switch (ec.value()) {
        case 5: // ERROR_ACCESS_DENIED
            return pm::vfs::Error::make("EACCES", ec.message());
        case 2: // ERROR_FILE_NOT_FOUND
        case 3: // ERROR_PATH_NOT_FOUND
            return pm::vfs::Error::make("ENOENT", ec.message());
        case 112: // ERROR_DISK_FULL
            return pm::vfs::Error::make("ENOSPC", ec.message());
        default:
            break;
        }
    }
#endif
    return pm::vfs::Error::make("EIO", ec.message());
}

[[nodiscard]] std::int64_t mtime_seconds(const fs::path& path, std::error_code& ec)
{
    const auto written = fs::last_write_time(path, ec);
    if (ec)
        return 0;
    const auto seconds = pm::vfs::time::to_unix_seconds(pm::vfs::time::from_file_time(written));
    return seconds.value_or(0);
}

class LocalBackend final : public pm::vfs::Backend {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return "local"; }

    [[nodiscard]] bool accepts(const pm::vfs::Location& loc) const override
    {
        if (loc.scheme == "file" || loc.scheme.empty())
            return true;
        // Drive-letter paths keep a one-char scheme until location_from_uri clears it;
        // accept when classify still treats the raw URI as local.
        return loc.scheme.size() == 1 && !pm::vfs::is_remote_uri(loc.uri);
    }

    [[nodiscard]] pm::vfs::Capabilities capabilities(const pm::vfs::Location&) override
    {
        pm::vfs::Capabilities caps;
        caps.list = true;
        caps.stat = true;
        caps.read = true;
        caps.write = true;
        caps.writes = pm::vfs::unconditional_bytes;
        caps.mkdir = true;
        caps.touch = true;
        caps.remove = true;
        caps.relocate = true;
        return caps;
    }

    [[nodiscard]] pm::vfs::ListResult list(const pm::vfs::Location& loc,
                                           const pm::vfs::OperationContext& ctx) override
    {
        pm::vfs::ListResult out;
        fs::path path;
        try {
            path = path_from_utf8(location_path(loc));
        } catch (...) {
            out.error = pm::vfs::Error::make("EINVAL", "Invalid path encoding.");
            return out;
        }
        // MC retries opendir/readdir on EINTR (CIFS/FUSE). On Windows the close
        // cousins are sharing/busy; reopen a few times before failing the list.
        std::error_code ec;
        fs::directory_iterator it;
        for (int attempt = 0; attempt < 4; ++attempt) {
            ec.clear();
            it = fs::directory_iterator(path, ec);
            if (!ec)
                break;
            if (ec != std::errc::resource_unavailable_try_again
                && ec != std::errc::device_or_resource_busy
#if defined(_WIN32)
                && !(ec.category() == std::system_category()
                    && (ec.value() == 32 || ec.value() == 33 || ec.value() == 5))
#endif
            ) {
                break;
            }
        }
        if (ec) {
            out.error = error_from_ec(ec);
            return out;
        }
        const fs::directory_iterator end;
        while (it != end) {
            if (ctx.cancelled && ctx.cancelled()) {
                out.error = pm::vfs::Error::make("ECANCELED", "list cancelled");
                return out;
            }
            const fs::directory_entry& entry = *it;
            std::error_code entry_ec;
            pm::vfs::Node node;
            node.name = path_to_utf8(entry.path().filename());
            node.path = path_to_utf8(entry.path());
            if (node.name.empty())
                node.name = "<invalid>";
            if (is_link_path(entry.path()))
                node.type = "link";
            else
                node.type = entry.is_directory(entry_ec) ? "dir" : "file";
            if (node.type == "file") {
                node.size = entry.file_size(entry_ec);
                if (entry_ec)
                    node.size = 0;
                else
                    node.metadata_valid |= pm::vfs::META_SIZE;
            }
            node.mtime = mtime_seconds(entry.path(), entry_ec);
            out.entries.push_back(std::move(node));
            for (int attempt = 0; attempt < 4; ++attempt) {
                ec.clear();
                it.increment(ec);
                if (!ec)
                    break;
                if (ec != std::errc::resource_unavailable_try_again
                    && ec != std::errc::device_or_resource_busy
#if defined(_WIN32)
                    && !(ec.category() == std::system_category()
                        && (ec.value() == 32 || ec.value() == 33 || ec.value() == 5))
#endif
                ) {
                    break;
                }
            }
            if (ec) {
                out.error = error_from_ec(ec);
                return out;
            }
        }
        return out;
    }

    [[nodiscard]] pm::vfs::NodeResult stat(const pm::vfs::Location& loc,
                                           const pm::vfs::OperationContext&) override
    {
        pm::vfs::NodeResult out;
        fs::path path;
        try {
            path = path_from_utf8(location_path(loc));
        } catch (...) {
            out.error = pm::vfs::Error::make("EINVAL", "Invalid path encoding.");
            return out;
        }
        std::error_code ec;
        if (!fs::exists(path, ec)) {
            if (ec)
                out.error = error_from_ec(ec);
            return out;
        }
        out.node.path = path_to_utf8(path);
        out.node.name = path_to_utf8(path.filename());
        if (is_link_path(path))
            out.node.type = "link";
        else
            out.node.type = fs::is_directory(path, ec) ? "dir" : "file";
        if (out.node.type == "file") {
            out.node.size = fs::file_size(path, ec);
            if (ec)
                out.node.size = 0;
            else
                out.node.metadata_valid |= pm::vfs::META_SIZE;
        }
        out.node.mtime = mtime_seconds(path, ec);
        return out;
    }

    [[nodiscard]] pm::vfs::MaterializeResult materialize(const pm::vfs::Location& loc,
                                                         const pm::vfs::OperationContext&) override
    {
        pm::vfs::MaterializeResult out;
        fs::path path;
        try {
            path = path_from_utf8(location_path(loc));
        } catch (...) {
            out.error = pm::vfs::Error::make("EINVAL", "Invalid path encoding.");
            return out;
        }
        std::error_code ec;
        if (!fs::exists(path, ec) || ec) {
            out.error = pm::vfs::Error::make("ENOENT", "path does not exist");
            return out;
        }
        if (fs::is_directory(path, ec)) {
            out.error = pm::vfs::Error::make("EISDIR", "cannot materialize a directory");
            return out;
        }
        auto staged = std::make_shared<pm::vfs::MaterializedFile>();
        staged->path = path;
        staged->ephemeral = false;
        staged->size = fs::file_size(path, ec);
        if (ec)
            staged->size = 0;
        staged->node.type = "file";
        staged->node.name = path_to_utf8(path.filename());
        staged->node.path = path_to_utf8(path);
        staged->node.size = staged->size;
        out.file = std::move(staged);
        return out;
    }

    [[nodiscard]] pm::vfs::OpenReadResult open_read(const pm::vfs::Location& loc,
                                                    const pm::vfs::OperationContext&) override
    {
        pm::vfs::OpenReadResult out;
        fs::path path;
        try {
            path = path_from_utf8(location_path(loc));
        } catch (...) {
            out.error = pm::vfs::Error::make("EINVAL", "Invalid path encoding.");
            return out;
        }
        std::error_code ec;
        if (fs::is_directory(path, ec)) {
            out.error = pm::vfs::Error::make("EISDIR", "cannot open a directory for read");
            return out;
        }
        const auto parent = path.parent_path().empty() ? fs::path(".") : path.parent_path();
        const auto leaf = path_to_utf8(path.filename());
        pm::vfs::Error nerr;
        auto native = pm::vfs::NativeFile::open_read(parent, leaf, nerr);
        if (!native) {
            out.error = nerr;
            return out;
        }
        auto opened = std::make_shared<pm::vfs::OpenedRead>();
        opened->file = std::move(native);
        opened->size = fs::file_size(path, ec);
        if (ec)
            opened->size = opened->file.size();
        opened->node.type = "file";
        opened->node.name = leaf;
        opened->node.path = path_to_utf8(path);
        opened->node.size = opened->size;
        out.file = std::move(opened);
        return out;
    }

    [[nodiscard]] pm::vfs::OpResult open_write(const pm::vfs::Location& loc,
                                               const pm::vfs::WriteOptions& opts,
                                               std::string_view bytes,
                                               const pm::vfs::OperationContext&) override
    {
        const auto policy = pm::vfs::resolve_write(opts, pm::vfs::unconditional_bytes);
        if (const auto* error = std::get_if<pm::vfs::Error>(&policy))
            return {*error, {}};
        pm::vfs::OpResult out;
        fs::path path;
        try {
            path = path_from_utf8(location_path(loc));
        } catch (...) {
            out.error = pm::vfs::Error::make("EINVAL", "Invalid path encoding.");
            return out;
        }
        std::error_code ec;
        fs::create_directories(path.parent_path(), ec);
        if (ec && !fs::exists(path.parent_path())) {
            out.error = error_from_ec(ec);
            return out;
        }
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        if (!file) {
            out.error = pm::vfs::Error::make("EACCES", "Could not write the local destination.");
            return out;
        }
        if (!bytes.empty())
            file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        if (!file) {
            out.error = pm::vfs::Error::make("EIO", "Could not finish writing the local destination.");
            return out;
        }
        out.node.type = "file";
        out.node.name = path_to_utf8(path.filename());
        out.node.path = path_to_utf8(path);
        out.node.size = bytes.size();
        return out;
    }

    [[nodiscard]] pm::vfs::OpResult mkdir(const pm::vfs::Location& loc,
                                          const pm::vfs::OperationContext&) override
    {
        pm::vfs::OpResult out;
        fs::path path;
        try {
            path = path_from_utf8(location_path(loc));
        } catch (...) {
            out.error = pm::vfs::Error::make("EINVAL", "Invalid path encoding.");
            return out;
        }
        std::error_code ec;
        fs::create_directories(path, ec);
        if (ec) {
            out.error = error_from_ec(ec);
            return out;
        }
        out.node.type = "dir";
        out.node.name = path_to_utf8(path.filename());
        out.node.path = path_to_utf8(path);
        return out;
    }

    [[nodiscard]] pm::vfs::OpResult touch(const pm::vfs::Location& loc,
                                          const pm::vfs::OperationContext& ctx) override
    {
        return open_write(loc, {}, {}, ctx);
    }

    [[nodiscard]] pm::vfs::OpResult remove(const pm::vfs::Location& loc, bool /*recursive*/,
                                           const pm::vfs::OperationContext&) override
    {
        pm::vfs::OpResult out;
        fs::path path;
        try {
            path = path_from_utf8(location_path(loc));
        } catch (...) {
            out.error = pm::vfs::Error::make("EINVAL", "Invalid path encoding.");
            return out;
        }
        std::error_code ec;
        fs::remove(path, ec);
        if (!ec || ec == std::errc::no_such_file_or_directory)
            return out;
        // Filtered rm leaves siblings; treating not-empty as ok matches transfer remove_uri.
        if (ec == std::errc::directory_not_empty)
            return out;
#if defined(_WIN32)
        if (ec.category() == std::system_category()
            && (ec.value() == 2 || ec.value() == 3 || ec.value() == 145)) // NOT_FOUND / DIR_NOT_EMPTY
            return out;
#endif
        out.error = error_from_ec(ec);
        return out;
    }

    [[nodiscard]] pm::vfs::OpResult relocate(const pm::vfs::Location& from,
                                             const pm::vfs::Location& to,
                                             const pm::vfs::OperationContext&) override
    {
        pm::vfs::OpResult out;
        fs::path src;
        fs::path dest;
        try {
            src = path_from_utf8(location_path(from));
            dest = path_from_utf8(location_path(to));
        } catch (...) {
            out.error = pm::vfs::Error::make("EINVAL", "Invalid path encoding.");
            return out;
        }
        std::error_code ec;
        fs::rename(src, dest, ec);
        if (ec) {
            out.error = error_from_ec(ec);
            return out;
        }
        out.node.path = path_to_utf8(dest);
        out.node.name = path_to_utf8(dest.filename());
        return out;
    }
};

} // namespace

namespace pm::vfs::local {

std::shared_ptr<Backend> make_backend()
{
    return std::make_shared<LocalBackend>();
}

} // namespace pm::vfs::local
