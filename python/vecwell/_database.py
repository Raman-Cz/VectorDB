"""An open database: one folder with collections."""
import atexit
import os
import sys
import threading
import time
import weakref
from types import TracebackType
from typing import Any, Dict, List, Mapping, Optional, Set, Tuple, Type, Union

from . import _library
from ._answers import FolderCheck, Schema, Stats, WriteResult
from ._collection import Collection, names
from ._errors import AlreadyExists, Damaged, Error, InvalidArgument, Locked, NotFound, ReadOnly, add_to_message, error_from
from ._requests import to_json

# How long purge(wait=True) waits while the purge fails. The library tries again by itself: after 1
# second, then after longer times. So a short fault does not end the wait, but a full disk does.
ERROR_MUST_LAST = 10.0  # seconds

Folder = Union[str, "os.PathLike[str]"]


class Database:
    """An open database. vecwell.open() returns it.

    Use it from as many threads as you like. Only one process can have a folder open.

    >>> with vecwell.open("./data") as db:
    ...     docs = db.create_collection("docs", text="body")
    ...     docs.put({"id": "a", "text": "hello"})

    The end of the `with` block closes the database. Without `with`, call close(), or do nothing: the
    end of the program closes it too. A write with durability="disk" is safe as soon as it returns.
    """

    def __init__(self, folder: Folder, *, backup_dir: Optional[Folder] = None) -> None:
        self._handle = 0  # the number of the open database. 0: closed
        self._process = os.getpid()
        self._closing = threading.RLock()  # protects _handle, so that two threads do not close it twice
        self._warned: Set[Tuple[str, str]] = set()  # (collection, unknown field): one warning for each
        self.folder: str = _complete_path(folder)
        self._has_backup_dir = backup_dir is not None
        options = {} if backup_dir is None else {"backup_dir": _complete_path(backup_dir)}
        try:
            self._handle = _library.open_database(self.folder, to_json(options))
        except Locked as error:
            add_to_message(
                error,
                "Only one process can use a folder. Close the database there first, or let all processes "
                f"use one server: vecwell serve {self.folder}",
            )
            raise
        except Damaged as error:
            add_to_message(
                error,
                f"Nothing was changed. To see every fault: vecwell.check_folder({self.folder!r}). To read what is left "
                f"into a new folder: vecwell salvage {self.folder} NEW_FOLDER",
            )
            raise
        _open_databases.add(self)

    # --- Collections ---

    def create_collection(
        self,
        name: str,
        *,
        dim: Optional[int] = None,
        metric: Optional[str] = None,
        model: Optional[str] = None,
        text: Union[str, List[str], None] = None,
        fields: Optional[Mapping[str, str]] = None,
        vectors: Optional[Mapping[str, Mapping[str, Any]]] = None,
        default_vector: Optional[str] = None,
        exist_ok: bool = False,
    ) -> Collection:
        """Creates a collection.

        dim        the size of your vectors. Leave it out if you search by words only
        metric     "cosine" (the default), "dot" or "l2"
        model      the name of your embedding model. vecwell only stores it for you
        text       the name of the text field, or a list of names
        fields     metadata that gets an index: {"tenant": "string"}. Types: string, int, float, bool.
                   Other metadata is stored too, but filters on it are slower
        exist_ok   True: if the collection exists and has these fields, return it

        `dim` creates one vector field with the name "v1". For several fields, or for other names,
        use `vectors`: {"title": {"dim": 384}, "body": {"dim": 768, "metric": "dot"}}.

        >>> docs = db.create_collection("docs", dim=384, text="body", fields={"tenant": "string"})
        """
        wanted: Dict[str, Any] = {"name": name, "vectors": _vector_fields(dim, metric, model, vectors)}
        wanted["text"] = names(text) or []
        wanted["fields"] = fields or {}
        if default_vector is not None:
            wanted["default_vector"] = default_vector
        try:
            self._call("collections/create", wanted)
        except AlreadyExists as error:
            if not exist_ok:
                add_to_message(error, f"Use db.collection({name!r}), or create_collection(..., exist_ok=True)")
                raise
            difference = _difference(wanted, self.collection(name).show())
            if difference:
                raise AlreadyExists(f"the collection {name!r} exists, but {difference}") from None
        return Collection(self, name)

    def collection(self, name: str) -> Collection:
        """An existing collection. If there is none with this name, it raises NotFound.

        >>> docs = db.collection("docs")
        """
        found = Collection(self, name)
        found.show()
        return found

    def list_collections(self) -> List[Collection]:
        """All collections.

        >>> [collection.name for collection in db.list_collections()]
        ['docs']
        """
        answer = self._call("collections/list", {})
        return [Collection(self, schema["name"]) for schema in answer["collections"]]

    def drop_collection(self, name: str) -> WriteResult:
        """Deletes a collection with all of its rows. This cannot be undone.

        >>> db.drop_collection("docs")
        WriteResult(seq=7, epoch=1)
        """
        return self._change("collections/drop", {"collection": name})

    # --- Operation ---

    def stats(self) -> Stats:
        """Numbers about the database: rows, memory, and what the last open found.

        >>> db.stats()["collections"]["docs"]["rows"]
        1200
        """
        stats: Stats = self._call("stats", {})
        return stats

    def health(self) -> str:
        """ "ready", or another word if new writes are not safe. stats()["reason"] then says why.

        read_only    a write to the disk failed. Reads still work. Open the database again
        folder_gone  somebody deleted, moved or replaced the folder. Copy the rows that you need to
                     another database: everything that you write here is lost when the program ends

        >>> db.health()
        'ready'
        """
        state: str = self._call("health", {})["state"]
        return state

    def flush(self) -> int:
        """Moves all rows from the log to sealed files. Returns the last seq in them.

        You never need it for safety. It makes the next open faster.

        >>> db.flush()
        914
        """
        seq: int = self._call("admin/flush", {})["seq"]
        return seq

    def merge(self) -> None:
        """Starts to merge small files into larger ones, and returns at once.

        >>> db.merge()
        """
        self._call("admin/merge", {})

    def purge(self, *, wait: bool = False) -> int:
        """Removes the bytes of all deleted rows from the files in the folder.

        A deleted row never appears again, but its bytes stay on the disk until a purge. Returns the
        target: the purge is done when stats()["purged_seq"] reaches it. With wait=True, it returns
        after that, or raises an error if the purge fails for 10 seconds. Backups and snapshots of the
        operating system are not changed.

        >>> docs.delete(filter={"eq": ["tenant", "t1"]})
        >>> db.purge(wait=True)
        914
        """
        target: int = self._call("admin/purge", {})["target_seq"]
        if wait:
            self._wait_for_purge(target)
        return target

    def _wait_for_purge(self, target: int) -> None:
        # The library can wait too. But then Ctrl-C would do nothing until the purge ends.
        no_error_at = time.monotonic()
        while True:
            stats = self.stats()
            if stats["purged_seq"] >= target:
                return
            if stats["state"] != "ready":
                kind = ReadOnly if stats["state"] == "read_only" else NotFound  # the folder is gone
                raise kind(f"the purge cannot finish: {stats['reason']}")
            purge = stats["purge"]
            if purge is None or purge["error"] is None:
                no_error_at = time.monotonic()
            elif time.monotonic() - no_error_at > ERROR_MUST_LAST:
                raise _purge_failed(purge["error"])
            time.sleep(0.02)

    def check(self) -> None:
        """Reads and checks every file of the database. Raises Damaged if one is wrong. Never writes.

        >>> db.check()
        """
        self._call("admin/check", {})

    def backup(self, name: str) -> str:
        """Copies the database to a new folder below `backup_dir`, while it is in use. Returns the folder.

        The copy is a normal database: open it with vecwell.open(). It still holds the bytes of rows
        that are deleted but not purged.

        >>> db = vecwell.open("./data", backup_dir="./backups")
        >>> db.backup("2026-12-22")
        '/home/me/backups/2026-12-22'
        """
        if not self._has_backup_dir:
            raise InvalidArgument("there is no folder for backups. Name one: vecwell.open(folder, backup_dir='./backups')")
        folder: str = self._call("admin/backup", {"name": name})["folder"]
        return folder

    def close(self) -> None:
        """Closes the database. A second close does nothing. Calls in other threads end with an error.

        After a disk error, it raises that error: writes with durability="os" can be lost then. The
        database is closed all the same.

        >>> db.close()
        """
        # After a fork, the database belongs to the parent. The child must not even wait for a lock: a
        # thread that does not exist in the child may hold it.
        if os.getpid() != self._process:
            return
        with self._closing:
            handle, self._handle = self._handle, 0
        if handle != 0:
            _library.close(handle)

    @property
    def closed(self) -> bool:
        return self._handle == 0

    def __del__(self) -> None:
        if self._handle != 0:  # nobody uses the object any more, so the folder can be free for others
            self.close()

    def __enter__(self) -> "Database":
        return self

    def __exit__(
        self, kind: Optional[Type[BaseException]], error: Optional[BaseException], trace: Optional[TracebackType]
    ) -> None:
        try:
            self.close()
        except Error:
            if error is None:
                raise
            # The block already ends with an error. The program must see that one: it is the cause.

    def __repr__(self) -> str:
        return f"<vecwell.Database {self.folder!r}{' (closed)' if self.closed else ''}>"

    def __reduce__(self) -> str:
        raise TypeError("a database cannot go to another process or be copied. Pass the folder, and see vecwell.Locked")

    # --- For this package ---

    def _use(self) -> int:
        """The number of the open database. Every call starts here."""
        if os.getpid() != self._process:
            raise InvalidArgument(
                f"this database was opened by the process {self._process}, and this process is a fork of it. "
                "Only the process that opened a database can use it"
            )
        handle = self._handle  # another thread can close it now
        if handle == 0:
            _library.hold_daemon_thread_at_the_end()
            raise InvalidArgument("this database is closed. Open it again with vecwell.open()")
        return handle

    def _call(self, name: str, body: Mapping[str, Any]) -> Any:
        """Runs one call of docs/API.md. A value None means "not given"."""
        given = {key: value for key, value in body.items() if value is not None}
        return _library.call(self._use(), name, to_json(given))

    def _change(self, name: str, body: Mapping[str, Any]) -> WriteResult:
        answer = self._call(name, body)
        return WriteResult(seq=answer["seq"], epoch=answer["epoch"])


