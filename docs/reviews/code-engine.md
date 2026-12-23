# Review of the engine, v0.1

Code: `src/engine/*` at commit `d23b33e` (v0.1), about 6,200 lines. Worktree: `build/wt-review-engine`.
Machine: a Mac with other builds running, load average 20 to 150. All times are "under load".
Words: **reproduced** means that I ran it and saw it. **Read** means that I only read the code.
All probes are in `<scratch>/review-engine/probes`.
`sh build.sh NAME [fast|debug|tsan]` builds one. That folder is temporary, so the steps are also written here.

## Result in short

I found no lost row, no invented row and no wrong search answer.
The order of disk operations held in 12,000 lives with 1 to 3 faults each, with 5 clients at once.
The faults are at the limits: open files, memory, a disk that was full, and a `close()` after a failed sync.

| # | Rank | Finding | State |
|---|---|---|---|
| H1 | high | The number of segments is limited by the open files (256 on macOS). Then the database cannot be opened | reproduced |
| H2 | high | A small `set` can load up to about 40 GB on the committer before it is refused | reproduced with 1 GB |
| H3 | high | A small `get` or `list` can build an answer of about 40 GB | `get`: reproduced with 1.6 GB. `list`: read |
| M1 | medium | Puts are refused for ever after a full disk, also when the disk is free again | reproduced |
| M2 | medium | Dropping a collection does not free the memory budget. Puts stay refused | reproduced |
| M3 | medium | `close()` returns ok although the sync of confirmed `os` writes has failed | reproduced |
| M4 | medium | The epoch goes up by 1, not by a random step | reproduced |
| M5 | medium | An exception in `open` makes every later `open` of this folder wait for ever | reproduced |
| M6 | medium | Failed allocation in the committer ends the process | reproduced |
| M7 | medium | A put uses up to 10 times its size in memory before the budget is asked | reproduced |
| M8 | medium | The unknown names of a filter cost names x rows: 45 s for one search | reproduced |
| M9 | medium | 32 of 81 wrong changes are noticed by no test of `test_engine` | reproduced |
| L1 to L10 | low | See below | mixed |

## High

### H1. Open files (reproduced)
Where: `store/segment.h` (`SegmentReader` keeps its file open), `flush.cpp:46` to `:52`.

Each open segment holds one file handle. A shell on macOS allows 256 (`ulimit -n`).

Case 1, `fd.cpp`:
1. `ulimit -n 256`.
2. Create 1,000 collections. API.md section 8 allows them. Put one row into each.
3. Call `flush()`. It fails: `create 00000254.seg: Too many open files`. The engine is read-only.
4. Open again. It fails with `io_error`, each time. At this limit nobody can open the database any more.

Case 2, `cycles.cpp`: open, put one row, close, and again. Each cycle leaves one more segment. Cycle 251 cannot open.

Merges will help case 2. They cannot help case 1, because a segment belongs to one collection.
A part of this is a separate fault: `write_new_segment` handles a failed **create** like a failed write and stops all writing.
Nothing was written, so DESIGN section 4 gives no reason for it. `pairs.cpp` part C shows it with one failed create.
Its comment in `flush.h:17` is also wrong for this case.

Proposal:
1. Open the text part of a segment only while a text is read, or keep a small cache of handles.
2. Raise the soft limit at open (`setrlimit`) and refuse clearly if it is too low.
3. A failed create is not a failed write: delete the name, go on, try again later.

### H2. A small `set` uses unlimited memory and blocks every writer (reproduced)
Where: `group.cpp:221` to `:244`, the check is at `group.cpp:154`.

`evaluate(SetCall&)` loads all complete rows. Only then `offer()` compares the sum with 64 MiB.
A `set` may name 10,000 rows, and one row holds up to 4 MiB of text.

Steps (`bigset.cpp`): put 250 rows with 4 MiB of text, budget 256 MiB, flush. Then `set` one metadata key on all 250 rows.

| | |
|---|---:|
| Answer | `too_large`: "needs 1048586407 bytes" |
| Time | 18,992 ms |
| More heap than before | 2,578 MiB |
| A delete of another client waited | 18,884 ms |

Proposal: stop when the sum passes 64 MiB. `evaluate(RemoveWhereCall&)` at `group.cpp:267` does it already.

### H3. A small `get` or `list` builds an answer without a limit (reproduced)
Where: `snapshot.cpp:45` to `:62`, and `list_rows` below it.

Steps (`misc.cpp`): one row with 4 MiB of text, budget 256 MiB. `get` with the same id many times:

