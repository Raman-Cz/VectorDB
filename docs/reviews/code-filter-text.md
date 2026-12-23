# Review of `src/filter` and `src/text`

Commit `2b39225`, reviewed on 2026-12-23 in `build/wt-review-filter`. The reviewer wrote neither the code nor the tests.

**Verdict:** the answers are right. I found no wrong result, no crash, no read outside memory and no race.
There is one serious problem: a legal filter can run for 20 seconds or more, and nothing can stop it.
The existing tests noticed 23 of my 36 changes. Nine of the 13 others are real gaps.

## 1. What was compared

| Check | Size | Result |
|---|---:|---|
| `matches`, `matches_stored` and `find_rows` against my own rules from API.md section 6 | 603,540 answers, 28% true | all equal |
| Each index operation with each kind of value, 0 to 400 rows | 4 types, 9 operations | all equal |
| UTF-8 rule of the filter against the table of RFC 3629 | 147,712 byte strings | all equal |
| `words_of` against my own tokenizer in Python (Unicode 15.0) | 1,172,064 texts, two seeds | all equal |
| `unicode_table.h` made again with `tools/gen_unicode.py` | whole file | same bytes |
| BM25 against my own formula, 4 splits for each of 400 rounds | 4,836 hits, 308 ties | equal to 1e-5; every split equal bit for bit |
| Changed bytes for `read_object`, `FieldIndex::read`, `SealedText::read` | 60,000 + 40,000 + 40,000 | refused with `damaged`, or consistent |
| Text of 4, 16 and 64 MiB, seven kinds | up to 931 ms for 64 MiB (`fast` build) | time grows in line with size |

All tests pass in the builds `debug`, `fast` and `tsan`: 52 filter cases and 49 text cases, mine included.
The planted-bug hook takes a global mutex, which can hide a race. So I also ran the race detector with `VW_TEST_HOOKS=OFF`, before I added my last six cases. It was clean.

## 2. Findings

Times are from the `release` build on this laptop, one run each, while other builds could run.

