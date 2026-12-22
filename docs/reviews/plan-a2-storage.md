# Review A2: storage design, second draft

Reviewed on 2026-12-22 and 23: `DESIGN.md` draft 2 (sections 4 to 8, 12, 13, as on disk at 23:51), `RESPONSES.md`, and the parts of `API.md` about schemas and errors.

**Verdict: the new structure holds. Fix the 10 points below in the text, then start coding.** Marks in the manifest are a better answer than my own first proposal. All 10 fixes are one rule or one number. None changes the architecture.

## How I checked

I wrote a new model from the text of draft 2. It covers all seven changes in your message except the lock, which I tested on the real OS.

| Runs | Rules | Failures |
|---:|---|---:|
| 465,946 | the text as written | **3,140** |
| 1,246,747 | the text plus the fixes below | **0** |

The runs of the text as written used the friendliest reading for findings 3, 6 and 8. Their failures come from findings 1, 2, 4, 5 and 7 only. Finding 9 is outside the model. Finding 10 has its own damage test.

The 1,246,747 runs contained:

| Event | Count | Event | Count |
|---|---:|---|---:|
| crashes during open | 1,577,076 | flushes published | 544,159 |
| reopen after a power cut | 1,554,235 | merges published | 140,894 |
| reopen after a kill | 704,364 | purges completed and checked | 65,606 |
| failed file or folder syncs | 342,347 | graph files published | 22,277 |
| failed log writes | 53,907 | backups opened and compared | 91,759 |
| full disk (worker or committer) | 48,273 | | |

The counts show "possible", not "how often". The model has 1 or 2 collections, up to 3 ids and at most 30 steps per run.

- **Text**: the written steps lead there, or a needed rule is absent.
- **Reading**: one natural reading leads there.

| # | Finding | Wrong result | Basis | Confirmed by |
|---|---|---|---|---|
| 1 | A backup has marks, but not the log behind them | the copy silently lacks old rows | Text | model, script |
| 2 | The log sync before a publish misses consumed marks | confirmed rows lost | Text | model, script |
| 3 | No clear stop after a failed log **write** | later confirmed writes lost | Reading | model |
| 4 | A field name is used again | dropped vectors come back | Text | model |
| 5 | The log header of an unfinished open counts as proof | refuses to open, every time | Text | model |
| 6 | The epoch check has no reference | confirmed writes lost, or refuses to open | Reading | model |
| 7 | An existing folder without a manifest | whole database lost | Text | model |
| 8 | "Never reused" collection numbers are not stored | dropped rows come back | Text | model |
| 9 | A second handle on `LOCK`, or a second path | two owners | Text | real test on this Mac |
| 10 | Damage in the last log group removes an old row | silent loss of a safe row | Text | model |

---

## 1. Findings, most harmful first

### 1. A backup has marks, but not the log behind them

The manifest now holds marks that are newer than `flushed_seq`. Section 12 copies that manifest and "an empty log".

1. Row X is in segment 34. It was confirmed long ago.
2. A backup starts. The committer seals the memtable at seq 100. The flush worker runs.
3. A client replaces X at seq 105. The old X gets a mark. The new X is in the memtable and the log.
4. The flush publishes. `flushed_seq` is 100. The marks include X.
5. The backup copies the manifest and its files, and writes an empty log.
6. The user opens the copy.

- **Result:** X is gone. The old version is marked, and the new version was in the log. "Open the copy once and check it" passes, because every file is valid.
- **Runs:** 146 wrong copies in 52,194 runs with only this rule left as written. A fixed script shows it every time. Any `put` or `set` of an old row during the backup's flush is enough.
- **It is not enough to filter the marks.** A merge can already have removed the old row from the file.
- **Fix:** hold the manifest, its files **and its live logs**. Sync the log, note its length, and copy the logs up to that point. The copy then opens by normal recovery.
- **Cost:** the log bytes, up to 256 MiB for each live log.

### 2. The log sync before a publish misses consumed marks

Publishing step 4 syncs the log "up to the highest seq in those marks and files". A merge removes a marked row **and its mark**. That seq is then in neither place.

1. Row X is in segment 40. Everything up to seq 90 is synced.
2. A client replaces X at seq 140 with level `os`. The log group is not synced yet.
3. A merge starts. X is marked, so the merge leaves it out.
4. The merge publishes. No mark and no row has a seq above 90. Step 4 sees nothing to sync. Segment 40 is deleted.
5. Power is lost within the second. The group with seq 140 is gone.

