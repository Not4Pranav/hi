#!/usr/bin/env bash
# Malformed and fuzz input tests for json.cpp, fixture.cpp, the line/lap
# solver, replay traces, the preset store, the fixture manifest and the
# WebSocket/CDP layer, run under AddressSanitizer and UndefinedBehaviorSanitizer.
#
#   test/tools/fuzz-inputs.sh [--bin build/r2w_pilot] \
#                             [--fixture test/fixture/tracks.bin] \
#                             [--trace test/trace/palmgrove-kart-dry-soft.json] \
#                             [--cli-only]
#
# The C++ harness is compiled with ASan and UBSan and links the real json,
# fixture, line, lap, net, WebSocket and CDP sources. It feeds fixed malformed
# inputs and deterministic pseudo-random inputs to the JSON and fixture readers,
# fuzzes the solver with degenerate geometry and non-finite values, and drives
# the WebSocket/CDP clients against a loopback server with malformed frames and
# CDP payloads. The replay, fixture, manifest and presets commands run from the
# binary passed with --bin (CI passes the sanitizer build) over malformed and
# mutated replay traces, fixture files, fixture manifests and preset stores.
# With --cli-only the script skips the compiler and the module harness and runs
# only those CLI cases. The Windows job uses --cli-only to run them against the
# MSVC exe that ships. No Chrome, no game and no network are needed.
#
# Exit 0 on a full pass, 1 on any failed check, 2 on a usage or setup error.
set -uo pipefail

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
pilot=$(cd "$script_dir/../.." && pwd)
bin=$pilot/build/r2w_pilot
fixture=$pilot/test/fixture/tracks.bin
trace=$pilot/test/trace/palmgrove-kart-dry-soft.json
cli_only=0

while [ $# -gt 0 ]; do
  case $1 in
    --bin) bin=$2; shift 2 ;;
    --fixture) fixture=$2; shift 2 ;;
    --trace) trace=$2; shift 2 ;;
    --cli-only) cli_only=1; shift ;;
    -h|--help) sed -n '2,23p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "fuzz-inputs: unknown argument $1" >&2; exit 2 ;;
  esac
done

die() {
  echo "fuzz-inputs: $1" >&2
  exit 2
}

to_native() {
  local out
  if command -v cygpath >/dev/null 2>&1 && out=$(cygpath -w "$1" 2>/dev/null); then
    printf '%s\n' "$out"
  else
    printf '%s\n' "$1"
  fi
}

python=$(command -v python3 || command -v python || true)
[ -n "$python" ] || die "no python3 or python on PATH"
if [ "$cli_only" -eq 0 ]; then
  cxx=${CXX:-g++}
  command -v "$cxx" >/dev/null 2>&1 || die "no C++ compiler ($cxx) on PATH"
fi
[ -x "$bin" ] || die "no binary at $bin (run ./build.sh first)"
[ -f "$fixture" ] || die "no fixture at $fixture"
[ -f "$trace" ] || die "no trace at $trace"
cd "$pilot" || die "cannot enter $pilot"

# Abort on the first sanitizer report and keep the source line in the output.
export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=1:abort_on_error=1:symbolize=1}
export UBSAN_OPTIONS=${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}

tmp=$(mktemp -d "${TMPDIR:-/tmp}/r2w-fuzz-inputs.XXXXXX") || die "cannot create a temp directory"
trap 'rm -rf "$tmp"' EXIT

failed=0
if [ "$cli_only" -eq 0 ]; then
  echo "fuzz-inputs: compiling the module harness with ASan and UBSan"
  if ! "$cxx" -std=c++17 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
      -Wall -Wextra -Werror -pthread -I"$pilot/src" \
      -o "$tmp/fuzz-inputs" \
      "$pilot/test/fuzz-inputs.cpp" "$pilot/src/json.cpp" "$pilot/src/fixture.cpp" \
      "$pilot/src/line.cpp" "$pilot/src/lap.cpp" "$pilot/src/net.cpp" \
      "$pilot/src/ws.cpp" "$pilot/src/cdp.cpp"; then
    die "the module harness did not compile"
  fi
  echo "fuzz-inputs: module harness (json.cpp, fixture.cpp, line.cpp, lap.cpp, WebSocket, CDP)"
  if ! "$tmp/fuzz-inputs" "$fixture"; then failed=$((failed + 1)); fi