| Ids | More heap | Time |
|---:|---:|---:|
| 50 | 200 MiB | 104 ms |
| 200 | 800 MiB | 1,014 ms |
| 400 | 1,600 MiB | 2,138 ms |

It grows in a straight line. The limit is 10,000 ids, so a request of about 40 KB can ask for 40 GB (computed, not run).
I measured only `get`. For `list` I only read the code: it needs 10,000 different rows with large texts.
In the server this ends the process. API.md section 8 has no limit for an answer.
Proposal: a limit in bytes for one answer. `list` can end its page early, because it has `next`. `get` returns `too_large`.

## Medium

### M1. Puts are refused for ever after a full disk (reproduced)
Where: `committer.cpp:42`, `:62`, `:168`, `:177`.

Steps (`diskfull.cpp`):
1. A put is refused for memory. So `memory_is_short_` is true, and a flush is wanted.
2. The disk is full. The seal cannot create the new log, and `disk_full_` becomes true.
3. The next put is refused by `disk_full_` before the group sees it. So `memory_is_short_` becomes false.
4. Nobody wants a flush any more. Nobody clears `disk_full_`.

30 s after the disk was free, a put still got "the last flush met a full disk". The engine had tried once.
DESIGN section 4 says that it tries again "at most once per second". An explicit `flush()` repairs it.
Proposal: while `disk_full_` is true, `wants_flush()` is true.

### M2. A drop does not free the budget (reproduced)
Where: `committer.cpp:168`: `memory_is_short_ && memtable_bytes_ > 0`.

Steps (`stuck.cpp`): fill a budget of 32 MiB with one collection, drop it, put 200 rows into another collection.
The puts were refused for 20 s, then I stopped. `stats()` still showed 24.9 MiB in use. After `flush()` it was 0.0 MiB.
The memory of the dropped rows is in the memtable until a flush, but the drop makes `memtable_bytes_` 0, and then no flush starts.
Proposal: count the memory that a flush would give back, also for dropped collections.

### M3. `close()` says ok although writes are not safe (reproduced)
Where: `jobs.cpp:40`.

Steps (`pairs.cpp` part D, with `SLOW=1`):
1. Put with `os`. The answer is ok.
2. Wait 1.5 s. The timed sync fails, and the engine is read-only.
3. `close()` returns **ok**. Without the wait, `close()` returns `io_error: sync 00000001.wal: sync failed`.

The caller is never told that the disk may not have its row.
Proposal: `close()` returns the reason of `Health` if the engine is read-only.

### M4. The epoch goes up by 1 (reproduced)
Where: `recovery.cpp:193`. Six opens gave the epochs 1, 2, 3, 4, 5, 6 (`epoch.cpp`).
DESIGN lines 100 and 139 ask for a random step of 1 to 1,048,576, and give the reason:
after a backup is opened on the same disk, old groups of the original could look valid. Then old data comes back.
v0.1 has no backup yet. Fix this before backup ships.

### M5. An exception in `open` blocks the folder (reproduced)
Where: `database.cpp:128` to `:136`.

Steps (`oom.cpp open`): one `std::bad_alloc` inside `open`, which the caller catches. The second `open` of the folder still waited after 10 s.
`folders.remove(key)` runs only for a `Status`. The next caller waits in `get_or_claim`.
Proposal: an object that removes the claim in its destructor.

### M6. A failed allocation in the committer ends the process (reproduced)
Steps (`oom.cpp bigset`): allocations above 1 MiB fail, and a `set` needs one. Result: `std::terminate`, exit code 134.
On macOS this is rare, because the system gives memory that it does not have. On Linux with a memory limit it is real.
A failed allocation in the thread of the caller goes to the caller, and a flush with a limit of 256 KiB worked.
Proposal: decide it and write it in DESIGN section 8. Ending the process loses no confirmed data. It makes H2 worse.

### M7. Memory of a put before the budget is asked (reproduced)
Where: `prepare.cpp` runs in the thread of the caller. `waiting_bytes()` at `group.cpp:99`.

`clientmem.cpp`: one put with 56 MiB of short different words. The heap goes from 56 to 600 MiB.
Four such clients: from 225 to 2,089 MiB, with a budget of 256 MiB. All four were refused, but only after this.
The queue limit of 128 MiB counts two times the stored bytes, and not the words (read).
Proposal: reserve before the words are cut, for example 12 times the text bytes, and give the rest back.

### M8. The unknown names of a filter (reproduced)
Where: `matching.cpp:12` to `:33` and `:73`. The code reads every visible row once for each name. CODE_RULES rule 8 asks for `n log n`.

