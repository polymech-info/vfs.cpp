# Tanit Drive (WinFsp / FUSE)

**Date:** 2026-12-11  
**Status:** Phone letter RO (shared folders at letter root). CMS home letter writable (create / overwrite / rename / delete / mkdir). CMS and phone use **separate free letters**.  
**Gate:** `FEATURE_FUSE_DRIVE` + `FEATURE_FUSE_DRIVE_CMS` (ON in `dev` / `release-debug`; Store/release CMS off by default).  
**Binary:** `dist/win-x64/tanit-drive.exe` (+ `tanit-cli drive` spawn helpers). Same roaming profile as the desktop app.  
**Mount mode:** WinFsp **disk** letter. One process per letter (mutex `Local\PolyMech_tanit-drive_mutex_<L>`).  
**Tests:** `tanit-drive test basic` · `tanit-drive test accept` (live home vs `SERVER_URL`) · `tanit-drive test-cms`.  
**Next:** Explorer timestamps (`SetBasicInfo` / touch); Failed/Conflict recovery UI; durable OpLedger; WinFsp conformance suite (`winfsp/tst` against a fixture letter).  
**Verdict:** Catalog-driven facade holds. Commit identity remains **size + mtime** (check-then-upload on CMS; phone `if_size`+`if_mtime`).  
**Reads with:** `pm-pics/server/docs/fuse-server.md`, `packages/server.cpp/docs/tanit-mesh.md`, this package’s `README.md` / `docs/sync.md`, WinFsp MEMFS + rclone VFS cache.  
**Review packet:** §16. Keeping the older file, `--delete` / `--max-delete`, and overlapping local roots landed on 2026-12-11. Still open: folders that are not local, mandatory content hashes, and splitting `copy.cpp`. `docs/todos.md` lists the same items.

Places and `cp` are discrete operations. Explorer expects **stateful handles**, random access, and reliable write completion. WinFsp is the Windows face; Tanit owns the storage semantics.

```text
Explorer · Office · VLC · CLI
        │
     WinFsp          (Windows adapter — optional)
        │
  Tanit Drive facade   packages/vfs.cpp/drive/
    namespace · mounts · handles · sessions
    read cache · write staging · journal · notifications
        │
  pm::vfs::Runtime
        ├── node backend      vfs://phone-<id>/…   (Range windows)
        └── cms-drive backend vfs://home|…         (Range windows; home writable)
```

No SMB, WebDAV, or second pairing system. Dial, pins, and tokens stay in `packages/server.cpp` / CMS client. WinFsp types stay out of `pm-vfs-lib` headers.

---

## 1. Product

| User asks | Drive shows |
|---|---|
| Shared phone folders | **Own letter** (`--phone phone-<id>`). Folder **labels** at the letter root (`Downloads`, `DCIM`, …). No `Devices\` wrapper, no phone id in the path. |
| CMS home | **Own letter** (`--cms home` or `--cms`). Files at the letter root. Writable. |
| Other CMS mounts | Own letter (`--cms software`, …). At the letter root, **read-only**. Bare `vfs.json` names are not auto-published; explicit `--cms <name>` publishes that one row when the server has it. Shared rows (`shared` / `access: read`) stay read-only offers. |
| Several at once | Several letters / processes. Phone on `T:`, home on `V:`, etc. |

Catalog-driven bindings (no hardcoded `Devices` / `Cloud` as resolver primitives). Live `audio` / `video` mounts stay out (`kind: folder` only). Places cache `offline:true` does **not** brick the letter — list/read try the peer live.

### Volume layout

**Phone letter** (one peer, folders at root):

```text
T:\
  Downloads\
  DCIM\
  Pictures\
  …
```

**CMS letter** (one mount at root):

```text
V:\
  <home files>
```

**Multi-root catalog** (default when phones + CMS share a letter — Settings / unfiltered catalog) still uses presentation paths `Devices/…`, `Cloud/…`, `Computers/…`. Prefer one mount type per letter for Explorer.

| Binding | URI prefix |
|---|---|
| Phone folder at root (`Downloads`) | `vfs://phone-<id>/<mount-name>` (name may be a hash; label is the Explorer name) |
| CMS at root | `vfs://home` or `vfs://<name>` |
| Legacy by-device path | `Devices/phone-<id>/<mount>` → same URI |

Mount roots are immutable through filesystem ops. Overlapping binding paths are rejected.

### CLI

```text
tanit-drive info                         # phone id, name, folder labels + mount line
tanit-drive mount -l T --phone phone-<id>
tanit-drive mount -l T --phone phone-<id> --mount downloads
tanit-drive mount -l V --cms home
tanit-drive mount -l W --cms software
tanit-drive status                       # running letters + kind/mount
tanit-drive stop -l V                    # one letter; omit -l to stop all
tanit-drive test basic | accept | test-cms
```

Server base and bearer match `tanit-cli service files` (login document, then env, then default host). Do not print tokens.

### Product policy

- Read-only drive access may follow existing pairing entitlements (opt-in which peers/folders appear).
- Writable drive, persistent cache, and auto-mount are optional / Pro-shaped later.
- Agent consent does **not** govern Explorer. Any app under the Windows user can use the letter. Mount selection is the consent surface.

---

## 2. Package layout

Portable drive layer is an **optional** build target. Ordinary VFS consumers do not link it.

```text
packages/vfs.cpp/
  include/pm/vfs/          runtime, backend, capabilities (existing)
  drive/                   NEW optional
    namespace.cpp
    mount_registry.cpp
    session.cpp
    handles.cpp
    read_cache.cpp
    write_cache.cpp
    journal.cpp
    notifications.cpp
    name_map.cpp

packages/server.cpp/       node dial backend (existing register_vfs_backend)

src/vfs/drive/             Tanit Windows host only
  winfsp_host.cpp          mount lifecycle + WinFsp callbacks
  winfsp_status.cpp        DriveStatus → NTSTATUS
  drive_runtime.cpp        Runtime / PeerBook / phone cache refresh
  cms_drive.cpp            CMS Runtime backend (FEATURE_FUSE_DRIVE_CMS)
  drive_main.cpp           tanit-drive.exe CLI
  drive_letters.hpp        letter pick + instance / letter records
  drive_lifecycle.hpp      per-letter mutex + stop event
```

