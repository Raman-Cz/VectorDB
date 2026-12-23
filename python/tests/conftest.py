"""What all tests share. They run against the package that Python finds: the sources with
VECWELL_LIBRARY, or an installed wheel."""
import os
import pathlib
import subprocess
import sys
import textwrap

import pytest

import vecwell

PYTHON_FOLDER = pathlib.Path(__file__).resolve().parent.parent


@pytest.fixture
def folder(tmp_path):
    return tmp_path / "db"


@pytest.fixture
def db(folder):
    with vecwell.open(folder) as database:
        yield database


@pytest.fixture
def docs(db):
    return db.create_collection("docs", dim=2, metric="dot", text="body", fields={"tenant": "string", "year": "int"})


_started = []


@pytest.fixture(autouse=True)
def no_program_outlives_its_test():
    """A test can fail while its program still waits. Without this, the program would run for ever."""
    yield
    while _started:
        program = _started.pop()
        if program.poll() is None:
            program.kill()
            program.communicate()


def start_program(code, *arguments, **options):
    """Starts another Python with this code. Its own package path is the same as ours."""
    environment = dict(os.environ, PYTHONPATH=os.pathsep.join(filter(None, sys.path)))
    command = [sys.executable, "-c", textwrap.dedent(code), *map(str, arguments)]
    program = subprocess.Popen(
        command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True, env=environment, **options
    )
    _started.append(program)
    return program


def run_program(code, *arguments, seconds=60, **options):
    """Runs the code to its end: (exit code, output, errors). A program that hangs fails the test."""
    program = start_program(code, *arguments, **options)
    try:
        output, errors = program.communicate(timeout=seconds)
    except subprocess.TimeoutExpired:
        program.kill()
        program.communicate()
        raise AssertionError(f"the program did not end within {seconds} seconds") from None
    return program.returncode, output, errors