200,000 rows, one `or` of `exists` with names that no row has (`work.cpp filter`):

| Names | `list` | `search` |
|---:|---:|---:|
| 1 | 8 ms | 61 ms |
| 10 | 25 ms | 565 ms |
| 100 | 174 ms | 4,447 ms |
| 1,000 | 1,710 ms | 45,373 ms |

The time limit works: with 100 ms, the search ended after 100 ms. The library sets no limit by default.
Proposal: one pass over the rows. For each row, look up its keys in a sorted list of the names that are still open.

### M9. Wrong changes that no test notices (reproduced)
See "The tests themselves" below. Two of them are serious, and I proved their effect with `survivors.cpp`:

| Wrong change | Effect | Unchanged engine |
|---|---|---|
| The line `queued_bytes_ -= answered` is gone (`jobs.cpp`) | After 128 MiB of writes, every writer waits for ever | 60 puts of 4 MiB: ok |
| The worker does not call `wake_flush_callers()` after an error (`jobs.cpp`) | `flush()` returns after 60,010 ms | 1,508 ms, of which 1,500 ms are my pause |

## Low

- **L1. Deletes wait behind a put (reproduced).** `committer.cpp:46`. The queue has one order. If a put at the front waits for a flush, a later delete waits too.
  A delete alone took 0 ms. Behind a waiting put it took 4,900 ms, with a flush that I made 5 s long.
  DESIGN line 226 says "Deletes go on". Proposal: let deletes pass a put that waits, or change the sentence.
- **L2. Data race on the epoch (proved in a changed copy).** `committer.h` `epoch()` is read by `stats()` in any thread, while `publish_manifest` moves a new manifest into `manifest_`.
  The value is the same, so nothing wrong was seen. It is undefined behaviour in C++.
  The race detector is silent here, because it does not see the copy of a whole struct (12-line proof: `race2.cpp`).
  With one extra line in a copy, `manifest_.epoch = same`, it reports the race at once. Proposal: a constant member, set at open.
- **L3. `stats()` can show `durable_seq` above `seq` (reproduced).** `committer.cpp:104` stores it before `publish_view()`. 4,289,576 of 34,124,057 reads.
- **L4. `open` during a `close` can return a handle that does not work (reproduced).** 5 of 300 tries: `open` was ok, and then the put said "the database is closed".
  The cause is the moment between `closed.exchange(true)` and `set(key, nullptr)` in `database.cpp`. Proposal: do both steps under the lock of `OpenFolders`. To swap the two lines is not enough: a second `close()` would then remove a newer handle.
- **L5. The flush worker still writes and syncs after the engine stopped (reproduced).** `pairs.cpp` part B: after a failed log sync, 3 writes and 1 sync of `00000003.seg` followed.
  DESIGN section 4 says "calls no further sync". No manifest names that file, so I see no harm. Proposal: change the sentence, or look at `Health` before the sync.
- **L6. Memory that the budget does not count (reproduced, `mem.cpp`).** A flush needs up to 221 MiB more for a memtable of 120 MiB. 1,000 collections take 3 to 4 MiB.
- **L7. Work on the committer (reproduced).** One `os` put takes 0.24 ms with 1,000 collections and 0.02 ms with one.
  `add_field` takes 20 ms for 100,000 rows, and all writers wait for it. For 10 million rows that is about 2 s (computed).
- **L8. The author's checker with `--threads` fails on the unchanged engine (reproduced).** Two faults of the checker, not of the engine:
  it reports "list failed: the machine has stopped" when a thread reaches the planned crash during a read.
  It also hangs, because its clock stands still and the engine waits for the time of the next try.
  And `test_model` is red on v0.1 (2 of 17 cases), because `check()` is not built.
- **L9. Wrong comments (read).**
  `snapshot.h:51`: a filter on an undeclared field gives `kNotFound`, not `kInvalidArgument`.
  `jobs.cpp:12`: the committer uses the steady clock, not the wall clock.
  `committer.h:7`: "One thread at a time uses this class" is false for `epoch()` and `view()`.
  `flush.h:17`: it does not say that a failed create ends the writing.
- **L10. Hard to follow for a beginner (read).**
  `committer.cpp` has 15 `VW_PLANT` switches. Five of them are inside `publish_flush`, the most important function, between the real steps.
  Proposal: one line above each function that lists the real steps, and switches only at the start of a line.
  `committer.cpp:48` has 164 characters. `recovery.cpp:248` has two empty lines.
  The file `jobs.cpp` needs a small picture of the four stages (`kNone`, `kReady`, `kBuilding`, `kBuilt`) and of who changes them.
  I found no dead code. `Segment::in_use`, `has_dropped_field`, `file_bytes` and `check_all` have only tests as callers until merges arrive.
  `tools/check_rules.py` says "0 problems".

