"""More than one thread, more than one process, and programs that end without a word."""
import os
import signal
import sys
import threading
import time

import pytest

import vecwell
from conftest import run_program, start_program

START = """
import os, signal, sys, threading, time, warnings
import vecwell
warnings.simplefilter("ignore", DeprecationWarning)  # Python 3.12 warns of a fork with threads
db = vecwell.open(sys.argv[1])
docs = db.create_collection("docs", dim=2, metric="dot", text="body", exist_ok=True)
docs.put({"id": "a", "vector": [1, 2], "text": "hello"})
"""


def program(code):
    import textwrap

    return START + textwrap.dedent(code)


def test_8_threads_write_and_search(docs):
    errors = []

    def work(number):
        try:
            for i in range(60):
                docs.put({"id": f"{number}-{i}", "vector": [number, i], "text": f"thread{number}"}, durability="os")
                assert docs.get(f"{number}-{i}").vector == [number, i]
                assert docs.search(text=f"thread{number}", k=100).expected == i + 1
                assert docs.search(vector=[1, 1], k=5).returned >= 1
                if i % 3 == 0:
                    assert docs.delete(f"{number}-{i}").deleted == 1
                    docs.put({"id": f"{number}-{i}", "vector": [number, i], "text": f"thread{number}"}, durability="os")
        except BaseException as error:
            errors.append(error)

    threads = [threading.Thread(target=work, args=(number,)) for number in range(8)]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()
    assert errors == []
    assert docs.count() == 480


def test_8_threads_with_put_many(docs):
    def work(number):
        docs.put_many({"id": f"{number}-{i}", "vector": [number, i]} for i in range(6000))

    threads = [threading.Thread(target=work, args=(number,)) for number in range(8)]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()
    assert docs.count() == 48_000


def test_other_threads_run_during_a_long_call(docs):
    docs.put_many({"id": str(i), "text": "word", "metadata": {"b": i}} for i in range(50_000))
    slow = {"or": [{"eq": ["b", -i]} for i in range(1, 1000)]}
    seconds = []

    def search():
        start = time.perf_counter()
        docs.search(text="word", filter=slow, time_limit_ms=1000)
        seconds.append(time.perf_counter() - start)

    thread = threading.Thread(target=search)
    longest = 0.0
    last = time.perf_counter()
    thread.start()
    while thread.is_alive():
        time.sleep(0.001)
        now = time.perf_counter()
        longest = max(longest, now - last)
        last = now
    assert seconds[0] > 0.2, "the search was too short for this test"
    assert longest < seconds[0] / 2


def test_close_while_other_threads_call(folder):
    db = vecwell.open(folder)
    docs = db.create_collection("docs", dim=2)
    ends = []

    def work():
        try:
            while True:
                docs.put({"id": "a", "vector": [1, 2]}, durability="os")
                docs.search(vector=[1, 2])
        except vecwell.Error as error:
            ends.append(str(error))

    threads = [threading.Thread(target=work) for _ in range(4)]
    for thread in threads:
        thread.start()
    time.sleep(0.2)
    db.close()
    for thread in threads:
        thread.join(20)
        assert not thread.is_alive()
    assert len(ends) == 4 and all("closed" in end or "not open" in end for end in ends), ends


def test_a_fork_gets_a_clear_error(folder):
    code, output, errors = run_program(
        program("""
        child = os.fork()
        if child == 0:
            for call in (db.stats, db.health, docs.count, lambda: docs.search(text="hello"), lambda: docs.put({"id": "b"}),
                         lambda: docs.put_many([{"id": "b"}]), db.flush):
                try:
                    call()
                    os._exit(1)
                except vecwell.InvalidArgument as error:
                    assert "is a fork of it" in str(error)
            db.close()  # does nothing: the database belongs to the parent
            try:
                vecwell.open(sys.argv[1])
                os._exit(2)
            except vecwell.Locked:
                pass
            with vecwell.open(sys.argv[1] + "-of-the-child") as own:
                own.create_collection("docs").put({"id": "c"})
            sys.exit(7)  # the normal end of a program, with all of its cleaning
        assert os.waitstatus_to_exitcode(os.waitpid(child, 0)[1]) == 7
        assert docs.put({"id": "b"}).inserted == 1
        assert docs.count() == 2
        db.close()
        """),
        folder,
    )
    assert (code, output, errors) == (0, "", "")


