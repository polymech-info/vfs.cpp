# VFS copy, sync, and journal

Remaining work after the one-way `tanit-cli sync` slice. The journal is the binary log in `packages/commons.cpp/src/fs` (`config_dir/vfs/sync/<id>/journal.bin` and `vfs/op/`). Do not switch it to JSONL, SQLite, or a checksum of every file.

Shipped and covered by `npm run test:vfs-sync`: if-newer sync, rules, exclusive temps, size check, `--verify`, links not followed, copy-into-child, a junction that points back at the source, empty destination, reget prefix mismatch, filtered delete, pause/resume task folders, torn journal tail, damaged middle record, compaction, coalesced pending puts, and the two-way decision table (`tanit-cli test core reconcile`).

## Release

- [ ] Tanit VFS create-only on the server. The client checks twice, then uploads. Two writers can still replace the same path. `write_stream` needs a create that fails when the path exists.
- [x] Hold the exclusive temp handle until the local bytes are written. Staging still closes that handle so SSH, FTP, and VFS can open the path.
- [x] RAII for staging files. A `TempFile` removes the path unless the commit keeps it.
- [ ] Cancel a CMS upload while the body is in flight. Cancel is checked only before `upload_vfs_file`.
- [ ] Reget through a temp. Append already does. Reget still extends the destination before a failure or cancel.

## Protocols

Create-only is atomic for local files. Everywhere else it is a stat, then a write.

- [ ] SFTP exclusive create where the server allows it. Document the servers that only overwrite.
- [ ] FTP: document best-effort. Do not pretend `STOR` is create-only.
- [ ] MTP: pass the create policy into the adapter. Registration of `g_mtp` is still unsynchronized.
- [ ] Archives: one writer at a time, and a real conflict when the entry exists.
- [ ] Phone downloads still start at byte 0. Server `write_stream` is atomic. Range resume is separate.
- [ ] Remote same-file checks fold slashes only. They do not treat two URLs for the same endpoint as one path.

## Queue

- [ ] `wait_batch` waits forever for an unknown batch id.
- [ ] `m_jobs` is unbounded.
- [ ] Cap is global (4). Per endpoint is still open: SSH 2, MTP 1, archive 1.
- [ ] Pause is not checked inside the transfer callback, only at file boundaries.
- [ ] A dry run is not the plan the real run executes. Plan once and hand that plan to the queue.
- [ ] `source_done` is a linear scan of every finished path.
- [ ] Put the sync task id in the JSON report.
- [ ] Variable expansion uses the request cwd. `absolute()` still uses the process cwd.
- [ ] `suggest_rename` can stat hundreds of times. `filter_choice` reparses ignore files per entry.

## Journal

- [ ] Record a durable intent before a delete that would propagate to the other side. The intent stores the expected observation. Recovery retries only when a fresh stat still matches. Ordinary copies do not need this.
- [ ] Do not infer deletions from a scan that did not finish.
- [ ] Fault-injection tests: short write, torn tail, bad frame in the middle, flush failure that must not duplicate a committed record, coalesce that stops at `begin` / `complete` / `abort`.
- [ ] Android does not call `vfs::ops::Queue` yet. The journal source is on the agent list so the library is there when a phone task uses it.

## Drive letter — write stage, listings, phone client

Integrity pass landed 2026-03-11 (WriteStage schema v2, CMS listing strictness, mount-cache, phone route/transfer). Freeze features until soak; re-review the files below after the test checklist.

### Landed (needs soak + re-review)

- [x] WriteStage journal schema v2: `operation_id`, `session_id`, `authorization_epoch`, `create_only`, `expected_exists`, `CommitUnknown`.
- [x] Atomic journal publish (temp + rename); nlohmann JSON; stage path derived from op id under `cache_write` only.
- [x] Unique commit temps (`.<op>.tanit-commit`); no fixed `.tanit-commit` clobber; create-only via no-replace where available.
- [x] Interrupted `Uploading` → `CommitUnknown` (not auto-Staged). Op id sent as `X-Tanit-Op` on phone PUT.
- [x] Journal checkpoint every 16 MiB / explicit `checkpoint()` — not every write callback.
- [x] CMS listing: size/mtime as `optional`; `normalize_vfs_listing_strict`; no cross-dir basename fallback.
- [x] Mount cache: empty authorized catalog is success; no rewrite on transport failure; refused vs unreachable.
- [x] Phone: download to stage then publish (existing dest untouched on fail); Content-Range + body length checks.
- [x] Route discovery: cancel + deadline, negative cache, generation-aware publish; no sync LAN probe on working Tailscale route.

