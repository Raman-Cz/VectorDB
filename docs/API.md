# vecwell API contract (v0.1)

Written on 2026-12-22, before the code. Changed on 2026-12-23 with the server and the command line. The HTTP server, the C interface, the Python package and the tests all follow this file.
If the code and this file disagree, one of them has a bug.

## 1. Rules for every call

- The server listens on `http://127.0.0.1:7431`. `vecwell serve <folder> --port 8000` takes another port. If the machine has IPv6, the server has the same port on `[::1]` too.
- Bodies are JSON in UTF-8. The path prefix is `/v1`.
- An empty body means `{}`.
- An address with a part behind `?`, or with `%`, `\`, `//`, `..` or a byte outside of printable ASCII, is refused. No name of a collection needs one of them. A slash at the end makes another address: `/v1/collections/docs/` is `not_found`.
- **Verbs:** `put` (add or replace a row), `set` (change parts of a row), `get`, `list`, `delete`, `search`.
- Unknown keys in a body are refused. A typo must not be ignored.
- Numbers must be finite. NaN and infinity are refused.
- The C call is `vecwell_call(db, "rows/put", json)`. The body adds `"collection": "docs"`. The HTTP path carries the name instead, and then the body must not have it.

**Error answer**
```json
{"error": {"code": "invalid_argument", "message": "vector 'v1' has 383 numbers, expected 384", "row": 2}}
```
`row` is the position in `rows`, and the first row is 0. It is only there if one row is wrong.

| Code | HTTP | Meaning |
|---|---:|---|
| `invalid_argument` | 400 | The request breaks a rule. Nothing changed |
| `unauthorized` | 401 | A key is set and the request has none, or a wrong one |
| `forbidden` | 403 | Wrong `Host` or foreign `Origin`. A missing or a second `Host` is `invalid_argument` |
| `not_found` | 404 | No such collection or field |
| `already_exists` | 409 | The name is taken |
| `too_large` | 413 | A limit in section 8 was passed |
| `unsupported_media_type` | 415 | The body is not `application/json`, or it has a `Content-Encoding` |
| `resource_exhausted` | 429 | Memory or disk budget is full, or the server is busy. Nothing changed. Try later |
| `outcome_unknown` | 500 | The write may or may not exist after a reopen |
| `io_error` | 500 | The operating system reported an error. Nothing changed |
| `read_only` | 503 | A write or sync of the disk failed earlier. Reads still work. Reopen the database |
| `damaged` | 500 | Stored data failed a check. Close the database and check the folder: `vecwell check <folder>`, or `vecwell_check_folder()` in C |
| `locked` | none | Another process owns the folder. Close the database there, or let all programs use one server. Library only |
| `internal` | 500 | A bug in vecwell |

## 2. Collections and fields

**Create:** `POST /v1/collections`
```json
{"name": "docs",
 "vectors": {"v1": {"dim": 384, "metric": "cosine", "model": "my-model-1"}},
 "default_vector": "v1",
 "text": ["body"],
 "fields": {"tenant": "string", "year": "int"}}
```
Answer: `{"name": "docs", "seq": 1, "epoch": 3}`. `drop` and a change of the fields answer with the same keys.

- A name has 1 to 64 characters: letters, digits, `_`, `-`.
- `metric`: `cosine`, `dot` or `l2`. `model` is optional text that we store and return.
- `default_vector` may be left out when there is one vector field.
- `fields` lists metadata that gets an index. Types: `string`, `int`, `float`, `bool`. Other metadata is stored and can be filtered, but more slowly.
- A declared field refuses a value of another type. This stops `7` and `"7"` from mixing.

**List, show, drop:** `GET /v1/collections`, `GET /v1/collections/docs`, `DELETE /v1/collections/docs`

- `show` answers in the shape of the body for `create`, with all changes since then. It is a correct body for a new `create`.
- `list` answers `{"collections": [...]}`, with one such object for each collection.

**Change fields:** `POST /v1/collections/docs/fields`, with exactly one action
```json
{"add_vector": {"name": "v2", "dim": 1024, "metric": "cosine", "model": "my-model-2"}}
{"default_vector": "v2"}
{"drop_vector": "v1"}
{"add_text": "title"}
{"add_field": {"name": "lang", "type": "string"}}
```
- The default vector field cannot be dropped. If a collection starts without a vector field, the first one that is added becomes the default.
- A vector field, a text field and a metadata field may have the same name.
- `default_vector` is refused while rows lack the new vector. The answer gives their number. `"force": true` switches anyway.
- `add_field` is refused if a stored row has a value of another type. The answer names one such row.

