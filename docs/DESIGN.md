# vecwell: design

Status: **final for v0.1**. Written on 2026-12-22 and 23, after three reviews and one repeated storage review (`docs/reviews/`). A change now needs an entry in `DECISIONS.md`. Reasons are in `DECISIONS.md`. The calls are in `API.md`.

**In one sentence:** one log holds the truth, sealed files hold the data, one manifest says which files count, and every index can be rebuilt.

**Goal:** v0.1 is a learning and testing project. We have not yet asked users. It must be correct first, easy to try second, and fast third.

## 1. Words

| Word | Meaning |
|---|---|
| **Row** | One stored item: an id, vectors, text and metadata |
| **Request** | One call that changes data. It is applied completely or not at all |
| **seq** | The number of a request. It only goes up, and it orders everything |
| **Log** | The files that receive each request first |
| **Group** | One or more requests written and synced together |
| **Memtable** | New rows in memory. The log is their safe copy |
| **Segment** | A sealed file with rows. It never changes |
| **Mark** | "This row was deleted at seq N" |
| **Manifest** | The one small file that lists the live files and all marks |
| **`flushed_seq`** | Every request up to this seq is completely in the sealed files |
| **Snapshot** | A fixed view for one search: a seq, a memtable list and a segment list |
| **Sync** | macOS: `F_FULLFSYNC`. Linux: `fdatasync` for logs, `fsync` for other files and folders. No fallback after an error |
| **Orphan** | A file with our name pattern that the manifest does not list |

## 2. Parts

| Folder | Contents | May use |
|---|---|---|
| `src/base` | errors, bytes, CRC32C, hashing, memory budget, thread pool, planted bugs | nothing |
| `src/fs` | disk, clock and random number interface, real disk, simulated disk | base |
| `src/wal` | log writer and reader | base, fs |
| `src/store` | file container, segment files, manifest | base, fs |
| `src/index` | distance kernels, 8-bit codes, scan, graph | base |
| `src/filter` | values, filter rules, field index, bitmaps | base |
| `src/text` | tokenizer, keyword index | base |
| `src/engine` | database, committer, memtable, planner, flush, merge, purge, recovery | all above |
| `src/service` | JSON commands shared by HTTP, C and the command line | engine |
| `src/server`, `src/cli`, `src/capi` | edges | service |

`index`, `text` and `filter` never touch the disk. They turn data into bytes and back. `store` writes the bytes.
The public interfaces are HTTP, C, Python and the command line. C++ headers are private in v0.1.

## 3. Data model

- A **database** is one folder. It holds many collections. A **collection** has a schema (see `API.md` section 2) and a number that is never reused.
- Each **field** also has a number that is never reused inside its collection. Files and segments use the numbers, not the names. A new field with an old name can then never show old data.
- A **vector field** has a dimension, a metric, a model name and its own graph. A row may lack a value for any field.
- Numbers must be finite. For `cosine`, lengths are computed in 64-bit, and a vector with length zero is refused.
  For `dot` and `l2`, a vector with a length above `1e18` is refused. The same rules hold for queries.
- For `cosine`, the engine stores the unit vector.

## 4. Writing

One thread, the **committer**, makes every change to the shared state. Workers do heavy work and hand the result to the committer. Merges and deletes are therefore applied one after the other.

1. The caller's thread checks the request and splits text into words. A bad request never reaches the log.
2. The request joins a queue. The queue has a size limit in bytes.
3. The committer takes waiting requests, up to 16 MiB, as one group. A single larger request (up to 64 MiB) is its own group.
4. For each request, it checks again against the schema **after all earlier requests of the group**. A schema version number makes this cheap.
5. A request that reads old data (`set`, delete by filter) is evaluated by the committer itself, with no other change between the read and the log write.
   If it could touch a row that the current group changes, it starts a new group. A delete by filter always starts a new group.
6. It is logged as its result: complete new rows, or a list of ids. If the result is above 64 MiB, the request is refused before the log.
7. The committer reserves memory. If the budget is full, the request is refused before the log.
8. It writes the group and syncs the log, if any request in the group asks for `disk`.
9. It applies the group to the memtable in order. Then it publishes one new snapshot in one atomic step: seq, memtable list and segment list together.
10. It answers the callers with `seq`, the level that was reached and the true counts.

**Levels.** `disk`: answered after the sync. `os`: answered after the write; the committer syncs within 1 second. `os` survives a killed process, not a power cut.

