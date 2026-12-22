# Review A: storage design

Reviewed on 2026-12-22: `DESIGN.md` draft 1 (sections 1 to 8, 11, 14, 15) and `DECISIONS.md` (D7 to D13, D20, D21).

**Verdict: do not build stage 1 or 2 from this text yet.** The base (one log, sealed files, one manifest) is sound. The text has 17 serious gaps. Most of them sit between two protocols. All 17 have small fixes, and none changes the architecture.

## How I checked

I wrote a throwaway Python model of the log, rotation, flush, merge, purge, manifest and recovery. It crashes at disk operations, also during recovery. After a power cut, each unsynced write and each unsynced name change survives or not, at random.

- With the fixes below: **0 failures in 635,072 runs** without sync errors. These runs used a simpler form of fix 12.
- With failed syncs added, and fix 12 as written below: **0 failures in 281,128 runs** (55,430 failed syncs).
- With one fix removed at a time, the model finds a failure. The counts below come from those runs.
- The counts show "possible", not "how often". The model has 2 collections, 3 ids and at most 18 steps per run.

Basis of each finding:
- **Text**: the written steps lead there, or a needed step is absent.
- **Reading**: one natural reading of the text leads there.

Words used here:
- **Rotation**: the moment when the committer starts a new log file.
- **Replay**: applying the log again at open.
- **Orphan**: a file on disk that the manifest does not list.

| # | Finding | Wrong result | Basis | Confirmed by |
|---|---|---|---|---|
| 1 | The new log's name is not synced at rotation | confirmed writes lost | Text | model |
| 2 | The old log is not synced at rotation | confirmed writes lost, or refuses to open | Text | model |
| 3 | The manifest does not name the live logs | confirmed writes lost, or active log deleted | Text | model |
| 4 | A delete falls between a merge and a flush | deleted row returns for good | Reading | model |
| 5 | A flush does not copy deletes that arrive meanwhile | deleted row returns while running | Text | model |
| 6 | "Last seq in the files" moves at a merge | confirmed writes lost | Reading | model |
| 7 | File numbers come from an old manifest | recovery empties a confirmed log | Text | model |
| 8 | A checked request becomes invalid in the queue | refuses to open, every time | Text | model |
| 9 | The manifest holds newer schemas than its last seq | refuses to open, every time | Text | model |
| 10 | Metadata change, then merge, then replay | row lost, or refuses to open | Reading | model |
| 11 | A logged result can be larger than 64 MiB | confirmed write lost | Text | reasoning |
| 12 | A full disk blocks every later open | refuses to open, every time | Text | script |
| 13 | A folder without a manifest has no rule | refuses to open, or deletes everything | Text | model, part by reasoning |
| 14 | A merge runs during a purge | false purge report | Text | model |
| 15 | Backup has no protocol | incomplete backup | Text | reasoning |
| 16 | User data can look like proof of damage | refuses to open | Text | byte test |
| 17 | A child process keeps the lock | refuses to open, or two owners | Reading | real test on this Mac |

---

## 1. Serious findings

Costs use 2.7 ms for one full sync, as measured in report 07.

### 1. The new log's name is not synced at rotation

Section 8 says "starts a new log file". No step syncs the folder at that point. The next folder sync is in the publish, after the worker has built the whole segment.

1. The memtable is full. The committer creates `11.wal`.
2. A client sends a `disk` write. The group goes to `11.wal`. The file sync succeeds. The client gets `disk`.
3. The flush worker is still writing. Nobody has synced the folder.
4. Power is lost. The name `11.wal` was not on disk.
5. Open finds no `11.wal`. The manifest does not name logs, so nothing is reported.

- **Result:** confirmed writes are lost silently. This is the LevelDB fault from report 07, F6. Model, without the header sync and the folder sync: 10,051 failures in 82,656 runs.
- **Limit:** ext4 and XFS often save the name together with the file. POSIX does not promise it. For APFS nobody has a public answer.
- **Fix:** at rotation, write the header, sync the file, sync the folder. Only then may a group go into it.
- **Cost:** 2 syncs, about 5.4 ms per rotation (per 64 MiB).

