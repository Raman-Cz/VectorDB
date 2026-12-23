# Review of the vector index (`src/index`)

Commit `0b92b92`, worktree `build/wt-review-index`, 2026-12-23. The reviewer changed no source file and made no commit.
New file (not committed): `tests/unit/index_review_test.cpp`, 12 test cases. It has 600 lines, so `tools/check_rules.py` refuses it (limit 500). Split it before you keep it.

## Verdict

| Promise | Verdict |
|---|---|
| **A.** `scan` is exact | **Holds.** The bound covers every rounding step. 13.4 million range checks on hostile data gave 0 violations and 0 wrong scans. The tests do not guard the l2 part of the bound (finding 2). |
| **B.** No input breaks memory, time or allocation | **Memory and allocation hold.** The memory checker found nothing, and `read` allocates at most 5.2 times the input. **Time holds only in part:** one outlier row makes each scan about 10 times slower (finding 3), and one loop never asks `should_stop` (finding 6). |
| **C.** The graph is honest, and threads can share it | **Threads hold** (race detector, 0 reports). **Honesty does not hold:** a graph can say "0.99, trusted" while half of the rows in small groups cannot be found (finding 1). |

## Findings, most harmful first

"Seen" means that I ran it. "Reasoned" means that I only read the code.

### High

| # | What is wrong | Input that shows it | Expected and seen | How sure | Suggested fix |
|---|---|---|---|---|---|
| 1 | The self check asks 200 random stored rows. It almost never meets a small group, so it does not see that whole groups are lost. The rows count as "reachable", so D17's list does not hold them either. The caller gets `k` hits, so "too few hits, then scan" does not help. | 100,000 rows of 32 numbers, dot product, default parameters. 98,500 rows in one group, 1,500 rows in 50 groups of 30. Query: each row of a small group, effort 100. | Expected: found, or `trusted() == false`. Seen: `checked_recall()` 0.9900, trusted. **721 of 1,500 rows are not found by their own vector**, and 18 of 50 groups are lost completely. Second seed: 0.9585, trusted, 425 lost. Cosine: 139 and 103 lost. l2: 6 and 32 lost. | Seen. A test with 20,000 rows shows it: 0.995, trusted, 231 of 607 lost. | After the build, search each node once with its own vector. Add each node that is not found to `unreachable`. Measured with one thread: 17% (dot), 43% (cosine) and 44% (l2) of the build time. The list grows by 808, 601 and 413 of 100,000 nodes. |

### Medium

| # | What is wrong | Input that shows it | Expected and seen | How sure | Suggested fix |
|---|---|---|---|---|---|
| 2 | No existing test guards three parts of the exactness bound. Each of these mistakes makes `scan` return wrong rows, and all 48 existing tests pass: (a) l2 upper end without rounding, (b) l2 query error missing in `out_of_reach`, (c) `rounding_factor` without the dimension. | (a) and (c): rows with exact codes and a query along (1, 1, ...), 8,192 numbers. (b): random hostile data with 1 to 17 numbers. | Expected: a failing test. Seen: none. With (a), 47 of 450 constructed scans are wrong. With (c), 102 of 450 dot scans are wrong. | Seen | Take over the first four tests of `index_review_test.cpp`. They notice all three mistakes. |
| 3 | One row with a very large number moves the mean of the segment. All codes then become useless. The coded scan is slower than a scan without codes, because it puts every row through a heap. | 100,000 rows of 128 numbers near 1. One number of one row is `1e8` (allowed for dot and l2). | Expected: about the speed of a scan without codes. Seen: 100,000 full comparisons. l2: 10.59 ms with codes, 1.31 ms without. Dot: 12.56 ms and 1.07 ms. D14 names 15,503 comparisons as the worst case. With one `1e17` the graph has 99,974 of 100,000 nodes unreachable, and still says "1.000, trusted". | Seen (one run each on a busy laptop; the factor is about 10, not exact) | If more than about 1 row in 5 is still a candidate, compare the rows in slot order without the heap. Do not trust a graph whose unreachable list is a large share of the nodes. |
| 4 | Queries from another distribution get much lower recall than the self check says. D18 names this limit, but not its size. | 20,000 rows of 64 numbers around one direction, queries around another one (as text queries on image vectors). | Self check 0.965 (cosine), 1.000 (dot), 0.953 (l2), all trusted. Held-out queries: **0.579, 0.591, 0.839**. With queries of the same kind both numbers agree within 0.027. | Seen | Say it in `API.md`, and let `/quality` use real queries. `DESIGN.md` section 17 cuts "live quality samples" first if time runs out, but D17 relies on them. |
| 5 | `Graph::read` believes three things that it could check: that `unreachable` is complete, that `trusted` agrees with `recall`, and that the graph belongs to these vectors. | (a) File with 200,000 nodes, no links, an empty list, recall 0 and trusted 1. (b) Graph of a field with 32 numbers (l2), used for a field with 16 numbers (dot) and the same row count. | Expected: `kDamaged`. Seen: (a) accepted, trusted, 1 hit for `k` = 10. (b) accepted, trusted, own recall 0.994, real recall 0.148. Memory stays safe in both cases. | Seen. Whether the engine can mix up two fields: not checked. | Call `find_unreachable` in `read` (one walk) and compare. Store the metric, the dimension and a checksum of the codes in the graph. |
| 6 | `search_graph` never asks `should_stop` while it compares the unreachable nodes, and then reports `stopped == false`. | Graph with 200,000 listed nodes, `should_stop` always true. | Expected: stop, as `index.h` says. Seen: 0 questions, 200,000 full comparisons, `stopped` false. A scan with the same rule stops after 4,096 rows. The outlier row of finding 3 gives such a list without a crafted file. | Seen | Ask in `rank()` every 64 nodes or so. |

