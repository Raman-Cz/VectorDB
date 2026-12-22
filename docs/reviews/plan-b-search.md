# Plan review B: search, segments and threads

Reviewed on 2026-12-22: `DESIGN.md` draft 1 (sections 3, 4, 8, 9, 10, 12, 13, 14) and `DECISIONS.md` draft 1 (D9, D14 to D19, D22). No code existed.
Line numbers refer to those drafts.

**Verdict.** The base idea holds: one writer thread, sealed segments, and a snapshot for each search. Three parts must change before coding.
1. Two gaps in flush and merge bring deleted rows back for good (S1, S2).
2. Four graph rules give wrong answers with `complete: true` (S3 to S6).
3. No rule says what happens when graph builds are slower than writes (S12). They are, by a wide margin.

**How each result was found.** `[M]` = I measured it. `[C]` = I calculated it from measured numbers. `[R]` = I reasoned it from the text.

**Words used here**

| Word | Meaning |
|---|---|
| Recall | The share of the true best 10 rows that a search returned. 1.000 is perfect |
| `ef` | The length of the candidate list in a graph search. Longer finds more and costs more |
| Re-rank | Sort the best candidates again, with full vectors |
| Selectivity | The share of all rows that pass the filter |
| Fan-in | How many segments one merge joins. The design uses 8 |

**Test setup.** Apple M3 Pro, at most 4 threads. Other work ran on the laptop, so times are good to about 20%.
Data: GloVe word vectors (50 numbers). For 768 numbers, I rotated the same vectors into 768 dimensions. This keeps every distance and has the real cost of 768 numbers.
Graphs: `M = 16`, `ef_construction = 200`, by hnswlib or my own 60-line builder with fast kernels.

---

## 1. Serious findings, most harmful first

### S1. A delete that arrives during a flush is lost, and the row comes back `[R]`
- **Where:** line 171. The merge rule (line 172) copies deletes that "arrived in the meantime". The flush rule does not.
- **Sequence:**
  1. Insert row `x` at seq 10. A flush starts with last seq 10.
  2. Delete `x` at seq 11. The committer marks the row in the sealed memtable.
  3. The worker finishes. Its files hold only deletes up to seq 10. The committer publishes the segment and drops the memtable.
- **Result:** the mark was only in the memtable, so `x` is visible again at seq 11. If seq 11 replaced `x`, a search returns `x` **twice**, old and new.
- **It becomes permanent.** The next flush moves the last seq past 11 and deletes the log. No file then holds the delete.
- **Smallest fix:** use the merge rule for a flush too. At publish, the committer copies every mark with `deleted_seq > last seq` to the new segment.
- **Cost:** one pass over the marks of one memtable, about 21,000 rows.

### S2. A flush and a merge that cross can lose deletes on disk `[R]`
- **Where:** lines 171 and 172. "The committer then copies the deletes to the new segment" does not say if this means memory or a file.
- **Sequence:**
  1. A merge of segments A and B starts at seq 90. Row `r` in A is live.
  2. Delete `r` at seq 95. A flush starts with last seq 100. Its worker writes `A.dead`.
  3. The merge publishes segment C. It copies the delete of `r` to C in memory.
  4. The flush publishes: last seq 100, plus `A.dead` for a segment that is no longer listed. The old log is deleted.
  5. Reopen. The log is read from seq 101. No file says that `r` in C is deleted.
- **Result:** `r` returns after a restart. The other order has the same fault: the flush publishes first, then the merge.
- **Smallest fix:** add one rule. *"When a manifest has last seq L, the tombstone file of each listed segment holds every delete up to L. The committer checks this before each publish, and writes a missing file itself."*
- **Cost:** one small file and one sync, about 3 ms, only when the two cross. Plant this bug in the D24 test list.

### S3. The inner product transformation makes recall worse on most of the data I tried `[M]`
- **Where:** D18. The added number is correct for ranking: an exact scan gave the same order on 8 data sets (20 queries, 2,000 rows each). The graph built from it is the problem.
- **Measured:** 50,000 rows, float32, recall at `ef = 100`:

