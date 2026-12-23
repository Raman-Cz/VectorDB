"""Qdrant, as a server on this machine. Never in Docker: on a Mac that would add a virtual machine."""
import functools
import statistics
import time

import orjson

from bench.common.http_client import HttpClient
from bench.common.servers import QDRANT, QdrantServer
from bench.compare.products.base import BUILD_THREADS, SEARCH_THREADS, Batch, Connection, Product, Settings

COLLECTION = "/collections/docs"
EFFORTS = [{"hnsw_ef": effort} for effort in (10, 20, 40, 80, 160, 320, 640)]
# With quantized vectors: compare the best rows again with full vectors. For a high recall, its documents
# also read twice as many rows ("oversampling").
RESCORED = [{**effort, "quantization": {"rescore": True}} for effort in EFFORTS]
OVERSAMPLED = [{**effort, "quantization": {"rescore": True, "oversampling": 2.0}} for effort in EFFORTS[2:6]]


class QdrantConnection(Connection):
    def __init__(self, port: int, with_texts: bool):
        self.client = HttpClient(port)
        self.with_texts = with_texts

    def empty(self) -> None:
        self.client.request("GET", "/healthz")

    def call(self, method: str, path: str, body: dict) -> dict:
        text = orjson.dumps(body, option=orjson.OPT_SERIALIZE_NUMPY)
        return orjson.loads(self.client.request(method, COLLECTION + path, text))["result"]

    def put(self, batch: Batch, safety: str | None = None) -> None:
        points = []
        for i, number in enumerate(batch.numbers):
            vector = batch.vectors[i]
            if batch.texts is not None:
                vector = {"": vector, "words": {"text": batch.texts[i], "model": "qdrant/bm25"}}
            points.append({"id": number, "vector": vector, "payload": {"n": batch.n[i]}})
        wait = "true" if safety == "wait=true" else "false"
        self.call("PUT", f"/points?wait={wait}", {"points": points})

    def search(self, vector, k, effort, limit) -> list[int]:
        body = {"query": vector, "limit": k, "params": effort}
        if limit is not None:
            body["filter"] = {"must": [{"key": "n", "range": {"lt": limit}}]}
        return self._numbers(body)

    def search_words(self, text, k):
        return self._numbers({**self._words(text), "limit": k})

    def search_both(self, vector, text, k):
        # Each side gives 100 rows, as in vecwell. The fusion and its constant are Qdrant's default.
        sides = [{"query": vector, "limit": 100}, {**self._words(text), "limit": 100}]
        return self._numbers({"prefetch": sides, "query": {"fusion": "rrf"}, "limit": k})

    @staticmethod
    def _words(text: str) -> dict:
        return {"query": {"text": text, "model": "qdrant/bm25"}, "using": "words"}

    def _numbers(self, body: dict) -> list[int]:
        return [point["id"] for point in self.call("POST", "/points/query", body)["points"]]


class QdrantGrpcConnection(QdrantConnection):
    """Searches over gRPC, the faster protocol according to its documents. Writes stay on HTTP."""

    def __init__(self, port: int, grpc_port: int, with_texts: bool):
        super().__init__(port, with_texts)
        import grpc
        from qdrant_client import grpc as messages

        self.messages = messages
        self.channel = grpc.insecure_channel(f"127.0.0.1:{grpc_port}")
        self.points = messages.PointsStub(self.channel)
        self.server = messages.QdrantStub(self.channel)

    def empty(self) -> None:
        self.server.HealthCheck(self.messages.HealthCheckRequest())

    def search(self, vector, k, effort, limit) -> list[int]:
        m = self.messages
        params = m.SearchParams(hnsw_ef=effort["hnsw_ef"])
        if "quantization" in effort:
            params.quantization.rescore = True
            params.quantization.oversampling = effort["quantization"].get("oversampling", 1.0)
        request = m.QueryPoints(collection_name="docs", limit=k, params=params)
        request.query.nearest.dense.data.extend(vector.tolist())
        if limit is not None:
            request.filter.must.append(m.Condition(field=m.FieldCondition(key="n", range=m.Range(lt=limit))))
        return [point.id.num for point in self.points.Query(request).result]


