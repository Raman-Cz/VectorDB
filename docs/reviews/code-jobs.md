# Review of merge, purge, graph jobs, backup, check and salvage

Code: `src/engine/{merge,jobs_merge,jobs,file_hold,backup,target_folder,read_only_fs,check*,salvage*,segment_graph}*` and `src/wal`, commit `f424cf6`. Worktree: `build/wt-review-jobs`.
Machine: a Mac with other builds running, load average 65 to 380. All times are "under load".
Words: **reproduced** means that I ran it and saw it. **Read** means that I only read the code.
All probes are in `<scratch>/review-jobs/probes`.
`sh build.sh NAME` builds one. That folder is temporary, so the steps are also written here.

## Result in short

In my runs, no crash, no full disk and no order of jobs lost a row, brought a row back, or left deleted bytes after a finished purge.
The two serious faults are a log that somebody shortens from outside, and a purge that never ends. I reported both early, and main has accepted them.

| # | Rank | Finding | State |
|---|---|---|---|
| H1 | high | A newest log that is shortened or deleted from outside loses confirmed rows. Open, `check()` and salvage say nothing | reproduced |
| H2 | high | A purge never ends if the memory budget is well filled and below about 390 MiB | reproduced |
| M1 | medium | `purge()` is forgotten if the database closes or loses power before the purge publishes "started" | reproduced |
| M2 | medium | An old MANIFEST beside newer files: salvage does not name the newer segment, and open deletes it | reproduced |
| M3 | medium | Salvage says "Nothing is lost by that" about a log that is cut inside its header. All 30 rows were lost | reproduced |
| M4 | medium | 46 of 105 wrong changes are noticed by no test of `test_engine` or `test_wal` | reproduced |
| L1 to L7 | low | See below | mixed |

## High

### H1. A shorter log loses confirmed rows without a word (reproduced, reported early)
Where: `wal/reader.cpp:87` and `:235` (`check_safe_group` knows only the `durable_group` of the manifest), `salvage_logs.cpp:60` and `finish()`.

Steps (`trunc.cpp`, real disk): put 30 rows with level `disk`, one put each. `close()` returns ok. Change the newest log. Open.

| Change to the log of 135,168 bytes | Open | Salvage |
|---|---|---|
| cut to 65,536 bytes | ok, 14 rows, `dropped_file` is empty | 14 rows, 0 problems |
| cut to 4,096 bytes | ok, 0 rows, `dropped_file` is empty | 0 rows, 0 problems |
| zeros from byte 65,536 on | ok, 14 rows, `dropped_file` is set, with 0 dropped bytes | 14 rows, 0 problems |
| the newest of two logs is deleted | ok, 10 rows, `dropped_file` is empty | 10 rows, 0 problems |

`check()` said ok each time. Rows that a lost delete had removed come back in the same way (`salv.cpp`, seed 623 round 6).
The cause must come from outside: an interrupted copy, a sync tool, a file system repair, or a drive that lies about a flush. No simulated crash caused it.
DESIGN line 138 says that the limit is "the last group of a busy log". It is every group since the last publish, up to 256 MiB of log.
Proposal:
1. `close()` publishes the manifest once more with the group of its seal. A shorter log is then refused.
2. After a crash there is no seal. Then `RecoveryReport` and salvage say that the log has no proved end.
3. Correct DESIGN line 138.

### H2. A purge that never ends (reproduced, reported early)
Where: `merge.cpp:83` reserves the size of the whole segment. `shared.h:102` to `:107` keeps free only one fifth of the budget plus 1/64.

Steps (`budget.cpp`, threads, default sizes): put vectors of 768 numbers until puts are refused, `flush()`, delete one row, `purge()`, wait 45 s.

| Budget | Largest segment | Purge |
|---:|---:|---|
| 64 MiB | 49.5 MiB | not complete, the deleted id is in the segment |
| 128, 256, 384 MiB | 77.6 MiB | not complete, the deleted id is in the segment |
| 448 MiB | 77.6 MiB | complete |

A flush writes one segment from a memtable of 64 MiB. It does not keep the limit `max_segment_bytes()`, which is one fifth of the budget.
Only `job_error` says it: "memory budget is full: 315674122 of 402653184 bytes are used, 81393953 more are needed".
The age rule uses the same job, so deleted bytes also stay after 7 days (read). With 169 of 256 MiB in use, or with rows of text, the purge was complete. The limit of 390 MiB is computed from 5 x 77.6 MiB. I ran 384 and 448.
Proposal: a rewrite for a purge may go over the budget by one segment, or a flush splits its segments at `max_segment_bytes()`.

## Medium

