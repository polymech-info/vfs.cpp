#include "pm/vfs/drive/test_basic.hpp"

#include "pm/vfs/drive/catalog.hpp"
#include "pm/vfs/drive/content.hpp"
#include "pm/vfs/drive/session.hpp"
#include "pm/vfs/drive/write_stage.hpp"
#include "pm/vfs/backend.hpp"
#include "pm/vfs/runtime.hpp"
#include "pm/vfs/store.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace pm::vfs::drive {
namespace fs = std::filesystem;

namespace {

struct Check {
    std::string name;
    bool ok = false;
    std::string detail;
};

void expect(std::vector<Check>& checks, const char* name, bool cond, std::string detail = {})
{
    checks.push_back(Check{name, cond, std::move(detail)});
}

MountEntry phone_mount(std::string peer, std::string mount,
                       MountAvailability avail = MountAvailability::Online)
{
    MountEntry e;
    e.id = peer + ":" + mount;
    e.path = "Devices/" + peer + "/" + mount;
    e.uri_prefix = "vfs://" + peer + "/" + mount;
    e.availability = avail;
    e.access.list = true;
    e.access.read = true;
    e.folder_kind = true;
    return e;
}

MountEntry cms_mount(std::string mount)
{
    MountEntry e;
    e.id = "cloud:" + mount;
    e.path = "Cloud/" + mount;
    e.uri_prefix = "vfs://" + mount;
    e.availability = MountAvailability::Online;
    e.access.list = true;
    e.access.read = true;
    e.folder_kind = true;
    return e;
}

MountEntry peer_computer(std::string peer, std::string mount)
{
    MountEntry e;
    e.id = "computer:" + peer + ":" + mount;
    e.path = "Computers/" + peer + "/" + mount;
    e.uri_prefix = "vfs://" + peer + "/" + mount;
    e.availability = MountAvailability::Online;
    e.access.list = true;
    e.access.read = true;
    e.folder_kind = true;
    return e;
}

fs::path make_temp_tree()
{
    const auto root = fs::temp_directory_path() / "tanit-drive-basic";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root / "phone" / "Camera", ec);
    fs::create_directories(root / "cms" / "inbox", ec);
    fs::create_directories(root / "pc" / "jobs", ec);
    {
        std::ofstream(root / "phone" / "Camera" / "a.jpg") << "JPEG";
        std::ofstream(root / "cms" / "inbox" / "note.txt") << "hello-cms";
        std::ofstream(root / "pc" / "jobs" / "job.nc") << "G0 X0";
    }
    return root;
}

} // namespace

