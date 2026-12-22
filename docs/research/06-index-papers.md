# 06. Research papers on vector indexes, 2023 to December 2026

Written 22 December 2026. Evidence levels follow `BRIEF.md`: **A** = checked in source, **B** = reported with a reproduction, **C** = claimed only.
"My calculation" and "my test" mark work done for this file. No paper states those numbers.

**Terms used here**

| Term | Meaning |
|---|---|
| Recall@k | The share of the true k nearest vectors that the search returned. |
| HNSW, Vamana | Graph indexes. Each vector is a node. A search walks along edges toward the query. |
| `ef` | The length of the candidate list during a graph search. A larger `ef` gives more recall and more work. |
| Selectivity `s` | The share of all vectors that pass the filter. `s = 1%` means 1 in 100 passes. |
| Passing set | The exact list (or bitmap) of vectors that pass the filter. |
| Exact scan | Compute the distance to every vector in the passing set. Recall is 100%. |
| Tombstone | A mark that says "deleted". The data stays in place. |
| Re-ranking | Search with small codes first, then sort the best candidates by exact distance. |

## 1. Top 5 findings

1. **No graph method in these papers is robust at every selectivity.** The systems that stay near-exact switch to an exact scan when few vectors pass (finding 1).
2. **ACORN-1 returns fewer than k results at low selectivity, with no error.** At 0.1%, 100% of queries came back short (finding 2).
3. **Recall can look healthy while vectors become unreachable.** After repeated hnswlib slot reuse, 3% to 4% of points had no path to them (finding 5).
4. **A soft delete leaves the full vector in memory and in the saved file.** I confirmed this in hnswlib source (finding 6).
5. **About 460 random queries with exact answers give recall within ±2 points at 95% confidence.** This holds in the worst case and needs no learned model (finding 13).

## 2. Findings

### Question 1: filtered search

