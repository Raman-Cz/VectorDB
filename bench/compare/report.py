"""Makes report.md from raw.jsonl: the median of all rounds, and the range from the lowest to the highest.

  python -m bench.compare.report bench/results/<date>

It leaves nothing out. A measurement that failed is listed at the end.
"""
import json
import pathlib
import statistics
import sys
from collections import defaultdict
from collections.abc import Callable, Iterable

from bench.common.dataset import FILTERS
from bench.common.scores import rate_at_recall

RECALLS = (0.90, 0.95, 0.99)
REPEATED = {"again": "end of the first stage", "end": "end of the last stage"}
IN_PROCESS = ("vecwell-library", "chroma", "lancedb", "hnswlib-neon")


def main() -> None:
    out = pathlib.Path(sys.argv[1])
    lines = [json.loads(line) for line in (out / "raw.jsonl").read_text(encoding="utf-8").splitlines()]
    file = out / "corrections.json"
    corrections = json.loads(file.read_text(encoding="utf-8")) if file.exists() else []
    text = "\n\n".join(section for section in sections(lines, corrections) if section) + "\n"
    (out / "report.md").write_text(text, encoding="utf-8")
    print(text)


def latest(lines: list[dict]) -> list[dict]:
    """A job that was stopped is measured again from its first part. Only its last line counts. In the order of time."""
    found: dict[tuple, dict] = {}
    for line in lines:
        found.pop(key(line), None)
        found[key(line)] = line
    return list(found.values())


def key(line: dict) -> tuple:
    return line["round"], line["data"], line["part"], line["product"], line["variant"]


def correct(lines: list[dict], corrections: list[dict]) -> list[dict]:
    """raw.jsonl keeps what the program wrote, also a value that we later found to be wrong. The right value and
    the reason are in corrections.json. Each correction must fit exactly one line."""
    values = {key(c): c["values"] for c in corrections}
    if len(values) < len(corrections) or not values.keys() <= {key(line) for line in lines}:
        raise ValueError("corrections.json names a line twice, or a line that does not exist")
    return [{**line, **values.get(key(line), {})} for line in lines]


def sections(all_lines: list[dict], corrections: list[dict]) -> Iterable[str]:
    lines = correct(latest(all_lines), corrections)
    good = [line for line in lines if "failed" not in line and line["round"] not in REPEATED]
    if any(line["trial"] for line in lines):
        yield "**This is a trial on a busy machine. The numbers mean nothing.**"
    yield "# Results\n\nEach cell is the median of all rounds, and the range in brackets. What the numbers mean is in `bench/README.md`."
    yield load_table(good)
    yield search_table(good)
    yield filter_table(good)
    yield hybrid_table(good)
    yield resources_table(good)
    yield writes_table(good)
    yield safety_table(good)
    yield over_time(lines)
    yield corrected(corrections)
    yield failures(all_lines)


# ---- parts ---------------------------------------------------------------------------------------


def load_table(lines: list[dict]) -> str:
    rows = []
    for name, runs in groups(lines, "load"):
        rows.append([name,
                     cell(runs, lambda r: r["rows"] / r["safe_s"], "{:,.0f}"), cell(runs, lambda r: r["rows"] / r["settled_s"], "{:,.0f}"),
                     cell(runs, lambda r: r["processor_s"], "{:.0f} s"), cell(runs, lambda r: r["rows_without_index"], "{:,.0f}"),
                     recall_cell(runs, lambda r: curve(r["search_after_load"], 1), 0.95),
                     f"{runs[0]['load_clients']} x {runs[0]['rows_in_request']:,}"])
    note = ("What \"safe\" means for each product is in the table \"Safety\". It is not equal. \"Right after\": at recall 0.95 with 1 client, before "
            "the database is opened again. All other tables come after a new open.")
    return table("Load", rounds(lines, "load") + " " + note,
                 ["Product", "Rows per second until searchable and safe", "Rows per second until all indexes are ready",
                  "Processor time, all cores", "Rows without an index", "Searches per second right after", "Clients x rows in a request"], rows)


