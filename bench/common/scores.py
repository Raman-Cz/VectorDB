"""How good an answer is. Every product is judged by these same functions."""
import math

import numpy as np

# Two rows with the same true score are both right. The products store 32-bit numbers and may round
# the unit length differently, so scores this close count as equal.
SCORE_TOLERANCE = 1e-6


def recall(found: list[int], true_scores: np.ndarray, allowed: np.ndarray, k: int) -> float:
    """The share of the best k rows that was found.

    `true_scores` has the exact score of every row and `allowed` says which rows pass the filter.
    A row that is found twice counts once, and a row outside the filter never counts.
    """
    possible = min(k, int(allowed.sum()))
    if possible == 0:
        return 1.0
    worst_right_score = np.partition(true_scores[allowed], -possible)[-possible]
    return recall_from_limit(found, true_scores, allowed, worst_right_score, possible)


def recall_from_limit(found, true_scores, allowed, worst_right_score: float, possible: int) -> float:
    """The same, if the score of the last right row is already known."""
    right = {row for row in found[:possible] if allowed[row] and true_scores[row] >= worst_right_score - SCORE_TOLERANCE}
    return len(right) / possible


def ndcg(found: list[str], judgements: dict[str, int], k: int = 10) -> float:
    """nDCG@k as trec_eval computes it: the gain is the judgement, the discount is log2(rank + 1)."""
    gains = [judgements.get(document, 0) for document in found[:k]]
    best = sorted(judgements.values(), reverse=True)[:k]
    ideal = _discounted(best)
    return _discounted(gains) / ideal if ideal > 0 else 0.0


def _discounted(gains: list[int]) -> float:
    return sum(gain / math.log2(rank + 2) for rank, gain in enumerate(gains))


def rate_at_recall(points: list[tuple[float, float]], target: float) -> dict:
    """Queries per second at one recall, from measured points (recall, rate).

    Products are only ever compared at the same recall. Between two measured points the rate is
    interpolated on a log scale. Outside of the measured range nothing is invented:
    - all points are below the target: `reached` is False and there is no rate;
    - all points are above it: the rate of the fastest point, and `recall` says that it is better.
    """
    front = _best_points(points)
    if not front or front[-1][0] < target:
        return {"reached": False, "best_recall": front[-1][0] if front else 0.0}
    above = next(i for i, (found, _) in enumerate(front) if found >= target)
    if above == 0:
        return {"reached": True, "rate": front[0][1], "recall": front[0][0], "interpolated": False}
    (low, fast), (high, slow) = front[above - 1], front[above]
    share = (target - low) / (high - low)
    rate = math.exp(math.log(fast) + share * (math.log(slow) - math.log(fast)))
    return {"reached": True, "rate": rate, "recall": target, "interpolated": True}


def _best_points(points: list[tuple[float, float]]) -> list[tuple[float, float]]:
    """Points that no other point beats in both recall and rate, by rising recall and falling rate."""
    front: list[tuple[float, float]] = []
    for point in sorted(points, key=lambda p: (-p[0], -p[1])):
        if not front or point[1] > front[-1][1]:
            front.append(point)
    return front[::-1]