#### Finding 1. The robust systems count first, then choose between an exact scan and the graph
- **Evidence: A and B.** Status: true today.
- Milvus uses an exact scan when at least 93% of vectors are filtered out: `kHnswSearchKnnBFFilterThreshold = 0.93f`. Source: Knowhere `src/index/hnsw/impl/IndexConditionalWrapper.h:29`, commit `d270e48b`, 22 Dec 2026.
- Milvus also repairs short answers. If the graph returns fewer than k results and more vectors are eligible, it runs an exact scan. Source: `src/index/hnsw/faiss_hnsw.cc:1544-1559`, same commit.
- Weaviate uses a count: `DefaultFlatSearchCutoff = 40000`. Source: `entities/vectorindex/hnsw/config.go:34`, commit `734db69a`, 22 Dec 2026. The search compares it with the size of the passing set (`adapters/repos/db/vector/hnsw/search.go:138`).
- A system study of FAISS, Milvus and pgvector credits this mix for the stable recall of Milvus ([2602.11443](https://arxiv.org/abs/2602.11443), Feb 2026).
- The SIGMOD 2026 study tests up to 10M vectors. It says: "For very low selectivity (<1%), Milvus-HNSW is preferred because of its stable and efficient scan strategy" ([2508.16263](https://arxiv.org/abs/2508.16263)).
- **Who is hurt:** users of an engine with no exact path, on every narrow filter. In the YFCC tag workload, 70% of queries select under 1%, and 47% select under 0.1% (RACORN paper).
- **Root cause:** a graph search must visit about `ef / s` nodes to find `ef` passing nodes. The work grows without limit as `s` falls.
- **For our design:** the exact scan is a main path, not an emergency path.

#### Finding 2. ACORN-1 fails silently at low selectivity, and a larger `ef` does not fix it
- **Evidence: B** ([RACORN, 2607.00768v2](https://arxiv.org/abs/2607.00768), 6 Nov 2026, preprint). Settings: M=16, ef=100, k=100, uniform random filter.

| Data | s | ACORN-1 recall | ACORN-1 queries with < k results | HNSW in-filter recall | HNSW in-filter latency |
|---|---|---|---|---|---|
| GIST 1M | 3% | 0.628 | 1.1% | 0.908 | 65.3 ms |
| GIST 1M | 1% | 0.379 | 10.5% | 0.936 | 138.8 ms |
| GIST 1M | 0.5% | 0.147 | 48% | 0.948 | 226.7 ms |
| GIST 1M | 0.1% | 0.005 | 100% | 0.965 | 590.2 ms |
| SIFT 100M | 1% | 0.403 | 2.4% | 0.970 | 100.9 ms |
| SIFT 100M | 0.1% | 0.005 | 100% | 0.989 | 754.6 ms |

- "In-filter" means: walk through failing nodes, but return only passing nodes. It gave zero short answers in every cell.
- When `ef` rises from 100 to 1,600 at 0.5%, ACORN-1 recall reaches at most 0.53.
- The hardness benchmark agrees. ACORN "breaks down" below about 0.1% and stops early, "inflating QPS despite failed retrieval" ([2606.14193](https://arxiv.org/abs/2606.14193), Jun 2026).
- **Status:** the RACORN paper says Lucene, Weaviate, Qdrant and Vespa run ACORN-1 over pruned graphs. Weaviate's default strategy is `acorn` (`config.go:40`, level A). I did not test those products. Their exact-scan switch hides part of the failure.
- **Root cause:** ACORN-1 expands only passing nodes. When too few neighbours pass, the walk has nowhere to go and stops.
- **Who solves it:** RACORN adds some failing nodes as "bridges". It reaches 0.95 recall from 3% down, and runs 1.3 to 8.4 times faster than in-filter HNSW at 1%.

#### Finding 3. The crossover is a number of matches, not a percentage
- **Evidence: B** for the paper rows, **my calculation** for the last two rows.

| Source | What it states |
|---|---|
| RACORN | Exact scan wins when `s` is below about 0.5%, if the passing set is already known. At 0.1% it wins on every dataset, by 6 to 238 times. |
| RACORN, at 1% | The exact scan loses only "on the three datasets of 25M vectors and more". |
| NaviX artifact (reported by RACORN) | Exact scan when 30,000 or fewer vectors pass. |
| Weaviate | Exact scan when fewer than 40,000 vectors pass. |
| Milvus | Exact scan when `s` is 7% or less. |
| System study | IVFFlat wins at 5% or less. HNSW wins at 20% or more. |
| SIEVE ([2507.11907](https://arxiv.org/abs/2507.11907)) | Its cost model sets the two costs equal at 1,000 matches, with ef = k. |
| SIGMOD 2026 study | Above 50%, plain Faiss-HNSW is often the most efficient. |
| My calculation, 1M vectors | Exact scan wins when `s` is below about 3.9% (39,000 matches). |
| My calculation, 10M vectors | Exact scan wins when `s` is below about 1.2% (122,000 matches). |

- My formula: the exact scan costs `N·s` distances. In-filter HNSW costs at most `15·ef/s`. They are equal at `s = sqrt(15·ef/N)`, with ef=100. It ignores memory order, which favours the scan.
- My test on this machine (Apple M3 Pro, one thread, 1M vectors, 768 dimensions, median of 9 runs):

| Matches | float32 scan | int8 scan |
|---|---|---|
| 3,048 | 0.8 ms | 0.4 ms |
| 10,064 | 3.4 ms | 1.0 ms |
| 29,999 | 10.5 ms | 4.9 ms |
| 99,961 | 30.0 ms | 13.6 ms |

- **For our design:** store the threshold as a count. Measure it at startup, because it depends on dimension, code size and memory speed.

#### Finding 4. Selectivity alone does not predict a hard query
- **Evidence: B.** Status: true today.
- If passing vectors lie far from the query, in-filter HNSW slows by `1/(1−|α|)`. That is 5 times at correlation −0.8 (RACORN).
- The hardness benchmark finds selectivity and correlation "unstable" as predictors. Many methods fall below 0.2 recall on its hard workloads. It says published benchmarks sit in the easy region.
- **For our design:** a threshold chosen before the search is not enough. The search also needs a work limit that triggers the exact scan.

#### Recommendation 1
**Compute the passing set and its exact count first. Then use one of two paths.**
1. If the count is at or below the threshold, run an exact scan of the passing set. Start at 40,000 and calibrate at startup.
2. Otherwise, run in-filter HNSW with two queues: one for passing nodes, one for failing nodes used only to navigate.
3. If the search returns fewer than k results, or exceeds its work limit, run the exact scan.

- This is correct at every selectivity. Only latency changes. Add RACORN bridges later for the 1% to 10% band.
- Rejected: ACORN-γ and SIEVE. ACORN-γ fixes a minimum selectivity at build time, and still needs an exact scan below it. SIEVE needs a past workload and up to 2.15 times the memory.
- **Main risk:** the passing set can be expensive. A filter on a field with no index must read all N rows. The answer stays right but slow, so the API must report which path ran.

### Question 2: updates and deletes in graph indexes

#### Finding 5. Slot reuse makes vectors unreachable, and recall does not show it
- **Evidence: B** for the effect. Status: MN-RU tested the hnswlib of 2024. I did not rerun it on the 2026 version.
- After about 3,000 rounds of 5% updates on SIFT, 3% to 4% of points were unreachable. Recall fell by about 3 points. This "cannot be mitigated by" a larger `ef` ([2407.07871](https://arxiv.org/abs/2407.07871), Jul 2024).
- A July 2026 workshop paper (LR-RN, CEUR-WS Vol-4250, paper 776) found the same. hnswlib's own update lost the least recall of three methods, but about 3 times more unreachable nodes than LR-RN on SIFT 1M. It calls that recall "misleading".
- **Who is hurt:** anyone who updates often. A lost vector never appears for any query, and no error is raised.
- **Root cause:** the repair step removes the last edge that points to a node.
- **For our design:** check reachability directly. Walk the whole graph from the entry point during consolidation, and count the nodes not reached.

#### Finding 6. Soft-deleted vectors stay in memory and on disk
- **Evidence: A** for hnswlib commit `ca426729` (14 Sep 2026). **B** for the attack. Status: true today.
- `hnswlib/hnswalg.h:967`: "Marks an element with the given label deleted, does NOT really change the current graph."
- `markDeletedInternal` (`:1579`) sets one flag. `saveIndex` (`:749`) writes all slots, including deleted ones. The bytes change only if a later insert reuses the slot (`:1109`).
- Ghost Vectors ([2606.18497](https://arxiv.org/abs/2606.18497), Jun 2026) rebuilt text from such vectors. On Wikipedia biographies it recovered 25.5% of names and 46.4% of locations. On synthetic health records it recovered 100% of ages and genders.
- Compressed codes leak too. SQ8 and PQ32 kept 78% to 93% of the reconstruction quality.
- **One claim conflicts with source.** The paper says `get_items()` returns deleted vectors. Both hnswlib (`:206-214`) and Chroma's fork (`hnswlib/hnswalg.h:1516-1518`, commit `3748ae95`) refuse deleted labels. I did not see which version the paper used. An attacker who reads the file still gets the bytes.
- **For our design:** erase the raw vector, every code made from it, and the payload.

#### Finding 7. Tombstones do not hurt recall if the search walks through them
- **Evidence: B.** Two papers disagree, and the implementation explains why.
- SPatch ([2512.18060v2](https://arxiv.org/abs/2512.18060), Nov 2026): tombstones had the best recall of all methods, above periodic rebuild. The cost was about 3 times more distance computations than SPatch by the end.
- A December 2025 workshop paper ([2512.06200](https://arxiv.org/abs/2512.06200)): recall with logical deletes fell steadily, and memory grew.
- The second paper removes deleted items after the search. The first walks through them and does not count them toward the result.
- **For our design:** a tombstone may guide the walk, but it must never fill a place in the result list.

#### Finding 8. Consolidation with α > 1 keeps recall stable and permits a real erase
- **Evidence: B** ([FreshDiskANN, 2105.09613](https://arxiv.org/abs/2105.09613)). Status: still the common baseline in 2026 papers.
- Consolidation is a background pass. For each node that points to a deleted node, it adds the deleted node's neighbours as candidates and prunes the list again.
- With pruning factor α = 1.2, recall stayed stable over 50 cycles of 5%, 10% and 50% change. With α = 1, recall fell because the graph became sparse.

| Method | Recall | Removes data | Main cost |
|---|---|---|---|
| Tombstone only | Best, if walked through | No | Memory and work grow |
| Drop edges, no repair | Falls fastest | Yes | None |
| FreshDiskANN consolidation | Stable | Yes, after the pass | Scans all neighbour lists |
| [IP-DiskANN](https://arxiv.org/abs/2502.13826) (Feb 2025) | 0.03 to 2.3 points above FreshDiskANN | Yes, after a light scan | Slower deletes than FreshDiskANN at 1M |
| [MERIT](https://arxiv.org/abs/2607.29173) (Aug 2026) | 0.9956 on Sift1M at 50% removed | Yes, at once | A version number in each edge |

- IP-DiskANN's implementation is closed source. MERIT is a 2026 preprint, and I found no independent reproduction.

#### Finding 9. Reusing a slot too early can return the wrong vector
- **Evidence: B** (MERIT). Status: a general hazard, not one product's bug.
- An old edge can still point to slot 7 after slot 7 holds a new vector. This is the "ABA problem": the address looks the same, but the content changed.
- MERIT stores a 16-bit version beside a 48-bit id. One version change makes all old edges invalid. It wraps after 65,536 reuses.
- **For our design:** 24 bits of id plus 8 bits of version fit in 32 bits and cover 16.7M vectors. The version wraps after 256 reuses, so a sweep is still needed (my calculation).

#### Finding 10. "Ghost Echoes" is weak evidence
- **Evidence: C** for its conclusion ([2608.20352](https://arxiv.org/abs/2608.20352), Jun 2026; 500 synthetic records).
- It measures how far the centre of the top 5 moves after the top result is deleted. It reports 0.1522 and calls this an erasure failure.
- **My test:** I ran the same measure with exact search and no index. The movement was 0.12 to 0.19, depending on the noise level. Any correct delete produces it, because result 6 replaces result 1.
- The paper's own full rebuild also gave 0.1522. So the effect is not left-over data in the graph.
- **For our design:** do not design for this metric.

#### Recommendation 2
**Use a tombstone at once, then FreshDiskANN consolidation with α = 1.2, then overwrite the slot.**
1. Write the delete to the log. Hide the vector from results immediately.
2. Start consolidation at 5% to 10% tombstones, or when an erase deadline arrives.
3. After the pass removes every edge to the slot, overwrite the vector, its codes and its payload with zeros.
4. Only then permit reuse of the slot.
5. Report the delete as "erased" only when old log segments, snapshots and backups no longer hold it.

- Rejected: IP-DiskANN and MERIT as a first version. Both save scan time, but need more delicate concurrent code. At 1M vectors, FreshDiskANN deletes were faster than IP-DiskANN.
- **Main risk:** a reader still holds an old edge when the slot is reused, and the search returns a wrong vector. Wait for all older readers to finish before reuse, and test this with a thread checker.

### Question 3: compression

#### Finding 11. Extended RaBitQ has the best evidence per byte, and plain 8-bit codes are the least code
- **Evidence: B.** Status: true today.

| Method | Training | Size at 768 dimensions | Result in the papers |
|---|---|---|---|
| float32 | None | 3,072 B | Exact |
| Scalar 8-bit, one range per vector (LVQ style) | Dataset mean only | about 776 B | RaBitQ is more accurate at the same bits |
| Extended RaBitQ, 7 bits | Centres in the paper (k-means) | about 680 B | Over 99% recall, no re-ranking |
| Extended RaBitQ, 5 bits | same | about 490 B | Over 95% recall, no re-ranking |
| Extended RaBitQ, 4 bits | same | about 390 B | Over 90% recall, no re-ranking |
| RaBitQ, 1 bit | same | about 100 B | Needs re-ranking |
| PQ | k-means codebooks | Variable | At most 60% recall on MSong, even with re-ranking |

- Sources: [RaBitQ, 2405.12497](https://arxiv.org/abs/2405.12497) and [extended RaBitQ, 2409.09913](https://arxiv.org/abs/2409.09913). Sizes are my calculation and include a few bytes of per-vector factors.
- Those recall numbers use an IVF index with K=100, not a graph.
- At more than 6 bits, LVQ's error was 1.3 to 3.1 times larger than extended RaBitQ. PQ usually failed to beat scalar codes at 4 bits or more.
- **Re-ranking:** RaBitQ gives each estimate an error bound. Skip a vector only if its best possible distance is worse than the current k-th exact distance. Otherwise read the full vector. This rule needs no tuned candidate count.

#### Finding 12. TurboQuant's claims are disputed, and random rotation is not always safe
- **Evidence: B** on both sides. Status: open on 22 Dec 2026.
- [TurboQuant](https://arxiv.org/abs/2504.19874) (ICLR 2026) claims better recall than PQ and RaBitQ, with almost no indexing time. Its search tests use only 100,000 vectors.
- [2604.19528](https://arxiv.org/abs/2604.19528) (Apr 2026) says TurboQuant is worse than RaBitQ in most settings. It could not reproduce the reported recall or speed. It says RaBitQ ran on one CPU core while TurboQuant ran on an A100 GPU. **The RaBitQ authors are among its authors, so it is not independent.**
- [2604.18555](https://arxiv.org/abs/2604.18555) (Apr 2026) says one TurboQuant variant is a special case of the older EDEN method. Its authors also wrote EDEN.
- I read TurboQuant's reply only second-hand.
- Rotation is a step that both methods share. Another paper ([2609.09854v2](https://arxiv.org/abs/2609.09854), Nov 2026) tested it with 2-bit codes:

| Data | Effect of rotation |
|---|---|
| Cohere, comparisons with the nearest vector | Wrong decisions rose from 5.83% to 8.81% |
| Cohere, graph recall at width 128 | Fell from 95.69% to 88.70% |
| GIST, ranking decisions | Wrong decisions fell from 35.83% to 9.33% |

- **For our design:** low-bit quality depends on the data. Measure recall on the user's own vectors before the engine accepts fewer than 8 bits.

#### Recommendation 3
**Keep float32 vectors on disk as the source of truth. Walk the graph with 8-bit codes that use one range per vector. Re-rank the best candidates with exact distances.**
- This cuts the vectors in memory by about 4 times. It needs no codebook, no k-means and no rotation.
- Put extended RaBitQ at 4 bits behind the same code interface as the second step. Use its error bound to choose what to re-rank.
- Build graph edges from float32 distances, not from low-bit codes.
- Rejected: PQ needs training, and training goes stale. TurboQuant's advantage is not settled.
- **Main risk:** re-ranking reads full vectors from disk, and I did not measure that cost. No paper I read tests this exact pair (per-vector 8-bit codes in HNSW, with exact re-ranking), so benchmark it first.

### Question 4: knowing recall at run time

#### Finding 13. About 460 sampled queries give a useful interval
- **Evidence: my calculation and my test** (pure Python simulation, 1,500 to 4,000 trials per cell).
- Run each sampled query twice: once normally, once with an exact scan. Its recall is one number from 0 to 1. Average n of them.
- Formula: `n = (1.96 · σ / w)²`. Here `w` is the half-width and `σ` is the spread of recall between queries.

| Spread σ at mean recall 0.95 | ±5 points | ±2 points | ±1 point |
|---|---|---|---|
| 0.218 (worst case: each query scores 0 or 1) | 74 | 457 | 1,826 |
| 0.15 | 35 | 217 | 865 |
| 0.10 | 16 | 97 | 385 |
| Any distribution, no assumption (Hoeffding) | 738 | 4,612 | 18,445 |

- **Do not count each of the n·k results as a separate sample.** Hits within one query are related. In my test, that mistake cut a "95%" interval to between 45% and 88% real coverage.
- **Use the Wilson interval with n = number of queries.** Its coverage was 94% to 100% in every case I tried. The plain interval fell to 88% at n = 50 to 100.
- **To detect a fall from 0.95 to 0.93** (σ = 0.15, 80% power, one-sided 5% test): 348 queries against a fixed baseline, or 696 in each of two windows.
- **Cost:** a float32 scan took 49 ns per vector (768 dimensions, one thread). So 457 exact queries need about 22 CPU-seconds at 1M vectors, and about 224 at 10M.
- **An average hides rare failures.** If 1,000 random self-lookups all succeed, up to 0.3% of vectors can still be unreachable (95% confidence).

#### Finding 14. Learned early termination saves time, but gives no guarantee for a single query
- **Evidence: B.** Status: true today.

| Method | Needs | Result | Limit |
|---|---|---|---|
| [DARTH](https://arxiv.org/abs/2505.19001) (SIGMOD) | 10,000 training queries with exact answers | 6.8 times faster on average | 13% of queries fell below a 0.95 target on DEEP100M |
| Fixed `ef`, same test | Tuning | Mean of about 0.95 | 28% of queries below target, worst 0.46 |
| [Ada-ef](https://arxiv.org/abs/2512.06636) (SIGMOD 2026) | 200 sampled data vectors, mean and covariance | Up to 4 times lower latency than DARTH | No L2 version. "Approximately" meets the target |
| [CaST, calibrated early termination](https://arxiv.org/abs/2611.16148) (Nov 2026) | 62,500 queries to fit and calibrate, or 32,500 at 2.3% to 5.6% more work | An exact answer with probability 1 − ε | Must recalibrate after a query shift or in-place replacement |
| ConANN (PVLDB 19(1)) | Half of the query set | A bound on average misses | IVF only. At a 10% target, misses rose to 22% under strong query skew |

- The CaST test matters most for us. After in-place replacement of 1% or 5% of items, or a shift to title-only queries, the old rule broke its target at 43 of 54 levels.
- ConANN's paper states that a guarantee for each single query is "provably impossible" for its class of methods without data assumptions.
- **For our design:** every guarantee expires when data or queries change. Continuous measurement is needed in all cases.

#### Recommendation 4
**Measure, do not predict. Keep a random sample of live queries, and rerun it with an exact scan in the background.**
1. Sample queries at random, before any result is known. Get the user's consent, because queries are user data.
2. Run the normal search and the exact scan on the same snapshot.
3. Report the mean recall, the Wilson interval, the 5th percentile and the sample size.
4. Keep separate samples for each selectivity band. Five bands at ±2 points need up to 2,285 queries.
5. Run the full reachability walk from finding 5 as a second, separate health check.
6. Use the same sample to choose `ef`.

- Rejected: DARTH, Ada-ef and CaST for the first version. They reduce latency, but the user still needs a measurement to trust them.
- **Main risk:** false comfort. A small or biased sample, or an average alone, hides the hard queries. Show "not enough data" below 100 queries.

## 3. Worth copying

- **Milvus:** the exact scan after a short graph result (finding 1).
- **Milvus:** two queues, so that failing nodes guide the walk but never fill the result.
- **RACORN:** the entry check. It uses the filter-first walk only if 30% or less of the entry node's neighbourhood passes.
- **FreshDiskANN:** α = 1.2 pruning, and consolidation as a separate background pass.
- **MERIT:** a version number inside each edge, if we later need instant slot reuse.
- **RaBitQ:** re-ranking by error bound, not by a fixed candidate count.
- **Ghost Vectors:** one encryption key per user, so that destroying the key destroys the data. Its limits: the key can remain in free database pages, and earlier copies stay readable.

## 4. Evidence against our working ideas

| Idea | Evidence against, or limits |
|---|---|
| 1. Confirmed writes can be lost | None found. Index papers do not study this. |
| 2. Deletes stay on disk and conflict with crash safety | The first half is confirmed. The conflict is not inherent: FreshDiskANN, IP-DiskANN and MERIT remove data with stable recall. I found no treatment of logs and backups in the parts I read. "Ghost Echoes" does not support the idea. |
| 3. Changing schema or model is painful | None found. The papers I read do not study it. |
| 4. Filtered search silently returns too few results | **The strongest counter-evidence.** The fault belongs to some algorithms. In-filter HNSW gave zero short answers, and Milvus already repairs them. This is a solved problem that some engines have not adopted, so it is a weak selling point alone. |
| 5. Users cannot tell when recall gets worse | Supported, but too narrow. Recall itself can look fine while vectors are unreachable. |
| 6. Memory is a top complaint | Papers give a remedy (4 to 8 times smaller vectors). They do not measure complaints. |

**A fault that matters more than the list suggests:** silent unreachability after updates. Neither idea 4 nor idea 5 names it.

## 5. Must decide on day one

1. **Edge format.** Choose the id width, and whether to reserve version bits. A later change rewrites every graph file.
2. **Slot life cycle.** Define the states live, tombstoned, unlinked, erased and free. The log and snapshots must record them.
3. **Erase scope.** Decide how log segments, snapshots and backups lose deleted data, and what the API reports.
4. **Filter contract.** Each filter must give a passing set and an exact count before the vector search starts.
5. **Code format.** Store the code type, bits, rotation seed and per-vector factors in the file header. Keep float32 as the source of truth.
6. **Snapshots for reads.** The recall check needs an exact scan and a graph search over the same state.
7. **Pruning factor.** Use α above 1 from the first build. FreshDiskANN and IP-DiskANN use 1.2. LR-RN prefers 1.1, because higher values built more slowly for a similar result. Below 1.1 it found about 10,000 unreachable nodes before any update.

**Can wait:** the HNSW upper layers. The SIGMOD 2026 study finds that they help only above 50% selectivity. RACORN bridges, 4-bit codes and learned termination can also wait.

## 6. Not checked

- I ran none of the papers' code. All paper numbers are the papers' own.
- I did not test filtered search in Qdrant, Weaviate, Lucene or Vespa.
- I did not rerun the unreachable-node test on the 2026 hnswlib.
- I did not read TurboQuant's reply on OpenReview directly.
- I skimmed CaST, ConANN and E2E ([2602.06721](https://arxiv.org/abs/2602.06721)). I read their method and result parts, not their proofs.
- I read only the opening of ANNiE, a learned cost estimator from the PVLDB series.
- My timing test used one machine and random data. My crossover formula is not validated against a real HNSW build.
- My recall simulation used three invented recall distributions, not real query logs.
- The RACORN, MERIT and CaST papers are recent preprints. I found no independent reproduction.
