"""LanceDB as a library in the measuring process."""
import os

import numpy as np

from bench.compare.products.base import SEARCH_THREADS, Batch, Connection, Product, Settings

# IVF_PQ, the default index: `search_effort` says how many partitions are searched, `refine` compares
# the best rows again with full vectors.
DEFAULT_EFFORTS = [{"search_effort": effort, "refine": refine} for refine in (None, 5, 20) for effort in (0.1, 0.25, 0.5, 0.75, 1.0)]
# IVF_HNSW_SQ: "Leave the probe settings unset, then tune ef first". `refine` is needed for a high recall.
# LanceDB refuses an `ef` below k * refine, which is 40 here.
TUNED_EFFORTS = [{"ef": ef, "refine": None} for ef in (15, 30, 60, 100, 200)] + [{"ef": ef, "refine": 4} for ef in (40, 60, 100, 200, 400)]


class LanceConnection(Connection):
    def __init__(self, table):
        self.table = table

    def empty(self) -> None:
        self.table.version  # reads the number of the version. LanceDB has no call that does nothing

    def put(self, batch: Batch, safety: str | None = None) -> None:
        self.table.add(as_arrow(batch))

    def search(self, vector, k, effort, limit) -> list[int]:
        query = self.table.search(vector).distance_type("cosine").limit(k)
        if "search_effort" in effort:
            query = query.search_effort(effort["search_effort"])
        if "ef" in effort:
            query = query.ef(effort["ef"])
        if effort.get("refine"):
            query = query.refine_factor(effort["refine"])
        if limit is not None:
            query = query.where(f"n < {limit}")
        return self._numbers(query)

    def search_words(self, text, k):
        return self._numbers(self.table.search(text, query_type="fts").limit(k))

    def search_both(self, vector, text, k):
        return self._numbers(self.table.search(query_type="hybrid").vector(vector).text(text).distance_type("cosine").limit(k))

    @staticmethod
    def _numbers(query) -> list[int]:
        return query.select(["id"]).to_arrow()["id"].to_pylist()


def as_arrow(batch: Batch):
    import pyarrow as pa

    numbers = pa.array(np.ascontiguousarray(batch.vectors).ravel())
    columns = {
        "id": pa.array(batch.numbers, pa.int64()), "n": pa.array(batch.n, pa.int32()),
        "vector": pa.FixedSizeListArray.from_arrays(numbers, batch.vectors.shape[1]),
    }
    if batch.texts is not None:
        columns["body"] = pa.array(batch.texts)
    return pa.table(columns)


class LanceProduct(Product):
    name = "lancedb"
    in_process = True

    def __init__(self, folder, variant):
        super().__init__(folder, variant)
        self.safety_levels = (
            {"default": "written, not synced. Survives a killed process"} if variant == "default"
            else {"local_fsync": "each new file is synced (storage option local_fsync)"}
        )

    def settings_for(self, variant: str) -> Settings:
        if variant == "default":
            return Settings(1_000, 1, DEFAULT_EFFORTS, "default of create_index: IVF_PQ")
        return Settings(1_000_000, 1, TUNED_EFFORTS,
                        "docs.lancedb.com/indexing/vector-index: IVF_HNSW_SQ has the best trade-off of recall and latency. "
                        "local_fsync is in the guide object_store of Lance, not in the documents of LanceDB")

    def open(self) -> None:
        if self.variant == "tuned":
            os.environ["LANCE_CPU_THREADS"] = str(SEARCH_THREADS)  # its only pool, for searches and for index builds
        os.environ["LANCEDB_LOG"] = "error"  # one warning for each search would cost time
        import lancedb

        # LanceDB 0.42.1 ignores this option in connect(): sync_probe.c saw 0 syncs for 10 rows, and a
        # wrong value gave no error. Given to create_table and open_table, it gave 8 syncs for each row.
        self.options = {"local_fsync": "true"} if self.variant == "tuned" else None
        self.db = lancedb.connect(str(self.folder))
        if self.folder.joinpath("docs.lance").exists():
            self.table = self.db.open_table("docs", storage_options=self.options)

    def close(self) -> None:
        self.table = self.db = None

    def pid(self) -> int:
        return os.getpid()

    def create(self, dim: int, with_texts: bool) -> None:
        empty = Batch([], np.zeros((0, dim), np.float32), [], [] if with_texts else None)
        import pyarrow as pa

        schema = as_arrow(empty).schema
        if with_texts:
            schema = schema.set(schema.get_field_index("body"), pa.field("body", pa.string()))
        self.table = self.db.create_table("docs", schema=schema, storage_options=self.options)

    def connector(self):
        return lambda: LanceConnection(self.table)

    def build_indexes(self) -> None:
        """No index is automatic in LanceDB. Until this call, every search compares all rows."""
        from lancedb.index import FTS, BTree, HnswSq, IvfPq

        if self.variant == "tuned":
            self.table.optimize()
        vector_index = IvfPq(distance_type="cosine") if self.variant == "default" else HnswSq(distance_type="cosine")
        self.table.create_index("vector", config=vector_index)
        self.table.create_index("n", config=BTree())
        if "body" in self.table.schema.names:
            self.table.create_index("body", config=FTS())

    def rows_without_index(self) -> int:
        return self.table.index_stats("vector_idx").num_unindexed_rows

    def describe(self) -> dict:
        import lancedb

        indexes = [f"{index.name}: {index.index_type}, {index.num_unindexed_rows} rows are not in it" for index in self.table.list_indices()]
        return {"version": lancedb.__version__, "rows": self.table.count_rows(), "indexes": indexes, "table_version": self.table.version}