| # | Severity | What is wrong | Input | Expected | Seen | How sure | Suggested fix |
|---|---|---|---|---|---|---|---|
| 1 | **High** | For a field without an index, the work is rows × values (`find_rows.cpp:47`, `filter.cpp:102`). `find_rows` has no stop question, so `time_limit_ms` (API.md section 5) cannot end it. | (a) `in` with 10,000 integers, 1,000,000 rows. (b) `or` of 1,023 `contains` on one row with a list of 1,048,000 nulls. | The time limit ends the search. | (a) 19.6 s. (b) 3.3 s for one row, 6.5 s for two. Strings: 3.6 s for 100,000 rows. 1,024 parts: 2.8 s for 100,000 rows. | Times measured. "Cannot be stopped" is read from the function signature. | Pass `should_stop` to `find_rows` and ask it every few thousand rows, and inside long lists. Sort the values of an `in` once and use a binary search. Look up each field once for each row. |
| 2 | Medium | `FieldIndex::find` adds the same rows again for each repeated value of an `in` (`field_index.cpp:240`). | `in` with the value 7 repeated 10,000 times, index, 1,000,000 rows that all hold 7. | About the time of one `eq`: 1.9 ms. | 4.6 s (6.2 s in `fast`). | Measured | Remove repeated values before the loop. |
| 3 | Medium, tests | The filter has its own copy of the UTF-8 rule (`stored_value.cpp:110`). Its tests miss three wrong versions. | Changes F7, F8, F9. | A test fails. | All tests pass. | Measured. The code itself is right today. | Test the borders `E0 9F BF`, `F0 8F BF BF`, `F5 80 80 80`, or take over my RFC table test. |
| 4 | Medium, tests | Two limits for values inside a filter have no test: the depth, and the items of an object. | Changes F5, F6. | A test fails. | All tests pass. | Measured. The code is right today. | Take over my two checks. |
| 5 | Medium, tests | `memory_bytes()` can leave out a whole table. The memory budget (DESIGN.md section 8) needs this number. | Changes F19, T5. | A test fails. | All tests pass. | Measured. The code is right today. | Compare with the least possible size: keys, starts and rows. |
| 6 | Medium, tests | The test of the Unicode table compares it with counts from the same script. A missing block or another Unicode version is not noticed. Words are stored in segments, so old rows would silently stop matching. | Changes T13, T14. | A test fails. | All tests pass. | Measured | Test one word from each CJK block, one letter that is new in 15.0, and the version. |
| 7 | Low, document | A text without spaces outside Chinese, Japanese and Korean becomes one word, cut at 128 bytes. The rest cannot be found. text.h describes the cut, but the "Not done" list in DESIGN.md section 10 does not name these languages. | A Thai text of 195 bytes. | A named limit. | One word of 126 bytes. | Measured | Add Thai, Lao, Khmer and Burmese to the list. |
| 8 | Low | `FieldIndex::read` reserves two bitmaps from the row count before it looks at the other bytes. `SealedText::read` checks first. | 61 bytes that claim 400,000,000 rows, with the same count from the caller. | Refused. | Accepted, 100 MB. | Measured. Only harmful if the caller trusts the row count of the segment. | Refuse a count above the segment limit of 1,000,000 rows, here or in the engine. |
| 9 | Low | The error message holds the whole metadata key (`value.cpp:56`). | A key of 1,000,000 bytes with the value infinity. | A short message. | A message of 1,000,049 bytes. | Measured | Cut the key in the message. |
| 10 | Low | filter.h promises that index and row check always agree. A file with correct checksums can break this, and `read` cannot see it. | Row: `tenant = t1`. Index: `t2`. | Refused, or a named limit. | `eq t2`: 1 row with the index, 0 without. | Measured | Let `admin/check` build the index again and compare. State the limit in filter.h. |
| 11 | Low, tests | The title "accepted bytes are the one stored form" of the field index test is not proved. The test writes back what it read, and that is equal for every accepted form. | Changes F13, F14. | A test fails. | All tests pass. | Measured. No answer changes. | Test both forms by hand, or change the title. |
| 12 | Low, tests | No script or test switches on the 13 planted bugs of these modules (CODE_RULES.md rule 14). | Search for `VW_PLANT` in `tests` and `tools`. | An automatic run. | None at this commit. | Read. I switched on each one by hand: the tests noticed all 13. | Add a loop over the names to the checks. |

## 3. My changes to the code

Each change was made alone, tested with the existing tests only, and restored. I read the exit codes of `test_filter` and `test_text`, not of `tools/build.sh`.
A change that passed in `fast` was run again in `debug`, with the memory checker.
**Noticed: 23 of 36.**

