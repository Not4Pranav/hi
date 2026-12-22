#!/usr/bin/env bash
# Coverage gate self-checks: prove the coverage gate can fail.
#
# coverage.sh compares each src/*.cpp file with test/coverage-baseline.txt. This
# script copies the gate into a throwaway tree with fake gcov reports, so a new
# untested line is proven to fail without building the pilot or changing the
# real baseline. Cases:
#
#   a matching report                        must pass
#   a new untested line                      must fail (new untested lines)
#   a new covered line                       must pass
#   one new untested and one new covered line must fail
#   covering a line that was never run       must pass
#   a file that executes fewer lines         must fail (regression)
#   a new source file with no baseline row   must fail (no baseline row)
#   --update-baseline after an intended rise must pass with the new row
#
# Each failing case must exit 1 and print the reason, so a crash cannot count
# as a rejection. The gate script is copied unchanged from test/tools, so the
# real compare loop is what runs here.
#
#   test/tools/coverage-drift.sh
#
# No build is needed and no real gcov data is used. Exit 0 on a full pass,
# 1 on any failure, 2 on a usage or setup error.
set -uo pipefail

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
gate=$script_dir/coverage.sh

while [ $# -gt 0 ]; do
  case $1 in
    -h|--help) echo "usage: test/tools/coverage-drift.sh"; exit 0 ;;
    *) echo "coverage-drift: unknown argument $1" >&2; exit 2 ;;
  esac
done

python=$(command -v python3 || command -v python || true)
[ -n "$python" ] || { echo "coverage-drift: no python3 or python on PATH" >&2; exit 2; }
[ -f "$gate" ] || { echo "coverage-drift: no coverage.sh at $gate" >&2; exit 2; }

tmp=$(mktemp -d "${TMPDIR:-/tmp}/r2w-coverage-drift.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

pilot=$tmp/pilot
mkdir -p "$pilot/src" "$pilot/build" "$pilot/test/tools" "$pilot/test"
cp "$gate" "$pilot/test/tools/coverage.sh"
chmod +x "$pilot/test/tools/coverage.sh"

# Two tiny source files; only their names matter to the fake gcov.
printf 'int a;\n' > "$pilot/src/a.cpp"
printf 'int b;\n' > "$pilot/src/b.cpp"
: > "$pilot/build/r2w_pilot"
chmod +x "$pilot/build/r2w_pilot"
: > "$pilot/build/r2w_pilot-a.gcno"
: > "$pilot/build/r2w_pilot-b.gcno"

# Fake gcov: reads "<src> <covered> <never>" rows from FAKE_GCOV_PLAN and writes
# an annotated .gcov for the source named by the .gcno argument. coverage.sh
# runs gcov with the temp dir as its working directory, so the output lands
# where the gate expects it.
cat > "$tmp/fake-gcov" <<'SH'
#!/usr/bin/env bash
last=
for arg in "$@"; do last=$arg; done
base=$(basename "$last")
base=${base#*-}
src=${base%.gcno}.cpp
covered=0
never=0
if [ -f "${FAKE_GCOV_PLAN:-}" ]; then
  row=$(awk -v s="$src" '$1 == s { print $2, $3; exit }' "$FAKE_GCOV_PLAN")
  set -- $row
  covered=${1:-0}
  never=${2:-0}
fi
{
  printf '        -:    0:Source:src/%s\n' "$src"
  i=1
  c=0
  while [ "$c" -lt "$covered" ]; do
    printf '%9d:%5d:covered\n' 1 "$i"
    i=$((i + 1))
    c=$((c + 1))
  done
  u=0
  while [ "$u" -lt "$never" ]; do
    printf '%9s:%5d:never\n' '#####' "$i"
    i=$((i + 1))
    u=$((u + 1))
  done
} > "$src.gcov"
exit 0
SH
chmod +x "$tmp/fake-gcov"

baseline=$pilot/test/coverage-baseline.txt
plan=$tmp/plan.txt
out=$tmp/out

failed=0
fail() { echo "FAIL $1: $2" >&2; failed=$((failed + 1)); }
ok() { echo "ok   $1"; }

# write_baseline <rows>: rewrite the throwaway baseline with the given rows.
write_baseline() {
  {
    echo "# throwaway coverage baseline"
    printf '%s\n' "$1"
  } > "$baseline"
}

# run_gate <plan-rows> [extra args...]: set the report, run the gate and leave
# its combined output in $tmp/gate.out. Returns the gate's exit code.
run_gate() {
  local rows=$1
  shift
  printf '%s\n' "$rows" > "$plan"
  FAKE_GCOV_PLAN="$plan" GCOV="$tmp/fake-gcov" \
    bash "$pilot/test/tools/coverage.sh" --bin "$pilot/build/r2w_pilot" \
    --out "$out" "$@" > "$tmp/gate.out" 2>&1
}

has_text() { grep -Fq -- "$1" "$tmp/gate.out"; }

# expect <name> <want-rc> <reason-text> <plan-rows> [gate args...]
expect() {
  local name=$1 want=$2 text=$3 rows=$4
  shift 4
  run_gate "$rows" "$@"
  local rc=$?
  local bad=
  if [ "$rc" -ne "$want" ]; then bad="exited $rc; expected $want"; fi
  if [ -n "$text" ] && ! has_text "$text"; then
    bad="${bad:+$bad; }did not print \"$text\""
  fi
  if [ -n "$bad" ]; then
    fail "$name" "$bad"
    [ -f "$tmp/gate.out" ] && tail -8 "$tmp/gate.out" >&2
    return 1
  fi
  ok "$name"
}

# Baseline: a.cpp executes 10 of 12 lines (2 never run), b.cpp 5 of 6 (1 never).
write_baseline "a.cpp 10 12
b.cpp 5 6"

expect "matching report passes" 0 "" "a.cpp 10 2
b.cpp 5 1"

expect "a new untested line fails" 1 "new untested lines in a.cpp" "a.cpp 10 3
b.cpp 5 1"

expect "a new covered line passes" 0 "" "a.cpp 11 2
b.cpp 5 1"

expect "one new untested and one new covered line fails" 1 "new untested lines in a.cpp" "a.cpp 11 3
b.cpp 5 1"

expect "covering an old untested line passes" 0 "" "a.cpp 11 1
b.cpp 5 1"

expect "fewer executed lines fails" 1 "regression in a.cpp" "a.cpp 9 2
b.cpp 5 1"

# A new source file must fail even when every line of it ran, because it has
# no baseline row yet.
printf 'int c;\n' > "$pilot/src/c.cpp"
: > "$pilot/build/r2w_pilot-c.gcno"
expect "a new source file with no baseline row fails" 1 "c.cpp has no baseline row" "a.cpp 10 2
b.cpp 5 1
c.cpp 3 0"

# An intended rise in untested lines must pass after the baseline is rewritten.
expect "new untested line fails before a baseline update" 1 "new untested lines in a.cpp" "a.cpp 10 4
b.cpp 5 1
c.cpp 3 0"
run_gate "a.cpp 10 4
b.cpp 5 1
c.cpp 3 0" --update-baseline
if [ $? -ne 0 ]; then
  fail "--update-baseline exits 0" "exited $?"
  tail -8 "$tmp/gate.out" >&2
else
  ok "--update-baseline exits 0"
fi
expect "same report passes with the updated baseline" 0 "" "a.cpp 10 4
b.cpp 5 1
c.cpp 3 0"

if [ "$failed" -gt 0 ]; then
  echo "coverage-drift: $failed case(s) failed" >&2
  exit 1
fi
echo "coverage-drift: all cases passed"
