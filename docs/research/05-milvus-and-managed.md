# 05. Milvus, Milvus Lite, Pinecone, turbopuffer and Amazon S3 Vectors

Date of research: 2026-12-22.

Source read at these commits:

| Repo | Commit | Newest release checked |
|---|---|---|
| `milvus-io/milvus` | `ffef81a1b8` (master, 2026-12-22) | v3.0.8 (2026-12-16) and v2.6.28 (2026-12-09) |
| `milvus-io/milvus-lite` | `b9de7db9a7` (main, 2026-12-17) | v3.2.2 (2026-10-13) |
| `zilliztech/woodpecker` | `48402b1b85` (2026-12-22) | v0.1.50 (the version Milvus v3.0.8 pins) |
| `elastic/elasticsearch` (sampling plugin only) | `8c49f0c88a` (main, 2026-12-22) | merged, behind a feature flag |

Pinecone, turbopuffer and S3 Vectors are closed source. Their findings come from their own docs, so they are level C at best.

I ran no product and no reproduction script. "A" means I read the code. "B" means someone else reproduced it.

Terms used below:
- **WAL** (write-ahead log): a file where the database records a change before it applies it.
- **fsync**: the call that forces data from the operating system's memory onto the disk. Without it, a power cut can lose the data.
- **Recall@10**: the share of the true 10 nearest vectors that a search returned.
- **Compaction**: a background rewrite that merges data files and drops deleted rows.

---

## 1. Top 5 findings

1. **Milvus Lite confirms writes without fsync, and no public setting changes that.** The WAL gets its only fsync just before the code deletes it. (A)
2. **Released Milvus standalone has the same gap.** v2.6.28 and v3.0.8 write RocksMQ messages and local data files without fsync. A power-cut test made a flushed collection unloadable. (A and B)
3. **Measuring recall on live traffic is proven, and the capture is cheap.** Elasticsearch measured no visible cost at a 1% capture rate. The exact search is the expensive part, so it needs a budget. (A and B)
4. **An average recall number hides the bad queries.** Two studies found groups at 0.2 to 0.3 recall while the overall figure was 0.87 to 0.91. (B)
5. **HNSW can make a stored row unreachable.** `get()` finds the row, but vector search never does, and a higher `ef` does not help. (B, confirmed by the maintainers)

---

## 2. Findings

### F1. Milvus Lite confirms writes that a power cut can erase

- **Level:** A, read in source. Not reproduced by me.
- **Where:** `milvus_lite/storage/wal.py:110` sets the default `sync_mode="close"`. Lines 202-205 only fsync a write when the mode is `"batch"`.
- **No way to change it:** `milvus_lite/engine/collection.py:245` and `:1968` are the only two places that create a WAL. Neither passes `sync_mode`.
- **The fsync that does exist does not help.** `wal.py:252-254` syncs the log, then `wal.py:285-287` deletes it. By then the data is already in other files.
- **The project says so.** `docs/wal-design.md` §8.2: "`sync_mode="close"` does not guarantee unflushed writes survive power loss."
- **The design note also has an error.** It says killing a container loses the operating system's file cache. The kernel owns that cache, so data written before a process dies normally survives.
- **Second problem in the same file:** recovery stops at the first bad batch, logs a warning and carries on (`wal.py:44-63`). There is no checksum. It cannot tell a half-written last record from damage in the middle.
- **Still true:** yes, on main and in v3.2.2.
- **Who is hurt:** anyone who loses power or has a kernel crash. The exposed window is up to 128 MiB of memory data or 256 MiB of log (`constants.py:21-22`).
- **Root cause:** fsync per write was judged too slow, and the cheaper default was not shown to users.
- **Who solves it:** etcd syncs its log. Woodpecker syncs and groups writes about every 10 ms on local disk (`configs/milvus.yaml`, `maxIntervalForLocalStorage`).
- **For our design:** sync before we confirm, and group several writes into one sync. If we offer a faster mode, name the risk in the option and report the mode in the stats call. Put a checksum and a sequence number on every log record.

