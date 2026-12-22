#!/usr/bin/env bash
# Line coverage report for every src/*.cpp file: which source lines the checks
# that already ran on a --coverage build never executed.
#
#   CXXFLAGS="--coverage -O1 -g -Werror" ./build.sh
#   ...run the offline checks against build/r2w_pilot...
#   test/tools/coverage.sh [--bin build/r2w_pilot] [--out coverage] \
#                          [--summary <file.md>] \
#                          [--baseline test/coverage-baseline.txt] \
#                          [--update-baseline]
#
# Runs gcov on every object's .gcno, copies each annotated <name>.cpp.gcov into
# --out, and prints the totals plus the ranges of lines that never ran. A
# `#####` line is one the program never executed. A `=====` line is an
# exception-only line gcov cannot count, so it is reported apart, not as
# uncovered code.
#
# With --baseline (the default), the report fails when any file covers fewer
# lines than the committed baseline, when a source file has no baseline row,
# or when the number of never-run lines in a file grows above its baseline
# row. The last rule rejects a new untested line even when the file still
# covers every line it covered before, so new code must come with a check that
# runs it. A new line that a check runs still passes. Run with --update-baseline
# to rewrite the baseline after an intended change to coverage.
#
# The browser commands are expected to be uncovered by the offline checks, so
# the uncovered lines already in the baseline do not fail the run; a new one
# does. It exits 1 on a coverage regression, a new untested line or when there
# is no data at all (no line executed), which means the build left coverage off
# or the counters were never written. It exits 2 on a usage or setup error.
#
# With --summary, a markdown block is appended to that file (CI passes
# $GITHUB_STEP_SUMMARY), so the list is visible on the run page.
set -uo pipefail

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
pilot=$(cd "$script_dir/../.." && pwd)
bin=$pilot/build/r2w_pilot
out=$pilot/coverage
summary=
baseline=$pilot/test/coverage-baseline.txt
update_baseline=0

while [ $# -gt 0 ]; do
  case $1 in
    --bin) bin=$2; shift 2 ;;
    --out) out=$2; shift 2 ;;
    --summary) summary=$2; shift 2 ;;
    --baseline) baseline=$2; shift 2 ;;
    --update-baseline) update_baseline=1; shift ;;
    -h|--help) sed -n '2,29p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "coverage: unknown argument $1" >&2; exit 2 ;;
  esac
done

gcov=${GCOV:-gcov}
python=$(command -v python3 || command -v python || true)
[ -n "$python" ] || { echo "coverage: no python3 or python on PATH" >&2; exit 2; }
command -v "$gcov" >/dev/null 2>&1 || { echo "coverage: no $gcov on PATH" >&2; exit 2; }
[ -x "$bin" ] || { echo "coverage: no binary at $bin (run ./build.sh first)" >&2; exit 2; }
cd "$pilot"
# gcov runs from a temp dir, so the binary and its notes files must be absolute.
bin=$(cd "$(dirname "$bin")" && pwd)/$(basename "$bin")

