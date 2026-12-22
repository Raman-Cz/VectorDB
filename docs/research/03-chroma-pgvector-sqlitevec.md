# Chroma, pgvector and sqlite-vec: the "simple to start" group

**Sources checked on 2026-12-22**

| Project | Commit read | Newest stable release | State |
|---|---|---|---|
| `chroma-core/chroma` | `de23e663` (2026-11-28) and tag 1.5.9 (`11f3c743`) | 1.5.9 (May 2026) | `main` is 330 commits ahead of the release |
| `pgvector/pgvector` | `8229cb11` (2026-12-22) | 1.0.0 (2026-12-08) | 8 open issues |
| `asg017/sqlite-vec` | `04d28bd2` (2026-05-18) and tag v0.1.9 | 0.1.9 (2026-03-31) | No pull request merged since 2026-05-18 |

**Also read:** the two `hnswlib` commits that Chroma pins (`e6db8c2`, `6868102`), one Postgres file (`bufpage.c`, branch `REL_18_STABLE`), GitHub issues, docs, and arXiv papers.

**Method:** reading only. I built nothing and ran nothing. "A" means "I read the code". It does not mean "I reproduced the failure". "My reading" marks a conclusion that I drew from code and that nobody has confirmed.

**Terms used below**
- **WAL** (write-ahead log): a file that records each change before the change reaches the main data files.
- **fsync**: the system call that forces file data from RAM to the disk.
- **HNSW**: a graph index. Search walks from vector to vector along links, so it is fast but approximate.
- **Recall**: the share of the true nearest vectors that a search returns.
- **Watermark**: the number of the last log record that a data file already contains.
- **Tombstone**: a mark that says "deleted" while the data stays in place.
- **Purge**: Chroma's removal of old records from its log.

---

## 1. Top 5 findings

1. **Chroma's index is the only copy of the vectors.** After a purge, SQLite holds no vectors. If the index file tears, the user must embed all documents again. (A)
2. **Chroma 1.5.9 purges the log before the index is safely on disk.** It never calls fsync on the index files, and a torn file crashes the process. `main` fixes most of this, but no release contains the fix. (A + B)
3. **pgvector shows that real deletes and crash safety can work together.** VACUUM writes zeros over the vector inside a WAL record. The cost is time: one user stopped a vacuum after 10 hours. (A + B)
4. **Silent bad results remain in all three.** Chroma misses fresh vectors, pgvector stops at 20,000 tuples with no warning, and sqlite-vec has open bugs in filter logic. (A + B)
5. **People choose these three because they are easy to start, not because they are fast.** Chroma's most-wanted open request is hybrid search for self-hosted users, open since November 2023. (A)

---

## 2. Findings

### F1. Chroma: after a purge, the index is the only copy of the vectors
- **Evidence:** A. **Version:** 1.5.9 and `main`. **Status:** still true.
- **Code:**
  - The SQLite table `embeddings` has `id`, `segment_id`, `embedding_id`, `seq_id` and `created_at`. It has no vector column (`chromadb/migrations/metadb/00001-embedding-metadata.sqlite.sql`).
  - Only the log table `embeddings_queue` holds vectors in SQLite. The purge runs `DELETE FROM embeddings_queue WHERE topic = ? AND seq_id < ?` (`rust/log/src/sqlite_log.rs:478` in 1.5.9, `:519` on `main`).
