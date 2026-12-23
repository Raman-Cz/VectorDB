"""Edits of the sample `small` with right checksums and right proofs, for format_test.py.

So only the rules of docs/FORMAT.md can notice them. The log of the sample, 00000002.wal, has group 3 (it deletes
row b), group 4 (it puts row c) and group 5 (a seal). The segment holds the rows a and b.
Each edit starts with a process that was killed before the end of its close: MANIFEST does not name the seal.
"""
import os
import struct
from typing import Callable, NamedTuple, Optional

from format_basics import crc32c
from format_log import siphash

BLOCK = 4096
OLDEST_LOG, DURABLE_GROUP = 4152, 4168  # places in MANIFEST


def with_right_checksums(data):
    """Repairs the checksums of a container after an edit."""
    data = bytearray(data)
    footer_at, footer_length = struct.unpack("<QQ", data[-28:-12])
    chunks = range(4096, footer_at, 65536)
    first = footer_at + footer_length - 4 * len(chunks)
    for i, at in enumerate(chunks):
        struct.pack_into("<I", data, first + 4 * i, crc32c(data[at:min(at + 65536, footer_at)]))
    struct.pack_into("<I", data, len(data) - 12, crc32c(data[footer_at:-28]))
    struct.pack_into("<I", data, 4092, crc32c(data[:4092]))
    return bytes(data)


class Sample:
    """A copy of the sample that an edit can change."""

    def __init__(self, folder):
        self.folder, self.log = folder, folder / "00000002.wal"
        self.database_id, _, self.epoch, _, self.secret = struct.unpack_from("<16sQQQ16s", self.log.read_bytes(), 24)
        self.set_manifest(DURABLE_GROUP, 2)

    def cut(self, length):
        self.log.write_bytes(self.log.read_bytes()[:length])

    def append(self, data):
        self.log.write_bytes(self.log.read_bytes() + data)

    def change_last_byte(self):
        data = self.log.read_bytes()
        self.log.write_bytes(data[:-1] + bytes([data[-1] ^ 2]))

    def damage(self, *groups):
        data = bytearray(self.log.read_bytes())
        for group in groups:
            data[BLOCK * (group - 2)] ^= 1
        self.log.write_bytes(data)

    def set_manifest(self, position, number):
        path = self.folder / "MANIFEST"
        data = path.read_bytes()
        path.write_bytes(with_right_checksums(data[:position] + struct.pack("<Q", number) + data[position + 8:]))

    def add_log(self, number, first_group, epoch_step=0, size=BLOCK, version=1, reader_flags=0, **other):
        head = struct.pack("<8sIIII16sQQQ16s", b"vecwellL", version, reader_flags, 0, 0, other.get("database_id", self.database_id),
                           other.get("written_as", number), self.epoch + epoch_step, first_group, other.get("secret", self.secret))
        head = head.ljust(BLOCK - 4, b"\0")
        (self.folder / f"{number:08}.wal").write_bytes((head + struct.pack("<I", crc32c(head))).ljust(size, b"\0")[:size])

    def add_group(self, group, first_seq, durable, *requests, epoch_step=0, file=2, place=None):
        """Appends a group. `place` is the position that the proof names, if it is not the real one."""
        path = self.folder / f"{file:08}.wal"
        data = path.read_bytes()
        data += bytes(-len(data) % BLOCK)
        payload = b"".join(requests)
        head = struct.pack("<IIQQQQQ", len(payload), len(requests), self.epoch + epoch_step, group, first_seq, durable, 0)
        proof = siphash(self.secret, head + struct.pack("<QQ", file, len(data) if place is None else place))
        covered = head + struct.pack("<Q", proof) + payload
        path.write_bytes(data + b"vwlg" + struct.pack("<I", crc32c(covered)) + covered)


def string(text):
    return struct.pack("<I", len(text.encode())) + text.encode()


def delete(*ids, collection=1):
    return struct.pack("<BQQ", 2, collection, len(ids)) + b"".join(map(string, ids))


