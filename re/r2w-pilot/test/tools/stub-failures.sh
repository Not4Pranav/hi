#!/usr/bin/env bash
# Browser failure-path and trace round-trip tests on the stub session. It runs
# map and drive against broken sessions in test/stub/failures.html and requires
# a clean non-zero failure (never a crash, sanitizer report or a JSON result
# that disagrees with the exit code). It then records a trace with
# `drive --trace` on test/stub/index.html and replays it with `replay`, so the
# recording the drive writes is proven to be accepted and re-solved offline.
#
#   test/tools/stub-failures.sh [--bin build/r2w_pilot] [--chrome <path>] \
#                               [--port 8124]
#
# Chrome comes from --chrome, then $R2W_CHROME, then the PATH, then the
# .browsers/ download chrome-env.sh leaves behind. The stub is served on
# 127.0.0.1 only and stopped on exit. Exit 0 on a full pass, 1 on a check
# failure, 2 on a usage or setup error.
set -euo pipefail

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
pilot=$(cd "$script_dir/../.." && pwd)
bin=$pilot/build/r2w_pilot
chrome=${R2W_CHROME:-}
port=8124

while [ $# -gt 0 ]; do
  case $1 in
    --bin) bin=$2; shift 2 ;;
    --chrome) chrome=$2; shift 2 ;;
    --port) port=$2; shift 2 ;;
    -h|--help) sed -n '2,16p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "stub-failures: unknown argument $1" >&2; exit 2 ;;
  esac
done

die() {
  echo "stub-failures: $1" >&2
  exit 2
}
fail() {
  echo "stub-failures: FAIL: $1" >&2
  exit 1
}

[ -x "$bin" ] || die "no binary at $bin (run ./build.sh first)"
command -v curl >/dev/null 2>&1 || die "curl is needed to wait for the stub server"
python=$(command -v python3 || command -v python || true)
[ -n "$python" ] || die "no python3 or python on PATH"
cd "$pilot"

if [ -z "$chrome" ]; then
  for name in google-chrome google-chrome-stable chromium chromium-browser; do
    if path=$(command -v "$name" 2>/dev/null); then
      chrome=$path
      break
    fi
  done
