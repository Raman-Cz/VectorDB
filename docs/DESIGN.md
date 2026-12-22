# vecwell: design

Status: **draft 1, before the review**. Written on 2026-12-22. Reasons are in `DECISIONS.md`.

**In one sentence:** one log holds the truth, sealed files hold the data, one manifest says which files count, and every index can be rebuilt.

## 1. Words

| Word | Meaning |
|---|---|
| **Row** | One stored item: an id, vectors, text and metadata |
| **Request** | One call that changes data. It is applied completely or not at all |
| **seq** | The number of a request. It only goes up, and it orders everything |
| **Log** | The file that receives each request first |
| **Group** | One or more requests written and synced together |
| **Memtable** | New rows in memory. The log is their safe copy |
| **Segment** | A sealed file set with rows. It never changes |
| **Tombstone** | A mark: "this row was deleted at seq N" |
| **Manifest** | The one small file that lists the live files |
| **Snapshot** | A fixed view for one search: a seq, a memtable list and a segment list |

## 2. Parts

```
 app (C++, Python)        other processes
        |                        |
        |                  HTTP server ---- dashboard
        |                        |
        +------ service (JSON commands) ----+
                       |
                    engine
      snapshot · planner · search · committer
        |          |          |          |
      store      index       text      filter
   (segments,   (kernels,   (BM25)   (values,
    manifest)    codes,               bitmaps)
        |        HNSW)
       wal
        |
       fs  <- the only code that touches disk, clock or random numbers
```

| Folder | Contents | May use |
|---|---|---|
| `src/base` | errors, bytes, CRC32C, memory budget, threads | nothing |
| `src/fs` | disk interface, real disk | base |
| `src/wal` | log writer and reader | fs |
| `src/store` | file container, segment files, manifest, tombstones | fs |
| `src/index` | distance kernels, 8-bit codes, HNSW | base |
| `src/text` | tokenizer, BM25 | base |
| `src/filter` | values, filter rules, field index, bitmaps | base |
| `src/engine` | database, collection, committer, memtable, planner, merge, recovery | all above |
| `src/service` | JSON commands shared by HTTP and C | engine |
| `src/server`, `src/cli`, `src/capi` | HTTP, command line, C interface | service |

`index`, `text` and `filter` never touch the disk. They turn data into bytes and back. `store` writes the bytes.

## 3. Data model

- A **database** is one folder. It holds many collections.
- A **collection** has a schema: named vector fields, text fields and indexed metadata fields.
- A **vector field** has a dimension (1 to 8192), a metric (`cosine`, `dot`, `l2`), a model name and graph settings.
- A row may lack a value for any field. This allows "add a field, then fill it".
- One vector field is the **default**. Switching the default is one atomic request.
- **Id:** a string of 1 to 512 bytes of valid UTF-8.
- **Metadata:** null, true or false, 64-bit integer, 64-bit float, string, list or object. At most 1 MiB per row.
- NaN and infinity are refused. For `cosine`, a zero vector is refused.

## 4. Writing

One thread, the **committer**, makes every change to the shared state. Heavy work runs on other threads and hands its result to the committer.
So a merge can never race with a delete.

1. The caller's thread checks the request: schema, sizes, numbers, duplicate ids (the last one wins). A bad request never reaches the log.
2. The request joins a queue.
3. The committer takes all waiting requests, up to 16 MiB, as one group.
4. A request that reads old data first (change metadata, delete by filter) starts a new group. It then sees every earlier write. It is logged as its result, never as its question.
5. The committer writes the group and syncs the log.
6. It applies the group to the memtable, in order, and publishes a new snapshot.
7. It answers the callers with `seq`, the durability level and the true counts.

**Levels.** `disk`: answered after the sync. `os`: answered after the write; the log is synced within 1 second. `os` survives a killed process, not a power cut.

**Failure.** If a write or sync of the log fails, the callers get `unknown`: the write may or may not appear after a reopen.
The database then refuses all changes until it is reopened. Reads continue.

## 5. Log format

File name: `<number>.wal`. Numbers are never reused. All integers are little-endian.

**File header (4096 bytes):** magic, format version, reader flags, writer flags, database id, file number, epoch, CRC32C.

**Group**, always starting on a 4096-byte boundary and padded with zeros:

| Field | Size | Meaning |
|---|---|---|
| magic | 4 | marks a group |
| crc | 4 | CRC32C of everything after this field, without padding |
| length | 4 | payload bytes, at most 64 MiB |
| count | 4 | requests in the group. 0 means a seal |
| epoch | 8 | goes up by one at each open |
| group | 8 | group number in this database |
| first_seq | 8 | seq of the first request |
| durable_group | 8 | highest group whose sync had returned before this write |
| payload | length | the requests |

- A group never shares a 4096-byte block with an earlier group. A torn write cannot damage confirmed data.
- **Seal:** after 200 ms without writes, the committer writes one empty group. It records that the last real group is safe.

