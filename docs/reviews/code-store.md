# Review of the data files: `src/store` and `src/fs`

Reviewed: branch `store` at `33de3f1`, in `build/wt-review-store`, on 2026-12-23. The reviewer wrote none of the code.
My tests: `build/wt-review-store/tests/unit/store_review_test.cpp` (22 test cases, not committed). The source is unchanged.

A test with `should_fail()` in that file is an open finding. It states the wanted result and fails today. After a fix, doctest reports the test, and the mark must go.

## Verdict

| Promise | Verdict |
|---|---|
| **A.** Damage is always found | **Holds** in every attack that I made. The existing tests would not notice some ways to break it (finding 8) |
| **B.** `publish_manifest` replaces in one step | **Holds** on the simulated disk, also for two publishes with a crash in each. **Does not hold** if `MANIFEST.tmp` is a second name of `MANIFEST` (finding 1) |
| **C.** No file can harm the process | **Memory access holds.** The process can stop, take 1 GiB for a file of 8 KiB on disk, or block for ever (findings 2, 10, 11) |
| **D.** The simulated disk is never kinder | **Does not hold**: findings 1, 4, 5, 6, 9 and 16. The case in finding 1 hides a real weakness of `publish_manifest`. The others hide no bug in `src/store` today |

Findings: 0 high, 8 medium, 10 low.

## Findings, most harmful first

"Seen" means that I ran the input and saw the result. "Reasoned" means that I did not.

