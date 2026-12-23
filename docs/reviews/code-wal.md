# Review of `src/wal`

Commit `66f1539`, reviewed on 2026-12-23 in `build/wt-review-wal`. The reviewer wrote neither the code nor the tests.

**Verdict:** On the simulated disk of this commit, I found no crash that loses a confirmed group and no crash that causes a refusal.
One design rule lets confirmed groups disappear without a refusal and without a report (finding 1).
On the harsher disk of v0.1, only the fault that the coordinator already knows appears (section 1).
The code is right in every other case I compared. The tests miss some mistakes that would lose data (findings 2 to 4).

| Promise | Result |
|---|---|
| **A.** Confirmed groups survive crashes, and a crash never causes a refusal | **Holds** in 1,400,000 random runs on the disk of this commit. **On the disk of v0.1: the known refusal**, 3 times in 100,000 runs. With the new rule 2 added in a copy: 0 in 1,000,000 runs |
| **B.** Damage with a proof is refused; no wrong, repeated or missing group | **Broken in one case:** a damaged newer log file that is longer than its header (finding 1). Otherwise it holds in 1,931,920 damage cases |
| **C.** A client cannot cause a refusal or a replay | **Replay: holds** (reasoned). **Refusal: at most 1 in 52,000 for each crash**, and the guesses add up (finding 5) |
| **D.** No file breaks the process, runs very long, or takes much memory | **Memory and time hold for normal files:** 0.16 s and 75 MB for the worst 256 MiB. **Two special files break it:** a named pipe and a file with holes (finding 6) |

## 1. What was compared

I wrote my expectations before I opened a `.cpp` file. My reader, writer and checksum come from the table in `layout.cpp` and from `DESIGN.md`. They share no code with `src/wal`.

| Check | Size | Result |
|---|---:|---|
| Random engine work on the simulated disk: groups, syncs, seals, rotations, flushes, a real manifest file, full disk, failed operations, crashes, crashes during open | 1,400,000 runs, 8,400,005 opens, 6,262,244 reads, 3,672,028 crashes during an open, 1,027,679 torn ends | 0 wrong. Each read was compared with my reader and with the list of confirmed groups |
| After a killed process, unsynced groups (level `os`) are still there | 20,000 further runs, 2,584 such reads. On the disk of v0.1: 113,933 such reads | 0 wrong |
| Random damage after a crash: bits, zeros, garbage, cuts, missing, swapped, copied files | 1,931,920 cases from 48,298 states | 0 wrong answers. 1 case was a fault of my check, see below |
| Hostile files with the secret known and correct checksums | 200,000 files, and 25,000 under the memory checker | same answer as my reader each time |
| `scan_groups` against the plain definition, with nested and overlapping groups | 1,500 files, 123,465 valid groups, 82,476 candidates across a piece of 1 MiB | equal |
| `skip_zeros` against real zero bytes | 3,000 random states, up to 1 MiB; 1,000 sums up to 2^40 | equal |
| Memory checker, `tools/build.sh debug wal` | all tests, mine included | all passed, 422 s |
| Planted bugs in `src/wal` and in the test engine | 15 | the existing tests notice all 15 |

**The harsher disk of v0.1.** The merge of v0.1 (`c441a73`) was made as a tree in my scratch folder, without a commit in the worktree.
- With the code as it is, 100,000 runs gave 3 refusals and no lost group. All 3 are the known fault, for example seed 9987: "00000007.wal does not belong here: it was written as 00000004.wal".
- In a copy I added the new rule 2 of `DESIGN.md` section 5 and my fix for finding 1. Then 1,000,000 runs gave 0 wrong results. A stale header was met and ignored 48 times. In 417,880 damage cases with both rules, 0 answers were wrong.
- On this disk a file whose sync failed can show its old content after some reads. The code never gave a wrong answer from this.
- The existing log tests on this disk: 71 of 72 pass. "a disk that is full during create leaves no file, and the old log goes on" fails for 13 of its 50 seeds, because this disk can also refuse the `remove`. `create` then returns `io_error`, as `wal.h` promises. The test must accept this; the code is right.