| Layer | Owns | Does not own |
|---|---|---|
| `tanit-drive.exe` | Letter lifecycle, NTSTATUS map, WinFsp dispatcher, CMS HTTP client | Pairing UI |
| `pm::vfs::drive` | Namespace, handles, sessions, caches, journal, catalog | HTTP, tokens |
| `Runtime` | Backend dispatch | WinFsp / FUSE |
| Node / cms-drive backends | Dialed `/v1/vfs` and CMS `/api/vfs/*` | Drive letters |

Prefer a **per-user helper** under the tray, not a system-wide service:

```text
Tanit tray
  └── tanit-drive.exe
        ├── current Windows user + Tanit profile
        ├── existing credentials
        ├── WinFsp dispatcher
        └── local authenticated IPC
```

Survives closing the main window; ends on logout.

**Mount mode (locked for P0/P1):** WinFsp **disk** letter (`FSP_FSCTL_DISK_DEVICE_NAME` → `T:`). Network filesystem mode (`FSP_FSCTL_NET_DEVICE_NAME`, UNC Prefix) is deferred — do not block RO polish or writable staging on it.

### Licensing (product blocker)

WinFsp is GPLv3 with a FLOSS exception; commercial use needs a commercial license if Tanit Desktop cannot comply. Optional / dynamic link does **not** automatically clear this. The standalone installer ships the unmodified MSI (§15). Verify the commercial terms before that ships.

---

## 3. File handles and sessions

A WinFsp callback must not re-resolve the whole URI on every Read. Distinguish **open file objects** from **handles**.

```text
struct DriveFileHandle {
    HandleId id;
    string mount_id;               // stable catalog binding id (survives path renames)
    VfsUri uri;
    ObjectIdentity object;
    ObjectVersion opened_version;   // recorded at open / first stage
    uint64_t authorization_epoch;
    uint64_t connection_generation;
    AccessMask access;
    shared_ptr<ReadSession> reader;
    shared_ptr<WriteSession> writer;
};
```

Namespace is a generic catalog of bindings `{id, path, uri_prefix}` with longest whole-component
prefix resolve and synthetic intermediate directories. Presentation layouts (by device / purpose /
location) are presets that emit bindings — Places remains the source of truth (`drive_path`,
`expose_in_drive`, `mount_id`). Overlapping binding paths are rejected.

Multiple apps may open the same path; within one mounted instance they share staged state subject to Windows sharing rules. Do not claim multi-client Office locking across two Tanit machines unless the backend provides it.

### WinFsp callbacks

Section “list/stat/read/write” alone is insufficient. Native surface includes lifecycle, metadata, security, resize, overwrite, flush.

| Callback | Role |
|---|---|
| `GetVolumeInfo` | Synthetic / aggregated volume info (see §10) |
| `GetSecurityByName` | Local SD + mount permissions |
| `Open` | Resolve, authorize, allocate handle |
| `Create` | Exclusive create or staged new file |
| `Overwrite` | Truncate / replace |
| `Cleanup` | Delete-pending, release |
| `Close` | Drop handle resources (**not** the place to report upload failure) |
| `GetFileInfo` | Metadata from handle |
| `ReadDirectory` | Enum + continuation |
| `Read` / `Write` | Offset-based |
| `Flush` | Durability / commit (see §4) |
| `SetFileSize` | Truncate / extend |
| `SetBasicInfo` | Timestamps / attrs the backend supports |
| `SetDelete` / `CanDelete` | Validate delete |
| `Rename` | Same-mount only; optional replace |
| `GetSecurity` | Synthetic Windows SD |

**P0:** read-related subset; all mutations → `STATUS_ACCESS_DENIED` / `STATUS_MEDIA_WRITE_PROTECTED` as appropriate.  
**P1:** full writable set above for mounts that meet the capability profile.

Centralize **NTSTATUS** mapping (not POSIX errno):

| Condition | NTSTATUS |
|---|---|
| Missing file | `STATUS_OBJECT_NAME_NOT_FOUND` |
| Missing parent | `STATUS_OBJECT_PATH_NOT_FOUND` |
| Denied / RO write | `STATUS_ACCESS_DENIED` |
| Peer unreachable | `STATUS_NETWORK_UNREACHABLE` (never `STATUS_DEVICE_NOT_CONNECTED` — that tears the letter down) |
| Timeout | `STATUS_IO_TIMEOUT` |
| Exists | `STATUS_OBJECT_NAME_COLLISION` |
| Dir not empty | `STATUS_DIRECTORY_NOT_EMPTY` |
| Cross-mount rename | `STATUS_NOT_SAME_DEVICE` |
| Sharing | `STATUS_SHARING_VIOLATION` |
| Full | `STATUS_DISK_FULL` |
| Unsupported | `STATUS_NOT_SUPPORTED` |
| Too large | `STATUS_FILE_TOO_LARGE` |
| Cancelled | `STATUS_CANCELLED` |

Network failure must never look like EOF, empty directory, or “not found.” HTTP 401 is peer auth failure vs CMS session expiry — different recovery.

---

## 4. Writes — local sparse staging (P1)

Direct streaming `/v1/vfs/write` cannot represent random Office-style writes:

```text
Write(0, 4096) → Write(65536, 8192) → Write(4096, 4096) → SetFileSize(100000) → Flush → Close
```

Remote temp + rename does **not** fix unknown Content-Length or out-of-order offsets.

| Strategy | Sequential copy | Random / Office | Protocol change | Local disk |
|---|---|---|---|---|
| Direct streaming | Excellent | Poor | None | Minimal |
| **Local sparse staging** | Good | Excellent | Minimal (conditional commit) | Required |
| Remote random access | Good | Excellent | Large | Minimal |

**Choose local staging for P1.** Optimize sequential uploads later (P3).

