# Direction after v0.1: demand (Researcher A)

Checked on 2026-12-23. Every GitHub count and state is from that day.

**How to read the counts**
- "Accounts" means different GitHub accounts that opened an issue. Some reports are written by AI tools, so accounts are not proven people.
- I searched issue **titles** in the trackers of 24 projects, plus some direct searches. They are agent memory, local RAG (search over your own documents) and note tools. I read about 25 issues in full.
- A search returns at most 100 issues, so the OpenClaw numbers are minimums.

## 1. The answer

1. **As a general product, vecwell has no good direction.** I found nobody who asked for a new store with its strengths.
2. **The pain is real.** It is strongest in memory tools for coding agents, where several processes write to one Chroma folder.
3. **When the pain is big enough, builders choose SQLite.** They do not look for a new vector database.
4. **My recommendation:** publish v0.1 as a learning project, and stop adding features. Then spend one week on the single opening that I found (section 6).

**One correction to report 08.** It judged demand by votes, and found 0 votes for data loss. Votes are the wrong measure here.
In MemPalace, 67 accounts reported a damaged or unusable index, and no such issue has more than 2 votes. People with this fault open an issue. They do not vote.

## 2. The five strongest needs

| # | Need | Accounts in 2026 | What they use now |
|---|---|---:|---|
| 1 | The index stays whole when several processes write | 67 in MemPalace (74 issues, 20 open). In claude-mem, 93 accounts opened issues with "chroma" in the title, many about leaked processes | Chroma 1.5.9 |
| 2 | A new model or a rebuild does not lose progress or block the app | 129 in 16 projects (155 issues). 66 of them in OpenClaw | sqlite-vec, LanceDB, Chroma |
| 3 | The native part loads on every machine | 40 in 8 projects. 23 of them in OpenClaw | sqlite-vec, LanceDB, Chroma |
| 4 | A delete reaches every copy | 24 in 10 projects (my own list) | Chroma, Qdrant, LanceDB, pgvector |
| 5 | A large local store stays fast while it is written | 11, with 188,000 to 1.53 million rows | Chroma, or an exact scan in SQLite |