### F2. Milvus standalone: released versions also skip fsync

- **Level:** A for the code. B for the damage, from [milvus#54436](https://github.com/milvus-io/milvus/issues/54436) (opened 2026-10-20, still open).
- **The queue:** `rocksmq_impl.go:749` in v2.6.28 and v3.0.8 calls `rmq.store.Write(opts, batch)` with default options. RocksDB's default does not sync.
- **Fixed on master only:** [PR #55641](https://github.com/milvus-io/milvus/pull/55641) (merged 2026-11-17) added `opts.SetSync(true)`. The PR says that acknowledged messages "can be lost" after a machine failure.
- **Which queue is the default:** `wal_selector.go` picks RocksMQ for standalone when `rocksmq.path` is set. The shipped `milvus.yaml` sets it in both releases. The 3.0 docs table says Woodpecker instead. I did not run it to settle this.
- **The data files:** `internal/storage/utils.go:83` uses `os.WriteFile`, which does not sync.
- **The test:** the reporter cut the disk with a device-mapper target after `flush()` returned. Loading then failed with "Parquet file size is 0 bytes". With a plain `docker kill`, everything recovered.
- **The order was wrong.** etcd synced the metadata, but nothing synced the files that the metadata pointed to.
- **The master fix is partial.** `pkg/util/localstorage/atomic.go:46-48`: "The rename itself is not fsynced, so a write that returned success may still be lost."
- **Who is hurt:** users of `standalone_embed.sh`, which sets `COMMON_STORAGETYPE=local`. Installs on MinIO or S3 avoid the data-file half.
- **For our design:** use one fixed order. Sync the data file, sync its directory, commit the manifest, then delete the log. Test it with a simulated power cut, because `kill -9` does not show this bug.

### F3. The same ordering bug appeared in Milvus Lite

- **Level:** B for the report, [milvus-lite#376](https://github.com/milvus-io/milvus-lite/issues/376) (2026-10-20). A for the fix.
- **What happened:** `flush()` synced the manifest but not the Parquet files. After a power cut every call failed, for every collection in the file.
- **Status:** fixed on main by commit `043a5ac4db` (2026-10-20). It is not in v3.2.2, the newest release. The issue is still open.
- **A second loss path:** [milvus-lite#395](https://github.com/milvus-io/milvus-lite/issues/395) (2026-12-22, open). Six threads inserted during a flush, and 800 of 21,900 confirmed rows vanished after a restart. There were 0 errors. A maintainer confirmed the cause the same day.
- **For our design:** two codebases made the same mistake, so treat this order as a tested rule. Also test concurrent inserts across a flush boundary, followed by a restart.

### F4. Most Milvus "data loss" issues are ordering, retry or visibility bugs

- **Level:** B. GitHub search shows 14 issues with "data loss" in the title and 22 matching "data lost". I read the 12 reports below. I read some long ones only in part.

| Root cause | Issues | What went wrong |
|---|---|---|
| Checkpoint or metadata moved ahead of the data | [#45088](https://github.com/milvus-io/milvus/issues/45088), [#42147](https://github.com/milvus-io/milvus/issues/42147), [#54436](https://github.com/milvus-io/milvus/issues/54436) | In #42147 the save was rejected but the checkpoint update passed |
| A retry was applied twice | [#41521](https://github.com/milvus-io/milvus/issues/41521), [#55624](https://github.com/milvus-io/milvus/issues/55624) | The "add segment" step gave a different result when repeated |
| Merge bug | [#43045](https://github.com/milvus-io/milvus/issues/43045) | If every row in a batch was deleted, the merge dropped the rows after it |
| Two writers raced on one segment | [#55454](https://github.com/milvus-io/milvus/issues/55454) (open) | 1,000 import jobs reported success, but 10 of 20,000 rows were missing |
| Setup or script error | [#36648](https://github.com/milvus-io/milvus/issues/36648), [#39238](https://github.com/milvus-io/milvus/issues/39238) | A Docker reinstall fixed one; the other script dropped its own collection |
| Never explained | [#43239](https://github.com/milvus-io/milvus/issues/43239), [#41930](https://github.com/milvus-io/milvus/issues/41930), [#46851](https://github.com/milvus-io/milvus/issues/46851) | Closed as stale, without logs, or not reproduced |

- **The most useful case is #55624.** A retry wrote the same 16 rows twice. The query then applied `limit=17` before it removed duplicates, so 7 confirmed rows went missing from the answer. In a maintainer's reproduction, a higher limit returned all 16 rows. The report does not prove physical loss.
- **Status:** the named causes in the first three rows are closed as fixed, except #54436. The fix for #55624 is an optional setting.
- **For our design:** a single server removes the cluster half of these. Keep three rules: replaying the log twice gives the same state, the checkpoint moves last, and duplicates are removed before `limit` is applied.

### F5. How live recall measurement works today

This is the finding to act on. Four teams do some version of it.

| Who | Which queries | Source of the true answer | Status | Level |
|---|---|---|---|---|
| turbopuffer, internal | 1% of all live queries | Exhaustive search | In production since at least 2024-09 | C |
| turbopuffer, public endpoint | 25 random **stored vectors** by default | Exhaustive search | Available | C |
| Elasticsearch | 1% of live kNN queries by default | Exact kNN, planned | Capture and sampling merged 2026-12-11. The exact search and estimate are not merged | A |
| RCheck (CMU paper, 2026-08) | 2% of queries per group, every 15 s | Brute-force scan in background threads | Research code on pgvector | B |
| Zilliz Cloud (hosted Milvus) | Only queries that ask for it | A second, high-precision search | Available, "not recommended in production" | C |

Sources: [turbopuffer blog](https://turbopuffer.com/blog/continuous-recall), [turbopuffer recall API](https://turbopuffer.com/docs/recall), [elasticsearch#160497](https://github.com/elastic/elasticsearch/issues/160497), [PR #160582](https://github.com/elastic/elasticsearch/pull/160582), [RCheck, arXiv 2608.25185](https://arxiv.org/abs/2608.25185), [Zilliz docs](https://docs.zilliz.com/docs/tune-recall-rate).

**What the capture costs** (Elasticsearch, [#166761](https://github.com/elastic/elasticsearch/issues/166761), one Apple M4 Pro node, 4 to 5 rounds per scenario):

| Capture rate | CPU per search | Throughput |
|---|---|---|
| 1% (default) | -0.2% to +0.2%, no measurable cost | -0.9% to +0.6% |
| 100% | +6 to 10 µs, which is +0.9% to +4.0% | -1% to -2.6% |

- A search that is not picked costs 7 ns. Copying a picked query and its 10 hits costs 94 ns.
- Most of the 6 to 10 µs is waking the background thread. The authors still want a Linux run.

**What the exact search costs** (my arithmetic, not a measurement):

| Rows (768 dimensions, float32) | Data read per exact search | Time on one core at 10 GB/s |
|---|---|---|
| 100,000 | 0.3 GB | about 30 ms |
| 1,000,000 | 3.1 GB | about 300 ms |
| 10,000,000 | 31 GB | about 3 s |

- If a normal search costs 1 ms, then checking 1% of queries at 1 million rows adds about 3 ms per query on average. That is three times the cost of the searches themselves.
- RCheck reports the same shape: a 2% sample used "< 50% of CPU cycles".
- So a percentage is the wrong knob. **Use a fixed budget of exact searches per hour.**
- About 400 samples give roughly ±1.5 points of recall, if recall varies by 0.15 between queries. At 1 million rows that is about 2 minutes of one core.

**Ideas in the Elasticsearch code worth copying:**
- The search thread never waits. If the queue is full, the capture is dropped and counted (`CaptureHandoff.java:79-83`).
- Timed-out and partial answers are skipped, because they would look like low recall (`QueryCaptureSink.java:136-140`).
- Repeated queries are counted once and given a weight. The author reports that plain random sampling needs 5 to 9 times more exact searches for the same error.
- In 46 test runs the estimate was off by +0.13 points on average, and by 1.35 points at worst. Those runs captured 5% or 20% of queries on 100,000 documents, not the 1% default. They used the full design, which is not all merged.

**For our design:** see section 5, item 3.

### F6. A single average hides the worst queries

- **Level:** B.
- **Elasticsearch:** in its reference run, "filtered queries were at Recall@10 0.2–0.3 while the traffic-weighted number was 0.91" ([#160497](https://github.com/elastic/elasticsearch/issues/160497)).
- **RCheck:** the overall recall was 0.87 against a target of 0.85. One group sat at 0.21 and another at 0.99.
- **Who is hurt:** users with narrow filters, rare languages or small tenants. The dashboard looks healthy.
- **For our design:** never report one number. Report recall for filtered and unfiltered queries, by filter selectivity, plus the share of queries below target.

### F7. Milvus reports recall wrongly when a search returns too few rows

- **Level:** A.
- **Where:** `internal/proxy/util.go:695`: `return float32(hit) / float32(len(results))`.
- **Why it is wrong:** it divides by the number of rows returned. If the user asks for 10, 10 exist, and the search returns 3 correct ones, the score is 1.0. The true recall is 0.3.
- **Also:** open-source builds never compute it. `query_hook.go:35-38` turns the flag off unless a closed plugin is loaded. The [feature request](https://github.com/milvus-io/milvus/issues/37899) says "This feature could only be used in zilliz cloud".
- **Still true:** yes, on master.
- **Who solves it:** turbopuffer returns `avg_ann_count` next to `avg_exhaustive_count`, so a short answer is visible.
- **For our design:** divide by the number of true results, `min(k, matching rows)`. Return a `returned / expected` count with every search.

### F8. HNSW can lose a row that is still stored

- **Level:** B, with maintainers confirming both cases.
- **Milvus Lite:** [#369](https://github.com/milvus-io/milvus-lite/issues/369) (2026-09-17). In a collection of 92 rows, one row had no incoming links. A search with `ef=4096` returned 91 rows. `get()` still found the missing one.
- **Milvus:** [#51821](https://github.com/milvus-io/milvus/issues/51821) (2026-07-24, open). With raw inner product on synthetic data, the search could reach 611 of 8,326 vectors. Recall was 5.84%. A maintainer noted that random data is not typical.
- **Partly fixed in Lite:** it now scans directly when `top_k` covers every valid row (`executor_indexed.py:205-209`). Larger collections can still have unreachable rows.
- **Root cause:** HNSW gives no guarantee that every node can be reached. Inner product makes it worse, because a vector may not be its own nearest neighbour.
- **For our design:** after each index build, walk the graph and count the rows it cannot reach. Repair them or scan them directly. This costs one graph traversal and needs no sample queries.

### F9. Filtered search still returns too few rows without warning

- **Level:** B for Milvus Lite, C for S3 Vectors.
- **Milvus Lite:** [#398](https://github.com/milvus-io/milvus-lite/issues/398) (2026-12-22, open). Each tenant had 20 matching rows and the query asked for 10. In 44 of 50 searches it got fewer. `faiss_hnsw.py:172-191` uses a fixed `ef` of 64 and has no fallback.
- **S3 Vectors:** AWS launched pre-filtering on 2026-09-30. It says the new mode returns "up to 5x more of the matching vectors" on very selective filters. The [docs](https://docs.aws.amazon.com/AmazonS3/latest/userguide/s3-vectors-metadata-filtering.html) still say a filtered query "can return fewer than top K results on an index in either mode".
- **Old buckets keep the old behaviour** until the owner calls `UpdateIndexMode`.
- **Milvus itself does better.** In [#51645](https://github.com/milvus-io/milvus/issues/51645) its standard filter kept 0.995 to 1.0 recall, because it scans directly when few rows match.
- **For our design:** evaluate the filter first. If few rows match, scan them exactly. If the answer is still short, say so in the response.

### F10. Deletes can keep their disk space for ever

- **Level:** A.
- **Milvus:** a segment is rewritten when 20% of its rows are deleted, or when its delete log passes 16 MB or 200 files (`policy/helpers.go:57-90`, `milvus.yaml:1018-1021`). Old files then wait 3 more hours (`milvus.yaml:1067`). Below those limits I found no deadline.
- **Milvus Lite:** compaction ignores deletes completely. It needs 4 files of similar size, or more than 32 files in total (`compaction.py:97-105`, `constants.py:25-26`).
- **`compact()` in Lite does nothing and reports success** (`servicer.py:1483-1497`). Users asked for a real one in [#406](https://github.com/milvus-io/milvus-lite/issues/406).
- **Who is hurt:** anyone with a legal duty to erase data, and anyone who deletes a lot and inserts little.
- **For our design:** trigger compaction on the share of deleted rows **and** on the age of the oldest delete. Offer a purge call that returns only when the bytes are gone. Never return success for work that was not done.

### F11. The staleness limit grew from 5 to 60 seconds in a patch release

- **Level:** A.
- **What:** Milvus reads use "Bounded" consistency by default. The bound is `common.gracefulTime`. It was 5,000 ms in v3.0.0 and v2.6.20. It is 60,000 ms in v3.0.8 and v2.6.28 ([PR #55480](https://github.com/milvus-io/milvus/pull/55480), 2026-11-13).
- **Why they did it:** with 5 s, a stalled log made every default read fail. With 60 s, a two-replica collection kept answering during a simulated power loss. That was one run on a 2.6 cluster. The PR says it does not help that case on master.
- **In fairness:** the PR says healthy reads are unchanged, because a read uses the newest data it has. Only the worst case grew.
- **Docs lag behind:** the 2.6 C++ SDK reference still says 5 seconds, according to a search result. The main consistency page gives no number.

What a user sees right after a write:

| Product | Default | Worst case in the docs |
|---|---|---|
| Milvus | May miss recent writes | 60 s |
| turbopuffer | Sees every write | Up to about 1 hour, only if the user picks "eventual" |
| Pinecone | "Eventually consistent" | No number given |

- **Pinecone's docs disagree with each other.** The limits page says there "can be a slight delay". The architecture page says "you can search data immediately after you write it".
- **For our design:** one server can simply show every confirmed write. Return a sequence number with each write, so a client can check.

### F12. Schema changes got better in Milvus and stayed rigid elsewhere

- **Level:** C, from vendor docs.

| Product | Add a field | Add a vector field | Change type or dimension |
|---|---|---|---|
| Milvus 3.0 | Yes, if nullable | Yes, since 2.6.18, if nullable | No, recreate or migrate |
| Milvus Lite | No, "schema alteration ... not available" | No | No |
| Pinecone document index | No, fixed at creation | No | No |
| turbopuffer | Yes | No, the count is fixed at creation | No, export and reload |
| S3 Vectors | Metadata is free-form, but the non-filterable list is fixed | One vector per entry | No API found |

- **The gap:** Milvus leaves old rows `NULL` in a new vector field. The user must fill them in and decide when to switch.
- **Best answer so far:** Pinecone's [namespace alias](https://docs.pinecone.io/guides/data/namespace-aliases). Build a new copy, then move a name to it in one atomic call. It cannot change dimension, because both copies share one index.
- **Milvus Lite 3 also broke its own file format.** The README says old `.db` files "are not compatible" and "automatic migration is not available".
- **For our design:** allow several named vector fields per collection, each with its own dimension and index. Add an alias that can move between fields. Store a format version in every file.

### F13. Memory limits guard writes but not reads

- **Level:** B for the report, not confirmed by maintainers.
- **Scale:** 145 Milvus issues have "OOM" in the title. "OOM" means the system killed the process for using too much memory. Of the newest 40, 20 carry a benchmark or stability tag, so many come from the project's own tests.
- **User case:** [#52847](https://github.com/milvus-io/milvus/issues/52847) (v2.5.21). A server idled at 2.3 GB with 370,000 vectors. It rose to about 7 GB with 7 to 10 users and was killed.
- **The reporter's reading of the code:** searches are limited by count and never by bytes. Under pressure the server blocks **writes** while the reads that cause it continue.
- **Status:** a maintainer doubted the cause and asked for a script. The issue closed as stale.
- **For our design:** set one memory budget for the whole process. Reserve bytes before a search starts, and return a clear "busy, retry" error when there are none.

### F14. Milvus is heavy for a small team

- **Level:** C for the requirements, A for the container list.
- **Hardware:** the 3.0 docs ask for 8 GB of RAM for standalone and recommend 16 GB and 4 cores.
- **Parts:** the v3.0.8 compose file runs etcd, MinIO and Milvus. The single-container script puts etcd inside.
- **Hidden need:** the docs say etcd should have over 500 IOPS and a p99 fsync under 10 ms.
- **The light version has other limits.** Milvus Lite allows one process per folder and says concurrent writers "are not supported safely". It has no authentication and is pure Python.
- **For our design:** this supports the plan. One process, one folder, no extra services and safe concurrent writers would fill a real gap between the two.

---

## 3. Worth copying

- **turbopuffer, write path.** Each write adds a file to a log in object storage, and concurrent writes share one commit. Confirmed means stored. The price is latency: p50 165 ms for 512 kB. [Architecture](https://turbopuffer.com/docs/architecture).
- **turbopuffer, fresh data.** Rows that are not indexed yet are still searched, by a direct scan of the log tail. The response shows how many rows that was (`exhaustive_search_count`).
- **turbopuffer, back-pressure.** When 2 GB is waiting to be indexed, new writes get HTTP 429. The server refuses instead of getting slowly worse.
- **turbopuffer ANN v3** ([post](https://turbopuffer.com/blog/ann-v3), updated 2026-05-05, C). Vectors are kept as 1-bit codes for the first pass, and full vectors stay on SSD. Fewer than 1% of candidates need the full vector. The post gives no recall number.
- **turbopuffer, honest limits page.** It lists recall as "90-100%" and says the setting is fixed.
- **turbopuffer, branches.** A copy-on-write clone of a namespace takes about 440 ms at p50. This would make safe index experiments cheap.
- **Pinecone, sequence numbers.** Each write returns `x-pinecone-request-lsn`, and each query returns the number it has reached. A client can prove its write is visible.
- **Pinecone, a clear pass rule.** "A full page with at least 9 of the exact top 10." It also counts ties at the cut-off as correct, so near-duplicates do not look like errors.
- **Milvus Lite, structure.** Write log, memory table, immutable files and one atomic manifest. It is small and readable, and its design notes state the crash cases.
- **S3 Vectors, upgrade in place.** `UpdateIndexMode` improves old indexes without loading data again.

---

## 4. Evidence against our working ideas

| Idea | Verdict | Evidence against it |
|---|---|---|
| 1. Confirmed writes can be lost | **Holds, but a plain crash is not the main cause** | In the #54436 test, `docker kill` alone recovered everything. The two proven gaps are power loss and concurrent writers (milvus-lite#395, #55454). Woodpecker syncs before it confirms (`disk/writer_impl.go:990-1003`). turbopuffer and Pinecone say a confirmed write is durable. Several "data loss" reports were visibility bugs or user error. |
| 2. Deletes stay, and erasing conflicts with crash safety | **First half holds. Second half is weak** | Milvus rewrites a segment at 20% deleted, so deletes do become real. The missing part is a trigger and a deadline. I found no case where crash safety was the obstacle. |
| 3. Schema, index and model changes are painful | **Holds, but the gap is closing** | Milvus adds and drops fields online, including vector fields. Pinecone has atomic aliases. S3 Vectors upgrades indexes in place. Filling a new vector field and switching to it is still manual. |
| 4. Filtered search returns too few results | **Holds, but it is known and solvable** | Milvus' standard path kept 0.995 to 1.0 recall in an outside test. AWS shipped a fix in 2026-09. We would match good products here, not beat them. |
| 5. Users cannot tell when recall drops | **Partly out of date** | turbopuffer has a public recall endpoint. Elasticsearch merged live query capture 11 days ago. It is still true that I found no open-source product here that reports live recall by default. |
| 6. Memory is a top complaint | **Holds, with a caution** | The count of 145 is inflated by internal tests. The clearest user report was never confirmed. |

**A fault that may matter more than idea 5:** answers that are wrong but look fine. A short page, an unreachable row and a duplicate that uses up `limit` are all detectable inside one query or one index build. They need no sampling and no exact search. I would build those checks first and add live recall second.

**Our timing risk:** live recall is a strong feature, but it may not stay unique. Elasticsearch opened the next step (storing the samples) on 2026-12-21.

---

## 5. Must decide on day one

1. **What "confirmed" means.** I suggest: synced to disk, with grouped commits. Changing this later breaks a promise to users.
2. **The commit order.** Data file, directory, manifest, then log removal. Add checksums and sequence numbers to the log format now.
3. **Searches must run on a fixed snapshot.** The recall check has to search the same rows as the original query. Otherwise new writes look like lost recall. If snapshots exist from the start, live recall is a small feature:
   - Copy about 1% of queries with their results and snapshot number. Never block the search.
   - Run exact searches in the background, under an hourly budget.
   - Keep filtered and unfiltered queries apart, and weight repeated queries.
   - Divide by the number of true results.
   - Use real queries. Stored vectors are easier to find, because each one is already in the index. ([OOD-DiskANN](https://arxiv.org/abs/2211.12850) shows that queries unlike the data are much harder.)
   - Let users turn it off, because stored queries can be private data.
4. **Several named vector fields per collection,** plus an alias. This is the way out when the embedding model changes.
5. **A format version in every file,** with a promise to read older versions. Milvus Lite 3 shows the cost of not having one.
6. **One memory budget** that covers reads, writes, index builds and caches.
7. **Replay must be repeatable.** Applying the log twice must give the same result as once.

---

## 6. Not checked

- I ran nothing. I did not repeat any power-cut test, and I did not run Milvus Lite.
- I did not confirm at run time which queue a fresh v3.0.8 standalone uses. The code and the docs disagree.
- turbopuffer's 1% sampling, recall and latency figures are its own claims. Its blog does not say what the sampling costs or how it is kept apart from live traffic.
- I read the ANN v3 and recall posts through a page-summary tool, not as raw text.
- A search summary said turbopuffer bills recall calls as queries. The API page does not say so, and I could not open the pricing page.
- I did not find Pinecone publishing recall for a user's own index. I searched its docs once for "measure recall" and got only its Postgres extension.
- The Elasticsearch accuracy figures come from the author's comment on the pull request. I read the merged capture code, not the estimator.
- The exact-search costs in F5 are arithmetic at an assumed 10 GB/s per core. We should measure them on our own scan code.
- Issue counts come from GitHub title search on 2026-12-22. I read about 30 Milvus and Milvus Lite issues, not all of them.
- Of the 13 Milvus Lite issues opened on 2026-12-22, 12 come from one account. A maintainer confirmed the cause of #395. #398 and #406 had no reply yet, but the code I read matches them.
- I did not study prices, GPU indexes, sparse vectors or Milvus cluster mode.