| Data | Added number, random order | Added number, longest rows first | Raw inner product, random order |
|---|---:|---:|---:|
| GloVe, natural lengths (longest is 3 times the median) | 0.767 | 0.892 | 0.981 |
| Lengths vary (lognormal, 0.5) | **0.359** | 0.990 | 0.988 |
| Lengths vary a lot (lognormal, 1.0) | **0.262** | 1.000 | 0.990 |
| One row 100 times longer | 0.929 | 0.929 | 0.864 |
| Common words longest | 0.874 | 0.964 | **0.590** |
| Common words shortest | **0.286** | 0.998 | 0.993 |
| Random Gaussian, 64 numbers | 0.383 | 0.727 | 0.770 |

- With 100,000 GloVe rows in file order, the result was 0.547 (added number) against 0.950 (raw). At `ef = 400` it was 0.690 against 0.993.
- **D18 is half right.** Raw inner product also fails on some data. With common words longest and inserted first, it gave 0.162.
- **Smallest fix:** sort the rows by length and insert the longest first. A sealed segment allows this.
- **Cost:** one sort for each build. I measured that it helps. I did not study why. Random Gaussian data stays weak, so S4's check at build time is also needed.

### S4. The 8-bit codes lose all information for some valid data `[M]`
- **Where:** D14. One symmetric scale per vector comes from its largest number. If that number is large and similar in every row, all codes become equal.
- **Measured:** 100,000 rows. The codes choose the best R rows, then full vectors rank them. Recall:

| Data | R=10 | R=20 | R=100 | R=1000 |
|---|---:|---:|---:|---:|
| GloVe, 50 numbers, cosine | 0.986 | 1.000 | 1.000 | 1.000 |
| GloVe, 768 numbers, cosine | 0.994 | 1.000 | 1.000 | 1.000 |
| 768 numbers, one position about 10 times the rest, cosine | 0.645 | 0.845 | 0.995 | 1.000 |
| 768 numbers, one position about 30 times the rest, cosine | 0.003 | 0.005 | 0.013 | 0.055 |
| GloVe with 10 added to each number, `l2` | 0.271 | 0.380 | 0.676 | 0.963 |
| GloVe with 100 added to each number, `l2` | **0.000** | 0.000 | 0.001 | 0.014 |
| Points in one city (latitude, longitude), `l2` | **0.000** | 0.000 | 0.000 | 0.010 |
| Inner product with the added number, one row 100 times longer | **0.056** | – | 0.058 | 0.073 |

- **The last row is D14 and D18 together.** The added number is the largest number in almost every row, so it takes the whole scale.
- **Result:** 10 wrong rows, `returned: 10`, `complete: true`.
- **Fix 1:** subtract the segment's mean vector before encoding. The "+100" case rises from 0.000 to 1.000 at R=20. The city case reaches 0.979 at R=100. Cost: one vector per segment, and one extra number per query.
- **Fix 2:** never put the added number of D18 into the code. The query has 0 there, so the walk does not need it. The last row rises from 0.056 to 0.995 at R=10. Cost: none.
- **Fix 3:** fix 1 does not save the "30 times" case (0.017 at R=100). So check each segment after its build: use 100 stored rows as queries, and compare the codes with an exact scan. If recall is below 0.99, walk that segment with float32. Cost: about 1 CPU second for 171,000 rows.

### S5. Filtered graph search has no stopping rule, and both readings fail `[M]`
- **Where:** lines 183 and 185. "Two lists" does not say which list ends the walk. Report 06 asked for a work limit. The design dropped it.
- **Measured:** 100,000 rows of 768 numbers, 8-bit walk, `ef = 100`, k = 10. "Topic" means the nearest of 20 centre rows.

| Filter | Matches | 8-bit scan of the matches | Rule A: the list of all rows ends the walk | Rule B: the list of matching rows ends it |
|---|---:|---:|---|---|
| random 10% | 10,111 | 0.96 ms | recall 0.879, 0.25 ms | recall 0.999, 1.31 ms |
| random 5% | 4,999 | 0.41 ms | recall 0.835, 0.24 ms | recall 0.999, 2.41 ms |
| random 2% | 1,949 | 0.17 ms | recall 0.687, 0.21 ms | recall 1.000, 4.85 ms |
| the topic farthest from the query | 5,378 | 0.55 ms | recall **0.631** | recall 1.000, **10.5 ms**, 63% of all rows visited |