## 3. Writing rows

**Put:** `POST /v1/collections/docs/rows/put`
```json
{"rows": [{"id": "a",
           "vectors": {"v1": [0.1, 0.2]},
           "text": {"body": "hello"},
           "metadata": {"tenant": "t1", "year": 2026}}],
 "durability": "disk"}
```
Answer: `{"seq": 912, "epoch": 3, "durability": "disk", "inserted": 1, "replaced": 0}`. The C function `vecwell_put_vectors` answers with the same keys.

- **Short forms:** `"vector": [...]` means the default vector field. `"text": "hello"` is allowed when the collection has one text field.
- One request is applied completely or not at all.
- If an id appears twice in one request, the last one wins.
- `put` replaces the whole row. Parts that are not named are removed.
- `durability`: `disk` (default) or `os`. `disk` survives a power cut. `os` survives a killed process, except after a failed sync of the disk.
- Creating, changing and dropping a collection always reaches `disk`.
- `epoch` goes up at each open of the database, by a step of any size. After a power cut, a lost `os` write can leave its `seq` to a new write. So only `epoch` and `seq` together are unique. Every write answer has both.
- A write that changes nothing gets no `seq` of its own: it answers with the current one. With `disk`, everything up to this `seq` is on the disk before the answer, also earlier `os` writes.
- For `cosine`, the row keeps the unit vector, and `get` returns this one. If you put this vector again, its last bit can change.

**Set:** `POST .../rows/set`. The body looks like `put`. Named parts change, and other parts stay.
- In `metadata`, each named key changes. The value `null` removes the key. To store a null, use `put`.
- If an id appears twice in one request, the last one wins, and the first one has no effect.
- `"vectors": {"v1": null}` removes that vector.
- Answer: `{"seq": 913, "epoch": 3, "durability": "disk", "changed": 1, "missing": ["zz"]}`. A missing row is not created.

**Delete:** `POST .../rows/delete`
```json
{"ids": ["a", "b"]}
{"filter": {"eq": ["tenant", "t1"]}, "dry_run": true}
```
- Answer: `{"seq": 914, "epoch": 3, "durability": "disk", "deleted": 2}`. A dry run answers `{"matching": 37}` and changes nothing.
- `deleted` is the true number of rows that existed.
- A filter for a delete may use declared fields only: another name gives `not_found`. An empty filter is refused.

## 4. Reading rows

**Get:** `POST .../rows/get` with `{"ids": ["a", "zz"], "include": ["vectors", "text", "metadata"]}`
```json
{"rows": [{"id": "a",
           "vectors": {"v1": [0.6, 0.8]},
           "text": {"body": "hello"},
           "metadata": {"tenant": "t1", "year": 2026}}],
 "missing": ["zz"], "seq": 914}
```

**`include`** names the parts of each row in the answer: `vectors`, `text`, `metadata`.
- Without `include`, `get` gives all three parts. `list` and `search` give only the id, and `search` adds the scores.
- `"include": []` gives no part.
- A part that you asked for is always there. If the row does not have it, it is an empty object.

**List:** `POST .../rows/list`
```json
{"filter": {"eq": ["tenant", "t1"]}, "missing_vector": "v2", "limit": 100, "after": "a", "include": ["text"]}
```
Answer: `{"rows": [], "next": "k", "total": 1200, "unknown_fields": [], "seq": 914}`

- Rows come in id order (by bytes). `after` is the last id of the page before. `next` is null if no more row matches.
- **A page can have fewer rows than `limit`.** It ends after the row that brings the answer to 16 MiB, so it always has at least one. Only `next` says if more rows exist.
- A `get` or a `search` whose answer passes 64 MiB gives `too_large`. Ask for fewer rows, or leave out vectors or text with `include`.
- `get` gives one answer for each id of the request, also if an id is repeated. An id that no row can have is an error.
- `unknown_fields` has the names in the filter that no schema declares and that no stored row has. Look at it if a page is empty: a name can have a typo.
- A row that exists during the whole listing appears exactly once, also when merges run.

## 5. Searching

