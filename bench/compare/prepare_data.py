"""Makes the two data sets for the comparison. Nothing of them belongs into git.

  python -I bench/compare/prepare_data.py glove --source <glove.6B.50d.txt> --out <folder> [--rows 5000]
  python -I bench/compare/prepare_data.py <scifact|nfcorpus> --downloads <folder> --out <folder> [--rows 500]

This file uses no other file of bench/, so that `python -I` works. With -I, Python loads no code
from the folders with downloaded files.

glove    GloVe 6B, 50 numbers. The file has 400,001 lines, not 400,000. Public Domain Dedication and License (PDDL) 1.0.
         1,000 random words are taken out and become the queries, so no query is stored.
scifact  BEIR SciFact: 5,183 abstracts, 300 test questions with judgements. The claims have the
         license CC BY 4.0, the abstracts ODC-By 1.0. The BEIR page names CC BY-SA 4.0 for its copy.
nfcorpus BEIR NFCorpus: 3,633 medical abstracts, 323 test questions. "Free to use for academic purposes",
         say its authors. Only ranks.py uses it. The judgements come from links on a website, not from people
         who judged each answer.
         The vectors of both come from all-MiniLM-L6-v2 (384 numbers, Apache-2.0), run here with ONNX.
"""
import argparse
import hashlib
import json
import pathlib
import urllib.request
import zipfile

import numpy as np

SEED = 42
QUERIES = 1_000
MODEL = "https://huggingface.co/sentence-transformers/all-MiniLM-L6-v2/resolve/1110a243fdf4706b3f48f1d95db1a4f5529b4d41"
DOWNLOADS = {
    "scifact.zip": (
        "https://public.ukp.informatik.tu-darmstadt.de/thakur/BEIR/datasets/scifact.zip",
        "536e14446a0ba56ed1398ab1055f39fe852686ecad24a6306c80c490fa8e0165",
    ),
    "nfcorpus.zip": (
        "https://public.ukp.informatik.tu-darmstadt.de/thakur/BEIR/datasets/nfcorpus.zip",
        "efe5be03f8c5b86a5870102d0599d227c8c6e2484328e68c6522560385671b0b",
    ),
    "model.onnx": (f"{MODEL}/onnx/model.onnx", "6fd5d72fe4589f189f8ebc006442dbb529bb7ce38f8082112682524616046452"),
    "tokenizer.json": (f"{MODEL}/tokenizer.json", "be50c3628f2bf5bb5e3a7f17b1f74611b2561a3a27eeab05e5aa30f411572037"),
}
MODEL_WORDS = 256  # the longest input that the authors of the model use


def unit(vectors: np.ndarray) -> np.ndarray:
    lengths = np.linalg.norm(vectors.astype(np.float64), axis=1, keepdims=True)
    if not (lengths > 0).all():
        raise ValueError("a vector has length zero")
    return (vectors / lengths).astype(np.float32)


def save(out: pathlib.Path, rows: np.ndarray, queries: np.ndarray, texts: dict) -> None:
    """`n` is a random number for each row. The filters of the comparison use it."""
    out.mkdir(parents=True, exist_ok=True)
    np.save(out / "rows.npy", rows)
    np.save(out / "queries.npy", queries)
    np.save(out / "n.npy", np.random.default_rng(SEED).integers(0, 1000, len(rows), dtype=np.int32))
    for name, content in texts.items():
        (out / f"{name}.json").write_text(json.dumps(content), encoding="utf-8")
    print(f"{out}: {len(rows)} rows, {len(queries)} queries, {rows.shape[1]} numbers in a vector")


def glove(source: pathlib.Path, out: pathlib.Path, count: int | None) -> None:
    with open(source, encoding="utf-8") as file:
        vectors = np.array([line.rstrip().split(" ")[1:] for line in file], dtype=np.float32)
    order = np.random.default_rng(SEED).permutation(len(vectors))
    queries, rows = order[:QUERIES], order[QUERIES:][:count]
    save(out, unit(vectors[rows]), unit(vectors[queries]), {})