def put(row_id, **metadata):
    """A row without a vector and without a text. The values are strings."""
    entries = b"".join(string(key) + b"\x05" + string(value) for key, value in metadata.items())
    return struct.pack("<BQQ", 1, 1, 1) + string(row_id) + struct.pack("<QQI", 0, 0, len(entries)) + entries


def set_schema(**changes):
    """The schema of the sample with some changes. The request has seq 5."""
    s = {"collection": 1, "name": "notes", "version": 5, "next_field": 4, "default": 1,
         "vectors": [(1, "v", 2, 2)], "texts": [(2, "body")], "fields": [(3, "year", 2)], **changes}
    vectors = [struct.pack("<I", number) + string(name) + struct.pack("<IB", dim, metric) + string("") for number, name, dim, metric in s["vectors"]]
    texts = [struct.pack("<I", number) + string(name) for number, name in s["texts"]]
    fields = [struct.pack("<I", number) + string(name) + bytes([kind]) for number, name, kind in s["fields"]]
    lists = b"".join(struct.pack("<Q", len(items)) + b"".join(items) for items in (vectors, texts, fields))
    return struct.pack("<BQ", 3, s["collection"]) + string(s["name"]) + struct.pack("<QII", s["version"], s["next_field"], s["default"]) + lists


REFUSED = None


class Case(NamedTuple):
    rule: str
    edit: Callable[[Sample], object]
    ids: Optional[str]  # the rows that are left, or REFUSED
    closed: bool = False  # no note: nothing is missing


def steps(*edits):
    """One edit made of some smaller ones."""
    return lambda sample: [edit(sample) for edit in edits]


def later_log(first_group, **options):
    return lambda sample: sample.add_log(4, first_group, **options)


def group(number, first_seq, durable, *requests, **options):
    return lambda sample: sample.add_group(number, first_seq, durable, *requests, **options)


def damage(*groups):
    return lambda sample: sample.damage(*groups)


def manifest(position, number):
    return lambda sample: sample.set_manifest(position, number)


CLOSED = manifest(DURABLE_GROUP, 5)

