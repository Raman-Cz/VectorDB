# Qdrant: what is wrong, what is good, what to decide early

**Source checked:** `qdrant/qdrant` commit `59dc45d1027f` ("Bump version to 1.21.0", 2026-12-21). This is release v1.21.0,
the newest release on 2026-12-22. All `path:line` references are to that commit.
**Also read:** `qdrant/crasher` commit `1cfbef74` (2026-12-21), GitHub issues and pull requests, and the docs on qdrant.tech.
**Method:** reading only. Nothing was built or run. "A" means "I read the code", not "I reproduced the failure".

**Terms used below**
- **WAL** (write-ahead log): a file that records each change before the change reaches the main data files.
- **fsync / msync**: the system calls that force data from RAM (the page cache) to the disk.
- **Process crash**: only the program dies. The page cache survives. **Power loss**: the page cache is lost too.
- **Segment**: a self-contained part of a collection, with its own vectors, payload, ID map and indexes.
- **Payload**: the JSON fields stored with a vector.

---

## 1. Top 5 findings

1. **The default write is confirmed before it is on disk, and the docs say the opposite.** The window is about 5 seconds, on power loss only. (A)
2. **`wait=true` does flush first, but one disk error breaks that promise silently.** Issue #12243, open, reproduced on v1.20.4. (A + B)
3. **The WAL stores requests, not results.** Rejected writes come back after a restart, and replay can give a different answer. Issues #12268, #9386, #11720 are open. (A + B)
4. **Deletes never reach the vector files.** The space returns only when a segment is rebuilt, and small or lightly deleted segments are never vacuumed. The better design was turned off in 2023 because it lost data. (A)
5. **Qdrant's crash tests kill the process. They do not cut the power.** So they cannot see findings 1 and 2. (A)

---

## 2. Findings

### F1. The default write is confirmed from RAM, not from disk
- **Evidence:** A. **Version:** v1.21.0. **Status:** still true.
- **Code path:**
  1. `append_and_dispatch` writes to the WAL and then queues the operation (`lib/collection/src/shards/local_shard/shard_ops.rs:136`).
  2. The WAL append is a copy into a memory-mapped file. Its own comment says the entry "is not guaranteed to be durably stored on disk until the segment is flushed" (`lib/wal/src/segment.rs:334-335`).
  3. With `wait=false` the client gets `Acknowledged` at this point. No flush has run.
  4. A background worker flushes every `flush_interval_sec: 5` (`config/config.yaml:233`; `lib/collection/src/update_workers/flush_workers.rs:71`).