**Reading the log at open**

1. Read groups in order. Check magic, length, CRC, epoch and group number.
2. If a read returns an error, refuse to open.
3. At the first bad group `B`, search the later 4096-byte blocks and later files for valid groups of the same epoch.
4. If one has `durable_group >= B`, confirmed data is damaged. Refuse to open and change nothing.
5. Otherwise it is a torn tail. Drop everything from `B` and report the position and size.
6. Never write to an old log file again.

## 6. Files

All files sit in one flat folder, so one folder sync covers them.

```
LOCK                 held by the one process that owns the folder
MANIFEST             the list of live files
00000012.wal         log
00000034.seg         rows of one segment
00000035.graph       graph of one vector field in one segment
00000036.dead        tombstones of one segment
```

**Container** for all files except the log:
- a 4096-byte header with magic, kind, format version, reader and writer flags, database id, file number, key id (0 now, for encryption later) and CRC32C;
- sections that start on 64-byte boundaries;
- a footer that lists each section: type, offset, length, and one CRC32C for each 64 KiB;
- a tail with the footer's position, length and CRC32C.

Every byte that we read is checked. An unknown reader flag means "refuse to open".

**Segment sections:** ids, metadata, text, one vector section and one presence bitmap for each vector field, the keyword index, the metadata field index.

**Manifest:** database id, generation, epoch, next file number, last seq in the files, all schemas, all segments with their files, and the purge history.

**Publishing a manifest**
1. Write and sync every new file. Sync the folder.
2. Make sure the log is synced up to the highest seq whose effect is in the new files. *Without this, a merge could drop an old row because of a newer write that a power cut then removes.*
3. Write `MANIFEST.tmp`. Sync it. Rename it to `MANIFEST`. Sync the folder.
4. Only now delete the files that the manifest no longer lists.
5. Sync the folder. Only now report them as gone.

If a step fails, delete nothing and stop writing.

## 7. Opening

1. Take the lock. If another process holds it, fail at once and name the server option.
2. Read the manifest and check it. If it is damaged, refuse to open and delete nothing.
3. Check that every listed file exists, belongs to this database and has a valid header and footer.
4. Read the log after the manifest's last seq (section 5) and apply it.
5. Write the recovered rows to new files. Start a new log file with a new epoch. Publish a new manifest.
6. Delete files with our own name patterns that the manifest does not list.
7. Serve requests.

Step 5 also covers a log that was visible only in the OS cache after a failed sync: what we read is written again and synced.

## 8. Memtable, flush and merge

- **Memtable:** rows, an id table, and a keyword index. A read-write lock protects it. Searches share the lock.
- **Visibility:** a row is visible to a snapshot at seq `S` when `row.seq <= S < row.deleted_seq`.
- **Replacing a row** is a delete and an insert with the same seq.
- **Finding a row by id:** look in the memtables, then in each segment's own id table. There is no global id table, so a merge has nothing to update.
- **Flush:** at 64 MiB or on request. The committer seals the memtable and starts a new log file. A worker writes one segment per changed collection and new tombstone files with `deleted_seq <= last seq`. The committer publishes them.
- **Merge:** a worker joins segments of similar size, without the rows that were deleted at its start. The committer then copies the deletes that arrived in the meantime to the new segment, and publishes it.
- **Merge rules:** 8 segments of a similar size, or 20% deleted rows, or a tombstone older than the purge age (24 hours by default).
- **Graphs:** built for segments with 20,000 rows or more. Smaller ones are scanned.

## 9. Searching

1. Take a snapshot.
2. For each segment and memtable, turn the filter into a bitmap. The number of matches is then exact.
3. Choose the cheaper method for each segment: scan the matches, scan everything and skip, or walk the graph.
4. A graph search walks with 8-bit codes, collects candidates, and ranks them again with full vectors. Unreachable rows (D17) are always added.
5. If a graph search finds fewer than `min(k, matches)` rows, scan that segment exactly.
6. Join the results of all segments.

**Filtered graph search** keeps two lists: one to walk through all rows, one for the rows that match.

**Response**

| Field | Meaning |
|---|---|
| `results` | id, score and the fields that the caller asked for. A higher score is always better |
| `returned`, `expected` | `expected` is `min(k, matching rows)` |
| `complete` | false if fewer rows came back or a time limit stopped the search |
| `method` | `exact`, `graph` or `mixed` |
| `seq` | the snapshot number |

`complete: true` means "enough rows". It does not mean that a graph search found the true best rows. The quality check covers that.

**Keyword search:** BM25 with `k1 = 1.2`, `b = 0.75`. Words are split at non-letters and lowered. Chinese, Japanese and Korean text is split into pairs of characters.
Word statistics come from all segments and the memtable, so a row's score does not depend on its segment.

