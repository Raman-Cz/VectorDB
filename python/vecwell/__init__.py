"""vecwell: one local store for text and vectors.

Keyword search and vector search together. Deleted means gone. It tells you when an answer is not
complete. It runs inside of your program: there is no server, no account and no model.

    import vecwell

    db = vecwell.open("./data")
    docs = db.create_collection("docs", dim=3, text="body", fields={"tenant": "string"}, exist_ok=True)
    docs.put([
        {"id": "a", "vector": [1, 0, 0], "text": "the disk is full", "metadata": {"tenant": "t1"}},
        {"id": "b", "vector": [0, 1, 0], "text": "error E1234", "metadata": {"tenant": "t2"}},
    ])
    for hit in docs.search(vector=[0, 0.9, 0.1], text="error E1234"):
        print(hit.id, hit.score, hit.text)
    docs.delete(filter={"eq": ["tenant", "t1"]})
    db.close()

THREADS: use one Database in all threads. Other threads run while a call works. With asyncio, use
asyncio.to_thread(docs.search, text="...").

PROCESSES: one process at a time can have a folder open. A second one gets vecwell.Locked. After a
fork, for example in multiprocessing or gunicorn, open the database in the child, not before the fork.

This is version 0.1 alpha. Keep a copy of data that you cannot create again.
"""
from typing import Optional

from ._answers import (
    DeleteResult,
    DryRun,
    FolderCheck,
    Hit,
    Hits,
    Page,
    PutResult,
    Quality,
    Row,
    Rows,
    Schema,
    SetResult,
    Stats,
    WriteResult,
)
from ._collection import Collection
from ._database import Database, Folder, check_folder
from ._errors import (
    AlreadyExists,
    Damaged,
    Error,
    Internal,
    InvalidArgument,
    IoError,
    Locked,
    NotFound,
    OutcomeUnknown,
    ReadOnly,
    ResourceExhausted,
    SearchWarning,
    TooLarge,
)
from ._library import __version__

__all__ = [
    "AlreadyExists",
    "Collection",
    "Damaged",
    "Database",
    "DeleteResult",
    "DryRun",
    "Error",
    "FolderCheck",
    "Hit",
    "Hits",
    "Internal",
    "InvalidArgument",
    "IoError",
    "Locked",
    "NotFound",
    "OutcomeUnknown",
    "Page",
    "PutResult",
    "Quality",
    "ReadOnly",
    "ResourceExhausted",
    "Row",
    "Rows",
    "Schema",
    "SearchWarning",
    "SetResult",
    "Stats",
    "TooLarge",
    "WriteResult",
    "check_folder",
    "open",
]

# An error then shows as "vecwell.NotFound", the name that a program uses to catch it, and not as
# "vecwell._errors.NotFound".
for _name in __all__[:-1]:
    globals()[_name].__module__ = "vecwell"


def open(folder: Folder, *, backup_dir: Optional[Folder] = None) -> Database:
    """Opens the database in a folder, and creates it if there is none.

    backup_dir  the folder for Database.backup()

    If another process has the folder open, it raises vecwell.Locked at once. If confirmed data is
    damaged, it raises vecwell.Damaged and changes nothing.

    >>> db = vecwell.open("./data")
    """
    return Database(folder, backup_dir=backup_dir)
