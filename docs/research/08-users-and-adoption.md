# 08. Who would use a new single-machine vector database, and why would they switch

Checked on 2026-12-22. GitHub counts, package downloads and issue states are from that day.
Evidence levels: **A** checked in source, **B** reported with a reproduction or measured by me from a public API, **C** claimed.
Download counts include automated builds (CI), so read them as size order, not as people.

## 1. Top 5 findings

1. **The real competitor is SQLite, not another vector database.** claude-mem (123,836 stars) removed Chroma on 2026-12-13. It now keeps int8 vectors in its own SQLite file and scans all of them.
2. **Use comes from being a dependency of a popular app, not from stars.** sqlite-vec on npm went from 27,000 downloads in December 2025 to 7.4 million in March 2026, after OpenClaw shipped with it.
3. **Install failures, platform gaps and missing keyword search get the votes.** Durability, recall and encryption issues get close to zero votes.
4. **The pitch "proves it does not lose data, really deletes, tells you its accuracy" is weak as a headline.** The delete part has real demand, but sqlite-vec 0.1.9 already overwrites deleted vectors. The other two parts build trust and do not cause a switch.
5. **An AI-written database starts with negative trust.** ParticleDB claimed "formally verified"; Jepsen found 96 issues. Public tests, stated limits and explained bugs are what earned trust elsewhere.

## 2. Findings

