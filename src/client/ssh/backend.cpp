#include <pm/vfs/ssh/backend.hpp>

#include "backend_error.hpp"

#include <pm/vfs/native.hpp>
#include <pm/vfs/ssh/client.hpp>
#include <pm/vfs/ssh/uri.hpp>
#include <pm/vfs/store.hpp>

#include <filesystem>
#include <memory>

namespace {

[[nodiscard]] std::filesystem::path make_staging(pm::vfs::Error& err)
{
    try {
        const auto staging = pm::vfs::make_cache_temp(std::filesystem::temp_directory_path());
        if (staging.empty()) {
            err = pm::vfs::Error::make("EIO", "could not create a staging path");
            return {};
        }
        return staging;
    } catch (const std::exception& ex) {
        err = pm::vfs::Error::make("EIO", ex.what());
        return {};
    } catch (...) {
        err = pm::vfs::Error::make("EIO", "could not create a staging path");
        return {};
    }
}

class SshBackend final : public pm::vfs::Backend {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return "ssh"; }

    [[nodiscard]] bool accepts(const pm::vfs::Location& loc) const override
    {
        return loc.scheme == "ssh" || loc.scheme == "sftp";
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
        pm::vfs::ssh::Address address;
        if (!pm::vfs::ssh::parse(loc.uri, address)) {
            out.error = pm::vfs::Error::make("EINVAL", "Invalid ssh:// folder.");
            return out;
        }
        const auto listed = pm::vfs::ssh::Client::instance().list(address, true);
        if (!listed.ok) {
            out.error = pm::vfs::detail::error_from_ssh(
                listed.fail,
                listed.err.empty() ? "Unable to list the SSH folder." : listed.err);
            return out;
        }
        for (const auto& entry : listed.entries) {
            if (entry.name.empty() || entry.name == "." || entry.name == "..")
                continue;
            pm::vfs::Node node;
            node.name = entry.name;
            node.path = entry.path;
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
        pm::vfs::ssh::Address address;
        if (!pm::vfs::ssh::parse(loc.uri, address)) {
            pm::vfs::NodeResult out;
            out.error = pm::vfs::Error::make("EINVAL", "Invalid ssh:// location.");
            return out;
        }
        return pm::vfs::detail::node_from_ssh_stat(
            pm::vfs::ssh::Client::instance().stat(address));
    }

    [[nodiscard]] pm::vfs::MaterializeResult materialize(const pm::vfs::Location& loc,
                                                         const pm::vfs::OperationContext& ctx) override
    {
        pm::vfs::MaterializeResult out;
        pm::vfs::ssh::Address address;
        if (!pm::vfs::ssh::parse(loc.uri, address)) {
            out.error = pm::vfs::Error::make("EINVAL", "Invalid ssh:// location.");
            return out;
        }
        const auto st = pm::vfs::ssh::Client::instance().stat(address);
        if (!st.ok) {
            out.error = pm::vfs::detail::error_from_ssh(
                st.fail, st.err.empty() ? "Unable to stat this SSH path." : st.err);
            return out;
        }
        if (!st.exists) {
            out.error = pm::vfs::Error::make("ENOENT", "SSH path does not exist");
            return out;
        }
        if (st.is_dir) {
            out.error = pm::vfs::Error::make("EISDIR", "cannot materialize an SSH directory");
            return out;
        }

        pm::vfs::Error stage_err;
        const auto staging = make_staging(stage_err);
        if (staging.empty() || stage_err) {
            out.error = stage_err ? stage_err
                                  : pm::vfs::Error::make("EIO", "could not create a staging path");
            return out;
        }
        pm::vfs::ssh::Client::CancelCheck cancel;
        if (ctx.cancelled)
            cancel = ctx.cancelled;
        const auto dl =
            pm::vfs::ssh::Client::instance().get_to_path(address, staging.string(), {}, cancel);
        if (!dl.ok) {
            std::error_code ec;
            std::filesystem::remove(staging, ec);
            out.error = pm::vfs::detail::error_from_ssh(
                dl.fail, dl.err.empty() ? "Unable to read this SSH file." : dl.err);
            return out;
        }

        auto staged = std::make_shared<pm::vfs::MaterializedFile>();
        staged->path = staging;
        staged->ephemeral = true;
        staged->size = st.size;
        staged->node.type = "file";
        if (!address.segments.empty())
            staged->node.name = address.segments.back();
        staged->node.size = st.size;
        out.file = std::move(staged);
        return out;
    }

    [[nodiscard]] pm::vfs::OpenReadResult open_read(const pm::vfs::Location& loc,
                                                    const pm::vfs::OperationContext& ctx) override
    {
        auto staged = materialize(loc, ctx);
        if (staged.error || !staged.file) {
            pm::vfs::OpenReadResult out;
            out.error = staged.error;
            return out;
        }
        return pm::vfs::opened_from_materialized(std::move(staged.file));
    }

    [[nodiscard]] pm::vfs::OpResult open_write(const pm::vfs::Location& loc,
                                               const pm::vfs::WriteOptions&,
                                               std::string_view bytes,
                                               const pm::vfs::OperationContext& ctx) override
    {
        pm::vfs::ssh::Address address;
        if (!pm::vfs::ssh::parse(loc.uri, address)) {
            pm::vfs::OpResult out;
            out.error = pm::vfs::Error::make("EINVAL", "Invalid ssh:// location.");
            return out;
        }
        pm::vfs::ssh::Client::CancelCheck cancel;
        if (ctx.cancelled)
            cancel = ctx.cancelled;
        return pm::vfs::detail::op_from_ssh(
            pm::vfs::ssh::Client::instance().put_bytes(address, bytes, {}, cancel));
    }

    [[nodiscard]] pm::vfs::OpResult mkdir(const pm::vfs::Location& loc,
                                          const pm::vfs::OperationContext&) override
    {
        pm::vfs::ssh::Address address;
        if (!pm::vfs::ssh::parse(loc.uri, address)) {
            pm::vfs::OpResult out;
            out.error = pm::vfs::Error::make("EINVAL", "Invalid ssh:// folder.");
            return out;
        }
        return pm::vfs::detail::op_from_ssh(pm::vfs::ssh::Client::instance().mkdir_p(address));
    }

    [[nodiscard]] pm::vfs::OpResult touch(const pm::vfs::Location& loc,
                                          const pm::vfs::OperationContext& ctx) override
    {
        return open_write(loc, {}, {}, ctx);
    }

    [[nodiscard]] pm::vfs::OpResult remove(const pm::vfs::Location& loc, bool recursive,
                                           const pm::vfs::OperationContext&) override
    {
        pm::vfs::ssh::Address address;
        if (!pm::vfs::ssh::parse(loc.uri, address)) {
            pm::vfs::OpResult out;
            out.error = pm::vfs::Error::make("EINVAL", "Invalid ssh:// location.");
            return out;
        }
        if (recursive)
            return pm::vfs::detail::op_from_ssh(pm::vfs::ssh::Client::instance().remove(address));

        const auto st = pm::vfs::ssh::Client::instance().stat(address);
        if (st.ok && st.is_dir)
            return pm::vfs::detail::op_from_ssh(pm::vfs::ssh::Client::instance().rmdir(address));
        if (st.ok)
            return pm::vfs::detail::op_from_ssh(pm::vfs::ssh::Client::instance().unlink(address));

        const auto unlinked = pm::vfs::ssh::Client::instance().unlink(address);
        if (unlinked.ok || unlinked.fail == pm::vfs::ssh::FailKind::Missing)
            return {};
        return pm::vfs::detail::op_from_ssh(pm::vfs::ssh::Client::instance().rmdir(address));
    }

    [[nodiscard]] pm::vfs::OpResult relocate(const pm::vfs::Location& from,
                                             const pm::vfs::Location& to,
                                             const pm::vfs::OperationContext&) override
    {
        pm::vfs::ssh::Address src;
        pm::vfs::ssh::Address dest;
        if (!pm::vfs::ssh::parse(from.uri, src) || !pm::vfs::ssh::parse(to.uri, dest)) {
            pm::vfs::OpResult out;
            out.error = pm::vfs::Error::make("EINVAL", "Invalid ssh:// path.");
            return out;
        }
        if (src.host != dest.host) {
            pm::vfs::OpResult out;
            out.error = pm::vfs::Error::make("EXDEV", "cross-host SSH rename not supported");
            return out;
        }
        return pm::vfs::detail::op_from_ssh(pm::vfs::ssh::Client::instance().rename(src, dest));
    }
};

} // namespace

namespace pm::vfs::ssh {

std::shared_ptr<Backend> make_backend()
{
    return std::make_shared<SshBackend>();
}

} // namespace pm::vfs::ssh