### 2. The old log is not synced at rotation

1. Group 50 is an `os` write in `10.wal`. It is answered, but not synced.
2. The memtable is full. The committer starts `11.wal`.
3. Group 51 is a `disk` write in `11.wal`. The committer syncs `11.wal` and answers `disk`. This sync does not cover `10.wal`.
4. Power is lost. Group 50 is gone. Group 51 is safe on disk.
5. Open stops at `B` = 50. Group 51 has `durable_group` = 49, so nothing proves damage.
6. Rule 5 says "drop everything from `B`". Group 51 is dropped.

- **Result:** a confirmed `disk` write is lost. Model: 2,210 failures in 67,741 runs.
- **Second form:** the engine sets `durable_group` = 51 after step 3, and then writes group 52. Now `durable_group` >= 50, so open **refuses after a plain power cut**. Model: 981 refusals and 1,246 losses in 67,610 runs.
- **Third form:** publish step 2 says "the log is synced". If it syncs only the current file, a merge can drop an old row because of a delete that is then lost with the old log's tail.
- **Fix:** before the first group goes into a new log, sync the old log.
- **Cost:** 1 sync per rotation, and only if the old log has unsynced groups.

### 3. The manifest does not name the live logs

The manifest's contents (section 6) are schemas, segments and history. Logs are not in the list. Three faults follow.

**3a. An old log comes back and hides the new one.**
1. `10.wal` (epoch 3) ends with a torn group 51. Open drops it.
2. Step 5 starts `12.wal` (epoch 4) and publishes. Step 6 deletes `10.wal`. Section 7 has no folder sync after step 6.
3. A client gets `disk` for a write in `12.wal`.
4. Power is lost. The deletion of `10.wal` was not on disk, so the file is back.
5. Open reads `10.wal` first and stops at group 51 again. It finds no later group of epoch 3. It drops "everything from `B`", and that includes `12.wal`.
6. Step 6 then deletes `12.wal`.

- **Result:** confirmed writes are lost, and the evidence is deleted. Model: 793 losses and 478 refusals in 87,685 runs.

**3b. Open deletes the active log.** Step 6 deletes files "that the manifest does not list". Section 6 counts `.wal` as our pattern. Read literally, step 6 deletes the log that step 5 just created. The process keeps writing to a file without a name. At close, every write is gone. This part is reasoning only.

**3c. A missing log is not noticed.** If the only live log is missing, open succeeds with the writes since the last flush gone. A user can delete a `.wal` file by hand to save space.

- **Fix, three parts:**
  1. The manifest stores the number of the oldest live log and its first group number.
  2. The log header stores its first group number. It is written after the old log is synced, so it also proves that all earlier groups were safe.
  3. Open ignores and deletes logs older than the oldest live log. It refuses if the oldest live log is missing, or if a header shows a gap.
- **Cost:** two numbers in the manifest and one in the header. No extra sync.
- **What remains:** if the newest of several live logs disappears, nothing shows it.

### 4. A delete falls between a merge and a flush

Section 8 says that a flush writes tombstones "with `deleted_seq <= last seq`". For a merge it says only that the committer "copies the deletes". It does not say if they go to a file, or up to which seq.

1. The manifest's last seq is 100. A merge starts with segment 34. Row X is alive in it.
2. X is deleted at seq 140.
3. A flush starts. Its last seq will be 150. Its worker writes `37.dead` for segment 34, with X in it.
4. The merge publishes segment 39 in place of 34. By the flush rule, its tombstone file holds only deletes up to 100. X is marked in memory only.
5. The flush publishes last seq 150. Segment 34 is gone, so `37.dead` is dropped. The log with seq 140 is deleted.
6. The process restarts. No file says that X is deleted.

