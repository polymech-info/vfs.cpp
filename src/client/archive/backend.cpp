#include <pm/vfs/archive/backend.hpp>

#include <pm/vfs/archive/archive.hpp>
#include "member_reader.hpp"

#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>

#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

namespace {

namespace fs = std::filesystem;
namespace vfs = pm::vfs;

fs::path decoder_suffix(std::string_view leaf)
{
    const auto dot = leaf.rfind('.');
    if (dot == 0 || dot == leaf.npos || dot + 1 == leaf.size())
        return {};
    const auto suffix = leaf.substr(dot);
    // Archive names are not host paths. Keep a usable extension only, never
    // a path separator, control character, or NTFS stream/alias.
    if (suffix.size() > 200 || suffix.back() == ' ' || suffix.find_first_of("\\/:*?\"<>|") != suffix.npos)
        return {};
    for (unsigned char c : suffix)
        if (c < 0x20 || c == 0x7f)
            return {};
    try {
        return fs::u8path(suffix.begin(), suffix.end());
    } catch (const std::system_error&) {
        return {}; // the member name may not have a representable host suffix
    }
}

std::FILE* create_preview_file(const fs::path& path)
{
#ifdef _WIN32
    return _wfopen(path.c_str(), L"wbx");
#else
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0)
        return nullptr;
    if (auto* sink = ::fdopen(fd, "wb"))
        return sink;
    const int error = errno;
    ::close(fd);
    ::unlink(path.c_str());
    errno = error;
    return nullptr;
#endif
}