- **Result:** X has no version left. Runs: 18 failures in 70,649.
- **The same happens with a dropped field or collection.** A drop is not a mark. Script: a purge after an `os` drop of a collection, then a power cut. The state was wrong in 185 of 400 runs, because the drop was lost and the files were already deleted.
- **Fix:** new wording for step 4: "If any log group is not synced, sync the log."
- **Cost:** at most 1 sync (about 3 ms) per publish, and none if all writes use `disk`.

### 3. No clear stop after a failed log write

Section 4 stops the engine "after any failed **sync**". For a failed **write** it only says that the callers get `outcome_unknown`. `API.md` has the code `read_only`: "a disk write failed earlier". The two texts differ. A full disk is the most likely case, and it fails at the write.

1. The disk is full. Group 51 is written in part. Its callers get `outcome_unknown`.
2. Another program frees space. The engine continues.
3. Group 52 is written and synced. The client gets `disk`.
4. By its definition, `durable_group` stays at 50, because group 51 was never fully written.
5. The process restarts. Open stops at `B` = 51. Nothing proves that 51 was safe. It drops 51 "and everything after it".

- **Result:** group 52 and all later confirmed writes are lost, without a power cut. In other orders, open refuses. Runs: 3,280 failures in 70,409.
- **Fix:** "After any failed write **or sync** of the log, or failed sync of any file, the engine publishes nothing …"
- **Cost:** a full disk makes the database read-only until it is reopened. `API.md` already says so.

### 4. A field name is used again

`API.md` has `drop_vector` and `add_vector`. Sections in a segment are found by type and **name**. Collections have a number that is never reused. Fields do not.

1. Rows have vectors in field `v1`, made by an old model. They are in segment 34.
2. A client adds `v2`, makes it the default, and drops `v1`.
3. Later, a client adds `v1` again, for a new model.
4. Segment 34 still has a section named `v1`.

- **Result:** the dropped vectors are back under the new model. `rows_without_vector` says 0. If the new dimension is different, segment 34 cannot be read as that field. Runs: 518 failures in 69,693.
- It also stops the cleanup. A merge no longer sees a dropped field in segment 34.
- **Fix:** each field gets a number: the seq of the request that added it. Store the number in the schema and in the section entry. Compare the number, not the name.
- **Cost:** 8 bytes per section.

### 5. The log header of an unfinished open counts as proof

Section 5, rule 5 accepts "a valid file header with first group number `> B`" from any later file. Open itself creates such a file in step 7, before it publishes.

1. Group 51 is an `os` write in `10.wal`. Its sync fails. The engine stops, as designed. The process restarts.
2. Open reads group 51 from the OS cache and applies it.
3. Step 7 syncs `10.wal`. This second sync reports a false success. Open creates `12.wal` with first group 52 and syncs it.
4. Power is lost before the manifest of step 7 is on disk.
5. Now `10.wal` lacks group 51. The manifest still names `10.wal` as the oldest live log.
6. Open finds `B` = 51. The header of `12.wal` says 52. That "proves" that 51 was safe.

- **Result:** open refuses after a plain crash, every time. Runs: 44 refusals in 70,028.
- If open does not sync the old logs in step 7, no failed sync is needed. A kill and then a power cut are enough. Runs: 673 refusals in 72,441.
- **Fix:** a header is proof only if its epoch is the same as the epoch of the file that holds `B`.
- **Cost:** none. With this rule, step 7 also does not need to sync the old logs (0 failures in 72,552 runs).

### 6. The epoch check has no reference

Rule 3 says "check … epoch". It does not say against what. Step 5 of opening now writes a **new** epoch into the manifest while the old logs are still needed.

1. The live log has epoch 3. The process is killed.
2. Open publishes the manifest again, with epoch 4.
3. The process is killed again, before step 7.
4. The next open reads a manifest with epoch 4 and groups with epoch 3.

- **Result, if the reader compares with the manifest:** the first group is "bad". Then all confirmed writes in the log are dropped, or open refuses. Runs: 4,161 losses and 19,228 refusals in 65,218.
- **Fix, exact wording:** "The epoch of a group must equal the epoch in the header **of its own file**. The manifest's epoch is not used to read logs."
- **Cost:** none.

### 7. An existing folder without a manifest

Section 7 syncs the parent folder only in the step "create the folder". Two cases are not covered.

