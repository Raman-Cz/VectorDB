# vecwell: a vector database for one machine, in one folder

**One local store for text and vectors. Keyword and vector search together. Deleted means gone. It tells you when an answer is incomplete.**

Version 0.1 alpha. The source is public, but there is no release and no package yet. The name is a working name.

A *vector* is a list of numbers that an AI model makes from a text or a picture. Things with a similar meaning get similar vectors.
A vector database keeps these lists and finds the nearest ones to a question. vecwell also keeps the text and finds words in it.

It is a C++ library with a Python package, a C interface, an HTTP server and a command line. All of them use the same folder on your disk.

## Is it for you?

vecwell is a project for learning and testing. **If you need your data tomorrow, take one of these today:**

| Take | If |
|---|---|
| [sqlite-vec](https://github.com/asg017/sqlite-vec) | your app has SQLite. It compares every vector, so it misses none, but a search takes longer with each new row. We know no fixed limit: another project tested its own scan in SQLite with [735,000 rows](docs/research/09-direction-demand.md). Measure it with your data. SQLite brings transactions and its own keyword search |
| [pgvector](https://github.com/pgvector/pgvector) | you run Postgres. Your vectors live beside your other data, with joins, backups, replicas and user accounts |
| [Qdrant](https://github.com/qdrant/qdrant) | you want a server for many clients or several machines. It is strong at searches with filters, and it has keyword and vector search |
| [LanceDB](https://github.com/lancedb/lancedb) | several processes must open the same data at the same time, or you want old versions of a table. It has keyword search too |

vecwell is worth a look if all of these are true:

- One program or one server owns the data, on one machine.
- You want words, vectors and filters in one search, without a second system.
- You must know when deleted data has left the files, or when a search did not see everything.
- You accept the state below.

What we know about the others is in [docs/research](docs/research), with sources, from December 2026. We read their code and issues. In our own tests we ran only Qdrant, Chroma and LanceDB, see [bench](bench).

## Quick start

You need a Mac with an Apple chip and the Command Line Tools of Xcode. You also need CMake 3.24 or later, Ninja, and Python 3.9 or later.
There is no package yet, so you build it first. Start in an empty folder, and set `REPO` to the folder of this README:

```sh
REPO=/path/to/this/repository
(cd "$REPO" && cmake --preset release -DBUILD_TESTING=OFF && cmake --build build/release)
export PATH="$REPO/build/release:$PATH"
export PYTHONPATH="$REPO/python" VECWELL_LIBRARY="$REPO/build/release/libvecwell.dylib"
```

**Python.** Save this as `first.py`. The vectors are made up. Real ones come from an embedding model.

```python
import vecwell

with vecwell.open("data") as db:
    docs = db.create_collection("docs", dim=3, text="body", fields={"year": "int"})
    docs.put([
        {"id": "a", "vector": [0.9, 0.1, 0.0], "text": "The disk is full, error E1234", "metadata": {"year": 2025}},
        {"id": "b", "vector": [0.8, 0.3, 0.0], "text": "A slow drive makes backups late", "metadata": {"year": 2026}},
        {"id": "c", "vector": [0.0, 0.1, 1.0], "text": "The coffee machine is broken", "metadata": {"year": 2026}},
    ])
    hits = docs.search(vector=[1.0, 0.2, 0.0], text="error E1234", k=2)
    for hit in hits:
        print(hit.id, hit.text)
    print(f"{hits.returned} of {hits.expected} rows, exact: {hits.exact}")
```

```sh
python3 first.py
```

```text
a The disk is full, error E1234
b A slow drive makes backups late
2 of 2 rows, exact: True
```

Row `b` has none of the words. The vector search found it.

**HTTP.** The server opens the same folder:

```sh
vecwell serve data &
sleep 1
curl -s -w '\n' http://127.0.0.1:7431/v1/collections/docs/search -H 'Content-Type: application/json' \
  -d '{"vector": [1.0, 0.2, 0.0], "k": 1, "filter": {"gte": ["year", 2026]}, "include": ["text"]}'
curl -s -w '\n' http://127.0.0.1:7431/v1/collections/docs/rows/delete -H 'Content-Type: application/json' \
  -d '{"ids": ["c"]}'
kill %1
```

```text
{"results":[{"id":"b","text":{"body":"A slow drive makes backups late"},"score":0.98700726,"vector_score":0.98700726}],"returned":1,"expected":1,"exact":true,"method":"scan","stopped_early":false,"rows_without_vector":0,"unknown_fields":[],"seq":2}
{"seq":3,"epoch":470661,"durability":"disk","deleted":1}
```

`epoch` is another number in each run. [docs/API.md](docs/API.md) explains every key.

## What works

- **Search:** by vector, by words, or both together, with filters on metadata. Every answer says how many rows it expected and if it is exact.
- **Writes:** one request is stored completely or not at all. With the default setting, the answer comes after the disk has confirmed the sync.
- **Deletes:** a deleted row leaves every answer at once. While the database is open, its bytes leave the files of the folder when the delete is 7 days old. `purge` does it now.
- **Large collections:** from 100,000 rows in one file, a graph finds near vectors without looking at all of them. `quality` measures how many rows it misses.
- **Care:** backup during work, `check`, `salvage` for a damaged folder, export and import as JSON Lines.
- **Change:** add or drop a vector field while the database runs, for example for a new embedding model.

## How fast is it?

We compared it with Qdrant 1.21.0, both as a server on the same Mac (M3 Pro, 11 cores, 18 GB).
The data: 399,001 word vectors with 50 numbers each. The table shows the median of three rounds, measured on 23 December 2026.
"Default" changes nothing. "Tuned" follows the documents of each product.

| | vecwell, default | Qdrant, default | vecwell, tuned | Qdrant, tuned |
|---|---|---|---|---|
| Searches per second, 1 client | 3,440 | **4,848** | 3,470 | **4,698** |
| Searches per second, 8 clients | **19,991** | 11,941 | **20,047** | 18,886 |
| The same with a filter that keeps 50% of the rows, 1 client | **2,789** | 1,217 | **2,770** | 2,127 |
| Load: rows per second until all are searchable and synced | 79,906 | **165,415** | **188,891** | 156,546 |
| Load: rows per second until the index is complete | 19,521 | **73,014** | 17,861 | **23,760** |
| Memory of the process, MiB (with pages of files) | 233 (235) | **102** (278) | 224 (226) | **118** (302) |
| Size of the folder, MiB | **166** | 239 | **167** | 277 |
| Single rows per second, synced before the answer | 420 | 4,601 | 414 | 4,840 |
| Single rows per second, written but not synced | **15,681** | 4,840 | **15,768** | 5,283 |

All searches are compared at the same recall of 0.95: they find 95% of the true ten nearest rows.

- **Qdrant is better** for one client, builds its index with less work, and needs less memory of its own.
- **vecwell is better** with this filter and with many clients. With tuned settings and 8 clients, the difference is only 6%.
- **"Synced" is not the same promise.** vecwell waits for each row until the drive has emptied its cache (`F_FULLFSYNC`). Qdrant did this 3 times for 100 rows.
  So these two numbers have no winner. vecwell syncs by default, and Qdrant does not. So with default settings, Qdrant confirms single rows 11 times as fast.
  Send many rows to vecwell in one request.
- **A part of our time is a plain scan.** About 20,000 of the rows lie in a file that is too small for a graph.

This is one Mac, with short vectors, a random filter and clients in Python. Qdrant is mostly used on Linux, and we did not measure there.
All numbers with their ranges: [report.md](bench/results/2026-12-23/report.md). The method and its limits: [bench](bench).

## What does not work yet

- One machine, and one process that owns the folder. No copies on other machines, no user accounts, no encryption of the files.
- All vectors stay in memory. The data cannot be larger than the memory.
- Tested on macOS with Apple chips only. Linux has build files, but nothing has run there. There is no Windows version and no Node package.
- The format of the files can change before version 1.0, and there is no promise to read old files.
- The server listens on this machine only, without TLS. Read [SECURITY.md](SECURITY.md) before you use it.

More limits: [docs/DESIGN.md](docs/DESIGN.md) section 15 and [docs/API.md](docs/API.md) section 8.

## How it is tested

- **A simulated disk** stops at each disk operation, loses what was not synced, and then the tests open the database again. We cannot test a real power cut.
- **A second, simple model** of the database gets the same random requests, and every answer must agree. Its author worked from the documents, not from the engine's code.
- **Planted bugs:** the engine holds more than 250 known mistakes that a test can switch on. For each one, a test must fail.
- **Fuzzing** changes files and requests at random and repairs the checksums. Checked builds look for memory errors and for races between threads.
- **A second reader** of the files, [tools/read_format.py](tools/read_format.py), follows [docs/FORMAT.md](docs/FORMAT.md). It must print the same rows as the engine, also after a kill in the middle of a write.

These tests found many faults, and they can miss others. [CONTRIBUTING.md](CONTRIBUTING.md) shows how to run them.

## Status

- **Alpha.** Nobody uses it in daily work. Keep another copy of your data.
- **AI agents wrote the code,** the tests and the documents. Other agents reviewed them.
- **Parts that the owner has reviewed:** none yet, see [docs/READING_GUIDE.md](docs/READING_GUIDE.md).

## Documents and license

[docs/README.md](docs/README.md) says which document answers which question. The license is [Apache-2.0](LICENSE). The licenses of other code are in [extern](extern).