def test_a_fork_while_other_threads_work(folder):
    """A lock of the library may be held at the moment of the fork. The child must not wait for it."""
    code, output, errors = run_program(
        program("""
        stop = threading.Event()
        def work():
            while not stop.is_set():
                docs.put({"id": "a", "vector": [1, 2]}, durability="os")
        threads = [threading.Thread(target=work) for _ in range(4)]
        for thread in threads: thread.start()
        for _ in range(50):
            child = os.fork()
            if child == 0:
                try:
                    docs.count()
                except vecwell.InvalidArgument:
                    db.close()
                    del docs, db
                    os._exit(7)
                os._exit(1)
            assert os.waitstatus_to_exitcode(os.waitpid(child, 0)[1]) == 7
        stop.set()
        for thread in threads: thread.join()
        """),
        folder,
    )
    assert (code, output, errors) == (0, "", "")


def test_multiprocessing_cannot_take_the_database_along(db, docs):
    import copy
    import pickle

    for move, thing in ((pickle.dumps, db), (pickle.dumps, docs), (copy.copy, db), (copy.deepcopy, docs)):
        with pytest.raises(TypeError, match="Pass the folder"):
            move(thing)


def test_a_second_process_is_locked_out_and_hears_what_to_do(folder):
    owner = start_program(program("print('ready', flush=True); sys.stdin.read()"), folder, stdin=-1)
    try:
        assert owner.stdout.readline() == "ready\n"
        start = time.perf_counter()
        with pytest.raises(vecwell.Locked) as caught:
            vecwell.open(folder)
        assert time.perf_counter() - start < 1
        message = str(caught.value)
        assert str(owner.pid) in message and "Close the database there first" in message and "vecwell serve" in message
    finally:
        owner.communicate("")
    with vecwell.open(folder) as db:
        assert db.collection("docs").count() == 1


@pytest.mark.parametrize("end", [
    "pass",  # no close at all
    "sys.exit(0)",
    "x = [db]; x.append(x); del db, docs",  # the database is part of a circle
    "threading.Thread(target=lambda: [docs.search(text='hello') for _ in iter(int, 1)], daemon=True).start(); time.sleep(0.1)",
    "threading.Thread(target=lambda: [docs.put({'id': 'a'}) for _ in iter(int, 1)], daemon=True).start(); time.sleep(0.1)",
    "threading.Thread(target=lambda: (time.sleep(0.2), docs.put({'id': 'a'}))).start()",
    "docs.put_many(({'id': str(i), 'text': 'x' * 100} for i in range(20000)), durability='os')",
])  # fmt: skip
def test_a_database_that_nobody_closed_does_not_stop_the_end(folder, end):
    for _ in range(4 if "daemon=True" in end else 1):  # what a daemon thread does at the end is a race
        assert run_program(program(end), folder, seconds=20) == (0, "", "")
    with vecwell.open(folder) as db:
        assert db.collection("docs").get("a") is not None


def test_the_end_of_the_program_closes_every_open_database(folder):
    code, output, errors = run_program(
        program("""
        real = vecwell._library.close
        def close(handle):
            print("closing", flush=True)
            real(handle)
        vecwell._library.close = close
        second = vecwell.open(sys.argv[1])
        with vecwell.open(sys.argv[1] + "-2"):
            pass
        print("end", flush=True)
        """),
        folder,
    )
    assert (code, output.split(), errors) == (0, ["closing", "end", "closing", "closing"], "")


def test_a_close_that_fails_at_the_end_is_shown_and_the_others_are_closed(folder):
    code, output, errors = run_program(
        program("""
        second = vecwell.open(sys.argv[1] + "-2")
        def close(handle):
            print("closing", flush=True)
            raise vecwell.IoError("the disk is gone")
        vecwell._library.close = close
        """),
        folder,
    )
    assert output.split() == ["closing", "closing"]
    assert errors.count("vecwell.IoError: the disk is gone") == 2


def test_a_call_after_the_end_of_all_databases_is_an_error_and_does_not_hang(folder):
    code, output, errors = run_program(
        "import atexit; atexit.register(lambda: too_late())\n"  # registered first, so it runs last
        + program("""
        def too_late():
            try:
                docs.count()
            except vecwell.InvalidArgument as error:
                print(error)
        """),
        folder,
        seconds=20,
    )
    assert (code, errors) == (0, "") and "closed" in output


