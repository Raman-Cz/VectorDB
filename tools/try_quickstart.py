#!/usr/bin/env python3
"""Runs the quick start of README.md in an empty folder, and compares what it prints with README.md.

    tools/try_quickstart.py [bash or zsh]

It runs the commands as they are written. It changes only the line that sets REPO. The quick start
needs cmake, ninja and python3 in PATH, and the free port 7431.
"""
import os
import pathlib
import re
import subprocess
import sys
import tempfile

REPOSITORY = pathlib.Path(__file__).resolve().parent.parent
REPO_LINE = "REPO=/path/to/this/repository\n"


def read_quickstart():
    """Returns (the commands as one shell script, the lines that README.md promises)."""
    text = (REPOSITORY / "README.md").read_text(encoding="utf-8")
    text = text[text.index("## Quick start"):text.index("## What works")]
    script, promised = "", []
    for kind, block in re.findall(r"^```(\w+)\n(.*?)^```", text, flags=re.S | re.M):
        if kind == "sh":
            script += block
        elif kind == "python":
            script += f"cat > first.py <<'END_OF_FILE'\n{block}END_OF_FILE\n"
        else:
            promised += block.splitlines()
    assert script.count(REPO_LINE) == 1 and promised, "README.md has another shape than this program expects"
    return script.replace(REPO_LINE, f"REPO='{REPOSITORY}'\n"), promised


def without_epoch(line):
    return re.sub(r'"epoch":\d+', '"epoch":0', line)  # another number in each run


def main():
    shell = sys.argv[1] if len(sys.argv) > 1 else "bash"
    script, promised = read_quickstart()
    environment = {name: value for name, value in os.environ.items() if name not in ("PYTHONPATH", "VECWELL_LIBRARY", "VECWELL_API_KEY")}
    with tempfile.TemporaryDirectory() as folder:
        result = subprocess.run([shell, "-c", script], cwd=folder, env=environment, stdout=subprocess.PIPE, universal_newlines=True)
    printed = [without_epoch(line) for line in result.stdout.splitlines()]
    missing = [line for line in promised if without_epoch(line) not in printed]
    if result.returncode != 0 or missing:
        print(result.stdout)
        print(f"exit code {result.returncode}, missing lines: {missing}")
        return 1
    print(f"the quick start prints all {len(promised)} lines that README.md shows")
    return 0


if __name__ == "__main__":
    sys.exit(main())
