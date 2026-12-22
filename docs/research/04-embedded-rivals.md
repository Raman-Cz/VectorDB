# 04. Embedded rivals: zvec, LanceDB, USearch, turbovec

Checked on 2026-12-22. Evidence levels: **A** = read in source, **B** = reported with a reproduction, **C** = claimed.
We read code and issues. We ran none of these products, so no crash or recall result here is our own measurement.

**Versions read**

| Product | Newest stable release | Commits read |
|---|---|---|
| zvec | v0.9.0 (2026-12-07) | v0.9.0 = `af85220`, main = `c0ab61d` (2026-12-22, 40 commits ahead) |
| LanceDB | v0.42.1 (2026-11-30), built on Lance v15.0.0 | lancedb main `d9d39b2`, lance main `1353118` |
| USearch | v2.26.6 (2026-10-25) | v2.26.6 = `a985f77`, main = `6c0fe56` (3.0.0-rc.1) |
| turbovec | 1.1.2 (2026-10-06) | main `c3b043b` |

Terms used below:
- **WAL** (write-ahead log): a file that records each change first, so a crash can be repaired by replaying it.
- **fsync**: the system call that forces data from memory onto the disk. Without it, a power cut can lose the data.
- **Manifest**: the small file that lists which data files make up the database.

## 1. Top 5 findings

1. **zvec v0.9.0 promises that data survives power failure, but no write is fsynced before it is acknowledged.** Main has
   a partial fix that is not released. (A)
2. **LanceDB also skips fsync on local disks by default.** The opt-in switch `local_fsync` is new in Lance v15.0.0. (A, B)
3. **turbovec already ships a crash-safe incremental save, with one fsync per save.** "We are durable" is not unique. (A)
4. **No rival gives a bounded, checkable physical delete.** zvec keeps deleted vectors until more than 30% of rows are
   deleted *and* the user calls `optimize()`. (A)
5. **Stars do not show use.** sqlite-vec has half the stars of zvec and about 170 times the monthly PyPI downloads. The
   real rival is "SQLite plus a vector extension". (A for the counts)

## 2. Findings

