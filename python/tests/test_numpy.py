"""numpy arrays of every type, order and shape. The package itself never imports numpy."""
import pytest

import vecwell
from conftest import run_program

numpy = pytest.importorskip("numpy")


def _as_stored(vector):
    """The library writes a number as the shortest text for its float32: 0.1 and not 0.10000000149011612."""
    return numpy.array(vector, dtype=numpy.float32).tolist()


def _same(docs, vector, expected):
    for key in ({"vector": vector}, {"vectors": {"v1": vector}}):
        docs.put({"id": "a", **key})
        assert _as_stored(docs.get("a").vector) == expected
    docs.put([{"id": "a", "vector": vector}, {"id": "no vector"}])  # these rows travel as text
    assert _as_stored(docs.get("a").vector) == expected
    docs.set({"id": "a", "vector": vector})
    assert _as_stored(docs.get("a").vector) == expected
    assert docs.search(vector=vector, k=1)[0].id == "a"


@pytest.mark.parametrize("kind", ["float32", "float64", "float16", ">f4", ">f8", "int8", "int64", "uint16"])
def test_number_types(docs, kind):
    _same(docs, numpy.array([3, 4], dtype=kind), [3.0, 4.0])


def test_slices_orders_and_views(docs):
    matrix = numpy.arange(12, dtype=numpy.float32).reshape(3, 4)
    _same(docs, matrix[1, ::2], [4.0, 6.0])
    _same(docs, matrix[1, ::-2], [7.0, 5.0])
    _same(docs, matrix[:2, 1], [1.0, 5.0])
    _same(docs, numpy.asfortranarray(matrix)[:, :2][2], [8.0, 9.0])
    _same(docs, matrix.astype(numpy.float64)[0, ::3], [0.0, 3.0])
    locked = matrix[2, :2]
    locked.flags.writeable = False
    _same(docs, locked, [8.0, 9.0])


def test_numbers_become_the_nearest_float32(docs):
    values = [0.1, 1 / 3]
    nearest = _as_stored(values)
    _same(docs, numpy.array(values), nearest)
    _same(docs, values, nearest)


def test_all_rows_of_a_matrix(docs):
    matrix = numpy.random.default_rng(1).normal(size=(500, 2))
    docs.put_many({"id": f"{i:03}", "vector": vector} for i, vector in enumerate(matrix))
    stored = [_as_stored(row.vector) for row in docs.list_all(include="vectors")]
    assert stored == matrix.astype(numpy.float32).tolist()
    assert docs.quality(queries=matrix[:5], k=3)["sample_size"] == 5


@pytest.mark.parametrize("wrong", [
    numpy.zeros((1, 2)), numpy.zeros((2, 1)), numpy.zeros(3), numpy.zeros(0), numpy.float32(1), numpy.array([1, numpy.nan]),
    numpy.array([1, numpy.inf]), numpy.array([1, 1e300]), numpy.array([1, 2], dtype=complex), numpy.array(["1", "2"]),
    numpy.array([True, False]), numpy.array([1, None], dtype=object),
])  # fmt: skip
def test_wrong_arrays_are_refused(docs, wrong):
    for rows in ([{"id": "a"}, {"id": "b", "vector": wrong}], [{"id": "a", "vector": [1, 2]}, {"id": "b", "vector": wrong}]):
        for write in (docs.put, docs.put_many):
            with pytest.raises(vecwell.InvalidArgument) as caught:
                write(rows)
            assert caught.value.row == 1
    with pytest.raises(vecwell.InvalidArgument):
        docs.search(vector=wrong)
    assert docs.count() == 0


def test_a_matrix_with_one_row_says_what_to_do(docs):
    with pytest.raises(vecwell.InvalidArgument, match=r"shape \(1, 2\)\. Pass one row"):
        docs.search(vector=numpy.zeros((1, 2)))


def test_numpy_numbers_in_metadata_and_filters(docs):
    docs.put({"id": "a", "metadata": {"year": numpy.int64(2026), "x": numpy.float32(0.5), "yes": numpy.bool_(True), "list": numpy.arange(2)}})
    assert docs.get("a").metadata == {"year": 2026, "x": 0.5, "yes": True, "list": [0, 1]}
    assert docs.count(filter={"eq": ["year", numpy.int32(2026)]}) == 1
    with pytest.raises(vecwell.InvalidArgument):
        docs.put({"id": "b", "metadata": {"x": numpy.float64("nan")}})
    with pytest.raises(vecwell.InvalidArgument, match="cannot be stored"):
        docs.put({"id": "b", "metadata": {"day": numpy.datetime64("2026-12-22")}})


def test_other_kinds_of_number_lists(docs):
    from array import array

    for vector in (array("d", [1, 2]), (1, 2), range(1, 3), memoryview(array("f", [1, 2])), iter([1.0, 2.0])):
        docs.put({"id": "a", "vector": vector})
        assert docs.get("a").vector == [1.0, 2.0]


def test_the_package_does_not_load_numpy(folder):
    code, output, errors = run_program(
        """
        import sys, vecwell
        docs = vecwell.open(sys.argv[1]).create_collection("docs", dim=2)
        docs.put({"id": "a", "vector": [1, 2]})
        docs.search(vector=[1, 2])
        assert "numpy" not in sys.modules
        """,
        folder,
    )
    assert (code, output, errors) == (0, "", "")