Also read, not run:
- The constructor of `Jobs` and of the pool ends the process if a thread cannot start.
- `Options` are not checked, for example `flush_bytes = 0`.
- Recovery reserves the stored bytes, but not the words.
- A child of `fork` that calls `open` can wait for ever, if another thread held the lock of `OpenFolders` at the fork.

## What held

| Check | Size | Result |
|---|---|---|
| `test_engine`, fast | 149 cases | passed, 8.7 s |
| `test_engine` with the race detector | 149 cases | passed, 133 s |
| `test_engine` with the memory checker | 149 cases | passed, 559 s |
| Stress: 5 writers, 3 readers, 1 thread that creates and drops collections, random pauses, reopen | race detector: 3 seeds, 90 s each, 44,061 writes, about 149,000 reads | 0 faults, 0 warnings |
| The same with the memory checker | 60 s, 4,699 writes | 0 faults |
| Faults with threads: 5 clients, 1 to 3 faults in each life (sync, write, stop), then a power cut or a kill, then a check of every row against `seq` | 3,149 seeds with 4 lives each. 12,524 of the 12,596 lives ended read-only. In 3,034 cases a fault also stopped an open, and the next open worked | 0 faults |
| The same with the memory checker | 100 seeds | 0 faults |
| Answers against my own exact program: 3 metrics, filters, hybrid, 3 text fields, totals, `expected`, `unknown_fields`, `list`, up to 83 segments and 3 memtables, replaced and deleted rows, schema changes, reopen | 441,519 searches, 49,123 lists | 0 wrong |
| Equal vectors get equal scores, and ties are in the order of the ids | 3 metrics, 8 sizes | 0 wrong |
| Graphs that I put into the manifest by hand, 2 x 20,000 rows, deleted and replaced rows | 8,640 searches against `exact` | 0 wrong scores, counts or orders. Lowest recall in a group of 60 searches: 0.950 (dot product, `effort` 64) |
| `fork` while a writer and flushes run | 120 children | no hang, no lost row |
| Largest schema: 16 vectors, 256 texts, 256 fields, two collections | flush, open, search | ok |
| Reserved bytes against the real heap, sealed segments | 7 shapes | 0.96 to 1.00 |

By reading I found these correct: the wake-ups of `Jobs` for write, flush and stop; the promise that moves out before the answer;
the order of publishing against DESIGN section 6; old snapshots; a dropped collection with a waiting flush.

Pairs of faults (`pairs.cpp`):
- The sync of the worker fails while the committer writes a group: the caller gets `outcome_unknown`. No sync follows. After a reopen both rows were there.
- The sync of the log fails while the worker writes: both callers get an error, and nothing is published.

Work limits that are fine (`work.cpp`):

| Work | Time |
|---|---:|
| Put of 10,000 rows with one id | 22 ms |
| 10,000 puts of one row (`os`) | 563 ms |
| Create 1,000 collections | 102 ms |
| 1,000 schema changes (`add_vector` and `drop_vector`) | 160 ms |
| `in` with 10,000 values on 200,000 rows | 21 ms |
| `or` of 1,000 `eq` on 200,000 rows of a memtable | 1,690 ms |
| Search over 2,000 segments of one row | 1 ms |
| Put of 4 MiB of different words | 118 ms |

## The tests themselves

I made 81 wrong changes in a copy, one at a time, and ran `test_engine` (fast) for each. The planted bugs of the author are not in this number.

| Result | Changes |
|---|---:|
| A test failed | 46 |
| `test_engine` did not end (limit 150 s, 9 s is normal) | 3 |
| **No test noticed it** | **32** |

The changes that made it hang: "failed open keeps the claim", "flush() waits through failures", "second sealed memtable not offered".

Then the crash checker ran 1 minute for each unnoticed change (one client, all shapes, 904,638 runs in all).
It noticed **0 of 32**. In my copy the checker skips `check`, `merge`, `purge` and `backup`, which v0.1 does not have.
The unchanged copy passed `test_engine` and the checker before and after.

The checker uses manual mode, so it never uses the queue, the threads or the waits. That explains many of these lines.