`POST .../search`
```json
{"vector": [0.1, 0.2], "vector_field": "v1",
 "text": "error E1234", "text_fields": ["body"],
 "k": 10, "filter": {"eq": ["tenant", "t1"]},
 "exact": false, "effort": 100, "time_limit_ms": 1000,
 "include": ["metadata"]}
```
- Give `vector`, `text` or both. Both means a hybrid search.
- `exact: true` never uses the graph.
- `effort` is how many candidates the graph search keeps (10 to 4096). More is slower and more accurate.

Answer
```json
{"results": [{"id": "a", "score": 0.1742, "vector_score": 0.91, "text_score": 7.2, "metadata": {"tenant": "t1"}}],
 "returned": 1, "expected": 1,
 "exact": true, "method": "scan", "stopped_early": false,
 "rows_without_vector": 0, "unknown_fields": [],
 "seq": 914}
```

| Field | Meaning |
|---|---|
| `score` | Higher is better, always. `cosine`: -1 to 1. `dot`: the product. `l2`: minus the distance. Text: BM25. Hybrid: the fused rank score |
| `expected` | `min(k, rows that could match)`. Vector: rows that pass the filter and have this vector. Text: rows that pass the filter and hold a search word. Hybrid: rows in either group. If `stopped_early` is true, it is an upper limit |
| `exact` | True: every matching row was compared, up to float rounding, and no time limit stopped it. False: a graph was used or the search stopped early, so a better row may exist |
| `stopped_early` | The time limit ended the search |
| `rows_without_vector` | Rows that pass the filter but have no value in this vector field. This search cannot find them |
| `unknown_fields` | Filter names that no schema declares and that no stored row has |
| `method` | `scan`, `graph` or `mixed` |

- Equal scores are ordered by id (by bytes).
- A query text without any word is an error.
- **Several text fields:** each field gets its own BM25 score, from the rows that have a text in this field. The scores are added.
- **Hybrid:** each list gives its best `max(100, 4 × k)` rows. A row scores `1 / (10 + rank)` in each list, and the two are added.
- `vector_score` and `text_score` are there if the row is in the best list of that side.
- A field that the collection does not have gives `not_found`.
- **A filter is not access control.** For strict separation, use one collection or one folder for each tenant.

## 6. Filters

```json
{"and": [{"eq": ["tenant", "t1"]}, {"gte": ["year", 2020]}, {"not": {"in": ["lang", ["de", "fr"]]}}]}
```

| Filter | True when |
|---|---|
| `{"eq": [field, value]}` | the field exists, has the same type and is equal |
| `{"ne": [field, value]}` | exactly `not eq`. A missing field makes it true |
| `{"in": [field, [values]]}` | `eq` is true for one of the values |
| `{"lt": ...}`, `lte`, `gt`, `gte` | both are numbers or both are strings, and the order holds. Strings compare by bytes |
| `{"exists": field}` | the field exists and is not null |
| `{"contains": [field, value]}` | the field is a list, and one item is equal to the value |
| `{"and": [...]}`, `{"or": [...]}`, `{"not": ...}` | normal logic with two values. There is no third value |

- Integers and floats are compared by exact value. No rounding happens.
- `true` is not equal to `1`.
- `ne` is exactly `not eq`, so a value of another type matches `ne`.
- A missing field is not null. `eq` with `null` matches only a stored null.
- Two lists are equal if their items are equal in order. Two objects are equal if they have the same keys with equal values, in any order.
- `eq`, `ne`, `in` and the order rules compare the whole value. Only `contains` looks inside a list.
- An empty `and`, `or` or `in` is an error. An integer outside 64 bits is an error, in rows and in filters.
- Field names are top-level metadata keys. Nested paths are not supported in v0.1.

## 7. Operation

| Call | Body | Answer |
|---|---|---|
| `GET /v1/stats` | | see below |
| `GET /v1/health` | | `{"state": "ready"}`, `{"state": "read_only"}` or `{"state": "folder_gone"}`, all with HTTP 200 |
| `POST /v1/collections/docs/quality` | `{"samples": 100, "k": 10, "field": "v1"}` or `{"queries": [[0.1, 0.2]], "k": 10}` | see below |
| `POST /v1/admin/flush` | `{}` | `{"seq": 914}` |
| `POST /v1/admin/merge` | `{}` | `{}`. Starts merges and answers at once |
| `POST /v1/admin/purge` | `{"wait": false}` | `{"target_seq": 914}`. Done when `purged_seq >= target_seq` |
| `POST /v1/admin/check` | `{}` | `{"ok": true}`, or the error `damaged`. Reads and checks every live file. Never writes |
| `POST /v1/admin/backup` | `{"name": "2026-12-22"}` | `{"name": "2026-12-22", "folder": "/backups/2026-12-22"}`. Writes below the folder given by `--backup-dir`. Refused without that option |

