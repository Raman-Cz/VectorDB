"""The errors of vecwell: one class for each code of docs/API.md section 1."""
from typing import Any, Dict, Optional, Type


class Error(Exception):
    """Every error of vecwell. The subclasses name the codes that a program can handle.

    code     the name in docs/API.md, for example "not_found"
    message  what happened, in words
    row      the position of the wrong row in your rows, if one row is wrong. The first row has 0
    stored   only from put_many() and set_many(): how many rows, counted from the first one, are
             stored for sure

    >>> try:
    ...     db.collection("dcos")
    ... except vecwell.NotFound as error:
    ...     print(error.code, error.message)
    not_found there is no collection 'dcos'
    """

    code: str = "internal"

    # Python copies an error between processes by calling the class with `args` again. So the
    # message is the only argument that is required, and the rest travels in __dict__.
    def __init__(self, message: str, *, row: Optional[int] = None) -> None:
        super().__init__(message)
        self.message = message
        self.row = row
        self.stored: Optional[int] = None

    def __str__(self) -> str:
        return self.message if self.row is None else f"{self.message} (row {self.row}, counted from 0)"


class InvalidArgument(Error, ValueError):
    """The request breaks a rule, or the database is closed. Nothing changed."""

    code = "invalid_argument"


class NotFound(Error):
    """There is no collection or field with this name."""

    code = "not_found"


class AlreadyExists(Error):
    """The name is taken."""

    code = "already_exists"


class TooLarge(Error):
    """A limit of docs/API.md section 8 was passed. Nothing changed."""

    code = "too_large"


class ResourceExhausted(Error):
    """The budget for memory or disk is full. Nothing changed. Try later, or free some space."""

    code = "resource_exhausted"


class OutcomeUnknown(Error):
    """The write may or may not exist. Open the database again and look."""

    code = "outcome_unknown"


class IoError(Error):
    """The operating system reported an error. Nothing changed."""

    code = "io_error"


class ReadOnly(Error):
    """A write to the disk failed earlier. Reads still work. Open the database again to write."""

    code = "read_only"


class Damaged(Error):
    """Stored data failed a check."""

    code = "damaged"


class Locked(Error):
    """Another process has this folder open. Only one process can have it open at a time."""

    code = "locked"


class Internal(Error):
    """A bug in vecwell. If this was a write, nobody knows its outcome."""

    code = "internal"


class SearchWarning(UserWarning):
    """An answer is probably not what you wanted: a filter names an unknown field, or time ran out."""


_BY_CODE: Dict[str, Type[Error]] = {
    kind.code: kind
    for kind in (
        InvalidArgument,
        NotFound,
        AlreadyExists,
        TooLarge,
        ResourceExhausted,
        OutcomeUnknown,
        IoError,
        ReadOnly,
        Damaged,
        Locked,
        Internal,
    )
}


def error_from(answer: Dict[str, Any]) -> Error:
    """Turns {"code": ..., "message": ..., "row": ...} into the right class."""
    code = answer["code"]
    error = _BY_CODE.get(code, Error)(answer["message"], row=answer.get("row"))
    error.code = code
    return error


def add_to_message(error: Error, text: str) -> None:
    """One more sentence, for example what to do now."""
    error.message = f"{error.message}. {text}"
    error.args = (error.message,)
