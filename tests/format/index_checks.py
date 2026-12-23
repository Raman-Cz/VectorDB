"""Compares the index bytes of a segment with its rows. The source is docs/FORMAT.md, sections 6 and 7."""
import math
import struct

from format_basics import Reader, crc32c, need, read_container, rises
from read_format import read_schema

SMALLEST_FLOAT = 2**-149  # 0 rounded up


def read_varint(data):
    value = 0
    for shift in range(0, 70, 7):
        byte = data.number("B")
        value |= (byte & 127) << shift
        if byte < 128:
            return value
    raise AssertionError("a varint is too long")


def check_fields_and_origin(sections, schema):
    """Returns the numbers of the vector, text and metadata fields when the segment was made."""
    fields, origin = sections["extra.fields"], sections["extra.origin"]
    need(fields.number("B") == 1 and origin.number("B") == 1, "unknown version")
    lists = [fields.list(lambda: fields.number("I")) for _ in range(3)]
    fields.end()
    need(origin.number("Q") > 0, "newest seq")
    old = read_schema(origin)
    origin.end()
    need((old["collection"], old["name"]) == (schema["collection"], schema["name"]), "the origin names another collection")
    need(lists == [sorted(old[part]) for part in ("vectors", "texts", "fields")], "extra.fields and extra.origin differ")
    for part in ("vectors", "texts", "fields"):
        need(all(old[part][f] == schema[part][f] for f in old[part].keys() & schema[part].keys()), "a field has changed")
    return lists, old


def check_codes(section, vectors, metric):
    """Each vector must be as near to its code as the error says. Returns the checksum for graphs."""
    dim = len(vectors[0])
    need(section.numbers("B", 2) == [1, metric] and section.numbers("I", 2) == [len(vectors), dim], "the head of the codes")
    unit_error, mean = section.number("f"), section.numbers("f", dim)
    scales, errors, lengths = (section.numbers("f", len(vectors)) for _ in range(3))
    for vector, scale, error, length in zip(vectors, scales, errors, lengths):
        code = section.numbers("b", dim)
        need(math.dist(vector, [m + scale * c for m, c in zip(mean, code)]) <= error, "a vector is further away than its error")
        need(math.hypot(*(scale * c for c in code)) <= length, "a code is longer than its length")
        squares = math.fsum(x * x for x in vector)
        need(unit_error >= abs(squares - 1) if metric == 1 else unit_error == SMALLEST_FLOAT, "the unit error")
    section.end()
    return crc32c(section.data[10:])


def check_words(section, field, rows):
    present = section.rows_of_bits(len(rows))
    need(present == [r for r, row in enumerate(rows) if field in row["texts"]], "the rows with a text")
    need(section.number("I") == len(rows), "the row count")
    words = []
    for _ in range(section.number("Q")):
        word = section.take(read_varint(section))
        words.append((word, read_varint(section)))
    need(rises([word for word, _ in words]) and all(1 <= len(word) <= 128 for word, _ in words), "the words")
    sums = [0] * len(rows)
    for word, length in words:
        data = Reader(section.take(length), word.decode("utf-8"))
        row, first = 0, True
        while first or data.at < length:
            gap = read_varint(data)
            need(first or gap > 0, "a row is in a list twice")
            row, first = row + gap, False
            count = read_varint(data)
            sums[row] += count
            # The texts of the sample have only simple words, so a plain search must find them.
            need(count > 0 and rows[row]["texts"][field].lower().count(data.name) >= count, f"{data.name} is not in row {row}")
    need([read_varint(section) for _ in rows] == sums, "the text lengths")
    section.end()