### Still open

- [ ] Persistent staging file handle for the write session (open once; positioned writes).
- [ ] Per-stage interprocess ownership lock (multi letter / multi process recovery).
- [ ] Stage on destination filesystem when safe (skip full `commit_replace` copy).
- [ ] Native durability: distinguish accepted writes from durable checkpoints (`FlushFileBuffers` / `fsync` policy).
- [ ] Conditional local replace is still TOCTOU vs external writers — document + serialize cooperating writers.
- [ ] CMS/server CAS for true conditional commits on home mounts (client still double-checks).
- [ ] Per-peer mount catalog files (`lan/mounts/<peer>.json`) to stop RMW races across sidecars.
- [ ] Background LAN preference worker (request path must stay on the working route).
- [ ] HTTP connection pool verification (`pm::commons::net`) — measure TLS handshakes per 1k metadata GETs.
- [ ] Split `phone_vfs_client.hpp` into protocol / PeerConnection / EndpointPool.
- [ ] Drive letter thumbnail policy (Shell/FileViewer treat `T:\` as local FS — amplify freezes).
- [ ] Wire `normalize_vfs_listing_strict` into sync / conditional-write callers (display path stays permissive).

### Test — before calling this done

Run under a real WinFsp letter + paired phone where noted. Prefer fault injection over happy path only.

**P0 data integrity**

- [ ] Crash immediately after destination commit (journal still Uploading / CommitUnknown; reconcile does not double-apply).
- [ ] Crash mid-journal serialization (previous journal remains readable).
- [ ] Recover create-only op with epoch + create_only intact; revoked grant blocks recovered write.
- [ ] Existing destination survives failed / cancelled phone download.
- [ ] Two simultaneous commits to the same local fixture path (second → Conflict / no silent overwrite).
- [ ] Existing empty file disappears before commit → Conflict (`expected_exists`).
- [ ] Malformed CMS/phone listing never becomes a successful empty scan used for delete/sync.
- [ ] Wrong Content-Range length or short body rejected; multi-window read with version change does not stitch corrupt data.

**P0 security**

- [ ] Journal cannot point at a file outside `cache_write` (tampered absolute `stage_path` ignored).
- [ ] Op id format / containment: recovery never uploads an unrelated local file.
- [ ] Filename fallback cannot select `Archive/report.pdf` when asking for `Projects/report.pdf`.
- [ ] Stale route discovery cannot republish after pairing invalidation (generation erase).

**P1 stability / performance**

- [ ] Cancel while waiting for route resolution; exception during discovery releases waiters.
- [ ] Phone returns zero shared folders → catalog cleared, not “offline”.
- [ ] Concurrent mount-cache updates for two peers preserve both (or document remaining RMW until per-peer files).
- [ ] Unreachable LAN does not stall video over Tailscale; repeated failed probes respect cooldown.
- [ ] 4 GiB staged write with 64 KiB callbacks (journal open count ≪ write count).
- [ ] Copy while browsing ~10k-file directory; thumbnail generation while playing video on letter.
- [ ] Measure TCP/TLS connections per 1 000 metadata requests; p95/p99 metadata latency; 24 h disconnect/reconnect soak.

### Missing integration harness: pairing, `tanit-cli service`, node, drive

**Where each assertion belongs.** Commands below exist; their presence is not a pass result. Use the root `pixlwiz/package.json` unless marked pm-pics. This inventory covers the pairing → node/service → drive path, not unrelated product tests.

- **pm-pics storage provider** (`pm-pics/server/package.json`): extend the relevant Vitest file under `src/products/storage/__tests__` for wire responses, write semantics, ACLs and quota. `test:storage` selects that directory; `test:vfs`, `test:vfs:copy`, `test:vfs:quota` and `test:vfs-ex-all` select subsets. `test:acl:nested` and `test:vfs-ex` run the same nested test file. Select leaf files **or** the aggregate; do not count both. `test:vfs:quota:live` is quota coverage, not a live drive smoke.
- **Android host:** `test:android:vfs` selects `PhoneVfsInstrumentedTest` (pinned loopback and changing grants); retain on-device assertions for listener activation, app state and share access. `test:android:lan` selects LAN **chat**, and `test:android:cms` selects layout/gallery JNI cases, not peer onboarding or remote file transfers. Extend the existing `android/tanit/scripts/run-android-tests.cjs` selectors; another npm alias is not another implementation.
- **Tanit pairing and node:** `test:node-peer` owns the two-profile pairing handshake and stored identity. `test:vfs-phone` already exercises the shared listener, read/write grants, token replacement, pin checking, node listing/stat and CLI copy on loopback. Keep the protocol matrix here; use the emulator for host differences and one interoperability check. `test:node-serve` remains the listener/process entry point.
- **Tanit CLI service:** `test:service` owns uploads/pulls against a configured service; `test:service:upload` invokes the same script. Extend its file-transfer cases for isolated config and exit/error mapping. Keep CMS storage policy in Vitest and post/page behavior out of the drive suite.
- **Tanit drive:** `test:fuse:basic` owns portable facade assertions; `test:fuse:cms` and `test:fuse:android` exercise catalogs/fixture bindings, not proof of remote I/O. `test:fuse:letter` owns actual filesystem calls, fixture or phone; `test:fuse:live-open` also mounts/lists/copies. Share that lifecycle and keep the latter as a one-file smoke preset. `test:vfs-phone-list` and `test:vfs-phone-camera` are live CLI listing/media stress, not letter tests. `test:vfs-android:live` exercises a pre-paired profile and scheduled sync, not a fresh handshake.

**Drift to resolve before adding cases**

- [ ] Fix the positive write-grant case shared by `test-vfs-phone.mjs` and `PhoneVfsInstrumentedTest.kt`: both send bare `PUT /v1/vfs/write`; `node-features/vfs/vfs.cpp` rejects a write without `create=1` or `if_size` + `if_mtime`. Use a valid conditional request when testing grants (including refusal); keep one explicit missing-condition rejection. Assert stored bytes as well as status.
- [ ] Replace independent environment switches with one resolved run context (mode, config dir, base URL, ADB serial, peer, share, letter). Adapt existing env vars at entry points. `test:fuse:android` can use a cached mount or seed a fixture; `test:fuse:live-open` reads a mounted file. Report those as **catalog** vs **remote read**, never interchangeable live passes.
- [ ] Give shared cases stable IDs and language-neutral inputs/expected outcomes. E.g. `listing.partial` must not become an authoritative empty scan; `write.create-existing` leaves old bytes intact. Let Vitest, Android instrumentation and the CLI runner consume the same vectors where semantics match. Keep native assertions for HTTP status, Android lifecycle, CLI exit and WinFsp errors at their respective boundaries. Report `(case, adapter, mode)`; npm aliases must not schedule the same tuple twice.
- [ ] Separate provisioning from behavior: a disposable fixture adapter creates/resets a local pm-pics namespace, two CLI profiles or an emulator share; a live adapter attaches to explicitly selected resources and releases only what it acquired. Both return the same endpoint/fixture description. Keep fault injection an optional fixture capability, not a branch in every assertion.
- [ ] Review production adapters against `pm::vfs::Backend` and `Capabilities` in `include/pm/vfs/backend.hpp`; do not introduce a second registry for the harness. `write=true` does not say whether create-only, guarded replace or replay is supported; `WriteOptions` currently permits contradictory booleans and half a version pair. Model the supported write policies explicitly and test each advertised guarantee. Normalize metadata units, unknown size, incomplete listings, refusal vs offline and uncertain commit outcomes once at the protocol boundary. Test the same observations through service/node and drive; do not normalize away a disagreement in the test adapter.

**Default run: disposable profiles, local pm-pics, Android emulator**

- [ ] Give each run a unique root, server account/content namespace, ports and free drive letter. Pass `--config-dir <path>` explicitly to every CLI process and propagate it to node and drive children. Run profiles A and B concurrently with different shares and CMS settings; verify each sees only its own peers, mounts and pending journals, including after restart. Missing fixture config must not fall back to roaming credentials or the public service.
- [ ] Add a fixture setup/reset adapter to the local pm-pics server. Seed an empty folder, a binary file with known bytes, and two files with the same leaf in different parents. Add per-run, one-shot responses for malformed/paged listings, a changed version, and a disconnect after an upload commits but before the reply. Expose a request count and the final stored bytes/version so tests can distinguish one commit from two attempts.
- [ ] Select the test emulator by ADB serial, wait for app and node readiness, seed a known folder/share, then pair through the normal flow. Keep pre-paired runs separate: copying `lan/` tests reuse, not pairing. Restore the disposable emulator fixture between cases.
- [ ] Use readiness probes with deadlines for server, node, emulator and mount. On failure report which hop failed; retain a redacted trace with run ID, operation ID, HTTP/CLI status and journal state. On interruption unmount only the acquired letter, stop only spawned processes and clean up only run-owned data. Verify a second run succeeds after an interrupted first run.

**Remaining boundary checks in those suites** (reuse the owner’s happy path; add the missing observation or failure point)

- [ ] **Pairing (`test:node-peer`):** carry the established pair through restart; exercise ticket expiry/reuse there. In the disposable emulator interoperability case, revoke during a pending write and re-pair: neither the old credential nor an already-running route probe may restore old access.
- [ ] **CLI service (`test:service`):** run its existing upload/pull against the local fixture. Compare CLI exit status and selected path with server state on auth refusal, malformed listing, cancellation and lost commit reply. A failed pull must leave a pre-existing destination unchanged.
- [ ] **Node (`test:vfs-phone`):** distinguish an authorized empty mount list from timeout, revoked grant and malformed response. Count probes during concurrent reads, cancellation and cooldown. Repeat a conditional mutation with the same operation ID: one effect for the same request, conflict for a different request.
- [ ] **Drive (`test:fuse:letter`):** verify a CMS binary written through the letter through an independent CLI read; verify a read-only phone grant reaches the filesystem caller as a refusal. Disconnect during a range read and interrupt the sidecar at a journal checkpoint/commit boundary. Remount with the same config; verify destination bytes, retained stage and absence of duplicate commits.

**`--live`: real profiles (proposed runner flag)**

- [ ] Expose the same four suite selectors with an explicit `--live` mode and real `--config-dir`. Resolve and report the chosen server, peer/share and letter without printing tokens. Never substitute fixtures for missing live prerequisites; report a skip with its reason separately from a pass.
- [ ] Provide a repeatable live smoke: inspect the existing pairing, list via CLI service, query the paired node's mounts/stat, then read the same selected object via its drive letter and compare bytes. For a writable CMS profile, round-trip a uniquely named scratch file in a designated test folder; remove only that file. Do not rely on a particular peer name, `pictures` share or `T:` being free.
- [ ] Keep ticket expiry, revoke/re-pair, server fault injection, process kills and emulator resets in the disposable suite. A live run must leave existing pairings, grants, pending writes, running services and pre-existing mounts alone. Include mode and per-case pass/fail/skip in the report so a live smoke is not mistaken for crash-recovery coverage.

### Thin hosts: first design changes

The desktop panel, viewer and WinFsp letter are consumers of `packages/vfs.cpp`, not alternative filesystem implementations. Start with two existing seams; no new service, backend registry or generic UI package is needed.

1. **Open an item by identity; keep its backing file alive.** In `src/win/ui_next/filepanel/CustomFileView.cpp`, tree activation synchronously extracts an archive member to `temp_directory_path()/tanit-archive/<leaf>` and passes that path on. Two archives containing `cover.jpg` select the same destination. In `src/win/ui_next/FileViewer_Navigation.cpp`, the viewer already calls `Runtime::materialize`, but registers backends in the worker, calls `release()` and passes a bare path; cancellation and `FileViewer.cpp` then delete it manually. First pass: configure the runtime at host startup; pass the canonical item to the open operation and retain the existing `MaterializedFile` in the async result and active preview until the decoder closes. Put unique, extension-preserving archive staging behind the package materialization boundary. Keep direct local opens and existing video streaming; do not download everything to get one interface. The desktop still owns gestures, Shell-only item activation, HWND messages and rendering.
2. **Apply a catalog change once; let the letter deliver it.** `refresh_catalog_if_changed` in `src/vfs/drive/winfsp_host.cpp` calls `Session::apply_catalog` and then decides which peer streams to invalidate. Put that decision with catalog application in `packages/vfs.cpp/drive`; return the change information the host needs. Keep WinFsp callbacks, enumeration buffers, NTSTATUS mapping and Explorer notification retries in the host. A failed notification should not apply the catalog twice. Android can consume the package read/materialize contract when it needs it; do not port drive-letter or Shell semantics to JNI.

- [ ] **Acceptance, in existing suites:** in the package/facade cases open two same-leaf archive members concurrently, cancel one preview, and verify the other still reads its own bytes; release both and check cleanup. In `test:fuse:basic`, verify catalog replacement invalidates the affected streams without WinFsp. Use the existing letter/media smoke for the desktop-only edge: ordinary local thumbnails still work, while browsing a phone-backed letter doesn't launch blocking remote extraction on the UI thread. Identify the mount from the active mapping, not a hard-coded letter.

### Re-review after soak

Re-open these with the same checklist spirit as the Mar 2026 integrity review (do not rubber-stamp):

| File | Focus |
| ---- | ----- |
| `packages/vfs.cpp/drive/write_stage.cpp` + `write_stage.hpp` | Journal durability, state machine, commit_replace TOCTOU, recovery |
| `packages/vfs.cpp/drive/content.cpp` | Stage adopt / flush / op id → Runtime |
| `packages/poolypress/.../cms/pm_vfs_listing.cpp` | Strict vs display; sync callers still using permissive path? |
| `src/vfs/drive/drive_runtime.cpp` | Mount cache RMW; refused vs offline |
| `packages/server.cpp/.../phone_vfs_client.hpp` | Routes, range, download publish, `X-Tanit-Op`, write policy |
| `packages/server.cpp/.../vfs/backend.cpp` | Conditional write + op id wiring |
| WinFsp host / Session (prior pass) | List epochs, Suspect/Offline, create/rollback — confirm no regressions |

Unverified in the last pass (call out in the next review): underlying `http_client` pooling, phone server commit ledger under load, `DriveContent` write-session ownership across processes.

## Not this slice

- [ ] Two-way conflict copies and deletes. `sync --two-way` locks the pair, then scans two local folders, copies one-sided changes, and checkpoints the pair archive. The same folder, a nested folder, a junction, an archive inside either folder, and `--conflict newer` are refused. A dry-run leaves the archive bytes unchanged. A destination that appears after the scan is not overwritten. Still to do: keeping the older file, `--delete` / `--max-delete`, and folders that are not local. Spec: `docs/sync.md`. `sync` without `--two-way` stays one-way.
- [ ] Overlapping roots across two different pairs. The pair lock covers one pair. `npm run test:vfs-concurrency` holds a run with `TANIT_VFS_SYNC_HOLD`, finds it through `run-ipc list`, and covers the same pair, a forced kill, and a destination that appears after the scan.
- [ ] Android include/exclude rule UI.
- [ ] Mandatory content hashes. `--verify` remains the opt-in byte compare. Remote success is backend success plus the size check when the size is known.
- [ ] Splitting `copy.cpp` into the file layout in `docs/cpp-style.md`. The ops API now returns `Result`, stats return `FileObservation`, and exclusive temps are `TempFile`. The long copy paths still accumulate an `Attempt` and finish into `Result`.