class QdrantProduct(Product):
    name = "qdrant"
    transport = "http"
    transport_ms: dict[str, float] = {}
    safety_levels = {
        "wait=true": "msync of the log before the answer. On macOS this does not empty the cache of the drive",
        "wait=false": "written to the mapped log, synced within about 5 s. Survives a killed process. This is the default",
    }

    def settings_for(self, variant: str) -> Settings:
        if variant == "default":
            return Settings(1_000, 1, EFFORTS, "config/config.yaml of v1.21.0")
        return Settings(256, 4, RESCORED + OVERSAMPLED,
                        "guides/optimize (2 segments of up to 5 GB for many requests), guides/quantization (8-bit TurboQuant "
                        "for 4x), tutorials/bulk-upload (64 to 256 points, 2 to 4 clients). ef_construct 200 is its indexing "
                        "effort 'high', and the same as in vecwell and hnswlib",
                        {"optimizers_config": {"default_segment_number": 2, "max_segment_size": 5_000_000},
                         "hnsw_config": {"ef_construct": 200, "max_indexing_threads": BUILD_THREADS},
                         "quantization_config": {"turbo": {"bits": "bits8", "memory": "pinned"}}})

    def open(self) -> None:
        environment = {}
        if self.variant == "tuned":
            environment = {"QDRANT__STORAGE__PERFORMANCE__OPTIMIZER_CPU_BUDGET": str(BUILD_THREADS),
                           "QDRANT__STORAGE__PERFORMANCE__MAX_SEARCH_THREADS": str(SEARCH_THREADS)}
        self.server = QdrantServer(self.folder, environment)
        self.server.start()
        self.with_texts = False

    def close(self) -> None:
        self.server.stop()

    def pid(self) -> int:
        return self.server.process.pid

    def request(self, method: str, path: str, body: dict | None = None) -> dict:
        answer = HttpClient(self.server.port).request(method, COLLECTION + path, orjson.dumps(body or {}))
        return orjson.loads(answer)["result"]

    def create(self, dim: int, with_texts: bool) -> None:
        self.with_texts = with_texts
        body = {"vectors": {"size": dim, "distance": "Cosine"}, **self.settings.options}
        if with_texts:
            body["sparse_vectors"] = {"words": {"modifier": "idf"}}
        self.request("PUT", "", body)
        # Before the load, as its documents ask: only then the graph gets links for this field.
        self.request("PUT", "/index?wait=true", {"field_name": "n", "field_schema": "integer"})

    def connector(self):
        if self.transport == "grpc":
            return functools.partial(QdrantGrpcConnection, self.server.port, self.server.grpc_port, self.with_texts)
        return functools.partial(QdrantConnection, self.server.port, self.with_texts)

    def prepare_search(self, queries) -> None:
        """The tuned setting searches with the protocol that is faster from Python on this machine."""
        if self.variant == "default":
            return
        for self.transport in ("http", "grpc"):
            connection, times = self.connector()(), []
            for query in queries[:500]:
                start = time.perf_counter()
                connection.search(query, 10, self.settings.efforts[2], None)
                times.append(time.perf_counter() - start)
            self.transport_ms[self.transport] = statistics.median(times) * 1e3
        self.transport = min(self.transport_ms, key=self.transport_ms.get)

    def make_safe(self) -> None:
        # Requests are applied in order. When this one is confirmed with wait=true, all earlier ones
        # are applied and synced. Deleting a point that does not exist changes nothing.
        self.request("POST", "/points/delete?wait=true", {"points": [2**40]})

    def is_settled(self) -> bool:
        """Green means: no optimization runs and none is needed."""
        return self.request("GET", "")["status"] == "green"

    def rows_without_index(self) -> int:
        info = self.request("GET", "")
        return max(0, info["points_count"] - info["indexed_vectors_count"])

    def describe(self) -> dict:
        answer = HttpClient(self.server.port).request("GET", "/")
        return {"version": orjson.loads(answer)["version"], "binary": str(QDRANT), "transport": self.transport, "transport_ms": self.transport_ms, "collection": self.request("GET", "")}
