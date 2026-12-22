# Plan review C: scope, API, security and honesty

Reviewed on 2026-12-22: `DESIGN.md` draft 1 and `DECISIONS.md` draft 1. No code existed.
Line numbers refer to those drafts. "Report 08" means `docs/research/08-users-and-adoption.md`, and so on.

**Verdict.** The storage plan is sound, and the evidence supports most of it. Do not start coding yet.
The plan has 11 items to fix first. Most are text changes that take minutes now and cost a rewrite later.
The scope is too large for one session, and the current cut rule removes the wrong things.

Appendix A walks through ten user tasks. Appendix B lists attacks. Appendix C lists sentences that promise too much.

---

## 1. Must change before coding

### M1. D3 and D1: the reasons do not match the evidence
**Judgement on D3: for reaching users, the evidence points to SQLite. The three reasons in D3 do not hold.**

| D3 says we need our own files for | What the evidence says |
|---|---|
| Real deletes | Report 08 (section 4, item 2): a page store with a log "can do both". SQLite has [`secure_delete`](https://www.sqlite.org/pragma.html), and its text index has a [`secure-delete` option](https://www.sqlite.org/fts5.html) |
| Group commit (one sync for many writes) | One writer thread can put many requests in one SQLite transaction |
| One log for all indexes | A SQLite file already has one log |
| Rejected because "graph data in database pages is slow to read" | No report measures this. v0.1 loads graphs into memory (line 254), so it affects opening only |
| Rejected because of "SQLite's sync defaults" | `synchronous` and `fullfsync` are settings. This is a real limit only when the host app owns the connection |

- **The one strong reason is missing from D3.** SQLite stops at the first damaged log record and reports no error (report 07, F1). D12 cannot be built on that.
- **One option is missing.** SQLite could hold rows, text, metadata and deletes. Our own files would hold only graphs, which can be rebuilt. This removes most of sections 5 to 8.
- **D1 has the same problem.** It cites claude-mem, a TypeScript app. v0.1 has no Node or Bun package, so that app would again need a separate server process, or its own binding to the C interface. "The two forms cover both" is false for the main witness. The words Node, Bun and TypeScript appear in neither document.
- **The cheap test was not run.** Report 08 says to ask five authors first, and otherwise to "treat this as a learning project and say so".

**Smallest change:**
1. Add one goal sentence to `DESIGN.md`: "v0.1 is a learning and testing project. We have not yet asked users."
2. Keep our own format under that goal. Replace the reasons in D3 with D12, control of failures, and learning.
3. List "SQLite for rows, our files for graphs" as the strongest rejected option. If the goal becomes "get users", take that option.
4. In D1 and section 14, write: "Python and C only. Node and Bun users need the server."

### M2. Section 16: the build order and the cut rule are wrong
- Line 290 cuts stage 3 first. Stage 3 holds the Python package, the server, the planted bugs and the fuzzing. After that cut, nobody can use the engine, and D24 is not done.
- Stage 1 builds four parts in parallel. Nothing runs from end to end until stage 2 is complete, so design errors appear late.
- The graph comes early, but it is the part that the first users need least (see C1).

**Smallest change:** build a thin working path first, then add layers. Cut from the bottom of this table.

| Stage | Work | Result |
|---|---|---|
| 0 | API bodies (M4), code rules (M11), shared headers, `base`, `fs`, simulated disk | The contract is fixed |
| 1 | Log, files, manifest, memtable, flush, recovery, exact scan. Model tests, crash tests and planted bugs for these parts | A store that passes its crash tests |
| 2 | C interface, Python wheel (an installable file), quick start run in an empty folder | A person can try it |
| 3 | Filters row by row, keyword search, hybrid search | The feature with the most votes |
| 4 | Merge, purge, backup, check, salvage, export | The delete promise |
| 5 | Server on this machine only, command line | Several processes |
| 6 | Hostile-file fuzzing, race detector, long random runs | Evidence |
| 7 | Speed: graph, then field index, then 8-bit codes | Optional |
| 8 | Benchmarks and a reading guide for the owner | Optional benchmarks. The guide is required |

Review each stage before the next one starts. `text` and `filter` never touch the disk, so other agents can still write them in parallel with stage 1.

### M3. D23: any web page can delete data on the local server
- **Attack:** a page that the owner visits sends `POST http://127.0.0.1:<port>/v1/collections/docs/rows/delete` with content type `text/plain`.
- Browsers send such a ["simple request"](https://developer.mozilla.org/en-US/docs/Web/HTTP/Guides/CORS) without asking the server first. The page cannot read the answer, but the delete happens.
- The `Host` check does not help, because the `Host` value is correct. It stops only DNS rebinding.
- Chrome 142 added a [permission prompt](https://developer.chrome.com/blog/local-network-access) for local addresses. I found no equal protection for Safari or Firefox.

**Smallest change:** add three rules to D23, each with a test.
1. Refuse any request with a body unless its content type is `application/json`.
2. Refuse any request that has an `Origin` header.
3. Never send CORS headers (the headers that let other sites in).

### M4. Section 13: the API is too vague for parallel work, and D19 cannot be done with it
- Section 13 has no request or response body. The service, Python and test agents would each invent one.
- D19 promises "add a field, fill it, switch the default, drop the old one". Section 13 has no call for any of the four steps. `rows/update` changes metadata only.
- No call lists rows. Without it, nobody can re-embed, count, move out or look for a missing row through the API.
- A search cannot ask for an exact scan.

**Smallest change:** write one example body and one example answer for each call before stage 1. Add these:

| Call | Body |
|---|---|
| `POST .../fields` | `{"add": {"v2": {"dim": 1024, "metric": "cosine", "model": "m2"}}}` or `{"default": "v2"}` or `{"drop": "v1"}` |
| `POST .../rows/set` (replaces `rows/update`) | `{"rows": [{"id": "a", "vectors": {"v2": [...]}, "metadata": {"tag": "x"}}]}`. Values that are not named stay as they are |
| `POST .../rows/list` | `{"filter": {...}, "missing_vector": "v2", "limit": 100, "after": "<cursor>"}`. The answer has the total count |
| `POST .../search` | Add `"exact": true` |

### M5. Section 9 and D16: `complete: true` will mislead people
- Line 197 says that `complete: true` means "enough rows", not "the true best rows". Most callers will never read line 197.
- Step 5 of the search already fills short answers with an exact scan. So the field is nearly always true and says little.
- **It is silent in the worst case.** During a model change, half of the rows have no `v2` vector. A search on `v2` skips them and still answers `complete: true`. claude-mem complained about exactly this ("confident-empty" results, report 08, F1).
- `expected` is undefined for keyword and hybrid search. With `min(k, matching rows)`, most keyword searches would look incomplete.

**Smallest change:** replace `complete` with three fields.
1. `exact`: true when these are the true best rows.
2. `stopped_early`: true when a limit ended the search.
3. `rows_without_vector`: matching rows that this field cannot find.

For keyword search, define `expected` as `min(k, matching rows that contain a search word)`. For hybrid search, count the rows that either list can find.

### M6. Section 15: the fuzz test stops at the checksum
- "Random bytes into the file reader" fail the CRC32C check. The code behind it never runs, so the test proves nothing. D24 warns about this kind of test.
- CRC32C finds accidents. It does not stop an attacker, who can compute a correct one. People do share database folders and backups.

**Smallest change:**
1. The fuzzer takes a valid file, changes it, and writes correct checksums again.
2. Add a rule to section 6: "After the checksum passes, check every offset, length, count and graph neighbour number against its limit before use."
3. Add one planted bug: skip the check of a graph neighbour number.

### M7. Three promises contradict the design or cannot be shown by the test
1. **Line 276:** "Bit flips may cause one, but never a wrong answer." D12 says that damage in the last group of a busy log looks like a torn write. Recovery then drops a confirmed row. Change the line to: "…never a wrong answer, except for damage in the last log group (D12)."
2. **D20:** "The row never appears again, also after a crash. True when the call returns." A delete at level `os` can come back after a power cut. Add "at level `disk`".
3. **Line 269:** "Insert marked bytes, purge, then search every file for them." `cosine` vectors are scaled, codes are rounded, and words are lowered. None of them contains the marker. Report 07 (Q6) asks for the raw, normalized and quantized forms. Search for all three, and for the lowered words.

### M8. Sections 8 and 11: the 24-hour purge does not cover the log or dropped fields
- A flush starts only at 64 MiB or on request (line 171). In a small store that runs for weeks, the log keeps the first insert of a deleted row for weeks.
- The age rule (line 173) looks only at tombstones in segments. So the 24 hours are not kept.
- A dropped vector field leaves its bytes in every segment, because the merge rules count deleted rows only. After a model change, the old vectors stay for ever.

**Smallest change:**
1. Flush when the oldest delete in the log reaches the purge age.
2. Count a dropped field or collection as deleted data in the merge and purge rules.
3. State that the clock runs only while the database is open.
4. Put `purged_seq` in the stats. A delete is purged when `purged_seq` is at or above its `seq`.

### M9. Section 10: the filter rules can delete or return the wrong rows
- A misspelled field in `ne` or `not` matches every row. In a delete by filter, one typo then deletes the whole collection.
- "Missing field matches only `not exists` and `ne`" does not say what `not (eq x)` does.
- `7` and `"7"` are never equal. A tenant stored as a number gives an empty answer with no hint.

**Smallest change:**
1. Use two-valued logic: a comparison with a missing field is false, `not` reverses it, and `ne` means `not eq`.
2. A delete by filter accepts only declared fields and refuses an empty filter. Add `"dry_run": true`, which returns the count.
3. A search answer lists `unknown_fields` that no row and no schema has.

### M10. D21: the choice is right, but the lock is not specified
**Judgement on D21: keep one owning process for v0.1.** Report 08 (F6) prefers one writer plus many readers, and asks us to decide it on day one. The local server is less work and also covers workers that write.
Its cost is missing from D21: it brings back a process that somebody must start and watch. That was claude-mem's complaint.

**The lock can fail in three ways.** I ran a small test on this Mac:

| Case | Result |
|---|---|
| `fcntl` lock, one process opens the folder twice | Both opens succeed. Two engines then write to one folder |
| `flock` lock, one process opens the folder twice | The second open is refused. A re-run notebook cell gets an error about "another process" |
| `flock`, the owner closes while a forked child lives | The folder stays locked until the child exits |

A fork (a copy of a running process, used by some Python web servers) also copies no committer thread. A write in the child would then wait for ever.

**Smallest change:** add four lines to D21.
1. Use `flock`.
2. A second open in the same process returns the same database.
3. Store the process number at open. A call from another process number fails at once.
4. `LOCK` holds the process number and the server address, and the error message prints both.

Also correct "the format leaves room for it". The log does. Purge does not, because the owner cannot see which files another process still reads.

### M11. Code rules must exist before several agents write code
D5 relies on "strict ownership rules". Nobody has written them. Put these on one page, and check rules 1, 5 and 6 with a script or the compiler.

1. **Size:** a file has at most 400 lines, and a function at most 60. An exception needs a one-line reason.
2. **Errors:** core code returns one `Status` or `Result<T>` type that the compiler does not let you ignore. `service` catches JSON exceptions. `capi` catches everything.
3. **Ownership:** no `new`, no `delete`, no raw pointer that owns memory. A snapshot keeps its files alive with a shared pointer.
4. **Threads:** only `engine` and `server` start threads. `index`, `text` and `filter` start none. Each lock names the data it protects.
5. **Module limits:** each folder is its own build target and links only what the table in section 2 allows. A wrong include then breaks the build.
6. **Reading bytes:** only one bounds-checked reader in `base` parses files. `reinterpret_cast` is allowed in `base` and the distance kernels only.
7. **Names:** use the words from section 1 and no others. API verbs are `put`, `set`, `get`, `list`, `delete`, `search`.
8. **Comments:** each header starts with its promise and its `DESIGN.md` section. Other comments say why, not what.
9. **Shared headers** (`status.h`, `types.h`, `format.h`) have one owner. Other agents ask for a change and do not edit them.
10. **Tests:** the agent that writes the crash checker reads `DESIGN.md`, not the engine code. This lowers the risk that both share one mistake.
11. **Evidence:** each "done" or "fixed" links to saved test output. Jepsen found that AI tools on ParticleDB "repeatedly claimed that bugs had been fixed when, in fact, they had not" (report 08, F10).

---

## 2. Should change

| # | Where | Problem | Smallest change |
|---|---|---|---|
| S1 | Lines 5, 156-157 | "Every index can be rebuilt", but nothing says what happens when a graph file is damaged | Open, scan that segment exactly, rebuild the graph, and report it. Refuse only for damaged rows |
| S2 | Line 199 | "Split at non-letters" drops digits. Agent tools search for `E1234` and `python3` | Split at anything that is not a letter or a digit. Name the Unicode ranges we support, because D6 allows no Unicode library |
| S3 | Sections 3, 5 | A request above 64 MiB is undefined. 100,000 rows of 768 floats are 307 MB, and new users will send them in one call | Add a limits table: request bytes, `k`, filter depth, filter size, metadata depth, name characters. Python's `put_many` splits the work and says that it is not one atomic request |
| S4 | Line 255 | Above the memory budget, writes fail. A delete is a write, so a full database cannot be made smaller | Reserve memory and disk space for deletes and purge |
| S5 | Section 2 | The diagram shows C++ apps, but section 13 has no C++ interface | Say that the C interface is the only public one. C++ headers are private in v0.1 |
| S6 | Sections 7, 13 | Nothing says where the user reads the recovery report, or that the database became read-only | Put `recovery` and `state` in the stats. A server that stops writing says so in every error |
| S7 | Section 13 | `backup`, `export` and `check` on the command line fail while the app holds the lock. No restore step is described | State it. Offer `db.backup(path)`. Write "A backup is a normal folder. Open it." |
| S8 | D12, section 13 | It is not said that `check` and `salvage` leave the folder unchanged | `check` never writes. `salvage` writes to a new folder only |
| S9 | Section 6 | File permissions are not set. The files hold private text | Create the folder with mode 0700 and files with 0600 |
| S10 | D6 | `cpp-httplib` is stored "at a fixed version". Its page lists [23 security advisories](https://github.com/yhirose/cpp-httplib/security/advisories), the newest from 2026-10-02 | Record version and date. Check the page before each release |
| S11 | Section 13 | What stops a trial in 5 minutes: no wheel, no example, and no word about who makes the vectors | Build a macOS wheel. Start the README with "You bring the vectors". Make the first example keyword-only, so it needs none |
| S12 | Section 14 | Cloud-synced and network folders are not mentioned. A sync service keeps copies after a purge | Add one line: "Do not place the folder in a synced or network folder" |
| S13 | `research/07`, line 423 | The line holds the owner's home path and user name | Remove it before anything is published |

---

## 3. Cut or postpone, in this order

**The largest risk of one session is not speed. It is code that the owner cannot read or defend.**
At about 300 lines an hour (my estimate for careful reading), 12,000 lines take 40 hours. Set a limit of 8,000 lines outside the tests for v0.1. Both numbers are my judgement.

| # | Cut | Reason |
|---|---|---|
| C1 | **Graph search goes last (D9, D14, D17, D18).** Ship without it if its recall test is not green | I reran `scan_cost`: 200,000 rows of 768 floats take 8.8 ms, so about 44 ms at 1 million. Report 08 sees no reason for a graph below 100,000. Without a graph, every vector answer is exact |
| C2 | The dashboard | No decision covers it, and no report shows demand. Stored text could run as a script in it (Appendix B, 5) |
| C3 | Crash tests on Qdrant and Chroma (stage 5) | "The same tests" are not possible. The simulated disk cannot sit under another product. `kill -9` is expected to lose nothing in Qdrant (report 01, F1). Torn Chroma files after a kill are already reported (report 03, F3) |
| C4 | The live quality check (section 12) | It has 0 votes and no decision of its own. It needs a queue, a CPU budget and a privacy rule. Ship `quality` as a command that compares graph and exact search on request |
| C5 | Graphs for `dot` (D18) | Scan `dot` fields exactly in v0.1. This is correct and needs no transform |
| C6 | 8-bit codes (D14) | Full vectors stay in memory (line 254), so codes add 25% memory in v0.1 instead of saving any. Report 06 says to benchmark this pair first. The container can add a section later |
| C7 | Listening on other addresses, and the API key (D23) | No report asks for it. HTTP without encryption would expose the key |
| C8 | "Full vectors on disk, if time allows" (line 254) | A second read path doubles the search tests |
| C9 | "Research the next direction" (stage 6) | Use the time for the reading guide: one insert, one search and one crash, each traced by `file:line` |
| C10 | CPU-specific code for x86 | Ship plain C++ there. It avoids the "Illegal instruction" crash that zvec users reported (report 08, F3) |

**When the graph is built, fix line 174.** The limit of 20,000 rows has no source, and D15 forbids fixed constants. A scan of 20,000 rows takes about 0.9 ms. Start at 100,000 and measure.

**Do not cut:** the simulated disk, the model tests, the planted bugs, `salvage`, the Python package.

---

## 4. Good, keep it

- **The core sentence** (line 5) and **D8**. Flush, merge, purge and recovery become one operation. This is the best idea in the plan.
- **Section 4, steps 1 and 4.** Requests are checked before the log, and the log stores results. This avoids Qdrant's returning writes (report 01, F4).
- **D10 and D11.** The safe default, the named level and "never retry a failed sync" have strong evidence.
- **D12 with `salvage`.** This is the real reason for our own format.
- **D13, D22 and one owner in D21.** Each one removes a whole group of edge cases.
- **D19.** Named vector fields are the right way out of a model change, once the calls exist (M4).
- **D20.** Two states with two names, and a scope that excludes backups and SSD cells.
- **D24 and the counters in section 15.** Few projects of any size test their tests.
- **The folder rule in section 2.** `index`, `text` and `filter` never touch the disk, so they stay easy to test and to move.
- **File names are numbers only.** A hostile collection name cannot reach a path.
- **D2's word rule, D25 and section 14.** Do not soften them.

---

## 5. What I did not check

- I did not review the correctness of the log, the recovery steps or HNSW in depth. I assumed that other reviewers do.
- I did not open the source links in the research reports. I compared the design with the reports only.
- I did not send a real cross-site request in any browser. M3 rests on the documented browser rules.
- I did not test the SQLite option, and I did not measure graph reads from SQLite pages.
- I read the titles of 10 of the 23 `cpp-httplib` advisories. I did not check which of them affect a local server.
- My timing run used random vectors, one thread and data in memory. The 1 million figure is scaled, not measured.
- I did not check the name `vecwell`, trademarks or licences again.

---

## Appendix A. Ten tasks

The design gives no bodies, so each call below is my proposal in the design's own terms.

**1. First insert and search: unclear**
```python
db = vecwell.open("./data")
docs = db.create("docs", vectors={"v1": {"dim": 384, "metric": "cosine"}}, text=["body"])
docs.put([{"id": "a", "vectors": {"v1": vec}, "body": "hello", "metadata": {"tenant": "t1"}}])
docs.search(vector=query, k=5)
```
The body shapes and the install step are missing (M4, S11).

**2. Change the embedding model: not possible today**
```python
docs.add_vector("v2", dim=1024, model="m2")
for row in docs.list(missing_vector="v2"):
    docs.set([{"id": row["id"], "vectors": {"v2": embed(row["body"])}}])
docs.set_default("v2"); docs.drop_vector("v1")
```
All of these calls are missing (M4). A switch before the fill is complete hides rows (M5). Old bytes stay after the drop (M8).

**3. Delete a user's data: dangerous**
```python
docs.delete(filter={"eq": ["user_id", "u42"]}, dry_run=True)   # {"matching": 37}
docs.delete(filter={"eq": ["user_id", "u42"]})                 # {"deleted": 37, "seq": 912}
db.purge()                                                     # {"purged_seq": 912, "files_removed": 6}
```
A typo can match every row (M9). A purge can rewrite the whole store, so an HTTP call may time out. Poll `purged_seq` instead.

**4. Filter by tenant: dangerous if forgotten**
```python
docs.search(vector=query, k=5, filter={"eq": ["tenant", "t1"]})
```
Without the filter, the search returns every tenant's rows. Say in the docs: "A filter is not access control. For strict separation, use one collection or one folder for each tenant."

**5. Hybrid search: unclear**
```python
docs.search(vector=query, text="error E1234", k=10)
```
The design does not say how many rows each list gives to the fusion. State it, for example `max(100, 4 × k)`. Digits are lost (S2).

**6. Several workers: clumsy but correct**
```
vecwell serve ./data --port 7700
db = vecwell.connect("http://127.0.0.1:7700")
```
Someone must start and watch the server (M10).

**7. Restart after a crash: good, with one gap**
```python
db = vecwell.open("./data")
db.stats()["recovery"]          # {"dropped_bytes": 4096, "at": "00000012.wal:81920"}
```
```
vecwell salvage ./data ./rescued
```
The design does not say where the recovery report appears (S6).

**8. Backup: clumsy**
```python
db.backup("/Volumes/backup/2026-12-22")
```
The command-line form fails while the app runs (S7). A backup keeps rows that are deleted but not purged. Print this in the answer.

**9. Move to another product: clumsy**
```
vecwell export ./data out.jsonl
```
The app must stop first, and the format is not defined. Use JSON Lines (one JSON object on each line). `rows/list` gives the same data from a running app.

**10. Find out why a row is not found: not possible today**
```python
docs.get(["a"])                                          # exists? which vectors? which metadata?
docs.search(vector=query, k=50, filter=f, exact=True)    # is it near enough?
```
`exact` is missing (M4). These two calls are enough for v0.1. A special "explain" call can wait.

---

## Appendix B. Attacks

| # | Attack | What stops it in the design | Change |
|---|---|---|---|
| 1 | A web page sends a plain `POST` that deletes, purges or adds rows | Nothing | M3 |
| 2 | DNS rebinding | The `Host` check in D23 | Keep it. Add a test |
| 3 | Another account or program on the same machine calls the server | Nothing. Every local account can reach `127.0.0.1` | Create a random key in a 0600 file in the data folder. The Python client reads it. At minimum, state the limit in section 14 |
| 4 | An HTTP client asks for a backup to any path, such as a synced folder | Nothing | Accept a name, not a path. Write only below `--backup-dir`. Without that option, refuse |
| 5 | Stored text contains a script. The owner opens the dashboard, and the script calls the admin calls | Nothing | C2 |
| 6 | A huge or deeply nested request uses all memory or the call stack | Partly. The HTTP library has a [100 MB default limit](https://github.com/yhirose/cpp-httplib/blob/master/README.md). Depth, `k` and filter size have none | S3 |
| 7 | A crafted data folder or backup has valid checksums and false offsets | Only the checksum, which does not help | M6 |
| 8 | A crafted import file. NumPy files can hold Python objects that run code when loaded | The import format is not defined | Accept JSON Lines only. Never load Python objects |
| 9 | A link named `MANIFEST.tmp` points to another file, and we overwrite it | Nothing | Create files with "must be new" and "do not follow links" (`O_EXCL`, `O_NOFOLLOW`) |
| 10 | C interface: wrong array length, use after close, an exception that leaves C++ code, memory freed by the wrong library | Nothing is written | Pass count and dimension with each array, and a length with each string. Add `vecwell_free`. Catch every exception. Return an error for a closed handle |

---

## Appendix C. Sentences that a hostile reader could quote

| Where | Sentence | Problem | Better |
|---|---|---|---|
| D16 title | "Every answer says if it is complete" | It reports the number of rows, not the quality (M5) | "Every answer says if it is exact" |
| Line 72 | "a merge can never race with a delete" | No test can show "never" | "One thread applies merges and deletes, one after the other" |
| Line 107 | "A torn write cannot damage confirmed data" | It assumes that the drive never damages a neighbouring block | Add "if the drive leaves other 4096-byte blocks alone" |
| D9 | "a scan of 10,000 rows of 768 numbers takes 0.4 ms here" | True for rows in a row (0.44 ms in my run). Spread-out rows take 2.0 ms | Give both numbers |
| D14 | "our scan was about 3 times faster" | My run shows 2 to 9 times, on random numbers | Give the range and the condition |
| D14 | "codes are 4 times smaller" | v0.1 saves no memory (C6) | Add this fact |
| D18 | "run HNSW on raw inner product. That is the failing design." | zvec #975 is a Vamana index, not HNSW. In Milvus #51821 the data was synthetic, and a maintainer called it not typical | "Two reports show low recall. We have not reproduced them" |
| D11 | "LevelDB and SQLite do a hidden retry on macOS" | SQLite does it only with `fullfsync` on, and the default is off (report 07, F5) | Add the condition |
| D4 | "sqlite-vector lost users over its licence" | The report names one reader. Downloads fell after the licence became open | "One reader left over the licence" |
| D25 | "AI wrote most of the code" | AI agents write all of it | "AI agents wrote the code. The owner reviewed these parts: …" |