### Need 1: the index stays whole with several writers
- **Quote:** "The HNSW divergence hits us daily", and "sometimes 2-3 times per day". The user has only about 3,900 rows ([PR #1886](https://github.com/MemPalace/mempalace/pull/1886), 2026-07-31). HNSW is the graph index that Chroma uses.
- **Quote:** "I never chose 'many writers'. Opening a second conversation is what creates them." ([epic #1963](https://github.com/MemPalace/mempalace/issues/1963), 2026-08-20)
- **Still true:** a new case with 885,000 rows arrived in the same epic on 2026-12-11.
- **Chroma does not help soon.** The newest PyPI release is [1.5.9 from 2026-05-05](https://pypi.org/project/chromadb/). The cause, [#6975](https://github.com/chroma-core/chroma/issues/6975), is open since April.
- **What would make them change:** no damage, no new embedding of old data, and no work for the user.
- **What they pay in work:** one user has kept a SQLite backend for MemPalace up to date since 2026-06-27. It is still not merged.
- **Against:** claude-mem has solved this. It [moved to its own SQLite file](https://github.com/thedotmack/claude-mem/pull/6828) on 2026-12-13. MemPalace already ships `sqlite_exact`, which has no graph that can break.

### Need 2: a new model or a rebuild
- **Quote:** "five orphaned temp databases totalling ~19 GB" ([OpenClaw #136311](https://github.com/openclaw/openclaw/issues/136311), 2026-09-02).
- **Quote:** the title of [basic-memory #2365](https://github.com/basicmachines-co/basic-memory/issues/2365) (2026-12-15) says that a reindex "can drop existing SQLite embeddings when the CLI uses a different embedding dimension".
- **What would make them change:** two models side by side, and a rebuild that continues after a stop. vecwell has the first part.
- **Against:** the fault is mostly in how the app plans the rebuild. A new store does not remove that code.

### Need 3: the native part loads
- **Quote:** "no such module: vec0" on Windows ([basic-memory #735](https://github.com/basicmachines-co/basic-memory/issues/735), 2026-04-11).
- **Against us:** this need is a reason **not** to choose vecwell. It is native code, tested on macOS ARM64 only, with no Windows support.

### Need 4: a delete reaches every copy
- **Quote:** "a 'deleted' file is not actually erased, and there is no supported way to fix it afterwards" ([Open WebUI #34007](https://github.com/open-webui/open-webui/issues/34007), 2026-11-10). A maintainer had called another report the "[fiftieth duplicate or so](https://github.com/open-webui/open-webui/issues/24431)" (2026-05-07).
- **Quote:** Mem0's `delete_all()` "silently deletes only the first 100 memories" ([#6627](https://github.com/mem0ai/mem0/issues/6627), 2026-07-28).
- **What they pay in work:** administrators wrote their own cleanup scripts. One [cleanup tool](https://github.com/Classic298/prune-open-webui) has 134 stars.
- **The important limit:** 23 of the 24 reports describe a fault in the **application**. It forgot a copy, hid an error or stopped early. I read 9 in full and judged the others by title.
  Only [AnythingLLM #7471](https://github.com/Mintplex-Labs/anything-llm/issues/7471) (2026-12-07) is about bytes that stay in the store's files. There, too, the app never called the cleanup function.
- **So our purge solves the last step of a problem whose first steps are elsewhere.** Open WebUI closed its issue on 2026-12-12, after a fix in its own code.

### Need 5: large stores with constant writes
- **Quote:** a search after one write takes "about 2.5 s with a warm OS cache and 6-30 s with a cold one", at about 320,000 rows ([MemPalace #2907](https://github.com/MemPalace/mempalace/issues/2907), 2026-11-30).
- **Other sizes:** [1.53 million](https://github.com/thedotmack/claude-mem/issues/6623), [1.15 million](https://github.com/MemPalace/mempalace/issues/2684), [735,000](https://github.com/thedotmack/claude-mem/issues/7074), [330,000](https://github.com/MemPalace/mempalace/issues/3010).
- **Why it fits us:** new rows go to a small table in memory, so one write should not reload everything. I did not measure this.
- **Against:** claude-mem's maintainer tested its SQLite scan with [735,000 records](https://github.com/thedotmack/claude-mem/issues/7074) at 600 to 630 MB of memory. Our older limit of "about 100,000 rows for SQLite" is therefore probably too low.
- **Against:** in #2907, a user's local patch cuts the search after a write to 15 to 19 ms at 100,000 rows.

## 3. Groups where I found little or no demand

| Group | What I found | Verdict |
|---|---|---|
| Privacy law | [32 authorities asked 764 organisations](https://www.edpb.europa.eu/news/edpb-identifies-challenges-hindering-the-full-implementation-of-the-right-to-erasure_en) about erasure (February 2026). Backups are a named problem. The report does not contain the words "embedding" or "vector" | A real duty. No buyer found |
| Forgetting in agents | [Bemula](https://arxiv.org/abs/2610.18052) (2026-10-13): no memory system passes more than 1.5% of forget requests. The causes are in the layer above the store | A research topic, not a store problem |
| Recovery of deleted vectors | [Ghost Vectors](https://arxiv.org/abs/2606.18497) (2026-06-16) recovers personal data from index files | Supports our purge. It is a paper, not a user |
| Health and law offices | No request in the trackers. These users rarely write on GitHub, so this proves little | Unknown |
| Mobile | sqlite-vec [Android support](https://github.com/asg017/sqlite-vec/issues/68): 8 votes, open since 2024 | Weak, and we have no mobile build |
| Robots and edge | Only vendor texts, such as [Qdrant Edge](https://qdrant.tech/edge/) | No user found |
| Tests of software with vector search | [One issue](https://github.com/ArcadeData/arcadedb-python/issues/131) in 2026 | No demand found |

## 4. What builders choose when they leave a store

- **claude-mem** left Chroma for vectors in its own SQLite file.
- **MemPalace** users offered backends on sqlite-vec, Turso and turbovec. The project itself built two exact scans on SQLite.
- **OpenClaw, basic-memory and mcp-memory-service** use sqlite-vec.
- **SQLite itself** now has [Vec1](https://sqlite.org/vec1/doc/trunk/doc/vec1.md), version 0.8 (page of 2026-10-01).
- **A warning from a similar project:** [turbovecdb](https://pypi.org/project/turbovecdb/) promises durable storage and safety with several processes. It had 22 downloads last month. Its [proposal to MemPalace](https://github.com/MemPalace/mempalace/issues/1669) has no answer since 2026-05-31.

## 5. Ranking, by demand only

| Rank | Direction | For | Against |
|---:|---|---|---|
| 1 | A store for local agent memory with several writers, tested through one host app (MemPalace) | 67 accounts, large stores, and a public plugin interface | SQLite closes the gap inside the host |
| 2 | Use our crash checker on stores that people already use, and give them the faults | The [zvec audit](https://github.com/alibaba/zvec/issues/789) got a maintainer's thanks within a day. Related fixes were merged in December, but I cannot show that the audit caused them | Nobody asked for a checker as a product |
| 3 | A store sold on true deletion | 24 accounts and a legal duty | 23 of 24 faults are in the application |
| 4 | A general local vector database | None found | SQLite, zvec, LanceDB |

**The honest option:** publish as a learning project and do something else. The evidence supports this option well. Rank 1 only earns one week, not a plan.

**The strongest argument against my recommendation:** the opening may already be closed.
- MemPalace has a safe SQLite backend today, with open speed fixes ([#2926](https://github.com/MemPalace/mempalace/pull/2926), [#3097](https://github.com/MemPalace/mempalace/pull/3097)).
- A maintainer is adding a plugin for [WormDB](https://github.com/MemPalace/mempalace/pull/3153), a database from the same person.
- Our rule "one process owns the folder" means that MemPalace would need our server. That is again an extra process.
- MemPalace is a risky host. Users dispute its [claims](https://github.com/MemPalace/mempalace/issues/27) (234 votes) and its [stars](https://github.com/MemPalace/mempalace/issues/705). It had 81,369 PyPI downloads last month, which include automated builds.

## 6. The cheapest test: one week, alone, no new vecwell code

1. **Days 1 and 2: try to kill the idea.** Run MemPalace with `sqlite_exact` and the open speed fixes. Use 300,000 generated rows, 4 writing processes and 100 random kills.
   Measure the damage, and the time of the first search after a write.
   **Stop if** there is no damage and that search takes less than 200 ms. The opening is then closed. I think this result is likely.
2. **Day 3: ask.** Write one short question by hand, with the measured numbers. Open WebUI's maintainer treats pasted AI text as spam, so other projects may do the same.
   Ask the 8 MemPalace accounts with large stores (#1963, #2619, #2684, #2907, #3010), and 2 with repeated damage (#1886, #1963): "Would you run a copy of your data on another local store? What must it do?"
3. **Days 4 to 7: wait, and publish v0.1** with its limits and the note that AI agents wrote the code.
4. **Go on only if** 3 of the 10 say yes and name a need that vecwell covers. The next step is then a plugin.
   The [interface](https://github.com/MemPalace/mempalace/blob/develop/mempalace/backends/base.py) requires 6 collection methods and one open method, and it has public tests. A plugin can ship as its own package, so no merge is needed.
5. **If fewer than 3 say yes,** stop the product work. Rank 2 is then the better use of the evenings, because its results help stores that people already have.

The limits of 200 ms and 3 of 10 are my judgement. Fix them before the test, not after it.

## 7. Not checked

- I asked no builder. Reddit, Discord and private use are missing.
- I ran none of these products. All speeds, sizes and faults are the reporters' own.
- The counts for needs 2 and 3 come from title patterns, so they contain some wrong matches. For need 1, I removed 11 of 85 MemPalace issues by title.
- GitHub shows developers. It hides offices, clinics and people who left without a word.
- I did not check whether vecwell passes MemPalace's tests. Its filter on document text (`$contains`) looks different from ours.
