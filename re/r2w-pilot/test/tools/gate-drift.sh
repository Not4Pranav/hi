#!/usr/bin/env bash
# Gate self-check: prove the `verify` gate fails on drift, not only that a
# matching reference passes. It first runs verify against the committed
# reference (must exit 0 and print "gate: PASS"), then copies the reference,
# moves one circuit's flying lap time by 50 ms, and runs verify again. That run
# must exit non-zero and print "gate: FAIL", so a gate that stopped being
# checked against anything cannot pass this script.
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
    -h|--help) sed -n '2,12p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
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

# One changed lap: 50 times the 1 ms worst-case gate, so no rounding noise can
# explain the failure.
drift=$("$python" - "$laps" "$tmp/drifted.json" <<'PY'
import json, sys
src, dst = sys.argv[1], sys.argv[2]
with open(src, encoding="utf-8") as f:
    data = json.load(f)
track = data["tracks"][0]
old = track["time"]
track["time"] = old + 0.05
with open(dst, "w", encoding="utf-8") as f:
    json.dump(data, f, indent=1)
print(f'{track["id"]} {old:.6f} {track["time"]:.6f}')
PY
) || { echo "gate-drift: cannot build the changed reference" >&2; exit 2; }
drift=${drift//$'\r'/}  # Windows Python may print CRLF

# Control run: the unchanged reference must pass, or a non-zero exit below
# would prove nothing about the gate.
if "$bin" verify --fixture "$fixture" --laps "$laps" >"$tmp/matched.out" 2>&1; then
  if has_line "$tmp/matched.out" 'gate: PASS'; then
    ok "unchanged reference exits 0 and prints gate: PASS"
  else
    fail "unchanged reference" "exited 0 without printing 'gate: PASS'"
  fi
else
  fail "unchanged reference" "exited non-zero, so the drift run below proves nothing"
fi

# Drift run: exactly one lap time changed, so the gate must reject it.
rc=0
"$bin" verify --fixture "$fixture" --laps "$tmp/drifted.json" >"$tmp/drifted.out" 2>&1 || rc=$?
if [ "$rc" -ne 0 ]; then
  ok "changed lap time ($drift) exits non-zero (rc=$rc)"
else
  fail "changed lap time" "exited 0; the gate did not catch the drift"
fi
if has_line "$tmp/drifted.out" 'gate: FAIL'; then
  ok "changed lap time prints gate: FAIL"
else
  fail "changed lap time" "did not print 'gate: FAIL'"
  tail -5 "$tmp/drifted.out" >&2
fi

[ "$failed" -eq 0 ]