def _purge_failed(reason: str) -> Error:
    code, _, message = reason.partition(": ")
    error = error_from({"code": code, "message": message})
    add_to_message(
        error,
        "The bytes of deleted rows can still be in the folder. Remove the cause: the library tries again by itself, "
        "and a new purge() tries at once",
    )
    return error


def check_folder(folder: Folder) -> FolderCheck:
    """Reads and checks every file of a database that nobody has open. It never changes a file.

    Damage is no error here: it is in the result, with one text for each fault. If somebody has the
    folder open, it raises vecwell.Locked. Without a database there, it raises vecwell.NotFound. For
    a database that you have open, use Database.check().

    >>> result = vecwell.check_folder("./data")
    >>> result.ok, result.problems
    (True, [])
    """
    return FolderCheck(**_library.check_folder(_complete_path(folder)))


_open_databases: "weakref.WeakSet[Database]" = weakref.WeakSet()


@atexit.register
def _close_all() -> None:
    """Without this, threads of the library would still work while the program is taken apart."""
    _library.tell_that_the_program_ends()
    for database in list(_open_databases):
        try:
            database.close()
        except Error:  # show it, and close the others too
            sys.excepthook(*sys.exc_info())


def _complete_path(folder: Folder) -> str:
    """The full path without links. Database.folder and the messages show it, and it stays right after
    os.chdir()."""
    path = os.fspath(folder)
    if not isinstance(path, str) or not path or "\0" in path:
        raise InvalidArgument(f"a folder needs a path, not {path!r}")
    return os.path.realpath(path)


