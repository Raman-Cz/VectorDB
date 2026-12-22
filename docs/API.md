# vecwell API contract (v0.1)

Written on 2026-12-22, before the code. The HTTP server, the C interface, the Python package and the tests all follow this file.
If the code and this file disagree, one of them has a bug.

## 1. Rules for every call

- Bodies are JSON in UTF-8. The path prefix is `/v1`.
- **Verbs:** `put` (add or replace a row), `set` (change parts of a row), `get`, `list`, `delete`, `search`.
- Unknown keys in a body are refused. A typo must not be ignored.
- Numbers must be finite. NaN and infinity are refused.
- The C call is `vecwell_call(db, "rows/put", json)`. The body adds `"collection": "docs"`. The HTTP path carries the name instead.

**Error answer**
```json
{"error": {"code": "invalid_argument", "message": "vector 'v1' has 383 numbers, expected 384", "row": 2}}
```

| Code | HTTP | Meaning |
|---|---:|---|
| `invalid_argument` | 400 | The request breaks a rule. Nothing changed |
| `unauthorized` | 401 | A key is set and the request has none, or a wrong one |
| `forbidden` | 403 | Wrong `Host` or foreign `Origin` |
| `not_found` | 404 | No such collection or field |
| `already_exists` | 409 | The name is taken |
| `too_large` | 413 | A limit in section 8 was passed |
| `unsupported_media_type` | 415 | The body is not `application/json` |
| `resource_exhausted` | 429 | Memory or disk budget is full. Nothing changed. Try later |
| `outcome_unknown` | 500 | The write may or may not exist after a reopen |
| `io_error` | 500 | The operating system reported an error. Nothing changed |
| `read_only` | 503 | A write or sync of the disk failed earlier. Reads still work. Reopen the database |
| `damaged` | 500 | Stored data failed a check |
| `locked` | none | Another process owns the folder, or this process opened it with another path. Library only |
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
Answer: `{"name": "docs", "seq": 1}`

- A name has 1 to 64 characters: letters, digits, `_`, `-`.
- `metric`: `cosine`, `dot` or `l2`. `model` is optional text that we store and return.
- `default_vector` may be left out when there is one vector field.
- `fields` lists metadata that gets an index. Types: `string`, `int`, `float`, `bool`. Other metadata is stored and can be filtered, but more slowly.
- A declared field refuses a value of another type. This stops `7` and `"7"` from mixing.

**List, show, drop:** `GET /v1/collections`, `GET /v1/collections/docs`, `DELETE /v1/collections/docs`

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
Answer: `{"seq": 912, "epoch": 3, "durability": "disk", "inserted": 1, "replaced": 0}`

- **Short forms:** `"vector": [...]` means the default vector field. `"text": "hello"` is allowed when the collection has one text field.
- One request is applied completely or not at all.
- If an id appears twice in one request, the last one wins.
- `put` replaces the whole row. Parts that are not named are removed.
- `durability`: `disk` (default) or `os`. `disk` survives a power cut. `os` survives a killed process, except after a failed sync of the disk.
- Creating, changing and dropping a collection always reaches `disk`.
- `epoch` goes up at each open of the database, by a step of any size. After a power cut, a lost `os` write can leave its `seq` to a new write. So only `epoch` and `seq` together are unique. Every write answer has both.
- A write that changes nothing gets no `seq` of its own: it answers with the current one. With `disk`, everything up to this `seq` is on the disk before the answer, also earlier `os` writes.
- For `cosine`, the row keeps the unit vector, and `get` returns this one.

**Set:** `POST .../rows/set`. The body looks like `put`. Named parts change, and other parts stay.
- In `metadata`, each named key changes. The value `null` removes the key. To store a null, use `put`.
- If an id appears twice in one request, the last one wins, and the first one has no effect.
- `"vectors": {"v1": null}` removes that vector.
- Answer: `{"seq": 913, "durability": "disk", "changed": 1, "missing": ["zz"]}`. A missing row is not created.

