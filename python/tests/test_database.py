"""Opening, collections, fields and operation."""
import inspect
import os
import pathlib
import time
import warnings

import pytest

import vecwell
from conftest import run_program


def test_data_is_there_after_a_reopen(folder):
    with vecwell.open(str(folder)) as db:
        db.create_collection("docs", text="body").put({"id": "a", "text": "hello"})
    assert db.closed
    with vecwell.open(folder) as db:
        assert db.collection("docs").get("a").text == "hello"
        assert db.stats()["epoch"] > 1


def test_a_closed_database_says_so(folder):
    db = vecwell.open(folder)
    docs = db.create_collection("docs")
    assert repr(db) == f"<vecwell.Database {os.path.realpath(folder)!r}>"
    db.close()
    db.close()
    assert repr(db).endswith("(closed)>")
    for call in (db.stats, docs.count, lambda: docs.put({"id": "a"}), lambda: docs.put_many([{"id": "a"}])):
        with pytest.raises(vecwell.InvalidArgument, match="closed"):
            call()


def test_a_folder_is_free_again_when_nobody_uses_the_database(folder):
    vecwell.open(folder).create_collection("docs")
    assert run_program("import sys, vecwell; vecwell.open(sys.argv[1])", folder) == (0, "", "")


def test_two_objects_for_one_folder_are_one_database(folder):
    vecwell.open(folder).create_collection("docs")
    db = vecwell.open(folder)
    same = vecwell.open(folder)
    db.close()
    assert [docs.name for docs in same.list_collections()] == ["docs"]


def test_the_path_can_be_relative_and_the_program_can_change_its_folder(tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)
    with vecwell.open("data") as db:
        docs = db.create_collection("docs")
        (tmp_path / "other" / "data").mkdir(parents=True)
        monkeypatch.chdir(tmp_path / "other")
        docs.put({"id": "a"})
        db.flush()  # this creates new files
        assert os.listdir("data") == []
        assert db.folder == os.path.realpath(tmp_path / "data")
        with vecwell.open("../data") as same:
            assert same.collection("docs").count() == 1
        (tmp_path / "link").symlink_to(tmp_path / "data")
        with vecwell.open(tmp_path / "link") as same:
            assert same.collection("docs").count() == 1


@pytest.mark.parametrize("wrong", ["", "a\0b", b"bytes"])
def test_a_wrong_path_is_an_error(wrong, tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)
    with pytest.raises(vecwell.InvalidArgument):
        vecwell.open(wrong)
    assert os.listdir(tmp_path) == []


def test_create_collection_with_all_options(db):
    fields = {"tenant": "string", "year": "int", "price": "float", "new": "bool"}
    docs = db.create_collection("docs", dim=3, metric="l2", model="m", text=["title", "body"], fields=fields)
    schema = docs.show()
    assert schema == {
        "name": "docs", "vectors": {"v1": {"dim": 3, "metric": "l2", "model": "m"}}, "default_vector": "v1",
        "text": ["title", "body"], "fields": fields,
    }  # fmt: skip
    assert set(schema) == set(vecwell.Schema.__annotations__)
    several = db.create_collection("two", vectors={"a": {"dim": 1}, "b": {"dim": 2, "metric": "dot"}}, default_vector="b")
    assert several.show()["vectors"] == {"a": {"dim": 1, "metric": "cosine"}, "b": {"dim": 2, "metric": "dot"}}
    assert several.show()["default_vector"] == "b"
    assert db.create_collection("words", text="body").show()["vectors"] == {}
    assert [collection.name for collection in db.list_collections()] == ["docs", "two", "words"]


@pytest.mark.parametrize("wrong", [
    {"name": "a b"}, {"name": 1}, {"dim": 0}, {"dim": 2.5}, {"dim": 2, "metric": "cos"}, {"metric": "dot"}, {"model": "m"},
    {"dim": 2, "vectors": {"v1": {"dim": 2}}}, {"fields": {"a": "str"}}, {"fields": {"a": str}}, {"dim": 2, "default_vector": "v2"},
    {"vectors": {"v1": {}}},
])  # fmt: skip
def test_a_wrong_schema_is_refused(db, wrong):
    with pytest.raises(vecwell.Error):
        db.create_collection(**{"name": "docs", **wrong})
    assert db.list_collections() == []