### M1. A purge is forgotten at a close or a crash (reproduced)
Where: `jobs_merge.cpp:44` keeps the target only in memory. `committer.cpp:20` restores it only from `purge_started` in the manifest.

Steps (`purgeclose.cpp`): put 20 rows, flush, delete one, `purge()` returns target 22. Do 0 to 3 steps of the purge. Then `close()` or a power cut. Open.
Result: 5 hours later (simulated clock) `purged_seq` is still 0 and the deleted text is on the disk. The same on a real disk with threads after 8 s (`cases.cpp` part 2). `job_error` is empty.
After 4 steps the bytes are gone, but `purged_seq` stays 0. After 5 steps the purge goes on correctly.
A client that waits for `purged_seq >= target_seq` (API.md line 196) waits for ever. The bytes stay until the age rule, 7 days.
The test "a purge that a crash has stopped goes on after the open, if it had begun to delete" knows this limit. DESIGN section 12 and API.md do not say it.
Proposal: write the target into the manifest or the log before `purge()` answers. The smallest repair is one sentence in API.md: "after a restart, ask again".

### M2. A manifest that is older than the files (reproduced)
Where: `salvage_source.cpp:95` takes only the segments that the manifest names. `recovery.cpp:212` deletes the others.

Steps (`cases.cpp` part 1): backup at 10 rows, 90 more rows, `flush()`, `close()`. Copy all files of the backup over the database folder.
- Salvage: 10 rows, 0 problems. The segment with the 90 newer rows lies in the folder, and no line names it.
- Open: ok, 10 rows, `removed_orphans` 1. The newer segment is now deleted for ever.
If only MANIFEST is old, salvage reports a gap in the logs, and open refuses. That is right.
A crash also leaves segments that no manifest names, so salvage cannot know which case it is.
Proposal: salvage names each such segment with its row count and newest seq. Open does not delete one whose newest seq is above the last seq of the log.

### M3. A wrong sentence in the salvage report (reproduced, being fixed)
Where: `salvage_logs.cpp:31`. Steps: as in H1, but cut the log to 2,048 or 0 bytes. Open refuses the folder, which is right.
Salvage gives 0 rows and says "bytes 0 to 4095 (the header) are damaged. Nothing is lost by that". All 30 rows are lost.
Proposal: if the file ends inside the header, say "the file has only N bytes. Lost: requests, and nobody can tell how many".

### M4. Wrong changes that no test notices
See the table below. The first four to close: a hold that wakes nobody, a read-only engine that answers no hold, a failed job without a wait, and a target behind a link.

## Low

- **L1. One flipped bit can lose rows silently if MANIFEST is also gone (reproduced, `salvflip.cpp`).** 1 of 112,803 flips without a manifest: byte 6642, bit 5 of `00000013.seg`, in the footer.
  The section `ids.starts` looks shorter, so the segment has fewer rows. The report says "The list of the sections in it is usable". Where: `segment_remains.cpp:109`.
  Proposal: compare the row count with the length of the section `rows` and of `metadata.starts`.
- **L2. Files of two databases without a manifest (reproduced, 1,194 runs, not judged row by row).** `salvage_source.cpp:86` takes the database with the most files. No line says that there were two, or which one was taken.
- **L3. A backup uses more memory than the budget (reproduced, `mem.cpp`).** The heap went to 357 MiB with a budget of 256 MiB, and 150 MiB were in use before. The copy is opened with a second full budget (`backup.cpp`, `open_and_check`).
  A purge (206 MiB), a check (205 MiB) and a salvage (245 MiB) stayed below 256 MiB.
- **L4. Salvage always uses the default budget of 4 GiB (read).** `salvage_writer.cpp:29`. A caller cannot raise it, so a database made with a larger budget can be too large for its own salvage.
- **L5. Bytes that `check()` does not cover (reproduced, harmless).** The zeros behind each log group (35,083 and 27,192 flips) and the 13 bytes of `LOCK`. No reader uses them. DESIGN could say it.
- **L6. A manifest with right checksums and a wrong default vector field passes `check()` (reproduced, `crafted.cpp`).** 10 of 7,950 crafted files. I looked at 7: a search without a field name says "no default vector field", or takes another field. Only somebody who writes checksums can cause it.
- **L7. The purge age is calendar time (reproduced, `bak.cpp`).** DESIGN line 298 says that it "counts only while the database is open". With 8 open hours a day the bytes were gone after 7 days, not after 21.
  For the user this is the better rule. Proposal: correct the sentence.

## The tests themselves

