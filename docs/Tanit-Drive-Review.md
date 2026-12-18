# Tanit Drive and transfer queue review

**18 December 2026 · Security, correctness and performance**

**Release recommendation.** Hold writable mounts until the first three findings are fixed. Disable automatic acknowledgement of uncertain uploads immediately. It runs during write initialization, so hiding the Save action alone would leave pending edits at risk. Preserve existing stage files and journals for recovery. Check directory-link handling before shipping filtered delete.

## Response, 18 December 2026

The reproduced content-API cases in findings 1–3 are closed in `RuntimeDriveContent`. No pm-pics change. `pm-vfs-preview-contract --drive-basic` passed 183/183, including `same_length_is_not_a_receipt`, `upload_does_not_block_another_read`, `sibling_flush_keeps_the_read`, and `cache_hint_reopens`. `lost_ack_retained_not_replayed` still holds. `tanit-drive.exe`, `tanit-cli.exe`, and `pm-media.dll` were relinked. There is no new scheduler timing test and no resumed-transfer fixture.

| Finding | Status |
|---|---|
| 1 Length-only acknowledgement | **Done.** `CommitUnknown` cannot become `Committed`. A remote file of the same length does not retire the stage. Flush, write, delete, and rename of that URI stay `Conflict` and leave the stage and journal. |
| 2 Short seed | **Done.** The remote read must reach the known length. A premature zero or extra bytes fail, and the journal is published only after that. A zero-length replacement does not download the remote file. A seed over 64 MiB returns `TooLarge` before any read. An empty successful CMS range before the advertised end is `EIO`. A local truncate copies only the prefix that is kept. The first range window is 256 KiB and grows to 4 MiB after sequential reads. |
| 3 Delete before outcome | **Done** in the content API, and a file move rechecks `same_source` inside `remove_source` before every `remove_uri`. An unpublished create is removed locally and does not call the backend. A denied delete of an existing object keeps the staged bytes. `CommitUnknown` and `Uploading` are not deleted. |
| 4 Filtered delete through a link | **Done** in the walker. `scan`, `erase_kept`, `walk`, and a remote recursive delete treat `is_link` as a leaf even when `is_dir` is also set. Local stat already marks symlinks and other reparse points, including junctions, as links. There is no new junction fixture in the suite. |
| 7 Damaged journal | **Done.** Schema, operation id, URI, and size/mtime flag-value pairs are required. The operation id must match the journal filename. One bad record is skipped and left on disk; a sibling journal still loads. |
| 9 Retry without a copy | **Done** for the file-versus-directory collision. Retry stats that node again. Skip is counted once. Skip All is copied onto the rest of the batch. |
| 10 Cancel during a prompt | **Done.** `wait_decision` does not replace `Cancelled` with `PausedForConflict`. The wait wakes on cancel, and a later prompt answer is ignored. |
| 11 Failed catalog reload | **Done.** A failed load stays offline and arms the retry. Online is published only after an unchanged or applied catalog. |
| 14 First range window | **Done.** A file of 2 MiB or less is no longer fetched in one request. The body is moved into the window. |
| 8 Stale read cache | **Done** for the two reproduced cases. A hit whose recorded mtime or size disagrees with the hint is dropped and reopened. A successful mkdir, flush, remove, or rename drops that URI (both endpoints for rename). `NotConnected` still drops the peer. |
| 12 Queue completion copy | **Done.** Membership is a worker-owned set. Each success appends one path. Restart stores source size, mtime, and the destination path. A changed source or a missing recorded destination is copied again. A record with no destination still trusts size and mtime. |
| 13 Write lock scope | **Done** for remote seed and upload. Each URI has its own mutex. The map lock only finds that slot. A blocked upload does not stall a read of another file. A cached read takes the stream lock before a peer slot. Concurrent opens are not coalesced. The local fixture still uses one mutex. |
| 15 Sleep behind a blocked job | **Done** in the worker. It takes the first job that can start. A blocked front job waits until a job can start or the 200 ms flush deadline, and the flush runs while the queue is blocked. There is no new scheduler timing test. |
| 5 Account boundary | Accepted. Journals stay on the profile path. |
| 6 CMS conditional publish | Not in this pass. The server has no `If-Match`. |

