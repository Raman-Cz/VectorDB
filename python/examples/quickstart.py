"""The first five minutes with vecwell. Run it: python quickstart.py

It needs no model and no network. Real programs get their vectors from an embedding model. Here,
each vector has three made-up numbers: how much a text is about disks, networks and coffee.
"""
import tempfile

import vecwell

ROWS = [
    {"id": "a", "vector": [0.9, 0.1, 0.0], "text": "The disk is full, error E1234", "metadata": {"team": "ops", "year": 2025}},
    {"id": "b", "vector": [0.8, 0.3, 0.0], "text": "A slow drive makes backups late", "metadata": {"team": "ops", "year": 2026}},
    {"id": "c", "vector": [0.1, 0.9, 0.0], "text": "The network drops packets", "metadata": {"team": "ops", "year": 2026}},
    {"id": "d", "vector": [0.0, 0.0, 1.0], "text": "The coffee machine is broken again", "metadata": {"team": "office", "year": 2026}},
]


def show(title: str, hits: vecwell.Hits) -> None:
    print(f"\n{title}")
    for hit in hits:
        print(f"  {hit.score:7.4f}  {hit.id}  {hit.text}")
    print(f"  {hits.returned} of {hits.expected} expected, exact: {hits.exact}")


def main() -> None:
    folder = tempfile.mkdtemp(prefix="vecwell-quickstart-")  # your program takes its own folder, for example "./data"

    # 1. Open a folder, create a collection, put rows into it.
    with vecwell.open(folder) as db:
        docs = db.create_collection("docs", dim=3, text="body", fields={"team": "string", "year": "int"})
        print(docs.put(ROWS))

    # 2. Open it again. The rows are there.
    with vecwell.open(folder) as db:
        docs = db.collection("docs")
        storage_problem = [1.0, 0.1, 0.0]
        show("Near in meaning (vector):", docs.search(vector=storage_problem, k=2))
        show("The same words (text):", docs.search(text="error E1234"))
        show("Both together (hybrid):", docs.search(vector=storage_problem, text="error E1234", k=3))
        recent = {"gte": ["year", 2026]}
        show("Only from 2026 on (filter):", docs.search(vector=storage_problem, filter=recent, k=2))

        # 3. A typing mistake in a filter does not stay silent: Python shows a SearchWarning.
        hits = docs.search(text="disk", filter={"ne": ["taem", "ops"]})
        print(f"\nUnknown fields in the filter: {hits.unknown_fields}")

        # 4. Delete by filter. The answer is the true number of deleted rows.
        print(f"\n{docs.delete(filter={'eq': ['team', 'office']})}")
        print(f"Rows left: {docs.count()}")
    print(f"\nThe database is in {folder}")


if __name__ == "__main__":
    main()
