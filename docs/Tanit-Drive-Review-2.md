# Tanit Drive · Follow-up review

**18 December 2026** · Six updated C++ files and the implementation response, compared with the first review.

**Verdict.** The original three data-loss reproductions pass in the revised content layer. I would keep writable mounts in testing. A different sequence can still lose both versions of a file after an overwrite conflict. Resume also treats unavailable metadata as evidence of completion.

## What passed

| Original finding | Result in this revision |
|---|---|
| 1 · Lost acknowledgement | After an equal-length overwrite timed out, the second flush returned Conflict. Both recovery files remained. Only one upload was attempted. |
| 2 · Incomplete seed | A one-byte edit with 64 KiB reads preserved the full 2 MiB. Truncating 65 MiB to zero read no bytes. An ordinary edit above the cap returned TooLarge before opening the stream. Nonzero shrink still fails in some cases. |
| 3 · Delete and move | A denied delete kept the edited bytes. Cancelling an unpublished create made no remote delete. A source change while paused prevented removal. A change after a failed removal prevented a second attempt. |
| 4 · Filtered delete | A dry run with both directory and link flags selected the link itself. Actual Windows junction classification still needs a Windows test. |
| 8 and 13 · Reads and locks | A changed mtime hint reopened the stream. A sibling flush left the read intact. Another file remained readable during an upload. |
| 9 and 10 · Queue decisions | Retry processed both nodes once the directory conflict cleared. Skip All reached the sibling job. Cancellation before waiter registration returned immediately. |
| 11 · Reconnect | Source inspection confirms the failed catalog branch stays offline and schedules another attempt. |
| 14 · Range windows | A 4 KiB first read of a 2 MiB file fetched 256 KiB on both backends. Both reused the response vector. The CMS reader correctly reported EIO on a premature empty range. |
| 15 · Scheduling | A ready job behind a blocked sibling started immediately in the isolated scheduler check. |

## Fix first

### 1. Deleting after a conflict can remove both versions

**High · Reproduced at the content API** — Content 1317, 1349 and 1353.

I staged a four-byte replacement. A second writer replaced the remote object with an eight-byte file. The mock backend rejected the stale upload with `EEXIST`. A subsequent call to `remove` returned success, deleted the other writer's file by name and discarded both local recovery files.

The guard covers `Uploading` and `CommitUnknown`. A stage in `Conflict` or `Failed` can still fall through to a remote delete. Whether a particular Explorer cleanup reaches this branch depends on Session.

**Change.** Require explicit conflict resolution. A request to discard local work should affect only the stage. A remote delete should identify the exact remote version the user selected. If that cannot be guaranteed, preserve both copies and return a conflict. In a scratch build, rejecting removal of conflicted and failed stages prevented the backend delete and retained both recovery files.

### 2. Queue resume can skip unfinished work

**High · Reproduced in `completion_holds`** — Queue 212, 288, 301, 729, 945, 2397, 2431 and 2703.

| Input to the completion check | Current decision |
|---|---|
| Source identity lookup failed | Completed |
| Destination stat failed | Completed |
| Four-byte source, destination now zero bytes | Completed |
| Destination confirmed missing | Recheck |
| Source mtime changed | Recheck |

The queue first validates paths during construction. It restores jobs in Paused state. Resume later trusts the saved set, even if a destination disappeared or the source changed while paused. The startup path may perform two metadata lookups for every completed file. A move records its source identity after removing it. Copies can record a new source version if the path changes between the copy and `task_note`.

**Change.** Load the journal without remote calls. Revalidate each entry in the worker immediately before skipping it. Distinguish verified, changed and unavailable. On unavailable metadata, pause or retry without marking success or blindly replaying an append. Persist the identity actually transferred and a destination receipt. For an ordinary full copy, check the destination size or version. Append, resume and If Newer require their own completion rules.

### 3. Rename can hide the file it just moved

**High · Reproduced at the content API** — Content 1376, 1393, 1402 and 1407 · Host 1658 · Node 588.