| No. | Severity | What is wrong | Input that shows it | Expected | Seen | Sure? | Suggested fix |
|---|---|---|---|---|---|---|---|
| 1 | Medium | `publish_manifest` empties `MANIFEST.tmp` in place (`O_TRUNC`, `posix_fs.cpp:165`). If that name is a second name (hard link) of `MANIFEST`, it empties the live manifest. The simulated disk always makes a new file here (`sim_fs.cpp:190`), so no test can see it | Real disk: publish, `link(MANIFEST, MANIFEST.tmp)`, publish again with a full disk at the first write | `kResourceExhausted`, and the old manifest is still there | `kResourceExhausted`, `MANIFEST.tmp` is removed, and `MANIFEST` is **damaged**. Without the full disk, each later publish also writes into the live file: 3 publishes, the same inode each time, and `MANIFEST.tmp` stays, because `rename` does nothing for two names of one file | The result: seen. How the state arises: reasoned. A crash inside `rename` on a disk without a journal can leave both names. I know of no such case on APFS, ext4 or xfs | Remove `MANIFEST.tmp` first (a missing file is fine), then create it as "must be new". This also fixes finding 14 |
| 2 | Medium | `ContainerReader::load` takes memory for the footer before any checksum (`container.cpp:339`). Its limit grows with the size that the file claims. A sparse file claims any size and needs two blocks | (a) A sparse file on APFS with size 2^44: 8192 bytes on disk. (b) A file object that claims 2^62 bytes | "Damaged", with little memory | (a) "Damaged" after 0.68 s and **1025 MiB** of memory; 2^43 took 513 MiB. (b) `std::bad_alloc`, which core code does not catch, so **the process stops**. APFS allows 2^55 bytes here, which would be 2 TiB of memory (reasoned; I did not run it). xfs allows sizes like (b) (reasoned) | Seen | Give `open` the largest allowed size. The manifest knows it for a segment (`SegmentEntry::bytes`). Use a fixed limit for `MANIFEST`. Sections of a sparse file have the same problem after the checksums |
| 3 | Medium | No test checks that the real disk syncs. All promises about power cuts rest on `posix_fs.cpp` | My changes P1, P2, P3, P9: `fsync` in place of `F_FULLFSYNC`, no folder sync, "full disk" from a failed sync, a lost sync error | A test fails | All tests pass. 12 of 13 changes in this file are not noticed | Seen | Put the system calls behind a small table of functions that a test can replace. Then check the call, its order, and each error code |
| 4 | Medium | The simulated disk is kinder when it is full. `create`, `rename` and `remove` never report a full disk. A write into a hole never does (`sim_fs.cpp:307`), and the container writes its header into a hole. The space of a removed file is free at once. Report 07 Q4, which `sim_fs.h` names as its design, asks for the opposite for `create` and for freed space | 200 seeds: capacity 8192, then create, rename, and a write into a hole | At least one refusal | 0 refusals. Free space right after a remove: 4096, expected 0 | Seen. APFS and btrfs copy on write, so there even a remove or an overwrite can report a full disk (reasoned) | Add these cases to `SimFs`. Today the manifest tests and my tests need their own wrapper for it, and the engine tests will not have one |
| 5 | Medium | A power cut damages at most the 512-byte sector that was written (`sim_fs.cpp:8`). Many drives write 4096 bytes at once | 2000 seeds: 512 safe bytes, then an unsynced write to the next 512 | Damage of the safe bytes for some seeds | 0 of 2000 | Seen on the simulated disk; the drive is reasoned | Tear and spoil whole 4096-byte blocks for a part of the seeds. **This matters for the log:** a log that starts groups on 512 bytes would pass every crash test. It does not matter for `src/store` |
| 6 | Medium | A power cut never causes a read error. A real drive can report one for a block that it was writing. DESIGN section 5 step 4 then refuses to open, but section 16 says that a pure crash never causes a refusal | None | Some seeds give a read error in an unsynced block | `set_unreadable` works only for a whole file, and `power_cut` never sets it | Reasoned | Add unreadable blocks to `power_cut`. Decide in the design what the log reader does. `src/store` is safe: it never needs a file that was not synced |
| 7 | Medium | Almost nothing fixes how harsh the simulated disk is. An edit can make it kinder, and every crash test stays green | F1: names arrive only in order. F3: a failed folder sync loses nothing. F4: one folder sync covers all folders. F12: files from before a power cut still work | A test in `fs_sim_test.cpp` fails | 11 of 14 changes in `sim_fs.cpp` are not noticed. `src/fs` has no planted bug, and `src/store` and `src/fs` have no `VW_PROBE`, although DESIGN section 16 asks for counters | Seen | One test for each rule of the table in report 07 Q4, with a count over many seeds |
| 8 | Medium | Important paths of the reader have no test. (a) A read error behind the first read. (b) Sections above 4 MiB, which are read in pieces (`segment_read.cpp:15`). (c) A gap between or behind sections, and extra bytes in front of the tail | C11, C12, S3, M10b for (a); S6, S7 for (b); C1, C2, C18 for (c) | A test fails | All tests pass. With S7, each vector section above 4 MiB is wrong in memory, and the reader reports success | Seen | Take the tests "a read error at any single read", "above 4 MiB", "sections that overlap ..." and "extra bytes" from my file |
| 9 | Low | `SimFs::lock` works for a folder that does not exist (`sim_fs.cpp:295`), and `list` never shows `LOCK` | `fs.lock("missing", "me")` | `kNotFound`, as on the real disk | ok | Seen | Check the folder and create a real file. Otherwise an engine that locks before it creates the folder passes every simulated test |
| 10 | Low | A manifest needs 32 times its size in memory. The file stores one bit for each mark, and memory holds 4 bytes | One segment, 8,388,608 rows, all marked | At most a few times the size of the file | 1,053,236 bytes on disk, 33,554,432 bytes of marks | Seen | Keep the bits in memory, or count the marks against the memory budget before they are unpacked |
| 11 | Low | `open_read` blocks on a named pipe (`posix_fs.cpp:258`) | `mkfifo MANIFEST`, then `read_manifest` | An error | Still blocked after 2 s, when my test stopped it | Seen | Open with `O_NONBLOCK`, and refuse everything that is not a normal file |
| 12 | Low | Nobody promises to compare a segment with its manifest entry and its schema: row count, dimension, file size. The reader also accepts NaN, and API.md refuses NaN. A mark is checked against the manifest's row count only | A manifest with 1000 rows and mark 999, and a segment with 5 rows | One function that refuses the pair | No such function, and no header names the gap. A trusting engine would read outside of its memory | Reasoned. An existing test shows that NaN comes back | Add one check in `store`, or list in `segment.h` what the caller must check |
| 13 | Low | `read_into` keeps the old bytes when the section is missing or the size is wrong (`container.cpp:433`). `container.h:98` says that `out` holds zeros after an error | `read_into("b", mine)` without a section `b` | `00 00 00` | `AA AA AA` | Seen | Fill `out` first, or correct the comment |
| 14 | Low | A left-over `MANIFEST.tmp` keeps its access rights, and the new `MANIFEST` gets them. DESIGN section 6 says 0600. The manifest holds the secret bytes | `MANIFEST.tmp` with mode 0644, then a publish | Mode 0600 | Mode 0644 | Seen | The fix of finding 1 |
| 15 | Low | Some tests can pass without checking what their name says (see "The tests") | The helper `repair` does nothing | Every test about "right checksums" fails | 1 of 81 test cases fails | Seen | See "The tests" |
| 16 | Low | More ways in which the simulated disk is kinder: `create_folder` needs no parent; a folder survives the loss of its parent; a file that was opened to read can be written; only one fault can be set at a time; `list` never fails; both clocks always agree, so a jump of the wall clock cannot be tested | `create_folder("no/such/parent")`; 100 seeds with a lost parent; `write_at` on a file from `open_read` | An error; 0 orphans; an error | ok; 48 orphans; ok | The first three: seen. The others: read in the code | Small additions to `SimFs` and `SimClock` |
| 17 | Low | A change of the stored form of the manifest by accident is not noticed. The helper file claims the opposite, but it covers only the container | M7 and M8 | A test fails | All tests pass | Seen | One manifest and one segment as fixed bytes in a test |
| 18 | Low | `segment.h:49` says that `open` checks everything except the text bodies. It also skips the index bytes (`extra.*`) | A flipped bit in `extra.codes.1` | The header names this | `open` is ok. `extra()` then reports damage, so no wrong data is given out | Seen (an existing test accepts it) | One more word in the comment |

