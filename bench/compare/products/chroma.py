"""Chroma as a library in the measuring process (PersistentClient)."""
import os

from bench.compare.products.base import BUILD_THREADS, Batch, Connection, Product, Settings

EFFORTS = [{"ef_search": effort} for effort in (10, 20, 40, 80, 160, 320, 640)]


class ChromaConnection(Connection):
    def __init__(self, product: "ChromaProduct"):
        self.product = product

    def empty(self) -> None:
        self.product.client.heartbeat()

    def put(self, batch: Batch, safety: str | None = None) -> None:
        self.product.collection.upsert(
            ids=[f"r{number}" for number in batch.numbers], embeddings=batch.vectors,
            metadatas=[{"n": n} for n in batch.n], documents=batch.texts,
        )

    def search(self, vector, k, effort, limit) -> list[int]:
        """`effort` has no effect here: it belongs to the collection, see ChromaProduct.set_effort."""
        where = None if limit is None else {"n": {"$lt": limit}}
        found = self.product.collection.query(query_embeddings=[vector], n_results=k, where=where, include=[])
        return [int(row[1:]) for row in found["ids"][0]]

    def search_words(self, text, k):
        return None  # its documents: the Search API is available in Chroma Cloud only

    def search_both(self, vector, text, k):
        return None


class ChromaProduct(Product):
    name = "chroma"
    in_process = True
    safety_levels = {"default": "a commit in SQLite, with fsync. On macOS this does not empty the cache of the drive"}

    def settings_for(self, variant: str) -> Settings:
        if variant == "default":
            return Settings(1_000, 1, EFFORTS, "docs/collections/configure")
        return Settings(250, 4, EFFORTS,
                        "docs/collections/configure (its example with ef_construction 200), guides/performance/single-node "
                        "(50 to 250 rows in a request, several clients)",
                        {"ef_construction": 200, "num_threads": BUILD_THREADS})

    def open(self) -> None:
        os.environ["ANONYMIZED_TELEMETRY"] = "False"
        import chromadb
        from chromadb.config import Settings as ChromaSettings

        self.client = chromadb.PersistentClient(str(self.folder), settings=ChromaSettings(anonymized_telemetry=False))
        if any(collection.name == "docs" for collection in self.client.list_collections()):
            self.collection = self.client.get_collection("docs", embedding_function=None)

    def close(self) -> None:
        from chromadb.api.shared_system_client import SharedSystemClient

        self.client = self.collection = None
        SharedSystemClient.clear_system_cache()

    def pid(self) -> int:
        return os.getpid()

    def create(self, dim: int, with_texts: bool) -> None:
        self.collection = self.client.create_collection(
            "docs", embedding_function=None, configuration={"hnsw": {"space": "cosine", **self.settings.options}}
        )

    def connector(self):
        return lambda: ChromaConnection(self)

    def set_effort(self, effort: dict) -> None:
        """A changed ef_search only reaches an index that is loaded afterwards. Without the reopen, each
        effort would give the same answers, and the curve of Chroma would be wrong."""
        self.collection.modify(configuration={"hnsw": effort})
        self.close()
        self.open()

    def rows_without_index(self) -> int:
        return 0  # each search first brings the index up to date with the log

    def describe(self) -> dict:
        import chromadb

        return {"version": chromadb.__version__, "rows": self.collection.count(), "configuration": self.collection.configuration["hnsw"]}