105 wrong changes, one at a time, each with all of `test_engine` (without the speed tests), and `test_wal` for `src/wal`. The unchanged copy was green.
59 were noticed, and I looked at the failing test of each. All 8 of `src/wal` were noticed. **46 were not.**
Each unnoticed one then ran for 1.5 minutes in `crash_runner` with all shapes, 221,614 runs together. The checker noticed 1 of them.
"None" means that my probe saw no difference. "Second guard" means that another check stops the same fault first.

| Wrong change | File | Runs of the checker | Effect |
|---|---|---:|---|
| a level without eight blocks the next | merge.cpp | 8910 | Large segments are not merged while a smaller level has 1 to 7 segments (read) |
| merge does not look at the disk | merge.cpp | 8862 | A merge can take the space that is kept for deletes (read) |
| age is looked at only each hour | jobs_merge.cpp | 8491 | The purge age is seen up to 1 h late instead of 1 min (read) |
| purge is not looked at every 50 ms | jobs_merge.cpp | 8776 | A purge ends later (read). No difference in `effects.cpp` |
| committer spins while a job runs | jobs_merge.cpp | 8385 | None seen: a graph build used 2.55 s CPU, unchanged 2.69 s |
| failed job gets no wait | jobs_merge.cpp | 8249 | **Serious.** 421,858 reads in 4 s for a job that fails, unchanged: 4 reads |
| waits of old jobs pile up | jobs_merge.cpp | 6017 | A small list grows (read) |
| read-only engine answers no hold | jobs.cpp | 5936 | **Serious.** On a read-only engine, `backup()` and `check()` gave no answer in 20 s |
| a hold wakes nobody | jobs.cpp | 5888 | **Serious.** `backup()` on an idle engine gave no answer in 20 s, unchanged: 1 ms |
| publish of a flush starts no look for merges | jobs.cpp | 5589 | A merge starts after 1,012 ms, unchanged: 26 ms |
| merges run while a purge waits | committer_jobs.cpp | 5427 | A purge ends later (read) |
| merge of a dropped collection | committer_jobs.cpp | 5450 | Wasted work, the result is discarded (read) |
| full disk makes a merge wait an hour | committer_jobs.cpp | 5508 | After a full disk, a merge waits up to 1 h instead of 1 min (read) |
| purge skips dropped fields | committer_jobs.cpp | 2742 **noticed** | **Serious.** Values of a dropped field stay after a finished purge (the checker says it) |
| folder of the copy not synced before MANIFEST | backup.cpp | 6062 | A power cut can leave a MANIFEST whose files are missing. Open refuses it (read) |
| seq of the copy not compared | backup.cpp | 5886 | A second guard: a copy that ends too early is accepted (read) |
| error of closing the copy is lost | backup.cpp | 5547 | `backup()` can say ok after a failed sync of the copy (read) |
| second look for an empty target is gone | target_folder.cpp | 5559 | Two backups to one folder can mix (read) |
| locked target leaves the new folder | target_folder.cpp | 5891 | An empty folder stays (read) |
| name of the target not synced | target_folder.cpp | 6619 | After a power cut, a finished backup can be gone (read) |
| give_up does not make the delete of MANIFEST safe | target_folder.cpp | 6870 | After a power cut, a refused copy can look whole (read) |
| give_up deletes files of others | target_folder.cpp | 8964 | **Serious.** A failed backup deletes files that somebody else put into the folder (read) |
| give_up takes the files of a new owner | target_folder.cpp | 11478 | Deletes files of a database that somebody has opened there (read) |
| give_up removes a folder of the user | target_folder.cpp | 11637 | An empty folder of the user goes away (read) |
| target is taken with its links | target_folder.cpp | 16937 | **Serious.** A link into the database is accepted as the target (`cases.cpp`) |
| graph that finds one row is good | check.cpp | 17689 | `check()` accepts a graph that finds only one of the best rows (read) |
| secret of the manifest not compared | check.cpp | 18245 | A second guard (read) |
| graph of a dropped field not checked | check.cpp | not run | Damage in a graph that nobody uses is not told (read) |
| request numbers of the log not checked | check.cpp | not run | A second guard behind the checksums (read) |
| requests of the log not read | check.cpp | not run | A second guard behind the checksums (read) |
| dropped end of a log accepted | check.cpp | not run | `check()` can accept a log with a damaged end (read). `flip.cpp`: 0 of 4,122 more missed |
| last request number not compared | check.cpp | not run | As above |
| bytes of a segment not read | segment_check.cpp | not run | None: other parts of `check()` read the same bytes. 0 of 4,122 flips more missed |
| second graph throws the first away | segment_graph.cpp | not run | With two vector fields, one graph is lost and is built again and again (read) |
| old requests are applied again | salvage.cpp | not run | None in 1,200 runs of `salv.cpp` |
| salvage does not keep the lock | salvage.cpp | not run | Somebody can open the source during a salvage (read) |
| segment written one request late | salvage.cpp | not run | **Wrong rows.** 591 of 1,200 salvaged folders are fully right, unchanged: 599 |
| bad block read not on a block border | salvage_fs.cpp | not run | After a read error, up to 4 KiB more is lost (read) |
| bad block keeps half read bytes | salvage_fs.cpp | not run | None seen: the checksum refuses the bytes |
| logs before the oldest are used | salvage_logs.cpp | not run | None seen in 1,200 runs |
| cut end: newer data not said | salvage_logs.cpp | not run | **Silent loss.** 17 of 1,200 damaged folders have a loss that nobody tells, unchanged: 7 (all H1) |
| dropped rest of a log is a problem | salvage_logs.cpp | not run | A false problem in the report (read) |
| damaged rest before another log not said | salvage_logs.cpp | not run | None seen: another line tells the gap |
| secret of another database counts | salvage_source.cpp | not run | None seen in 1,200 runs |
| no flush when the memory is full | salvage_writer.cpp | not run | A database larger than the memory cannot be salvaged (read) |
| new database not checked | salvage_writer.cpp | not run | A second guard (read) |

