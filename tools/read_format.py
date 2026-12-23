#!/usr/bin/env python3
"""Reads a closed database without the engine. Its only source is docs/FORMAT.md.

    python3 tools/read_format.py <folder> [collection]

It checks every checksum, every proof and the rules of the format. Then it prints what `vecwell export`
prints: one line with the schema, and one line for each row. It never changes the folder. It is slow, and
it holds everything in memory. Exit code 0: all is correct. 1: something is wrong. 2: wrong usage.
"""
import json
import math
import pathlib
import re
import struct
import sys

METRICS = {1: "cosine", 2: "dot", 3: "l2"}
TYPES = {1: "string", 2: "int", 3: "float", 4: "bool"}
PYTHON_TYPES = {1: (str,), 2: (int,), 3: (float, int), 4: (bool,)}


class Refused(Exception):
    """The database is damaged, not closed, or newer than this program."""


def need(condition, message):
    if not condition:
        raise Refused(message)


# --- Section 1: basics ---
CRC_TABLE = list(range(256))
for _ in range(8):
    CRC_TABLE = [value >> 1 ^ (0x82F63B78 if value & 1 else 0) for value in CRC_TABLE]


def crc32c(data):
    crc = 0xFFFFFFFF
    for byte in data:
        crc = CRC_TABLE[(crc ^ byte) & 255] ^ crc >> 8
    return crc ^ 0xFFFFFFFF


def siphash(key, data):
    """SipHash-2-4: 2 rounds for each 8 bytes, and 4 rounds at the end."""
    mask = (1 << 64) - 1
    k0, k1 = struct.unpack("<QQ", key)
    v = [k0 ^ 0x736F6D6570736575, k1 ^ 0x646F72616E646F6D, k0 ^ 0x6C7967656E657261, k1 ^ 0x7465646279746573]

    def mix(a, b, bits, swap_halves):
        v[a] = v[a] + v[b] & mask
        v[b] = (v[b] << bits | v[b] >> 64 - bits) & mask ^ v[a]
        if swap_halves:
            v[a] = (v[a] << 32 | v[a] >> 32) & mask

    def rounds(count):
        for _ in range(count):
            mix(0, 1, 13, True)
            mix(2, 3, 16, False)
            mix(0, 3, 21, False)
            mix(2, 1, 17, True)

    for (word,) in struct.iter_unpack("<Q", data + bytes(7 - len(data) % 8) + bytes([len(data) & 255])):
        v[3] ^= word
        rounds(2)
        v[0] ^= word
    v[2] ^= 255
    rounds(4)
    return v[0] ^ v[1] ^ v[2] ^ v[3]