- **Rule A fails silently.** The recall above already includes the fallback of line 183. The fallback counts rows, and the walk does find 10 rows. They are the wrong ones.
  In the "farthest topic" case, 40 of 100 answers had recall below 0.5 and `complete: true`.
- **The planner makes it worse.** Under rule A the graph looks cheap, so the planner picks it. At 1 million rows, 2% is 20,000 matches. A scan of that many spread-out rows took 2.0 ms, against 0.2 ms for rule A.
- **Rule B is correct but can cost 19 times the scan.** The planner cannot see this before the search, because the match count is the same.
- **Smallest fix:** rule B plus a work limit. Count the visited rows. When their cost reaches the cost of scanning the matches, stop and scan.
- **Cost:** one counter. The worst case is then about 2 times the scan. For the planner, estimate visited rows as `10 × ef / selectivity`. I measured 5 to 15 times for random filters and 34 times for the farthest topic.

### S6. Many identical vectors trap the graph search, and D17 does not repair it `[M]`
- **Input:** the same text stored many times: an empty note, a template, a footer.
- **Measured:** 50,000 GloVe rows plus copies, 500 queries. Rows that the walk cannot reach were always added, as D17 says.

| Data | Recall at `ef = 100` | Recall at `ef = 400` | Queries with 0 correct rows at `ef = 100` |
|---|---:|---:|---:|
| no copies | 0.992 | 1.000 | 0 of 500 |
| 10,000 copies of one row | 0.832 | 0.839 | 11 of 500 |
| 200 rows with 100 copies each | 0.946 | 0.998 | 17 of 500 |

- Builds with several threads differ. A second build with 10,000 copies gave 0.928 at `ef = 100` and 0.936 at `ef = 400`. Both stay far below 0.992.
- **Likely reason** `[R]`**:** the usual pruning rule keeps links between equal vectors. After about 32 copies, a copy links only to other copies. The candidate list then fills with them.
- **Smallest fix:** put each distinct vector in the graph once, with a list of its rows. A filter then passes a node if any of its rows passes. Take at most k rows from one node.
- **Cost:** one hash table during the build, and one extra lookup for each result. It also saves memory.

### S7. Keyword search deletes numbers and breaks Hindi words `[M]`
- **Where:** line 199, "Words are split at non-letters". Digits are non-letters. Vowel signs in Indian scripts are "marks" in Unicode, which are also non-letters.
- **Measured** with Python's Unicode tables:

| Text | Words by the rule |
|---|---|
| `error 404` | `error` |
| `GPT-4` | `gpt` |
| `ISO 27001` | `iso` |
| `किताब` (book) | `क`, `त`, `ब` |
| `café`, typed as `e` plus an accent mark | `cafe`. The one-character form gives `café`, so the two never match |

- **Result:** a search for `404` has no words. It returns 0 rows with `expected: 0` and `complete: true`.
- **Smallest fix:** a word is a run of letters, marks and digits. Convert the text to NFC first (one standard form for accents). If a query has no words, return an error.
- **Cost:** a Unicode table in the core. If you skip NFC in v0.1, write that limit down. This rule fixes the bytes of the index, so change it before the first file is written.

### S8. A half-filled vector field gives an incomplete answer, marked complete `[R]`
- **Where:** lines 63, 64 and 192. A row may lack a vector. "Matching rows" does not say if it includes such rows.
- **Sequence:** 1,000,000 rows. Add field `v2`. Fill 400,000 rows. Switch the default to `v2`. Search with k = 10.
- **Result if rows without a vector do not count:** `returned: 10`, `complete: true`. 600,000 rows were never considered, and nothing says so.
- **Result if they do count:** a filter with 10 matches and 4 vectors gives `complete: false` for ever, and each search runs the exact scan again.
- **Smallest fix:** `expected` counts rows that have the vector. Add a field `without_vector` with the number of matching rows that lack it. Refuse to switch the default while it is above 0, unless the caller forces it.
- **Cost:** one bit count for each segment and search.