def search_table(lines: list[dict]) -> str:
    rows = []
    for name, runs in groups(lines, "search"):
        for clients in (1, 8):
            empty = cell(runs, lambda r: empty_rate(r, clients), "{:,.0f}") if "empty_request" in runs[0] else "-"
            rows.append([name, str(clients), empty, *(recall_cell(runs, lambda r: curve(r["search"], clients), target) for target in RECALLS)])
    note = ("Queries per second at the same recall@10. \"Not reached\": no setting gave this recall. A value with a recall behind it: "
            "even the fastest setting was better than the target. A server and a library are not comparable without the column \"empty request\".")
    return table("Search without a filter", rounds(lines, "search") + " " + note, ["Product", "Clients", "Empty requests per second", *(f"Recall {r:.2f}" for r in RECALLS)], rows)


def filter_table(lines: list[dict]) -> str:
    names = [name for name, limit in FILTERS.items() if limit is not None]
    rows = []
    for name, runs in groups(lines, "filter"):
        rows.append([name, *(recall_cell(runs, lambda r, f=share: curve([p for p in r["filtered"] if p["filter"] == f], 1), 0.95) for share in names)])
    return table("Search with a filter", rounds(lines, "filter") + " " + "Queries per second at recall 0.95 with 1 client. The column says which share of the rows passes the filter.",
                 ["Product", *names], rows)


def hybrid_table(lines: list[dict]) -> str:
    rows = []
    for name, runs in groups(lines, "hybrid"):
        rows.append([name, *("not offered" if runs[0]["hybrid"][side] is None else cell(runs, lambda r, s=side: r["hybrid"][s]["ndcg@10"], "{:.3f}")
                             for side in ("words", "vector", "both"))])
    return table("Words and vectors", rounds(lines, "hybrid") + " " + "nDCG@10 on BEIR SciFact, higher is better. Default ranking of each product.",
                 ["Product", "Words", "Vector", "Both"], rows)


def resources_table(lines: list[dict]) -> str:
    loads = dict(groups(lines, "load"))
    rows = []
    for name, runs in groups(lines, "search"):
        if "memory" not in runs[0]:
            continue
        rows.append([name, *(cell(runs, lambda r, k=kind: (r["memory"][k] - r["memory_before_open"][k]) / 2**20, "{:,.0f}") for kind in ("footprint", "rss")),
                     cell(loads.get(name, []), lambda r: r["disk"]["used"] / 2**20, "{:,.0f}"), cell(runs, lambda r: r["open_s"] * 1e3, "{:,.0f}")])
    note = ("After opening the full folder and 1,000 searches. Footprint: memory that belongs to the process. RSS also counts pages of files, "
            "which the system can drop. Open: until the first answer, with the files in the cache of the system.")
    return table("Memory, disk, opening", rounds(lines, "search") + " " + note, ["Product", "Footprint, MiB", "RSS, MiB", "Folder, MiB", "Open, ms"], rows)


def writes_table(lines: list[dict]) -> str:
    rows = []
    for name, runs in groups(lines, "write"):
        for safety in dict.fromkeys(w["safety"] for w in runs[0]["writes"]):
            def value(run: dict, clients: int, key: str, safety: str = safety) -> float:
                return next(w[key] for w in run["writes"] if w["safety"] == safety and w["clients"] == clients)
            rows.append([name, safety, *(cell(runs, lambda r, c=c: value(r, c, "rate"), "{:,.0f}") for c in (1, 8)),
                         cell(runs, lambda r: value(r, 1, "p50_ms"), "{:.2f}")])
    return table("Single rows", rounds(lines, "write") + " " + "Confirmed rows per second into the full database, one row in each request. Compare only lines with the same safety.",
                 ["Product", "Setting", "1 client", "8 clients", "Median for 1 client, ms"], rows)


def safety_table(lines: list[dict]) -> str:
    rows = []
    for name, runs in groups(lines, "safety"):
        for setting, found in runs[0]["safety"].items():
            calls = ", ".join(f"{count} {call}" for call, count in found["sync_calls"].items()) or "none"
            rows.append([name, setting, found["meaning"], calls])
    note = ("Sync calls that the system got for 100 confirmed rows, counted with `sync_probe.c`. On macOS only F_FULLFSYNC also empties the "
            "cache of the drive. On Linux the calls and the speeds would be different.")
    return table("Safety", note, ["Product", "Setting", "What a confirmation means", "Calls for 100 rows"], rows)