For existing files, unmodified regions are fetched from the **opened version** as needed. Sparse holes are not silently zero-filled unless the app truncated.

### Write states

`Cleanup` / `Close` cannot reliably return “upload failed.” Track durable state:

| State | Meaning |
|---|---|
| Dirty | Local bytes changed |
| Staged | Safe on local disk |
| Uploading | Remote transfer in progress |
| Committed | Backend confirmed replace |
| Conflict | Remote version changed |
| Blocked | Grant revoked / session expired |
| Failed | Transfer or commit failed |

Successful **Flush** in sync-remote mode means backend commit confirmed, not “queued.” Apps that never Flush still need a durable journal + tray surface for outstanding / failed uploads. **Never silently discard acknowledged writes.**

### Staging paths

```text
config_dir/vfs/drive/
  cache/read/
  cache/write/
  journal/pending/
  mounts.json
```

Pending drive writes survive app exit and reboot. Eviction must never delete dirty or uncommitted data.

### Conditional commit

At open / first stage, record `OpenedVersion`. Commit with expected version in the **same** request (not a separate preflight).

**P1.0 policy (locked):** mesh `if_size` + `if_mtime` is the opened version (`CommitGuard` / `MustMatchVersion` on `write_stream`). Known weak vs sync clocks — **not** a content id. Overwrite only when the backend advertises conditional replace; otherwise keep the mount RO for overwrite (create-only where supported). Stronger ids are a later upgrade, not a P1.0 blocker.

```text
struct CommitOptions {
    OpenedVersion expected; // P1.0: size + mtime
    bool create_only;
    bool replace;
    OperationId operation_id;
};
```

Two-way sync + Drive on the same path: if sync updates the remote while Word has a staged edit, commit must conflict, not clobber. Invalidate drive caches when local `cp` / sync / Places mutate the same URI (reuse observation infrastructure).

### Rename and cross-root (P1, not P2)

Office save often: write temp → delete original → rename temp. Without same-mount rename, writable P1 is incomplete.

| Op | Behavior |
|---|---|
| Copy phone ↔ local / CMS / other phone | Via ordinary Read/Write (or Tanit UI `cp`) |
| Rename inside same mount | Backend rename (replace if supported) |
| Rename across mounts | `STATUS_NOT_SAME_DEVICE` |
| Move across mounts | App may copy then delete |

**Never** enqueue `ops::Queue` from `Rename` and return success — Windows would believe the source already moved.

Required with writes: exclusive create, truncate/extend, rename (+ replace), temps, delete-on-close, read-after-write, timestamp updates, local sharing/locking.

---

## 5. Authorization and revocation

Per-mount access — **not** a volume-wide RO flag. CMS may be writable while a phone is RO.

```text
struct MountAccess {
    bool list, read, create, overwrite, remove, rename, set_metadata;
    uint64_t grant_epoch;
};
```

Effective rights = intersection of server grant, backend capabilities, and local drive policy. Enforce on **every** mutating op and on commit, not only at Open.

| Event | Behavior |
|---|---|
| Network lost | Keep namespace; fail remote I/O (`STATUS_NETWORK_UNREACHABLE`) |
| Grant → RO | Reject mutations; fail pending remote commits |
| Folder access off | Drop visibility; deny access |
| Pair revoked | Remove subtree; invalidate handles; cancel I/O; purge/quarantine caches |
| CMS session expired | Refresh if supported; else require login |
| Peer returns | Revalidate identity, grants, versions before reconnect |

Revocation invalidates authorization generations for open handles, in-flight requests, read/write caches, and kernel-visible paths. Document the hard limit: bytes already delivered to an app or resident in an unreclaimable mapping cannot be recalled. Configure WinFsp caching accordingly and test.

---

## 6. Backend capabilities

Do not derive everything from `can.write`. Writable mounts must meet a minimum profile; otherwise expose RO.

```text
struct BackendCapabilities {
    bool ranged_read, stable_object_id, versioned_read;
    bool create_exclusive, atomic_replace, conditional_replace;
    bool rename, rename_replace, remove, mkdir;
    bool set_mtime, set_creation_time;
    bool change_notifications, capacity_query;
    bool case_sensitive;
    uint64_t max_file_size;
};
```

**Shipped:** Phone and CMS `open_read` both use windowed HTTP Range (no full-file stage for ordinary Read). CMS overwrite is check-then-upload (`if_size`+`if_mtime` or exclusive create), not a server atomic CAS. Mesh node write requires `create=1` or `if_size`+`if_mtime`.

---

## 7. Reads and performance

Avoid one HTTP request per WinFsp `Read`. Coalesce, read-ahead, and bound concurrency.

| Parameter | Current default (disk letter) |
|---|---|
| Small-file Range | Whole object when size ≤ 2 MiB (phone + CMS) |
| Adaptive Range | 256 KiB first window → 4 MiB once sequential |
| Sticky OpenedRead streams | Up to 32 / ~128 MiB budget; TTL ~90 s |
| Concurrent ops / peer | 4 (`PeerGate`) |
| Phone TransferGate | 8 in-flight / 8 waiters / 2 s admit |
| Session directory list TTL | 10 s freshness + 120 s idle (indexed by_name; not sliding) |
| WinFsp FileInfo / DirInfoTimeout | 60 s |
| Dispatcher threads | `hardware_concurrency` clamped 4..8 |
| Connect timeout | 5 s |
| Range idle timeout | 30 s |
| Concurrent uploads / peer | 1–2 (P1) |
| Optional disk read cache | deferred (P3) |

**Phone:** `StreamingNodeRead` + `phone::read_range` → `/v1/vfs/read` with Range.  
**CMS:** `StreamingCmsRead` + `pm::cms::read_vfs_range` → `/api/vfs/get/…` with Range (206). Full-file `materialize` remains for callers that need a path.

Cache keys: mount id + object id + version + auth scope. Do not mix blocks from different remote versions. Coalesce duplicate in-flight reads. Bound queues. Do not hold global registry locks across network I/O.

