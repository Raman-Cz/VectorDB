"""What the client knows about its own writes, and the judge that compares it with the stored rows.

The judge never asks the product how many rows it has. It only believes the list of confirmed writes.
"""
import threading
from dataclasses import dataclass, field

DELETED = None  # the version of a row that was deleted

# One stored row as the product returned it: its id, and its version. The version is DAMAGED if the
# numbers of the row do not fit its version.
DAMAGED = -1


@dataclass
class Write:
    """One request. It changes several rows: id -> new version, or DELETED."""

    rows: dict[int, int | None]


@dataclass
class Problems:
    """Each list holds ids. An empty report means: everything that was confirmed is there, and nothing else."""

    missing: list[int] = field(default_factory=list)   # confirmed, but not there
    changed: list[int] = field(default_factory=list)   # there, but with another content than the last confirmed one
    twice: list[int] = field(default_factory=list)     # the product lists the row more than once
    returned: list[int] = field(default_factory=list)  # the delete was confirmed, but the row is there
    invented: list[int] = field(default_factory=list)  # the client never sent this id

    def __bool__(self) -> bool:
        return any(vars(self).values())


class Ledger:
    """Each writer has its own ids and one request at a time. So the order of all changes of a row is known."""

    def __init__(self):
        self._lock = threading.Lock()  # protects everything below
        self.confirmed: dict[int, int | None] = {}
        self.open_requests: dict[int, Write] = {}  # writer -> sent, but no answer came
        self.confirmed_requests = 0

    def sent(self, writer: int, write: Write) -> None:
        with self._lock:
            self.open_requests[writer] = write

    def confirm(self, writer: int) -> None:
        with self._lock:
            self.confirmed.update(self.open_requests.pop(writer).rows)
            self.confirmed_requests += 1

    def judge(self, stored: list[tuple[int, int]]) -> Problems:
        """A row of an open request may have its old or its new content: the client got no answer."""
        found: dict[int, list[int]] = {}
        for row, version in stored:
            found.setdefault(row, []).append(version)
        open_rows: dict[int, int | None] = {}
        for write in self.open_requests.values():
            open_rows.update(write.rows)
        problems = Problems()
        for row in self.confirmed.keys() | open_rows.keys():
            versions = found.pop(row, [])
            if len(versions) > 1:
                problems.twice.append(row)
            now = versions[0] if versions else DELETED
            before = self.confirmed.get(row, DELETED)
            if now == before or (row in open_rows and now == open_rows[row]):
                continue
            if now is DELETED:
                problems.missing.append(row)
            elif before is DELETED and row in self.confirmed:
                problems.returned.append(row)
            else:
                problems.changed.append(row)
        problems.invented.extend(found)
        return problems

    def half_applied(self, stored: list[tuple[int, int]]) -> int:
        """Open requests of which only a part is stored. Not a loss: nobody confirmed them. But a client
        that sends rows that belong together wants to know it."""
        now = dict(stored)
        count = 0
        for write in self.open_requests.values():
            applied = [now.get(row, DELETED) == version for row, version in write.rows.items()]
            count += any(applied) and not all(applied)
        return count

    def accept(self, stored: list[tuple[int, int]]) -> None:
        """After a check without problems, the open requests are decided: what is stored now is the truth."""
        now = dict(stored)
        for write in self.open_requests.values():
            for row in write.rows:
                self.confirmed[row] = now.get(row, DELETED)
        self.open_requests.clear()
