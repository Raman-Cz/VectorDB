# Results

Each cell is the median of all rounds, and the range in brackets. What the numbers mean is in `bench/README.md`.

## Load

Rounds: 3. What "safe" means for each product is in the table "Safety". It is not equal. "Right after": at recall 0.95 with 1 client, before the database is opened again. All other tables come after a new open.

| Product | Rows per second until searchable and safe | Rows per second until all indexes are ready | Processor time, all cores | Rows without an index | Searches per second right after | Clients x rows in a request |
|---|---|---|---|---|---|---|
| qdrant (server, default) | 165,415 (163,735 to 167,506) | 73,014 (72,773 to 73,391) | 18 s (18 s to 18 s) | 0 (0 to 0) | 4,725 (4,487 to 4,871) | 1 x 1,000 |
| qdrant (server, tuned) | 156,546 (156,412 to 159,192) | 23,760 (12,843 to 26,647) | 51 s (43 s to 106 s) | 0 (0 to 0) | 4,566 (4,547 to 4,630) | 4 x 256 |
| vecwell (server, default) | 79,906 (77,033 to 80,693) | 19,521 (17,724 to 19,684) | 73 s (73 s to 81 s) | 20,895 (20,895 to 20,895) | 1,734 (1,729 to 1,736) | 1 x 1,000 |
| vecwell (server, tuned) | 188,891 (187,974 to 198,489) | 17,861 (17,504 to 20,437) | 89 s (76 s to 91 s) | 19,001 (19,001 to 20,000) | 3,192 (3,188 to 3,244) | 4 x 10,000 |
| vecwell (library, default) | 177,573 (145,990 to 178,017) | 18,476 (17,653 to 20,396) | 80 s (71 s to 82 s) | 20,895 (20,895 to 20,895) | 2,106 (2,102 to 2,111) | 1 x 1,000 |
| vecwell (library, tuned) | 888,820 (852,389 to 965,089) | 18,819 (18,352 to 19,382) | 82 s (79 s to 85 s) | 10,000 (9,001 to 19,001) | 5,157 (4,623 to 5,389) | 4 x 10,000 |

## Search without a filter

Rounds: 3. Queries per second at the same recall@10. "Not reached": no setting gave this recall. A value with a recall behind it: even the fastest setting was better than the target. A server and a library are not comparable without the column "empty request".

| Product | Clients | Empty requests per second | Recall 0.90 | Recall 0.95 | Recall 0.99 |
|---|---|---|---|---|---|
| qdrant (server, default) | 1 | 31,382 (31,169 to 31,667) | 6,017 (5,702 to 6,047) | 4,848 (4,646 to 4,896) | 2,943 (2,837 to 2,961) |
| qdrant (server, default) | 8 | 47,565 (47,385 to 49,100) | 14,264 (11,310 to 14,476) | 11,941 (8,709 to 12,304) | 7,119 (6,547 to 7,307) |
| qdrant (server, tuned) | 1 | 31,742 (31,681 to 32,500) | 6,061 (5,933 to 6,192) | 4,698 (4,312 to 4,899) | 2,314 (2,241 to 2,563) |
| qdrant (server, tuned) | 8 | 47,836 (47,524 to 47,887) | 20,820 (20,752 to 20,974) | 18,886 (17,957 to 19,023) | 12,349 (12,025 to 12,401) |
| vecwell (server, default) | 1 | 30,127 (29,591 to 30,236) | 4,315 (3,977 to 4,441) | 3,440 (3,337 to 3,541) | 2,382 (2,363 to 2,396) |
| vecwell (server, default) | 8 | 98,718 (98,246 to 98,963) | 23,473 (23,329 to 23,520) | 19,991 (19,933 to 20,130) | 13,676 (12,029 to 13,779) |
| vecwell (server, tuned) | 1 | 29,568 (29,413 to 29,729) | 4,506 (4,413 to 4,774) | 3,470 (3,432 to 3,636) | 2,314 (2,296 to 2,479) |
| vecwell (server, tuned) | 8 | 98,554 (97,405 to 100,945) | 24,036 (23,710 to 24,069) | 20,047 (19,928 to 20,431) | 13,386 (12,506 to 14,110) |
| hnswlib-neon (library, default) | 1 | - | 15,833 (15,574 to 15,932) | 9,442 (9,401 to 9,671) | 3,734 (3,696 to 3,767) |
| hnswlib-neon (library, default) | 8 | - | 84,208 (80,905 to 84,804) | 51,086 (49,556 to 51,829) | 20,437 (20,126 to 20,707) |
| vecwell (library, default) | 1 | 359,425 (357,039 to 362,692) | 6,208 (6,110 to 6,228) | 5,094 (5,082 to 5,094) | 3,261 (3,222 to 3,267) |
| vecwell (library, default) | 8 | 111,072 (110,046 to 112,026) | 30,872 (30,406 to 30,939) | 25,620 (25,310 to 25,793) | 16,440 (16,244 to 16,527) |
| vecwell (library, tuned) | 1 | 360,294 (354,732 to 370,445) | 7,712 (6,425 to 8,196) | 5,930 (5,248 to 6,307) | 3,376 (3,212 to 3,680) |
| vecwell (library, tuned) | 8 | 111,652 (111,257 to 112,060) | 35,091 (31,348 to 36,211) | 28,904 (26,182 to 29,785) | 17,212 (15,865 to 18,152) |