| Unnoticed change | File | Runs of the checker | Effect (read, if I give no number) |
|---|---|---:|---|
| no health check between write and sync | `committer.cpp` | 37,985 | A sync can follow a failed sync of the worker. Needs two threads |
| no health check before the group | `committer.cpp` | 44,716 | A group can be written after a failed sync of the worker. Needs two threads |
| durability answer ignores earlier syncs | `committer.cpp` | 32,533 | An `os` write that changes nothing says `os`, although all is on the disk. Harmless |
| age counts from the newest delete | `committer.cpp` | 25,621 | The purge age can be passed without a flush. **A test is missing** |
| age not reset by a seal | `committer.cpp` | 32,679 | Too many flushes |
| full disk at the seal is not remembered | `committer.cpp` | 30,836 | Puts go on after a seal that failed. **A test is missing** (see M1) |
| flush_error stays after a good flush | `committer.cpp` | 26,884 | Puts are refused where they should wait. **A test is missing** |
| missing file counts as refused delete | `flush.cpp` | 26,966 | The list of files to delete never gets empty |
| worker writes after the engine stopped | `flush.cpp` | 29,779 | See L5 |
| disk check forgets the group so far | `group.cpp` | 26,618 | A group of many puts can use the space that is kept free. **A test is missing** |
| puts use the memory kept for merges | `group.cpp` | 43,722 | Deletes and merges have no memory when the budget is full. **A test is missing** |
| group forgets a delete | `group.cpp` | 37,691 | No wrong count, because a later step counts again. I looked no further |
| large request never enters the queue | `jobs.cpp` | 33,927 | Only a put within 128 bytes of the 64 MiB limit would wait for ever. A smaller one worked |
| queue bytes never go down | `jobs.cpp` | 31,742 | **All writers wait for ever after 128 MiB. A test is missing** |
| read-only committer spins | `jobs.cpp` | 31,539 | I found no effect (0.00 s of processor time) |
| worker error wakes no flush caller | `jobs.cpp` | 30,038 | **`flush()` returns after 60 s. A test is missing** |
| worker retries without a pause | `jobs.cpp` | 26,784 | More than one try per second on a full disk. **A test is missing** |
| seal retried without a pause | `jobs.cpp` | 21,491 | The same for the seal. **A test is missing** |
| committer sleeps through the retry time | `jobs.cpp` | 38,302 | The next try of a flush can come up to 60 s late. **A test is missing** |
| mark time of rows that were gone stays | `state.cpp` | 34,677 | A purge would come too early |
| sealed memtable keeps the large reservation | `state.cpp` | 21,317 | Up to 5 times too much memory stays reserved until the flush ends |
| copied marks have no time | `state.cpp` | 14,522 | **Deleted rows of a flush would never reach the purge age. A test is missing** before purge ships |
| dropping a vector field is no removal | `state.cpp` | 15,467 | Bytes of a dropped field would stay longer than the purge age. A test is missing |
| totals of a dropped field stay | `state.cpp` | 16,154 | A number stays in memory. Harmless, because field numbers are never used again |
| epoch of the logs is ignored | `recovery.cpp` | 14,195 | After an open that did not finish, an epoch can be used twice. **A test is missing** |
| log without a manifest entry accepted | `recovery.cpp` | 12,467 | Damage is not seen at open. **A test is missing** |
| orphan that stays is forgotten | `recovery.cpp` | 19,221 | The file goes away at the next open |
| gap in the seqs of the log accepted | `recovery.cpp` | 26,808 | Damage is not seen at open. **A test is missing** |
| failed open leaves its segments | `recovery.cpp` | 30,141 | The files go away at the next open |
| close does not reserve the folder | `database.cpp` | 32,291 | `open` during a `close` can return the old handle, see L4 |
| kept memory without the part for deletes | `shared.h` | 23,268 | Deletes can be refused when the budget is full. **A test is missing** |
| last error replaces the first reason | `shared.h` | 34,257 | The error text names a later error |

The text of every change is in `mutate.py`, and the results are in `mut-results.txt`, `mut-results2.txt` and `crash-results.txt`, one folder above the probes.

**The race detector on this Mac does not see copies of whole structs.** `race2.cpp` has 12 lines: a race on one field gives 1 warning, a race on a struct copy gives 0.
So "0 warnings" is weaker than it looks. Proposal: say so in DESIGN section 16, and run the thread tests on Linux too.

## Not looked at

- Merge, purge, backup, check and salvage: they are not in v0.1.
- A real power cut, and a real full disk. All faults are from the simulated disk.
- Linux.
- Graphs that the engine builds itself. My graphs were added by hand.
- More than 200,000 rows, and a log of 256 MiB.
- The code of `wal`, `store`, `index`, `filter` and `text`, except where the engine calls it.
