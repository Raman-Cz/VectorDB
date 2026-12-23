"""A stopped comparison must go on without a measurement that is missing, counted twice, or made in an old folder."""
import argparse
import json
import pathlib
import sys
import tempfile
import unittest

from bench.compare.products.vecwell import share_without_graph
from bench.compare.report import correct, corrected, failures, latest, over_time, recall_cell
from bench.compare.run import MAIN_PRODUCTS, STAGES, VARIANTS, Runner, plan

JOB = {"round": 0, "data": "small", "parts": ["load", "search", "write"], "product": "qdrant", "variant": "default"}


class FakeRunner(Runner):
    """Writes a result line without a measurement. `stop_before` acts like a user who presses Ctrl-C."""

    stop_before = None

    def measure(self, entry, folder, keep=True):
        if entry["part"] == self.stop_before:
            raise KeyboardInterrupt
        if entry["part"] == "load":
            folder.mkdir()  # fails if an old folder is still there
        self.steps.append((entry["part"], folder.name))
        if keep:
            self.save(entry, None, 0.0, [], {"attempt": self.attempt, "had_folder": folder.exists()})


class WithFolders(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        place = {name: pathlib.Path(folder.name) / name for name in ("data", "work", "out", "hnswlib", "probe")}
        self.options = argparse.Namespace(**place, trial=True, glove="small", scifact="texts", rounds=2, seed=1, only=None, stages=list(STAGES))
        self.options.work.mkdir()
        self.options.out.mkdir()


class Resume(WithFolders):
    def start(self, attempt: int, stop_before: str | None) -> list[tuple[str, int]]:
        runner = FakeRunner(self.options)
        runner.attempt, runner.stop_before, runner.steps = attempt, stop_before, []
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
        FakeRunner(self.options).save({**JOB, "part": "load"}, None, 0.0, [], {"failed": "no disk"})
        self.assertEqual(self.start(2, stop_before=None), [("load", 2), ("search", 2), ("write", 2)])
        lines = [json.loads(line) for line in (self.options.out / "raw.jsonl").read_text(encoding="utf-8").splitlines()]
        self.assertIn("no disk", failures(lines))

    def test_a_disturbed_measurement_counts_as_failed(self):
        self.options.trial = False
        for part, during, counts in (("load", 14.9, True), ("load", 15.1, False), ("safety", 99.0, True)):
            FakeRunner(self.options).save({**JOB, "part": part}, 3.0, during, [], {"attempt": during})
            lines = [json.loads(line) for line in (self.options.out / "raw.jsonl").read_text(encoding="utf-8").splitlines()]
            self.assertEqual("failed" not in lines[-1], counts)
        self.assertIn("other programs used 15% of the processor", failures(lines))

    def test_a_finished_job_is_not_measured_again(self):
        self.start(1, stop_before=None)
        self.assertEqual(self.start(2, stop_before=None), [("load", 1), ("search", 1), ("write", 1)])


class Stages(WithFolders):
    def run_all(self, stages: list[str], stop_after: int | None = None) -> FakeRunner:
        self.options.stages = stages
        runner = FakeRunner(self.options)
        runner.attempt, runner.steps = 1, []
        runner.measure_hnswlib = lambda entry: runner.save(entry, None, 0.0, [], {})
        for job in plan(self.options)[:stop_after]:
            runner.run(job)
        return runner

    def test_the_first_stage_is_complete_without_the_others(self):
        jobs = plan(self.options)
        main = [job for job in jobs[: [job["stage"] for job in jobs].index("filter")]]
        for round_ in (0, 1):
            measured = {(job["product"], job["variant"]) for job in main if job["round"] == round_}
            self.assertEqual(measured, {(name, v) for name in MAIN_PRODUCTS for v in VARIANTS} | {("hnswlib-neon", "default")})
        self.assertEqual(main[-1]["round"], "again")
        self.assertEqual(jobs[-1]["round"], "end")

    def test_filters_and_writes_use_the_databases_of_the_first_stage(self):
        steps = [part for part, _ in self.run_all(["main", "filter", "write"]).steps]
        self.assertEqual(steps.count("load"), 2 * 6 + 2)  # 2 rounds with 6 products and settings, and the two repetitions
        self.assertEqual((steps.count("filter"), steps.count("write")), (12, 12))
        self.assertEqual(list(self.options.work.iterdir()), [])  # nothing stays after the writes

    def test_a_stage_alone_loads_its_databases_itself(self):
        steps = self.run_all(["write"]).steps
        self.assertEqual([part for part, _ in steps], ["load", "write"] * 12)
        self.assertTrue(all(name.endswith(".used") for part, name in steps if part == "write"))

    def test_a_database_that_was_written_to_is_not_used_again(self):
        job = {**JOB, "parts": ["write"]}
        used = self.options.work / "qdrant-default-0.used"
        used.mkdir()  # a run that was stopped during the writes leaves this
        (used / "rows").write_text("written by the stopped run", encoding="utf-8")
        runner = FakeRunner(self.options)
        runner.attempt, runner.steps = 1, []
        runner.run(job)
        self.assertEqual([part for part, _ in runner.steps], ["load", "write"])


class PrivatePaths(WithFolders):
    def test_no_path_of_the_user_gets_into_a_result_file(self):
        runner = FakeRunner(self.options)
        runner.save({**JOB, "part": "load"}, None, 0.0, [sys.executable, str(self.options.data / "glove"), str(pathlib.Path.home() / "x")],
                    {"failed": f"no file {self.options.work}/qdrant"})
        written = runner.raw.read_text(encoding="utf-8")
        self.assertIn("<work>/qdrant", written)
        for private in (str(pathlib.Path.home()), str(self.options.work), sys.prefix):
            self.assertNotIn(private, written)


def measured(part: str, round_, rate: float) -> dict:
    line = {**JOB, "part": part, "round": round_, "settled_s": rate, "rows_without_index": 7}
    return {**line, "search": [{"clients": 1, "effort": 10, "rate": rate}]}


class OverTime(unittest.TestCase):
    def test_a_repeated_round_stands_where_it_was_measured(self):
        lines = [measured(part, when, rate) for when, rate in ((0, 1.0), (1, 2.0), ("end", 3.0), (0, 4.0)) for part in ("load", "search")]
        table = over_time(latest(lines))
        self.assertIn("| What | round 1 | end of the last stage | round 0 |", table)
        self.assertIn("queries per second | 2 | 3 | 4 |", table)

    def test_only_rounds_with_a_load_and_a_search_count(self):
        lines = [measured("load", 0, 1.0), measured("load", "end", 2.0), measured("search", "end", 2.0)]
        self.assertIn("| What | end of the last stage |", over_time(lines))
        self.assertEqual(over_time(lines[:2]), "")
        self.assertEqual(over_time([measured("load", 0, 1.0), measured("search", 0, 1.0)]), "")


class Corrections(unittest.TestCase):
    right = {**JOB, "part": "load", "values": {"rows_without_index": 9001}, "reason": "the estimate forgot a segment"}

    def test_a_correction_changes_one_line_and_is_listed(self):
        lines = correct([measured("load", 0, 1.0), measured("load", 1, 1.0)], [self.right])
        self.assertEqual([line["rows_without_index"] for line in lines], [9001, 7])
        self.assertIn("rows_without_index: 9,001 |", corrected([self.right]))
        self.assertEqual(corrected([self.right, {**self.right, "round": 1}]).count("the estimate forgot a segment"), 1)
        self.assertEqual(corrected([]), "")

    def test_a_correction_that_fits_no_line_or_comes_twice_is_an_error(self):
        for lines, corrections in (([measured("load", 1, 1.0)], [self.right]), ([measured("load", 0, 1.0)], [self.right] * 2)):
            with self.assertRaises(ValueError):
                correct(lines, corrections)


class RowsWithoutGraph(unittest.TestCase):
    def test_the_smallest_segments_are_the_ones_without_a_graph(self):
        with tempfile.TemporaryDirectory() as name:
            folder = pathlib.Path(name)
            self.assertEqual(share_without_graph(folder, 0), 0.0)
            for file, size in (("3.seg", 700), ("5.seg", 100), ("7.seg", 200), ("8.graph", 5000)):
                (folder / file).write_bytes(bytes(size))
            self.assertEqual([share_without_graph(folder, n) for n in (0, 1, 2, 3)], [0.0, 0.1, 0.3, 1.0])


class RecallCell(unittest.TestCase):
    def test_a_rate_counts_only_if_every_run_reached_the_recall(self):
        good, weak = [(0.90, 200.0), (0.99, 100.0)], [(0.90, 900.0), (0.93, 800.0)]
        self.assertIn("not reached", recall_cell([good, weak], lambda run: run, 0.95))
        self.assertNotIn("not reached", recall_cell([good, good], lambda run: run, 0.95))


if __name__ == "__main__":
    unittest.main()