## Question 6: is the first sync in `finish` needed?

**No promise in DESIGN.md, DECISIONS.md or API.md needs it.** The manifest names a file only after the last sync, and that sync covers the body too. A file that is not in the manifest is deleted at open, or `salvage` reads it and checks each chunk.

Only two header comments need it: `container.h`, "A file with a valid tail is therefore complete", and `segment.h`, "It then does not open, or it is complete". The two tests "after a power cut at any operation ..." check these comments.

**What is lost without it:** after a power cut inside `finish`, an unlisted file can have a valid end and a torn body. The open then succeeds, and the damage shows at the first read of that chunk.
I switched the first sync off and ran 3600 publishes and 3600 container writes, each with a crash set at operation 1 to 12 and then a power cut. In a part of the runs the work was complete before the crash. Every manifest was the complete old or new one. No read gave a wrong byte. 910 container files had a valid end, and 3 of them had a torn body.

**What it costs** on this Mac, 100 publishes for each number, two rounds, with other builds running: 8.96 and 8.36 ms with it, 5.17 and 4.83 ms without it. That is about 3.7 ms, or 42% of each publish.

**Advice:** remove it for the manifest at least, and change the two comments. If you want to keep the order without the full cost, macOS has `F_BARRIERFSYNC` (reasoned; I did not test it).

## Promise D: what a real disk may do

Sources: POSIX, the macOS manual pages, and what I know of the file systems. No real power was cut.

| After a power cut or a failed sync | Simulated disk | Does it matter here? |
|---|---|---|
| Names arrive in another order (ext2, btrfs) | Yes | Yes, for "delete old files only after the folder sync" |
| The new name arrives, but the content is old, short or garbage | Yes | Yes, for the sync before the rename |
| A failed sync loses data, and the next one reports success | Yes, for files and folders | Yes, D11 |
| The cache shows the old content after a failed sync (btrfs) | Yes, at once. A real system can also do it later | No: the engine stops |
| Both names exist after a crash in `rename` | Never | Yes, finding 1 |
| A full disk refuses a new name, a rename, a remove, or a write into a hole | Never | Yes, finding 4. `publish_manifest` handles all of them today |
| The space of removed files comes back later | Never | A little: a second publish can fail again with the same clear error |
| Damage to the whole 4096-byte block | Never | Only for the log, finding 5 |
| A read error in the block that was being written | Never | Only for the log, finding 6 |
| A lost parent folder takes its content along | Only one level | No: the engine creates one folder |

## The tests (steps 4 and 5)

I made 72 changes, one at a time, in the preset `fast`, and ran `test_fs` and `test_store` without my file. **The tests noticed 30 of 72.** Two of the other 42 change little or nothing on this Mac: C4 and C17. My tests notice 12 of the 42.

| File | Changes | Noticed |
|---|---|---|
| `container.cpp` | 18 | 11 |
| `manifest.cpp` | 16 | 12 |
| `schema.cpp` | 3 | 0 |
| `segment_*.cpp` | 8 | 3 |
| `posix_fs.cpp` | 13 | 1 |
| `sim_fs.cpp` | 14 | 3 |
| **All** | **72** | **30** |

