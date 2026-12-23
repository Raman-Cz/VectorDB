"""Runs the whole comparison: every product, both settings, several rounds, in a random order.

  python -m bench.compare.run --data <folder with glove and scifact> --work <empty folder> --out bench/results/<date>
  python -m bench.compare.run --trial ...      small and quick, on a busy machine. The numbers mean nothing

Stages, in this order (--stages takes some of them):
  main    load and search without a filter: vecwell, Qdrant, and hnswlib as the lower line
  filter  the same databases, searches with a filter
  write   the same databases, single rows
  others  all of this for Chroma and LanceDB
  hybrid  ranking quality with words and vectors, all products
  safety  the sync calls of 100 writes, all products
After each stage the report is complete for this stage. The full databases stay in --work for the next stages.

Every measurement is a new process and a new line in <out>/raw.jsonl. After a stop, the same command
goes on where it ended, and repeats what failed. The report still lists each failure.
A result file is only written on a quiet machine: before each measurement this waits until other
programs use less than 15% of the processor, and it stops if they do not. If other programs used more
than that during a measurement, the measurement counts as failed. The same command then repeats it.
"""
import argparse
import json
import os
import pathlib
import random
import shutil
import subprocess
import sys
import time

from bench.common import machine
from bench.common.dataset import DataSet
from bench.common.scores import rate_at_recall
from bench.common.servers import REPOSITORY
from bench.compare.products import PRODUCTS

HNSWLIB_EFFORTS = (10, 20, 40, 80, 160, 320, 640)
MAIN_PRODUCTS = ("vecwell-server", "vecwell-library", "qdrant")
VARIANTS = ("default", "tuned")
STAGES = ("main", "filter", "write", "others", "hybrid", "safety")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--data", type=pathlib.Path, required=True)
    parser.add_argument("--work", type=pathlib.Path, required=True, help="databases and logs. Deleted after each product")
    parser.add_argument("--out", type=pathlib.Path, required=True)
    parser.add_argument("--glove", default="glove")
    parser.add_argument("--scifact", default="scifact")
    parser.add_argument("--hnswlib", type=pathlib.Path, help="the program built from hnswlib_search.cpp")
    parser.add_argument("--probe", type=pathlib.Path, help="the library built from sync_probe.c")
    parser.add_argument("--stages", nargs="*", choices=STAGES, default=list(STAGES))
    parser.add_argument("--rounds", type=int, default=3)
    parser.add_argument("--seconds", type=float, default=3.0)
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--only", nargs="*", help="products to run, for example: qdrant vecwell-server")
    parser.add_argument("--trial", action="store_true")
    options = parser.parse_args()
    if options.trial and (REPOSITORY / "bench/results").resolve() in options.out.resolve().parents:
        sys.exit("a trial must not write into bench/results")
    options.out.mkdir(parents=True, exist_ok=True)
    options.work.mkdir(parents=True, exist_ok=True)
    runner = Runner(options)
    glove = DataSet(options.data / options.glove)
    for limit in glove.filters().values():
        glove.worst_right_scores(limit)  # needs much memory and time, so it must not happen inside of a measurement
    jobs = plan(options)
    for job, following in zip(jobs, [*jobs[1:], None]):
        runner.run(job)
        if following is None or following["stage"] != job["stage"]:
            print(f"--- stage {job['stage']} is complete at {time.strftime('%H:%M')}. For its tables: "
                  f"python -m bench.compare.report {options.out}", flush=True)