else
  echo "fuzz-inputs: module harness skipped (--cli-only)"
fi

if [ "$cli_only" -eq 0 ]; then
  echo "fuzz-inputs: replay traces, fixture, manifest and presets commands (sanitizer binary)"
else
  echo "fuzz-inputs: replay traces, fixture, manifest and presets commands (binary under test)"
fi
if ! "$python" - "$(to_native "$bin")" "$(to_native "$fixture")" "$(to_native "$trace")" \
    "$(to_native "$tmp/cli")" "$(to_native "$pilot/presets/presets.txt")" \
    "$(to_native "$pilot/test/fixture/manifest.json")" <<'PY'
import copy
import json
import os
import random
import struct
import subprocess
import sys

bin_path, fixture_path, trace_path, out_dir, presets_path, manifest_path = sys.argv[1:7]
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


# The committed stores, manifest and a valid trace must pass before the
# malformed cases run.
run_json_command("replay: valid trace", ["replay", "--trace", trace_path, "--json"], True)
run_json_command("presets: committed store",
                 ["presets", "--presets", presets_path, "--fixture", fixture_path, "--json"], True)
run_json_command("manifest: committed manifest",
                 ["fixture", "--fixture", fixture_path, "--manifest", manifest_path, "--json"], True)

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

# Fixed malformed preset stores for the loadPresetStore reader. Every one must
# be rejected cleanly with a JSON document that says ok false.
valid_presets_text = open(presets_path, "r", encoding="utf-8").read()
track_row = "track palmgrove-kart util=0.85 confidence=derived\n"
preset_cases = {
    "no-key-value": track_row.replace(" util=0.85", " util"),
    "unknown-row-type": "bogus palmgrove-kart\n",
    "unknown-track-field": "track palmgrove-kart bogus=1\n",
    "bad-track-number": "track palmgrove-kart util=abc\n",
    "nan-track-number": "track palmgrove-kart util=nan\n",
    "inf-track-number": "track palmgrove-kart reserve=inf\n",
    "overflow-track-number": "track palmgrove-kart util=1e999\n",
    "unknown-confidence": "track palmgrove-kart confidence=derive\n",
    "weather-bad-number": "weather dry utilMul=x\n",
    "weather-nan": "weather dry reserveAdd=nan\n",
    "weather-unknown-field": "weather dry bogus=1\n",
    "weather-unknown-band": "weather storm utilMul=1\n",
    "tyre-bad-number": "tyre soft flickMul=x\n",
    "tyre-unknown-field": "tyre soft bogus=1\n",
    "tyre-unknown-compound": "tyre slick utilMul=1\n",
    "triple-bad-key": "triple palmgrove-kart/dry confidence=measured\n",
    "triple-unknown-weather": track_row + "triple palmgrove-kart/storm/soft confidence=measured\n",
    "triple-unknown-tyre": track_row + "triple palmgrove-kart/dry/slick confidence=measured\n",
    "triple-unknown-track": "triple nowhere-kart/dry/soft confidence=measured\n",
    "triple-unknown-field": track_row + "triple palmgrove-kart/dry/soft bogus=1\n",
    "triple-unknown-witness":
        track_row + "triple palmgrove-kart/dry/soft witness.bogus=1\n",
    "triple-bad-number": track_row + "triple palmgrove-kart/dry/soft reserve=nan\n",
    "triple-bad-confidence":
        track_row + "triple palmgrove-kart/dry/soft confidence=derive\n",
    "triple-duplicate":
        track_row + "triple palmgrove-kart/dry/soft confidence=measured\n"
        "triple palmgrove-kart/dry/soft confidence=measured\n",
}
for name, text in preset_cases.items():
    path = os.path.join(out_dir, "presets-%s.txt" % name)
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)
    run_json_command("presets: rejects %s" % name,
                     ["presets", "--presets", path, "--fixture", fixture_path, "--json"],
                     False)

