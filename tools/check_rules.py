#!/usr/bin/env python3
"""Checks the rules of docs/CODE_RULES.md that a script can check. Exit code 1 means a rule is broken."""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
MAX_LINES = 500
MAY_USE = {
    "base": set(),
    "fs": {"base"},
    "wal": {"base", "fs"},
    "store": {"base", "fs"},
    "index": {"base"},
    "filter": {"base"},
    "text": {"base"},
    "engine": {"base", "fs", "wal", "store", "index", "filter", "text"},
    "service": {"base", "engine"},
    "server": {"base", "engine", "service"},
    "cli": {"base", "engine", "service", "server"},
    "capi": {"base", "engine", "service"},
}
BANNED = [
    (r"\b(TODO|FIXME|XXX)\b", "leftover note", None),
    (r"\bnew\s+[A-Za-z_:]+\s*[({\[]", "raw new", None),
    (r"\bdelete\s+[a-z_]+;", "raw delete", None),
    (r"std::(o|i)?fstream|\bfopen\(", "disk access outside src/fs", {"fs"}),
    (r"std::chrono::(system|steady)_clock", "clock outside src/fs", {"fs"}),
    (r"\bstd::rand\(|\brand\(\)|std::random_device", "random numbers outside src/fs", {"fs"}),
    (r"reinterpret_cast", "reinterpret_cast outside base, fs and index kernels", {"base", "fs", "index", "capi"}),
    (r"std::thread\b|std::jthread\b|std::async\b", "thread outside engine, server and base", {"engine", "server", "base"}),
    (r"\bthrow\b", "throw in core code", {"service", "server", "cli", "capi"}),
    (r"\bmmap\(", "mmap", None),
]
# Apple's compiler finds these functions through other headers. The one from Homebrew, which builds
# debug and tsan, does not.
ALGORITHM = re.compile(
    r"std::(?:ranges::)?(?:sort|stable_sort|partial_sort|nth_element|is_sorted|find|find_if|find_if_not|search|equal|mismatch|copy|copy_if|copy_n"
    r"|fill|fill_n|generate|transform|replace|reverse|rotate|shuffle|unique|remove_if|partition|count|count_if|all_of|any_of|none_of|for_each"
    r"|lower_bound|upper_bound|equal_range|binary_search|includes|merge|set_union|set_intersection|set_difference|push_heap|pop_heap|make_heap"
    r"|sort_heap|min|max|minmax|clamp|min_element|max_element|minmax_element|adjacent_find|lexicographical_compare|contains)\s*[({]"
)


def strip_comments(text: str) -> str:
    text = re.sub(r'"(\\.|[^"\\\n])*"', '""', text)
    text = re.sub(r"//[^\n]*", "", text)
    return re.sub(r"/\*.*?\*/", "", text, flags=re.S)


def main() -> int:
    problems = []
    for path in sorted([*ROOT.glob("src/**/*"), *ROOT.glob("tests/**/*")]):
        if path.suffix not in {".h", ".cpp"}:
            continue
        name = path.relative_to(ROOT)
        text = path.read_text(encoding="utf-8")
        lines = text.count("\n")
        generated = "GENERATED" in text[:400]
        if lines > MAX_LINES and not generated and "long-file:" not in text[:600]:
            problems.append(f"{name}: {lines} lines, the limit is {MAX_LINES}")
        if "—" in text or "–" in text:
            problems.append(f"{name}: long dash in text")
        used = ALGORITHM.search(strip_comments(text))
        if used and "#include <algorithm>" not in text:
            problems.append(f"{name}: {used.group(0)[:-1]} needs #include <algorithm>")
        if name.parts[0] != "src":
            continue
        module = name.parts[1]
        if path.suffix == ".h" and not text.startswith("//"):
            problems.append(f"{name}: a header starts with a comment that says what it promises")
        for include in re.findall(r'^#include "([a-z_]+)/', text, flags=re.M):
            if include in MAY_USE and include != module and include not in MAY_USE.get(module, set()):
                problems.append(f"{name}: {module} must not include {include}")
        code = strip_comments(text)
        for pattern, what, allowed in BANNED:
            if allowed is not None and module in allowed:
                continue
            for match in re.finditer(pattern, code):
                line = code[: match.start()].count("\n") + 1
                problems.append(f"{name}:~{line}: {what}: {match.group(0)}")
    for problem in problems:
        print(problem)
    print(f"{len(problems)} problems")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
