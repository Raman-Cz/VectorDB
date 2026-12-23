"""The programs in python/examples do what they say."""
import importlib.util
import os
import subprocess
import sys

import pytest

import vecwell
from conftest import PYTHON_FOLDER


def _run(name, *arguments, folder):
    environment = dict(os.environ, PYTHONPATH=os.pathsep.join(filter(None, sys.path)), TMPDIR=str(folder))
    command = [sys.executable, str(PYTHON_FOLDER / "examples" / name), *map(str, arguments)]
    result = subprocess.run(command, env=environment, cwd=folder, stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True, timeout=60)
    return result.returncode, result.stdout, result.stderr


def test_quickstart(tmp_path):
    code, output, errors = _run("quickstart.py", folder=tmp_path)
    assert code == 0, errors
    assert "inserted=4" in output and "deleted=1" in output and "Rows left: 3" in output
    assert "['taem']" in output and "SearchWarning" in errors


@pytest.fixture
def notes(tmp_path):
    folder = tmp_path / "notes"
    (folder / "work").mkdir(parents=True)
    (folder / ".hidden").mkdir()
    (folder / "home.md").write_text("Buy coffee.\n\nThe disk of the old laptop is full.\n", encoding="utf-8")
    (folder / "work" / "ops.txt").write_text("x\n" * 600 + "\n" + "Error E1234: Festplatte läuft über\n", encoding="utf-8")
    (folder / "work" / "photo.jpg").write_text("disk", encoding="utf-8")
    (folder / ".hidden" / "a.md").write_text("disk", encoding="utf-8")
    (folder / "empty.txt").write_text("", encoding="utf-8")
    return folder


def test_notes_search_follows_the_files(notes, tmp_path):
    def search(*words):
        return _run("notes_search.py", notes, *words, folder=tmp_path)

    assert search("disk") == (0, "home.md:3: The disk of the old laptop is full.\n", "")
    assert search("e1234", "läuft") == (0, "work/ops.txt:602: Error E1234: Festplatte läuft über\n", "")
    (notes / "home.md").write_text("Buy tea.", encoding="utf-8")
    assert search("disk") == (1, "", "nothing found\n")
    assert search("tea") == (0, "home.md:1: Buy tea.\n", "")
    (notes / "work" / "ops.txt").unlink()
    assert search("e1234") == (1, "", "nothing found\n")
    assert search("?!")[0] == 1
    assert _run("notes_search.py", notes / "nope", "x", folder=tmp_path)[0] == 2
    with vecwell.open(notes / ".vecwell-notes") as db:
        assert db.collection("words").count() == 1


def test_notes_search_with_an_embedding_function(notes):
    spec = importlib.util.spec_from_file_location("notes_search", PYTHON_FOLDER / "examples" / "notes_search.py")
    program = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(program)

    def embed(texts):
        return [[text.lower().count("e") + 0.5, text.count("x") + 0.5] for text in texts]

    hits = program.search_notes(str(notes), "xxxxxx", embed=embed)
    assert hits[0].id == "work/ops.txt:1" and hits[0].vector_score is not None
