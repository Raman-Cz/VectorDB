"""Every error code: that it can be reached, and that its class and its text help."""
import contextlib
import os
import pathlib
import pickle
import shutil
import subprocess
import sys

import pytest

import vecwell
from conftest import run_program
from vecwell import _errors

CODES = {
    "invalid_argument": vecwell.InvalidArgument, "not_found": vecwell.NotFound, "already_exists": vecwell.AlreadyExists,
    "too_large": vecwell.TooLarge, "resource_exhausted": vecwell.ResourceExhausted, "outcome_unknown": vecwell.OutcomeUnknown,
    "io_error": vecwell.IoError, "read_only": vecwell.ReadOnly, "damaged": vecwell.Damaged, "locked": vecwell.Locked,
    "internal": vecwell.Internal,
}  # fmt: skip


def test_each_code_has_its_class():
    for code, kind in CODES.items():
        error = _errors.error_from({"code": code, "message": "m", "row": 3})
        assert (type(error), error.code, error.message, error.row, error.stored) == (kind, code, "m", 3, None)
        assert isinstance(error, vecwell.Error)
        assert str(error) == "m (row 3, counted from 0)"
    unknown = _errors.error_from({"code": "new_code", "message": "m"})
    assert (type(unknown), unknown.code, str(unknown)) == (vecwell.Error, "new_code", "m")


def test_an_error_can_go_to_another_process():
    error = _errors.error_from({"code": "read_only", "message": "m", "row": 3})
    error.stored = 7
    copy = pickle.loads(pickle.dumps(error))
    assert (type(copy), copy.message, copy.row, copy.stored) == (vecwell.ReadOnly, "m", 3, 7)


def test_an_error_names_the_wrong_row(docs):
    good = {"id": "a", "vector": [1, 2]}
    for wrong in ({}, {"id": 7}, {"id": ""}, {"id": "b\n"}, {"id": "b", "metdata": {}}, {"id": "b", "vector": [1]},
                  {"id": "b", "vector": None}, {"id": "b", "vector": "ab"}, {"id": "b", "vector": b"abcd"}, {"id": "b", "vector": 5},
                  {"id": "b", "vector": ["1", "2"]}, {"id": "b", "vector": [1, float("inf")]}, {"id": "b", "vector": {1.0, 2.0}},
                  {"id": "b", "vectors": {"v1": [1, 2, 3]}}, {"id": "b", "vector": []}, {"id": "b", "vector": [1, 1e300]},
                  {"id": "b", "metadata": {"year": "x"}}, {"id": "b", "metadata": {"x": {1, 2}}}, {"id": "b", "metadata": {"x": 2**70}},
                  {"id": "b", "metadata": {"x": float("nan")}}, {"id": "b", "text": "\ud800"}, {"id": "b", "text": 5}, "b", 5, None):  # fmt: skip
        with pytest.raises(vecwell.InvalidArgument) as caught:
            docs.put([good, good, wrong])
        assert caught.value.row == 2, wrong
    assert docs.count() == 0


def test_a_field_that_does_not_exist(docs):
    for wrong in ({"id": "b", "vectors": {"v9": [1, 2]}}, {"id": "b", "vectors": {"v1\0": [1, 2]}}, {"id": "b", "text": {"title": "x"}}):
        with pytest.raises(vecwell.Error) as caught:
            docs.put([{"id": "a", "vector": [1, 2]}, wrong])
        assert type(caught.value) in (vecwell.NotFound, vecwell.InvalidArgument)
        with pytest.raises(vecwell.Error):
            docs.put([wrong])
    assert docs.count() == 0


def test_a_value_that_cannot_be_stored_is_named(docs):
    from datetime import date

    with pytest.raises(vecwell.InvalidArgument, match="the type date cannot be stored. Use text"):
        docs.put({"id": "a", "metadata": {"day": date(2026, 12, 22)}})
    with pytest.raises(vecwell.InvalidArgument, match="Out of range float"):
        docs.put({"id": "a", "metadata": {"x": float("nan")}})
    loop = {}
    loop["loop"] = loop
    with pytest.raises(vecwell.InvalidArgument):
        docs.put({"id": "a", "metadata": loop})


def test_too_large_says_what_to_use(docs):
    many = iter([{"id": str(i)} for i in range(20_000)])
    with pytest.raises(vecwell.TooLarge, match=r"put_many\(\)"):
        docs.put(many)
    assert next(many)["id"] == "10001"  # it did not read all rows only to refuse them
    with pytest.raises(vecwell.TooLarge, match=r"set_many\(\)"):
        docs.set({"id": str(i)} for i in range(10_001))
    with pytest.raises(vecwell.TooLarge, match=r"put_many\(\)"):
        docs.put({"id": str(i), "text": "x" * 4_000_000} for i in range(18))
    with pytest.raises(vecwell.TooLarge) as caught:
        docs.put([{"id": "a"}, {"id": "b", "text": "x" * 5_000_000}])
    assert caught.value.row == 1 and "put_many" not in str(caught.value)
    assert docs.count() == 0
    assert docs.put({"id": str(i)} for i in range(10_000)).inserted == 10_000


