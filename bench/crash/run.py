"""Kills a server with kill -9 at random times, again and again, and checks after each restart that every
confirmed write is there. The client is the same for vecwell, Qdrant and Chroma.

  python -m bench.crash.run --product qdrant --kills 200 --work <empty folder> --out <file.jsonl> [--seed 1]
  python -m bench.crash.run --plant missing ...      tests the checker: it changes the data behind its back
  python -m bench.crash.run --gentle ...             the control: Ctrl-C instead of kill -9, and all else is equal.
                                                     A problem that comes here too does not come from the crash

What this shows: what is there after a crash of the PROCESS. The system still writes its cache to the
disk, so this is weaker than a power cut and says nothing about one.

One line of the output is one kill. For the first 3 runs with a problem, --work keeps the log, the folder, and
"<folder>.as-killed": a clone from the moment after the kill, before any restart touched it. The seed repeats
the plan of the run (what is written, and for how long). The exact moment inside of the server is still random.
"""
import argparse
import datetime
import json
import math
import pathlib
import random
import shutil
import sys
import threading
import time

import psutil

from bench.common.http_client import HttpError
from bench.common.machine import clone_folder, facts, stop_if_disk_is_nearly_full, without_private_paths
from bench.crash.ledger import DELETED, Ledger, Write
from bench.crash.stores import STORES, Store

WRITERS = 4
KILLS_IN_ONE_FOLDER = 20  # old files, merges and index builds only exist after some restarts
SHORTEST_RUN, LONGEST_RUN = 0.02, 3.0  # seconds of writing before the kill
SHARE_OF_KILLS_AT_START = 0.15  # these kills hit the server while it opens the folder
KEPT_CASES = 3  # damaged folders to keep
PLANTS = ("missing", "changed", "returned", "invented")


class Writer(threading.Thread):
    """Writes until the server dies. It only uses ids of its own: number, number + WRITERS, ..."""

    def __init__(self, number: int, store: Store, ledger: Ledger, seed: int, next_id: int):
        super().__init__()
        self.number, self.store, self.ledger = number, store, ledger
        self.random = random.Random(seed)
        self.next_id = next_id
        self.mine = {row: version for row, version in ledger.confirmed.items() if row % WRITERS == number}
        self.refused = None

    def run(self) -> None:
        client = self.store.client()
        while True:
            write = self.choose()
            self.ledger.sent(self.number, write)
            try:
                self.send(client, write)
            except HttpError as error:  # the server lives and says no. The outcome is open, so stop here
                self.refused = str(error)
                return
            except OSError:  # the kill
                return
            self.ledger.confirm(self.number)
            self.mine.update(write.rows)

    def choose(self) -> Write:
        """70% new rows, 15% new versions of old rows, 15% deletes. Half of all requests have one row."""
        count = self.random.choice((1, 1, 1, 1, 1, self.random.randint(2, 50), self.random.randint(2, 50), self.random.randint(2, 50), 200, 200))
        kind = self.random.random()
        alive = [row for row, version in self.mine.items() if version is not DELETED] if kind >= 0.7 else []
        if not alive:
            rows = range(self.next_id, self.next_id + count * WRITERS, WRITERS)
            self.next_id = rows[-1] + WRITERS
            return Write({row: 1 for row in rows})
        chosen = self.random.sample(alive, min(count, len(alive)))
        return Write({row: self.mine[row] + 1 for row in chosen}) if kind < 0.85 else Write({row: DELETED for row in chosen})

    def send(self, client, write: Write) -> None:
        if DELETED in write.rows.values():
            self.store.delete(client, list(write.rows))
        else:
            self.store.put(client, write.rows)