The 24 planted bugs that were there before are all noticed. That number says little about the places without a planted bug, and `src/fs` has none.

**No test only repeats the logic of the code.** These tests are weaker than their names:
- **"hostile numbers in the footer are refused, also when every checksum is right"** checks no message. If `repair` breaks, each file is refused for its checksum, and the test still passes.
- **"random changes ... with right checksums"** (container) has no counter for files that opened. The versions for the manifest and the segment ask for `opened > 100`, but they also count files in which the "change" wrote the same byte again. With a `repair` that does nothing, all three pass.
- **"a failed sync is the last sync of the file"** searches the trace for `" sync "`. If that word changes, the test checks nothing and passes. I tried it. The same check in the manifest tests has a counter and fails correctly.
- **"a hostile file cannot ask for more memory than its size"** measures the largest single piece, not the sum. It does not cover the manifest (finding 10) or sparse files (finding 2).

## All changes

"My tests" says if `store_review_test.cpp` notices a change that the existing tests missed.

| No. | File | Change | Existing tests | My tests |
|---|---|---|---|---|
| C1 | `container.cpp` | body longer than its sections is accepted (gap after the last section) | **not noticed** | noticed |
| C2 | `container.cpp` | bytes between footer and tail are accepted (!= becomes >) | **not noticed** | noticed |
| C3 | `container.cpp` | footer checksum leaves out the section count, in writer and reader | noticed by "each number of the header has its own check, also when the checksum is right" and 2 more | not run |
| C4 | `container.cpp` | check_all does not compare the footer with the one from open | **not noticed**. Changes little: the reader still compares each chunk with the checksums from open. | not noticed |
| C5 | `container.cpp` | check_all skips the last chunk | noticed by "one flipped bit anywhere in a small file is found" and 2 more | not run |
| C6 | `container.cpp` | write_end returns the status of the clean-up write (first error lost) | noticed by "after a failed write or sync at any operation, the file does not open" and 3 more | not run |
| C7 | `container.cpp` | an error while a body chunk is written is lost | noticed by "after a failed write or sync at any operation, the file does not open" and 4 more | not run |
| C8 | `container.cpp` | an error while the header is written is lost | noticed by "after a failed write or sync at any operation, the file does not open" and 3 more | not run |
| C9 | `container.cpp` | header is written after the tail and the last sync (two steps swapped) | noticed by "after a power cut at any operation, a file that opens is complete" and 7 more | not run |
| C10 | `container.cpp` | the writer accepts 4097 sections (off by one) | noticed by "the writer refuses a broken order of calls and bad names, and then never finishes" | not run |
| C11 | `container.cpp` | a read error in the footer is called damage | **not noticed** | noticed |
| C12 | `container.cpp` | a read error in the tail is called damage | **not noticed** | noticed |
| C13 | `container.cpp` | two sections with one name are accepted | noticed by "hostile numbers in the footer are refused, also when every checksum is right" | not run |
| C14 | `container.cpp` | key id is not checked | noticed by "each number of the header has its own check, also when the checksum is right" | not run |
| C15 | `container.cpp` | file_size lies: reader keeps the size without the tail | noticed by "a container gives back what was written" and 6 more | not run |
| C16 | `container.cpp` | the tail is cleaned after a full disk only, not after a failed sync or write | noticed by "after a failed write or sync at any operation, the file does not open" and 1 more | not run |
| C17 | `container.cpp` | segments and manifest are synced like a log (fdatasync on Linux) | **not noticed**. No change on macOS. On Linux it breaks the definition of "Sync" in DESIGN.md section 1. | not noticed |
| C18 | `container.cpp` | a section may start with a gap of any size (position only >= the expected one) | **not noticed** | noticed |
| M1 | `manifest.cpp` | MANIFEST.tmp stays after a full disk | noticed by "a full disk at any write keeps the old manifest, and a later publish works" and 1 more | not run |
| M2 | `manifest.cpp` | folder sync before the rename (two steps swapped) | noticed by "after a crash at any operation of a publish, the reader gets the old or the new manifest" and 3 more | not run |
| M3 | `manifest.cpp` | "disk full" from the rename goes to the caller | noticed by "a rename or folder sync that reports a full disk is not a full disk for the caller" | not run |
| M4 | `manifest.cpp` | "disk full" from the folder sync goes to the caller | noticed by "a rename or folder sync that reports a full disk is not a full disk for the caller" | not run |
| M5 | `manifest.cpp` | the manifest is not checked before it is written | noticed by "each rule of check_manifest is checked" | not run |
| M6 | `manifest.cpp` | first_group may be at most durable_group (off by one) | noticed by "a manifest comes back as it was written" and 2 more | not run |
| M7 | `manifest.cpp` | generation and epoch change places in the stored form, writer and reader | **not noticed**. Format change. Old files are read wrongly. | noticed |
| M8 | `manifest.cpp` | at equal size, marks are stored as bits (border of the two forms, writer and reader) | **not noticed**. Format change. Old files are read wrongly. | noticed |
| M9 | `manifest.cpp` | a mark may be equal to the row count (off by one) | noticed by "each rule of check_manifest is checked" and 1 more | not run |
| M10b | `manifest.cpp` | only a read error (not a missing section) of the section segments is called damage | **not noticed** | noticed |
| M11 | `manifest.cpp` | an error of the rename is lost | noticed by "a failed write, sync, rename or folder sync is never reported as a full disk" and 1 more | not run |
| M12 | `manifest.cpp` | purge_started may be above flushed_seq | noticed by "each rule of check_manifest is checked" | not run |
| M13 | `manifest.cpp` | MANIFEST.tmp is also removed after a failed sync or write | **not noticed** | not noticed |
| M16 | `manifest.cpp` | a full disk at the create is reported as unknown state | noticed by "a rename or folder sync that reports a full disk is not a full disk for the caller" | not run |
| M17 | `manifest.cpp` | MANIFEST.tmp must be new | noticed by "after a crash at any operation of a publish, the reader gets the old or the new manifest" and 3 more | not run |
| M18 | `manifest.cpp` | a failed removal of MANIFEST.tmp is lost | noticed by "a full disk where MANIFEST.tmp cannot be removed is not a clean full disk" | not run |
| X1 | `schema.cpp` | no limit for the number of text fields | **not noticed** | not noticed |
| X2 | `schema.cpp` | a too long field name is accepted by the writer (the reader refuses it) | **not noticed** | not noticed |
| X4 | `schema.cpp` | a too long model name is accepted by the writer (the reader refuses it) | **not noticed** | not noticed |
| S1 | `segment_write.cpp` | the largest allowed number of sections is refused (off by one) | **not noticed** | not noticed |
| S2 | `segment_write.cpp` | an index name of 122 bytes is refused (off by one) | **not noticed** | not noticed |
| S3 | `segment_read.cpp` | a read error in a list of numbers is called damage | **not noticed** | noticed |
| S4 | `segment_read.cpp` | bytes of a row without a text are accepted | noticed by "text bytes for a row without a text are refused" | not run |
| S5 | `segment_write.cpp` | write_segment forgets the error of finish | noticed by "after a power cut at any operation of write_segment, a segment that opens is complete" and 1 more | not run |
| S6 | `segment_read.cpp` | pieces of large sections go to the wrong place (piece size off by one chunk) | **not noticed** | noticed |
| S7 | `segment_read.cpp` | every piece of a section above 4 MiB goes to the start of the memory | **not noticed** | noticed |
| S8 | `segment_write.cpp` | a segment that already exists is replaced | noticed by "file number 0, an existing file and a missing folder are refused" | not run |
| P1 | `posix_fs.cpp` | macOS: fsync instead of F_FULLFSYNC | **not noticed** | not noticed |
| P2 | `posix_fs.cpp` | the folder is opened but not synced | **not noticed** | not noticed |
| P3 | `posix_fs.cpp` | a failed file sync can be reported as a full disk | **not noticed** | not noticed |
| P4 | `posix_fs.cpp` | no "close on exec" flag on data files | **not noticed** | not noticed |
| P5 | `posix_fs.cpp` | a real full disk is reported as an I/O error | **not noticed** | not noticed |
| P6 | `posix_fs.cpp` | an error while a folder is listed is lost | **not noticed** | not noticed |
| P7 | `posix_fs.cpp` | a short write is taken for a complete one | **not noticed**. Shows only when the system accepts a part of a write. | not noticed |
| P8 | `posix_fs.cpp` | the lock is dropped from the table before the file is closed (two steps swapped) | **not noticed**. Shows only when two threads cross. | not noticed |
| P9 | `posix_fs.cpp` | a failed file sync is lost | **not noticed** | not noticed |
| P10 | `posix_fs.cpp` | create_or_replace does not empty the old file | **not noticed** | noticed |
| P11 | `posix_fs.cpp` | read_at gives back the wanted length at the end of the file | noticed by "the real disk writes, reads, renames and lists" | not run |
| P12 | `posix_fs.cpp` | a rename error of the real disk is lost | **not noticed** | not noticed |
| P13 | `posix_fs.cpp` | a remove error of the real disk is lost | **not noticed** | not noticed |
| F1 | `sim_fs.cpp` | names arrive only in order: a later change never arrives without an earlier one | **not noticed** | not noticed |
| F2 | `sim_fs.cpp` | after a failed sync a read never shows the old content | **not noticed** | not noticed |
| F3 | `sim_fs.cpp` | a failed folder sync loses nothing: the next sync repairs it | **not noticed** | not noticed |
| F4 | `sim_fs.cpp` | a folder sync makes the names in all folders safe | **not noticed** | not noticed |
| F5 | `sim_fs.cpp` | a write that is hit by the crash leaves nothing behind | **not noticed** | not noticed |
| F6 | `sim_fs.cpp` | a rename that is hit by the crash never happened | **not noticed** | not noticed |
| F7 | `sim_fs.cpp` | a failed folder sync always loses all changes | **not noticed** | not noticed |
| F8 | `sim_fs.cpp` | a failed sync brings everything to the disk | noticed by "after a failed sync, the next sync says ok although data can be gone" | not run |
| F9 | `sim_fs.cpp` | a failed write leaves nothing in the file | **not noticed** | not noticed |
| F10 | `sim_fs.cpp` | a remove always reaches the disk | noticed by "a removed file can come back before the folder sync, but not after it" | not run |
| F12 | `sim_fs.cpp` | files that were opened before a power cut still work | **not noticed** | not noticed |
| F13 | `sim_fs.cpp` | a failed sync leaves a file whose sectors are only old or new, never garbage or torn | **not noticed** | not noticed |
| F14 | `sim_fs.cpp` | after a power cut all unsynced sectors of a file share one fate | noticed by "unsynced content becomes old, new, short, torn and garbage over many seeds" | not run |
| F15 | `sim_fs.cpp` | a full disk writes no part of the bytes that still fit | **not noticed** | not noticed |