# A minimal valid store with one measured triple, and an empty store that
# falls back to the compiled rows, must both load cleanly. The track row comes
# from the committed store so its geo digest matches the fixture and the run
# stays free of lint and stale-row findings.
valid_track_row = next(line for line in valid_presets_text.splitlines()
                       if line.startswith("track palmgrove-kart ")) + "\n"
minimal_store = os.path.join(out_dir, "presets-valid.txt")
with open(minimal_store, "w", encoding="utf-8") as f:
    f.write(valid_track_row +
            "triple palmgrove-kart/dry/soft confidence=measured reserve=0.15\n")
run_json_command("presets: loads a minimal store with a triple",
                 ["presets", "--presets", minimal_store, "--fixture", fixture_path, "--json"],
                 True)
empty_store = os.path.join(out_dir, "presets-empty.txt")
open(empty_store, "w", encoding="utf-8").close()
run_json_command("presets: empty store falls back to compiled rows",
                 ["presets", "--presets", empty_store, "--fixture", fixture_path, "--json"],
                 None)

# Deterministic mutations of the committed store and random text blobs. Each
# may load, fail lint or be rejected, but none may crash or disagree with its
# exit code.
prng = random.Random(0x50524553)
ptext_alphabet = list('=/\\.-#_ 0123456789abcdefnultrsywhmoidxABCeE+\t')
for i in range(24):
    s = valid_presets_text
    kind = i % 4
    if kind == 0:
        s = s[:prng.randrange(len(s))]
    elif kind == 1:
        lines = s.splitlines()
        del lines[prng.randrange(len(lines))]
        s = "\n".join(lines) + "\n"
    elif kind == 2:
        pos = prng.randrange(len(s) + 1)
        s = s[:pos] + prng.choice(ptext_alphabet) + s[pos:]
    else:
        pos = prng.randrange(len(s))
        s = s[:pos] + prng.choice(ptext_alphabet) + s[pos + 1:]
    path = os.path.join(out_dir, "presets-mutated-%02d.txt" % i)
    with open(path, "w", encoding="utf-8") as f:
        f.write(s)
    run_json_command("presets: fuzz mutated store %02d" % i,
                     ["presets", "--presets", path, "--fixture", fixture_path, "--json"],
                     None)

for i in range(8):
    s = "".join(prng.choice(ptext_alphabet) for _ in range(prng.randrange(400)))
    path = os.path.join(out_dir, "presets-random-%02d.txt" % i)
    with open(path, "w", encoding="utf-8") as f:
        f.write(s)
    run_json_command("presets: fuzz random store text %02d" % i,
                     ["presets", "--presets", path, "--fixture", fixture_path, "--json"],
                     None)

# Fixed malformed fixture manifests for the fixture cross-check reader.
valid_manifest_text = open(manifest_path, "r", encoding="utf-8").read()
valid_manifest = json.loads(valid_manifest_text)
manifest_text_cases = {
    "empty": "",
    "unclosed": "{",
    "truncated": valid_manifest_text[:len(valid_manifest_text) // 2],
    "trailing-data": valid_manifest_text + " trailing",
    "not-an-object": "[]",
    "empty-object": "{}",
    "nan": '{"tracks": NaN}',
    "depth-bomb": "[" * 600 + "]" * 600,
}
for name, text in manifest_text_cases.items():
    path = os.path.join(out_dir, "manifest-%s.json" % name)
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)
    run_json_command("manifest: rejects %s" % name,
                     ["fixture", "--fixture", fixture_path, "--manifest", path, "--json"],
                     False)


