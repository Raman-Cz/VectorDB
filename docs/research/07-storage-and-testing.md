# 07: How to build and test a storage engine that does not lose confirmed writes

Checked on 22 December 2026. Source code was read at these commits:

| Project | Commit | Date |
|---|---|---|
| LevelDB | `29465588` | 2026-11-12 |
| RocksDB | `679fae07` (11.18.0 dev) | 2026-12-21 |
| SQLite | `b44d57ea` (3.56.0 dev) | 2026-12-22 |
| LMDB | `ba47717c` (mdb.master3) | 2026-10-20 |
| PostgreSQL | `4aa1e5c0` | 2026-12-22 |
| TigerBeetle | `aea893f0` | 2026-12-18 |
| FoundationDB | `80a1ca0f` | 2026-12-21 |
| etcd | `f85a0b35` | main on 2026-12-22 |

Words used here:
- **WAL** (write-ahead log): the file that receives each write first, so a crash can be replayed.
- **Confirmed write**: a write for which the engine returned success to the caller.
- **fsync**: the call that asks the OS to push a file's data to the disk.
- **Page cache**: the OS's in-memory copy of file data. A process crash keeps it. A power loss destroys it.
- **LSN**: the log sequence number, a counter that gives each WAL record its place.
- **Torn write**: a crash in the middle of a write, so only part of it reached the disk.

---

## 1. Top 5 findings

1. **Most engines treat damage in the middle of the log as the normal end of the log.** SQLite, RocksDB and PostgreSQL then open with confirmed writes missing. LevelDB skips the damage and leaves a hole. (F1)
2. **After a failed fsync, neither a retry nor a simple restart is safe.** The page cache can show data that is not on disk. bbolt, the engine under etcd, has this bug open today. (F2, F3)
3. **On a Mac, plain `fsync` does not survive power loss.** The real call, `F_FULLFSYNC`, took about 2.7 ms on this machine, against 0.025 ms for `fsync`. (F4)
4. **A simulator finds only the faults it models.** LevelDB's test disk hides a missing directory sync. TigerBeetle's simulator missed bugs because it broke whole sectors, never single bits. (F6, F7)
5. **Real deletion does not conflict with crash safety if the order is right.** It conflicts with SSD hardware: overwriting one file left 4% to 75% of its content on the tested SATA SSDs. (F11)

---

## 2. Findings

### F1. A damaged record in the middle of the log silently drops confirmed writes
- **Level:** A (source) for four engines. B for ParticleDB (Jepsen) and for SQLite (a blog demo).
- **Evidence:**

| Engine | Default behaviour on a bad record in mid-log | Source |
|---|---|---|
| LevelDB | Skips the rest of the 32 KiB block, logs "(ignoring error)", applies later records. The result has a **hole**. | `db/log_reader.cc:247-256`, `db/db_impl.cc:393-398`, `paranoid_checks = false` at `include/leveldb/options.h:60` |
| RocksDB | Stops at the damage, returns OK, drops everything after it. | `db/db_impl/db_impl_open.cc:1796-1808`; default mode at `include/rocksdb/options.h:1563` |
| SQLite WAL | Stops at the first bad frame. Reports no error. | `src/wal.c:1551-1552` |
| PostgreSQL | An invalid record means end of WAL. It logs a message and starts. | `src/backend/access/transam/xlogrecovery.c:3184-3219` |
| etcd | Returns a CRC error unless the last entry looks torn. | `server/storage/wal/decoder.go:138-149` |