**Failure.** If a write or sync of the log fails, the callers get `outcome_unknown`. **After a failed write of the log, or a failed sync of any file or folder of the database, the engine is read-only until it is reopened:** it accepts no write, publishes nothing, deletes nothing and calls no further sync. This includes flush, merge and purge. Reads continue.
*A group that was written in part would hide every later group at the next open, so the engine must not go on after it.*

**Full disk**
- Before each group, the committer checks the free space. Below 256 MiB plus the group, it refuses the request before the log. Deletes need only 32 MiB plus the group. A full disk then rarely reaches the log.
- A worker's new file: the worker deletes the file, and the engine continues. While the last flush failed this way, writes get `resource_exhausted`, and the engine tries the flush again at most once per second.
- A new log or `MANIFEST.tmp`: the committer deletes the file and changes nothing in memory. The old snapshot, `flushed_seq` and marks stay. If no new log can be created, the memtable is not sealed.
- A file that cannot be created, for example because the process has too many open files, is treated like a full disk: nothing was written. The engine deletes the name, goes on and tries again later. If the disk does not confirm that the name is gone, the error counts as a failed write.
- A full disk can also refuse to delete a file. A left-over `MANIFEST.tmp` or data file does no harm: the committer keeps a list and tries again later. A left-over new log could later hide confirmed groups, so then the engine becomes read-only.
- A sync that reports "disk full" is a failed sync, not a full disk.
- A drop may use the space that is kept for deletes. Creating or changing a collection may not.

**What does not make the engine read-only:** a failed read, list or question for free space (the call answers `io_error`), a failed remove (it is tried again), and any failure in the target folder of a backup.
**In manual mode** nobody runs a flush for a waiting writer. Where a put or a set would have to wait, it answers `resource_exhausted`.

## 5. Log

File name: `<number>.wal`. Integers are little-endian.

**File header, 4096 bytes:** magic, format version, reader flags, writer flags, database id, file number, epoch, **first group number**, the 16 secret bytes, CRC32C.

**Group**, always starting on a 4096-byte boundary and padded with zeros:

| Field | Bytes | Meaning |
|---|---|---|
| magic | 4 | marks a group |
| crc | 4 | CRC32C of everything after this field, without padding. It finds damage |
| length | 4 | payload bytes, at most 64 MiB plus the request headers |
| count | 4 | requests in the group. 0 means a seal |
| epoch | 8 | goes up at each open, by a random step |
| group | 8 | group number. It goes up by one, across files |
| first_seq | 8 | seq of the first request |
| durable_group | 8 | the highest group `G` for which every group up to `G` was fully written before a successful sync **started** |
| time | 8 | wall clock, for the age of deletes |
| proof | 8 | SipHash of the bytes 8 to 55, the file number and the position of the group in the file. The key is the database's 16 secret bytes |
| payload | length | the requests |

- A group never shares a block with an earlier group. A torn write then cannot damage confirmed data, if the drive leaves other 4096-byte blocks alone.
- The secret bytes are in the manifest, and a copy is in the header of every log file. No client ever sees them. Without them, stored data could look like a group. A client could guess the 64 bits of one proof with a chance of 1 in 2^64.
- The file number and the position are part of the proof but are not stored. A copy of a group in any other place is then never valid, for example inside a row that holds a copy of a log file.
- **Seal:** after 200 ms without writes, and at close: sync the log, write one empty group with the new `durable_group`, sync again. A close also seals a log without any group. So the newest log of a closed database always ends with a seal.
- **Close:** after its seal, a close publishes the manifest once more, and `durable_group` is then the number of this seal. If the log loses its end later, the manifest proves it (rule 5 below). If this publish fails, the close gives the error, but every write is safe. A backup does the same in its copy. All other publishes never name a seal, only the group before it. So an open can tell a close from a pause.

**Rotation** (start of a new file)
1. If the old file has groups that are not synced, sync it. The log module refuses to start a new file before that, because the header of the new file proves it.
2. Create the new file. An existing name is an error. Write the header. Sync the file. Sync the folder.
3. Only now may a group go into the new file.

**Reading at open.** The manifest names the oldest live log and its first group number.
1. If the manifest names no log, there is nothing to read. Ignore logs with a lower number. Refuse to open if the oldest live log is missing.
   A log has at most 16 GiB. Refuse a longer one before reading it.
2. A file with a bad header is ignored if it has at most 4096 bytes. Refuse if it is longer, or if it is the oldest live log.
   A complete header with another file number, another database id or other secret bytes is a bad header. A header with an unknown version or reader flag is always refused.
   *Groups enter a file only after its header was synced. So a crash can leave a bad header only in a file that never held a group. After a power cut, such a file can also show old bytes of a removed log. A power cut can even lose a name, and the next open then uses the same number again. So a header of at most 4096 bytes with a group number that is too low is ignored too.*