**Hybrid search:** run both, then join the two rankings with reciprocal rank fusion (each row scores `1 / (60 + rank)` in each list).

## 10. Filters

| Rule | Behaviour |
|---|---|
| Operators | `eq`, `ne`, `in`, `lt`, `lte`, `gt`, `gte`, `exists`, `contains`, `and`, `or`, `not` |
| Missing field | matches only `not exists` and `ne` |
| Different types | never equal, never ordered |
| Integer and float | compared by exact value. `2^53 + 1` is not equal to `2^53` |
| Lists | `contains` checks the items. `eq` compares the whole list |

Indexed fields use the field index. Other fields are read row by row. Both must give the same answer, and a test compares them.

## 11. Purge

1. Flush.
2. Rewrite every segment that holds a deleted row.
3. Publish the manifest, delete the old files and old logs, sync the folder.
4. Wait until no running search uses the old files.
5. Report: the seq covered, the files removed and the time.

The report says "no file in this folder holds these rows". It says nothing about backups, OS snapshots, swap or SSD cells.

## 12. Live quality check

- About 1% of searches are copied with their snapshot. The copy never blocks a search; if the queue is full, it is dropped and counted.
- A background thread runs the exact search on the same snapshot, within a fixed budget of CPU time per minute.
- The report gives mean recall, a 95% range, the lowest 5% and the sample size, for filtered and unfiltered searches apart.
- Below 100 samples it says "not enough data".
- Queries stay in memory. They are never written to disk. A purge drops the waiting samples.

## 13. Interfaces

**HTTP** (JSON, version prefix `/v1`)

| Call | Path |
|---|---|
| Create, list, show, drop a collection | `POST/GET/DELETE /v1/collections[/{name}]` |
| Add or replace rows | `POST /v1/collections/{name}/rows` |
| Read, change metadata, delete rows | `POST .../rows/get`, `.../rows/update`, `.../rows/delete` |
| Search (vector, text or both) | `POST .../search` |
| Quality and stats | `GET .../quality`, `GET /v1/stats` |
| Flush, merge, purge, backup, check | `POST /v1/admin/{action}` |

**C interface:** open, close, one `call(method, json)`, and two direct calls that take float arrays for insert and search.
**Python:** one package with the same calls for a folder (`vecwell.open("./data")`) and for a server (`vecwell.connect("http://...")`).
**Command line:** `serve`, `check`, `salvage`, `backup`, `export`, `import`, `purge`.

## 14. Limits of v0.1

- One machine, one owning process. No replication, no users or roles, no encryption.
- Vectors and graphs are in memory. The full vectors can stay on disk as an option, if time allows.
- One memory budget covers memtables, segments and merges. Above it, writes get a clear error.
- macOS ARM64 is tested tonight. Linux x86-64 and ARM64 build files exist, but nothing has run on them. Windows is not supported.
- We cannot test a real power cut. We test a simulated one.

## 15. Tests

| Level | What it does |
|---|---|
| Unit | Each part alone, with edge cases and known test values |
| Model | Random requests against the engine and a simple in-memory copy. Every answer must agree |
| Simulated disk | Crash before, during and after each disk operation, and again during recovery. Torn writes, lost names, sync errors, full disk, bit flips |
| Real process | Hundreds of `kill -9` runs with several writers |
| Concurrency | Many threads change the same few rows. Each row must then be found by its own vector. Runs under a race detector |
| Quality | Recall against an exact scan for each metric and size, and against hnswlib |
| Purge | Insert marked bytes, purge, then search every file for them |
| Fuzz | Random bytes into the log reader, file reader, JSON commands and filters |
| Planted bugs | Each known bug is switched on alone. At least one test must fail |
| Counters | Each fault type and recovery branch must have run at least once |

**After every crash, the checker requires:** all confirmed writes are present; the state equals the first `k` requests for one `k`; no deleted row returns; a second recovery changes nothing; every listed file is valid; every live row is found by an exact search; the database accepts new writes.

**A pure crash must never cause a refusal to open.** Bit flips may cause one, but never a wrong answer.

## 16. Build order

| Stage | Work | Done when |
|---|---|---|
| 0 | Build files, `base`, `fs`, simulated disk, shared types | tests pass under the memory checker |
| 1 | In parallel: log; files and manifest; index; text and filters | each part passes its own tests and a separate review |
| 2 | Engine: committer, memtable, flush, recovery, merge, search | model tests and crash tests pass |
| 3 | In parallel: service, server and command line; C and Python; dashboard and docs; planted bugs and fuzzing | the end-to-end tests pass |
| 4 | Independent reviews, fixes, race detector, long random runs | no open serious finding |
| 5 | Benchmarks, and the same crash tests on Qdrant and Chroma | raw results are saved |
| 6 | Research the next direction, morning report | the owner can read it in 10 minutes |

If time runs out, stage 3 items are cut first. Stages 1, 2 and 4 are not cut.
