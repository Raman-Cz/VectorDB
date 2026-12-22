"""hnswlib on GloVe-50 (cosine), 100k vectors, 1000 held-out queries, one search thread. Usage: hnswlib_glove.py <glove file>"""
import sys, time
import numpy as np, hnswlib
N, Q, K = 100_000, 1_000, 10
rows = []
with open(sys.argv[1], encoding="utf-8") as f:
    for i, line in enumerate(f):
        if i == N + 50_000: break
        rows.append(np.array(line.rstrip().split(" ")[1:], dtype=np.float32))
data = np.stack(rows); data /= np.linalg.norm(data, axis=1, keepdims=True)
base = data[:N]; queries = data[N:][np.random.default_rng(42).choice(50_000, Q, replace=False)]
truth = np.argpartition(-(queries @ base.T), K, axis=1)[:, :K]
for threads in (1, 11):
    index = hnswlib.Index(space="ip", dim=base.shape[1]); index.init_index(N, M=16, ef_construction=200, random_seed=42)
    t = time.perf_counter(); index.add_items(base, num_threads=threads); print(f"build, {threads} threads: {time.perf_counter() - t:.1f} s")
index.set_num_threads(1)
for ef in (20, 40, 80, 160, 320):
    index.set_ef(ef); times = []
    for _ in range(3):
        t = time.perf_counter(); labels, _d = index.knn_query(queries, k=K); times.append(time.perf_counter() - t)
    recall = np.mean([len(set(a) & set(b)) / K for a, b in zip(labels, truth)])
    print(f"ef {ef:4d}  recall@10 {recall:.4f}  QPS {Q / sorted(times)[1]:9.0f}")
