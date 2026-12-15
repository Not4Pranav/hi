#!/usr/bin/env bash
# Line coverage report for src/main.cpp: which source lines the checks that
# already ran on a --coverage build never executed.
#
#   CXXFLAGS="--coverage -O1 -g -Werror" ./build.sh
#   ...run the offline checks against build/r2w_pilot...
#   test/tools/coverage.sh [--bin build/r2w_pilot] [--out coverage] \
#                          [--summary <file.md>]
#
# Runs gcov on the binary's main.gcno, copies the annotated main.cpp.gcov into
# --out, and prints the totals plus the ranges of lines that never ran. A
# `#####` line is one the program never executed. A `=====` line is an
# exception-only line gcov cannot count, so it is reported apart, not as
# uncovered code. The report is informational: it exits 0 even when lines are
# uncovered, because the browser commands are expected to be uncovered by the
# offline checks. It exits 1 when there is no data at all (no line executed),
# which means the build left coverage off or the counters were never written.
#
# With --summary, a markdown block is appended to that file (CI passes
# $GITHUB_STEP_SUMMARY), so the list is visible on the run page.
#
# Exit 0 on a report, 1 when gcov reported no executed line, 2 on a usage or
# setup error.
set -uo pipefail

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
pilot=$(cd "$script_dir/../.." && pwd)
bin=$pilot/build/r2w_pilot
out=$pilot/coverage
summary=

while [ $# -gt 0 ]; do
  case $1 in
    --bin) bin=$2; shift 2 ;;
    --out) out=$2; shift 2 ;;
    --summary) summary=$2; shift 2 ;;
    -h|--help) sed -n '2,22p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "coverage: unknown argument $1" >&2; exit 2 ;;
  esac
done

gcov=${GCOV:-gcov}
python=$(command -v python3 || command -v python || true)
[ -n "$python" ] || { echo "coverage: no python3 or python on PATH" >&2; exit 2; }
command -v "$gcov" >/dev/null 2>&1 || { echo "coverage: no $gcov on PATH" >&2; exit 2; }
[ -x "$bin" ] || { echo "coverage: no binary at $bin (run ./build.sh first)" >&2; exit 2; }
cd "$pilot"
# gcov runs from a temp dir, so the binary and its notes file must be absolute.
bin=$(cd "$(dirname "$bin")" && pwd)/$(basename "$bin")
gcno=$bin-main.gcno
[ -f "$gcno" ] || { echo "coverage: no $gcno; build with CXXFLAGS=--coverage" >&2; exit 2; }

tmp=$(mktemp -d "${TMPDIR:-/tmp}/r2w-coverage.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

# gcov resolves the source path recorded in the object (src/main.cpp) against
# its working directory, so give it a src link and run it from the temp dir.
# Then the temp dir holds only the .gcov files and the tree stays clean.
ln -s "$pilot/src" "$tmp/src"
if ! (cd "$tmp" && "$gcov" -o "$(dirname "$gcno")" "$gcno" >"$tmp/gcov.out" 2>&1); then
  echo "coverage: gcov failed" >&2
  sed -n '1,10p' "$tmp/gcov.out" >&2
  exit 2
fi
if [ ! -s "$tmp/main.cpp.gcov" ]; then
  echo "coverage: gcov wrote no main.cpp.gcov" >&2
  sed -n '1,10p' "$tmp/gcov.out" >&2
  exit 2
fi

mkdir -p "$out"
cp "$tmp/main.cpp.gcov" "$out/main.cpp.gcov"

# Parse the annotated source: count executable lines, executed lines and lines
# that never ran, and build ranges of the never-run line numbers.
report=$("$python" - "$out/main.cpp.gcov" <<'PY'
import sys

never = []
exception_only = 0
executable = 0
covered = 0
source = None
with open(sys.argv[1], "r", errors="replace") as f:
    for raw in f:
        parts = raw.rstrip("\n").split(":", 2)
        if len(parts) < 3:
            continue
        count, lineno, text = parts
        if lineno.strip() == "0" and text.startswith("Source:"):
            source = text[len("Source:"):]
            continue
        count = count.strip()
        try:
            n = int(lineno)
        except ValueError:
            continue
        if count.startswith("#####"):
            executable += 1
            never.append(n)
        elif count.startswith("====="):
            exception_only += 1
        elif count == "-":
            continue
        else:
            executable += 1
            covered += 1

# Group consecutive never-run lines into "a-b" ranges, single lines as "a".
ranges = []
for n in never:
    if ranges and n == ranges[-1][1] + 1:
        ranges[-1][1] = n
    else:
        ranges.append([n, n])
text = ", ".join("%d" % a if a == b else "%d-%d" % (a, b) for a, b in ranges)

# Wrap the range text at 96 characters so the summary stays readable.
wrapped, line = [], ""
for token in text.split(", "):
    if not token:
        continue
    add = token if not line else line + ", " + token
    if len(add) > 96 and line:
        wrapped.append(line + ",")
        line = token
    else:
        line = add
if line:
    wrapped.append(line)

print("source: %s" % (source or "src/main.cpp"))
print("executable: %d" % executable)
print("executed: %d" % covered)
print("never run: %d" % len(never))
print("percent: %.2f" % (100.0 * covered / executable if executable else 0.0))
print("exception-only: %d" % exception_only)
print("ranges-start")
for w in wrapped:
    print(w)
print("ranges-end")
PY
)

stat() { printf '%s\n' "$report" | sed -n "s/^$1: //p" | head -1; }
source=$(stat source)
executable=$(stat executable)
executed=$(stat executed)
never_run=$(stat "never run")
percent=$(stat percent)
exception_only=$(stat exception-only)
ranges=$(printf '%s\n' "$report" | sed -n '/^ranges-start$/,/^ranges-end$/p' | sed '1d;$d')

echo "coverage: $source, $executed/$executable lines executed ($percent%)"
echo "coverage: $never_run line(s) never run, $exception_only exception-only line(s) not counted"
echo "coverage: report written to $out/main.cpp.gcov"
if [ "$never_run" -gt 0 ]; then
  echo "coverage: lines never run:"
  printf '%s\n' "$ranges" | sed 's/^/  /'
fi

if [ -n "$summary" ]; then
  {
    echo "## Coverage of \`$source\` (offline checks)"
    echo
    echo "- Executed: $executed of $executable lines ($percent%)"
    echo "- Never run: $never_run lines"
    echo "- Exception-only lines not counted: $exception_only"
    echo
    if [ "$never_run" -gt 0 ]; then
      echo "Lines never run:"
      echo
      echo '```'
      printf '%s\n' "$ranges"
      echo '```'
    fi
  } >> "$summary"
fi

if [ "$executable" -eq 0 ] || [ "$executed" -eq 0 ]; then
  echo "coverage: no executed line; the binary was not built with --coverage or no check ran" >&2
  exit 1
fi
exit 0
