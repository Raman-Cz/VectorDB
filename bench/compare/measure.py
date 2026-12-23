"""One measurement of one product, in a fresh process. run.py calls it. The answer is one JSON file.

  python -m bench.compare.measure <load|search|filter|write|safety|hybrid> --product qdrant --variant default \
      --data <folder of the data set> --folder <database> --out <file.json> [--seconds 3]

load    empty folder -> all rows stored, safe, searchable and indexed
search  opens a loaded folder, then: time to open, memory, search curves
filter  opens a loaded folder, then: search curves with a filter
write   opens a loaded folder and writes single rows
safety  counts the sync calls of 100 such writes, with sync_probe.c. No time is measured
hybrid  loads the texts and searches them by words, by vector and by both
"""
import argparse
import json
import math
import multiprocessing
import os
import pathlib
import shutil
import statistics
import threading
import time
from collections.abc import Callable

import numpy as np

from bench.common import machine
from bench.common.dataset import K, DataSet
from bench.common.scores import ndcg
from bench.compare.products import PRODUCTS
from bench.compare.products.base import Batch, Product

SLOWEST_POINT_SECONDS = 20.0  # a slow setting is stopped after this time, even if it did not ask all queries
SOME_EFFORTS = 4  # searches with a filter, and right after a load, use this many of the efforts, to save time


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("part", choices=["load", "search", "filter", "write", "safety", "hybrid"])
    parser.add_argument("--product", choices=PRODUCTS, required=True)
    parser.add_argument("--variant", choices=["default", "tuned"], default="default")
    parser.add_argument("--data", type=pathlib.Path, required=True)
    parser.add_argument("--folder", type=pathlib.Path, required=True)
    parser.add_argument("--out", type=pathlib.Path, required=True)
    parser.add_argument("--seconds", type=float, default=3.0, help="shortest time for one point of a curve")
    options = parser.parse_args()
    data = DataSet(options.data)
    product = PRODUCTS[options.product](options.folder, options.variant)
    parts = {"load": measure_load, "search": measure_search, "filter": measure_filters, "write": measure_writes,
             "safety": count_syncs, "hybrid": measure_hybrid}
    result = {"part": options.part, "product": options.product, "variant": options.variant, "data": options.data.name,
              "rows": len(data.rows), "dim": data.dim, "settings_from": product.settings.source}
    result.update(parts[options.part](product, data, options.seconds))
    options.out.write_text(json.dumps(result, indent=1, default=str), encoding="utf-8")


# ---- load ----------------------------------------------------------------------------------------


def measure_load(product: Product, data: DataSet, seconds: float) -> dict:
    for old in (product.folder, pathlib.Path(f"{product.folder}.snapshots")):
        shutil.rmtree(old, ignore_errors=True)
    product.open()
    try:
        product.create(data.dim, with_texts=False)
        result = load(product, data)
        result["memory_after_load"] = machine.memory(product.pid())
        result["rows_without_index"] = product.rows_without_index()
        # The state that a user has right after a load. The searches of `search` come after a new open.
        result["search_after_load"] = [search_point(product, data, 1, effort, None, seconds) for effort in some_efforts(product)]
        result["described"] = product.describe()
    finally:
        product.close()
    result["disk"] = machine.folder_bytes(product.folder)
    return result


def load(product: Product, data: DataSet) -> dict:
    """The times are seconds since the first row was sent."""
    batches = make_batches(product, data)  # before the clock: cutting lists is the work of the client
    connect = product.connector()
    processor_before = machine.processor_seconds(product.pid())
    start = time.monotonic()
    run_in_threads([lambda part=part: put_all(connect(), part) for part in deal(batches, product.settings.load_clients)])
    confirmed = time.monotonic() - start
    wait_until_found(product, data, len(data.rows) - 1)
    searchable = time.monotonic() - start
    product.make_safe()
    safe = time.monotonic() - start
    product.build_indexes()
    settled = machine.wait_until_settled(product.pid(), product.is_settled) - start
    return {
        "confirmed_s": confirmed, "searchable_s": searchable, "safe_s": safe, "settled_s": settled,
        "processor_s": machine.processor_seconds(product.pid()) - processor_before,
        "rows_in_request": product.settings.batch_rows, "load_clients": product.settings.load_clients,
    }