def test_a_program_can_run_twice(db):
    first = {"dim": 2, "text": "body", "fields": {"tenant": "string"}}
    db.create_collection("docs", **first, exist_ok=True)
    db.create_collection("docs", **first, exist_ok=True)
    db.create_collection("docs", exist_ok=True).add_text("title")
    db.create_collection("docs", **first, exist_ok=True)  # the collection has more fields now, and that is fine
    with pytest.raises(vecwell.AlreadyExists, match=r"db\.collection\('docs'\).*exist_ok=True"):
        db.create_collection("docs", **first)


@pytest.mark.parametrize(("other", "reason"), [
    ({"dim": 3}, "dim 2, not 3"), ({"dim": 2, "metric": "dot"}, "metric 'cosine', not 'dot'"),
    ({"dim": 2, "model": "new"}, "model None, not 'new'"), ({"vectors": {"v2": {"dim": 2}}}, "no vector field 'v2'"),
    ({"text": "title"}, "no text field 'title'"), ({"fields": {"year": "int"}}, "no field 'year'"),
    ({"fields": {"tenant": "int"}}, "type 'string', not 'int'"),
])  # fmt: skip
def test_exist_ok_never_hides_another_schema(db, other, reason):
    db.create_collection("docs", dim=2, text="body", fields={"tenant": "string"})
    with pytest.raises(vecwell.AlreadyExists, match=reason):
        db.create_collection("docs", **other, exist_ok=True)


def test_an_unknown_collection_is_found_out_at_once(db):
    with pytest.raises(vecwell.NotFound, match="dcos"):
        db.collection("dcos")


def test_drop_collection(db, docs):
    change = db.drop_collection("docs")
    assert (change.seq, change.epoch) == (db.stats()["seq"], db.stats()["epoch"])
    with pytest.raises(vecwell.NotFound):
        docs.put({"id": "a"})


def test_a_new_embedding_model(docs):
    """The complete change from the documentation of add_vector()."""
    docs.put([{"id": str(i), "vector": [i, 1], "text": str(i)} for i in range(20)])
    docs.add_vector("v2", dim=3, metric="l2", model="m2")
    with pytest.raises(vecwell.InvalidArgument, match="20"):
        docs.set_default_vector("v2")
    todo = docs.list_all(missing_vector="v2")
    result = docs.set_many({"id": row.id, "vectors": {"v2": [int(row.text), 0, 0]}} for row in todo)
    assert (result.changed, result.missing) == (20, [])
    docs.set_default_vector("v2")
    docs.drop_vector("v1")
    assert docs.search(vector=[7, 0, 0], k=1)[0].id == "7"
    assert docs.show()["vectors"] == {"v2": {"dim": 3, "metric": "l2", "model": "m2"}}


def test_the_other_changes_of_fields(docs):
    docs.put({"id": "a", "metadata": {"lang": "de", "number": 1}})
    docs.add_vector("v2", 5)
    assert docs.set_default_vector("v2", force=True).seq == docs.database.stats()["seq"]
    docs.add_text("title")
    docs.add_field("lang", "string")
    schema = docs.show()
    assert (schema["default_vector"], schema["text"], schema["fields"]["lang"]) == ("v2", ["body", "title"], "string")
    with pytest.raises(vecwell.Error, match="a"):
        docs.add_field("number", "string")
    assert docs.delete(filter={"eq": ["lang", "de"]}).deleted == 1


def test_stats_health_and_flush(db, docs):
    docs.put([{"id": "a", "vector": [1, 2]}, {"id": "b"}])
    assert db.flush() == 2
    stats = db.stats()
    assert set(stats) | {"reason"} == set(vecwell.Stats.__annotations__)
    assert (stats["state"], stats["seq"], stats["flushed_seq"], stats["durable_seq"]) == ("ready", 2, 2, 2)
    assert stats["collections"]["docs"]["rows"] == 2
    assert stats["collections"]["docs"]["rows_with_vector"] == {"v1": 1}
    assert db.health() == "ready"


def test_purge_removes_the_bytes(db, docs, folder):
    def files():
        return b"".join(path.read_bytes() for path in pathlib.Path(folder).iterdir())

    docs.put([{"id": "a", "text": "a very secret text"}, {"id": "b", "text": "public"}])
    db.flush()
    docs.delete("a")
    assert b"a very secret text" in files()
    target = db.purge(wait=True)
    assert db.stats()["purged_seq"] >= target >= 3
    assert b"a very secret text" not in files()
    db.purge()