- **`wait=false` is the default.** The docs say so: "If the API is called with the &wait=false parameter, or if it is not explicitly specified, the client will receive an acknowledgment" ([points](https://qdrant.tech/documentation/manage-data/points/)).
- **The docs contradict the code.** Read 2026-12-22:
  - "After this moment, the service will not lose the data, even if the machine loses power supply." ([points](https://qdrant.tech/documentation/manage-data/points/))
  - "Once a change has been added to the WAL, it will not be lost even if a power loss occurs." ([storage](https://qdrant.tech/documentation/manage-data/storage/))
- **Limit of this finding:** a process crash does **not** lose these writes, because the page cache survives.
- **Who is hurt:** anyone who uses the default and loses power or has a kernel crash. Rare per machine, but silent.
- **Root cause:** "acknowledged" means "accepted", but the docs describe it as "durable".
- **Who solves it:** not checked in this file. PostgreSQL and SQLite are the usual references for a named durability setting.
- **For our design:** return the durability level in the response (for example `accepted`, `durable`). Make `durable` the default. Use group commit (one fsync shared by many writers) to pay for it.

### F2. One failed flush makes later `wait=true` writes unsafe (issue #12243)
- **Evidence:** B for the data loss (reproduced on the official v1.20.4 binary with an injected disk error). A for the code, which is unchanged in v1.21.0.
- **Link:** [#12243](https://github.com/qdrant/qdrant/issues/12243), opened 2026-12-18, open, labelled `accepted`. I found no linked fix.
- **What `wait=true` does:** "If wait flag is set, explicitly flush WAL first" (`lib/collection/src/update_workers/update_worker.rs:358-365`). It then applies the change in memory and replies. This order is correct.
- **What goes wrong:**
  1. `msync` fails once with a disk error (EIO). That request returns an error.
  2. Linux marks the failed page as clean, so the next `msync` skips it and returns success.
  3. Qdrant keeps appending to the same WAL file and answers `200 OK`.
  4. After a reboot, recovery stops at the hole. The reporter got 0 of 4 confirmed points back. The control run without the error got 4 of 4.
- **Recovery is silent here:** it logs a warning only `if stored_crc != 0` (`lib/wal/src/segment.rs:285-289`). A zeroed hole gives no log line.
- **Who is hurt:** users on failing disks or unreliable network volumes. Rare, but it breaks the strongest promise.
- **Root cause:** a failed fsync is treated as retryable. It is not. PostgreSQL met the same problem in 2018 (from memory, not re-checked).
- **For our design:** a failed fsync on the log must stop writes to that log file. Never retry on the same file.

### F3. Two more ways `wait=true` can be confirmed early (from reading, not reproduced)
- **Evidence:** A for the code. **I have not reproduced either one.** Treat both as strong suspicions. **Version:** v1.21.0.
- **Race 1, timer flush.** `flush_async` sets `self.flush_offset = end` before its thread runs `msync` (`lib/wal/src/segment.rs:461`, `:478`). A `wait=true` flush during that time sees "nothing to flush" and returns success. Issue #12243 also notes this one.
- **Race 2, file rollover.** When a WAL file fills, it is flushed on a background thread (`lib/wal/src/lib.rs:276`). `flush_open_segment` flushes only the new open file and never waits for that thread (`lib/wal/src/lib.rs:310-314`). A record in the old file can be confirmed before its flush ends. A search for `flush_offset` in the issues found only #12243, so I believe race 2 is unreported.
- **Related open fix:** [PR #12233](https://github.com/qdrant/qdrant/pull/12233) (2026-12-18, not merged) covers a truncation that is never flushed.
- **On macOS:** the WAL flush is `msync(MS_SYNC)` through the `memmap2` crate. I found no `F_FULLFSYNC` call in Qdrant's `lib/`. Apple documents `F_FULLFSYNC` as the call that also flushes the drive's cache (from memory, not re-checked).
- **For our design:** keep one number, "durable up to log position N". Move it only after fsync returns. Confirm a write only when its position is at or below N. Prefer `write` + `fsync` over a memory-mapped log, and use `F_FULLFSYNC` on macOS.

### F4. The WAL stores requests, so rejected writes can come back
- **Evidence:** B (reproduced by reporters) and A (code still there in v1.21.0).
- **Cases:**

| Issue | What happens | State on 2026-12-22 |
|---|---|---|
| [#12268](https://github.com/qdrant/qdrant/issues/12268) | A vector update is refused with 400. The vector name is created later. After a restart or a snapshot restore, the refused value appears. Reproduced on v1.20.4. | Open, `parked` |
| [#9386](https://github.com/qdrant/qdrant/issues/9386) | Replay removes deleted vector names from old operations. Later operations that depended on them give a different result. | Open |
| [#9575](https://github.com/qdrant/qdrant/issues/9575) | "Delete by filter" was logged as a filter. Replay ran it on different data, and deleted points came back. | Closed 2026-07-15 |

- **Code:** the operation enters the WAL first (`shard_ops.rs:136`), and names are checked only when it is applied. Replay starts from **today's** config, not the config at that log position (`lib/collection/src/shards/local_shard/mod.rs:952`, `:981-984`).
- **How #9575 was fixed:** Qdrant now resolves filters to point IDs before the WAL: "Filter/condition-resolving operations must never reach the WAL as-is" (`shard_ops.rs:69-75`).
- **Who is hurt:** teams that change the schema while clients write. This is common during an embedding-model change.
- **Root cause:** replay is not deterministic. The result depends on state outside the log.
- **For our design:** validate and resolve first, then log only the result (point ID, exact values, schema version). Put schema changes in the same log. A record in the log must never be able to fail on replay for a user-error reason.

### F5. A bad write can return 200 and disappear
- **Evidence:** B (reproduced) and A (v1.21.0).
- **Links:** [#9521](https://github.com/qdrant/qdrant/issues/9521) (open, `parked`, v1.18.2): an unknown vector name returns `acknowledged`, and the point count stays 0. [#11720](https://github.com/qdrant/qdrant/issues/11720) (open, v1.20.2): a wrong-size vector update does the same.
- **Code:** the early check skips unknown names with `continue` (`src/common/validate_vectors.rs:68`, `:114`). `do_update_vectors` has no early check (`src/common/update.rs`, from about line 496). With `wait=false` there is no receiver, so `send_feedback` drops the error (`update_worker.rs:30-40`). Only the server log records "Update operation declined".
- **Partly fixed:** [PR #9058](https://github.com/qdrant/qdrant/pull/9058) (2026-05-16) added the size check for upserts. [PR #11127](https://github.com/qdrant/qdrant/pull/11127) for names is open.
- **Who is hurt:** beginners with a typo in a vector name, on the default settings. **I think this is more frequent than crash loss.**
- **For our design:** never confirm a write that was not validated. The apply step after confirmation must not be able to reject user input.

### F6. Deleted vectors stay on disk until a segment is rebuilt (issue #2550)
- **Evidence:** A. **Version:** v1.21.0. **Status:** still true. [#2550](https://github.com/qdrant/qdrant/issues/2550) has been open since 2023-08-31 (13 reactions).
- **Code:** a delete clears the payload and drops the ID mapping. The step that marks the vectors is commented out: "this sometimes makes us lose vector data because we cannot control the order of segment flushes" (`lib/segment/src/segment/segment_ops.rs:682-692`).
- **When space comes back:** the vacuum optimizer needs **both** more than 20% deleted **and** at least 1000 points in the segment (`config/config.yaml:200,203`; `lib/shard/src/optimizers/vacuum_optimizer.rs:60-67`).
- **Result:** a 900-point segment, or one with 15% deleted, is not vacuumed. Another optimizer (merge, config change) may still rewrite it.
- **Search is correct:** deleted points are not returned. The harm is disk space, RAM, and privacy, because the raw vector is still in the file.
- **Why the first attempt was turned off:** [PR #1757](https://github.com/qdrant/qdrant/pull/1757) (April 2023) is the attempt that #2550 names. [PR #2514](https://github.com/qdrant/qdrant/pull/2514) (merged 2023-08-31) disabled it after vectors went missing on crash. The ID map and the vector files are flushed separately. A crash between the two can persist "vector deleted" without the matching state in the other files. The PR text says "vectors went missing"; the exact step order is my reading.
- **User complaints:** [#4081](https://github.com/qdrant/qdrant/issues/4081), [#3273](https://github.com/qdrant/qdrant/issues/3273), [#6111](https://github.com/qdrant/qdrant/issues/6111).
- **For our design:** treat a delete as one small record with a log position, never as an edit in several files. Rewrite segments to reclaim space, and publish the new set of files in one atomic step. Offer an explicit "purge now" call that reports when the bytes are gone.

### F7. Many files, no single commit point: the source of a long line of crash bugs
- **Evidence:** A and B.
- **Code:** one flush must follow a strict order: ID map, vectors, quantized vectors, payload index, then point versions last (`lib/segment/src/segment/entry.rs:499-503`, `:583-598`). Across segments there is a second order: "WARNING: Ordering is very important here" (`lib/shard/src/segment_holder/flush.rs:84`).
- **Bugs from this design in 2026:**

| Link | Problem | State |
|---|---|---|
| [#9857](https://github.com/qdrant/qdrant/issues/9857) | Power loss tore a pointer file. The node crash-looped on every start (v1.18.2). | Fixed in v1.19.2 (Oct 2026) |
| [#11633](https://github.com/qdrant/qdrant/pull/11633) | 24 of 5000 points lost after one crash, in the append-only mode used for serverless | Fixed 2026-11-25 |
| [#9536](https://github.com/qdrant/qdrant/pull/9536) | The optimizer deleted old segments before the new copies were on disk | Fixed 2026-06-23 |
| [#11184](https://github.com/qdrant/qdrant/issues/11184) | The flush order can contain a cycle, so no safe order exists. Release builds continue silently. | **Open** |

- **Detail on #9857:** the maintainers first blamed the user's storage, then found a real bug: "It is not storage dependent like I suggested before". The fix was a small checksummed journal in front of the pointer file (`lib/blobstore/src/tracker/journal.rs:1-21`).
- **Root cause:** files are changed in place, and correctness depends on the order of many separate flushes.
- **For our design:** never change a published file in place. Write new files, fsync them, then replace one small manifest file (the list of live files) atomically. This removes the ordering problem instead of managing it.

### F8. Filtered search is good, but its known weak spots are silent
- **Evidence:** A (planner), B (#9926), C (docs). **Version:** v1.21.0. **Status:** still true.
- **How the planner works** (`lib/segment/src/index/hnsw_index/hnsw/read_view/dispatch.rs:95-215`), per segment:
  1. Estimate how many points match the filter.
  2. If the maximum is below the threshold, scan the matching points exactly.
  3. If the minimum is above it, walk the graph and skip points that do not match.
  4. If unsure, test up to 1000 sampled points and then choose.
- **Threshold:** `full_scan_threshold_kb: 10000` (`config/config.yaml:272`), converted to a number of vectors (`lib/segment/src/index/hnsw_index/hnsw.rs:194-212`). With 4-byte floats that is about 13,300 vectors at 192 dimensions, but only about 1,670 at 1536. So larger embeddings get the exact path less often.
- **Weak spot 1, combined filters.** The docs say: "a combination of two or more strict filters might still lead to disconnected graph components. The same can happen when there are a large number of soft-deleted points" ([indexing](https://qdrant.tech/documentation/manage-data/indexing/)). ACORN (it also looks at neighbours of neighbours) helps, but it is off unless the query asks for it (`dispatch.rs:306-311`).
- **Weak spot 2, creation order.** Filter-aware edges exist only if the payload index was created **before** the graph. Otherwise the docs tell users to bump `ef_construct` by 1 to force a full rebuild.
- **Weak spot 3, wrong estimates.** In [#9926](https://github.com/qdrant/qdrant/issues/9926) (v1.18.3), two filters that match the same 100 rows gave recall of about 0.10 and 0.35, and exact search gave 1.00. This used deliberately weak settings (`M=4`, low threshold). The likely cause is a poor range estimate. It is tracked in [#10124](https://github.com/qdrant/qdrant/issues/10124), open.
- **Who is hurt:** users with two or more strict filters, or who added an index late. They get no warning in the response.
- **For our design:** use the same planner idea. Return the chosen strategy and the estimate with each result. If a graph search ends with fewer than `k` results, fall back to an exact scan of the matches.

### F9. Changing index settings live works, but costs a full rebuild
- **Evidence:** A and C. **Version:** v1.21.0.
- **How it works:** the "config mismatch" optimizer compares each segment with the wanted settings and rebuilds the ones that differ, largest first (`lib/shard/src/optimizers/config_mismatch_optimizer.rs`). Search and writes continue: old segments are wrapped, new writes go to a temporary segment, then they are swapped (`lib/shard/src/optimize.rs`).
- **Even a placement change rebuilds.** Moving the graph between RAM and disk triggers a rebuild. The code comment says the "Data on disk is the same" and the step could be a reload (`lib/segment/src/types.rs:994-997`).
- **New embedding model:** since v1.18.0 (May 2026) a named vector can be added to a live collection. The docs call it "useful for embedding model migration". Size, distance and datatype still cannot change after creation. The user must re-embed and re-upload.
- **The feature is new and brought bugs:** #12268 and #9386 (open), #9366 and #10549 (closed).
- **For our design:** store a schema version in each segment and allow several to be live. Separate "settings that change the bytes" from "settings that change how bytes are loaded".

### F10. Memory: the numbers are hard to read, and Qdrant has started to fix that
- **Evidence:** B/C (user reports, mostly without a clean reproduction), A for the new API.
- **Reports:** a title search for memory, OOM or RAM finds 56 issues over the project's life. Examples: [#3956](https://github.com/qdrant/qdrant/issues/3956) (20 comments), [#4378](https://github.com/qdrant/qdrant/issues/4378), [#4395](https://github.com/qdrant/qdrant/issues/4395).
- **Many are confusion, not leaks.** The maintainers' usual answer is that the operating system fills free RAM with cached file pages.
- **Answer in the product:** `GET /collections/{name}/memory` reports usage per vector, index and payload field (`src/actix/api/collections_api.rs:303`; `lib/collection/src/common/memory_reporter.rs:40-81`). Each part can be placed in a memory tier.
- **For our design:** report "RAM we need" and "RAM the OS is caching for us" as two numbers from the first release.

### F11. Crash tests are serious, but they do not simulate power loss
- **Evidence:** A.
- **`qdrant/crasher`:** runs daily (`.github/workflows/scheduled-crasher.yml`). It writes points, kills the server at random, restarts it and checks the data. The kill is SIGKILL (`src/process.rs:123-126`), so the page cache survives.
- **Crasher also has a blind spot (my reading, not tested).** After a crash it checks IDs from 0 up to `min(current_count, confirmed_point_count)` (`src/workload.rs:167-168`). If only the **newest** confirmed points are lost, the current count is smaller and the check still passes. That is exactly the shape of a lost WAL tail. It does catch holes in the middle.
- **WAL crash test:** a child process writes entries and calls `process::exit` with no flush. The parent then expects every entry (`lib/wal/tests/integration/process_crash.rs`). It passes **because** the page cache survives.
- **Model testing:** a nightly run of 500,000 random operations is compared with a simple in-memory model (`.github/workflows/nightly-model-testing.yml`). Its restarts are graceful, without a forced flush (`lib/collection/src/model_testing/mod.rs`, near line 846).
- **Hand-made damage tests:** some storage tests write a torn or stale file by hand and reopen it, for example `test_torn_pointer_with_zero_length_reads_as_none` (`lib/blobstore/src/blobstore/tests.rs`). They cover known bugs, not unknown ones.
- **Gap:** a text search of `lib`, `src`, `tests` and `.github` found no test that automatically drops unflushed writes or injects disk errors. The two recent reports that did this, #12243 and PR #12233, came from outside testers using virtual machines, and both found bugs.
- **For our design:** put all file access behind one small interface. In tests, use a fake disk that can drop unsynced writes, tear a write and return EIO. The test must compare against the exact list of confirmed writes, never against the count the database reports.

### Note on issue #10103
This is **not** a data-loss bug. It is a flaky Windows test with a 2-second deadline. A contributor's fix, [PR #11693](https://github.com/qdrant/qdrant/pull/11693), is open. The product correctly skips the corrupt entry.

---

## 3. Worth copying (what Qdrant does best)

1. **Filtered search that picks a strategy per segment.** Exact scan for few matches, graph for many, sampling when unsure (`dispatch.rs`). This is the best part of Qdrant.
2. **Filter-aware graph edges.** Extra links are built inside each common payload value, so the graph stays connected under one filter (`lib/segment/src/index/hnsw_index/hnsw/build/payload_blocks.rs`).
3. **A version on every point.** Replay skips changes the point already has, so replaying twice is safe ([storage docs](https://qdrant.tech/documentation/manage-data/storage/)).
4. **Rebuild behind a proxy.** Reads and writes continue during a rebuild, and the swap is short (`lib/shard/src/optimize.rs`).
5. **The log is trimmed only after the data is durable.** "Pins" hold back trimming while a snapshot still needs old entries (`flush_workers.rs:32-42`).
6. **Indexes are rebuildable.** After #9857, a corrupt payload index is rebuilt from the payload instead of stopping the server.
7. **Model testing plus a crash tool.** Twelve issues carry the `model testing` label, including #9575 and #9386. Crasher found the 24 lost points in PR #11633.
8. **A recall check in the UI.** The "ANN Recall" tab compares approximate and exact search ([docs](https://qdrant.tech/documentation/tutorials-search-engineering/ann-recall/)).
9. **An embedded library already exists.** Qdrant Edge runs in-process and shares the engine code (`lib/edge`). It is a **direct competitor** to our plan (a library inside an app). Its `update` appends to the WAL without a flush (`lib/edge/src/edge_shard/update_log.rs:18-23`), and its FFI docs tell the app to call `flush()` for power-loss safety (`lib/edge/ffi/src/shard.rs:141-145`).

---

## 4. Evidence against our working ideas

| Idea | Verdict for Qdrant | Evidence against it |
|---|---|---|
| 1. Confirmed writes can be lost | **True, but narrower than it sounds** | A process crash does not lose confirmed writes by design. A daily test checks most of this (see the blind spot in F11). `wait=true` flushes first. Loss needs power loss on the default setting, or a disk error. |
| 2. Deletes conflict with crash safety | **True for this design only** | The conflict comes from editing several files in place. Search results are already correct after a delete. A maintainer called leftover data not "a burning issue" (2023). |
| 3. Schema, index or model change is painful | **Weakest idea** | Index settings change live. Named vectors can be added live since v1.18.0. What remains is rebuild cost, re-embedding, and bugs in the new path. |
| 4. Filtered search silently returns too few or wrong results | **Partly true** | Strict filters use an exact scan, which is correct. The gap is the middle range, combined filters and late indexes. Qdrant documents this and offers ACORN. |
| 5. Users can't tell when recall drops | **Partly wrong** | There is a UI tab and an `exact=true` option. But both are manual. I found no automatic recall alert. |
| 6. Memory is a top complaint | **True as a complaint, weaker as a fault** | Many reports are OS page cache, not a leak. A per-collection memory API now exists. |

**A fault that may matter more than our list:** a write that returns 200 and is then dropped (F5), and a refused write that later appears (F4). They need no hardware fault. A typo, or a schema change followed by a normal restart, is enough.

---

## 5. Must decide on day one

1. **What "confirmed" means.** Name the levels, return the level, and make the safe one the default.
2. **What the log holds.** Resolved, validated changes with a schema version, not user requests.
3. **One commit point.** Immutable files plus one atomically replaced manifest, instead of a flush order across many files.
4. **What happens when fsync fails.** Stop using that log file. Do not retry.
5. **Deletes as log records,** with a defined path to physical removal and a way to prove it.
6. **Checksums and a format version in every file.** Tell a torn tail (normal) from damage in the middle (an error the user must see).
7. **A replaceable file layer,** so tests can drop unsynced writes and inject errors.
8. **Schema versions per segment,** so old and new vector definitions can live together.
9. **Keep the original vectors and payload as the source of truth.** Every index must be rebuildable from them.

---

## 6. Not checked

- I built and ran nothing. F2, F4 and F5 rely on the reporters' reproductions. F3 and the crasher blind spot in F11 are from code reading only.
- I did not measure how often power loss actually loses `wait=false` writes. "About 5 seconds" comes from the default timer.
- I did not test filtered recall. The numbers in F8 come from one reporter with weak settings.
- I did not check Qdrant Cloud, cluster replication or the serverless mode. Replication can hide some single-node loss.
- I did not check whether `vacuum` with settings of 0 works as an effective "purge now".
- I did not check memory figures per million vectors. The capacity-planning page returned 404 at the URL I tried.
- The PostgreSQL fsync and Apple `F_FULLFSYNC` statements are from memory.
- I did not compare with Weaviate, Chroma or others. Other files cover them.
