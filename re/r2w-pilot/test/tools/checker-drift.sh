#!/usr/bin/env bash
# Checker self-checks: prove the two plan checkers can fail.
#
# gate-drift.sh proves the `verify` gate rejects drift. This script does the
# same for the scripts that audit the solved plan:
#
#   plan-invariants.sh  must reject a plan that breaks one physical invariant,
#                       a document that is not one JSON object, a non-zero
#                       exit, a non-empty stderr, a missing audit block, a node
#                       count mismatch and a circuit list that does not match
#                       the coverage count;
#   plan-parity.sh      must reject two reports that disagree in one field, a
#                       missing or duplicate circuit, a failed sweep, a node
#                       array of the wrong length and a report that is not JSON.
#
# Every rejection case changes one thing, so only the check under test can
# reject it, and the case must exit 1 (2 for a setup error) and print the
# reason. A good input must still pass in both halves, so a checker that
# rejects everything fails here too. A digest difference with every node
# inside tolerance, a different worst-node index with the same numbers and
# deltas inside tolerance must all pass, so the parity check is not too tight.
# A last case proves the harness itself flags a wrong exit code, so the checks
# above are not passing by accident.
#
#   test/tools/checker-drift.sh [--bin build/r2w_pilot]
#
# No build is needed: the plan-invariants cases use a stand-in binary that
# prints a chosen document, and the plan-parity cases use generated reports.
# With --bin, the passing case also runs on that binary, so the plans it solves
# for every circuit must pass the checker; the sanitizers job passes its own
# build here. The path is resolved before the checker runs, so it can be given
# from any directory.
#
# Exit 0 on a full pass, 1 on any failure, 2 on a usage or setup error.
set -uo pipefail

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
pilot=$(cd "$script_dir/../.." && pwd)
bin=

while [ $# -gt 0 ]; do
  case $1 in
    --bin) bin=$2; shift 2 ;;
    -h|--help) echo "usage: test/tools/checker-drift.sh [--bin build/r2w_pilot]"; exit 0 ;;
    *) echo "checker-drift: unknown argument $1" >&2; exit 2 ;;
  esac
done

# Python is what the checkers use to read a JSON document; Git Bash ships
# `python` but not always `python3`.
python=$(command -v python3 || command -v python || true)
[ -n "$python" ] || { echo "checker-drift: no python3 or python on PATH" >&2; exit 2; }
[ -f "$script_dir/plan-invariants.sh" ] || { echo "checker-drift: no plan-invariants.sh" >&2; exit 2; }
[ -f "$script_dir/plan-parity.sh" ] || { echo "checker-drift: no plan-parity.sh" >&2; exit 2; }
[ -f "$pilot/test/fixture/tracks.bin" ] || { echo "checker-drift: no fixture at $pilot/test/fixture/tracks.bin" >&2; exit 2; }