**Stats**
```json
{"state": "ready",
 "seq": 914, "durable_seq": 914, "flushed_seq": 900, "purged_seq": 750, "epoch": 3,
 "recovery": {"clean_end": false, "replayed_requests": 12, "dropped_bytes": 40, "dropped_file": "00000007.wal", "dropped_at": 8192,
              "removed_orphans": 0, "damaged_graphs": 0},
 "memory": {"used": 52428800, "budget": 4294967296, "waiting_memtables": 0},
 "job_error": null, "old_files": 0,
 "purge": {"target_seq": 914, "done": false, "error": null, "tries_again": false},
 "collections": {"docs": {"rows": 1200, "deleted_rows": 30, "segments": 2, "graphs": 1, "untrusted_graphs": 0,
                          "rows_with_vector": {"v1": 1200}}}}
```
- If `state` is not `ready`, the key `reason` says why.
- `clean_end` is `false` if the last run did not end with a normal stop. After a crash of the program this is expected, and no confirmed request is lost. But if the folder was copied or restored, its last log can also be cut, and nothing can show that.
- `folder_gone` means that somebody deleted, moved or replaced the folder of the running database. New writes are refused. Reads still answer, but a text that is only in a file gives `io_error`. Stop the program, put the folder back, and start it again.
- `dropped_file` and `dropped_at` are only there if `dropped_bytes` is not 0.
- `job_error` says why the last merge, graph build or step of a purge failed. It is null if it worked. The database tries again by itself.
- `purge` is the newest purge. It is null if nobody has asked for one since the open.
  - The target is not kept: if the database closes before the purge has begun to delete files, ask again after the open. `purge` is null then.
  - `done` is true when `purged_seq` has reached `target_seq`.
  - `error` says what holds the purge up. It stays until that step works, also if other work succeeds.
  - `tries_again` is true if there is an error and the database tries the step again by itself. The first wait is 1 s, and each next one is longer, up to 1 hour. A new purge call tries at once. In a `read_only` database it is false.
- `old_files` is the number of old files that wait for their removal, because a backup reads them or the disk refused it. They can hold deleted rows.

**Quality** measures the recall of the graph against an exact scan.
```json
{"recall": 0.991, "range": [0.984, 0.995], "lowest_5_percent": 0.9,
 "sample_size": 100, "enough_data": true, "stopped_early": false, "graph_searches": 100,
 "queries_from": "stored_rows", "field": "v1", "k": 10}
```
- `field` is the vector field. Without it, the report takes the default field. `samples` is 1 to 10,000, and 100 if you leave it out.
- `range` holds the true recall with a probability of 95%. `lowest_5_percent` is the recall that 95% of the queries reach.
- `time_limit_ms` is at least 1, and 30,000 if you leave it out. When the time is over, the report ends: `stopped_early` is true, and `sample_size` says how many queries it really compared.
- At most 2 reports run at once. The next one gets `resource_exhausted`.
- `enough_data` is false below 100 queries. Without any query, `recall`, `range` and `lowest_5_percent` are null.
- If `graph_searches` is 0, no search used a graph, so the recall of 1 says nothing about graphs.
- Give your own `queries` if you can (`queries_from` is then `request`). Stored rows are easier to find than real questions.

**Purge** with `"wait": true` answers when the purge is done.
- At most 4 such calls wait at once. The next one gets `resource_exhausted`, and its purge does not start. Start it without `wait` and ask `GET /v1/stats`.
- If the server stops during the wait, the answer is `outcome_unknown`. Start the purge again after the next open.

- `recovery` says what the last open found: requests replayed, bytes dropped, and the file and position.
- A dropped collection cannot be brought back. Its files leave the folder at the next flush, not after the purge age.
- A backup is a normal folder. Open it like any other. It still holds rows that are deleted but not purged.

