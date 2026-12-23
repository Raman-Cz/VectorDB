# What we did with each review finding

Written on 2026-12-22 and 23. "Design" means `DESIGN.md`.

## Review A: storage (17 serious findings, all accepted)

| # | Finding | Answer |
|---|---|---|
| 1, 2 | Log rotation misses two syncs | Design 5, "Rotation" |
| 3 | The manifest does not name the live logs | Design 5 and 6. The log header also stores its first group number |
| 4, 5 | Deletes get lost between a merge and a flush | **Changed more than asked.** Marks no longer have their own files. The manifest holds all of them, so two jobs cannot publish different sets |
| 6 | "Last seq" moves at a merge | Renamed to `flushed_seq`. Only a flush or recovery changes it |
| 7 | File numbers are reused | Design 6: highest number in the manifest and in the folder |
| 8, 9 | A logged request or schema no longer fits at replay | Second check by the committer. Schemas are stored as of `flushed_seq` |
| 10 | A small metadata change needs an old vector at replay | The log gets the complete row. Cost: more log for small changes |
| 11 | A logged result above 64 MiB | Refused before the log |
| 12, 13 | Full disk and missing manifest block an open | Design 7 |
| 14, 15 | Purge and backup race with a merge | Design 12: one job queue, and a backup protocol |
| 16 | User data can look like a log group | 16 secret bytes in each group's checksum |
| 17 | A child process keeps the lock | `fcntl` lock plus a table in the process |

All 17 ambiguous rules were settled with the proposed wording or a close form of it.

## Review B: search (15 serious findings, all accepted)

| # | Finding | Answer |
|---|---|---|
| S1, S2 | Lost deletes | Same change as A4 and A5 |
| S3 | The `dot` graph can be very poor | Longest rows first. Every graph must pass a check, or it is not used |
| S4 | 8-bit codes can lose all information | **Changed more than asked.** Each code stores its error, so a scan knows which rows need a full check. Nine data sets gave recall 1.000 (`bench/baseline/code_bounds.py`) |
| S5 | Filtered graph search has no stopping rule | The list of matching rows decides, with a work limit |
| S6 | Copies of one vector trap the graph | One node for equal vectors |
| S7 | Numbers and Hindi words are cut | Letters, marks and digits. No normalization in v0.1, and we say so |
| S8 | A half-filled vector field looks complete | `rows_without_vector`. The default cannot switch while it is above 0, unless forced |
| S9 | Finite numbers give infinite scores | 64-bit lengths and a length limit |
| S10 | A read can miss a row that is being replaced | Link to the older version |
| S11 | The memtable lock blocks writers | No lock for vector scans |
| S12 | Graph builds are slower than writes | Graph after publish, waiting writers, a largest segment size |
| S13 | Keyword scores change after a merge | Only visible rows are counted |
| S14 | The quality number is too good | Only graph searches are sampled, and scores are compared |
| S15 | One old delete rebuilds a whole graph each day | Purge age 7 days instead of 24 hours, and builds from codes |

## Review C: scope, API and security (11 "must change", 10 accepted in full)

| # | Finding | Answer |
|---|---|---|
| M1 | Weak reasons for our own file format | D3 rewritten. SQLite for rows is named as the strongest rejected option. The goal sentence is in the design. **The owner should confirm it** |
| M2 | Build order | **Partly.** Exact search comes first. The graph is built beside it, because it touches no disk and blocks nobody |
| M3 | A web page can delete data | `API.md` section 9 |
| M4 | The API is too vague | `API.md` |
| M5 | `complete: true` misleads | Replaced by `exact`, `stopped_early` and `rows_without_vector` |
| M6 | Fuzzing stops at the checksum | The fuzzer writes correct checksums again |
| M7 | Three promises too strong | Corrected |
| M8 | The purge age misses the log and dropped fields | Design 8 and 12 |
| M9 | A typo in a filter can delete everything | Declared fields only, `dry_run`, `unknown_fields` |
| M10 | The lock is not specified | Design 13 |
| M11 | Code rules | `CODE_RULES.md` |

**Cuts that we did not follow, and why.** The owner asked for the search graph, a dashboard, a comparison with other products and research on the next step. They stay, but later in the order, and the first ones to go if time runs out.
**Cuts that we followed:** listening on other addresses, full vectors on disk, x86-specific code.

## Review A2: storage again, on draft 2 (10 findings, all accepted)

The lead ran the reviewer's model again with other seeds: 0 failures in 268,594 runs with the fixes. The model is in `docs/reviews/model/`.

| # | Finding | Answer |
|---|---|---|
| 1 | A backup has marks, but not the log behind them | Design 12. The copy includes the logs. **Changed more than asked:** a backup does not flush any more |
| 2 | The log sync before a publish misses marks that a merge used up | Design 6, step 4: sync if anything is not synced |
| 3 | No clear stop after a failed log write | Design 4. **Added:** a check of the free space before each group |
| 4 | A field name is used again | Design 3: field numbers. The interface had them, the text did not |
| 5 | The log header of an unfinished open counts as proof | Design 5, rule 5: same epoch only |
| 6 | The epoch check has no reference | Design 5, rule 3: the header of the same file |
| 7 | An existing folder without a manifest | Design 7: always sync the parent folder |
| 8 | Collection numbers are not stored | Design 6: the next number, as it was at `flushed_seq`. The interface had it, the text did not. A counter instead of the seq, because one request can create several fields |
| 9 | A second handle on `LOCK`, or a second path | Design 13. The code already did this. A test for the second path was added |
| 10 | Damage in the last log group removes an old row | Design 5 and 6: `durable_group` in the manifest |

**Unclear rules:** 1 to 5 use the proposed wording. 6 is solved another way: a flush leaves out dropped collections (D27). 7 is a known limit (design 15).

## Reviews of the code

Agents who had not written the code reviewed each part. Their reports are stored as they were written, so line numbers and faults belong to the named commit. Folder names like `build/wt-...` and `<scratch>` were temporary.

| Report | Part | Most serious finding |
|---|---|---|
| [code-store.md](code-store.md) | Data files, disk, simulated disk | The simulated disk was kinder than a real one |
| [code-wal.md](code-wal.md) | Log | A damaged newer log could hide confirmed groups without a word |
| [code-index.md](code-index.md) | Vector search | A graph said "0.99, trusted" while half of the rows in small groups could not be found |
| [code-filter-text.md](code-filter-text.md) | Filters, words | A legal filter could run for 20 seconds, and nothing could stop it |
| [code-engine.md](code-engine.md) | Engine without merge, purge, backup, check, salvage | 1,000 collections used up all open files, and the database could not be opened again |
| [code-jobs.md](code-jobs.md) | Merge, purge, graph jobs, backup, check, salvage | A log that somebody shortened from outside lost confirmed rows without a word. A purge with a full memory budget never ended |
| [code-service.md](code-service.md) | HTTP server, command line, C interface | `DELETE .../docs%2F` dropped the collection `docs` |

The commits after each report hold the fixes. A finding that was not fixed is a limit in [DESIGN.md](../DESIGN.md) section 15.

**Small notes that are still open.** They come from the first use of the server in [code-service.md](code-service.md) (notes 4, 9, 10, 12, 13 and 15). None of them can lose data or give a wrong answer:
- `vecwell --version` and `vecwell help` do not exist. `vecwell --help` does.
- A `GET` of a call that needs `POST` does not say so.
- A delete by an undeclared field does not name the call that adds a field.
- The error for `NaN` in a body does not say that JSON has no `NaN`.
- `export` while the server runs does not say "stop the server first".
- `serve` in a folder with other files puts its files next to them, without a warning.