def make_batches(product: Product, data: DataSet) -> list[Batch]:
    size = product.settings.batch_rows
    batches = []
    for start in range(0, len(data.rows), size):
        end = min(start + size, len(data.rows))
        texts = data.texts[start:end] if data.texts else None
        batches.append(Batch(list(range(start, end)), np.array(data.rows[start:end]), data.n[start:end].tolist(), texts))
    return batches


def put_all(connection, batches: list[Batch]) -> None:
    for batch in batches:
        connection.put(batch)


def deal(things: list, hands: int) -> list[list]:
    return [things[i::hands] for i in range(hands)]


def run_in_threads(jobs: list[Callable[[], None]]) -> None:
    """Runs all jobs at once. The first error of a job is raised here."""
    errors: list[BaseException] = []

    def guarded(job: Callable[[], None]) -> None:
        try:
            job()
        except BaseException as error:  # noqa: BLE001: it is raised below, on the main thread
            errors.append(error)

    threads = [threading.Thread(target=guarded, args=(job,)) for job in jobs]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()
    if errors:
        raise errors[0]


def wait_until_found(product: Product, data: DataSet, row: int, timeout: float = 3600.0) -> None:
    """Some products confirm rows before a search can see them."""
    connection = product.connector()()
    end = time.monotonic() + timeout
    while row not in connection.search(np.array(data.rows[row]), K, product.settings.efforts[-1], None):
        if time.monotonic() > end:
            raise RuntimeError(f"row {row} was confirmed, but no search has found it for {timeout} s")
        time.sleep(0.05)


# ---- search --------------------------------------------------------------------------------------


def measure_search(product: Product, data: DataSet, seconds: float) -> dict:
    # A library lives in this process, so its memory is what comes on top of this. A server starts at zero.
    before = machine.memory(os.getpid()) if product.in_process else {"rss": 0, "footprint": 0}
    start = time.monotonic()
    product.open()
    try:
        connection = product.connector()()
        middle = middle_effort(product)
        first = connection.search(data.queries[0], K, middle, None)
        opened = time.monotonic() - start
        for query in data.queries:  # brings all data into memory before the memory is read
            connection.search(query, K, middle, None)
        machine.wait_until_settled(product.pid(), product.is_settled)
        result = {"open_s": opened, "memory": machine.memory(product.pid()), "memory_before_open": before}
        result["first_recall"] = data.recalls({0: first}, None)[0]  # needs much memory, so it comes after
        product.prepare_search(data.queries)
        result["empty_request"] = [point(product, data, clients, "empty", {}, None, seconds) for clients in (1, 8)]
        result["search"] = [
            search_point(product, data, clients, effort, None, seconds)
            for effort in product.settings.efforts
            for clients in (1, 8)
        ]
        result["described"] = product.describe()
    finally:
        product.close()
    return result


def measure_filters(product: Product, data: DataSet, seconds: float) -> dict:
    product.open()
    try:
        connection = product.connector()()
        for query in data.queries:
            connection.search(query, K, middle_effort(product), None)
        machine.wait_until_settled(product.pid(), product.is_settled)
        product.prepare_search(data.queries)
        return {"filtered": [
            {"filter": name, **search_point(product, data, 1, effort, limit, seconds)}
            for effort in some_efforts(product)
            for name, limit in data.filters().items()
            if limit is not None
        ]}
    finally:
        product.close()


