# Decisions: what we chose, and why not the opposite

Status: **draft 1, before the review**. Written on 2026-12-22. Evidence is in `docs/research/`.

Each entry has four parts: the choice, the reason, the rejected option with its cost, and what would change our mind.

## Product

### D1. A local store for text and vectors, for one machine
- **Choice:** a library that runs inside an app, plus a small server on top of the same library.
- **Why:** claude-mem left Chroma because of its separate process. Other users need several processes on one store. The two forms cover both.
- **Rejected: server only, like Qdrant.** It repeats the sidecar problem. **Rejected: library only, like zvec.** Several workers then cannot share a store.
- **Rejected: a cluster.** It multiplies the failure cases, and Qdrant, Milvus and Weaviate already do it.
- **Change our mind if:** builders tell us they use only one of the two forms.

### D2. The headline is "one store, hybrid search, real deletes, honest answers"
- **Why:** report 08 found demand for these. It found 0 votes for durability and recall.
- **Rejected: "proves it never loses data".** It brings trust but not users. "Proves" also recalls ParticleDB, where Jepsen found 96 issues.
- **Rule:** we never write "proven", "verified" or "never loses data". We write what a test checked, and how often.

### D3. Our own file format, not a SQLite extension
- **Why:** real deletes, group commit, and one log for all indexes need control of the files.
- **Rejected: a SQLite extension.** This is the strongest rejected option. It gives reach (sqlite-vec has about 8 million monthly PyPI downloads) and tested storage.
  Its cost: graph data in database pages is slow to read, and we would depend on SQLite's sync defaults.
- **Change our mind if:** the five-author test says "I will not add a second file next to SQLite".

### D4. Working name `vecwell`, licence Apache-2.0
- **Name:** free on PyPI, npm, crates.io and GitHub on 2026-12-22. Trademarks and domains were not checked. The owner makes the final choice before anything is published.
- **Licence:** 49 of the 100 top vector database repositories use Apache-2.0. It adds a patent grant that MIT lacks.
- **Rejected: AGPL or a custom licence.** sqlite-vector lost users over its licence and later moved to Apache-2.0.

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
- **Why:** a scan of 10,000 rows of 768 numbers takes 0.4 ms here. A sealed segment never changes, so its graph needs no locks after the build, no slot reuse and no repair after deletes.
- **Rejected: one live graph that changes in place** (hnswlib, Weaviate, and report 06's advice). It keeps one graph per collection, so searches are cheaper.
  Its cost: concurrent updates, unreachable rows after many deletes, and a graph log of its own.
- **Cost:** a search visits several segments, and merges rebuild graphs.
- **Change our mind if:** a measured search over many segments is more than 2 times slower than one graph.

### D10. Sync before confirming, by default
- **Choice:** `disk` is the default. `os` is a named faster level. Every write response says which level it reached.
- **Why:** six products confirm first and sync later. Users learn this only after a power cut.
- **Rejected: a fast default.** It wins benchmarks. Changing a default from fast to safe later looks like a slowdown.
- **Cost:** about 350 waiting writes per second for one client on this Mac. Batches and shared syncs reduce it.

### D11. After a failed sync, the database stops writing
- **Why:** a second sync can report success after the data was dropped (USENIX ATC '20).
- **Rejected: retry.** LevelDB and SQLite do a hidden retry on macOS.
- **Rule:** at reopen, the recovered state is written to new files and synced before any request is served.

### D12. Refuse to open when confirmed data is damaged
- **Why:** SQLite, RocksDB and PostgreSQL stop at the damage and open with writes missing.
- **Rejected: open with what is readable.** It is friendlier, but the loss is silent.
- **Cost:** a refusal feels like total loss, so a `salvage` command ships in the same version.
- **Limit:** damage in the last group of a busy log cannot be told from a torn write.

### D13. No `mmap`
- **Why:** the OS can write or fail at any time, errors arrive as signals, and a simulated disk cannot replace it.
- **Rejected: `mmap` for sealed files.** It gives fast starts and shared memory between processes. This is a real loss for D1.
- **Change our mind if:** start time or memory is the top complaint. Sealed files make it possible to add later.

## Search

### D14. Walk the graph with 8-bit codes, then rank again with full vectors
- **Why:** codes are 4 times smaller, and our scan was about 3 times faster. The full vectors on disk stay the truth.
- **Rejected for now: RaBitQ and TurboQuant.** They are smaller, but their published claims are disputed. The code sits behind one interface, so they can be added.

### D15. The planner compares costs, not a fixed count
- **Why:** a fixed limit of 40,000 matches costs 4 to 13 ms here, depending on the vector size.
- **Rejected: a constant from a paper or another product.** It is tuned for another machine.

### D16. Every answer says if it is complete
- **Choice:** each response has `returned`, `expected`, `complete` and the method used.
- **Why:** pgvector, Milvus Lite and S3 Vectors can return too few rows without a warning.
- **Rejected: put this in a debug call.** Adding a response field later changes the API.

### D17. Rows that the graph cannot reach are scanned exactly
- **Why:** HNSW does not guarantee that each row can be reached. After each build we walk the graph and list the rows we did not meet.
- **Rejected: repair links only.** Repair can fail. A list that is always scanned cannot miss.
- **Limit:** "reachable" does not mean "found by every query". The live quality check covers that part.

### D18. Raw inner product uses a transformed graph
- **Why:** zvec #975 and Milvus #51821 show very low recall with inner product. A sealed segment knows its largest vector, so we can add one number to each vector and turn the problem into a distance.
- **Rejected: run HNSW on raw inner product.** That is the failing design.

### D19. Several named vector fields per collection, from the first version
- **Why:** a new embedding model then means "add a field, fill it, switch the default, drop the old one".
- **Rejected: one vector per row.** It is simpler, but a later change breaks the file format.

## Deletes

### D20. Two states: deleted and purged
- **Deleted:** the row never appears again, also after a crash. True when the call returns.
- **Purged:** no file in the data folder holds its bytes. True after a purge, which runs by age and by share, or on request.
- **Rejected: zero the bytes in place.** A crash in the middle damages live data, and SSDs keep old cells.
- **Limit:** backups, OS snapshots, swap and SSD cells are outside our control, and we say so.

## Access

### D21. One process owns the folder. Others use the local server
- **Why:** it is the smallest correct answer to "several processes". A second process gets an immediate error that names the server option.
- **Rejected for v0.1: other processes read the files directly.** SQLite does this well. Without `mmap`, each reader needs its own copy in memory.
- **The format leaves room for it.** Each log group records what was already safe.

### D22. IDs are strings
- **Why:** one type avoids the question of whether `1` and `"1"` are the same row.
- **Rejected: numbers and strings.** It is more convenient, and it doubles the edge cases.

### D23. The server listens on this machine only, by default
- **Choice:** it binds to `127.0.0.1` and checks the `Host` header. Any other address requires an API key.
- **Why:** a web page can reach a local server through DNS rebinding (a trick that points a web address at your own machine).

## Process

### D24. Tests are checked too
- **Choice:** we plant known bugs in the code, one at a time. A test must fail for each one.
- **Why:** on rqlite, a green durability test proved nothing, because its disk faults were off.

### D25. We publish results that make us look bad
- **Choice:** benchmark scripts, raw output, and a "when to use something else" page ship with the code. The label is `v0.1 alpha`, and the README says that AI wrote most of the code.
