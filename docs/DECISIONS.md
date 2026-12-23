# Decisions: what we chose, and why not the opposite

Status: **final for v0.1**. Written on 2026-12-22 and 23, after three reviews and one repeated storage review. Evidence is in `docs/research/`, `docs/reviews/` and `bench/baseline/`.

Each entry has four parts: the choice, the reason, the rejected option with its cost, and what would change our mind.

## Product

### D1. A local store for text and vectors, for one machine
- **Choice:** a library that runs inside an app, plus a small server on top of the same library.
- **Why:** claude-mem left Chroma, mostly over faults in managing its separate process. Other users need several processes on one store.
- **Not covered:** v0.1 has Python and C only. Node and Bun users, such as claude-mem itself, would need the server.
- **Rejected: server only, like Qdrant.** It repeats the sidecar problem. **Rejected: library only, like zvec.** Several workers then cannot share a store.
- **Rejected: a cluster.** It multiplies the failure cases, and Qdrant, Milvus and Weaviate already do it.
- **Change our mind if:** builders tell us they use only one of the two forms.

### D2. The headline is "one store, hybrid search, real deletes, honest answers"
- **Why:** report 08 found demand for these. It found 0 votes for durability and recall.
- **Rejected: "proves it never loses data".** It brings trust but not users. "Proves" also recalls ParticleDB, where Jepsen found 96 issues.
- **Rule:** we never write "proven", "verified" or "never loses data". We write what a test checked, and how often.

### D3. Our own file format, not SQLite
- **Choice:** our own log, segments and manifest, under the goal "learning and testing project".
- **Why:** SQLite stops at a damaged log record and reports no error, so D12 cannot be built on it. Our own files also let us control and test every failure. The owner asked for a complete engine, not an extension.
- **Strongest rejected option: SQLite holds rows, text and deletes, and our files hold only graphs.** It would remove most of the storage work, it is far better tested than our code will be, and it gives reach.
  Real deletes, one log and grouped writes are all possible there, so they are **not** reasons against it.
- **Change our mind if:** the goal becomes "get users", or the five-author test says "I will not add a second store next to SQLite". **The owner should confirm this decision.**

### D4. Working name `vecwell`, licence Apache-2.0
- **Name:** free on PyPI, npm, crates.io and GitHub on 2026-12-22. Trademarks and domains were not checked. The owner makes the final choice before anything is published.
- **Licence:** 49 of the 100 top vector database repositories use Apache-2.0. It adds a patent grant that MIT lacks.
- **Rejected: AGPL or a custom licence.** One reader left sqlite-vector over its licence, and the project later moved to Apache-2.0.

## Language and dependencies

### D5. C++20 for the engine
- **Why:** the owner's earlier engine is C++, the vector instructions are direct, and one C interface serves every language.
- **Rejected: Rust.** It prevents many memory and thread bugs at compile time, which is a real loss for us. We pay for it with sanitizers, fuzzing and strict ownership rules.
- **Change our mind if:** sanitizers keep finding memory bugs after the first stage.

### D6. No dependencies in the core. Three small ones around it
- **Core:** only the C++ standard library and the operating system.
- **Around it:** `cpp-httplib` (HTTP), `nlohmann/json` (JSON), `doctest` (tests). Each is one header file with an MIT licence, stored in the repository at a fixed version.
- **Rejected: our own HTTP and JSON code.** Parsers for untrusted input are a common source of security bugs.
- **Rejected: RocksDB as storage.** It is large, and its default treats mid-log damage as the end of the log.

## Storage

### D7. One log for the whole database
- **Why:** separate logs per index are the root cause of most index and data mismatches in Weaviate.
- **Rejected: one log per collection.** It allows separate checkpoints, but it loses atomic changes across collections and multiplies syncs.
- **Cost:** a checkpoint covers all collections that changed.

