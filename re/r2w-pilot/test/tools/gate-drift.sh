#!/usr/bin/env bash
# Gate self-check: prove the `verify` gate fails on drift, not only that a
# matching reference passes. It runs verify five times:
#
#   1. the committed reference, which must exit 0 and print "gate: PASS";
#   2. a copy with one flying lap time moved by 50 ms, which must exit non-zero
#      and print "gate: FAIL" -- the worst-case gate;
#   3. a copy with every flying lap time moved by 0.5 ms, which must exit
#      non-zero, print "gate: FAIL", and report a median over the median gate
#      with a worst case still under the max gate, so this run trips the median
#      gate and nothing else;
#   4. a copy with one circuit removed, which must exit non-zero, print
#      "gate: FAIL", and name the missing circuit as an error;
#   5. a copy with one circuit that the fixture does not have, which must exit
#      non-zero, print "gate: FAIL", and name it as not in the fixture.
#
#   test/tools/gate-drift.sh [--bin build/r2w_pilot] [--laps <file>]
#
# Exit 0 on a full pass, 1 on any failure, 2 on a usage or setup error.
set -uo pipefail

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
pilot=$(cd "$script_dir/../.." && pwd)
bin=$pilot/build/r2w_pilot
fixture=$pilot/test/fixture/tracks.bin
laps=$pilot/test/fixture/perfect-laps.json

while [ $# -gt 0 ]; do
  case $1 in
    --bin) bin=$2; shift 2 ;;
    --laps) laps=$2; shift 2 ;;
    -h|--help) sed -n '2,20p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "gate-drift: unknown argument $1" >&2; exit 2 ;;
  esac
done

# Python only edits and checks the reference JSON; Git Bash on Windows ships
# `python` but not always `python3`.
python=$(command -v python3 || command -v python || true)
[ -n "$python" ] || { echo "gate-drift: no python3 or python on PATH" >&2; exit 2; }
[ -x "$bin" ] || { echo "gate-drift: no binary at $bin (run ./build.sh first)" >&2; exit 2; }
[ -f "$fixture" ] || { echo "gate-drift: no fixture at $fixture" >&2; exit 2; }
[ -f "$laps" ] || { echo "gate-drift: no reference at $laps" >&2; exit 2; }
cd "$pilot"