tmp=$(mktemp -d "${TMPDIR:-/tmp}/r2w-checker-drift.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

# Native paths for a Windows Python, which cannot open an MSYS path.
to_native() {
  local out
  if command -v cygpath >/dev/null 2>&1 && out=$(cygpath -w "$1" 2>/dev/null); then
    printf '%s\n' "$out"
  else
    printf '%s\n' "$1"
  fi
}

failed=0
fail() { echo "FAIL $1: $2" >&2; failed=$((failed + 1)); }
ok() { echo "ok   $1"; }
# Match a fixed string with the CR stripped: the MSVC exe writes CRLF, and a
# report copied through Windows may carry it.
has_text() {
  local out=$1 want=$2
  [ -f "$out" ] || return 1
  tr -d '\r' < "$out" | grep -Fq "$want"
}

# check_rc <name> <want-rc> <rc> <output-file> <text>
# A rejected input must exit with the expected code and print the reason for
# the check under test. A crash with the wrong code, or a rejection with no
# reason, fails here instead of counting as a pass.
check_rc() {
  local name=$1 want=$2 rc=$3 out=$4 text=$5 bad=
  if [ "$rc" -ne "$want" ]; then bad="exited $rc; expected $want"; fi
  if [ -n "$text" ] && ! has_text "$out" "$text"; then
    bad="${bad:+$bad; }did not print \"$text\""
  fi
  if [ -n "$bad" ]; then
    fail "$name" "$bad"
    [ -f "$out" ] && tail -5 "$out" >&2
    return 1
  fi
  ok "$name"
}

# ------------------------------------------------ plan-invariants.sh cases
# A stand-in binary with the same command line as r2w_pilot, driven by
# FAKE_MODE. `presets` lists two circuits; `drive --plan` prints one document
# whose audit block fails exactly the invariant named by the mode.
cat > "$tmp/fake.py" <<'PY'
import json
import os
import sys

mode = os.environ.get("FAKE_MODE", "good")
args = sys.argv[1:]

PRESETS = ("  track alpha        util 0.90\n"
           "  track beta         util 0.90\n"
           "coverage: 2 circuits\n")


def document(track):
    audit = {
        "measured": True, "nodes": 4, "nonFinite": 0,
        "maxUtil": 0.98, "utilCap": 1.0,
        "maxUtilFrac": 0.98, "worstNode": 1,
        "worstNodeUtil": 0.98, "worstNodeCap": 1.0,
        "maxSpeedFrac": 0.95, "maxBrakeFrac": 0.90,
        "inside": True, "maxOffsetFrac": 0.90,
        "boostNodes": 2, "boostSeconds": 1.5, "boostUses": 2,
    }
    doc = {
        "command": "drive", "ok": True, "track": track,
        "plan": {"centre": 10.5, "fly": 10.2, "stand": 11.0},
        "audit": audit,
        "nodes": {"n": 4, "digest": "0123456789abcdef",
                  "v": [10.0, 20.0, 30.0, 12.0],
                  "offset": [0.0, 0.1, 0.1, 0.0],
                  "steer": [0.0, 0.2, 0.2, 0.0],
                  "throttle": [0.0, 1.0, 1.0, 0.0]},
    }
    if mode == "grip":
        audit["maxUtil"] = 1.02
        audit["maxUtilFrac"] = 1.02
        audit["worstNodeUtil"] = 1.02
    elif mode == "node":
        audit["maxUtilFrac"] = 1.02
        audit["worstNodeUtil"] = 1.02
    elif mode == "nan":
        audit["nonFinite"] = 1
    elif mode == "corridor":
        audit["inside"] = False
    elif mode == "speed":
        audit["maxSpeedFrac"] = 1.05
    elif mode == "brake":
        audit["maxBrakeFrac"] = 1.20
    elif mode == "noaudit":
        del doc["audit"]
    elif mode == "nodecount":
        doc["nodes"]["n"] = 5
    elif mode == "okfalse":
        doc["ok"] = False
        doc["error"] = "solve failed"
    return doc


if args and args[0] == "presets":
    if mode == "shortlist":
        sys.stdout.write("  track alpha        util 0.90\ncoverage: 2 circuits\n")
    else:
        sys.stdout.write(PRESETS)
    raise SystemExit(0)

if args and args[0] == "drive":
    track = args[args.index("--track") + 1] if "--track" in args else "unknown"
    if mode == "exit1":
        raise SystemExit(1)
    if mode == "notjson":
        print("this is not a JSON document")
        raise SystemExit(0)
    if mode == "stderr":
        sys.stderr.write("solver warning\n")
    json.dump(document(track), sys.stdout)
    sys.stdout.write("\n")
    raise SystemExit(0)

sys.stderr.write("fake: unknown command\n")
raise SystemExit(2)
PY

fake=$tmp/r2w-fake
cat > "$fake" <<'SH'
#!/usr/bin/env bash
exec "$PYTHON" "$FAKE_PY" "$@"
SH
chmod +x "$fake" 2>/dev/null || true
[ -x "$fake" ] || { echo "checker-drift: cannot make the stand-in binary executable" >&2; exit 2; }
export PYTHON="$python" FAKE_PY="$(to_native "$tmp/fake.py")"

# pi_case <slug> <want-rc> <mode> <text>
pi_case() {
  local slug=$1 want=$2 mode=$3 text=$4 rc=0
  FAKE_MODE=$mode bash "$script_dir/plan-invariants.sh" --bin "$fake" \
    >"$tmp/$slug.out" 2>&1 || rc=$?
  check_rc "plan-invariants: $slug" "$want" "$rc" "$tmp/$slug.out" "$text"
}

# Positive control: a plan inside every limit must pass, or the rejections
# below would only prove that the checker rejects everything.
pi_case good 0 good "2/2 circuits inside grip"

pi_case grip 1 grip "above full grip"
pi_case node 1 node "above its own"
pi_case nan 1 nan "audit.nonFinite is 1"
pi_case corridor 1 corridor "outside the corridor"
pi_case speed 1 speed "of the cap"
pi_case brake 1 brake "of the limit"
pi_case missing-audit 1 noaudit "no audit block"
pi_case node-count 1 nodecount "does not match audit.nodes"
pi_case ok-false 1 okfalse "ok is false"
pi_case exit-1 1 exit1 "exit 1"
pi_case stderr 1 stderr "stderr: solver warning"
pi_case not-json 1 notjson "not one JSON document"
# The circuit list is read from the presets output, so a list that disagrees
# with the coverage count must stop the sweep instead of checking fewer tracks.
pi_case short-list 2 shortlist "enumerated 1 track ids but the fixture has 2 circuits"

# The passing case on a real build. The stand-in documents above cannot show
# that a build's own solved plan is accepted, so --bin runs the same checker on
# every circuit that build solves. A build whose plan is fine, but whose
# document the checker cannot read, fails here instead of passing silently.
if [ -n "$bin" ]; then
  case $bin in
    /*) ;;
    *) bin=$(cd "$(dirname "$bin")" 2>/dev/null && pwd)/$(basename "$bin") ;;
  esac
  if [ ! -f "$bin" ] || [ ! -x "$bin" ]; then
    echo "checker-drift: no executable at $bin (run ./build.sh first)" >&2
    exit 2
  fi
  rc=0
  bash "$script_dir/plan-invariants.sh" --bin "$bin" >"$tmp/real-good.out" 2>&1 || rc=$?
  passed=$(tr -d '\r' < "$tmp/real-good.out" \
    | grep -E '^plan-invariants: [0-9]+/[0-9]+ circuits inside grip' | tail -1)
  if [ "$rc" -eq 0 ] && [ -n "$passed" ]; then
    ok "plan-invariants: the build's own plans pass (${passed#plan-invariants: })"
  else
    fail "plan-invariants: build's own plans" "exited $rc; expected 0 with the pass line"
    [ -f "$tmp/real-good.out" ] && tail -10 "$tmp/real-good.out" >&2
  fi
fi

# ---------------------------------------------------- plan-parity.sh cases
# Two reports that must agree, then copies that differ in one field each.
parity_dir=$tmp/parity
mkdir -p "$parity_dir"
"$python" - "$(to_native "$parity_dir")" <<'PY'
import json
import os
import sys

root = sys.argv[1]


def row(track):
    return {"track": track, "ok": True, "problems": None,
            "audit": {"worstNode": 1, "worstNodeUtil": 0.98, "worstNodeCap": 1.0,
                      "maxUtilFrac": 0.98, "lapTime": 11.0},
            "nodes": {"n": 2, "digest": "0123456789abcdef",
                      "v": [10.0, 20.0], "offset": [0.0, 0.1],
                      "steer": [0.0, 0.2], "throttle": [0.0, 1.0]}}


def doc(tracks):
    return {"ok": True, "circuits": len(tracks), "failed": 0, "results": tracks}


def write(name, value):
    with open(os.path.join(root, name), "w") as f:
        if isinstance(value, str):
            f.write(value)
        else:
            json.dump(value, f)


def pair(name, left_doc, right_doc):
    write(name + "-l.json", left_doc)
    write(name + "-w.json", right_doc)


base = doc([row("alpha"), row("beta")])
pair("good", base, doc([row("alpha"), row("beta")]))

w = doc([row("alpha"), row("beta")])
w["results"][0]["audit"]["worstNodeUtil"] = 0.9805
pair("util", base, w)

w = doc([row("alpha"), row("beta")])
w["results"][0]["audit"]["lapTime"] = 11.002
pair("lap", base, w)

w = doc([row("alpha"), row("beta")])
w["results"][0]["nodes"]["v"][1] = 20.001
pair("node", base, w)

pair("missing", base, doc([row("alpha")]))

pair("dupe", doc([row("alpha"), row("beta"), row("alpha")]),
     doc([row("alpha"), row("beta")]))

write("notjson-l.json", base)
write("notjson-w.json", "{ this is not JSON")

w = doc([row("alpha"), row("beta")])
w["results"][1]["ok"] = False
w["results"][1]["problems"] = "line outside the corridor"
pair("okfalse", base, w)

w = doc([row("alpha"), row("beta")])
w["results"][0]["nodes"]["v"].append(30.0)
pair("length", base, w)

w = doc([row("alpha"), row("beta")])
w["results"][0]["nodes"]["digest"] = "fedcba9876543210"
pair("digest", base, w)

w = doc([row("alpha"), row("beta")])
w["results"][0]["audit"]["worstNode"] = 0
pair("tie", base, w)

# Inside every tolerance: 1e-6 on a grip fraction and a node, 5e-4 s on a lap.
w = doc([row("alpha"), row("beta")])
w["results"][0]["audit"]["worstNodeUtil"] = 0.980001
w["results"][0]["audit"]["maxUtilFrac"] = 0.980001
w["results"][0]["audit"]["lapTime"] = 11.0005
w["results"][0]["nodes"]["v"][1] = 20.000001
pair("near", base, w)

w = doc([row("alpha"), row("beta")])
w["ok"] = False
w["failed"] = 1
pair("sweepfail", base, w)
PY

# pq_case <slug> <want-rc> <text> <left> <right>
pq_case() {
  local slug=$1 want=$2 text=$3 left=$4 right=$5 rc=0
  bash "$script_dir/plan-parity.sh" --linux "$parity_dir/$left" \
    --windows "$parity_dir/$right" >"$tmp/pq-$slug.out" 2>&1 || rc=$?
  check_rc "plan-parity: $slug" "$want" "$rc" "$tmp/pq-$slug.out" "$text"
}

pq_case good 0 "circuits agree" good-l.json good-w.json
pq_case util 1 "worstNodeUtil" util-l.json util-w.json
pq_case lap 1 "lapTime" lap-l.json lap-w.json
pq_case node 1 "nodes.v[1]" node-l.json node-w.json
pq_case missing 1 "only in the linux report" missing-l.json missing-w.json
pq_case duplicate 2 "lists alpha twice" dupe-l.json dupe-w.json
pq_case not-json 2 "is not JSON" notjson-l.json notjson-w.json
pq_case row-failed 1 "did not pass" okfalse-l.json okfalse-w.json
pq_case node-length 1 "not a 2-entry array" length-l.json length-w.json
pq_case sweep-failed 1 "sweep did not pass" sweepfail-l.json sweepfail-w.json
# Not failures: an identity hash that moved while every node stayed inside its
# tolerance, and a different worst-node index with the same numbers.
pq_case digest-note 0 "different plan digest" digest-l.json digest-w.json
pq_case node-tie 0 "different worst node" tie-l.json tie-w.json
# Not too tight: deltas inside the tolerances must still pass.
pq_case near-miss 0 "circuits agree" near-l.json near-w.json

# ------------------------------------------------------- harness self-check
# check_rc must report a wrong exit code, or the cases above could all be
# passing without checking anything. Run it in a subshell, so the failure it
# records does not count against this run.
out=$(check_rc "harness self-check" 1 0 /dev/null "" 2>&1) && rc=0 || rc=$?
if [ "$rc" -eq 1 ] && printf '%s\n' "$out" | grep -Fq "exited 0; expected 1"; then
  ok "the harness flags a wrong exit code"
else
  fail "harness self-check" "check_rc accepted a wrong exit code (rc=$rc)"
fi

if [ "$failed" -ne 0 ]; then
  echo "checker-drift: $failed case(s) failed" >&2
fi
[ "$failed" -eq 0 ]