With an unpublished exclusive create at B containing `mine`, renaming A to B with replacement disabled succeeded in the mock backend because B was absent remotely. A subsequent read of B returned the unrelated local stage. The runtime drops the replacement flag and releases both file locks before calling `relocate`.

**Change.** Reject a distinct destination with pending work. Reserve both names through the backend operation and cache update, using ordered locks or a generation check. Carry the [WinFsp replacement policy](https://winfsp.dev/doc/WinFsp-API-winfsp.h/) to the backend. A scratch guard against a pending destination blocked this reproduction. It does not close the separate race with remote writers.

### 4. Shrinking a remote file to a nonzero length can fail

**Reproduced** — Content 1057, 1062, 1192 and 1202.

Shrinking 2 MiB to 1 MiB succeeded. Keeping 1 MiB plus one byte read all 2 MiB and returned `NotConnected` with `read past end`. The last request still asks for the entire 1 MiB buffer. The extra bytes belong to the original file and are valid.

This replacement passed both checks in a scratch build.

```cpp
const auto want = static_cast<std::size_t>(
    (std::min<std::uint64_t>)(buf.size(), expect - offset));
const auto n = opened.file->read(buf.data(), want, read_err);
```

Keep the short-read loop and validate `n <= want`. Separate failures writing the local stage or journal from transport errors.

### 5. Phone file creation has two definitions of missing

**Integration check** — Node 334 · Content 1121, 1140 and 1518.

The phone backend returns a successful empty node for absence. The public content stat recognizes it. Stage creation treats every successful stat as existing. Passing the phone result through unchanged produced `exists=false` followed by an exclusive-create conflict. A shared missing-node test fixed the isolated case. Confirm whether the intervening Runtime converts that result to `ENOENT` in production. Test both representations through the actual phone adapter.

## Remaining correctness and security checks

- **Cache invalidation during open.** Content 907, 940, 1591 and 1650. I completed a same-file flush while an older open was in progress. That open then repopulated the cache. A later unhinted read returned `AAAA` after the backend had switched to `BBBB`. Advance a per-URI generation on mutation. Validate it when installing a stream and before returning data. Keep peer-wide revocation separate. Invalidate descendants on directory rename.
- **Phone range errors.** Node 160 and CMS 363. After 64 KiB of a 1 MiB request, an empty successful range yielded a short success on the phone and EIO on CMS. Give both readers the same early-EOF rule. The revised seed loop and WinFsp read path add their own checks. This test demonstrates inconsistent reader behavior, not a second confirmed truncated upload.
- **Journal diagnostics.** Stage 122, 703, 706 and 734. Recovery catches malformed records. `scan_write_issues` still calls `record_from_json` without per-record exception handling. [JSON value extraction](https://json.nlohmann.me/api/basic_json/value/) can throw for a valid document with a mistyped field. Share a non-mutating validated parser between diagnostics and recovery. Flag a physical stage shorter than its checkpoint for inspection before upload.
- **Account and grant boundaries.** Content 979, 1105 and 1549 · Stage 399 and 402 · CMS 179, 198 and 865. The notes accept profile-scoped journals. If accounts can switch within one profile, a URI alone cannot establish ownership. Validate the owner and grant before serving recovered bytes. Validate a proposed adoption before mutating the session ID. Clear cached streams together with the login on account changes.
- **Explicitly deferred work.** CMS 630 and 650 still separate the version check from upload. Keep concurrent CMS overwrites experimental until the service enforces conditions. For uncertain saves, the smallest useful recovery feature is an authorized local “Save a copy” action that preserves the original journal. No automatic replay is needed.

## Performance with a listener attached

Queue 1085, 1090, 2687 and 2708. The hash set and incremental appends fixed bookkeeping in the absence of a listener. The per-file notification still copies the entire job while holding the queue mutex. The test listener only inspected the length of the completed-path list.

| Files | No listener | Listener attached | Completed paths copied into events |
|---:|---:|---:|---:|
| 2,500 | 1.0 ms | 125 ms | 3,123,750 |
| 5,000 | 1.1 ms | 592 ms | 12,497,500 |
| 10,000 | 2.8 ms | 2,048 ms | 49,995,000 |

Use a small progress event containing IDs, counters and current path. Reserve the full job for explicit snapshots or the final report. Throttling alone still copies the history at each notification.

**Slot lifetime.** Content 989, 1268, 1328 and 1359. Ten thousand clean handle flushes on distinct URIs left ten thousand slots in the map. Avoid allocating for clean flushes. Reclaim empty slots only when no other caller holds or is waiting for them. A blind erase could create two locks for the same URI.

## Scope and evidence

I compared five revised implementations with their earlier versions and reviewed the newly supplied phone backend and response notes. I compiled extracted methods with GCC on Linux, temporary files, mock backends, and substitute declarations and journal persistence. The timing table is one local run without disk or network transfers. Temporary experiments changed only the isolated harness. The uploaded sources and prior review were unchanged.

The response reports 183 passing checks. I could not independently rerun that suite or verify the Windows binaries, actual Session behavior, live CMS or phone service. The supplied files omit the current headers and complete build.

| Reference | Updated attachment |
|---|---|
| Content | `Pasted text(20261218-141734).txt` |
| Queue | `Pasted text (2)(20261218-141741).txt` |
| Stage | `Pasted text (3)(20261218-141747).txt` |
| Node | `Pasted text (4)(3).txt` |
| CMS | `Pasted text (5)(1).txt` |
| Host | `Pasted text (6)(1).txt` |
| Response | `Pasted text (7).txt` |

## Implementation response

**18 December 2026** · `pm-vfs-preview-contract --drive-basic` **187/187**. `tanit-drive.exe` and `tanit-cli.exe` relinked (`--keep-running`).

| Fix first | What the code does now | Checked |
|---|---|---|
| 1 · Conflict delete | `Conflict` and `Failed` return Conflict `unresolved stage`. The remote object and both stage files stay. | `conflict_delete_keeps_both` |
| 2 · Resume | Journal load does not stat. The worker rechecks immediately before a skip: Keep, Redo, or Unavailable. A stat error pauses. Append and Reget pause instead of extending a file that is not still the transferred version. The recorded identity is taken before the copy, with the destination size. | Compiled into `pm-media.dll`. No resumed-transfer fixture in this suite. |
| 3 · Rename onto a stage | A distinct destination that already has a stage returns Conflict `pending destination` before flush and before `relocate`. | `pending_dest_blocks_rename` |
| 4 · Nonzero shrink | The seed read asks only for the remaining expected bytes. `n > want` is still `read past end`. A local stage or journal write failure is NotSupported; a short remote read stays NotConnected. | `shrink_keeps_the_prefix` (`ABCDEFGH` → 5 bytes → `ABCDE`) |
| 5 · Empty phone stat | A successful node with no type, name, or `META_TYPE` is absence. Exclusive create proceeds. | `empty_stat_is_missing` on the content API, using the phone-shaped empty node. Not an HTTP phone call. |

Also in this pass, and not in the 187 checks:

- A read captures the URI generation before open. A successful mkdir, flush, remove, or rename bumps it. If it moved, the stream is not installed and the read returns Conflict. Descendants of a renamed directory are not invalidated. Concurrent opens are not coalesced.
- An empty phone range while bytes remain is EIO `phone range ended early`, matching CMS. Compiled into the drive and `pm-media.dll`. No HTTP unit test.
- `scan_write_issues` catches a throwing record parse and flags a stage file shorter than its journal. Flush refuses that upload. No mistyped-field fixture.
- A clean flush does not allocate a slot. An empty slot is dropped only when nothing else holds it.

Still open, on purpose: the remote-writer race on rename, carrying WinFsp `ReplaceIfExists` into `relocate`, listener progress events that copy the whole job, account and grant binding of journals, and a CMS condition on upload. Receipt and “save a copy” stay postponed.
