"""Searches the text files of a folder by words.

    python notes_search.py ~/notes disk full

The first run reads all .txt and .md files. Later runs read only the files that changed, and forget
the files that are gone. The database is in the folder too: ~/notes/.vecwell-notes

To search by meaning too, call search_notes() from your own program, with a function that turns a
list of texts into a list of vectors:

    from sentence_transformers import SentenceTransformer
    model = SentenceTransformer("all-MiniLM-L6-v2")
    search_notes("notes", "how do I free some space?", embed=model.encode)
"""
import argparse
import os
import sys
from typing import Any, Callable, Dict, Iterator, List, Optional, Sequence, Tuple

import vecwell

Embed = Callable[[List[str]], Sequence[Sequence[float]]]

ENDINGS = (".txt", ".md")
LARGEST_FILE = 4_000_000  # bytes. The text of one row can have 4 MiB
PART = 1000  # characters. A search finds parts of files, so that a hit is a place and not a book


def text_files(folder: str) -> Iterator[Tuple[str, str, str]]:
    """(name inside of the folder, full path, version) of each text file. Hidden folders do not count."""
    for place, folders, files in os.walk(folder):
        folders[:] = sorted(name for name in folders if not name.startswith("."))
        for file in sorted(files):
            path = os.path.join(place, file)
            if file.lower().endswith(ENDINGS) and os.path.isfile(path):
                info = os.stat(path)
                if info.st_size > LARGEST_FILE:
                    print(f"skipped, too large: {path}", file=sys.stderr)
                    continue
                yield os.path.relpath(path, folder), path, f"{info.st_mtime_ns}-{info.st_size}"


def parts_of(text: str) -> Iterator[Tuple[int, str]]:
    """(number of the first line, text) of each part. A part ends at an empty line if it is long enough."""
    first, lines = 1, []  # type: int, List[str]
    for number, line in enumerate(text.splitlines(), start=1):
        lines.append(line)
        if not line.strip() and sum(map(len, lines)) >= PART:
            yield first, "\n".join(lines)
            first, lines = number + 1, []
    if any(line.strip() for line in lines):
        yield first, "\n".join(lines)


def update(docs: vecwell.Collection, folder: str, embed: Optional[Embed]) -> None:
    """Makes the collection equal to the files."""
    known: Dict[str, str] = {row.metadata["file"]: row.metadata["version"] for row in docs.list_all(include="metadata")}
    for name, path, version in text_files(folder):
        if known.pop(name, None) == version:
            continue
        with open(path, encoding="utf-8", errors="replace") as file:
            parts = list(parts_of(file.read()))
        rows: List[Dict[str, Any]] = [
            {"id": f"{name}:{line}", "text": text, "metadata": {"file": name, "line": line, "version": version}}
            for line, text in parts
        ]
        if embed is not None and rows:
            for row, vector in zip(rows, embed([text for _, text in parts])):
                row["vector"] = vector
        # One put for one file: it is in the database completely, or the next run reads it again.
        # "os" is faster than "disk", and safe enough for something that the files can bring back.
        docs.delete(filter={"eq": ["file", name]}, durability="os")
        docs.put(rows, durability="os")
    for name in known:
        docs.delete(filter={"eq": ["file", name]}, durability="os")


def search_notes(folder: str, question: str, *, k: int = 5, embed: Optional[Embed] = None) -> vecwell.Hits:
    """Brings the database up to date and searches it."""
    with vecwell.open(os.path.join(folder, ".vecwell-notes")) as db:
        dim = None if embed is None else len(embed([question])[0])
        docs = db.create_collection(
            "words" if embed is None else "words-and-vectors", dim=dim, text="body", fields={"file": "string"}, exist_ok=True
        )
        update(docs, folder, embed)
        vector = None if embed is None else embed([question])[0]
        return docs.search(text=question, vector=vector, k=k)


def best_line(hit: vecwell.Hit, question: str) -> Tuple[int, str]:
    """The line of the part with the most words of the question, and its number in the file."""
    words = question.lower().split()
    lines = (hit.text or "").splitlines()
    best = max(range(len(lines)), key=lambda i: sum(word in lines[i].lower() for word in words))
    return hit.metadata["line"] + best, lines[best].strip()


def main() -> None:
    parser = argparse.ArgumentParser(description="Searches the text files of a folder by words.")
    parser.add_argument("folder")
    parser.add_argument("words", nargs="+")
    parser.add_argument("-k", type=int, default=5, help="how many places to show (default: 5)")
    arguments = parser.parse_args()
    if not os.path.isdir(arguments.folder):
        parser.error(f"there is no folder {arguments.folder}")
    question = " ".join(arguments.words)
    try:
        hits = search_notes(arguments.folder, question, k=arguments.k)
    except vecwell.Error as error:
        sys.exit(f"notes_search: {error}")
    for hit in hits:
        line, text = best_line(hit, question)
        print(f"{hit.metadata['file']}:{line}: {text[:120]}")
    if not hits:
        sys.exit("nothing found")


if __name__ == "__main__":
    main()