def _vector_fields(
    dim: Optional[int], metric: Optional[str], model: Optional[str], vectors: Optional[Mapping[str, Mapping[str, Any]]]
) -> Dict[str, Any]:
    if vectors is not None:
        if dim is not None or metric is not None or model is not None:
            raise InvalidArgument("use either 'vectors', or 'dim' with 'metric' and 'model'")
        return {name: {"metric": "cosine", **dict(field)} for name, field in vectors.items()}
    if dim is None:
        if metric is not None or model is not None:
            raise InvalidArgument("'metric' and 'model' need 'dim', the size of your vectors")
        return {}
    field = {"dim": dim, "metric": metric or "cosine"}
    return {"v1": field if model is None else {**field, "model": model}}


def _difference(wanted: Mapping[str, Any], found: Schema) -> str:
    """Why the existing collection is not good enough. Empty if it has everything that is wanted."""
    for name, field in wanted["vectors"].items():
        existing = found["vectors"].get(name)
        if existing is None:
            return f"it has no vector field {name!r}"
        for key, value in field.items():
            if existing.get(key) != value:
                return f"its vector field {name!r} has the {key} {existing.get(key)!r}, not {value!r}"
    for name in wanted["text"]:
        if name not in found["text"]:
            return f"it has no text field {name!r}"
    for name, kind in wanted["fields"].items():
        if name not in found["fields"]:
            return f"it has no field {name!r}"
        if found["fields"][name] != kind:
            return f"its field {name!r} has the type {found['fields'][name]!r}, not {kind!r}"
    default = wanted.get("default_vector")
    if default is not None and found.get("default_vector") != default:
        return f"its default vector field is {found.get('default_vector')!r}, not {default!r}"
    return ""
