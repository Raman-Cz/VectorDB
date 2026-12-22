"""put_many() and set_many(): the split into requests, and what an error says about the stored rows."""
import pytest

import vecwell
from vecwell import _many, _requests


@pytest.fixture
def small(monkeypatch):
    """Requests with at most 10 rows, so that few rows are enough for a test."""
    monkeypatch.setattr(_requests, "MANY_ROWS", 10)


def _rows(count, **changes):
    rows = [{"id": f"{i:05}", "vector": [i, 1], "text": f"row {i}"} for i in range(count)]
    for i, row in changes.items():
        rows[int(i[1:])] = row
    return rows


def test_all_rows_arrive_in_several_requests(docs, small):
    result = docs.put_many(row for row in _rows(95))
    assert (result.inserted, result.replaced, result.durability) == (95, 0, "disk")
    assert result.seq == 1 + 10  # one request creates the collection
    stored = list(docs.list_all(include=["vectors", "text"]))
    assert [(row.id, row.vector, row.text) for row in stored] == [(f"{i:05}", [i, 1], f"row {i}") for i in range(95)]
    again = docs.put_many(_rows(100), durability="os")
    assert (again.inserted, again.replaced, again.durability) == (5, 95, "os")


def test_no_rows(docs):
    assert docs.put_many([]).inserted == 0
    assert docs.set_many(iter([])).changed == 0
    docs.database.drop_collection("docs")
    with pytest.raises(vecwell.NotFound):
        docs.put_many([])


@pytest.mark.parametrize("count", [9, 10, 11, 20])
def test_no_row_is_lost_at_the_end_of_a_request(docs, small, count):
    assert docs.put_many(_rows(count)).inserted == count
    assert docs.count() == count


@pytest.mark.parametrize("wrong", [
    {"id": "x", "vector": [1, 2, 3]}, {"id": "x", "vector": [1, float("nan")]}, {"id": "x", "metadata": {"year": "?"}},
    {"id": ""}, {"id": "x", "vector": "ab"}, {"id": "x", "metadata": {"a": {1}}}, "x",
])  # fmt: skip
def test_an_error_says_which_rows_are_stored(docs, small, wrong):
    with pytest.raises(vecwell.InvalidArgument) as caught:
        docs.put_many(_rows(50, _37=wrong))
    assert (caught.value.row, caught.value.stored) == (37, 30)
    assert "The first 30 rows are stored, and nothing after them" in str(caught.value)
    assert "(row 37, counted from 0)" in str(caught.value)
    assert [row.id for row in docs.list_all()] == [f"{i:05}" for i in range(30)]
    assert docs.put_many(_rows(50)).inserted == 20  # a new start from the first row is correct


def test_an_error_in_the_first_request(docs, small):
    with pytest.raises(vecwell.InvalidArgument, match="No row is stored") as caught:
        docs.put_many(_rows(50, _3={"id": ""}))
    assert (caught.value.row, caught.value.stored) == (3, 0)
    assert docs.count() == 0


def test_an_error_of_the_generator_passes_through(docs, small):
    def rows():
        yield from _rows(25)
        raise OSError("the file is gone")

    with pytest.raises(OSError, match="gone"):
        docs.put_many(rows())
    assert docs.count() == 20


@pytest.mark.parametrize("error", [vecwell.OutcomeUnknown("disk"), vecwell.Internal("bug")])
def test_an_unknown_outcome_does_not_claim_too_much(docs, small, monkeypatch, error):
    send = _requests.Request.send

    def fails_later(request, *arguments):
        if request.first == 20:
            raise error
        return send(request, *arguments)

    monkeypatch.setattr(_requests.Request, "send", fails_later)
    with pytest.raises(type(error), match="The first 20 rows are stored for sure. The next 10 rows may be stored or not") as caught:
        docs.put_many(_rows(50))
    assert (caught.value.stored, caught.value.row) == (20, None)


