"""One collection: rows with vectors, text and metadata."""
import warnings
from typing import TYPE_CHECKING, Any, Dict, Iterable, Iterator, List, Literal, Mapping, Optional, Union, overload

from ._answers import DeleteResult, DryRun, Hits, Page, PutResult, Quality, Row, Rows, Schema, SetResult, WriteResult
from ._errors import InvalidArgument, SearchWarning, TooLarge, add_to_message
from ._many import ManyWriter
from ._requests import MAX_ROWS, Request, pack_row, to_numbers

if TYPE_CHECKING:
    from ._database import Database

RowDict = Mapping[str, Any]
Filter = Mapping[str, Any]
Names = Union[str, Iterable[str]]

_TEXT_AND_METADATA = ("text", "metadata")
_LIST_ALL_PAGE = 1000


def names(value: Optional[Names]) -> Optional[List[str]]:
    """One name is a list with one name. Without this rule, "abc" would be the names a, b and c."""
    if value is None:
        return None
    return [value] if isinstance(value, str) else list(value)


class Collection:
    """Rows with vectors, text and metadata. Database.create_collection() and .collection() return it.

    A row is a dict:

        {"id": "a",                            a string, 1 to 512 bytes
         "vector": [0.1, 0.2],                 a list, a numpy array, or left out
         "text": "hello",                      or left out
         "metadata": {"tenant": "t1"}}         or left out

    With several vector fields or text fields, use their names:
    {"id": "a", "vectors": {"v1": [...], "v2": [...]}, "text": {"title": "...", "body": "..."}}.

    A filter is a dict too: {"eq": ["tenant", "t1"]}. The others are ne, in, lt, lte, gt, gte, exists,
    contains, and, or, not. Example: {"and": [{"gte": ["year", 2020]}, {"not": {"exists": "lang"}}]}.

    Every change has `durability`. With "disk", the default, it survives a power cut when the method
    returns. With "os", it is faster and survives a killed process, but maybe not a power cut.

    >>> docs = db.create_collection("docs", dim=2, text="body", fields={"tenant": "string"})
    >>> docs.put({"id": "a", "vector": [0.1, 0.2], "text": "hello", "metadata": {"tenant": "t1"}})
    >>> docs.search(vector=[0.1, 0.2], text="hello")
    """

    def __init__(self, database: "Database", name: str) -> None:
        self.database = database
        self.name = name

    def __repr__(self) -> str:
        return f"<vecwell.Collection {self.name!r} in {self.database.folder!r}>"

    # --- Writing ---

    def put(self, rows: Union[RowDict, Iterable[RowDict]], *, durability: str = "disk") -> PutResult:
        """Adds rows, or replaces the rows with the same ids. All of them are stored, or none.

        A replaced row loses every part that the new row does not have. To change parts, use set().
        One call takes at most 10,000 rows and 64 MiB. put_many() has no limit.

        >>> docs.put([{"id": "a", "text": "hello"}, {"id": "b", "text": "good morning"}])
        PutResult(seq=2, epoch=1, durability='disk', inserted=2, replaced=0)
        """
        return PutResult(**self._write("rows/put", rows, durability))

    def put_many(self, rows: Iterable[RowDict], *, durability: str = "disk") -> PutResult:
        """Like put(), for any number of rows, also from a generator.

        THIS IS NOT ONE ATOMIC CHANGE. It splits the rows into several requests and sends them one
        after the other. If one fails, the error has `stored`: so many rows, counted from the first
        one, are stored for sure. You can always start again from the first row, because a second put
        of the same row changes nothing. If your generator raises an error, or after Ctrl-C, the
        requests before it are stored too.

        Only a part of the rows is in memory at the same time. For a progress bar, wrap the rows:
        docs.put_many(tqdm(rows)).

        >>> docs.put_many({"id": str(i), "vector": v} for i, v in enumerate(vectors))
        PutResult(seq=22, epoch=1, durability='disk', inserted=100000, replaced=0)
        """
        return PutResult(**self._write_many("rows/put", rows, durability))

    def set(self, rows: Union[RowDict, Iterable[RowDict]], *, durability: str = "disk") -> SetResult:
        """Changes parts of rows. Parts that you do not name stay. All changes happen, or none.

        In metadata, each named key changes, and None removes a key. {"vectors": {"v1": None}} removes
        a vector. A row that does not exist is not created: its id is in `missing`.

        >>> docs.set({"id": "a", "metadata": {"year": 2026}})
        SetResult(seq=3, epoch=1, durability='disk', changed=1, missing=[])
        """
        return SetResult(**self._write("rows/set", rows, durability))

    def set_many(self, rows: Iterable[RowDict], *, durability: str = "disk") -> SetResult:
        """Like set(), for any number of rows. It is not one atomic change: see put_many().

        >>> todo = docs.list_all(missing_vector="v2")
        >>> docs.set_many({"id": row.id, "vectors": {"v2": embed(row.text)}} for row in todo)
        SetResult(seq=31, epoch=1, durability='disk', changed=1200, missing=[])
        """
        return SetResult(**self._write_many("rows/set", rows, durability))

    @overload
    def delete(
        self, ids: Optional[Names] = ..., *, filter: Optional[Filter] = ..., dry_run: Literal[False] = ..., durability: str = ...
    ) -> DeleteResult: ...
    @overload
    def delete(
        self, ids: Optional[Names] = ..., *, filter: Optional[Filter] = ..., dry_run: Literal[True], durability: str = ...
    ) -> DryRun: ...
    def delete(
        self, ids: Optional[Names] = None, *, filter: Optional[Filter] = None, dry_run: bool = False, durability: str = "disk"
    ) -> Union[DeleteResult, DryRun]:
        """Deletes rows by their ids, or every row that a filter matches. It says how many really existed.

        A deleted row never appears again. Its bytes leave the disk at the next Database.purge().
        The filter can use declared fields only: see `fields` in Database.create_collection().
        dry_run=True counts the rows of a filter and deletes nothing.

        >>> docs.delete(["a", "zz"])
        DeleteResult(seq=4, epoch=1, durability='disk', deleted=1)
        >>> docs.delete(filter={"eq": ["tenant", "t1"]}, dry_run=True)
        DryRun(matching=37)
        """
        body = {"ids": names(ids), "filter": filter, "durability": durability, "dry_run": dry_run}
        answer = self._call("rows/delete", body)
        return DryRun(**answer) if dry_run else DeleteResult(**answer)

    # --- Reading ---

    @overload
    def get(self, ids: str, *, include: Names = ...) -> Optional[Row]: ...  # type: ignore[overload-overlap]
    @overload
    def get(self, ids: Iterable[str], *, include: Names = ...) -> Rows: ...
    def get(self, ids: Names, *, include: Names = ("vectors", "text", "metadata")) -> Union[Optional[Row], Rows]:
        """One id gives its Row, or None. Several ids give a list of Row, in the same order.

        >>> docs.get("a").text
        'hello'
        >>> rows = docs.get(["a", "b", "zz"])
        >>> len(rows), rows.missing
        (2, ['zz'])
        """
        rows = Rows(self._call("rows/get", {"ids": names(ids), "include": names(include)}))
        if isinstance(ids, str):
            return rows[0] if rows else None
        return rows

    def list(
        self,
        *,
        filter: Optional[Filter] = None,
        missing_vector: Optional[str] = None,
        limit: int = 100,
        after: Optional[str] = None,
        include: Names = _TEXT_AND_METADATA,
    ) -> Page:
        """One page of rows, in the order of their ids. For all rows, use list_all().

        missing_vector  only rows that have no value in this vector field
        after           the last id of the page before: page.next

        A filter with a field that no row has gives a SearchWarning, once for each name.

        >>> page = docs.list(filter={"eq": ["tenant", "t1"]}, limit=10)
        >>> page.total, page.next
        (37, 'row-0009')
        """
        page = self._page(filter, missing_vector, limit, after, include)
        self._warn_of_unknown_fields(page.unknown_fields)
        return page

    def list_all(
        self, *, filter: Optional[Filter] = None, missing_vector: Optional[str] = None, include: Names = _TEXT_AND_METADATA
    ) -> Iterator[Row]:
        """Every row, one by one, in the order of their ids. It reads page after page.

        You can change rows while you read. A row that exists all the time appears exactly once.

        >>> for row in docs.list_all():
        ...     print(row.id)
        """
        after: Optional[str] = None
        include = names(include) or []
        while True:
            page = self._page(filter, missing_vector, _LIST_ALL_PAGE, after, include)
            self._warn_of_unknown_fields(page.unknown_fields)
            yield from page
            if page.next is None:
                return
            after = page.next

    def count(self, *, filter: Optional[Filter] = None) -> int:
        """The number of rows, or of the rows that match a filter.

        >>> docs.count()
        1200
        """
        page = self._page(filter, None, 1, None, ())
        self._warn_of_unknown_fields(page.unknown_fields)
        return page.total

    def search(
        self,
        *,
        vector: Optional[Iterable[float]] = None,
        text: Optional[str] = None,
        k: int = 10,
        filter: Optional[Filter] = None,
        vector_field: Optional[str] = None,
        text_fields: Optional[Names] = None,
        exact: bool = False,
        effort: Optional[int] = None,
        time_limit_ms: Optional[int] = None,
        include: Names = _TEXT_AND_METADATA,
    ) -> Hits:
        """The k best rows for a vector, for words, or for both together (hybrid search).

        exact          True: compare every row, also where a faster graph exists
        effort         how hard the graph search looks, 10 to 4096. More is slower and more accurate
        time_limit_ms  end the search after this time, with what it has. Without it: 10 seconds
        include        the parts of the rows that you want: "text", "metadata", "vectors"

        Look at hits.exact, hits.expected and hits.stopped_early to see how complete the answer is.
        A filter with a field that no row has gives a SearchWarning, once for each name. A search
        that needs more than 10 seconds and that you gave no limit gives one too.

        A filter is not access control. For strict separation, use one collection for each tenant.

        >>> hits = docs.search(vector=embed("disk full"), text="error E1234", k=3)
        >>> hits
        <Hits: b 0.03252, a 0.03202 | 2 of 2 expected | exact>
        """
        body = {
            "vector": None if vector is None else to_numbers(vector).tolist(),
            "text": text,
            "k": k,
            "filter": filter,
            "vector_field": vector_field,
            "text_fields": names(text_fields),
            "exact": exact,
            "effort": effort,
            "time_limit_ms": time_limit_ms,
            "include": names(include),
        }
        hits = Hits(self._call("search", body))
        self._warn_of_unknown_fields(hits.unknown_fields)
        if hits.stopped_early and time_limit_ms is None:
            problem = "the search ended after 10 seconds, so better rows may be missing. Give your own time_limit_ms"
            warnings.warn(problem, SearchWarning, stacklevel=2)  # 2: Python shows the line that called search()
        return hits

    def quality(
        self,
        *,
        samples: Optional[int] = None,
        queries: Optional[Iterable[Iterable[float]]] = None,
        field: Optional[str] = None,
        k: int = 10,
        time_limit_ms: Optional[int] = None,
    ) -> Quality:
        """Compares normal searches with exact ones. The answer says how many of the best rows they find.

        Give your own queries if you can. Without them it takes stored rows (100, or `samples`), and
        these are easier to find. `field` is the vector field, if you do not mean the default one.
        Without time_limit_ms, the report ends after 30 seconds, and a SearchWarning says so.

        >>> docs.quality(samples=200)["recall"]
        0.9935
        """
        vectors = None if queries is None else [to_numbers(query).tolist() for query in queries]
        body = {"samples": samples, "queries": vectors, "field": field, "k": k, "time_limit_ms": time_limit_ms}
        quality: Quality = self._call("quality", body)
        if quality["stopped_early"] and time_limit_ms is None:
            problem = f"the report ended after 30 seconds, with {quality['sample_size']} queries. Give your own time_limit_ms"
            warnings.warn(problem, SearchWarning, stacklevel=2)
        return quality

    # --- Fields ---

    def show(self) -> Schema:
        """The fields of the collection.

        >>> docs.show()
        {'name': 'docs', 'vectors': {'v1': {'dim': 384, 'metric': 'cosine'}}, 'default_vector': 'v1',
         'text': ['body'], 'fields': {'tenant': 'string'}}
        """
        schema: Schema = self._call("collections/show", {})
        return schema

    def add_vector(self, name: str, dim: int, *, metric: str = "cosine", model: Optional[str] = None) -> WriteResult:
        """Adds a vector field, for example for a new embedding model. This is the complete change:

        >>> docs.add_vector("v2", dim=1024, model="my-model-2")
        >>> todo = docs.list_all(missing_vector="v2")
        >>> docs.set_many({"id": row.id, "vectors": {"v2": embed(row.text)}} for row in todo)
        >>> docs.set_default_vector("v2")
        >>> docs.drop_vector("v1")
        """
        field = {"name": name, "dim": dim, "metric": metric}
        return self._change({"add_vector": field if model is None else {**field, "model": model}})

    def set_default_vector(self, name: str, *, force: bool = False) -> WriteResult:
        """Names the vector field that "vector" means. It is refused while rows lack the new vector.

        force=True does it anyway. Searches then cannot find the rows without this vector.

        >>> docs.set_default_vector("v2")
        """
        return self._change({"default_vector": name, "force": force or None})

    def drop_vector(self, name: str) -> WriteResult:
        """Removes a vector field from all rows. This cannot be undone.

        >>> docs.drop_vector("v1")
        """
        return self._change({"drop_vector": name})

    def add_text(self, name: str) -> WriteResult:
        """Adds a text field.

        >>> docs.add_text("title")
        """
        return self._change({"add_text": name})

    def add_field(self, name: str, type: str) -> WriteResult:
        """Gives a metadata field an index. The type is string, int, float or bool.

        It is refused if a stored row has a value of another type.

        >>> docs.add_field("lang", "string")
        """
        return self._change({"add_field": {"name": name, "type": type}})

    # --- For this package ---

    def _call(self, name: str, body: Dict[str, Any]) -> Any:
        return self.database._call(name, {"collection": self.name, **body})

    def _page(
        self, filter: Optional[Filter], missing_vector: Optional[str], limit: int, after: Optional[str], include: Names
    ) -> Page:
        body = {"filter": filter, "missing_vector": missing_vector, "limit": limit, "after": after, "include": names(include)}
        return Page(self._call("rows/list", body))

    def _change(self, action: Dict[str, Any]) -> WriteResult:
        return self.database._change("collections/fields", {"collection": self.name, **action})

    def _write(self, call: str, rows: Union[RowDict, Iterable[RowDict]], durability: str) -> Dict[str, Any]:
        """One request with all rows."""
        many = "put_many()" if call == "rows/put" else "set_many()"
        request = Request()
        for position, row in enumerate([rows] if isinstance(rows, Mapping) else rows):
            if position == MAX_ROWS:  # do not read a million rows only to refuse them
                raise TooLarge(f"a request has at most {MAX_ROWS:,} rows. {many} takes any number of rows")
            request.add(pack_row(row, position))
        try:
            return request.send(self.database._use(), call, self.name, durability)
        except TooLarge as error:
            if error.row is None:
                add_to_message(error, f"{many} splits the rows into several requests")
            raise

    def _write_many(self, call: str, rows: Iterable[RowDict], durability: str) -> Dict[str, Any]:
        if isinstance(rows, Mapping):
            raise InvalidArgument("this takes a list of rows. For one row, use put() or set()")
        return ManyWriter(self.database._use, call, self.name, durability).write(rows)

    def _warn_of_unknown_fields(self, fields: List[str]) -> None:
        """One warning for each field that the user has not heard of yet. Call it directly from a public
        method: Python then shows the line of the user, which is 3 calls away."""
        heard = self.database._warned
        new = [field for field in fields if (self.name, field) not in heard]
        heard.update((self.name, field) for field in new)
        for field in new:
            problem = f"no row in {self.name!r} has the field {field!r} of your filter. Is it a typing mistake?"
            warnings.warn(problem, SearchWarning, stacklevel=3)