### S9. Finite numbers give infinite or NaN scores, and these rows win `[M]`
- **Where:** line 67 refuses NaN and infinity in the input only.
- **Input, `dot`, 16 numbers:** the query is all `1e19`. Rows 0 and 1 alternate `1e20` and `-1e20`, so their true score is 0. Rows 2 to 5 hold small numbers.
- **Result:** rows 0 and 1 score NaN. The heap code from `bench/baseline/scan_cost.cpp` keeps them and rejects all better rows, because `x > NaN` is always false.
- **Input, `cosine`:** the vector `[1e-23, 1e-23, 1e-23, 1e-23]` is not zero. Its length in float32 is 0, so its unit vector is infinite. Four numbers of `1e20` become the zero vector.
- **Smallest fix:** compute lengths in float64 for `cosine`. For `dot` and `l2`, refuse a row or a query with a length above `1e18`. Check queries like rows.
- **Cost:** none that you can measure.

### S10. Reading a row by id can say "not found" for a row that always existed `[M]`
- **Where:** line 170 with the visibility rule of line 168. The id table holds only the newest version of a row.
- **Sequence:** a read takes the snapshot at seq 7. The committer replaces `x` at seq 8. The read finds the new version in the id table. It is not visible at seq 7, so the answer is "not found".
- **Measured** in a small C++ model with 3 readers and 1 writer: 29,698 wrong "not found" answers in 35.9 million reads, during 6,469 replacements.
- **Smallest fix:** each memtable row stores the position of the previous version of its id. If the newest version is too new, follow that link, then look in the older memtables and the segments.
- **Cost:** 4 bytes for each memtable row.

### S11. The memtable lock blocks writes, and on Linux it can starve them `[M]` on macOS, `[R]` for Linux
- **Where:** line 167. A search holds the shared lock while it scans up to 21,426 rows, which takes 1 ms.
- **Measured:** 3 search threads and 1 writer, 6 seconds:

| Lock | Writes done | Wait of the writer: median | Longest wait | Searches per second |
|---|---:|---:|---:|---:|
| `std::shared_mutex` on macOS | 2,957 | 1.85 ms | 3.49 ms | 1,478 |
| A lock that lets new readers pass a waiting writer | **16** | **230 ms** | **1,481 ms** | 1,881 |

- The glibc manual gives the second behaviour as the Linux default. I did not run it on Linux.
- **The opposite order hurts too.** One 16 MiB group with 4,000 texts of 1 KiB took 60 ms to split into words and index. All searches wait during that time.
- **Deadlock** `[R]`**:** a search takes the shared lock for the filter, and takes it again for the scan. If the committer starts to wait in between, macOS stops the second request. Both wait for ever.
- **Smallest fix:** store memtable rows in fixed blocks that never move. The committer adds rows, then raises an atomic row count. Marks (`deleted_seq`) are atomic. Vector scans then need no lock. Only the id table and the keyword lists need a short one, taken once.
- Split the text into words on the caller's thread. The time under the lock falls from 60 to 21 ms.
- **Cost:** more careful memtable code. The race detector must cover it.

### S12. Graph builds are far slower than writes, and no rule handles the difference `[C]`
- **Where:** lines 171 to 174 and 255.
- **Measured build cost:** 6.4 CPU seconds for 20,000 rows of 768 numbers, and 52.4 for 80,000.
- **Bulk load of 1 million rows without text:** 47 flushes, 51 graph builds, 1.84 graph inserts for each row, about 1,050 CPU seconds. At 4 threads that is over 4 minutes. Writing 3.1 GB takes about 3 seconds at 1 GB/s (an assumed speed).
- **Result 1:** if a flush includes its graph, one flush takes about 7 CPU seconds. Sealed memtables pile up in memory until the budget is full. The load then fails in the middle with the "clear error" of line 255.
- **Result 2:** a merge needs its input and its output in memory. After 1.37 million rows, the eighth large segment starts a merge of everything. It needs 5.5 GB on top of 5.5 GB.
  With a budget of 8 GB this merge can never run. No rule reports it. The purge by age needs the same memory, so deleted rows then stay on disk without a limit.
- **Smallest fix, four rules:**
  1. A flush publishes its segment without a graph. A graph is added later, by its own publish step.
  2. At most 2 sealed memtables may wait. After that, writes wait too. They fail only at the caller's time limit.
  3. A segment has a largest size: 250,000 rows, or one fifth of the budget if that is smaller. Larger merges do not happen.
  4. The budget keeps space for one merge of the largest size, before it accepts writes.
- **Cost:** about 5 large segments for each million rows, and slower writes during a bulk load. The load does not fail.