3. Read groups in order. Check magic, length, CRC, epoch and group number. The epoch of a group must equal the epoch in the header **of its own file**. The epoch in the manifest is not used here.
4. If a read returns an error, refuse to open. Also refuse if a file above 4096 bytes starts with a group number that was used before, if a valid group has a number that is too high for its place, or if bytes follow the last group of a file that the next file proves to be complete.
5. At the first bad group `B`, look at all later blocks of this file and at all later files.
   Each of these proves that `B` was safe:
   - a valid group with `durable_group >= B`;
   - a valid file header **with the same epoch as the file of `B`** and a first group number `> B`;
   - the `durable_group` of the manifest, if it is `>= B`. This also holds if the logs simply end before it.

   Then confirmed data is damaged: refuse to open and change nothing.
   *A header with a newer epoch proves nothing. An open that did not finish has written it.*
6. Otherwise it is a torn end. Drop `B` and everything after it. Report the file, the position and the size.
7. Never write to an old log file again.

**Limit:** damage in groups that no later group, seal, header or manifest proves is dropped like a torn end.
- After a close, the manifest proves every group. So an open refuses each damaged, shorter or missing log, except for damage in the unused bytes behind a group.
- If the last run did not end with a close, and one block is damaged, the groups behind it are still there and prove it. With `disk` writes, only the last group has no proof.
- If the last run did not end with a close, and the log has lost **everything** from some place on, nothing proves it. The file was cut or deleted, for example in an incomplete copy, or it has only zeros there. Then every request since the last published manifest can vanish, up to 256 MiB of log and not only the last group, also a confirmed one, and a deleted row can return. The open works, because a crash looks the same. Its report says `clean_end: false`, and the check of a closed folder gives a note with the last seq that it found (section 12). It is no fault: a killed process leaves the same files.

**Why the step of the epoch is random (1 to 1,048,576).** A backup has the same secret and the same file numbers. If somebody deletes the original and opens the backup on the same disk, both reach the same epochs with steps of 1. After a power cut, a new log could then show old groups of the original that look valid.

## 6. Files

All files sit in one flat folder, so one folder sync covers them. The folder has mode 0700 and the files 0600. An existing folder is refused if another user owns it or can write to it.

```
LOCK                 never deleted
MANIFEST             the list of live files and marks
00000012.wal         log
00000034.seg         rows of one segment
00000035.graph       graph of one vector field in one segment
```

- Files are created with "must be new" and "do not follow links". `MANIFEST.tmp` is the only name that is used again: the old file is removed first, and then a new one is created. The old file is never emptied in place, because it could be a second name of `MANIFEST`.
- **File numbers are never reused.** The next number is one above the highest number in the manifest **and** in the folder.

**A folder that moves.** A user can move the folder of an open database and put a restored copy in its place. Open files stay the same then, but every name leads into the other folder. The next `MANIFEST` would destroy the copy. So the engine asks whether `LOCK` at its path is still the file that it holds (same device and file number). It asks before each group of writes, before it creates, renames or removes a file, before each folder sync, and before it opens a file to read a text. If the answer is no, the engine is read-only and changes no name any more, also not at the close. Reads go on, but a text of a segment gives an error. One question takes about 1 microsecond.

**Container** for segments, graphs and the manifest:
- a 4096-byte header: magic, kind, format version, reader and writer flags, database id, file number, key id (0 now) and CRC32C;
- sections that start on 64-byte boundaries;
- a footer that lists each section (type, name, offset, length) and one CRC32C for each 64 KiB of the file body;
- a tail of fixed size: footer position, footer length, footer CRC32C, magic.

A file is synced once, after its tail. The manifest names it only after that. A file that no manifest names can have a valid tail and a torn body, and the checksums then find it.
A container has at most 16 GiB, and `MANIFEST` at most 64 MiB. The reader refuses more before it takes any memory.

Every byte is checked before use. **After the checksum passes, every offset, length, count and row number is still checked against its limit.** An unknown reader flag means "refuse to open".

**Segment:** row count, ids, metadata, text, one vector section and one presence bitmap for each vector field, 8-bit codes, the keyword index, the field index.
A segment holds at most one version of an id. The id table is not stored. It is built in memory when the file is opened (D28).

