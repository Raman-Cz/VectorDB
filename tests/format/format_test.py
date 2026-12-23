#!/usr/bin/env python3
"""Compares docs/FORMAT.md, tools/read_format.py and the engine with each other.

    python3 tests/format/format_test.py <make_sample> <vecwell> [name of one test]

The reader was written from the document only. If it prints the rows that the engine exports, and refuses
what the engine refuses, the document is right about these bytes.
"""
import json
import os
import pathlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
import urllib.request

ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(ROOT / "tools"))
sys.dont_write_bytecode = True

import read_format  # noqa: E402  (the path comes first)
from edits import ENDS, PLANTS, REFUSED, REQUESTS, Sample, with_right_checksums  # noqa: E402
from format_basics import crc32c  # noqa: E402
from format_log import siphash  # noqa: E402
from index_checks import check_indexes  # noqa: E402

DOCUMENT = (ROOT / "docs" / "FORMAT.md").read_text(encoding="utf-8")
MAKE_SAMPLE, VECWELL = sys.argv[1:3]


def make_sample(folder, size, plant=""):
    subprocess.run([MAKE_SAMPLE, str(folder), size], check=True, env={**os.environ, "VW_PLANT": plant})
    return folder


def refused_by_reader(folder):
    try:
        read_format.read_database(folder)
    except (read_format.Refused, OSError, UnicodeDecodeError, KeyError) as problem:
        return str(problem) or "refused"
    return None


def noticed_by_reader(folder):
    """The reason of a refusal, or the note about the end of the log, or None."""
    return refused_by_reader(folder) or read_format.read_database(folder)[1]


def comparable(line):
    """JSON with a type for each number, and with vectors as f32: 1 and 1.0 are different values here."""
    def typed(value):
        if isinstance(value, dict):
            return {key: typed(item) for key, item in value.items()}
        return [typed(item) for item in value] if isinstance(value, list) else (type(value).__name__, repr(value))

    row = json.loads(line)
    row["vectors"] = {name: struct.pack(f"<{len(v)}f", *v) for name, v in row.get("vectors", {}).items()}
    return {key: value if key == "vectors" else typed(value) for key, value in row.items()}