- **Result:** a confirmed delete is undone for good. If X was replaced, two versions of X are alive.
- **Model:** 11 failures in 88,326 runs with the "up to last seq" rule. 44 in 87,659 with "in memory only".
- **Second form, two flushes at once:** worker 2 writes its tombstone files before flush 1 has published its segment. A delete from flush 2 that hits a row of flush 1 then lands in no file. Model: 5 failures in 195,268 runs. I found this one only because my own first set of fixes failed.
- **Third form:** flush 2 publishes before flush 1. The last seq then covers rows that are in no file. Model: 190 failures in 87,379 runs.
- **Fix:**
  1. When a merge publishes, its tombstone file holds **every** delete known at that moment.
  2. When a flush publishes, it skips tombstone files for segments that a merge has replaced.
  3. A flush worker starts only after the previous flush is published.
- **Cost:** the committer writes one small file per merge (1 sync, writes wait about 3 ms). Flushes cannot overlap, so a fast writer waits earlier.

### 5. A flush does not copy the deletes that arrive meanwhile

Section 8 has this rule for a merge. It has no such rule for a flush.

1. Row X is in the sealed memtable. The flush worker writes it to segment 40.
2. A client deletes X at seq 101 and gets `disk`. The mark is on the memtable row. The flush's last seq is 100, so the tombstone files leave it out.
3. The committer publishes segment 40 and drops the memtable. The mark goes with it.
4. A search finds X in segment 40.

- **Result:** a deleted row returns in the running process. Model: 3,434 failures in 87,335 runs. In 934 of them the purge report was false, because purge did not know that X was deleted.
- **It becomes permanent** when the next flush deletes the log that holds seq 101.
- **Fix:** at flush publish, the committer copies every mark with `deleted_seq > last seq` from the sealed memtable to the new segment.
- **Cost:** one pass over the memtable's marks.

### 6. "Last seq in the files" moves at a merge

The manifest field is named "last seq in the files". Publish step 2 speaks of "the highest seq whose effect is in the new files". At a merge these are different numbers.

1. A flush publishes last seq 100. Rows 101 to 139 are in the memtable and the log.
2. Seq 140 replaces a row in segment 34.
3. A merge drops the old row and publishes. The effect of seq 140 is now "in the files", so the engine writes last seq = 140.
4. The process is killed.
5. Replay starts after 140.

- **Result:** rows 101 to 140 are lost, and the row that seq 140 replaced is gone too. Model: 3,116 failures in 84,144 runs.
- **Fix:** rename the field to `flushed_seq`: "every request up to this seq is completely in the files". Only a flush or a recovery changes it.
- **Cost:** none.

### 7. File numbers come from an old manifest

The manifest holds the "next file number". It is written only at a publish. Numbers used after that are unknown at the next open.

1. The manifest says "next = 50". Rotation creates `50.wal`. A client deletes row X and gets `disk`. The delete is in `50.wal`.
2. Power is lost before the flush publishes.
3. Open reads `10.wal` and `50.wal`. Step 5 starts a new log. The next number is 50, so it creates `50.wal` and empties the old one.
4. Power is lost again, before the new manifest is published.
5. Open reads `10.wal` and an empty `50.wal`.

- **Result:** the confirmed delete is lost, and X is back. Model: 506 losses and 102 refusals in 87,130 runs.
- **Second form:** the code refuses to create a file that exists. Then any crash between "create" and "publish" blocks every later open.
- **Fix:** the next number is one more than the highest number in the manifest **and** in the folder. Create files so that an existing name is an error. `MANIFEST.tmp` is the only exception.
- **Cost:** one folder listing at open.

### 8. A checked request becomes invalid in the queue

Step 1 checks on the caller's thread. Steps 3 to 5 run later.

1. Client A drops collection `c`. Client B adds a row to `c`. Both pass the check.
2. The committer puts both in one group: drop, then insert. It writes and syncs the group.
3. The insert cannot be applied, because `c` is gone. The log now holds a request that can never be applied.
4. The process is killed. Replay meets the same request.