def manifest_case(name, change):
    d = copy.deepcopy(valid_manifest)
    change(d)
    path = os.path.join(out_dir, "manifest-%s.json" % name)
    with open(path, "w", encoding="utf-8") as f:
        json.dump(d, f, separators=(",", ":"), allow_nan=False)
    run_json_command("manifest: rejects %s" % name,
                     ["fixture", "--fixture", fixture_path, "--manifest", path, "--json"],
                     False)


manifest_case("tracks-string", lambda d: d.__setitem__("tracks", "58"))
manifest_case("tracks-wrong-count", lambda d: d.__setitem__("tracks", d["tracks"] + 1))
manifest_case("tracks-float", lambda d: d.__setitem__("tracks", 1e30))
manifest_case("missing-digest", lambda d: d.pop("digest"))
manifest_case("digest-number", lambda d: d.__setitem__("digest", 1))
manifest_case("digest-wrong", lambda d: d.__setitem__("digest", "0" * 16))
manifest_case("missing-nodecounts", lambda d: d.pop("nodeCounts"))
manifest_case("nodecounts-object", lambda d: d.__setitem__("nodeCounts", {}))
manifest_case("nodecounts-short", lambda d: d["nodeCounts"].pop())
manifest_case("nodecounts-string-element",
              lambda d: d["nodeCounts"].__setitem__(0, "bad"))
manifest_case("nodecounts-wrong-value",
              lambda d: d["nodeCounts"].__setitem__(0, d["nodeCounts"][0] + 1))
manifest_case("missing-manifest-array", lambda d: d.pop("manifest"))
manifest_case("manifest-array-object", lambda d: d.__setitem__("manifest", {}))
manifest_case("manifest-array-short", lambda d: d["manifest"].pop())
manifest_case("manifest-entry-number", lambda d: d["manifest"].__setitem__(0, 1))
manifest_case("manifest-entry-wrong-id",
              lambda d: d["manifest"][0].__setitem__("id", "wrong"))
manifest_case("manifest-entry-wrong-n",
              lambda d: d["manifest"][0].__setitem__("n", d["manifest"][0]["n"] + 1))
manifest_case("manifest-entry-missing-geo", lambda d: d["manifest"][0].pop("geo"))
manifest_case("manifest-entry-wrong-geo",
              lambda d: d["manifest"][0].__setitem__("geo", "0" * 16))

# Deterministic mutations of the committed manifest and random text blobs.
# Each may pass or fail the cross-check, but none may crash or disagree with
# its exit code.
mrng = random.Random(0x4D414E49)
malphabet = list('{}[],:"\\0123456789abcdefnultr-+eE. \n\t\r')
for i in range(24):
    s = valid_manifest_text
    kind = i % 4
    if kind == 0:
        s = s[:mrng.randrange(len(s))]
    elif kind == 1:
        lines = s.splitlines()
        del lines[mrng.randrange(len(lines))]
        s = "\n".join(lines) + "\n"
    elif kind == 2:
        pos = mrng.randrange(len(s) + 1)
        s = s[:pos] + mrng.choice(malphabet) + s[pos:]
    else:
        pos = mrng.randrange(len(s))
        s = s[:pos] + mrng.choice(malphabet) + s[pos + 1:]
    path = os.path.join(out_dir, "manifest-mutated-%02d.json" % i)
    with open(path, "w", encoding="utf-8") as f:
        f.write(s)
    run_json_command("manifest: fuzz mutated manifest %02d" % i,
                     ["fixture", "--fixture", fixture_path, "--manifest", path, "--json"],
                     None)

for i in range(12):
    s = "".join(mrng.choice(malphabet) for _ in range(mrng.randrange(200)))
    path = os.path.join(out_dir, "manifest-random-%02d.json" % i)
    with open(path, "w", encoding="utf-8") as f:
        f.write(s)
    run_json_command("manifest: fuzz random manifest text %02d" % i,
                     ["fixture", "--fixture", fixture_path, "--manifest", path, "--json"],
                     None)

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