### 2.1 zvec: the durability promise is false in the newest release
- **Level:** A (source), B (failing tests in [PR #788](https://github.com/alibaba/zvec/pull/788)).
- **Evidence in v0.9.0:**
  - `README.md:57`: "Write-ahead logging (WAL) guarantees persistence — data is never lost, even on process crash or power failure."
  - `src/db/index/storage/wal/wal_file.h:27`: `uint32_t max_docs_wal_flush{0};`. Nothing outside the WAL files sets it.
  - `src/db/index/storage/wal/local_wal_file.cc:42`: "if max_docs_wal_flush_ is 0, no need flush".
- **Status:** true in v0.9.0. Main changed on 2026-12-16:
  - [#957](https://github.com/alibaba/zvec/pull/957) adds a background fsync every 1000 ms and a manual `sync_wal()`.
  - [#1005](https://github.com/alibaba/zvec/pull/1005) removes the README promise.
  - By default, up to about 1 second of acknowledged writes can still be lost on power failure.
- **Who is hurt:** users who treat zvec as the main copy of their data. A process crash alone (`kill -9`) is mostly handled.
- **Root cause:** speed was the default, and the documents did not state the cost.
- **Who solves it:** SQLite; turbovec's `sync()`.
- **For us:** state the exact guarantee of each write call in the API. Never let the README promise more than a test proves.

### 2.2 zvec: a checkpoint deletes the WAL before its replacement is safely on disk
- **Level:** A, B. This is finding 1 of [issue #789](https://github.com/alibaba/zvec/issues/789).
- **Evidence in v0.9.0,** `src/db/index/segment/segment.cc`: line 2417 fsyncs the WAL. Lines 2425-2494 write the data
  files and the manifest. Line 2498 removes the WAL. None of the new vector or row files is fsynced.
- **Status:** true in v0.9.0 and on main (`segment.cc:3345-3475`). On main, zvec's own code fsyncs only the WAL and the
  delete snapshot. RocksDB files follow RocksDB's own sync rules. Memory-mapped index files use `msync(MS_ASYNC)` (`src/ailego/io/file.cc:604`), which does not wait for the disk.
- **Reproduction:** PR #788 simulates power loss after `flush()` returned OK. It reports "All 78 crash images fail
  verification". It ran on macOS only, on a branch from September 2026. It is still open.
- **Who is hurt:** anyone who loses power near a flush. Old, already flushed data can disappear, not only the last writes.
- **For us:** use one fixed order: write new files, fsync them, fsync the folder, publish the manifest, then delete old files.

### 2.3 zvec: a damaged manifest makes recovery delete good data
- **Level:** A, B (#789 finding 2, reproduced there at `8321c131`).
- **Evidence:** v0.9.0 writes the manifest in place with an unchecked `ofstream` (`version_manager.cc:79-111`). A 0-byte
  manifest still decodes as valid (`manifest_codec.cc:986-1030` on main). Recovery then removes every segment folder that
  the manifest does not list (`collection.cc:2435` and `:2503` in v0.9.0).
- **Status:** v0.9.0 has the full fault. Main is half fixed ([#1013](https://github.com/alibaba/zvec/pull/1013), 2026-12-21):
  - Main writes a `.tmp` file, checks the close, then renames it. This covers the full-disk case.
  - Main does not fsync before the rename and has no checksum (`version_manager.cc:98-153`). A power cut can still leave an
    empty manifest, and the delete-on-open code is unchanged (`collection.cc:2689`, `:2831`).
  - [PR #790](https://github.com/alibaba/zvec/pull/790) has the full fix. It is still open.
- **Root cause:** cleanup code trusts a file that has no checksum. The cleanup was added to fix a small disk leak (#673).
- **For us:** put a checksum on every metadata file. If the manifest is bad, refuse to open and delete nothing.

### 2.4 zvec v0.9.0: a row can vanish after a clean `close()`
- **Level:** A, B ([PR #966](https://github.com/alibaba/zvec/pull/966), which lists the failing cases).
- **Evidence in v0.9.0,** `segment.cc`: `insert()` appends the row to the WAL (line 1069). `internal_insert()` then finds the
  buffer full and calls `flush_unsafe()` (lines 996-997). That call deletes the WAL that holds this row (line 2498). The row
  now exists only in memory. A later `close()` sees no WAL and saves nothing (lines 2412-2413).
- **How often:** the risk window opens once per 64 MiB of buffered rows. The row is lost if it is the last write before
  close, or if the process crashes before the next flush.
- **Status:** fixed on main on 2026-12-11, four days after v0.9.0. **No release contains the fix.**
- **For us:** log a row only after deciding which file it belongs to. Test every rotation boundary with "write one, close, reopen".

### 2.5 zvec: status of every item you asked about

| Item | What it was | v0.9.0 | main `c0ab61d` |
|---|---|---|---|
| dev.to report, [#594](https://github.com/alibaba/zvec/issues/594) | `optimize()` erased crash-recovered rows (551 rows became 0) | **Fixed** (`segment.cc:5049-5053`) | Fixed |
| [#568](https://github.com/alibaba/zvec/issues/568) | `drop_index` left a collection that would not open | **Fixed** (`fts_indexer.cc:151`, `inverted_indexer.cc:116`) | Fixed |
| [#768](https://github.com/alibaba/zvec/pull/768) | WAL records over 4 MiB, and all later ones, skipped in recovery | **Not in release** | Merged 2026-12-14 |
| [#789](https://github.com/alibaba/zvec/issues/789) | the durability audit | **Open** | Partly fixed (2.1 to 2.3) |
| [#790](https://github.com/alibaba/zvec/pull/790) | atomic, checked manifest | **Not in release** | Open |
| [#760](https://github.com/alibaba/zvec/pull/760), [#788](https://github.com/alibaba/zvec/pull/788) | crash and power-loss tests | **Not in release** | Open, so the project's CI does not run them |
| [#800](https://github.com/alibaba/zvec/issues/800) | crash while creating a WAL makes the collection unopenable | **Open** | Open (`local_wal_file.cc:368-376`) |
| [#993](https://github.com/alibaba/zvec/issues/993) | merge runs out of memory at 8 million vectors | **Open** | Open |
| [#586](https://github.com/alibaba/zvec/issues/586) | one writer plus many readers | **Open** | Open, "on our roadmap" |

**The `optimize()` follow-up.** The [second post](https://dev.to/obataka/postmortem-silent-data-loss-in-an-in-process-vector-store-and-the-case-for-durable-execution-16i2)
(2026-07-21) names the cause: recovery closed the WAL handle, so `optimize()` thought there was nothing to save.
[PR #600](https://github.com/alibaba/zvec/pull/600) fixed it on 2026-07-17. By git history v0.6.0 does not contain the fix
and v0.7.0 does. That author did not rerun the original script on a fixed release. Neither did we.

### 2.6 LanceDB: local writes are not fsynced by default
- **Level:** A, B ([lance #9608](https://github.com/lance-format/lance/issues/9608)).
- **Evidence:** a production dataset had five zero-length files, including its two newest manifests. The table would not
  open. A SQLite database on the same disk still had the matching row. The reporter had not confirmed what stopped the machine.
- **Fix:** [#9609](https://github.com/lance-format/lance/pull/9609) (merged 2026-10-28) adds the option `local_fsync`,
  "defaulting to `false`". See `object_store.rs:2542-2548` and `object_writer.rs:1185-1224`.
- **Status:** the option is in Lance v15.0.0, which LanceDB v0.42.1 uses. Lance v14.0.3 has no such option.
  The LanceDB [storage page](https://docs.lancedb.com/storage/configuration) does not mention it.
- **What LanceDB does right:** the atomic manifest commit means an interrupted process leaves the old version intact.
- **For us:** two of the four rivals chose speed and left the user uninformed. Our default must be the safe one, with the
  measured cost printed next to it.

### 2.7 Deletes: all four hide the row, and none proves the bytes are gone

| Product | What delete does | When the bytes go | Level |
|---|---|---|---|
| zvec v0.9.0 | marks a bitmap | only in a user-called `optimize()`, and only if over 30% of the whole collection is deleted. Otherwise: "Merge segments while preserving deleted rows" (`collection.cc:1146-1148`, `:1181`) | A |
| LanceDB | writes a new version with a deletion file | after compaction (over 10% deleted) **and** pruning of versions older than 7 days (`optimize.rs:344-348`, `:540`; `compaction.md:40`) | A |
| USearch v2.26.6 | changes the key to a "free" marker (`index_dense.hpp:1668-1672`) | when the slot is reused. `save()` still writes the deleted vectors (`:1177-1181`) | A |
| USearch 3.0.0-rc.1 | not available: "No deletions in the C ABI yet" (`README.md:329`) | rebuild the index | A |
| turbovec 1.1.2 | moves the last row into the hole. The change rides in the commit header (`io_v7.rs:50-69`) | a later `sync()` overwrites the hole. We did not check copies left past the end of live data | A |

- **Who is hurt:** anyone with a legal duty to erase data. We found little user demand for this in the four trackers.
- **Related bug:** in zvec v0.9.0, `delete_by_filter` leaves the key blocked, so the same ID cannot be inserted again
  ([#988](https://github.com/alibaba/zvec/issues/988), open, B).
- **For us:** this is a real gap. It must be designed in, because it decides the segment and WAL lifetime rules.

### 2.8 Several processes: LanceDB is ahead, and each has a trap

| Product | One writer and live readers in other processes? | Trap |
|---|---|---|
| zvec v0.9.0 | **No.** A writer takes an exclusive file lock, and readers take a shared one (`collection.cc:2706-2716`) | after a crash, a reader cannot open until a writer has opened and closed the collection (`segment.cc:4944-4953`) |
| LanceDB | **Yes**, through versions. Several writers too | open handles do not see other processes' writes by default (`connection.rs:1983-1987`) |
| USearch | read-only views of a saved file | no live updates |
| turbovec | **No.** "One writer per path" (`docs/api.md:398`) | a second writer is detected, not prevented |

- LanceDB [#3377](https://github.com/lancedb/lancedb/issues/3377) (B, reported on 0.27.2, still open): `mergeInsert` from stale
  handles made duplicate rows with no error. A maintainer says `readConsistencyInterval: 0` fixes the serialized case. Two
  writers that insert the same new key at the same time can still create duplicates. We did not retest on v0.42.1.
- In zvec #586, users ask for "a stable snapshot plus refresh". SQLite's WAL mode is the model they name.
- **For us:** one writer plus many snapshot readers is the most useful target. It needs a manifest that readers can follow safely.

### 2.9 Search quality can fail silently
- **zvec [#975](https://github.com/alibaba/zvec/issues/975)** (B, open, reported at `af85220` = v0.9.0): the Vamana index with
  inner product gives recall@10 of 0.015. The same data gives 1.000 with L2. No error is raised. The team confirmed it on 2026-12-18.
- **zvec [#786](https://github.com/alibaba/zvec/issues/786)** (B, open): 16-bit cosine search gives 0.965 instead of 0.998, but only
  on CPUs with AVX-512 FP16. So one index returns different results on different machines.
- **turbovec [#309](https://github.com/RyanCodrai/turbovec/issues/309)** (B, open): sparse data falls from 0.91 to 0.27 recall@1 when
  the dimension changes from 2048 to 2056. Dense embeddings are not affected.
- **turbovec #562** (fixed in 1.1.2): the new default search lost recall on medical embeddings. A user found it, not the tests.
- **Default recall in LanceDB:** probing aims at a "95% mean" for choosing partitions. The guide says these targets "are not
  guarantees for each query, dataset, or final Recall@k" (`vector_search.md:280-304`, also in v15.0.0). (A)
- **For us:** ship a built-in check that compares index results with an exact scan on the user's own data. Run every metric,
  data type and CPU path through the same recall test.

### 2.10 Memory hurts most during merges and index builds
- **zvec [#993](https://github.com/alibaba/zvec/issues/993)** (B, v0.9.0, open): building 8 million × 512 dimensions works with a 6 GB
  peak. Adding or deleting 10,000 rows and then merging needs about 22 GB and fails. The merge copies every vector into memory.
- **LanceDB [#767](https://github.com/lancedb/lancedb/issues/767)** (B, from 2024): 20 million × 768 dimensions ran out of memory
  while indexing. It is the most-commented issue in our sample (25 comments). Its last update was June 2024, so it may be outdated.
- **Search memory is largely solved:** turbovec claims 4 GB for 10 million × 768 (C). zvec has PQ, RaBitQ and DiskANN.
- **For us:** set one memory budget that covers merges too. Test "insert 1%, then merge" under a hard memory limit.

### 2.11 LanceDB: failed background work can fill the disk
- **Level:** B ([lance #7207](https://github.com/lance-format/lance/issues/7207), lancedb 0.30.1, still open).
- **Evidence:** a table with 3.5 GB of live data grew from 26 GB to 71 GB in one day. Each `optimize()` that lost a commit
  race left about 6.6 GB behind. Default cleanup keeps such files for 7 days, because it cannot tell who owns them.
- **For us:** record a merge's planned output files before writing them. Recovery then knows what is safe to delete. This also
  avoids zvec's opposite mistake in 2.3.

### 2.12 LanceDB: an older version can silently damage a newer file
- **Level:** B ([lance #13320](https://github.com/lance-format/lance/issues/13320), 2026-12-21, open, labelled `critical-fix`).
- **Evidence:** Lance 15.0.0 compacts a table written by 17.0.0-beta.3. Text search then returns 0 rows. The issue says
  15.0.0 "is not fenced out", and that a later release "can't protect 15.x, which has already shipped".
- **For us:** put "you must understand these features to read" and "to write" flags in the first file version we ship.

### 2.13 Changing the schema or the embedding model
- **zvec v0.9.0** (A): `add_column` and `alter_column` accept numeric scalar fields only (`collection.cc:1239-1246`, `:1265`,
  `:1299`). You cannot add a second vector column. A new embedding model needs a new collection.
- **USearch and turbovec** (A): one vector per ID, with fixed dimensions. They have no schema.
- **LanceDB** (A): adding columns is a core feature (`docs/src/guide/data_evolution.md`). This is the model to copy.
- **For us:** allow several named vector columns per row from day one. A model change then becomes "add, fill, switch, drop".

### 2.14 What USearch is, and where it is going
- **v2.26.6** (A) is an index, not a database. `save()` opens the target with `fopen(path, "wb")` (`index.hpp:1942`), so it
  destroys the old file first. It has no fsync and no rename. A crash during save can lose both copies.
- **v3** (A, release candidate) rewrites this. It fsyncs and renames the manifest (`safegraphs_format.hpp:1072-1085`) and uses
  `F_FULLFSYNC` on Mac (`blocking_files.hpp:196`). It adds GPU and NVMe search, and a `health` call that reports how many
  entries a search can reach.
- **v3 also removes things:** no deletes in the C ABI, no `f32` storage, and memory-mapped views return "unsupported"
  ([#859](https://github.com/unum-cloud/USearch/issues/859)).
- **For us:** do not compete with USearch on raw speed. ClickHouse, DuckDB and ScyllaDB already embed it.

### 2.15 What turbovec is, what it lacks, and why it grew
- **What it is** (A): a Rust and Python library that stores vectors at 2 or 4 bits per dimension and scans all of them.
- **What it does not do** (A, from its README and API docs): no graph index, no server, no metadata filter language (you pass a
  list of allowed IDs), and no original vectors. Dimensions must be a multiple of 8.
- **A gap in its integrations:** text and metadata sit in a separate JSON file. A crash between the two renames leaves a new
  index beside old text (`_persist.py:368-372`). Three of the four integrations detect the mismatch and refuse to load.
- **Why it grew** (our inference; GitHub did not let us read the star history):
  - Google's TurboQuant post reached 576 points on Hacker News on 2026-03-25. The repository was created on 2026-03-26.
  - Its headline is one concrete number: "31 GB of RAM as float32. turbovec holds them in 4 GB".
  - It needs no training step and installs with one command. A second Hacker News post reached 302 points on 2026-08-18.
- **Limits of that success:** one account wrote about 364 of 376 commits. The last push was on 2026-10-07. Hacker News commenters
  link to a public dispute about the TurboQuant paper on [OpenReview](https://openreview.net/forum?id=tO3ASKZlok).

**Stars compared with use (2026-12-22).** PyPI counts include CI machines and indirect installs, so read them as rough sizes.

| Project | GitHub stars | PyPI downloads, last month |
|---|---:|---:|
| sqlite-vec | 8,316 | 8,121,120 |
| LanceDB | 12,122 | 5,416,152 |
| USearch | 4,437 | 773,633 |
| Qdrant Edge (`qdrant-edge-py`) | part of the Qdrant repository | 49,282 |
| zvec | 16,363 | 47,403 |
| turbovec | 17,602 | 39,131 |

## 3. Worth copying

- **turbovec's commit design** (`io_v7.rs:19-48`). Two header slots take turns. Each header holds a checksum of the data that its
  save wrote. A header that reaches disk before its data is detected, so one fsync is enough.
- **turbovec's delete design** (`io_v7.rs:50-69`). A delete is recorded as "this slot now holds these bytes". Replaying it twice is
  harmless.
- **turbovec's README section "When to use something else".** It states limits and exact recall figures.
- **zvec PR #788's test method.** A small shim records what each fsync made durable, then builds the possible disk states after a
  power cut. zvec [#800](https://github.com/alibaba/zvec/issues/800) uses a second method: kill the process before file operation *n*, for every *n*.
- **zvec's `sync_wal()`** (main, #957). One fsync serves all waiting callers, and it runs outside the write lock.
- **LanceDB's versions.** Readers get a stable snapshot, and an interrupted write changes nothing.
- **LanceDB's `search_effort`.** The user picks a quality target instead of a raw probe count.
- **USearch v3's `health` call.** It reports graph entries that no search can reach.

## 4. Evidence against our working ideas

| Idea | Evidence against it |
|---|---|
| 1. Confirmed writes can be lost | True for zvec and LanceDB defaults. **But turbovec's `sync()` is durable, sqlite-vec stores its data in SQLite, and LanceDB has a switch.** zvec's team is closing the gap: at least 5 durability fixes merged between 2026-12-11 and 2026-12-21. Demand looks weak: issue #789 has 0 reactions and 2 comments. zvec's most-upvoted requests are Windows support (9), text search (7) and an old-CPU crash (5). |
| 2. Deleting for real conflicts with crash safety | **The conflict is solvable.** turbovec does both with replayable delete records. Slow physical deletes in zvec and LanceDB are cost and versioning choices. |
| 3. Schema and model changes are painful | True for zvec, USearch and turbovec. **LanceDB handles column changes well.** |
| 4. Filtered search returns too few results | **Mostly weak for these four.** LanceDB filters before the search by default (`query.rs:591`). USearch fixed its early exit ([#751](https://github.com/unum-cloud/USearch/issues/751), see `index.hpp:4754`). turbovec scans the allowed IDs. We did not test zvec's filtered recall. |
| 5. Users can't tell when recall drops | Strongly supported (2.9). **Partial answers exist:** LanceDB's calibrated target and USearch v3's `health`. We found no product here that measures recall on live user data. |
| 6. Memory is a top complaint | **Half true.** Search memory is well served. Merge and build memory still fails (2.10). |

**Faults that matter more than our list suggests**
- **Install and platform problems.** Old CPUs, Windows and missing packages are among the top items in the zvec and sqlite-vec trackers.
- **Background merges.** They cause the memory failure (2.10), the disk growth (2.11) and the zvec `optimize()` loss (2.5).

## 5. What is left for a new embedded engine to win on?

**Short answer: something, but it is narrow. It is trust, not speed.**

**Already lost. Do not lead with these:**
- **Speed.** USearch, zvec and turbovec have years of CPU-specific code, and USearch v3 adds GPUs.
- **Small memory.** turbovec's headline already owns this.
- **"Embedded" or "the SQLite of vectors".** zvec launched with this line. sqlite-vec really is SQLite.
- **"We are durable", alone.** turbovec has it for a flat index. zvec will probably reach it within a few releases (our guess).

**Still open. None of the four has all of these:**
1. **Proven durability across everything at once.** One commit covers the vector, the metadata, the text and the index. A public
   power-loss test suite runs on every change. turbovec proves only its index file. zvec's suite is an unmerged PR.
2. **Delete with a deadline and a receipt.** The engine reports when the bytes left every file. None of the four offers it.
3. **A recall check on the user's own data,** with a warning when quality drops. It would expose faults such as zvec #975.
4. **One writer plus many live reader processes, with safe defaults.** zvec lacks it. LanceDB has it, with stale reads by default.
5. **Embedding-model change without downtime,** in a small C++ library. Only LanceDB is close.

**The honest risks:**
- These are reasons to *trust* a database. They are weaker reasons to *try* one. The projects that grew led with one speed or memory number.
- **sqlite-vec is the bar.** It uses SQLite's transactions, and its stable release scans every row. turbovec reports 0.13 to 0.25 ms
  per query at 100,000 vectors on 8 cores, in batches of 1,000 (C). Below roughly that size, few users need our index at all.
- **Qdrant Edge** now puts Qdrant's engine in a library with a WAL (`lib/edge` in the Qdrant repository). It could take the
  "serious embedded" position.
- If item 1 is our only claim, the time window is short.

**Our recommendation:** build items 1, 2 and 3 as one promise: "you can check that it kept your data, erased your data and found
your data". Publish the tests, and run them against rivals too. That evidence is harder to copy than a feature.

## 6. Must decide on day one

1. **What "OK" means for a write,** and the default. Changing a default from fast to safe later looks like a slowdown.
2. **The commit point.** Choose one atomic step that covers vectors, metadata, text, deletes and index files.
3. **Checksums and a "refuse to open, delete nothing" rule** for every metadata file.
4. **Reader and writer feature flags** in the file header (2.12).
5. **Stable row IDs that are never reused** while an old file can still refer to them. Issue #789 lists ID reuse as a wrong-row risk.
6. **Delete lifetime rules:** how long old segments, WAL files and snapshots may keep a deleted vector.
7. **Several vector columns per row,** each with its own dimension and model name.
8. **The process model:** the lock type, and how a reader finds a new version.
9. **One memory budget** that merges must also obey.
10. **Mac behaviour.** Plain `fsync` does not empty the drive cache on a Mac. `F_FULLFSYNC` does. zvec main uses plain `fsync`
    (`file.cc:443`).

## 7. Not checked

- We ran no product. Every "lost data" claim comes from source reading or from the linked reports.
- We did not test whether `local_fsync` passes correctly through LanceDB's own `connect()` call.
- We did not measure LanceDB's default recall or memory. We quote its documents and source.
- We did not confirm that #3377 or #767 still happens on LanceDB v0.42.1.
- We read only a small part of Qdrant Edge and sqlite-vec, because they were outside the four named products. In particular, we did
  not trace when Qdrant Edge fsyncs its WAL, or whether sqlite-vec erases deleted vectors.
- Issue lists were sampled: up to 300 open and 300 closed items per repository, pull requests included, sorted by comments.
- turbovec's crash-safety claim is from reading its design and commit code. We saw its fault tests but did not run them.
- We did not check how any of the four behaves on Windows after a power loss.
