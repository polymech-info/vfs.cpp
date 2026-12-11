# Two-way sync

`tanit-cli sync` stays a one-way copy. Two-way is off unless `--two-way` is set. It reconciles two folders. It does not speak the Syncthing protocol, and it does not hash every file.

The run journal under `config_dir/vfs/sync/<task-id>/journal.bin` is one run. A finished run deletes that folder. The pair archive survives a successful run. Both files are the existing `TNJ1` journal. Replay of either file does not touch the folders.

## What the other tools actually decide

| Tool | How it sees a change | Conflict | Delete |
| --- | --- | --- | --- |
| rsync | The destination is a mirror of one source. | No two-way conflict. | `--delete` removes destination paths the source lacks. |
| rclone bisync | Each side is compared with its own saved listing from the last success. | Default keeps both and renames them. `--conflict-resolve newer` copies the newer mtime. Equal mtimes, or a remote with no mtime, keep both. `--resync` is a separate first run. | A path is deleted only when the prior listing had it and this finished listing does not. |
| Unison | Each replica is compared with the archive of the last time the two replicas agreed. A change is a difference from that archive, not a newer mtime. | Both replicas differ from the archive and from each other. Default propagates nothing. `prefer newer` picks the later mtime only for that conflict. | Absent is a stored value. A missing archive makes every one-sided file look new. |
| Syncthing | A version vector per path. A vector that contains the other is newer. Incomparable vectors were edited concurrently. | The loser keeps a conflict copy. Since 2025 a deletion is a normal version and can win. The loser still keeps a conflict copy. | A path missing from an unfinished index is not a delete. |

