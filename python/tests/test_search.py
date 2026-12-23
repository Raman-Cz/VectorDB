"""Searching, and how a user notices that an answer is not complete."""
import os
import warnings

import pytest

import vecwell


@pytest.fixture
def filled(docs):
    docs.put([
        {"id": "a", "vector": [1, 0], "text": "the disk is full", "metadata": {"tenant": "t1", "year": 2020}},
        {"id": "b", "vector": [0, 1], "text": "error E1234 on the disk", "metadata": {"tenant": "t1", "year": 2024}},
        {"id": "c", "vector": [1, 1], "metadata": {"tenant": "t2"}},
        {"id": "d", "text": "hello"},
    ])  # fmt: skip
    return docs


def test_search_by_vector_text_and_both(filled):
    hits = filled.search(vector=[1, 0.5])
    assert [(hit.id, hit.score) for hit in hits] == [("c", 1.5), ("a", 1.0), ("b", 0.5)]
    assert (hits[0].vector_score, hits[0].text_score) == (1.5, None)
    hits = filled.search(text="disk E1234")
    assert [hit.id for hit in hits] == ["b", "a"]
    assert hits[0].text == "error E1234 on the disk"
    assert hits[0].metadata == {"tenant": "t1", "year": 2024}
    hits = filled.search(vector=[1, 0.5], text="disk")
    assert {hit.id for hit in hits} == {"a", "b", "c"}
    assert all(hit.vector_score is not None for hit in hits)


def test_the_answer_says_how_complete_it_is(filled):
    hits = filled.search(vector=[1, 1], k=2)
    assert (hits.returned, hits.expected, len(hits)) == (2, 2, 2)
    assert (hits.exact, hits.method, hits.stopped_early) == (True, "scan", False)
    assert (hits.rows_without_vector, hits.unknown_fields, hits.seq) == (1, [], 2)
    assert repr(hits) == "<Hits: c 2, a 1 | 2 of 2 expected | exact | 1 rows have no vector>"
    assert repr(filled.search(text="nothing")) == "<Hits: nothing | 0 of 0 expected | exact>"
    assert not filled.search(text="nothing")


def test_every_option_reaches_the_library(filled):
    assert [hit.id for hit in filled.search(vector=[1, 1], filter={"eq": ["tenant", "t2"]})] == ["c"]
    assert filled.search(vector=[1, 1], exact=True, effort=4096, time_limit_ms=1000, vector_field="v1").exact
    assert filled.search(text="disk", text_fields="body").returned == 2
    assert filled.search(text="disk", text_fields=["body"], include=["vectors"])[0].vector is not None
    for wrong in ({"effort": 9}, {"time_limit_ms": 0}, {"k": 0}, {"include": "texts"}, {"exact": 1}):
        with pytest.raises(vecwell.InvalidArgument):
            filled.search(vector=[1, 1], **wrong)
    for unknown in ({"vector": [1, 1], "vector_field": "v9"}, {"text": "x", "text_fields": ["title"]}):
        with pytest.raises(vecwell.NotFound):
            filled.search(**unknown)
    with pytest.raises(vecwell.TooLarge):
        filled.search(vector=[1, 1], k=1001)


def test_a_search_without_a_question_is_an_error(filled):
    for wrong in ({}, {"text": ""}, {"text": "?!"}, {"vector": []}, {"vector": [1]}, {"vector": "ab"}, {"vector": [1, float("nan")]}):
        with pytest.raises(vecwell.InvalidArgument):
            filled.search(**wrong)
    with pytest.raises(TypeError):
        filled.search("disk")  # is it a text or a vector? The name must say it


def test_an_unknown_field_gives_one_warning_for_each_name(filled):
    with pytest.warns(vecwell.SearchWarning, match="tennant") as caught:
        hits = filled.search(text="disk", filter={"ne": ["tennant", "t1"]})
    assert hits.unknown_fields == ["tennant"]
    assert "UNKNOWN FIELDS in the filter: tennant" in repr(hits)
    assert os.path.basename(caught[0].filename) == "test_search.py"  # the line that called search()
    with warnings.catch_warnings():
        warnings.simplefilter("error")
        filled.search(text="disk", filter={"ne": ["tennant", "t1"]})
        filled.search(text="disk", filter={"ne": ["tenant", "t1"]})
        with pytest.raises(vecwell.SearchWarning, match="yaer"):
            filled.search(text="disk", filter={"or": [{"ne": ["tennant", "t1"]}, {"exists": "yaer"}]})


def _answer(**changes):
    answer = {"results": [], "returned": 0, "expected": 5, "exact": False, "method": "scan", "stopped_early": True,
              "rows_without_vector": 0, "unknown_fields": [], "seq": 1}  # fmt: skip
    return {**answer, **changes}


def test_a_stopped_search_is_easy_to_see(filled, monkeypatch):
    monkeypatch.setattr(filled, "_call", lambda name, body: _answer())
    with pytest.warns(vecwell.SearchWarning, match="10 seconds"):
        hits = filled.search(text="disk")
    assert repr(hits) == "<Hits: nothing | 0 of 5 expected | NOT EXACT | STOPPED EARLY>"
    with warnings.catch_warnings():
        warnings.simplefilter("error")
        assert filled.search(text="disk", time_limit_ms=1).stopped_early  # the user asked for it


def test_a_stopped_quality_report_is_easy_to_see(filled, monkeypatch):
    monkeypatch.setattr(filled, "_call", lambda name, body: {"stopped_early": True, "sample_size": 7})
    with pytest.warns(vecwell.SearchWarning, match="after 30 seconds, with 7 queries") as caught:
        filled.quality()
    assert os.path.basename(caught[0].filename) == "test_search.py"
    with warnings.catch_warnings():
        warnings.simplefilter("error")
        assert filled.quality(time_limit_ms=1)["stopped_early"]  # the user asked for it


def test_a_time_limit_really_stops_a_search(db):
    docs = db.create_collection("docs", text="body")
    docs.put_many({"id": str(i), "text": "word", "metadata": {"a": "x" * 50, "b": i}} for i in range(100_000))
    slow = {"or": [{"eq": ["b", -i]} for i in range(1, 1000)]}  # not declared, so it reads each row
    hits = docs.search(text="word", filter=slow, time_limit_ms=1)
    assert hits.stopped_early and not hits.exact


def test_quality(filled):
    report = filled.quality(samples=3, k=1)
    assert set(report) == set(vecwell.Quality.__annotations__)
    assert (report["recall"], report["sample_size"], report["queries_from"], report["k"]) == (1.0, 3, "stored_rows", 1)
    assert filled.quality(queries=[(1, 0), [0, 1]], field="v1")["queries_from"] == "request"
    assert not filled.quality(samples=3, time_limit_ms=60_000)["stopped_early"]
    with pytest.raises(vecwell.InvalidArgument):
        filled.quality(time_limit_ms=0)
    with pytest.raises(vecwell.NotFound):
        filled.quality(field="v9")
    with pytest.raises(vecwell.InvalidArgument):
        filled.quality(samples=0)
    with pytest.raises(vecwell.InvalidArgument):
        filled.quality(samples=5, queries=[[1, 0]])