def test_rows_with_and_without_vectors_and_with_other_fields(docs, small):
    docs.add_vector("v2", 1, metric="dot")
    rows = _rows(40)
    for i, row in enumerate(rows):
        vector = row.pop("vector")
        row.update([{"vector": vector}, {}, {"vectors": {"v1": vector}}, {"vector": vector, "vectors": {"v2": [i]}}, {"vectors": {"v2": [i]}}][i % 5])
    docs.put_many(rows)
    for i, row in enumerate(docs.list_all(include=["vectors", "text"])):
        expected = [{"v1": [i, 1]}, {}, {"v1": [i, 1]}, {"v1": [i, 1], "v2": [i]}, {"v2": [i]}][i % 5]
        assert (row.vectors, row.text) == (expected, f"row {i}")
    with pytest.raises(vecwell.InvalidArgument, match="needs the key 'id'") as caught:
        docs.put([{"id": "a"}, {"vector": [1, 2]}])
    assert caught.value.row == 1


def test_a_generator_may_use_one_dict_again_and_again(docs):
    def rows():
        row = {"id": "", "vector": [0, 0], "metadata": {}}
        for i in range(20):
            row["id"], row["vector"][0], row["metadata"]["year"] = f"{i:02}", i, i
            yield row

    docs.put_many(rows())
    assert [(row.id, row.vector[0], row.metadata["year"]) for row in docs.list_all(include=["vectors", "metadata"])] == [
        (f"{i:02}", i, i) for i in range(20)
    ]


def test_the_last_row_with_an_id_wins(docs, small):
    result = docs.put_many({"id": "same", "metadata": {"year": i}} for i in range(35))
    assert (result.inserted, docs.count(), docs.get("same").metadata["year"]) == (1, 1, 34)


def test_the_size_of_a_request_is_limited(docs, monkeypatch):
    sizes = []
    send = _requests.Request.send

    def watched(request, *arguments):
        sizes.append((len(request.rows), request.size))
        return send(request, *arguments)

    monkeypatch.setattr(_requests.Request, "send", watched)
    docs.put_many({"id": str(i), "text": "ab " * 1_000_000} for i in range(30))
    assert docs.count() == 30
    assert sum(rows for rows, _ in sizes) == 30
    assert max(size for _, size in sizes) < _requests.MANY_BYTES + 4_000_000


def test_a_request_that_needs_too_much_memory_is_split(docs):
    """Many small values are small as text, but the library refuses them as one request."""
    metadata = {f"k{i}": i for i in range(1000)}
    rows = [{"id": f"{i:05}", "metadata": metadata} for i in range(1200)]
    with pytest.raises(vecwell.TooLarge):
        docs.put(rows)
    rows[900] = {"id": "x", "metadata": {"year": "?"}}
    with pytest.raises(vecwell.InvalidArgument) as caught:
        docs.put_many(rows)
    assert caught.value.row == 900
    assert 0 < caught.value.stored <= 900 and docs.count() == caught.value.stored
    del rows[900]
    result = docs.put_many(rows)
    assert result.inserted + result.replaced == docs.count() == 1199


@pytest.mark.parametrize("size", [5_000_000, 30_000_000, 70_000_000])
def test_one_row_that_is_too_large(docs, small, size):
    with pytest.raises(vecwell.TooLarge) as caught:
        docs.put_many(_rows(30, _15={"id": "big", "text": "x" * size}))
    assert (caught.value.row, caught.value.stored) == (15, 15)
    assert docs.count() == 15


def test_set_many(docs, small):
    docs.put_many(_rows(30))
    result = docs.set_many({"id": f"{i:05}", "metadata": {"year": i}} for i in range(35))
    assert (result.changed, result.missing) == (30, [f"{i:05}" for i in range(30, 35)])
    assert docs.get("00029").metadata == {"year": 29} and docs.get("00029").text == "row 29"
    with pytest.raises(vecwell.InvalidArgument) as caught:
        docs.set_many({"id": f"{i:05}", "metadata": {"year": i if i != 12 else "x"}} for i in range(30))
    assert (caught.value.row, caught.value.stored) == (12, 10)


def test_one_dict_is_not_many_rows(docs):
    for write in (docs.put_many, docs.set_many):
        with pytest.raises(vecwell.InvalidArgument, match="For one row, use put"):
            write({"id": "a"})


def test_the_counts_are_added_up():
    assert set(_many._ADDED_UP) == {"inserted", "replaced", "changed", "missing"}
