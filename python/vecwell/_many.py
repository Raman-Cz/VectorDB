"""put_many() and set_many(): any number of rows, in as many requests as they need."""
from typing import Any, Dict, Iterable

from ._errors import Error, Internal, OutcomeUnknown, TooLarge, add_to_message
from ._requests import Request, pack_row

_ADDED_UP = ("inserted", "replaced", "changed", "missing")


class ManyWriter:
    """Sends one request after the other. So the stored rows are always the first ones."""

    def __init__(self, use_handle: Any, call: str, collection: str, durability: str) -> None:
        self._use_handle = use_handle  # Database._use
        self._call = call
        self._collection = collection
        self._durability = durability
        self._stored = 0  # rows, counted from the first one
        self._waiting = Request()  # its rows are not sent yet, or are being sent now
        self._total: Dict[str, Any] = {}

    def write(self, rows: Iterable[Any]) -> Dict[str, Any]:
        """Returns the last answer, with the counts of all of them."""
        take_vector = self._call == "rows/put"  # the library has no call for rows/set with numbers
        try:
            for position, row in enumerate(rows):
                self._waiting.add(pack_row(row, position, take_vector))
                if self._waiting.is_full():
                    self._send(self._waiting)
            if self._waiting.rows or not self._total:
                self._send(self._waiting)
        except Error as error:
            self._explain(error)
            raise
        return self._total

    def _send(self, request: Request) -> None:
        self._waiting = request
        try:
            answer = request.send(self._use_handle(), self._call, self._collection, self._durability)
        except TooLarge as error:
            # Small texts can need much memory when they are read, for example 1,000 keys in each
            # row. Only the library knows how much. Nothing was stored, so smaller requests are safe.
            if len(request.rows) < 2:
                error.row = request.first  # the library does not always say it
                raise
            for half in request.halves():
                self._send(half)
            return
        self._stored += len(request.rows)
        self._waiting = Request(self._stored)
        for key in _ADDED_UP:
            if key in self._total:
                answer[key] = self._total[key] + answer[key]
        self._total = answer

    def _explain(self, error: Error) -> None:
        error.stored = self._stored
        stored = f"The first {self._stored:,} rows are stored" if self._stored else "No row is stored"
        if isinstance(error, (OutcomeUnknown, Internal)):
            unknown = len(self._waiting.rows)
            add_to_message(error, f"{stored} for sure. The next {unknown:,} rows may be stored or not")
        else:
            add_to_message(error, f"{stored}, and nothing after them" if self._stored else stored)
