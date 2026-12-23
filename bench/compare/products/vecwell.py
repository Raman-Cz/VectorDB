"""vecwell, once through its server and once through its C library (ctypes)."""
import ctypes
import functools
import os
import pathlib
import subprocess

import orjson

from bench.common.http_client import HttpClient
from bench.common.servers import REPOSITORY, VecwellServer
from bench.compare.products.base import Batch, Connection, Product, Settings

LIBRARY = pathlib.Path(os.environ.get("VECWELL_LIBRARY", REPOSITORY / "build/release/libvecwell.dylib"))
EFFORTS = [{"effort": effort} for effort in (10, 20, 40, 80, 160, 320, 640)]
SAFETY = {
    "disk": "F_FULLFSYNC before the answer. Made to survive a power cut. This is the default",
    "os": "written, not synced. Survives a killed process",
}


class VecwellConnection(Connection):
    """Builds the JSON texts. The two classes below only differ in how a text reaches the engine."""

    def call(self, name: str, body: dict) -> dict:
        raise NotImplementedError

    def put(self, batch: Batch, safety: str | None = None) -> None:
        self.call("rows/put", {"rows": rows_without_vectors(batch, batch.vectors), "durability": safety or "disk"})

    def search(self, vector, k, effort, limit) -> list[int]:
        body = {"vector": vector, "k": k, "effort": effort["effort"]}
        if limit is not None:
            body["filter"] = {"lt": ["n", limit]}
        return self._numbers(body)

    def search_words(self, text, k):
        return self._numbers({"text": text, "k": k})

    def search_both(self, vector, text, k):
        return self._numbers({"vector": vector, "text": text, "k": k})

    def _numbers(self, body: dict) -> list[int]:
        return [int(row["id"][1:]) for row in self.call("search", body)["results"]]


def rows_without_vectors(batch: Batch, vectors=None) -> list[dict]:
    rows = [{"id": f"r{number}", "metadata": {"n": n}} for number, n in zip(batch.numbers, batch.n)]
    if vectors is not None:
        for row, vector in zip(rows, vectors):
            row["vector"] = vector
    if batch.texts is not None:
        for row, text in zip(rows, batch.texts):
            row["text"] = text
    return rows


def schema(dim: int, with_texts: bool) -> dict:
    body = {"name": "docs", "vectors": {"v": {"dim": dim, "metric": "cosine"}}, "fields": {"n": "int"}}
    return {**body, "text": ["body"]} if with_texts else body


class HttpConnection(VecwellConnection):
    def __init__(self, port: int):
        self.client = HttpClient(port)

    def empty(self) -> None:
        self.client.request("GET", "/v1/health")

    def call(self, name: str, body: dict) -> dict:
        text = orjson.dumps(body, option=orjson.OPT_SERIALIZE_NUMPY)
        return orjson.loads(self.client.request("POST", f"/v1/collections/docs/{name}", text))


class LibraryConnection(VecwellConnection):
    def __init__(self, library: "Library"):
        self.library = library

    def empty(self) -> None:
        self.library.call("health", {})

    def call(self, name: str, body: dict) -> dict:
        return self.library.call(name, {"collection": "docs", **body})

    def put(self, batch: Batch, safety: str | None = None) -> None:
        body = {"collection": "docs", "rows": rows_without_vectors(batch), "durability": safety or "disk"}
        self.library.put_vectors(body, batch.vectors)


class Library:
    """include/vecwell.h, as far as this comparison needs it."""

    def __init__(self, folder: pathlib.Path):
        self.c = ctypes.CDLL(str(LIBRARY))
        self.c.vecwell_free.argtypes = [ctypes.c_void_p]
        self.c.vecwell_free.restype = None
        self.c.vecwell_version.restype = ctypes.c_char_p
        self.db = ctypes.c_uint64()
        self._run(self.c.vecwell_open, str(folder).encode(), None, ctypes.c_size_t(0), ctypes.byref(self.db))

    def call(self, name: str, body: dict) -> dict:
        text = orjson.dumps(body, option=orjson.OPT_SERIALIZE_NUMPY)
        return self._run(self.c.vecwell_call, self.db, name.encode(), text, ctypes.c_size_t(len(text)))

    def put_vectors(self, body: dict, vectors) -> dict:
        text = orjson.dumps(body)
        rows, dim = vectors.shape
        numbers = vectors.ctypes.data_as(ctypes.c_void_p)
        return self._run(self.c.vecwell_put_vectors, self.db, text, ctypes.c_size_t(len(text)), None, numbers,
                         ctypes.c_size_t(rows), ctypes.c_size_t(dim))

    def close(self) -> None:
        self._run(self.c.vecwell_close, self.db)

    def _run(self, function, *arguments) -> dict:
        address, length = ctypes.c_void_p(), ctypes.c_size_t()
        result = function(*arguments, ctypes.byref(address), ctypes.byref(length))
        text = ctypes.string_at(address, length.value)
        self.c.vecwell_free(address)
        if result != 0:
            raise RuntimeError(text.decode())
        return orjson.loads(text)


