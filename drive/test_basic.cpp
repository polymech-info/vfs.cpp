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
#include <random>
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

struct FixtureRoot {
    fs::path path = fs::temp_directory_path() / ("tanit-drive-test-" + std::to_string(std::random_device{}()));
    FixtureRoot() {
        if (!fs::create_directory(path))
            throw std::runtime_error("could not reserve drive test root");
    }
    ~FixtureRoot() { std::error_code ec; fs::remove_all(path, ec); }
};

fs::path make_temp_tree(const fs::path& base)
{
    const auto root = base / "tree";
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
    FixtureRoot fixture;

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
        const auto cloud = session.names().list("Cloud");
        bool cloud_home = false;
        for (const auto& e : cloud) {
            if (e.name == "home")
                cloud_home = true;
        }
        expect(checks, "cloud_lists_home", cloud_home, "count=" + std::to_string(cloud.size()));
    }

    {
        Session rooted;
        auto home = cms_mount("home");
        home.path.clear();
        rooted.registry().upsert(home);
        const auto root = rooted.names().resolve("");
        expect(checks, "home_root_is_mount",
               root.ok && root.kind == NodeKind::MountRoot && root.uri == "vfs://home", root.uri);
        const auto note = rooted.names().resolve("inbox/note.txt");
        expect(checks, "home_root_file",
               note.ok && note.kind == NodeKind::MountedContent
                   && note.uri == "vfs://home/inbox/note.txt" && note.rel == "inbox/note.txt",
               note.uri);
        expect(checks, "home_root_namespace_silent", rooted.names().list("").empty());

        DirEntry archive;
        archive.name = "Archive";
        archive.is_dir = true;
        rooted.remember_list("", {archive});
        const auto spelled = rooted.spelled_path("ARCHIVE");
        expect(checks, "spell_destination_directory", spelled == "Archive", spelled);

        CatalogOptions opts;
        opts.include_phones = false;
        opts.include_computers = false;
        opts.mount_name = "home";
        Session fresh;
        const auto seeded = load_catalog_from_profile(
            fresh.registry(), fixture.path / "no-profile", opts);
        const auto mounts = fresh.registry().list();
        expect(checks, "catalog_home_letter_root",
               seeded.cms_mounts == 1 && mounts.size() == 1 && mounts[0].path.empty()
                   && mounts[0].uri_prefix == "vfs://home",
               mounts.empty() ? "none" : mounts[0].path);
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
        const auto home_sel = parse_mount_selector("vfs://home/inbox/note.txt");
        expect(checks, "mount_selector_cms_home",
               home_sel.ok && home_sel.cms && home_sel.mount == "home" && home_sel.rel == "inbox/note.txt",
               home_sel.err);
        const auto bare = parse_mount_selector("home");
        expect(checks, "mount_selector_cms_bare", bare.ok && bare.cms && bare.mount == "home");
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
        struct StreamSpy final : DriveContent {
            std::vector<std::string> dropped;
            ContentList list(std::string_view) override { return {}; }
            ContentStat stat(std::string_view) override { return {}; }
            ContentRead read(std::string_view, std::uint64_t, std::uint64_t,
                             const ContentReadHints&) override { return {}; }
            void invalidate_streams(std::string_view peer) override { dropped.emplace_back(peer); }
        };
        auto streams = std::make_shared<StreamSpy>();
        cat.set_content(streams);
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
        expect(checks, "catalog_removal_invalidates_only_old_peer",
               streams->dropped == std::vector<std::string>{"phone-a1b2c3d4e5f60718"},
               "invalidations=" + std::to_string(streams->dropped.size()));
        streams->dropped.clear();
        const auto repeated = cat.apply_catalog(cat.registry().list());
        expect(checks, "catalog_replay_leaves_streams_alive",
               repeated.changed_mounts.empty() && streams->dropped.empty());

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
            rename_sess.set_content(streams);
            pics.path = "Pictures";
            pics.label = "Photos";
            const auto renamed = rename_sess.apply_catalog({pics});
            const auto after_rename =
                rename_sess.registry().find("phone-a1b2c3d4e5f60718:dcim");
            expect(checks, "rename_keeps_epoch",
                   after_rename && after_rename->path == "Pictures"
                       && after_rename->access.grant_epoch == epoch0);
            expect(checks, "catalog_alias_change_notifies_without_dropping_stream",
                   renamed.changed_mounts == std::vector<std::string>{pics.id} && streams->dropped.empty());
            pics.uri_prefix = "vfs://phone-a1b2c3d4e5f60718/camera";
            const auto redirected = rename_sess.apply_catalog({pics});
            expect(checks, "catalog_redirect_invalidates_authority_once",
                   redirected.invalidated_peers == std::vector<std::string>{"phone-a1b2c3d4e5f60718"}
                       && streams->dropped == redirected.invalidated_peers);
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
        const auto tree = make_temp_tree(fixture.path);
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
        const auto tmp = fixture.path / "catalog";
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
        expect(checks, "catalog_cms", loaded.cms_mounts == 1,
               std::to_string(loaded.cms_mounts));
        const auto home = catalog.registry().find("cloud:home");
        expect(checks, "catalog_home_writable",
               home && home->access.create && home->access.overwrite && home->access.remove
                   && home->access.rename);
        expect(checks, "catalog_ignores_vfs_config_names",
               !catalog.registry().find("cloud:models") && !catalog.registry().find("cloud:software"));
        expect(checks, "catalog_phone_skips_audio",
               loaded.phone_mounts == 1
                   && catalog.registry().find("phone-deadbeefdeadbeef:dcim").has_value());
        expect(checks, "catalog_computer",
               loaded.computers == 1
                   && catalog.registry().find("computer:cafebabecafebabe:share").has_value());
        expect(checks, "catalog_root_list",
               catalog.list("").status == DriveStatus::Ok
                   && catalog.list("").entries().size() == 3);
        const auto bad = tmp / "lan" / "phone-mounts-cache.json";
        {
            std::ofstream(bad, std::ios::trunc) << "{not-json";
        }
        MountRegistry rejected;
        const auto failed = load_catalog_from_profile(rejected, tmp);
        expect(checks, "catalog_malformed_is_failure", !failed.ok && rejected.list().empty(),
               failed.detail);
    }

    {
        const auto tmp = fixture.path / "cms-offers";
        std::error_code ec;
        fs::remove_all(tmp, ec);
        fs::create_directories(tmp / "vfs" / "drive", ec);
        std::ofstream(tmp / "vfs" / "drive" / "cms-mounts.json") << R"([
  {"name":"root"},
  {"name":"images"},
  {"name":"models"},
  {"name":"software"},
  {"name":"machines"},
  {"name":"home"},
  {"name":"library","shared":true},
  {"name":"catalog","access":"read"}
])";
        std::ifstream offer_in(tmp / "vfs" / "drive" / "cms-mounts.json");
        const auto offers = cms_offers_from_mounts(nlohmann::json::parse(offer_in, nullptr, false));
        bool home_w = false, library = false, models = false;
        for (const auto& offer : offers) {
            if (offer.name == "home" && offer.writable)
                home_w = true;
            if (offer.name == "library" && !offer.writable)
                library = true;
            if (offer.name == "models" || offer.name == "software" || offer.name == "machines"
                || offer.name == "root" || offer.name == "images")
                models = true;
        }
        expect(checks, "cms_offers_home_and_shared",
               home_w && library && !models && offers.size() == 3,
               "count=" + std::to_string(offers.size()));
        Session shared;
        const auto loaded = load_catalog_from_profile(shared.registry(), tmp);
        const auto lib = shared.registry().find("cloud:library");
        const auto cat = shared.registry().find("cloud:catalog");
        expect(checks, "cms_shared_readonly",
               loaded.cms_mounts == 3 && lib && !lib->access.create && !lib->access.remove
                   && cat && !cat->access.overwrite,
               loaded.detail);
        Session only_home;
        CatalogOptions only;
        only.mount_name = "home";
        only.include_phones = false;
        only.include_computers = false;
        const auto filtered = load_catalog_from_profile(only_home.registry(), tmp, only);
        expect(checks, "cms_filter_home",
               filtered.cms_mounts == 1 && only_home.registry().find("cloud:home").has_value()
                   && !only_home.registry().find("cloud:library"));
        Session named;
        CatalogOptions soft;
        soft.mount_name = "software";
        soft.include_phones = false;
        soft.include_computers = false;
        const auto explicit_sw = load_catalog_from_profile(named.registry(), tmp, soft);
        const auto sw = named.registry().find("cloud:software");
        expect(checks, "cms_explicit_software",
               explicit_sw.cms_mounts == 1 && sw && sw->path.empty() && !sw->access.create
                   && !sw->access.remove && !named.registry().find("cloud:home"),
               explicit_sw.detail);
        Session missing;
        CatalogOptions nope;
        nope.mount_name = "no-such-mount";
        nope.include_phones = false;
        nope.include_computers = false;
        const auto absent = load_catalog_from_profile(missing.registry(), tmp, nope);
        expect(checks, "cms_explicit_missing", absent.ok && missing.registry().list().empty(),
               absent.detail);
    }

    {
        const auto tmp = fixture.path / "phone-root";
        std::error_code ec;
        fs::remove_all(tmp, ec);
        fs::create_directories(tmp / "lan", ec);
        std::ofstream(tmp / "lan" / "phone-mounts-cache.json") << R"({
  "peers": {
    "phone-deadbeefdeadbeef": [
      {"name":"downloads","label":"Downloads","kind":"folder"},
      {"name":"f25f96f6ec3bd482454b67cce06c25d7e","label":"DCIM","kind":"folder"},
      {"name":"mic","kind":"audio"}
    ]
  }
})";
        Session flat;
        CatalogOptions opts;
        opts.include_cms = false;
        opts.include_computers = false;
        opts.peer_id = "phone-deadbeefdeadbeef";
        const auto loaded = load_catalog_from_profile(flat.registry(), tmp, opts);
        const auto dcim = flat.registry().find("phone-deadbeefdeadbeef:f25f96f6ec3bd482454b67cce06c25d7e");
        const auto downloads = flat.registry().find("phone-deadbeefdeadbeef:downloads");
        const auto listed = flat.list("");
        expect(checks, "phone_letter_root",
               loaded.phone_mounts == 2 && dcim && dcim->path == "DCIM"
                   && dcim->uri_prefix == "vfs://phone-deadbeefdeadbeef/f25f96f6ec3bd482454b67cce06c25d7e"
                   && downloads && downloads->path == "Downloads"
                   && listed.status == DriveStatus::Ok && listed.entries().size() == 2,
               loaded.detail);
        Session one;
        opts.mount_name = "dcim";
        const auto only = load_catalog_from_profile(one.registry(), tmp, opts);
        const auto only_dcim = one.registry().find("phone-deadbeefdeadbeef:f25f96f6ec3bd482454b67cce06c25d7e");
        expect(checks, "phone_letter_one_folder",
               only.phone_mounts == 1 && only_dcim && only_dcim->path.empty(), only.detail);
        Session stale;
        CatalogOptions stale_opts;
        stale_opts.include_cms = false;
        stale_opts.include_computers = false;
        stale_opts.peer_id = "phone-deadbeefdeadbeef";
        std::ofstream(tmp / "lan" / "phone-mounts-cache.json") << R"({
  "peers": {
    "phone-deadbeefdeadbeef": [
      {"name":"downloads","label":"Downloads","kind":"folder","offline":true}
    ]
  }
})";
        (void)load_catalog_from_profile(stale.registry(), tmp, stale_opts);
        const auto stale_dl = stale.registry().find("phone-deadbeefdeadbeef:downloads");
        expect(checks, "phone_cache_offline_still_online",
               stale_dl && stale_dl->availability == MountAvailability::Online
                   && stale_dl->path.empty(),
               stale_dl ? stale_dl->path : "missing");
    }

    // RuntimeDriveContent + OverlayContent (fake vfs backend, no network).
    {
        class FakeBackend final : public pm::vfs::Backend {
        public:
            unsigned opens = 0;
            bool interrupt_read = false;
            std::function<void()> during_read;
            std::function<void()> during_upload;
            unsigned uploads = 0;
            bool lose_ack = false;
            bool crash = false;
            std::string mirror_path;
            std::string mirror_bytes;
            std::uint64_t mirror_size = 0;
            bool short_read = false;
            bool deny_remove = false;
            bool conflict_upload = false;
            bool empty_missing = false;
            unsigned removes = 0;
            unsigned seed_opens = 0;
            std::string note_body;
            std::int64_t note_mtime = 0;
            struct Interrupted {};
            std::string operation, published;
            pm::vfs::OpResult open_write(const Location&, const WriteOptions& opts, std::string_view,
                                         const OperationContext&) override {
                ++uploads;
                operation = opts.operation_id;
                if (during_upload)
                    during_upload();
                std::ifstream in(opts.stage_path, std::ios::binary);
                published.assign(std::istreambuf_iterator<char>(in), {});
                if (crash)
                    throw Interrupted{}; // applied, no reply or error handler
                OpResult out;
                if (conflict_upload)
                    out.error = Error::make("EEXIST", "stale");
                else if (lose_ack)
                    out.error = Error::make("ECONNRESET", "commit reply lost");
                return out;
            }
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
                if (!mirror_path.empty() && loc.path == mirror_path) {
                    out.node.type = "file";
                    out.node.size = mirror_size ? mirror_size : mirror_bytes.size();
                    out.node.mtime = 11;
                    out.node.metadata_valid = pm::vfs::META_TYPE | pm::vfs::META_SIZE | pm::vfs::META_MTIME;
                    return out;
                }
                if (empty_missing && loc.path == "inbox/ghost.txt")
                    return out;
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
                if (!mirror_path.empty() && loc.path == mirror_path) {
                    ++seed_opens;
                    auto file = std::make_shared<pm::vfs::OpenedRead>();
                    file->size = mirror_size ? mirror_size : mirror_bytes.size();
                    file->node.type = "file";
                    auto pos = std::make_shared<std::size_t>();
                    const auto body = mirror_bytes;
                    const auto once = short_read;
                    file->on_seek = [pos](std::uint64_t p) { *pos = static_cast<std::size_t>(p); return true; };
                    file->on_read = [pos, body, once](void* buf, std::size_t n, pm::vfs::Error& err) {
                        err = pm::vfs::Error::ok();
                        if (once) {
                            if (*pos > 0 || n == 0)
                                return std::size_t{0};
                            const auto take = (std::min)(n, std::size_t{1});
                            if (!body.empty())
                                std::memcpy(buf, body.data(), take);
                            *pos += take;
                            return take;
                        }
                        if (*pos >= body.size())
                            return std::size_t{0};
                        const auto take = (std::min)(n, body.size() - *pos);
                        std::memcpy(buf, body.data() + *pos, take);
                        *pos += take;
                        return take;
                    };
                    out.file = std::move(file);
                    return out;
                }
                if (loc.path != "inbox/note.txt") {
                    out.error = pm::vfs::Error::make("ENOENT", "missing");
                    return out;
                }
                auto file = std::make_shared<pm::vfs::OpenedRead>();
                const std::string body = note_body.empty() ? std::string("runtimeok") : note_body;
                file->size = body.size();
                file->node.type = "file";
                file->node.mtime = note_mtime;
                file->node.metadata_valid = pm::vfs::META_TYPE | pm::vfs::META_SIZE;
                if (note_mtime != 0)
                    file->node.metadata_valid |= pm::vfs::META_MTIME;
                ++opens;
                auto pos = std::make_shared<std::size_t>();
                file->on_seek = [pos, n = body.size()](std::uint64_t p) {
                    *pos = (std::min<std::uint64_t>)(p, n);
                    return true;
                };
                file->on_read = [this, pos, body](void* buf, std::size_t n, pm::vfs::Error& err) {
                    err = pm::vfs::Error::ok();
                    if (*pos >= body.size())
                        return std::size_t{0};
                    const std::size_t take = (std::min)(n, body.size() - *pos);
                    std::memcpy(buf, body.data() + *pos, take);
                    *pos += take;
                    if (during_read)
                        during_read();
                    if (interrupt_read)
                        err = Error::make("ECONNRESET", "interrupted range");
                    return take;
                };
                out.file = std::move(file);
                return out;
            }
            [[nodiscard]] pm::vfs::OpResult remove(const pm::vfs::Location& loc, bool,
                                                   const pm::vfs::OperationContext&) override
            {
                ++removes;
                pm::vfs::OpResult out;
                if (deny_remove) {
                    out.error = pm::vfs::Error::make("EACCES", "denied");
                    return out;
                }
                if (!mirror_path.empty() && loc.path == mirror_path) {
                    mirror_path.clear();
                    mirror_bytes.clear();
                    return out;
                }
                out.error = pm::vfs::Error::make("ENOENT", "missing");
                return out;
            }
        };

        auto runtime = std::make_shared<pm::vfs::Runtime>();
        auto backend = std::make_shared<FakeBackend>();
        runtime->backends().add(backend);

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

        {
            const auto opens_before = backend->opens;
            runtime_content->enable_writes(fixture.path / "journal-sibling-read");
            ContentCommit owner;
            owner.create_only = true;
            const char extra[] = "zz";
            const auto staged = runtime_content->write("vfs://home/inbox/other.bin", 0, extra, 2, owner);
            const auto flushed = runtime_content->flush("vfs://home/inbox/other.bin", owner);
            const auto again = live.read("Cloud/home/inbox/note.txt", 0, 64);
            expect(checks, "sibling_flush_keeps_the_read",
                   staged.status == DriveStatus::Ok && flushed.status == DriveStatus::Ok
                       && again.status == DriveStatus::Ok
                       && std::string(again.bytes.begin(), again.bytes.end()) == "runtimeok"
                       && backend->opens == opens_before,
                   status_name(again.status));
        }

        {
            std::mutex gate_mu;
            std::condition_variable gate_cv;
            bool entered = false;
            bool release = false;
            backend->during_upload = [&] {
                std::unique_lock lock(gate_mu);
                entered = true;
                gate_cv.notify_all();
                gate_cv.wait(lock, [&] { return release; });
            };
            std::atomic<bool> read_ok{false};
            std::thread upload([&] {
                ContentCommit owner;
                owner.create_only = true;
                const char extra[] = "qq";
                (void)runtime_content->write("vfs://home/inbox/blocked.bin", 0, extra, 2, owner);
                (void)runtime_content->flush("vfs://home/inbox/blocked.bin", owner);
            });
            {
                std::unique_lock lock(gate_mu);
                gate_cv.wait_for(lock, std::chrono::seconds(5), [&] { return entered; });
            }
            std::thread reader([&] {
                const auto again = live.read("Cloud/home/inbox/note.txt", 0, 64);
                read_ok = again.status == DriveStatus::Ok
                    && std::string(again.bytes.begin(), again.bytes.end()) == "runtimeok";
            });
            const auto started = std::chrono::steady_clock::now();
            while (!read_ok.load()
                   && std::chrono::steady_clock::now() - started < std::chrono::seconds(2))
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            const bool finished_during_upload = read_ok.load();
            {
                std::lock_guard lock(gate_mu);
                release = true;
            }
            gate_cv.notify_all();
            upload.join();
            reader.join();
            backend->during_upload = {};
            expect(checks, "upload_does_not_block_another_read",
                   entered && finished_during_upload);
        }

        {
            ContentCommit owner;
            owner.create_only = true;
            const char mine[] = "mine";
            const auto staged = runtime_content->write(
                "vfs://home/inbox/pending-b.txt", 0, mine, 4, owner);
            const auto renamed = runtime_content->rename(
                "vfs://home/inbox/note.txt", "vfs://home/inbox/pending-b.txt", false);
            const auto body = runtime_content->read("vfs://home/inbox/pending-b.txt", 0, 4);
            expect(checks, "pending_dest_blocks_rename",
                   staged.status == DriveStatus::Ok
                   && renamed.status == DriveStatus::Conflict
                   && renamed.detail == "pending destination"
                   && body.status == DriveStatus::Ok
                   && std::string(body.bytes.begin(), body.bytes.end()) == "mine",
                   renamed.detail);
        }
        {
            backend->empty_missing = true;
            ContentCommit owner;
            owner.create_only = true;
            const auto created = runtime_content->create_file("vfs://home/inbox/ghost.txt", true);
            expect(checks, "empty_stat_is_missing", created.status == DriveStatus::Ok, created.detail);
            backend->empty_missing = false;
        }

        backend->interrupt_read = true;
        const auto broken = live.read("Cloud/home/inbox/note.txt", 3, 3);
        expect(checks, "range_disconnect_discards_partial", broken.status == DriveStatus::NotConnected
               && broken.bytes.empty() && !broken.eof);
        backend->interrupt_read = false;
        backend->during_read = [&] { live.set_peer_availability("home", MountAvailability::Offline); };
        const auto stale = live.read("Cloud/home/inbox/note.txt", 3, 3);
        expect(checks, "range_inflight_rejected_on_peer_loss", backend->opens == 2
               && stale.status == DriveStatus::NotConnected && stale.bytes.empty());
        backend->during_read = {};
        live.set_peer_availability("home", MountAvailability::Online);
        const auto resumed = live.read("Cloud/home/inbox/note.txt", 3, 3);
        expect(checks, "range_reconnect_uses_fresh_stream", backend->opens == 3
               && resumed.status == DriveStatus::Ok && !resumed.eof
               && std::string(resumed.bytes.begin(), resumed.bytes.end()) == "tim");

        {
            RuntimeDriveContent reader(runtime);
            backend->note_mtime = 4;
            backend->note_body = "AAAAAAAAA";
            ContentReadHints hint;
            hint.known_mtime_ms = 4;
            const auto opens_before = backend->opens;
            const auto first = reader.read("vfs://home/inbox/note.txt", 0, 9, hint);
            backend->note_body = "BBBBBBBBB";
            backend->note_mtime = 9;
            hint.known_mtime_ms = 9;
            const auto second = reader.read("vfs://home/inbox/note.txt", 0, 9, hint);
            expect(checks, "cache_hint_reopens",
                   first.status == DriveStatus::Ok && second.status == DriveStatus::Ok
                       && std::string(first.bytes.begin(), first.bytes.end()) == "AAAAAAAAA"
                       && std::string(second.bytes.begin(), second.bytes.end()) == "BBBBBBBBB"
                       && backend->opens == opens_before + 2,
                   std::to_string(backend->opens));
            backend->note_body.clear();
            backend->note_mtime = 0;
        }

        for (int fault = 0; fault != 3; ++fault) {
            const auto cfg = fixture.path / ("journal-" + std::to_string(fault));
            const auto layout = DriveWriteLayout::under(cfg);
            const std::string uri = "vfs://home/inbox/new.bin";
            const std::string payload("a\0b\xff", 4);
            const auto count = backend->uploads;
            backend->lose_ack = fault == 1;
            backend->crash = fault == 2;
            std::string operation;
            {
                RuntimeDriveContent before(runtime);
                before.enable_writes(cfg);
                ContentCommit owner;
                owner.create_only = true;
                owner.session_id = 42;
                const auto write = before.write(uri, 0, payload.data(), payload.size(), owner);
                const auto issues = scan_write_issues(layout);
                expect(checks, "checkpoint_retains_one_operation", write.status == DriveStatus::Ok
                       && issues.size() == 1 && issues[0].state == WriteState::Dirty);
                if (issues.size() != 1)
                    continue;
                operation = issues[0].operation_id;
                if (fault == 1)
                    expect(checks, "lost_upload_reply_is_failure",
                           before.flush(uri, owner).status == DriveStatus::NotConnected);
                if (fault == 2) {
                    try { (void)before.flush(uri, owner); }
                    catch (const FakeBackend::Interrupted&) {}
                    const auto pending = scan_write_issues(layout);
                    expect(checks, "crash_left_uploading_checkpoint", pending.size() == 1
                           && pending[0].state == WriteState::Uploading);
                }
            }
            RuntimeDriveContent after(runtime);
            after.enable_writes(cfg);
            if (!fault) {
                ContentCommit next;
                next.session_id = 9;
                const auto recovered = after.read(uri, 0, 64);
                expect(checks, "precommit_remount_recovers_unpublished_bytes",
                       backend->uploads == count && recovered.status == DriveStatus::Ok
                       && std::string(recovered.bytes.begin(), recovered.bytes.end()) == payload);
                expect(checks, "precommit_remount_flushes_once", after.flush(uri, next).status == DriveStatus::Ok);
                const auto clean = after.flush(uri, next);
                expect(checks, "runtime_clean_handle_flush", clean.status == DriveStatus::Ok && !clean.size);
                expect(checks, "runtime_unstaged_path_flush", after.flush(uri).status == DriveStatus::NotFound);
                expect(checks, "acknowledged_stage_retired", scan_write_issues(layout).empty()
                       && !fs::exists(layout.cache_write / (operation + ".stage")));
            } else {
                const auto flush = after.flush(uri);
                const auto blocked = after.write(uri, 0, "x", 1);
                const auto renamed = after.rename(uri, uri + ".renamed", false);
                const auto removed = after.remove(uri);
                const auto issues = scan_write_issues(layout);
                std::ifstream in(layout.cache_write / (operation + ".stage"), std::ios::binary);
                const std::string retained((std::istreambuf_iterator<char>(in)), {});
                expect(checks, fault == 1 ? "lost_ack_retained_not_replayed" : "crash_retained_not_replayed",
                       flush.status == DriveStatus::Conflict && blocked.status == DriveStatus::Conflict
                       && renamed.status == DriveStatus::Conflict && removed.status == DriveStatus::Conflict
                       && retained == payload && issues.size() == 1 && issues[0].operation_id == operation
                       && issues[0].state == WriteState::CommitUnknown);
            }
            expect(checks, "destination_one_commit_exact_binary", backend->uploads == count + 1
                   && backend->published == payload && backend->operation == operation);
        }
        backend->lose_ack = false;
        backend->crash = false;
        {
            const auto cfg = fixture.path / "journal-same-length";
            const auto layout = DriveWriteLayout::under(cfg);
            const std::string uri = "vfs://home/inbox/same.bin";
            const std::string staged("BBBB");
            backend->lose_ack = true;
            {
                RuntimeDriveContent before(runtime);
                before.enable_writes(cfg);
                ContentCommit owner;
                owner.create_only = true;
                expect(checks, "same_length_stage_written",
                       before.write(uri, 0, staged.data(), staged.size(), owner).status == DriveStatus::Ok);
                expect(checks, "same_length_reply_lost",
                       before.flush(uri, owner).status == DriveStatus::NotConnected);
            }
            backend->lose_ack = false;
            backend->mirror_path = "inbox/same.bin";
            backend->mirror_bytes = "AAAA";
            backend->mirror_size = 0;
            RuntimeDriveContent after(runtime);
            after.enable_writes(cfg);
            const auto again = after.flush(uri);
            const auto issues = scan_write_issues(layout);
            std::string kept;
            if (!issues.empty()) {
                std::ifstream in(layout.cache_write / (issues[0].operation_id + ".stage"), std::ios::binary);
                kept.assign(std::istreambuf_iterator<char>(in), {});
            }
            expect(checks, "same_length_is_not_a_receipt",
                   again.status == DriveStatus::Conflict && kept == staged && issues.size() == 1
                   && issues[0].state == WriteState::CommitUnknown);
            backend->mirror_path.clear();
        }
        {
            const auto cfg = fixture.path / "journal-short";
            const std::string uri = "vfs://home/inbox/short.bin";
            backend->mirror_path = "inbox/short.bin";
            backend->mirror_bytes = "ABCDEFGH";
            backend->mirror_size = 0;
            backend->short_read = true;
            backend->seed_opens = 0;
            RuntimeDriveContent writer(runtime);
            writer.enable_writes(cfg);
            ContentCommit owner;
            owner.expected.size = 8;
            owner.expected.size_known = true;
            owner.expected.mtime_ms = 11;
            owner.expected.mtime_known = true;
            const auto wrote = writer.write(uri, 0, "Z", 1, owner);
            expect(checks, "short_seed_is_not_an_edit",
                   wrote.status == DriveStatus::NotConnected && wrote.detail == "short read"
                   && backend->seed_opens == 1 && scan_write_issues(DriveWriteLayout::under(cfg)).empty());
            backend->short_read = false;
        }
        {
            const auto cfg = fixture.path / "journal-truncate";
            const std::string uri = "vfs://home/inbox/big.bin";
            backend->mirror_path = "inbox/big.bin";
            backend->mirror_bytes = "x";
            backend->mirror_size = 65ull * 1024ull * 1024ull + 1ull;
            backend->seed_opens = 0;
            RuntimeDriveContent writer(runtime);
            writer.enable_writes(cfg);
            ContentCommit owner;
            owner.expected.size = backend->mirror_size;
            owner.expected.size_known = true;
            owner.expected.mtime_ms = 11;
            owner.expected.mtime_known = true;
            const auto sized = writer.set_size(uri, 0, owner);
            const auto body = writer.read(uri, 0, 8);
            expect(checks, "truncate_skips_the_remote_read",
                   sized.status == DriveStatus::Ok && backend->seed_opens == 0
                   && body.status == DriveStatus::Ok && body.bytes.empty());
        }
        {
            const auto cfg = fixture.path / "journal-shrink";
            const std::string uri = "vfs://home/inbox/shrink.bin";
            backend->mirror_path = "inbox/shrink.bin";
            backend->mirror_bytes = "ABCDEFGH";
            backend->mirror_size = 0;
            backend->seed_opens = 0;
            RuntimeDriveContent writer(runtime);
            writer.enable_writes(cfg);
            ContentCommit owner;
            owner.expected.size = 8;
            owner.expected.size_known = true;
            owner.expected.mtime_ms = 11;
            owner.expected.mtime_known = true;
            const auto sized = writer.set_size(uri, 5, owner);
            const auto body = writer.read(uri, 0, 8);
            expect(checks, "shrink_keeps_the_prefix",
                   sized.status == DriveStatus::Ok && backend->seed_opens == 1
                   && body.status == DriveStatus::Ok
                   && std::string(body.bytes.begin(), body.bytes.end()) == "ABCDE",
                   sized.detail);
            backend->mirror_path.clear();
        }
        {
            const auto cfg = fixture.path / "journal-cap";
            const std::string uri = "vfs://home/inbox/over.bin";
            backend->mirror_path = "inbox/over.bin";
            backend->mirror_bytes = "x";
            backend->mirror_size = 65ull * 1024ull * 1024ull + 1ull;
            backend->seed_opens = 0;
            RuntimeDriveContent writer(runtime);
            writer.enable_writes(cfg);
            ContentCommit owner;
            owner.expected.size = backend->mirror_size;
            owner.expected.size_known = true;
            owner.expected.mtime_ms = 11;
            owner.expected.mtime_known = true;
            const auto wrote = writer.write(uri, 0, "Z", 1, owner);
            expect(checks, "seed_cap_is_not_offline",
                   wrote.status == DriveStatus::TooLarge
                   && wrote.detail == "seed exceeds 64 MiB P1 cap" && backend->seed_opens == 0
                   && scan_write_issues(DriveWriteLayout::under(cfg)).empty());
        }
        {
            const auto cfg = fixture.path / "journal-conflict-delete";
            const std::string uri = "vfs://home/inbox/conflict.bin";
            backend->mirror_path = "inbox/conflict.bin";
            backend->mirror_bytes = "AAAAAAAA";
            backend->mirror_size = 0;
            backend->conflict_upload = true;
            backend->removes = 0;
            RuntimeDriveContent writer(runtime);
            writer.enable_writes(cfg);
            ContentCommit owner;
            owner.expected.size = 8;
            owner.expected.size_known = true;
            owner.expected.mtime_ms = 11;
            owner.expected.mtime_known = true;
            const auto staged = writer.write(uri, 0, "BBBB", 4, owner);
            const auto flushed = writer.flush(uri, owner);
            const auto removed = writer.remove(uri);
            const auto kept = writer.read(uri, 0, 4);
            expect(checks, "conflict_delete_keeps_both",
                   staged.status == DriveStatus::Ok
                   && flushed.status == DriveStatus::Conflict
                   && removed.status == DriveStatus::Conflict
                   && removed.detail == "unresolved stage"
                   && backend->removes == 0
                   && kept.status == DriveStatus::Ok
                   && std::string(kept.bytes.begin(), kept.bytes.end()) == "BBBB",
                   removed.detail);
            backend->conflict_upload = false;
            backend->mirror_path.clear();
        }
        {
            const auto cfg = fixture.path / "journal-keep";
            const std::string uri = "vfs://home/inbox/keep.bin";
            backend->mirror_path = "inbox/keep.bin";
            backend->mirror_bytes = "AAAA";
            backend->mirror_size = 0;
            backend->seed_opens = 0;
            backend->deny_remove = true;
            backend->removes = 0;
            RuntimeDriveContent writer(runtime);
            writer.enable_writes(cfg);
            ContentCommit owner;
            owner.expected.size = 4;
            owner.expected.size_known = true;
            owner.expected.mtime_ms = 11;
            owner.expected.mtime_known = true;
            expect(checks, "denied_delete_keeps_a_seed",
                   writer.write(uri, 0, "BBBB", 4, owner).status == DriveStatus::Ok);
            const auto denied = writer.remove(uri);
            const auto body = writer.read(uri, 0, 8);
            expect(checks, "denied_delete_keeps_the_edit",
                   denied.status == DriveStatus::AccessDenied && backend->removes == 1
                   && backend->mirror_path == "inbox/keep.bin"
                   && std::string(body.bytes.begin(), body.bytes.end()) == "BBBB");
            backend->deny_remove = false;
        }
        {
            const auto cfg = fixture.path / "journal-local-create";
            const std::string uri = "vfs://home/inbox/fresh.bin";
            backend->mirror_path.clear();
            backend->removes = 0;
            RuntimeDriveContent writer(runtime);
            writer.enable_writes(cfg);
            ContentCommit owner;
            owner.create_only = true;
            expect(checks, "unpublished_create_stages",
                   writer.write(uri, 0, "zz", 2, owner).status == DriveStatus::Ok);
            const auto gone = writer.remove(uri);
            expect(checks, "unpublished_create_is_local",
                   gone.status == DriveStatus::Ok && backend->removes == 0
                   && scan_write_issues(DriveWriteLayout::under(cfg)).empty());
        }
        {
            const auto cfg = fixture.path / "journal-damaged";
            const auto layout = DriveWriteLayout::under(cfg);
            std::string err;
            expect(checks, "damaged_layout", layout.ensure(err), err);
            JournalRecord seed;
            seed.uri = "vfs://home/inbox/good.bin";
            seed.create_only = true;
            const auto good = WriteStage::create(layout, std::move(seed), err);
            expect(checks, "damaged_sibling_stages", good.has_value(), err);
            const std::string bad_id = "abcdef0123456789abcdef0123456789";
            const auto bad_path = layout.journal_pending / (bad_id + ".json");
            {
                std::ofstream out(bad_path, std::ios::binary | std::ios::trunc);
                out << "{\"schema_version\":2,\"operation_id\":\"" << bad_id
                    << "\",\"uri\":\"vfs://home/inbox/bad.bin\",\"state\":\"dirty\","
                    << "\"opened\":{\"size_known\":true,\"expected_exists\":true}}\n";
            }
            bool saw_good = false;
            bool saw_bad = false;
            for (const auto& stage : load_recoverable_stages(layout)) {
                if (stage.record().uri.find("good.bin") != std::string::npos)
                    saw_good = true;
                if (stage.record().uri.find("bad.bin") != std::string::npos)
                    saw_bad = true;
            }
            expect(checks, "damaged_journal_is_skipped",
                   saw_good && !saw_bad && fs::is_regular_file(bad_path));
        }
        const auto tree = make_temp_tree(fixture.path);
        local->bind("vfs://home", tree / "cms");
        const auto fixture_note = live.read("Cloud/home/inbox/note.txt", 0, 64);
        expect(checks, "overlay_fixture_wins",
               fixture_note.status == DriveStatus::Ok
                   && std::string(fixture_note.bytes.begin(), fixture_note.bytes.end())
                       == "hello-cms");
    }

    {
        const auto tmp = fixture.path / "stage";
        std::error_code ec;
        fs::remove_all(tmp, ec);
        const auto layout = DriveWriteLayout::under(tmp);
        std::string err;
        expect(checks, "write_layout_ensure", layout.ensure(err), err);
        JournalRecord seed;
        seed.uri = "vfs://phone-fixture/pictures/a.jpg";
        seed.drive_path = "Devices/phone-fixture/pictures/a.jpg";
        seed.create_only = true;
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
        const auto tree = make_temp_tree(fixture.path);
        const auto cfg = fixture.path / "local-write";
        std::error_code ec;
        fs::remove_all(cfg, ec);
        auto content = std::make_shared<LocalTreeContent>();
        content->bind("vfs://home", tree / "cms");
        content->enable_writes(cfg);

        const auto created =
            content->create_file("vfs://home/inbox/new.txt", true);
        expect(checks, "local_create", created.status == DriveStatus::Ok, created.detail);
        const auto folder = content->create_directory("vfs://home/inbox/nested");
        expect(checks, "local_mkdir", folder.status == DriveStatus::Ok, folder.detail);
        expect(checks, "local_mkdir_on_disk",
               fs::is_directory(tree / "cms" / "inbox" / "nested", ec));
        const auto again = content->create_directory("vfs://home/inbox/nested");
        expect(checks, "local_mkdir_exists", again.status == DriveStatus::Conflict, again.detail);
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
        {
            const auto note_path = tree / "cms" / "inbox" / "note.txt";
            const auto before = fs::file_size(note_path, ec);
            const auto sized = content->set_size("vfs://home/inbox/note.txt", 0);
            const auto staged = content->read("vfs://home/inbox/note.txt", 0, 16);
            expect(checks, "local_truncate_skips_the_copy",
                   sized.status == DriveStatus::Ok && !ec && before > 0
                   && fs::file_size(note_path, ec) == before && staged.bytes.empty());
        }

        // Durable stage recovery: crash after write, before flush → reopen stages.
        {
            const char recovery_body[] = "recover-me";
            expect(checks, "recover_create",
                   content->create_file("vfs://home/inbox/recover.txt", true).status
                       == DriveStatus::Ok);
            expect(checks, "recover_write",
                   content
                       ->write("vfs://home/inbox/recover.txt", 0, recovery_body,
                               sizeof(recovery_body) - 1)
                       .status
                       == DriveStatus::Ok);
            // Drop in-memory stages; journals + .stage files remain under cfg.
            content = std::make_shared<LocalTreeContent>();
            content->bind("vfs://home", tree / "cms");
            content->enable_writes(cfg);
            const auto recovered_read = content->read("vfs://home/inbox/recover.txt", 0, 64);
            expect(checks, "recover_stage_bytes",
                   recovered_read.status == DriveStatus::Ok
                       && std::string(recovered_read.bytes.begin(), recovered_read.bytes.end())
                           == recovery_body);
            expect(checks, "recover_flush",
                   content->flush("vfs://home/inbox/recover.txt").status == DriveStatus::Ok);
            expect(checks, "recover_on_disk",
                   fs::exists(tree / "cms" / "inbox" / "recover.txt", ec));
        }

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

        const auto src = live.read("Cloud/home/inbox/note.txt", 0, 64);
        expect(checks, "cms_copy_read", src.status == DriveStatus::Ok && !src.bytes.empty());
        expect(checks, "cms_copy_create",
               live.create_file("Cloud/home/inbox/note-copy.txt", true).status == DriveStatus::Ok);
        expect(checks, "cms_copy_write",
               live.write_path("Cloud/home/inbox/note-copy.txt", 0, src.bytes.data(), src.bytes.size())
                       .status
                   == DriveStatus::Ok);
        expect(checks, "cms_copy_flush",
               live.flush("Cloud/home/inbox/note-copy.txt").status == DriveStatus::Ok);
        expect(checks, "cms_copy_on_disk",
               fs::exists(tree / "cms" / "inbox" / "note-copy.txt", ec));
        expect(checks, "cms_copy_delete",
               live.remove_path("Cloud/home/inbox/note-copy.txt").status == DriveStatus::Ok);
        expect(checks, "cms_copy_deleted",
               !fs::exists(tree / "cms" / "inbox" / "note-copy.txt", ec));

        Session ro;
        ro.registry().upsert(cms_mount("home"));
        ro.set_content(content);
        expect(checks, "session_create_denied",
               ro.create_file("Cloud/home/inbox/blocked.txt", true).status
                   == DriveStatus::AccessDenied);
        {
            const auto phone = phone_mount("phone-a1b2c3d4e5f60718", "pictures");
            content->bind(phone.uri_prefix, tree / "phone");
            ro.registry().upsert(phone);
            const auto file = phone.path + "/Camera/a.jpg";
            const auto other = phone.path + "/Camera/other";
            const auto denied = DriveStatus::AccessDenied;
            HandleId handle{}, rejected{};
            expect(checks, "readonly_phone_open", ro.open(file, false, handle) == DriveStatus::Ok
                   && ro.open(file, true, rejected) == denied && !rejected);
            expect(checks, "readonly_phone_create", ro.create_file(other, true).status == denied
                   && ro.create_directory(other).status == denied);
            expect(checks, "readonly_phone_write", ro.write_path(file, 0, "x", 1).status == denied
                   && ro.set_size(file, 1).status == denied && ro.flush(file).status == denied);
            expect(checks, "readonly_phone_handle", ro.write_handle(handle, 0, "x", 1).status == denied
                   && ro.set_size_handle(handle, 1).status == denied && ro.flush_handle(handle).status == denied
                   && ro.remove_handle(handle).status == denied);
            expect(checks, "readonly_phone_rename_remove", ro.rename_path(file, other, true).status == denied
                   && ro.remove_path(file).status == denied);
            std::ifstream in(tree / "phone" / "Camera" / "a.jpg", std::ios::binary);
            const auto issues = scan_write_issues(DriveWriteLayout::under(cfg));
            expect(checks, "readonly_phone_no_side_effects",
                   std::string(std::istreambuf_iterator<char>(in), {}) == "JPEG"
                   && !fs::exists(tree / "phone" / "Camera" / "other")
                   && std::ranges::none_of(issues, [&](const auto& issue) {
                          return issue.uri.starts_with(phone.uri_prefix);
                      }));
        }

        {
            // note.txt intentionally retains an earlier conflicting stage.
            const auto handle_file = tree / "cms" / "inbox" / "handle.txt";
            std::ofstream(handle_file) << "original";
            HandleId h = 0;
            expect(checks, "handle_open_write",
                   live.open("Cloud/home/inbox/handle.txt", true, h) == DriveStatus::Ok && h != 0);
            const char byte[] = "Z";
            expect(checks, "handle_write",
                   live.write_handle(h, 0, byte, 1).status == DriveStatus::Ok);
            HandleId other = 0;
            expect(checks, "handle_open_second",
                   live.open("Cloud/home/inbox/handle.txt", true, other) == DriveStatus::Ok);
            expect(checks, "write_session_exclusive",
                   live.write_handle(other, 0, byte, 1).status == DriveStatus::Conflict);
            {
                std::ofstream(handle_file, std::ios::binary | std::ios::app)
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
            HandleId rename_handle{};
            const auto temp = "Cloud/home/inbox/staged-size.txt";
            expect(checks, "rename_open_committed_source",
                   live.open(temp, true, rename_handle) == DriveStatus::Ok);
            const auto clean = live.flush_handle(rename_handle);
            expect(checks, "rename_flush_clean_source",
                   clean.status == DriveStatus::Ok && !clean.size
                       && live.lookup_child(temp).state == LookupState::Found);
            expect(checks, "rename_genuine_collision",
                   live.rename_path(temp, "Cloud/home/inbox/note.txt", false).status == DriveStatus::Conflict);
            expect(checks, "parent_rename",
                   live.rename_path("Cloud/home/inbox/staged-size.txt",
                                    "Cloud/home/inbox/staged-renamed.txt", false)
                           .status
                       == DriveStatus::Ok);
            (void)live.close(rename_handle);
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
                       stage->mark(WriteState::Staged, err)
                           && stage->mark(WriteState::Uploading, err)
                           && stage->mark(WriteState::Conflict, err), err);
                const auto issues = scan_write_issues(DriveWriteLayout::under(cfg));
                expect(checks, "issue_scan_conflict",
                       std::any_of(issues.begin(), issues.end(),
                                   [&](const WriteIssue& i) {
                                       return i.operation_id == stage->record().operation_id
                                           && i.state == WriteState::Conflict;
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
