"""Writing and reading rows."""
import os
import warnings

import pytest

import vecwell


def test_the_example_of_the_package_works(tmp_path, monkeypatch, capsys):
    monkeypatch.chdir(tmp_path)
    example = vecwell.__doc__.split("    import vecwell\n", 1)[1].split("\nTHREADS", 1)[0]
    code = "import vecwell\n" + "\n".join(line[4:] for line in example.splitlines())
    exec(code, {})
    assert capsys.readouterr().out.startswith("b 0.18")
    exec(code, {})  # a second run finds the collection of the first one
    with vecwell.open("data") as db:
        assert [row.id for row in db.collection("docs").list_all()] == ["b"]


def test_put_says_what_it_did(docs):
    first = docs.put([{"id": "a"}, {"id": "b"}])
    assert (first.inserted, first.replaced, first.durability) == (2, 0, "disk")
    second = docs.put([{"id": "a"}, {"id": "c"}], durability="os")
    assert (second.inserted, second.replaced, second.durability) == (1, 1, "os")
    assert second.seq == first.seq + 1
    assert second.epoch == first.epoch == docs.database.stats()["epoch"]


def test_put_takes_one_row_a_list_or_a_generator(docs):
    docs.put({"id": "a"})
    docs.put([{"id": "b"}])
    docs.put({"id": name} for name in "cd")
    assert docs.put([]).inserted == 0
    assert [row.id for row in docs.list()] == ["a", "b", "c", "d"]


def test_a_row_comes_back_as_it_was(docs):
    metadata = {"tenant": "t1", "year": 2026, "list": [1, 2.5, "x", None, True], "inner": {"a": {"b": []}}, "none": None}
    docs.put({"id": "a", "vector": [0.5, -2], "text": "hello", "metadata": metadata})
    row = docs.get("a")
    assert (row.id, row.vector, row.text, row.metadata) == ("a", [0.5, -2.0], "hello", metadata)
    assert (row.vectors, row.texts) == ({"v1": [0.5, -2.0]}, {"body": "hello"})
    assert type(row.metadata["year"]) is int and row.metadata["list"][4] is True
    docs.put({"id": "a"})  # a put replaces the whole row
    row = docs.get("a")
    assert (row.vector, row.text, row.metadata) == (None, None, {})


@pytest.mark.parametrize("name", ["é", "e\u0301", "你好", "🙂", "a b", "a/b", "'\"\\", "x" * 512, "\u2028", "\ufeff"])
def test_unicode_ids_and_texts(docs, name):
    docs.put({"id": name, "text": f"{name} hello\n\t\0", "metadata": {name: name}})
    row = docs.get(name)
    assert (row.id, row.text, row.metadata) == (name, f"{name} hello\n\t\0", {name: name})
    assert [hit.id for hit in docs.search(text="hello", filter={"eq": [name, name]})] == [name]
    assert docs.delete(name).deleted == 1


def test_get_gives_one_row_or_a_list(docs):
    docs.put([{"id": "a"}, {"id": "b"}, {"id": "ab"}])
    assert docs.get("ab").id == "ab"
    assert docs.get("zz") is None
    rows = docs.get(["b", "zz", "a", "b"])
    assert [row.id for row in rows] == ["b", "a", "b"]
    assert (rows.missing, rows.seq) == (["zz"], 2)
    assert docs.get(iter(["a"]))[0].id == "a"
    assert docs.get([]) == []


def test_a_part_that_nobody_asked_for_is_an_error_and_not_none(docs):
    docs.put({"id": "a", "vector": [1, 2], "text": "hello", "metadata": {"tenant": "t1"}})
    row = docs.get("a", include="text")
    assert row.text == "hello"
    for part in ("metadata", "vector", "vectors"):
        with pytest.raises(vecwell.InvalidArgument, match="include"):
            getattr(row, part)
    with pytest.raises(vecwell.InvalidArgument, match="include"):
        docs.get("a", include=[]).text
    assert docs.list()[0].metadata == {"tenant": "t1"}
    with pytest.raises(vecwell.InvalidArgument):
        docs.list()[0].vector


def test_one_name_for_a_row_with_several_texts_would_be_a_guess(db):
    both = db.create_collection("both", text=["title", "body"])
    both.put([{"id": "a", "text": {"title": "x", "body": "y"}}, {"id": "b", "text": {"title": "x"}}])
    assert both.get("a").texts == {"title": "x", "body": "y"}
    assert both.get("b").text == "x"
    with pytest.raises(vecwell.InvalidArgument, match=r"\.texts\["):
        both.get("a").text
    with pytest.raises(vecwell.InvalidArgument, match="2 text fields"):
        both.put({"id": "c", "text": "which one?"})


def test_set_changes_only_the_named_parts(docs):
    docs.put({"id": "a", "vector": [1, 2], "text": "hello", "metadata": {"tenant": "t1", "year": 1}})
    result = docs.set([{"id": "a", "metadata": {"year": None, "lang": "de"}}, {"id": "zz", "text": "x"}])
    assert (result.changed, result.missing, result.durability) == (1, ["zz"], "disk")
    row = docs.get("a")
    assert (row.metadata, row.text, row.vector) == ({"tenant": "t1", "lang": "de"}, "hello", [1.0, 2.0])
    docs.set({"id": "a", "vectors": {"v1": None}, "text": "bye"})
    assert (docs.get("a").vector, docs.get("a").text) == (None, "bye")
    docs.set({"id": "a", "vector": (3, 4)})
    assert docs.get("a").vector == [3.0, 4.0]
    assert docs.get("zz") is None


