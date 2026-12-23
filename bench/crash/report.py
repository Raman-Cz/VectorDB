"""Makes one table from the output files of bench.crash.run.

  python -m bench.crash.report <file.jsonl>... > bench/results/<date>/crash.md
"""
import json
import pathlib
import sys

KINDS = {"missing": "Confirmed rows that are missing", "changed": "Rows with other content", "twice": "Rows that are there twice",
         "returned": "Deleted rows that came back", "invented": "Rows that nobody wrote"}

NOTE = """# Crash runs

One client program wrote rows to each server and noted every confirmed request. `kill -9` ended the server at a
random time. After each restart the program read all rows and compared them with its list.

**This shows what happens after a crash of the process, not of the machine.** The system still writes its cache
to the disk after a kill. A power cut can do more damage, and nothing here says anything about it.
"""


def main() -> None:
    columns = [summary([json.loads(line) for line in pathlib.Path(name).read_text(encoding="utf-8").splitlines()]) for name in sys.argv[1:]]
    print(NOTE)
    print("| | " + " | ".join(column["Product"] for column in columns) + " |")
    print("|---|" + "---|" * len(columns))
    for row in list(columns[0])[1:]:
        print(f"| {row} | " + " | ".join(str(column[row]) for column in columns) + " |")


def summary(lines: list[dict]) -> dict:
    head, runs = lines[0], lines[1:]
    if head["planted"]:
        sys.exit("this file is a test of the checker, not a result")
    result = {
        "Product": f"{head['product']} {head['version']}",
        "Setting": head["setting"],
        "Kills while writing": len(runs),
        "Kills while opening": sum(run["killed_at_start"] for run in runs),
        "Confirmed requests": f"{sum(run['confirmed_requests'] for run in runs):,}",
        "Rows compared, sum of all checks": f"{sum(run.get('rows', 0) for run in runs):,}",
        "Folders that could not be read after the restart": sum("cannot_be_read" in run for run in runs),
        "Of these, also not after one more restart": sum(run.get("can_be_read_after_one_more_restart") is False for run in runs),
    }
    for kind, title in KINDS.items():
        rows = [len(run["problems"][kind]) for run in runs if "problems" in run and run["problems"][kind]]
        later = sum(len(run["problems_after_a_normal_restart"][kind]) for run in runs if "problems" in run)
        result[title] = f"{sum(rows)} rows in {len(rows)} runs, {later} rows after one more restart" if rows else 0
    result["Unconfirmed requests that are half there"] = sum(run.get("half_applied_requests", 0) for run in runs)
    result["Requests that the server refused"] = sum(len(run["refused"]) for run in runs)
    result["Seed"] = head["seed"]
    return result


if __name__ == "__main__":
    main()
