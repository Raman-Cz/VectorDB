#!/bin/sh
# Switches on each planted bug alone and checks that at least one test fails (CODE_RULES.md rule 14).
#   tools/planted_bugs.sh [name pattern]      for example: JOBS=6 tools/planted_bugs.sh '^wal\.'
# It uses the optimized build with test hooks, and tests JOBS bugs side by side (default 4).
# The exit code is 0 only if every bug was noticed.
#
# The name of a bug starts with its module, and the test program of that module must notice it.
# Names with model. are mistakes of the toy engine, so test_model_toy must notice them.
# A bug counts as noticed if a test fails or the program crashes. It also counts if the program
# does not end within 300 seconds, because the correct program ends much earlier.
set -eu
cd "$(dirname "$0")/.."
test_of() {  # the test program for one bug
  case "$1" in
    model.*) echo "test_model_toy" ;;
    *) echo "test_${1%%.*}" ;;
  esac
}

if [ "${1:-}" = --one ]; then
  name="$2"
  program="build/fast/tests/$(test_of "$name")"
  if [ ! -x "$program" ]; then
    echo "NO TEST PROGRAM   $name"
    exit 0
  fi
  VW_PLANT="$name" "$program" > "build/planted/$name.log" 2>&1 &
  pid=$!
  waited=0
  while kill -0 "$pid" 2> /dev/null && [ "$waited" -lt 1500 ]; do
    sleep 0.2
    waited=$((waited + 1))
  done
  if kill -0 "$pid" 2> /dev/null; then
    kill -9 "$pid"
    echo "noticed (no end)  $name"
  elif wait "$pid"; then
    echo "NOT NOTICED       $name"
  else
    echo "noticed           $name"
  fi
  exit 0
fi

pattern="${1:-.}"
names="$(grep -rhE 'VW_PLANT' src tests | grep -vE '^ *//' | grep -oE 'VW_PLANT\("[a-z_]+\.[a-z_0-9]+"\)' | sed -E 's/.*"(.*)".*/\1/' | sort -u | grep -E "$pattern" || true)"
[ -n "$names" ] || { echo "no planted bug has a name like $pattern"; exit 1; }
# Only the modules of these bugs must pass now. Another module can be in the middle of a change.
programs="$(for name in $names; do echo "$(test_of "$name")\$"; done | sort -u | paste -sd '|' -)"
tools/build.sh fast "$programs" > /dev/null || { echo "the tests fail without any planted bug"; exit 1; }
mkdir -p build/planted
echo "$names" | xargs -n 1 -P "${JOBS:-4}" sh tools/planted_bugs.sh --one | tee build/planted/result.txt
count="$(wc -l < build/planted/result.txt | tr -d ' ')"
missed="$(grep -c '^NO' build/planted/result.txt || true)"
echo "$count planted bugs, $missed not noticed"
[ "$missed" = 0 ] && [ "$count" = "$(echo "$names" | wc -l | tr -d ' ')" ]