# The source files come from the tree, so a new src/*.cpp cannot be skipped.
sources=()
for src in "$pilot"/src/*.cpp; do
  [ -f "$src" ] && sources+=("$(basename "$src")")
done
[ ${#sources[@]} -gt 0 ] || { echo "coverage: no src/*.cpp files found" >&2; exit 2; }

# Every object must have a notes file, or the build left coverage off for it.
for src in "${sources[@]}"; do
  gcno=$bin-${src%.cpp}.gcno
  [ -f "$gcno" ] || { echo "coverage: no $gcno; build with CXXFLAGS=--coverage" >&2; exit 2; }
done

tmp=$(mktemp -d "${TMPDIR:-/tmp}/r2w-coverage.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

# gcov resolves the source path recorded in the object (src/<name>.cpp) against
# its working directory, so give it a src link and run it from the temp dir.
# Then the temp dir holds only the .gcov files and the tree stays clean.
ln -s "$pilot/src" "$tmp/src"
mkdir -p "$out"
for src in "${sources[@]}"; do
  gcov_file=$tmp/${src}.gcov
  if ! (cd "$tmp" && "$gcov" -o "$(dirname "$bin")" "$bin-${src%.cpp}.gcno" \
        >"$tmp/gcov.out" 2>&1); then
    echo "coverage: gcov failed for $src" >&2
    sed -n '1,10p' "$tmp/gcov.out" >&2
    exit 2
  fi
  if [ ! -s "$gcov_file" ]; then
    echo "coverage: gcov wrote no ${src}.gcov" >&2
    sed -n '1,10p' "$tmp/gcov.out" >&2
    exit 2
  fi
  cp "$gcov_file" "$out/${src}.gcov"
done

# Parse the annotated source: count executable lines, executed lines and lines
# that never ran, and build ranges of the never-run line numbers.
parse_gcov() {
  "$python" - "$out/$1.gcov" <<'PY'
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

print("source: %s" % (source or sys.argv[1]))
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
}

total_executable=0
total_executed=0
total_never=0
total_exception=0
rows=""      # "<src> <executed> <executable>" per file
summary_body=""
status=0

for src in "${sources[@]}"; do
  report=$(parse_gcov "$src")
  stat() { printf '%s\n' "$report" | sed -n "s/^$1: //p" | head -1; }
  source=$(stat source)
  executable=$(stat executable)
  executed=$(stat executed)
  never_run=$(stat "never run")
  percent=$(stat percent)
  exception_only=$(stat exception-only)
  ranges=$(printf '%s\n' "$report" | sed -n '/^ranges-start$/,/^ranges-end$/p' | sed '1d;$d')

  total_executable=$((total_executable + executable))
  total_executed=$((total_executed + executed))
  total_never=$((total_never + never_run))
  total_exception=$((total_exception + exception_only))
  rows+="$src $executed $executable"$'\n'

  echo "coverage: $source, $executed/$executable lines executed ($percent%)"
  echo "coverage: $never_run line(s) never run, $exception_only exception-only line(s) not counted"
  echo "coverage: report written to $out/$src.gcov"
  if [ "$never_run" -gt 0 ]; then
    echo "coverage: lines never run:"
    printf '%s\n' "$ranges" | sed 's/^/  /'
  fi

  summary_body+="| \`$src\` | $executed/$executable | $percent% | $never_run | $exception_only |"$'\n'
  if [ -n "$summary" ]; then
    {
      echo "### Coverage of \`$source\` (offline checks)"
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
        echo
      fi
    } >> "$summary"
  fi
done

total_percent=$(awk -v c="$total_executed" -v e="$total_executable" \
  'BEGIN { if (e > 0) printf "%.2f", 100.0 * c / e; else print "0.00" }')
echo "coverage: total $total_executed/$total_executable lines executed ($total_percent%)"

if [ "$update_baseline" -eq 1 ]; then
  {
    echo "# Covered/executable source lines for every src/*.cpp file."
    echo "# Written by test/tools/coverage.sh --update-baseline. The check fails"
    echo "# when a file executes fewer lines than its row here, or when its never-run"
    echo "# line count (executable - executed) grows above its row."
    printf '%s' "$rows" | sort
  } > "$baseline"
  echo "coverage: baseline written to $baseline"
  status=0
fi

# Compare against the baseline: every source file must have a row, no file
# may execute fewer lines than its row allows, and no file may have more
# never-run lines than its row allows (a new untested line).
if [ -f "$baseline" ]; then
  while read -r src min_executed min_executable; do
    case $src in ""|\#*) continue ;; esac
    row=$(printf '%s' "$rows" | awk -v s="$src" '$1 == s { print $2, $3; exit }')
    if [ -z "$row" ]; then
      echo "coverage: baseline row for $src has no source file in the report" >&2
      status=1
      continue
    fi
    executed=${row% *}
    executable=${row#* }
    if [ "$executed" -lt "$min_executed" ]; then
      echo "coverage: regression in $src: $executed lines executed, baseline needs $min_executed" >&2
      status=1
    fi
    never_now=$((executable - executed))
    never_base=$((min_executable - min_executed))
    if [ "$never_now" -gt "$never_base" ]; then
      echo "coverage: new untested lines in $src: $never_now never-run lines, baseline allows $never_base (executed $executed/$executable, baseline $min_executed/$min_executable)" >&2
      status=1
    fi
  done < "$baseline"
  for src in "${sources[@]}"; do
    if ! grep -qE "^$src[[:space:]]" "$baseline"; then
      echo "coverage: $src has no baseline row in $baseline" >&2
      status=1
    fi
  done
else
  echo "coverage: no baseline at $baseline; run with --update-baseline to create it" >&2
  status=1
fi

if [ -n "$summary" ]; then
  {
    echo "## Coverage of src/*.cpp (offline checks)"
    echo
    echo "| File | Executed | Percent | Never run | Exception-only |"
    echo "| --- | --- | --- | --- | --- |"
    printf '%s' "$summary_body"
    echo "| **Total** | **$total_executed/$total_executable** | **$total_percent%** | **$total_never** | **$total_exception** |"
  } >> "$summary"
fi

if [ "$total_executable" -eq 0 ] || [ "$total_executed" -eq 0 ]; then
  echo "coverage: no executed line; the binary was not built with --coverage or no check ran" >&2
  exit 1
fi
exit "$status"