- **Who is hurt:** every user whose index files are damaged. In [#6949](https://github.com/chroma-core/chroma/issues/6949) a user embedded 271,000 documents again and then moved to pgvector. How often this happens is unknown.
- **Root cause:** the design treats the index as storage. An index should be data that the engine can rebuild.
- **Who solves it:** pgvector keeps vectors in the table, so `REINDEX` rebuilds the index. sqlite-vec keeps vectors in SQLite tables.
- **For our design:** keep vectors in a primary store. The engine must be able to rebuild every index from that store.

### F2. Chroma 1.5.9: the log is purged before the index is safe on disk
- **Evidence:** A for the order of steps. The power-loss result is my reading; nobody has reproduced it.
- **Version:** 1.5.9. **Status:** true in the newest release. Fixed on `main` by [#7765](https://github.com/chroma-core/chroma/pull/7765) (2026-10-08), not released.
- **Code path in 1.5.9** (`rust/segment/src/local_hnsw.rs:819-861`):
  1. `index.save()` writes the four native files. No fsync follows.
  2. `File::create(metadata_file_path)` truncates the old ID map in place. The code calls `flush()`, which does not reach the disk.
  3. SQLite stores the new watermark.
  4. The purge deletes the log records.
- **Why it matters:** SQLite runs with its default full sync, so steps 3 and 4 survive a power loss. Steps 1 and 2 may not.
- `hnswlib` says the same in a comment: "Note: It would make sense to do a fsync here" (`hnswalg.h:1118` at `6868102`).
- **Who is hurt:** users who lose power after a save. A save happens every 1,000 writes by default.
- **What `main` does:** it syncs the four files, writes the ID map to a temporary file, syncs it, renames it, and syncs the folder (`local_hnsw.rs:1353-1412`). Only then does SQLite store the watermark.
- **What `main` does not do:** the four native files are still overwritten in place. A kill in the middle of a save should give a clean load error, not a repair (my reading).
- **For our design:** order is everything. Sync the data, publish it by rename, move the watermark, and only then drop the log.

### F3. Chroma: a torn index file crashes the process
- **Evidence:** B, several reports. A for the missing check. **Version:** 1.5.8 and 1.5.9. **Status:** all issues below are open. `main` validates files before it loads them (`rust/segment/src/local_hnsw/persistence.rs`), not released.
- **Reports:**
  - [#7238](https://github.com/chroma-core/chroma/issues/7238): a truncated segment makes `count()` crash with SIGSEGV. A process killed on Windows left `link_lists.bin` exactly 1,000 records short, which is one save batch.
  - Same issue: a graph with 116 bad links crashed in 24 of 24 runs. After the user removed the links, it crashed in 0 of 48. SQLite's own `integrity_check` said "ok" each time.
  - [#6949](https://github.com/chroma-core/chroma/issues/6949): after a damaged index was set aside, visible vectors fell from 150,000 to 1,000.
  - [#7510](https://github.com/chroma-core/chroma/issues/7510): one torn link record made `link_lists.bin` grow to 231 GiB on disk. The machine had 3 kernel panics in 9 hours.
  - [#7069](https://github.com/chroma-core/chroma/issues/7069): on Windows, a clean store of 132,906 vectors crashed on about 50 to 100% of opens. 75,000 vectors were stable. The cause is not proven.
  - [#6984](https://github.com/chroma-core/chroma/issues/6984): a crash on macOS ARM64. The cause is not proven. Treat it as weak evidence.
- **Root cause:** `hnswlib` overwrites its files in place, header first. Its `checkIntegrity()` call is commented out (`bindings.cpp:98,124`).
- **Who solves it:** Postgres and SQLite, which recover pages from a journal or WAL.
- **For our design:** put a checksum and a length in every file. Check them on open. Return an error; never read a bad offset.

### F4. Chroma: SQLite and the index can disagree, and then queries fail or lie
- **Evidence:** A + B. **Version:** 1.5.2 to 1.5.9. **Status:** the code path is still on `main`. I did not check if `main` prevents the disagreement.
- **Code:** a filtered query gets its IDs from SQLite, then looks up each ID in the index. One missing ID returns `ExecutorError::Internal` for the whole query (`rust/frontend/src/executor/local.rs:268-275`).
- **Reports:**
  - [#7032](https://github.com/chroma-core/chroma/issues/7032) (open): 9 of 108 expected results came back.
  - [#7946](https://github.com/chroma-core/chroma/issues/7946) (open, 1.5.9): with fewer than 1,000 writes, an index that leaves the cache gives "Nothing found on disk" until a restart. The cache holds 51 indexes with the macOS default file limit.
- **Who is hurt:** users with filters, and users with many small collections.
- **Root cause:** two stores with two commit points, and no routine that compares them.
- **For our design:** use one log and one watermark for metadata and vectors. Ship a `check` command that compares the stores.

### F5. Chroma: two processes on one folder can hang for about 16 minutes
- **Evidence:** A + B. **Version:** 1.5.8 and later. **Status:** still true on `main`.
- **Code:** `.busy_timeout(Duration::from_secs(1000))` with no `journal_mode` set, under a "TODO: copy all other pragmas from python" (`rust/sqlite/src/config.rs:98,107`).
- A search of the Rust and Python source on `main` for `flock`, `fs2`, `fs4`, `fcntl`, `lock_exclusive` and `LockFileEx` found nothing. So I found no lock that covers the index files across processes.
- **Report:** [#7040](https://github.com/chroma-core/chroma/issues/7040) (open): the second process hangs for about 16 minutes. With `journal_mode=WAL`, the same test takes 1.4 seconds.
- **Who is hurt:** users who run a web server with several workers, or a notebook beside a script.
- **Who solves it:** Postgres uses a server process. SQLite locks its own file.
- **For our design:** take a file lock on open. If another process holds it, fail at once and name the cause.

### F6. Chroma: deleted vectors stay on disk, and `vacuum` does not remove them
- **Evidence:** A + B. **Version:** 1.5.9. **Status:** still true.
- **Code:** `hnswlib` "Marks an element with the given label deleted, does NOT really change the current graph" (`hnswalg.h:1548`). `chroma utils vacuum` purges the log and vacuums SQLite only (`rust/cli/src/commands/vacuum.rs:147`).
- **Reports:**
  - [#7662](https://github.com/chroma-core/chroma/issues/7662) (open): a user deleted 100 of 2,000 vectors. All 100 were still in `data_level0.bin`, bit for bit.
  - [#7238](https://github.com/chroma-core/chroma/issues/7238): one segment was 86.5% tombstones (34,002 live of 251,817).
  - [arXiv:2606.18497](https://arxiv.org/abs/2606.18497) (June 2026) read all 500 deleted vectors back from Chroma. It rebuilt 25.5% of exact person names from deleted text embeddings.
- **Dropped collections:** in 1.5.9, `delete_collection` leaves the index files behind ([#5520](https://github.com/chroma-core/chroma/issues/5520)). [#7767](https://github.com/chroma-core/chroma/pull/7767) fixes this on `main`, not released.
- **Who is hurt:** users with privacy duties, and users who delete and add again under the same or a new ID. Each delete leaves a tombstone, and the new record gets a new slot. A plain update or upsert keeps its slot and overwrites the vector (`rust/segment/src/local_hnsw.rs:733-798` in 1.5.9).
- **For our design:** say in the docs when the bytes are erased. Provide a compaction step that proves it.

### F7. pgvector: a real delete that is also crash safe
- **Evidence:** A. **Version:** `8229cb11`. **Status:** true.
- **Code:** VACUUM has three phases: remove the row pointers, repair the graph, then mark the element deleted. The last phase runs `etup->deleted = 1; memset(&etup->data, 0, VARSIZE_ANY(&etup->data));` inside a Postgres WAL record (`src/hnswvacuum.c:830-831`). Later inserts reuse the slot.
- **The cost (B):**
  - The README says "Vacuuming can take a while for HNSW indexes. Speed it up by reindexing first." (`README.md:694`).
  - [#450](https://github.com/pgvector/pgvector/issues/450): 20 million rows, a 31 GB index, stopped after 10 hours.
  - The code is hard to get right. Version 0.8.3 "Fixed possible index corruption with HNSW vacuuming" (June 2026). A replica error ([#1104](https://github.com/pgvector/pgvector/issues/1104)) was fixed on 2026-12-22 and is not released.
- **A limit:** this erases the index copy. Postgres does not zero the freed space in the table page (`PageRepairFragmentation` in `bufpage.c`, my reading). Old WAL files and backups also keep the vector.
- **For our design:** real deletes are possible. Graph repair is the hard part, so rebuild a segment instead of repairing a shared graph in place.

### F8. pgvector: filtered search is better by default since 2026-12-08, but it can still stop early
- **Evidence:** A + B. **Version:** 1.0.0. **Status:** main case fixed, limit still true.
- **History:** a filter ran after the index returned about 40 candidates, so few rows survived ([#259](https://github.com/pgvector/pgvector/issues/259), 61 reactions). Version 0.8.0 (October 2024) added iterative scan, which keeps searching until it has enough rows. Version 1.0.0 turned it on by default.
- **The limit:** the scan stops at 20,000 tuples or at its memory limit, returns what is left, and gives no warning (`src/hnswscan.c:266`). The README explains this in its FAQ (`README.md:890-893`).
- **Other gaps:**
  - Strict mode drops a row that arrives out of order (`src/hnswscan.c:320-323`).
  - [#1094](https://github.com/pgvector/pgvector/issues/1094) (closed): with 5,000 identical rows, a query returned about 330 to 1,746. A member replied that HNSW "doesn't guarantee all elements are reachable."
  - "vectors from one tenant can affect recall (and speed) for other tenants" (`README.md:486`).
- **Research:** [arXiv:2602.11443](https://arxiv.org/abs/2602.11443) (pgvector 0.8.1) found that the planner often picks an approximate scan when an exact scan has perfect recall at a similar speed.
- **Who is hurt:** users with selective filters, such as one tenant among thousands.
- **For our design:** count the matches first. If the count is small, scan exactly. If the engine stops early, set an "incomplete" flag in the response.

### F9. sqlite-vec: some filters give wrong rows
- **Evidence:** B for the issues, A for the mechanism. **Version:** 0.1.9 and the 0.1.10 alphas. **Status:** all open.
- **Mechanism:** the extension sets `omit = 1` on the filters it handles (for example `sqlite-vec.c:5663` in v0.1.9). This tells SQLite not to check them again. So a bug in the extension reaches the user.
- **Reports:**
  - [#327](https://github.com/asg017/sqlite-vec/issues/327): large row IDs give extra or missing rows, because the code narrows a 64-bit number to 32 bits.
  - [#329](https://github.com/asg017/sqlite-vec/issues/329): `n = 'abc'` matches rows where `n = 0`.
  - [#348](https://github.com/asg017/sqlite-vec/issues/348): `rowid in (...)` is ignored on the new DiskANN and IVF indexes (alpha only).
- **What it does well:** the flat scan applies the filter before it ranks (`sqlite-vec.c:6833,6862`). So a selective filter does not shrink the result.
- **For our design:** define filter rules for NULL, type mismatch and 64-bit integers. Test each filter against a plain loop over the data.

### F10. Nobody tells the user when recall is bad
- **Evidence:** B for Chroma, A for pgvector. **Version:** Chroma 1.5.9, pgvector 1.0.0. **Status:** open.
- **Reports:**
  - [#7963](https://github.com/chroma-core/chroma/issues/7963): a user indexed small documents first, then 4,978 chunks. One small document could not find itself: 0 of 7. 17 of 31 test questions lost their target. `count()` looked correct.
  - [#7998](https://github.com/chroma-core/chroma/issues/7998): a new vector was missed in about 63% of 60 trials at 10,000 vectors. With `ef_search=1000`, 13% were still missed.
  - A commenter on #7963 found that a changed `ef_search` does not reach an index that is already loaded. It needs a restart.
- **pgvector:** the README says "Monitor recall by comparing results from approximate search with exact search." (`README.md:723`). The user must do this by hand.
- **Root cause:** new vectors in a small cluster get few incoming links. The vector is stored, but search does not reach it.
- **For our design:** ship a `recall` command that samples stored vectors and compares approximate search with exact search. Report the number in the stats.

### F11. sqlite-vec: still brute force in the stable release, and slow to merge
- **Evidence:** A for the code, A for repository dates. **Version:** 0.1.9. **Status:** still true.
- **Code:** v0.1.9 has no approximate index. The guide says "(currently) brute-force only" (`site/guides/binary-quant.md:32`). The 0.1.10 alpha adds DiskANN and a rescore index; IVF is off by default (`sqlite-vec.c:25-26,49-50,72-73`).
- **Limits in 0.1.9:** 8,192 dimensions, `k` at most 4,096, and 1,024 vectors in a chunk by default.
- **Speed (C, project blog, 2024, v0.1.0):** with 100,000 vectors on disk, 1,024 dimensions or fewer answer in under 75 ms. With 1 million vectors, 192 dimensions take 192 ms and 3,072 dimensions take 8.52 s.
- **Maintenance:** 168 open issues, 101 open pull requests, and no merge for 7 months. An earlier gap ran from January 2025 to February 2026. A community fork, `vlasky/sqlite-vec`, was active on 2026-12-17.
- **Deletes:** 0.1.9 writes zeros over a deleted vector ([#268](https://github.com/asg017/sqlite-vec/pull/268), March 2026). Inserts look for a free slot only in the newest chunk (`sqlite-vec.c:7872`). An older chunk frees its space only when all of its slots are empty.
- **For our design:** exact scan is a valid first index. It has perfect recall, and it is fast enough below about 100,000 vectors.

### F12. Odd numbers break the ranking
- **Evidence:** B. **Version:** pgvector 1.0.0, sqlite-vec 0.1.9. **Status:** open.
- **Reports:**
  - pgvector [#1089](https://github.com/pgvector/pgvector/issues/1089): with values near ±1e20, a cosine query with `LIMIT 1` returns the wrong row. The index normalizes in 64-bit floats, but the distance function adds in 32-bit floats and overflows.
  - sqlite-vec [#324](https://github.com/asg017/sqlite-vec/issues/324), [#325](https://github.com/asg017/sqlite-vec/issues/325) and [#335](https://github.com/asg017/sqlite-vec/issues/335): overflow or non-finite values corrupt the order.
  - pgvector [#1093](https://github.com/pgvector/pgvector/issues/1093): GCC keeps one running sum in the distance loop. On an Apple M5, the HNSW build takes 1.50 times as long for `vector` and 1.37 times for `halfvec`.
- **Who is hurt:** few users for overflow, because normal embeddings are small. All GCC users for speed.
- **For our design:** reject NaN and infinity on insert. Use the same precision in the index and the distance function. Write the loops with several running sums, and measure with both GCC and Clang.

### F13. Chroma: hybrid search is not available to self-hosted users
- **Evidence:** A. **Version:** `main`. **Status:** still true.
- **Request:** [#1330](https://github.com/chroma-core/chroma/issues/1330), open since 2023-11-03, has 78 reactions. The next open request has 18.
- **Code:** "Sparse vector is not supported for local chroma" (`rust/log/src/sqlite_log.rs:347`) and "Search operation is not implemented for local executor" (`rust/frontend/src/executor/local.rs:405-406`).
- **Docs:** "Search API is available in Chroma Cloud only. Future support on single-node Chroma is planned." (`docs/mintlify/cloud/search-api/overview.mdx:11`).
- **Who solves it:** pgvector users join vector search with Postgres full-text search. SQLite has FTS5.
- **For our design:** plan for keyword search beside vector search in the open version. This is a gap that users have named for three years.

### F14. Chroma: fixes exist but users cannot install them
- **Evidence:** A. **Status:** true on 2026-12-22.
- `main` has the persistence fixes from September and October 2026, and a version bump to 1.6.0 ([#7907](https://github.com/chroma-core/chroma/pull/7907), 2026-10-13). The tag list ends at 1.5.9. The README says "We currently release new tagged versions of the `pypi` and `npm` packages on Mondays."
- One waiting fix is for security: [#7237](https://github.com/chroma-core/chroma/pull/7237) (CVE-2026-45829), merged 2026-07-07. A later issue ([#8042](https://github.com/chroma-core/chroma/issues/8042), open) claims a way around it. I did not check that claim.
- **For our design:** a small team can win here. Release small and often, and put crash tests in the release gate.

### F15. A weak finding: Docker data in memory
- **Evidence:** B, but probably out of date. [#6654](https://github.com/chroma-core/chroma/issues/6654) (open) says a Docker volume was ignored and data stayed in memory.
- A contributor showed that 1.4.1 saves to `/data` by default. The current config also sets `persist_path: "/data"` (`docker_single_node.yaml:1`). The user probably had an old image.
- **For our design:** print the data path and the durability mode at startup.

---

## 3. Worth copying

- **Chroma: the first five minutes.** "The core API is only 4 functions" (README). `pip install chromadb` needs no server. A default model turns text into vectors.
- **Chroma: log first, index later.** A write returns after a SQLite commit. In [#7463](https://github.com/chroma-core/chroma/issues/7463), a process killed with SIGKILL below the save threshold lost nothing.
- **Chroma `main`: the new save order and its tests.** `rust/segment/src/local_hnsw/regression.rs` truncates each of the five files and checks for a clean error.
- **pgvector: recall tests in the test suite.** 19 of the 48 files in `test/t` have "recall" in the name. Some run after a delete and a vacuum.
- **pgvector: strict upkeep.** It has 8 open issues with 24,088 stars.
- **sqlite-vec: one file, plain C, no dependencies.** It runs in browsers, on phones and on a Raspberry Pi. Vectors live in normal SQLite tables, so backup is a file copy when no writer is active.

### Why these three are popular though they are not the fastest

| Project | Stars | What users get at once | What they give up |
|---|---|---|---|
| Chroma | 29,930 | Text in, answers out, no server | Safe storage, hybrid search |
| pgvector | 24,088 | "Store your vectors with the rest of your data", with joins and backups | Tuning and vacuum work |
| sqlite-vec | 8,316 | One small extension that "runs anywhere" | Speed above about 100,000 vectors |

- **Speed is close enough.** In [arXiv:2608.12812](https://arxiv.org/abs/2608.12812) (SIFT1M, 1 million vectors), pgvector answered 154 queries per second at 0.937 recall. Chroma answered 133 at 0.912. Qdrant answered 216 at 0.959. The FAISS library answered 866 at 0.907.
- **The deciding cost is setup, not queries.** Each one removes a system that the user would otherwise run.
- **For our first users:** match the short start of Chroma, and add the safety that Chroma lacks. That is a clearer offer than "faster".

### What pgvector gets free from Postgres, and we must build

| Free from Postgres | What we need for a single server |
|---|---|
| WAL and crash recovery | Yes, on day one |
| Transactions and snapshots | Atomic batches and a stable read view |
| Locks between processes | A file lock with a clear error |
| Backup, replication, point-in-time recovery | A safe snapshot command; the rest later |
| Query planner and B-tree indexes | A filter index and an exact-or-approximate choice |
| Buffer cache | Memory mapping or our own cache |
| `REINDEX CONCURRENTLY` | Index rebuild while reads continue |
| Joins, roles, drivers, hosting | Out of scope; HTTP covers other languages |

---

## 4. Evidence against our working ideas

1. **"Confirmed writes can be lost": only partly true here.** All three confirm after a database commit. The SIGKILL test in #7463 lost nothing. Chroma's risk comes later, at the save and purge step (F2). So test the checkpoint, not only the write call.
2. **"Real deletes conflict with crash safety": pgvector and sqlite-vec say no.** Both write zeros over the vector inside a crash-safe transaction (F7, F11). The true conflict is between real deletes and **cheap** deletes on a graph. Copies in table pages, old logs and backups remain a separate problem.
3. **"Schema and index changes are painful": mostly solved in Postgres.** `CREATE INDEX CONCURRENTLY` and `REINDEX CONCURRENTLY` keep the table usable, and one column can have several indexes. In Chroma the idea holds: the distance function, `ef_construction` and `max_neighbors` are fixed at creation (`docs/mintlify/docs/collections/configure.mdx`).
4. **"Filtered search returns too few": the main case is fixed in pgvector 1.0.0.** Chroma and the flat scan in sqlite-vec filter before they rank. What remains is early stops with no warning, wrong filter logic, and vectors that the graph cannot reach.
5. **"Users can't tell when recall gets worse": no evidence against it.** I looked at the docs and issues of all three. None has a built-in recall check. This is the best-supported idea in this group.
6. **"Memory is a top complaint": not in this group.** Chroma's top request is hybrid search. sqlite-vec's top request is an approximate index. pgvector's memory issues concern index build and vacuum. Chroma does need the whole index in RAM, and its docs say a larger index "quickly becomes unusable". Memory may matter more in products for larger data.

**Faults that matter more than some of our six:**
- **The index is the only copy of the data** (F1). This turns a small file error into a full loss.
- **A damaged file crashes the process** instead of returning an error (F3).
- **Two stores disagree** and nothing detects it (F4).

---

## 5. Must decide on day one

1. **Primary copy.** Store vectors apart from the index. Every index can be rebuilt.
2. **One log, one watermark.** Metadata and vectors commit together.
3. **File rules.** Write new files and publish them by rename. Never edit a published file in place. Put a format version, a length and a checksum in each file.
4. **Open rules.** Validate before use. Return an error, never a crash.
5. **Process rules.** One writer process, held by a file lock, with an immediate and clear error.
6. **Durability promise.** Say what survives a process crash and what survives a power loss. Give users a `flush` call.
7. **Delete promise.** Say when a vector leaves search, when its bytes leave the data files, and when they leave the log.
8. **ID reuse.** Decide if internal slots are reused. If they are, add a version number to each slot, as pgvector does.
9. **Filter rules.** Define NULL, type mismatch and 64-bit integers. Choose exact scan when few rows match.
10. **Response shape.** Include an "incomplete" flag from the first version. Adding it later changes the API.
11. **Number rules.** Reject NaN and infinity. Fix the precision of sums.
12. **Room for keyword search.** The log and the segment format must allow a second index type.

---

## 6. Not checked

- I ran no code and reproduced no failure. The power-loss case in F2 is from reading only.
- I did not check if Chroma `main` fixes #7032, #7946, #7963 or #7998.
- I did not check the security claim in #8042.
- The search for a file lock in F5 used fixed names. A lock under another name is possible.
- I did not check Chroma Cloud, which uses a different code path.
- I did not test if deleted vectors stay in Postgres table pages, WAL files or backups. F7 rests on one function.
- I did not check what SQLite's journal keeps after sqlite-vec writes zeros.
- I did not check which versions arXiv:2608.12812 tested. I read its result table, not its full method.
- I did not count downloads. Popularity here means GitHub stars, which are a weak measure.
- I did not check how fsync behaves on macOS, where a full flush needs `F_FULLFSYNC`.
