#include "pm/vfs/runtime.hpp"

#include <pm/vfs/archive/archive.hpp>
#include <pm/vfs/ftp/uri.hpp>
#include <pm/vfs/ssh/uri.hpp>
#include <pm/vfs/uri.hpp>

#include <cctype>
#include <filesystem>

#if defined(PM_COMMONS_PROVIDES_IS_HTTP_URL)
#include "string/string_utils.hpp"
#else
#include "string_utils.hpp"
#endif

namespace pm::vfs {
namespace {

std::string scheme_of(std::string_view uri)
{
    const auto colon = uri.find(':');
    if (colon == std::string_view::npos || colon == 0)
        return {};
    std::string out(uri.substr(0, colon));
    for (char& c : out)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string path_to_utf8(const std::filesystem::path& path)
{
#if defined(__cpp_char8_t)
    auto u8 = path.generic_u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
#else
    return path.generic_u8string();
#endif
}

template <typename Result>
Result shutdown_result()
{
    Result out;
    out.error = Error::make("EIO", "runtime is shut down");
    return out;
}

template <typename Result>
Result no_backend_result()
{
    Result out;
    out.error = Error::make("ENOSYS", "no backend for uri");
    return out;
}

} // namespace

Location location_from_uri(std::string_view uri)
{
    Location loc;
    loc.uri.assign(uri);
    loc.scheme = scheme_of(uri);
    if (loc.scheme == "vfs") {
        VfsBrowse browse;
        if (parse_vfs_browse(uri, browse)) {
            loc.authority = browse.mount;
            loc.path = browse.path;
        }
    } else if (loc.scheme == "ssh" || loc.scheme == "sftp") {
        ssh::Address address;
        if (ssh::parse(uri, address)) {
            loc.authority = address.host;
            if (address.port != 0 && address.port != 22)
                loc.authority += ":" + std::to_string(address.port);
            loc.path = address.path;
        }
    } else if (loc.scheme == "ftp" || loc.scheme == "ftps") {
        ftp::Address address;
        if (ftp::parse(uri, address)) {
            loc.authority = address.host;
            if (address.port != 0 && address.port != 21)
                loc.authority += ":" + std::to_string(address.port);
            loc.path = address.path;
        }
    } else if (loc.scheme == "archive") {
        archive::Location location;
        if (archive::parse(uri, location)) {
            loc.authority = path_to_utf8(location.archive);
            loc.path = location.inner;
        }
    } else if (media::strutil::starts_with_ascii_ci(uri, "file://")) {
        std::string path(uri.substr(7));
        while (!path.empty() && (path.front() == '/' || path.front() == '\\'))
            path.erase(path.begin());
#if defined(_WIN32)
        if (path.size() > 2 && path[0] == '/' && std::isalpha(static_cast<unsigned char>(path[1]))
            && path[2] == ':') {
            path.erase(0, 1);
        }
#endif
        loc.path = std::move(path);
    } else if (classify(uri) == Kind::None) {
        loc.scheme.clear();
        loc.path.assign(uri);
    }
    return loc;
}

void BackendRegistry::add(std::shared_ptr<Backend> backend)
{
    if (backend)
        backends_.push_back(std::move(backend));
}

Backend* BackendRegistry::resolve(const Location& location) const
{
    for (const auto& b : backends_) {
        if (b && b->accepts(location))
            return b.get();
    }
    return nullptr;
}

const std::vector<std::shared_ptr<Backend>>& BackendRegistry::all() const noexcept
{
    return backends_;
}

Runtime::Runtime(RuntimeOptions options) : options_(std::move(options)) {}

Runtime::~Runtime()
{
    shutdown();
}

BackendRegistry& Runtime::backends() noexcept
{
    return backends_;
}

const BackendRegistry& Runtime::backends() const noexcept
{
    return backends_;
}

ListResult Runtime::list(std::string_view uri, const OperationContext& ctx)
{
    if (shutdown_)
        return shutdown_result<ListResult>();
    const auto loc = location_from_uri(uri);
    auto* backend = backends_.resolve(loc);
    if (!backend)
        return no_backend_result<ListResult>();
    return backend->list(loc, ctx);
}

NodeResult Runtime::stat(std::string_view uri, const OperationContext& ctx)
{
    if (shutdown_)
        return shutdown_result<NodeResult>();
    const auto loc = location_from_uri(uri);
    auto* backend = backends_.resolve(loc);
    if (!backend)
        return no_backend_result<NodeResult>();
    return backend->stat(loc, ctx);
}

OpenReadResult Runtime::open_read(std::string_view uri, const OperationContext& ctx)
{
    if (shutdown_)
        return shutdown_result<OpenReadResult>();
    const auto loc = location_from_uri(uri);
    auto* backend = backends_.resolve(loc);
    if (!backend)
        return no_backend_result<OpenReadResult>();
    return backend->open_read(loc, ctx);
}

MaterializeResult Runtime::materialize(std::string_view uri, const OperationContext& ctx)
{
    if (shutdown_)
        return shutdown_result<MaterializeResult>();
    const auto loc = location_from_uri(uri);
    auto* backend = backends_.resolve(loc);
    if (!backend)
        return no_backend_result<MaterializeResult>();
    return backend->materialize(loc, ctx);
}

OpResult Runtime::mkdir(std::string_view uri, const OperationContext& ctx)
{
    if (shutdown_)
        return shutdown_result<OpResult>();
    const auto loc = location_from_uri(uri);
    auto* backend = backends_.resolve(loc);
    if (!backend)
        return no_backend_result<OpResult>();
    return backend->mkdir(loc, ctx);
}

OpResult Runtime::touch(std::string_view uri, const OperationContext& ctx)
{
    if (shutdown_)
        return shutdown_result<OpResult>();
    const auto loc = location_from_uri(uri);
    auto* backend = backends_.resolve(loc);
    if (!backend)
        return no_backend_result<OpResult>();
    return backend->touch(loc, ctx);
}

OpResult Runtime::remove(std::string_view uri, bool recursive, const OperationContext& ctx)
{
    if (shutdown_)
        return shutdown_result<OpResult>();
    const auto loc = location_from_uri(uri);
    auto* backend = backends_.resolve(loc);
    if (!backend)
        return no_backend_result<OpResult>();
    return backend->remove(loc, recursive, ctx);
}

OpResult Runtime::relocate(std::string_view from, std::string_view to, const OperationContext& ctx)
{
    if (shutdown_)
        return shutdown_result<OpResult>();
    const auto from_loc = location_from_uri(from);
    const auto to_loc = location_from_uri(to);
    auto* backend = backends_.resolve(from_loc);
    if (!backend)
        return no_backend_result<OpResult>();
    if (backend != backends_.resolve(to_loc)) {
        OpResult out;
        out.error = Error::make("EXDEV", "relocate requires the same backend");
        return out;
    }
    return backend->relocate(from_loc, to_loc, ctx);
}

OpResult Runtime::open_write(std::string_view uri, const WriteOptions& options, std::string_view bytes,
                             const OperationContext& ctx)
{
    if (shutdown_)
        return shutdown_result<OpResult>();
    const auto loc = location_from_uri(uri);
    auto* backend = backends_.resolve(loc);
    if (!backend)
        return no_backend_result<OpResult>();
    return backend->open_write(loc, options, bytes, ctx);
}

void Runtime::shutdown()
{
    std::lock_guard lock(mu_);
    shutdown_ = true;
}

Runtime& default_runtime()
{
    static Runtime runtime;
    return runtime;
}

} // namespace pm::vfs