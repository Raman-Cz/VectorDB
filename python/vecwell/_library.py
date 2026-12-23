"""The C interface include/vecwell.h, called with ctypes. No other file knows about C.

ctypes gives the global lock of Python back while a C function runs, so other threads go on.
"""
import ctypes
import json
import os
import sys
import threading
import time
from array import array
from typing import Any, List, Optional

from ._errors import OutcomeUnknown, error_from

__version__ = "0.1.0"

_OK = 0


def _library_path() -> str:
    # For work on vecwell itself: a library that is not inside of the package.
    chosen = os.environ.get("VECWELL_LIBRARY")
    if chosen:
        return chosen
    name = "libvecwell.dylib" if sys.platform == "darwin" else "libvecwell.so"
    return os.path.join(os.path.dirname(os.path.abspath(__file__)), name)


def _load() -> ctypes.CDLL:
    path = _library_path()
    try:
        library = ctypes.CDLL(path)
    except OSError as error:
        raise ImportError(
            f"vecwell cannot load its library {path}: {error}. The package on PyPI has it for macOS on ARM64. "
            "From the sources, build a wheel with tools/build_wheel.sh, or set VECWELL_LIBRARY to a library"
        ) from None
    answer: List[Any] = [ctypes.POINTER(ctypes.c_void_p), ctypes.POINTER(ctypes.c_size_t)]
    text: List[Any] = [ctypes.c_char_p, ctypes.c_size_t]
    library.vecwell_open.argtypes = [ctypes.c_char_p, *text, ctypes.POINTER(ctypes.c_uint64), *answer]
    library.vecwell_call.argtypes = [ctypes.c_uint64, ctypes.c_char_p, *text, *answer]
    numbers: List[Any] = [ctypes.c_char_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_size_t]  # field, numbers, rows, dim
    for function in (library.vecwell_put_vectors, library.vecwell_set_vectors):
        function.argtypes = [ctypes.c_uint64, *text, *numbers, *answer]
    library.vecwell_check_folder.argtypes = [ctypes.c_char_p, *answer]
    library.vecwell_close.argtypes = [ctypes.c_uint64, *answer]
    library.vecwell_free.argtypes = [ctypes.c_void_p]
    library.vecwell_free.restype = None
    library.vecwell_version.argtypes = []
    library.vecwell_version.restype = ctypes.c_char_p
    version = library.vecwell_version().decode()
    if version != __version__:
        raise ImportError(f"the library {path} has the version {version}, but the Python package has {__version__}")
    return library


_c = _load()

_program_ends = threading.Event()


def tell_that_the_program_ends() -> None:
    _program_ends.set()


def hold_daemon_thread_at_the_end() -> None:
    """Call this before an error is raised because the database is closed.

    When a program ends, its databases are closed, and a daemon thread can still be inside of a call.
    An error there is printed while Python stops, and this can crash Python. So the thread sleeps
    until the process is gone. Python itself does the same with daemon threads a moment later.
    """
    while _program_ends.is_set() and threading.current_thread().daemon:
        time.sleep(1)


def _run(function: Any, *arguments: Any) -> Any:
    """Calls one C function. Returns its answer, or raises it if it is an error."""
    address = ctypes.c_void_p()
    length = ctypes.c_size_t()
    result = function(*arguments, ctypes.byref(address), ctypes.byref(length))
    if not address:
        raise OutcomeUnknown("there was no memory for the answer. If this was a write, it may be stored")
    try:
        text = str((ctypes.c_char * length.value).from_address(address.value or 0), "utf-8")
    finally:
        _c.vecwell_free(address)
    answer = json.loads(text)
    if result != _OK:
        hold_daemon_thread_at_the_end()
        raise error_from(answer["error"])
    return answer


def open_database(folder: str, options: bytes) -> int:
    handle = ctypes.c_uint64()
    _run(_c.vecwell_open, os.fsencode(folder), options, len(options), ctypes.byref(handle))
    return handle.value


def call(handle: int, name: str, body: bytes) -> Any:
    return _run(_c.vecwell_call, handle, name.encode(), body, len(body))


def call_with_vectors(
    handle: int, name: str, body: bytes, field: Optional[str], numbers: "array[float]", rows: int, dim: int
) -> Any:
    """rows/put or rows/set with vectors as numbers. `field` is None for the default field of the collection."""
    function = {"rows/put": _c.vecwell_put_vectors, "rows/set": _c.vecwell_set_vectors}[name]
    field_name = None if field is None else field.encode()
    return _run(function, handle, body, len(body), field_name, numbers.buffer_info()[0], rows, dim)


def check_folder(folder: str) -> Any:
    return _run(_c.vecwell_check_folder, os.fsencode(folder))


def close(handle: int) -> None:
    _run(_c.vecwell_close, handle)