def plan(options) -> list[dict]:
    """All measurements in their order. The seed gives the order inside of a stage, so it can be repeated.

    The most important stage comes first, and each stage is complete without the later ones. Inside of a
    stage, each round measures every product once, so a run that is stopped early has fewer rounds, not
    fewer products."""
    order = random.Random(options.seed)
    chosen = [name for name in PRODUCTS if not options.only or name in options.only]
    main = [(name, variant) for name in chosen if name in MAIN_PRODUCTS for variant in VARIANTS]
    others = [(name, variant) for name in chosen if name not in MAIN_PRODUCTS for variant in VARIANTS]
    everyone = main + others

    def rounds(subjects: list[tuple[str, str]], parts: list[str], data: str = options.glove, more: tuple = ()) -> list[dict]:
        jobs = []
        for round_ in range(options.rounds):
            entries = [{"product": name, "variant": variant, "parts": parts} for name, variant in subjects] + list(more)
            order.shuffle(entries)
            jobs += [{"round": round_, "data": data, **entry} for entry in entries]
        return jobs

    lower_line = ({"product": "hnswlib-neon", "variant": "default", "parts": ["search"]},) if options.hnswlib else ()
    stages = {
        "main": rounds(main, ["load", "search"], more=lower_line),
        "filter": rounds(main, ["filter"]),
        "write": rounds(main, ["write"]),
        "others": rounds(others, ["load", "search", "filter", "write"]),
        "hybrid": rounds(everyone, ["hybrid"], options.scifact),
        "safety": [{"round": 0, "data": options.glove, "parts": ["safety"], "product": name, "variant": variant}
                   for name, variant in everyone if options.probe],
    }
    # The first product again, at the end of the first stage and at the end of everything. If it is slower
    # then, the machine got warm, and the numbers before it are in doubt.
    first = next((job for job in stages["main"] if "load" in job["parts"]), None)
    if first:
        stages["main"].append({**first, "round": "again"})
    jobs = [{**job, "stage": stage} for stage in STAGES if stage in options.stages for job in stages[stage]]
    if first and "main" in options.stages and len(options.stages) > 1:
        jobs.append({**first, "round": "end", "stage": "end"})
    return jobs


def needed_later(job: dict) -> bool:
    """The stages "filter" and "write" use the databases of "main"."""
    return job["parts"] in (["load", "search"], ["filter"]) and job["round"] not in ("again", "end")