**Explorer amplification:** thumbnail, AV, indexer, `.git` / `HEAD` probes. Enumerating a phone letter root is local (catalog). Entering a folder dials that mount only. Catalog apply → `FspFileSystemNotify*` (removed / added / modified) for Places / CMS / devices stamp changes.

---

## 8. Names and Windows compatibility

Windows is case-insensitive; remotes may not be. Reserved names (`CON`), trailing `.` / space, `:`, `\`, and collisions need a **reversible** name map — not blind `_` substitution.

- Segment-by-segment encoding; one decode pass per layer; reject traversal.
- Validate UTF-8 ↔ UTF-16.
- Deterministic collision suffixes.
- Correct case-only rename behavior when the backend allows it.
- Server jail remains authoritative (including symlink escapes).

---

## 9. Capacity

No truthful single free-space for phones + PCs + CMS quotas when nothing answers. Prefer **real** per-mount capacity:

- Local / fixture binds → commons `disk_info`
- Phone Places → `GET /v1/vfs/disk` (same route Android already uses against the desktop)
- Aggregate by unique peer+volume root (sum); Explorer `GetVolumeInfo` caches ~30 s
- Fallback **synthetic 1 TiB** only when no mount reports capacity

Enforce real backend limits on write (`STATUS_DISK_FULL` / `STATUS_FILE_TOO_LARGE`). Settings Devices shows the same aggregate (+ per-mount rows in the RPC payload).

---

## 10. Out of scope (v1)

Cloud Files / ProjFS, SMB export, WebDAV, MTP on this letter, live media mounts, Android FUSE host, dial/pairing inside `vfs.cpp`, async rename-via-queue, multi-machine Office locking claims, **WinFsp network filesystem / UNC Prefix** (stay on disk letter).

---

## 11. Roadmap

### P0 — read-only filesystem

Prove architecture without remote mutation risk.

- [x] Optional `drive/` lib + `tanit-drive.exe` gated by `FEATURE_FUSE_DRIVE`
- [x] Namespace: catalog bindings `{id,path,uri_prefix}`; longest-prefix resolve; synthetic dirs; default by-device preset
- [x] Mount registry local; no peer dial on root enumerate
- [x] Open handles (P0); mutations denied; offline → not connected; revoke invalidates handles
- [x] `tanit-drive test basic` + `npm run test:fuse:basic`
- [x] `tanit-drive driver status` probes WinFsp without linking it (UIA ensure later, same pattern as `cert-ui-driver` / Store MSIX)
- [x] `DriveContent` + `LocalTreeContent` list/read under mounts (fixture stand-in for Runtime)
- [x] Profile catalog: CMS offers (`home` + shared) from `vfs/drive/cms-mounts.json` + Places `phone-mounts-cache.json` + desktop peers; malformed JSON fails the load
- [x] CLI `catalog` / `ls` / `read` / `info` / `mount --cms` / `mount --phone` + `--fixture-bind`
- [x] `RuntimeDriveContent` + `OverlayContent` (fixture overlay wins over Runtime)
- [x] Node (phone) Runtime backend with PeerBook hooks; `--no-runtime` for fixture-only
- [x] CMS Runtime backend (`cms_drive.cpp`) when `FEATURE_FUSE_DRIVE_CMS` is on. Login document + `SERVER_URL` / tokens. Separate letter per CMS mount; home writable; explicit non-home names read-only. Store presets leave CMS flag off.
- [x] WinFsp read-only callbacks + `tanit-drive mount --letter T` (Ctrl+C / `tanit-drive stop`)
- [x] NTSTATUS map (`winfsp_status`) for P0 statuses
- [x] `test:fuse:letter` closed harness — default `--fixture` local tree; live phone via `TANIT_FUSE_FIXTURE=0`
- [x] Path language matches `tanit-cli node ls` (`phone-…/mount`, `vfs://phone-…/mount`, `Devices/…`)
- [x] Mount selector: `tanit-drive mount phone-…/downloads` / `--peer` / `--mount` filters Places shares on the letter
- [x] Per-letter mutex + stop event; phone + home letters concurrent; `tanit-drive stop [-l]`; Settings Devices can start phone + home on two letters
- [x] Phone letter: folders at root by label; `tanit-drive info` lists phone id
- [x] CMS letter: volume-root mount; mkdir / rename / delete / conditional write; range `open_read`
- [x] Accept suite: `tanit-drive test accept` (copy/rename/delete/mkdir/range against local or pinned server)
- [x] Session-owned dir list cache (10s freshness / 120s idle, indexed by_name) + auth on `open_cached` / list snapshots
- [x] Cold-path GSbyN: parent re-list then remote stat (never invent NOT_FOUND)
- [x] WinFsp fine op guard (dispatcher ≥2 threads); Session/PeerGate/stream mutexes — no volume-wide I/O lock
- [x] **StartDispatcher before SetMountPoint** (WinFsp RejectIrpPriorToTransact0 / Explorer hang)
- [x] `--fixture <dir>` local Devices\phone-fixture\pictures (no phone) for letter smoke
- [x] Handle-based `read_handle` / directory snapshots (no second remote list)
- [x] Per-peer Runtime gate (4 concurrent) + phone range-read 30s / connect 5s bounds
- [x] Sticky OpenedRead stream cache (4 MiB Range windows) — no re-stat per WinFsp chunk
- [x] StreamCache own mutex + TTL/byte budget; invalidate on catalog/auth
- [x] Adaptive phone Range: whole-file ≤2 MiB; else 256 KiB → 4 MiB sequential
- [x] `ContentReadHints` / `known_size` skip phone re-stat on open_read
- [x] Partial read errors propagated; zero-length read is empty Ok
- [x] Metadata validity (`size_known` / mtime) across Content → Session → WinFsp
- [x] Fixture/Runtime mutually exclusive; LocalTree weakly_canonical jail
- [x] Write: Content-Length required; incomplete if_size/if_mtime → 400; mtime in CommitGuard
- [x] Search via Store jail; remote regex disabled; time/byte budgets
- [x] TransferGate: 8/8/2000 for media; max_waiting=0 still means no queue
- [x] WinFsp FileInfo/DirInfoTimeout 60s (Explorer image-folder revalidation)
- [x] Per-mount catalog apply (preserve grant epochs; invalidate only changes)
- [x] Dir enum snapshot with one-shot UTF-16 convert/sort per open directory
- [x] Owner-SID volume SD (user + SYSTEM + admins); not Everyone
- [x] Shared `install_peer_book_for_config_dir` (desktop + drive)
- [x] `Runtime` shared ownership via `RuntimeDriveContent`
- [x] Catalog stamp watches phone + CMS + devices JSON; notify queue (REMOVED/ADDED/MODIFIED); failed load does not publish
- [x] Dir snapshot fingerprint (not entry count); ReadDirectory `upper_bound` continuation
- [x] WinFsp `UmFileContextIsUserContext2` (handle id, no per-open heap object)
- [x] GSbyN: list-cache first; cold miss → parent re-list then remote stat (never invent NOT_FOUND)
- [x] Disk letter mount mode locked; network FS deferred
- [x] Mesh + CMS Range/`open_read` (see §14)