| Id | Change | Result |
|---|---|---|
| F1 | `>=` to `>` at 2^63 in the number order | noticed by "integers and floats compare by exact value" |
| F2 | swapped arguments for the fraction | noticed by "order rules hold between two numbers or two strings only" |
| F3 | infinity accepted, only NaN refused | noticed by "a filter with a wrong shape is refused" |
| F4 | keys inside nested objects not checked for UTF-8 | noticed by "metadata with a bad number or bad UTF-8 is refused at every depth" |
| F5 | depth of a filter value starts at 1, not 2 | **not noticed** |
| F6 | items of an object do not count for the 10,000 values | **not noticed** |
| F7 | overlong UTF-8 of 4 bytes accepted | **not noticed** |
| F8 | overlong UTF-8 of 3 bytes accepted | **not noticed** |
| F9 | first bytes F5 to F7 accepted | **not noticed** |
| F10 | the same key twice accepted by `read_object` | noticed by "read_object refuses every form that write_object does not make" |
| F11 | a longer stored list equals its beginning | noticed by "lists are equal in order, ..." |
| F12 | field name on `and`, `or`, `not` accepted | noticed by "a filter with a wrong shape is refused" |
| F13 | -0.0 accepted as an index key | **not noticed**; a second byte form is accepted, no answer changes |
| F14 | an integer that a float equals accepted in the integer table of a float index | **not noticed**; a second byte form is accepted, no answer changes |
| F15 | a row that is null and has a value accepted | noticed by "a field index refuses wrong rows, keys and counts" |
| F16 | the same null row twice accepted | noticed by "a field index refuses wrong rows, keys and counts" |
| F17 | `lt` also returns equal values | noticed by "order rules hold between ..." |
| F18 | order rules with null return null rows | noticed by "order rules hold between ..." |
| F19 | `memory_bytes` without the integer table | **not noticed** |
| F20 | an index inside `and` ignores the candidates | noticed by "every way to run a random filter gives the answer of matches" |
| F21 | an index with more rows than the segment accepted | noticed by "find_rows refuses an index that was made for another number of rows" |
| F22 | `or` reads rows again that already passed | **not noticed**; only slower, the answer is the same |
| T1 | marks on CJK characters dropped | noticed by "a mark belongs to the character before it" |
| T2 | the last surrogate accepted | noticed by "valid_utf8 accepts exactly the encodings of all characters" |
| T3 | the same word twice accepted by `read` | noticed by "a sealed index refuses wrong words, lists, rows and lengths" |
| T4 | a word without rows accepted by `read` | noticed by "a sealed index refuses wrong words, lists, rows and lengths" |
| T5 | `memory_bytes` of the sealed text without its lists | **not noticed** |
| T6 | a posting counted as 4 bytes, not 8 | noticed by "memory_bytes grows with the postings and with long words" |
| T7 | row count N includes rows without text | noticed by "scores equal a plain reference, ..." |
| T8 | word statistic taken after the filter | noticed by "word statistics ignore the filter" |
| T9 | query words not sorted, only made distinct | **not noticed**; no visible change: 0 of 100,000,000 random sums of five terms differ as 32-bit floats |
| T10 | `should_stop` asked for each word, not for each list | noticed by "a stopped search keeps only the words that it finished" |
| T11 | text length read from the first part | noticed by "scores equal a plain reference, ..." |
| T12 | size of the filter bitmap not checked | noticed by "search refuses a bitmap of another size than its source, ..." |
| T13 | generator without the block of half width Katakana and Hangul | **not noticed** |
| T14 | table made with Unicode 13.0 (Python 3.9), not 15.0 | **not noticed** |

My review tests notice 10 of the 13: all except F13, F14 and T9.

## 4. Do the tests check something?

- `rule_holds` serves both `matches` and `matches_stored`. The random test compares these two, so it cannot see a mistake there. The rule tests with values written by hand do see it.
- The search tests have their own BM25 formula and values worked out by hand. They do not repeat the code.
- Two tests lean on the code that they test: the table counts (finding 6) and the index form (finding 11).
- "text that is not UTF-8 gives some words" would also pass if `words_of` never gave a word. The other half of its title, no read outside the text, is checked by the memory checker.
- The two speed tests check no time. They are skipped in a normal run, and their comments say so.

## 5. Notes for the engine and service authors

- Copying or destroying a `Value` uses one stack level for each nested list. My first depth test ended its own stack at 2,000 levels in the `debug` build. Limit the depth while parsing JSON, before a `Value` exists.
- `GrowingText` and `SealedText::build` have a default hash key of zeros. Pass the secret key, or remove the default.

## 6. Not checked

- The engine, the JSON parser and the server do not exist at this commit. So these are not tested: integers outside 64 bits, `unknown_fields`, `expected`, the error for a query without words, and `time_limit_ms` from end to end.
- Linux and x86. Everything ran on macOS ARM64.
- The Unicode data itself. The generator and my tokenizer both use Python's `unicodedata`.
- A coverage-guided fuzzer, memory peaks, and an index with millions of different keys.
- 10,000 strings in an `in`, and 1,024 parts, on 1,000,000 rows: measured up to 100,000 rows only.
- A `GrowingText` that one thread changes while another reads. The header leaves this lock to the caller.
- `VW_CHECK`: I found no path to it from checked input, by reading and by the changed-bytes tests. This is not a proof.

## 7. Files

- Review tests, not committed: `tests/unit/filter_review_test.cpp` and `tests/unit/text_review_test.cpp` in `build/wt-review-filter`. Timings: `test_filter -tc="review time*" --no-skip`.
- `filter_review_test.cpp` has 727 lines, above the limit of 500 (CODE_RULES.md rule 1). Split it before you keep it.
- `tools/build.sh` in that worktree is the corrected version from `v0.1`. All source files are as in `2b39225`.