def test_damage_says_what_to_do(folder):
    with vecwell.open(folder) as db:
        db.create_collection("docs", text="body").put({"id": "a", "text": "a text on the disk"})
        db.flush()
    (segment,) = pathlib.Path(folder).glob("*.seg")
    content = segment.read_bytes()
    segment.write_bytes(content.replace(b"a text on the disk", b"a text on the disc"))
    with pytest.raises(vecwell.Damaged, match=r"vecwell.check_folder\(.*vecwell salvage"):
        vecwell.open(folder)
    segment.write_bytes(content)
    vecwell.open(folder).close()


@pytest.mark.skipif(os.geteuid() == 0, reason="root can read every file")
def test_a_file_that_nobody_can_read(folder):
    vecwell.open(folder).close()
    (folder / "MANIFEST").chmod(0)
    with pytest.raises(vecwell.IoError, match="MANIFEST"):
        vecwell.open(folder)
    (folder / "MANIFEST").chmod(0o600)
    vecwell.open(folder).close()


def test_a_failed_write_is_outcome_unknown_and_then_read_only(folder):
    code, output, errors = run_program(
        """
        import os, resource, sys
        import vecwell
        folder = sys.argv[1]
        docs = vecwell.open(folder).create_collection("docs", text="body")
        docs.put({"id": "a", "text": "hello"})
        # From now on, the operating system refuses to make a file larger than this.
        largest = max(os.path.getsize(os.path.join(folder, name)) for name in os.listdir(folder))
        resource.setrlimit(resource.RLIMIT_FSIZE, (largest + 20_000, resource.RLIM_INFINITY))
        vecwell._requests.MANY_ROWS = 100
        rows = ({"id": str(i), "text": "x" * 40} for i in range(5_000))
        try:
            docs.put_many(rows)
        except vecwell.OutcomeUnknown as error:
            print(error.stored)
            assert f"The first {error.stored:,} rows are stored for sure. The next 100 rows may be stored or not" in str(error)
        try:
            docs.put({"id": "c"})
        except vecwell.ReadOnly as error:
            assert "Reopen" in str(error)
        assert docs.get("a").text == "hello"
        assert docs.database.health() == "read_only"
        assert "write" in docs.database.stats()["reason"]
        """,
        folder,
    )
    # Nobody closed the database, so the end of the program does it, and it shows the disk error once.
    assert (code, errors.count("Traceback"), errors.count("vecwell.ReadOnly: ")) == (0, 1, 1)
    stored = int(output)
    assert stored >= 100 and stored % 100 == 0
    with vecwell.open(folder) as db:
        assert db.collection("docs").count() - 1 in (stored, stored + 100)


@pytest.fixture
def small_disk(tmp_path):
    """Gives a function that creates a disk of its own with so many MB."""
    disk = tmp_path / "disk"
    image = str(tmp_path / "small.sparseimage")

    def create(megabytes):
        create = ["hdiutil", "create", "-quiet", "-type", "SPARSE", "-size", f"{megabytes}m", "-fs", "APFS", image]
        attach = ["hdiutil", "attach", "-quiet", "-nobrowse", "-mountpoint", str(disk), image]
        if shutil.which("hdiutil") is None or subprocess.call(create) != 0 or subprocess.call(attach) != 0:
            pytest.skip("cannot create a small disk")
        return disk

    yield create
    if disk.exists():
        subprocess.call(["hdiutil", "detach", "-quiet", "-force", str(disk)])


def test_a_full_disk_is_resource_exhausted(small_disk):
    with vecwell.open(small_disk(120) / "db") as db:
        with pytest.raises(vecwell.ResourceExhausted):
            db.create_collection("docs").put({"id": "a"})
        assert db.health() == "ready"


@pytest.mark.parametrize("free", [30, 12])
def test_a_purge_on_a_full_disk_says_so_and_works_later(small_disk, monkeypatch, free):
    # With about 30 MB, the purge can flush, but it cannot write the large segment again. With 12 MB, it
    # cannot even flush. The exact limit moves, so test_database.py checks the two messages.
    disk = small_disk(1500)
    with vecwell.open(disk / "db") as db:
        docs = db.create_collection("docs", dim=384)
        docs.put_many({"id": str(i), "vector": [i % 1000 + 1] * 384} for i in range(20_000))
        db.flush()
        docs.delete(["1", "2"])
        with open(disk / "filler", "wb", buffering=0) as filler, contextlib.suppress(OSError):
            while shutil.disk_usage(disk).free > free * 1_000_000:
                filler.write(bytes(2_000_000))
        with monkeypatch.context() as patch, pytest.raises(vecwell.ResourceExhausted):
            patch.setattr(vecwell._database, "ERROR_MUST_LAST", 1.0)
            db.purge(wait=True)
        assert db.health() == "ready"
        os.remove(disk / "filler")
        # The old error can stay in stats() until the new purge has done its work.
        assert db.purge(wait=True) == db.stats()["purged_seq"]
        assert docs.count() == 19_998
