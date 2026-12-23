"""A stopped comparison must go on without a measurement that is missing, counted twice, or made in an old folder."""
import argparse
import json
import pathlib
import tempfile
import unittest

from bench.compare.report import failures, latest, recall_cell
from bench.compare.run import Runner

JOB = {"round": 0, "data": "small", "parts": ["load", "search", "write"], "product": "qdrant", "variant": "default"}


class FakeRunner(Runner):
    """Writes a result line without a measurement. `stop_before` acts like a user who presses Ctrl-C."""

    stop_before = None

    def measure(self, entry, folder, program):
        if entry["part"] == self.stop_before:
            raise KeyboardInterrupt
        if entry["part"] == "load":
            folder.mkdir()  # fails if an old folder is still there
        self.save(entry, None, program, {"attempt": self.attempt})


class Resume(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.options = argparse.Namespace(data=pathlib.Path(folder.name) / "data", work=pathlib.Path(folder.name) / "work", out=pathlib.Path(folder.name) / "out", trial=True)
        self.options.work.mkdir()
        self.options.out.mkdir()

    def start(self, attempt: int, stop_before: str | None) -> list[tuple[str, int]]:
        runner = FakeRunner(self.options)
        runner.attempt, runner.stop_before = attempt, stop_before
        try:
            runner.run(JOB)
        except KeyboardInterrupt:
            pass
        lines = [json.loads(line) for line in runner.raw.read_text(encoding="utf-8").splitlines()]
        return [(line["part"], line["attempt"]) for line in latest(lines)]

    def test_a_stopped_job_is_measured_again_as_a_whole_and_counted_once(self):
        self.assertEqual(self.start(1, stop_before="write"), [("load", 1), ("search", 1)])
        self.assertEqual(self.start(2, stop_before=None), [("load", 2), ("search", 2), ("write", 2)])

    def test_a_failed_job_is_measured_again_and_the_failure_stays_in_the_report(self):
        FakeRunner(self.options).save({**JOB, "part": "load"}, None, [], {"failed": "no disk"})
        self.assertEqual(self.start(2, stop_before=None), [("load", 2), ("search", 2), ("write", 2)])
        lines = [json.loads(line) for line in (self.options.out / "raw.jsonl").read_text(encoding="utf-8").splitlines()]
        self.assertIn("no disk", failures(lines))

    def test_a_finished_job_is_not_measured_again(self):
        self.start(1, stop_before=None)
        self.assertEqual(self.start(2, stop_before=None), [("load", 1), ("search", 1), ("write", 1)])


class RecallCell(unittest.TestCase):
    def test_a_rate_counts_only_if_every_run_reached_the_recall(self):
        good, weak = [(0.90, 200.0), (0.99, 100.0)], [(0.90, 900.0), (0.93, 800.0)]
        self.assertIn("not reached", recall_cell([good, weak], lambda run: run, 0.95))
        self.assertNotIn("not reached", recall_cell([good, good], lambda run: run, 0.95))


if __name__ == "__main__":
    unittest.main()