**My driver can fail.** With a planted bug, 8,000 runs gave: header not synced 2,395 failures, folder not synced 1,397, work after a failed sync 507, after a failed write 1,089, header of another epoch as proof 49, `durable_group` too high 6,767.

**Two false alarms were mine, not the code's:**
- My first driver reported 9 lost groups in 600,000 runs. It counted groups as confirmed when an open had only *read* a manifest whose folder sync had failed. No client had an answer for them. I corrected the driver and repeated those seeds.
- One damage case returned more groups than before. A swap of two blocks had put a real block back in its own place.

## 2. Findings

| # | Severity | What is wrong | Input | Expected | Seen | How sure | Suggested fix |
|---|---|---|---|---|---|---|---|
| 1 | **High, design and code** | A log that is not the oldest, with a broken header and no valid group, is ignored (`DESIGN.md` section 5 rule 2, `reader.cpp:121`). The file length is a proof that nobody uses. The header is synced before the first group. A crash can therefore never leave a broken header in a file above 4096 bytes. The damage must hit the header and every group of the file. This is likely for a file whose content is lost, and for a small log just after a rotation. | `10.wal` with group 1, `11.wal` with groups 2 to 6, each synced. Overwrite all 24,576 bytes of `11.wal` with zeros or garbage. Test: `review finding: a zeroed newest log ...` | `damaged` | `ok`, 1 group, `next_group` 2, `dropped_file` empty, `dropped_bytes` 0. Five confirmed groups are gone, and nothing says so. | Measured. 3,000 crash runs left 301 broken headers, all in files of at most 4096 bytes. | Refuse if the header is broken and the file is longer than one block. The new rule 2 of v0.1 already says this for a header of another file, with the same reason. It should say it for every broken header. I tried it in a copy: 0 false refusals in 60,000 crash runs on the disk of this commit, and in the 1,000,000 runs on the disk of v0.1. Three existing tests then fail, because they expect the hole: "an empty or broken newest file without groups is ignored" (3 zero blocks), "a group that was copied to another block or to another file is not valid", "random damage gives a refusal ...". |
| 2 | **Medium, tests** | No test sees that `create` deletes a log that already exists. A tired engineer adds "clean up after an error" and removes a confirmed log. | Change W21 | a test fails | all pass. The test checks only the code `already_exists` (`wal_writer_test.cpp`, "every other error of create ..."). | Measured. The code is right today. | After the refused `create`, read the old file and compare its bytes. |
| 3 | **Medium, tests** | No test sees that the search misses a proof that ends exactly at the end of the file. A payload of 4,032 bytes, or 4,032 plus a multiple of 4,096, does this. If this group is the only proof, a damaged confirmed group is dropped without a refusal. | Change S1: `<=` becomes `<` in `scan.cpp:73` | a test fails | all pass | Measured. The code is right today. | In "the search finds the same groups as a simple search", end some groups at the exact end of the file. |
| 4 | **Medium, tests** | Read errors in the second phase are not tested. The test of all positions has one damaged file and it is the last one. A lost error means "no proof found", so confirmed data is dropped. | Changes R22 (file with a broken header), R33 (file behind the torn end), R30 (`size()` fails) | a test fails | all pass | Measured. The code is right today. | Add a third file behind the damaged one, add a file with a broken header, and let `size()` fail. |
| 5 | Medium, design | The secret has 128 bits, but a checksum of 32 bits uses it. An attacker needs only the 32-bit register after the secret. This one number is right for every file and every position. Guesses add up over crashes. | Tests `review C: ...` | only the 128-bit secret helps | a group made with the 32-bit number alone causes a refusal, for 2 files and 3 positions | Measured. Odds are in section 3. | Put a 64-bit SipHash of the header fields, the file number and the position into the unused 8 bytes at position 56. The key is the secret. `siphash` already exists in `src/base`. Do it before the format is fixed. v0.1 now accepts this limit in the text ("The checksum is not a signature"). If the owner keeps that, the text needs two more facts: the guesses add up over crashes, and a torn earlier group is enough, so level `os` allows about 82,000 guesses and not 16,383. |
| 6 | Low | Two special files make `read_logs` run very long. (a) A named pipe called `00000002.wal`: the call never returns. (b) A file with holes. | (a) `mkfifo`. (b) 16 GiB that use 8,192 bytes on the disk. | an error | (a) no return, my alarm ended the process after 5 s. (b) 9.2 s. At this speed 1 TiB takes about 10 minutes (calculated). | Measured. Only somebody who can write into the folder (mode 0700) can do it. | (a) Open with `O_NONBLOCK` and refuse everything that is not a regular file. This belongs in `posix_fs.cpp`. (b) Give a log a largest size, in the writer and in the reader. |
| 7 | Low, tests | `last_number` can leave out a broken newest file (change R4). An engine that takes the next number from it then gets `already_exists` at each open. The test engine hides this, because it keeps `next_file` in memory over a crash (`wal_test_engine.h`). | Change R4 | a test fails | all pass | The change is measured. The effect on the engine is reasoned. | Take the next number only from the manifest, the folder and `last_number`. |
| 8 | Low, tests | Limits and report fields without a test: 65 MiB limit in a file that is larger than that (L5), group and first group 2^64 - 1 (L3, L6), a seal without its padding (L7), groups above 4 MiB in the search (S7, S9), a refused header behind a torn end (R27), a file that disappears (R23), `dropped_bytes` of a broken file (R25), seals in `groups` (R29), a file removed after a failed sync (W20). | those changes | a test fails | all pass | Measured. The code is right today. | One small case for each. |
| 9 | Low, document | `DESIGN.md` section 5 does not contain six rules that the code has. One contradicts it: rule 2 says that a file with a bad header and no group is ignored, but the code refuses for the oldest log (the code is right). The others: a complete header of another version, feature, database or number is refused; a file that starts with a used group number is refused; a complete group with a too high number is refused; bytes behind a complete file are refused; a proof must have the epoch of its own file. | reading | the text decides | the text is silent | Read. On the disk of this commit, none of them caused a false refusal. v0.1 already changes the rule for number and database. | Add them to section 5. |
| 10 | Low, document | Section 7 publishes an empty manifest first. No text says what "the oldest live log" is then. `read_logs` refuses the number 0 with `invalid_argument`. If the engine does not know this, a crash during the first open blocks every later open. | reading | a rule | none | Reasoned. The engine does not use the log yet. | Write: "A manifest without a log: skip step 4." |
| 11 | Low, tests | `DESIGN.md` section 16 asks for counters on every recovery branch. The five `VW_PROBE` lines in `reader.cpp` are never read by a test. | reading | a test reads them | none does | Read | Check them in the random tests, or remove them. |
| 12 | Low, design | The header of a new log is a proof that the old log was synced. `create` cannot check this, it trusts the caller. The planted bug `wal.old_log_not_synced_at_rotation` is in the test engine, not in `src`, so it cannot protect the real engine. | reading | the module protects its own proof | a comment asks the caller | Read | Offer `rotate(old, ...)`, which refuses while the old writer has unsynced groups. |