- **Result:** open fails every time. Model: 3,474 failures in 90,779 runs. My model treats an impossible request as a refusal, because the text says "a bad request never reaches the log".
- **Worse form:** `c` is dropped and created again with 384 dimensions. A row with 768 numbers then goes into it.
- **Fix:** the committer checks each request again just before it writes the group, against the schema after all earlier requests of that group. A schema version number on each request makes this cheap.
- **Cost:** one number compared per request. A full check only after a schema change.

### 9. The manifest holds newer schemas than its last seq

Section 6 says the manifest holds "all schemas". Merges and flushes publish while newer schema changes are only in the log.

1. The last seq is 100. Seq 105 adds rows to `c`. Seq 120 drops `c`.
2. A merge in another collection publishes. The manifest now has no `c`, and its last seq is still 100.
3. The process is killed.
4. Replay starts at 101. Seq 105 adds rows to a collection that does not exist.

- **Result:** open fails every time. "Create" has the same fault: replay finds that the collection already exists. Model: 3,581 failures in 90,369 runs.
- **Fix:** the manifest stores the schemas **as they were at its last seq**. Give each collection a number that is never reused.
- **Cost:** one copy of the schemas per sealed memtable. A dropped collection's files stay until the next flush.

### 10. Metadata change, then merge, then replay

Section 4 says that a metadata change is "logged as its result". The natural small record is the id and the new metadata, without the vector.

1. Row X with its vector is in segment 34. The last seq is 100.
2. Seq 110 changes X's metadata. The log gets the id and the metadata. The full new row is in the memtable.
3. A merge starts. The old X was deleted at 110, so the merge drops it. The merge publishes and deletes segment 34.
4. The process is killed.
5. Replay of seq 110 needs the old vector. No file holds it.

- **Result:** X is lost, or open refuses. X was confirmed long ago. Model: 257 failures in 86,947 runs.
- **Fix:** log the complete new row: vectors, text and metadata.
- **Cost:** a small metadata change on a row with 8,192 numbers writes 32 KiB. Finding 11 is reached sooner.
- **Rejected fix:** merges keep rows whose delete is newer than the last seq. The log stays small, but replay must then find rows that are already marked as deleted.

### 11. A logged result can be larger than 64 MiB

A group payload is "at most 64 MiB". "Delete by filter" is logged as its list of ids. 64 MiB holds about 1.68 million ids of 36 bytes, or 130,000 ids of 512 bytes. With the fix of finding 10, it holds only 2,048 rows of 32 KiB.

1. A client deletes 3 million rows by filter. The committer writes one group of about 120 MiB, syncs it and answers `disk`.
2. The process is killed.
3. The reader sees a length above 64 MiB. That is a bad group. Nothing later proves it safe.

- **Result:** a confirmed delete is dropped silently. If the engine splits the result into several groups instead, a crash leaves half of it. That breaks "completely or not at all".
- **Fix:** refuse the request before it is logged, and say how many rows it matches and what the limit is. State one limit for a single request, because the 16 MiB group limit does not cover it.
- **Cost:** callers must split very large deletes. Later, a "part k of n" field can remove the limit.

### 12. A full disk blocks every later open

Publish says "if a step fails, delete nothing and stop writing". Open writes in step 5 and deletes orphans in step 6.

1. A merge of 50 GB fills the disk and fails. Its unfinished file stays ("delete nothing"). Writes stop.
2. The user restarts the process.
3. Step 5 must write the log's rows again. The disk is full. Open fails.
4. Step 6 never runs, so the 50 GB orphan stays. Each new attempt can leave one more orphan.

- **Result:** our own garbage makes the database unusable. The user cannot even delete rows. A process that crashes repeatedly in step 5 fills the disk in the same way.
- **Checked by:** a small script of the step order, not on a real disk.
- **Fix:**
  1. If a worker's own file fails with "disk full", delete that file and continue. No manifest ever listed it. A failed **sync** still stops all writes.
  2. At open, write the manifest that was just read again (new file, sync, rename, folder sync). Then delete orphans, except logs. Then do step 5.