ENDS = [
    # An end without a proof is the end of a crash.
    Case("the log is cut off inside group 4", lambda s: s.cut(8300), "a"),
    Case("the log is cut off between two groups", lambda s: s.cut(8192), "a"),
    Case("the log has only its header", lambda s: s.cut(4096), "a b"),
    Case("the seal is damaged", damage(5), "a c"),
    Case("the last two groups are damaged", damage(4, 5), "a"),
    Case("zeros follow the last group", lambda s: s.append(bytes(4096)), "a c"),
    Case("a group is longer than the rest of the file", steps(group(6, 5, 5, delete("a")), lambda s: s.cut(16384 + 70)), "a c"),
    Case("the proof of a group names another place", group(6, 5, 5, delete("a"), place=4096), "a c"),
    Case("a group has the epoch of another file", group(6, 5, 5, delete("a"), epoch_step=1), "a c"),
    Case("a payload fails its checksum: the id is c now", steps(group(6, 5, 5, delete("a")), lambda s: s.change_last_byte()), "a c"),
    Case("a group has a number that was used before", group(5, 5, 4, delete("a")), "a c"),
    # Proofs that the lost group was safe.
    Case("a later group proves group 3", damage(3), REFUSED),
    Case("a later seal proves group 4", damage(4), REFUSED),
    Case("MANIFEST proves group 4", steps(damage(4, 5), manifest(DURABLE_GROUP, 4)), REFUSED),
    Case("MANIFEST proves group 5, and the log ends before it", steps(lambda s: s.cut(12288), manifest(DURABLE_GROUP, 5)), REFUSED),
    Case("the header of a later log proves group 5", steps(damage(5), later_log(6)), REFUSED),
    Case("the header of a later log has another epoch", steps(damage(5), later_log(6, epoch_step=1)), "a c"),
    Case("a later log starts with the lost group", steps(damage(5), later_log(5)), REFUSED),
    Case("the same with another epoch", steps(damage(5), later_log(5, epoch_step=1)), "a c"),
    Case("a group is missing between two logs", later_log(7), REFUSED),
    Case("the same with another epoch: the later log is dropped", later_log(7, epoch_step=1), "a c"),
    Case("a group in a later log proves group 5", steps(damage(5), later_log(6, epoch_step=1), group(6, 5, 5, epoch_step=1, file=4)), REFUSED),
    Case("a group in a later log does not prove group 5", steps(damage(5), later_log(6, epoch_step=1), group(6, 5, 4, epoch_step=1, file=4)), "a c"),
    # Groups in their order.
    Case("a second seal", group(6, 5, 5), "a c"),
    Case("a durable group that does not exist yet", group(6, 5, 99), "a c"),
    # A close.
    Case("MANIFEST names the last seal", CLOSED, "a c", closed=True),
    Case("MANIFEST names a seal, but it is not the last one", steps(CLOSED, group(6, 5, 5)), "a c"),
    Case("MANIFEST names the last group, but it is no seal", steps(lambda s: s.cut(12288), manifest(DURABLE_GROUP, 4)), "a c"),
    Case("the seal of a close is damaged", steps(CLOSED, damage(5)), REFUSED),
    Case("the log of a closed database is cut off between two groups", steps(CLOSED, lambda s: s.cut(8192)), REFUSED),
    Case("the log of a closed database has only its header", steps(CLOSED, lambda s: s.cut(4096)), REFUSED),
    Case("a group number is missing", group(7, 5, 5), REFUSED),
    Case("a wrong first seq", group(6, 6, 5), REFUSED),
    Case("a later log without groups", later_log(6), "a c"),
    Case("a later log with another epoch, and with a number above the next file number",
         steps(lambda s: s.add_log(99, 6, epoch_step=9), group(6, 5, 5, delete("a"), file=99, epoch_step=9)), "c"),
    # The header of a later log.
    Case("a later log without bytes", later_log(6, size=0), "a c"),
    Case("a later log with a part of its header", later_log(6, size=100), "a c"),
    Case("a later log full of zeros", lambda s: (s.folder / "00000004.wal").write_bytes(bytes(4096)), "a c"),
    Case("a later log of another database", later_log(6, database_id=bytes(16)), "a c"),
    Case("a later log with another secret", later_log(6, secret=bytes(16)), "a c"),
    Case("a later log with another file number", later_log(6, written_as=5), "a c"),
    Case("a wrong header, but the file had groups", later_log(6, written_as=5, size=4097), REFUSED),
    Case("the database is another one, but the file had groups", later_log(6, database_id=bytes(16), size=4097), REFUSED),
    Case("the secret is wrong, but the file had groups", later_log(6, secret=bytes(16), size=4097), REFUSED),
    Case("a later log of a newer version", later_log(6, version=2), REFUSED),
    Case("a later log with an unknown reader flag", later_log(6, reader_flags=1), REFUSED),
    Case("a later log that starts with group 0", later_log(0), REFUSED),
    Case("an old header with a group number that was used before", later_log(4), "a c"),
    Case("the same, but the file had groups", later_log(4, size=4097), REFUSED),
    Case("the oldest log has another file number", lambda s: s.add_log(2, 3, written_as=3), REFUSED),
    Case("a log with more than 16 GiB", steps(later_log(6), lambda s: os.truncate(s.folder / "00000004.wal", (16 << 30) + 1)), REFUSED),
    Case("no log is live, but one had groups", manifest(OLDEST_LOG, 0), REFUSED),
    Case("no log is live, and one has only its header", steps(lambda s: s.cut(4096), manifest(OLDEST_LOG, 0)), "a b", closed=True),
]

NEW_TEXT = [(2, "body"), (4, "title")]
NEW_FIELD = [(3, "year", 2), (4, "title", 1)]


