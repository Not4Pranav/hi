#!/usr/bin/env bash
# Determinism check for the plan-invariant sweep.
#
# Run the sweep twice with the same settings and compare the per-circuit
# digests and standing lap times. The solver must give the same answer on
# every run; if any circuit's digest or lap time differs, this script exits 1.
#
#   test/tools/determinism.sh [--bin build/r2w_pilot] \
#                             [--fixture test/fixture/tracks.bin] \
#                             [--jobs N] [--json]
#
# --jobs N runs up to N circuits at a time in each run (default 8). Both runs
# use the same thread count, so a difference here is a real non-determinism
# and not a thread-count effect. Use --jobs 1 and --jobs 8 in two separate
# calls to also prove thread-count independence.
#
# With --json, a single machine-readable document is written to stdout:
# {"ok": bool, "runs": 2, "circuits": N, "mismatches": [...]}.
#
# Exit 0 on a full match, 1 on any mismatch or failed sweep, 2 on usage or
# setup error.
set -uo pipefail

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
pilot=$(cd "$script_dir/../.." && pwd)
bin=$pilot/build/r2w_pilot
fixture=test/fixture/tracks.bin
json=0
jobs=8

while [ $# -gt 0 ]; do
  case $1 in
    --bin) bin=$2; shift 2 ;;
    --fixture) fixture=$2; shift 2 ;;
    --jobs) jobs=$2; shift 2 ;;
    --json) json=1; shift ;;
    -h|--help) sed -n '2,32p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "determinism: unknown argument $1" >&2; exit 2 ;;
  esac
done

if [ "$json" -eq 1 ]; then exec 3>&2; else exec 3>&1; fi

json_str() { printf '"%s"' "$(printf '%s' "$1" | sed 's/\\/\\\\/g; s/"/\\"/g')"; }

# Native paths for a Windows Python, which cannot open an MSYS path.
to_native() {
  local out
  if command -v cygpath >/dev/null 2>&1 && out=$(cygpath -w "$1" 2>/dev/null); then
    printf '%s\n' "$out"
  else
    printf '%s\n' "$1"
  fi
}

die() {
  if [ "$json" -eq 1 ]; then printf '{"ok":false,"error":%s}\n' "$(json_str "$1")"; fi
  echo "determinism: $1" >&2
  exit 2
}

[ -x "$bin" ] || die "no binary at $bin (run ./build.sh first)"
cd "$pilot"
[ -f "$fixture" ] || die "no fixture at $fixture"
python=$(command -v python3 || command -v python || true)
[ -n "$python" ] || die "no python3 or python on PATH (needed to read the JSON document)"

case "$jobs" in
  ''|*[!0-9]*) die "--jobs must be a positive integer" ;;
esac
[ "$jobs" -ge 1 ] || die "--jobs must be at least 1"
[ "$jobs" -le 1024 ] || die "--jobs must be at most 1024"

tmp=$(mktemp -d "${TMPDIR:-/tmp}/r2w-determinism.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

run_one() {
  local out=$1
  bash "$script_dir/plan-invariants.sh" --bin "$bin" --fixture "$fixture" \
    --json --jobs "$jobs" >"$out" 2>"$out.err"
}

echo "determinism: run 1 of 2 (--jobs $jobs)" >&3
rc1=0
run_one "$tmp/run1.json" || rc1=$?
echo "determinism: run 2 of 2 (--jobs $jobs)" >&3
rc2=0
run_one "$tmp/run2.json" || rc2=$?

if [ "$rc1" -ne 0 ] || [ "$rc2" -ne 0 ]; then
  echo "determinism: sweep failed (run1 rc=$rc1, run2 rc=$rc2)" >&2
  [ -s "$tmp/run1.json.err" ] && tail -5 "$tmp/run1.json.err" >&2
  [ -s "$tmp/run2.json.err" ] && tail -5 "$tmp/run2.json.err" >&2
  if [ "$json" -eq 1 ]; then
    printf '{"ok":false,"error":"sweep failed (run1 rc=%d, run2 rc=%d)"}\n' "$rc1" "$rc2"
  fi
  exit 1
fi

# Compare the two runs: per-circuit digest and standing lap time must agree.
mismatches=$($python - "$(to_native "$tmp/run1.json")" "$(to_native "$tmp/run2.json")" <<'PY'
import json, sys
with open(sys.argv[1], encoding="utf-8") as f:
    a = json.load(f)
with open(sys.argv[2], encoding="utf-8") as f:
    b = json.load(f)

if not a.get("ok") or not b.get("ok"):
    print("sweep did not pass on both runs")
    raise SystemExit(0)
ra = a.get("results", [])
rb = b.get("results", [])
if len(ra) != len(rb):
    print("circuit count differs: %d vs %d" % (len(ra), len(rb)))
    raise SystemExit(0)

mism = []
for x, y in zip(ra, rb):
    tid = x.get("track")
    if tid != y.get("track"):
        mism.append("%s: track id differs (%s vs %s)" % (tid, tid, y.get("track")))
        continue
    if not x.get("ok") or not y.get("ok"):
        mism.append("%s: not ok on both runs" % tid)
        continue
    dx = (x.get("nodes") or {}).get("digest")
    dy = (y.get("nodes") or {}).get("digest")
    if dx != dy:
        mism.append("%s: digest %s vs %s" % (tid, dx, dy))
    la = (x.get("audit") or {}).get("lapTime")
    lb = (y.get("audit") or {}).get("lapTime")
    if la != lb:
        mism.append("%s: lapTime %r vs %r" % (tid, la, lb))

if mism:
    print("\n".join(mism))
PY
)

if [ -n "$mismatches" ]; then
  echo "determinism: mismatch between the two runs:" >&2
  printf '%s\n' "$mismatches" >&2
  if [ "$json" -eq 1 ]; then
    # Build a JSON array of mismatch strings.
    $python - "$mismatches" <<'PY'
import json, sys
items = sys.argv[1].split("\n")
print(json.dumps({"ok": False, "runs": 2, "mismatches": items}))
PY
  fi
  exit 1
fi

circuits=$($python - "$(to_native "$tmp/run1.json")" <<'PY'
import json, sys
with open(sys.argv[1], encoding="utf-8") as f:
    d = json.load(f)
print(d.get("circuits", 0))
PY
)

echo "determinism: $circuits circuits agree across 2 runs" >&3
if [ "$json" -eq 1 ]; then
  printf '{"ok":true,"runs":2,"circuits":%s,"mismatches":[]}\n' "$circuits"
fi
exit 0
