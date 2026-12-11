// Package contract: a path-only decoder retains its materialization until close.
#include <pm/vfs/archive/archive.hpp>
#include <pm/vfs/archive/backend.hpp>
#include <pm/vfs/drive/test_basic.hpp>
#include <pm/vfs/local/backend.hpp>
#include <pm/vfs/runtime.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <random>
#include <stdexcept>

namespace fs = std::filesystem;
namespace archive = pm::vfs::archive;

namespace {
struct Fixture {
    fs::path root = fs::temp_directory_path() /
        ("tanit-preview-contract-" + std::to_string(std::random_device{}()));
    fs::path stages = root / "stages";
    Fixture() {
        if (!fs::create_directory(root))
            throw std::runtime_error("could not reserve fixture directory");
        fs::create_directory(stages);
        // This standalone process owns its temp directory, so orphan checks
        // neither depend on the stage naming convention nor inspect other users' files.
#ifdef _WIN32
        _wputenv_s(L"TMP", stages.c_str());
#else
        ::setenv("TMPDIR", stages.c_str(), 1);
#endif
        if (!fs::equivalent(fs::temp_directory_path(), stages))
            throw std::runtime_error("could not isolate preview staging");
    }
    ~Fixture() { std::error_code ec; fs::remove_all(root, ec); }
    std::string member(const char* label, std::string_view contents, const char* leaf = "cover.jpg") const {
        const auto dir = root / label;
        const auto folder = dir / "book covers";
        fs::create_directories(folder);
        const auto source = folder / leaf;
        std::ofstream(source, std::ios::binary) << contents;
        const auto zip = dir / "book.zip";
        const auto created = archive::create(zip, {folder});
        if (!created.ok) throw std::runtime_error(created.err);
        return archive::format({zip, std::string("book covers/") + leaf});
    }
};

std::string bytes(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}
}

int main(int argc, char** argv) try {
    if (argc == 2 && std::string_view(argv[1]) == "--drive-basic") {
        const auto report = pm::vfs::drive::run_basic_tests();
        std::cout << report.json << '\n';
        return report.ok ? 0 : 1;
    }
    Fixture fixture;
    pm::vfs::Runtime runtime;
    runtime.backends().add(archive::make_backend());
    runtime.backends().add(pm::vfs::local::make_backend());
    const auto a = fixture.member("first", "first"), b = fixture.member("second", "second");
    auto pending = std::async(std::launch::async, [&] { return runtime.materialize(a); });
    auto second = runtime.materialize(b);
    auto first = pending.get();
    if (first.error || !first.file || second.error || !second.file)
        throw std::runtime_error("archive materialization: " + first.error.code + " / " + second.error.code);
    const auto p = first.file->path, q = second.file->path;
    if (p == q || p.extension() != ".jpg" || q.extension() != ".jpg" ||
        bytes(p) != "first" || bytes(q) != "second")
        throw std::runtime_error("same-leaf previews lost identity, extension or bytes");
    // Drop the producer's reference; the decoder still owns the same lease.
    auto active = first.file;
    first.file.reset();
    if (bytes(p) != "first" || active->size != 5 || active->node.name != "cover.jpg")
        throw std::runtime_error("handing off a preview lost its backing file or member metadata");
    active.reset();
    if (fs::exists(p) || bytes(q) != "second")
        throw std::runtime_error("releasing one preview affected the other or leaked its stage");
    pm::vfs::OperationContext cancelled;
    cancelled.cancelled = [] { return true; };
    auto aborted = runtime.materialize(a, cancelled);
    if (aborted.error.code != "ECANCELLED" || aborted.file || bytes(q) != "second")
        throw std::runtime_error("cancelled preview returned a stage or affected the active decoder");

    const auto large = fixture.member("large", std::string(2 * 1024 * 1024, 'x'));
    bool partial = false;
    pm::vfs::OperationContext mid_read;
    mid_read.on_progress = [&](std::uint64_t done, std::uint64_t total) {
        partial = done > 0 && done < total;
    };
    mid_read.cancelled = [&] { return partial; };
    auto interrupted = runtime.materialize(large, mid_read);
    if (!partial || interrupted.error.code != "ECANCELLED" || interrupted.file || bytes(q) != "second")
        throw std::runtime_error("cancelling an in-flight extraction lost isolation");
    pm::vfs::OperationContext revoked;
    revoked.still_granted = [] { return false; };
    const auto denied = runtime.materialize(a, revoked);
    if (denied.file || denied.error.code != "EGRANT")
        throw std::runtime_error("a revoked grant permitted archive materialization");

    const auto invalid = [&](std::string inner, const char* code) {
        const auto uri = archive::format({fixture.root / "first" / "book.zip", std::move(inner)});
        const auto result = runtime.materialize(uri);
        if (result.file || result.error.code != code)
            throw std::runtime_error("unexpected materialization of " + uri + ": " + result.error.code);
    };
    invalid("", "EISDIR");
    invalid("book covers", "EISDIR");
    invalid("book covers/absent.jpg", "ENOENT");
    invalid("../cover.jpg", "EINVAL");
    second.file.reset();
    if (fs::exists(q) || !fs::is_empty(fixture.stages))
        throw std::runtime_error("close, cancellation or failed extraction leaked a stage");

    auto empty = runtime.materialize(fixture.member("empty", "", "README"));
    if (empty.error || !empty.file || !empty.file->path.extension().empty() ||
        empty.file->size != 0 || fs::file_size(empty.file->path) != 0)
        throw std::runtime_error("empty extensionless members must remain usable");
    empty.file.reset();

    // Existing callers can take cleanup ownership explicitly, or open a local
    // file directly without any stage or right to delete the original.
    auto transferred = runtime.materialize(a);
    if (transferred.error || !transferred.file)
        throw std::runtime_error("could not acquire transferable lease");
    const auto taken = transferred.file->path;
    transferred.file->release();
    transferred.file.reset();
    if (bytes(taken) != "first" || !fs::remove(taken) || !fs::is_empty(fixture.stages))
        throw std::runtime_error("explicit ownership transfer left an unusable file or orphan");
    const auto source = fixture.root / "first" / "book covers" / "cover.jpg";
    const auto source_u8 = source.u8string();
    auto direct = runtime.materialize({reinterpret_cast<const char*>(source_u8.data()), source_u8.size()});
    if (direct.error || !direct.file || direct.file->ephemeral || direct.file->path != source)
        throw std::runtime_error("local materialization should borrow the source path");
    direct.file.reset();
    if (bytes(source) != "first" || !fs::is_empty(fixture.stages))
        throw std::runtime_error("local materialization deleted the original or staged a copy");
    std::cout << "PASS archive preview leases\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << '\n';
    return 1;
}
