#!/usr/bin/env bash
# Browser-path smoke test: launch Chrome, attach over CDP, map the synthetic
# practice session in test/stub/index.html and drive it for a few seconds. This
# is the offline proof that the live half of the pilot works -- agent injection,
# the session dump, the solver on live geometry, the controller install and the
# status loop -- with no game and no network.
#
#   test/tools/stub-smoke.sh [--bin build/r2w_pilot] [--chrome <path>] \
#                            [--port 8123]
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
port=8123

while [ $# -gt 0 ]; do
  case $1 in
    --bin) bin=$2; shift 2 ;;
    --chrome) chrome=$2; shift 2 ;;
    --port) port=$2; shift 2 ;;
    -h|--help) sed -n '2,16p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "stub-smoke: unknown argument $1" >&2; exit 2 ;;
  esac
done

die() {
  echo "stub-smoke: $1" >&2
  exit 2
}
fail() {
  echo "stub-smoke: $1" >&2
  exit 1
}

[ -x "$bin" ] || die "no binary at $bin (run ./build.sh first)"
command -v curl >/dev/null 2>&1 || die "curl is needed to wait for the stub server"
python=$(command -v python3 || command -v python || true)
[ -n "$python" ] || die "no python3 or python on PATH (needed to read the JSON document)"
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

tmp=$(mktemp -d "${TMPDIR:-/tmp}/r2w-stub-smoke.XXXXXX")
server_pid=""
cleanup() {
  if [ -n "$server_pid" ]; then kill "$server_pid" 2>/dev/null || true; fi
  rm -rf "$tmp"
}
trap cleanup EXIT

# The stub is a static page, so the stock http.server is enough.
"$python" -m http.server "$port" --bind 127.0.0.1 --directory test/stub \
  >"$tmp/server.log" 2>&1 &
server_pid=$!
url="http://127.0.0.1:$port/"
ready=0
for _ in $(seq 1 50); do
  if curl -fsS -o /dev/null "$url" 2>/dev/null; then
    ready=1
    break
  fi
  sleep 0.1
done
[ "$ready" -eq 1 ] || die "the stub server did not answer on $url"

chrome_args=(--no-sandbox --chrome "$chrome")

echo "stub-smoke: cdp-selftest"
"$bin" cdp-selftest "${chrome_args[@]}" >"$tmp/cdp.log" 2>&1 ||
  { cat "$tmp/cdp.log" >&2; fail "cdp-selftest exited nonzero"; }
grep -q 'cdp-selftest: PASS' "$tmp/cdp.log" || { cat "$tmp/cdp.log" >&2; fail "cdp-selftest did not pass"; }

echo "stub-smoke: map"
"$bin" map --url "$url" --out "$tmp/map.json" "${chrome_args[@]}" >"$tmp/map.log" 2>&1 ||
  { cat "$tmp/map.log" >&2; fail "map exited nonzero"; }
grep -Eq 'live track: stub-circuit +nodes [1-9][0-9]*' "$tmp/map.log" ||
  { cat "$tmp/map.log" >&2; fail "map did not map the stub circuit"; }
"$python" - "$tmp/map.json" <<'PY' || fail "map output is not the stub session"
import json, sys

with open(sys.argv[1], "r") as f:
    dump = json.load(f)
if "stub-circuit" not in json.dumps(dump):
    raise SystemExit("dump does not name stub-circuit")
PY

echo "stub-smoke: drive"
"$bin" drive --url "$url" --seconds 3 --weather "" --tyre "" \
  --out "$tmp/drive.json" --json "${chrome_args[@]}" \
  >"$tmp/drive.doc" 2>"$tmp/drive.err" ||
  { cat "$tmp/drive.err" >&2; fail "drive exited nonzero"; }
"$python" - "$tmp/drive.doc" <<'PY' || fail "drive did not run the stub session"
import json, sys

try:
    with open(sys.argv[1], "r") as f:
        d = json.load(f)
except Exception as e:
    raise SystemExit("stdout is not one JSON document: %s" % e)
if not d.get("ok"):
    raise SystemExit("ok is false: %r" % d.get("error"))
if d.get("track") != "stub-circuit":
    raise SystemExit("drove %r, not stub-circuit" % d.get("track"))
if not isinstance(d.get("steps"), int) or d["steps"] <= 0:
    raise SystemExit("controller took no steps: %r" % d.get("steps"))
if not d.get("stop"):
    raise SystemExit("no stop reason")
PY

echo "stub-smoke: PASS (cdp-selftest, map and a 3 s drive on the stub session)"
exit 0
