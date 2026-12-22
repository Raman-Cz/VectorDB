#!/bin/sh
# Builds one preset and runs its tests: tools/build.sh debug [test name pattern]
# Presets: debug (memory checker), tsan (race detector), fast, release.
#
# On macOS 27 the memory checker of Apple's clang hangs at the start, and its race detector stops
# with "Interceptors are not working". The clang from Homebrew works, so checked builds use it.
set -eu
cd "$(dirname "$0")/.."
preset="${1:-debug}"
pattern="${2:-.}"
PATH="$PWD/.tools/bin:$PATH"
if [ "$(uname)" = "Darwin" ] && [ -z "${CXX:-}" ] && { [ "$preset" = debug ] || [ "$preset" = tsan ]; }; then
  CXX=/opt/homebrew/opt/llvm/bin/clang++
  export CXX
fi
mkdir -p build
if ! cmake --preset "$preset" > "build/$preset-configure.log" 2>&1; then
  tail -30 "build/$preset-configure.log"
  exit 1
fi
if ! cmake --build "build/$preset" -j "${JOBS:-4}" > "build/$preset-build.log" 2>&1; then
  grep -E "error|FAILED" "build/$preset-build.log" | head -40
  exit 1
fi
ctest --test-dir "build/$preset" -R "$pattern" --output-on-failure -j "${JOBS:-4}" | tail -60
