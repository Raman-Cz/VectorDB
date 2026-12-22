# Open questions from the model test and the crash checker

Written on 2026-12-23, from `API.md`, `DESIGN.md` and the headers only. The engine did not exist.
The numbers are fixed, because the code names them. Questions 39 to 42 came with the harsher simulated disk.

**Answer of the lead, 2026-12-23:** every proposal is accepted, and the documents now say it. Notes:
- 5: such a write is not logged and answers with the current seq.
- 12: the database stays writable. 13: a failed remove never matters; a failed create or rename of the manifest makes the engine read-only.
- 15: yes. 16: a wrong request is refused before the state is looked at. 17: `resource_exhausted`, but only if the current memtable is full too. The first run on the engine showed that the design was not clear here. More than two never wait.
- 19: `not_found`. 36: 1 to 10,000.
- 43: no. The write syncs the log first if something is not synced, and then answers `disk`.
- 39: accepted, with `remove_folder`. If the process also dies between the failed sync and the removal, the gap stays: that needs three faults in a row.

When the list was written, `API.md` and `DESIGN.md` did not decide these cases. The checker (`tests/model/`) follows each proposal below.
If you decide differently, change the documents first, and then the file in the last column.

- **Strict** means: an engine with another behavior fails the test.
- **Lenient** means: the checker accepts every answer that is named.

## A. Confirmed writes and crashes

| # | Question | Proposal | Checker | Where |
|---:|---|---|---|---|
| 1 | Create, drop and change of a schema return only a seq. Which level do they reach? | Always `disk`. A client cannot ask for less, so it must not get less in silence | Strict | `runner.cpp` |
| 2 | What does `durable_seq` promise? | Every request up to `durable_seq` survives a power cut | Strict | `runner.cpp` |
| 3 | What are `seq` and `durable_seq` right after an open? | Both are the seq of the last recovered request, because the open writes the whole state to synced files | Strict | `recovery.cpp` |
| 4 | An open loses `os` writes. May their seq numbers be used again? | Yes. The pair (`epoch`, `seq`) is unique, `seq` alone is not. `API.md` should say so, because the HTTP answer has no `epoch` | Lenient: only a second use without an open between fails | `runner.cpp` |
| 5 | A write changes nothing (missing ids, empty list). Does it get its own seq? | Not needed. The answer is ok with counts of 0. A crash may lose such a seq | Strict since the answer: the current seq, and nothing in the log | `runner.cpp` |
| 6 | A sync fails, and then the process is killed. Must `os` writes survive? | No. After a failed sync the OS may drop the bytes. `API.md` should name this exception to "`os` survives a killed process" | Lenient | `runner.h` |
| 7 | Do a flush, merge, purge or seal also confirm earlier `os` writes? | Yes. Section 6, step 4 syncs the log before each manifest | Strict after ok | `runner.cpp` |
| 8 | May a refused open write to the folder? | No. All checks come before the first write, also the checks of segment bodies. `DESIGN.md` says this for the manifest and the log only | Strict | `recovery.cpp` |
| 9 | Which code does a refused open give? | Changed bytes: `damaged`. A read error of the disk: `damaged` or `io_error` | Strict | `recovery.cpp` |
| 10 | Does `check()` report a changed byte in the padding of a segment? | Yes. The checksums cover every byte of the file | Strict | `recovery.cpp` |
| 39 | The first open creates the folder, and the sync of the parent folder fails. The next open syncs again and gets ok, but the folder name is still not safe | See "The lost folder" below | Strict since the answer. A counter shows the loss by three faults in a row | `recovery.cpp` |
| 43 | **New, not answered.** Requests 1 to 5 are `os` writes. Then a `disk` write changes nothing. May its answer say `"durability": "disk"` with seq 5, although seq 5 is not synced? | No. It syncs the log first, or it answers `os`. Otherwise a client believes that seq 5 is safe | Lenient: such an answer does not count as a confirmation | `runner.cpp` |

**The lost folder (question 39).** This is a gap in `DESIGN.md` section 7, not only a missing word.
- The simulated disk shows it in about 1 of 130 runs with mixed faults. A power cut then takes the whole database, with confirmed `disk` writes in it.
- The second sync says ok, because the system has already dropped the failed change. A new open cannot see that an earlier sync failed.
- **Proposal:** if this sync fails, `open()` removes `LOCK` and the new folder again, and reports the error. The next open then creates the name again, and its sync covers the new name. This needs a call `remove_folder` in `Fs`.
- **Rejected: only write it down as a limit.** It costs nothing, but a confirmed write can then be lost.
- **Done:** `judge_new_folder` in `recovery.cpp` is strict. It accepts a folder that stays only after a further fault in the same open.

## B. Full disk and read-only