#### Host notes (`winfsp_host` — disk only)

Shipped invariants:

- `FSP_FSCTL_DISK_DEVICE_NAME`; `ReadOnlyVolume` only when no mount is writable; else per-mount `MountAccess`
- Unreachable → `STATUS_NETWORK_UNREACHABLE` (never `STATUS_DEVICE_NOT_CONNECTED`)
- Places `offline:true` ignored on catalog load — live I/O decides
- AllocationSize ≠ EOF; Cleanup logs commit/delete failures and keeps stages
- Rename uses destination parent spelling + requested leaf
- Create `FILE_DIRECTORY_FILE` → Session `create_directory` (CMS + local)
- PeerGate 4 + sticky streams + whole-file Range ≤2 MiB (phone + CMS)
- Per-letter mutex + stop (`Local\\PolyMech_tanit-drive_*_<L>`)

Deferred: WinFsp net device / UNC, name map (§8), timestamp touch, recovery panel.

### P1 — safe writable filesystem

Commit policy locked (§4). Fixture + **CMS home** writable. Phone catalog mounts stay RO until Places `can` includes write and Session leftovers are closed.

- [x] Local sparse write staging + journal layout APIs (`write_stage.hpp`; under `config_dir/vfs/drive/`)
- [x] Write state machine through LocalTree + RuntimeDriveContent + Session + WinFsp; tray UI still pending
- [x] Conditional commit: size+mtime (P1.0); phone match_dest; CMS check-then-upload + path mismatch reject
- [x] Exclusive create, overwrite, truncate/extend, delete (+ delete-on-close Cleanup); CMS mkdir
- [x] Same-mount rename on fixture / phone / CMS; cross-mount → `NotSameDevice`
- [ ] `Computers\<peer>\…` live mounts
- [x] Per-mount `MountAccess`; CMS home grants create/overwrite/remove/rename
- [x] Read-after-write from stage; local sharing rules still pending
- [x] `scan_write_issues` journal surface for Failed/Conflict (tray UI later)
- [ ] Invalidate on local sync/`cp` observations
- [ ] Tests: Excel/Word save cycle; >100 MiB random write; grant narrow with open handle; sync conflict

#### Session hardening (2026-12-08 review) — landed

- [x] Separate `create` vs `overwrite` grants (`HandleWriteKind`, pending-create lease; `create_file` always exclusive)
- [x] Handle mutations bound to captured URI + authorization epoch (no path re-resolve on write/set_size/flush)
- [x] Mount leases + revalidate before publishing list/read results; monotonic grant epochs (no ABA reset to 1)
- [x] Indexed directory cache (`by_name`); `fetched_at` vs `last_access` (10 s freshness / 120 s idle)
- [x] Shared immutable directory snapshots (`SessionListResult::snapshot`); `lookup_child` Found / ConfirmedMissing / CacheMiss / Expired
- [x] Per-path cache invalidation (not wipe-all on every mutate); rename rewrites descendant handle paths
- [x] Missing content backend → not an empty successful listing; EOF sets `eof` on handle reads

#### Namespace hardening (2026-12-08 review) — landed

- [x] Resolve uses registered `MountEntry::uri_prefix` via `join_uri_prefix` (not reconstructed from path spelling)
- [x] Case-insensitive facet / peer / mount match (`find_ci`); canonical registry spelling on `ResolvedPath`
- [x] Idempotent normalize: collapse segments → shorthand rewrite → collapse again; facet names canonicalized
- [x] Reject `..`, embedded NUL, controls, `:` in components; reject `T:foo` (relative drive path)
- [x] `NodeKind` (SyntheticDirectory / MountRoot / MountedContent); Session denies mutate of mount roots
- [x] Mount selector exact `Devices` equality (not prefix); nonempty `phone-<id>` authority
- [x] `normalize_filesystem_path` (no `vfs://` / `phone-…` rewrite) for adapter hot paths

#### Namespace leftovers