def share_without_graph(folder: pathlib.Path, without_graph: int) -> float:
    """The share of the stored rows in the segments without a graph. These are always the smallest ones."""
    sizes = sorted(file.stat().st_size for file in folder.glob("*.seg"))
    return sum(sizes[:without_graph]) / sum(sizes) if sizes else 0.0


class VecwellProduct(Product):
    safety_levels = SAFETY
    last_stats = None

    def settings_for(self, variant: str) -> Settings:
        if variant == "default":
            return Settings(1_000, 1, EFFORTS, "docs/API.md, default values")
        return Settings(10_000, 4, EFFORTS, "docs/API.md: the largest request has 10,000 rows. There are no index options")

    def admin(self, name: str, body: dict | None = None) -> dict:
        raise NotImplementedError

    def build_indexes(self) -> None:
        # The default keeps the newest rows in memory and in the log, as every user gets it. Large
        # segments get their graph on their own, small ones and the memory are scanned.
        if self.variant == "tuned":
            self.admin("admin/flush", {})

    def is_settled(self) -> bool:
        """The stats do not say that a graph is still being built. So this only sees if they changed."""
        before, self.last_stats = self.last_stats, self.admin("stats")["collections"].get("docs")
        return before == self.last_stats

    def rows_without_index(self) -> int:
        """An estimate, because the stats do not say it. Two kinds of rows have no graph: the newest ones
        (up to 64 MiB), which are only in memory and in the log, and those in a segment with less than
        100,000 rows. All requests of a load have the same size, and so have all rows in a segment."""
        stats = self.admin("stats")
        docs = stats["collections"]["docs"]
        stored = docs["rows"] * stats["flushed_seq"] / stats["seq"]
        return round(docs["rows"] - stored + stored * share_without_graph(self.folder, docs["segments"] - docs["graphs"]))

    def describe(self) -> dict:
        commit = subprocess.run(["git", "-C", str(REPOSITORY), "rev-parse", "HEAD"], capture_output=True, text=True, check=True)
        return {"version": "0.1.0", "commit": commit.stdout.strip(), "stats": self.admin("stats")}


class VecwellServerProduct(VecwellProduct):
    name = "vecwell-server"

    def open(self) -> None:
        self.server = VecwellServer(self.folder)
        self.server.start()

    def close(self) -> None:
        self.server.stop()

    def pid(self) -> int:
        return self.server.process.pid

    def create(self, dim: int, with_texts: bool) -> None:
        HttpClient(self.server.port).request("POST", "/v1/collections", orjson.dumps(schema(dim, with_texts)))

    def connector(self):
        return functools.partial(HttpConnection, self.server.port)

    def admin(self, name: str, body: dict | None = None) -> dict:
        client = HttpClient(self.server.port)
        if body is None:
            return orjson.loads(client.request("GET", f"/v1/{name}"))
        return orjson.loads(client.request("POST", f"/v1/{name}", orjson.dumps(body)))


class VecwellLibraryProduct(VecwellProduct):
    name = "vecwell-library"
    in_process = True

    def open(self) -> None:
        self.library = Library(self.folder)

    def close(self) -> None:
        self.library.close()

    def pid(self) -> int:
        return os.getpid()

    def create(self, dim: int, with_texts: bool) -> None:
        self.library.call("collections/create", schema(dim, with_texts))

    def connector(self):
        return functools.partial(LibraryConnection, self.library)

    def admin(self, name: str, body: dict | None = None) -> dict:
        return self.library.call(name, body or {})
