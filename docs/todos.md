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
- [ ] Audit remaining sync callers for permissive listing use. Desktop and drive CMS filesystem adapters now use strict listings.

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
- [x] Stale route discovery cannot republish after invalidation (`phone-route-stale`: a superseded resolver cannot publish or release the replacement claim).

**P1 stability / performance**

- [x] Cancel while waiting for route resolution; exception during discovery releases waiters (`phone-route-waiters`, `phone-route-exception`).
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

- [x] Desktop phone loopback and Android instrumentation consume eight named vectors from `testdata/phone-vfs/conditional-writes.json`. These cover missing condition, exclusive create, exact replay, create-existing (old bytes intact), conflicting operation ID and three grant transitions. The shared PUT handler passes all eight over HTTP. The rebuilt CLI passes the same eight in `test:vfs-phone`. Android instrumentation has not been re-run against an APK that contains the handler.
- [x] `test:fuse:letter` and `test:fuse:live-open` use one mount lifecycle (full fixture vs one-file preset). `test:fuse:android` uses the real catalog `uri/path` fields, not guessed `root/peer/mount` fields. Its default reads only the seeded profile. Examples: `npm run test:fuse:live-open -- --fixture` or `npm run test:fuse:android -- --live --config-dir DIR`. A cached catalog is not proof of remote file I/O.
- [x] Common drive context selects fixture/live profile, endpoint and letter for the catalog/letter suites. `--live` requires an explicit config directory (flag or `TANIT_TEST_CONFIG_DIR`); an ambiguous phone selection requires `--peer` / `--share`. Service and dual-profile fixtures provision authenticated loopback pm-pics hosts. The Android fixture uses the selected emulator serial; its on-device acceptance is tracked below.
- [x] Phone, drive CMS, plain CMS and local adapters use `resolve_write` and explicit `WriteCapabilities`. The package test target is `pm-vfs-write-policy-test`. CMS preflight is not server CAS; a bounded phone operation ledger is not durable exactly-once delivery. Desktop and drive CMS filesystem adapters use strict parent listings and provider milliseconds; display callers retain permissive parsing.
- [x] `npm run test:service -- --listing-parity` on the rebuilt CLI and sidecar: **8/8**. Complete and complete-empty listings succeed for both clients. The service CLI preserves `next`. Both partial pages (one entry and zero entries) make the drive exit 1. Username/public alias parity and unknown-commit reconciliation remain open.

**Default run: disposable profiles, local pm-pics, Android emulator**

- [x] `npm run test:node-peer -- --fixture --profile-isolation`: two simultaneous profiles select distinct peers, shares, catalogs, CMS endpoints and staged bytes before and after restart. The unsigned-in control reads neither endpoint. Each fixture owns its scratch root, ports and CMS namespace; the mounting harness acquires a free letter separately.
- [x] `tests/orchestrator/cms-fixture.mjs` starts a disposable pm-pics storage host. `test:service --files-smoke` seeds `empty-dir/`, `empty.bin`, `binary.bin`, and `left/same.bin` plus `right/same.bin`. One-shot faults cover a malformed list, a paged list, a shifted mtime, and a socket drop after a committed upload. The host's request count and the files on disk separate one commit from a retry.
- [ ] Select the test emulator by ADB serial, wait for app and node readiness, seed a known folder/share, then pair through the normal flow. Keep pre-paired runs separate: copying `lan/` tests reuse, not pairing. Restore the disposable emulator fixture between cases.
- [ ] Use readiness probes with deadlines for server, node, emulator and mount. On failure report which hop failed; retain a redacted trace with run ID, operation ID, HTTP/CLI status and journal state. On interruption unmount only the acquired letter, stop only spawned processes and clean up only run-owned data. Verify a second run succeeds after an interrupted first run.

**Remaining boundary checks in those suites** (reuse the owner’s happy path; add the missing observation or failure point)

- [x] **Pairing (`test:node-peer --fixture`):** restart keeps the pair; consumed and expired tickets stay closed; a second pair replaces the grant. A conditional PUT stages `.pm-vfs-*.partial` before the body finishes. Revoke, re-pair, and a new write grant do not commit it: the old token is 401, the new pair is 403 until granted, the partial is removed, and the previous bytes stay. Not covered: the emulator interoperability case. One run reset the pair-begin socket (`ECONNRESET`) and the next run passed; the failure path prints a redacted node log.
- [x] **CLI service (`test:service --files-smoke`):** disposable pm-pics fixture. Upload and pull bytes match the store. A bad or missing login does not list (`401`, CLI exit ≠ 0). A failed or cancelled pull leaves the existing destination bytes. A malformed listing is a CLI error, not `[]`. A paged body stays paged. A dropped upload reply is a CLI error, the stored bytes match, and the upload was counted once.
- [x] **Native node contract:** `packages/server.cpp/tests/vfs-transport`, 11/11. A complete authorized empty response differs from timeout, refusal, invalid JSON and explicit `ok:false`. Concurrent reads share a health probe; cancellation and cooldown do not issue extra reads. Exact replay preserves an intervening edit; the same operation ID on another path conflicts.
- [x] **Packaged node:** rebuilt `dist/win-x64/tanit-cli.exe`. `test:vfs-phone` passes exact replay as HTTP 200 and create-existing as 409 with the old bytes intact. `--node-outcomes` is 6/6, including an explicit `{"ok":false,"mounts":[]}` failure envelope.
- [x] **Real WinFsp boundaries (disposable peers):** `npm run test:fuse:letter -- --cms-fixture` wrote 65,541 bytes independently verified through CLI pull. A disconnected range left the caller's buffer unchanged and retry read the correct 513 bytes. `npm run test:vfs-phone -- --letter-readonly` read the seed through the native phone listener; overwrite and exclusive create were refused by Windows and the backing store was unchanged.
- [x] **Packaged sidecar:** rebuilt `dist/win-x64/tanit-drive.exe`. `test:fuse:letter --fixture` copied 45 files and renamed an absent destination. `test:fuse:letter --cms-fixture` retained 65,537 bytes, counted one upload, and reopened the journal as `commit_unknown`.

