# Weaviate: findings

**Source read:** `weaviate/weaviate` at commit `734db69ad8ba` (`main`, 2026-12-22, version `1.42.0-dev`).
**Latest releases on that date:** v1.41.3 and v1.40.12 (both 2026-12-10).
All `path:line` references are at that commit. No Weaviate code was run. Every "consequence" below is marked as
*reproduced* or *inferred*.

Terms used once here:
- **WAL (write-ahead log):** a file that records each change before the change reaches its final place.
- **fsync:** the call that forces file data from the operating system's memory onto the disk.
- **Tombstone:** a marker that says "this item is deleted", written instead of removing the item.
- **Bucket:** Weaviate's name for one LSM key-value store. A shard has one for objects and more for each indexed property.

---

## 1. Top 5 findings

1. **A confirmed write is in the operating system's memory, not on the disk.** The WAL fsync can come up to about 60 s
   later. A process kill is safe. A power cut is not. (A)
2. **After a power cut, vectors can be missing from the HNSW index and nothing repairs it.** A source comment says the
   index is rebuilt after an unclean shutdown. No such code exists at this commit. (A)
3. **Vector search can lose live objects with no crash and no error.** Concurrent updates of the same objects cut them out
   of the graph: 12 of 600 runs on `main`. The issue is open. (B)
4. **Each index has its own log, with no shared commit.** This is the root of most index-out-of-step bugs. Online reindex
   needs 14,058 lines of non-test code and is still a preview, off by default. (A, B)
5. **Deleted data stays on disk with no time limit, and the optional cleaner once destroyed live data in a crash.** (A, B)

---

## 2. Findings

### F1. A write is confirmed before it is on disk

- **Evidence: A.** Consequence *inferred*, not reproduced.
- **The path of one PUT:** `putOne` calls `s.store.WriteWALs()` and then returns success
  (`adapters/repos/db/shard_write_put.go:93`). That reaches `writeWAL`, which only calls `flushBuffers`
  (`lsmkv/memtable.go:745-749`). `flushBuffers` is `cl.writer.Flush()` (`lsmkv/commitlogger.go:445-446`). There is no fsync.
- **When the fsync happens:**

| State of the bucket's WAL | When it is synced |
|---|---|
| 4 KiB or smaller | On the flush cycle, every 0.1 s to 5 s (`lsmkv/bucket.go:2106-2108`, `memtable.go:857`, `cyclemanager/interval.go:39-40`) |
| Larger than 4 KiB | Only when the memtable is switched: 60 s after its first write, or when it is full (`bucket.go:2083-2086`, `usecases/config/environment.go:2237`) |

- So a **busy** bucket has a longer unsafe window than a quiet one.
- **Still true:** yes, on `main`, v1.41.3 and v1.40.12 (same code read at both tags). I found no setting to sync per write.
- **What the docs say:** "Each write operation is immediately persisted and also tolerant to application and system
  crashes." ([storage docs](https://docs.weaviate.io/weaviate/concepts/storage), line 13 of the page source.) The code does
  not support this for a system crash.
- **Who is hurt:** single-server users after a power cut, kernel panic or lost VM. Rare, but silent. Replication hides it
  in a cluster. We have no cluster, so we cannot use that defence.
- **Limit of this finding:** Linux often writes dirty pages back by itself within about 30 s, so the real window is
  usually shorter than 60 s. I did not measure it.
- **Who solves it:** databases that use *group commit* (many waiting writes share one fsync).
- **For us:** offer named levels per write, with an honest default. Return the level that was reached.

### F2. The HNSW log has no fsync per batch, and nothing repairs the gap

- **Evidence: A** for the code. The lost-vector consequence is *inferred*.
- `hnswCommitLogger.Flush()` does not sync. Its comment gives the reason: "the index is rebuilt from the object store on
  any unclean shutdown" (`vector/hnsw/commit_logger.go:693-703`).
- **I looked for that rebuild and did not find it.**
  - Startup truncates a torn log, writes one Info line and continues (`vector/hnsw/startup.go:112-118`).
    `RecoveredFromCrash` has no other reader.
  - `FillQueue` and `RepairIndex` are the only functions that refill the index. Neither is called at startup.
  - `RepairIndex` is reached only from `/debug/index/repair/vector`, and it is a no-op when async indexing is off
    (`shard_async.go:228-236`). Async indexing is off by default.