One more change, M10, was replaced by M10b. The tests noticed M10 only because it also changed the message for a missing section.

## Attacks that found nothing wrong

- An own writer, made from the layout table with no code of the store, gives the same bytes as `ContainerWriter` for 4 files.
- Refused as damage: sections that overlap, lie inside of each other, share a name, leave a gap (in front, between, behind), are not listed, or stand in another order; offsets and lengths near 2^64, also with sums that come round to the right end.
- Refused as damage: extra bytes behind the file and in front of the tail, a copy of the tail, footer or whole file at the end, a byte added or removed at each position of a small file, and two chunks that change places.
- Refused as damage: marks that fall, repeat or are too high, in both stored forms, with right checksums.
- A read error at each single read of a manifest and a segment is always `kIoError`. A read that is one byte short is always `kDamaged`.
- Two publishes with a crash or failed operation at each step of the first and a crash at each step of the second, 24 seeds for each pair, each followed by a third publish: always one complete manifest.
- A full disk at each single call of a publish: the code was right each time, no file was left over, and the next publish worked.

Runs with my file included: `tools/build.sh fast`, `debug` and `tsan`, each with `"store|fs"`: exit code 0. `test_store` takes about 95 s in `debug`; about 61 s of that are the existing tests.

## What I did not check

- Linux, and any file system other than APFS. All statements about ext4, xfs and btrfs come from knowledge, not from a run.
- A real power cut, a real full disk and a real failed sync.
- `F_FULLFSYNC` on a folder: I did not check that the drive really gets the command.
- The locks in `src/fs` beyond the existing tests: change P8 needs two threads that cross, and I wrote no such test.
- `src/base` (CRC32C, SipHash, `ByteReader`). I read the parts that the store uses, and I trusted them.
- Long fuzzing. I ran no fuzzer.
- The preset `release`.
- The log and the engine. Their code is not in this branch.