**Manifest**
- database id, secret bytes, format version, generation, epoch, next file number;
- `flushed_seq`, and all schemas and the next collection number **as they were at `flushed_seq`**;
- `durable_group`: the highest group that was synced when this manifest was written;
- the oldest live log and its first group number;
- for each segment: collection, file, row count, graph files, **the row numbers of all marks**, and the time of the oldest mark;
- purge state: started up to seq, complete up to seq.

Marks have no files of their own. They cost at most one bit for each row. A merge and a flush can then never publish different sets of marks.

**Publishing.** Only the committer publishes.
1. The worker has written and synced every new file.
2. The committer copies each mark that arrived meanwhile to the new segment: from the sealed memtable at a flush, from the old segments at a merge.
3. It syncs the folder.
4. If any log group is not synced, it syncs the log. Then it builds the manifest with **every mark known now**. *Without the sync, a merge could drop an old row because of a newer write that a power cut then removes. Looking at the marks is not enough, because a merge removes a row together with its mark.*
5. It writes `MANIFEST.tmp`, syncs it, renames it to `MANIFEST` and syncs the folder.
6. It installs the new snapshot. Only now does it delete files that the manifest no longer lists. A segment that a search, a job or a backup still uses keeps its file until that use ends (D33).
7. It syncs the folder. Only now may it report them as gone.

Only a flush or a recovery changes `flushed_seq`.

**Discarded work.** The committer discards a result, or a part of it, if a source segment is gone. It then deletes the new files of that part. *Otherwise a purge would wait forever for a file that nobody owns.*

## 7. Opening

**No manifest and no data file:** create the folder if it does not exist, take the lock, **sync the parent folder**, publish an empty manifest before any other file, then continue as below. It does not matter who created the folder.
If that sync of the parent folder fails, remove `LOCK` and the new folder again, and report the error. *A second sync would report success although the name is not safe. A power cut could then take the whole database.*
**No manifest, but data files exist:** refuse and delete nothing.

1. Take the lock (section 13).
2. Read the manifest and check it. If it is damaged, refuse and delete nothing.
3. Check that every listed file exists, belongs to this database, and has a valid header and footer.
4. Read the log (section 5) and apply it in memory. Nothing has been written so far: every reason to refuse comes before the first write.
   The report says `clean_end: true` if the manifest names the last group of the log and this group is a seal, or if there was no log yet. Then no request is missing. In every other case, the open cannot know it.
5. Write the manifest that was just read once more, with a new epoch, generation and next file number. Add nothing else, and no marks from the log. *The one that was read may exist only in the OS cache.* Then delete orphans, except logs.
6. Write the complete recovered state to new files: rows and schemas, with all marks in the manifest.
7. Start a new log file. Publish a manifest with the new `flushed_seq` and the new oldest live log.
8. Delete the old logs. Sync the folder.
9. Serve requests.

Files with our patterns are digits plus `.wal`, `.seg` or `.graph`. Other files are never touched.
A graph file that is damaged or missing is not a reason to refuse. The segment is scanned, the graph is rebuilt, and the stats say so.

## 8. Memtable, flush, merge

**Memtable.** Rows live in fixed blocks that never move. The committer adds rows and then raises an atomic count. `deleted_seq` is atomic. A vector scan needs no lock.
The id table and the keyword lists have one lock. A search takes it at most once, and never while it scans vectors.

- **Visible** to a snapshot at seq `S`: `row.seq <= S < row.deleted_seq`.
- **Replacing a row** is a delete and an insert with the same seq. The new row stores the position of the older version, so a read at an older snapshot finds it.
- **Finding a row by id:** the memtables, newest first, then each segment's own id table. There is no global table, so a merge has nothing to update.

**Flush**, when the memtable reaches 64 MiB, or the log reaches 256 MiB, or the log holds a delete or a drop older than the purge age, or on request:
1. The committer seals the memtable at seq `L`, keeps a copy of the schemas, and rotates the log.
2. A worker writes one segment for each changed collection, with the rows visible at `L`. No graph is built here.
3. The committer publishes with `flushed_seq = L`. It leaves out all segments of collections that did not exist at `L`, so a dropped collection leaves the folder at the next flush.

One flush runs at a time, in order. At most 2 sealed memtables wait. If the current memtable is full too, puts and sets wait. Deletes and drops go on: they pass the puts that wait, in their own order, also in front of a full queue. Requests that run at the same time have no promised order, so this breaks no promise.