- **LevelDB also treats a read error on the log as end of file** (`db/log_reader.cc:197-201`). With default options, one `EIO` during recovery drops the rest of the log.
- **In the field:** Jepsen flipped two bits in a WAL file of [ParticleDB](https://jepsen.io/analyses/particledb-1.1.4) (a multi-model database with vector search, report dated 2026-10-31). The server logged "checksum mismatch in segment tail", started, and 44 confirmed elements of one key were gone.
- **Still true:** yes for the four engines, at the commits above. RocksDB has a stronger check, `track_and_verify_wals`, but it is experimental and off by default (`options.h:746`). ParticleDB's vendor says 1.1.19-rc.12 refuses to start; Jepsen did not test that version.
- **Who is hurt:** anyone with a bad sector or bit flip in a log that has not been checkpointed. It is rare per user, but it is silent.
- **Root cause:** the checksum answers "is this record good?". It cannot answer "was this record confirmed?".
- **Who solves it:** the [FAST '18 paper on protocol-aware recovery](https://www.usenix.org/system/files/conference/fast18/fast18-alagappan.pdf) (CTRL) and TigerBeetle (`src/vsr/journal.zig:1343-1425`).
- **For us:** each record must carry evidence of what was already durable. See answer Q3.

### F2. Retrying a failed fsync loses data
- **Level:** B ([USENIX ATC '20 paper](https://www.usenix.org/system/files/atc20-rebello.pdf), kernel 5.2.11) and A (PostgreSQL source).
- **Evidence:** on ext4, XFS and Btrfs, "pages are always marked clean" after fsync fails. The next fsync has nothing to write, so it returns success. ext4 and XFS keep the new content in memory. Btrfs reverts to the old content.
- **PostgreSQL's fix:** crash and replay the WAL. "A later attempt to fsync again might falsely report success" (`src/backend/storage/file/fd.c:3969-3990`). It shipped in version 12 and was backpatched to 9.4.
- **macOS:** the [PostgreSQL wiki](https://wiki.postgresql.org/wiki/Fsync_Errors) says Darwin invalidates the buffers, with code similar to NetBSD, where a later fsync may return success despite the loss. The page was last edited in July 2023. I did not check the kernel.
- **Still true:** yes. An [Antithesis post of 24 November 2026](https://antithesis.com/blog/2026/nightmare-mode/) describes the same ext4 behaviour.
- **For us:** the first failed sync is final for that process. See answer Q2.

### F3. A restart after a failed fsync can also corrupt data
- **Level:** B. [bbolt issue #1335](https://github.com/etcd-io/bbolt/issues/1335), opened 2026-11-13, bbolt 1.5.0 with etcd 3.7.3. The reporters used a disk-fault emulator.
- **What happens:** the fsync of the meta page (the page that points to the current tree) fails, and the process exits. On restart, bbolt reads the meta page **from the page cache**, where the lost page still looks valid. It then reuses pages that the real on-disk meta page still needs. After a power loss the file cannot be opened.
- **Still true:** yes. The issue is open, and the proposed fix ([PR #1389](https://github.com/etcd-io/bbolt/pull/1389)) is open.
- **Earlier warning:** the ATC '20 paper says "Applications should read the on-disk content of files when performing recovery."
- **LMDB, same design:** on a failed meta write it writes old data back and marks the environment fatal (`libraries/liblmdb/mdb.c:4980-4997`). On macOS, the failed-`F_FULLFSYNC` path returns the error **without** doing either (`mdb.c:4999-5003`). I read this in source. I did not reproduce an effect.
- **For us:** "crash and recover" is needed but is not enough. Recovery must not trust cached bytes. See answer Q2.

### F4. On macOS, `fsync` does not mean durable, and the real call costs about 100 times more
- **Level:** A (man page and source) and measured here.
- **Evidence:** the macOS `fsync(2)` page says that after power loss "the application may find that only some or none of their data was written". `fcntl(2)` says that after `F_BARRIERFSYNC` "no assumption should be made on what has been persisted or not when this call returns".
- **Measured** on this Mac (M3 Pro, APFS, internal SSD, on battery, other work running, 2 rounds):

| Call after a 4 KiB write | Median | p99 | What it promises |
|---|---|---|---|
| `fsync` | 0.024 to 0.028 ms | 0.05 to 0.18 ms | Data left the OS. Not power-safe. |
| `F_BARRIERFSYNC` | 0.28 to 0.79 ms | 1.5 to 1.7 ms | Order only. Not durable on return. |
| `F_FULLFSYNC`, growing file | 2.7 to 2.8 ms | 4.3 to 4.8 ms | Durable on return. |
| `F_FULLFSYNC`, preallocated file | 1.5 to 1.6 ms | 3.3 to 4.0 ms | Durable on return. |
| `F_FULLFSYNC` on a directory | 2.8 ms | 3.9 ms | Durable on return. |

- **Linux, for comparison** ([Small Datum, 2026-01-07](https://smalldatum.blogspot.com/2026/01/ssds-power-loss-protection-and-fsync.html), ext4, one 16 KiB write, then a sync):

| Drive | `fsync` | `fdatasync` |
|---|---|---|
| Samsung 990 Pro (consumer) | 2.97 ms | 2.78 ms |
| Crucial T500 (consumer) | 0.89 ms | 0.45 ms |
| Intel D7-P5520 (data centre) | 0.012 ms | 0.010 ms |
| Samsung PM9A3 (data centre) | 0.0016 ms | 0.0007 ms |

- **Who gets it wrong by default on a Mac:** SQLite's `fullfsync` is off by default. PostgreSQL needs `wal_sync_method = fsync_writethrough`. LevelDB, RocksDB and LMDB use `F_FULLFSYNC`.
- **For us:** a benchmark that shows thousands of confirmed writes per second from one Mac client is a sign of a missing flush. Group commit (one sync shared by many waiting writers) is required.

### F5. The usual `F_FULLFSYNC` fallback is a hidden fsync retry
- **Level:** A in source. Not reproduced.
- **Evidence:** LevelDB (`util/env_posix.cc:403-415`) and SQLite with `fullfsync` on (`src/os_unix.c:3836-3849`) call plain `fsync` after **any** `F_FULLFSYNC` failure. TigerBeetle does the same and warns itself: "it's _not_ safe to fall back on posix.fsync unless it's known at startup that the disk … doesn't support F_FULLFSYNC" (`src/stdx/io/darwin.zig:1126-1131`).
- **Why it matters:** if the real flush fails with an I/O error, the second call can return success. The engine then confirms a lost write.
- **RocksDB does it right:** it returns the error (`env/io_posix.cc:1870-1873`).
- **For us:** test for support once, when the database opens. After that, any failure is final.

### F6. LevelDB does not sync the directory for a new log, and its test disk hides this
- **Level:** A in source. Not reproduced on a real file system.
- **Evidence:** `Sync()` syncs the parent directory only for a MANIFEST file (`util/env_posix.cc:334-389`). A new log is created at `db/db_impl.cc:1371`. Until the next MANIFEST sync, a "synced" write sits in a file whose name may not be on disk.
- **The test disk is kinder than the real one:** `TestWritableFile::Sync` syncs the parent directory itself for any new file (`db/fault_injection_test.cc:212-228`). The test therefore cannot see the missing call.
- **Related:** `CURRENT` is replaced by a rename with no directory sync after it (`db/filename.cc:123-139`). [Issue #195](https://github.com/google/leveldb/issues/195) has been open since 2014. RocksDB fixed its version of this in 7.7.0 (September 2022).
- **How often:** rare. The [OSDI '14 paper](https://www.usenix.org/system/files/conference/osdi14/osdi14-paper-pillai.pdf) notes that most file systems persist the directory entry together with the file. POSIX and the Linux man page do not promise it.
- **For us:** the simulated disk must drop a file whose directory was not synced. It must never help the engine.

### F7. Strong simulators still missed bugs, because of what they did not generate
- **Level:** B ([Jepsen on TigerBeetle, 2025-06-06](https://jepsen.io/analyses/tigerbeetle-0.16.11)).
- **Evidence:**
  - The simulator "corrupted entire sectors, rather than single bits", so a crash on a flipped padding bit was never reached.
  - Four fuzzers missed wrong query results. Two did no joins. The other two created objects that always sat next to each other in the index.
- **RocksDB said the same in 2022:** "Currently we only drop unsynced regular file data, but we should drop unsynced directory entries as well" ([post](https://rocksdb.org/blog/2022/10/05/lost-buffered-write-recovery.html)). Its fault file system has a function for this today (`utilities/fault_injection_fs.h:714`).
- **Still true:** the TigerBeetle bugs were fixed in 0.16.17 and 0.16.26. The lesson stays.
- **For us:** vary the size of the damage (bit, byte, sector, page). Vary the data shape. Count that each fault really fired.

### F8. Mutation testing shows which durability tests are empty
- **Level:** B ([Antithesis, 2026-09-25](https://antithesis.com/blog/2026/mutation-testing/), on rqlite).
- **Evidence:** an agent planted 19 bugs across 46 runs. The tests caught bugs for 11 of 13 safety properties. One of the two misses was `acked-write-survives-total-cluster-kill`, because disk faults were not switched on. **The durability test was green and proved nothing.**
- **SQLite does this too:** it changes each branch instruction to a jump or a no-op and checks that a test fails ([testing page, 7.6](https://www.sqlite.org/testing.html)). It warns that branches used only for speed give false alarms.
- **For us:** keep a list of planted bugs in the build. "Sync does nothing" is the first one. See answer Q5.

### F9. Checkpoint races are as dangerous as crashes: SQLite's WAL-reset bug
- **Level:** B ([SQLite, section 11](https://www.sqlite.org/wal.html)).
- **Evidence:** the bug probably existed from 3.7.0 (2010) to 3.51.2 (January 2026). It was fixed in 3.51.3 (2026-03-13). A commit reset the log while a second checkpoint started, so a later checkpoint skipped a confirmed transaction.
- **It was missed by one of the best-tested code bases.** With the known bug as a target, Antithesis hit it in 15 minutes using a generic workload of concurrent writes and checkpoints ([post, 2026-08-12](https://antithesis.com/blog/2026/wal-reset-bug/)).
- **How often:** SQLite says it is rarer than, or as rare as, SSD malfunctions.
- **RocksDB had a similar one:** a race when reusing old WAL files lost "acknowledged `sync` writes". Fixed in 11.14.0 (2026-11-05), `HISTORY.md:244`.
- **For us:** one writer thread owns the log and the checkpoint state. Never reuse a log file in place.

### F10. "Confirmed" often means "not yet synced"
- **Level:** B (Jepsen), A for the NATS default in source.
- **Evidence:**
  - [NATS 2.12.1](https://jepsen.io/analyses/nats-2.12.1) (2025-12-08) confirms at once but syncs every two minutes. One simulated power failure lost 131,418 of 930,005 messages. The default is still 2 minutes in v2.15.4 (`server/filestore.go:343`), and [issue #7564](https://github.com/nats-io/nats-server/issues/7564) is open.
  - [MariaDB Galera 12.1.2](https://jepsen.io/analyses/mariadb-galera-cluster-12.1.2) (2026-03-16) lost committed transactions when nodes crashed together. Its documentation had recommended the setting that skips the flush.
- **Root cause:** a product choice for speed, explained in a place that few users read.
- **For us:** sync before confirming, by default. If a faster mode exists, the response must state the level that was reached.

### F11. Deleting a file does not remove its data from an SSD
- **Level:** B ([FAST '11 paper](https://www.usenix.org/legacy/event/fast11/tech/full_papers/Wei.pdf)). The drives are old. I found no newer test of the same kind.
- **Evidence:** "All single-file overwrite sanitization protocols failed": 4% to 75% of the content stayed on SATA SSDs, and 0.57% to 84.9% on USB drives. The drive writes new data elsewhere and keeps old cells.
- **NIST agrees on direction:** [SP 800-88r2](https://nvlpubs.nist.gov/nistpubs/SpecialPublications/NIST.SP.800-88r2.pdf) (September 2025) says vendor erase commands "typically operate at the device level and cannot be applied to a subset". It names cryptographic erase (destroy the key, not the data) as the way to support some partial erasure.
- **For us:** we can prove "no file we own contains it". We cannot prove "the flash chips do not contain it" without encryption. See answer Q6.

### F12. An append can damage the confirmed record just before it
- **Level:** A for SQLite's rule. The count comes from my own small model.
- **Evidence:** a disk writes whole sectors. If a new record shares a sector with a confirmed one, a torn write can destroy both. SQLite calls the safe case ["powersafe overwrite"](https://www.sqlite.org/psow.html) and otherwise pads the log to the next sector (`src/wal.c:4310-4319`).
- **My model:** without padding, a plain crash lost confirmed records in 969 of 16,971 runs. With padding, 0. The model's damage rates are invented, so read it as "possible or not", not "how often".
- **For us:** end each commit on a 4 KiB boundary. Never write into a block that holds confirmed data.

---

## 3. Direct answers

### Q1. Safe order of operations

"Sync" means `F_FULLFSYNC` on macOS. On Linux it means `fdatasync` for log data and `fsync` for new files and directories. Check every return value.

**Append to a log**
1. Write the record at a known offset. Loop on short writes.
2. Pad to a 4 KiB boundary at the end of the commit group.
3. Sync the file.
4. Confirm the write only after the sync returns success.

**Create a file (for example a new log segment)**
1. Create it. Reserve its full size and fill it with zeros.
2. Write the header.
3. Sync the file.
4. Sync the parent directory.
5. Only now may a confirmed write depend on this file.

The Linux man page is clear: fsync "does not necessarily ensure that the entry in the directory containing the file has also reached disk".

**Replace a file atomically**
1. Write a temporary file in the **same directory**.
2. Sync the temporary file.
3. Rename it over the old name.
4. Sync the directory.

PostgreSQL's `durable_rename` also syncs the old target first and the new name after (`fd.c:786-858`). ext4 has a rescue for programs that skip step 2 (`auto_da_alloc`). Do not depend on it.

**Delete an old log after a checkpoint**
1. Write all checkpoint files. Sync each one. Sync the directory.
2. Replace the manifest (the file that lists the live files) with the four steps above.
3. Only after the directory sync succeeds, unlink the old log.
4. Sync the directory again. Report space or data as "gone" only after this.

The sync between steps 2 and 3 is required. The OSDI '14 study found that Btrfs and ext2 can reorder directory operations, so the unlink could reach the disk before the rename.

**Linux and macOS differences**

| Topic | Linux | macOS |
|---|---|---|
| Durable call | `fsync` or `fdatasync`; flushes the drive cache | `fcntl(F_FULLFSYNC)` |
| Order-only call | none in common use | `F_BARRIERFSYNC` |
| Skip the page cache | `O_DIRECT` | `F_NOCACHE` |
| Cost, small write | 0.001 to 3 ms, set by the drive | about 1.5 to 2.8 ms here |

**One saving on macOS.** The man page says `F_FULLFSYNC` drains the whole device queue, so data already `fsync`ed on the same device is also persisted. A checkpoint of N files can `fsync` each file, then make **one** `F_FULLFSYNC` before the manifest and one after the rename. This rests on documentation. I did not test it with a power cut.

### Q2. What must happen when fsync returns an error
1. Do not confirm any write in that group. Return "outcome unknown", not "failed": the write may still appear after a restart.
2. Do not retry the sync. The one exception is `EINTR`, which PostgreSQL retries (`fd.c:449-453`).
3. Move the engine to a permanent error state. Refuse all writes and checkpoints. Do not delete any log. LevelDB does this for its log (`db_impl.cc:1248-1252`).
4. Reads may continue from memory that was confirmed before the error.
5. Leave this state only by closing and reopening the database.
6. **At reopen, do not trust the page cache.** Read the log with `O_DIRECT` or `F_NOCACHE`. Then write the recovered state to **new** files, sync them, and switch the manifest. New files hold dirty pages, so the sync really writes them.
7. Serve requests only after step 6. A recovered but unsynced record must not be shown and then lost.

Handle `ENOSPC` (disk full) the same way if it comes from a sync. The Linux man page lists it as a possible fsync error. If it comes from reserving space, before any write, it is a clean refusal.

### Q3. Damage at the tail or in the middle

**A checksum alone cannot tell them apart.** The rule that works is: *can a later valid record prove that the damaged one was already durable?*

Record format:

`crc32c | length | epoch | lsn | durable_lsn | type | payload`

- `durable_lsn` is the highest LSN whose sync had already returned when this record was written.
- `epoch` goes up by one at each open. A segment holds records of one epoch only.

Recovery:
1. Read records in order until the first bad one. Call its expected LSN `L`.
2. If the read itself returned an I/O error, **refuse to open**. An unreadable log is not a short log.
3. Search the rest of this segment and all later segments for valid records of the same epoch.
4. If one has `durable_lsn >= L`: this is **corruption of confirmed data**. Refuse to open normally. Offer a read-only salvage mode. Change nothing on disk.
5. If later records exist but none proves it: this is a **torn tail** with reordered sectors. Drop everything from `L`.
6. If nothing valid follows: treat it as a torn tail and drop it, but log the position and size.
7. Never append after a dropped tail. Start a new segment with a new epoch. LevelDB [issue #1287](https://github.com/google/leveldb/issues/1287) (open) shows the damage when this is skipped.

**There is a limit.** If the *last* confirmed group is damaged, no later record can prove it. The FAST '18 paper calls this "a fundamental limitation in log-based systems". We can shrink the window: after a short idle time, and at clean shutdown, write and sync one empty **seal record** that carries `durable_lsn`.

I checked these rules with a small Python model (20,000 seeds per rule, 32-byte sectors, random reordering, torn and garbage sectors, then one flipped bit in a confirmed record):

| Rule | Plain crash: confirmed lost | Plain crash: holes | Plain crash: false refusals | Bit flip: silent loss |
|---|---|---|---|---|
| Skip and continue (LevelDB style) | 0 of 16,971 | 1,741 | 0 | 16,877 of 16,877 |
| Stop at first bad (SQLite, RocksDB style) | 0 | 0 | 0 | 16,877 |
| Refuse if any valid record follows | 0 | 0 | **1,741** | 3,138 |
| `durable_lsn` rule | 0 | 0 | 0 | 6,655 |
| `durable_lsn` rule with seal | 0 | 0 | 0 | 2,867 |

- With the `durable_lsn` rule, **every** silent loss was in the last confirmed group. Damage in any earlier group was caught in all runs.
- With the seal, no loss remained when the log was idle at the crash. The 2,867 left were all in the last group of a busy log.
- The model's logs are short (at most 10 groups), so the last group is over-represented. Do not read these as real-world rates.
- Appending after a dropped tail without a new epoch brought a dropped record back in 35 of 20,000 runs. With a new epoch: 0.

### Q4. The crash model, behind one file-system interface

**Interface.** Keep it to what the engine needs:

```
Fs:   open, create(size), rename, unlink, list, sync_dir, lock, free_space
File: read_at(offset), write_at(offset), sync, size, close
Also: Clock, Random, Scheduler   (so one seed replays one run)
```

Leave out `mmap`, `append`, `truncate` and any "sync but not really" option. With `mmap` the OS can write a dirty page at any time and the program gets no warning. An I/O error arrives as a signal, not a return value ([CIDR '22](https://www.cidrdb.org/cidr2022/papers/p13-crotty.pdf)). A simulated disk also cannot sit behind it.

**State.** Each file has `cache` (what reads see), `durable` (what survives power loss) and `pending` (writes since the last good sync). Each directory has `names_now`, `names_durable` and `pending_ops`.

**Rules.**

| Event | What the simulator does |
|---|---|
| `write_at` | Change `cache`. Add to `pending`. |
| `sync` succeeds | Copy `cache` to `durable`. Clear `pending`. **Do not** touch the directory. |
| `sync` fails | Persist a random subset of pending sectors. Clear `pending`. By seed, keep the new cache (ext4, XFS) or revert it (Btrfs). The next `sync` returns success. |
| `sync_dir` | Copy `names_now` to `names_durable`. |
| Process kill | Keep `cache` and `pending`. Drop only engine memory. |
| Power loss | For each pending 512-byte sector choose: old, new, an earlier pending version, torn part, or garbage. For each pending name change choose: happened or not. Each rename stays atomic. The file size may be old or new. |
| Read or write error | Return `EIO`. Bad sectors stay bad until rewritten. |
| Full disk | A byte budget. `create` and `write_at` return `ENOSPC`. `sync` may too. Freed space returns only after `sync_dir`. |
| Bit rot | In `durable`: flip one bit, zero a sector, or swap two 4 KiB blocks. Never mix this with the pure crash runs. |
| Slow I/O | The scheduler completes operations in any legal order. |

**Different faults have different promises.** This is the part most often missed.

| Fault | The engine must |
|---|---|
| Crash or power loss, any time, any number of times | Open by itself. Lose no confirmed write. **Never refuse to open.** |
| Sync or write error | Stop confirming. After reopen, lose no confirmed write. |
| Full disk | Give a clear error. Reads and **deletes** still work (keep reserved space). |
| Bit rot | Return right data or an error. Never wrong data, never silently missing data. |

**Where to crash.** Run the workload once and count its N disk operations. Then crash before, during and after each operation, with several seeds each. Then crash again *during recovery*. SQLite's TH3 does the loop. The [OSDI '18 paper](https://www.usenix.org/system/files/osdi18-mohan.pdf) supports short workloads: most reported file-system crash bugs needed three or fewer operations, and its tools found 24 of 26 known bugs. Then run long random workloads as well.

**Good models to read:** SQLite `src/test6.c:29-107` (the shortest), FoundationDB `AsyncFileNonDurable.h:397-508` (per page and per sector choices), TigerBeetle `src/testing/storage.zig` (misdirected writes).

### Q5. Testing the tests, and what to assert

**Four checks on the tests**
1. **Planted bugs.** Keep each one behind a test-only build flag. CI must fail if any survives a fixed seed budget. Record how many seeds each needs.
2. **Fault counters.** Each fault type and each recovery branch has a counter. A run where a counter is zero fails. FoundationDB has 751 `CODE_PROBE` uses for this. TigerBeetle calls them marks (`src/testing/marks.zig`).
3. **Automatic mutation** on the log, recovery and manifest code only. [Mull](https://github.com/mull-project/mull) does this for C++ through LLVM (0.39.2, 2026-12-14). I did not run it.
4. **Branch coverage** on the same three modules. Coverage is a floor, not proof. SQLite says its 100% MC/DC level is "probably not cost effective for a typical application".

**Planted bugs to start with**

| Planted bug | Invariant that must catch it |
|---|---|
| `sync` returns OK and does nothing | 1 |
| Confirm before the sync returns | 1 |
| Skip the directory sync for a new segment | 1 |
| Rename the manifest before syncing it | 5 |
| Unlink the old log before the directory sync | 1 |
| Retry a failed sync and continue | 1 |
| Ignore the checksum | 2 |
| Skip a bad record and continue | 2 |
| Append after a dropped tail with the same epoch | 2 |
| Replay a delete before its insert | 3 |
| Treat a log read error as end of file | 1 |
| Checkpoint records LSN + 1 | 1 |

**Invariants after every recovery.** The checker keeps a simple in-memory copy of all operations and their status: confirmed, unknown or not sent.
1. **Durable:** every confirmed insert, update and delete is present.
2. **Prefix:** the state equals the first `k` operations for one `k`. `k` is at least the last confirmed operation. There are no holes, and batches are all or nothing.
3. **No return from the dead:** a confirmed delete never reappears. A dropped unknown write never appears later.
4. **Stable:** recovering twice gives the same state. A crash during recovery changes nothing.
5. **Files agree:** every file in the manifest exists with the right size and checksum. No other file remains after cleanup.
6. **Index agrees:** each live id is reachable by exact search. The index holds no deleted or missing id. The counts match.
7. **Order:** the next LSN is higher than any LSN on disk. The epoch went up.
8. **Alive:** the engine can insert, delete, checkpoint, close and reopen.
9. **Purged:** after a confirmed purge, the marker bytes are in no file (see Q6).
10. **Repeatable:** the same seed gives the same operation trace.

RocksDB uses invariant 2 in the same form: it checks that recovery "matches a prefix of the trace".

**Check the simulator against reality too.** Run some workloads on a real file system with `kill -9`. On Linux, also run them on [LazyFS](https://github.com/dsrhaslab/lazyfs), which drops unsynced data. `kill -9` alone cannot find a missing sync, because the page cache survives it.

### Q6. Making deletes real without weakening crash safety

**Offer two steps with two honest names.**
- **Deleted:** the delete record is synced in the WAL. The id never appears again, even after a crash. This is fast.
- **Purged:** the bytes are gone from every file we own. This is slower, and the engine reports it separately.

**Purge order**
1. Write new data and index files without the deleted vectors. Include quantized copies and graph links.
2. Sync them. Sync the directory.
3. Replace the manifest. Store the LSN covered by this checkpoint and the list of files to remove.
4. Unlink the old data files **and all WAL segments up to that LSN**. The original insert, with the full vector, is still in the log.
5. Sync the directory. Record "purge complete up to LSN X" in the manifest.

If a crash happens at any step, the manifest still names one complete set of files. Recovery repeats steps 4 and 5. The old data is removed only after the new data is durable, so safety is never traded away. The real cost is extra writing, extra space during the rewrite, and delay.

**Do not overwrite the vector in place.** A crash in the middle damages live data, and on an SSD the old cells remain anyway. SQLite's `secure_delete` zeroes content in place, but it is normally off.

**How to prove it**
1. *In tests:* insert vectors with a unique byte pattern. Purge. Search every file for the pattern in raw, normalized and quantized form. Run this under crashes too.
2. *For users:* return a receipt with the delete LSN, the purge LSN and the removed file ids. State its scope: this data directory only.
3. *For the physical disk:* only encryption gives this. Encrypt each segment with its own key. Purge destroys the key. The key table must itself be protected by a key held **outside** our files (an OS keychain or a key service). Otherwise the old key table has the same SSD problem.

**Never claim more than this.** File-system snapshots, backups, replicas and swap are outside the engine.

---

## 4. The 10 most likely mistakes in a first storage engine

1. Using `write` or C++ `flush()` and believing the data is on disk.
2. Using plain `fsync` on macOS.
3. Forgetting to sync the directory after create, rename or unlink.
4. Ignoring the return value of `fsync`, or retrying it.
5. Confirming the write, or making it visible to readers, before the sync returns.
6. Treating any bad record as the end of the log, including a read error.
7. Appending after a torn tail, or reusing a log file, without a new epoch.
8. Deleting the old log before the new manifest is durable.
9. Testing only with `kill -9`, which keeps the page cache and hides every missing sync.
10. Trusting a length field before its checksum is verified. A damaged length can cause a huge allocation or a read past the end.

---

## 5. Worth copying

- **PostgreSQL:** stop on sync failure, and one shared `durable_rename` function that all code uses.
- **SQLite:** a file-system interface that tests can replace, crash loops over every I/O operation, and faults stacked on faults (an I/O error during crash recovery).
- **TigerBeetle:** fsync the file at open, *before* reading it, so no decision rests on data a crashed process left unsynced (`darwin.zig:1105-1112`). This helps after a crash. It does not help after a failed fsync, because those pages are already marked clean.
- **FoundationDB:** probes that prove rare paths ran.
- **RocksDB:** the prefix check for recovery, and treating a log read error differently from a checksum error (`db_impl_open.cc:1787-1794`).
- **etcd:** before it cuts a damaged tail, it copies the file to `.broken` (`repair.go:67-89`). This keeps the evidence.
- **CTRL paper:** evidence of completion stored apart from the entry itself.

---

## 6. Evidence against our working ideas

- **Idea 1 (confirmed writes can be lost in a crash) is true, but it may not be the biggest fault.** Jepsen found 96 issues in ParticleDB. "Most issues required just a single server, single client, and no faults." They were mainly in query, constraint and transaction logic, not in crash handling. A checker that compares normal results with a simple model should come before the crash simulator, or with it.
- **Several crash bugs are rare in practice.** The missing directory sync is mostly hidden by ext4 and XFS. SQLite calls its WAL-reset bug as rare as SSD malfunctions, or rarer.
- **Idea 2 (real deletes conflict with crash safety) is mostly wrong.** With write-new, sync, switch, unlink, there is no conflict in safety. The conflict is with cost, delay, SSD hardware and copies outside our control.
- **"Never lose a confirmed write" cannot be promised on one disk.** If the last confirmed group is damaged after the sync, one machine cannot always detect it, and it can never repair it. The honest promise is: "survives process crash, OS crash and power loss, if the drive honours flush. Detects later damage, except in the last group of a busy log."
- **A strict sync on each write is slow on consumer hardware.** About 370 syncs per second at 2.7 ms on this Mac. Users who load millions of vectors one by one will complain. Batch insert and group commit must be easy, or they will ask to turn safety off.
- **Ideas 3 to 6** (schema changes, filters, recall, memory) are outside this topic. I did not look for evidence on them.

---

## 7. Must decide on day one

1. **All disk access goes through one interface**, with clock, random numbers and scheduling. Adding this later means rewriting the engine.
2. **No `mmap` for data that must be correct.** It cannot be simulated, and it blocks encryption and clean error handling. Cost: we must write our own cache.
3. **WAL record format:** checksum, epoch, LSN, `durable_lsn`, format version, and 4 KiB alignment at each commit.
4. **Immutable data files plus one manifest.** This makes purge, checkpoint and recovery the same operation. Cost: more rewriting than update in place.
5. **What "confirmed" means,** and that it is the default. It becomes part of the public API.
6. **Three outcomes in the API:** confirmed, refused, and unknown. Clients need the third one to retry safely, so each write needs an id that makes a retry harmless.
7. **Delete and purge are separate states** in the API and in the manifest.
8. **A key id field in each segment header,** even if encryption comes later.
9. **One writer thread** for the log and the checkpoint.
10. **Refuse to open on proven corruption,** and ship a salvage tool with the first release. Without the tool, refusing looks like total data loss.

---

## 8. Not checked

- **No real power cut was done.** All durability claims for macOS come from Apple's man pages.
- **APFS and directory entries:** I found no public statement on whether `F_FULLFSYNC` on a new file also persists its name. An Apple forum thread on this topic (857061) was blocked by a security check. Sync the directory as well.
- **The macOS timings** are from one laptop, on battery, with other programs running. Repeat them on mains power.
- **F5, F6 and the LMDB macOS path** were read in source and not reproduced. I reported nothing upstream.
- **My recovery model** is about 100 lines of Python with invented fault rates. It checks logic, not frequency. It is not product code. It sits in the session scratch folder and may be deleted: `/private/tmp/claude-501/-Users-mehak-Desktop-Personal/07e53cea-6a35-46aa-98b3-add0fafbfaf9/scratchpad/research-storage/bin/wal_model.py`
- **Current kernels:** the ATC '20 results are from Linux 5.2.11. I did not test a newer kernel.
- **SSD erasure:** the FAST '11 drives are about 15 years old. Modern drives may differ.
- **Windows** was not studied. A [LevelDB pull request](https://github.com/google/leveldb/pull/1388) reports that flushing the parent directory on NTFS writes no metadata.
- **Vendor posts** from Antithesis sell a testing product. I used them for facts that also appear in public issues or SQLite's own pages, except the rqlite numbers in F8.
- **Jepsen's Orkes Conductor and Capela reports** were only searched for sync and loss terms, not read in full.