**`--live`: real profiles (drive and CLI files smoke implemented; other selectors pending)**

- [ ] Expose the same four suite selectors with an explicit `--live` mode and real `--config-dir`. Resolve and report the chosen server, peer/share and letter without printing tokens. Never substitute fixtures for missing live prerequisites; report a skip with its reason separately from a pass.
- [ ] Provide a repeatable live smoke: inspect the existing pairing, list via CLI service, query the paired node's mounts/stat, then read the same selected object via its drive letter and compare bytes. For a writable CMS profile, round-trip a uniquely named scratch file in a designated test folder; remove only that file. Do not rely on a particular peer name, `pictures` share or `T:` being free.
- [ ] Keep ticket expiry, revoke/re-pair, server fault injection, process kills and emulator resets in the disposable suite. A live run must leave existing pairings, grants, pending writes, running services and pre-existing mounts alone. Include mode and per-case pass/fail/skip in the report so a live smoke is not mistaken for crash-recovery coverage.

### Thin hosts: acceptance

The desktop panel, viewer and WinFsp letter are consumers of `packages/vfs.cpp`, not alternative filesystem implementations. Start with two existing seams; no new service, backend registry or generic UI package is needed.

- [x] **Archive member identity and lifetime:** tree/list activation and viewer navigation pass a canonical member URI for asynchronous materialization; decoders retain its lease. The package contract verifies concurrent same-leaf members, independent release, cancellation during extraction, cleanup and borrowing a local original.
- [x] **Catalog changes:** `Session::apply_catalog` notifies the content adapter of affected authorities. WinFsp does not repeat that decision. Replaying a catalog or changing only a mount alias keeps streams alive; redirecting a mount invalidates the authority once.
- [ ] **Interactive desktop:** measure opening, navigating and cancelling a preview, local thumbnails and browsing a phone letter during playback. Compiling the touched desktop translation units and the portable tests does not establish UI latency.

**Verification snapshot (disposable fixtures, 2026-12-11):**

- `pm-vfs-preview-contract.exe`: archive leases passed ten consecutive runs; `--drive-basic` passed 166/166 on the current source, including catalog invalidation, clean-handle flush and retaining uncertain commits without retry.
- pm-pics `server` → `npm run test:vfs`: 94/94 normally and shuffled. The home-write test now checks the authenticated user's UUID, not the configured administrator's UUID. CLI service `--files-smoke` passed against the disposable server.
- Rebuilt `tanit-cli.exe` and `tanit-drive.exe` (release-debug, 42 ninja steps). `test:vfs-phone` and `--node-outcomes` passed. Listing parity is 8/8. The fixture letter renamed an absent destination. The CMS letter remount journal is `commit_unknown`.
- Android API 37: fresh-user setup reached `nativeStartPhoneVfs` and the previously installed JNI failed to publish the first phone identity (SELinux denied the hard link). Source now uses atomic no-replace rename where supported. The app APK has not been rebuilt with that publisher, so mutual pairing and transfer are **not** verified. Emulator, disposable users and port forwards were released.
- No real-profile run or 24-hour soak is claimed. Catalog-only checks and local fixture bindings are reported separately from reads that reached a peer.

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

Reviewer packet: `docs/fuse.md` §16. Local conflict copies, the delete cap, and overlapping roots are in the suites below. §16 still has folders that are not local, mandatory content hashes, and splitting `copy.cpp`.

- [x] Two-way conflict copies and deletes, for local folders. `npm run test:vfs-sync` passed on the rebuilt CLI (2026-12-11). `--conflict newer` keeps the older bytes in `*.sync-conflict-*` on the losing side and does not send that file across. A second conflict does not overwrite the first name. Equal mtimes stay a conflict. `--delete` with `--max-delete 0` deletes nothing. A count inside the cap removes the survivor, including an empty directory after its file. A count above the cap deletes nothing. A one-sided delete without `--delete` stays pending. Folders that are not local are still refused. Spec: `docs/sync.md`. `sync` without `--two-way` stays one-way.
- [x] Overlapping roots across two different pairs. `npm run test:vfs-concurrency` passed on the same CLI. `sync A B` held after the scan blocks `sync A C` until the first releases. The same pair, a forced kill, a late file, and two disjoint pairs still pass. Remote roots are not locked.
- [ ] Android include/exclude rule UI.
- [ ] Mandatory content hashes. `--verify` remains the opt-in byte compare. Remote success is backend success plus the size check when the size is known.
- [ ] Splitting `copy.cpp` into the file layout in `docs/cpp-style.md`. The ops API now returns `Result`, stats return `FileObservation`, and exclusive temps are `TempFile`. The long copy paths still accumulate an `Attempt` and finish into `Result`.