## 3. Promise C: what a client can do

**The attack.** The client stores a row that holds a made-up group at each block boundary. Each one says "all groups up to a high number were safe". If a crash tears that row or an earlier group, the next open searches these blocks. One correct checksum then causes a refusal, at every open.

**The odds.** The checksum of a fixed text is right for 1 of 2^32 secrets. Each block after the torn place is one guess.

| Situation | Guesses | Odds for one crash |
|---|---:|---|
| One request of 64 MiB is torn (measured: 16,383 made-up groups fit) | 16,383 | 1 in 262,000 |
| A full log of 256 MiB and one more large group, all unsynced (level `os`; needs more than 256 MiB of writes within the 1 second between two syncs) | about 82,000 | 1 in 52,000 |

- The client needs a crash that tears a write. A clean close leaves nothing to search.
- A block can carry a new guess after each crash, because the unknown number never changes. With one 64 MiB request for each crash, 262,000 crashes try every value. At one crash each 10 seconds, that is 30 days.
- The client must also know the epoch. It is a small number that counts the opens.
- **Replay is not possible this way** (reasoned). A replayed group must stand exactly behind the last good group. The engine always writes its own header there, never bytes of a client. Only random garbage from the disk could fit: 1 in 2^64, because magic and checksum must both be right.
- A copy of a log file in a row is harmless. My driver stored such copies in many rows. The existing test names one exception: a copy at its own old place in the same file. A client that cannot read the folder cannot make it.

