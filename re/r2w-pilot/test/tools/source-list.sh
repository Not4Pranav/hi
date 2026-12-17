#!/usr/bin/env bash
# Source-list guard: CMakeLists.txt and build.sh must compile the same files.
#
# A source file added to one list and missed in the other can still link, so
# one build silently drops it while the run stays green. This reads the
# src/*.cpp files from the add_executable(r2w_pilot ...) block in
# CMakeLists.txt and from the g++ command in build.sh, and fails on any
# difference in either direction.
#
#   test/tools/source-list.sh [--cmake CMakeLists.txt] [--build build.sh]
#
# The check then proves it can fail: a throwaway pair with one file added to
# one side must be rejected and the file named, and a matching pair must pass,
# so a check that rejects everything fails here too.
#
# Exit 0 on a match, 1 on a difference, 2 on a usage or setup error.
set -uo pipefail

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
pilot=$(cd "$script_dir/../.." && pwd)
cmake=$pilot/CMakeLists.txt
build=$pilot/build.sh

while [ $# -gt 0 ]; do
  case $1 in
    --cmake) cmake=$2; shift 2 ;;
    --build) build=$2; shift 2 ;;
    -h|--help) sed -n '2,17p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "source-list: unknown argument $1" >&2; exit 2 ;;
  esac
done

python=$(command -v python3 || command -v python || true)
[ -n "$python" ] || { echo "source-list: no python3 or python on PATH" >&2; exit 2; }

# compare <cmake> <build>: exit 0 when both list the same src/*.cpp files.
# A difference names each file and the side that is missing it.
compare() {
  "$python" - "$1" "$2" <<'PY'
import re
import sys

cmake_path, build_path = sys.argv[1], sys.argv[2]


def die(why):
    sys.stderr.write("source-list: " + why + "\n")
    raise SystemExit(2)


def read(path):
    try:
        with open(path, "r") as f:
            return f.read()
    except OSError as e:
        die("cannot read %s (%s)" % (path, e))


def cmake_sources(path):
    text = read(path)
    m = re.search(r"add_executable\s*\(\s*r2w_pilot\b(.*?)\)", text, re.S)
    if not m:
        die("no add_executable(r2w_pilot ...) block in %s" % path)
    return [t for t in m.group(1).split()
            if t.startswith("src/") and t.endswith(".cpp")]


def build_sources(path):
    # Join backslash-newline continuations first, so the whole compile command
    # is one line even when it wraps. The compiler is "$cxx" (g++ by default).
    text = re.sub(r"\\\s*\n", " ", read(path))
    m = re.search(r"(?:^|\n)\s*(?:\"\$cxx\"|\$\{?cxx\}?|g\+\+)[^\n]*src/[^\n]*", text)
    if not m:
        die("no compile command in %s" % path)
    return [t for t in m.group(0).split()
            if t.startswith("src/") and t.endswith(".cpp")]


cmake = cmake_sources(cmake_path)
shell = build_sources(build_path)
if not cmake:
    die("no src/*.cpp files in the add_executable block of %s" % cmake_path)
if not shell:
    die("no src/*.cpp files in the g++ command of %s" % build_path)

missing = sorted(set(cmake) - set(shell))
extra = sorted(set(shell) - set(cmake))
if missing or extra:
    for name in missing:
        sys.stderr.write(
            "FAIL source list: %s is in CMakeLists.txt but not build.sh\n" % name)
    for name in extra:
        sys.stderr.write(
            "FAIL source list: %s is in build.sh but not CMakeLists.txt\n" % name)
    raise SystemExit(1)

print("cmake: %d" % len(cmake))
print("build.sh: %d" % len(shell))
PY
}

failed=0
fail() {
  echo "FAIL $1: $2" >&2
  failed=$((failed + 1))
  if [ -n "${GITHUB_ACTIONS:-}" ]; then echo "::error title=source-list $1::$2"; fi
}
ok() { echo "ok   $1"; }

# The real pair.
rc=0
counts=$(compare "$cmake" "$build") || rc=$?
if [ "$rc" -eq 0 ]; then
  ok "CMakeLists.txt and build.sh list the same sources"
  printf '     %s\n' "$(printf '%s' "$counts" | tr '\n' ' ')"
else
  fail "source list" "the two lists differ; see the file names above"
fi

# Self-check on throwaway pairs, so the pass above is known to be able to fail.
tmp=$(mktemp -d "${TMPDIR:-/tmp}/r2w-source-list.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

write_pair() {
  local dir=$1 cmake_files=$2 build_files=$3 f
  mkdir -p "$dir"
  {
    echo "add_executable(r2w_pilot"
    for f in $cmake_files; do echo "  $f"; done
    echo ")"
  } > "$dir/CMakeLists.txt"
  {
    echo "g++ -std=c++17 -O2 -o build/r2w_pilot \\"
    echo "  $build_files"
  } > "$dir/build.sh"
}

# check_case <label> <want-rc> <dir> [<text>]
check_case() {
  local label=$1 want=$2 dir=$3 text=${4:-} rc=0 out
  out=$(compare "$dir/CMakeLists.txt" "$dir/build.sh" 2>&1) || rc=$?
  if [ "$rc" -ne "$want" ]; then
    fail "$label" "exited $rc; expected $want"
  elif [ -n "$text" ] && ! printf '%s\n' "$out" | grep -Fq "$text"; then
    fail "$label" "did not print \"$text\""
  else
    ok "$label"
  fi
}

write_pair "$tmp/match" "src/main.cpp src/line.cpp" "src/main.cpp src/line.cpp"
check_case "self-check: a matching pair passes" 0 "$tmp/match"

write_pair "$tmp/cmake-only" "src/main.cpp src/line.cpp" "src/main.cpp"
check_case "self-check: a file only in CMakeLists.txt is rejected" 1 "$tmp/cmake-only" \
  "src/line.cpp is in CMakeLists.txt but not build.sh"

write_pair "$tmp/build-only" "src/main.cpp" "src/main.cpp src/line.cpp"
check_case "self-check: a file only in build.sh is rejected" 1 "$tmp/build-only" \
  "src/line.cpp is in build.sh but not CMakeLists.txt"

[ "$failed" -eq 0 ]