- **History:** [PR #11385](https://github.com/weaviate/weaviate/pull/11385) (merged 2026-05-22, shipped in v1.39.0) removed
  the fsync. It cut a slow-disk import from 49.4 s to 41.1 s. The safety argument in the PR is the same false claim.
- **Result after a power cut:** the object can exist, and `GET` can return it, but vector search never finds it.
- **Still true:** yes, `main`, v1.41.3 and v1.40.12.
- **Related risk:** the document-ID counter is not synced either: "neither is fsynced" (`hnsw/compact/loader.go:366-367`).
  I found no startup check that raises the counter above the highest stored ID. An ID could be reused. *Inferred.*
- **For us:** store in the index the position of the last log record it contains. On open, replay everything after it.
  Then the index may lag, but it can never have a silent hole. Never justify a missing fsync with an untested recovery path.

### F3. Concurrent updates cut live objects out of the vector index

- **Evidence: B**, reproduced by the fix author. [Issue #13609](https://github.com/weaviate/weaviate/issues/13609)
  (2026-10-26, v1.38.15), [PR #13693](https://github.com/weaviate/weaviate/pull/13693).
- **Report from production:** 9 readable objects, `limit: 5`, no filter. The three replicas returned 1, 0 and 1 results.
  There was no error.
- **Reproduction:** 8 writers update the same 9 objects, then each object is searched with its own vector.

| Version | Runs that lost objects |
|---|---|
| v1.38.15 | 22 of 600 |
| `main` | 12 of 600 |
| PR #13693 | 0 of 800 |

- **Root cause:** an insert links only to live nodes. If it can reach only tombstones, it gets no links and returns no
  error. Tombstone cleanup never visits it again.
- **Still true:** yes. Both the issue and the PR are open. `HasGhost`, the fix's function, is absent at this commit.
- **No repair for old damage:** [#13698](https://github.com/weaviate/weaviate/issues/13698) (open) says the working fix is
  to delete and reinsert the objects.
- **For us:** treat "every live node is reachable" as a rule that we test. An insert that ends with zero links on a
  non-empty graph is an error. Our first concurrency test should be "update the same few objects from many threads, then
  find each one with its own vector".

### F4. A batch that times out can report success for objects that were never indexed

- **Evidence: A** for the inverted check. The client-visible effect is **B**
  ([#10805](https://github.com/weaviate/weaviate/issues/10805), 2026-03-18, v1.32.5).
- `checkContext` must mark every object *without* an error when the request has timed out. It does the opposite:
  `if err == nil { // already has an error, ignore` then `continue` (`shard_write_batch_objects.go:473-489`).
- The caller then skips vector indexing and returns (`:271-276` and `:297-302`). The objects are already stored, and their
  error entries stay empty.
- **Still true:** yes, `main`, v1.41.3 and v1.40.12. A fix, PR #10888, was closed without a merge on 2026-03-30.
- **Who is hurt:** users who import large batches under CPU load. This is when timeouts happen.
- **Not checked:** what each API layer returns to a client after the timeout.
- **For us:** once a write is in the log, a timeout must not cancel the index step. Cancel only before the log append.

### F5. One write goes to many logs, with no atomic commit

- **Evidence: A.** `WriteWALs` loops over every bucket and flushes each WAL in turn (`lsmkv/store.go:378-396`). The HNSW log
  is another separate file. The source says so: "This does not make a batch atomic" (`lsmkv/memtable.go:742`).
- A crash between two flushes leaves the object store, the property indexes and the vector index at different points.
- **Known result:** [#8622](https://github.com/weaviate/weaviate/issues/8622) (v1.31.0) and
  [#9276](https://github.com/weaviate/weaviate/issues/9276) (v1.30.17). A kill during import made the next start panic,
  because the graph had a node whose mapping was in another log. The maintainers reproduced it for multi-vector collections.
- **Now:** the panic is gone from the code. #8622 is still open on GitHub. The repair is to drop the node from the graph and
  log an error (`hnsw/startup.go:430-452`). So the crash became a missing search result.
- **Cost:** a PUT does one buffer flush per bucket. The number of files grows with the number of indexed properties.
- **For us:** one log per collection, one sequence number, one checksum per batch. Every index is derived from that log.
  This single choice removes F2, F5 and most of F6.

### F6. Changing an index online is very hard when the store was not built for it

- **Evidence: A** for the size and status, **B** for the bugs.
- **What was asked:** [#2359](https://github.com/weaviate/weaviate/issues/2359) "Reindex API" (2022, 69 reactions).
- **What shipped:** a preview in v1.38. In v1.41 it is still a preview and off by default
  (`docs/runtime-reindex.md:80`, `RUNTIME_REINDEX_ENABLED`). It covers **property indexes only**.
- **Size:** 14,058 lines of code and 30,865 lines of tests in `adapters/repos/db/*reindex*`, plus a 1,979-line design doc.
- **Silent wrong results found on the way:**

| Issue | What happened | State at this commit |
|---|---|---|
| [#12640](https://github.com/weaviate/weaviate/issues/12640) | 2 of 1,500 updates missing from a range index on one replica after a restart. No error. | Open. v1.41.0 merged a fix for a similar loss ([#13755](https://github.com/weaviate/weaviate/pull/13755)). No link proves it is the same bug. |
| [#12575](https://github.com/weaviate/weaviate/issues/12575) | Cancel, then restart: new-format data under the old schema. Every query on it is silently wrong. | Open, but the code was replaced. Load now asks the task's status and discards cancelled work (`inverted_reindex_reconcile.go:911-919`). Not run. |
| [#12636](https://github.com/weaviate/weaviate/issues/12636) | Building an index for some tenants told all tenants that it existed. | Open, but the missing check is present (`reindex_provider.go:2456-2463`). |
| [#12641](https://github.com/weaviate/weaviate/issues/12641) | The schema changed before every shard was rebuilt. | Open. Not checked in code. |

- **A dead end that the docs admit:** for one damaged state, "There is currently no supported way to make this shard writable
  again without losing data" (`docs/runtime-reindex.md:1122`).
- **Root cause:** two sources of truth, the files and the schema, changed in two steps.
- **For us:** a single server avoids the cluster half of this. Keep one manifest file that names both the schema version and
  the index files. Build the new index beside the old one, replay the log into it, then replace the manifest once.

### F7. What users still cannot change

- **Evidence: A.** `hnsw/config_update.go:36-83`, `usecases/schema/parser.go:633-687`, `openapi-specs/schema.json`.

| Change | Possible in v1.41? |
|---|---|
| Search settings (`ef`, filter strategy, flat cutoff) | Yes, live |
| Add a property or a named vector | Yes |
| Turn compression on | Yes |
| Drop a named vector's index | Yes, general release in v1.40 |
| Add, drop or rebuild a property index; change tokenization | Preview, off by default |
| `distance`, `efConstruction`, `maxConnections` | **No.** Create a new collection and import again |
| Vector index type (for example HNSW to HFresh) | **No** |
| Embedding model settings, shard count | **No** |
| Rename or delete a property ([#2848](https://github.com/weaviate/weaviate/issues/2848), 60 reactions) | **No** endpoint exists |
| Batch partial update ([#2124](https://github.com/weaviate/weaviate/issues/2124), 110 reactions) | **No** endpoint exists. One user reported about 20 h for 400,000 updates |

- **A rebuild for vector indexes is being built.** `vector_index_rebuilder.go:34-100` builds a candidate beside the live
  index, keeps new writes in a queue, replays them and switches. At this commit nothing outside its tests calls it.
- **Workaround today:** collection aliases, so that an application can move to a new collection.
- **For us:** keep the raw vectors, always. Then every index setting can change by a rebuild. A new embedding model is a new
  named vector, filled beside the old one.

### F8. Deleted data stays on disk, and reclaiming it conflicted with crash safety

- **Evidence: A** for the behaviour. **B** for the crash bug, which has a test.
- **Tombstones in the object store are kept forever** (`shard_init_lsm.go:193`, `segment_group_compaction.go:463`).
- **Old bytes go away only when two segments merge.** Merges need neighbours of the same level. The doc comment says a set of
  segments can wait with no pair until new data arrives (`segment_group_compaction.go:52-55`). A deleted object in the
  oldest and largest segment can stay for an unlimited time.
- **The cleaner that fixes this is off by default** (`usecases/config/config_handler.go:1360-1362`).
- **The cleaner lost live data.** It renamed the good file away before it renamed the new file in. A crash between the two
  steps made startup delete both copies ([#12141](https://github.com/weaviate/weaviate/pull/12141)).
  [#12156](https://github.com/weaviate/weaviate/pull/12156) fixed it on 2026-07-15 (v1.39.0) with one atomic rename.
- **Who is hurt:** anyone with a legal duty to erase data.
- **For us:** give a deadline for physical removal and a call that reports it. Never move a live file away first. Write the
  new file, sync it, then replace the manifest in one step.

### F9. Cleaning deleted vectors out of HNSW is a full scan of the graph

- **Evidence: A** for the scan, **B** for the times.
- Every 5 minutes (`entities/vectorindex/hnsw/config.go:26`), if at least one tombstone exists, workers visit every node ID
  from 0 to `len(h.nodes)` (`hnsw/delete.go:527-600`). The default minimum is 0 (`delete.go:503-511`).
- **An update with a new vector is also a delete.** It takes a new document ID and tombstones the old one
  (`shard_write_put.go:981-985`). IDs are never reused (`shard_init_lsm.go:232-233`), so the scan range grows with the number
  of writes, not with the number of live objects.
- **Times from [#8914](https://github.com/weaviate/weaviate/issues/8914)** (v1.32.2, a test of 50,000): 2 m 13 s normally, and
  **1 h 1 m 50 s** if the server restarted first. Fixed 2025-12-09: 1 m 57 s after a restart.
- **For us:** repair the neighbours at delete time, or use small sealed index segments and rewrite a segment when it has too
  many deletes. Reuse internal IDs, with a generation number so that an old reference is detected.

### F10. Damaged files are not detected by default

- **Evidence: A.**
- Segment files have checksums, but Weaviate checks them only if
  `PERSISTENCE_LSM_ENABLE_SEGMENTS_CHECKSUM_VALIDATION` is set (`environment.go:588-589`, `lsmkv/segment.go:343`). I did not
  find this variable on the public settings page.
- **[#10251](https://github.com/weaviate/weaviate/issues/10251):** a file shorter than its header still panics
  (`segment.go:334`). A `recover` turns the panic into an error, so the harm is small. Open. The fix, PR #10786, was closed
  without a merge.
- **[#12280](https://github.com/weaviate/weaviate/pull/12280)** (open): some damaged headers open without an error and then
  "silently read empty for real data". The upper bound is now checked (`segment.go:358`). The lower bound in `ParseHeader` is
  not (`segmentindex/header.go:117-134`).
- **[#12281](https://github.com/weaviate/weaviate/issues/12281):** one damaged object segment can leave a server that is
  alive but never ready. The chain is still in the code: `panic("error restoring database")` (`cluster/store.go:1385`) runs
  inside a wrapper that recovers panics (`configure_api.go:874`), so neither `success()` nor `failure()` runs.
- **A damaged WAL is replayed up to the damage, then deleted.** The loss is one Error log line
  (`lsmkv/bucket_recover_from_wal.go:236-243`, `:506`).
- **For us:** checksum every block and check it on every read from disk. Keep a damaged log, do not delete it. Return a
  typed error from `open()`. Never recover from a panic and continue.

### F11. Since v1.39, a damaged HNSW snapshot means "restore from backup"

- **Evidence: A** (`hnsw/compact/loader.go:170-178` returns the error) and the
  [storage docs](https://docs.weaviate.io/weaviate/concepts/storage): "because the commit logs the snapshot covers have
  already been removed, nothing remains on the node to replay in its place."
- The object store still holds every vector. The index is derived data, yet its damage needs a backup.
- v1.31 to v1.38 discarded the bad snapshot and replayed the full log. So this is a step back in safety for faster restarts.
- **For us:** a damaged index must never stop the database. Serve exact search from the stored vectors, say so in the
  response, and rebuild in the background.

### F12. Users have no signal for search quality

- **Evidence: A.** The word "recall" does not appear in `docs/metrics.md` (564 lines).
- Weaviate can compute the unreachable nodes (`hnsw/index.go:1126-1172`), but only through `/debug/stats/collection/`.
- F3 shows the price: the user found the fault with a hand-written script that searched each object by its own vector.
- **For us:** sample live queries, run them exactly in the background, and publish the measured recall. Also publish
  "live objects minus reachable objects". That number must be 0.

### F13. Memory: the default keeps every full vector in RAM

- **Evidence: A** for the defaults, **C** for the formulas.
- The docs give "Memory usage = 2 * (the memory footprint of all vectors)"
  ([resources](https://docs.weaviate.io/weaviate/concepts/resources)). One million vectors of 384 dimensions need about 2.2 GB.
- The cache limit is 1e12 objects, so in practice there is no limit. Compression is off by default
  (`environment.go:679`; the docs say `none`).
- If the cache fills, "Weaviate drops the whole cache". Speed falls suddenly, not slowly.
- Work continues on it: vertex size went from 64 to 32 bytes ([#14119](https://github.com/weaviate/weaviate/pull/14119),
  merged 2026-12-11). HFresh, a disk-based index, became general release in v1.38.
- **For us:** set a memory budget in bytes at open, and obey it. Evict single blocks, never everything.

---

## 3. Worth copying

1. **Filtered search with an exact path for small filters. This is the best thing to copy.** Weaviate resolves the filter
   first. If fewer than 40,000 objects match, it searches them exactly (`hnsw/search.go:137-141`,
   `entities/vectorindex/hnsw/config.go:34`). Above that it picks a graph strategy:
   - ACORN when at most 40% of objects match (`search.go:319-333`, `environment.go:48`). If a neighbour fails the filter,
     ACORN looks at that neighbour's neighbours. This keeps the graph connected.
   - A normal walk when more match.
   - Up to 10 extra start points taken from the matching objects (`search.go:1275-1320`).
   - Maintainers report up to 10 times more speed when the filter and the query are unrelated
     ([blog](https://weaviate.io/blog/speed-up-filtered-vector-search), 2024-11-19, level C).
2. **Safe replacement of files.** `SafeFileWriter` writes a temporary file, syncs it, renames it, then syncs the folder
   (`hnsw/compact/safe_file_writer.go:95-130`).
3. **Log compaction for HNSW.** It merges old logs into sorted files and snapshots, so a restart replays only the tail. Load
   keeps the valid part of a torn log.
4. **A durable queue between the write and the index.** Async indexing gives backpressure and restart. `queue_size` shows the
   lag. We should add what it lacks: the docs say a new object is not visible to vector search until it is indexed. We can
   search the queue exactly and merge the results.
5. **Dropping a vector column as a recorded edit.** The drop is stored in a small side file, and compaction removes the bytes
   (`lsmkv/editops/`). The drop is fast, and it survives a crash.
6. **A record per index build** that names each folder it touches, in place of marker files. They moved to this in v1.41
   after marker files failed (`docs/runtime-reindex.md`, opening note).
7. **The test culture.** See the next section.

### The test suite

| Part | Lines |
|---|---|
| Main Go code, not generated | 436,581 |
| Generated Go code | 287,875 |
| `_test.go` files beside the code (2,119 files) | 791,898 |
| `test/` folder (acceptance tests and helpers, Go) | 202,045 |
| Python acceptance tests | 15,768 |

Tests are about 2.3 times the hand-written main code. There are 10,390 test functions, 275 benchmarks and 7 fuzz tests.

- **Layers:** unit tests; integration tests behind a build tag (218 files); acceptance tests that start real containers. CI
  splits them into many parallel jobs through `test/run.sh`.
- **Where the weight is:** `lsmkv` has 69,217 test lines for 36,170 code lines. `hnsw` has 44,142 for 22,892.
- **Good crash tests:** `hnsw/compact/crash_recovery_test.go` has 29 tests, most of them for torn, truncated and garbage files. A
  replaceable file system (`TestFS`, `vector/common/fs.go:103`) can inject faults. At least 7 acceptance files use SIGKILL.
- **A separate public repo**, [weaviate-chaos-engineering](https://github.com/weaviate/weaviate-chaos-engineering), kills the
  server with `kill -9` at random during a 600,000-object import. Another script compares recall before and after a restart.
- **The gap that matters to us: no test I found drops data that was not synced.** `kill -9` keeps the operating system's
  memory, so it can never catch F1 or F2. The words "power loss" appear in two comments in one test file (`queue_test.go`).
- The strict recall test (0.99 or higher) has the build tag `benchmarkRecall`, and I did not find that tag in `test/run.sh` or
  the pull request workflow. A compression recall test (above 0.9) has no such tag.
- **For us:** copy the file-system interface on day one. Make a fake that throws away unsynced bytes, reorders renames and
  tears the last write. Run every storage test on it. This is cheap for us now and expensive for them later.

---

## 4. Evidence against our working ideas

1. **"Confirmed writes can be lost."** *Partly wrong.* A process crash or `kill -9` does not lose a confirmed write, by the
   code (F1) and by their chaos tests. Only a power cut or a kernel crash does. We must say "power loss", not "crash".
   Also, two worse losses need no crash at all (F3, F4).
2. **"Deletes conflict with crash safety."** *Supported, but solvable.* The conflict was one wrong rename order, fixed with one
   atomic rename (F8). It is not a deep conflict. The harder part is the cost of cleaning the graph (F9).
3. **"Schema and index changes are painful."** *Supported, but not the top request.* The five open issues with the most
   reactions are Windows support (165), batch partial update (110), reindex (69), scaling (60) and change or delete a
   property (60). Two of the five are about this. The pain is also shrinking. Dropping a vector index shipped in v1.40, and property reindex is in preview.
   By the time we ship, this may not set us apart from Weaviate.
4. **"Filtered search silently returns too few results."** *Mostly wrong for the search algorithm.* Small filters are exact.
   I found no open issue that shows ACORN returning too few results. An HFresh bug did hide the exact nearest neighbour under a
   filter in v1.36 to v1.39 ([#13121](https://github.com/weaviate/weaviate/pull/13121), fixed 2026-09-21). The silent short
   results came from **indexes out of step with the data** (F6), not from the graph walk. Our idea should be reworded.
5. **"Users cannot tell when recall drops."** *Supported* (F12). No evidence against it, after I read `docs/metrics.md`, the
   debug handlers and the monitoring package. The unreachable-node count exists, but only as a debug page.
6. **"Memory is a top complaint."** *Weak support here.* No memory issue is among the 30 open issues with the most reactions.
   The highest open memory issue I saw, [#5071](https://github.com/weaviate/weaviate/issues/5071), has 1 reaction. Reactions
   favour feature requests, so this does not prove that memory is fine.

**A fault that matters more than several of ours:** *silent disagreement between the stored data and an index.* It causes F2,
F3, F4, F5 and F6. The user sees no error and gets fewer results. I suggest this as the main problem we solve.

---

## 5. Must decide on day one

1. **One log and one sequence number for all data and all indexes.** Weaviate has one log per bucket. It cannot change this
   without a new storage format.
2. **The meaning of "confirmed".** Choose the default durability level and put the level in the API. Tightening it later makes
   users slower, so no product wants to do it. PR #11385 shows the pull in the other direction.
3. **Each index stores the log position it contains.** This makes a repair automatic, and lag visible.
4. **Raw vectors are the source of truth, and every index can be rebuilt.** This decides F7 and F11.
5. **One manifest, replaced atomically,** that names the files, the schema version and the index versions.
6. **Internal ID policy:** reuse with a generation number, or never reuse. It is part of every index format.
7. **A checksum per block, always checked,** and a format version in every file header.
8. **All disk access through one interface** that a test can replace.
9. **A deadline for physical deletion,** because it shapes how segments merge.

---

## 6. Not checked

- I ran nothing. F1 and F2 are read from code. A power-cut test on a real server would confirm them.
- I did not prove that no rebuild exists. I searched the callers of `FillQueue`, `RepairIndex`, `RecoveredFromCrash` and the
  words "unclean" and "crash" in the non-test code. Replication or a backup may repair a cluster.
- F2 for async mode: a processed queue chunk is removed after an index flush that does not sync. I did not trace the order of
  the deletion and the disk writes.
- #12640, #12641 and #12575: I did not confirm a fix by running the tests. The clone has one commit, so I could not read history.
- HFresh recall, crash behaviour and memory were not studied beyond the release notes.
- "Up to 10 times" for ACORN and the memory formulas are the vendor's own numbers.
- The issue count for memory and filters comes from one GitHub search per topic. It is a sample, not a survey.
- Weaviate Cloud may use other defaults. I read only the open-source defaults.