**Merge.** A worker joins segments without the rows that were marked at its start.
- Level = `floor(log8(bytes / 32 MiB))`, at least 0. Eight segments of one level are merged.
- A segment is also rewritten at 20% marked rows, when its oldest mark reaches the purge age (**7 days** by default), or when it holds a dropped field.
- Largest segment: 1 GiB, 1,000,000 rows, or one fifth of the memory budget, whichever is smallest. Larger merges do not happen. The same limit in bytes counts for the memory that the merge needs.
- Merges, graph builds and purges share one queue, one job at a time. Flushes have their own worker.

**Memory budget.** One budget covers memtables, segments, graphs, merges and flushes. It keeps space for one merge of the largest size, and for deletes, before it accepts other writes. An open refuses a budget below 64 KiB, and a size of 0 for the memtable, the log or the segment.
- **A new segment is written one part at a time.** The writer asks for a text, a vector field or an index when it needs it. So a build holds one vector field and one text at most, and not the whole segment.
- **Before a merge starts, it reserves the memory for the new segment and for the work.** Without that memory it does not start. `job_error` in the stats says why, and the merge is tried again later.
- **A rewrite that removes deleted data does not wait for memory.** That is a rewrite of a purge, or one that the purge age or a dropped field asks for. It goes above the budget if it must, and `memory_used` in the stats shows it. Only one runs at a time (D34).
- **A flush counts its memory in the same way, but it never waits.** It is the way to get memory back.

**Requests that wait.** The words of a row take up to 24 times the bytes of its text for a moment, and up to 47 times for Chinese signs. So a put or set reserves an estimate (48 times) before it cuts the words of a row, and then keeps only what the row really needs, until its answer. If the budget has no room for that, the request is not refused yet. Only one such request at a time goes on without a reservation, and the committer then asks the budget for its exact size. So all callers together hold at most the budget plus one request.

**No memory.** An allocation can fail at any place. No exception leaves a public call or a thread, and the program goes on.
- Before the group is written to the log, nothing has changed. Its callers get `resource_exhausted`, and the engine goes on.
- After that write, the group is a fact, so nobody can refuse it. If the change in memory then fails, log and memory differ. The callers get `outcome_unknown`, nothing of the group is published, and the engine is read-only until it is reopened. The same is true for a publish of the manifest that is cut short.
- A flush, a merge, a graph build or a purge step without memory counts like a full disk: its new files are deleted, and it runs again later. If even the name of such a file finds no memory, the file stays until the next purge or the next open.
- An open that fails has changed nothing that the next open cannot finish, so it is always `resource_exhausted`.

In memory: ids, metadata, keyword index, full vectors, codes and graphs. Text is read from the file when needed. The file is open only during that read (D33).

## 9. Vector search

**Codes.** For each vector field in a segment, subtract the segment's mean vector. Store each number as a signed 8-bit code with one scale per row, and the length of the remaining error.

**Scan.** For a query `q` and a row with code `c`, scale `s` and error `e`, the true product lies within `|q|·e + |q − q'|·|s·c|` of the product of the codes (`q'` is the query as codes).
1. Compute the range of each row from its codes.
2. Keep every row whose best case reaches the k-th best worst case.
3. Rank those rows with full vectors.

**A scan is therefore exact.** If the codes are poor, more rows are ranked in full, and the scan is slower, not wrong. Tested in Python on nine data sets on 2026-12-22: recall 1.000. Ordinary data needed about 20 full checks for 100,000 rows; the worst case needed 15,503.
The ranges include a small margin for rounding. Memtable rows are scanned with full vectors.

**Graph (HNSW).** Built for a segment and field with 100,000 rows or more, in a separate step after the segment is published.
- Equal vectors share one node with a list of rows. Copies then cannot fill the candidate list.
- The build uses codes for distances. For `dot`, one number is added to each vector so that the product becomes a distance. That number is kept outside the codes, and rows are inserted longest first.
- **Every row is found by its own vector.** After the build we search each node once with its own vector, at effort 100. A node that is not found becomes an **extra start**: every later search also begins there. From one start inside a lost group, the walk reaches the rest of the group. A new start changes the walks, so the build repeats the search until no node is lost (2 to 4 rounds in our tests). After 10 rounds the graph is not used.
- If more than one node in 20 is an extra start, the graph is not used.
- The graph file holds the metric, the dimension and a checksum of the codes. A graph of other vectors is refused.
- **A graph must earn its place.** We search it with 200 stored rows and compare with the scan. If recall@10 at effort 100 is below 0.95, the graph is not used, and the stats say so.