def test_ctrl_c_ends_a_purge_that_waits(folder):
    waiting = start_program(
        program("""
        signal.signal(signal.SIGINT, signal.default_int_handler)  # a shell switches it off after "&"
        real = db._call
        db._call = lambda name, body: {"target_seq": 10**9} if name == "admin/purge" else real(name, body)
        print("ready", flush=True)
        try:
            db.purge(wait=True)
        except KeyboardInterrupt:
            print("stopped")
        """),
        folder,
    )
    assert waiting.stdout.readline() == "ready\n"
    time.sleep(0.2)
    waiting.send_signal(signal.SIGINT)
    output, errors = waiting.communicate(timeout=10)
    assert (output, errors, waiting.returncode) == ("stopped\n", "", 0)


def test_ctrl_c_ends_put_many_after_a_complete_request(folder):
    writer = start_program(
        program("""
        signal.signal(signal.SIGINT, signal.default_int_handler)  # a shell switches it off after "&"
        docs.delete("a")
        print("ready", flush=True)
        try:
            docs.put_many({"id": f"{i:09}"} for i in range(10**9))
        except KeyboardInterrupt:
            rows = [row.id for row in docs.list_all()]
            assert rows == [f"{i:09}" for i in range(len(rows))] and len(rows) % vecwell._requests.MANY_ROWS == 0
            print("stopped")
        """),
        folder,
    )
    assert writer.stdout.readline() == "ready\n"
    time.sleep(0.3)
    writer.send_signal(signal.SIGINT)
    output, errors = writer.communicate(timeout=30)
    assert (output, errors, writer.returncode) == ("stopped\n", "", 0)


@pytest.mark.parametrize("wait", [0.05, 0.15, 0.3, 0.6])
@pytest.mark.parametrize("durability", ["disk", "os"])
def test_kill_9_in_the_middle_of_put_many(folder, wait, durability):
    """The generator prints a number when put_many() asks for the first row of a request. At this
    moment, the requests before it are confirmed."""
    code = program("""
        size = vecwell._requests.MANY_ROWS = 200
        def rows():
            for i in range(10**9):
                if i % size == 0:
                    print(i, flush=True)
                yield {"id": f"{i:09}", "vector": [i % 1000, 1], "text": f"word{i} " * 5, "metadata": {"i": i}}
        docs.delete("a")
        docs.put_many(rows(), durability=sys.argv[2])
        """)
    writer = start_program(code, folder, durability)
    assert writer.stdout.readline() == "0\n"
    time.sleep(wait)
    writer.send_signal(signal.SIGKILL)
    output, _ = writer.communicate()
    confirmed = int(([0] + output.splitlines())[-1])
    assert writer.returncode == -signal.SIGKILL
    with vecwell.open(folder) as db:
        docs = db.collection("docs")
        stored = [(row.id, row.vector, row.text, row.metadata["i"]) for row in docs.list_all(include=["vectors", "text", "metadata"])]
        assert len(stored) >= confirmed > 0
        assert len(stored) in (confirmed, confirmed + 200)  # the request that ran may be there, but only all of it
        assert stored == [(f"{i:09}", [i % 1000, 1], f"word{i} " * 5, i) for i in range(len(stored))]
        assert docs.search(text=f"word{confirmed - 1}")[0].id == f"{confirmed - 1:09}"


def test_a_program_of_a_failed_test_does_not_run_on(tmp_path):
    here = os.path.dirname(os.path.abspath(__file__))
    (tmp_path / "conftest.py").write_text(open(os.path.join(here, "conftest.py"), encoding="utf-8").read(), encoding="utf-8")
    (tmp_path / "test_fails.py").write_text(
        "from conftest import start_program\n"
        "def test_fails():\n"
        "    program = start_program('import time; time.sleep(600)')\n"
        "    open('pid', 'w').write(str(program.pid))\n"
        "    assert False\n"
    )
    code, output, _ = run_program("import pytest, sys; sys.exit(pytest.main(['-q', '-p', 'no:cacheprovider']))", cwd=str(tmp_path))
    assert code == 1 and "1 failed" in output
    with pytest.raises(ProcessLookupError):
        os.kill(int((tmp_path / "pid").read_text()), 0)
