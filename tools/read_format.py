#!/usr/bin/env python3
"""Reads a database without the engine. Its only source is docs/FORMAT.md.

    python3 tools/read_format.py <folder> [collection]

It checks every checksum, every proof and the rules of the format. Then it prints what `vecwell export`
prints: one line with the schema, and one line for each row. It never changes the folder. It is slow, and
it holds everything in memory. Exit code 0: all is correct. 1: something is wrong. 2: wrong usage.
format_basics.py has the frame of a file, and format_log.py has the rules for the log.
"""
import contextlib
import fcntl
import json
import math
import pathlib
import re
import struct
import sys

from format_basics import Reader, Refused, need, read_container, rises
from format_log import LogReader

METRICS = {1: "cosine", 2: "dot", 3: "l2"}
TYPES = {1: "string", 2: "int", 3: "float", 4: "bool"}
PYTHON_TYPES = {1: (str,), 2: (int,), 3: (float, int), 4: (bool,)}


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
    need(max(m[name] for name in STATE) <= 2**62, "MANIFEST: a number is too high")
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


def check_id(row_id, name):
    need(1 <= len(row_id.encode()) <= 512, f"{name}: an id has a wrong length")
    need(not re.search("[\x00-\x1f\x7f-\x9f]", row_id), f"{name}: an id has a control character")


def check_row(row, schema, name):
    check_id(row["id"], name)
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


# --- Section 8: the requests in a group ---
def read_logged_row(data):
    row_id = data.string(512)
    vectors = data.list(lambda: (data.number("I"), data.numbers("f", data.number("Q"))))
    texts = data.list(lambda: (data.number("I"), data.string(4 << 20)))
    need(rises([0, *(f for f, _ in vectors)]) and rises([0, *(f for f, _ in texts)]), f"{data.name}: the fields do not rise")
    metadata = read_entries(Reader(data.take(data.number("I")), data.name))
    return {"id": row_id, "vectors": dict(vectors), "texts": dict(texts), "metadata": metadata}


def check_next_schema(schema, state, name):
    """A request sets this schema: for a new collection, or as the next one of a known collection."""
    need(schema["version"] == state["seq"], f"{name}: the version of the schema is not its seq")
    known = state["collections"].get(schema["collection"])
    if known is None:
        need(schema["collection"] == state["next_collection"], f"{name}: the number of the new collection is not the next one")
        need(schema["name"] not in [c["schema"]["name"] for c in state["collections"].values()], f"{name}: the collection exists")
        state["next_collection"] = schema["collection"] + 1
        return
    old = known["schema"]
    need(schema["name"] == old["name"], f"{name}: the collection has another name")
    need(schema["next_field"] >= old["next_field"], f"{name}: the next field number falls")
    for part in ("vectors", "texts", "fields"):
        need(all(old[part].get(number) == field for number, field in schema[part].items() if number < old["next_field"]),
             f"{name}: a field changes, or the number of a dropped field is used again")
    need(all(old[part].keys() <= schema[part].keys() for part in ("texts", "fields")), f"{name}: a text field or a metadata field is dropped")
    for row in known["rows"].values():
        check_row(row, schema, name)  # a new metadata field must fit the rows


def apply_request(data, state):
    kind = data.number("B")
    need(1 <= kind <= 4, f"{data.name}: unknown request {kind}")
    if kind == 3:
        schema = read_schema(data)
        check_next_schema(schema, state, data.name)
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
        ids = data.list(lambda: data.string(512))
        need(len(set(ids)) == len(ids), f"{data.name}: an id is there twice")
        for row_id in ids:
            check_id(row_id, data.name)
            collection["rows"].pop(row_id, None)  # its mark can already be in MANIFEST
    else:
        del state["collections"][number]


# --- Section 9: the whole database ---
def lock(folder):
    """Refuses a database that is open. The lock ends when the result is closed."""
    if not (folder / "LOCK").exists():
        return contextlib.nullcontext()  # a program that has the folder open has this file
    file = open(folder / "LOCK", "rb")
    try:
        fcntl.lockf(file, fcntl.LOCK_SH | fcntl.LOCK_NB)
    except OSError:
        file.close()
        raise Refused("the database is open in another process") from None
    return file


def read_segments(folder, manifest, collections):
    for entry in manifest["segments"]:
        collection, marks = collections[entry["collection"]], set(entry["marks"])
        rows, _ = read_segment(folder, manifest["id"], entry)
        for row in (row for r, row in enumerate(rows) if r not in marks):
            check_row(row, collection["schema"], f"segment {entry['number']}")
            need(row["id"] not in collection["rows"], f"segment {entry['number']}: {row['id']} is live in two segments")
            collection["rows"][row["id"]] = row


def read_logs(folder, manifest, state):
    """Returns a note if the log does not end with a seal."""
    def apply(group, where):
        need(group["first_seq"] == state["seq"] + 1, f"{where}: wrong first seq")
        payload = Reader(group["payload"], where)
        for _ in range(group["count"]):
            state["seq"] += 1
            apply_request(payload, state)
        payload.end()

    if manifest["oldest_log"] == 0:
        need(all(path.stat().st_size <= 4096 for path in folder.glob("*.wal")), "MANIFEST names no log, but there is one")
        return None
    log = LogReader(manifest, apply)
    log.read(folder)
    torn = f" The bytes from {log.torn_at} on are not a complete group." if log.torn_at else ""
    return None if log.sealed else (f"the log has no clean end. The process was killed, or a part of the log is missing. "
                                    f"The last request that is there has seq {state['seq']}.{torn}")


def read_database(folder):
    """Returns the collections: name -> (schema, rows by id). And a note, or None."""
    with lock(folder):
        manifest = read_manifest(folder)
        collections = {schema["collection"]: {"schema": schema, "rows": {}} for schema in manifest["schemas"]}
        read_segments(folder, manifest, collections)
        state = {"collections": collections, "next_collection": manifest["next_collection"], "seq": manifest["flushed_seq"]}
        note = read_logs(folder, manifest, state)
    return {c["schema"]["name"]: (c["schema"], c["rows"]) for c in collections.values()}, note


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
        collections, note = read_database(pathlib.Path(arguments[0]))
        lines = [line for name in arguments[1:] or sorted(collections) for line in export_lines(*collections[name])]
    except (Refused, OSError, UnicodeDecodeError, KeyError) as problem:  # KeyError: no such section or collection
        print(f"refused: {type(problem).__name__}: {problem}", file=sys.stderr)
        return 1
    if note:
        print(f"note: {note}", file=sys.stderr)
    sys.stdout.writelines(line + "\n" for line in lines)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
