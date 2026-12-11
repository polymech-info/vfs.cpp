#include <pm/vfs/local/backend.hpp>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <stdexcept>

namespace {
using namespace pm::vfs;
namespace fs = std::filesystem;

void require(bool ok, const char* message)
{
    if (!ok)
        throw std::runtime_error(message);
}

void policy_matrix()
{
    for (const auto& caps : {conditional_peer_upload, preflight_upload, unconditional_bytes}) {
        for (const auto bad : {
                 WriteOptions{.exclusive = true, .if_size = 0, .if_mtime_ms = 42},
                 WriteOptions{.overwrite = true, .exclusive = true},
                 WriteOptions{.if_size = 0}, WriteOptions{.if_mtime_ms = 42}})
            require(std::get<Error>(resolve_write(bad, caps)).code == "EINVAL", "invalid flags");
    }

    for (const auto& caps : {conditional_peer_upload, preflight_upload}) {
        for (const auto& stage : {"", "stage.bin"}) {
            const auto create = resolve_write({.exclusive = true, .stage_path = stage}, caps);
            require(std::get<CommitGuard>(create).condition == CommitCondition::MustNotExist, "create");
            for (const bool overwrite : {false, true}) {
                const auto version = resolve_write({.overwrite = overwrite, .if_size = 0,
                    .if_mtime_ms = 9876543210, .stage_path = stage, .operation_id = "test-op-id"}, caps);
                const auto guard = std::get<CommitGuard>(version);
                require(guard.condition == CommitCondition::MustMatchVersion && guard.size == 0
                    && guard.mtime_ms == 9876543210, "complete destination version");
            }
        }
    }
    require(std::get<Error>(resolve_write({.overwrite = true}, conditional_peer_upload)).code == "EACCES",
            "peer refuses blind replace");
    require(std::get<CommitGuard>(resolve_write({}, conditional_peer_upload)).condition
        == CommitCondition::MustNotExist, "peer default create");
    require(std::get<CommitGuard>(resolve_write({}, preflight_upload)).condition
        == CommitCondition::Any, "CMS default upload");
    require(conditional_peer_upload.create == WriteCheck::Receiver
        && conditional_peer_upload.replace_if_version == WriteCheck::Receiver
        && conditional_peer_upload.replay == WriteReplay::BoundedPeerLedger, "peer capabilities");
    require(preflight_upload.create == WriteCheck::ClientPreflight
        && preflight_upload.replace_if_version == WriteCheck::ClientPreflight
        && preflight_upload.replay == WriteReplay::None, "CMS preflight only");
}

void cms_preflight()
{
    const CommitGuard create{CommitCondition::MustNotExist};
    const CommitGuard version{CommitCondition::MustMatchVersion, 0, 42};
    NodeResult observed;
    require(check_write_preflight(create, observed).code == "EEXIST", "found before create");
    observed.error = Error::make("ENOENT");
    require(!check_write_preflight(create, observed), "absent before create");
    require(check_write_preflight(version, observed).code == "ENOENT", "missing replace target");
    for (const auto code : {"EACCES", "EIO"}) {
        observed.error = Error::make(code);
        require(check_write_preflight(create, observed).code == code, "absence was not established");
        require(check_write_preflight(version, observed).code == code, "version was not established");
    }
    observed.error = {};
    observed.node.mtime = 42;
    for (const auto bits : {0u, unsigned(META_SIZE), unsigned(META_MTIME)}) {
        observed.node.metadata_valid = bits;
        require(check_write_preflight(version, observed).code == "ESTALE", "unknown version fields");
    }
    observed.node.metadata_valid = META_SIZE | META_MTIME;
    require(!check_write_preflight(version, observed), "known empty file matched");
    ++observed.node.size;
    require(check_write_preflight(version, observed).code == "ESTALE", "size changed");
    --observed.node.size;
    ++observed.node.mtime;
    require(check_write_preflight(version, observed).code == "ESTALE", "mtime changed");
}

void local_bytes()
{
    const auto dir = fs::temp_directory_path() / ("vfs-write-policy-" + std::to_string(std::random_device{}()));
    require(fs::create_directory(dir), "unique fixture directory");
    struct Cleanup {
        fs::path dir;
        ~Cleanup() { std::error_code ec; fs::remove_all(dir, ec); }
    } cleanup{dir};
    const Location loc{.path = (dir / "file").string()};
    const auto backend = local::make_backend();
    const auto caps = backend->capabilities(loc);
    require(caps.write && caps.writes.unconditional && caps.writes.create == WriteCheck::Unsupported
        && caps.writes.replace_if_version == WriteCheck::Unsupported && !caps.writes.stage_file
        && caps.writes.replay == WriteReplay::None, "local guarantees");
    require(!backend->open_write(loc, {}, "old").error, "local default write");
    for (const auto opts : {WriteOptions{.exclusive = true}, WriteOptions{.stage_path = "absent"},
             WriteOptions{.overwrite = true, .if_size = 3, .if_mtime_ms = 42}})
        require(backend->open_write(loc, opts, "bad").error.code == "ENOSYS", "unsupported write");
    require(backend->open_write(loc, {.overwrite = true, .exclusive = true}, "bad").error.code
        == "EINVAL", "contradictory write");
    auto content = [&] {
        std::ifstream in(dir / "file", std::ios::binary);
        return std::string(std::istreambuf_iterator<char>{in}, {});
    };
    require(content() == "old", "refused writes preserved original bytes");
    require(!backend->open_write(loc, {.overwrite = true}, "x").error && content() == "x",
            "unconditional replace truncated original");
}
} // namespace

int main()
{
    policy_matrix();
    cms_preflight();
    local_bytes();
    std::cout << "write policy: resolution matrix, CMS preflight and local bytes passed\n";
}
