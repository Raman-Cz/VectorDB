"""What every product must offer, so that one program can measure all of them.

A Product owns the server process or the open library. A Connection is what one client uses.
The clock covers a whole call of a Connection: from numbers in Python to row numbers in Python.
"""
import pathlib
from collections.abc import Callable
from dataclasses import dataclass, field
from typing import Any

import numpy as np

# vecwell builds its indexes with 4 threads and has no option for it. The "tuned" setting of each
# other product gets the same number. The "default" setting keeps the product's own choice.
BUILD_THREADS = 4
SEARCH_THREADS = 8


@dataclass
class Batch:
    """Rows to store. `numbers` are the row numbers in the data set, and the ids come from them."""

    numbers: list[int]
    vectors: np.ndarray
    n: list[int]
    texts: list[str] | None = None


@dataclass
class Settings:
    """How a product is used. Each choice names its source, so that a reader can object to it."""

    batch_rows: int
    load_clients: int
    efforts: list[dict]  # from fast to accurate. Each one is given to Connection.search
    source: str
    options: dict[str, Any] = field(default_factory=dict)


class Connection:
    def empty(self) -> None:
        """The cheapest call that the product has: the cost of asking, without an answer to compute."""
        raise NotImplementedError

    def put(self, batch: Batch, safety: str | None = None) -> None:
        """Returns when the product confirms the rows. `safety` is one of Product.safety_levels."""
        raise NotImplementedError

    def search(self, vector: np.ndarray, k: int, effort: dict, limit: int | None) -> list[int]:
        """The row numbers of the best rows with `n < limit`, best first."""
        raise NotImplementedError

    def search_words(self, text: str, k: int) -> list[int] | None:
        """None if the product cannot do this on one machine."""
        raise NotImplementedError

    def search_both(self, vector: np.ndarray, text: str, k: int) -> list[int] | None:
        raise NotImplementedError


class Product:
    name = ""
    in_process = False  # True: the clients are threads of the measuring program. False: processes
    # Name of the setting for one write, and what a success means. bench/compare/sync_probe.c checks it.
    safety_levels: dict[str, str] = {}

    def __init__(self, folder: pathlib.Path, variant: str):
        self.folder = pathlib.Path(folder)
        self.variant = variant
        self.settings = self.settings_for(variant)

    def settings_for(self, variant: str) -> Settings:
        raise NotImplementedError

    def open(self) -> None:
        """Opens the folder, or creates it."""
        raise NotImplementedError

    def close(self) -> None:
        raise NotImplementedError

    def pid(self) -> int:
        """The process that holds the data."""
        raise NotImplementedError

    def create(self, dim: int, with_texts: bool) -> None:
        raise NotImplementedError

    def connector(self) -> Callable[[], Connection]:
        """Makes one Connection for each client. For a server, it can be sent to another process."""
        raise NotImplementedError

    def prepare_search(self, queries: np.ndarray) -> None:
        """For choices that a user would make once for his data. Not part of any measured time."""

    def set_effort(self, effort: dict) -> None:
        """For products where the effort belongs to the open collection. Not part of any measured time."""

    def make_safe(self) -> None:
        """After the last confirmed row. Returns when all rows have reached the best safety level of this setting."""

    def build_indexes(self) -> None:
        """Index work that the product does not do on its own."""

    def is_settled(self) -> bool:
        """False while the product says that it still has background work. The caller also looks at the processor."""
        return True

    def rows_without_index(self) -> int:
        """Rows that every search compares one by one, although an index exists for the others."""
        raise NotImplementedError

    def describe(self) -> dict:
        """Version, and what the product says about its indexes."""
        raise NotImplementedError