- **Warning:** do not delete orphans without that rewrite. The manifest in the OS cache may be newer than the one on disk. "Only sync the folder first" also failed in my model after a failed sync ("listed file missing": 2 times in 146,485 runs).
- **Cost:** 2 syncs per open, about 5.4 ms. A reserved file of 64 MiB would also keep step 5 possible. That costs 64 MiB of disk.

### 13. A folder without a manifest has no rule

Section 7 covers a damaged manifest, not a missing one. A new database must create one.

**13a.** 1. A new database creates `1.wal`. 2. The process is killed before the manifest is published. 3. Open finds a log and no manifest.
If a missing manifest means "damaged", open refuses after a plain crash. Model: 32,883 refusals in 200,709 runs.

**13b.** If a missing manifest means "new database", this happens: 1. `MANIFEST` is missing after a partial restore or a mistake. 2. Open creates an empty database. 3. Step 6 deletes every segment and log. This part is reasoning only.

**13c.** The database folder is itself a new name. Nobody syncs its parent folder. A power cut can remove the whole database with confirmed writes. This part is reasoning only.

- **Fix:** for a new folder, publish an empty manifest **before** any other file, and sync the parent folder. If there is no manifest but there are data files, refuse and delete nothing. The rewrite from finding 12 is needed here too. Without it, 46 of 148,893 runs refused.
- **Cost:** 3 syncs when a database is created.

### 14. A merge runs during a purge

1. A merge reads segment 34 and writes `39.seg`. Row X is alive at that time.
2. X is deleted. A purge starts. It flushes and lists the segments with deleted rows: segment 34.
3. The purge rewrites 34, publishes, deletes the old file, syncs the folder and reports.
4. `39.seg` is still in the folder, and it holds X. It may be published later, or stay as an orphan.

- **Result:** "no file in this folder holds these rows" is false. Model: 247 failures in 87,903 runs.
- **Fix:** a purge first stops new merges, cancels the running one and deletes its file. Before the report, it checks that every data file in the folder is listed in the manifest.
- **Cost:** the merge's work is lost, and merges wait during a purge.

### 15. Backup has no protocol

`DESIGN.md` names a `backup` command twice and never says what it does. The rules around it break the obvious implementation.

1. Backup copies the manifest. It lists segment 34.
2. A merge publishes. Publish step 4 deletes `34.seg` at once.
3. Backup cannot copy `34.seg`.

- **Result:** the backup fails, or it is incomplete and refuses to open on restore day. If it copies only the files that the manifest lists, it silently misses up to 64 MiB of confirmed writes in the log.
- **Fix:** backup is a job of the owning process:
  1. Flush, and hold that manifest and its files. A held file is not deleted.
  2. Copy the files to another folder and sync them. Write the manifest last. Sync that folder and its parent.
  3. Open the copy once and check it.
- **Two more rules:** purge waits for a running backup. The restored copy gets a new database id. Otherwise files of the original and the copy pass the "belongs to this database" check in both places.
- **Cost:** old files use disk space until the copy is finished.

### 16. User data can look like proof of damage

The search in section 5, step 3, tests every later 4096-byte block. A large group has blocks that hold only user data.

1. A client stores a value that contains the bytes of a valid group: right magic, epoch and CRC32C, and a high `durable_group`. These values are easy to guess. The value starts on a block boundary.
2. Power is lost before the sync. The group's first block is missing. The later blocks are there.
3. Open finds the bad group, searches on, and finds the fake group.

- **Result:** open refuses after a plain power cut. I confirmed it with real bytes and a real CRC32C. It needs a hostile client and a power cut at the right moment.
- **Fix:** put 16 random bytes in the manifest when the database is created. Start every group CRC with them. Never show them to a client. The same test then opened normally.
- **Cost:** 16 bytes. Without the manifest, `salvage` cannot check log groups, so it must be able to skip that check.

