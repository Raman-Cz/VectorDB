"""Tests for the judge: a wrong judge makes every number wrong."""
import math
import unittest

import numpy as np

from bench.common import scores


class Recall(unittest.TestCase):
    true_scores = np.array([0.9, 0.8, 0.7, 0.7, 0.1])
    everything = np.ones(5, bool)

    def test_all_right_rows_give_one(self):
        self.assertEqual(scores.recall([1, 0], self.true_scores, self.everything, 2), 1.0)

    def test_a_wrong_row_costs_its_share(self):
        self.assertEqual(scores.recall([0, 4], self.true_scores, self.everything, 2), 0.5)

    def test_a_row_that_is_found_twice_counts_once(self):
        self.assertEqual(scores.recall([0, 0], self.true_scores, self.everything, 2), 0.5)

    def test_rows_with_the_same_score_are_both_right(self):
        self.assertEqual(scores.recall([0, 1, 3], self.true_scores, self.everything, 3), 1.0)
        self.assertEqual(scores.recall([0, 1, 2], self.true_scores, self.everything, 3), 1.0)

    def test_a_row_outside_the_filter_never_counts(self):
        allowed = np.array([False, True, True, True, True])
        self.assertEqual(scores.recall([0, 1], self.true_scores, allowed, 2), 0.5)

    def test_fewer_matches_than_k_can_still_be_complete(self):
        allowed = np.array([False, False, False, False, True])
        self.assertEqual(scores.recall([4], self.true_scores, allowed, 10), 1.0)

    def test_only_the_first_k_rows_of_an_answer_count(self):
        self.assertEqual(scores.recall([4, 3, 0, 1], self.true_scores, self.everything, 2), 0.0)


class Ndcg(unittest.TestCase):
    def test_a_perfect_order_gives_one(self):
        self.assertEqual(scores.ndcg(["a", "b", "x"], {"a": 1, "b": 1}), 1.0)

    def test_a_late_document_gives_less(self):
        self.assertAlmostEqual(scores.ndcg(["x", "a"], {"a": 1}), 1 / math.log2(3))

    def test_a_missing_document_counts_in_the_ideal(self):
        self.assertAlmostEqual(scores.ndcg(["a"], {"a": 1, "b": 1}), 1 / (1 + 1 / math.log2(3)))

    def test_documents_after_k_do_not_count(self):
        self.assertEqual(scores.ndcg(["x", "a"], {"a": 1}, k=1), 0.0)


class RateAtRecall(unittest.TestCase):
    def test_a_point_between_two_measured_points_is_interpolated(self):
        answer = scores.rate_at_recall([(0.8, 1000.0), (0.9, 100.0)], 0.85)
        self.assertTrue(answer["interpolated"])
        self.assertAlmostEqual(answer["rate"], math.sqrt(1000 * 100))

    def test_a_recall_that_was_not_reached_has_no_rate(self):
        answer = scores.rate_at_recall([(0.8, 1000.0), (0.9, 100.0)], 0.95)
        self.assertEqual(answer, {"reached": False, "best_recall": 0.9})

    def test_if_every_point_is_better_the_fastest_one_is_used(self):
        answer = scores.rate_at_recall([(0.97, 500.0), (0.99, 100.0)], 0.9)
        self.assertEqual((answer["rate"], answer["recall"], answer["interpolated"]), (500.0, 0.97, False))

    def test_a_setting_that_is_slower_and_worse_is_ignored(self):
        with_bad_point = scores.rate_at_recall([(0.8, 1000.0), (0.85, 10.0), (0.9, 100.0)], 0.85)
        self.assertAlmostEqual(with_bad_point["rate"], math.sqrt(1000 * 100))


if __name__ == "__main__":
    unittest.main()