### Low

| # | What is wrong | Input that shows it | Expected and seen | How sure | Suggested fix |
|---|---|---|---|---|---|
| 7 | No test guards several rules of the self check, the work limit and the file reader. See the 10 other gaps in the table of changes. | See below | Expected: a failing test. Seen: none. | Seen | One test for each. |
| 8 | A cosine score can be above 1. `API.md` section 5 promises -1 to 1. | A vector of 50 random numbers, compared with itself | Seen: up to 1.00000012, in 1,200 of 20,000 vectors | Seen | Clamp inside `full_score`, not in the engine. Later clamping would break the order of equal scores. |
| 9 | `cancel` is not asked while copies are grouped. | 300,000 rows of 512 numbers, nearly all equal, cancelled before the start | Seen: the build returns after 1.79 s | Seen | Ask after hashing and inside the sort. |
| 10 | `min_recall` is not checked, although `index.h` promises an error for a parameter outside its range. | `min_recall = 0` or `-1` with `check_queries = 0` | Seen: accepted, trusted, `checked_recall()` 0 | Seen | Refuse NaN, values outside 0 to 1, and 0 queries. |

## The error bound (promise A)

Terms: `u = 2^-24`, `m` = mean, `x = m + s*c + r`, query code `t*g` with rest `r'`, `n` = dimension.

| Step | My own bound | In the code | Covered |
|---|---|---|---|
| `x - m` in 64-bit | at most `2^-53` of the difference | `kInputSlack = 1e-15` of the length | yes |
| Stored error and length become floats | up to 0.5 unit too low | `round_up` = next float above the rounded value | yes |
| Dot by codes | `abs(q)*abs(r) + abs(r')*abs(s*c)` | the same | yes |
| l2 by codes | `abs(r) + abs(r')` around `abs(t*g - s*c)` | the same | yes |
| Cosine by codes | l2, plus half of the error of `abs(x)^2 = 1` | `unit_error / 2`, measured over all rows | yes |
| `length^2` from a stored float | 1.5 units of `2^-23`, so `3.6e-7` of the square | `kLengthSlack = 4e-7` of the sum | yes |
| Sum in the float kernel | `(n + 8)*u*abs(q)*abs(x)`; l2 has 2 more | `1.01*(n + 16)*u` | yes, 6 to 8 `u` to spare |
| Square root for l2 | `u`, while the root halves the error of the square | the full factor on the distance | yes |
| Numbers below the float range | `n * 2^-150`; for l2 its root | `(n + 16) * 2^-149`; for l2 its root | yes |
| Range of a float up to length 1e18 | l2 square at most 4e36 | below 3.4e38 | yes |

**The code's bound covers my bound in every step.** I found no missing rounding step.

Evidence:
- A harness checked the range of each row against its float score: 13.4 million ranges, 0 violations. The largest use of a range was 1.0000 of its half width, so the data reached the edge.
- The data covered sizes from 1e-46 to 1e18, rows that differ by one float step, one very large number, equal scores, 1 to 215, 8,191 and 8,192 dimensions, few allowed rows, `tie_before`, and `k` up to count + 1.
- Codes after `write` and `read` gave the same answers.
- The portable kernels (as on x86) also passed. They ran on this Mac only.
- The harness can fail: without the length slack it found 196 wrong scans, without the rounding term 2,806, without the underflow term 10,512.

Limit: `CodeSet::read` cannot see that a stored error is too small. A file with correct checksums can therefore make a scan inexact. Reasoned only.

## My changes to the code

42 single mistakes, one at a time. The existing tests ran without my file, in `fast` and, if nothing failed, in `debug`. The two lost locks ran in `tsan` only.
**18 noticed, 24 not noticed. Of these 24, 13 change behaviour and 11 showed no effect.** All 11 existing `VW_PLANT` bugs are noticed.

### Noticed (18)