**Command line:** `vecwell serve | check | salvage | export | import`
- `check` never writes, and nobody may have the folder open. It prints why the database does not open, then one line for each fault, then the notes, and after a fault the next step. The exit code is 1 if there is a fault. A line with `Note:` is no fault.
- `salvage` writes to a new folder only.
- `export` and `import` use JSON Lines: one JSON object on each line.
- The first line of an export is `{"collection": "docs", "schema": {...}}`, with the schema in the shape of `create`. Each other line is one row in the shape of `put`.
- `import <folder> <collection>` creates the collection from the first line. If the collection exists, its schema must be the same, else the import refuses. The order of the fields and the name in the line do not count.
- Without a schema line, the collection must exist.
- An import is not one atomic change. At the end, and after an error, it says how many rows are stored. You can start the same import again, because each row replaces itself.

## 8. Limits

| Item | Limit |
|---|---:|
| Request body | 64 MiB |
| Answer of `get` and `search` | 64 MiB |
| Answer of `list` | the page ends at 16 MiB |
| One string in a request | 24 MiB of JSON text |
| Rows in one request | 10,000 |
| Id | 1 to 512 bytes, valid UTF-8, no control characters |
| Vector fields in a collection | 16 |
| Numbers in a vector | 1 to 8,192 |
| Metadata of one row | 1 MiB, depth 16 |
| Text of one row | 4 MiB |
| `k` | 1 to 1,000 |
| `effort` | 10 to 4,096 |
| Ids in one `get` | 10,000 |
| Rows in one page of `list` | 1 to 10,000 |
| Filter | depth 16, 1,024 parts, 10,000 values in all |
| Collections | 1,000 |

The server also has limits for time and for the number of clients.

| Item | Limit |
|---|---:|
| Time for one request to arrive | 30 s in total |
| Silence inside a request, and between two requests on one connection | 5 s |
| Time to take one answer | 30 s |
| Requests in work at once | 128. The next one gets `resource_exhausted`. `health` and `stats` always answer |
| Headers of a request | 100, each with at most 8,192 bytes. More is `invalid_argument` |
| Address of a request | 8,192 bytes |
| Bodies in memory at once | 256 MiB. The next one gets `resource_exhausted` |
| Answers in memory at once | 512 MiB. An answer that needs more gets `resource_exhausted` |

Answers with rows or collections count from their first byte until the client has them. The others are small and always come: `health`, `stats`, errors, and the answers of writes. A write has happened when its answer is made, so no limit can refuse this answer.

A request must say its size in `Content-Length`. A chunked body is refused.
After a refusal, the server closes the connection. Before that, it reads and drops the rest of the body for at most 2 s, so that the client can read the refusal.

A value above a limit gives `too_large`. A value below the lowest one, or an `effort` outside of its range, gives `invalid_argument`.
Every node of a filter counts as one part, also `and`, `or` and `not`.

Python's `put_many` splits a large list into several requests. It is not one atomic change, and its documentation says so.

## 9. Local server safety

1. The server listens on `127.0.0.1` and `[::1]` only. v0.1 has no option for another address. If another program has the port on one of the two, the server does not start. Without this rule, that program would get the requests for `localhost`, and the key in them.
2. A request whose `Host` is not `127.0.0.1`, `localhost` or `[::1]` with our port is refused.
3. A request from a web page is refused. A browser names the page in `Origin` or in `Sec-Fetch-Site`. Only `Sec-Fetch-Site: none` passes, which means that the user typed the address.
4. With `--dashboard`, the page of the server itself passes too. Such a request has `Sec-Fetch-Site: same-origin`, and its `Origin` is `http://` and the exact text of `Host`. A read may leave out `Origin`, because browsers do.
5. A `POST` needs the content type `application/json`. A `DELETE` or `POST` can therefore not come from a plain web form.
6. No CORS header is ever sent.
7. If `VECWELL_API_KEY` is set, every call except `health` needs `Authorization: Bearer <key>`. The key has 16 to 4,096 printable ASCII letters and no space. With another key, the server does not start.

**Dashboard:** `vecwell serve <folder> --dashboard` shows one page at `GET /`. Without the option, this address is `not_found`.
- The page needs no key, because it holds no data. It asks the API, and there each call needs the key.
- The program holds the page. It reads no file for it.
- The header `Content-Security-Policy` allows only the script and the style of the page, by their hashes, and only calls to this server. No other page can show it in a frame.

**Limit:** without a key, every program and account on this machine can call the server.
