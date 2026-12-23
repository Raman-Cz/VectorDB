"""How much do the fusion of two ranked lists and the form of the words change the quality of a hybrid search?

  python -m bench.compare.ranks --data <folder with scifact and nfcorpus> --work <empty folder> --out <ranks.json>

vecwell gives its best 200 rows by words and by vector for each question. The fusion is then computed here, with
other constants and depths. For the words, the texts are changed before they go into vecwell. The engine stays as
it is. The numbers are nDCG@10. They do not depend on the speed of the machine.

Proof: with the constant and depth of vecwell, the fusion here must give the same rows as the hybrid search of
vecwell, for every question. If one differs, the program stops.
"""
import argparse
import json
import pathlib
import re
import shutil
from collections import defaultdict
from collections.abc import Callable

import numpy as np
import orjson
import snowballstemmer

from bench.common.dataset import K, DataSet
from bench.common.scores import ndcg
from bench.compare.products import PRODUCTS
from bench.compare.products.base import Batch

SETS = ("scifact", "nfcorpus")
CONSTANTS, DEPTHS = (2, 10, 20, 60), (10, 50, 100, 200)
NOW = (60, 100)  # the constant and the depth of vecwell for 10 results, before this test. Since D35 it is 10
DEEPEST = max(DEPTHS)

SHORT_LIST = set(
    "a an and are as at be but by for if in into is it no not of on or such that the their then there these they "
    "this to was will with".split()
)  # the English stop words of Lucene
LONG_LIST = set(
    "i me my myself we our ours ourselves you your yours yourself yourselves he him his himself she her hers herself "
    "it its itself they them their theirs themselves what which who whom this that these those am is are was were be "
    "been being have has had having do does did doing a an the and but if or because as until while of at by for with "
    "about against between into through during before after above below to from up down in out on off over under "
    "again further then once here there when where why how all any both each few more most other some such no nor not "
    "only own same so than too very s t can will just don should now".split()
)  # the 127 English stop words of PostgreSQL 18
STEMMER = snowballstemmer.stemmer("english")


def keep_all(words: list[str]) -> list[str]:
    return words


def without(stop_list: set[str]) -> Callable[[list[str]], list[str]]:
    return lambda words: [word for word in words if word not in stop_list]


def stems(words: list[str]) -> list[str]:
    return STEMMER.stemWords(words)


FORMS: dict[str, Callable[[list[str]], list[str]]] = {
    "as now": keep_all,
    "short stop list": without(SHORT_LIST),
    "long stop list": without(LONG_LIST),
    "stems": stems,
    "stems, short stop list": lambda words: stems(without(SHORT_LIST)(words)),
    "stems, long stop list": lambda words: stems(without(LONG_LIST)(words)),
}


def prepared(text: str, form: str) -> str:
    """Runs of letters and digits in lower case, as vecwell cuts them, then changed by `form`."""
    return " ".join(FORMS[form](re.findall(r"[^\W_]+", text.lower())))


def fuse(sides: list[list[int]], constant: float, depth: int) -> list[int]:
    """Each side gives a row 1 / (constant + rank), and ranks start at 1. The rest follows vecwell too: scores
    with 32 bits, and equal scores in the order of the ids."""
    scores: dict[int, float] = defaultdict(float)
    for side in sides:
        for rank, row in enumerate(side[:depth], start=1):
            scores[row] += 1.0 / (constant + rank)
    rounded = np.fromiter(scores.values(), dtype=np.float32, count=len(scores)).tolist()
    best = sorted(zip([-score for score in rounded], [f"r{row}" for row in scores], scores))
    return [row for _, _, row in best]


