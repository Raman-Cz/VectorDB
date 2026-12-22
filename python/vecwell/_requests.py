"""Turns Python values into the JSON text and the numbers that the library reads."""
import json
import sys
from array import array
from collections.abc import Mapping as AnyMapping
from typing import Any, Dict, List, Mapping, NamedTuple, Optional, Tuple

from . import _library
from ._errors import Error, InvalidArgument

MAX_ROWS = 10_000  # in one request, see docs/API.md section 8

# put_many() starts a new request at each of these. The engine writes 16 MiB at once, so a larger
# request is not faster, and it needs more memory.
MANY_ROWS = 5_000
MANY_BYTES = 16 * 1024 * 1024


def _plain_value(value: Any) -> Any:
    """json calls this for each value that it does not know."""
    to_list = getattr(value, "tolist", None)  # numpy arrays, numpy numbers and array.array have it
    if to_list is None:
        raise TypeError(
            f"a value of the type {type(value).__name__} cannot be stored. "
            "Use text, numbers, True, False, None, lists and dicts"
        )
    return to_list()


# ensure_ascii would turn each Chinese character into 6 bytes instead of 3.
_encoder = json.JSONEncoder(ensure_ascii=False, allow_nan=False, separators=(",", ":"), default=_plain_value)


def to_json(value: Any, row: Optional[int] = None) -> bytes:
    """JSON in UTF-8. NaN, infinity, broken text and unknown types are errors."""
    try:
        return _encoder.encode(value).encode("utf-8")
    except (TypeError, ValueError, RecursionError) as error:
        raise InvalidArgument(str(error), row=row) from None


def to_numbers(vector: Any, row: Optional[int] = None) -> "array[float]":
    """The vector as 32-bit floats, from a list, a numpy array or any other row of numbers.

    The library checks the size and refuses NaN and infinity. So this function does not.
    """
    try:
        # Who has a numpy array has already loaded numpy. Nobody else has to wait for it.
        numpy = sys.modules.get("numpy")
        if numpy is not None and hasattr(vector, "__array__"):
            return _numbers_of_array(numpy, vector)
        if isinstance(vector, (str, bytes, bytearray, AnyMapping, set, frozenset)):
            raise TypeError(f"not {type(vector).__name__}")
        return array("f", vector)
    except InvalidArgument as error:
        error.row = row
        raise
    except (TypeError, ValueError, RuntimeError) as error:
        raise InvalidArgument(f"a vector must be a list of numbers or a numpy array: {error}", row=row) from None


def _numbers_of_array(numpy: Any, vector: Any) -> "array[float]":
    values = numpy.asarray(vector)
    if values.ndim != 1:
        raise InvalidArgument(f"a vector has one dimension, but this array has the shape {values.shape}. Pass one row of it")
    if values.dtype.kind not in "fiu":
        raise InvalidArgument(f"a vector holds numbers, but this array has the type {values.dtype}")
    numbers = array("f")
    # A slice with steps or another number type is copied here. A normal float32 array is not.
    with numpy.errstate(over="ignore"):  # the library reports the infinity, together with the row
        numbers.frombytes(numpy.ascontiguousarray(values, dtype=numpy.float32))
    return numbers


class PackedRow(NamedTuple):
    text: bytes  # JSON without the vector in `numbers`
    field: Optional[str]  # the vector field of `numbers`. None: the default one, "vector"
    numbers: Optional["array[float]"]  # None: every vector of the row is in `text`


def pack_row(row: Any, position: int, take_vector: bool) -> PackedRow:
    """Takes a copy of everything, because a generator can change and yield the same dict again."""
    if not isinstance(row, AnyMapping):
        raise InvalidArgument(
            f"a row must be a dict like {{'id': 'a', 'text': 'hello'}}, not {type(row).__name__}", row=position
        )
    field: Optional[str] = None
    numbers: Optional["array[float]"] = None
    if take_vector:
        row, field, vector = _without_vector(row)
        numbers = None if vector is None else to_numbers(vector, position)
    return PackedRow(to_json(row, position), field, numbers)


def _without_vector(row: Mapping[str, Any]) -> Tuple[Mapping[str, Any], Optional[str], Any]:
    """Splits off one vector that can travel as numbers: (the rest, its field, the vector or None)."""
    if row.get("vector") is not None:
        return {key: value for key, value in row.items() if key != "vector"}, None, row["vector"]
    named = row.get("vectors")
    if isinstance(named, AnyMapping) and len(named) == 1:
        ((field, vector),) = named.items()
        # C ends a name at a zero byte. The JSON text has no such problem, and there it is refused.
        if vector is not None and isinstance(field, str) and "\0" not in field:
            return {key: value for key, value in row.items() if key != "vectors"}, field, vector
    return row, None, None


class Request:
    """The rows of one rows/put or rows/set, ready to send."""

    def __init__(self, first: int = 0, rows: Optional[List[PackedRow]] = None) -> None:
        self.first = first  # the position of the first row in the rows of the user
        self.rows: List[PackedRow] = [] if rows is None else rows
        self.size = 0  # in bytes

    def add(self, row: PackedRow) -> None:
        self.rows.append(row)
        self.size += len(row.text) + (0 if row.numbers is None else 4 * len(row.numbers))

    def is_full(self) -> bool:
        return len(self.rows) >= MANY_ROWS or self.size >= MANY_BYTES

    def halves(self) -> Tuple["Request", "Request"]:
        middle = len(self.rows) // 2
        return Request(self.first, self.rows[:middle]), Request(self.first + middle, self.rows[middle:])

    def send(self, handle: int, call: str, collection: str, durability: str) -> Dict[str, Any]:
        """An error names the row by its position in the rows of the user."""
        common = to_json({"collection": collection, "durability": durability})[1:-1]
        vectors = self._common_vectors()
        try:
            if vectors is None:
                texts = [_complete_text(row, i) for i, row in enumerate(self.rows)]
                body = b'{%s,"rows":[%s]}' % (common, b",".join(texts))
                answer = _library.call(handle, call, body)
            else:
                body = b'{%s,"rows":[%s]}' % (common, b",".join([row.text for row in self.rows]))
                field, dim = vectors
                numbers = array("f")
                for row in self.rows:
                    numbers.extend(row.numbers or ())
                answer = _library.put_vectors(handle, body, field, numbers, len(self.rows), dim)
        except Error as error:
            if error.row is not None:
                error.row += self.first
            raise
        result: Dict[str, Any] = answer
        return result

    def _common_vectors(self) -> Optional[Tuple[Optional[str], int]]:
        """The field and the size of the vectors, if every row has one of the same kind."""
        kinds = {(row.field, len(row.numbers)) if row.numbers else None for row in self.rows}
        return kinds.pop() if len(kinds) == 1 else None


def _complete_text(row: PackedRow, position: int) -> bytes:
    """The JSON of a row, with the vector that was split off. Only for rows of different kinds."""
    if row.numbers is None:
        return row.text
    vector = row.numbers.tolist()
    part = to_json({"vector": vector} if row.field is None else {"vectors": {row.field: vector}}, position)
    return part if row.text == b"{}" else part[:-1] + b"," + row.text[1:]