1. The engine creates the folder. The process is killed before the parent is synced. Or: the user ran `mkdir data` a moment ago.
2. Open finds an existing empty folder. It publishes the empty manifest and serves requests.
3. A client gets `disk`.
4. Power is lost. The name of the folder was never synced.

- **Result:** the whole database is gone. Runs: 114 failures in 70,642.
- **Limit:** many file systems save the name together with the files. POSIX does not promise it.
- **Fix:** "If there is no manifest and no data file: sync the parent folder, then publish the empty manifest." It does not matter who made the folder.
- **Cost:** 1 sync when a database is created.

### 8. "Never reused" collection numbers are not stored

Section 3 promises a number that is never reused. The manifest has the next **file** number, but no next collection number. The schemas do not show dropped collections.

1. Collection `notes` has number 5, the highest. Its rows are in segment 34.
2. A client drops `notes`. A flush publishes. The schemas now end at number 4. Segment 34 stays listed until a purge.
3. The process restarts. The engine takes "highest number in the schemas, plus one": 5.
4. A client creates `other`. It gets number 5.

- **Result:** `other` contains the dropped rows of `notes`. Runs: 37 failures in 69,508.
- **Fix:** the number is the seq of the create request. It needs no counter.
- **Cost:** none.

### 9. A second handle on `LOCK`, or a second path

I tested the `fcntl` lock on this Mac.

| Action of the owner | Can another process then take the lock? |
|---|---|
| Holds the lock | no (good) |
| Writes its process number through a **second** handle and closes it | **yes** |
| Opens the same folder by another path (a link), then closes that | **yes**, and the second open in the process also gets the lock |
| Forks a child, and the child closes its copy and exits | no (good) |

1. The engine takes the lock. Then it opens `LOCK` again to write the process number and the server address, and closes that handle.
2. The OS releases the lock, because a close of **any** handle does that.
3. A second process opens the folder.

- **Result:** two committers write to one folder.
- **Fix:** "The owner opens `LOCK` exactly once and uses this handle for everything. The table in the process uses the folder's device and inode number as its key, not the path." The engine checks the table **before** it opens `LOCK`.
- **Cost:** a few lines.

### 10. Damage in the last log group removes an old row

Section 5 says that unproven damage "is dropped like a torn end". With marks in the manifest, the effect is larger.

1. Row X is in segment 34. A client replaces X at seq 140 with `disk`. This is group 60, the last one.
2. A merge or flush publishes. The manifest contains the mark of X.
3. The process is killed before the next seal.
4. One bit of group 60 changes on the disk.
5. Open finds no proof for group 60 and drops it.

- **Result:** X has no version left. The state equals no prefix of the requests. X was confirmed long ago, and the engine reports only a torn end. Runs: 7 cases in 138,639 damage tests.
- **Fix:** the manifest stores the highest synced group at each publish. Open refuses if `B` is not above it.
- **Cost:** 8 bytes. This also protects more than the old rule: each publish works like a seal. With it: 0 cases in 138,312 damage tests, and no false refusal in the 1,246,747 crash runs.

---

## 2. Ambiguous rules, with proposed wording

| # | Unclear now | Proposed wording |
|---|---|---|
| 1 | Purge step 5 needs "every data file is listed". A flush that runs at the same time has a new file that is not listed yet. The check met this 23,603 times. If it counts as an error, a purge never ends under load. | "Every data file is listed, or belongs to a flush that is running now. Otherwise wait and check again." |
| 2 | Purge steps 3 and 6: "the seq". Another flush can publish between step 1 and step 3. With the `flushed_seq` of step 3, the report was false in 10 of 69,885 runs. | "The seq of the flush in step 1." |
| 3 | Opening step 5 uses the word "publish". The normal publish adds "every mark known now", and that includes marks from the replayed log. After a failed sync this lost a row (6 of 69,703 runs). | "Write the manifest that was read, byte for byte except epoch, generation and next file number. Do not add marks from the log." |
| 4 | "Disk full" in the committer's own files (`MANIFEST.tmp`, a new log) has no rule. | "Delete the file. Change nothing in memory: the old snapshot, `flushed_seq` and marks stay. Try again later. If a new log cannot be created, the memtable is not sealed." With this rule: 0 failures in 122,099 runs with a much fuller disk. Without the restore: 238 in 68,258. |
| 5 | A flush worker with a full disk. "The engine continues", but no flush can finish. After 2 sealed memtables, writers wait forever, and deletes wait too. (Reasoning.) | "While the last flush failed with a full disk, writes get `resource_exhausted`. The flush is tried again on each write, at most once per second." |
| 6 | D20 promises "purged after 7 days". A dropped collection has no marks, so no age rule finds it. (Reasoning.) | "A dropped collection is removed by the merge queue when its drop is older than the purge age." Store the time of the drop. |
| 7 | The copy of a backup has the same database id, secret bytes and file numbers. A file from one folder passes all checks in the other. (Reasoning.) | "The copy gets a new branch number in its manifest and in every new file. Files that existed before keep theirs." Or state it as a known limit. |

