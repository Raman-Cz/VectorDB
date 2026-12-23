#!/usr/bin/env python3
"""Checks the tests of the Python package: puts one known bug into a copy of the package, and at least
one test must fail (docs/CODE_RULES.md rule 14). The package itself has no hooks for this, because
users get its sources.

    VECWELL_LIBRARY=build/fast/libvecwell.dylib python tools/planted_python_bugs.py [name pattern]

This Python needs pytest and numpy. The exit code is 0 only if every bug was noticed.
"""
import os
import pathlib
import re
import shutil
import signal
import subprocess
import sys
import tempfile
from typing import NamedTuple

# A bug can make a test wait for ever. A busy machine can also be too slow, so the output says which bugs
# were only noticed by this limit.
LIMIT = 300  # seconds

PYTHON = pathlib.Path(__file__).resolve().parent.parent / "python"


class Bug(NamedTuple):
    name: str
    file: str
    right: str  # occurs exactly once in the file
    wrong: str
    tests: str  # the test files that must notice it


BUGS = [
    Bug("relative_path", "_database.py", "return os.path.realpath(path)", "return path", "database"),
    Bug("damaged_folder_is_true", "_answers.py", "return self.ok ", "return True ", "database"),
    Bug("zero_byte_in_path", "_database.py", ' or "\\0" in path', "", "database"),
    Bug("exist_ok_ignores_differences", "_database.py", "if difference:", "if False:", "database"),
    Bug("purge_does_not_wait", "_database.py", "            self._wait_for_purge(target)", "            pass", "database processes"),
    Bug("purge_ignores_failed_work", "_database.py", "> ERROR_MUST_LAST", "> 1e9", "database"),
    Bug("purge_fails_at_the_first_error", "_database.py", "> ERROR_MUST_LAST", ">= 0", "database"),
    Bug("purge_adds_up_short_errors", "_database.py", "                no_error_at = time.monotonic()", "                pass", "database"),
    Bug("purge_reports_an_old_merge", "_database.py", 'raise _purge_failed(purge["error"])', 'raise _purge_failed(stats["job_error"] or "")', "database"),
    Bug("lost_folder_is_read_only", "_database.py", 'if stats["state"] == "read_only" else NotFound', "", "database"),
    Bug("purge_ignores_read_only", "_database.py", 'if stats["state"] != "ready":', "if target < 0:", "database"),
    Bug("fork_not_checked", "_database.py", "if os.getpid() != self._process:\n            raise", "if False:\n            raise", "processes"),
    Bug("child_closes_for_the_parent", "_database.py", "if os.getpid() != self._process:\n            return", "if False:\n            return", "processes"),
    Bug("nobody_closes_at_the_end", "_database.py", "            database.close()", "            pass", "processes"),
    Bug("nobody_closes_a_lost_database", "_database.py", "free for others\n            self.close()", "free for others\n            pass", "database"),
    Bug("close_hides_the_first_error", "_database.py", "            if error is None:\n", "            if True:\n", "database"),
    Bug("nobody_hears_of_a_failed_close", "_database.py", "            if error is None:\n                raise", "            if error is None:\n                pass", "database"),
    Bug("closed_twice", "_database.py", "handle, self._handle = self._handle, 0", "handle = self._handle", "database"),
    Bug("daemon_threads_fail_at_the_end", "_library.py", "while _program_ends.is_set()", "while False", "processes"),
    Bug("every_thread_is_held_at_the_end", "_library.py", " and threading.current_thread().daemon", "", "processes"),
    Bug("database_can_be_copied", "_database.py", "def __reduce__", "def _reduce", "processes"),
    Bug("closed_is_not_checked", "_database.py", "if handle == 0:\n            _library", "if False:\n            _library", "database"),
    Bug("locked_without_hint", "_database.py", "except Locked as error:", "except ZeroDivisionError as error:", "processes"),
    Bug("damaged_without_hint", "_database.py", "except Damaged as error:", "except ZeroDivisionError as error:", "errors"),
    Bug("global_lock_is_kept", "_library.py", "ctypes.CDLL(path)", "ctypes.PyDLL(path)", "processes"),
    Bug("error_is_an_answer", "_library.py", "if result != _OK:", "if False:", "errors"),
    Bug("one_id_is_many_letters", "_collection.py", "[value] if isinstance(value, str) else list(value)", "list(value)", "rows"),
    Bug("all_rows_read_before_the_refusal", "_collection.py", "if position == MAX_ROWS:", "if False:", "errors"),
    Bug("no_warning_of_unknown_fields", "_collection.py", "self._warn_of_unknown_fields(hits.unknown_fields)", "pass", "search"),
    Bug("a_warning_each_time", "_collection.py", "heard.update(", "list(", "search"),
    Bug("warning_shows_our_own_line", "_collection.py", "stacklevel=3", "stacklevel=2", "search"),
    Bug("list_hides_unknown_fields", "_collection.py", "warn_of_unknown_fields(page.unknown_fields)\n        return page\n", "page\n        return page\n", "rows"),
    Bug("list_all_hides_unknown_fields", "_collection.py", "warn_of_unknown_fields(page.unknown_fields)\n            yield", "page\n            yield", "rows"),
    Bug("count_hides_unknown_fields", "_collection.py", "warn_of_unknown_fields(page.unknown_fields)\n        return page.total", "page\n        return page.total", "rows"),
    Bug("no_warning_of_a_short_report", "_collection.py", 'if quality["stopped_early"] and', "if False and", "search"),
    Bug("set_replaces_the_row", "_library.py", '"rows/set": _c.vecwell_set_vectors', '"rows/set": _c.vecwell_put_vectors', "rows"),
    Bug("no_warning_of_the_stop", "_collection.py", "if hits.stopped_early and", "if False and", "search"),
    Bug("list_all_ends_after_a_page", "_collection.py", "if page.next is None:", "if True:", "rows"),
    Bug("dry_run_not_sent", "_collection.py", '"dry_run": dry_run}', '"dry_run": False}', "rows"),
    Bug("missing_part_is_none", "_answers.py", "if name not in self._parts:", "if False:", "rows"),
    Bug("one_of_several_texts", "_answers.py", "if len(values) > 1:", "if False:", "rows"),
    Bug("not_exact_is_not_shown", "_answers.py", '"exact" if self.exact else "NOT EXACT"', '"exact"', "search"),
    Bug("nan_is_sent", "_requests.py", "allow_nan=False", "allow_nan=True", "errors"),
    Bug("vector_of_letters", "_requests.py", "isinstance(vector, (str, bytes, bytearray, AnyMapping, set, frozenset))", "False", "errors"),
    Bug("matrix_becomes_flat", "_requests.py", "if values.ndim != 1:", "if False:", "numpy"),
    Bug("other_array_types", "_requests.py", 'if values.dtype.kind not in "fiu":', "if False:", "numpy"),
    Bug("float64_bytes_as_float32", "_requests.py", "values.astype(numpy.float32).tobytes()", "values.tobytes()", "numpy"),
    Bug("numpy_loaded_for_everybody", "_requests.py", 'sys.modules.get("numpy")', '__import__("numpy")', "numpy"),
    Bug("zero_byte_ends_a_field_name", "_requests.py", ' and "\\0" not in field', "", "errors"),
    Bug("vectors_lost_in_mixed_rows", "_requests.py", "_complete_text(row, i) for i, row", "row.text for i, row", "many"),
    Bug("row_counted_from_the_request", "_requests.py", "error.row += self.first", "pass", "many"),
    Bug("size_of_a_request_ignored", "_requests.py", " or self.size >= MANY_BYTES", "", "many"),
    Bug("last_request_not_sent", "_many.py", "if self._waiting.rows or not self._total:", "if not self._total:", "many"),
    Bug("no_split_after_too_large", "_many.py", "if len(request.rows) < 2:", "if True:", "many"),
    Bug("too_large_row_not_named", "_many.py", "error.row = request.first", "pass", "many"),
    Bug("second_half_first", "_many.py", "in request.halves()", "in reversed(request.halves())", "many"),
    Bug("stored_counts_too_much", "_many.py", "error.stored = self._stored", "error.stored = self._stored + len(self._waiting.rows)", "many"),
    Bug("unknown_rows_not_named", "_many.py", "isinstance(error, (OutcomeUnknown, Internal))", "False", "many errors"),
    Bug("counts_of_the_last_request_only", "_many.py", "if key in self._total:", "if False:", "many"),
    Bug("many_confirms_before_the_write", "_many.py", "if self._waiting.is_full():", "if len(self._waiting.rows) > 10**9:", "many processes"),
]  # fmt: skip


