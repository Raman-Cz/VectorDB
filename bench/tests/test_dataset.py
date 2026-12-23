"""The exact answers must be exact, with and without a filter."""
import pathlib
import tempfile
import unittest

import numpy as np

from bench.common.dataset import DataSet
from bench.common.scores import recall


class ExactAnswers(unittest.TestCase):
    def setUp(self):
        random = np.random.default_rng(7)  # the seed gives the whole test
        self.folder = tempfile.TemporaryDirectory()
        self.addCleanup(self.folder.cleanup)
        rows, queries = (random.standard_normal((count, 8)).astype(np.float32) for count in (3_000, 120))
        rows[100] = rows[200]  # two equal rows
        for name, content in {"rows": rows, "queries": queries, "n": random.integers(0, 1000, 3_000, dtype=np.int32)}.items():
            np.save(pathlib.Path(self.folder.name) / f"{name}.npy", content)
        self.data = DataSet(pathlib.Path(self.folder.name))
        self.random = random

    def test_the_recall_is_the_same_as_from_a_plain_comparison_with_all_rows(self):
        for limit in (None, 500, 10, 1):
            allowed = self.data.allowed(limit)
            for query in range(0, 120, 7):
                scores = np.asarray(self.data.rows, np.float64) @ self.data.queries[query].astype(np.float64)
                best = np.argsort(-np.where(allowed, scores, -np.inf))[:20]
                found = self.random.choice(best, 10, replace=False).tolist()  # some right, some wrong
                self.assertEqual(self.data.recalls({query: found}, limit)[0], recall(found, scores, allowed, 10))

    def test_an_empty_answer_has_recall_zero(self):
        self.assertEqual(self.data.recalls({0: []}, None), [0.0])


if __name__ == "__main__":
    unittest.main()