- [x] WinFsp callbacks call `normalize_filesystem_path` (keep CLI shorthand out of Explorer path)
- [x] Windows Unicode case folding (`CompareStringOrdinal`) for filenames (ASCII ids use `media::strutil::ascii_fold`)
- [ ] Case-collision policy on case-sensitive backends (reject vs stable aliases / name map §8)
- [ ] Single encoding boundary for `%` `#` `?` / non-ASCII in `vfs://` ↔ HTTP (round-trip tests)
- [ ] DOS device names (`CON`/`NUL`/…) hide or reversible escape in Windows adapter only
- [ ] Trailing spaces/dots and literal `\` in remote names — reversible mapping policy
- [ ] `ResolvedPath` holds immutable mount binding / catalog generation (not just id + epoch copy)
- [ ] Server Store containment independent of client normalize (security boundary)

#### MountRegistry hardening (2026-12-08 review) — landed

- [x] `Namespace` uses `find_ci` + registered `uri_prefix` (review paste was stale)
- [x] `reconcile()` validates catalog under one lock: exact duplicates + case-colliding names rejected; previous kept
- [x] Registry owns monotonic local grant epochs (`alloc_epoch` / `bump_access`); no external epoch regression
- [x] `Session::apply_catalog` delegates to `reconcile` then invalidates handles/caches only on success
- [x] `upsert(folder_kind=false)` erases; peer_ids ASCII-fold dedupe; peer facet lists reflect offline mounts
- [x] Shared ASCII helpers from `media::strutil` (`ascii_fold` / `equals_ascii_ci` / `starts_with_ascii_ci`)

#### MountRegistry leftovers

- [ ] Immutable `shared_ptr<const CatalogSnapshot>` publish for readers (optional; vector+mutex OK at current scale)
- [ ] Restrict raw `upsert`/`erase` to tests; production catalog only via `reconcile`
- [ ] Wire availability-only deltas to Session stream invalidation without full cache wipe
- [ ] Regression suite: remove/re-add without epoch ABA; concurrent reconcile; malformed catalog retains prior

#### Session / Store leftovers — keep phone writable off until done

**Safety**

- [x] Object-bound write sessions on the handle (`write_session` owns the stage; a second session conflicts)
- [x] Pass handle-held `OpenedVersion` through Session flush → content conditional commit
- [x] Reject stale in-flight results after catalog revoke (authorization epoch rechecked before publish)
- [x] Node `PUT /v1/vfs/write` requires `create=1` or `if_size`+`if_mtime` (in-process `Store::write` still uses `CommitCondition::Any`)
- [x] Directory enumeration: one snapshot per directory handle; a new Open lists again

**Speed**

- [x] Single-flight directory fetches (coalesce concurrent `list()` misses)
- [ ] WinFsp enum path consume Session shared snapshot without an extra vector copy
- [ ] Bound metadata cache memory (LRU / byte budget beyond idle TTL)
- [ ] Negative-lookup TTL distinct from full listing freshness (2–5 s)

**Robustness**

- [x] Cache consistency after writes: update/invalidate parent listing size+mtime (case-insensitive path key)
- [ ] Rename: object-identity rewrite for open streams/URIs (path-prefix rewrite is interim)
- [ ] Preserve backend error codes on `open` / `stat` (stop flattening most failures to `NotFound`)
- [ ] `stat` / cold open honor current list+read grants consistently
- [ ] Overflow-safe `offset + n` already gated; keep covered in tests
- [ ] Concurrent sync + Drive write conflict test (conditional commit must win)

### P2 — product integration

- [x] Mount selector (CLI peer/folder filter); Open as drive / Disconnect (tray later)
- [x] Occupied letter checks (`GetLogicalDrives`) in `tanit-drive`/`tanit-cli drive` + Settings Devices letter picker (`settingsDriveStatus` / `Start` / `Stop`)
- [x] Drive / phone free space via `disk_info` + phone `/v1/vfs/disk` (Settings meter + WinFsp `GetVolumeInfo`)
- [ ] Reconnect; dial-book watch; sleep/resume
- [x] Catalog change notifications → Explorer (`FspFileSystemNotify*`); file CRUD notify still P1
- [ ] Diagnostics, cache settings, failed-upload UI
- [ ] Standalone installer runs the pinned WinFsp MSI when the driver is missing (§15); clear “missing driver” diagnostic. Store does not.
- [ ] **Commercial WinFsp license decision recorded**
- [ ] Elevated apps / FUS smoke tests

### P3 — optimize and port

- [ ] Sequential write fast path (skip full sparse stage when pattern is append-only)
- [ ] Adaptive read-ahead; optional disk read cache
- [ ] libfuse adapter, same facade
- [ ] Local/SSH/FTP on letter only if explicitly opted in (default no)

---

## 12. Acceptance checklist

### Architecture

- [x] Separate letters for phone vs CMS; catalog-driven paths; no second auth system
- [x] App runs without WinFsp; Places/`cp` unchanged (`FEATURE_FUSE_DRIVE` optional)
- [x] `tanit-drive.exe` uses profile PeerBook + CMS login document

### Read-only (P0 ship)

- [x] Explorer browse + open (phone letter + CMS letter)
- [x] Unreachable ≠ empty tree (`STATUS_NETWORK_UNREACHABLE` on I/O)
- [x] Revoke/off removes access for new opens and invalidates handles (grant epoch)
- [x] Letter root enumerate is local (catalog); enter folder to dial
- [x] Network errors map to unreachable/timeout statuses, not EOF/not-found

### Writable (P1 ship)

- [x] CMS home: create / write / flush / rename / delete / mkdir (`test accept`)
- [ ] Office save (temp + rename + replace) polish + timestamps
- [ ] Random writes + Flush → durable Failed/Conflict **tray** surface
- [x] Crash mid-upload recovers from journal (stages retained; tray UI later)
- [ ] Concurrent sync update → conflict, not silent overwrite
- [ ] Grant narrow / revoke blocks commit and purges/quarantines affected cache
- [x] Cross-mount rename returns `STATUS_NOT_SAME_DEVICE`
- [x] Uncommitted dirty data kept on failed flush (logged)

### Product

- [x] Opt-in mount set (`--phone` / `--cms` / Settings two letters)
- [ ] WinFsp licensing cleared for the distribution model
- [x] Free space: real when mounts answer; synthetic 1 TiB fallback documented (§9 + Host notes)

---

## 13. References

| Project | Why |
|---|---|
| WinFsp passthrough | Callbacks, lifecycle, sharing |
| WinFsp MEMFS | Synthetic namespace + metadata |
| rclone VFS / VFS cache | Remote abstraction, staged writes, sparse cache, recovery |
| WinFsp SSHFS case study | Remote op mapping |
| WinFsp test suite | Compatibility automation |
| libfuse | Future Linux adapter |

---

## 14. Open code verifications

Session leftovers under §11 P1. CMS server contracts: `pm-pics/server/docs/fuse-server.md`.

- [ ] Node `PUT /v1/vfs/write` create-only + `if_size`/`if_mtime` atomicity under concurrent writers
- [x] **CMS backend** — 2026-12-11: exclusive create; conditional replace via size+mtime check-then-upload; mkdir; rename/move; path-rewrite reject; **not** atomic CAS / opaque version
- [x] **Range / `open_read` (phone)** — `StreamingNodeRead` + `phone::read_range` → `/v1/vfs/read` Range; 206 (or 200 when start=0); ≤2 MiB whole object; else 256 KiB → 4 MiB
- [x] **Range / `open_read` (CMS)** — `StreamingCmsRead` + `read_vfs_range` → `/api/vfs/get` Range; same window policy; accept `range_read`
- [ ] Observation hooks notifying the drive of local `cp`/sync mutations
- [ ] WinFsp commercial terms for Tanit’s license
- [x] Session → Store: create≠overwrite; wire requires create or if_size+if_mtime (node)
- [x] Single-flight `Session::list`
- [ ] Namespace / name-map round-trip suite on CI
- [ ] Explorer `SetBasicInfo` last-write → CMS/phone touch
- [ ] Failed-commit recovery panel
- [ ] Durable / exactly-once OpLedger (in-process peer+fingerprint exists in `pm-server-lib`; relink desktop node to ship)

## 15. Packaging

`tanit-drive.exe` stays a sidecar. The desktop app still runs with the letter missing. WinFsp’s user-mode DLL is not enough to mount: `FspFileSystemCreate` opens the disk device created by the kernel driver.

The driver on a current install is the side-by-side service `WinFsp+<stamp>` (this tree: `WinFsp+20261207T230324Z`), image path under `Program Files (x86)\WinFsp\SxS\...\winfsp-x64.sys`, demand-start. That `.sys` is signed by Microsoft Windows Hardware Compatibility Publisher. `winfsp-x64.dll` is a separate Authenticode signature (Navimatics). The MSI registers the service and `HKLM\Software\WOW6432Node\WinFsp\InstallDir`. Copying the signed DLL or `.sys` next to `tanit-drive.exe` does not.

`FspLoad` tries `LoadLibraryW(L"winfsp-x64.dll")` first (exe directory wins), then `InstallDir\bin\winfsp-x64.dll`. A private DLL would shadow the driver it does not match. The standalone installer ships the unmodified MSI and lets that MSI place the DLL the running driver expects. `mount` still refuses when `probe_winfsp()` does not find that install.

There is no aka.ms-style URL that always returns the current MSI under one name. Pin the GitHub release asset. **v2.2** is the latest stable (published 2026-11-19) and is the build already on this machine (`2.2.26323`, file version `2.2.26323.ada6de1`).

| | |
|---|---|
| Installer | https://github.com/winfsp/winfsp/releases/download/v2.2/winfsp-2.2.26323.msi |
| SHA256 | `36CE01F9EEDBBE6842B7FB4BEDC79D7D4F71983E8ACEB6877B46A07B331C7E19` |
| Release index | https://github.com/winfsp/winfsp/releases/latest |
| Download page | https://winfsp.dev/rel/ |
| winget (dev machines only) | `winget install WinFsp.WinFsp` |

The index URL moves when upstream tags a new release. The MSI URL and hash do not. Bump both together; do not track `releases/latest` from the installer.

### Standalone installer — same shape as the VC++ redist

`scripts/fetch-vc-redist.ps1` downloads `VC_redist.x64.exe` into `dist/installer/redist/`. NSIS (`dist/installer/installer.nsi` and the zip/viewer scripts) embeds it with `File /nonfatal` and runs it quiet before copying the app. WinFsp joins that redist directory as the unmodified MSI. Do not repackage the driver, and do not pass `ADDLOCAL=ALL` (that feature set is headers, import libs, and samples for a build machine).

```text
msiexec /i winfsp-2.2.26323.msi /qn /norestart
```

Run that only when the driver is absent (`probe_winfsp` / `tanit-drive driver status`). An existing WinFsp — including one installed for rclone or SSHFS — stays. Exit `0` and `3010` (success, reboot requested) are success. The fetch script and the NSIS `ExecWait` are not wired yet; this section is the contract for that change.

Build machines that compile `FEATURE_FUSE_DRIVE_WINFSP=1` still need the SDK (`inc/` + `lib/winfsp-x64.lib`). CMake looks at `-DWINFSP_DIR`, then `C:/Program Files (x86)/WinFsp`, then `C:/Program Files/WinFsp`. Developer install of the same MSI: `msiexec /i winfsp-2.2.26323.msi ADDLOCAL=ALL`. There is no `packages/WinFsp` tree. A checkout on a machine without that SDK still builds `tanit-drive` with mount compiled out.

### Store

The MSIX does not contain the MSI and does not install or modify kernel drivers. Mount stays disabled until some other install has registered WinFsp. Disclose that in Partner Center (policy 10.2.4, third-party driver dependencies):

> Tanit includes an optional filesystem sidecar, tanit-drive.exe, which mounts folders shared by paired devices. Mounting requires the WinFsp filesystem driver. The standalone Tanit installer runs the unmodified WinFsp MSI when that driver is missing. The Store package does not include or launch that MSI. The app runs normally without it.

| Component | Store MSIX | Standalone installer |
|---|---|---|
| Tanit Desktop, CLI, `tanit-drive.exe` | Yes | Yes |
| WinFsp MSI (unmodified, quiet, only if the driver is missing) | No | Yes |
| Loose `winfsp-x64.dll` / `winfsp-x64.sys` next to the exe | No | No |

Redistribution grant in the WinFsp license is the unmodified installer, plus linking the DLL under the FLOSS exception. Commercial terms for Tanit are still an open product decision (§2, §12). GPLv3 for `tanit-drive`, BSD-3-Clause for the shared VFS libraries. If Store certification rejects the sidecar, `FEATURE_FUSE_DRIVE` already keeps it out of that build.

---

## 16. Review packet — sync and copy, after the local two-way pass

Spec: `docs/sync.md`. Style target: `docs/cpp-style.md` (“Possible file organization”). Same list: `docs/todos.md`, “Not this slice”.

Green on the rebuilt CLI, 2026-12-11, after keeping the older file, the delete cap, and the shared-root lock. Re-run these before changing the items below.

| Command | What it holds |
|---|---|
| `npm run test:vfs-sync` | One-way if-newer, rules, `--verify`, and local `sync --two-way`: pair lock, one-sided copy, archive checkpoint, dry-run leaves the archive bytes, both-sides conflict keeps both files, a one-sided delete stays pending. `--conflict newer` keeps the older bytes in `report.sync-conflict-a-<UTC>.pdf` on the losing side and does not copy that file across. A second conflict does not overwrite the first name. Equal mtimes stay a conflict. `--delete` with `--max-delete 0` deletes nothing. A count inside the cap deletes the survivor, including an empty directory after its file. A count above the cap deletes nothing and still leaves the copies. The same folder, a nested folder, a junction, and an archive inside either folder are refused. A junction on one side is skipped. |
| `npm run test:vfs-concurrency` | `TANIT_VFS_SYNC_HOLD` is visible in `run-ipc list`. The reversed pair waits on the same `pair.lock`. A kill before copy leaves the destination alone. A file created after the scan is a conflict. Two disjoint pairs both copy. A kill before the archive flush does not copy the file again on restart. `sync A B` held after the scan blocks `sync A C` until the first releases; the second then copies. |

An absent path keeps `Observation`’s default kind, `Other`. Callers must read `Presence` before that kind. `src/client/ops/twoway.cpp` does this on the destination check. A review that treats default `Other` as a real file type will refuse every new file.

### Keeping the older file

`--conflict newer` is `TwoWayOptions::conflict_newer` on `run_two_way` (`src/client/ops/twoway.cpp`). `both_modified` in `src/client/ops/reconcile.cpp` sets `preserve_loser` when both sides are modified files, both mtimes are known, and the mtimes differ. The later mtime wins. Equal mtimes, a missing mtime, and delete-versus-modify stay conflicts and do not copy.

The loser is copied, create-only, onto the losing side before the winner replaces it. The name keeps the extension: `report.sync-conflict-a-20261203T223000Z.pdf`. If that name exists, a short counter is added. An existing conflict file is not overwritten. The reserved name is `config_dir/vfs/sync-pairs/<pair-id>/conflict.txt`. A later run of the same reservation, when that file is already present, copies the winner and does not write a second conflict file. A finished resolution removes the reservation. Later scans skip `*.sync-conflict-*` unless an include rule asks for them. `test:vfs-sync` covers the winner, the loser bytes, a second name, and equal mtimes.

A crash after the loser is preserved and before the winner is copied is the reservation path above. That crash is not in the suite.

### `--delete` / `--max-delete`

`sync --delete` sets `TwoWayOptions::allow_delete`. `--max-delete N` is the cap (default 0). `sync` without `--two-way` rejects `--delete`. The planner emits `DeleteA` / `DeleteB` only when `allow_delete` is set. If the planned count is above the cap, every delete becomes pending and the copies in that plan still run. `apply_delete_cap` in `reconcile.cpp` remains the planner self-test (`tanit-cli test core reconcile`).

A local delete runs only when a fresh stat still matches the scanned observation, the other side is still absent, and a directory is empty. Directory entries are removed after their children. The pair archive forgets the path after the unlink. A remote root leaves the delete pending. One-sided delete with no `--delete` is unchanged: the survivor stays, the empty side stays empty. `test:vfs-sync` covers cap 0, one delete inside the cap, two deletes above a cap of 1, and a directory removed after its file.

### Folders that are not local

`prepare_root` accepts a local directory and a `vfs://` directory. SSH, FTP, MTP, and `archive:` return `two-way sync of this location is not available yet`. Two `vfs://` paths on the same mount are refused when one contains the other. Two different `vfs://` mounts are not refused there, and no suite copies between them. `docs/sync.md` leaves remote folders out of this slice.

