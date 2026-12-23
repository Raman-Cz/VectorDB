# What comes after v0.1: one direction

Written on 2026-12-23. It is a proposal. The owner decides.
The facts come from two research reports: [demand](research/09-direction-demand.md) and [supply and fit](research/10-direction-supply.md).
Their authors worked at the same time and did not see each other's text.

## The proposal

**Freeze the engine at v0.1. Use its test methods on stores that people already use.**

Find one real fault at a time. Reproduce it, find its cause, explain it, and offer a fix.
The first tool is an erasure check: write marked rows into a store, delete them, clean up as the documents say, and search every file for the marks.

## Why this direction

1. **Nobody asked for another vector database.** Both reports looked for such a person and found none.
2. **The strongest pain goes to SQLite, not to a new store.** 67 GitHub accounts reported a damaged index in one agent memory tool (MemPalace, on Chroma).
   A similar tool, claude-mem, answered the same pain with its own SQLite file. SQLite also has its own vector extension since autumn 2026.
3. **Our special strength is the testing.** A simulated disk, planted bugs and independent reviews found faults in our own code that normal tests had passed.
4. **Findings get attention, tools do not.** One new crash tool has 0 stars, but Qdrant labelled its bug report "accepted" within 3 days.
5. **It fits the goal of the owner,** who wants to be good at reading code, debugging and proving. More features only add code that nobody has read.
   `src` has almost 20,000 lines. At 400 lines per hour, one careful reading takes about 49 hours.

## What we decided against

| Direction | Why not now | What would change our mind |
|---|---|---|
| More features for the engine | No user names one that is missing | 3 of 10 asked users say yes and name a need that we cover |
| Store for agent memory (plugin for MemPalace) | Its own SQLite backend may already be good enough | That backend loses data, or is slower than 200 ms after a write, in our test |
| Extension next to SQLite | The SQLite team builds vec1 itself | A named gap in vec1 that stays open |
| The crash checker as a product | It works only below our own `Fs` interface. Three similar tools appeared in December 2026 | An outside project wants it in its test run |
| Sync between devices, data larger than memory | 8 to 16 weeks, strong rivals | A user who needs exactly this |
| MCP server for coding agents | The leaders have 32,000 to 50,000 stars and release each month | Nothing that we know of |

## The first week

**Fix the limits before the test, not after it.**

1. Write the erasure check in Python, at most 150 lines. Read every line.
2. Run it on zvec, LanceDB and sqlite-vec from PyPI, with 1,000 rows and 10 marked rows.
3. Before the delete, the marks must be found. If they are not, the check itself is wrong.
4. Delete, clean up as documented, open again, and search all files after each step.
5. Take one surprise and find its cause in the source. Write it down in your own words.
6. Look for a duplicate in the tracker. Then send one short report by hand, and say that AI helped.

- **Go on** if a maintainer confirms the report within 14 days, and the owner can explain the cause without notes.
- **Stop** if all three stores behave as documented, or if nobody answers.

## The strongest argument against this proposal

Few people ask for true deletion: Qdrant's request has 13 votes since 2023. In 23 of 24 reports about deletes that did not reach every copy, the application was at fault, not the store.
Maintainers are also tired of reports that a machine wrote. So months of work can end without one merged fix.
The proposal stays first because a rejected report with a correct cause still teaches the owner something. As a way to get users, it is weak.

## The honest other option

Publish v0.1 as a learning project, write one article about one bug that the crash checker found, and do something else.
This is a good result. It is the first choice if the test of the first week fails, or if the owner wants the evenings for something else.

## What we did not check

- We asked no user. Reddit, Discord and private use are missing in both reports.
- We ran none of the other products for these reports.
- The numbers of weeks are estimates.