## Search with a filter

Rounds: 3. Queries per second at recall 0.95 with 1 client. The column says which share of the rows passes the filter.

| Product | 50% | 10% | 1% | 0.1% |
|---|---|---|---|---|
| qdrant (server, default) | 1,217 (1,129 to 1,244) | 2,333 (2,265 to 2,334) at 1.000 | 7,393 (7,304 to 7,450) at 1.000 | 8,695 (8,675 to 8,706) at 1.000 |
| qdrant (server, tuned) | 2,127 (1,898 to 2,165) | 1,249 (1,219 to 1,249) at 0.991 | 5,858 (4,766 to 5,858) at 0.992 | 9,162 (7,346 to 9,250) at 0.995 |
| vecwell (server, default) | 2,789 (2,769 to 2,817) | 3,062 (3,016 to 3,106) | 8,625 (8,609 to 8,675) at 1.000 | 12,028 (11,900 to 12,031) at 1.000 |
| vecwell (server, tuned) | 2,770 (2,720 to 2,821) | 2,990 (2,904 to 3,072) | 8,561 (8,509 to 8,570) at 1.000 | 11,887 (11,864 to 11,949) at 1.000 |
| vecwell (library, default) | 3,812 (3,709 to 3,865) | 4,529 (4,363 to 4,538) | 13,236 (13,147 to 13,286) at 1.000 | 21,899 (21,869 to 22,004) at 1.000 |
| vecwell (library, tuned) | 4,018 (4,005 to 4,090) | 4,447 (4,431 to 4,496) | 13,346 (13,314 to 13,453) at 1.000 | 22,557 (22,357 to 22,639) at 1.000 |

## Memory, disk, opening

Rounds: 3. After opening the full folder and 1,000 searches. Footprint: memory that belongs to the process. RSS also counts pages of files, which the system can drop. Open: until the first answer, with the files in the cache of the system.

| Product | Footprint, MiB | RSS, MiB | Folder, MiB | Open, ms |
|---|---|---|---|---|
| qdrant (server, default) | 102 (101 to 103) | 278 (277 to 278) | 239 (239 to 239) | 175 (169 to 177) |
| qdrant (server, tuned) | 118 (115 to 120) | 302 (298 to 303) | 277 (276 to 277) | 223 (221 to 225) |
| vecwell (server, default) | 233 (233 to 233) | 235 (235 to 235) | 166 (166 to 166) | 217 (208 to 235) |
| vecwell (server, tuned) | 224 (224 to 225) | 226 (226 to 227) | 167 (166 to 167) | 233 (186 to 242) |
| vecwell (library, default) | 231 (231 to 232) | 233 (233 to 233) | 166 (166 to 166) | 213 (208 to 232) |
| vecwell (library, tuned) | 226 (223 to 227) | 227 (224 to 228) | 168 (167 to 168) | 195 (184 to 208) |

## Single rows

Rounds: 3. Confirmed rows per second into the full database, one row in each request. Compare only lines with the same safety.