### Please review next

These were left on purpose.

1. **No receipt, and no recovery UI.** Postponed. `CommitUnknown` stays on disk. There is no "save a copy" action.
2. **CMS conditional publish (finding 6).** Overwrite is still check-then-upload. The server does not enforce `If-Match` or `If-None-Match`.

Closed since the first response, so they are not in that packet:

- **CMS range reader.** `StreamingCmsRead` treats an empty successful body while bytes remain as `EIO` ("CMS range ended early"). A short non-empty body is still a normal window and the next request covers the rest. `read_vfs_range` is not injectable, so this branch has no HTTP unit test.
- **Queue delete by name.** A file move passes the identity taken after the copy into `remove_source`. Each attempt, including one after pause or retry, calls `same_source` immediately before `remove_uri`. A mismatch fails the job and keeps both files. A directory cleanup still has no file identity, and there is no new queue test for the wait.
- **Local truncate.** `LocalTreeContent::set_size` copies only the preserved prefix. Length zero does not read the source. `local_truncate_skips_the_copy` keeps the on-disk file and stages an empty read. An unknown source size still copies the whole file.
- **Cap status.** A seed over 64 MiB is `DriveStatus::TooLarge` (`too_large`, WinFsp `STATUS_FILE_TOO_LARGE`). A short read stays `NotConnected`. `seed_cap_is_not_offline` opens the remote zero times.

## What I verified

I reviewed all six attachments. I compiled selected C++ functions directly from the supplied source with GCC 14.2 on Linux. The checks used temporary files, a mock VFS and HTTP responses, and substitutes for missing types and persistence. The queue checks used the actual conflict branches, wait logic, scheduler and completion tracking. No live accounts, devices or existing user files were touched.

**Reproduced** means the extracted code produced the reported result with those inputs. **Code review** identifies a control flow visible in the source. **Integration check** depends on a missing layer, especially Session, the real backends, filesystem observation and the Windows driver. Timings are local microbenchmarks. They cannot predict end-to-end Explorer throughput.

| Reference | Supplied attachment | Main code |
|---|---|---|
| Content | `Pasted text(20261218-121242).txt` | RuntimeDriveContent, LocalTreeContent, StreamCache |
| CMS | `Pasted text (2)(20261218-121248).txt` | CMS credentials, range reads and mutations |
| API | `Pasted text (3)(20261218-121300).txt` | DriveContent, ContentCommit and read hints |
| Stage | `Pasted text (4)(2).txt` | WriteStage and journal recovery |
| Queue | `Pasted text (5).txt` | Transfer worker, persistence and delete |
| Host | `Pasted text (6).txt` | WinFsp callbacks and phone reconnect |

Numbers below are one-based lines in these attachments.

## Fix before enabling writes

### 1. An unknown upload can erase the only copy of an edit

**Critical · Reproduced** — Content 927, 946, 1206 and 1248 · Stage 435, 460 and 739 · API 220.

An existing four-byte file contained `AAAA`. The stage contained `BBBB`. The mock upload timed out without changing the remote file. A second flush returned success, deleted both recovery files and made no second upload. The original `AAAA` remained on the server.

`acknowledge_unknown_locked` treats matching length as proof of publication. Startup, a later write or flush, deletion and rename can all reach this decision. An interrupted upload becomes `CommitUnknown` on restart. A crash before sending any bytes is enough to produce the same ambiguity.

**Fix.** Keep the stage and journal until the backend confirms that operation ID for the same account and target, or a fresh, version-consistent, uncached read verifies the exact staged content. If neither is possible, show an unresolved save and offer recovery to a separate file. Keep retry conditional on the original version. Update the API and state-machine comments that prescribe length-only acknowledgement.

**Regression test.** Lose the reply both before and after the server commits. Repeat after restart with an equal-length third-party edit. Only verified content or an authoritative receipt may retire the stage.

**Done.** Length is not a receipt. The equal-length case keeps `BBBB` and the journal. There is still no operation-id receipt and no recovery-to-a-separate-file action; see the response above.

