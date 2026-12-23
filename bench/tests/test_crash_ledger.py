"""The judge of the crash runs must notice each kind of fault. A judge that never complains is worth nothing."""
import unittest

from bench.crash.ledger import DAMAGED, DELETED, Ledger, Problems, Write
from bench.crash.stores import compared, vectors_of


def ledger_with(confirmed: dict, open_write: dict | None = None) -> Ledger:
    ledger = Ledger()
    ledger.sent(0, Write(confirmed))
    ledger.confirm(0)
    if open_write is not None:
        ledger.sent(0, Write(open_write))
    return ledger


class Judge(unittest.TestCase):
    def test_a_complete_store_has_no_problems(self):
        self.assertFalse(ledger_with({1: 1, 2: 1}).judge([(1, 1), (2, 1)]))

    def test_a_confirmed_row_that_is_gone_is_missing(self):
        self.assertEqual(ledger_with({1: 1, 2: 1}).judge([(1, 1)]), Problems(missing=[2]))

    def test_an_older_version_is_a_change(self):
        ledger = ledger_with({1: 1})
        ledger.sent(0, Write({1: 2}))
        ledger.confirm(0)
        self.assertEqual(ledger.judge([(1, 1)]), Problems(changed=[1]))

    def test_numbers_of_another_row_are_a_change(self):
        self.assertEqual(ledger_with({1: 1}).judge([(1, DAMAGED)]), Problems(changed=[1]))

    def test_a_row_that_is_listed_two_times_is_noticed(self):
        self.assertEqual(ledger_with({1: 1}).judge([(1, 1), (1, 1)]), Problems(twice=[1]))

    def test_a_deleted_row_that_is_there_came_back(self):
        ledger = ledger_with({1: 1})
        ledger.sent(0, Write({1: DELETED}))
        ledger.confirm(0)
        self.assertEqual(ledger.judge([(1, 1)]), Problems(returned=[1]))

    def test_a_row_that_was_never_sent_is_invented(self):
        self.assertEqual(ledger_with({1: 1}).judge([(1, 1), (9, 1)]), Problems(invented=[9]))

    def test_a_request_without_an_answer_may_be_there_or_not(self):
        ledger = ledger_with({1: 1}, open_write={1: 2, 5: 1})
        self.assertFalse(ledger.judge([(1, 1)]))
        self.assertFalse(ledger.judge([(1, 2), (5, 1)]))

    def test_a_request_without_an_answer_excuses_only_its_own_rows_and_versions(self):
        ledger = ledger_with({1: 1, 2: 1}, open_write={1: 2})
        self.assertEqual(ledger.judge([(1, 2)]), Problems(missing=[2]))
        self.assertEqual(ledger.judge([(1, 7), (2, 1)]), Problems(changed=[1]))

    def test_an_open_delete_may_be_done_or_not(self):
        ledger = ledger_with({1: 1}, open_write={1: DELETED})
        self.assertFalse(ledger.judge([]))
        self.assertFalse(ledger.judge([(1, 1)]))


class OpenRequests(unittest.TestCase):
    def test_a_half_applied_request_is_counted(self):
        ledger = ledger_with({1: 1}, open_write={5: 1, 6: 1})
        self.assertEqual(ledger.half_applied([(1, 1), (5, 1)]), 1)
        self.assertEqual(ledger.half_applied([(1, 1)]), 0)
        self.assertEqual(ledger.half_applied([(1, 1), (5, 1), (6, 1)]), 0)

    def test_after_a_check_the_stored_state_is_the_truth(self):
        ledger = ledger_with({1: 1}, open_write={1: 2, 5: 1})
        ledger.accept([(1, 2), (5, 1)])
        self.assertEqual(ledger.judge([(1, 2)]), Problems(missing=[5]))


class StoredVectors(unittest.TestCase):
    """The vector names its row and version, so a wrong vector is noticed even if its id and version look right."""

    def test_a_vector_of_another_row_or_version_or_with_one_other_number_is_damaged(self):
        right = vectors_of([5000, 5001, 5002, 5003], [1, 2, 3, 4]).tolist()
        other_row, other_version = vectors_of([9000, 5002], [2, 2]).tolist()
        one_number = [*right[3][:-1], right[3][-1] + 1]
        self.assertEqual(compared([5000, 5001, 5002, 5003], [1, 2, 3, 4], [right[0], other_row, other_version, one_number]),
                         [(5000, 1), (5001, DAMAGED), (5002, DAMAGED), (5003, DAMAGED)])
        self.assertEqual(compared([], [], []), [])


if __name__ == "__main__":
    unittest.main()