| # | Question | Proposal | Checker | Where |
|---:|---|---|---|---|
| 11 | `io_error` exists in `status.h`, but not in the code list of `API.md`. What does it mean for a write? | "Nothing changed", as for every code except `outcome_unknown`. Add it to `API.md` | Strict: the write must never appear | `runner.cpp` |
| 12 | A write or sync fails in the target folder of a backup. Is the database read-only? | It should stay writable. The failure says nothing about its own files, but section 4 says "any file or folder" | Strict since the answer: writable | `judge.cpp` |
| 13 | A change that is not for the log (also create, rename, remove) fails without "disk full". Read-only? | Section 4 names the log only | Strict since the answer for a failed remove (writable) and for a failed create or rename of the manifest (read-only). Lenient for a failed create or write of another file | `judge.cpp` |
| 14 | Do changes of the schema count as deletes on an almost full disk? | A drop may use the reserve. Create and change may not | Strict since the answer | `runner.cpp` |
| 15 | The last flush failed on a full disk. Are deletes still accepted? | They should be, if the reserve is free | Strict since the answer: accepted if the reserve is free | `judge.cpp` |
| 16 | An illegal request reaches a read-only database. Which code? | Either code | Strict since the answer: its own code. Lenient for `not_found` and `already_exists`, and for changes of the schema, because these need the state | `judge.cpp` |
| 17 | In manual mode, two sealed memtables wait and nobody runs a step. What does a write answer? | `resource_exhausted`. Waiting would never end | Strict since the answer: `resource_exhausted` | `judge.cpp` |
| 40 | A read, a list or a question for the free space fails once while the database is open. Read-only? | No. `API.md` gives only one reason for `read_only`: a failed write or sync. The call answers `io_error` or `damaged`, nothing changes, and the next call works | Strict: only `io_error` | `judge.cpp` |
| 41 | A full disk refuses a write that is not for the log. May the answer be `outcome_unknown`? | No. Nothing changed, so the answer is `resource_exhausted`. `outcome_unknown` needs a failed sync, a failed write of the log, or another error than "disk full" | Strict | `judge.cpp` |
| 42 | Which clock measures the purge age? The log stores the wall clock, and somebody can set it back | The age may be too long after that, but never endless. Time limits of a search use the steady clock only | Lenient for the age: the checker waits longer by the jump. Strict for searches | `runner.cpp` |

## C. Requests and codes

| # | Question | Proposal | Checker | Where |
|---:|---|---|---|---|
| 18 | A request has several faults. Which code? | The code of any of them | Lenient | `rules.h` |
| 19 | A row, filter, delete or search names a vector or text field that is not declared. Which code? | `not_found` fits the table in `API.md`. One code should be chosen | Strict since the answer: `not_found`. Lenient if the request names no field and the collection has none | `rules.cpp` |
| 20 | A number is outside its range. Which code? | Above a limit of section 8: `too_large`. Below the lowest value, or `effort` outside 10 to 4096: `invalid_argument` | Strict | `rules.cpp` |
| 21 | The same id stands twice in one `put`. What are the counts? | One per different id | Strict | `model.cpp` |
| 22 | The same id stands twice in one `set`. Do both changes apply? | No. The last one wins completely, as for `put` | Strict | `model.cpp` |
| 23 | Does `missing` of a `set` name an id twice? | No, once. Any order | Strict for the count | `runner.cpp` |
| 24 | `get` asks for the same id twice | It returns the row twice, in the order of the request | Strict | `runner.cpp` |
| 25 | May a declared field hold `null`? May a `float` field hold the integer 7? | Yes to both. An `int` field refuses 3.0 | Strict | `rules.cpp` |
| 26 | JSON `null` in the metadata of a `set` removes the key. How can a client store null with `set`? | Only with `put`. In C++, an empty optional removes, and `Value{null}` stores null | Strict | `model.cpp` |
| 27 | A collection starts without a vector field. Which field is the default later? | The first one that is added. `stats()` shows its name | Strict | `model.cpp` |
| 28 | May a vector field, a text field and a metadata field have the same name? | Yes. The three kinds are separate | Strict | `rules.cpp` |
| 29 | One schema names a field twice | `invalid_argument` | Strict | `rules.cpp` |

## D. Reading and searching

| # | Question | Proposal | Checker | Where |
|---:|---|---|---|---|
| 30 | What does `get` return for a `cosine` field? | The unit vector, because only this one is stored. `API.md` should say it: the client does not get back what it sent | Strict | `compare.cpp` |
| 31 | Is an empty text a text? | Yes. It counts for `N` and for the average length | Strict | `model_search.cpp` |
| 32 | Which form of BM25? | `idf = ln(1 + (N - n + 0.5) / (n + 0.5))`, and the count part has the factor `k1 + 1`. The formula belongs in `DESIGN.md` section 10 | Strict | `model_search.cpp` |
| 33 | Which hits of a hybrid search have a `vector_score` or `text_score`? | Only hits in the best `max(100, 4 * k)` of that side. In a search with one side, that score is equal to `score` | Strict | `compare.cpp` |
| 34 | What is `rows_without_vector` in a search by text only? | 0 | Strict | `model_search.cpp` |
| 35 | A filter uses the name of a vector or text field. Is it in `unknown_fields`? | Yes, if no row has metadata with this name. Only `fields` declares metadata | Strict | `model_search.cpp` |
| 36 | `list` with `limit` 0, and with a very large `limit` | 0: `invalid_argument`. The highest value is not defined, so the checker does not test it. `API.md` needs a limit | Strict since the answer: 1 to 10,000, also for the ids of a `get` | `rules.cpp` |
| 37 | When is `next` null? | If no more row matches, also when the page is exactly full | Strict | `model_search.cpp` |
| 38 | What is a "part" of a filter? | Every node, also `and`, `or` and `not`. 1,024 parts are legal, and 1,025 are `too_large` | Strict | `rules.cpp` |

## E. Not decided and not tested

1. How bytes and depth of metadata are counted near 1 MiB and depth 16. The test uses 0.9 MiB and 1.1 MiB, depth 13 and 21.
2. Whether a filter at exactly depth 16 is legal, and whether the outermost part counts as depth 1. The random filters have at most 3 levels.
3. Words above 128 bytes: whether the cut may split a character.
4. An invisible joiner at the start or the end of a word.
5. The 1,001st collection. `API.md` sets the limit, but the test does not create so many.