### 2. A short read can become a successful truncated overwrite

**Critical · Reproduced with short reads** — Content 981, 1016, 1124 and 1177 · CMS 354 and 367 · Stage 292, 315, 725 and 734 · Host 1244.

A one-byte edit to a 2 MiB file produced a successful **65,536-byte** upload when the reader returned 64 KiB on its first call. The seed loop stops on any short read and never compares its final offset with the known source length. The CMS window reader also accepts an empty successful range before the advertised end. Whether the HTTP helper permits that response needs a backend test.

There is a second way to obtain a partial file. The journal is already marked `Dirty` while the old file is being copied. Restart adopts the physical length, so an interrupted seed can reappear as a recoverable edit.

**Fix.** Give incomplete seeds a separate state or use a private temporary file. Read until the exact versioned source length is present. Reject premature zero, extra bytes and version changes. Only publish a complete seed to the writable stage map. Preserve the opened-version check on the eventual upload.

**Truncation should skip seeding.** In the test, setting a 65 MiB file to length zero read all 65 MiB and then returned `NotConnected`. A 64 MiB + 1 byte file passed the same cap because the last read was short. Check the required preserved length before transferring data. Start a zero-length replacement with an empty stage and the original version guard. Report local size limits separately from transport failures.

**Done.** Remote seed, zero-length skip, exact-length check, CMS empty range, local prefix copy, and the separate size-cap status are in the response above. The empty-range branch has no HTTP unit test.

### 3. Delete drops pending data before it knows the outcome

**Critical · Reproduced in the content API** — Content 1268 and 1285 · Host 1264 · Queue 503 and 2608.

- When the backend denied deletion, the local edit was gone. Only its journal remained. The next read returned the old remote bytes.
- Cancelling an unpublished exclusive create through `remove` issued a remote delete. A different file that had appeared under that name was removed in the mock backend. Check whether Session intercepts this case in every caller.
- The queue checks source identity after a move's copy, then `remove_source` can wait through pause or retry and delete by name. A replacement during that wait falls outside the identity check.

**Fix.** Cancel a never-published create locally and retire its own journal. Preserve edits to existing objects until a version-conditional delete succeeds. Retain the recovery record on denial, timeout or conflict. Revalidate the source after any wait and require an identity-bound delete where supported. If identity cannot be established, keep both copies and report the incomplete move.

**Done** in `RuntimeDriveContent::remove`, and a file move rechecks `same_source` inside `remove_source` before every `remove_uri`. A mismatch keeps both files. Directory cleanup has no file identity. A version-conditional delete is not implemented.

## Security and integrity

### 4. Filtered deletion can descend through a directory link

**High · Conditional on file classification** — Queue 1538, 1633, 1679, 1749 and 1766.

Only the permanent whole-tree `wipe` branch explicitly checks `is_link`. In a dry run with a directory tagged as both a link and a directory, the filtered walker passed its child to a mock delete. This verifies the decision in the walker. Actual symlink and junction handling depends on the missing `dest_stat` implementation.

