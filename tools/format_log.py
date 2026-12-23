"""Sections 8 and 9 of docs/FORMAT.md: the files of the log, their groups, and where the log ends.

tools/read_format.py uses it. Its only source is the document. It does not know what is inside a group.
"""
import re
import struct

from format_basics import check_version, crc32c, header_is_whole, need, round_up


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


class Log:
    """One file with a valid header."""

    def __init__(self, data, name, number, epoch, first_group):
        self.data, self.name, self.number, self.epoch, self.first_group = data, name, number, epoch, first_group


def read_log(path, number, manifest):
    """Returns None if the header is wrong and a crash can have left it."""
    need(path.stat().st_size <= 16 << 30, f"{path.name}: a log has at most 16 GiB")
    data, name = path.read_bytes(), path.name
    if header_is_whole(data, b"vecwellL"):
        check_version(data, name)
        database_id, found, epoch, first_group, secret = struct.unpack_from("<16sQQQ16s", data, 24)
        if (database_id, found, secret) == (manifest["id"], number, manifest["secret"]):
            need(1 <= first_group <= 2**64 - 2, f"{name}: its first group number is impossible")
            return Log(data, name, number, epoch, first_group)
    need(number != manifest["oldest_log"], f"{name}: the header of the oldest live log is wrong")
    need(len(data) <= 4096, f"{name}: the header is wrong, but the file had groups")
    return None


def read_group(log, at, secret):
    """Returns the group at this position, or None if there is no valid one."""
    data = log.data
    if len(data) - at < 64 or data[at:at + 4] != b"vwlg":
        return None
    checksum, length, count, epoch, number, first_seq, durable, _, proof = struct.unpack_from("<IIIQQQQQQ", data, at + 4)
    end = at + 64 + length
    if length > 68157440 or end > len(data) or number > 2**64 - 2 or epoch != log.epoch:
        return None
    if siphash(secret, data[at + 8:at + 56] + struct.pack("<QQ", log.number, at)) != proof or crc32c(data[at + 8:end]) != checksum:
        return None
    return {"number": number, "count": count, "first_seq": first_seq, "durable": durable, "payload": data[at + 64:end], "end": round_up(end, 4096)}


class LogReader:
    """Reads the live logs in order. `apply` gets each group that counts, and the position for messages."""

    def __init__(self, manifest, apply):
        self.manifest, self.apply = manifest, apply
        self.next_group = manifest["first_group"]
        self.epoch = None  # of the last file whose groups were read in order
        self.torn_at = None  # the place of the first bad group. After it, only a proof matters
        self.closed = False  # the last thing in the log is the seal that MANIFEST names

    def read(self, folder):
        paths = {int(path.stem): path for path in folder.glob("*.wal") if re.fullmatch(r"\d{8}|[1-9]\d{8,}", path.stem)}
        oldest = self.manifest["oldest_log"]
        need(oldest in paths, "the oldest live log is missing")
        for number in sorted(number for number in paths if number >= oldest):
            self.closed = False
            log = read_log(paths[number], number, self.manifest)
            if log is None or (number != oldest and len(log.data) <= 4096 and log.first_group < self.next_group):
                continue  # a crash can leave such a file
            need(log.first_group == self.next_group or (number != oldest and log.first_group > self.next_group),
                 f"{log.name}: it starts with group {log.first_group}, and the next group is {self.next_group}")
            self.read_file(log)
        need(self.next_group > self.manifest["durable_group"], f"group {self.next_group} is lost, and MANIFEST says that it was safe")

    def read_file(self, log):
        at = 4096
        if self.torn_at is None and log.first_group == self.next_group:
            at, self.epoch = self.read_groups(log), log.epoch
            if at >= len(log.data):
                return
            self.torn_at = f"{log.name} at byte {at}"
        else:  # the log has ended before this file
            self.torn_at = self.torn_at or f"the end of the file before {log.name}"
            need(log.epoch != self.epoch, f"group {self.next_group} is lost at {self.torn_at}, and the header of {log.name} proves that it was safe")
        self.look_for_proof(log, at)

    def read_groups(self, log):
        """Returns the position of the first bad group, or the end."""
        at = 4096
        while at < len(log.data):
            group, where = read_group(log, at, self.manifest["secret"]), f"{log.name} at byte {at}"
            if group is None or group["number"] < self.next_group:
                return at
            need(group["number"] == self.next_group, f"{where}: group {group['number']}, expected {self.next_group}")
            self.apply(group, where)
            self.next_group += 1
            self.closed = group["count"] == 0 and group["number"] == self.manifest["durable_group"]
            at = group["end"]
        return at

    def look_for_proof(self, log, start):
        self.closed = False
        for at in range(start, len(log.data), 4096):
            group = read_group(log, at, self.manifest["secret"])
            need(group is None or group["durable"] < self.next_group,
                 f"group {self.next_group} is lost at {self.torn_at}, and the group in {log.name} at byte {at} proves that it was safe")