def check_field_index(section, name, kind, rows):
    """Reads value -> rows from the index and compares it with the metadata."""
    need(section.number("B") == kind and section.number("I") == len(rows), "the head of the field index")
    found = {row: None for row in section.list(lambda: section.number("I"))}
    for read_key in (section.string, lambda: section.number("q"), lambda: section.number("d")):
        keys = section.list(read_key)
        need(rises([key.encode() if isinstance(key, str) else key for key in keys]), "the keys do not rise")
        ends = section.numbers("I", len(keys))
        need(rises([0, *ends]) and section.number("Q") == (ends[-1] if ends else 0), "the ends")
        for key, start, end in zip(keys, [0, *ends], ends):
            of_key = section.numbers("I", end - start)
            need(rises(of_key, len(rows)) and not found.keys() & set(of_key), "a row is there twice")
            found.update(dict.fromkeys(of_key, key))
            need(kind != 3 or isinstance(key, float) or int(float(key)) != key, "an integer that is also a float")
            need(not isinstance(key, float) or math.copysign(1, key) == 1 or key < 0, "-0.0 is a key")
    section.end()
    need(found == {r: row["metadata"][name] for r, row in enumerate(rows) if name in row["metadata"]}, f"the values of {name}")


def check_graph(path, manifest, segment, field, number, vectors, metric, codes_checksum):
    _, sections = read_container(path, 3, number, manifest["id"])
    data = sections["graph"]
    head = struct.unpack("<BQIBBIII", data.take(27))
    need(head == (1, segment, field, 1, metric, len(vectors[0]), len(vectors), codes_checksum), "the head of the graph")
    recall, wanted = data.numbers("f", 2)
    lost, nodes, links, entry = data.numbers("I", 4)
    need(0 <= wanted <= 1 and 0 <= recall <= 1 and lost <= nodes and links == 16 and entry < nodes, "the numbers of the graph")
    levels = data.numbers("B", nodes)
    need(max(levels) == levels[entry] <= 32, "the levels")

    def read_block(size, level):
        count, *numbers = data.numbers("I", 1 + size)
        need(count <= size and not any(numbers[count:]), "a block")
        need(all(levels[n] >= level for n in numbers[:count]), "a neighbour does not exist on this level")
        return numbers[:count]

    ground = [read_block(2 * links, 0) for _ in range(nodes)]
    for level in levels:
        for above in range(1, level + 1):
            read_block(links, above)
    if nodes < len(vectors):
        starts, rows = data.numbers("I", nodes + 1), data.numbers("I", len(vectors))
        need(starts[0] == 0 and rises(starts) and starts[-1] == len(rows) and sorted(rows) == list(range(len(rows))), "the rows of the nodes")
        for a, b in zip(starts, starts[1:]):
            need(all(vectors[row] == vectors[rows[a]] for row in rows[a:b]), "two different vectors share a node")
    extra = data.list(lambda: data.number("I"))
    data.end()
    reached, waiting = {entry, *extra}, [entry, *extra]
    while waiting:
        new = set(ground[waiting.pop()]) - reached
        reached |= new
        waiting += new
    need(rises(extra, nodes) and len(reached) == nodes, "a node cannot be reached")
    return nodes < len(vectors)


def check_indexes(folder, manifest, entry, schema, rows, sections):
    """Returns what this segment has, so that the test can see that the sample covers it."""
    (vector_fields, text_fields, metadata_fields), old = check_fields_and_origin(sections, schema)
    seen, checksums = set(), {}
    for field in vector_fields:
        if vectors := [row["vectors"][field] for row in rows if field in row["vectors"]]:
            checksums[field] = check_codes(sections[f"extra.codes.{field}"], vectors, old["vectors"][field][2])
            seen.add("codes")
    for field in text_fields:
        if any(field in row["texts"] for row in rows):
            check_words(sections[f"extra.words.{field}"], field, rows)
            seen.add("words")
    for field in metadata_fields:
        name, kind = old["fields"][field]
        check_field_index(sections[f"extra.index.{field}"], name, kind, rows)
        seen.add(f"index of type {kind}")
    for field, number in entry["graphs"]:
        vectors = [row["vectors"][field] for row in rows if field in row["vectors"]]
        shares = check_graph(folder / f"{number:08}.graph", manifest, entry["number"], field, number, vectors,
                             old["vectors"][field][2], checksums[field])
        seen.add("graph with shared nodes" if shares else "graph")
    return seen
