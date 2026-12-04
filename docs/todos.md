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

## Not this slice

- [ ] Two-way conflict copies and deletes. `sync --two-way` locks the pair, then scans two local folders, copies one-sided changes, and checkpoints the pair archive. The same folder, a nested folder, a junction, an archive inside either folder, and `--conflict newer` are refused. A dry-run leaves the archive bytes unchanged. A destination that appears after the scan is not overwritten. Still to do: keeping the older file, `--delete` / `--max-delete`, and folders that are not local. Spec: `docs/sync.md`. `sync` without `--two-way` stays one-way.
- [ ] Overlapping roots across two different pairs. The pair lock covers one pair. `npm run test:vfs-concurrency` holds a run with `TANIT_VFS_SYNC_HOLD`, finds it through `run-ipc list`, and covers the same pair, a forced kill, and a destination that appears after the scan.
- [ ] Android include/exclude rule UI.
- [ ] Mandatory content hashes. `--verify` remains the opt-in byte compare. Remote success is backend success plus the size check when the size is known.
- [ ] Splitting `copy.cpp` into the file layout in `docs/cpp-style.md`. The ops API now returns `Result`, stats return `FileObservation`, and exclusive temps are `TempFile`. The long copy paths still accumulate an `Attempt` and finish into `Result`.
