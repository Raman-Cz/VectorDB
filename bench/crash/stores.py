"""The same small client for three servers: put rows, delete rows, read all rows. Nothing is hidden or repeated."""
import importlib.metadata
import pathlib

import numpy as np
import orjson

from bench.common.http_client import HttpClient
from bench.common.machine import commit_of
from bench.common.servers import REPOSITORY, ChromaServer, QdrantServer, Server, VecwellServer
from bench.crash.ledger import DAMAGED

DIM = 256
PAGE = 5_000


def vectors_of(rows: list[int], versions: list[int]) -> np.ndarray:
    """One vector for each row. It names its row and its version, so a mix of two rows is always noticed.
    Small whole numbers are exact in 32 bits, and all products return them unchanged with the metric l2."""
    row, version = np.array(rows, dtype=np.int64)[:, None], np.array(versions, dtype=np.int64)[:, None]
    rest = (np.arange(DIM - 3) * 7 + row + version) % 251
    return np.hstack([row % 4096, row // 4096, version, rest])


def compared(rows: list[int], versions: list[int], vectors: list[list[float]]) -> list[tuple[int, int]]:
    """(id, version) for each stored row, with DAMAGED as version if its vector is not the one of this version."""
    if not rows:
        return []
    right = (np.array(vectors) == vectors_of(rows, versions)).all(axis=1)
    return [(row, version if good else DAMAGED) for row, version, good in zip(rows, versions, right)]


class Store:
    """`setting` is the setting of the product that promises safety."""

    name = ""
    setting = ""
    server_type: type[Server]

    def __init__(self, folder: pathlib.Path):
        self.server = self.server_type(folder)

    def client(self) -> HttpClient:
        return HttpClient(self.server.port, timeout=60)

    def create(self) -> None:
        raise NotImplementedError

    def put(self, client: HttpClient, rows: dict[int, int]) -> None:
        raise NotImplementedError

    def delete(self, client: HttpClient, rows: list[int]) -> None:
        raise NotImplementedError

    def read_all(self) -> list[tuple[int, int]]:
        """Every stored row, as often as the product lists it."""
        raise NotImplementedError

    def version(self) -> str:
        raise NotImplementedError

    @staticmethod
    def call(client: HttpClient, method: str, path: str, body: dict | None = None):
        return orjson.loads(client.request(method, path, b"" if body is None else orjson.dumps(body)))


class VecwellStore(Store):
    name = "vecwell"
    setting = 'durability "disk", the default'
    server_type = VecwellServer
    rows_path = "/v1/collections/docs/rows"

    def create(self) -> None:
        self.call(self.client(), "POST", "/v1/collections", {"name": "docs", "vectors": {"v": {"dim": DIM, "metric": "l2"}}})

    def put(self, client, rows) -> None:
        vectors = vectors_of(list(rows), list(rows.values())).tolist()
        body = [{"id": str(row), "vector": vector, "metadata": {"version": version}} for (row, version), vector in zip(rows.items(), vectors)]
        self.call(client, "POST", f"{self.rows_path}/put", {"rows": body, "durability": "disk"})

    def delete(self, client, rows) -> None:
        self.call(client, "POST", f"{self.rows_path}/delete", {"ids": [str(row) for row in rows], "durability": "disk"})

    def read_all(self):
        client, after, stored = self.client(), None, []
        while True:
            body = {"limit": PAGE, "include": ["vectors", "metadata"], **({"after": after} if after else {})}
            page = self.call(client, "POST", f"{self.rows_path}/list", body)
            found = page["rows"]
            stored += compared([int(row["id"]) for row in found], [row["metadata"]["version"] for row in found],
                               [row["vectors"]["v"] for row in found])
            after = page["next"]
            if after is None:
                return stored

    def version(self) -> str:
        return f"0.1.0, commit {commit_of(REPOSITORY)}"


class QdrantStore(Store):
    name = "qdrant"
    setting = "wait=true"
    server_type = QdrantServer

    def create(self) -> None:
        self.call(self.client(), "PUT", "/collections/docs", {"vectors": {"size": DIM, "distance": "Euclid"}})

    def put(self, client, rows) -> None:
        vectors = vectors_of(list(rows), list(rows.values())).tolist()
        points = [{"id": row, "vector": vector, "payload": {"version": version}} for (row, version), vector in zip(rows.items(), vectors)]
        self.call(client, "PUT", "/collections/docs/points?wait=true", {"points": points})

    def delete(self, client, rows) -> None:
        self.call(client, "POST", "/collections/docs/points/delete?wait=true", {"points": rows})

    def read_all(self):
        client, offset, stored = self.client(), None, []
        while True:
            body = {"limit": PAGE, "offset": offset, "with_payload": True, "with_vector": True}
            page = self.call(client, "POST", "/collections/docs/points/scroll", body)["result"]
            found = page["points"]
            stored += compared([point["id"] for point in found], [point["payload"]["version"] for point in found],
                               [point["vector"] for point in found])
            offset = page["next_page_offset"]
            if offset is None:
                return stored

    def version(self) -> str:
        return self.call(self.client(), "GET", "/")["version"]


class ChromaStore(Store):
    name = "chroma"
    setting = "default (it has no setting for safety)"
    server_type = ChromaServer
    base = "/api/v2/tenants/default_tenant/databases/default_database/collections"

    def create(self) -> None:
        body = {"name": "docs", "configuration": {"hnsw": {"space": "l2"}}}
        self.path = f"{self.base}/{self.call(self.client(), 'POST', self.base, body)['id']}"

    def put(self, client, rows) -> None:
        body = {"ids": [str(row) for row in rows], "embeddings": vectors_of(list(rows), list(rows.values())).tolist(),
                "metadatas": [{"version": version} for version in rows.values()]}
        self.call(client, "POST", f"{self.path}/upsert", body)

    def delete(self, client, rows) -> None:
        self.call(client, "POST", f"{self.path}/delete", {"ids": [str(row) for row in rows]})

    def read_all(self):
        client, stored = self.client(), []
        while True:
            body = {"limit": PAGE, "offset": len(stored), "include": ["embeddings", "metadatas"]}
            page = self.call(client, "POST", f"{self.path}/get", body)
            stored += compared([int(row) for row in page["ids"]], [metadata["version"] for metadata in page["metadatas"]], page["embeddings"])
            if len(page["ids"]) < PAGE:
                return stored

    def version(self) -> str:
        return importlib.metadata.version("chromadb")  # the server itself says 1.0.0


STORES: dict[str, type[Store]] = {store.name: store for store in (VecwellStore, QdrantStore, ChromaStore)}
