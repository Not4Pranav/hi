#!/usr/bin/env bash
# Offline JSON contract check: every offline command that accepts --json must
# exit 0, write exactly one machine-readable JSON object to stdout (diagnostics
# go to stderr), and that object must carry "ok": true. Run after any change to
# the command reporting or to JsonSink:
#
#   test/tools/json-contract.sh [--bin build/r2w_pilot]
#
# A command that fails the command, or reports a problem in its document, must
# not pass the contract.
# Exit 0 on a full pass, 1 on any failure, 2 on a usage or setup error.
set -uo pipefail

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
pilot=$(cd "$script_dir/../.." && pwd)
bin=$pilot/build/r2w_pilot
fixture=$pilot/test/fixture/tracks.bin
laps=$pilot/test/fixture/perfect-laps.json
trace=$pilot/test/trace/palmgrove-kart-dry-soft.json

while [ $# -gt 0 ]; do
  case $1 in
    --bin) bin=$2; shift 2 ;;
    -h|--help) sed -n '2,11p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "json-contract: unknown argument $1" >&2; exit 2 ;;
  esac
done

# Python only parses the captured stdout; Git Bash on Windows ships `python`
# but not always `python3`.
python=$(command -v python3 || command -v python || true)
[ -n "$python" ] || { echo "json-contract: no python3 or python on PATH" >&2; exit 2; }

[ -x "$bin" ] || { echo "json-contract: no binary at $bin (run ./build.sh first)" >&2; exit 2; }
cd "$pilot"
[ -f "$fixture" ] || { echo "json-contract: no fixture at $fixture" >&2; exit 2; }