**Planner,** for each segment:
1. Turn the filter into a bitmap. The number of matches is then exact.
2. Estimate the scan cost: matches × cost for each row, or a scan of all rows if more than one row in five matches.
3. Estimate the graph cost: `10 × effort / share of matching rows`, at most the number of rows.
4. Take the cheaper one. `exact: true` always scans.

**Filtered graph search** keeps two lists: all nodes to walk through, and the matching nodes. **The list of matching nodes decides when to stop.**
**Work limit:** when the visited nodes have cost as much as the scan, stop and scan. The worst case is then about 2 times the scan.
If a graph finds fewer than `min(k, matches)` rows, scan that segment.

**Joining.** Sort by score, then by id bytes. Cut at `k` after this sort.

## 10. Keyword and hybrid search

- **Words:** runs of letters, marks and digits, in lower case. `E1234` and `404` are words. Chinese, Japanese and Korean text is split into pairs of characters. The Unicode tables are generated from Unicode data and stored in the code.
- **Not done in v0.1:** Unicode normalization and word stems. `é` as one character and `é` as two characters are different words.
  Thai, Lao, Khmer and Burmese are written without spaces. Such a text becomes one long word, cut at 128 bytes, so keyword search does not work for them.
- An invisible joiner (U+200C, U+200D) inside a word is left out. Hindi and Persian words then stay whole.
- **Score:** BM25 with `k1 = 1.2`, `b = 0.75`, `idf = ln(1 + (N - n + 0.5) / (n + 0.5))`, and the factor `k1 + 1` in the count part. An empty text is a text of length 0. Row count, average length and word counts use **only rows visible in the snapshot**, over all segments, without the filter. A merge then never changes a score.
- A text query without any word is an error.
- **Hybrid:** each side gives its best `max(100, 4 × k)` rows, after all segments are joined. Ranks start at 1. A row scores `1 / (10 + rank)` on each side.

## 11. Filters

The rules are in `API.md` section 6. Each rule gives true or false for a row, and `not` flips it.
Declared fields use the field index. Other fields are read row by row. Both must give the same answer, and a test compares them.
A filter asks the time limit while it runs. After a stop, only rows that were checked completely can be in the answer, and `stopped_early` is true. A delete by filter has no time limit, and it may use declared fields only.

## 12. Purge, backup, check, salvage

**Purge** is a job in the merge queue, so no merge runs at the same time.
1. Flush.
2. Rewrite every segment that holds a marked row or a dropped field. A full memory budget does not stop this (section 8). A full disk or a failed read does: `job_error` says so, and the part is tried again.
3. Publish with `purge started` up to the seq **of the flush in step 1**.
4. Wait until no search, backup or waiting sample uses the old files. Delete them and the old logs. Sync the folder.
5. Check that every data file in the folder is listed in the manifest, or belongs to a flush that is running now. Otherwise wait and check again.
6. Publish `purge complete` up to the same seq. The stats show it as `purged_seq`.

The target of a purge is not kept before step 3. If the database closes or the power fails before that, ask again after the open. After step 3, the purge goes on by itself at the next open.
*The field `purge started` cannot hold an earlier target: it must not be above the flushed seq.*

This means "no file in this folder holds these rows". It says nothing about backups, OS snapshots, synced folders, swap or SSD cells. The purge age is calendar time, so days with a closed database count too. The purge itself runs at the next open.

**Backup**
1. The committer syncs the log. In the same step it holds the current manifest, its files, its live logs and the length of the newest log. Nothing on hold is deleted.
2. Copy the files, and the logs up to that length, to a new folder. Write a seal behind the newest log of the copy, never into the source: a failed write there would stop the source. Sync the files. Copy the manifest last. Sync the folder and its parent. The manifest of the copy names the seal as safe. So an open notices if the end of the log is missing.
3. Check every byte of the copy like the check of an open database: one segment at a time, and each request of the logs. The memory comes from the budget of the source. *An open of the copy would hold all rows in memory a second time. The review measured 357 MiB with a budget of 256 MiB.* The first real open of the copy applies the log.

*The logs belong to the copy. The manifest can hold a mark whose new row is only in the log. With an empty log, that row would vanish from the copy.*
A backup needs no flush. It costs up to 256 MiB of log for each live log.

**Check** reads every live file and never writes. There are two:
- An open database checks the files that are live now, and gives the first fault.
- `check_folder()` checks a folder that nobody has open. An open would write, so it runs only steps 1 to 4 of section 7, with a lock that changes nothing. Then it reads every live file and lists every fault. Its notes say what an open would do: requests that go from the log into segments, a torn end, files that it deletes, and a last run without a close.