def _purge_stats(state="ready", purged_seq=1, error=None):
    purge = {"target_seq": 9, "done": purged_seq >= 9, "error": error, "tries_again": error is not None and state == "ready"}
    return {"state": state, "reason": "why", "purged_seq": purged_seq, "job_error": "io_error: an old merge", "purge": purge}


def _with_stats(db, monkeypatch, *stats):
    """db.stats() then gives these, one after the other, and the last one for ever."""
    waiting = list(stats)

    def call(name, body):
        if name == "stats":
            return waiting.pop(0) if len(waiting) > 1 else waiting[0]
        return {"target_seq": 9}

    monkeypatch.setattr(db, "_call", call)


class FakeTime:
    """One second for each look at the purge, so that the tests do not depend on a busy machine."""

    now = 0

    def monotonic(self):
        return self.now

    def sleep(self, _):
        self.now += 1


@pytest.mark.parametrize("state, kind", [("read_only", vecwell.ReadOnly), ("folder_gone", vecwell.NotFound)])
def test_a_purge_that_cannot_finish_does_not_wait_for_ever(db, monkeypatch, state, kind):
    _with_stats(db, monkeypatch, _purge_stats(state, error="io_error: why"))
    with pytest.raises(kind, match="cannot finish: why"):
        db.purge(wait=True)
    _with_stats(db, monkeypatch, _purge_stats(state, purged_seq=9))
    assert db.purge(wait=True) == 9


def test_a_purge_that_fails_again_and_again_says_so(db, monkeypatch):
    clock = FakeTime()
    monkeypatch.setattr(vecwell._database, "time", clock)
    _with_stats(db, monkeypatch, _purge_stats(), _purge_stats(error="resource_exhausted: write 7.seg: the disk is full"))
    with pytest.raises(vecwell.ResourceExhausted, match="the disk is full.*bytes of deleted rows.*tries again by itself"):
        db.purge(wait=True)
    assert 10 < clock.now < 15


def test_a_purge_that_fails_twice_for_a_short_time_is_waited_for(db, monkeypatch):
    # The error of an old merge stays in job_error all the time. It says nothing about the purge.
    monkeypatch.setattr(vecwell._database, "time", FakeTime())
    failed = [_purge_stats(error="io_error: a short fault")] * 8
    _with_stats(db, monkeypatch, *failed, _purge_stats(), *failed, *[_purge_stats()] * 20, _purge_stats(purged_seq=9))
    assert db.purge(wait=True) == 9


def test_a_purge_with_a_failed_write_is_read_only(folder):
    code, output, errors = run_program(
        """
        import resource, sys
        import vecwell
        db = vecwell.open(sys.argv[1])
        docs = db.create_collection("docs", dim=384)
        docs.put_many({"id": f"{i}", "vector": [i + 1] * 384} for i in range(4000))
        db.flush()
        docs.delete(["1", "2"])
        # The purge must write the segment again, and the operating system refuses such a large file.
        resource.setrlimit(resource.RLIMIT_FSIZE, (1_000_000, resource.RLIM_INFINITY))
        try:
            db.purge(wait=True)
        except vecwell.ReadOnly:
            print(docs.count())
        try:
            db.close()
        except vecwell.ReadOnly:
            print(db.closed)
        """,
        folder,
    )
    assert (code, output, errors) == (0, "3998\nTrue\n", "")


def test_a_failed_close_does_not_hide_the_error_of_the_block(folder, monkeypatch):
    real = vecwell._library.close

    def close(handle):
        real(handle)
        raise vecwell.ReadOnly("a disk error")

    monkeypatch.setattr(vecwell._library, "close", close)
    with pytest.raises(vecwell.OutcomeUnknown):
        with vecwell.open(folder):
            raise vecwell.OutcomeUnknown("maybe stored")
    with pytest.raises(vecwell.ReadOnly):  # nobody has heard of this one, so it must be heard now
        with vecwell.open(folder):
            pass