def over_time(lines: list[dict]) -> str:
    """The first product is measured once more at the end of the first stage and at the end of the last one. All its
    measurements side by side, in the order of time: a repeated round can come after them."""
    name = next((subject(line) for line in lines if line["round"] in REPEATED), None)
    loads, searches = ({line["round"]: line for line in lines if line["part"] == part and subject(line) == name and "failed" not in line}
                       for part in ("load", "search"))
    times = [when for when in searches if when in loads]
    if not times:
        return ""
    rows = [["load, seconds until settled", *(f"{loads[when]['settled_s']:.1f}" for when in times)],
            ["rows without an index", *(f"{loads[when]['rows_without_index']:,}" for when in times)]]
    for i, first in enumerate(searches[times[0]]["search"]):
        rows.append([f"{first['clients']} clients, {first['effort']}: queries per second", *(f"{searches[when]['search'][i]['rate']:,.0f}" for when in times)])
    return table("The same measurement at different times", f"{name}, from the first to the last. If the numbers fall from left to right, the machine changed, "
                 "for example through heat.", ["What", *(REPEATED.get(when, f"round {when}") for when in times)], rows)


def corrected(corrections: list[dict]) -> str:
    rows = [[subject(c), f"{c['part']}, round {c['round']}", ", ".join(f"{name}: {value:,}" for name, value in c["values"].items())] for c in corrections]
    reasons = " ".join(dict.fromkeys(c["reason"] for c in corrections))
    return table("Corrected after the run", f"raw.jsonl still has the wrong values. The tables above use these. {reasons}", ["Product", "Part", "Right value"], rows)


def failures(lines: list[dict]) -> str:
    rows = [[subject(l), f"{l['part']}, round {l['round']}", l["failed"].strip().splitlines()[-1][:200].replace("|", "/")] for l in lines if "failed" in l]
    return table("Failed measurements", "Also those that worked when they were repeated.", ["Product", "Part", "Error"], rows) if rows else "No measurement failed."


# ---- helpers -------------------------------------------------------------------------------------


def subject(line: dict) -> str:
    kind = "library" if line["product"] in IN_PROCESS else "server"
    return f"{line['product'].replace('-server', '').replace('-library', '')} ({kind}, {line['variant']})"


def rounds(lines: list[dict], part: str) -> str:
    """A run that was stopped can have more rounds for one product than for another."""
    counts = [len(runs) for _, runs in groups(lines, part)]
    if not counts:
        return ""
    return f"Rounds: {min(counts)}." if min(counts) == max(counts) else f"Rounds: {min(counts)} to {max(counts)}, because the run was stopped or a part failed."


def groups(lines: list[dict], part: str) -> list[tuple[str, list[dict]]]:
    """Servers first, then libraries, each by name."""
    found = defaultdict(list)
    for line in lines:
        if line["part"] == part:
            found[(line["product"] in IN_PROCESS, subject(line))].append(line)
    return [(name, runs) for (_, name), runs in sorted(found.items())]


def curve(points: list[dict], clients: int) -> list[tuple[float, float]]:
    return [(point["recall"], point["rate"]) for point in points if point["clients"] == clients]


def empty_rate(run: dict, clients: int) -> float:
    return next(point["rate"] for point in run["empty_request"] if point["clients"] == clients)


def cell(runs: list[dict], value: Callable[[dict], float], form: str) -> str:
    values = [value(run) for run in runs]
    if not values:
        return "-"
    middle = form.format(statistics.median(values))
    return middle if len(values) == 1 else f"{middle} ({form.format(min(values))} to {form.format(max(values))})"


def recall_cell(runs: list[dict], points: Callable[[dict], list[tuple[float, float]]], target: float) -> str:
    """A rate counts only if every run reached the recall."""
    found = [rate_at_recall(points(run), target) for run in runs]
    if not all(f["reached"] for f in found):
        best = max(f.get("best_recall", target) for f in found)
        return f"not reached (best {best:.2f})"
    text = cell(found, lambda f: f["rate"], "{:,.0f}")
    better = [f["recall"] for f in found if not f["interpolated"]]
    return f"{text} at {min(better):.3f}" if better else text


def table(title: str, note: str, head: list[str], rows: list[list[str]]) -> str:
    if not rows:
        return ""
    lines = [f"## {title}", "", note, "", "| " + " | ".join(head) + " |", "|" + "---|" * len(head)]
    return "\n".join(lines + ["| " + " | ".join(row) + " |" for row in rows])


if __name__ == "__main__":
    main()