tmp=$(mktemp -d "${TMPDIR:-/tmp}/r2w-json-contract.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
printf '{bad\n' > "$tmp/badlaps.json"

passed=0
failed=0
fail() { echo "FAIL $1: $2" >&2; failed=$((failed + 1)); }
ok() { echo "ok   $1"; passed=$((passed + 1)); }

# Run one command, capture stdout/stderr, and require: exit 0, stdout is exactly
# one parseable JSON object, and that object has "ok": true.
check() {
  local name=$1; shift
  local out=$tmp/$name.out err=$tmp/$name.err rc
  rc=0
  "$@" >"$out" 2>"$err" || rc=$?
  if [ "$rc" -ne 0 ]; then
    fail "$name" "exit code $rc, expected 0 (stderr: $(head -1 "$err"))"
    echo "----- stdout -----" >&2; cat "$out" >&2
    return
  fi
  if [ ! -s "$out" ]; then
    fail "$name" "stdout is empty (rc=$rc, stderr: $(head -1 "$err"))"
    return
  fi
  if ! "$python" - "$out" <<'PY'
import json, sys
data = open(sys.argv[1], "rb").read()
# exactly one JSON document: json.loads rejects trailing garbage
obj = json.loads(data)
# re-serialise to confirm it is a single value with no trailing data
json.dumps(obj)
# ensure there is no second document after whitespace
rest = data.decode("utf-8", "replace").strip()
# json.loads already consumed the whole (possibly padded) input? verify by
# re-parsing with parse_constant guard via raw_decode length check
dec = json.JSONDecoder()
val, idx = dec.raw_decode(rest)
if idx != len(rest):
    raise SystemExit("trailing data after JSON document")
# the contract document is an object that reports its own success
if not isinstance(obj, dict):
    raise SystemExit("top-level JSON value is not an object")
if obj.get("ok") is not True:
    raise SystemExit("ok is %r, expected true" % (obj.get("ok"),))
PY
  then
    fail "$name" "stdout is not one JSON object with ok: true (rc=$rc)"
    echo "----- stdout -----" >&2; cat "$out" >&2
    echo "----- stderr -----" >&2; cat "$err" >&2
    return
  fi
  ok "$name"
}

# Run one command that must fail on bad input: non-zero exit, stdout is exactly
# one JSON object, and that object reports "ok": false. A command that exits 0,
# prints no JSON, or claims success fails this check.
check_fail() {
  local name=$1; shift
  local out=$tmp/$name.out err=$tmp/$name.err rc
  rc=0
  "$@" >"$out" 2>"$err" || rc=$?
  if [ "$rc" -eq 0 ]; then
    fail "$name" "exit code 0, expected non-zero (stderr: $(head -1 "$err"))"
    echo "----- stdout -----" >&2; cat "$out" >&2
    return
  fi
  if [ ! -s "$out" ]; then
    fail "$name" "stdout is empty on failure (rc=$rc, stderr: $(head -1 "$err"))"
    return
  fi
  if ! "$python" - "$out" <<'PY'
import json, sys
data = open(sys.argv[1], "rb").read()
rest = data.decode("utf-8", "replace").strip()
dec = json.JSONDecoder()
val, idx = dec.raw_decode(rest)
if idx != len(rest):
    raise SystemExit("trailing data after JSON document")
if not isinstance(val, dict):
    raise SystemExit("top-level JSON value is not an object")
if val.get("ok") is not False:
    raise SystemExit("ok is %r, expected false" % (val.get("ok"),))
PY
  then
    fail "$name" "failure is not one JSON object with ok: false (rc=$rc)"
    echo "----- stdout -----" >&2; cat "$out" >&2
    echo "----- stderr -----" >&2; cat "$err" >&2
    return
  fi
  ok "$name"
}

# Offline commands (no browser, no game session).
check selftest "$bin" selftest --json
check fixture "$bin" fixture --json
check presets "$bin" presets --json
check verify "$bin" verify --fixture "$fixture" --laps "$laps" --json
check survey "$bin" survey --fixture "$fixture" --out "$tmp/survey.txt" --diff --json
check drive-plan "$bin" drive --plan --track palmgrove-kart --json
check replay "$bin" replay --trace "$trace" --json

# Input errors: a bad command line or a missing input must still produce one
# JSON document with ok: false rather than a usage dump or a crash.
check_fail selftest-bad-flag "$bin" selftest --bogus --json
check_fail fixture-missing "$bin" fixture --fixture /no/such/tracks.bin --json
check_fail fixture-bad-manifest "$bin" fixture --manifest /no/such/manifest.json --json
check_fail presets-missing "$bin" presets --fixture /no/such/tracks.bin --json
check_fail verify-missing-fixture "$bin" verify --fixture /no/such/tracks.bin --laps "$laps" --json
check_fail verify-missing-laps "$bin" verify --fixture "$fixture" --laps /no/such/laps.json --json
check_fail verify-bad-laps "$bin" verify --fixture "$fixture" --laps "$tmp/badlaps.json" --json
check_fail survey-missing "$bin" survey --fixture /no/such/tracks.bin --out "$tmp/survey.txt" --diff --json
check_fail drive-plan-missing-track "$bin" drive --plan --track no-such-circuit --json
check_fail drive-plan-no-track "$bin" drive --plan --json
check_fail drive-plan-missing-fixture "$bin" drive --plan --track palmgrove-kart --fixture /no/such/tracks.bin --json
check_fail replay-missing "$bin" replay --trace /no/such/trace.json --json
check_fail unknown-command "$bin" frobnicate --json

# The fixture document must also match the pinned manifest: 58 tracks, the
# fixture digest and no manifest problems. check() already requires ok: true and
# exit 0, so a tampered fixture or manifest fails here as well as at the pin.
if [ -s "$tmp/fixture.out" ]; then
  why=$("$python" - "$tmp/fixture.out" <<'PY' 2>&1
import json, sys
obj = json.load(open(sys.argv[1], encoding="utf-8"))
want = {"tracks": 58, "digest": "c9fd976fac883c45", "manifestChecked": True, "ok": True}
bad = [f"{k}={obj.get(k)!r}, want {v!r}" for k, v in want.items() if obj.get(k) != v]
if bad:
    raise SystemExit(", ".join(bad))
PY
) || true
  if [ -n "$why" ]; then
    fail "fixture numbers" "${why}"
  else
    ok "fixture reports 58 tracks, ok: true and digest c9fd976fac883c45"
  fi
fi

echo "json-contract: $passed passed, $failed failed" >&2
[ "$failed" -eq 0 ]