### S13. Keyword scores change when nothing changed `[C]`
- **Where:** line 200. "Word statistics come from all segments and the memtable" does not say if deleted rows count, or rows newer than the snapshot.
- **Input:** 1,000 live rows. 10 contain `red`, 12 contain `blue`. 10 deleted rows also contain `red`. Row A has `red` once, row B has `blue` once, with equal lengths. The query is `red blue`.

| | A | B | First |
|---|---:|---:|---|
| Before a merge | 3.898 | 4.393 | B |
| After a merge | 4.557 | 4.383 | **A** |

- **Result:** two identical searches with no write between them return a different order. Hybrid search uses the ranks, so it changes too. The quality check compares against a moving target.
- **Smallest fix:** count only rows that are visible in the snapshot. The committer keeps the live row count and the total word count, and stores both in each snapshot. For each query word, count its visible rows while reading its list.
- **Cost:** 16 bytes for each snapshot, and a second pass over the lists of segments that have deletes.

### S14. The live quality check reports a better number than users get `[C]`
- **It mixes in exact answers.** A search by `exact` always scores 1.0. If 80% of filtered searches are scans and the graph part has recall 0.687 (S5), the report says **0.937**.
  Fix: sample only searches that used a graph. Report the share of exact searches beside it.
- **It stays silent for the main user.** At 1%, 100 samples need 10,000 searches. A local tool with 200 searches a day needs 50 days.
  Fix: sample every graph search until there are 100 in the last 24 hours, then lower the rate. The CPU budget already limits the cost.
- **It can blame a perfect answer.** With 100 identical rows and k = 10, comparing ids gives a recall near 0.1.
  Fix: a returned row is correct if its score is at least the k-th true score.
- **It can hold old memory** `[R]`**.** A waiting sample keeps its snapshot, and so keeps segments that a merge replaced. One sample can hold gigabytes.
  Fix: a merge or flush drops the waiting samples and counts them.
- **It drops the slow cases** `[R]`**.** A full queue and a fixed CPU budget lose more samples in busy minutes and in large collections. Report the drops for each collection.
- **It hides by design:** rows that no query asked for, and rare query types. State this beside the number.

### S15. One old delete rebuilds a whole graph, each day `[C]`
- **Where:** line 173, "or a tombstone older than the purge age (24 hours)".
- **Input:** 1 million rows in 12 segments, and about 100 deletes a day, spread over the rows.
- **Result:** almost every segment has an old delete each day. The engine rewrites about 4 GB and spends about 760 CPU seconds, for 100 rows. On a laptop battery, users will notice.
- **Smallest fix:** build the links from 8-bit codes, not float32. I measured 3.2 times less CPU at the same recall (0.969 against 0.971, 80,000 rows). The daily cost falls to about 240 CPU seconds.
- **Cost:** segments that fail the check in S4 still need float32. A later version can copy the old graph and repair only the links to deleted rows.

---

## 2. Numbers to change

| Design value | Measurement | Proposal |
|---|---|---|
| Flush at 64 MiB | 21,426 rows of 768 numbers, or 16,085 with 1.1 KB of text and metadata | Keep it |
| Graph from 20,000 rows | It sits on top of the flush size. With text, no flushed segment gets a graph. Without text, each one does, and a merge soon discards it. After the same load, 99,240 rows or 14,404 rows have no graph | **100,000 rows**, or a scan time of 1.5 ms. After a load, up to 143,000 rows are scanned: about 2.1 ms with 8-bit codes, 6.8 ms with float32. It saves about 330 of 1,050 CPU seconds |
| Scan of small segments, code type not stated | 100,000 rows: 4.77 ms float32, 1.49 ms 8-bit with 30 rows re-ranked | Scan with 8-bit codes, then re-rank. Do not call that `exact` (see section 3) |
| Number of candidates to re-rank, not stated | For k = 10, R=15 gave 1.000 on GloVe at 50 and 768 numbers | `max(2k, k + 20)` for scans. All `ef` candidates for graphs |
| `ef`, not stated | One graph at `ef` 80: recall 0.965, 0.19 ms at 100,000 rows of 768 numbers | Default 100, and never below k |
| D9: change if more than 2 times slower than one graph | 188,000 rows of 50 numbers, 12 segments against 1 graph: **5.5 times** slower at the same `ef`, **2.0 times** at the same recall | Lower `ef` when there are many segments. 12 segments at `ef` 30 gave 0.955; one graph needs about 100. State in D9 that the limit is reached after a bulk load |
| Fan-in 8 | Fan-in 4 gives 8 segments, not 12. Search is about 1.8 times slower than one graph at the same recall. The build costs 1.6 times more CPU | Keep 8 |
| Links from float32 (report 06) | 20,000 rows: 6.4 against 1.9 CPU seconds. 80,000 rows: 52.4 against 16.3. Recall is equal | Links from 8-bit codes |
| A read-first request starts a new group (line 77) | A sync takes about 3 ms, so 64 callers of `rows/update` share about 330 updates per second **in total** `[C]` | Start a new group only if a request reads an id that the current group changes, or reads by filter |