BasicTestReport run_basic_tests()
{
    BasicTestReport report;
    std::vector<Check> checks;

    Session session;
    session.registry().upsert(phone_mount("phone-a1b2c3d4e5f60718", "dcim"));
    session.registry().upsert(phone_mount("phone-a1b2c3d4e5f60718", "recordings",
                                          MountAvailability::Offline));
    session.registry().upsert(cms_mount("home"));
    session.registry().upsert(cms_mount("models"));
    session.registry().upsert(peer_computer("b0b1b2b3b4b5b6b7", "projects"));

    {
        MountEntry live;
        live.id = "phone-a1b2c3d4e5f60718:audio";
        live.path = "Devices/phone-a1b2c3d4e5f60718/audio";
        live.uri_prefix = "vfs://phone-a1b2c3d4e5f60718/audio";
        live.folder_kind = false;
        session.registry().upsert(live);
        expect(checks, "skip_non_folder_kind", !session.registry().find(live.id).has_value());
    }

    {
        const auto top = session.names().list("");
        expect(checks, "root_has_three", top.size() == 3,
               "count=" + std::to_string(top.size()));
        bool has_devices = false, has_computers = false, has_cloud = false;
        for (const auto& e : top) {
            if (e.name == "Devices")
                has_devices = true;
            if (e.name == "Computers")
                has_computers = true;
            if (e.name == "Cloud")
                has_cloud = true;
        }
        expect(checks, "root_names", has_devices && has_computers && has_cloud);
    }

    {
        const auto peers = session.names().list("Devices");
        expect(checks, "devices_peer",
               peers.size() == 1 && peers[0].name == "phone-a1b2c3d4e5f60718");
        const auto mounts = session.names().list("Devices/phone-a1b2c3d4e5f60718");
        expect(checks, "phone_mounts", mounts.size() == 2,
               "count=" + std::to_string(mounts.size()));
    }

    {
        const auto r =
            session.names().resolve("T:\\Devices\\phone-a1b2c3d4e5f60718\\dcim\\Camera\\a.jpg");
        expect(checks, "resolve_phone_uri",
               r.ok && r.uri == "vfs://phone-a1b2c3d4e5f60718/dcim/Camera/a.jpg", r.uri);
        expect(checks, "resolve_phone_rel", r.rel == "Camera/a.jpg", r.rel);
    }

    {
        const auto a = session.names().resolve("phone-a1b2c3d4e5f60718/dcim/Camera/a.jpg");
        const auto b =
            session.names().resolve("vfs://phone-a1b2c3d4e5f60718/dcim/Camera/a.jpg");
        expect(checks, "resolve_node_shorthand",
               a.ok && a.uri == "vfs://phone-a1b2c3d4e5f60718/dcim/Camera/a.jpg", a.uri);
        expect(checks, "resolve_vfs_uri_path",
               b.ok && b.uri == "vfs://phone-a1b2c3d4e5f60718/dcim/Camera/a.jpg", b.uri);
        const auto sel = parse_mount_selector("vfs://phone-a1b2c3d4e5f60718/downloads");
        expect(checks, "mount_selector_peer_mount",
               sel.ok && sel.peer == "phone-a1b2c3d4e5f60718" && sel.mount == "downloads",
               sel.err);
    }

    {
        const auto lower = session.names().resolve("devices/PHONE-a1b2c3d4e5f60718/DCIM");
        const auto mixed = session.names().resolve("Devices/phone-a1b2c3d4e5f60718/dcim");
        expect(checks, "resolve_root_case",
               lower.ok && mixed.ok && lower.uri == mixed.uri
                   && lower.mount_id == "phone-a1b2c3d4e5f60718:dcim"
                   && lower.kind == NodeKind::MountRoot,
               lower.uri);
        DriveStatus st = DriveStatus::Ok;
        std::string once;
        std::string twice;
        expect(checks, "normalize_idempotent_dot",
               normalize_drive_path("./phone-a1b2c3d4e5f60718/dcim", once, st)
                   && normalize_drive_path(once, twice, st) && once == twice
                   && once == "Devices/phone-a1b2c3d4e5f60718/dcim",
               once);
        expect(checks, "reject_devices_prefix",
               !parse_mount_selector("DevicesBackup/phone-a1b2c3d4e5f60718/dcim").ok);
        expect(checks, "reject_bare_phone", !parse_mount_selector("phone-").ok);
        const std::string with_nul = std::string("Devices/") + std::string(1, '\0') + "x";
        expect(checks, "reject_nul",
               !normalize_drive_path(with_nul, once, st) && st == DriveStatus::InvalidName);
    }

    {
        MountEntry redirected = phone_mount("phone-a1b2c3d4e5f60718", "dcim");
        redirected.uri_prefix = "vfs://phone-a1b2c3d4e5f60718/documents/projects";
        session.registry().upsert(redirected);
        const auto r =
            session.names().resolve("Devices/phone-a1b2c3d4e5f60718/dcim/report.pdf");
        expect(checks, "resolve_uri_prefix",
               r.ok && r.uri == "vfs://phone-a1b2c3d4e5f60718/documents/projects/report.pdf"
                   && r.uri_prefix == redirected.uri_prefix,
               r.uri);
        // Restore default Places prefix for later content tests.
        session.registry().upsert(phone_mount("phone-a1b2c3d4e5f60718", "dcim"));
    }

    {
        const auto r = session.names().resolve("Cloud/home/inbox/note.txt");
        expect(checks, "resolve_cms_uri", r.ok && r.uri == "vfs://home/inbox/note.txt", r.uri);
    }

    {
        const auto r = session.names().resolve("Computers/b0b1b2b3b4b5b6b7/projects/job.nc");
        expect(checks, "resolve_computer_uri",
               r.ok && r.uri == "vfs://b0b1b2b3b4b5b6b7/projects/job.nc", r.uri);
    }

    {
        DriveStatus st = DriveStatus::Ok;
        std::string out;
        expect(checks, "reject_dotdot",
               !normalize_drive_path("Devices/../Cloud", out, st)
                   && st == DriveStatus::InvalidName);
        expect(checks, "reject_colon_stream",
               !normalize_drive_path("Devices/phone-a1b2c3d4e5f60718/dcim/a:b", out, st)
                   && st == DriveStatus::InvalidName);
    }

    {
        HandleId h = 0;
        expect(checks, "open_write_denied",
               session.open("Devices/phone-a1b2c3d4e5f60718/dcim", true, h)
                   == DriveStatus::AccessDenied);
        expect(checks, "mutate_denied", session.mutate_rejected() == DriveStatus::AccessDenied);
    }

    {
        HandleId h = 0;
        const auto st =
            session.open("Devices/phone-a1b2c3d4e5f60718/recordings/take.wav", false, h);
        expect(checks, "offline_open_not_connected", st == DriveStatus::NotConnected,
               status_name(st));
    }

    {
        HandleId h = 0;
        expect(checks, "open_dcim_ok",
               session.open("Devices/phone-a1b2c3d4e5f60718/dcim", false, h) == DriveStatus::Ok
                   && h != 0);
        const auto before = session.open_handles().size();
        MountAccess ro =
            session.registry().find("phone-a1b2c3d4e5f60718:dcim")->access;
        ro.read = false;
        ro.list = false;
        session.registry().bump_grant_epoch("phone-a1b2c3d4e5f60718:dcim",
                                            ro.grant_epoch + 1, ro);
        const auto dropped = session.invalidate_stale_handles();
        expect(checks, "revoke_invalidates_handle",
               dropped >= 1 && session.open_handles().size() < before,
               "dropped=" + std::to_string(dropped));
    }

    {
        Session cat;
        cat.registry().upsert(phone_mount("phone-a1b2c3d4e5f60718", "dcim"));
        cat.registry().upsert(phone_mount("phone-a1b2c3d4e5f60718", "pictures"));
        HandleId h = 0;
        expect(checks, "catalog_open_before",
               cat.open("Devices/phone-a1b2c3d4e5f60718/dcim", false, h) == DriveStatus::Ok && h != 0);
        const auto epoch_before =
            cat.registry().find("phone-a1b2c3d4e5f60718:dcim")->access.grant_epoch;
        std::vector<MountEntry> next;
        next.push_back(phone_mount("phone-a1b2c3d4e5f60718", "dcim"));
        next.push_back(phone_mount("phone-bbbbbbbbbbbbbbbb", "dcim"));
        const auto applied = cat.apply_catalog(std::move(next));
        const auto epoch_after =
            cat.registry().find("phone-a1b2c3d4e5f60718:dcim")->access.grant_epoch;
        expect(checks, "catalog_preserves_unchanged_epoch", epoch_after == epoch_before,
               "before=" + std::to_string(epoch_before) + " after=" + std::to_string(epoch_after));
        expect(checks, "catalog_keeps_open_handle", cat.get(h).has_value());
        expect(checks, "catalog_drops_removed_mount",
               !cat.registry().find("phone-a1b2c3d4e5f60718:pictures"));
        expect(checks, "catalog_adds_peer",
               cat.registry().find("phone-bbbbbbbbbbbbbbbb:dcim").has_value());
        (void)applied;

        std::vector<MountEntry> dup;
        dup.push_back(phone_mount("phone-aaaaaaaaaaaaaaaa", "dcim"));
        dup.push_back(phone_mount("phone-aaaaaaaaaaaaaaaa", "DCIM"));
        const auto rejected = cat.registry().reconcile(std::move(dup));
        expect(checks, "catalog_rejects_case_collision",
               !rejected.ok && cat.registry().find("phone-bbbbbbbbbbbbbbbb:dcim").has_value(),
               rejected.err);

        // Path rename keeps identity + epoch; URI change bumps generation.
        {
            Session rename_sess;
            auto pics = phone_mount("phone-a1b2c3d4e5f60718", "dcim");
            rename_sess.registry().upsert(pics);
            const auto epoch0 =
                rename_sess.registry().find("phone-a1b2c3d4e5f60718:dcim")->access.grant_epoch;
            pics.path = "Pictures";
            pics.label = "Photos";
            rename_sess.registry().upsert(pics);
            const auto after_rename =
                rename_sess.registry().find("phone-a1b2c3d4e5f60718:dcim");
            expect(checks, "rename_keeps_epoch",
                   after_rename && after_rename->path == "Pictures"
                       && after_rename->access.grant_epoch == epoch0);
            pics.uri_prefix = "vfs://phone-a1b2c3d4e5f60718/camera";
            rename_sess.registry().upsert(pics);
            expect(checks, "uri_change_bumps_epoch",
                   rename_sess.registry()
                           .find("phone-a1b2c3d4e5f60718:dcim")
                           ->access.grant_epoch
                       != epoch0);
        }
    }

    expect(checks, "enumerate_root_local", session.names().list("").size() == 3);

    {
        const auto a = session.names().resolve("Devices/phone-a1b2c3d4e5f60718/dcim/a.txt");
        const auto b = session.names().resolve("Cloud/home/a.txt");
        expect(checks, "cross_root_distinct", a.ok && b.ok && a.uri != b.uri);
    }

    // Content bridge: local trees stand in for phone / CMS / computer sources.
    {
        Session live;
        live.registry().upsert(phone_mount("phone-a1b2c3d4e5f60718", "dcim"));
        live.registry().upsert(cms_mount("home"));
        live.registry().upsert(peer_computer("b0b1b2b3b4b5b6b7", "projects"));
        const auto tree = make_temp_tree();
        auto content = std::make_shared<LocalTreeContent>();
        content->bind("vfs://phone-a1b2c3d4e5f60718/dcim", tree / "phone");
        content->bind("vfs://home", tree / "cms");
        content->bind("vfs://b0b1b2b3b4b5b6b7/projects", tree / "pc");
        live.set_content(content);

        const auto phone_ls = live.list("Devices/phone-a1b2c3d4e5f60718/dcim");
        expect(checks, "content_phone_list",
               phone_ls.status == DriveStatus::Ok
                   && std::any_of(phone_ls.entries().begin(), phone_ls.entries().end(),
                                  [](const DirEntry& e) { return e.name == "Camera"; }),
               status_name(phone_ls.status));

        const auto cam = live.list("Devices/phone-a1b2c3d4e5f60718/dcim/Camera");
        expect(checks, "content_phone_file_list",
               cam.status == DriveStatus::Ok
                   && std::any_of(cam.entries().begin(), cam.entries().end(),
                                  [](const DirEntry& e) { return e.name == "a.jpg"; }));

        const auto jpg = live.read("Devices/phone-a1b2c3d4e5f60718/dcim/Camera/a.jpg", 0, 64);
        expect(checks, "content_phone_read",
               jpg.status == DriveStatus::Ok
                   && std::string(jpg.bytes.begin(), jpg.bytes.end()) == "JPEG");

        const auto note = live.read("Cloud/home/inbox/note.txt", 0, 64);
        expect(checks, "content_cms_read",
               note.status == DriveStatus::Ok
                   && std::string(note.bytes.begin(), note.bytes.end()) == "hello-cms");

        const auto nc = live.read("Computers/b0b1b2b3b4b5b6b7/projects/jobs/job.nc", 0, 64);
        expect(checks, "content_computer_read",
               nc.status == DriveStatus::Ok
                   && std::string(nc.bytes.begin(), nc.bytes.end()) == "G0 X0");

        const auto offline_ls = live.list("Devices/phone-a1b2c3d4e5f60718/dcim");
        live.registry().set_availability("phone-a1b2c3d4e5f60718:dcim",
                                         MountAvailability::Offline);
        const auto offline2 = live.list("Devices/phone-a1b2c3d4e5f60718/dcim");
        expect(checks, "content_offline_list", offline2.status == DriveStatus::NotConnected,
               status_name(offline2.status));
        (void)offline_ls;
    }

    {
        Session catalog;
        const auto tmp = fs::temp_directory_path() / "tanit-drive-catalog";
        std::error_code ec;
        fs::remove_all(tmp, ec);
        fs::create_directories(tmp / "lan", ec);
        {
            std::ofstream(tmp / "lan" / "phone-mounts-cache.json") << R"({
  "peers": {
    "phone-deadbeefdeadbeef": [
      {"name":"dcim","label":"Camera","kind":"folder"},
      {"name":"mic","kind":"audio"}
    ]
  }
})";
            std::ofstream(tmp / "lan" / "devices.json") << R"({
  "version": 4,
  "devices": [
    {"id":"cafebabecafebabe","name":"Workshop","role":"desktop"}
  ]
})";
        }
        const auto loaded = load_catalog_from_profile(catalog.registry(), tmp);
        expect(checks, "catalog_ok", loaded.ok, loaded.detail);
        expect(checks, "catalog_cms", loaded.cms_mounts == 3,
               std::to_string(loaded.cms_mounts));
        expect(checks, "catalog_phone_skips_audio",
               loaded.phone_mounts == 1
                   && catalog.registry().find("phone-deadbeefdeadbeef:dcim").has_value());
        expect(checks, "catalog_computer",
               loaded.computers == 1
                   && catalog.registry().find("computer:cafebabecafebabe:share").has_value());
        expect(checks, "catalog_root_list",
               catalog.list("").status == DriveStatus::Ok
                   && catalog.list("").entries().size() == 3);
    }

    // RuntimeDriveContent + OverlayContent (fake vfs backend, no network).
    {
        class FakeBackend final : public pm::vfs::Backend {
        public:
            [[nodiscard]] std::string_view name() const noexcept override { return "fake-drive"; }
            [[nodiscard]] bool accepts(const pm::vfs::Location& loc) const override
            {
                return loc.scheme == "vfs" && loc.authority == "home";
            }
            [[nodiscard]] pm::vfs::Capabilities capabilities(const pm::vfs::Location&) override
            {
                pm::vfs::Capabilities c;
                c.list = c.stat = c.read = true;
                return c;
            }
            [[nodiscard]] pm::vfs::ListResult list(const pm::vfs::Location& loc,
                                                   const pm::vfs::OperationContext&) override
            {
                pm::vfs::ListResult out;
                if (!loc.path.empty() && loc.path != "inbox") {
                    out.error = pm::vfs::Error::make("ENOENT", "missing");
                    return out;
                }
                pm::vfs::Node n;
                n.name = loc.path.empty() ? "inbox" : "note.txt";
                n.type = loc.path.empty() ? "dir" : "file";
                n.size = loc.path.empty() ? 0 : 9;
                n.metadata_valid = pm::vfs::META_TYPE | pm::vfs::META_SIZE;
                out.entries.push_back(std::move(n));
                return out;
            }
            [[nodiscard]] pm::vfs::NodeResult stat(const pm::vfs::Location& loc,
                                                   const pm::vfs::OperationContext&) override
            {
                pm::vfs::NodeResult out;
                if (loc.path.empty() || loc.path == "inbox") {
                    out.node.type = "dir";
                    out.node.metadata_valid = pm::vfs::META_TYPE;
                    return out;
                }
                if (loc.path == "inbox/note.txt") {
                    out.node.type = "file";
                    out.node.size = 9;
                    out.node.metadata_valid = pm::vfs::META_TYPE | pm::vfs::META_SIZE;
                    return out;
                }
                out.error = pm::vfs::Error::make("ENOENT", "missing");
                return out;
            }
            [[nodiscard]] pm::vfs::OpenReadResult open_read(const pm::vfs::Location& loc,
                                                            const pm::vfs::OperationContext&) override
            {
                pm::vfs::OpenReadResult out;
                if (loc.path != "inbox/note.txt") {
                    out.error = pm::vfs::Error::make("ENOENT", "missing");
                    return out;
                }
                auto file = std::make_shared<pm::vfs::OpenedRead>();
                file->size = 9;
                file->node.type = "file";
                file->on_seek = [](std::uint64_t) { return true; };
                file->on_read = [](void* buf, std::size_t n, pm::vfs::Error& err) {
                    err = pm::vfs::Error::ok();
                    static constexpr char kBody[] = "runtimeok";
                    const std::size_t take = (std::min)(n, sizeof(kBody) - 1);
                    std::memcpy(buf, kBody, take);
                    return take;
                };
                out.file = std::move(file);
                return out;
            }
        };

        auto runtime = std::make_shared<pm::vfs::Runtime>();
        runtime->backends().add(std::make_shared<FakeBackend>());

        Session live;
        live.registry().upsert(cms_mount("home"));
        auto local = std::make_shared<LocalTreeContent>();
        auto runtime_content = std::make_shared<RuntimeDriveContent>(runtime);
        live.set_content(std::make_shared<OverlayContent>(local, runtime_content));

        const auto listed = live.list("Cloud/home");
        expect(checks, "runtime_cms_list",
               listed.status == DriveStatus::Ok
                   && std::any_of(listed.entries().begin(), listed.entries().end(),
                                  [](const DirEntry& e) { return e.name == "inbox"; }),
               status_name(listed.status));

        const auto note = live.read("Cloud/home/inbox/note.txt", 0, 64);
        expect(checks, "runtime_cms_read",
               note.status == DriveStatus::Ok
                   && std::string(note.bytes.begin(), note.bytes.end()) == "runtimeok",
               status_name(note.status));

        const auto tree = make_temp_tree();
        local->bind("vfs://home", tree / "cms");
        const auto fixture_note = live.read("Cloud/home/inbox/note.txt", 0, 64);
        expect(checks, "overlay_fixture_wins",
               fixture_note.status == DriveStatus::Ok
                   && std::string(fixture_note.bytes.begin(), fixture_note.bytes.end())
                       == "hello-cms");
    }

    {
        const auto tmp = fs::temp_directory_path() / "tanit-drive-stage";
        std::error_code ec;
        fs::remove_all(tmp, ec);
        const auto layout = DriveWriteLayout::under(tmp);
        std::string err;
        expect(checks, "write_layout_ensure", layout.ensure(err), err);
        JournalRecord seed;
        seed.uri = "vfs://phone-fixture/pictures/a.jpg";
        seed.drive_path = "Devices/phone-fixture/pictures/a.jpg";
        seed.opened.size = 0;
        seed.opened.size_known = true;
        auto stage = WriteStage::create(layout, seed, err);
        expect(checks, "write_stage_create", stage.has_value(), err);
        if (stage) {
            const char payload[] = "p1-stage";
            expect(checks, "write_stage_write",
                   stage->write_at(0, payload, sizeof(payload) - 1, err), err);
            expect(checks, "write_stage_size", stage->record().size == sizeof(payload) - 1);
            expect(checks, "write_stage_mark_staged",
                   stage->mark(WriteState::Staged, err)
                       && stage->state() == WriteState::Staged,
                   err);
            const auto dest = tmp / "commit-dest.bin";
            expect(checks, "write_stage_commit", stage->commit_replace(dest, err), err);
            expect(checks, "write_stage_committed_bytes",
                   [&] {
                       std::ifstream in(dest, std::ios::binary);
                       std::string got((std::istreambuf_iterator<char>(in)), {});
                       return got == payload;
                   }());
        }
    }

    // Fixture LocalTree stage → flush commit (WinFsp letter still RO).
    {
        const auto tree = make_temp_tree();
        const auto cfg = fs::temp_directory_path() / "tanit-drive-local-write";
        std::error_code ec;
        fs::remove_all(cfg, ec);
        auto content = std::make_shared<LocalTreeContent>();
        content->bind("vfs://home", tree / "cms");
        content->enable_writes(cfg);

        const auto created =
            content->create_file("vfs://home/inbox/new.txt", true);
        expect(checks, "local_create", created.status == DriveStatus::Ok, created.detail);
        const char body[] = "staged-hello";
        const auto wrote =
            content->write("vfs://home/inbox/new.txt", 0, body, sizeof(body) - 1);
        expect(checks, "local_write", wrote.status == DriveStatus::Ok, wrote.detail);
        const auto staged_read = content->read("vfs://home/inbox/new.txt", 0, 64);
        expect(checks, "local_read_before_flush",
               staged_read.status == DriveStatus::Ok
                   && std::string(staged_read.bytes.begin(), staged_read.bytes.end()) == body);
        expect(checks, "local_not_on_disk_yet",
               !fs::exists(tree / "cms" / "inbox" / "new.txt", ec));
        const auto flushed = content->flush("vfs://home/inbox/new.txt");
        expect(checks, "local_flush", flushed.status == DriveStatus::Ok, flushed.detail);
        expect(checks, "local_on_disk", fs::exists(tree / "cms" / "inbox" / "new.txt", ec));

        const auto overwrite =
            content->write("vfs://home/inbox/note.txt", 0, "X", 1);
        expect(checks, "local_overwrite_stage", overwrite.status == DriveStatus::Ok,
               overwrite.detail);
        {
            std::ofstream(tree / "cms" / "inbox" / "note.txt", std::ios::binary | std::ios::app)
                << "!";
        }
        const auto conflict = content->flush("vfs://home/inbox/note.txt");
        expect(checks, "local_conflict_on_size", conflict.status == DriveStatus::Conflict,
               status_name(conflict.status));

        const auto renamed =
            content->rename("vfs://home/inbox/new.txt", "vfs://home/inbox/renamed.txt", false);
        expect(checks, "local_rename", renamed.status == DriveStatus::Ok, renamed.detail);
        expect(checks, "local_rename_dest",
               fs::exists(tree / "cms" / "inbox" / "renamed.txt", ec)
                   && !fs::exists(tree / "cms" / "inbox" / "new.txt", ec));

        content->bind("vfs://other", tree / "pc");
        const auto cross =
            content->rename("vfs://home/inbox/renamed.txt", "vfs://other/jobs/x.txt", true);
        expect(checks, "local_rename_cross_bind", cross.status == DriveStatus::NotSameDevice,
               status_name(cross.status));

        Session live;
        auto home = cms_mount("home");
        home.access.create = true;
        home.access.overwrite = true;
        home.access.remove = true;
        home.access.rename = true;
        live.registry().upsert(home);
        live.set_content(content);
        content->enable_writes(cfg);
        const auto denied = live.create_file("Cloud/home/inbox/nope.txt", true);
        // content still writable; session grant path:
        expect(checks, "session_create_ok", denied.status == DriveStatus::Ok, denied.detail);
        const char sbody[] = "via-session";
        expect(checks, "session_write_ok",
               live.write_path("Cloud/home/inbox/nope.txt", 0, sbody, sizeof(sbody) - 1).status
                   == DriveStatus::Ok);
        expect(checks, "session_flush_ok",
               live.flush("Cloud/home/inbox/nope.txt").status == DriveStatus::Ok);
        expect(checks, "session_remove_ok",
               live.remove_path("Cloud/home/inbox/nope.txt").status == DriveStatus::Ok);

        Session ro;
        ro.registry().upsert(cms_mount("home"));
        ro.set_content(content);
        expect(checks, "session_create_denied",
               ro.create_file("Cloud/home/inbox/blocked.txt", true).status
                   == DriveStatus::AccessDenied);

        {
            HandleId h = 0;
            expect(checks, "handle_open_write",
                   live.open("Cloud/home/inbox/note.txt", true, h) == DriveStatus::Ok && h != 0);
            const char byte[] = "Z";
            expect(checks, "handle_write",
                   live.write_handle(h, 0, byte, 1).status == DriveStatus::Ok);
            HandleId other = 0;
            expect(checks, "handle_open_second",
                   live.open("Cloud/home/inbox/note.txt", true, other) == DriveStatus::Ok);
            expect(checks, "write_session_exclusive",
                   live.write_handle(other, 0, byte, 1).status == DriveStatus::Conflict);
            {
                std::ofstream(tree / "cms" / "inbox" / "note.txt", std::ios::binary | std::ios::app)
                    << "!";
            }
            expect(checks, "handle_flush_opened_version",
                   live.flush_handle(h).status == DriveStatus::Conflict);
            auto access = live.registry().find("cloud:home")->access;
            live.registry().bump_grant_epoch("cloud:home", access.grant_epoch + 1, access);
            expect(checks, "flush_after_revoke",
                   live.flush_handle(h).status == DriveStatus::AccessDenied);

            HandleId dir = 0;
            expect(checks, "dir_open",
                   live.open("Cloud/home/inbox", false, dir) == DriveStatus::Ok);
            const auto first = live.list_handle(dir);
            {
                std::ofstream(tree / "cms" / "inbox" / "later.txt") << "x";
            }
            const auto second = live.list_handle(dir);
            expect(checks, "dir_handle_keeps_snapshot",
                   first.status == DriveStatus::Ok && second.status == DriveStatus::Ok
                       && first.snapshot && first.snapshot == second.snapshot);
        }

        {
            HandleId held = 0;
            expect(checks, "parent_dir_open",
                   live.open("Cloud/home/inbox", false, held) == DriveStatus::Ok && held != 0);
            const auto held_list = live.list_handle(held);
            const auto folded = live.list("Cloud/home/INBOX");
            expect(checks, "list_case_fold_hit",
                   held_list.status == DriveStatus::Ok && folded.status == DriveStatus::Ok
                       && held_list.snapshot && held_list.snapshot == folded.snapshot);
            const auto note_ci = live.lookup_child("Cloud/home/INBOX/NOTE.TXT");
            expect(checks, "lookup_filename_case",
                   note_ci.state == LookupState::Found && note_ci.entry
                       && note_ci.entry->name == "note.txt");

            expect(checks, "parent_create",
                   live.create_file("Cloud/home/inbox/staged-size.txt", true).status
                       == DriveStatus::Ok);
            const char body[] = "abcd";
            expect(checks, "parent_write",
                   live.write_path("Cloud/home/inbox/staged-size.txt", 0, body, 4).status
                       == DriveStatus::Ok);
            const auto sized = live.lookup_child("Cloud/home/INBOX/staged-size.txt");
            expect(checks, "parent_size_patched",
                   sized.state == LookupState::Found && sized.entry && sized.entry->size
                       && *sized.entry->size == 4);
            const auto sibling = live.lookup_child("Cloud/home/inbox/note.txt");
            expect(checks, "parent_sibling_kept", sibling.state == LookupState::Found);
            const auto held_after = live.list_handle(held);
            expect(checks, "parent_patch_keeps_handle",
                   held_after.snapshot && held_after.snapshot == held_list.snapshot);

            expect(checks, "parent_flush",
                   live.flush("Cloud/home/inbox/staged-size.txt").status == DriveStatus::Ok);
            const auto flushed = live.lookup_child("Cloud/home/inbox/staged-size.txt");
            expect(checks, "parent_flush_drops_listing",
                   flushed.state == LookupState::CacheMiss);
            const auto again = live.list("Cloud/home/inbox");
            expect(checks, "parent_relist",
                   again.status == DriveStatus::Ok
                       && std::any_of(again.entries().begin(), again.entries().end(),
                                      [](const DirEntry& e) {
                                          return e.name == "staged-size.txt" && e.size && *e.size == 4;
                                      }));
            expect(checks, "parent_rename",
                   live.rename_path("Cloud/home/inbox/staged-size.txt",
                                    "Cloud/home/inbox/staged-renamed.txt", false)
                           .status
                       == DriveStatus::Ok);
            const auto renamed = live.lookup_child("Cloud/home/INBOX/staged-renamed.txt");
            const auto old_name = live.lookup_child("Cloud/home/inbox/staged-size.txt");
            const auto still = live.lookup_child("cloud/home/inbox/note.txt");
            expect(checks, "parent_rename_moves_child",
                   renamed.state == LookupState::Found && old_name.state == LookupState::ConfirmedMissing
                       && still.state == LookupState::Found);
            expect(checks, "parent_remove",
                   live.remove_path("Cloud/home/inbox/staged-renamed.txt").status == DriveStatus::Ok);
            const auto gone = live.lookup_child("Cloud/home/inbox/staged-renamed.txt");
            const auto still_note = live.lookup_child("Cloud/home/inbox/note.txt");
            const auto held_final = live.list_handle(held);
            expect(checks, "parent_remove_confirmed_missing",
                   gone.state == LookupState::ConfirmedMissing
                       && still_note.state == LookupState::Found
                       && held_final.snapshot == held_list.snapshot);
        }

        {
            Session fold;
            DirEntry apple;
            apple.name = "\xC3\x84pple.txt";
            apple.is_dir = false;
            apple.size = 3;
            fold.remember_list("Cloud/home/inbox", {apple});
            const auto hit = fold.lookup_child("Cloud/home/INBOX/\xC3\xA4pple.txt");
#if defined(_WIN32)
            expect(checks, "filename_unicode_fold",
                   hit.state == LookupState::Found && hit.entry && hit.entry->size
                       && *hit.entry->size == 3);
#else
            expect(checks, "filename_unicode_fold_ascii",
                   hit.state == LookupState::ConfirmedMissing);
#endif
        }

        {
            struct GateList final : DriveContent {
                std::mutex mu;
                std::condition_variable cv;
                bool release = false;
                std::atomic<int> calls{0};
                ContentList list(std::string_view) override
                {
                    calls.fetch_add(1);
                    std::unique_lock lock(mu);
                    cv.wait(lock, [&] { return release; });
                    ContentList out;
                    out.status = DriveStatus::Ok;
                    DirEntry e;
                    e.name = "a.txt";
                    e.is_dir = false;
                    e.size = 4;
                    out.entries.push_back(std::move(e));
                    return out;
                }
                ContentStat stat(std::string_view) override { return {}; }
                ContentRead read(std::string_view, std::uint64_t, std::uint64_t,
                                 const ContentReadHints&) override
                {
                    return {};
                }
            };

            Session flights;
            flights.registry().upsert(cms_mount("home"));
            auto gate = std::make_shared<GateList>();
            flights.set_content(gate);
            SessionListResult first_flight;
            SessionListResult second_flight;
            std::atomic<int> started{0};
            std::thread t1([&] {
                started.fetch_add(1);
                first_flight = flights.list("Cloud/home");
            });
            std::thread t2([&] {
                started.fetch_add(1);
                second_flight = flights.list("Cloud/HOME");
            });
            bool overlapped = false;
            for (int i = 0; i < 200 && !overlapped; ++i) {
                if (started.load() >= 2 && gate->calls.load() >= 1 && flights.list_flights() >= 1)
                    overlapped = true;
                else
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            expect(checks, "list_single_flight_joined",
                   overlapped && gate->calls.load() == 1, std::to_string(gate->calls.load()));
            {
                std::lock_guard lock(gate->mu);
                gate->release = true;
            }
            gate->cv.notify_all();
            t1.join();
            t2.join();
            expect(checks, "list_single_flight",
                   gate->calls.load() == 1 && first_flight.status == DriveStatus::Ok
                       && second_flight.status == DriveStatus::Ok && first_flight.snapshot
                       && first_flight.snapshot == second_flight.snapshot,
                   std::to_string(gate->calls.load()));
        }

        // Conflict/Failed journals surface for tray diagnostics.
        {
            JournalRecord bad;
            bad.uri = "vfs://phone-x/pictures/x.jpg";
            bad.drive_path = "Devices/phone-x/pictures/x.jpg";
            bad.opened.size = 1;
            bad.opened.size_known = true;
            std::string err;
            auto stage = WriteStage::create(DriveWriteLayout::under(cfg), bad, err);
            expect(checks, "issue_stage", stage.has_value(), err);
            if (stage) {
                expect(checks, "issue_mark_conflict",
                       stage->mark(WriteState::Conflict, err), err);
                const auto issues = scan_write_issues(DriveWriteLayout::under(cfg));
                expect(checks, "issue_scan_conflict",
                       std::any_of(issues.begin(), issues.end(),
                                   [](const WriteIssue& i) {
                                       return i.state == WriteState::Conflict;
                                   }),
                       std::to_string(issues.size()));
            }
        }
    }

    int passed = 0;
    int failed = 0;
    std::ostringstream json;
    for (const auto& c : checks) {
        if (c.ok)
            ++passed;
        else
            ++failed;
    }
    report.passed = passed;
    report.failed = failed;
    report.ok = failed == 0;
    json << "{\"ok\":" << (report.ok ? "true" : "false");
    json << ",\"passed\":" << passed << ",\"failed\":" << failed;
    json << ",\"checks\":[";
    for (std::size_t i = 0; i < checks.size(); ++i) {
        if (i)
            json << ',';
        json << "{\"name\":\"" << checks[i].name << "\",\"ok\":" << (checks[i].ok ? "true" : "false");
        if (!checks[i].detail.empty()) {
            json << ",\"detail\":\"";
            for (char ch : checks[i].detail) {
                if (ch == '"' || ch == '\\')
                    json << '\\';
                json << ch;
            }
            json << '"';
        }
        json << '}';
    }
    json << "]}";
    report.json = json.str();
    return report;
}

} // namespace pm::vfs::drive