Apply a common no-follow rule before enumeration in `scan`, `walk`, `erase_kept` and `wipe`. Handle a selected link as a leaf. On Windows, identify name-surrogate reparse points, including junctions. Avoid reopening an unchecked path between classification and destructive work. Test with protected sentinel content outside the selected tree, including a skipped subtree. See [Microsoft's reparse point guidance](https://learn.microsoft.com/en-us/windows/win32/fileio/reparse-points-and-file-operations).

**Done** in `scan`, `erase_kept`, `walk`, and the remote delete. `wipe` already stopped at `is_link`. Local `stat` reports a reparse point as a link, so `is_dir` stays false for a junction. The walker also refuses a record tagged as both. There is no junction fixture in the suite.

### 5. Pending writes and credentials need a shared account boundary

**High · Integration check** — Content 471, 927, 1034, 1305 and 1453 · Stage 237, 365 and 734 · CMS 99, 178, 197, 558 and 856 · Host 1848.

- The recovery directory is shared by configuration path. Both fixture and runtime loaders scan all pending records and select by URI. The visible instance lock is per drive letter. A second mount using the same profile could interpret a live upload as interrupted. A reused CMS URI can identify another account's file after sign-in changes.
- A matching stage is served locally before a remote read. Existing stages with a session ID skip the epoch check in `ensure_stage_locked`. In `adopt`, the session ID changes before the authorization epoch is validated. The rename path can call `flush_locked(from, {})` without the original handle context.
- CMS resolves the base URL and token separately. An environment token can be paired with a cached profile's server. Cached readers hold their own bearer and response bytes. Resetting the login cache alone cannot invalidate those readers. The legacy plaintext fallback also infers absence from error text or an empty error.

**Fix.** Bind each journal, cache and reader to backend, trusted origin, account, mount and grant generation. Claim exclusive ownership before recovery. Quarantine records whose owner cannot be established. Validate adoption on a copy, persist it, then replace the live record. Require one consistent credential snapshot per operation and explicit invalidation on logout, profile switch and revocation. Import legacy credentials only on a typed missing-document result. Verify HTTPS origin and redirect policy in the HTTP layer. See [OAuth bearer token safeguards](https://www.rfc-editor.org/rfc/rfc6750.html#section-5.2).

### 6. CMS conflict protection ends before publication

**High · Code review** — CMS 630, 651 and 842 · Content 1295 and 1314 · Host 1643.

A preflight stat and an unconditional upload leave a window for another writer. No version condition or operation ID is passed to the shown upload helpers. WinFsp supplies `ReplaceIfExists`, but the runtime rename method discards it. A backend with fixed behavior cannot implement both policies in a race. The local fixture also removes the destination before attempting rename at Content 776.

Carry create-only, expected version, operation ID and rename replacement policy to the storage commit. Use a strong `If-Match` for overwrite and `If-None-Match: *` for exclusive create where the HTTP resource is the actual target, or equivalent atomic conditions in the service. Refuse an unsupported guarantee. Test two writers racing to create and to replace the same name. See [RFC 9110 conditional requests](https://www.rfc-editor.org/rfc/rfc9110.html#section-13.1.1) and [WinFsp rename semantics](https://winfsp.dev/doc/WinFsp-API-winfsp.h/).

### 7. A damaged journal can disrupt startup

**High · Code review** — Stage 122, 155, 678 and 708 · Content 1233.

A syntactically valid record can declare size or time known without supplying the corresponding value. The runtime later dereferences both optionals based on flags alone. Wrong JSON types can also throw during field extraction even when parsing uses the nonthrowing syntax option. No per-record exception boundary is visible in the recovery loop.

Validate schema version, operation ID against filename, URI ownership, state and all flag/value pairs before accepting a record. Isolate invalid records, preserve the stage for inspection and continue loading healthy journals. Check the optionals again at commit.

**Done.** A record with `size_known` and no size is rejected. The journal file stays. `damaged_journal_is_skipped` loads the sibling. URI ownership is still only "non-empty", not an account check.

## Reads, reconnects and queue behavior

### 8. The cache returns stale bytes and can report a false disconnect

**High · Reproduced** — Content 846, 898, 1258, 1480, 1522 and 1545 · Host 208 and 1356.

| Isolated check | Observed result |
|---|---|
| Read `AAAA`, change the backend to `BBBB`, read with a newer mtime hint | One open, second read returned `AAAA` |
| Successfully flush file B during a read of file A on the same peer | A returned zero bytes and `NotConnected` despite a healthy transport |

The cache consults hints only on a miss. Its size test compares the retained stream with its own initial size and never compares the stored mtime with the incoming one. An ordinary successful mutation also invalidates the entire peer's ticket. A concurrent read then returns a transport error, and the host can forget the route and mark the phone suspect.

**Fix.** Check known version hints on hits and pin a version for successive ranges. Invalidate the affected URI, both rename endpoints and any affected descendants. Reserve peer-wide invalidation for authorization and transport changes. On invalidation, discard untrusted bytes and distinguish stale version, revoked access and actual network failure. Retry only after authorization and version are rechecked.

**Done** for the two checks. `cache_hint_reopens` returns `AAAAAAAAA` then `BBBBBBBBB` and opens twice. `sibling_flush_keeps_the_read` flushes another file and the first read stays `runtimeok` with no extra open. A transport failure still drops the peer, so `range_inflight_rejected_on_peer_loss` still returns `NotConnected`. Successive ranges are not pinned to a generation beyond the cached stream, and a mutation does not walk descendants.

### 9. Retry can report success without copying anything

**High · Reproduced** — Queue 339, 2401, 2455, 2472 and 2661.

- A file collided with a destination directory. Returning Retry from the I/O prompt broke out of the entire node loop while the job was still running. In the two-node test it reached Done with zero copies and zero skips. Skip also increments the counter twice in that branch.
- Skip All skipped both conflicts in the current job but left the next job in the same batch unchanged. `apply_decision` returns false before `spread_batch` can run.

Retry the same node from a fresh stat, count each skip once and apply batch-wide decisions before continuing. Derive job success from completed, skipped and failed work. Test with a valid second file following a conflict.

**Done** for the directory collision: Retry stats that path again, Skip is counted by `ask_io` only, and Skip All is spread to the batch. There is no new two-node queue test.

### 10. Cancellation can be lost when a prompt opens

**High · Reproduced** — Queue 827, 942 and 1221.

A cancellation delivered after the last checkpoint but before `wait_decision` was registered changed the job to Cancelled. The waiter replaced it with PausedForConflict and waited until the test signalled shutdown.

Make cancellation and waiter registration mutually exclusive under `m_mu`. Check cancellation before publishing the prompt, include it in the wait predicate and reject stale prompt responses. A cancelled job should never return to an active state. For shutdown, prefer joinable workers. The detached worker at Queue 1116 removes its last running record before its final use of `m_cv`, leaving a lifetime race with the destructor at Queue 726.

**Done** for the prompt race. `wait_decision` returns Cancel when the job is already `Cancelled`, wakes if cancel arrives while it waits, and does not apply a prompt answer over that cancel. Workers are still detached.

### 11. Reconnect can publish Online after a failed catalog reload

**High · Code review** — Host 376, 387, 498 and 500.

`refresh_catalog_if_changed` returns false for both an unchanged catalog and a failed reload. The reconnect worker clears the unreachable flag and publishes Online in either case. A failed parse can leave a stale registry in use. Return distinct failed, unchanged and applied outcomes. Only publish Online after a valid load. Keep the retry timer active on failure and test a successful dial followed by an unreadable catalog.

**Done.** The three outcomes are separate. A failed reload leaves the live registry, stays offline, and arms the 15 second retry. Online follows Unchanged or Applied. There is no unreadable-catalog test.

## Performance priorities

### 12. Remove quadratic work from the transfer queue

**Measured** — Queue 334, 1033, 2361, 2604 and 2624.

Each file scans the entire completed path vector and copies the growing vector into shared job state under `m_mu`. A listener also receives a full job copy. The following run measured only lookup, append and the assignment to the shared job. File I/O, journaling and listener costs were excluded.

| Unique paths | Elapsed time in one run | Path elements assigned cumulatively |
|---:|---:|---:|
| 2,500 | 133 ms | 3,126,250 |
| 5,000 | 535 ms | 12,502,500 |
| 10,000 | 2,239 ms | 50,005,000 |

Use a worker-owned hash set for membership. Append completion records once and send small progress updates. Copy the full list only on explicit request. For restart, key completion by source version and resolved destination as well as path. Queue 233 keeps only the source path, so a changed source or missing destination can be skipped.

**Done.** The worker set answers membership. Each finished file appends one path. The journal records source size, source mtime, and the destination path. On resume, a different size or mtime, or a recorded destination that is missing, drops that completion. Older records have no destination path, so they still trust size and mtime. There is no resumed-transfer fixture. The journal self-test covers a destination round-trip; it was not run as its own process.

### 13. Keep network waits out of shared locks

**Code review** — Content 1057, 1161, 1195, 1241, 1395, 1453 and 1514 · Host 578 and 608.

A slow remote seed or upload holds the content-wide write mutex. Unrelated reads and stats need the same mutex before they can proceed. Multiple reads waiting on one stream also occupy the peer's four network slots before acquiring the stream lock.

Use the map lock only to obtain a stable per-file object. Serialize that file's mutations, perform network work outside the map lock, then verify the generation before publication. Coalesce concurrent opens and acquire peer capacity only for actual I/O. For volume capacity, allow a single refresh and return the most recent valid estimate while it runs.

**Done** for the remote content path. `upload_does_not_block_another_read` reads a second file while an upload is parked inside `open_write`. The same per-file mutex covers the seed. A cached read takes the stream lock before it takes a peer slot. Concurrent opens are not coalesced, and disk-capacity refresh is unchanged. `LocalTreeContent` still uses one mutex.

### 14. Reduce speculative range traffic and copying

**Measured with mock range responses** — CMS 314, 354, 365 and 1091.

| First read on a cold stream | Requested remotely | Bytes consumed by caller |
|---|---:|---:|
| Beginning of a 2 MiB file | 2 MiB | 4 KiB |
| Offset 100 KiB in the 300 KiB acceptance-test file | 200 KiB | 32 B |

The first case asks for 512 times the caller's request. This can pay off for a full sequential read. Measure thumbnail and metadata previews separately. Start with a smaller first window and grow after sequential reads. Remove `const` from the local range result so `std::move(got.body)` can transfer an ordinary vector's storage. The existing code copied the buffer in the vector-backed test.

**Done.** CMS and phone readers start at 256 KiB and grow to 4 MiB after that much sequential reading. A file smaller than the window is still one request of its own length. The range body is moved.

### 15. Avoid sleeping behind blocked queue entries

**Measured** — Queue 1133, 1141, 1167 and 1204.

A runnable unrelated job waited about 54 ms behind one blocked sibling, even with free capacity. The 50 ms and 200 ms predicates check only for shutdown. Scan for a runnable job before sleeping, wake on scheduling changes and run journal maintenance on its own deadline. Currently a persistently nonempty pending queue can postpone the periodic flush.

**Done** in `worker_loop`. The first pending job that can start is taken, including one behind a blocked sibling. When none can start, the worker waits until a job becomes runnable or the 200 ms flush deadline, then flushes without holding the lock. There is no new timing test. `pm-media.dll` now contains this worker.

## Additional checks before release

| Location | Risk and action |
|---|---|
| Stage 199, 208, 350 and 589 | The journal flushes are best effort and the stage itself only gets an iostream flush during writes. Define the durability promise, flush staged data before advancing the journal at required boundaries and surface failed durability checks. |
| CMS 983, 1040 and 1055 | Probe cleanup deletes names even if exclusive creation or copying failed. Use an isolated run directory and clean up only objects whose creation and identity the probe confirmed. |
| Host 707, 715 and 740 | The enumeration cache retains a raw address of the source vector while owning a different sorted vector. Address reuse can resurrect a stale listing. Retain the source snapshot or use a generation ID. |
| Host 264 and 350 | A notification path exceeding 520 UTF-16 code units returns Full even in an empty batch. It can block all later notifications. Separate oversized entries from a full batch and fall back to a parent notification. |
| Host 1278 and 1517 | Cleanup failures go to logs, and SetBasicInfo reports success for ignored timestamps. Surface unsaved files in the drive UI and avoid relying on round-tripped timestamps for sync. [WinFsp documents the Cleanup reporting limitation](https://winfsp.dev/doc/WinFsp-API-winfsp.h/). |

## Suggested acceptance run

1. Preserve a copy of pending writes. Restart during initial seeding and on both sides of server publication. Verify recovered content byte for byte.
2. Exercise exclusive create, delete denial, concurrent replacement, Office-style temporary-file rename and account switching with two drive letters. Confirm each operation affects only its own object and profile.
3. Exercise filtered delete with a Windows junction, a symbolic link and a skipped subtree. Verify the destination trees remain unchanged.
4. Force a write during a sibling read. Verify the healthy phone remains online. Fail catalog parsing after a successful reconnect and verify stale grants stay inactive.
5. Repeat the queue conflict tests and a 10,000-file transfer with listeners enabled. Record end-to-end time, UI responsiveness, remote bytes, peak memory and journal recovery after cancellation.