def download(name: str, folder: pathlib.Path) -> pathlib.Path:
    """Each file gets its own folder. A file with another content than expected is refused."""
    url, expected = DOWNLOADS[name]
    path = folder / name.split(".")[0] / name
    if not path.exists():
        path.parent.mkdir(parents=True, exist_ok=True)
        urllib.request.urlretrieve(url, path)
    found = hashlib.sha256(path.read_bytes()).hexdigest()
    if found != expected:
        raise ValueError(f"{path} has the hash {found}, expected {expected}")
    return path


def embed(texts: list[str], downloads: pathlib.Path) -> np.ndarray:
    """The mean of the word vectors, as the model card describes it."""
    import onnxruntime
    from tokenizers import Tokenizer

    session = onnxruntime.InferenceSession(str(download("model.onnx", downloads)), providers=["CPUExecutionProvider"])
    tokenizer = Tokenizer.from_file(str(download("tokenizer.json", downloads)))
    tokenizer.enable_truncation(MODEL_WORDS)
    tokenizer.enable_padding()
    # Texts of a similar length go together, because each group is filled up to its longest text.
    order = sorted(range(len(texts)), key=lambda i: len(texts[i]))
    vectors = np.zeros((len(texts), 384), dtype=np.float32)
    for start in range(0, len(order), 32):
        group = order[start : start + 32]
        encoded = tokenizer.encode_batch([texts[i] for i in group])
        ids = np.array([e.ids for e in encoded], dtype=np.int64)
        mask = np.array([e.attention_mask for e in encoded], dtype=np.int64)
        words = session.run(None, {"input_ids": ids, "attention_mask": mask, "token_type_ids": np.zeros_like(ids)})[0]
        vectors[group] = (words * mask[:, :, None]).sum(1) / mask.sum(1, keepdims=True)
    return unit(vectors)


def beir(name: str, downloads: pathlib.Path, out: pathlib.Path, count: int | None) -> None:
    with zipfile.ZipFile(download(f"{name}.zip", downloads)) as archive:
        documents = [json.loads(line) for line in archive.read(f"{name}/corpus.jsonl").splitlines()]
        questions = {q["_id"]: q["text"] for q in map(json.loads, archive.read(f"{name}/queries.jsonl").splitlines())}
        judged, more_judged = (read_judgements(archive, f"{name}/qrels/{part}.tsv") for part in ("test", "train"))
    if count is not None:  # for a trial: the judged documents first, and few questions
        judged, more_judged = dict(list(judged.items())[:20]), {}
        wanted = {document for documents_ in judged.values() for document in documents_}
        documents = sorted(documents, key=lambda d: d["_id"] not in wanted)[:max(count, len(wanted))]
    number = {document["_id"]: i for i, document in enumerate(documents)}
    texts = [f"{document['title']} {document['text']}".strip() for document in documents]  # as BEIR joins them

    def question_files(prefix: str, judged: dict) -> dict:
        judgements = [{str(number[d]): j for d, j in documents_.items()} for documents_ in judged.values()]
        return {f"{prefix}query_texts": [questions[question] for question in judged], f"{prefix}judgements": judgements}

    test, train = question_files("", judged), question_files("train_", more_judged)
    save(out, embed(texts, downloads), embed(test["query_texts"], downloads), {"texts": texts, **test, **train})
    if more_judged:  # more questions about the same documents. Only ranks.py uses them
        np.save(out / "train_queries.npy", embed(train["train_query_texts"], downloads))


def read_judgements(archive: zipfile.ZipFile, name: str) -> dict[str, dict[str, int]]:
    """question -> document -> judgement"""
    judged: dict[str, dict[str, int]] = {}
    for line in archive.read(name).decode("utf-8").splitlines()[1:]:
        question, document, judgement = line.split("\t")
        judged.setdefault(question, {})[document] = int(judgement)
    return judged


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("data", choices=["glove", "scifact", "nfcorpus"])
    parser.add_argument("--source", type=pathlib.Path)
    parser.add_argument("--downloads", type=pathlib.Path)
    parser.add_argument("--out", type=pathlib.Path, required=True)
    parser.add_argument("--rows", type=int, help="fewer rows, for a trial")
    options = parser.parse_args()
    if options.data == "glove":
        glove(options.source, options.out, options.rows)
    else:
        beir(options.data, options.downloads, options.out, options.rows)


if __name__ == "__main__":
    main()
