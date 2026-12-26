# Benchmarks and crash runs

We compare vecwell with Qdrant, Chroma and LanceDB on one machine. We publish every result, also the ones that make
vecwell look bad (`docs/DECISIONS.md`, D25). One exception for now: of the crash runs, only those of vecwell and Qdrant are here. If a setting is unfair to a product, please tell us: each setting names its
source in `bench/compare/products/`.

| Folder | Content |
|---|---|
| `baseline/`, `index/` | Small programs from the design phase |
| `compare/` | Speed, recall, memory and ranking quality of the products |
| `crash/` | `kill -9` at random times, and a check of every confirmed row |
| `results/<date>/` | Raw output, versions, commands and tables. If it is not there, nobody has measured it |

## Repeat it (macOS on ARM64)

```sh
W=<an empty folder for downloads, databases and programs>
uv venv --python 3.12 $W/venv && VIRTUAL_ENV=$W/venv uv pip install -r bench/requirements.txt
cmake --preset release -DBUILD_TESTING=OFF && cmake --build build/release
cc  -dynamiclib -O2 bench/compare/sync_probe.c -o $W/sync_probe.dylib
c++ -std=c++17 -O3 -I<hnswlib 0.8.0> bench/compare/hnswlib_search.cpp -o $W/hnswlib_search
export QDRANT_BINARY=<the program from the release page of Qdrant 1.21.0>
$W/venv/bin/python -I bench/compare/prepare_data.py glove --source <glove.6B.50d.txt> --out $W/data/glove
$W/venv/bin/python -I bench/compare/prepare_data.py scifact --downloads $W/downloads --out $W/data/scifact
$W/venv/bin/python -I bench/compare/prepare_data.py nfcorpus --downloads $W/downloads --out $W/data/nfcorpus

$W/venv/bin/python -m bench.compare.run --data $W/data --work $W/work --out bench/results/<date> \
    --hnswlib $W/hnswlib_search --probe $W/sync_probe.dylib
$W/venv/bin/python -m bench.compare.report bench/results/<date>
$W/venv/bin/python -m bench.compare.ranks --data $W/data --work $W/work --out bench/results/<date>/ranks.jsonl
$W/venv/bin/python -m bench.crash.run --product <vecwell|qdrant|chroma> --kills 200 --work $W/crash --out <file.jsonl>
$W/venv/bin/python -m bench.crash.report <file.jsonl>... > bench/results/<date>/crash.md
```

- Close all other programs. Before each measurement, `run.py` waits until they use less than 15% of the processor. It
  stops if they do not. If they used more than 15% *during* a measurement, it counts as failed, and the same command
  repeats it. The rule never looks at the result. It does not apply to `safety`, which only counts calls. `--trial`
  skips both rules, and such numbers cannot go into `bench/results`.
- `raw.jsonl` is never edited. If a value in it turns out to be wrong, `corrections.json` beside it names the right one and
  the reason, and the report lists it.
- After a stop, start the same command again. It goes on where it ended and repeats what failed. The report lists each
  failure, also a repaired one.
- The run has stages: `main` (load and search: vecwell, Qdrant, hnswlib), `filter`, `write`, `others` (Chroma, LanceDB),
  `hybrid`, `safety`. The most important one comes first, and each stage gives complete tables without the later ones.
  `--stages main` runs one of them.
- For a quick look: `prepare_data.py ... --rows 5000`, then `run --trial --glove <name> --rounds 1 --seconds 0.1`.
- The tests of the judges: `$W/venv/bin/python -m unittest bench/tests/test_*.py`.
- All servers listen on 127.0.0.1, and telemetry is off. Only `prepare_data.py` uses the network, for two downloads.

## What each number means

- **Load:** new rows until every row is searchable and as safe as the setting promises, and until all index work is done.
  "Processor time" is the work on all cores, so it does not depend on the number of threads.
- **Search:** queries per second at the **same recall@10**. Recall is the share of the true best 10 rows, from an exact
  comparison with all rows in 64-bit numbers. Between two measured settings we interpolate. Outside of them we write
  "not reached", or the better recall of the fastest setting. Searches with a filter, and right after a load, use only 4
  settings, so their interpolation is coarser.
- **1 and 8 clients:** each client waits for its answer. For a server the clients are 8 processes, for a library 8 threads
  of one Python program. The clock runs from numbers in Python to row numbers in Python. Single-row writes use the same clients.
- **Empty request:** the cheapest call of each product. Compare a server with a library only with this number beside it.
- **Filter:** `n < limit` on a random whole number, with an index on `n`. It keeps 50%, 10%, 1% or 0.1% of the rows.
- **nDCG@10:** ranking quality on questions that people have judged. Only here, words and vectors work together.
- **Safety:** what "confirmed" means, and the sync calls that the system really got for 100 rows.
- **Default and tuned:** default changes nothing. Tuned follows the documents of each product, with 4 threads for index
  builds and 8 for searches. vecwell has no option for threads: it always builds with 4.
- **hnswlib-neon:** a graph in memory without a database. It is the lower line for the time of a graph search.

## The data

| Data | Rows | License |
|---|---|---|
| GloVe 6B, 50 numbers. 1,000 random words are the queries and are not stored | 399,001 | PDDL 1.0 |
| BEIR SciFact, title and text, 300 judged questions | 5,183 | Claims CC BY 4.0, abstracts ODC-By 1.0. The BEIR page says CC BY-SA 4.0 |
| BEIR NFCorpus, only for `ranks.py` | 3,633 | "Free to use for academic purposes" |
| Vectors of both from all-MiniLM-L6-v2, 384 numbers, run here with ONNX | | Model: Apache-2.0 |

None of it is in this repository. FiQA was the other candidate. We took SciFact, because its authors publish its license.

## What this does not show

- **Other machines.** It is one Mac. Qdrant is mostly used on Linux, where its disk access and its distance code differ.
- **Equal safety.** On macOS, vecwell uses `F_FULLFSYNC` for each write, which empties the cache of the drive. Qdrant uses
  `msync` and Chroma `fsync`, which do not. So single writes are slower in vecwell here, but the promise is stronger.
- **Large data.** All data fits in memory. Qdrant and LanceDB can work with more data than memory, vecwell cannot.
- **The layout of the files.** vecwell scans segments below 100,000 rows, and their size depends on the order in which the
  requests arrive. In the first run, 10,000 more scanned rows cost about 35 microseconds for each query.
- **Long vectors in the speed test.** GloVe has 50 numbers. With 768 or more, the cost of one comparison dominates.
- **Correlated filters.** Our filter is random, which is the easy case. A tenant whose rows lie close together is harder.
- **Changing data.** Searches run alone. We do not measure them while rows are written or deleted.
- **The same minute for all.** Chroma and LanceDB run after the others. The first product runs again after the first stage
  and at the end, and the report shows the difference.
- **Other clients.** The clients are Python, and the times of a server include their JSON work. A faster language would
  show more of the difference between the servers.
- **A power cut.** The crash runs kill the process, and the system still writes its cache. They say nothing about a crash
  of the machine, for any product.

## If a crash run finds a fault

1. The folder of that run stays in `--work`. **Copy it only with `cp -c`.** In our trial, a damaged index claimed
   404 GB and used 16 MB. A normal copy writes the holes out and fills the disk.
2. First look for the mistake in our client, twice. Open the folder with the product's own client too. Then run the
   same seed with `--gentle`: Ctrl-C instead of `kill -9`. A fault that comes there too does not come from the crash.
3. Write what was seen, how often, with which setting and version. Never write "X loses data".