Both checks also look for an id that is visible in two places of one collection. A lost mark of a replaced row looks like this, and every checksum can be right. The search sorts one 8-byte keyed hash for each visible row, and it compares the ids themselves only where two hashes are equal. The memory budget grants these bytes first. If it has no room, `check_folder()` gives a note, and the check of an open database gives `resource_exhausted`, not "ok".
*Limit: a deleted row whose mark is lost is visible once. No check can tell it from a good row.*

**Salvage** reads whatever is valid, writes a new folder, and lists what it could not read. A state that a crash can leave is a note, not a problem: a newest log without a seal, or one whose header was never whole. The note names the last seq that was found.
A segment that the manifest does not name is a note too, with its number of rows and its newest seq. A crash can leave such a file, and an old manifest that somebody put back looks the same. In the second case, the file can hold rows that are nowhere else. An open deletes it in both cases.
The caller gives the memory budget. The new database must fit into it.

**Salvage without a manifest** uses every segment, and every log in which a group has a right proof. The secret comes from the log headers (D32). The list of deleted rows is lost, so deleted rows can come back, and the report says so. The order comes from the segments themselves: each one stores the seq of its newest request. If no secret is left, the logs give no rows. If the folder holds files of two databases, salvage takes the one with more files, and a note says so.

## 13. One owner

- An `fcntl` lock on `LOCK`, plus a table of open folders inside the process. The table uses the device and inode number of `LOCK`, not the path, and the engine asks the table before it opens `LOCK`.
- The owner opens `LOCK` once and uses this one handle for everything. No other code opens it. *The OS drops the lock when any handle to the file is closed.*
- Every file has the "close on exec" flag.
- An open turns the path into the full path without links, once. Everything after that uses this name. *With a name like "db", a flush after `chdir()` would write into another folder "db" and destroy the database there. A test found exactly this.*
- Opening the same folder twice in one process gives the same database, also through another spelling or a link.
- The process number is stored at open. A call from another process number (after a fork) fails at once.
- `LOCK` holds the process number and the server address. The error message prints both.

## 14. Quality report

- **On request:** compare graph and scan on stored rows, or better on queries that the user gives. In the review, stored rows gave recall 0.96 and queries of another kind gave 0.58 on the same graph.
- **Live samples do not exist in v0.1.** The plan was: copy graph searches with their snapshot until there are 100 in 24 hours, then about 1%, and never block a search for it. We left them out because of time. The report on request answers the same question at the moment of the request.
- A returned row is correct if its score reaches the k-th true score. The report gives the mean, a Wilson 95% range, the value that 5% of the queries are at or below, and the sample size, for filtered and unfiltered searches apart. Below 100 samples it says "not enough data".
- Queries are never written to disk.

## 15. Limits of v0.1

- One machine, one owning process. No replication, no user accounts, no encryption, no Node package. Node and Bun users need the server.
- Full vectors stay in memory. The codes make scans faster; they do not save memory in v0.1.
- After a bulk load, a search visits several segments. The review measured 2.0 times the time of one graph at equal recall.
- macOS ARM64 is tested. Linux has build files, but nothing has run there yet. Windows is not supported.
- We cannot test a real power cut. We test a simulated one.
- If a program is killed and somebody then shortens or deletes its newest log, an open does not notice it. Every request since the last flush, merge, graph build or purge can be missing. `recovery.clean_end` in the stats is `false` then, as after each crash. Close the database before you copy its folder, or use `backup`: both leave a manifest that proves the complete log.
- After a power cut, some drives report a read error for a block that they were writing. The database then refuses to open, because a read error can also hide confirmed data. `salvage` reads the rest.
- A file that somebody else wrote with correct checksums can hold an index that does not fit its rows. This can give wrong answers, but no access outside of memory. The check command compares the index with the rows.
- If other programs fill the disk, an open can fail, because it must write the rows of the log. No data is lost. Free some space and open again.
- One checksum covers 64 KiB of a segment file. So one damaged bit can cost `salvage` everything in this block. In a small segment, the block of a damaged index can also hold data of many rows. The report names them.
- `salvage` reads a whole log group at once. A group of 64 MiB with millions of tiny requests needs about 1.1 GiB of memory there. The open and the check read one request at a time.
- A backup has the same database id and file numbers as the original. Do not copy single files from one folder to the other.
- Do not place the folder in a synced or network folder.
- Close the database before you move its folder. The engine notices a moved or exchanged folder, but a gap of some microseconds stays between its question and the change of the name after it. *Planned after v0.1:* the engine opens the folder once and uses this handle for every name (`openat`, `renameat`, `unlinkat`). Then a name always leads into the folder that was opened, so there is no gap, and texts can be read after a move. Only `posix_fs.cpp` changes for it.
- The server reads the head of a request with a thread of its own. A client that sends half a head, or that sends many requests and reads no answer, holds this thread for up to 5 s. 200 such clients at once can delay everybody, also `health` and `stats`. The HTTP library has no way to limit this.
- Idle connections hold no thread, but each one needs an open file. Connections may use half of the files of the process. Above that, the server closes a new connection at once, and it does not close an idle one early, because the HTTP library cannot do this. Idle ones end after 5 s.
- After a refusal, the server reads and drops the rest of the request for up to 2 s and 64 MiB, for at most 64 connections at once. Without this, a client that sends everything before it reads would lose the refusal. The HTTP library refuses a broken head by itself, and then this time is 0.1 s.