### 17. A child process keeps the lock

The text does not name the lock call. I tested both common calls on this Mac.

| Call | Second open in the **same** process | Owner killed, its child still runs |
|---|---|---|
| `flock` | refused (good) | reopen is **refused** (bad) |
| `fcntl` lock | **allowed** (bad) | reopen works (good) |

1. An app opens the database and starts a helper program. The helper inherits the open lock file.
2. The app is killed. The helper still runs.
3. The app starts again. Open says "another process holds it".

- **Result with `flock`:** open refuses after a plain crash. With `fcntl`, the same process can open the folder twice, and two committers write to one folder.
- **Fix:** use the `fcntl` lock, plus one table of open folders inside the process. Open every file with the "close on exec" flag. Never delete `LOCK`.
- **Limit:** closing any handle of `LOCK` releases an `fcntl` lock, so only one piece of code may open that file. Two copies of the library in one process are not covered.
- **Cost:** a few lines.

---

## 2. Ambiguous rules, with proposed wording

Two careful engineers would build these in different ways. Rows 1 to 4 can also lose data.

| # | Unclear now | Proposed wording |
|---|---|---|
| 1 | Section 7, step 5 writes "the recovered **rows**". Deletes and schema changes are not named. If they are left out, deleted rows return at the second open (model: 1,366 failures in 67,620 runs). | "Write the complete recovered state to new files: rows, deletes (as tombstone files) and schemas." |
| 2 | After a failed log sync, may a running merge still publish? Publish step 2 would sync again and get a false "success". In a scripted test, a row confirmed at `disk` was then gone completely in 1,004 of 2,000 runs. | "After any failed sync, the engine publishes nothing, deletes nothing and calls no further sync until it is reopened. This includes flush, merge and purge." |
| 3 | Section 4: "heavy work runs on other threads", but a delete by filter must "see every earlier write". If another thread reads the rows, a newer update can be overwritten. | "The committer itself evaluates a request that reads old data, with no other change between the read and the log write." Cost: writes wait for that scan. |
| 4 | `sync` is not defined. Plain `fsync` on macOS does not survive a power cut. | "Sync means `F_FULLFSYNC` on macOS, and `fdatasync` (log) or `fsync` (other files, folders) on Linux. We test support once at open. There is no fallback after an error. If the disk does not support it, we refuse level `disk`." |
| 5 | `durable_group` with a sync on a timer. A group written during the sync is not covered. | "The highest group `G` for which every group up to `G` was fully written before a successful sync **started**." |
| 6 | The seal is written after 200 ms. An `os` group is synced after up to 1 second. The seal then proves nothing. In my test, 2,187 of 3,000 damaged groups were missed. With "sync first, then seal", 0 of 3,000. | "Seal: sync the log, then write one empty group with the new `durable_group`, then sync again. Do this after 200 ms without writes and at close." |
| 7 | D12 says that only "the last group" is unprotected. With `os` writes it is every group since the last evidence, up to 1 second of writes. | "Limit: damage in groups that no later group, seal or log header proves." |
| 8 | A log with a bad header has no rule. | "If the header is bad and no block holds a valid group, ignore the file. If a valid group exists, refuse." |
| 9 | "At 64 MiB" of what? Rows of 100 bytes, written one by one, need 4 KiB of log each. 64 MiB of rows is then about 2.6 GB of log. Deletes alone may never trigger a flush. | "Flush when the memtable reaches 64 MiB, or the log reaches 256 MiB." |
| 10 | D20 says purge runs "by age". The age rule looks at tombstones in segments. A row that was added and deleted in a quiet database stays in the log for months. | "If the log holds a delete older than the purge age, flush first." Each delete then needs a stored time. |
| 11 | Purge and dropped fields or collections. The old vectors stay in the segments, but no **row** is deleted. | "Purge also rewrites segments that hold a dropped field, and removes the files of dropped collections." |
| 12 | The purge history is in the manifest of step 3, before the files are deleted. After a crash it claims too much. | "Step 3 records `purge started`. After step 5, a second manifest records `purge complete` with the seq." Cost: 2 syncs. |
| 13 | Publish step 4 deletes files at once. Purge step 4 waits for searches afterwards. Text and metadata may be read from disk later. | "A segment keeps its file open as long as a snapshot uses it. No code opens a segment by name after the start." |
| 14 | A tombstone file: complete, or only the new marks? | "Each segment has at most one tombstone file. It holds all marks. A new one replaces the old one." |
| 15 | The memory budget. If it is checked after the log write, a request fails for the caller and comes back at replay. | "The committer reserves memory before it writes the log. Replay may go above the budget." |
| 16 | Step 6 and `LOCK`, `MANIFEST`, `MANIFEST.tmp`. | "Our patterns are digits plus `.wal`, `.seg`, `.graph` or `.dead`. `LOCK` and `MANIFEST` are never deleted. `MANIFEST.tmp` is overwritten." |
| 17 | "seq only goes up". After a power cut, the seq of a lost `os` write is used again for another request. | "A seq is unique only for writes that survived. Epoch and seq together are unique." Return both. |