### D8. Immutable files plus one manifest
- **Why:** flush, merge, purge, backup and recovery all become the same step: write new files, sync, switch the manifest, delete old files.
- **Rejected: update files in place.** hnswlib does this, and Chroma's torn files come from it.
- **Rejected: a page store like SQLite.** It is good for small updates, but graph and vector data are large and rewritten rarely.
- **Cost:** data is written more than once. We measure the factor and publish it.

### D9. New rows are scanned exactly. A graph is built only for large sealed segments
- **Why:** a scan of 10,000 rows of 768 numbers takes 0.4 ms here for rows in a row, and 2.1 ms for spread-out rows. A sealed segment never changes, so its graph needs no locks after the build, no slot reuse and no repair after deletes.
- **Rejected: one live graph that changes in place** (hnswlib, Weaviate, and report 06's advice). It keeps one graph per collection, so searches are cheaper.
  Its cost: concurrent updates, unreachable rows after many deletes, and a graph log of its own.
- **Cost:** a search visits several segments, and merges rebuild graphs.
- **Measured in the review:** after a bulk load, 12 segments took 2.0 times as long as one graph at equal recall. That is our limit. The largest segment size keeps the number of segments low.
- **Change our mind if:** the finished engine is slower than that.

### D10. Sync before confirming, by default
- **Choice:** `disk` is the default. `os` is a named faster level. Every write response says which level it reached.
- **Why:** six products confirm first and sync later. Users learn this only after a power cut.
- **Rejected: a fast default.** It wins benchmarks. Changing a default from fast to safe later looks like a slowdown.
- **Cost:** about 350 waiting writes per second for one client on this Mac. Batches and shared syncs reduce it.

### D11. After a failed sync or a failed log write, the database stops writing
- **Why:** a second sync can report success after the data was dropped (USENIX ATC '20).
- **Rejected: retry.** On macOS, LevelDB does a hidden retry. SQLite does it when `fullfsync` is on; the default is off.
- **Why a failed write counts too:** the part of a group that was written hides every later group from the next open. The storage review lost confirmed writes this way in its model.
- **Cost:** a full disk could make the database read-only. The committer therefore checks the free space before each group (design 4).
- **Rule:** at reopen, the recovered state is written to new files and synced before any request is served.

### D12. Refuse to open when confirmed data is damaged
- **Why:** SQLite, RocksDB and PostgreSQL stop at the damage and open with writes missing.
- **Rejected: open with what is readable.** It is friendlier, but the loss is silent.
- **Cost:** a refusal feels like total loss, so a `salvage` command ships in the same version.
- **Limit:** damage in the last group of a busy log cannot be told from a torn write. If the end of the newest log is missing, for example in an incomplete copy, every request in that end vanishes without an error, also a confirmed one. Each published manifest stores the highest synced group, so both cases cover only what came after it. A close publishes the manifest once more, so nothing can vanish from a closed database without an error. After a crash, `clean_end` in the stats is false, and `check_folder()` gives a note.

### D13. No `mmap`
- **Why:** the OS can write or fail at any time, errors arrive as signals, and a simulated disk cannot replace it.
- **Rejected: `mmap` for sealed files.** It gives fast starts and shared memory between processes. This is a real loss for D1.
- **Change our mind if:** start time or memory is the top complaint. Sealed files make it possible to add later.

## Search

### D14. 8-bit codes with a stored error, so that a scan stays exact
- **Choice:** each row stores a small code and the size of its error. A scan uses both to decide which rows need a full check.
- **Why:** codes made our scans 2 to 9 times faster on random numbers. The usual shortcut (rank the best 20 by code) found half of the right rows for map points, and none in one case of the review. With stored errors, nine data sets gave recall 1.000.
- **Cost:** 8 bytes for each row, and more full checks on unusual data (up to 15,503 of 100,000 rows in the worst case that we tried).
- **Limit:** the full vectors stay in memory, so v0.1 gains speed and saves no memory.
- **Rejected for now: RaBitQ and TurboQuant.** They are smaller, but their published claims are disputed.

### D15. The planner compares costs, not a fixed count
- **Why:** a fixed limit of 40,000 matches costs 4 to 13 ms here, depending on the vector size.
- **Rejected: a constant from a paper or another product.** It is tuned for another machine.

### D16. Every answer says if it is exact
- **Choice:** each response has `returned`, `expected`, `exact`, `stopped_early`, `rows_without_vector` and the method used.
- **Why:** pgvector, Milvus Lite and S3 Vectors can return too few rows without a warning.
- **Rejected: one field `complete`.** Our first draft had it. It would have been true for a graph answer that missed better rows.

### D17. Rows that the graph loses become extra starts
- **Why:** HNSW does not guarantee that a search finds each row. After each build we search every row with its own vector. A row that is not found becomes a start for every search. This repeats until no row is lost, because one more round still lost up to 100 rows.
- **Our first version was too weak.** It listed only the rows that no path reaches. The review built 100,000 rows with 50 small groups: 721 of the 1,500 rows in these groups were not found by their own vector, although a path existed. The graph rated itself 0.99.
- **Rejected: compare every lost row in every search.** That is about 800 more comparisons for each search. One start for each lost group is enough.
- **Rejected: repair links only.** Repair can fail, and nothing would show it.
- **Cost:** on synthetic data with many small groups, the build takes 2 to 2.7 times as long, and searches with 250 to 370 extra starts are 17% to 49% slower. On GloVe word vectors no row was lost, so only the build gets slower (12 to 15 s, now 18 to 19 s on one thread).
- **Limit:** a row is found by its own vector at effort 100 or more, without a filter. A query of another kind can still miss it (D18).

### D18. A graph must earn its place
- **Choice:** after each build we compare the graph with an exact scan. Below 0.95 recall, the segment is scanned instead.
- **Why:** graphs fail on some data without a sign. In the review, inner product with an added number gave recall 0.36 when row lengths varied. Inserting the longest rows first gave 0.99.
- **Rejected: trust the build.** Two public reports (zvec #975, Milvus #51821) show low recall with inner product and no warning. We have not reproduced them.
- **Limit:** the check uses stored rows as queries. Queries of another kind can be much harder. With queries from another direction, the review measured recall 0.58 where the check said 0.96. So the quality call accepts queries, and the documents say this openly.

### D19. Several named vector fields per collection, from the first version
- **Why:** a new embedding model then means "add a field, fill it, switch the default, drop the old one".
- **Rejected: one vector per row.** It is simpler, but a later change breaks the file format.

## Deletes

### D20. Two states: deleted and purged
- **Deleted:** at level `disk`, the row never appears again, also after a crash. True when the call returns.
- **Purged:** no file in the data folder holds its bytes. True after a purge, which runs on request, at 20% deleted rows, or after 7 days.
- **Rejected: zero the bytes in place.** A crash in the middle damages live data, and SSDs keep old cells.
- **Limit:** backups, OS snapshots, swap and SSD cells are outside our control, and we say so.

## Access

### D21. One process owns the folder. Others use the local server
- **Why:** it is the smallest correct answer to "several processes". A second process gets an immediate error that names the server option.
- **Rejected for v0.1: other processes read the files directly.** SQLite does this well. Without `mmap`, each reader needs its own copy in memory.
- **Cost:** the server is again a process that somebody must start and watch.
- **Partly prepared:** each log group records what was already safe. Purge would still need a way to see other readers.

### D22. IDs are strings
- **Why:** one type avoids the question of whether `1` and `"1"` are the same row.
- **Rejected: numbers and strings.** It is more convenient, and it doubles the edge cases.

### D23. The server listens on this machine only
- **Choice:** `127.0.0.1` only, with checks on `Host`, `Origin` and the content type (`API.md` section 9). A key is optional.
- **Why:** any web page can send a simple request to a local server without asking. Our first draft checked only `Host` and would have let a page delete data.
- **Rejected for v0.1: other addresses.** Plain HTTP would expose the key and the data.

### D26. Marks live in the manifest
- **Choice:** the manifest holds all delete marks. They have no files of their own.
- **Why:** the review found three ways to lose a delete when a flush and a merge cross. One file that holds everything removes the crossing.
- **Rejected: one small file per segment, with rules for the order.** It writes less, but the rules were hard to get right twice.
- **Cost:** at most one bit per row in each manifest, about 1.2 MB for 10 million rows.
- **Checked:** the repeated review found no lost mark in 1,246,747 runs of its model.

### D27. A backup copies the log, and a flush removes dropped collections
- **Choice:** a backup copies the live logs and does not flush. A flush leaves out the segments of dropped collections.
- **Why:** the manifest can hold a mark whose new row is only in the log. An empty log in the copy lost such rows. With the log in the copy, the flush before a backup has no purpose.
  A dropped collection has no marks, so the rule "purge after 7 days" never found it.
- **Rejected: store the time of each drop, and purge by age.** It adds a stored value and a second rule for the same goal.
- **Checked:** the owner of the design tested both changes in the reviewer's model. The first version failed: a purge could wait forever for a file of a discarded part. With the rule "discarded work deletes its files" there were 0 failures in 1,829,018 runs.
- **Cost:** a dropped collection cannot be brought back after the next flush.

### D28. The id table is built at open, not stored
- **Why:** a stored table must be checked by one search for each row. A hostile table with no empty place makes each search visit every place: about 10^12 steps for 1,000,000 rows.
- **Measured** on this Mac, 1,000,000 ids: building takes 32 ms, checking a stored table takes 40 ms. The table would also add 8 MB to the file.
- **Rule:** building stops with "damaged" after 16 steps for each row plus 1,024. Normal ids needed at most 1.5 steps for each row.
- **Rejected: keep the table and limit the steps.** It keeps a part of the file that costs more than it saves.
- **Change our mind if** ids no longer fit in memory. Then a table on disk is needed.

### D29. Memtables and segments look the same to a reader
- **Choice:** one interface (`RowSource`) for every place that holds rows. A search, a flush, a merge, a purge and `salvage` use only this interface. One class (`PickedContent`) builds the content of every new segment.
- **Why:** each rule then exists once. A row that is wrong in a merge would also be wrong in a flush, where the model test finds it sooner.
- **Rejected: a special path for each case.** It can be faster, for example by copying whole sections in a merge. It doubles the places where a row can get lost.
- **The keyword index of a new segment** is joined from the indexes of its sources, word by word. Splitting the texts again would be simpler, but the words of 1,000,000 texts need more than 1 GiB of memory. The tests build each index in both ways and compare the bytes.
- **Cost:** a merge computes codes and field indexes again.

### D30. Several text fields: the scores are added
- **Why:** it is the simplest rule that a user can check by hand, and each field keeps its own statistics.
- **Rejected: one common statistic over all fields (BM25F).** It ranks titles against long bodies better, but it needs a weight for each field, and nobody has asked for weights yet.

### D31. Each log group carries a keyed proof of its place
- **Choice:** 8 bytes for each group, computed with SipHash from the header, the file number and the position. The key is secret.
- **Why:** after a power cut, the reader searches the damaged part for later groups. A client could store bytes that look like such a group. Our first version mixed the secret into the 32-bit checksum. The review showed that one 32-bit number is then enough for every place, and that guesses add up over several crashes.
- **Rejected: a cryptographic signature of the whole group.** It costs time for each byte, and only the header can prove something.
- **Limit:** somebody who can read the folder can read the secret.

### D32. Every log file holds a copy of the secret
- **Choice:** the header block of each log stores the 16 secret bytes, under the checksum of the header. An open compares them with the manifest. `salvage` takes them from a log header if the manifest is lost. It never uses a group without a right proof.
- **Why:** the manifest is one file, and it can be the damaged one. Without the secret, nothing can tell a real group from bytes that a client has stored.
- **Rejected: without a secret, accept a group if its numbers fit the groups around it.** A review found three attacks on this rule:
  - a long chain of forged groups wins against a shorter chain of real ones;
  - a false header claims a range, and the real groups in this range are then ignored;
  - a limit on the number of damaged parts, which the running time needs, drops real groups.
- **Cost:** if the manifest and all log headers are damaged, the logs give no rows. The segments still do.
- **Limit:** somebody who can read the folder can read the secret, as in D31.

### D33. A segment keeps no file open
- **Choice:** a segment opens its file to read a text, and closes it again. The committer deletes an old segment only when the last search or job that can read it has ended. Until then the name stays in the list of unused files.
- **Why:** a shell on macOS allows 256 open files. With one open file for each segment, a flush of 1,000 collections failed at file 254, and after that the database could not be opened.
- **Why this is safe:** a segment that is in no snapshot can never come back into one, so nobody can begin to use its file later. After a crash, the next open deletes the file. The space on the disk comes back at most 1 second later than before. Before, an open file kept the space for the same time.
- **Rejected: open the old file just before its name is deleted, and keep it open.** This needs a second way to find a file, a race between the two ways, and a rule for the case that this open fails.
- **Rejected: a cache of open files.** It is faster, but it needs a size, and several databases in one process share the limit.
- **Cost:** a `get` with a text of 100 bytes takes 23 microseconds instead of 10 for each row, measured on a busy Mac. A merge opens each file once for all its texts.

### D34. A rewrite that removes deleted data goes above the memory budget
- **Choice:** a rewrite of a purge, or one that the purge age or a dropped field asks for, takes the memory that it needs, also if the budget is full. Every other merge waits for memory.
- **Why:** "deleted means gone" is the main promise. With a budget of 64 MiB and vectors until a put was refused, one deleted row was still in its file 45 seconds after the purge began. The rewrite needed 58 MiB more than the budget had, and that never changes by itself.
- **Limit:** one worker builds all rewrites, so only one of them does this at a time. The stats show the use above the budget. Puts and sets are refused in that time. Deletes and searches go on.
- **Cost:** in the case above, the real heap grew from 53 to 106 MiB for 0.1 seconds. A search with an old snapshot keeps the old segments in memory, so beside it a purge can hold two copies of all rows until the search ends.
- **Rejected: refuse puts earlier, so that a rewrite of the largest segment always has space.** A new segment can be almost as large as the budget, so half of the budget would stay empty all the time.
- **Rejected: write the segment in small parts.** This is possible later, but then one segment becomes several, and each purge would make the folder worse.

### D35. The constant of the rank fusion is 10
- **Choice:** in a hybrid search, a row gets `1 / (10 + rank)` from each list. Until 23 December 2026, the constant was 60, the usual value from the first paper about this method.
- **Why:** we measured 4,022 questions of two public sets (SciFact and NFCorpus). With 10, nDCG@10 changed by +0.019, +0.014, +0.002 and +0.006 in the four groups of questions. Three of these changes are probably not chance (95% interval). The third one can be chance. All numbers: `bench/results/2026-12-23/ranks.md`.
- **Rejected: 2.** It is better on SciFact (+0.026 and +0.016), but not on the test questions of NFCorpus (-0.002). Qdrant uses 1 in the same formula.
- **Not decided: stems.** To count "run" and "running" as one word gives the larger gain (+0.009 to +0.031). It needs a language for each text field, so it is not in v0.1.
- **Limit:** both sets are English and scientific, with one small vector model. We saw all four groups before the choice, so 10 is not proven to be the best number.

## Process

### D24. Tests are checked too
- **Choice:** we plant known bugs in the code, one at a time. A test must fail for each one.
- **Why:** on rqlite, a green durability test proved nothing, because its disk faults were off.

### D25. We publish results that make us look bad
- **Choice:** benchmark scripts, raw output, and a "when to use something else" page ship with the code. The label is `v0.1 alpha`, and the README says that AI agents wrote the code, and which parts the owner has reviewed.
- **Rule for hnswlib:** it has fast distance code for Intel processors only. On ARM we compare with a version that uses NEON distance code (`bench/baseline/hnswlib_neon.cpp`), and we show both. With NEON code, hnswlib answered 1.2 to 1.5 times more queries per second on GloVe (100,000 rows, 50 numbers).