| Product | Setting | 1 client | 8 clients | Median for 1 client, ms |
|---|---|---|---|---|
| qdrant (server, default) | wait=true | 4,601 (4,512 to 4,982) | 5,081 (4,249 to 5,084) | 0.10 (0.10 to 0.10) |
| qdrant (server, default) | wait=false | 4,840 (4,604 to 5,200) | 4,477 (4,095 to 4,588) | 0.10 (0.10 to 0.11) |
| qdrant (server, tuned) | wait=true | 4,840 (4,819 to 4,928) | 4,750 (4,501 to 5,138) | 0.10 (0.10 to 0.10) |
| qdrant (server, tuned) | wait=false | 5,283 (5,072 to 5,343) | 4,627 (4,352 to 4,679) | 0.10 (0.10 to 0.10) |
| vecwell (server, default) | disk | 420 (417 to 422) | 2,160 (2,137 to 2,223) | 2.08 (2.07 to 2.10) |
| vecwell (server, default) | os | 15,681 (15,079 to 15,910) | 52,226 (51,404 to 52,332) | 0.06 (0.06 to 0.07) |
| vecwell (server, tuned) | disk | 414 (409 to 432) | 2,274 (2,138 to 2,291) | 2.16 (2.08 to 2.17) |
| vecwell (server, tuned) | os | 15,768 (15,658 to 15,857) | 52,085 (50,525 to 54,204) | 0.06 (0.06 to 0.06) |
| vecwell (library, default) | disk | 460 (434 to 462) | 2,366 (2,319 to 2,390) | 1.77 (1.74 to 1.93) |
| vecwell (library, default) | os | 40,868 (37,370 to 41,705) | 65,295 (64,958 to 66,360) | 0.02 (0.02 to 0.02) |
| vecwell (library, tuned) | disk | 477 (475 to 480) | 2,404 (2,378 to 2,431) | 1.72 (1.72 to 1.75) |
| vecwell (library, tuned) | os | 42,030 (41,864 to 42,501) | 67,047 (66,082 to 69,207) | 0.02 (0.02 to 0.02) |

## Safety

Sync calls that the system got for 100 confirmed rows, counted with `sync_probe.c`. On macOS only F_FULLFSYNC also empties the cache of the drive. On Linux the calls and the speeds would be different.

| Product | Setting | What a confirmation means | Calls for 100 rows |
|---|---|---|---|
| qdrant (server, default) | wait=true | msync of the log before the answer. On macOS this does not empty the cache of the drive | 3 F_FULLFSYNC, 100 msync(MS_SYNC) |
| qdrant (server, default) | wait=false | written to the mapped log, synced within about 5 s. Survives a killed process. This is the default | 6 F_FULLFSYNC |
| qdrant (server, tuned) | wait=true | msync of the log before the answer. On macOS this does not empty the cache of the drive | 3 F_FULLFSYNC, 100 msync(MS_SYNC) |
| qdrant (server, tuned) | wait=false | written to the mapped log, synced within about 5 s. Survives a killed process. This is the default | 6 F_FULLFSYNC |
| vecwell (server, default) | disk | F_FULLFSYNC before the answer. Made to survive a power cut. This is the default | 100 F_FULLFSYNC |
| vecwell (server, default) | os | written, not synced. Survives a killed process | none |
| vecwell (server, tuned) | disk | F_FULLFSYNC before the answer. Made to survive a power cut. This is the default | 100 F_FULLFSYNC |
| vecwell (server, tuned) | os | written, not synced. Survives a killed process | none |
| chroma (library, default) | default | a commit in SQLite, with fsync. On macOS this does not empty the cache of the drive | 800 fsync |
| chroma (library, tuned) | default | a commit in SQLite, with fsync. On macOS this does not empty the cache of the drive | 800 fsync |
| lancedb (library, default) | default | written, not synced. Survives a killed process | none |
| lancedb (library, tuned) | local_fsync | each new file is synced (storage option local_fsync) | 800 F_FULLFSYNC |
| vecwell (library, default) | disk | F_FULLFSYNC before the answer. Made to survive a power cut. This is the default | 100 F_FULLFSYNC |
| vecwell (library, default) | os | written, not synced. Survives a killed process | none |
| vecwell (library, tuned) | disk | F_FULLFSYNC before the answer. Made to survive a power cut. This is the default | 100 F_FULLFSYNC |
| vecwell (library, tuned) | os | written, not synced. Survives a killed process | none |

## The same measurement at different times

vecwell (library, tuned), from the first to the last. If the numbers fall from left to right, the machine changed, for example through heat.

