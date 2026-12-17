#!/usr/bin/env bash
# Browser-path test for `drive --save-triple` on the stub session. The stub
# never completes a timed lap (no physics is simulated), so a save can never
# succeed there; this proves the failing path is safe: a non-zero exit, one
# JSON document with ok false, the saveTriple block reporting nothing written,
# and the store file left byte for byte as it was, with no backup created.
#
#   test/tools/stub-save-triple.sh [--bin build/r2w_pilot] [--chrome <path>] \
#                                  [--port 8125]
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
port=8125

while [ $# -gt 0 ]; do
  case $1 in
    --bin) bin=$2; shift 2 ;;
    --chrome) chrome=$2; shift 2 ;;
    --port) port=$2; shift 2 ;;
    -h|--help) sed -n '2,18p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "stub-save-triple: unknown argument $1" >&2; exit 2 ;;
  esac
done

die() {
  echo "stub-save-triple: $1" >&2
  exit 2
}
fail() {
  echo "stub-save-triple: FAIL: $1" >&2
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

export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=1:abort_on_error=1:symbolize=1}
export UBSAN_OPTIONS=${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}

tmp=$(mktemp -d "${TMPDIR:-/tmp}/r2w-stub-save-triple.XXXXXX")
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

# A store with a track row for the stub circuit, so the save gets past the
# "no track row" refusal and reaches the lap check instead.
store=$tmp/store.txt
printf '# stub store\ntrack stub-circuit\n' > "$store"
before=$tmp/store-before.txt
cp "$store" "$before"

echo "stub-save-triple: drive --save-triple on the stub"
rc=0
"$bin" drive --url "$base/index.html" --seconds 3 --laps 0 --weather "" --tyre "" \
  --presets "$store" --save-triple --out "$tmp/drive.json" --json \
  "${chrome_args[@]}" >"$tmp/drive.out" 2>"$tmp/drive.err" || rc=$?

if [ "$rc" -eq 0 ]; then
  fail "drive --save-triple exited 0, expected non-zero (no clean lap on the stub)"
fi
if [ "$rc" -gt 128 ]; then
  fail "drive --save-triple killed by signal $((rc - 128))"
fi
if grep -Eq 'AddressSanitizer|UndefinedBehaviorSanitizer|LeakSanitizer|runtime error:|SUMMARY:' \
    "$tmp/drive.out" "$tmp/drive.err"; then
  fail "drive --save-triple produced a sanitizer report"
fi

if ! "$python" - "$tmp/drive.out" "$store" "$before" <<'PY'
import json, sys

raw = open(sys.argv[1], "r", encoding="utf-8", errors="replace").read().strip()
dec = json.JSONDecoder()
doc, idx = dec.raw_decode(raw)
if idx != len(raw):
    raise SystemExit("trailing data after JSON document")
if not isinstance(doc, dict) or doc.get("ok") is not False:
    raise SystemExit("expected ok false, got %r" % (doc.get("ok"),))
st = doc.get("saveTriple")
if not isinstance(st, dict):
    raise SystemExit("saveTriple block is missing or not an object")
if st.get("saved") is not False:
    raise SystemExit("saveTriple.saved is %r, expected false" % (st.get("saved"),))
err = str(st.get("error", ""))
if "lap" not in err.lower() and "clean lap" not in err.lower() and "failed before" not in err.lower():
    raise SystemExit("saveTriple.error does not describe the missing lap: %r" % (err,))
# store must be byte-identical and no backup created
import filecmp, os
if open(sys.argv[2], "rb").read() != open(sys.argv[3], "rb").read():
    raise SystemExit("store file changed after a failed save")
if os.path.exists(sys.argv[2] + ".bak"):
    raise SystemExit("a .bak was created for a save that did not write")
PY
then
  fail "drive --save-triple JSON or store safety check failed"
fi

echo "stub-save-triple: PASS (clean failure, store untouched, no backup)"
exit 0