class Questions:
    """The test questions of a set, or its training questions."""

    def __init__(self, data: DataSet, part: str):
        prefix = {"test": "", "train": "train_"}[part]
        self.vectors = np.load(data.folder / f"{prefix}queries.npy")
        self.texts = json.loads((data.folder / f"{prefix}query_texts.json").read_text(encoding="utf-8"))
        self.judgements = json.loads((data.folder / f"{prefix}judgements.json").read_text(encoding="utf-8"))

    def quality(self, lists: list[list[int]]) -> np.ndarray:
        """nDCG@10 of each question."""
        return np.array([ndcg([str(row) for row in found], judged, K) for found, judged in zip(lists, self.judgements)])


class Vecwell:
    """One set in one form of the words, in a new folder."""

    def __init__(self, data: DataSet, form: str, folder: pathlib.Path):
        shutil.rmtree(folder, ignore_errors=True)
        self.form = form
        self.product = PRODUCTS["vecwell-server"](folder, "default")
        self.product.open()
        self.product.create(data.dim, with_texts=True)
        self.connection = self.product.connector()()
        texts = [text if form == "as now" else prepared(text, form) for text in data.texts]
        for start in range(0, len(texts), 1_000):
            part = slice(start, start + 1_000)
            self.connection.put(Batch(list(range(len(texts)))[part], np.array(data.rows[part]), data.n[part].tolist(), texts[part]))

    def close(self) -> None:
        self.product.close()

    def ranked(self, text: str | None, vector: np.ndarray | None, k: int) -> list[int]:
        if text is not None and self.form != "as now":
            text = prepared(text, self.form)
        if text == "":  # only stop words. vecwell refuses a search without any word
            return []
        body = {"k": k, "exact": True, "include": [], "text": text, "vector": vector}
        body = {key: value for key, value in body.items() if value is not None}
        return [int(row["id"][1:]) for row in self.connection.call("search", body)["results"]]


def qdrant_words(data: DataSet, questions: dict[str, Questions], folder: pathlib.Path) -> dict[str, list[list[int]]]:
    """The word lists of Qdrant (qdrant/bm25), to see how much of the difference comes from the words."""
    shutil.rmtree(folder, ignore_errors=True)
    product = PRODUCTS["qdrant"](folder, "default")
    product.open()
    try:
        product.create(data.dim, with_texts=True)
        connection = product.connector()()
        for start in range(0, len(data.texts), 1_000):
            end = min(start + 1_000, len(data.texts))
            connection.put(Batch(list(range(start, end)), np.array(data.rows[start:end]), data.n[start:end].tolist(), data.texts[start:end]))
        return {part: [connection.search_words(text, DEEPEST) for text in asked.texts] for part, asked in questions.items()}
    finally:
        product.close()


def lists_of(name: str, data: DataSet, questions: dict[str, Questions], work: pathlib.Path) -> dict:
    """{part: {"vector": lists, form: lists, "qdrant": lists}}. Kept in a file, because it takes some minutes."""
    path = work / f"{name}-lists.json"
    if path.exists():
        return orjson.loads(path.read_bytes())
    lists: dict[str, dict[str, list]] = {part: {} for part in questions}
    for form in FORMS:
        vecwell = Vecwell(data, form, work / "database")
        try:
            for part, asked in questions.items():
                lists[part][form] = [vecwell.ranked(text, None, DEEPEST) for text in asked.texts]
                if form == "as now":
                    lists[part]["vector"] = [vecwell.ranked(None, vector, DEEPEST) for vector in asked.vectors]
                    prove(vecwell, asked, lists[part])
        finally:
            vecwell.close()
        print(f"{name}: {form}", flush=True)
    for part, found in qdrant_words(data, questions, work / "database").items():
        lists[part]["qdrant"] = found
    path.write_bytes(orjson.dumps(lists))
    return lists


def prove(vecwell: Vecwell, asked: Questions, lists: dict[str, list]) -> None:
    for number, (text, vector) in enumerate(zip(asked.texts, asked.vectors)):
        here = fuse([lists["vector"][number], lists["as now"][number]], *NOW)[:K]
        there = vecwell.ranked(text, vector, K)
        if here != there:
            raise RuntimeError(f"question {number}: the fusion here gives {here}, vecwell gives {there}")
    print(f"  the fusion here and in vecwell are equal for all {len(asked.texts)} questions", flush=True)