fi
if [ -z "$chrome" ]; then
  chrome=$(ls -d .browsers/chrome/*/chrome-linux64/chrome 2>/dev/null | sort -V | tail -1 || true)
fi
[ -n "$chrome" ] || die "no Chrome found: pass --chrome or set R2W_CHROME"
[ -x "$chrome" ] || die "Chrome is not executable: $chrome"

# Abort on the first sanitizer report and keep the source line in the output.
export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=1:abort_on_error=1:symbolize=1}
export UBSAN_OPTIONS=${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}

tmp=$(mktemp -d "${TMPDIR:-/tmp}/r2w-stub-failures.XXXXXX")
server_pid=""
cleanup() {
  if [ -n "$server_pid" ]; then kill "$server_pid" 2>/dev/null || true; fi
  rm -rf "$tmp"
}
trap cleanup EXIT

"$python" -m http.server "$port" --bind 127.0.0.1 --directory test/stub \
  >"$tmp/server.log" 2>&1 &
server_pid=$!
base="http://127.0.0.1:$port"
ready=0
for _ in $(seq 1 50); do
  if curl -fsS -o /dev/null "$base/" 2>/dev/null; then
    ready=1
    break
  fi
  sleep 0.1
done
[ "$ready" -eq 1 ] || die "the stub server did not answer on $base"

chrome_args=(--no-sandbox --chrome "$chrome")
passed=0
failed=0
ok() { echo "ok   $1"; passed=$((passed + 1)); }
bad() { echo "FAIL $1: $2" >&2; failed=$((failed + 1)); }

# Report a clean failure: non-zero exit, not killed by a signal, no sanitizer
# report, and the expected diagnostic somewhere in its output.
check_clean_failure() {
  local name=$1 rc=$2 expect=$3 out=$4 err=$5
  if [ "$rc" -eq 0 ]; then bad "$name" "exit code 0, expected non-zero"; return 1; fi
  if [ "$rc" -gt 128 ]; then bad "$name" "killed by signal $((rc - 128))"; return 1; fi
  if grep -Eq 'AddressSanitizer|UndefinedBehaviorSanitizer|LeakSanitizer|runtime error:|SUMMARY:' "$out" "$err"; then
    bad "$name" "sanitizer report"; return 1
  fi
  if ! grep -Fq -- "$expect" "$out" "$err"; then
    bad "$name" "output does not contain '$expect'"; return 1
  fi
  return 0
}

# map prints its error on stdout or stderr and has no JSON document.
fail_map() {
  local name=$1 expect=$2 url=$3; shift 3
  local rc=0
  "$bin" map --url "$url" --out "$tmp/$name.json" --wait 1000 \
    "${chrome_args[@]}" "$@" >"$tmp/$name.out" 2>"$tmp/$name.err" || rc=$?
  if check_clean_failure "$name" "$rc" "$expect" "$tmp/$name.out" "$tmp/$name.err"; then
    ok "$name"
  fi
}

# drive with --json must emit one JSON object with ok false whose error names
# the failure, so the document agrees with the exit code.
fail_drive_json() {
  local name=$1 expect=$2 url=$3; shift 3
  local rc=0
  "$bin" drive --url "$url" --wait 1000 --seconds 0.5 --laps 0 --weather "" --tyre "" --json \
    "${chrome_args[@]}" "$@" >"$tmp/$name.out" 2>"$tmp/$name.err" || rc=$?
  if ! check_clean_failure "$name" "$rc" "$expect" "$tmp/$name.out" "$tmp/$name.err"; then
    return
  fi
  if ! "$python" - "$tmp/$name.out" "$expect" <<'PY'
import json, sys

raw = open(sys.argv[1], "r", encoding="utf-8", errors="replace").read().strip()
dec = json.JSONDecoder()
doc, idx = dec.raw_decode(raw)
if idx != len(raw):
    raise SystemExit("trailing data after JSON document")
if not isinstance(doc, dict) or doc.get("ok") is not False:
    raise SystemExit("expected one JSON object with ok false, got %r" % (raw[:200],))
if sys.argv[2] not in str(doc.get("error", "")):
    raise SystemExit("JSON error %r does not contain %r" % (doc.get("error"), sys.argv[2]))
PY
  then
    bad "$name" "stdout is not a clean ok:false document with the expected error"
    return
  fi
  ok "$name"
}

echo "stub-failures: map and drive reject broken sessions cleanly"
fail_map "map: no session" "the practice session never appeared" \
  "$base/failures.html?case=no-session"
fail_drive_json "drive: no session" "no live session" \
  "$base/failures.html?case=no-session"
fail_map "map: incomplete geometry" "live geometry is incomplete" \
  "$base/failures.html?case=no-geometry"
fail_drive_json "drive: incomplete geometry" "live geometry is incomplete" \
  "$base/failures.html?case=no-geometry"
fail_drive_json "drive: no live car" "no live car/tyre snapshot" \
  "$base/failures.html?case=no-car"
fail_map "map: no live car (fixture compare)" "no live car/tyre snapshot" \
  "$base/failures.html?case=no-car" --fixture test/fixture/tracks.bin
fail_drive_json "drive: no resolved car spec" "no resolved car spec" \
  "$base/failures.html?case=no-spec"

echo "stub-failures: record a trace with drive --trace and replay it"
rc=0
"$bin" drive --url "$base/index.html" --seconds 2 --laps 0 --weather "" --tyre "" \
  --out "$tmp/drive.json" --trace "$tmp/trace.json" --json \
  "${chrome_args[@]}" >"$tmp/roundtrip-drive.out" 2>"$tmp/roundtrip-drive.err" || rc=$?
roundtrip_ok=1
if [ "$rc" -ne 0 ]; then
  bad "roundtrip: drive --trace" "exit code $rc (stderr: $(head -1 "$tmp/roundtrip-drive.err"))"
  roundtrip_ok=0
elif grep -Eq 'AddressSanitizer|UndefinedBehaviorSanitizer|LeakSanitizer|runtime error:|SUMMARY:' \
    "$tmp/roundtrip-drive.out" "$tmp/roundtrip-drive.err"; then
  bad "roundtrip: drive --trace" "sanitizer report"
  roundtrip_ok=0
elif [ ! -s "$tmp/trace.json" ]; then
  bad "roundtrip: drive --trace" "no trace file was written"
  roundtrip_ok=0
else
  rc=0
  "$bin" replay --trace "$tmp/trace.json" --presets presets/presets.txt --json \
    >"$tmp/roundtrip-replay.out" 2>"$tmp/roundtrip-replay.err" || rc=$?
  if [ "$rc" -ne 0 ]; then
    bad "roundtrip: replay" "exit code $rc ($(head -1 "$tmp/roundtrip-replay.err"))"
    roundtrip_ok=0
  elif grep -Eq 'AddressSanitizer|UndefinedBehaviorSanitizer|LeakSanitizer|runtime error:|SUMMARY:' \
      "$tmp/roundtrip-replay.out" "$tmp/roundtrip-replay.err"; then
    bad "roundtrip: replay" "sanitizer report"
    roundtrip_ok=0
  fi
fi
if [ "$roundtrip_ok" -eq 1 ]; then
  if "$python" - "$tmp/roundtrip-drive.out" "$tmp/trace.json" "$tmp/roundtrip-replay.out" <<'PY'
import json, sys

def one_doc(path):
    raw = open(path, "r", encoding="utf-8", errors="replace").read().strip()
    dec = json.JSONDecoder()
    doc, idx = dec.raw_decode(raw)
    if idx != len(raw):
        raise SystemExit("%s has trailing data after JSON document" % path)
    return doc

drive = one_doc(sys.argv[1])
trace = json.load(open(sys.argv[2], "r", encoding="utf-8"))
replay = one_doc(sys.argv[3])

if not isinstance(drive, dict) or drive.get("ok") is not True:
    raise SystemExit("drive did not report ok true")
if drive.get("track") != "stub-circuit":
    raise SystemExit("drive track is %r, not stub-circuit" % (drive.get("track"),))
if not isinstance(drive.get("steps"), int) or drive["steps"] <= 0:
    raise SystemExit("drive took no steps: %r" % (drive.get("steps"),))

if trace.get("version") != 1 or trace.get("track") != "stub-circuit":
    raise SystemExit("trace header is wrong: version=%r track=%r" %
                     (trace.get("version"), trace.get("track")))
n = trace.get("n")
geom = trace.get("geometry", {})
for field in ("x", "y", "width", "kappa"):
    arr = geom.get(field)
    if not isinstance(arr, list) or len(arr) != n:
        raise SystemExit("trace geometry %s has %r entries, want %r" %
                         (field, len(arr) if isinstance(arr, list) else None, n))
steps = trace.get("steps", {})
step_lens = {}
for field in ("x", "y", "v", "steer", "on"):
    arr = steps.get(field)
    if not isinstance(arr, list):
        raise SystemExit("trace steps has no %s array" % field)
    step_lens[field] = len(arr)
if len(set(step_lens.values())) != 1 or next(iter(step_lens.values())) <= 0:
    raise SystemExit("trace step arrays are empty or mismatched: %r" % (step_lens,))
step_count = step_lens["x"]
plan = trace.get("plan", {})
trace_fly = plan.get("fly")
if not isinstance(trace_fly, (int, float)) or trace_fly <= 0:
    raise SystemExit("trace plan has no positive flying lap: %r" % (trace_fly,))

if not isinstance(replay, dict) or replay.get("ok") is not True:
    raise SystemExit("replay did not report ok true: %r" % (replay.get("error"),))
if replay.get("track") != "stub-circuit":
    raise SystemExit("replay track is %r, not stub-circuit" % (replay.get("track"),))
if replay.get("steps") != step_count:
    raise SystemExit("replay saw %r steps, trace has %r" % (replay.get("steps"), step_count))
if replay.get("safe") is not True or replay.get("off_steps") != 0:
    raise SystemExit("replay says the recorded stub path is not safe: safe=%r off_steps=%r" %
                     (replay.get("safe"), replay.get("off_steps")))
recorded = replay.get("recorded_fly")
resolved = replay.get("resolved_fly")
if not isinstance(recorded, (int, float)) or abs(recorded - trace_fly) > 1e-3:
    raise SystemExit("replay recorded_fly %r differs from trace plan fly %r" % (recorded, trace_fly))
if not isinstance(resolved, (int, float)) or abs(resolved - recorded) > 1e-3:
    raise SystemExit("replay resolved_fly %r is not deterministic vs recorded %r" % (resolved, recorded))
PY
  then
    ok "roundtrip: drive --trace then replay (recorded and re-solved lap agree)"
  else
    bad "roundtrip: trace and replay documents" "round-trip check failed"
  fi
fi

if [ "$failed" -ne 0 ]; then
  echo "stub-failures: FAIL ($passed passed, $failed failed)" >&2
  exit 1
fi
echo "stub-failures: PASS ($passed checks; failure paths and trace/replay round trip)"
exit 0
