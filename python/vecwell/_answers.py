"""What the calls return. Every name is the same as in docs/API.md."""
from dataclasses import dataclass
from typing import Any, Dict, List, Optional, TypedDict

from ._errors import InvalidArgument


class Row:
    """One stored row, from get(), list() or list_all().

    id        str
    metadata  dict
    text      the text of a row with one text field, or None if it has no text
    vector    the numbers of a row with one vector field, or None if it has no vector
    texts     all texts by the name of their field: {"title": "...", "body": "..."}
    vectors   all vectors by the name of their field

    A part that you did not ask for with `include` raises an error, because None would look like
    "this row has no text".

    >>> row = docs.get("a")
    >>> row.id, row.text, row.metadata
    ('a', 'hello', {'tenant': 't1'})
    """

    __slots__ = ("id", "_parts")

    def __init__(self, answer: Dict[str, Any]) -> None:
        self.id: str = answer["id"]
        self._parts = answer

    @property
    def metadata(self) -> Dict[str, Any]:
        metadata: Dict[str, Any] = self._part("metadata")
        return metadata

    @property
    def texts(self) -> Dict[str, str]:
        texts: Dict[str, str] = self._part("text")
        return texts

    @property
    def vectors(self) -> Dict[str, List[float]]:
        vectors: Dict[str, List[float]] = self._part("vectors")
        return vectors

    @property
    def text(self) -> Optional[str]:
        text: Optional[str] = _only_value(self.texts, "texts")
        return text

    @property
    def vector(self) -> Optional[List[float]]:
        vector: Optional[List[float]] = _only_value(self.vectors, "vectors")
        return vector

    def _part(self, name: str) -> Any:
        if name not in self._parts:
            raise InvalidArgument(f"this answer has no {name}, because the call did not ask for it. Add '{name}' to include=[...]")
        return self._parts[name]

    def __eq__(self, other: object) -> bool:
        return type(other) is type(self) and self._parts == other._parts

    def __repr__(self) -> str:
        shown = dict(self._parts)
        for name, one, several in (("text", "text", "texts"), ("vectors", "vector", "vectors")):
            values = shown.pop(name, None)
            if values:
                shown[one if len(values) == 1 else several] = getattr(self, one if len(values) == 1 else several)
        parts = ", ".join(f"{name}={_shortened(value)}" for name, value in shown.items())
        return f"{type(self).__name__}({parts})"


def _only_value(values: Dict[str, Any], what: str) -> Any:
    if len(values) > 1:
        raise InvalidArgument(f"this row has several {what}: {', '.join(values)}. Use for example .{what}['{next(iter(values))}']")
    return next(iter(values.values()), None)


def _shortened(value: Any) -> str:
    text = repr(value)
    return text if len(text) <= 80 else text[:77] + "..."


class Hit(Row):
    """One row that a search found. It has the parts of a Row, and:

    score         higher is better, always
    vector_score  its score in the vector search, or None if it is not in the best list there
    text_score    its score in the keyword search, or None if it is not in the best list there

    >>> for hit in docs.search(text="hello"):
    ...     print(hit.id, hit.score, hit.text)
    a 0.2876821 hello
    """

    __slots__ = ("score", "vector_score", "text_score")

    def __init__(self, answer: Dict[str, Any]) -> None:
        super().__init__(answer)
        self.score: float = answer["score"]
        self.vector_score: Optional[float] = answer.get("vector_score")
        self.text_score: Optional[float] = answer.get("text_score")


class Rows(List[Row]):
    """The answer of get(): a list of Row, and:

    missing  the ids that do not exist
    seq      the number of the last request that this answer has seen

    >>> rows = docs.get(["a", "zz"])
    >>> [row.id for row in rows], rows.missing
    (['a'], ['zz'])
    """

    def __init__(self, answer: Dict[str, Any]) -> None:
        super().__init__(Row(row) for row in answer["rows"])
        self.missing: List[str] = answer["missing"]
        self.seq: int = answer["seq"]


class Page(List[Row]):
    """The answer of list(): a list of Row in the order of their ids, and:

    next            give it as `after` to get the next page. None if this is the last page
    total           the number of rows that match, on all pages
    unknown_fields  names in the filter that no row has. Probably a typing mistake
    seq             the number of the last request that this answer has seen

    >>> page = docs.list(limit=100)
    >>> len(page), page.total, page.next
    (100, 1200, 'row-0099')
    """

    def __init__(self, answer: Dict[str, Any]) -> None:
        super().__init__(Row(row) for row in answer["rows"])
        self.next: Optional[str] = answer["next"]
        self.total: int = answer["total"]
        self.unknown_fields: List[str] = answer["unknown_fields"]
        self.seq: int = answer["seq"]


