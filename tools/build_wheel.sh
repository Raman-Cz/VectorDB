#!/bin/sh
# Builds the Python wheel with the release library in it, installs it in a new environment outside of
# the repository, and runs the quick start there.
#   PYTHON=/path/to/python tools/build_wheel.sh      the wheel goes to build/wheel/dist
# This Python needs the packages build and setuptools (77 or later). The script installs nothing else
# and uses no network. To get such a Python:
#   python3 -m venv /tmp/wheel-env && /tmp/wheel-env/bin/pip install build "setuptools>=77"
set -eu
cd "$(dirname "$0")/.."
PATH="$PWD/.tools/bin:$PATH"
python="${PYTHON:-python3}"
work="$PWD/build/wheel"
"$python" -c 'import build, setuptools; assert int(setuptools.__version__.split(".")[0]) >= 77' 2> /dev/null || {
  echo "$python needs the packages build and setuptools>=77. See the start of this script"
  exit 1
}

# The oldest macOS that can load the library. std::to_chars for numbers with a point needs 13.3, and a
# wheel can only name a version without a second number.
macos=14.0
case "$(uname -s)-$(uname -m)" in
  Darwin-arm64) library=libvecwell.dylib; platform=macosx_14_0_arm64 ;;
  *) echo "there is no wheel for $(uname -s) on $(uname -m) yet"; exit 1 ;;
esac

rm -rf "$work"
mkdir -p "$work/source"
cmake --preset release -B "$work/library" -DBUILD_TESTING=OFF -DCMAKE_OSX_DEPLOYMENT_TARGET="$macos" > "$work/configure.log" 2>&1 ||
  { tail -30 "$work/configure.log"; exit 1; }
cmake --build "$work/library" --target vecwell_c -j "${JOBS:-4}" > "$work/build.log" 2>&1 ||
  { grep -E "error|FAILED" "$work/build.log" | head -40; exit 1; }

# A copy, so that the library never lands between the sources.
cp -R python/pyproject.toml python/setup.py python/vecwell "$work/source/"
rm -rf "$work/source/vecwell/__pycache__"
strip -x -o "$work/source/vecwell/$library" "$work/library/$library"
# The library contains the JSON parser and the word tables of Unicode, and their licences ask for a
# copy. The folders stay the same, so that the links in NOTICES.md are right.
licences="LICENSE extern/NOTICES.md extern/json/LICENSE extern/unicode/LICENSE"
for file in $licences; do
  mkdir -p "$work/source/$(dirname "$file")"
  cp "$file" "$work/source/$file"
done

# What must never reach a user: planted bugs, and a library for a newer system than the wheel says.
if strings "$work/source/vecwell/$library" | grep -q VW_PLANT; then
  echo "the library has the planted bugs in it"
  exit 1
fi
otool -l "$work/source/vecwell/$library" | grep -q "minos $macos" || { echo "the library does not run on macOS $macos"; exit 1; }

export VECWELL_WHEEL_PLATFORM="$platform"
"$python" -m build --wheel --no-isolation --outdir "$work/dist" "$work/source" > "$work/wheel.log" 2>&1 ||
  { tail -30 "$work/wheel.log"; exit 1; }

for file in $licences; do
  unzip -l "$work"/dist/*.whl | grep -q "dist-info/licenses/$file\$" || { echo "the wheel lacks $file"; exit 1; }
done

try="$(mktemp -d)"
trap 'rm -rf "$try"' EXIT
"$python" -m venv "$try/environment"
"$try/environment/bin/pip" install --quiet --no-index --disable-pip-version-check "$work"/dist/*.whl
cp python/examples/quickstart.py "$try/"
unset PYTHONPATH VECWELL_LIBRARY
(cd "$try" && environment/bin/python -W ignore quickstart.py > quickstart.log) || { echo "the quick start fails with the wheel"; exit 1; }
ls -l "$work"/dist/*.whl
