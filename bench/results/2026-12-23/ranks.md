# How the fusion and the form of the words change the ranking

nDCG@10, higher is better. In brackets: the change against vecwell as it is now (constant 60, depth 100, no stems).
**Bold:** 95% of 5,000 random draws of the questions have a change on the same side of zero. Other changes can be chance.
The numbers do not depend on the speed of the machine. The engine was not changed.

- **Constant and depth:** a row gets `1 / (constant + rank)` from each side, and ranks start at 1. Each side gives its
  best `depth` rows. Qdrant's default is a constant of 1 in this formula, read from its scores.
- **Stems:** English Snowball stemmer 3.2.1. **Stop lists:** 33 words (Lucene) and 127 words (PostgreSQL 18). Texts and
  questions were changed before they went into vecwell.
- **qdrant:** the word lists of Qdrant 1.21.0 (`qdrant/bm25`), with the vector lists of vecwell and the fusion of this program.
- **Proof:** with constant 60 and depth 100, the fusion of this program gave the same 10 rows as the hybrid search of
  vecwell, for all 4,022 questions.

| | scifact, 300 test questions | scifact, 809 train questions | nfcorpus, 323 test questions | nfcorpus, 2590 train questions |
|---|---|---|---|---|
| Vector alone | 0.645 (**-0.036**) | 0.660 (**-0.037**) | 0.317 (**-0.028**) | 0.321 (**-0.016**) |
| Words alone: as now | 0.662 (+0.000) | 0.670 (+0.000) | 0.307 (+0.000) | 0.303 (+0.000) |
| Words alone: short stop list | 0.665 (+0.003) | 0.669 (-0.001) | 0.308 (+0.001) | 0.303 (-0.000) |
| Words alone: long stop list | 0.663 (+0.002) | 0.670 (-0.000) | 0.312 (**+0.005**) | 0.306 (**+0.003**) |
| Words alone: stems | 0.687 (**+0.025**) | 0.702 (**+0.032**) | 0.323 (**+0.016**) | 0.318 (**+0.015**) |
| Words alone: stems, short stop list | 0.688 (**+0.026**) | 0.698 (**+0.028**) | 0.323 (**+0.016**) | 0.318 (**+0.015**) |
| Words alone: stems, long stop list | 0.687 (**+0.025**) | 0.700 (**+0.029**) | 0.330 (**+0.023**) | 0.322 (**+0.019**) |
| Words alone: qdrant | 0.683 (**+0.021**) | 0.699 (**+0.029**) | 0.324 (**+0.017**) | 0.321 (**+0.018**) |
| Both: constant 2, depth 10 | 0.708 (**+0.027**) | 0.713 (**+0.017**) | 0.337 (-0.007) | 0.338 (+0.001) |
| Both: constant 2, depth 50 | 0.706 (**+0.025**) | 0.712 (**+0.016**) | 0.341 (-0.003) | 0.341 (**+0.004**) |
| Both: constant 2, depth 100 | 0.707 (**+0.026**) | 0.713 (**+0.016**) | 0.342 (-0.002) | 0.341 (**+0.005**) |
| Both: constant 2, depth 200 | 0.707 (**+0.026**) | 0.713 (**+0.016**) | 0.342 (-0.002) | 0.341 (**+0.005**) |
| Both: constant 10, depth 10 | 0.700 (**+0.019**) | 0.711 (**+0.015**) | 0.340 (-0.004) | 0.337 (+0.000) |
| Both: constant 10, depth 50 | 0.700 (**+0.019**) | 0.708 (**+0.012**) | 0.344 (-0.000) | 0.342 (**+0.005**) |
| Both: constant 10, depth 100 | 0.700 (**+0.019**) | 0.710 (**+0.014**) | 0.346 (+0.002) | 0.343 (**+0.006**) |
| Both: constant 10, depth 200 | 0.701 (**+0.020**) | 0.710 (**+0.013**) | 0.347 (+0.003) | 0.344 (**+0.007**) |
| Both: constant 20, depth 10 | 0.700 (**+0.019**) | 0.711 (**+0.014**) | 0.341 (-0.003) | 0.337 (+0.000) |
| Both: constant 20, depth 50 | 0.694 (**+0.013**) | 0.701 (+0.004) | 0.344 (-0.000) | 0.339 (**+0.002**) |
| Both: constant 20, depth 100 | 0.693 (**+0.012**) | 0.705 (**+0.008**) | 0.346 (+0.002) | 0.341 (**+0.004**) |
| Both: constant 20, depth 200 | 0.694 (**+0.013**) | 0.705 (**+0.008**) | 0.347 (+0.003) | 0.342 (**+0.005**) |
| Both: constant 60, depth 10 | 0.699 (**+0.018**) | 0.711 (**+0.014**) | 0.341 (-0.003) | 0.337 (+0.000) |
| Both: constant 60, depth 50 | 0.687 (**+0.006**) | 0.696 (-0.001) | 0.342 (-0.002) | 0.337 (-0.000) |
| Both: constant 60, depth 100 | 0.681 (+0.000) | 0.697 (+0.000) | 0.344 (+0.000) | 0.337 (+0.000) |
| Both: constant 60, depth 200 | 0.684 (**+0.003**) | 0.696 (-0.001) | 0.345 (+0.000) | 0.337 (+0.000) |
| Both: stems, constant 60, depth 100 | 0.712 (**+0.031**) | 0.715 (**+0.018**) | 0.353 (**+0.009**) | 0.345 (**+0.009**) |
| Both: stems, constant 10, depth 100 | 0.717 (**+0.036**) | 0.723 (**+0.026**) | 0.353 (+0.008) | 0.351 (**+0.014**) |
| Both: stems, long stop list, constant 60, depth 100 | 0.711 (**+0.030**) | 0.715 (**+0.018**) | 0.356 (**+0.011**) | 0.346 (**+0.009**) |
| Both: stems, long stop list, constant 10, depth 100 | 0.719 (**+0.038**) | 0.723 (**+0.026**) | 0.356 (**+0.012**) | 0.351 (**+0.015**) |
| Both: qdrant, constant 60, depth 100 | 0.712 (**+0.031**) | 0.716 (**+0.019**) | 0.355 (**+0.011**) | 0.346 (**+0.010**) |
| Both: qdrant, constant 10, depth 100 | 0.717 (**+0.036**) | 0.725 (**+0.028**) | 0.354 (**+0.010**) | 0.351 (**+0.015**) |

## What this does not show

- Both sets are English and from science or medicine. NFCorpus takes its judgements from links on a website.
- One small model made the vectors (all-MiniLM-L6-v2). Alone, its ranking is about as good as the words. With a stronger
  model, another constant can be better.
- We saw all four columns before we compared the constants. So the exact best number is not proven. In three of the
  four columns, 10 is clearly better than 60. In the fourth, the difference can be chance.

Repeat: `python -m bench.compare.ranks --data <data> --work <empty folder> --out <ranks.jsonl>`. All 480 lines are in `ranks.jsonl`.
