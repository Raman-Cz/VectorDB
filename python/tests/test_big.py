"""100,000 rows with 384 numbers: nothing is lost, and the time and the memory stay sane."""
import random
import time

import vecwell
from conftest import run_program

ROWS = 100_000


def test_100_000_rows(folder):
    code, output, errors = run_program(
        """
        import random, resource, sys, time
        import vecwell

        def peak():
            used = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss
            return used / (1e6 if sys.platform == "darwin" else 1e3)

        numbers = random.Random(1)
        vectors = [[numbers.gauss(0, 1) for _ in range(384)] for _ in range(1000)]
        rows = ({"id": f"{i:06}", "vector": vectors[i % 1000], "text": f"row {i} topic{i % 97}", "metadata": {"i": i}} for i in range(100_000))
        with vecwell.open(sys.argv[1]) as db:
            docs = db.create_collection("docs", dim=384, text="body", fields={"i": "int"})
            before, start = peak(), time.perf_counter()
            result = docs.put_many(rows)
            print(result.inserted, time.perf_counter() - start, peak() - before)
        """,
        folder,
        seconds=300,
    )
    assert (code, errors) == (0, "")
    inserted, seconds, megabytes = map(float, output.split())
    print(f"put_many: {seconds:.2f} s, {megabytes:.0f} MB")
    assert inserted == ROWS
    # 154 MB of numbers. Much more would mean that put_many() collects all rows first. The limits are
    # loose, because other programs run on this machine too. Measured: 1.2 to 1.7 s, 530 MB.
    assert seconds < 60
    assert megabytes < 900
    with vecwell.open(folder) as db:
        docs = db.collection("docs")
        assert docs.count() == ROWS
        assert [row.metadata["i"] for row in docs.list_all(include="metadata")] == list(range(ROWS))
        i = random.Random(2).randrange(ROWS)
        start = time.perf_counter()
        hits = docs.search(vector=docs.get(f"{i:06}").vector, filter={"eq": ["i", i]})
        assert time.perf_counter() - start < 5
        assert [hit.id for hit in hits] == [f"{i:06}"] and hits[0].score > 0.999