**Memory for 1 million rows of 768 numbers** `[C]`

| Part | GB |
|---|---:|
| Full vectors | 3.07 |
| 8-bit codes | 0.77 |
| Graph | 0.14 |
| Ids (36 bytes each) and id tables | 0.06 |
| Tombstone numbers | 0.01 |
| **Vectors in total** | **4.05** |
| Two memtables | 0.13 |
| A merge of 8 flushed segments | + 0.69 |
| A merge of all rows (at 1.37 million rows, on top of 5.55) | + 5.55 |
| Text and metadata, 1.1 KB each, if kept in memory | + 1.1 |
| Keyword index, 150 words of 8 bytes for each row, if kept in memory | + 1.2 |

- The design does not say where text, metadata and the keyword index live (line 254). That is a difference of over 2 GB.
- D14 says that codes are "4 times smaller". In v0.1 the full vectors stay in memory too, so **the codes add 25%**. They give speed, not memory. Say so.
- **Adding a second field (D19):** each row is replaced once. I simulated 1 million rows: about 6 graph inserts for each row, so over 30 CPU minutes, and 8 GB of vectors at the end.

---

## 3. Ambiguous rules, with exact wording

**Filters.** For each input, two careful engineers could return different rows.

| Input | Reading 1 | Reading 2 | Proposed wording |
|---|---|---|---|
| `not (a eq 1)`, row has no `a` | matches | does not match (line 209 lists only `not exists` and `ne`) | "Each rule gives true or false for a row. `not` flips it. So `not (a eq 1)` matches a row without `a`." |
| `{"a": null}` with `exists a` | true | false | "`exists` is true if the key is present, also when its value is null." |
| `a eq null`, row has no `a` | matches | does not match | "A missing field is not null. `eq null` matches only a stored null." |
| `a ne 1`, `a` is `"1"` | matches | error | "`ne` is exactly `not eq`. A different type matches `ne`." |
| `tags eq "x"`, `tags` is `["x"]` | no match | match (as in Qdrant) | "`eq`, `ne`, `in` and the order rules compare the whole value. Only `contains` looks inside a list." |
| `a contains "b"`, `a` is `"abc"` | match | no match | "`contains` is false if the field is not a list." |
| `[1]` against `[1.0]`, `0.0` against `-0.0` | equal | not equal | "Numbers are compared by value at each depth. The field index stores equal numbers under one key." |
| `false lt true`, `[1] lt [2]` | true | false | "Order exists only between two numbers or two strings." |
| `"Z" lt "a"`, accents | by bytes | by language | "Strings are compared by their UTF-8 bytes. No language rules, no normalization." |
| Objects with keys in another order | equal | not equal | "Objects are equal if they have the same keys with equal values, in any order." |
| Field `a.b` | the key `"a.b"` | key `b` inside `a` | "A field is a list of keys: `["a","b"]`. The text form `a.b` means the same. A key that contains a dot needs the list form." |
| `and []`, `or []`, `in []` | true, false, false | error | "An empty `and`, `or` or `in` is an error." |
| `9223372036854775808` | becomes a float | wraps to negative | "An integer outside 64 bits is an error, in rows and in filters." |

**Search**