class ArchiveBackend final : public pm::vfs::Backend {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return "archive"; }

    [[nodiscard]] bool accepts(const pm::vfs::Location& loc) const override
    {
        return loc.scheme == "archive";
    }

    [[nodiscard]] pm::vfs::Capabilities capabilities(const pm::vfs::Location&) override
    {
        pm::vfs::Capabilities caps;
        caps.list = true;
        caps.stat = true;
        caps.read = true;
        caps.write = true;
        caps.mkdir = true;
        caps.touch = true;
        caps.remove = true;
        caps.relocate = true;
        return caps;
    }

    [[nodiscard]] pm::vfs::ListResult list(const pm::vfs::Location& loc,
                                           const pm::vfs::OperationContext&) override
    {
        pm::vfs::ListResult out;
        if (!pm::vfs::archive::is_uri(loc.uri)) {
            out.error = pm::vfs::Error::make("EINVAL", "Invalid archive location.");
            return out;
        }
        const auto listed = pm::vfs::archive::list(loc.uri);
        if (!listed.ok) {
            out.error = pm::vfs::Error::make(
                "EIO", listed.err.empty() ? "Unable to read the archive." : listed.err);
            return out;
        }
        for (const auto& entry : listed.children) {
            if (entry.name.empty() || entry.name == "." || entry.name == "..")
                continue;
            pm::vfs::Node node;
            node.name = entry.name;
            node.type = entry.is_dir ? "dir" : "file";
            node.size = entry.size;
            node.mtime = entry.mtime;
            out.entries.push_back(std::move(node));
        }
        return out;
    }

    [[nodiscard]] pm::vfs::NodeResult stat(const pm::vfs::Location& loc,
                                           const pm::vfs::OperationContext&) override
    {
        pm::vfs::NodeResult out;
        if (!pm::vfs::archive::is_uri(loc.uri)) {
            out.error = pm::vfs::Error::make("EINVAL", "Invalid archive location.");
            return out;
        }
        const auto st = pm::vfs::archive::stat(loc.uri);
        if (!st.ok) {
            out.error = pm::vfs::Error::make(
                "EIO", st.err.empty() ? "Unable to stat this archive path." : st.err);
            return out;
        }
        if (!st.exists)
            return out;
        out.node.type = st.is_dir ? "dir" : "file";
        out.node.size = st.size;
        out.node.mtime = st.mtime;
        return out;
    }

    [[nodiscard]] vfs::MaterializeResult materialize(const vfs::Location& loc,
                                                     const vfs::OperationContext& ctx) override
    {
        namespace ar = vfs::archive;
        if (const auto* code = ar::detail::stop_code(ctx))
            return {vfs::Error::make(code)};
        ar::Location member;
        if (!ar::parse(loc.uri, member))
            return {vfs::Error::make("EINVAL", "Invalid archive location.")};
        if (member.inner.empty())
            return {vfs::Error::make("EISDIR")};

        std::error_code ec;
        const auto dir = fs::temp_directory_path(ec);
        if (ec)
            return {vfs::Error::make("EIO", ec.message())};
        const auto leaf = member.inner.substr(member.inner.find_last_of('/') + 1);
        const auto suffix = decoder_suffix(leaf);
        auto stage = std::make_shared<vfs::MaterializedFile>();
        std::unique_ptr<std::FILE, decltype(&std::fclose)> sink(nullptr, &std::fclose);
        for (int attempt = 0; attempt < 32; ++attempt) {
            stage->path = vfs::make_cache_temp(dir);
            stage->path += suffix;
            sink.reset(create_preview_file(stage->path));
            if (sink)
                break;
            if (errno != EEXIST)
                return {vfs::Error::make("EIO", "Could not create an archive preview file.")};
        }
        if (!sink)
            return {vfs::Error::make("EEXIST", "Could not reserve an archive preview file.")};
        stage->ephemeral = true; // sink closes before stage cleanup on every exit
        auto read = ar::detail::read_member(member, sink.get(), ctx);
        if (read.error_code)
            return {vfs::Error::make(read.error_code, std::move(read.message))};
        if (std::fclose(sink.release()) != 0)
            return {vfs::Error::make("EIO", "Could not finish writing the archive preview.")};
        if (const auto* code = ar::detail::stop_code(ctx))
            return {vfs::Error::make(code)};

        stage->size = read.size;
        stage->node.name = leaf;
        stage->node.path = loc.uri;
        stage->node.type = "file";
        stage->node.size = read.size;
        stage->node.mtime = read.mtime;
        return {{}, std::move(stage)};
    }

    [[nodiscard]] pm::vfs::OpenReadResult open_read(const pm::vfs::Location& /*loc*/,
                                                    const pm::vfs::OperationContext& /*ctx*/) override
    {
        pm::vfs::OpenReadResult out;
        out.error =
            pm::vfs::Error::make("ENOSYS", "archive open_read: use extract or local copy");
        return out;
    }

    [[nodiscard]] pm::vfs::OpResult open_write(const pm::vfs::Location& loc,
                                               const pm::vfs::WriteOptions&,
                                               std::string_view bytes,
                                               const pm::vfs::OperationContext& /*ctx*/) override
    {
        if (!pm::vfs::archive::is_uri(loc.uri)) {
            pm::vfs::OpResult out;
            out.error = pm::vfs::Error::make("EINVAL", "Invalid archive location.");
            return out;
        }
        if (bytes.empty()) {
            const auto made = pm::vfs::archive::add_empty_file(loc.uri);
            if (!made.ok) {
                pm::vfs::OpResult out;
                out.error = pm::vfs::Error::make(
                    "EIO", made.err.empty() ? "Unable to create archive file." : made.err);
                return out;
            }
            return {};
        }
        pm::vfs::archive::Location location;
        if (!pm::vfs::archive::parse(loc.uri, location) || location.inner.empty()) {
            pm::vfs::OpResult out;
            out.error = pm::vfs::Error::make("EINVAL", "Invalid archive file path.");
            return out;
        }
        const auto staging = std::filesystem::temp_directory_path()
            / ("vfs-archive-staging-" + location.inner);
        {
            std::ofstream sink(staging, std::ios::binary | std::ios::trunc);
            if (!sink) {
                pm::vfs::OpResult out;
                out.error = pm::vfs::Error::make("EIO", "Unable to stage archive bytes.");
                return out;
            }
            sink.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        }
        const auto added = pm::vfs::archive::add_file(loc.uri, staging);
        std::error_code ec;
        std::filesystem::remove(staging, ec);
        if (!added.ok) {
            pm::vfs::OpResult out;
            out.error = pm::vfs::Error::make(
                "EIO", added.err.empty() ? "Unable to write into archive." : added.err);
            return out;
        }
        return {};
    }

    [[nodiscard]] pm::vfs::OpResult mkdir(const pm::vfs::Location& loc,
                                          const pm::vfs::OperationContext&) override
    {
        if (!pm::vfs::archive::is_uri(loc.uri)) {
            pm::vfs::OpResult out;
            out.error = pm::vfs::Error::make("EINVAL", "Invalid archive location.");
            return out;
        }
        const auto made = pm::vfs::archive::ensure_dir(loc.uri);
        if (!made.ok) {
            pm::vfs::OpResult out;
            out.error = pm::vfs::Error::make(
                "EIO", made.err.empty() ? "Unable to create archive folder." : made.err);
            return out;
        }
        return {};
    }

    [[nodiscard]] pm::vfs::OpResult touch(const pm::vfs::Location& loc,
                                          const pm::vfs::OperationContext& ctx) override
    {
        return open_write(loc, {}, {}, ctx);
    }

    [[nodiscard]] pm::vfs::OpResult remove(const pm::vfs::Location& loc, bool /*recursive*/,
                                           const pm::vfs::OperationContext&) override
    {
        if (!pm::vfs::archive::is_uri(loc.uri)) {
            pm::vfs::OpResult out;
            out.error = pm::vfs::Error::make("EINVAL", "Invalid archive location.");
            return out;
        }
        const auto removed = pm::vfs::archive::remove(loc.uri);
        if (!removed.ok) {
            pm::vfs::OpResult out;
            out.error = pm::vfs::Error::make(
                "EIO", removed.err.empty() ? "Unable to remove archive member." : removed.err);
            return out;
        }
        return {};
    }

    [[nodiscard]] pm::vfs::OpResult relocate(const pm::vfs::Location& from,
                                             const pm::vfs::Location& to,
                                             const pm::vfs::OperationContext&) override
    {
        if (!pm::vfs::archive::is_uri(from.uri) || !pm::vfs::archive::is_uri(to.uri)) {
            pm::vfs::OpResult out;
            out.error = pm::vfs::Error::make("EINVAL", "Invalid archive path.");
            return out;
        }
        const auto moved = pm::vfs::archive::rename(from.uri, to.uri);
        if (!moved.ok) {
            pm::vfs::OpResult out;
            out.error = pm::vfs::Error::make(
                "EIO", moved.err.empty() ? "Unable to rename archive member." : moved.err);
            return out;
        }
        return {};
    }
};

} // namespace

namespace pm::vfs::archive {

std::shared_ptr<Backend> make_backend()
{
    return std::make_shared<ArchiveBackend>();
}

} // namespace pm::vfs::archive