### F1. A large agent-memory app left Chroma for plain SQLite
- **Level:** A for the code, B for the reasons.
- **Source:** [claude-mem PR #6828](https://github.com/thedotmack/claude-mem/pull/6828), merged 2026-12-13. [Issue #3610](https://github.com/thedotmack/claude-mem/issues/3610) lists the reasons. I read tag `v17.18.1` (2026-12-21).
- **Code:** `src/services/sqlite/search-vectors.ts:40-50` creates table `search_vectors` with a `vector BLOB` and the key `(doc_kind, doc_id, chunk, model)`. Line 127 creates a trigger that deletes the vectors when the source row is deleted.
- **Quote:** "Vectors live in `claude-mem.db` with a single writer, so the spawn, pinning, double-writer and runaway-growth problems listed here have nothing left to happen in."
- **What went wrong with Chroma (from the issues):**
  - It ran as a separate Python process. One machine had [759 leaked processes using about 71 GB of RAM](https://github.com/thedotmack/claude-mem/issues/3216).
  - Two writers opened one data directory. The store [grew to 157 GB](https://github.com/thedotmack/claude-mem/issues/3610) next to an [84 MB SQLite file](https://github.com/thedotmack/claude-mem/pull/3694).
  - [Deleting a record left its vector in Chroma](https://github.com/thedotmack/claude-mem/issues/4805).
  - Search returned "confident-empty" results when the index was incomplete.
- **Measured result (PR author's numbers):** a full scan of 100,000 documents took 126 ms at p50 and 131 ms at p95 on an Apple M1 Max.
- **Still true?** Yes. This is the current release.
- **Who is hurt:** authors and users of local agent plugins. The issue tracker has about 200 issues with "chroma" in the title.
- **Root cause:** the app is TypeScript, and Chroma's TypeScript client [needs a running Chroma server](https://docs.trychroma.com/docs/run-chroma/clients). Many faults were in the app's own process handling, not in Chroma's engine.
- **For our design:** run inside the process, in Node and Bun as well as Python. A graph index is not a reason to switch below about 100,000 vectors.

### F2. Downloads follow host apps; stars do not predict use
- **Level:** B for the counts. The cause is my inference.
- **Source:** npm, PyPI and crates.io download APIs. [OpenClaw `package.json`](https://github.com/openclaw/openclaw) line 2642 at `7f0a60cd` pins `"sqlite-vec": "0.1.9"`. npm release 2026.1.29 already depended on `0.1.7-alpha.2`.

| Project | Stars | PyPI, last month | npm, last month |
|---|---:|---:|---:|
| sqlite-vec | 8,316 | 8,121,120 | 7,728,389 |
| LanceDB | 12,122 | 5,416,152 | 2,233,776 |
| Chroma | 29,930 | 6,880,630 | 1,233,920 |
| zvec | 16,363 | 47,403 | 32,454 |
| turbovec | 17,602 | 39,131 | not checked |
| sqlite-vector (sqliteai) | 1,250 | 13,660 | 7,578 (1 to 21 Dec) |

- **Timeline for sqlite-vec on npm:** 27,000 (Dec 2025), 1.0 million (Jan 2026), 3.7 million (Feb), 7.4 million (Mar). OpenClaw went from 0 to 9.0 million in the same months.
- **Weak point:** I did not find what drives sqlite-vec's 8.1 million PyPI downloads.
- **For our design:** aim for one host app that adopts the library. Do not measure success in stars.

### F3. Install and platform faults are the top voted complaints for embedded stores
- **Level:** B.
- **Source:** issues sorted by thumbs-up votes on 2026-12-22.
  - zvec's most voted issue: [Windows support](https://github.com/alibaba/zvec/issues/23), 9 votes, closed. Second: [crash "Illegal instruction" on a CPU without AVX-512](https://github.com/alibaba/zvec/issues/92), 5 votes, closed. [Python 3.13 and 3.14 support](https://github.com/alibaba/zvec/issues/131) is one of several with 3 votes, closed.
  - sqlite-vec: [missing Linux ARM64 package](https://github.com/asg017/sqlite-vec/issues/148), 8 votes, still open. The 0.1.9 release does publish `sqlite-vec-linux-arm64` on npm.
  - Chroma: [import fails on Python 3.14](https://github.com/chroma-core/chroma/issues/5996), 14 votes, closed.
- **Who is hurt:** every new user, in the first minute.
- **Root cause:** native wheels built for one CPU level, and gaps in the build matrix.
- **Who solves it:** turbovec picks its AVX2 or AVX-512 code at run time, so "one binary runs everywhere" ([README](https://github.com/RyanCodrai/turbovec)).
- **For our design:** choose CPU code at run time from the first release. Ship macOS ARM64, Linux x86-64, Linux ARM64 and Windows x64 before adding features.

### F4. Keyword plus vector search is the most requested feature
- **Level:** B.
- **Source:** [Chroma #1330, "Hybrid Search with BM25"](https://github.com/chroma-core/chroma/issues/1330): 78 votes, open since 2023-11-03. A duplicate has 39 votes. BM25 is the standard formula for ranking keyword matches.
- **Still true?** Yes for self-hosted Chroma. zvec closed [the same request](https://github.com/alibaba/zvec/issues/199) and now has full-text search. LanceDB has it too.
- **Supporting evidence:** in [Ask HN: How are you doing RAG locally?](https://news.ycombinator.com/item?id=46616529) (2026-01-14, 413 points), I counted tool names in the 74 top-level comments. A mention is not always an endorsement.

| Tool | Comments that name it |
|---|---:|
| SQLite (any form) | 15 |
| BM25 | 10 |
| Chroma | 6 |
| Postgres or pgvector | 5 |
| grep or ripgrep | 5 |
| LanceDB, FAISS | 3 each |
| Qdrant | 2 |

- **For our design:** store the text beside the vector, and reserve room in the file format for a keyword index.

### F5. For agent memory, many builders now doubt they need vectors
- **Level:** B for the published benchmark, C for the general claim.
- **Source:** [The bitter lesson for agent memory](https://hatchery.build/blog/the-bitter-lesson-for-agent-memory), [722 points on HN](https://news.ycombinator.com/item?id=50779419), 2026-12-06. Raw logs in SQLite with keyword search scored 85.7% at $4.73 on DolphinBench. Mem0, which uses a vector store, scored 70.7% at $96.21.
- **Against it:** the test did not combine vector search with the raw log. One [test on about 6,000 notes](https://github.com/chroma-core/chroma/issues/1330), in a comment drafted by an AI tool, had semantic recall@5 at 0.65 and keyword recall@5 at 0.25. claude-mem kept vectors, and its largest gains were on Japanese and Chinese queries.
- **For our design:** do not sell "agent memory". Sell search over text and vectors that an agent or app can call.

### F6. Several processes sharing one store is a repeated, unsolved need
- **Level:** B.
- **Source:**
  - zvec [#586](https://github.com/alibaba/zvec/issues/586) (open): asks for one writer plus several readers. A maintainer replied that zvec supports many readers or one writer, and that the combination is on the roadmap.
  - zvec [#247](https://github.com/alibaba/zvec/issues/247) (closed without a change): a web server with several workers had to lock every call.
  - Chroma [#7040](https://github.com/chroma-core/chroma/issues/7040) (open): the second process to open a store hangs for about 16 minutes.
  - The [Chroma Cookbook](https://github.com/amikos-tech/chroma-cookbook/blob/main/docs/core/system_constraints.md): "Chroma is not process-safe for concurrent writers sharing the same local persistence path".
- **What users ask for:** a reader sees the last committed snapshot. One user in #586 accepts an explicit refresh; another prefers none, as in SQLite.
- **Who solves it:** SQLite in [WAL mode](https://sqlite.org/wal.html) (it writes changes to a log first) allows many readers during one write, so sqlite-vec gets this for free.
- **For our design:** one writer plus many readers, with snapshots. This changes the file format and the locking, so decide it on day one.

### F7. Deletion is the one part of our pitch with real demand
- **Level:** A for the sqlite-vec fix, B for the rest.
- **Source:**
  - Qdrant [#2550, "Delete vectors for deleted points"](https://github.com/qdrant/qdrant/issues/2550): 13 votes, open since 2023, third most voted issue in the repository. An earlier fix caused "vectors to go missing on crash" and was switched off.
  - sqlite-vec [#226](https://github.com/asg017/sqlite-vec/issues/226): a user wrote in June 2025 that the delete fault "is affecting many people (and what made me stayed away from it)". In [#54](https://github.com/asg017/sqlite-vec/issues/54) a production user had to rebuild tables and re-embed about 15,000 vectors.
  - LanceDB [#6145, "Document how to serve GDPR Article 17"](https://github.com/lancedb/lancedb/issues/6145), 2026-12-17: deleted rows stay until three separate steps finish.
  - [Ghost Vectors, arXiv 2606.18497](https://arxiv.org/abs/2606.18497), June 2026: deleted vectors were recovered from the raw files of three HNSW implementations.
- **Still true?**
  - Qdrant and LanceDB: yes, both describe later cleanup.
  - sqlite-vec: mostly fixed in 0.1.7 (2026-03-17). At tag `v0.1.9`, `sqlite-vec.c:8673-8719` writes zeros over the deleted vector. Disk space returns only when a whole chunk of about 1,024 vectors is empty ([release note](https://github.com/asg017/sqlite-vec/releases/tag/v0.1.7)). Issue #54 is still marked open.
  - I did not check whether old bytes stay in SQLite's log or journal file.
- **Limit of the demand:** votes are few outside Qdrant. The final [OWASP AI verification standard](https://github.com/OWASP/AISVS/blob/main/1.0/en/0x10-C08-Memory-Embeddings-and-Vector-Database.md) asks only that expired vectors stay out of results (8.3.1). It does not ask for physical removal, although one blog says it does.
- **For our design:** do not claim to be the only store that deletes. A delete call needs a clear promise: hidden from search now, and bytes gone after a named step. LanceDB's issue words it well: "deleted data is physically removed within X".

### F8. Durability faults are real but almost nobody votes for them
- **Level:** B.
- **Source:** zvec [#789](https://github.com/alibaba/zvec/issues/789) (open, 2026-09-28): "No write is ever fsynced before it is acknowledged", and a damaged manifest can make recovery delete every segment. It has tests, 0 votes and 2 comments. The reporter uses zvec "in multiple products, some of which require data durability". The test and fix PRs #788 and #790 are still open.
- **Demand count:** I searched issue titles in Chroma, LanceDB, Qdrant, zvec and sqlite-vec.

| Words in the title | Issues | Highest votes |
|---|---:|---:|
| "data loss" | 5 | 0 |
| recall | 11 | 0 |
| encryption | 1 | 0 |

- **Read this with care:** people cannot vote for a fault they never notice. Low votes show weak pull, not a small problem.
- **For our design:** durability must be true, but it will not bring users by itself.

### F9. Rebuilding and re-embedding is where local apps break
- **Level:** B.
- **Source (all OpenClaw with sqlite-vec):**
  - [#95495](https://github.com/openclaw/openclaw/issues/95495) (closed): an upgrade moved the store and forced a re-embed of 1,499 files with no warning.
  - [#136311](https://github.com/openclaw/openclaw/issues/136311) (closed): failed rebuilds left about 19 GB of temporary databases.
  - [#176187](https://github.com/openclaw/openclaw/issues/176187) (closed): 18,340 live vectors sat in 54,272 slots, and search passed its 30-second limit.
- **Root cause:** a rebuild makes a second full copy, and nothing owns the cleanup. Deletes leave holes that make every search slower.
- **For our design:** store the model name and a text hash with each vector. Let old and new models live side by side, and resume a rebuild after a crash.

### F10. An AI-written database is judged guilty until proven sound
- **Level:** B for Jepsen, C for forum reactions.
- **Bad case, large:** [Jepsen on ParticleDB 1.1.4](https://jepsen.io/analyses/particledb-1.1.4), October 2026. It reports 96 issues, including lost committed writes on one server with no faults injected. The home page claimed a TLA+ proof that was never published. Jepsen: "LLM tooling repeatedly claimed that bugs had been fixed when, in fact, they had not." An [HN reply](https://news.ycombinator.com/item?id=50318475): "I'll never ever touch this DB if I can help it".
- **Bad case, small:** [OctaneDB](https://news.ycombinator.com/item?id=44993761), August 2025. Comments attacked the generated README and "10x faster" with "not a single benchmark". It had 20 PyPI downloads last month.
- **Mixed case:** [turbovec](https://news.ycombinator.com/item?id=49349898), August 2026. Comments called it "heavily vibe coded", and one asked for a README that is "a little more human written". It still has 17,602 stars and outside users.
- **Good case:** the claude-mem change in F1 was generated with Claude Code. It shipped with confidence intervals, 1,019 passing tests and a rollback plan.
- **What earned trust:**
  - Benchmark scripts and raw results in the repository (turbovec).
  - Faults filed in public against the project itself (turbovec).
  - A "When to use something else" section (turbovec).
  - Tests by an outsider, with the findings published (TigerBeetle). An HN user: "[ok, let's wait for the Jepsen report](https://news.ycombinator.com/item?id=44200021)".
  - A small specification that a person can check: [verified CSG](https://news.ycombinator.com/item?id=49083239), "Trust 93 lines spec, not 1000 lines AI code".
- **For our design:** say in the README that AI wrote most of the code. Never use "proven" or "verified". For each fixed bug, record the cause and a test that failed before the fix.

### F11. Most new vector databases are ignored, including very similar ones
- **Level:** B. The GitHub search matches descriptions, so it also counts apps that only mention a vector database.
- **Base rate:** 9,946 repositories created since 2025-01-01 have "vector database" in the description. 183 have 10 or more stars, 25 have 100 or more, and 4 have 1,000 or more.
- **Close comparisons, all embedded:**

| Project | Pitch | Created | Stars | PyPI, last month |
|---|---|---|---:|---:|
| zvec (C++) | "lightning-fast", Alibaba | 2025-12 | 16,363 | 47,403 |
| caliby (C++) | larger than memory, agents | 2025-12 | 96 | 47 |
| AsterVec (C++) | low memory, on-device agents | 2025-12 | 39 | 294 |
| SrvDB (Rust) | "Crash-safe" is in its description | 2025-12 | 19 | 850 |
| vectorlitedb | "The SQLite for vector embeddings" | 2025-05 | 81 | 37 |

- **What people ask first:** "[So what's stopping me from using one of the million other versions of this that already exist?](https://news.ycombinator.com/item?id=49469385)" (2026-08).
- **For our design:** "embedded, fast, for agents" is already taken many times. Expect few users unless a host app adopts it.

### F12. Users fear abandoned and investor-driven projects
- **Level:** B.
- **Source:** sqlite-vec [#226, "Is it no longer being maintained?"](https://github.com/asg017/sqlite-vec/issues/226): 7 votes and 20 comments. A community fork appeared in December 2025, and stable releases resumed in March 2026. [Kuzu](https://github.com/kuzudb/kuzu) archived its repository in October 2025. On Turso, one [HN comment](https://news.ycombinator.com/item?id=46812351): "you should expect to be rugpulled at some point".
- **Note:** sqlite-vec's growth in F2 started before those releases. A small library that worked beat an active one.
- **For our design:** document the file format and ship an export command, so a user can leave without us.

### F13. Apache-2.0 is the usual licence, and a restricted one costs users
- **Level:** B.
- **Source:** the 100 most-starred repositories with the topic `vector-database`: 49 Apache-2.0, 27 MIT, 8 custom, 7 AGPL-3.0, 5 none, 4 others.
- **Natural experiment:** sqlite-vector launched under a modified Elastic License. A long [HN thread](https://news.ycombinator.com/item?id=45387697) (September 2025) was about the licence, and one reader went back to sqlite-vec. It moved to Apache-2.0 on 2026-09-10. Its npm downloads fell from 21,125 in September to 9,764 in November, so the licence is a gate, not a driver.
- **For our design:** use Apache-2.0. It adds a patent grant that MIT does not have.

## 3. Worth copying

- **sqlite-vec:** pure C, no dependencies, one package per language, installs inside a database people already have.
- **DuckDB:** "[no external dependencies, neither for compilation nor during run-time](https://duckdb.org/why_duckdb)", MIT licence, no server to run. 128.7 million PyPI downloads last month.
- **TigerBeetle:** one narrow job, fault simulation, then an [outside test that it paid for](https://jepsen.io/analyses/tigerbeetle-0.16.11) and published. Its npm client went from 46,000 downloads in January 2026 to 534,000 in November.
- **Turso:** speaks an interface people already use, and publishes a [compatibility page](https://github.com/tursodatabase/turso/blob/main/COMPAT.md) with its gaps. One user adopted it because [SQLite allows one writer at a time](https://news.ycombinator.com/item?id=46826135).
- **claude-mem's search:** when the index is incomplete, results say so, and `GET /api/search/status` shows progress.
- **turbopuffer:** a [recall endpoint](https://turbopuffer.com/docs/recall) samples stored vectors and compares fast search with exact search. Our recall idea is not new. I saw no embedded store with it, but I did not search all of them.

**API shape people praise or dislike:**
- Praised: "[more like a file system than a database](https://news.ycombinator.com/item?id=45800454)", where documents are written and indexes update by themselves.
- Praised: plain SQL that coding agents already know (F4 thread).
- Disliked: LanceDB's "[lack of parity between the async and sync python API](https://news.ycombinator.com/item?id=46965734)" and "spotty" docs, from a user who is otherwise happy.
- Disliked: calls that report success but do nothing, such as sqlite-vec [#332](https://github.com/asg017/sqlite-vec/issues/332), and Chroma's delete [returning the number of ids passed](https://github.com/chroma-core/chroma/issues/7772), not the number deleted.

**The first 5 minutes should be:**
1. Install with one command. No compiler, server, account or model download.
2. Open a path, add 3 items with text and metadata, and search. At most 10 lines of code.
3. Close the program, open the path again, and see the same data.
4. Delete one item and see the exact count of deleted items.
5. Read one short page: what it is bad at, when to use SQLite instead, and how to run every benchmark.

## 4. Evidence against our working ideas

1. **Confirmed writes can be lost:** supported for zvec (F8). Against its importance: such issues have 0 votes, and nobody in the threads I read left a product for this reason.
2. **Deleted vectors stay on disk, and real deletes conflict with crash safety:** supported. Qdrant #2550 states the conflict directly. Against it: sqlite-vec 0.1.9 zeroes a deleted vector inside an SQLite transaction, so a page-based store with a log can do both.
3. **Changing model or settings is painful:** supported (F9). The pain in these reports is lost progress, disk use and silence, more than the rebuild itself.
4. **Filtered search returns too few results:** weak in my sources. pgvector users still raise it ([2026-12-18](https://news.ycombinator.com/item?id=50948846)). For small data, an exact scan has no such fault.
5. **Users can't tell when recall drops:** true, but I found almost no demand. claude-mem and OpenClaw scan exactly, so their index recall is 100% and the feature adds nothing for them.
6. **Memory use is a top complaint:** partly supported. turbovec's rise and claude-mem's reports show it. For local apps, leaked processes and disk growth were worse than index memory.

**Faults that matter more than some of our six:** install failures (F3), missing keyword search (F4), several processes sharing a store (F6).

**The strongest case against the whole project:** below about 100,000 vectors, a scan in SQLite is good enough, and the app keeps one file. Above that, zvec, LanceDB and turbovec exist, are free, and have a large lead.

### Honest test of the pitch

Pitch: "the vector store that proves it does not lose your data, really deletes what you delete, and tells you how accurate its search is".

| Part | Would someone switch for it? | Why |
|---|---|---|
| Proves it does not lose data | Rarely | 0 votes. zvec's README and [turbovec's README](https://github.com/RyanCodrai/turbovec) already claim crash recovery. "Proves" recalls ParticleDB. |
| Really deletes | A few would | There is a legal duty and one clear user complaint. But sqlite-vec 0.1.9 already zeroes the vector on delete. |
| Tells you its accuracy | Not found | 0 votes, and turbopuffer already has it. It is useful for trust. |

**Verdict:** weak headline, good foundation. A person who already has working storage will not move for a promise.

**What a sceptical user would need to see:**
1. One public test program that cuts power in simulation and runs against zvec, LanceDB, sqlite-vec and us.
2. A byte search of every file after a delete, with the time until the bytes are gone.
3. A recall number on their own data, with the sample size.
4. A written file format, an export command and a page of known limits.
5. A real app that has used it for months.

**Better pitch:** "**One local store for text and vectors that several processes can share. Keyword and vector search together. Deleted means gone. It tells you when an answer is incomplete.**"
- **First users:** authors of local agent tools and desktop apps in Node, Bun or Python with 100,000 to 10 million vectors.
- **Evidence:** F1 (sidecar pain), F4 (78 votes), F6 (four sources), F7 (deletes, for users of Chroma, LanceDB and Qdrant).
- **Weak points:** the claude-mem case has already closed. sqlite-vec plus SQLite keyword search covers most of this at small sizes. I have not asked any builder whether they would switch.
- **Cheap test before building much:** you ask 5 authors of such tools what would make them replace their current store. If none names sharing, deletes or size, treat this as a learning project and say so.

## 5. Must decide on day one

1. **Own file, or inside SQLite?** Own file gives control of deletes and layout. A SQLite extension gives reach: sqlite-vec's numbers, a [user-made SQLite extension for turbovec](https://github.com/RyanCodrai/turbovec/issues/541), and VexDB-Lite's 2,238 stars point that way. My advice: a core that reads and writes through a small storage interface, so both stay possible.
2. **Sharing between processes:** one writer plus many snapshot readers. It fixes the file format and lock design.
3. **C ABI (a plain C function interface) as the only public boundary.** Every language binding depends on it, and Node needs it as much as Python.
4. **Row layout:** text, metadata, vector, model id and text hash together, with space for a keyword index.
5. **The delete promise:** what is true at return, and what is true after compaction.
6. **Errors and counts:** every call returns the true number changed, and every search can report "incomplete".
7. **CPU selection at run time,** with a baseline that runs on machines without AVX-512.
8. **Exact scan as the default for small data,** with the graph index added only when it helps.
9. **Licence: Apache-2.0.** Changing it later needs every contributor's agreement.
10. **Name.** Renaming breaks installs and search results.

## 6. Project names

I checked exact names on PyPI, npm and crates.io, and repository names and accounts on GitHub, on 2026-12-22.
All 8 are free on all three package registries, and no GitHub account uses the exact name.

| Name | GitHub repositories found | Comment |
|---|---|---|
| **vecwell** | 0 | Short, easy to say. My first choice. |
| **keepvec** | 0 | Says "keeps your vectors". Clear, slightly awkward beside deletes. |
| **vecstone** | 0 | Easy to spell. Suggests something that lasts. |
| **vecanchor** | 0 | Easy to spell, longer. |
| **vecstead** | 0 | Unusual ending; people may mishear it. |
| **nearkeep** | 1: `jayueseven/Nearkeep`, 1 star, active November 2026 | That project is a local-first file workspace, so the topics are close. |
| **nearfile** | 1: 0 stars, no description | "Near" may be confused with the NEAR blockchain. |
| **plainvec** | 3 longer names such as `plainvector`, at most 1 star | Honest tone. Looks like "plain vector" in search. |

Avoid `vecledger`, `surevec` and `honestvec`. They are free, but they promise too much or sound like blockchain.
Names already in use nearby: `vecnest` (npm, a browser vector database), `vecfile` (crates.io), VecLabs, VecDB, vecforge.

## 7. Not checked

- **Reddit.** It returned HTTP 403 to automated reads, and the public archive returned errors twice. No Reddit quote is used.
- Private use, Discord and Slack discussions.
- Star growth over time: GitHub no longer returned star dates to me.
- I ran none of these products. Crash, leak and speed numbers are the reporters' own.
- Why sqlite-vec has 8.1 million monthly PyPI downloads.
- Whether zvec 0.9.0 (2026-12-07) fixes part of #789. The issue and PRs #788 and #790 are open; the related PR #768 merged on 2026-12-14, after that release.
- Domain names and trademarks for the 8 names.
- LanceDB's behaviour with several local processes, and Qdrant Edge. Other files in this folder may cover them.
