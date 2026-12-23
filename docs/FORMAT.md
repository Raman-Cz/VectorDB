# The format on the disk, version 1

This document describes every byte in a database folder. With it, you can write a program that reads a database without our code.
`tools/read_format.py` is such a program, with `format_basics.py` and `format_log.py` in the same folder. Its only source is this document, and a test compares its output with `vecwell export`.

**If the code and this document differ, one of them has a bug.** Please report it.

| Part | Question that it answers |
|---|---|
| [1. Basics](#1-basics) | How is a number, a text or a list stored? What do the two kinds of checksum do? |
| [2. The folder](#2-the-folder) | Which files exist, and what are their names? |
| [3. Container](#3-container-the-frame-of-manifest-segment-and-graph) | What is the common frame of three of the file kinds? |
| [4. MANIFEST](#4-manifest) | Which files count, and which rows are deleted? |
| [5. Segment](#5-segment) | How are the rows stored? |
| [6. Indexes in a segment](#6-indexes-in-a-segment) | How are the codes, the keyword index and the field index stored? |
| [7. Graph](#7-graph-file) | How is the search graph stored? |
| [8. Log](#8-log) | How are the newest requests stored? |
| [9. Reading a database](#9-how-to-read-a-database) | In which order must a program read all this? Where does the log end after a crash? |
| [10. Refusal](#10-what-makes-a-file-refused) | When must a program refuse a file? |
| [11. Example](#11-example-every-used-byte-of-a-small-database) | How do the real bytes of a small database look? |
| [12. New versions](#12-what-a-new-version-must-do) | What must somebody do who changes the format? |

## 1. Basics

**Integers** are little-endian: the lowest byte comes first. The number 258 as `u32` is `02 01 00 00`.
**A position** counts bytes from 0.

| Name | Bytes | Meaning |
|---|---|---|
| `u8`, `u32`, `u64` | 1, 4, 8 | integer without a sign |
| `i8`, `i64` | 1, 8 | integer with a sign, two's complement |
| `f32`, `f64` | 4, 8 | IEEE 754 float |
| string | 4 + n | `u32` length in bytes, then the bytes. All text is UTF-8 |
| list | 8 + ... | `u64` count, then the items one after the other |
| varint | 1 to 10 | integer without a sign, 7 bits in each byte, lowest bits first. The highest bit is 1 in every byte except the last. 300 is `ac 02`. A reader also accepts a longer form than necessary, for example `82 00` for 2. The value is below 2^64 |
| bits | ceil(n / 8) | one bit for each of n rows. Row 0 is the lowest bit of the first byte. Bits behind row n - 1 are 0 |

**CRC32C** is a checksum that finds accidental damage. It misses random damage with a chance of 1 in 2^32. Polynomial `0x82F63B78` (reflected), start value and final XOR `0xFFFFFFFF`.
Check value: the 9 letters `123456789` give `0xE3069283`.

**SipHash-2-4** is a hash with a secret key of 16 bytes and a result of 8 bytes. Without the key, nobody can compute it. The log uses it as a proof (section 8).
Check value: the key `00 01 ... 0f` and the 15 bytes `00 01 ... 0e` give `0xA129CA6149BE45E5`.

**seq** is the number of a request that changes data. The first request has seq 1.

**An exact length:** every structure here ends exactly where its last field ends. A byte more or a byte less is damage.

## 2. The folder

All files are in one folder without subfolders.

| Name | Kind | Content |
|---|---|---|
| `LOCK` | text | The lock on this file says whether the database is open now. The text says who opened it last, for example `process 4711`, and is only for people. The file stays when the database is closed |
| `MANIFEST` | container, kind 1 | The list of the files that count. There is one |
| `MANIFEST.tmp` | container, kind 1 | A new `MANIFEST` that is not finished. Ignore it |
| `<number>.wal` | log | The newest requests |
| `<number>.seg` | container, kind 2 | A segment: rows of one collection. It never changes |
| `<number>.graph` | container, kind 3 | A graph: a search index for one vector field of one segment |

- `<number>` is decimal, above 0, with zeros in front up to 8 digits: `00000012.wal`. Larger numbers have more digits and no zeros in front.
- Each number has exactly one spelling. A file with another spelling, for example `12.wal`, is not a file of the database.
- Two files never share a number, also if their kinds differ. A number is not used again.
- A `.seg` or `.graph` file that `MANIFEST` does not name is a leftover of unfinished work. Ignore it. So is a `.wal` file with a lower number than the oldest live log.
- The number of a `.wal` file can be the next file number of `MANIFEST` or a higher one: the engine starts a new log before it writes the next `MANIFEST`.
- **If `MANIFEST` is missing but a `.wal`, `.seg` or `.graph` file exists, refuse the folder.** It is a damaged database, not a new one. Without such a file there is no database yet, also if there is a `MANIFEST.tmp`.

**Take a lock before you read.** A program that has the folder open holds an exclusive record lock on the whole file `LOCK`: `fcntl` with `F_SETLK` and `F_WRLCK`.
A reader takes a shared one (`F_RDLCK`). If it does not get the lock, the database is open, and its files can change while you read them.
A lock with `flock()` is another kind of lock. On Linux, the two kinds do not see each other. In Python, `fcntl.lockf` is the right function.
A seal at the end of the log (section 8) does not say that the database is closed: a running server also writes one. Section 9 says how a close looks.

## 3. Container: the frame of MANIFEST, segment and graph

A container has a header, a body with named sections, a footer that lists the sections, and a tail.

| Part | Position | Bytes | Checksum |
|---|---|---|---|
| Header | 0 | 4096 | CRC32C in its last 4 bytes |
| Body | 4096 | B, a multiple of 64 | one CRC32C for each 64 KiB, kept in the footer |
| Footer | 4096 + B | F | CRC32C in the tail |
| Tail | 4096 + B + F | 28 | none. Each field has exactly one valid value for the file |

The whole file has at most 16 GiB, and `MANIFEST` at most 64 MiB. The checksums cover every byte, also the zeros between sections.

### Header

| Position | Bytes | Type | Meaning | Check |
|---|---|---|---|---|
| 0 | 8 | letters | magic | `vecwellF` |
| 8 | 4 | `u32` | format version | 1 |
| 12 | 4 | `u32` | reader flags | 0. Refuse the file if a bit is set that you do not know |
| 16 | 4 | `u32` | writer flags | 0. A reader ignores them |
| 20 | 4 | `u32` | kind | 1 manifest, 2 segment, 3 graph. It must fit the file name |
| 24 | 16 | bytes | database id | equal to the one in the header of `MANIFEST` |
| 40 | 8 | `u64` | file number | equal to the number in the file name. 0 for `MANIFEST` |
| 48 | 4 | `u32` | key id | 0: not encrypted. Refuse any other value |
| 52 | 4040 | zeros | not used | a reader ignores the values, but the checksum covers them |
| 4092 | 4 | `u32` | checksum | CRC32C of the bytes 0 to 4091 |

### Body

- The sections follow each other in the order of the footer. The first one starts at 4096.
- Each next one starts at the first multiple of 64 at or behind the end of the one before. Zeros fill the gaps, also behind the last section. A reader ignores the values there, but the checksums cover them.
- Chunk `i` of the body starts at 4096 + `i` * 65536 and has 65536 bytes. The last chunk can be shorter.

### Footer

| Bytes | Type | Meaning | Check |
|---|---|---|---|
| 4 | `u32` | number of sections | at most 4096 |
| for each section: | | | |
| 4 + n | string | name | 1 to 128 bytes, unique in the file |
| 8 | `u64` | position in the file | exactly the position that the rule for the body gives |
| 8 | `u64` | length without zeros | the section ends inside the body |
| for each chunk: | | | |
| 4 | `u32` | CRC32C of the chunk | as many as the body has chunks. The footer ends here |

The body ends at the first multiple of 64 at or behind the end of the last section.

### Tail

| Position in the tail | Bytes | Type | Meaning | Check |
|---|---|---|---|---|
| 0 | 8 | `u64` | position of the footer | 4096 + B, a multiple of 64 |
| 8 | 8 | `u64` | length of the footer | position + length + 28 is the size of the file |
| 16 | 4 | `u32` | checksum | CRC32C of the footer |
| 20 | 8 | letters | magic | `vecwellE` |

The checksum of a chunk is checked each time when bytes of that chunk are read.
A reader ignores a section with a name that it does not know. A missing section that it needs is damage.

## 4. MANIFEST

`MANIFEST` is a container of kind 1 with the file number 0. It has three sections: `state`, `schemas` and `segments`.
The engine replaces the whole file for each change: it writes `MANIFEST.tmp`, syncs it, and renames it.

### Section `state` (96 bytes)

| Position | Bytes | Type | Meaning | Check |
|---|---|---|---|---|
| 0 | 16 | bytes | secret, the key for the proofs in the log | equal in the header of each log |
| 16 | 8 | `u64` | generation: how often `MANIFEST` was written | at most 2^62 |
| 24 | 8 | `u64` | epoch: goes up by a random step at each open. A log can have another epoch (section 8), so do not compare them | at most 2^62 |
| 32 | 8 | `u64` | next file number | above 0, at most 2^62 |
| 40 | 8 | `u64` | next collection number | above 0, at most 2^62 |
| 48 | 8 | `u64` | flushed seq: the requests up to this one are in the segments | at most 2^62 |
| 56 | 8 | `u64` | number of the oldest live log. 0: there is no log yet | below the next file number |
| 64 | 8 | `u64` | first group: the number of the first group in that log | at least 1, and at most durable group + 1 |
| 72 | 8 | `u64` | durable group: every group up to this one was synced | at most 2^62. The log must have it (section 9) |
| 80 | 8 | `u64` | purge started, up to this seq | at most flushed seq |
| 88 | 8 | `u64` | purge completed, up to this seq | at most purge started |

*Why 2^62?* These numbers only rise. No real database gets there, and the next number must never wrap to 0.

**The secret is not encrypted.** Whoever can read the folder can read the secret and make valid proofs. The proofs protect against bytes that come from clients, not against the owner of the folder.

### Section `schemas`

A list of schemas, one for each collection, as they were at flushed seq. The log can hold newer ones. One schema:

| Type | Meaning | Check |
|---|---|---|
| `u64` | collection number | above 0, below the next collection number, unique |
| string | name of the collection | 1 to 512 bytes, unique. The API allows 1 to 64 letters, digits, `_` and `-` |
| `u64` | version: the seq of the last change of the schema | |
| `u32` | next field number | |
| `u32` | number of the default vector field, or 0 | 0, or a vector field of the schema |
| list | vector fields | at most 16 |
| list | text fields | at most 256 |
| list | declared metadata fields | at most 256 |

| Field kind | Content of one item |
|---|---|
| vector field | `u32` field number, string name, `u32` dimension (1 to 8192), `u8` metric (1 cosine, 2 dot product, 3 l2), string model (at most 512 bytes, can be empty) |
| text field | `u32` field number, string name |
| metadata field | `u32` field number, string name, `u8` type (1 string, 2 int, 3 float, 4 bool) |

A field number is above 0 and below the next field number. It is unique over all three lists and is not used again after a drop.
A field name has 1 to 512 bytes and is unique in its list.

### Section `segments`

A list with one item for each segment that counts. The order of the items has no meaning.

| Bytes | Type | Meaning | Check |
|---|---|---|---|
| 8 | `u64` | file number | unique, above 0, below the next file number |
| 8 | `u64` | collection number | a schema with this number exists |
| 4 | `u32` | number of rows, called R | equal in the segment |
| 8 | `u64` | size of the segment file in bytes | equal to the real size |
| 8 | `u64` | number of graphs | |
| 12 each | `u32`, `u64` | field number and file number of the graph | the field numbers rise. The file number is unique. The field is a vector field, or a dropped one |
| 8 | `u64` | time of the oldest mark, in milliseconds since 1970 | 0 if there is no mark |
| 8 | `u64` | number of marks, called M | at most R |
| see below | | marks | |

A **mark** says that a row of the segment is deleted or replaced. The bytes of the row stay until a later rewrite. The marks have the shorter of two forms:

- If 4 * M is at most ceil(R / 8): M row numbers of type `u32`, rising, each below R.
- Otherwise: bits, one for each row. 1 means marked. Exactly M bits are 1.

**The marks can be newer than flushed seq.** They hold every deletion that was known when `MANIFEST` was written. The request that deleted the row can still be in the log. So a reader must accept a delete request for a row that is already marked.

## 5. Segment

A segment is a container of kind 2. It holds R rows of one collection, numbered from 0. The order of the rows has no meaning. Inside a segment, a field has only its number.
The engine writes the sections in this order. A reader finds each one by its name:

| Section | Content |
|---|---|
| `rows` | `u32` R (at most 4294967294). A list of the text fields with a column: `u32` field number. A list of the vector fields with a column: `u32` field number, `u32` dimension (above 0). Both lists rise |
| `ids.starts` | R + 1 numbers of type `u64`. Row `r` owns the bytes `starts[r]` to `starts[r + 1]` of `ids.bytes`. The first is 0, they never fall, and the last is the length of `ids.bytes` |
| `ids.bytes` | the ids of all rows, one after the other |
| `metadata.starts` | the same for `metadata.bytes` |
| `metadata.bytes` | the metadata of all rows |
| `text.<f>.starts` | for each text field `f` of the list: the same for `text.<f>.bytes` |
| `text.<f>.present` | bits. 1: the row has a text, which can be empty. A row with 0 has no bytes |
| `text.<f>.bytes` | the texts of all rows |
| `vectors.<f>.rows` | for each vector field `f` of the list: the numbers (`u32`) of the rows that have a vector, rising. **Empty means that every row has one** |
| `vectors.<f>.data` | for each of these rows: as many `f32` as the dimension says |
| `extra.*` | the indexes (section 6) |

`<f>` is the field number in decimal, for example `text.2.bytes`.
A column exists only if at least one row has a value. The numbers in the lists follow the fields of the schema when the segment was made.

Checks for the rows:

- An id has 1 to 512 bytes of UTF-8 without control characters (U+0000 to U+001F, U+007F to U+009F). No two rows of a segment have the same id.
- Every number of a vector is finite. For dot and l2, the length is at most 1e18.
- For cosine, the length is 1: the sum of the squares differs from 1 by at most 2^-22. The engine divides a vector by its length before it stores it: [3, 4] becomes [0.6, 0.8]. The old length is lost.
- The dimension is the one in the schema.
- The value of a declared metadata field is the entry whose key is the **name** of the field. Only an entry of the row itself counts, not one inside an object.
- In a row without a mark, this value has the declared type. A `float` field also takes integers. Every type also takes null.

A vector field or text field that is in the segment but not in the schema was dropped. Ignore its values.
Two segments of a collection can hold the same id. At most one of the two rows has no mark. The engine does not look for this at an open, but `vecwell check` and `tools/read_format.py` do.

**Limit of the work:** the engine finds a row by its id with a hash table that it builds at the open. If the ids of a segment need more than 16 * R + 1024 steps in it, the engine refuses the segment. Normal ids need about 1.5 * R steps.

### Metadata of a row

The metadata of a row are its entries, one after the other, without a count. No bytes means no metadata. One entry:

| Type | Meaning | Check |
|---|---|---|
| string | key | the keys rise by their bytes, so no key occurs twice |
| value | see the next table | |

A value is one tag byte and its content:

| Tag | Kind | Content |
|---|---|---|
| 0 | null | none |
| 1 | false | none |
| 2 | true | none |
| 3 | integer | `i64` |
| 4 | float | `f64`, finite |
| 5 | string | string |
| 6 | list | `u32` length in bytes, then the values |
| 7 | object | `u32` length in bytes, then entries with the same rules |

The metadata of a row have at most 1 MiB and 16 levels. The metadata themselves are level 1, and each list or object inside adds one.

## 6. Indexes in a segment

Each index can be computed again from the rows. A program that only wants the rows can skip this section.
The engine reads the indexes when it opens a segment, and it refuses the segment if one of them breaks a rule.
At an open, it does not compare them with the rows. `vecwell check` does this for the keyword index and the field index: it builds both again and compares the bytes.

| Section | Exists |
|---|---|
| `extra.codes.<f>` | for each vector field with a column |
| `extra.words.<f>` | for each text field with a column |
| `extra.index.<f>` | for each declared metadata field, also if no row has a value |
| `extra.fields` | always |
| `extra.origin` | always |

### `extra.fields` and `extra.origin`

`extra.fields`: `u8` version 1, then three lists of `u32` field numbers: vector fields, text fields, metadata fields. Each list rises. These are all fields of the schema when the segment was made.

`extra.origin`: `u8` version 1, `u64` newest seq, then the schema when the segment was made, in the form of section 4. No row of the segment comes from a request after newest seq.
`MANIFEST` is the truth about schemas. If it is lost, `vecwell salvage` takes the names from here.

Checks: both sections name the same fields. The collection number and the name are those of the schema in `MANIFEST`. A field in both schemas is the same in both.

### `extra.codes.<f>`: short copies of the vectors

A code is a copy of a vector with one byte for each number. A search compares the codes first and reads few full vectors.
N is the number of rows with a vector, and D is the dimension. The rows are in the order of `vectors.<f>.data`.

| Bytes | Type | Meaning | Check |
|---|---|---|---|
| 1 | `u8` | version | 1 |
| 1 | `u8` | metric | equal to the schema |
| 4 | `u32` | N | equal to the number of vectors |
| 4 | `u32` | D | equal to the dimension |
| 4 | `f32` | unit error: the largest difference of a squared length from 1. For dot and l2, it has no meaning and is the smallest number above 0 | 0 to 4e18 |
| 4 * D | `f32` | mean of all vectors | -4e18 to 4e18 |
| 4 * N | `f32` | scale of each row | 0 to 4e18 |
| 4 * N | `f32` | error of each row | 0 to 4e18 |
| 4 * N | `f32` | length of scale * code of each row | 0 to 4e18 |
| N * D | `i8` | codes, row by row | |

Number `i` of a vector is about `mean[i] + scale * code[i]`. The distance between the vector and this approximation is at most `error`.
The unit error, the errors and the lengths are rounded up, so that a search can trust them as limits. The engine does not compare them with the vectors at an open.
`vecwell check` makes at most 8 searches with the codes and without them, and compares the results. It finds only a wrong code that changes one of these results.

### `extra.words.<f>`: the keyword index

| Type | Meaning | Check |
|---|---|---|
| bits | the rows that have a text | equal to `text.<f>.present` |
| `u32` | R | equal to the segment |
| `u64` | number of different words | |
| for each word: | | the words rise by their bytes |
| varint | length of the word in bytes | 1 to 128 |
| bytes | the word | UTF-8 |
| varint | length of its list in bytes | |
| for each word: | its list, a row of pairs: | at least one pair |
| varint | the row. From the second pair on: the distance to the row before | below R. The distance is at least 1 |
| varint | how often the word is in the text of the row | 1 to 2^32 - 1 |
| for each row: | | |
| varint | number of words in its text | equal to the sum of its counts in all lists |

A row without a text has 0 words. `src/text/words.cpp` splits a text into words. Its tables come from Unicode 15.0.0. If these rules change, old indexes no longer fit new queries, so the format needs a new version.
This document does not repeat the rules for words. So you cannot build or fully check this section without that file. The rows do not need it.

### `extra.index.<f>`: the field index

It answers which rows have a value, for one declared metadata field.

| Type | Meaning | Check |
|---|---|---|
| `u8` | type of the field | equal to the schema |
| `u32` | R | equal to the segment |
| list of `u32` | the rows with the value null | rising, below R |
| table | string keys: strings | only for type string |
| table | integer keys: `i64` | for int, for bool (0 false, 1 true), and see below |
| table | float keys: `f64` | only for type float, finite, never -0.0 |

One table:

| Type | Meaning | Check |
|---|---|---|
| `u64` | number of keys, called K | |
| K keys | the different values | rising. Strings rise by their bytes |
| K * `u32` | for each key, the end of its rows in the next list | rising. The first is above 0 |
| `u64` | number of rows in the table | equal to the last end, or 0 without keys |
| `u32` each | the rows of the first key, then of the second, and so on | rising inside a key, below R |

- A row is in at most one place of the whole index. A row without the field is nowhere.
- A `float` field also takes integers. An integer that a float can hold exactly is stored as a float key. Other integers, for example 2^53 + 1, are integer keys. The value -0.0 is stored as 0.0.

## 7. Graph file

A graph is a container of kind 3 with one section, `graph`. It makes a vector search in a large segment cheaper. The engine builds one if a segment has at least 100,000 vectors in a field.
**A damaged or missing graph never makes a database unreadable.** The engine ignores it, reports it, and builds it again.

| Bytes | Type | Meaning | Check |
|---|---|---|---|
| 1 | `u8` | version of the section | 1 |
| 8 | `u64` | file number of the segment | the segment that names this graph |
| 4 | `u32` | field number | the field that names this graph |
| 1 | `u8` | version of the graph | 1 |
| 1 | `u8` | metric | equal to the codes |
| 4 | `u32` | D | equal to the codes |
| 4 | `u32` | N, the number of vectors | equal to the codes |
| 4 | `u32` | checksum of the codes | see below |
| 4 | `f32` | recall: the share of the true best rows that the check after the build found | 0 to 1 |
| 4 | `f32` | recall that the check asked for | 0 to 1 |
| 4 | `u32` | lost: nodes that the check did not find | at most P |
| 4 | `u32` | P, the number of nodes. Equal vectors share one node | at most N. 0 only if N is 0 |
| 4 | `u32` | L, the number of links | 2 to 128. The engine uses 16 |
| 4 | `u32` | entry: the node where a search starts | below P |
| P | `u8` | highest level of each node | at most 32, and at most the level of the entry |
| 4 * P * (1 + 2 * L) | `u32` | level 0: one block for each node | see below |
| 4 * S * (1 + L) | `u32` | the other levels. S is the sum of the levels of all nodes. Node by node, and for each node from level 1 up | see below |
| 4 * (P + 1) | `u32` | only if P < N: starts. Node `n` has the rows `rows[starts[n]]` to `rows[starts[n + 1] - 1]` | the first is 0, they rise, the last is N |
| 4 * N | `u32` | only if P < N: rows | each number below N exactly once |
| 8 + 4 * x | list of `u32` | extra starts: nodes where every search starts too | rising, below P |

- "Row" means here the place in `vectors.<f>.data`, not the row number in the segment. If P is N, node `n` is row `n`.
- **A block** is a `u32` count, then that many node numbers, then zeros up to the size of the block. Each neighbour must exist on the level of the block.
- From the entry and the extra starts, the links of level 0 must reach every node.
- **The checksum of the codes** is the CRC32C of these parts of `extra.codes.<f>`, one after the other: unit error, mean, scales, errors, lengths, codes. These are the bytes from position 10 to the end.
- The engine uses a graph only if three things are true: recall is at least the recall that was asked for, lost is 0, and at most one node in 20 is an extra start.

## 8. Log

A request goes to the log first. A call returns `ok` with the level `disk` only after the log was synced.
A log has a file header of 4096 bytes and then groups. A **group** holds one or more requests that were written together. The file has at most 16 GiB.

### File header

| Position | Bytes | Type | Meaning | Check |
|---|---|---|---|---|
| 0 | 8 | letters | magic | `vecwellL` |
| 8 | 4 | `u32` | format version | 1 |
| 12 | 4 | `u32` | reader flags | 0. Refuse the file if a bit is set that you do not know |
| 16 | 4 | `u32` | writer flags | 0. A reader ignores them |
| 20 | 4 | zeros | not used | ignored |
| 24 | 16 | bytes | database id | equal to `MANIFEST` |
| 40 | 8 | `u64` | file number | equal to the file name |
| 48 | 8 | `u64` | epoch of the open that made this file | the groups of the file have the same one. It can differ from `MANIFEST` and from another log |
| 56 | 8 | `u64` | number of the first group in this file | 1 to 2^64 - 2 |
| 64 | 16 | bytes | secret | equal to `MANIFEST` |
| 80 | 4012 | zeros | not used | ignored, but the checksum covers them |
| 4092 | 4 | `u32` | checksum | CRC32C of the bytes 0 to 4091 |

### Group

A group starts at a multiple of 4096. The first one starts at 4096.

| Position | Bytes | Type | Meaning | Check |
|---|---|---|---|---|
| 0 | 4 | letters | magic | `vwlg` |
| 4 | 4 | `u32` | checksum | CRC32C of the bytes 8 to 63 + length |
| 8 | 4 | `u32` | length of the payload | at most 68157440 (65 MiB) |
| 12 | 4 | `u32` | number of requests | 0 means a seal: nothing follows for now |
| 16 | 8 | `u64` | epoch | equal to the file header |
| 24 | 8 | `u64` | group number | one more than the group before, also from one file to the next |
| 32 | 8 | `u64` | seq of the first request. For a seal: of the next request | the last seq before it, plus 1 |
| 40 | 8 | `u64` | durable group: every group up to this one was safe on the disk when this one was written | none. It matters only behind a bad group (section 9) |
| 48 | 8 | `u64` | time in milliseconds since 1970 | |
| 56 | 8 | `u64` | proof | see below |
| 64 | length | | payload: the requests | |
| 64 + length | | zeros | up to the next multiple of 4096 | **no checksum covers them.** Ignore them. They can be missing at the end of the file |

**The proof** is the SipHash-2-4 of 64 bytes, with the secret as the key:

| Bytes | Part |
|---|---|
| 48 | the bytes 8 to 55 of the group |
| 8 | `u64` file number |
| 8 | `u64` position of the group in the file |

*Why a proof and not only a checksum?* After a crash, the engine looks for groups behind a damaged one. A client can store bytes that look like a group, but it does not know the secret, so it cannot make a valid proof. The position is a part of the proof, so a copy of a real group at another place is not valid either.

### Requests

The payload holds as many requests as the group says, one after the other, and nothing else. Request `i` of a group has the seq `first seq + i`. Each starts with `u8` kind:

| Kind | Request | Content |
|---|---|---|
| 1 | put rows | `u64` collection number, list of rows (at most 10,000) |
| 2 | delete rows | `u64` collection number, list of ids (strings as in section 5, unique in the request) |
| 3 | set schema | a schema, in the form of section 4. It creates a collection or replaces the schema of one |
| 4 | drop collection | `u64` collection number |

One row of a put:

| Type | Meaning | Check |
|---|---|---|
| string | id | as in section 5, unique in the request |
| list | vectors: `u32` field number, then a list of `f32` | the field numbers rise. Values as in section 5 |
| list | texts: `u32` field number, string | the field numbers rise. All texts of a row together have at most 4 MiB |
| string | metadata, in the form of section 5 | |

What a request does:

- **Put:** each row replaces the whole older row with this id, wherever that is.
- **Delete:** each id that exists disappears. An id that does not exist is not an error (section 4, marks).
- **Set schema:** it creates a collection, or it replaces the schema. If a vector field is no longer in the schema, its values disappear from all rows.
- **Drop:** the collection and all its rows disappear.

A put, a delete and a drop need a collection that exists. A set schema request has more rules:

| Case | Rule |
|---|---|
| always | the version is the seq of this request |
| new collection | its number is the next collection number. That number then grows by 1 |
| new collection | no other collection has its name now |
| known collection | the name stays the same |
| known collection | the next field number does not fall |
| known collection, a field whose number is below the old next field number | the old schema has the same field with the same content. So the number of a dropped field never comes back |
| known collection, a new metadata field | each row that is there now has no entry with this name, or one with the type of the field |

The API can only drop vector fields. A reader must still accept a request that drops another field.

## 9. How to read a database

1. Take the lock (section 2). Without it, the files can change while you read them.
2. Read `MANIFEST`. It gives the database id, the secret, the schemas, the segments and their marks.
3. Read each segment that it names. Take the rows without a mark.
4. If the oldest live log is 0, there is no log. If a `.wal` file is then longer than 4096 bytes, refuse the folder. Otherwise go to step 6.
5. Read the logs from the oldest live one on, in the order of their numbers. Apply the requests in their order. The first one has the seq flushed seq + 1. The rules for the end of the log are below.
6. The rows that are left are the content of the database. A list or an export sorts them by the bytes of their ids.

**A close does not move the rows into a segment.** It syncs the log, writes a seal and syncs again. So the newest rows are normally in the log.
Then it writes `MANIFEST` once more, and the durable group is the number of this seal. A backup ends its copy in the same way: a seal behind the last group, and a `MANIFEST` that names it. All other writes of `MANIFEST` name an older group than the last seal.
The next open moves them into segments, writes a new `MANIFEST` with a new epoch, and starts a new log. So every open changes the folder, also the open by `vecwell check` and `vecwell export`.

**What the end of the log says about the last run:**

| End | Meaning |
|---|---|
| A seal, and its number is the durable group of `MANIFEST` | The database was closed, or this is a backup that nobody has opened. No request is missing |
| Another seal | The process was killed after about 200 ms without a write, or a part of the file is missing. An early build of version 1 also left this after a close |
| A group with requests, or a log with only its header | The process was killed, the computer stopped, or a part of the file is missing. An early build of version 1 also left a log with only its header after a close |
| Bytes that are not a complete group | The same, in the middle of a write. Or the bytes were damaged later |

The next part says how to read the last two. All of this is normal after a crash, and a reader must accept it.

### The header of a log after a crash

The engine writes and syncs the header of a new log before it writes the first group into it. So a crash can leave a wrong header only in a file with at most 4096 bytes.
Check each live log in this order. **N** is the number of the next group: one more than the last good group, or the first group of `MANIFEST` at the start.

| Header | Oldest live log | Later log, at most 4096 bytes | Later log, longer |
|---|---|---|---|
| Shorter than 4096 bytes, wrong magic or wrong checksum | refuse | ignore the file | refuse |
| Right checksum, but another version or an unknown reader flag | refuse | refuse | refuse |
| Another database id, another secret, or another file number than its name | refuse | ignore the file | refuse |
| First group 0 or above 2^64 - 2 | refuse | refuse | refuse |
| First group below N | refuse | ignore the file: it is an old header with the same number | refuse |
| First group N | read its groups | read its groups | read its groups |
| First group above N | refuse | group N is lost, see below | group N is lost, see below |

A file with more than 16 GiB is refused in every case.

### The first bad group

Read the groups in order. At each position there are three cases:

- **The group is good:** the magic, the length, the checksum and the proof are right. It has the epoch of the header of its own file, and it has the number N. Apply its requests. If its first seq is wrong or a request breaks a rule, refuse the folder.
- **It is good, but its number is above N:** refuse the folder. Groups are missing before it, and a cut off write cannot look like this.
- **Everything else is a bad group.** The file can end inside it. Its epoch can be wrong, or its number can be below N or above 2^64 - 2. Zeros up to the end of the file are a bad group, too.

Now group N is lost: it is bad, or the log ends and a later log starts with a higher group.
**Do not apply anything behind this place,** also not a good group. Only one question is left: was group N safe on the disk once? Each of these is a proof:

1. The durable group of `MANIFEST` is N or higher.
2. Another good group has a durable group of N or higher. Look at each multiple of 4096 from this place to the end of the file, and in every later log from 4096 on. Here a good group needs the right magic, length, checksum and proof, and the epoch of the header of its own file. Its number does not matter.
3. A later log has a valid header with **the same epoch** as the file in which group N is lost. The engine syncs all groups of a file before it creates the next one. So this header proves all older groups.

**If there is a proof, refuse the folder.** A request was confirmed as safe on the disk, and it is damaged now.
**If there is no proof, the log ends before group N.** After a crash, no lost request was confirmed as safe on the disk. After damage or an incomplete copy, this can be wrong, and nobody can see it (section 10).

- A header with **another** epoch proves nothing. An open that did not finish has written it. Such a log is dropped with everything else behind group N.
- If the logs end without a bad group, proof 1 still counts: the last good group must be at least the durable group of `MANIFEST`.
- The limit of 4096 bytes and the row "First group below N" also hold for the logs behind a lost group.

An example with the database of section 11, which has the groups 3, 4 and 5 (a seal). Here the process was killed before the end of the close, so the durable group of `MANIFEST` is still 2:

| Damage | Result |
|---|---|
| Group 5 is bad | nothing is lost. No proof is left, and a seal has no request |
| Group 4 is bad | refused. The durable group of the seal is 4 |
| The groups 4 and 5 are bad | the log ends after group 3. Row `c` is gone |
| Group 5 is bad, and `00000004.wal` exists with the same epoch | refused |
| The file is cut to 4096 bytes | the log ends before group 3. Row `b` is back, and row `c` is gone |

After the whole close, the durable group is 5. Then all these cases are refused.

## 10. What makes a file refused

The engine opens a database completely or not at all. Before all checks have passed, it writes only to `LOCK`.
The first rows of the table are about `MANIFEST` and the segments that it names. For a log, see section 9.

| Case | What happens |
|---|---|
| A checksum or a magic is wrong | refused |
| Any check in the tables of sections 3 to 6 fails, although the checksum is right | refused. A right checksum does not mean that the values are safe to use |
| The format version is higher than the program knows, or an unknown reader flag is set | refused, with the advice to use a newer program |
| The key id is not 0 | refused |
| A file has the id of another database, another file number than its name, or another kind | refused |
| A segment is missing, or it has another size than `MANIFEST` says | refused |
| The oldest live log is missing | refused |
| The header of a log is wrong | see the table in section 9 |
| A group is lost, and there is a proof that it was safe on the disk | refused |
| A group is lost, and there is no proof | the engine drops it and everything behind it. `vecwell serve` reports the position. **`vecwell check` and `vecwell export` do not say it** |
| A request in a good group breaks a rule | refused |
| One id has a row without a mark in two segments | an open accepts it, and an export then has the row twice. `vecwell check` finds it |
| A graph is missing, or it has any fault, also another version or another database id | the engine ignores the graph and builds it again. `tools/read_format.py` refuses it, because it checks every file |

**Known limit: a log that was cut off.** An incomplete copy of a folder can lose the end of the last log. After a close, `MANIFEST` proves the last group, so the engine refuses the folder. If the process was killed, the engine cannot tell the cut from the crash:

- It drops the missing requests without an error, also requests that had returned `ok`. If one of them was a delete, the deleted row is back.
- All requests since the last flush can be lost in this way, because the file can be cut right behind its header.
- If the cut is exactly between two groups, the export after an open has no sign of it. Only the missing close shows it: `clean_end` in the answer of `GET /v1/stats` is false, and `vecwell check` and `tools/read_format.py` print a note with the last seq that they found. A crash gives the same signs.

The first open after the cut starts a new log and deletes the old one. So look for this note before you open a folder that you do not trust.
Copy a database with the call `backup`, or compare the sizes of the files after a copy.

`vecwell salvage <damaged> <new>` copies what is still readable from a refused folder to a new one.

## 11. Example: every used byte of a small database

The program `tests/format/make_sample.cpp` made this database. A test compares every line below with the real bytes.
The clock and the random numbers are fixed, so the bytes are the same in each run. In a real database, the ids and the secret are random.

| seq | Request | Where it is now |
|---|---|---|
| 1 | create the collection `notes`: vector field `v` (2 numbers, dot), text field `body`, metadata field `year` (int) | `MANIFEST` |
| 2 | put row `a`: v = [1, 0.5], body = "red fox", year = 2024; row `b`: v = [-2, 0.25], body = "red red hen", year = 1999 | `00000003.seg` |
| | flush: move the rows into a segment and start a new log | |
| 3 | delete row `b` | `00000002.wal` |
| 4 | put row `c`: body = "owl" | `00000002.wal` |
| | close | |

The numbers on the left are positions in the file. Bytes that are not shown are zeros.

### `MANIFEST` (4532 bytes)

Header:

```hex MANIFEST
    0  76 65 63 77 65 6c 6c 46                          magic "vecwellF"
    8  01 00 00 00                                      format version 1
   12  00 00 00 00                                      reader flags
   16  00 00 00 00                                      writer flags
   20  01 00 00 00                                      kind 1: manifest
   24  00 01 02 03 04 05 06 07 08 09 0a 0b 0c 0d 0e 0f  database id
   40  00 00 00 00 00 00 00 00                          file number 0
   48  00 00 00 00                                      key id 0
 4092  a1 95 f7 d4                                      CRC32C of the bytes 0 to 4091
```

Section `state`:

```hex MANIFEST
 4096  10 11 12 13 14 15 16 17 18 19 1a 1b 1c 1d 1e 1f  secret
 4112  05 00 00 00 00 00 00 00                          generation 5
 4120  31 31 02 00 00 00 00 00                          epoch 143665
 4128  04 00 00 00 00 00 00 00                          next file number 4
 4136  02 00 00 00 00 00 00 00                          next collection number 2
 4144  02 00 00 00 00 00 00 00                          flushed seq 2
 4152  02 00 00 00 00 00 00 00                          oldest live log: 00000002.wal
 4160  03 00 00 00 00 00 00 00                          its first group: 3
 4168  05 00 00 00 00 00 00 00                          durable group 5, the seal of the close
 4176  00 00 00 00 00 00 00 00                          purge started 0
 4184  00 00 00 00 00 00 00 00                          purge completed 0
```

Section `schemas`:

```hex MANIFEST
 4224  01 00 00 00 00 00 00 00                          1 schema:
 4232  01 00 00 00 00 00 00 00                          collection number 1
 4240  05 00 00 00 6e 6f 74 65 73                       5 bytes: "notes"
 4249  01 00 00 00 00 00 00 00                          version: seq 1 created it
 4257  04 00 00 00                                      next field number 4
 4261  01 00 00 00                                      default vector field 1
 4265  01 00 00 00 00 00 00 00                          1 vector field:
 4273  01 00 00 00                                        field number 1
 4277  01 00 00 00 76                                     "v"
 4282  02 00 00 00                                        dimension 2
 4286  02                                                 metric 2: dot product
 4287  00 00 00 00                                        model: empty
 4291  01 00 00 00 00 00 00 00                          1 text field:
 4299  02 00 00 00                                        field number 2
 4303  04 00 00 00 62 6f 64 79                            "body"
 4311  01 00 00 00 00 00 00 00                          1 declared metadata field:
 4319  03 00 00 00                                        field number 3
 4323  04 00 00 00 79 65 61 72                            "year"
 4331  02                                                 type 2: int
```

Section `segments`:

```hex MANIFEST
 4352  01 00 00 00 00 00 00 00                          1 segment:
 4360  03 00 00 00 00 00 00 00                            file number 3: 00000003.seg
 4368  01 00 00 00 00 00 00 00                            collection number 1
 4376  02 00 00 00                                        2 rows
 4380  06 16 00 00 00 00 00 00                            5638 bytes
 4388  00 00 00 00 00 00 00 00                            no graph
 4396  00 00 00 00 00 00 00 00                            time of the oldest mark: none
 4404  00 00 00 00 00 00 00 00                            no mark
```

Row `b` has no mark here. Its delete has seq 3, and this `MANIFEST` was written before it.

Footer and tail:

```hex MANIFEST
 4416  03 00 00 00                                      3 sections:
 4420  05 00 00 00 73 74 61 74 65                         "state"
 4429  00 10 00 00 00 00 00 00 60 00 00 00 00 00 00 00    at 4096, 96 bytes
 4445  07 00 00 00 73 63 68 65 6d 61 73                   "schemas"
 4456  80 10 00 00 00 00 00 00 6c 00 00 00 00 00 00 00    at 4224, 108 bytes
 4472  08 00 00 00 73 65 67 6d 65 6e 74 73                "segments"
 4484  00 11 00 00 00 00 00 00 3c 00 00 00 00 00 00 00    at 4352, 60 bytes
 4500  74 c0 98 53                                      CRC32C of the only chunk, 4096 to 4415
 4504  40 11 00 00 00 00 00 00                          tail: the footer is at 4416
 4512  58 00 00 00 00 00 00 00                                it has 88 bytes
 4520  7d c9 9a 53                                            CRC32C of the footer
 4524  76 65 63 77 65 6c 6c 45                                magic "vecwellE"
```

### `00000003.seg` (5638 bytes)

Header:

```hex 00000003.seg
    0  76 65 63 77 65 6c 6c 46                          magic "vecwellF"
    8  01 00 00 00                                      format version 1
   12  00 00 00 00                                      reader flags
   16  00 00 00 00                                      writer flags
   20  02 00 00 00                                      kind 2: segment
   24  00 01 02 03 04 05 06 07 08 09 0a 0b 0c 0d 0e 0f  database id
   40  03 00 00 00 00 00 00 00                          file number 3
   48  00 00 00 00                                      key id 0
 4092  a2 c3 51 c9                                      CRC32C of the bytes 0 to 4091
```

The rows. Row 0 is `a`, and row 1 is `b`:

```hex 00000003.seg
 4096  02 00 00 00                                      rows: 2 rows
 4100  01 00 00 00 00 00 00 00                                1 text field with a column:
 4108  02 00 00 00                                              field 2
 4112  01 00 00 00 00 00 00 00                                1 vector field with a column:
 4120  01 00 00 00 02 00 00 00                                  field 1, 2 numbers
 4160  00 00 00 00 00 00 00 00                          ids.starts: row 0 starts at 0
 4168  01 00 00 00 00 00 00 00                                      row 1 starts at 1
 4176  02 00 00 00 00 00 00 00                                      the end is 2
 4224  61 62                                            ids.bytes: "a", "b"
 4288  00 00 00 00 00 00 00 00                          metadata.starts: 0
 4296  11 00 00 00 00 00 00 00                                           17
 4304  22 00 00 00 00 00 00 00                                           34
 4352  04 00 00 00 79 65 61 72                          metadata.bytes: row 0: key "year"
 4360  03 e8 07 00 00 00 00 00 00                                              tag 3: integer 2024
 4369  04 00 00 00 79 65 61 72                                          row 1: key "year"
 4377  03 cf 07 00 00 00 00 00 00                                              tag 3: integer 1999
 4416  00 00 00 00 00 00 00 00                          text.2.starts: 0
 4424  07 00 00 00 00 00 00 00                                         7
 4432  12 00 00 00 00 00 00 00                                         18
 4480  03                                               text.2.present: binary 11, both rows
 4544  72 65 64 20 66 6f 78                             text.2.bytes: row 0: "red fox"
 4551  72 65 64 20 72 65 64 20 68 65 6e                               row 1: "red red hen"
 4608  00 00 80 3f 00 00 00 3f                          vectors.1.data: row 0: 1.0, 0.5
 4616  00 00 00 c0 00 00 80 3e                                          row 1: -2.0, 0.25
```

`vectors.1.rows` has 0 bytes, because every row has a vector. It has the same position as `vectors.1.data`: 4608.

The indexes:

```hex 00000003.seg
 4672  01 02                                            extra.codes.1: version 1, metric 2
 4674  02 00 00 00 02 00 00 00                            2 vectors, 2 numbers each
 4682  01 00 00 00                                        unit error: without a meaning for dot
 4686  00 00 00 bf 00 00 c0 3e                            mean: -0.5, 0.375
 4694  06 83 41 3c 06 83 41 3c                            scales: 0.011811, 0.011811
 4702  85 42 a1 3b 85 42 a1 3b                            errors: 0.004921, 0.004921
 4710  07 b8 c0 3f 07 b8 c0 3f                            lengths: 1.505616, 1.505616
 4718  7f 0b                                              code of row 0: 127, 11
 4720  81 f5                                              code of row 1: -127, -11
 4736  03                                               extra.words.2: rows with a text: 0 and 1
 4737  02 00 00 00                                        2 rows
 4741  03 00 00 00 00 00 00 00                            3 different words
 4749  03 66 6f 78 02                                     "fox", its list has 2 bytes
 4754  03 68 65 6e 02                                     "hen", 2 bytes
 4759  03 72 65 64 04                                     "red", 4 bytes
 4764  00 01                                              fox: row 0, 1 time
 4766  01 01                                              hen: row 1, 1 time
 4768  00 01 01 02                                        red: row 0, 1 time; 1 row later, 2 times
 4772  02 03                                              row 0 has 2 words, row 1 has 3
 4800  02 02 00 00 00                                   extra.index.3: type 2 (int), 2 rows
 4805  00 00 00 00 00 00 00 00                            no row with null
 4813  00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00    strings: 0 keys, 0 rows
 4829  02 00 00 00 00 00 00 00                            integers: 2 keys
 4837  cf 07 00 00 00 00 00 00                              1999
 4845  e8 07 00 00 00 00 00 00                              2024
 4853  01 00 00 00 02 00 00 00                              the rows of the keys end at 1 and 2
 4861  02 00 00 00 00 00 00 00                              2 rows:
 4869  01 00 00 00 00 00 00 00                              row 1 (1999), row 0 (2024)
 4877  00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00    floats: 0 keys, 0 rows
 4928  01                                               extra.fields: version 1
 4929  01 00 00 00 00 00 00 00 01 00 00 00                1 vector field: 1
 4941  01 00 00 00 00 00 00 00 02 00 00 00                1 text field: 2
 4953  01 00 00 00 00 00 00 00 03 00 00 00                1 metadata field: 3
 4992  01 02 00 00 00 00 00 00 00                       extra.origin: version 1, newest seq 2
 5001  01 00 00 00 00 00 00 00                            collection number 1
 5009  05 00 00 00 6e 6f 74 65 73                         5 bytes: "notes"
 5018  01 00 00 00 00 00 00 00                            version: seq 1 created it
 5026  04 00 00 00                                        next field number 4
 5030  01 00 00 00                                        default vector field 1
 5034  01 00 00 00 00 00 00 00                            1 vector field:
 5042  01 00 00 00                                          field number 1
 5046  01 00 00 00 76                                       "v"
 5051  02 00 00 00                                          dimension 2
 5055  02                                                   metric 2: dot product
 5056  00 00 00 00                                          model: empty
 5060  01 00 00 00 00 00 00 00                            1 text field:
 5068  02 00 00 00                                          field number 2
 5072  04 00 00 00 62 6f 64 79                              "body"
 5080  01 00 00 00 00 00 00 00                            1 declared metadata field:
 5088  03 00 00 00                                          field number 3
 5092  04 00 00 00 79 65 61 72                              "year"
 5100  02                                                   type 2: int
```

The first number of row 0 from its code: -0.5 + 0.011811 * 127 = 1.0. The second one: 0.375 + 0.011811 * 11 = 0.5049.
The vector has 0.5 there. The difference is 0.0049, and that is the error of the row.

Footer and tail:

```hex 00000003.seg
 5120  0f 00 00 00                                      15 sections:
 5124  04 00 00 00 72 6f 77 73                            "rows"
 5132  00 10 00 00 00 00 00 00 20 00 00 00 00 00 00 00    at 4096, 32 bytes
 5148  0a 00 00 00 69 64 73 2e 73 74 61 72 74 73          "ids.starts"
 5162  40 10 00 00 00 00 00 00 18 00 00 00 00 00 00 00    at 4160, 24 bytes
 5178  09 00 00 00 69 64 73 2e 62 79 74 65 73             "ids.bytes"
 5191  80 10 00 00 00 00 00 00 02 00 00 00 00 00 00 00    at 4224, 2 bytes
 5207  0f 00 00 00 6d 65 74 61 64 61 74 61 2e 73 74 61    "metadata.starts"
 5223  72 74 73
 5226  c0 10 00 00 00 00 00 00 18 00 00 00 00 00 00 00    at 4288, 24 bytes
 5242  0e 00 00 00 6d 65 74 61 64 61 74 61 2e 62 79 74    "metadata.bytes"
 5258  65 73
 5260  00 11 00 00 00 00 00 00 22 00 00 00 00 00 00 00    at 4352, 34 bytes
 5276  0d 00 00 00 74 65 78 74 2e 32 2e 73 74 61 72 74    "text.2.starts"
 5292  73
 5293  40 11 00 00 00 00 00 00 18 00 00 00 00 00 00 00    at 4416, 24 bytes
 5309  0e 00 00 00 74 65 78 74 2e 32 2e 70 72 65 73 65    "text.2.present"
 5325  6e 74
 5327  80 11 00 00 00 00 00 00 01 00 00 00 00 00 00 00    at 4480, 1 bytes
 5343  0c 00 00 00 74 65 78 74 2e 32 2e 62 79 74 65 73    "text.2.bytes"
 5359  c0 11 00 00 00 00 00 00 12 00 00 00 00 00 00 00    at 4544, 18 bytes
 5375  0e 00 00 00 76 65 63 74 6f 72 73 2e 31 2e 72 6f    "vectors.1.rows"
 5391  77 73
 5393  00 12 00 00 00 00 00 00 00 00 00 00 00 00 00 00    at 4608, 0 bytes
 5409  0e 00 00 00 76 65 63 74 6f 72 73 2e 31 2e 64 61    "vectors.1.data"
 5425  74 61
 5427  00 12 00 00 00 00 00 00 10 00 00 00 00 00 00 00    at 4608, 16 bytes
 5443  0d 00 00 00 65 78 74 72 61 2e 63 6f 64 65 73 2e    "extra.codes.1"
 5459  31
 5460  40 12 00 00 00 00 00 00 32 00 00 00 00 00 00 00    at 4672, 50 bytes
 5476  0d 00 00 00 65 78 74 72 61 2e 77 6f 72 64 73 2e    "extra.words.2"
 5492  32
 5493  80 12 00 00 00 00 00 00 26 00 00 00 00 00 00 00    at 4736, 38 bytes
 5509  0d 00 00 00 65 78 74 72 61 2e 69 6e 64 65 78 2e    "extra.index.3"
 5525  33
 5526  c0 12 00 00 00 00 00 00 5d 00 00 00 00 00 00 00    at 4800, 93 bytes
 5542  0c 00 00 00 65 78 74 72 61 2e 66 69 65 6c 64 73    "extra.fields"
 5558  40 13 00 00 00 00 00 00 25 00 00 00 00 00 00 00    at 4928, 37 bytes
 5574  0c 00 00 00 65 78 74 72 61 2e 6f 72 69 67 69 6e    "extra.origin"
 5590  80 13 00 00 00 00 00 00 6d 00 00 00 00 00 00 00    at 4992, 109 bytes
 5606  49 99 3c 12                                      CRC32C of the only chunk, 4096 to 5119
 5610  00 14 00 00 00 00 00 00                          tail: the footer is at 5120
 5618  ea 01 00 00 00 00 00 00                                it has 490 bytes
 5626  5c ad 1a dc                                            CRC32C of the footer
 5630  76 65 63 77 65 6c 6c 45                                magic "vecwellE"
```

### `00000002.wal` (16384 bytes)

Header:

```hex 00000002.wal
    0  76 65 63 77 65 6c 6c 4c                          magic "vecwellL"
    8  01 00 00 00                                      format version 1
   12  00 00 00 00                                      reader flags
   16  00 00 00 00                                      writer flags
   20  00 00 00 00                                      not used
   24  00 01 02 03 04 05 06 07 08 09 0a 0b 0c 0d 0e 0f  database id
   40  02 00 00 00 00 00 00 00                          file number 2
   48  31 31 02 00 00 00 00 00                          epoch 143665
   56  03 00 00 00 00 00 00 00                          first group 3
   64  10 11 12 13 14 15 16 17 18 19 1a 1b 1c 1d 1e 1f  secret, as in MANIFEST
 4092  9b 6d 0f 2c                                      CRC32C of the bytes 0 to 4091
```

Group 3, the delete:

```hex 00000002.wal
 4096  76 77 6c 67                                      magic "vwlg"
 4100  1d 97 34 0b                                      CRC32C of the group from byte 8 on
 4104  16 00 00 00                                      payload: 22 bytes
 4108  01 00 00 00                                      1 request
 4112  31 31 02 00 00 00 00 00                          epoch 143665
 4120  03 00 00 00 00 00 00 00                          group 3
 4128  03 00 00 00 00 00 00 00                          first seq 3
 4136  02 00 00 00 00 00 00 00                          durable group 2
 4144  00 a8 da 76 9b 01 00 00                          time: 2026-01-01, 00:00 UTC
 4152  06 e9 90 4f 85 8d 15 3d                          proof
 4160  02                                               kind 2: delete rows
 4161  01 00 00 00 00 00 00 00                            collection number 1
 4169  01 00 00 00 00 00 00 00                            1 id:
 4177  01 00 00 00 62                                     "b"
```

Group 4, the put. Row `c` has no vector and no metadata:

```hex 00000002.wal
 8192  76 77 6c 67                                      magic "vwlg"
 8196  d1 be e0 66                                      CRC32C of the group from byte 8 on
 8200  35 00 00 00                                      payload: 53 bytes
 8204  01 00 00 00                                      1 request
 8208  31 31 02 00 00 00 00 00                          epoch 143665
 8216  04 00 00 00 00 00 00 00                          group 4
 8224  04 00 00 00 00 00 00 00                          first seq 4
 8232  03 00 00 00 00 00 00 00                          durable group 3
 8240  00 a8 da 76 9b 01 00 00                          time: 2026-01-01, 00:00 UTC
 8248  69 3c 94 b9 41 8e 32 d5                          proof
 8256  01                                               kind 1: put rows
 8257  01 00 00 00 00 00 00 00                            collection number 1
 8265  01 00 00 00 00 00 00 00                            1 row:
 8273  01 00 00 00 63                                     id "c"
 8278  00 00 00 00 00 00 00 00                              no vector
 8286  01 00 00 00 00 00 00 00                              1 text:
 8294  02 00 00 00                                            field 2
 8298  03 00 00 00 6f 77 6c                                   "owl"
 8305  00 00 00 00                                          metadata: 0 bytes
```

Group 5, the seal of the close:

```hex 00000002.wal
12288  76 77 6c 67                                      magic "vwlg"
12292  66 7b a8 7a                                      CRC32C of the group from byte 8 on
12296  00 00 00 00                                      payload: 0 bytes
12300  00 00 00 00                                      0 requests: a seal
12304  31 31 02 00 00 00 00 00                          epoch 143665
12312  05 00 00 00 00 00 00 00                          group 5
12320  05 00 00 00 00 00 00 00                          next seq 5
12328  04 00 00 00 00 00 00 00                          durable group 4
12336  00 a8 da 76 9b 01 00 00                          time: 2026-01-01, 00:00 UTC
12344  70 40 c9 bf 14 cb e8 9e                          proof
```

**The proof of group 3** is the SipHash-2-4 with the secret `10 11 ... 1f` of these 64 bytes: the bytes 4104 to 4151 of the file, then the file number 2 as `u64`, then the position 4096 as `u64`.

### The rows that are left

`MANIFEST` and the segment give `a` and `b`. The log deletes `b` and adds `c`. So the content is `a` and `c`:

```
$ python3 tools/read_format.py small notes
{"collection": "notes", "schema": {"name": "notes", "vectors": {"v": {"dim": 2, "metric": "dot"}}, "default_vector": "v", "text": ["body"], "fields": {"year": "int"}}}
{"id": "a", "vectors": {"v": [1.0, 0.5]}, "text": {"body": "red fox"}, "metadata": {"year": 2024}}
{"id": "c", "vectors": {}, "text": {"body": "owl"}, "metadata": {}}
```

### What happens after an edit

The checksums are for accidents. This table is about something else: somebody changes bytes and also repairs the checksums. Then only the rules can notice it.
A test makes each edit in the small database, one at a time, and gives the folder to the engine and to `tools/read_format.py`.
"Engine only" means that the reader accepts the edit, because it does not read the indexes (section 6).

| File | Position | New bytes | Result | Rule |
|---|---|---|---|---|
| `MANIFEST` | 0 | `56` | refused | wrong magic |
| `MANIFEST` | 8 | `02` | refused | a higher format version |
| `MANIFEST` | 12 | `01` | refused | an unknown reader flag |
| `MANIFEST` | 20 | `02` | refused | the kind does not fit the file name |
| `MANIFEST` | 24 | `ff` | refused | the segment has another database id |
| `MANIFEST` | 48 | `01` | refused | the key id is not 0 |
| `MANIFEST` | 4096 | `ff` | refused | the log has another secret |
| `MANIFEST` | 4119 | `40` | refused | the generation is above 2^62 |
| `MANIFEST` | 4128 | `03` | refused | the segment has the number 3, so the next file number is at least 4 |
| `MANIFEST` | 4136 | `01` | refused | the collection has the number 1, so the next one is at least 2 |
| `MANIFEST` | 4144 | `03` | refused | flushed seq 3, but the log starts with seq 3 |
| `MANIFEST` | 4152 | `01` | refused | the oldest live log 00000001.wal is missing |
| `MANIFEST` | 4160 | `02` | refused | the log starts with group 3 |
| `MANIFEST` | 4168 | `06` | refused | durable group 6, but the log ends with group 5 |
| `MANIFEST` | 4184 | `01` | refused | a purge completed that never started |
| `MANIFEST` | 4257 | `03` | refused | the next field number is not above all field numbers |
| `MANIFEST` | 4261 | `02` | refused | the default vector field is not a vector field |
| `MANIFEST` | 4282 | `03` | refused | the dimension differs from the segment |
| `MANIFEST` | 4286 | `04` | refused | an unknown metric |
| `MANIFEST` | 4331 | `01` | refused | the field `year` is a string now, but the rows have integers |
| `MANIFEST` | 4368 | `02` | refused | the segment belongs to an unknown collection |
| `MANIFEST` | 4376 | `03` | refused | the segment has 2 rows |
| `MANIFEST` | 4380 | `07` | refused | the segment has another size |
| `MANIFEST` | 4396 | `01` | refused | there is a time of the oldest mark, but no mark |
| `00000003.seg` | 40 | `04` | refused | the file number does not fit the file name |
| `00000003.seg` | 4168 | `03` | refused | ids.starts falls |
| `00000003.seg` | 4224 | `62` | refused | two rows have the id `b` |
| `00000003.seg` | 4225 | `0a` | refused | an id has a control character |
| `00000003.seg` | 4360 | `08` | refused | a value has an unknown tag |
| `00000003.seg` | 4480 | `07` | refused | a bit is set for a row that does not exist |
| `00000003.seg` | 4480 | `01` | refused | row 1 has text bytes but no text |
| `00000003.seg` | 4611 | `7f` | refused | a number of the vector is infinite |
| `00000003.seg` | 4608 | `ff ff 7f 7f` | refused | the vector is longer than 1e18 |
| `00000002.wal` | 12 | `01` | refused | an unknown reader flag |
| `00000002.wal` | 4128 | `04` | refused | the proof covers the first seq, so group 3 is bad. Group 4 proves that it was safe |
| `00000002.wal` | 4152 | `00` | refused | the proof is wrong, so group 3 is bad. Group 4 proves that it was safe |
| `00000002.wal` | 4160 | `05` | refused | an unknown kind of request |
| `00000002.wal` | 4161 | `02` | refused | the collection does not exist |
| `00000002.wal` | 8294 | `03` | refused | field 3 is not a text field |
| `00000002.wal` | 8286 | `02` | refused | the list of texts has 2 items, but the payload ends after 1 |
| `MANIFEST` | 4286 | `03` | engine only | the metric differs from `extra.codes.1` and `extra.origin` |
| `00000003.seg` | 4672 | `02` | engine only | `extra.codes.1` has an unknown version |
| `00000003.seg` | 4694 | `00 00 c0 7f` | engine only | the scale of row 0 is not a number |
| `00000003.seg` | 4949 | `03` | engine only | `extra.fields` and `extra.origin` name different text fields |
| `00000003.seg` | 4800 | `01` | engine only | the type of `extra.index.3` differs from the schema |
| `00000003.seg` | 4837 | `e9 07` | engine only | the keys 2025 and 2024 do not rise |
| `00000003.seg` | 4736 | `01` | engine only | `extra.words.2` says that row 1 has no text, but `text.2.present` says that it has one |
| `00000003.seg` | 4750 | `7a` | engine only | the words "zox" and "hen" do not rise |
| `00000003.seg` | 4772 | `03` | engine only | row 0 has 2 words, not 3 |
| `MANIFEST` | 16 | `01` | accepted | writer flags are ignored |
| `00000003.seg` | 4226 | `01` | accepted | a byte between two sections has no meaning |
| `00000003.seg` | 4225 | `7a` | accepted | row `b` is now `z`, so the delete does not find it |
| `00000003.seg` | 4361 | `e9` | accepted | the year is 2025 now, although the field index says 2024 |
| `00000002.wal` | 4181 | `61` | accepted | the log deletes row `a` instead of `b` |

The rows with "accepted" show the limits. Whoever can change the files and the checksums can also change values in a legal way.
`vecwell check` does more than an open: it builds the field index and the keyword index again. So it finds the changed year. It does not find the other accepted edits.

## 12. What a new version must do

These parts must stay the same in every later version. An old program can then say why it refuses a new file:

- In a container and in a log: the magic at position 0, the format version at 8 and the reader flags at 12.
- The checksum of this header at 4092, over the bytes 0 to 4091.
- The names of the files and `MANIFEST` as the only entry point.

Rules for a change:

1. **Raise the format version** if an old program would read a file wrongly. An old program refuses a higher version.
2. **Set a new reader flag** if only some files use a new feature that old programs cannot read. An old program refuses only these files.
3. **Do not count on the writer flags.** They are reserved for features that a reader may ignore. No program tests them now. An old program that opens the database writes a new `MANIFEST` without them.
4. **A new section needs no new version** if an old program may ignore it. But an old program loses it: it rewrites `MANIFEST` at each open, and it drops unknown sections when it merges segments. If this loss is not acceptable, use rule 1 or 2.
5. The parts with their own version byte (`extra.fields`, `extra.origin`, `extra.codes.<f>`, `graph`) follow the same rule: another content needs another number.
6. **Read every older version, or refuse it with a clear message.** Never guess.
7. **Never change a file in place.** Write a new file in the new version, sync it, and name it in a new `MANIFEST`.
8. Change this document, `tools/read_format.py` and its test in the same commit. Keep a small database of each old version as a test.

The current code accepts version 1 only. Version 1 is not published yet, and nobody has promised that a later release can read it.