def request(data):
    return group(6, 5, 5, data)


REQUESTS = [
    Case("a delete of a row that does not exist", request(delete("x")), "a c"),
    Case("a delete with an id twice", request(delete("a", "a")), REFUSED),
    Case("a delete with a control character in the id", request(delete("a\n")), REFUSED),
    Case("a delete in a collection that does not exist", request(delete("a", collection=2)), REFUSED),
    Case("the vector field is dropped", request(set_schema(default=0, vectors=[])), "a c"),
    Case("the text field is dropped", request(set_schema(texts=[])), "a c"),
    Case("the metadata field is dropped: the entries stay", request(set_schema(fields=[])), "a c"),
    Case("a new metadata field that fits the rows", request(set_schema(next_field=5, fields=[(4, "year", 2)])), "a c"),
    Case("a new metadata field that does not fit a row", request(set_schema(next_field=5, fields=[(4, "year", 1)])), REFUSED),
    Case("a new metadata field that fits the rows of the log", steps(request(put("d", title="x")), group(7, 6, 5, set_schema(version=6, next_field=5, fields=NEW_FIELD))), "a c d"),
    Case("a new metadata field that does not fit a row of the log",
         steps(request(put("d", title="x")), group(7, 6, 5, set_schema(version=6, next_field=5, fields=[(3, "year", 2), (4, "title", 2)]))), REFUSED),
    Case("a new text field", request(set_schema(next_field=5, texts=NEW_TEXT)), "a c"),
    Case("a new collection", request(set_schema(collection=2, name="new")), "a c"),
    Case("the number of a new collection leaves a gap", request(set_schema(collection=3, name="new")), REFUSED),
    Case("two new collections", steps(request(set_schema(collection=2, name="new")), group(7, 6, 5, set_schema(collection=3, name="newer", version=6))), "a c"),
    Case("a second new collection leaves a gap",
         steps(request(set_schema(collection=2, name="new")), group(7, 6, 5, set_schema(collection=4, name="newer", version=6))), REFUSED),
    Case("the version is not the seq of the request", request(set_schema(version=4)), REFUSED),
    Case("another name for the collection", request(set_schema(name="other")), REFUSED),
    Case("the next field number falls", request(set_schema(next_field=3, fields=[])), REFUSED),
    Case("another dimension", request(set_schema(vectors=[(1, "v", 3, 2)])), REFUSED),
    Case("another metric", request(set_schema(vectors=[(1, "v", 2, 3)])), REFUSED),
    Case("another name for a text field", request(set_schema(texts=[(2, "title")])), REFUSED),
    Case("another type for a metadata field", request(set_schema(fields=[(3, "year", 3)])), REFUSED),
    Case("the number of a dropped field comes back", steps(request(set_schema(default=0, vectors=[])), group(7, 6, 5, set_schema(version=6))), REFUSED),
    Case("a new collection with a number that was used", request(set_schema(collection=1, name="new")), REFUSED),
    Case("a dropped collection comes back", steps(request(struct.pack("<BQ", 4, 1)), group(7, 6, 5, set_schema(version=6))), REFUSED),
    Case("a new collection with a name that is in use", request(set_schema(collection=2)), REFUSED),
]

# A planted bug of the engine, and the case that must notice it.
PLANTS = {
    "wal.every_wrong_header_refused": "a later log full of zeros",
    "wal.group_epoch_not_compared": "a group has the epoch of another file",
    "wal.header_of_another_epoch_is_proof": "the header of a later log has another epoch",
    "wal.long_log_with_wrong_header_ignored": "a wrong header, but the file had groups",
    "wal.no_search_for_proofs": "a later seal proves group 4",
    "wal.old_header_with_the_same_number_refused": "an old header with a group number that was used before",
    "wal.other_secret_accepted": "the secret is wrong, but the file had groups",
    "wal.proof_not_checked": "the proof of a group names another place",
    "wal.safe_group_ignored": "MANIFEST proves group 5, and the log ends before it",
}