| Rule | Problem | Proposed wording |
|---|---|---|
| Equal scores | Two rows with the same text have the same score. A merge can swap them | "Sort by score, high to low. Then by id bytes, low to high. Cut at k after this sort." |
| `exact` (line 194) | A scan with 8-bit codes gave recall 0.000 on the city data (S4) | "`exact` means that float32 vectors ranked every matching row. A scan with codes is `scan`." |
| Matches (line 179) | Deleted rows are not mentioned | "A match passes the filter, is visible at the snapshot seq, and has the searched field." |
| "Higher is better" with `l2` | `-d`, `-d²` or `1/(1+d)` | "The score is the inner product for `dot`, the cosine for `cosine`, and minus the squared distance for `l2`." |
| Rank in hybrid search | It can start at 0 or 1, for each segment or for all | "Ranks start at 1. They are taken after the segments are joined and sorted." |
| Depth of each list in hybrid search | A row at rank 11 in both lists scores 0 at depth 10 and 0.0282 at depth 100. Rank 1 in one list only scores 0.0164 | "Each list has `max(100, 5k)` rows. The response repeats the depth." |
| `expected` for keyword and hybrid search | Not defined | "Keyword: visible rows that pass the filter and hold at least one query word. Hybrid: rows in either set." |
| Filter and word statistics | Counted with or without the filter | "Statistics ignore the filter." |
| Delete by filter (line 77) | On the committer it stops all writes. On another thread it misses writes | "The committer evaluates it. Other writes wait. A caller can set a time limit." |
| "95% range" (line 230) | 100 perfect samples give 1.00 to 1.00 with the plain formula | "A Wilson range, with n = number of queries." It gives 0.963 to 1.000 |
| "The lowest 5%" | A mean or a limit | "The recall value that 5% of the sampled queries are at or below." |
| "Similar size" (line 173) | Each engineer picks another factor | "Level = floor(log8(bytes / 32 MiB)), at least 0. Merge when a level has 8 segments." A flush of 64 MiB is level 0, and 8 of them make level 1 |

---

## 4. Parts that held up

- **A search never sees half a request.** I traced each point between apply and publish. Rows of an unpublished request have a higher seq. This needs one atomic switch of seq, memtable list and segment list. Write that sentence into line 79.
- **A confirmed row is visible.** The snapshot is published before the answer (steps 6 and 7).
- **Old searches survive a flush or merge.** They keep their own lists. I looked for a snapshot with an old seq and a new segment, and found none.
- **`expected` against `returned` with many segments.** If each segment returns `min(k, its matches)`, the joined list is never short.
- **8-bit codes on ordinary data.** Recall was 1.000 with 15 candidates, at 50 and 768 numbers. A row with the usual spread is safe.
- **"Scan everything above one match in five".** 19,899 spread-out matches took 4.61 ms. All 100,000 rows took 4.77 ms.
- **The cost of an exact check.** I measured 47.7 ms for each million rows of 768 numbers. The synthesis says about 45 ms.
- **D9's main choice.** I expected 12 segments to be about 10 times slower than one graph. It was 2.0 times at equal recall.
- **Rank fusion across segments** is well defined, if the ranks are taken after the join.

## 5. Not checked

- **No engine exists.** S1, S2 and S8 are reasoned from the text. Nobody has reproduced them.
- I ran no test at 1 million rows of 768 numbers. Build times above 80,000 rows are extrapolated: 0.32, 0.49 and 0.66 ms for each row at 20,000, 40,000 and 80,000.
- My 768-number vectors are rotated GloVe vectors. I had no real text embeddings. Test S4 on the first real model you support.
- hnswlib builds with 4 threads differ from run to run. In the duplicate test (S6) the difference reached 0.1 in recall.
- `docs/API.md` and `docs/CODE_RULES.md` appeared during this review. I did not read them. They may already settle some rules of section 3.
- I did not test on Linux. The starvation in S11 comes from the glibc manual and my imitation of that lock.
- I did not measure how a sync of a large merge file delays the sync of the log on the same disk.
- I did not measure the time to read unindexed metadata row by row.
- I did not check purge, the log format, recovery or the HTTP interface, except where they touch S1 and S2.
- `M`, `ef_construction` and 0.99 in S4 are my choices. I did not tune them.

The experiment scripts are in `/private/tmp/claude-501/-Users-mehak-Desktop-Personal/07e53cea-6a35-46aa-98b3-add0fafbfaf9/scratchpad/review-search/`. A reboot can delete that folder.