class Runner:
    def __init__(self, options):
        self.options = options
        self.raw = options.out / "raw.jsonl"
        self.done = set()
        if self.raw.exists():
            lines = [json.loads(line) for line in self.raw.read_text(encoding="utf-8").splitlines()]
            self.done = {self.key(line) for line in lines if "failed" not in line}
        head = {"vecwell_commit": machine.commit_of(REPOSITORY),
                "options": {k: str(v) for k, v in vars(options).items()}, "trial": options.trial, "machine": machine.facts(),
                "packages": subprocess.run(["uv", "pip", "freeze", "--python", sys.executable], capture_output=True, text=True,
                                           check=False).stdout.splitlines()}
        name = f"machine-{head['machine']['time'].replace(':', '')}.json"  # one file for each start
        (options.out / name).write_text(self.public(json.dumps(head, indent=1)), encoding="utf-8")

    def public(self, text: str) -> str:
        folders = {"out": self.options.out, "work": self.options.work, "data": self.options.data, "python": pathlib.Path(sys.prefix),
                   "hnswlib": self.options.hnswlib, "probe": self.options.probe, "repository": REPOSITORY}
        return machine.without_private_paths(text, {name: folder for name, folder in folders.items() if folder})

    @staticmethod
    def key(entry: dict) -> tuple:
        return entry["round"], entry["data"], entry["part"], entry["product"], entry["variant"]

    def run(self, job: dict) -> None:
        folder = self.options.work / f"{job['product']}-{job['variant']}-{job['round']}"
        entries = [{**{k: v for k, v in job.items() if k not in ("parts", "stage")}, "part": part} for part in job["parts"]]
        if all(self.key(entry) in self.done for entry in entries):
            return
        if job["product"] == "hnswlib-neon":
            self.measure_hnswlib(entries[0])
            return
        # A job that loads and was stopped starts again from its first part. The report then takes the last
        # line of each part. The other jobs need a folder of an earlier stage. If it is gone, it is loaded again.
        if "load" in job["parts"]:
            self.remove(folder)
        elif job["data"] == self.options.glove and job["parts"] != ["safety"] and not folder.exists():
            self.measure({**entries[0], "part": "load"}, folder, keep=False)
        for entry in entries:
            if entry["part"] == "write" and folder.exists():  # after a stop, the new name says: this one is used up
                used = folder.with_name(folder.name + ".used")
                shutil.rmtree(used, ignore_errors=True)
                folder = folder.rename(used)
            self.measure(entry, folder)
        if not needed_later(job):
            self.remove(self.options.work / f"{job['product']}-{job['variant']}-{job['round']}")

    def remove(self, folder: pathlib.Path) -> None:
        """The folder, and all that belongs to it: name.log, name.used, name.snapshots."""
        for path in [folder, *self.options.work.glob(f"{folder.name}.*")]:
            if path.is_dir():
                shutil.rmtree(path)
            else:
                path.unlink(missing_ok=True)

    def measure(self, entry: dict, folder: pathlib.Path, keep: bool = True) -> None:
        answer = self.options.work / "answer.json"
        answer.unlink(missing_ok=True)
        command = [sys.executable, "-m", "bench.compare.measure", entry["part"], "--product", entry["product"], "--variant", entry["variant"],
                   "--data", str(self.options.data / entry["data"]), "--folder", str(folder), "--out", str(answer),
                   "--seconds", str(self.options.seconds)]
        environment = dict(os.environ)
        if entry["part"] == "safety":
            calls = self.options.work / "calls.txt"
            calls.unlink(missing_ok=True)
            environment |= {"SYNC_PROBE_OUT": str(calls), "DYLD_INSERT_LIBRARIES": str(self.options.probe.resolve())}
        use = self.wait(entry)
        start, others = time.monotonic(), machine.OtherPrograms()
        ended = subprocess.run(command, env=environment, capture_output=True, text=True, check=False)
        during = others.percent()
        entry = {**entry, "wall_s": round(time.monotonic() - start, 1)}  # to plan the next run, not a result
        result = json.loads(answer.read_text(encoding="utf-8")) if answer.exists() else {"failed": ended.stderr[-3000:]}
        if keep:
            self.save(entry, use, during, command, result)

    def measure_hnswlib(self, entry: dict) -> None:
        """Only the graph search, without any database around it: the time that a graph search needs at least."""
        data = DataSet(self.options.data / entry["data"])
        paths = {name: self.options.work / f"hnswlib.{name}" for name in ("rows", "queries", "found")}
        data.rows.tofile(paths["rows"])
        data.queries.tofile(paths["queries"])
        command = [str(self.options.hnswlib), str(paths["rows"]), str(paths["queries"]), str(paths["found"]), str(data.dim),
                   str(self.options.seconds), *map(str, HNSWLIB_EFFORTS)]
        use = self.wait(entry)
        start, others = time.monotonic(), machine.OtherPrograms()
        ended = subprocess.run(command, capture_output=True, text=True, check=False)
        during = others.percent()
        entry = {**entry, "wall_s": round(time.monotonic() - start, 1)}
        if ended.returncode != 0:
            self.save(entry, use, during, command, {"failed": ended.stderr[-3000:]})
            return
        lines = [json.loads(line) for line in ended.stdout.splitlines()]
        points = [line for line in lines if "effort" in line]
        found = _read_numbers(paths["found"]).reshape(len(HNSWLIB_EFFORTS), len(data.queries), -1)
        for point in points:
            answers = found[HNSWLIB_EFFORTS.index(point["effort"]["ef"])]
            recalls = data.recalls({q: rows.tolist() for q, rows in enumerate(answers)}, None)
            point["recall"] = sum(recalls) / len(recalls)
        self.save(entry, use, during, command, {"build": lines[0], "search": points})
        for path in paths.values():
            path.unlink()

    def wait(self, entry: dict) -> float | None:
        machine.stop_if_disk_is_nearly_full(self.options.work)
        print(f"round {entry['round']}: {entry['data']} {entry['part']} {entry['product']} {entry['variant']}", flush=True)
        return None if self.options.trial else machine.wait_for_quiet()

    def disturbed(self, part: str, during: float) -> bool:
        """"safety" only counts calls, and no other program can change their number."""
        return not self.options.trial and part != "safety" and during > machine.QUIET_PERCENT

    def save(self, entry: dict, use: float | None, during: float, command: list[str], result: dict) -> None:
        if self.disturbed(entry["part"], during) and "failed" not in result:
            result = {"failed": f"disturbed: other programs used {during:.0f}% of the processor during this measurement"}
        if "failed" in result:
            print(f"  FAILED: {result['failed'].strip().splitlines()[-1:]}", flush=True)
        line = {**result, **entry, "other_programs_percent": use, "other_programs_percent_during": round(during, 1), "trial": self.options.trial, "command": " ".join(command)}
        with open(self.raw, "a", encoding="utf-8") as file:
            file.write(self.public(json.dumps(line, default=str)) + "\n")
        if points := [(p["recall"], p["rate"]) for p in result.get("search", []) if p["clients"] == 1]:
            print(f"  at recall 0.95, 1 client: {rate_at_recall(points, 0.95)}", flush=True)


def _read_numbers(path: pathlib.Path):
    import numpy as np

    return np.fromfile(path, dtype=np.int32)


if __name__ == "__main__":
    main()