| What | round 1 | round 2 | end of the first stage | end of the last stage | round 0 |
|---|---|---|---|---|---|
| load, seconds until settled | 21.7 | 20.6 | 21.0 | 20.4 | 21.2 |
| rows without an index | 10,000 | 19,001 | 10,000 | 19,001 | 9,001 |
| 1 clients, {'effort': 10}: queries per second | 10,693 | 8,089 | 11,032 | 8,112 | 11,461 |
| 8 clients, {'effort': 10}: queries per second | 42,470 | 36,685 | 40,544 | 37,172 | 42,856 |
| 1 clients, {'effort': 20}: queries per second | 9,250 | 7,304 | 9,547 | 7,297 | 9,886 |
| 8 clients, {'effort': 20}: queries per second | 38,492 | 34,966 | 39,769 | 35,433 | 40,221 |
| 1 clients, {'effort': 40}: queries per second | 7,508 | 6,241 | 7,691 | 6,203 | 7,978 |
| 8 clients, {'effort': 40}: queries per second | 34,615 | 30,583 | 33,715 | 30,789 | 35,667 |
| 1 clients, {'effort': 80}: queries per second | 5,486 | 4,816 | 5,611 | 4,798 | 5,795 |
| 8 clients, {'effort': 80}: queries per second | 27,239 | 24,242 | 26,869 | 24,474 | 27,911 |
| 1 clients, {'effort': 160}: queries per second | 3,647 | 3,350 | 3,737 | 3,329 | 3,782 |
| 8 clients, {'effort': 160}: queries per second | 17,990 | 17,084 | 17,453 | 16,830 | 18,508 |
| 1 clients, {'effort': 320}: queries per second | 2,178 | 2,087 | 2,129 | 2,100 | 2,220 |
| 8 clients, {'effort': 320}: queries per second | 11,144 | 10,933 | 10,881 | 10,801 | 11,200 |
| 1 clients, {'effort': 640}: queries per second | 1,220 | 1,206 | 1,252 | 1,210 | 1,233 |
| 8 clients, {'effort': 640}: queries per second | 6,375 | 6,335 | 6,617 | 6,341 | 6,332 |

## Corrected after the run

raw.jsonl still has the wrong values. The tables above use these. The program counted only the rows that were not in a segment yet. The last segment has less than 100,000 rows and gets no graph, so each search compares all its rows. Found through the recorded size of the folder and the recorded memory after opening.

| Product | Part | Right value |
|---|---|---|
| vecwell (library, tuned) | load, round 0 | rows_without_index: 9,001 |
| vecwell (library, tuned) | load, round 1 | rows_without_index: 10,000 |
| vecwell (library, tuned) | load, round 2 | rows_without_index: 19,001 |
| vecwell (library, tuned) | load, round again | rows_without_index: 10,000 |
| vecwell (library, tuned) | load, round end | rows_without_index: 19,001 |
| vecwell (server, tuned) | load, round 0 | rows_without_index: 19,001 |
| vecwell (server, tuned) | load, round 1 | rows_without_index: 20,000 |
| vecwell (server, tuned) | load, round 2 | rows_without_index: 19,001 |

## Failed measurements

Also those that worked when they were repeated.

| Product | Part | Error |
|---|---|---|
| vecwell (library, tuned) | load, round 0 | disturbed: other programs used 16% of the processor during this measurement |
| vecwell (library, tuned) | search, round 0 | disturbed: other programs used 46% of the processor during this measurement |
| hnswlib-neon (library, default) | search, round 0 | disturbed: other programs used 20% of the processor during this measurement |
| qdrant (server, tuned) | load, round 0 | disturbed: other programs used 21% of the processor during this measurement |
| qdrant (server, tuned) | search, round 0 | disturbed: other programs used 15% of the processor during this measurement |
| vecwell (library, default) | search, round 0 | disturbed: other programs used 17% of the processor during this measurement |
| vecwell (server, default) | search, round 0 | disturbed: other programs used 28% of the processor during this measurement |
| qdrant (server, default) | load, round 0 | disturbed: other programs used 21% of the processor during this measurement |
| qdrant (server, default) | search, round 0 | disturbed: other programs used 34% of the processor during this measurement |
| vecwell (server, tuned) | search, round 2 | disturbed: other programs used 21% of the processor during this measurement |
| qdrant (server, tuned) | load, round 2 | disturbed: other programs used 20% of the processor during this measurement |
| vecwell (library, tuned) | filter, round 2 | disturbed: other programs used 16% of the processor during this measurement |
| vecwell (server, tuned) | filter, round 2 | disturbed: other programs used 17% of the processor during this measurement |
| qdrant (server, default) | write, round 1 | disturbed: other programs used 17% of the processor during this measurement |
| qdrant (server, default) | write, round 1 | disturbed: other programs used 18% of the processor during this measurement |
| qdrant (server, default) | safety, round 0 | disturbed: other programs used 34% of the processor during this measurement |
| qdrant (server, tuned) | safety, round 0 | disturbed: other programs used 20% of the processor during this measurement |
| chroma (library, default) | safety, round 0 | disturbed: other programs used 16% of the processor during this measurement |
| chroma (library, tuned) | safety, round 0 | disturbed: other programs used 18% of the processor during this measurement |
| lancedb (library, default) | safety, round 0 | disturbed: other programs used 16% of the processor during this measurement |
| lancedb (library, tuned) | safety, round 0 | disturbed: other programs used 20% of the processor during this measurement |
