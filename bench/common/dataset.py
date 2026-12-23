"""Reads the data that bench/compare/prepare_data.py has written."""
import json
import pathlib

import numpy as np

from bench.common.scores import recall_from_limit

K = 10
# Name of a filter, and its limit: the filter is `n < limit`, and `n` is a random number from 0 to 999.
FILTERS = {"all": None, "50%": 500, "10%": 100, "1%": 10, "0.1%": 1}


class DataSet:
    def __init__(self, folder: pathlib.Path):
        self.folder = pathlib.Path(folder)
        self.rows = np.load(self.folder / "rows.npy", mmap_mode="r")  # 32-bit, length 1
        self.queries = np.load(self.folder / "queries.npy")
        self.n = np.load(self.folder / "n.npy")
        self.texts = self._json("texts.json")  # None if the data has no texts
        self.query_texts = self._json("query_texts.json")
        self.judgements = self._json("judgements.json")  # for each query: {row number as text: judgement}

    def _json(self, name: str):
        path = self.folder / name
        return json.loads(path.read_text(encoding="utf-8")) if path.exists() else None

    @property
    def dim(self) -> int:
        return self.rows.shape[1]

    def filters(self) -> dict[str, int | None]:
        """Only filters that at least one row passes."""
        return {name: limit for name, limit in FILTERS.items() if limit is None or bool((self.n < limit).any())}

    def recalls(self, answers: dict[int, list[int]], limit: int | None) -> list[float]:
        """One recall for each answered query, compared with an exact search over all rows."""
        worst = self.worst_right_scores(limit)
        allowed = self.allowed(limit)
        possible = min(K, int(allowed.sum()))
        found_recalls = []
        for query, found in answers.items():
            scores = self.rows[found].astype(np.float64) @ self.queries[query].astype(np.float64)
            true_scores = dict(zip(found, scores))
            found_recalls.append(recall_from_limit(found, true_scores, allowed, worst[query], possible))
        return found_recalls

    def allowed(self, limit: int | None) -> np.ndarray:
        return np.ones(len(self.n), bool) if limit is None else self.n < limit

    def worst_right_scores(self, limit: int | None) -> np.ndarray:
        """For each query the exact score of the last right row. Computed once, with 64-bit numbers, and
        then kept in a file: run.py asks for it before it measures anything."""
        path = self.folder / f"worst_right_scores_{limit}.npy"
        if not path.exists():
            rows = np.asarray(self.rows[self.allowed(limit)], dtype=np.float64)
            possible = min(K, len(rows))
            parts = [
                np.partition(rows @ self.queries[start : start + 50].T.astype(np.float64), -possible, axis=0)[-possible]
                for start in range(0, len(self.queries), 50)
            ]
            np.save(path, np.concatenate(parts))
        return np.load(path)
