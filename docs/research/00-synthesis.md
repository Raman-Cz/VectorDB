# 00. What the research means for our design

Written on 2026-12-22 from reports 01 to 08.

Evidence levels are the same as in the reports. **A**: read in source. **B**: reported with a reproduction. **C**: claimed.
Unless a line says "measured", we did not run the product.

## 1. The short answer

- No product we studied is careless everywhere. Each one solves some of these faults.
- The common root cause is **more than one source of truth**. Data, metadata and index have separate logs or files, and nothing compares them.
- Our core rule: **one log holds the truth. Every index is built from it, stores the log position it has reached, and can be rebuilt.**
- "We never lose a confirmed write" is necessary, but it is a weak headline. turbovec already has it for its index file, and zvec is closing the gap.
- Being able to **check** the database (it kept your data, erased what you deleted, finds what you stored) is a good foundation. Report 08 shows it is a weak headline, so section 6 changes the pitch.

## 2. Faults, ranked

Ranked by harm to the user, then by how many products have the fault.

| # | Fault | Where we saw it | Who already solves it |
|---|---|---|---|
| 1 | **A power cut can lose confirmed writes, by default** | Qdrant with `wait=false`, Weaviate, zvec v0.9.0, LanceDB on local disk, Milvus Lite, Milvus standalone (A). Chroma 1.5.9 at its save step (A, not reproduced) | SQLite, turbovec, Woodpecker |
| 2 | **A stored row that search cannot find, with no error** | Weaviate #13609: 12 of 600 runs. Milvus Lite #395: 800 of 21,900 rows after a restart. Milvus Lite #369: 1 of 92 rows. Chroma #7998 (B) | An exact scan. No graph index we studied guarantees it |
| 3 | **A damaged file loses data or crashes the process** | Chroma #7238 and #7510, zvec's manifest (A, B) | PostgreSQL pages. etcd's log check |
| 4 | **The index is the only copy of the vectors** | Chroma after a log purge (A) | pgvector, sqlite-vec |
| 5 | **Deleted vectors stay on disk, with no deadline or proof** | Chroma, zvec, USearch, Milvus Lite, Qdrant below its threshold (A) | pgvector and sqlite-vec zero the index copy. We found no product that reports "gone from every file" |
| 6 | **Nobody sees that search quality dropped** | Chroma #7963, zvec #975 at 0.015 recall (B) | turbopuffer has a recall call (C). Elasticsearch has merged the capture step only (A) |
| 7 | **A model, index or schema change needs a re-import** | zvec, Milvus Lite, turbovec, Chroma settings (A) | LanceDB, Milvus 3 and Postgres in part |
| 8 | **Memory limits do not cover merges and reads** | zvec #993 (B), Milvus #52847 (B, not confirmed) | None checked in full |
| 9 | **A filtered search returns too few rows, with no warning** | Milvus Lite #398 (B), pgvector at its tuple limit (A) | Qdrant, Weaviate, Milvus and pgvector 1.0.0 handle the main case |
| 10 | **No keyword plus vector search when self-hosted** | Chroma #1330, 78 reactions, open since 2023 (A) | Qdrant, Weaviate, Milvus, pgvector with Postgres search |

**A fair limit on fault 1:** killing only the process normally loses nothing in these products. The gap is power loss or an OS crash.
We must never write "Qdrant loses data when it crashes".

## 3. What happened to our six starting ideas

| Idea | Verdict |
|---|---|
| 1. Confirmed writes can be lost | **True for power loss. Not unique to fix.** Must have, not the headline |
| 2. Real deletes conflict with crash safety | **Wrong.** The order "write new, sync, switch, remove old" gives both. The real costs are extra writing and delay. The missing part is a deadline and a report |
| 3. Schema and model changes are painful | **True, but closing.** Named vector fields plus an alias is the way out |
| 4. Filters return too few results | **Solved by good products.** Match it and do not advertise it |
| 5. Nobody can see recall drop | **Best supported.** A default, open-source, live check is still rare. It will not stay rare |
| 6. Memory is a top complaint | **Half true.** Search memory is well served. Merge and build memory is not |

**Added by the research:** fault 2 (rows that search cannot find) may matter more than idea 5. It can be caught cheaply, without sampling.

## 4. Where the reports disagree, and what we measured

**Exact scan speed.** Measured on this Mac (M3 Pro, one thread, data in RAM, on battery), median of 9, best 10 kept:

| Dimensions | Matches | float32, rows spread out | int8, rows spread out |
|---|---:|---:|---:|
| 768 | 10,000 | 2.12 ms | 0.22 ms |
| 768 | 40,000 | 9.08 ms | 3.58 ms |
| 768 | 200,000 (all rows) | 9.18 ms | 2.73 ms |
| 1536 | 10,000 | 3.94 ms | 1.13 ms |
| 1536 | 40,000 | 13.19 ms | 6.49 ms |