class CrashRun:
    def __init__(self, options):
        self.options = options
        self.random = random.Random(options.seed)
        self.store_type = STORES[options.product]
        self.kills = 0
        self.folders = 0
        self.cases = 0
        self.out = open(options.out, "a", encoding="utf-8")

    def run(self) -> None:
        while self.kills < self.options.kills:
            self.folders += 1
            self.use_one_folder(self.options.work / f"{self.options.product}-{self.options.seed}-{self.folders}")

    def use_one_folder(self, folder: pathlib.Path) -> None:
        stop_if_disk_is_nearly_full(self.options.work)
        store = self.store_type(folder)
        store.server.start()
        store.create()
        if self.folders == 1:
            self.write({"product": store.name, "version": store.version(), "setting": store.setting, "seed": self.options.seed,
                        "ended_with": "Ctrl-C (control)" if self.options.gentle else "kill -9", "writers": WRITERS, "planted": self.options.plant, "machine": facts(),
                        "repeat": f"python -m bench.crash.run --product {store.name} --kills {self.options.kills} "
                                  f"--seed {self.options.seed}{' --gentle' if self.options.gentle else ''} --work <empty folder> --out <new file>"})
        ledger, next_id = Ledger(), WRITERS
        for _ in range(KILLS_IN_ONE_FOLDER):
            if self.kills == self.options.kills:
                break
            entry, next_id = self.write_and_kill(store, ledger, next_id)
            good = self.restart_and_check(store, ledger, entry)
            self.write(entry)
            if not good:
                self.cases += 1
                store.server.stop()
                if self.cases > KEPT_CASES:
                    self.remove(folder)
                return
        store.server.stop()
        self.remove(folder)

    @staticmethod
    def remove(folder: pathlib.Path) -> None:
        """The folder, its log and its clone."""
        for path in folder.parent.glob(f"{folder.name}*"):
            shutil.rmtree(path) if path.is_dir() else path.unlink()

    def write_and_kill(self, store: Store, ledger: Ledger, next_id: int) -> tuple[dict, int]:
        self.kills += 1
        run_for = math.exp(self.random.uniform(math.log(SHORTEST_RUN), math.log(LONGEST_RUN)))
        before = ledger.confirmed_requests
        writers = [Writer(i, store, ledger, self.random.getrandbits(64), next_id + i) for i in range(WRITERS)]
        for writer in writers:
            writer.start()
        killed = [self.describe_process(store, "writing")]
        time.sleep(run_for)
        killed[0]["time"] = utc_now()
        self.end(store)
        for writer in writers:
            writer.join()
        next_id = (max(writer.next_id for writer in writers) // WRITERS + 1) * WRITERS
        entry = {"kill": self.kills, "folder": self.folders, "seconds_of_writing": round(run_for, 3), "killed_at_start": False,
                 "killed": killed, "confirmed_requests": ledger.confirmed_requests - before, "open_requests": len(ledger.open_requests),
                 "refused": [writer.refused for writer in writers if writer.refused]}
        if self.random.random() < SHARE_OF_KILLS_AT_START and self.kills < self.options.kills:
            self.kills += 1
            entry["killed_at_start"] = True
            store.server.spawn()
            time.sleep(self.random.uniform(0.0, 0.5))
            killed.append({"phase": "opening", "pid": store.server.process.pid, "time": utc_now()})
            self.end(store)
        clone = store.server.folder.with_name(store.server.folder.name + ".as-killed")
        shutil.rmtree(clone, ignore_errors=True)
        clone_folder(store.server.folder, clone)
        return entry, next_id

    def end(self, store: Store) -> None:
        if self.options.gentle:
            store.server.stop()
        else:
            store.server.kill()

    @staticmethod
    def describe_process(store: Store, phase: str) -> dict:
        """The process that gets the kill. A child would survive it and could still write, so the result names them."""
        process = psutil.Process(store.server.process.pid)
        return {"phase": phase, "pid": process.pid, "name": process.name(), "children": [child.name() for child in process.children(recursive=True)]}

    def restart_and_check(self, store: Store, ledger: Ledger, entry: dict) -> bool:
        """False if something is wrong. Then the rows are read again after 3 s, and after a normal
        restart: a row that is only late is not a lost row, and the result must say which one it is."""
        try:
            store.server.start()
            self.plant(store, ledger)
            stored = store.read_all()
        except (RuntimeError, OSError, HttpError) as error:
            entry["cannot_be_read"] = str(error)
            entry["can_be_read_after_one_more_restart"] = self.try_again(store)
            return False
        entry["rows"] = len(stored)
        entry["half_applied_requests"] = ledger.half_applied(stored)
        problems = ledger.judge(stored)
        if not problems:
            ledger.accept(stored)
            return True
        entry["problems"] = vars(problems)
        time.sleep(3.0)
        entry["problems_after_3_s"] = vars(ledger.judge(store.read_all()))
        store.server.stop()
        store.server.start()
        entry["problems_after_a_normal_restart"] = vars(ledger.judge(store.read_all()))
        return False

    @staticmethod
    def try_again(store: Store) -> bool:
        store.server.kill()
        try:
            store.server.start()
            store.read_all()
            return True
        except (RuntimeError, OSError, HttpError):
            return False

    def plant(self, store: Store, ledger: Ledger) -> None:
        """For the test of the checker: a change that the ledger does not know about."""
        if self.options.plant is None:
            return
        client = store.client()
        open_rows = {row for write in ledger.open_requests.values() for row in write.rows}
        alive = [row for row, version in ledger.confirmed.items() if version is not DELETED and row not in open_rows]
        deleted = [row for row, version in ledger.confirmed.items() if version is DELETED and row not in open_rows]
        if self.options.plant == "missing" and alive:
            store.delete(client, alive[:1])
        elif self.options.plant == "changed" and alive:
            store.put(client, {alive[0]: ledger.confirmed[alive[0]] + 1})
        elif self.options.plant == "returned" and deleted:
            store.put(client, {deleted[0]: 1})
        elif self.options.plant == "invented":
            store.put(client, {99_999_999: 1})

    def write(self, line: dict) -> None:
        self.out.write(without_private_paths(json.dumps(line), {"work": self.options.work}) + "\n")
        self.out.flush()
        if "kill" in line:
            print(f"kill {line['kill']}: {line['confirmed_requests']} confirmed requests, {line.get('rows', 'no')} rows, "
                  f"{line.get('problems') or line.get('cannot_be_read') or 'no problem'}", flush=True)


def utc_now() -> str:
    """The same clock and form as in the logs of the servers."""
    return datetime.datetime.now(datetime.UTC).isoformat(timespec="milliseconds")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--product", choices=STORES, required=True)
    parser.add_argument("--kills", type=int, default=200)
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--work", type=pathlib.Path, required=True)
    parser.add_argument("--out", type=pathlib.Path, required=True)
    parser.add_argument("--plant", choices=PLANTS)
    parser.add_argument("--gentle", action="store_true")
    options = parser.parse_args()
    if options.out.exists():
        sys.exit(f"{options.out} exists. Take a new name, so that two runs are never mixed")
    options.work.mkdir(parents=True, exist_ok=True)
    options.out.parent.mkdir(parents=True, exist_ok=True)
    CrashRun(options).run()


if __name__ == "__main__":
    main()