Drive and sync on one URI stay separate open items: “Invalidate on local sync/`cp` observations” and “Concurrent sync + Drive write conflict test” in §11.

### Two pairs that share a root

`pair.lock` is one OS lock per pair id (`src/client/ops/pair_archive.cpp`, `config_dir/vfs/sync-pairs/<pair-id>/pair.lock`). `sync A B` and `sync B A` share it. `test:vfs-concurrency` holds that, and it holds that two disjoint pairs both copy.

Local roots are also locked for the whole run, in sorted canonical order, before `pair.lock`. The lock files are `config_dir/vfs/sync-roots/<hash>/root.lock`, with the canonical path in `path.txt`. A live lock whose path is the same folder, or inside it, blocks the new run. A lock whose owner has exited is ignored. Remote roots are not locked. `test:vfs-concurrency` holds `sync A B` after the scan and checks that `sync A C` does not scan until the first releases.

### Mandatory content hashes

A hash of every file is out of scope (`docs/sync.md`, “Out of scope”). `--verify` is the opt-in byte compare. `test:vfs-sync` covers it on a one-way copy. Remote success is backend success plus the size check when the size is known.

Both sides changed, same size and mtime, different bytes: with `--verify`, `reconcile` asks for a byte compare and does not record agreement; without it, the result is a conflict. The planner self-test names both. A content change that leaves size and mtime untouched stays invisible until some other check reads the bytes. Do not add a mandatory content id to the pair archive or to the drive commit (drive commit stays size + mtime, §4).

### Splitting `copy.cpp`

Target layout, `docs/cpp-style.md`:

```text
transfer/plan.cpp  copy.cpp  move.cpp  commit.cpp  verify.cpp
queue/queue.cpp    worker.cpp  conflict.cpp
sync/reconcile.cpp state.cpp   journal.cpp
```

Landed: the ops API returns `Result`, stats return `FileObservation`, exclusive temps are `TempFile`. The long paths in `src/client/ops/copy.cpp` still accumulate an `Attempt` and finish into `Result` (`copy_local_resume`, `deliver_local_to_vfs`, `dest_stat`). Split along that layout. Do not add a second backend registry or a new interface per call site.
