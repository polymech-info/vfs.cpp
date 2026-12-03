# VFS copy, sync, and journal

Remaining work after the one-way `tanit-cli sync` slice. The journal is the binary log in `packages/commons.cpp/src/fs` (`config_dir/vfs/sync/<id>/journal.bin` and `vfs/op/`). Do not switch it to JSONL, SQLite, or a checksum of every file.

Shipped and covered by `npm run test:vfs-sync`: if-newer sync, rules, exclusive temps, size check, `--verify`, links not followed, copy-into-child, a junction that points back at the source, empty destination, reget prefix mismatch, filtered delete, pause/resume task folders, torn journal tail, damaged middle record, compaction, and coalesced pending puts.

## Release

- [ ] Tanit VFS create-only on the server. The client checks twice, then uploads. Two writers can still replace the same path. `write_stream` needs a create that fails when the path exists.
- [ ] Hold the exclusive temp handle until the bytes are written. `create_exclusive_temp` still closes `CREATE_NEW` / `O_EXCL` and the copy opens the path again.
- [ ] RAII for staging files. SSH, FTP, and VFS stage paths are removed on each return. One early return still leaks the temp.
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

- [ ] Record a durable intent before a delete that would propagate to the other side. Ordinary copies do not need this. Bidirectional delete does.
- [ ] Do not infer deletions from a scan that did not finish.
- [ ] Fault-injection tests: short write, torn tail, bad frame in the middle, flush failure that must not duplicate a committed record, coalesce that stops at `begin` / `complete` / `abort`.
- [ ] Android does not call `vfs::ops::Queue` yet. The journal source is on the agent list so the library is there when a phone task uses it.

## Not this slice

- [ ] Two-way sync. One-way copy does not delete extras at the destination.
- [ ] Android include/exclude rule UI.
- [ ] Mandatory content hashes. `--verify` remains the opt-in byte compare. Remote success is backend success plus the size check when the size is known.
- [ ] Splitting `copy.cpp` along `docs/cpp-style.md`. Do that when the safety list above is done, not instead of it.