def test_check(db, docs, folder):
    docs.put({"id": "a", "text": "a text on the disk"})
    db.flush()
    assert db.check() is None
    (segment,) = pathlib.Path(folder).glob("*.seg")
    segment.write_bytes(segment.read_bytes().replace(b"a text on the disk", b"a text on the disc"))
    with pytest.raises(vecwell.Damaged):
        db.check()


def test_check_folder(folder):
    with vecwell.open(folder) as db:
        db.create_collection("docs", text="body").put([{"id": "a", "text": "a text on the disk"}, {"id": "b"}])
        db.flush()
        with pytest.raises(vecwell.Locked):
            vecwell.check_folder(folder)
    result = vecwell.check_folder(folder)
    assert (result.ok, result.open_error, result.problems) == (True, None, [])
    assert isinstance(result.notes, list) and bool(result) is True
    (segment,) = folder.glob("*.seg")
    content = segment.read_bytes()
    segment.write_bytes(content.replace(b"a text on the disk", b"a text on the disc"))
    before = {path.name: path.read_bytes() for path in folder.iterdir()}
    result = vecwell.check_folder(str(folder))
    assert not result.ok and not result
    assert result.open_error.startswith("damaged: ")
    assert result.problems and segment.name in result.problems[0]
    assert {path.name: path.read_bytes() for path in folder.iterdir()} == before


def test_check_folder_of_nothing(tmp_path):
    for nothing in (tmp_path / "no", tmp_path):
        with pytest.raises(vecwell.NotFound):
            vecwell.check_folder(nothing)
    with pytest.raises(vecwell.InvalidArgument):
        vecwell.check_folder("")
    assert list(tmp_path.iterdir()) == []


def test_a_lost_folder_is_seen(db, docs, folder):
    folder.rename(folder.with_name("moved"))
    assert db.health() == "folder_gone"
    assert "moved" in db.stats()["reason"]
    with pytest.raises(vecwell.ReadOnly):  # nobody could find this row later
        docs.put({"id": "late"})
    with pytest.raises(vecwell.ReadOnly):
        db.close()


def test_merge_makes_fewer_segments_and_loses_no_row(db, docs):
    for i in range(8):
        docs.put({"id": str(i), "vector": [i, 1], "text": f"number{i}"})
        db.flush()
    assert db.merge() is None  # it answers at once, so we wait for the result
    end = time.monotonic() + 30
    while db.stats()["collections"]["docs"]["segments"] > 1 and time.monotonic() < end:
        time.sleep(0.02)
    assert db.stats()["collections"]["docs"]["segments"] == 1
    assert [row.text for row in docs.list_all()] == [f"number{i}" for i in range(8)]


def test_backup(tmp_path, docs, db):
    with pytest.raises(vecwell.InvalidArgument, match="backup_dir="):
        db.backup("copy")
    (tmp_path / "backups").mkdir()
    with vecwell.open(tmp_path / "db2", backup_dir=tmp_path / "backups") as source:
        source.create_collection("docs").put({"id": "a"})
        with pytest.raises(vecwell.InvalidArgument):
            source.backup("../outside")
        folder = source.backup("copy")
    assert folder == os.path.realpath(tmp_path / "backups" / "copy")
    with vecwell.open(folder) as copy:
        assert copy.collection("docs").count() == 1


def test_every_public_method_has_one_example_and_type_hints():
    classes = (vecwell.Database, vecwell.Collection)
    functions = {f"{kind.__name__}.{name}": value for kind in classes for name, value in vars(kind).items()
                 if inspect.isfunction(value) and not name.startswith("_")}  # fmt: skip
    functions["open"] = vecwell.open
    assert len(functions) == 30
    for name, function in functions.items():
        assert ">>> " in (function.__doc__ or ""), name
        signature = inspect.signature(function)
        assert signature.return_annotation is not inspect.Signature.empty, name
        hints = [value.annotation for key, value in signature.parameters.items() if key != "self"]
        assert inspect.Parameter.empty not in hints, name


def test_the_package_shows_its_public_names():
    assert vecwell.__version__ == "0.1.0"
    for name in vecwell.__all__:
        assert getattr(vecwell, name).__module__ == "vecwell", name
    assert vecwell.NotFound.__qualname__ == "NotFound"
    with warnings.catch_warnings():
        warnings.simplefilter("error")
        assert issubclass(vecwell.InvalidArgument, ValueError)