`target_folder.cpp` is the weakest place: 8 of its 9 wrong changes pass. Its tests need a second owner, a link, and a power cut after `give_up`.

## What held

| Question | How | Numbers |
|---|---|---|
| Are deleted bytes gone after a finished purge? | `purge.cpp`: random work; purges inside reads and backups, refused deletes, failed reads and creates, clock jumps, reopen, drop, schema change, graphs. Every file is searched for texts, ids and raw vectors | 5,599 purges, 45,580 files and 8,758,177 dead versions in the large run: 0 left |
| The same with threads | `stress.cpp`: 4 writers, 2 readers, purges, backups, checks, drops, refused deletes | 5 seeds: 209,866 writes, 30 purges, 21 backups, 38 checks, 4,494 drops: 0 faults, 0 false reports of damage |
| Does the probe see faults? | Ten planted purge faults | 8 seen. Not seen: `old_marks_stay` and `dropped_field_stays`. `bak.cpp` and `drop.cpp` test these two rules on the unchanged engine |
| Purge age and clock | `bak.cpp`: jumps of 0, -30, -400 days; open 8 h a day | gone after 7.0 days each time. A jump of +30 days: gone at once |
| Dropped field | `drop.cpp`: 40 rows, with and without a delete | 0 values left |
| Does `check()` see one flipped bit? | `flip.cpp`: one bit in each byte of each live file, two databases | 181,302 flips: 0 missed in `.seg`, `.graph` and `MANIFEST` |
| Does salvage invent, lie or write to the source? | `salv.cpp`: random damage, old files, swapped files, files of another database | 77,544 runs: 0 invented rows, source never changed. Silent only in H1, M2 and L2. Open: 0 wrong rows, apart from H1 |
| Salvage with one flipped bit | `salvflip.cpp`, with and without MANIFEST: all bits near the file ends, other bytes in steps | 251,451 runs: 1 silent (L1). Open: 0 wrong |
| Wrong fields with right checksums, large lengths | `crafted.cpp`, 6,150 of the runs with undefined-behaviour checks and a checked standard library | 7,950 files: no crash, no hang, no block above 64 MiB |
| Backup on a full disk | `bak.cpp`: 400 sizes | 240 ok and whole, 160 refused, source always fine. 25 folders stayed behind, and none of them opened with all rows |
| Backup: close, links, two at once, graphs | `bak.cpp`, `cases.cpp` | 60 closes: 59 ok, 1 "closed". A link into the database and `DB` for `db` are refused. Two at once: one ok, one `locked`. A damaged graph: the backup is ok |
| Open without a manifest | `noman.cpp` | refused, files unchanged |

## Not looked at

- A target on another disk, a real power cut, a file system other than APFS, and Linux.
- The address sanitizer: it hangs in its own start on this macOS (27.0). The thread sanitizer: I did not run it.
- Log files with a right proof and wrong content. That needs the secret. `test_wal` has tests for it.
- The default budget of 4 GiB with full memory, and merges of segments above 80 MiB.
- Graphs in `stress.cpp`: its final count was 0, so graph jobs met purges only in `purge.cpp`, in manual mode.
- A salvage of a source that another process has open. I only read `look_lock`.
- The changes after `f424cf6` (`5960ec2`, `a6eccd7`) and the repairs of H1, H2 and M3.