| Change | Noticed by (first test) |
|---|---|
| `TopK`: `>=` to `>` for equal scores | copies are ordered by the rule of the caller |
| Cosine slack without `unit_error` | a cosine scan is exact even if the rows are not unit vectors |
| `kLengthSlack = 0` | a scan with codes returns the same rows |
| Dot: query error missing | a scan is exact for 0 rows, 1 row, ... |
| Dot: length of the mean missing | a scan with codes returns the same rows |
| l2: query error missing in `range` | a graph gives the same scores as a scan |
| Bitmap words `>=` to `>` | a filter decides which rows |
| Stored error rounded to nearest | the stored error is never below the true error |
| Underflow term without the dimension | a scan with codes returns the same rows |
| Entry of the graph never replaced | a graph survives a round trip |
| Lock lost in `copy_links` | race detector |
| Lock lost when a scratch is given back | race detector |
| `k` above `effort` | graphs of 0, 1, 2 and 3 rows |
| Entry is not a start node | rows that the walk cannot reach |
| Level of a neighbour not checked | a graph whose upper level leads to ... |
| One row in two nodes accepted | a graph with a wrong header, wrong rows ... |
| More nodes than rows accepted | a graph with a wrong header, wrong rows ... |
| Extra number for dot added, not subtracted | a graph with poor recall is not trusted |

### Not noticed, and behaviour changes (13)

| Change | Effect | My new tests |
|---|---|---|
| l2 upper end without rounding | wrong rows from `scan` | notice it |
| l2 query error missing in `out_of_reach` | wrong rows from `scan` | notice it |
| `rounding_factor` without the dimension | wrong rows from `scan` | notice it |
| Equal hash counts as equal vector | different vectors share a node (I made such pairs) | notice it |
| Self check counts the row itself | own recall too good (0.9865 to 0.9890) | no |
| Self check at effort 400, not 100 | own recall too good (reasoned) | no |
| `cancel` during the self check ignored | an untrusted graph, not "cancelled" (reasoned) | no |
| Self check draws from overlapping parts | one node can be asked twice | no |
| Work limit `>` to `>=` | gives up one comparison early | no |
| Unreachable nodes not taken from the work limit | a search passes its limit | no |
| Level limit of 32 not checked in `read` | broken file accepted, memory stays safe | no |
| Level above the entry's level accepted in `read` | broken file accepted, memory stays safe | no |
| Mean only checked for finite, not for 4e18 | broken file accepted, memory stays safe | no |

### Not noticed, no effect seen (11)

| Change | Why it does not count as a gap |
|---|---|
| l2 lower end without underflow term; l2 lower end rounds the wrong way | ranges are violated, but no scan was wrong: the other end has margin for both |
| l2 `reach` without underflow term; cosine `reach` without slack | `out_of_reach` refuses too early, but no scan was wrong |
| `unit_error` only for longer rows | the rounding term covers it for prepared vectors |
| Build descends one level less; ties accepted in `choose`; one old link dropped when a list is full; walk stops at equal distance; walk ignores near ties; a small wrong term in the dot walk | recall at effort 100 moved by at most 0.0013 on random and grouped data with 10,000 rows. Data with many equal codes: not measured |

## Do the tests check something?

- The scan tests compare `scan` with codes against `scan` without codes. Both share `TopK` and `SlotBlocks`. A separate 64-bit check of the recall exists, so the test does not only repeat the code. My tests use an own sort.
- Two tests say "good recall, or not trusted". They are not empty: 21 of their 22 graphs are trusted, and the lowest real recall there is 0.978.
- `CHECK(back.checked_recall() >= 0)` in the round trip test can never fail, because `read` refuses other values.
- No test compares `checked_recall()` with real recall closely, and no test uses queries of another kind or small groups. That is why findings 1 and 4 and three of the gaps stayed hidden.

## Runs

| Command | Result |
|---|---|
| `JOBS=3 tools/build.sh debug index`, final test file | passed, 157 s |
| `JOBS=3 tools/build.sh fast index`, final test file | passed, 20 s |
| `JOBS=3 tools/build.sh tsan index` | passed, 219 s, before I added the last two tests (they use no threads) |
| Thread tests under the race detector without the planted-bug hooks | passed. The hooks take a global lock, which could have hidden a race |
| My tests with 6 more seeds, `fast` | passed |

Four of my tests carry `should_fail`: they show findings 1, 5, 6 and 8, and pass as long as the finding is open. Finding 1 runs in the `fast` build only.
I made the changes in the worktree. After the run, `src` equals the commit byte for byte, and all tests pass. My helper programs are in `scratchpad/review-index`.

## What I did not check

- `bench/index/glove_bench.cpp`: read, not run. No speed or recall claim of the documents is checked.
- hnswlib on the data of finding 1. I do not know if it loses the same groups.
- Linux, x86 hardware and other compilers.
- Graphs with more than 100,000 rows (one exception: 1,000,000 rows with 301 different vectors).
- The engine and the planner: how they use `trusted`, `gave_up`, `stopped` and the unreachable count.
- Dimensions above 8,192. The schema limits them; `src/index` itself does not. The code kernel is only safe up to 131,071 numbers.
- A long run of a fuzzer. My hand-made files were 1,500 graphs and 400 code sets under the memory checker, and 10 times as many without it.
- Failed memory allocation, and vectors that change during a search.
- Recall of filtered graph searches on the data of findings 1 and 4.