def check_that_the_bugs_fit() -> None:
    for bug in BUGS:
        count = (PYTHON / "vecwell" / bug.file).read_text(encoding="utf-8").count(bug.right)
        if count != 1:
            sys.exit(f"{bug.name}: the text {bug.right!r} occurs {count} times in {bug.file}")


def try_bug(bug: Bug, folder: pathlib.Path) -> str:
    """Returns "noticed", "noticed, no end" or "NOT NOTICED"."""
    package = folder / "vecwell"
    shutil.rmtree(package, ignore_errors=True)
    shutil.copytree(PYTHON / "vecwell", package, ignore=shutil.ignore_patterns("__pycache__"))
    source = package / bug.file
    source.write_text(source.read_text(encoding="utf-8").replace(bug.right, bug.wrong), encoding="utf-8")
    tests = [str(PYTHON / "tests" / f"test_{name}.py") for name in bug.tests.split()]
    environment = dict(os.environ, PYTHONPATH=str(folder), PYTHONDONTWRITEBYTECODE="1")
    command = [sys.executable, "-m", "pytest", "-x", "-q", "-p", "no:cacheprovider", f"--basetemp={folder / 'tests'}", *tests]
    # A group of its own: some tests start programs, and these must end together with pytest.
    run = subprocess.Popen(command, env=environment, cwd=folder, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, start_new_session=True)
    try:
        output, _ = run.communicate(timeout=LIMIT)
    except subprocess.TimeoutExpired:
        os.killpg(run.pid, signal.SIGKILL)
        run.communicate()
        return "noticed, no end"
    if run.returncode not in (0, 1) and b"rror" not in output:
        sys.exit(f"{bug.name}: pytest did not run:\n{output.decode()}")
    return "noticed" if run.returncode != 0 else "NOT NOTICED"


def main() -> int:
    if "VECWELL_LIBRARY" not in os.environ:
        sys.exit("set VECWELL_LIBRARY to the library")
    check_that_the_bugs_fit()
    os.environ["VECWELL_LIBRARY"] = os.path.abspath(os.environ["VECWELL_LIBRARY"])
    pattern = sys.argv[1] if len(sys.argv) > 1 else "."
    missed = 0
    chosen = [bug for bug in BUGS if re.search(pattern, bug.name)]
    with tempfile.TemporaryDirectory() as folder:
        for bug in chosen:
            result = try_bug(bug, pathlib.Path(folder))
            missed += result == "NOT NOTICED"
            print(f"{result:15} {bug.name}", flush=True)
    print(f"{len(chosen)} planted bugs, {missed} not noticed")
    return 1 if missed or not chosen else 0


if __name__ == "__main__":
    sys.exit(main())
