"""Sections 1 and 3 of docs/FORMAT.md: numbers, texts, lists, checksums, and the frame of a file.

tools/read_format.py uses it. Its only source is the document.
"""
import struct


class Refused(Exception):
    """The database is damaged, open in another process, or newer than this program."""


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


def round_up(value, step):
    return (value + step - 1) // step * step


# --- Section 3: container ---
def header_is_whole(data, magic):
    """The first block is exactly as somebody wrote it."""
    return len(data) >= 4096 and data[:8] == magic and crc32c(data[:4092]) == struct.unpack_from("<I", data, 4092)[0]


def check_version(data, name):
    """No later version may move these two numbers, in a container and in a log."""
    version, reader_flags = struct.unpack_from("<II", data, 8)
    need(version == 1 and reader_flags == 0, f"{name}: version {version}, reader flags {reader_flags}. This program is too old")


def read_container(path, kind, number, database_id=None):
    """Returns the database id and a reader for each section."""
    data, name = path.read_bytes(), path.name
    need(data[:8] == b"vecwellF", f"{name}: wrong magic")
    need(header_is_whole(data, b"vecwellF"), f"{name}: the header fails its checksum")
    check_version(data, name)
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
