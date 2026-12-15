#!/usr/bin/env bash
# Malformed and fuzz input tests for json.cpp, fixture.cpp, replay traces and
# the WebSocket/CDP layer, run under AddressSanitizer and UndefinedBehaviorSanitizer.
#
#   test/tools/fuzz-inputs.sh [--bin build/r2w_pilot] \
#                             [--fixture test/fixture/tracks.bin] \
#                             [--trace test/trace/palmgrove-kart-dry-soft.json]
#
# The C++ harness is compiled with ASan and UBSan and links the real json,
# fixture, net, WebSocket and CDP sources. It feeds fixed malformed inputs and
# deterministic pseudo-random inputs to the JSON and fixture readers, and drives
# the WebSocket/CDP clients against a loopback server with malformed frames and
# CDP payloads. The replay and fixture commands run from the binary passed with
# --bin (CI passes the sanitizer build) over malformed and mutated replay traces
# and malformed fixture files. No Chrome, no game and no network are needed.
#
# Exit 0 on a full pass, 1 on any failed check, 2 on a usage or setup error.
set -uo pipefail

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
pilot=$(cd "$script_dir/../.." && pwd)
bin=$pilot/build/r2w_pilot
fixture=$pilot/test/fixture/tracks.bin
trace=$pilot/test/trace/palmgrove-kart-dry-soft.json

while [ $# -gt 0 ]; do
  case $1 in
    --bin) bin=$2; shift 2 ;;
    --fixture) fixture=$2; shift 2 ;;
    --trace) trace=$2; shift 2 ;;
    -h|--help) sed -n '2,18p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "fuzz-inputs: unknown argument $1" >&2; exit 2 ;;
  esac
done

die() {
  echo "fuzz-inputs: $1" >&2
  exit 2
}

python=$(command -v python3 || command -v python || true)
[ -n "$python" ] || die "no python3 or python on PATH"
cxx=${CXX:-g++}
command -v "$cxx" >/dev/null 2>&1 || die "no C++ compiler ($cxx) on PATH"
[ -x "$bin" ] || die "no binary at $bin (run ./build.sh first)"
[ -f "$fixture" ] || die "no fixture at $fixture"
[ -f "$trace" ] || die "no trace at $trace"
cd "$pilot" || die "cannot enter $pilot"

# Abort on the first sanitizer report and keep the source line in the output.
export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=1:abort_on_error=1:symbolize=1}
export UBSAN_OPTIONS=${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}

tmp=$(mktemp -d "${TMPDIR:-/tmp}/r2w-fuzz-inputs.XXXXXX") || die "cannot create a temp directory"
trap 'rm -rf "$tmp"' EXIT

echo "fuzz-inputs: compiling the module harness with ASan and UBSan"
if ! "$cxx" -std=c++17 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
    -Wall -Wextra -Werror -pthread -I"$pilot/src" \
    -o "$tmp/fuzz-inputs" \
    "$pilot/test/fuzz-inputs.cpp" "$pilot/src/json.cpp" "$pilot/src/fixture.cpp" \
    "$pilot/src/net.cpp" "$pilot/src/ws.cpp" "$pilot/src/cdp.cpp"; then
  die "the module harness did not compile"
fi

failed=0
echo "fuzz-inputs: module harness (json.cpp, fixture.cpp, WebSocket, CDP)"
if ! "$tmp/fuzz-inputs" "$fixture"; then failed=$((failed + 1)); fi

echo "fuzz-inputs: replay traces and fixture command (sanitizer binary)"
if ! "$python" - "$bin" "$fixture" "$trace" "$tmp/cli" <<'PY'
import copy
import json
import os
import random
import struct
import subprocess
import sys

bin_path, fixture_path, trace_path, out_dir = sys.argv[1:5]
os.makedirs(out_dir, exist_ok=True)
passed = 0
failed = 0


def fail(label, why):
    global failed
    failed += 1
    sys.stderr.write("FAIL %s: %s\n" % (label, why))


def ok(label):
    global passed
    passed += 1
    print("ok   %s" % label)