---

## 3. Parts that held up

- **A group never shares a block with an earlier one.** I looked for old blocks of deleted logs that reappear in a new log. They carry lower group numbers, so they prove nothing false. (Reasoning.)
- **The `durable_group` rule inside one log file.** With findings 2 and 3 fixed, no plain crash caused a refusal in the runs above.
- **`os` and `disk` writes in the same file.** The `disk` sync also covers every earlier `os` group in that file. The model mixed both levels.
- **New epoch at each open.** An interrupted recovery can use the same epoch twice. That was harmless in more than 700,000 crashes during recovery.
- **The publish order** (files, log, manifest, folder sync, delete, folder sync). I crashed it at every step and let the disk reorder names. It held.
- **Publish step 2 is really needed.** Without it, the model lost a row in 83 of 136,032 runs.
- **Publish before delete at open (steps 5 and 6).** This order is right. It protects against a manifest that exists only in the OS cache.
- **Reopen after a failed sync.** Writing the recovered state to new files worked in the runs with 55,430 failed syncs.
- **A replaced row is a delete and an insert with one seq.** Neither replay nor merge showed two versions, apart from finding 4.

**Tests to add in section 15.** Plant each finding above as a known bug. Findings 4 and 6 need a merge and a flush in progress together. The research model for report 07 tested one log file only, so its "0 lost" result says nothing about rotation.

---

## 4. What I did not check

- **No real power cut and no real file system test.** Only the lock test used the real OS.
- **The model has no real threads.** It switches between flush, merge and commit only between whole steps. Races inside a step are not covered.
- **Not modelled:** two or more collections per flush as separate files, graph files, budgets, short writes, read errors, and Btrfs, which returns to old content after a failed sync. On Btrfs, an `os` write may not even survive a killed process after a failed sync.
- **The fixes were tested together and one by one, not in all combinations.** Findings 11, 13b, 13c and 15 rest on reasoning.
- **Bit damage in segments, graphs and the manifest.** I tested damaged and missing log groups, headers and files only.
- **`salvage`, `check`, `export`, `import`, Windows and network drives.**
- **Search, index and filter sections (9, 10, 12, 13).** They are outside this review.

The model is in the session's scratch folder and may be deleted:
`/private/tmp/claude-501/-Users-mehak-Desktop-Personal/07e53cea-6a35-46aa-98b3-add0fafbfaf9/scratchpad/review-storage/`
(`engine_model.py`, `engine_model2.py` with failed syncs, `rot_model.py`, `scripted.py`, `bytes_model.py`, `full_disk.py`, `lock_test.py`, `lock2.py`).