class Server:
    """A running `vecwell serve`."""

    def __init__(self, folder):
        self.process = subprocess.Popen([VECWELL, "serve", str(folder), "--port", "0"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        for line in self.process.stdout:  # the first line can be the report about a torn end
            if address := re.search(r"http://\S+", line):
                self.address = address.group()
                return
        raise AssertionError("the server did not start")

    def call(self, path, body):
        request = urllib.request.Request(self.address + "/v1" + path, json.dumps(body).encode(), {"Content-Type": "application/json"})
        with urllib.request.urlopen(request, timeout=60) as answer:
            return json.loads(answer.read())

    def kill(self):
        self.process.kill()
        self.process.wait()
        self.process.stdout.close()


def write_until_the_server_is_gone(server, round_number):
    """New rows, replaced rows and deletes. Some calls come while a flush is running."""
    for i in range(100_000):
        rows = [{"id": f"r{(7 * i + k) % 400}", "vectors": {"v": [round_number, i, k + 1]}, "text": {"t": f"round {round_number} call {i}"}} for k in range(20)]
        try:
            server.call("/collections/c/rows/put", {"rows": rows, "durability": "disk" if i % 3 == 0 else "os"})
            server.call("/collections/c/rows/delete", {"ids": [f"r{i % 400}"]})
            if i % 10 == 9:
                threading.Thread(target=quiet, args=(lambda: server.call("/admin/flush", {}),)).start()
        except OSError:
            return


def quiet(call):
    """The server can die during the call."""
    try:
        call()
    except OSError:
        pass


class FormatTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.folder = pathlib.Path(cls.temp.name)
        cls.small = make_sample(cls.folder / "small", "small")
        cls.large = make_sample(cls.folder / "large", "large")

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def copy(self, source, name="copy"):
        target = self.folder / name
        shutil.rmtree(target, ignore_errors=True)
        shutil.copytree(source, target)
        return target

    def export(self, folder, collection):
        # An open changes the folder, so the engine always gets a copy.
        return subprocess.run([VECWELL, "export", str(self.copy(folder, "opened")), collection], capture_output=True, text=True, encoding="utf-8")

    def test_the_reader_prints_what_the_engine_exports(self):
        for folder, names in ((self.small, ["notes"]), (self.large, ["few_marks", "gone", "many-marks", "plain"])):
            before = {path.name: path.read_bytes() for path in folder.iterdir()}
            self.assertIsNone(self.compare(folder, names), "a closed database has no note")
            self.assertEqual({path.name: path.read_bytes() for path in folder.iterdir()}, before)

    def compare(self, folder, names):
        """The reader must find the same rows as the engine. Returns the note of the reader."""
        collections, note = read_format.read_database(folder)
        self.assertEqual(sorted(collections), names)
        for name in names:
            exported = self.export(folder, name)
            self.assertEqual(exported.returncode, 0, exported.stderr)
            expected = [comparable(line) for line in exported.stdout.splitlines()]
            self.assertEqual([comparable(line) for line in read_format.export_lines(*collections[name])], expected)
            self.assertGreater(len(expected), 1)
        return note

    def test_a_database_that_was_never_closed(self):
        """What a killed process leaves: two live logs, no seal, and the files of a flush that did not end."""
        killed = make_sample(self.folder / "killed", "killed")
        self.assertGreater(len(list(killed.glob("*.wal"))), 1)
        self.assertIn("no clean end", self.compare(killed, ["few_marks", "gone", "many-marks", "plain"]))

    def test_a_server_that_is_killed_while_it_writes(self):
        folder, notes, logs = self.folder / "served", [], set()
        for round_number in range(6):  # each round starts with the folder that the last kill has left
            server = Server(folder)
            self.addCleanup(server.kill)  # also if a check fails before the kill. A second kill does nothing
            if round_number == 0:
                server.call("/collections", {"name": "c", "vectors": {"v": {"dim": 3, "metric": "cosine"}}, "text": ["t"]})
            writers = [threading.Thread(target=write_until_the_server_is_gone, args=(server, round_number)) for _ in range(2)]
            for writer in writers:
                writer.start()
            time.sleep(0.3 + 0.1 * round_number)
            self.assertIn("open", refused_by_reader(folder) or "accepted")
            server.kill()
            for writer in writers:
                writer.join()
            notes.append(self.compare(folder, ["c"]))
            logs.add(len(list(folder.glob("*.wal"))))
        self.assertTrue(any(notes), "no kill has left a log without a seal")

    def outcome(self, case, plant=""):
        """The rows that are left for the reader and for the engine, or REFUSED."""
        folder = self.copy(self.small)
        case.edit(Sample(folder))
        problem, note, read = refused_by_reader(folder), None, REFUSED
        if problem is None:
            collections, note = read_format.read_database(folder)
            read = [comparable(line) for line in read_format.export_lines(*collections["notes"])]
        # The edit is made in a copy already, and one of the files is too long for a second copy.
        result = subprocess.run([VECWELL, "export", str(folder), "notes"], capture_output=True, text=True, env={**os.environ, "VW_PLANT": plant})
        exported = [comparable(line) for line in result.stdout.splitlines()] if result.returncode == 0 else REFUSED
        return read, exported, note, f"reader: {problem}, engine: {result.stderr}"

    def test_the_end_of_a_log_and_its_requests(self):
        for case in ENDS + REQUESTS:
            with self.subTest(case.rule):
                read, exported, note, why = self.outcome(case)
                self.assertEqual(read, exported, why)
                self.assertEqual(REFUSED if read is REFUSED else " ".join(row["id"][1].strip("'") for row in read[1:]), case.ids, why)
                self.assertEqual(note is None, case.sealed or case.ids is REFUSED, note)

    @unittest.skipUnless(os.environ.get("VW_TEST_HOOKS") == "1", "this build has no planted bugs")
    def test_the_cases_notice_an_engine_with_another_rule(self):
        cases = {case.rule: case for case in ENDS + REQUESTS}
        for plant, rule in PLANTS.items():
            with self.subTest(plant):
                read, exported, _, why = self.outcome(cases[rule], plant)
                self.assertFalse(read == exported, why)

    def test_the_program_has_the_exit_codes_that_it_promises(self):
        def code(*arguments):
            command = [sys.executable, str(ROOT / "tools" / "read_format.py"), *map(str, arguments)]
            return subprocess.run(command, capture_output=True).returncode

        self.assertEqual(code(self.small), 0)
        self.assertEqual(code(self.small, "notes"), 0)
        self.assertEqual(code(self.small, "nothing"), 1)
        self.assertEqual(code(self.folder / "nothing"), 1)
        self.assertEqual(code(), 2)

    def test_the_indexes_fit_the_rows(self):
        seen = set()
        manifest = read_format.read_manifest(self.large)
        schemas = {schema["collection"]: schema for schema in manifest["schemas"]}
        for entry in manifest["segments"]:
            rows, sections = read_format.read_segment(self.large, manifest["id"], entry)
            seen |= check_indexes(self.large, manifest, entry, schemas[entry["collection"]], rows, sections)
            seen.add("marks as bits" if 4 * len(entry["marks"]) > (entry["rows"] + 7) // 8 else "marks as a list" if entry["marks"] else "no marks")
        # A sample without one of these would prove nothing about it.
        self.assertEqual(seen, {"codes", "words", "graph", "graph with shared nodes", "marks as bits", "marks as a list", "no marks",
                                *(f"index of type {kind}" for kind in read_format.TYPES)})
        self.assertGreater(len(list(self.large.glob("*.wal"))), 1)

    def test_each_changed_byte_is_noticed(self):
        """The document says that only the zeros behind a group have no checksum."""
        folder = self.copy(self.small)
        groups = [(at, 64 + struct.unpack_from("<I", data, at + 8)[0]) for data in [next(folder.glob("*.wal")).read_bytes()]
                  for at in range(4096, len(data), 4096)]
        for path in sorted(folder.iterdir()):
            if path.name == "LOCK":
                continue
            data = path.read_bytes()
            for at in (at for at in range(len(data)) if data[at] or at % 41 == 0):
                covered = path.suffix != ".wal" or at < 4096 or any(start <= at < start + used for start, used in groups)
                path.write_bytes(data[:at] + bytes([data[at] ^ 1]) + data[at + 1:])
                self.assertEqual(noticed_by_reader(folder) is not None, covered, f"{path.name}, byte {at}")
            path.write_bytes(data)
        self.assertIsNone(noticed_by_reader(folder))

    def test_a_shorter_file_is_noticed(self):
        folder = self.copy(self.small)
        for path in sorted(folder.iterdir()):
            data = path.read_bytes()
            for length in () if path.name == "LOCK" else (0, 1, 4095, 4096, 4097, len(data) // 2, len(data) - 28, len(data) - 4097, len(data) - 1):
                path.write_bytes(data[:length])
                only_zeros = path.suffix == ".wal" and length > len(data) - 4096  # they can be missing at the end
                self.assertEqual(noticed_by_reader(folder) is None, only_zeros, f"{path.name}, {length} bytes")
            path.write_bytes(data)

    def check_edit(self, name, at, new, reader_refuses, engine_refuses):
        """An edit with right checksums."""
        folder = self.copy(self.small)
        path = folder / name
        data = path.read_bytes()
        self.assertNotEqual(data[at:at + len(new)], new, "the edit changes nothing")
        data = bytearray(data[:at] + new + data[at + len(new):])
        if path.suffix == ".wal":
            struct.pack_into("<I", data, 4092, crc32c(data[:4092]))
            for group in range(4096, len(data), 4096):
                end = group + 64 + struct.unpack_from("<I", data, group + 8)[0]
                struct.pack_into("<I", data, group + 4, crc32c(data[group + 8:end]))
        path.write_bytes(data if path.suffix == ".wal" else with_right_checksums(data))
        what = f"{name}, {new.hex(' ')} at {at}"
        problem = refused_by_reader(folder)
        self.assertEqual(problem is not None, reader_refuses, f"the reader and {what}: {problem}")
        result = subprocess.run([VECWELL, "export", str(folder), "notes"], capture_output=True, text=True)
        self.assertEqual(result.returncode, 1 if engine_refuses else 0, f"the engine and {what}: {result.stderr}")
        self.assertNotIn("checksum", (problem or "") + result.stderr)  # a rule must notice it

    def test_the_reader_and_the_engine_refuse_the_same_edits(self):
        edits = re.findall(r"^\| `(\S+)` \| (\d+) \| `([0-9a-f ]+)` \| (refused|engine only|accepted) \|", DOCUMENT, flags=re.M)
        self.assertGreater(len(edits), 40)
        for name, at, new, result in edits:
            with self.subTest(file=name, at=at, new=new):
                self.check_edit(name, int(at), bytes.fromhex(new), result == "refused", result != "accepted")

    def test_the_example_in_the_document_has_the_real_bytes(self):
        """Lines like `4096  0a 0b  meaning` in a block that starts with ```hex <file>."""
        shown = {}
        for name, block in re.findall(r"^```hex (\S+)\n(.*?)^```", DOCUMENT, flags=re.M | re.S):
            data = (self.small / name).read_bytes()
            for line in block.splitlines():
                at, text = re.match(r"\s*(\d+)  ((?:[0-9a-f]{2} ?)+)", line).groups()
                expected = bytes.fromhex(text)
                self.assertEqual(data[int(at):int(at) + len(expected)].hex(" "), expected.hex(" "), f"{name}: {line}")
                shown.setdefault(name, set()).update(range(int(at), int(at) + len(expected)))
        self.assertEqual(sorted(shown), sorted(path.name for path in self.small.iterdir() if path.name != "LOCK"))
        for name, places in shown.items():  # "every used byte"
            data = (self.small / name).read_bytes()
            self.assertEqual([at for at, byte in enumerate(data) if byte and at not in places], [], f"bytes of {name} that nobody explains")

    def test_the_check_values_in_the_document(self):
        crc, sip = re.search(r"`123456789` give `0x(\w+)`", DOCUMENT), re.search(r"`00 01 \.\.\. 0e` give `0x(\w+)`", DOCUMENT)
        self.assertEqual(crc32c(b"123456789"), int(crc.group(1), 16))
        self.assertEqual(siphash(bytes(range(16)), bytes(range(15))), int(sip.group(1), 16))

    @unittest.skipUnless(os.environ.get("VW_TEST_HOOKS") == "1", "this build has no planted bugs")
    def test_the_reader_notices_an_engine_that_writes_something_else(self):
        first_group = "00000002.wal at byte 4096 on are not a complete group"
        for plant, message in (("wal.place_left_out", first_group), ("wal.secret_left_out", first_group), ("store.padding_not_covered", "header"),
                               ("wal.no_seal_group", "no clean end")):
            folder = make_sample(self.folder / plant, "small", plant)
            self.assertIn(message, noticed_by_reader(folder) or "accepted", plant)


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0], *sys.argv[3:]], verbosity=2)