tmp=$(mktemp -d "${TMPDIR:-/tmp}/r2w-gate-drift.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

failed=0
fail() { echo "FAIL $1: $2" >&2; failed=$((failed + 1)); }
ok() { echo "ok   $1"; }
# Match a whole line with the CR stripped: the MSVC exe writes CRLF to a
# redirected file, and `grep -x` would then see a trailing carriage return.
has_line() { tr -d '\r' < "$1" | grep -qx "$2"; }
has_text() { tr -d '\r' < "$1" | grep -q "$2"; }

# Changed references. The first moves one lap by 50 ms: 50 times the 1 ms max
# gate, so no rounding noise can explain the failure. The second moves every
# lap by 0.5 ms: over the 0.1 ms median gate, under the 1 ms max gate, so only
# the median gate can reject it. The third drops one circuit, so the reference
# no longer covers the fixture. The fourth adds a circuit the fixture does not
# have, so the reference covers more than the fixture.
changes=$("$python" - "$laps" "$tmp/one-lap.json" "$tmp/median.json" "$tmp/missing.json" \
  "$tmp/extra.json" <<'PY'
import json, sys
src, one_lap, median, missing, extra = sys.argv[1:6]
with open(src, encoding="utf-8") as f:
    data = json.load(f)
rows = [dict(t) for t in data["tracks"]]
ids = {t["id"] for t in rows}
track = rows[0]
old = track["time"]

def dump(path, tracks):
    with open(path, "w", encoding="utf-8") as f:
        json.dump({**data, "tracks": tracks}, f, indent=1)

one = [dict(t) for t in rows]
one[0]["time"] = old + 0.05
dump(one_lap, one)

dump(median, [{**t, "time": t["time"] + 0.0005} for t in rows])

dropped = rows[1]["id"]
dump(missing, rows[2:])

ghost = "gate-drift-extra"
while ghost in ids:
    ghost += "-x"
dump(extra, rows + [{**rows[0], "id": ghost}])

print(f'one {track["id"]} {old:.6f} {old + 0.05:.6f}')
print(f'median {len(rows)}')
print(f'missing {dropped}')
print(f'extra {ghost}')
PY
) || { echo "gate-drift: cannot build the changed references" >&2; exit 2; }
changes=${changes//$'\\r'/}  # Windows Python may print CRLF
one_desc=$(printf '%s\n' "$changes" | sed -n 's/^one //p')
median_laps=$(printf '%s\n' "$changes" | sed -n 's/^median //p')
missing_id=$(printf '%s\n' "$changes" | sed -n 's/^missing //p')
extra_id=$(printf '%s\n' "$changes" | sed -n 's/^extra //p')

# Control run: the unchanged reference must pass, or a non-zero exit below
# would prove nothing about the gate.
if "$bin" verify --fixture "$fixture" --laps "$laps" >"$tmp/matched.out" 2>&1; then
  if has_line "$tmp/matched.out" 'gate: PASS'; then
    ok "unchanged reference exits 0 and prints gate: PASS"
  else
    fail "unchanged reference" "exited 0 without printing 'gate: PASS'"
  fi
else
  fail "unchanged reference" "exited non-zero, so the drift runs below prove nothing"
fi

# Max-gate drift: exactly one lap time changed.
rc=0
"$bin" verify --fixture "$fixture" --laps "$tmp/one-lap.json" >"$tmp/one-lap.out" 2>&1 || rc=$?
if [ "$rc" -ne 0 ]; then
  ok "one lap moved by 50 ms ($one_desc) exits non-zero (rc=$rc)"
else
  fail "one lap moved by 50 ms" "exited 0; the max gate did not catch the drift"
fi
if has_line "$tmp/one-lap.out" 'gate: FAIL'; then
  ok "one lap moved by 50 ms prints gate: FAIL"
else
  fail "one lap moved by 50 ms" "did not print 'gate: FAIL'"
  tail -5 "$tmp/one-lap.out" >&2
fi

# Median-gate drift: every lap time moved by 0.5 ms. The report must show the
# median over its gate and the worst case still under the max gate, or this run
# would not prove that the median gate rejects drift on its own.
rc=0
"$bin" verify --fixture "$fixture" --laps "$tmp/median.json" --out "$tmp/median-report.json" \
  >"$tmp/median.out" 2>&1 || rc=$?
if [ "$rc" -ne 0 ]; then
  ok "all $median_laps laps moved by 0.5 ms exits non-zero (rc=$rc)"
else
  fail "all laps moved by 0.5 ms" "exited 0; the median gate did not catch the drift"
fi
if has_line "$tmp/median.out" 'gate: FAIL'; then
  ok "all laps moved by 0.5 ms prints gate: FAIL"
else
  fail "all laps moved by 0.5 ms" "did not print 'gate: FAIL'"
  tail -5 "$tmp/median.out" >&2
fi
if result=$("$python" - "$tmp/median-report.json" <<'PY'
import json, sys
with open(sys.argv[1], encoding="utf-8") as f:
    d = json.load(f)
med = d["median_fly"]
mx = d["max_fly"]
print(f'median {1000 * med:.3f} ms, max {1000 * mx:.3f} ms')
if d.get("gate") != "FAIL":
    raise SystemExit("report gate is not FAIL")
if med < 0.0001:
    raise SystemExit("median is not over its 0.1 ms gate")
if mx >= 0.001:
    raise SystemExit("max is over its 1 ms gate, so this is not a median-only failure")
PY
); then
  result=${result//$'\\r'/}
  ok "median gate rejects the drift on its own ($result)"
else
  fail "median gate" "$result"
fi

# Missing circuit: the reference no longer covers the fixture, so verify must
# fail and say which circuit it could not compare.
rc=0
"$bin" verify --fixture "$fixture" --laps "$tmp/missing.json" >"$tmp/missing.out" 2>&1 || rc=$?
if [ "$rc" -ne 0 ]; then
  ok "circuit $missing_id removed exits non-zero (rc=$rc)"
else
  fail "circuit removed" "exited 0; verify accepted a reference with a circuit missing"
fi
if has_line "$tmp/missing.out" 'gate: FAIL'; then
  ok "circuit $missing_id removed prints gate: FAIL"
else
  fail "circuit removed" "did not print 'gate: FAIL'"
  tail -5 "$tmp/missing.out" >&2
fi
if has_text "$tmp/missing.out" "^$missing_id .*ERROR: track missing from perfect-laps.json"; then
  ok "circuit $missing_id removed is reported as a missing track"
else
  fail "circuit removed" "did not report '$missing_id' as a missing track"
  tail -5 "$tmp/missing.out" >&2
fi

# Extra circuit: the reference names a circuit the fixture does not have, so
# verify must fail and say that the circuit is not in the fixture.
rc=0
"$bin" verify --fixture "$fixture" --laps "$tmp/extra.json" >"$tmp/extra.out" 2>&1 || rc=$?
if [ "$rc" -ne 0 ]; then
  ok "extra circuit $extra_id exits non-zero (rc=$rc)"
else
  fail "extra circuit" "exited 0; verify accepted a circuit the fixture does not have"
fi
if has_line "$tmp/extra.out" 'gate: FAIL'; then
  ok "extra circuit $extra_id prints gate: FAIL"
else
  fail "extra circuit" "did not print 'gate: FAIL'"
  tail -5 "$tmp/extra.out" >&2
fi
if has_text "$tmp/extra.out" "reference circuit $extra_id is not in the fixture"; then
  ok "extra circuit $extra_id is reported as not in the fixture"
else
  fail "extra circuit" "did not report '$extra_id' as not in the fixture"
  tail -5 "$tmp/extra.out" >&2
fi

[ "$failed" -eq 0 ]