**Delete:** `POST .../rows/delete`
```json
{"ids": ["a", "b"]}
{"filter": {"eq": ["tenant", "t1"]}, "dry_run": true}
```
- Answer: `{"seq": 914, "durability": "disk", "deleted": 2}`. A dry run answers `{"matching": 37}` and changes nothing.
- `deleted` is the true number of rows that existed.
- A filter for a delete may use declared fields only: another name gives `not_found`. An empty filter is refused.

## 4. Reading rows

**Get:** `POST .../rows/get` with `{"ids": ["a", "zz"], "include": ["vectors", "text", "metadata"]}`
Answer: `{"rows": [{"id": "a", "...": "..."}], "missing": ["zz"], "seq": 914}`

**List:** `POST .../rows/list`
```json
{"filter": {"eq": ["tenant", "t1"]}, "missing_vector": "v2", "limit": 100, "after": "a", "include": ["text"]}
```
Answer: `{"rows": [], "next": "k", "total": 1200, "seq": 914}`

- Rows come in id order (by bytes). `after` is the last id of the page before. `next` is null if no more row matches.
- `get` gives one answer for each id of the request, also if an id is repeated. An id that no row can have is an error.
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
{"results": [{"id": "a", "score": 0.0325, "vector_score": 0.91, "text_score": 7.2, "metadata": {"tenant": "t1"}}],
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
- **Hybrid:** each list gives its best `max(100, 4 × k)` rows. A row scores `1 / (60 + rank)` in each list, and the two are added.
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
| `GET /v1/stats` | | `state` (`ready` or `read_only`), `seq`, `durable_seq`, `purged_seq`, `recovery`, memory, and rows, deleted rows, segments and graphs for each collection |
| `GET /v1/health` | | `{"state": "ready"}` |
| `POST /v1/collections/docs/quality` | `{"samples": 100, "k": 10}` or `{"queries": [[0.1, 0.2]], "k": 10}` | recall of the graph against an exact scan, a 95% range and the sample size. Give your own queries if you can: samples are stored rows, and these are easier to find |
| `POST /v1/admin/flush` | `{}` | `{"seq": 914}` |
| `POST /v1/admin/merge` | `{}` | starts merges and answers at once |
| `POST /v1/admin/purge` | `{"wait": false}` | `{"target_seq": 914}`. Done when `purged_seq >= target_seq` |
| `POST /v1/admin/check` | `{}` | reads and checks every live file. Never writes |
| `POST /v1/admin/backup` | `{"name": "2026-12-22"}` | writes below the folder given by `--backup-dir`. Refused without that option |

- `recovery` says what the last open found: requests replayed, bytes dropped, and the file and position.
- A dropped collection cannot be brought back. Its files leave the folder at the next flush, not after the purge age.
- A backup is a normal folder. Open it like any other. It still holds rows that are deleted but not purged.

**Command line:** `vecwell serve | check | salvage | export | import`
- `check` never writes. `salvage` writes to a new folder only.
- `export` and `import` use JSON Lines: one JSON object on each line, in the shape of a `put` row.

## 8. Limits

| Item | Limit |
|---|---:|
| Request body | 64 MiB |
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

A value above a limit gives `too_large`. A value below the lowest one, or an `effort` outside of its range, gives `invalid_argument`.
Every node of a filter counts as one part, also `and`, `or` and `not`.

Python's `put_many` splits a large list into several requests. It is not one atomic change, and its documentation says so.

## 9. Local server safety

1. The server listens on `127.0.0.1` only. v0.1 has no option for another address.
2. A request whose `Host` is not `127.0.0.1`, `localhost` or `[::1]` with our port is refused.
3. A request with an `Origin` header that is not our own address is refused.
4. A request with `Sec-Fetch-Site: cross-site` or `same-site` is refused.
5. A `POST` needs the content type `application/json`. A `DELETE` or `POST` can therefore not come from a plain web form.
6. No CORS header is ever sent.
7. If `VECWELL_API_KEY` is set, every call except `health` needs `Authorization: Bearer <key>`.

**Limit:** without a key, every program and account on this machine can call the server.