Sources: [rclone bisync](https://rclone.org/bisync/), [Unison manual](https://github.com/bcpierce00/unison/blob/documentation/unison-manual.txt), [Syncthing version vectors](https://forum.syncthing.net/t/version-vector/14594), [Syncthing PR 10207](https://github.com/syncthing/syncthing/pull/10207).

## Decision

Use Unison's archive test, rclone's safety gates, and Syncthing's loser copy.

Each side is compared with **its own** previous observation. A desktop and a phone can store the same bytes with different timestamps (NTFS, FAT, MTP, SFTP, Tanit VFS). Recording only the source timestamp makes the destination look modified on the next run.

mtime orders an eligible conflict. mtime does not define the change. `--conflict newer` is a heuristic: clock skew can pick the wrong winner, so the loser is kept.

`sync` without `--two-way` keeps today's behavior: newer source wins, destination-only files stay, nothing is deleted.

Before implementation, these five rules are fixed:

| Priority | Rule |
| --- | --- |
| P0 | The archive stores an observation for A and an observation for B. |
| P0 | Delete versus modify is a conflict. With `--delete` off, a one-sided delete stays pending and is not copied back. |
| P0 | A saved delete intent is retried only when a fresh stat still matches the expected observation. |
| P0 | Unknown absence is not absence. The first implementation applies a plan only after both scans succeed. |
| P0 | `--max-delete` rejects the whole delete set before any delete runs. |

## Observations

```
struct Observation {
    std::uint64_t size;
    std::int64_t mtime;
    bool size_known;
    bool mtime_known;
    EntryKind kind; // File, Directory, Link, Other
};

struct ArchiveEntry {
    Observation a;
    Observation b;
};
```

After a successful propagation, record the observations actually read on both sides:

```
archive.put(path, { .a = observed_a, .b = observed_b });
```

A previous winner is diagnostic. It does not decide the next run.

Comparison of two observations:

| Outcome | Meaning |
| --- | --- |
| Same | Kind, known size, and known mtime agree. |
| Different | A known field or the kind disagrees. |
| Unknown | A required field is missing, the root was unavailable, or the path was not listed by a finished scan. |

Size and mtime are the heuristic for "this side did not change." They do not prove equal bytes. Two edits can share a size and an mtime (`enabled=true` and `enabled=false`). When **both** sides changed relative to their own archive records and the new observations compare Same, read the bytes (`--verify` on that path only) or report a conflict. Do not update the archive as if the files agreed. The same limit applies to a resync of two files with identical metadata: metadata equality is assumed equality, and the report says so.

A content change that leaves size and mtime untouched is invisible until something else forces a byte compare.

| Situation | Decision |
| --- | --- |
| B's mtime is newer than A's, and B still matches B's archive | Nothing. |
| B's mtime changed from B's archive, size unchanged | B is modified. |
| B's mtime changed, bytes did not | Seen only by a content compare. |
| B's bytes changed, size and mtime did not | Not seen by metadata. |

## Change relative to that side's archive

```
enum class Change { Unchanged, Modified, Deleted, Unknown };
```

A path with no archive entry is new. It is not Modified and it is not Deleted.

| Change | Meaning |
| --- | --- |
| Unchanged | The live observation compares Same with this side's archive record. |
| Modified | The live observation compares Different, and the path exists. |
| Deleted | The archive lists the path, this finished scan confirms it is absent, and the kind is known. |
| Unknown | The scan did not finish, the root failed, metadata is insufficient, or the path was not listed. |

Any Unknown on a path blocks a destructive action for that path. A failed or missing root is not an empty folder.

The first implementation requires two successful scans before `reconcile` runs. A later version may reconcile listed paths and stat the ones a partial scan did not reach. Absence from a partial listing is not absence for a copy or a delete: an unlisted `report.pdf` on B must not be overwritten by A's copy.

## Reconciliation

Previously synchronized paths, both scans finished:

| A \ B | Unchanged | Modified | Deleted |
| --- | --- | --- | --- |
| Unchanged | Nothing | Copy B → A | Delete on A, or pending |
| Modified | Copy A → B | Conflict, or a selective byte compare when the new observations are Same | Conflict. Keep the modified file. |
| Deleted | Delete on B, or pending | Conflict. Keep the modified file. | Drop the archive entry. |

A new path is copied toward the side that lacks it. Both sides new and Different is a conflict. Both sides new and Same is recorded, and the report marks the equality as assumed unless bytes were compared.

Deletes in that table run only when all of these hold:

- `--delete` is set
- both scans finished
- the archive still lists the path on the side that still has it
- the surviving side is Unchanged
- a durable intent names the expected observation
- `--max-delete` accepts the whole planned set

Without `--delete`, a delete on A and an unchanged file on B is **deletion pending**. Nothing is copied back to A. The archive entry stays. B is not treated as a new file. A later `--delete` can finish it. A restore policy can be added later. It is not the default.

`--conflict newer` applies when both sides are Modified and both have a known mtime that differs. The later mtime wins. Equal mtimes, a missing mtime, or a delete-versus-modify stay conflicts. The loser is preserved before the winner is copied.

Directory creates run top-down. Directory deletes run bottom-up and only when the directory is empty. A directory of 10,000 files counts as 10,000 entries in `--max-delete`, not as one.

| Side A | Side B | Action |
| --- | --- | --- |
| Empty directory | Absent | Create the directory |
| File | Directory | Conflict |
| Directory | File | Conflict |
| Link | File | Conflict. The link is not followed. |
| Other | Anything | Skip and report |

A rename is a create plus a delete until a later optimization. Replacing a file with a directory, or the reverse, is a conflict.

## Delete intent

The run journal records a delete before the filesystem call. The record names the target, not only the path:

- path and side
- expected size, mtime, and whether each was known
- local volume and file index when the native identity exists
- archive generation

On the next launch, stat the target again:

| Fresh stat | Recovery |
| --- | --- |
| Already absent | The intent is done. |
| Still matches the expected observation | Re-check that the other side is still absent and that `--delete` and the cap still allow it, then retry. |
| Modified or replaced | Drop the intent. Report a conflict. |
| Unavailable | Leave the intent pending. |

Also stat the side that deleted the file. If that file exists again, drop the intent and reconcile. Local identity uses the native file index. Tanit VFS should delete only when the server still sees the expected identity. SSH, FTP, and MTP are best-effort stats.

A crash after the copy and before the archive append is not an unconditional retry. The next run reads both sides again. If the destination was edited after the crash, both sides differ from the old archive and the result is a conflict.

## Conflict copies

The loser stays on the losing endpoint. The name keeps the original extension and does not collide with the next conflict:

```
report.sync-conflict-b-20261203T223000Z.pdf
```

If that name exists, add a short operation id. Never overwrite an existing conflict file.

| Question | Behavior |
| --- | --- |
| Where is the loser kept? | On the losing endpoint. |
| Name already exists? | Pick another name. |
| Crash and rerun of the same conflict operation? | Reuse the name reserved in the run journal. |
| Later runs | Skip `*.sync-conflict-*` unless the user includes them. |
| User edits a conflict copy | Leave it. |
| Resolution stops halfway | Both versions remain. The report says the resolution is incomplete. |

Order:

1. Observe both versions, including the expected observations.
2. Reserve the conflict name with create-only semantics.
3. Preserve the loser (rename or a committed copy).
4. Propagate the winner. Refuse if a third version appeared.
5. Append both final observations to the pair archive and flush it.

The run journal stores which of those steps finished. A crash after the loser is renamed and before the winner is copied resumes at the winner, using the reserved name.

## Pair identity, filters, and locking

Sort the two canonical endpoint identities. `sync A B --two-way` and `sync B A --two-way` share one archive, and the sorted identities stay side A and side B inside it.

An identity is the stable backend, device or account, and the normalized root. It does not include a password or a current IP. A phone that changes address keeps its pair.

| Change | Archive |
| --- | --- |
| Argument order swapped | Reuse |
| Phone address changes | Reuse |
| Root folder changes | New pair |
| Different account or device | New pair |
| Include or exclude rules change | Paths the new filter hides are not deletes. |
| Conflict or delete policy changes | Reuse |
| Schema change | Migrate, or stop and require `--resync` |
| Corrupt archive | Stop. Recovery is explicit. |

One writer per pair, across processes. A process mutex is not enough.

```
config_dir/vfs/sync-pairs/<pair-id>/
    archive.bin
    pair.lock
```

`pair.lock` is an OS file lock. Two pairs whose writable roots overlap run one at a time. That is local serialization, not a lock on every remote backend.

## Delete cap

`--max-delete N` counts every file and directory in the planned delete set, in both directions. If the count is above `N`, the delete phase runs nothing. The copies in the same plan can still run. Default `N` is 0, so `--delete` alone deletes nothing until the caller sets a cap.

A plan of 12 deletes with `--max-delete 10` deletes 0 files.

## Planner

`reconcile` is a pure function. It does not touch the filesystem.

```
enum class Action {
    None, Record, CopyToA, CopyToB,
    DeleteA, DeleteB, Forget, Conflict, Deferred
};

Decision reconcile(
    const Observation& a,
    const Observation& b,
    const ArchiveEntry* previous,
    Change change_a,
    Change change_b,
    const SyncPolicy& policy);
```

Execution:

```
scans = scan both sides
if either scan failed: stop, write nothing, delete nothing
plan = reconcile(scans, archive, policy)
if the delete count is above --max-delete: drop every delete from the plan
execute(plan) through the existing copy queue
append the final observations for paths that finished
flush the pair archive
then remove the run journal
```

If the filesystem work finished and the archive flush fails, say so and keep the run journal.

## Journals

| | Run journal | Pair archive |
| --- | --- | --- |
| Lifetime | One run | Kept |
| Role | Progress and recovery | Baseline for the next reconcile |
| Delete intent | Yes, with the expected observation | No |
| After a successful copy | Receipt with both observations | Final observations, after the flush |
| Compaction | Rare | When the pair is idle |
| Successful run | Removed after the archive flush | Kept |
| Replay | Does not touch the folders | Does not touch the folders |

`TNJ1` framing, length, CRC, torn-tail truncate, and schema stay as they are. The archive append is debounced (about 500 ms, at most 2 s) and flushed durably before the run journal is removed. The CRC detects a damaged record. It is not a hash of the file contents.

## CLI

```
tanit-cli sync A B --two-way --dry-run
tanit-cli sync A B --two-way --resync
tanit-cli sync A B --two-way --delete --max-delete 10
tanit-cli sync A B --two-way --conflict newer --verify
```

| Option | Effect |
| --- | --- |
| `--two-way` | Reconcile. Off leaves today's one-way copy. |
| `--resync` | Build the baseline. Copy one-sided files. Do not delete. |
| `--dry-run` | Print the plan. Do not change either folder, the archive, or the run's completed state. |
| `--delete` | Allow the delete rows. Still subject to the cap and a pending state when omitted. |
| `--max-delete N` | Refuse the entire planned delete set when it is larger than N. |
| `--conflict newer` | Later mtime wins a both-modified conflict, and the loser is kept. |
| `--verify` | Byte-compare. Also used for the both-changed, same-metadata case. |

An unresolved conflict is its own status, not an I/O failure. The JSON report includes `pair_id`, `task_id`, `archive_saved`, counts for each direction, `unchanged`, `deleted`, `deletions_pending`, `conflicts`, and `failed`. Exit status for conflicts is distinct from a failed transfer.

`--resync` fills the archive from paths that already agree, copies a path that exists on only one side, and leaves differing paths as conflicts. It does not delete.

## Prerequisites already on the list

- Server create-only for Tanit VFS, so two writers cannot replace one path between the client's stats and the upload.
- Reget through a temp, so a cancelled resume does not extend the destination in place.
- The sync task id in the JSON report.

## Tests

Extend `npm run test:vfs-sync`. Old cases keep `TANIT_VFS_PERSIST=0`. New cases use a fresh `--config-dir` and `TANIT_VFS_PERSIST=1`. The planner cases call `reconcile` with observations and do not need a phone, SSH, or a temp tree.

Milestone 1 is `tanit-cli test core reconcile`. It checks the decision table. Milestone 2 stores both observations in `config_dir/vfs/sync-pairs/<pair-id>/archive.bin` and holds `pair.lock`. `sync --two-way` locks the pair, then scans two local folders and copies one-sided changes. A failed scan writes nothing. The same folder, a nested folder, a junction, and an archive inside either folder are refused. Finished copies are checkpointed, so a stopped run keeps those archive records. A dry-run does not change the archive bytes. `--conflict newer` keeps the older file on the losing side, then copies the winner. Equal mtimes stay conflicts. `--delete` deletes only when `--max-delete` accepts the whole planned set; otherwise the deletes stay pending. Two local pairs that share a root run one at a time. A file that appears on the destination after the scan is left alone. Remote folders are not in this slice.

One-way behavior stays green: if-newer, rules, leftover `.part`, `--verify`, copy-into-child, junction, empty dest, reget prefix, filtered delete, journal.

Archive:

- [ ] After a copy, B's mtime differs from A's. The archive stores both. The next run copies nothing.
- [ ] One side changes, same size. That side propagates.
- [ ] Both sides change to the same size and mtime and different bytes. Conflict, or a byte compare when `--verify` is set. The archive is not updated as agreement.
- [ ] `sync B A --two-way` reuses the archive from `sync A B --two-way`.
- [ ] A filter that hides a file does not delete it.
- [ ] A missing, truncated, or corrupt archive stops the run.

Deletes:

- [ ] Delete on A, edit on B: conflict, B's bytes stay.
- [x] Delete on A, B unchanged, no `--delete`: B stays, A stays empty, the archive entry stays, the report counts a pending deletion.
- [ ] Intent recorded, target replaced before restart: intent cancelled, conflict reported.
- [ ] The deleting side recreates the file before recovery: intent cancelled.
- [x] Planned deletes above `--max-delete`: zero deletes.
- [x] One scan fails or the root is missing: zero copies that depend on absence, zero deletes.

Conflicts and recovery:

- [x] A second conflict does not overwrite `report.sync-conflict-b-<time>.pdf`.
- [ ] Crash after the loser is preserved and before the winner is copied: resume copies the winner into the reserved name's pair.
- [ ] Crash after the copy and before the archive append, then the destination is edited: conflict, not a blind recopy.
- [ ] Archive append fails: the run journal remains, and the report says the folders moved and the archive did not.

Types and processes:

- [ ] File versus directory is a conflict.
- [ ] An empty directory on one side is created on the other.
- [x] A link is not followed.
- [x] A second `tanit-cli` for the same pair blocks on `pair.lock`.
- [x] The destination changes between plan and commit: the copy does not replace the unexpected bytes.

## Timestamps on a copy

A copy, move, or sync keeps the source modification time where the destination can store it. Creation time is kept on Windows local files. Access time is left alone. Append leaves the destination modification time as now. The source times are read before the bytes move. If the destination cannot take a time we captured, the copy fails.

The phone store accepts `mtime` as Unix milliseconds on `PUT /v1/vfs/write` and on `POST /v1/vfs/touch`. A local folder sync on the phone sets the same time after each file, and restores each folder's time after its children.

- [ ] SSH upload: `SETSTAT` for the modification time, where the server allows it.
- [ ] FTP upload: `MFMT` for the modification time. Creation time is not part of FTP.
- [ ] MTP: the adapter's own timestamp call, when that adapter can write one.

## Out of scope

Syncthing's block exchange, relay, version vectors, and untrusted encryption. A hash of every file. Android include/exclude controls. Rename detection. Replacing a file with a directory automatically. Distributed locks on SSH, FTP, or MTP.