def run_json_command(label, args, expect_ok=None):
    global passed, failed
    try:
        r = subprocess.run([bin_path] + args, capture_output=True, timeout=30)
    except subprocess.TimeoutExpired:
        fail(label, "timed out")
        return
    if r.returncode < 0:
        fail(label, "killed by signal %d" % (-r.returncode))
        return
    out = r.stdout.decode("utf-8", "replace").strip()
    err = r.stderr.decode("utf-8", "replace").strip()
    try:
        doc = json.loads(out)
    except Exception as e:
        fail(label, "stdout is not one JSON document (%s): %s" % (e, out[:200] or err[:200]))
        return
    if not isinstance(doc, dict) or "ok" not in doc:
        fail(label, "JSON document has no ok field: %s" % out[:200])
        return
    if expect_ok is True:
        if r.returncode != 0 or doc.get("ok") is not True:
            fail(label, "expected exit 0 with ok true, got exit %d, ok=%r (%s)" %
                 (r.returncode, doc.get("ok"), err[:200]))
            return
    elif expect_ok is False:
        if r.returncode == 0 or doc.get("ok") is not False:
            fail(label, "expected non-zero exit with ok false, got exit %d, ok=%r" %
                 (r.returncode, doc.get("ok")))
            return
    else:
        # A mutated input may be accepted or rejected, but the exit code and
        # the document must agree.
        if (r.returncode == 0) != (doc.get("ok") is True):
            fail(label, "exit %d disagrees with ok=%r (%s)" %
                 (r.returncode, doc.get("ok"), err[:200]))
            return
    ok(label)


# A valid trace must still pass before the malformed cases run.
run_json_command("replay: valid trace", ["replay", "--trace", trace_path, "--json"], True)

valid_text = open(trace_path, "r", encoding="utf-8").read()
valid = json.loads(valid_text)

# Fixed malformed text inputs for the replay JSON reader and top-level checks.
text_cases = {
    "empty": "",
    "unclosed": "{",
    "truncated-valid": valid_text[:len(valid_text) // 2],
    "trailing-data": valid_text + " trailing",
    "bad-escape": '{"track":"x\\q"}',
    "not-an-object": "[]",
    "empty-object": "{}",
    "depth-bomb": "[" * 600 + "]" * 600,
}
for name, text in text_cases.items():
    path = os.path.join(out_dir, "trace-%s.json" % name)
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)
    run_json_command("replay: rejects %s" % name,
                     ["replay", "--trace", path, "--json"], False)


def write_trace(name, obj):
    path = os.path.join(out_dir, "trace-%s.json" % name)
    with open(path, "w", encoding="utf-8") as f:
        json.dump(obj, f, separators=(",", ":"), allow_nan=False)
    return path


def structural(name, change):
    d = copy.deepcopy(valid)
    change(d)
    path = write_trace(name, d)
    run_json_command("replay: rejects %s" % name,
                     ["replay", "--trace", path, "--json"], False)


structural("no-geometry", lambda d: d.pop("geometry"))
structural("geometry-array", lambda d: d.__setitem__("geometry", []))
structural("geometry-no-y", lambda d: d["geometry"].pop("y"))
structural("geometry-short-y", lambda d: d["geometry"].__setitem__("y", d["geometry"]["y"][:-1]))
structural("geometry-long-y", lambda d: d["geometry"].__setitem__("y", d["geometry"]["y"] + [0.0]))
structural("geometry-short-width",
           lambda d: d["geometry"].__setitem__("width", d["geometry"]["width"][:-1]))
structural("geometry-string-element",
           lambda d: d["geometry"]["x"].__setitem__(0, "bad"))
structural("geometry-out-of-range",
           lambda d: d["geometry"]["x"].__setitem__(0, 1e30))