## 4. Promise D: measured in the `fast` build, file in the OS cache

| File of 256 MiB | Seconds |
|---|---:|
| every block claims a huge group, each end at another odd place (the worst that I found) | 0.155 |
| the same, behind a broken header | 0.137 |
| only zeros behind the header | 0.118 |
| 65,000 valid groups that overlap | 0.098 |
| 65,535 seals | 0.021 |
| 20,000 small files with broken headers (not 256 MiB) | 0.37 |

- Peak memory for the file of huge claims: 75 MB. The first claim is read into one buffer of 65 MiB.
- A folder or a link with the name of a log gives `io_error`.

## 5. My changes to the code

Each change was made alone. The table shows if a test that existed before my review fails. I made all 75 changes twice, because in the first round my script lay in a scratch folder that another agent also used. Both rounds gave the same result: yes, for each change. The unchanged code passed before and after the second round.

**75 changes. The existing tests noticed 54. 21 were not noticed: 4 of them change no behaviour, and 17 are gaps in the tests (findings 2, 3, 4, 7 and 8).**

| # | Change | Result |
|---|---|---|
| W1 | create: folder synced before the file | noticed by "a new log writes its header, syncs the file, and then syncs the folder" |
| W2 | create: durable group starts at first_group | noticed by "a crash at each operation of a rotation loses no confirmed group" and 13 more |
| W3 | create: a failed header write is not returned | noticed by "a failed operation at each point of a rotation loses no confirmed group" and 2 more |
| W4 | create: failed remove still says resource_exhausted | noticed by "a full disk where the new file cannot be removed is an error that stops the engine" |
| W5 | create: error of the folder sync is lost | noticed by "a failed operation at each point of a rotation loses no confirmed group" and 3 more |
| W6 | create: error of the header sync is lost | noticed by "a failed operation at each point of a rotation loses no confirmed group" and 2 more |
| W7 | append: full disk keeps its code resource_exhausted | noticed by "a disk that is full during a group is an io_error, because a part may be written" |
| W8 | payload limit: > becomes >= | noticed by "the largest payload comes back from the real disk, and one byte more is refused" |
| W9 | last group: > becomes >= | noticed by "the last group numbers are written and read, and then the log is full" |
| W10 | sync: durable group one too low | noticed by "a crash at each operation of a rotation loses no confirmed group" and 7 more |
| W11 | seal: first sync missing | noticed by "a crash at each operation of two flushes and a seal loses no confirmed group" and 6 more |
| W12 | seal: last sync missing | noticed by "a crash at each operation of two flushes and a seal loses no confirmed group" and 5 more |
| W13 | seal: error of the first sync is lost, flag cleared | noticed by "random work with crashes, faults and unfinished opens never loses a confirmed group" and 1 more |
| W14 | seal: check for a seal comes before the check for an error | noticed by "each step of a seal that fails stops the writer" |
| W15 | seal: failed_ not set before the write | noticed by "each step of a seal that fails stops the writer" |
| W16 | seal: next_seq and time swapped | noticed by "a crash at each operation of two flushes and a seal loses no confirmed group" and 3 more |
| W17 | failed write: number and place are used again | **not noticed**, no effect: after a failed write the writer refuses every call |
| W18 | create: full disk when the name is created stops nothing (code of create lost) | noticed by "every other error of create is not resource_exhausted" |
| W19 | sync: durable group read after the sync instead of before | **not noticed**, no effect: one thread, nothing can come between |
| L1 | another database is "broken", not "refused" | noticed by "a complete header of another database, number, version or feature is refused" |
| L2 | unknown version is "broken", not "refused" | noticed by "a complete header of another database, number, version or feature is refused" |
| L3 | first group 2^64-1 is accepted | **not noticed** (finding 8) |
| L4 | group that ends exactly at the end of the file: > becomes >= | noticed by "a log that is cut at any length gives a prefix or a refusal" and 1 more |
| L5 | length limit missing | **not noticed** (finding 8) |
| L6 | group number 2^64-1 is accepted | **not noticed** (finding 8) |
| L7 | available: &lt; becomes &lt;= | **not noticed** (finding 8) |
| L8 | file number of the header not compared | noticed by "a block at a wrong place is damage there, and never counts as a group" and 2 more |
| L9 | writer flags are refused too | noticed by "every flipped bit of a busy log is refused, harmless, or in the last group" and 4 more |
| R1 | oldest log: >= becomes > | noticed by "a crash at each operation of a rotation loses no confirmed group" and 53 more |
| R2 | numbers not sorted | noticed by "files are read in the order of their numbers, not of their names" |
| R3 | last_epoch without the dropped files | noticed by "a header of a newer epoch proves nothing, because an open that did not finish wrote it" |
| R4 | last_number without the ignored files | **not noticed** (finding 7) |
| R5 | broken header: search starts one block late | noticed by "random damage gives a refusal exactly when something proves that a lost group was safe" and 1 more |
| R6 | broken header: search starts after the header block | **not noticed**, no effect: no writer puts a group at byte 0 |
| R7 | missing groups: the torn end gets the epoch of the wrong file | noticed by "random work with crashes, faults and unfinished opens never loses a confirmed group" and 3 more |
| R8 | later file: search starts one block late | noticed by "the size of a torn end counts all later files, without zeros at the end" |
| R9 | file of B: search starts one block after B | noticed by "the size of a torn end counts all later files, without zeros at the end" |
| R10 | file of B: search starts two blocks after B | noticed by "every flipped bit of a busy log is refused, harmless, or in the last group" and 9 more |
| R11 | a group number that is too high is a torn end | noticed by "a valid group with a number that is too high is damage, whatever it says about syncs" |
| R12 | a group number that is too low is applied | noticed by "hostile files with correct checksums give an answer, not a crash or a large allocation" and 1 more |
| R13 | epoch of B is the highest epoch so far | noticed by "random work with crashes, faults and unfinished opens never loses a confirmed group" and 1 more |
| R14 | safe_group: &lt; becomes &lt;= | noticed by "with the durable group of the manifest, no flipped bit can remove any group" and 4 more |
| R15 | safe_group not checked when the logs simply end | noticed by "a log that is cut at any length gives a prefix or a refusal" and 3 more |
| R16 | safe_group not checked at a torn end | noticed by "with the durable group of the manifest, no flipped bit can remove any group" and 3 more |
| R17 | durable_group of a proof: &lt; becomes &lt;= | noticed by "every flipped bit of a busy log is refused, harmless, or in the last group" and 7 more |
| R18 | epoch not compared in the search for proofs | noticed by "the epoch of a group must be the one in the header of its file" |
| R19 | header proof: first > B becomes first > B + 1 | noticed by "random damage gives a refusal exactly when something proves that a lost group was safe" and 2 more |
| R20 | end of the file: &lt; becomes != | noticed by "a crash at each operation of a rotation loses no confirmed group" and 6 more |
| R21 | error of apply is lost | noticed by "an error of the caller ends the reading and comes back unchanged" |
| R22 | read error in the search of a broken file is lost | **not noticed** (finding 4) |
| R23 | a file that disappears between list and open is skipped | **not noticed** (finding 8) |
| R24 | same first group after a torn end is accepted | noticed by "damaged bytes behind the last group of a file that was complete are damage" |
| R25 | dropped bytes of a broken file behind the torn end not counted | **not noticed** (finding 8) |
| R26 | files behind the torn end are not searched, only their headers | noticed by "a proof in a later file counts" |
| R27 | a refused header behind the torn end is ignored | **not noticed** (finding 8) |
| S1 | candidate that ends exactly at the position: &lt;= becomes &lt; | **not noticed** (finding 3) |
| S2 | candidates may not reach beyond the piece | noticed by "the search finds the same groups as a simple search, in random files" |
| W20 | create: the file is removed after a failed sync | **not noticed** (finding 8) |
| W21 | create: clean-up removes the file also if the name already existed | **not noticed** (finding 2) |
| W22 | create: old error order, a full disk in the folder sync says resource_exhausted | noticed by "a failed operation at each point of a rotation loses no confirmed group" and 2 more |
| W23 | append: count is not checked | noticed by "a group without requests is refused, because it would look like a seal" |
| W24 | sync: the flag is set after the sync instead of before | noticed by "a sync that reports success after a failed sync confirms nothing" and 2 more |
| R28 | oldest log: a first group below the manifest is accepted | noticed by "the first group of the oldest log must be the one in the manifest" |
| R29 | seals are not counted in the report | **not noticed** (finding 8) |
| R30 | a size error is an empty file | **not noticed** (finding 4) |
| R31 | a header that cannot be read is a broken header | noticed by "a read error is an error at every position, and never the end of the log" and 1 more |
| R32 | the file order: a header after the torn end is checked only if its epoch is the newest | **not noticed**, no effect: epochs only go up from file to file |
| R33 | the next file is searched, but the error of the search is lost | **not noticed** (finding 4) |
| S9 | skip_zeros: only 22 bits of the count | **not noticed** (finding 8) |
| S3 | used end without the position of the piece | noticed by "a torn last group is dropped and reported" and 2 more |
| S4 | the running checksum is taken before the bytes are added | noticed by "every flipped bit of a busy log is refused, harmless, or in the last group" and 11 more |
| S5 | error of found is lost | noticed by "every flipped bit of a busy log is refused, harmless, or in the last group" and 10 more |
| S6 | a short read is not an error | noticed by "a read error is an error at every position, and never the end of the log" |
| S7 | skip_zeros: only 26 bits of the count | **not noticed** (finding 8) |
| S8 | only the last piece is decided at its end | noticed: the test program crashes (-10 7s) |