def middle_effort(product: Product) -> dict:
    return product.settings.efforts[len(product.settings.efforts) // 2]


def some_efforts(product: Product) -> list[dict]:
    return product.settings.efforts[:: math.ceil(len(product.settings.efforts) / SOME_EFFORTS)]


def search_point(product: Product, data: DataSet, clients: int, effort: dict, limit: int | None, seconds: float) -> dict:
    product.set_effort(effort)
    return point(product, data, clients, "search", effort, limit, seconds)


def point(product: Product, data: DataSet, clients: int, kind: str, effort: dict, limit: int | None, seconds: float) -> dict:
    """One point of a curve: `clients` ask at the same time, each one waits for its answer."""
    arguments = [(product.connector(), data.queries, client, clients, kind, effort, limit, seconds) for client in range(clients)]
    processor_before = machine.processor_seconds(product.pid())
    answers = run_clients(product, ask, arguments)
    processor = machine.processor_seconds(product.pid()) - processor_before
    asked = sum(answer["asked"] for answer in answers)
    times = sorted(t for answer in answers for t in answer["times"])
    result = {
        "clients": clients, "effort": effort, "asked": asked, "rate": sum(answer["asked"] / answer["seconds"] for answer in answers),
        "p50_ms": times[len(times) // 2] * 1e3, "p99_ms": times[int(len(times) * 0.99)] * 1e3,
        # Work on all cores together. It shows if a product is fast because it uses more threads for one query.
        # For a library it includes the work of the Python clients, for a server it does not.
        "processor_us_per_query": processor / sum(answer["asked"] + answer["warm_up"] for answer in answers) * 1e6,
    }
    if kind == "search":
        found = {query: rows for answer in answers for query, rows in answer["found"].items()}
        recalls = data.recalls(found, limit)
        result.update(recall=statistics.fmean(recalls), lowest_recall=min(recalls), judged_queries=len(recalls))
    return result


def run_clients(product: Product, work: Callable[..., dict], arguments: list[tuple]) -> list[dict]:
    """Runs `work(barrier, *arguments)` once for each client, all at the same time. The clients of a server
    are processes: in one Python process they would wait for each other. A library allows only threads."""
    clients = len(arguments)
    if not product.in_process:
        context = multiprocessing.get_context("spawn")
        with context.Pool(clients, initializer=keep_barrier, initargs=(context.Barrier(clients),)) as pool:
            return pool.starmap(work_with_barrier, [(work, a) for a in arguments], chunksize=1)
    answers: list[dict] = [{}] * clients
    barrier = threading.Barrier(clients)

    def job(client: int) -> None:
        answers[client] = work(barrier, *arguments[client])

    run_in_threads([lambda client=client: job(client) for client in range(clients)])
    return answers


def keep_barrier(barrier) -> None:
    """A new process gets the barrier when it starts. Python cannot send it later."""
    global process_barrier
    process_barrier = barrier


def work_with_barrier(work: Callable[..., dict], arguments: tuple) -> dict:
    return work(process_barrier, *arguments)


def ask(barrier, connect, queries, client: int, clients: int, kind: str, effort: dict, limit: int | None, seconds: float) -> dict:
    """The work of one client. It asks its share of the queries at least once, and at least for `seconds`."""
    connection = connect()

    def one(query: int):
        return connection.empty() if kind == "empty" else connection.search(queries[query], K, effort, limit)

    mine = range(client, len(queries), clients)
    warm_up = mine[: max(1, 200 // clients)]
    for query in warm_up:
        one(query)
    barrier.wait()
    found, times = {}, []
    start = time.perf_counter()
    while True:
        query = mine[len(times) % len(mine)]
        before = time.perf_counter()
        rows = one(query)
        now = time.perf_counter()
        times.append(now - before)
        found.setdefault(query, rows)
        if (now - start >= seconds and len(times) >= len(mine)) or now - start >= max(seconds, SLOWEST_POINT_SECONDS):
            return {"asked": len(times), "seconds": now - start, "times": times, "found": found, "warm_up": len(warm_up)}


# ---- single rows ---------------------------------------------------------------------------------


def measure_writes(product: Product, data: DataSet, seconds: float) -> dict:
    """New rows, one in each request, into the full database. The next row waits for the confirmation."""
    product.open()
    try:
        results = []
        next_number = len(data.rows)
        for safety, meaning in product.safety_levels.items():
            for clients in (1, 8):
                results.append({"safety": safety, "meaning": meaning, **write_rows(product, data, clients, safety, seconds, next_number)})
                next_number += 10_000_000  # each run gets its own range of ids
    finally:
        product.close()
    return {"writes": results}


def write_rows(product: Product, data: DataSet, clients: int, safety: str, seconds: float, first_number: int) -> dict:
    arguments = [(product.connector(), data.queries, client, clients, safety, seconds, first_number) for client in range(clients)]
    answers = run_clients(product, write_as_one_client, arguments)
    times = sorted(t for answer in answers for t in answer["times"])
    return {"clients": clients, "rows": len(times), "rate": sum(len(answer["times"]) / answer["seconds"] for answer in answers),
            "p50_ms": times[len(times) // 2] * 1e3, "p99_ms": times[int(len(times) * 0.99)] * 1e3}


def write_as_one_client(barrier, connect, queries, client: int, clients: int, safety: str, seconds: float, first_number: int) -> dict:
    connection = connect()
    times: list[float] = []
    barrier.wait()
    start = time.perf_counter()
    while (before := time.perf_counter()) < start + seconds:
        number = first_number + client + len(times) * clients
        row = number % len(queries)
        connection.put(Batch([number], queries[row : row + 1], [number % 1000]), safety)
        times.append(time.perf_counter() - before)
    return {"times": times, "seconds": time.perf_counter() - start}


def count_syncs(product: Product, data: DataSet, _seconds: float) -> dict:
    """What a confirmed row really means: which sync calls the system got for 100 rows, one after the other."""
    calls = pathlib.Path(os.environ["SYNC_PROBE_OUT"])
    shutil.rmtree(product.folder, ignore_errors=True)
    product.open()
    try:
        product.create(data.dim, with_texts=False)
        connection = product.connector()()
        connection.put(Batch([0], data.queries[:1], [0]))  # the first write also creates files
        time.sleep(1.0)
        counted = {}
        for i, (safety, meaning) in enumerate(product.safety_levels.items()):
            before = len(calls.read_text().splitlines()) if calls.exists() else 0
            for number in range(100 * i + 1, 100 * i + 101):
                connection.put(Batch([number], data.queries[number : number + 1], [number]), safety)
            new = calls.read_text().splitlines()[before:] if calls.exists() else []
            counted[safety] = {"meaning": meaning, "writes": 100, "sync_calls": {name: new.count(name) for name in sorted(set(new))}}
        return {"safety": counted, "described": product.describe()}
    finally:
        product.close()


# ---- words and vectors ---------------------------------------------------------------------------


def measure_hybrid(product: Product, data: DataSet, _seconds: float) -> dict:
    shutil.rmtree(product.folder, ignore_errors=True)
    product.open()
    try:
        product.create(data.dim, with_texts=True)
        load(product, data)
        connection = product.connector()()
        effort = product.settings.efforts[-1]  # the quality of the ranking is measured here, not the graph
        searches = {
            "words": lambda q: connection.search_words(data.query_texts[q], K),
            "vector": lambda q: connection.search(data.queries[q], K, effort, None),
            "both": lambda q: connection.search_both(data.queries[q], data.query_texts[q], K),
        }
        product.set_effort(effort)
        connection = product.connector()()
        return {"hybrid": {name: judge(search, data) for name, search in searches.items()}, "described": product.describe()}
    finally:
        product.close()


def judge(search: Callable[[int], list[int] | None], data: DataSet) -> dict | None:
    if search(0) is None:
        return None
    qualities, times = [], []
    for query, judgements in enumerate(data.judgements):
        before = time.perf_counter()
        found = search(query)
        times.append(time.perf_counter() - before)
        qualities.append(ndcg([str(row) for row in found], judgements, K))
    return {"ndcg@10": statistics.fmean(qualities), "p50_ms": statistics.median(times) * 1e3, "queries": len(qualities)}


if __name__ == "__main__":
    main()