structural("geometry-n-zero", lambda d: d.__setitem__("n", 0))
structural("geometry-n-negative", lambda d: d.__setitem__("n", -7))
structural("geometry-n-float", lambda d: d.__setitem__("n", 3.5))
structural("geometry-n-huge", lambda d: d.__setitem__("n", 1e30))
structural("geometry-ds-zero", lambda d: d.__setitem__("ds", 0))
structural("geometry-ds-negative", lambda d: d.__setitem__("ds", -1))
structural("geometry-length-zero", lambda d: d.__setitem__("length", 0))
structural("car-array", lambda d: d.__setitem__("car", []))
structural("car-empty", lambda d: d.__setitem__("car", {}))
structural("car-zero-top", lambda d: d["car"].__setitem__("topSpeed", 0))
structural("car-fade-one", lambda d: d["car"].__setitem__("accelFadeStart", 1))
structural("car-out-of-range", lambda d: d["car"].__setitem__("latGrip", 1e30))
structural("surface-empty", lambda d: d.__setitem__("surface", {}))
structural("surface-zero-grip", lambda d: d["surface"].__setitem__("grip", 0))
structural("surface-dirt-string", lambda d: d["surface"].__setitem__("dirt", "no"))
structural("wetness-negative", lambda d: d.__setitem__("wetness", -1))
structural("wetness-high", lambda d: d.__setitem__("wetness", 2))
structural("compound-empty", lambda d: d.__setitem__("compound", ""))
structural("compound-missing", lambda d: d.pop("compound"))
structural("grip-negative", lambda d: d.__setitem__("grip", -5))
structural("boost-string", lambda d: d.__setitem__("boost", "yes"))
structural("no-preset", lambda d: d.pop("preset"))
structural("preset-array", lambda d: d.__setitem__("preset", []))
structural("preset-empty", lambda d: d.__setitem__("preset", {}))
structural("preset-missing-field", lambda d: d["preset"].pop("util"))
structural("preset-bad-field", lambda d: d["preset"].__setitem__("reserve", "fast"))
structural("no-steps", lambda d: d.pop("steps"))
structural("steps-array", lambda d: d.__setitem__("steps", []))
structural("steps-empty", lambda d: d.__setitem__("steps", {"x": [], "y": []}))
structural("steps-mismatch",
           lambda d: d["steps"].__setitem__("y", d["steps"]["y"][:-1]))
structural("steps-string-element",
           lambda d: d["steps"]["x"].__setitem__(0, "bad"))

# Deterministic mutations of the committed trace. Some parse and fail the
# schema, some fail JSON, a few may still replay; none may crash or emit a
# result that disagrees with its exit code.
rng = random.Random(0x5237574B)
alphabet = list('{}[],:"\\0123456789abcdefnultr-+eE. \n\t\r')
for i in range(24):
    s = valid_text
    kind = i % 4
    if kind == 0:
        s = s[:rng.randrange(len(s))]
    elif kind == 1:
        pos = rng.randrange(len(s))
        s = s[:pos] + s[pos + 1:]
    elif kind == 2:
        pos = rng.randrange(len(s) + 1)
        s = s[:pos] + rng.choice(alphabet) + s[pos:]
    else:
        pos = rng.randrange(len(s))
        s = s[:pos] + rng.choice(alphabet) + s[pos + 1:]
    path = os.path.join(out_dir, "trace-mutated-%02d.json" % i)
    with open(path, "w", encoding="utf-8") as f:
        f.write(s)
    run_json_command("replay: fuzz mutated trace %02d" % i,
                     ["replay", "--trace", path, "--json"], None)

# The fixture command must reject malformed fixture files cleanly too.
magic = b"R2WTRK1\x00"
valid_bytes = open(fixture_path, "rb").read()
fixture_cases = {
    "empty": b"",
    "short": b"R2W",
    "bad-magic": b"BADMAGIC" + b"\x00" * 4,
    "negative-count": magic + struct.pack("<i", -1),
    "huge-count": magic + struct.pack("<i", 0x7FFFFFFF),
    "truncated-header": magic + struct.pack("<i", 1) + b"\x00" * 10,
    "truncated-prefix": valid_bytes[:1000],
    "truncated-last-byte": valid_bytes[:-1],
}
for name, data in fixture_cases.items():
    path = os.path.join(out_dir, "fixture-%s.bin" % name)
    with open(path, "wb") as f:
        f.write(data)
    run_json_command("fixture: rejects %s" % name,
                     ["fixture", "--fixture", path, "--json"], False)

print("fuzz-inputs cli: %d passed, %d failed" % (passed, failed))
raise SystemExit(0 if failed == 0 else 1)
PY
then
  failed=$((failed + 1))
fi

if [ "$failed" -eq 0 ]; then
  echo "fuzz-inputs: PASS"
  exit 0
fi
echo "fuzz-inputs: FAIL"
exit 1