def interval(difference: np.ndarray) -> tuple[float, float]:
    """In which range 95% of the averages lie, if the questions are drawn again 5,000 times. If the range
    holds zero, the difference can be chance."""
    drawn = np.random.default_rng(1).integers(0, len(difference), (5_000, len(difference)))
    low, high = np.percentile(difference[drawn].mean(axis=1), [2.5, 97.5])
    return float(low), float(high)


def compare(name: str, part: str, asked: Questions, lists: dict[str, list]) -> list[dict]:
    """One line for each variant, compared with vecwell as it is now."""
    vector = lists["vector"]
    now_words, now_both = asked.quality(lists["as now"]), asked.quality([fuse(list(two), *NOW) for two in zip(vector, lists["as now"])])
    lines = []

    def line(kind: str, words: str, constant: int | None, depth: int | None, quality: np.ndarray, base: np.ndarray) -> None:
        low, high = interval(quality - base)
        lines.append({"set": name, "questions": part, "count": len(quality), "kind": kind, "words": words, "constant": constant, "depth": depth,
                      "ndcg": float(quality.mean()), "change": float((quality - base).mean()), "low": low, "high": high})

    line("vector", "", None, None, asked.quality(vector), now_both)
    for form in [*FORMS, "qdrant"]:
        line("words", form, None, None, asked.quality(lists[form]), now_words)
        for constant in CONSTANTS:
            for depth in DEPTHS:
                line("both", form, constant, depth, asked.quality([fuse(list(two), constant, depth) for two in zip(vector, lists[form])]), now_both)
    return lines


def table(lines: list[dict]) -> str:
    """The most useful lines. The output file has all of them."""
    sets = list(dict.fromkeys((line["set"], line["questions"], line["count"]) for line in lines))
    found = {(line["set"], line["questions"], line["kind"], line["words"], line["constant"], line["depth"]): line for line in lines}

    def row(title: str, kind: str, words: str = "", constant: int | None = None, depth: int | None = None) -> str:
        cells = []
        for name, part, _ in sets:
            line = found[(name, part, kind, words, constant, depth)]
            sure = "**" if line["low"] > 0 or line["high"] < 0 else ""
            cells.append(f"{line['ndcg']:.3f} ({sure}{line['change']:+.3f}{sure})")
        return f"| {title} | " + " | ".join(cells) + " |"

    now, best = NOW, (10, NOW[1])
    rows = [row("Vector alone", "vector")]
    rows += [row(f"Words alone: {form}", "words", form) for form in [*FORMS, "qdrant"]]
    rows += [row(f"Both: constant {c}, depth {d}", "both", "as now", c, d) for c in CONSTANTS for d in DEPTHS]
    rows += [row(f"Both: {form}, constant {c}, depth {d}", "both", form, c, d)
             for form in ("stems", "stems, long stop list", "qdrant") for c, d in (now, best)]
    head = "| | " + " | ".join(f"{name}, {count} {part} questions" for name, part, count in sets) + " |"
    return "\n".join([head, "|---|" + "---|" * len(sets), *rows])


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--data", type=pathlib.Path, required=True)
    parser.add_argument("--work", type=pathlib.Path, required=True)
    parser.add_argument("--out", type=pathlib.Path, required=True)
    options = parser.parse_args()
    options.work.mkdir(parents=True, exist_ok=True)
    options.out.parent.mkdir(parents=True, exist_ok=True)
    lines = []
    for name in SETS:
        data = DataSet(options.data / name)
        questions = {part: Questions(data, part) for part in ("test", "train")}
        lists = lists_of(name, data, questions, options.work)
        for part, asked in questions.items():
            lines += compare(name, part, asked, lists[part])
    options.out.write_text("\n".join(json.dumps(line) for line in lines) + "\n", encoding="utf-8")
    print(table(lines))


if __name__ == "__main__":
    main()