class Reader:
    """Takes values from the front of some bytes. `code` is a letter of Python's struct: B u8, I u32, Q u64, q i64, f f32, d f64."""

    def __init__(self, data, name):
        self.data, self.name, self.at = data, name, 0

    def take(self, count):
        need(count <= len(self.data) - self.at, f"{self.name}: too short")
        self.at += count
        return self.data[self.at - count:self.at]

    def numbers(self, code, count):
        return list(struct.unpack(f"<{count}{code}", self.take(count * struct.calcsize("<" + code))))

    def number(self, code):
        return self.numbers(code, 1)[0]

    def string(self, longest=1 << 32):
        length = self.number("I")
        need(length <= longest, f"{self.name}: a string has {length} bytes")
        return self.take(length).decode("utf-8")

    def list(self, read_item):
        return [read_item() for _ in range(self.number("Q"))]

    def rows_of_bits(self, count):
        value = int.from_bytes(self.take((count + 7) // 8), "little")
        need(value >> count == 0, f"{self.name}: a bit behind the last row is set")
        return [row for row in range(count) if value >> row & 1]

    def end(self):
        need(self.at == len(self.data), f"{self.name}: bytes behind the end")


def rises(values, below=None):
    return all(a < b for a, b in zip(values, values[1:])) and (below is None or not values or values[-1] < below)


# --- Section 3: container ---
def check_header(data, magic, name):
    """The part that containers and logs have in common, and that no later version may move."""
    need(len(data) >= 4096 and data[:8] == magic, f"{name}: wrong magic")
    need(crc32c(data[:4092]) == struct.unpack_from("<I", data, 4092)[0], f"{name}: the header fails its checksum")
    version, reader_flags = struct.unpack_from("<II", data, 8)
    need(version == 1 and reader_flags == 0, f"{name}: version {version}, reader flags {reader_flags}. This program is too old")


def read_container(path, kind, number, database_id=None):
    """Returns the database id and a reader for each section."""
    data, name = path.read_bytes(), path.name
    check_header(data, b"vecwellF", name)
    need(len(data) >= 4096 + 4 + 28 and data[-8:] == b"vecwellE", f"{name}: the tail is missing")
    found_kind, found_id, found_number, key_id = struct.unpack_from("<I16sQI", data, 20)
    need((found_kind, found_number, key_id) == (kind, number, 0), f"{name}: wrong kind, number or key id")
    need(database_id in (None, found_id), f"{name}: it belongs to another database")
    footer_at, footer_length, checksum = struct.unpack("<QQI", data[-28:-8])
    need(footer_at >= 4096 and footer_at + footer_length + 28 == len(data), f"{name}: the footer has a wrong place")
    footer = Reader(data[footer_at:-28], f"{name} footer")
    need(crc32c(footer.data) == checksum, f"{name}: the footer fails its checksum")
    sections, end = {}, 4096
    for _ in range(footer.number("I")):
        section, at, length = footer.string(128), footer.number("Q"), footer.number("Q")
        need(section and section not in sections, f"{name}: a section name is empty or there twice")
        need(at == round_up(end, 64) and at + length <= footer_at, f"{name}: section {section} has a wrong place")
        end = at + length
        sections[section] = Reader(data[at:end], f"{name} {section}")
    need(round_up(end, 64) == footer_at, f"{name}: the footer has a wrong place")
    for at in range(4096, footer_at, 65536):
        need(crc32c(data[at:min(at + 65536, footer_at)]) == footer.number("I"), f"{name}: the chunk at {at} fails its checksum")
    footer.end()
    return found_id, sections


def round_up(value, step):
    return (value + step - 1) // step * step


# --- Section 4: MANIFEST ---
def read_schema(data):
    schema = {"collection": data.number("Q"), "name": data.string(512), "version": data.number("Q"),
              "next_field": data.number("I"), "default": data.number("I")}
    schema["vectors"] = {f[0]: f[1:] for f in data.list(
        lambda: (data.number("I"), data.string(512), data.number("I"), data.number("B"), data.string(512)))}
    schema["texts"] = {f[0]: f[1:] for f in data.list(lambda: (data.number("I"), data.string(512)))}
    schema["fields"] = {f[0]: f[1:] for f in data.list(lambda: (data.number("I"), data.string(512), data.number("B")))}
    numbers = [0, *schema["vectors"], *schema["texts"], *schema["fields"], schema["next_field"]]
    need(rises(sorted(numbers)) and max(numbers) == schema["next_field"], f"{data.name}: a field number is wrong")
    need(schema["default"] in (0, *schema["vectors"]), f"{data.name}: the default vector field does not exist")
    need(all(1 <= dim <= 8192 and metric in METRICS for _, dim, metric, _ in schema["vectors"].values())
         and all(kind in TYPES for _, kind in schema["fields"].values()), f"{data.name}: a field is wrong")
    for part in ("vectors", "texts", "fields"):
        need(len({f[0] for f in schema[part].values()}) == len(schema[part]), f"{data.name}: two {part} have one name")
    return schema


def read_segment_entry(data):
    entry = dict(zip(("number", "collection", "rows", "bytes"), struct.unpack("<QQIQ", data.take(28))))
    entry["graphs"] = data.list(lambda: (data.number("I"), data.number("Q")))
    oldest_mark, marks = data.number("Q"), data.number("Q")
    need(marks <= entry["rows"] and (marks or not oldest_mark), f"{data.name}: the marks are wrong")
    as_list = 4 * marks <= (entry["rows"] + 7) // 8
    entry["marks"] = data.numbers("I", marks) if as_list else data.rows_of_bits(entry["rows"])
    need(len(entry["marks"]) == marks and rises(entry["marks"], entry["rows"]), f"{data.name}: the marks are wrong")
    need(rises([field for field, _ in entry["graphs"]]), f"{data.name}: the graphs do not rise")
    return entry


STATE = "generation epoch next_file next_collection flushed_seq oldest_log first_group durable_group purge_started purge_completed".split()


def read_manifest(folder):
    need((folder / "MANIFEST").exists(), f"there is no MANIFEST in {folder}")
    database_id, sections = read_container(folder / "MANIFEST", 1, 0)
    state, schemas, segments = sections["state"], sections["schemas"], sections["segments"]
    manifest = {"id": database_id, "secret": state.take(16), **dict(zip(STATE, state.numbers("Q", 10))),
                "schemas": schemas.list(lambda: read_schema(schemas)), "segments": segments.list(lambda: read_segment_entry(segments))}
    for section in (state, schemas, segments):
        section.end()
    m, collections = manifest, [schema["collection"] for schema in manifest["schemas"]]
    need(1 <= m["first_group"] <= m["durable_group"] + 1, "MANIFEST: the first group is wrong")
    need(m["purge_completed"] <= m["purge_started"] <= m["flushed_seq"], "MANIFEST: the purge numbers are wrong")
    files = [0, m["oldest_log"]] if m["oldest_log"] else [0]
    for entry in m["segments"]:
        files += [entry["number"], *(number for _, number in entry["graphs"])]
        need(entry["collection"] in collections, "MANIFEST: a segment has no collection")
    need(rises(sorted(files), m["next_file"]), "MANIFEST: a file number is wrong")
    need(rises(sorted([0, *collections]), m["next_collection"]), "MANIFEST: a collection number is wrong")
    return manifest


# --- Section 5: segment. A row is a dictionary: id, vectors and texts by field number, metadata. ---
def read_value(data, level):
    tag = data.number("B")
    need(tag <= 7 and level <= 17, f"{data.name}: a wrong value")
    if tag < 3:
        return (None, False, True)[tag]
    if tag < 5:
        value = data.number("q" if tag == 3 else "d")
        need(math.isfinite(value), f"{data.name}: a number is not finite")
        return value
    if tag == 5:
        return data.string()
    inside = Reader(data.take(data.number("I")), data.name)
    if tag == 7:
        return read_entries(inside, level)
    need(level <= 16, f"{data.name}: too many levels")
    values = []
    while inside.at < len(inside.data):
        values.append(read_value(inside, level + 1))
    return values


def read_entries(data, level=1):
    need(level <= 16 and len(data.data) <= 1 << 20, f"{data.name}: metadata too deep or too large")
    entries, last = {}, None
    while data.at < len(data.data):
        key = data.string()
        need(last is None or last.encode() < key.encode(), f"{data.name}: the keys do not rise")
        entries[key], last = read_value(data, level + 1), key
    return entries


def check_row(row, schema, name):
    need(1 <= len(row["id"].encode()) <= 512, f"{name}: an id has a wrong length")
    need(not re.search("[\x00-\x1f\x7f-\x9f]", row["id"]), f"{name}: an id has a control character")
    for field in row["vectors"].keys() & schema["vectors"].keys():  # the other fields were dropped
        vector, (_, dim, metric, _) = row["vectors"][field], schema["vectors"][field]
        squares = math.fsum(x * x for x in vector)
        need(len(vector) == dim and all(map(math.isfinite, vector)), f"{name}: a vector is wrong")
        need(abs(squares - 1) <= 2**-22 if metric == 1 else squares <= 1e36, f"{name}: a vector has a wrong length")
    for field, kind in schema["fields"].values():
        value = row["metadata"].get(field)
        need(value is None or type(value) in PYTHON_TYPES[kind], f"{name}: a value of {field} has the wrong type")


def read_segment(folder, database_id, entry):
    path = folder / f"{entry['number']:08}.seg"
    need(path.exists() and path.stat().st_size == entry["bytes"], f"{path.name}: missing, or its size is wrong")
    _, sections = read_container(path, 2, entry["number"], database_id)
    head = sections["rows"]
    count = head.number("I")
    texts, vectors = head.list(lambda: head.number("I")), head.list(lambda: tuple(head.numbers("I", 2)))
    need(count == entry["rows"] and rises(texts) and rises([field for field, _ in vectors]), f"{path.name}: the field lists are wrong")

    def split(name):
        starts, data = sections[name + ".starts"].numbers("Q", count + 1), sections[name + ".bytes"].data
        need(starts[0] == 0 and starts[-1] == len(data) and starts == sorted(starts), f"{path.name}: {name}.starts is wrong")
        return [data[a:b] for a, b in zip(starts, starts[1:])]

    rows = [{"id": i.decode("utf-8"), "vectors": {}, "texts": {}, "metadata": read_entries(Reader(m, path.name))}
            for i, m in zip(split("ids"), split("metadata"))]
    need(len({row["id"] for row in rows}) == count, f"{path.name}: an id is there twice")
    for field in texts:
        present = set(sections[f"text.{field}.present"].rows_of_bits(count))
        for r, data in enumerate(split(f"text.{field}")):
            need(r in present or not data, f"{path.name}: a row without a text has bytes")
            if r in present:
                rows[r]["texts"][field] = data.decode("utf-8")
    for field, dim in vectors:
        with_vector = sections[f"vectors.{field}.rows"].numbers("I", len(sections[f"vectors.{field}.rows"].data) // 4)
        need(dim > 0 and rises(with_vector, count) and len(with_vector) < count, f"{path.name}: vectors.{field}.rows is wrong")
        for r in with_vector or range(count):
            rows[r]["vectors"][field] = sections[f"vectors.{field}.data"].numbers("f", dim)
    for name, section in sections.items():
        if not name.startswith("extra.") and not name.endswith((".bytes", ".present")):
            section.end()
    for number in dict(entry["graphs"]).values():
        read_container(folder / f"{number:08}.graph", 3, number, database_id)  # only the checksums
    return rows, sections


# --- Section 8: log ---
def replay_log(path, number, manifest, state):
    data, name = path.read_bytes(), path.name
    check_header(data, b"vecwellL", name)
    database_id, found, epoch, first_group, secret = struct.unpack_from("<16sQQQ16s", data, 24)
    need((database_id, found, secret) == (manifest["id"], number, manifest["secret"]), f"{name}: it belongs to another database")
    need(first_group == state["next_group"], f"{name}: it starts with group {first_group}, expected {state['next_group']}")
    at = 4096
    while at < len(data):
        where = f"{name} at byte {at}"
        need(len(data) - at >= 64 and data[at:at + 4] == b"vwlg", f"{where}: there is no group. Was the database closed?")
        checksum, length, count, group_epoch, group, first_seq, _, _, proof = struct.unpack_from("<IIIQQQQQQ", data, at + 4)
        end = at + 64 + length
        need(length <= 68157440 and end <= len(data), f"{where}: the group is too long")
        need(crc32c(data[at + 8:end]) == checksum, f"{where}: the group fails its checksum")
        need(siphash(secret, data[at + 8:at + 56] + struct.pack("<QQ", number, at)) == proof, f"{where}: the proof is wrong")
        need((group_epoch, group, first_seq) == (epoch, state["next_group"], state["seq"] + 1), f"{where}: wrong epoch, group or seq")
        payload = Reader(data[at + 64:end], where)
        for _ in range(count):
            state["seq"] += 1
            apply_request(payload, state)
        payload.end()
        state["next_group"] += 1
        state["sealed"] = count == 0
        at = round_up(end, 4096)


def read_logged_row(data):
    row_id = data.string(512)
    vectors = data.list(lambda: (data.number("I"), data.numbers("f", data.number("Q"))))
    texts = data.list(lambda: (data.number("I"), data.string(4 << 20)))
    need(rises([0, *(f for f, _ in vectors)]) and rises([0, *(f for f, _ in texts)]), f"{data.name}: the fields do not rise")
    metadata = read_entries(Reader(data.take(data.number("I")), data.name))
    return {"id": row_id, "vectors": dict(vectors), "texts": dict(texts), "metadata": metadata}


def apply_request(data, state):
    kind = data.number("B")
    need(1 <= kind <= 4, f"{data.name}: unknown request {kind}")
    if kind == 3:
        schema = read_schema(data)
        need(schema["version"] == state["seq"], f"{data.name}: the schema has a wrong version")
        state["collections"].setdefault(schema["collection"], {"rows": {}})["schema"] = schema
        return
    number = data.number("Q")
    need(number in state["collections"], f"{data.name}: there is no collection {number}")
    collection = state["collections"][number]
    if kind == 1:
        rows = data.list(lambda: read_logged_row(data))
        need(len({row["id"] for row in rows}) == len(rows) <= 10000, f"{data.name}: too many rows, or an id is there twice")
        for row in rows:
            check_row(row, collection["schema"], data.name)
            for part in ("vectors", "texts"):
                need(row[part].keys() <= collection["schema"][part].keys(), f"{data.name}: unknown field in {part}")
            collection["rows"][row["id"]] = row
    elif kind == 2:
        for row_id in data.list(lambda: data.string(512)):
            collection["rows"].pop(row_id, None)  # its mark can already be in MANIFEST
    else:
        del state["collections"][number]


# --- Section 9: the whole database ---
def read_database(folder):
    """Returns the collections: name -> (schema, rows by id)."""
    manifest = read_manifest(folder)
    collections = {schema["collection"]: {"schema": schema, "rows": {}} for schema in manifest["schemas"]}
    state = {"collections": collections, "seq": manifest["flushed_seq"], "next_group": manifest["first_group"], "sealed": not manifest["oldest_log"]}
    for entry in manifest["segments"]:
        collection, marks = collections[entry["collection"]], set(entry["marks"])
        rows, _ = read_segment(folder, manifest["id"], entry)
        for row in (row for r, row in enumerate(rows) if r not in marks):
            check_row(row, collection["schema"], f"segment {entry['number']}")
            need(row["id"] not in collection["rows"], f"segment {entry['number']}: {row['id']} is live in two segments")
            collection["rows"][row["id"]] = row
    logs = {int(path.stem): path for path in folder.glob("*.wal") if re.fullmatch(r"\d{8}|[1-9]\d{8,}", path.stem)}
    need(manifest["oldest_log"] in [0, *logs], "the oldest live log is missing")
    need(manifest["oldest_log"] or all(p.stat().st_size <= 4096 for p in logs.values()), "MANIFEST names no log, but there is one")
    for number in sorted(n for n in logs if n >= manifest["oldest_log"] > 0):
        replay_log(logs[number], number, manifest, state)
    need(state["next_group"] > manifest["durable_group"], "the log ends before the durable group")
    need(state["sealed"], "the log does not end with a seal. The database was not closed, or the log was cut off")
    return {c["schema"]["name"]: (c["schema"], c["rows"]) for c in collections.values()}


def export_lines(schema, rows):
    """The same shape as `vecwell export`. An f32 has more digits here, but it is the same number."""
    shape = {"name": schema["name"], "vectors": {name: {"dim": dim, "metric": METRICS[metric], **({"model": model} if model else {})}
                                                 for name, dim, metric, model in schema["vectors"].values()}}
    if schema["default"]:
        shape["default_vector"] = schema["vectors"][schema["default"]][0]
    shape["text"] = [name for name, in schema["texts"].values()]
    shape["fields"] = {name: TYPES[kind] for name, kind in schema["fields"].values()}
    yield json.dumps({"collection": schema["name"], "schema": shape}, ensure_ascii=False)
    for _, row in sorted(rows.items(), key=lambda item: item[0].encode()):
        vectors = {schema["vectors"][f][0]: v for f, v in row["vectors"].items() if f in schema["vectors"]}
        texts = {schema["texts"][f][0]: t for f, t in row["texts"].items() if f in schema["texts"]}
        yield json.dumps({"id": row["id"], "vectors": vectors, "text": texts, "metadata": row["metadata"]}, ensure_ascii=False)


def main(arguments):
    if len(arguments) not in (1, 2):
        print(__doc__, file=sys.stderr)
        return 2
    try:
        collections = read_database(pathlib.Path(arguments[0]))
        lines = [line for name in arguments[1:] or sorted(collections) for line in export_lines(*collections[name])]
    except (Refused, OSError, UnicodeDecodeError, KeyError) as problem:  # KeyError: no such section or collection
        print(f"refused: {type(problem).__name__}: {problem}", file=sys.stderr)
        return 1
    sys.stdout.writelines(line + "\n" for line in lines)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
