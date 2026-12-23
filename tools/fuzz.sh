#!/bin/sh
# Feeds random and changed inputs to every reader of the engine (docs/DESIGN.md section 16).
#   tools/fuzz.sh <minutes> [target pattern]    each target runs that long, one after the other
#   tools/fuzz.sh coverage [target pattern]     which lines the collected inputs reach
# The exit code is 0 only if no target found anything.
#
# A target runs in 2 processes that share their inputs. The inputs stay in build/fuzz/corpus, so
# the next run starts where this one ended. An input that shows a fault is in build/fuzz/found.
# Run it again with: build/fuzz/tests/fuzz/fuzz_<target> <the file>
#
# To see that a target can fail, switch on a planted bug (src/base/plant.h). The files are then in
# build/fuzz-plants: VW_PLANT=index.neighbour_not_checked tools/fuzz.sh 1 graph
set -eu
cd "$(dirname "$0")/.."
root="$PWD"
out="build/fuzz${VW_PLANT:+-plants}"
time="${1:-}"
pattern="${2:-.}"
targets="container manifest segment codes graph text_index field_index fields log requests filter tokenizer differential"
targets="$(echo "$targets" | tr ' ' '\n' | grep -E "$pattern")" || { echo "no target has a name like $pattern"; exit 1; }
PATH="$root/.tools/bin:$PATH"
if [ "$(uname)" = "Darwin" ] && [ -z "${CXX:-}" ]; then  # Apple's clang has no libFuzzer
  CXX=/opt/homebrew/opt/llvm/bin/clang++
  export CXX
fi

build() {  # build <preset>
  mkdir -p build
  if ! { cmake --preset "$1" && cmake --build "build/$1" -j "${JOBS:-4}"; } > "build/$1-build.log" 2>&1; then
    grep -E "error|Error|FAILED" "build/$1-build.log" | head -40
    exit 1
  fi
}

longest_input() {  # The inputs of these targets are lists of choices. Longer ones are only slower.
  case "$1" in
    log | filter | tokenizer) echo 4000 ;;
    differential) echo 2000 ;;
    *) echo 100000 ;;
  esac
}

run() {  # run <target>: 2 processes, at most 1 GiB each, 64 MiB for one block, 10 seconds for one input
  corpus="$root/$out/corpus/$1"
  logs="$root/$out/logs/$1"
  mkdir -p "$corpus" "$logs" "$root/$out/found"
  rm -f "$logs"/fuzz-*.log
  dictionary=""
  [ ! -f "tests/fuzz/$1.dict" ] || dictionary="-dict=$root/tests/fuzz/$1.dict"
  # With -jobs, each process writes fuzz-<number>.log into the folder where it runs.
  # shellcheck disable=SC2086  # an empty dictionary is no argument
  (cd "$logs" && "$root/$out/tests/fuzz/fuzz_$1" -jobs=2 -workers=2 -max_total_time="$((time * 60))" \
    -rss_limit_mb=1024 -malloc_limit_mb=64 -timeout=10 -max_len="$(longest_input "$1")" $dictionary \
    -print_final_stats=1 -artifact_prefix="$root/$out/found/$1-" \
    "$corpus" "$root/$out/seeds/$1" > all.log 2>&1)
}

module_of() {  # the source files whose coverage a target is there for
  case "$1" in
    container) echo src/store/container.cpp ;;
    manifest) echo src/store/manifest.cpp src/store/schema.cpp ;;
    segment) echo src/store/segment_read.cpp src/store/segment_ids.cpp src/engine/segment*.cpp ;;
    codes) echo src/index/code*.cpp src/index/scan.cpp ;;
    graph) echo src/index ;;
    text_index) echo src/text ;;
    tokenizer) echo src/text src/base/utf8.cpp ;;
    field_index | filter) echo src/filter ;;
    fields) echo src/engine/segment_sections.h src/filter/stored_value.cpp src/filter/value.cpp src/filter/prepared.cpp ;;
    log) echo src/wal ;;
    *) echo src/engine ;;
  esac
}

if [ "$time" = coverage ]; then
  build fuzz-coverage
  llvm="$(dirname "${CXX:-clang++}")"
  mkdir -p build/fuzz-coverage/profiles
  echo "file, lines, lines that did not run, percent that ran"
  for target in $targets; do
    program="build/fuzz-coverage/tests/fuzz/fuzz_$target"
    profile="build/fuzz-coverage/profiles/$target"
    LLVM_PROFILE_FILE="$profile.raw" "$program" -runs=0 "build/fuzz/corpus/$target" "build/fuzz/seeds/$target" > "$profile.log" 2>&1
    "$llvm/llvm-profdata" merge -o "$profile.data" "$profile.raw"
    echo "== $target"
    # shellcheck disable=SC2046  # one argument for each path
    "$llvm/llvm-cov" report "$program" -instr-profile="$profile.data" $(module_of "$target") | awk '/\.(cpp|h) / || /^TOTAL/ {print $1, $8, $9, $10}' | column -t
  done
  exit 0
fi

case "$time" in
  '' | *[!0-9]*) echo "how many minutes? tools/fuzz.sh <minutes> [target pattern]"; exit 1 ;;
esac
build "${out#build/}"
VW_PLANT="" "$out/tests/fuzz/make_seeds" "$out/seeds" > /dev/null
failed=0
for target in $targets; do
  if run "$target"; then word=passed; else word=FAILED; failed=$((failed + 1)); fi
  runs="$(cat "$out/logs/$target"/fuzz-*.log | awk '/number_of_executed_units/ {sum += $2} END {print sum + 0}')"
  echo "$word  $target  $runs runs"
  [ "$word" = passed ] || grep -hE "ERROR|SUMMARY|was broken|Test unit written" "$out/logs/$target"/*.log | cut -c1-300 | sort -u | head -12
done
echo "$failed targets found something"
[ "$failed" -eq 0 ]