@pytest.mark.parametrize("name", ["set", "set_many"])
def test_set_sends_vectors_as_numbers_and_keeps_the_other_parts(docs, monkeypatch, name):
    docs.add_vector("v2", dim=3)
    docs.put([{"id": i, "vector": [1, 2], "text": "hello", "metadata": {"year": 1}} for i in "abc"])
    real, sent = vecwell._library.call_with_vectors, []
    monkeypatch.setattr(vecwell._library, "call_with_vectors", lambda *a: sent.append(a[1]) or real(*a))
    result = getattr(docs, name)([{"id": i, "vectors": {"v2": [0, 1, 0]}, "metadata": {"tenant": i}} for i in "abz"])
    assert (sent, result.changed, result.missing) == (["rows/set"], 2, ["z"])
    row = docs.get("a")
    assert (row.vectors, row.text) == ({"v1": [1.0, 2.0], "v2": [0.0, 1.0, 0.0]}, "hello")
    assert row.metadata == {"year": 1, "tenant": "a"}
    assert docs.get("c").vectors == {"v1": [1.0, 2.0]}
    with pytest.raises(vecwell.InvalidArgument) as caught:
        getattr(docs, name)([{"id": "a", "vector": [5, 5]}, {"id": "b", "vector": [5, float("nan")]}])
    assert (caught.value.row, docs.get("a").vectors["v1"]) == (1, [1.0, 2.0])


def test_a_filter_with_an_unknown_field_gives_a_warning_in_every_list(db):
    calls = {"list": lambda docs, f: docs.list(filter=f).unknown_fields, "count": lambda docs, f: docs.count(filter=f),
             "list_all": lambda docs, f: [row.id for row in docs.list_all(filter=f)]}  # fmt: skip
    for name, call in calls.items():
        docs = db.create_collection(name, fields={"tenant": "string"})
        docs.put({"id": "a", "metadata": {"tenant": "t1"}})
        with pytest.warns(vecwell.SearchWarning, match="tennant") as caught:
            assert call(docs, {"eq": ["tennant", "t1"]}) == {"list": ["tennant"], "count": 0, "list_all": []}[name]
        assert [os.path.basename(warning.filename) for warning in caught] == ["test_rows.py"]
        with warnings.catch_warnings():
            warnings.simplefilter("error")
            call(docs, {"eq": ["tennant", "t1"]})  # only once for each name
            call(docs, {"eq": ["tenant", "t1"]})


def test_delete_by_ids(docs):
    docs.put([{"id": name} for name in ("a", "b", "c", "abc")])
    assert docs.delete("abc").deleted == 1  # not the rows a, b and c
    assert docs.count() == 3
    result = docs.delete(["a", "a", "zz"])
    assert (result.deleted, result.durability) == (1, "disk")
    assert docs.delete([]).deleted == 0
    assert docs.delete(iter("bc")).deleted == 2
    assert docs.count() == 0


def test_delete_by_filter(docs):
    docs.put([{"id": str(i), "metadata": {"tenant": f"t{i % 2}", "loose": 1}} for i in range(10)])
    of_t1 = {"eq": ["tenant", "t1"]}
    assert docs.delete(filter=of_t1, dry_run=True) == vecwell.DryRun(matching=5)
    assert docs.count() == 10
    assert docs.delete(filter=of_t1).deleted == 5
    assert docs.count(filter=of_t1) == 0
    assert docs.count() == 5
    with pytest.raises(vecwell.NotFound, match="loose"):
        docs.delete(filter={"eq": ["loose", 1]})
    for wrong in ({}, {"ids": ["0"], "filter": of_t1}, {"ids": ["0"], "dry_run": True}, {"filter": {}}):
        with pytest.raises(vecwell.InvalidArgument):
            docs.delete(**wrong)
    assert docs.count() == 5


def test_list_goes_through_all_pages(docs):
    docs.put([{"id": f"{i:03}", "metadata": {"year": i}} for i in range(250)])
    page = docs.list()
    assert (len(page), page.total, page.next, page.seq) == (100, 250, "099", 2)
    page = docs.list(after=page.next, limit=200)
    assert (len(page), page.total, page.next) == (150, 250, None)
    assert docs.list(filter={"lt": ["year", 5]}, limit=2).total == 5
    assert docs.list(limit=1, include=["vectors"])[0].vectors == {}


def test_list_all_reads_every_row_once(docs, monkeypatch):
    monkeypatch.setattr("vecwell._collection._LIST_ALL_PAGE", 7)
    docs.put([{"id": f"{i:02}", "metadata": {"year": i}} for i in range(50)])
    seen = []
    for row in docs.list_all():
        seen.append(row.id)
        docs.set({"id": row.id, "vector": [1, 1]})
    assert seen == [f"{i:02}" for i in range(50)]
    assert list(docs.list_all(missing_vector="v1")) == []
    assert [row.metadata["year"] for row in docs.list_all(filter={"gte": ["year", 40]})] == list(range(40, 50))
    assert docs.count() == 50


def test_rows_can_be_compared_and_printed(docs):
    docs.put([{"id": "a", "vector": [1, 2], "text": "x" * 500}, {"id": "b"}])
    a, b = docs.get(["a", "b"])
    assert a == docs.get("a") and a != b and a != "a"
    assert repr(a).startswith("Row(id='a', metadata={}, text='xxx") and repr(a).endswith("..., vector=[1.0, 2.0])")
    assert len(repr(a)) < 200
    assert repr(b) == "Row(id='b', metadata={})"