**One known limit to write down:** if other programs fill the disk, open still fails at step 6, because it must write the log's rows. A read-only open would solve it. A sentence in section 15 is enough for v0.1.

---

## 3. The seven new parts

| Part | Result |
|---|---|
| 1. Marks only in the manifest | **Holds**, with findings 1, 2 and 10 fixed. Crossed flushes and merges never lost a mark. Storing only marks up to `flushed_seq` also gave 0 failures (63,211 runs). |
| 2. Late marks are copied at publish | **Holds.** Both copies are needed: without them, 9,858 failures in 66,197 runs (flush) and 3,699 in 66,606 (merge). |
| 3. Open writes the manifest again, then deletes orphans | **Holds**, also with failed syncs. Without the rewrite: 8 refusals in 73,262 runs. |
| 4. First group in the log header, oldest live log in the manifest | **Holds**, with finding 5 fixed. |
| 5. Two sealed memtables, flushes in order | **Holds.** Out of order: 157 failures in 69,711 runs. |
| 6. Purge in the merge queue, graphs published later | **Holds.** No false report in 65,606 purges. The file check is a real second safety net. |
| 7. `fcntl` lock and a table | **Holds for a child process.** Finding 9 for the rest. |

## 4. Can the model still find each fault?

I removed one rule at a time from the fixed text.

| Rule removed | Failures | Runs |
|---|---:|---:|
| Old log synced at rotation | 10,622 | 65,973 |
| Header and folder synced at rotation | 11,233 | 66,420 |
| Manifest names the oldest live log | 352 | 70,626 |
| Log synced before a publish (removed completely) | 324 | 70,585 |
| `flushed_seq` changes only at a flush | 3,972 | 65,343 |
| Schemas as of `flushed_seq` | 4,865 | 66,076 |
| Second check by the committer | 1,829 | 68,944 |
| Complete rows in the log | 3,915 | 66,580 |
| File numbers also from the folder | 1,972 | 70,977 |
| One job at a time in the merge queue | 1 | 69,518 |
| Purge checks its files, **and** workers delete failed files | 16 | 68,486 |
| Empty manifest first, **and** rewrite at open | 7,389 | 72,313 |

**For your planted bugs:** three of them need care.
- "No empty manifest first" alone cannot fail. The rewrite in step 5 covers it. Plant both together.
- "No file check in purge" alone cannot fail. Plant it together with "the worker leaves its failed file".
- "Two jobs at once" failed only once in 69,518 runs. It needs its own directed test.

**Heavier runs with the fixed text:** 57,470 runs with a crash in 80% of the opens, and 55,491 runs with 5 times more failed syncs. 0 failures.

---

## 5. What the model does not cover

- **No real power cut and no real file system.** Only the lock test used the real OS.
- **No real threads.** Flush, merge and commit change places only between whole steps. Races inside a step need the race detector.
- **Searches, old snapshots, the link to an older version, and held files.** Purge step 4 is not modelled.
- **Budgets, the queue limit, the 64 MiB limits and the purge age clock.**
- **Not modelled:** short writes, read errors, damage in segments, graphs or the manifest, text fields, `add_field`, `salvage`, `import`.
- **Btrfs** can return to old content after a failed sync. The model keeps the new content in the cache.
- **The model shares my understanding of the text.** If I misread a rule, the model has the same error. The second author for the crash checker (stage 2) is therefore important.

The model is in the scratch folder and may be deleted:
`/private/tmp/claude-501/-Users-mehak-Desktop-Personal/07e53cea-6a35-46aa-98b3-add0fafbfaf9/scratchpad/review-storage/d2/`
(`m.py` model, `fixed.py` fixes, `off.py` one rule removed, `rot2.py` damage, `script_backup.py`, `script_drop.py`, `lock3.py`).
