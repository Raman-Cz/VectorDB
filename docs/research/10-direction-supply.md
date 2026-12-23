# Direction after v0.1: supply and fit (Researcher B)

Written on 2026-12-23. I read stars, downloads and versions on that day from GitHub, PyPI, pypistats, npm and crates.io.
Downloads are for the last month and include build machines, so read them as rough sizes.
I ran no product. "Read in source" means that I read the code. I did not read Researcher A's report.

## 1. Short answer

- **I found no good direction as a product.** In all eight directions, free tools already exist, and most have a large lead.
- **The strongest new fact is about SQLite.** It now has its own vector extension, [vec1](https://sqlite.org/vec1.html), version 0.8.
  The SQLite team [moved it into the main source tree](https://github.com/sqlite/sqlite/tree/master/ext/vec1) on 2026-09-30. Our reports 00, 04 and 08 do not mention it.
- **The crash checker is not a product either.** At least three similar tools appeared in December 2026. Each has 0 or 1 star.
- **Findings get attention. Tools do not.** One of those tools has 0 stars, but Qdrant accepted a bug that it found within three days.
- **My recommendation:** publish vecwell as a learning project and stop adding features. Then use its test methods on stores that people already use.

## 2. The eight directions from the brief

"Weeks" means about 10 evening hours each, with AI agents. These are my estimates, not measurements.
The slow part is the owner's review, not the writing (section 4).

### Who does it already

| # | Direction | Who does it, and how well |
|---|---|---|
| 1 | Agent memory with history, expiry, deletion | [Mem0](https://github.com/mem0ai/mem0): 70,844 stars, 2.2.1 (2026-09-25), 2.26 million on PyPI. [Graphiti](https://github.com/getzep/graphiti): 33,802 stars, 1.0.1 (2026-12-17), 1.03 million. [claude-mem](https://github.com/thedotmack/claude-mem): 123,867 stars, 17.18.1 (2026-12-21), 0.91 million on npm |
| 2 | Next to SQLite | [sqlite-vec](https://github.com/asg017/sqlite-vec): 8,317 stars, 0.1.9 (2026-03-31), 8.1 million on PyPI and 7.7 million on npm. [vec1](https://sqlite.org/vec1.html): 0.8, by the SQLite team. [sqlite-vector](https://github.com/sqliteai/sqlite-vector): 1.2.0 (2026-11-01), 13,660 on PyPI |
| 3 | Verified core for others | [USearch](https://github.com/unum-cloud/USearch): 2.26.6 (2026-10-25), 773,633. [Faiss](https://github.com/facebookresearch/faiss): 1.16.1 (2026-12-04), 13.6 million. [Qdrant Edge](https://qdrant.tech/documentation/edge/): 0.10.0 (2026-12-21), 49,282, still beta |
| 4 | Crash checker as a product | [LazyFS](https://github.com/dsrhaslab/lazyfs): 253 stars, 0.3.1 (2026-05-07). [Antithesis](https://antithesis.com/pricing): two free tools, then 2,999 USD per month. New in December: [Nemesis](https://github.com/SaiStyles/Nemesis), [outage](https://github.com/jamesgober/outage), [rift](https://github.com/dannyz30w/rift) |
| 5 | Sync between devices | [Turso sync](https://www.npmjs.com/package/@tursodatabase/sync): 0.8.4 (2026-11-20), 67,122. [sqlite-sync](https://github.com/sqliteai/sqlite-sync): 1.2.4 (2026-11-24), 1,910. [cr-sqlite](https://github.com/vlcn-io/cr-sqlite): last release 2024-01-17. ObjectBox and Qdrant Edge also offer sync |
| 6 | MCP server for coding agents | [codebase-memory-mcp](https://github.com/DeusData/codebase-memory-mcp): 50,280 stars in 10 months, 0.13.0 (2026-12-09). [qmd](https://github.com/tobi/qmd): 32,227 stars, 2.9.0 (2026-11-18), 328,614 on npm. [semble](https://github.com/MinishLab/semble): 0.9.2 (2026-12-15), 137,858 |
| 7 | Search quality | [DeepEval](https://github.com/confident-ai/deepeval): 4.3.7 (2026-12-01), 3.4 million. [Ragas](https://github.com/vibrantlabsai/ragas): 0.4.4 (2026-11-14), 1.36 million. [turbopuffer](https://turbopuffer.com/docs/recall) has a recall call for the user's own data |
| 8 | Data larger than memory | [LanceDB](https://github.com/lancedb/lancedb): 0.42.1 (2026-11-30), 5.4 million. [DiskANN](https://github.com/microsoft/DiskANN): 0.64.0 (2026-12-11). [LEANN](https://github.com/StarTrail-org/LEANN): 13,878 stars, 0.3.9 (2026-11-02), only 3,767 downloads |

### What is open, what it costs, and how to see that it is wrong

| # | Still open | Weeks | What the owner learns | Wrong if, within four weeks |
|---|---|---:|---|---|
| 1 | Real deletion. In Mem0, expiry [hides a memory and does not delete it](https://docs.mem0.ai/platform/features/expiration-date). Its delete call copies the old text into a history table (read in source, `_delete_memory`) | 6 to 10 | API design and LLM calls. Few fundamentals | None of 5 authors of agent tools will try it |
| 2 | vec1 lists dot product, a graph index and partition keys as future work | 4 to 6 | Virtual tables, transactions, SQLite itself | vec1 ships in the normal SQLite build, or nobody names a gap in it |
| 3 | A small core with public crash tests | 3 to 4 for Linux, Windows and a stable C interface. Trust takes years | C interfaces, builds, versions | No project opens a trial branch |
| 4 | Little. A checker that runs on macOS against unmodified programs may be open | 4 to 6 | File systems, system calls, crash states | No outside project adds it to its test run |
| 5 | Conflict rules for vectors and text together | 10 to 16 | Distributed systems, the hardest topic here | Two devices cannot agree in a simulation |
| 6 | Almost nothing | 1 to 2 | Protocol work, little depth | The owner stops using it, or `grep` answers as well |
| 7 | A recall check that is on by default in a local store | 2 to 4 | Statistics, honest measurement | 5 users scan exactly, so their recall is already 100% |
| 8 | Little for a new engine | 8 to 12 | Caches, disk layout, async reads | It is over 2 times slower than LanceDB at equal recall |

### Evidence against each direction

1. **Memory:** 45,590 GitHub repositories created in 2026 have "agent memory" in the description. 76 of them have 1,000 or more stars.
   A [post of 2026-12-02](https://hatchery.build/blog/the-bitter-lesson-for-agent-memory) scored raw logs with keyword search at 85.7%, and Mem0 at 70.7%. The author's company sells a platform.
2. **SQLite:** vec1 has 49 commits since 2026-09-30, and 23 of them cite a bug report. A solo project cannot match that care.
3. **Core:** our own rule D2 forbids the word "verified". [CapybaraKV](https://www.usenix.org/conference/osdi25/presentation/leblanc) (OSDI 2025) has machine-checked proofs. We have tests.
4. **Crash checker:** see section 3.
5. **Sync:** the small SQLite libraries have few users, and the engine has one owner process by design (D21).
6. **MCP:** the leaders released new versions in the last six weeks. I see no benefit that vecwell adds.
7. **Quality:** report 08 found 0 votes for recall issues in five trackers.
8. **Larger data:** LEANN has 13,878 stars and 3,767 downloads. Interest is not use.

## 3. The crash checker, in detail

**The brief is too kind here.** It says that the checker "tests other databases". Today it cannot.
The simulated disk sits below our own C++ interface (`src/fs/fs.h`). Qdrant or LanceDB never call that interface.
A product needs a new front end: a FUSE file system (a file system that runs as a normal program) or a simulated block device.

**Others arrived first, all in December 2026:**

| Tool | Created | Method | Stars | Result |
|---|---|---|---:|---|
| [outage](https://github.com/jamesgober/outage) | 2026-12-03 | Simulated disk for Rust code, also on macOS | 1 | 1,019 downloads in total |
| [rift](https://github.com/dannyz30w/rift) | 2026-12-09 | Faults in Qdrant and Weaviate clusters | 0 | 330 runs reported |
| [Nemesis](https://github.com/SaiStyles/Nemesis) | 2026-12-18 | Power cuts in small virtual machines, for unmodified programs | 0 | 7 issues in other projects within 4 days |

**What this shows:** Qdrant labelled [the Nemesis finding](https://github.com/qdrant/qdrant/issues/12243) of 2026-12-18 "accepted" on 2026-12-21. A fix is not scheduled.
Nobody starred the tool. The value is in the finding.

**A second warning:** maintainers are tired of machine-made reports.
- The [SQLite 3.55.0 notes](https://sqlite.org/changes.html) (2026-12-07) say that two extensions left the source tree to escape "AI-powered bug scanners".
- [Jepsen](https://jepsen.io/services/ai-requests) (page without a date) ended free first talks for the "flood of AI-generated systems". It asks 1,000 USD per hour.

## 4. The limit that decides everything: review time

- The branch `integration` has 218 commits from two days. `src` has 19,674 lines and `tests` has 31,933.
- SmartBear advises [less than 300 to 500 lines per hour](https://smartbear.com/learn/code-review/best-practices-for-peer-code-review/) (a vendor page, based on a 2006 study).
- At 400 lines per hour, `src` alone takes 49 hours, or about 5 weeks. With the tests it is 129 hours, or about 13 weeks.

**Each new feature makes this gap larger.** The owner learns from code that he can explain. Directions 1, 5 and 8 fail on this point.

## 5. Three directions that I add

| # | Direction | Who does it | Still open | Weeks | What the owner learns | Wrong if, within four weeks |
|---|---|---|---|---:|---|---|
| 9 | **Erasure check:** put marked rows into a store, delete them, then search every file for their bytes | [forgetsafe](https://github.com/neuroxyz/forgetsafe) (2026-12-01, 0 stars) has a table for SQLite, FAISS, Chroma, Qdrant and pgvector. [vector-forget](https://github.com/privatebydefault/vector-forget) (0 stars) covers pgvector | zvec, LanceDB, sqlite-vec, vec1 | 1 to 2 | File formats, logs, compaction | Every store is clean after its documented cleanup |
| 10 | **A course on the storage half** of a vector database | [Vector DB from scratch](https://skyzh.github.io/vector-db-from-scratch/) teaches six days of indexes in Rust. [mini-lsm](https://github.com/skyzh/mini-lsm) (4,244 stars) teaches storage | The first course excludes files, deletes and crash recovery | 8 to 12 | Explaining, which tests understanding | 3 readers cannot finish chapter 1 |
| 11 | **Outside tester for stores in use:** find, reproduce, explain and fix one real fault at a time | One outsider on [zvec](https://github.com/alibaba/zvec/issues/789), and the author of Nemesis | Every store has open faults | 1 for the first result | Debugging, reading code by others, writing for maintainers | No maintainer confirms a finding |

**Evidence for 11:** the zvec outsider filed 9 issues and 8 pull requests from 2026-09-28 to 2026-10-15. A maintainer answered the first issue after one day.
Two pull requests are merged: [#818](https://github.com/alibaba/zvec/pull/818) after 5 days and [#802](https://github.com/alibaba/zvec/pull/802) after 53 days.

**Evidence against 11:** six are still open, including the main fix [#790](https://github.com/alibaba/zvec/pull/790), after 12 weeks.
Of the 100 newest pull requests merged in zvec since 2026-11-01, 9 came from people outside the team. For Qdrant since 2026-12-01 it was 17 of 100.
GitHub's label for "outside" is not exact, so read these numbers as rough.

**A need behind 9:** the European data protection board [reported on 2026-02-18](https://www.edpb.europa.eu/documents/coordinated-enforcement-framework/coordinated-enforcement-action-implementation-of-the-0_en) that companies struggle with erasure, also in backups. I read a summary, not the full report.
In Mem0, [issue #7452](https://github.com/mem0ai/mem0/issues/7452) says that `delete_all()` leaves messages behind. It has been open since 2026-09-25, with 18 comments from 9 people.

## 6. Ranking

| Rank | Direction | As a product | For the owner's growth |
|---:|---|---|---|
| 1 | 11, outside tester, with 9 as its first tool | None | Very good |
| 2 | Publish as a learning project and do something else | None | Good, if the something else is real |
| 3 | 10, course on storage | Weak | Very good, but slow |
| 4 | 4, crash checker | Weak, crowded since December | Good |
| 5 | 2, next to SQLite | Weak since vec1 | Good |
| 6 | 7, search quality | Weak | Medium |
| 7 | 3, core for others | Weak without years of trust | Medium |
| 8 | 1, agent memory | Weak, most crowded | Low |
| 9 | 8, larger than memory | Weak | Good, but too large |
| 10 | 6, MCP server | None | Low |
| 11 | 5, sync | Weak | Good, but far too large |

## 7. My one recommendation

**Freeze the engine. Publish v0.1 with an honest label. Then become an outside tester for one store that people use.**

- vecwell stays useful as the reference: its tests search every file for deleted bytes after a purge, and they simulate crashes.
- Do not build a fourth crash tool. Start with the erasure check, because it needs no kernel, no Linux and no change to the other store.
- Each finding also becomes a test in vecwell. The owner reads that part of the engine at the same time.
- The measure is not stars. It is the number of faults that a maintainer has confirmed and that the owner can explain without AI.

**Strongest argument against it:** few people ask for this. Qdrant's request for real deletion has [13 votes since 2023](https://github.com/qdrant/qdrant/issues/2550).
LanceDB's [erasure question](https://github.com/lancedb/lancedb/issues/6145) had 0 votes. Maintainers can answer "this is documented", and some already have too many AI reports.
The owner can then spend months on work that nobody merges.
I still rank it first, because the owner's goal is skill, and a rejected report with a correct root cause still teaches it.

## 8. The cheapest test: one week, alone

1. Let an agent write one Python script of at most 150 lines. Read every line.
2. Install zvec 0.9.0, LanceDB 0.42.1 and sqlite-vec 0.1.9 from PyPI. No build is needed.
3. Insert 1,000 rows. Mark 10 of them with a rare text and a known vector.
4. Search all files for the marks. **They must be found.** If not, the check itself is broken.
5. Delete the 10 rows. Search again after the delete, after the documented cleanup, and after a reopen.
6. Pick one surprise. Find its cause in the source, and write it down in your own words.
7. Search the tracker for a duplicate. Then file one short report with the script, and say that AI helped.

**Go on if** a maintainer confirms the report within 14 days, and the owner can explain the cause without notes.
**Stop if** all three stores behave as documented, or if nobody answers. Then take the honest option.

## 9. The honest option

**"Publish as a learning project and do something else" is a good result, not a failure.** It is my second choice, and the first choice if the test fails.
- Say in the README: AI agents wrote the code, no user has asked for it, and which files the owner has reviewed.
- Point readers to sqlite-vec, LanceDB or Qdrant for real use.
- Write one article on one bug that the crash checker found, with its cause.
- In a [survey of over 200 engineering leaders](https://fortune.com/2025/12/18/tech-hiring-slow-but-not-fully-stalled-exclusive-codepath-data-new-secret-to-land-tech-role/) (2025-12-18), 38% named side projects as a strong signal. The survey comes from a training company.

## 10. Not checked

- I did not run Nemesis, outage, rift, forgetsafe or any store. Their results are their own claims.
- I did not test if vec1 erases deleted vectors.
- I searched GitHub descriptions and the web. Private tools and tools with other words are missing.
- I did not check Reddit or Discord, and I asked no user.
- The week numbers are estimates. No similar work by this owner exists to compare them with.