Source: `bench/baseline/scan_cost.cpp`. The vectors are random bytes, so these are speeds, not recall.

1. **Report 06 suggests an exact scan at or below about 40,000 matches.** That is a latency of 3.6 to 13 ms here, so one fixed count is a poor rule.
   **Decision:** the planner compares two costs: matches × measured cost per row, and the estimated cost of the graph search.
2. **Report 05 assumes 10 GB/s per core, so 300 ms per exact check at 1 million × 768.** We measured 9.0 ms for 200,000 rows in a row.
   That scales to about 45 ms at 1 million, if the data stays in RAM. **Live checks are about 6 times cheaper than the report says, on this Mac.**
3. **Scattered rows cost up to 7 times more than rows in a row.** Scanning 40,000 spread-out rows costs as much as scanning all 200,000.
   **Decision:** above roughly one match in five, scan everything and skip the rows that do not match.
4. **Report 06 said 457 samples give ±2 points in the worst case.** That is true near 95% recall only. At 50% recall it needs 2,401.
   **Decision:** compute the margin from the data and print it.

**Sync cost.** Two separate tests agree. A true flush (`F_FULLFSYNC`) takes about 2.7 to 3.0 ms. Plain `fsync` takes 0.02 to 0.04 ms and does not survive a power cut on a Mac.
So one client that waits for each write gets about 350 writes per second. Batches and shared syncs are required, not optional.

## 5. Rules for the design

**Storage**
1. One log. Metadata, vectors, text and schema changes commit in one record group.
2. Check and resolve each request before it enters the log. Replay can then never fail because of a user mistake.
3. Never edit a published file. Write new files, sync them, sync the folder, then switch one manifest.
4. Sync before confirming, by default. The response names the level that was reached: `memory`, `os` or `disk`.
5. After a failed sync, stop all writes. Never retry it. At reopen, read past the OS cache and write the recovered state to new files.
6. Each log record carries a checksum, an epoch, its number, and the number that was already safe when it was written. This separates a torn tail from real damage in every group except the last one.
7. Never write into a 4 KiB block that holds confirmed data.
8. If damage to confirmed data is proven, refuse to open, delete nothing, and offer a salvage tool.
9. All disk, clock and random access goes through one interface, so tests can replace it. No `mmap` for data that must be correct.
10. Every file has a format version and "you must understand this" flags for readers and writers.

**Search**

11. Vectors and payload are stored apart from every index. Any index can be rebuilt while reads continue.
12. After each index build, count the rows the graph cannot reach. Repair them or scan them exactly.
13. Every answer says how it was found (`exact` or `graph`), how many rows it returned, how many it should have returned, and whether it stopped early.
14. Searches run on a fixed snapshot. The live quality check needs this.
15. Quality is reported for filtered and unfiltered queries apart, divided by the true result count, with its margin and sample size.
16. NaN and infinity are refused on insert.

**Deletes**

17. "Deleted" and "purged" are two states. Deleted: never returned again. Purged: no file we own holds the bytes.
18. A purge is triggered by share **and** by age. The report gives the log numbers and the files removed.
19. We never claim more than "no file in this data folder". SSD cells, backups and snapshots are outside our control.

**Operation**

20. One writer process per folder, held by a file lock. A second process gets an immediate, clear error.
21. One memory budget covers writes, searches, builds and merges.

## 6. Who would switch for this?

**Few people would switch for safety alone.** In five issue trackers, titles with "data loss", "recall" or "encryption" have 0 votes (report 08, F8).
People cannot vote for a fault they never notice, so this shows weak pull, not a small problem.

**What people do ask for or leave over:**

| Need | Evidence |
|---|---|
| No extra process to manage, one local store | claude-mem (123,836 stars) replaced Chroma with vectors in its own SQLite file on 2026-12-13 |
| Keyword and vector search together | Chroma #1330: 78 votes, open since 2023 |
| Several processes on one store | zvec #586 and #247, Chroma #7040 |
| An install that works everywhere | The top voted issues in zvec and sqlite-vec |
| Deletes that are real | Qdrant #2550: 13 votes, third in that tracker |

**The pitch changes to:**
> One local store for text and vectors. Keyword and vector search together. Deleted means gone. It tells you when an answer is incomplete.

**The strongest case against this project:** below about 100,000 vectors, a full scan inside SQLite is good enough.
Above that, zvec, LanceDB and turbovec exist, are free and have a large lead. Nobody has told us that they would switch.
The cheap test is to ask five authors of local AI tools what would make them replace their store. Only the project owner can do that.

## 7. What this summary does not prove

- We did not cut power to any machine, for any product or for our own tests.
- We did not reproduce the faults in section 2. We plan to run our own crash tests on Qdrant and Chroma.
- We checked one or two central claims per report in the source. We did not check every line.
- The list of products is not complete. "We found no product that…" means "among the ones we read".