## 16. Tests

| Level | What it does |
|---|---|
| Unit | Each part alone, with edge cases and known test values |
| Model | Random requests against the engine and a simple in-memory copy. Every answer must agree |
| Simulated disk | Crash before, during and after each disk operation, and again during recovery. Torn writes, lost names, failed syncs, full disk, bit flips |
| Real process | `kill -9` while a client writes, on the real disk: one test in C++, one in Python, and the runs in `bench/crash`. The system keeps its cache, so this is weaker than a power cut |
| Concurrency | Many threads change the same few rows. Each row must then be found by its own vector. Runs under a race detector. *On our Mac, the detector does not report two threads that copy a whole struct at the same time, only single fields. So "0 warnings" proves less than it seems, and the same tests should run on Linux.* |
| Quality | Recall against an exact scan for each metric, for copies, uneven lengths and outliers, and against hnswlib |
| Purge | Insert marked rows, purge, then search every file for the raw, scaled and coded vectors, the text and its words |
| Fuzz | Change valid files and **write correct checksums again**. Random JSON commands and filters |
| Planted bugs | Each known bug is switched on alone. At least one test must fail |
| Counters | Each fault type and recovery branch must have run at least once |

**After every crash, the checker requires:** all confirmed writes are present; the state equals the first `k` requests for one `k`; no deleted row returns; a second recovery changes nothing; every listed file is valid; every live row is found by an exact search; the database accepts new writes.

**A pure crash must never cause a refusal to open.** (A drive that reports a read error after the crash is the exception, see section 15.) A bit flip may cause one, but never a wrong answer, except for damage in the last log group (section 5).

**Planted bugs:** all 17 findings of review A, all findings of review A2 that concern the engine, findings S1, S2, S5, S6, S8, S10 and S13 of review B, and the list in report 07.
Three of them need care, because a second rule hides them or because they are rare:
- "no empty manifest first" is planted together with "no second write of the manifest at open";
- "no file check in the purge" is planted together with "the worker leaves its failed file";
- "two jobs at once" and "a discarded part leaves its file" each need a written test. Random runs almost never reach them.

**Manual mode.** The engine can run without threads. Writes run on the calling thread, and flush, merge, purge, seal and publish are steps that a test calls in any order. One seed then gives one run, and a test can build an exact crossing.

## 17. Build order

| Stage | Work | Done when |
|---|---|---|
| 0 | Build files, `base`, `fs`, simulated disk, shared types, rule checks | tests pass under the memory checker |
| 1 | In parallel: log · files and manifest · codes, scan and graph · filters and text | each part passes its tests and a separate review |
| 2 | Engine: committer, memtable, flush, recovery, scan and hybrid search. **At the same time, another author writes the model and crash checker from the documents only** | model and crash tests pass, planted bugs are caught |
| 3 | Merge, purge, backup, graphs in the engine | the same tests pass with these running |
| 4 | In parallel: service, server, command line · C and Python · fuzzing · dashboard and docs | the quick start works from an empty folder |
| 5 | Independent reviews, fixes, race detector, long random runs | no open serious finding |
| 6 | Benchmarks against hnswlib and Qdrant. `kill -9` runs on Qdrant and Chroma | raw results are saved |
| 7 | Reading guide, research on the next direction, morning report | the owner can read the report in 10 minutes |

**If time runs out, cut in this order:** live quality samples, dashboard, `kill -9` runs on other products, graph for `dot`.
**Never cut:** the simulated disk, the model tests, the planted bugs, `salvage`, the Python package.
A graph ships only if its quality tests pass. Without it, every answer is exact and slower.