## 6. Do the tests check something?

- I found no test that passes without a check. The measurements in `wal_speed_test.cpp` are skipped by default and say so.
- The bytes in `wal_test_log.h` are written a second time from the table, and one checksum comes from another program. This is a real second opinion.
- `expect()` in `wal_test_engine.h` parses nothing. It compares bytes with what was written. It is independent of the reader, but it took over the hole of finding 1.
- "the format table has the positions that the test helper writes" checks only the helper. This is useful, but it does not test `src/wal`.
- In the test engine, a publish is one step that cannot crash. My driver writes a real manifest with 5 disk operations. It found no difference.

## 7. Not checked

- No real power cut, no real file system fault, no Linux. The named pipe, the file with holes and the times are from this Mac.
- The engine itself. It does not use the log yet, so its duties (sync before rotation, stop after an error, numbers and epochs) were checked only in my imitation.
- `src/fs` and `src/base`, except where the log uses them. If `SimFs` is kinder than a real disk, my runs do not show it.
- Damage of a neighbour block by a torn write. The design excludes it.
- Backup and salvage. They will need `read_logs` too.
- Threads. The log is made for one thread.

## 8. Files

My tests are in `build/wt-review-wal/tests/unit/`, not committed: `wal_review_ref.h` (reader and writer), `wal_review_sim.h` (driver), `wal_review_test.cpp`, `wal_review_attack_test.cpp`. Repeat a run with `VW_SEED=<seed> VW_REVIEW_RUNS=<n> build/fast/tests/test_wal -tc="review: pure*"`.
The test for finding 1 only prints its result. Turn it into a check when the rule is fixed.
`src/` is unchanged. **One mistake outside the project:** my script overwrote a file `mutate.py` of another agent in the shared scratch folder at 01:36. I could not restore it.