class Hits(List[Hit]):
    """The answer of search(): a list of Hit with the best one first, and how far you can trust it.

    exact                True: every matching row was compared. False: a better row may exist
    expected             how many hits there should be: min(k, rows that could match)
    returned             how many there are. The same as len(hits)
    stopped_early        True: the time limit ended the search
    method               "scan", "graph" or "mixed"
    rows_without_vector  rows that pass the filter but have no vector, so this search cannot find them
    unknown_fields       names in the filter that no row has. Probably a typing mistake
    seq                  the number of the last request that this search has seen

    >>> docs.search(text="hello")
    <Hits: a 0.2877 | 1 of 1 expected | exact>
    """

    def __init__(self, answer: Dict[str, Any]) -> None:
        super().__init__(Hit(hit) for hit in answer["results"])
        self.returned: int = answer["returned"]
        self.expected: int = answer["expected"]
        self.exact: bool = answer["exact"]
        self.method: str = answer["method"]
        self.stopped_early: bool = answer["stopped_early"]
        self.rows_without_vector: int = answer["rows_without_vector"]
        self.unknown_fields: List[str] = answer["unknown_fields"]
        self.seq: int = answer["seq"]

    def __repr__(self) -> str:
        best = ", ".join(f"{hit.id} {hit.score:.4g}" for hit in self[:3]) or "nothing"
        notes = [best + (", ..." if len(self) > 3 else ""), f"{self.returned} of {self.expected} expected"]
        notes.append("exact" if self.exact else "NOT EXACT")
        if self.stopped_early:
            notes.append("STOPPED EARLY")
        if self.rows_without_vector:
            notes.append(f"{self.rows_without_vector} rows have no vector")
        if self.unknown_fields:
            notes.append(f"UNKNOWN FIELDS in the filter: {', '.join(self.unknown_fields)}")
        return f"<Hits: {' | '.join(notes)}>"


@dataclass(frozen=True)
class WriteResult:
    """Every change returns it. `epoch` and `seq` together name the change, and no other one."""

    seq: int
    epoch: int


@dataclass(frozen=True)
class PutResult(WriteResult):
    durability: str  # the level that was reached: "disk" or "os"
    inserted: int
    replaced: int


@dataclass(frozen=True)
class SetResult(WriteResult):
    durability: str
    changed: int
    missing: List[str]  # ids that do not exist. set() does not create them


@dataclass(frozen=True)
class DeleteResult(WriteResult):
    durability: str
    deleted: int  # the rows that really existed


@dataclass(frozen=True)
class DryRun:
    """What delete(filter=..., dry_run=True) returns."""

    matching: int  # the rows that a delete would remove now


@dataclass(frozen=True)
class FolderCheck:
    """What vecwell.check_folder() returns. `if result:` is the same as `if result.ok:`."""

    ok: bool  # True: no problem
    open_error: Optional[str]  # why vecwell.open() refuses this folder. None: it does not
    problems: List[str]  # one text for each fault
    notes: List[str]  # these are no faults

    def __bool__(self) -> bool:
        return self.ok  # else `if vecwell.check_folder(folder):` would be true for a damaged folder


class VectorField(TypedDict, total=False):
    dim: int
    metric: str
    model: str  # only if you gave one


class Schema(TypedDict, total=False):
    """What Collection.show() returns: a dict with these keys."""

    name: str
    vectors: Dict[str, VectorField]
    default_vector: str  # only if there is a vector field
    text: List[str]
    fields: Dict[str, str]


class Quality(TypedDict):
    """What Collection.quality() returns: a dict with these keys."""

    recall: Optional[float]  # the share of the true best rows that the search finds. None: no samples
    range: Optional[List[float]]  # the 95% range of the recall: [low, high]
    lowest_5_percent: Optional[float]  # 5% of the queries have this recall or a lower one
    sample_size: int
    enough_data: bool  # False: fewer than 100 samples
    stopped_early: bool  # True: the time limit ended the report before the last query
    graph_searches: int  # the others were scans, which are always right
    queries_from: str  # "stored_rows" or "request"
    field: str  # the vector field
    k: int


class Purge(TypedDict):
    target_seq: int
    done: bool
    error: Optional[str]  # what holds the purge up. None: nothing
    tries_again: bool  # True: the library tries the failed step again by itself


class Stats(TypedDict, total=False):
    """What Database.stats() returns: a dict with these keys."""

    state: str  # see Database.health()
    reason: str  # only if the state is not "ready"
    seq: int
    durable_seq: int  # up to here, the changes survive a power cut
    flushed_seq: int
    purged_seq: int  # up to here, the bytes of deleted rows are gone from the folder
    epoch: int
    recovery: Dict[str, Any]  # what the last open found
    memory: Dict[str, int]
    job_error: Optional[str]  # why the last merge, graph or purge step failed. None: it did not
    old_files: int  # files that nobody needs, and that the library could not delete yet
    purge: Optional[Purge]  # the newest purge. None: nobody has asked for one since the open
    collections: Dict[str, Dict[str, Any]]  # rows, deleted_rows, segments, graphs, ... of each one
