"""The fusion outside of the engine, checked by hand. ranks.py itself compares it with vecwell for every question."""
import unittest

import numpy as np

from bench.compare.ranks import fuse, interval, prepared


class Fusion(unittest.TestCase):
    def test_a_row_in_both_lists_adds_its_two_parts(self):
        # constant 2: row 7 has 1/4 + 1/3, row 5 has 1/3, row 9 has 1/4
        self.assertEqual(fuse([[5, 7], [7, 9]], 2, 10), [7, 5, 9])

    def test_the_depth_cuts_each_list(self):
        self.assertEqual(fuse([[5, 7], [6, 7]], 2, 1), [5, 6])

    def test_a_small_constant_prefers_one_top_rank_and_a_large_one_prefers_both_lists(self):
        sides = [[1, 10, 11, 12, 2], [20, 21, 22, 23, 2]]  # row 1: rank 1 in one list. Row 2: rank 5 in both
        self.assertEqual(fuse(sides, 2, 10)[0], 1)
        self.assertEqual(fuse(sides, 60, 10)[0], 2)

    def test_equal_scores_go_by_the_bytes_of_the_id(self):
        self.assertEqual(fuse([[9], [10]], 60, 10), [10, 9])  # "r10" is before "r9"


class Words(unittest.TestCase):
    def test_the_forms(self):
        text = "The cells were NOT running, E1234!"
        self.assertEqual(prepared(text, "as now"), "the cells were not running e1234")
        self.assertEqual(prepared(text, "stems, short stop list"), "cell were run e1234")


class Interval(unittest.TestCase):
    def test_a_real_change_is_away_from_zero_and_noise_is_not(self):
        noise = np.random.default_rng(3).normal(0, 0.2, 400)
        noise -= noise.mean()
        self.assertLess(interval(noise)[0], 0)
        self.assertGreater(interval(noise)[1], 0)
        self.assertGreater(interval(noise + 0.1)[0], 0)


if __name__ == "__main__":
    unittest.main()
