#!/usr/bin/env bash
# Physical-invariant sweep: every circuit's solved plan must stay inside the
# car's own limits, not just produce a lap time. One `drive --plan` per circuit,
# offline (no browser, no game session), checking the `audit` block that command
# now writes: no non-finite value, no node above the utilisation that node was
# solved at (not just the lap's widest cap), no node above the speed cap (1.3x
# top while boosting), no segment
# braking harder than brakeDecel plus its scrub, the line inside the corridor,
# boost nodes that agree with the timed boost uses, and a reported worst node
# that agrees with the lap's utilisation fraction.
#
#   test/tools/plan-invariants.sh [--bin build/r2w_pilot] \
#                                 [--fixture test/fixture/tracks.bin] [--json] \
#                                 [--jobs N]
#
# Tolerances: speed and grip are the solver's own caps, so they are checked to
# 1e-6; braking allows 1e-3 because it is a discrete forward difference. The
# circuit list comes from `presets --fixture`, and its count is checked against
# the coverage total so a parsing drift cannot quietly sweep fewer tracks than
# the fixture holds.
#
# With --json, a single machine-readable document is written to stdout (progress
# and diagnostics go to stderr). Each result row carries the worst-node numbers
# under `audit` and the solved per-node arrays (speed, line offset, steer,
# throttle) plus their digest under `nodes`, so test/tools/plan-parity.sh can
# compare two runs (the Linux g++ build and the MSVC binary that ships) node by
# node. The exit code is 0 on a full pass, 1 on any failure, 2 on a usage or
# setup error.
#
# --jobs N runs up to N circuits at a time. The report is assembled in circuit
# order, so its bytes do not depend on the thread count: --jobs 1 and --jobs 8
# produce the same document.
set -uo pipefail

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
pilot=$(cd "$script_dir/../.." && pwd)
bin=$pilot/build/r2w_pilot
fixture=test/fixture/tracks.bin
json=0
jobs=1

while [ $# -gt 0 ]; do
  case $1 in
    --bin) bin=$2; shift 2 ;;
    --fixture) fixture=$2; shift 2 ;;
    --json) json=1; shift ;;
    --jobs) jobs=$2; shift 2 ;;
    -h|--help) sed -n '2,30p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "plan-invariants: unknown argument $1" >&2; exit 2 ;;
  esac
done

if [ "$json" -eq 1 ]; then exec 3>&2; else exec 3>&1; fi

json_str() { printf '"%s"' "$(printf '%s' "$1" | sed 's/\\/\\\\/g; s/"/\\"/g')"; }

die() {
  if [ "$json" -eq 1 ]; then printf '{"ok":false,"error":%s}\n' "$(json_str "$1")"; fi
  echo "plan-invariants: $1" >&2
  exit 2
}

[ -x "$bin" ] || die "no binary at $bin (run ./build.sh first)"
cd "$pilot"
[ -f "$fixture" ] || die "no fixture at $fixture"
python=$(command -v python3 || command -v python || true)
[ -n "$python" ] || die "no python3 or python on PATH (needed to read the JSON document)"

# Validate --jobs up front, the same way intArg does in the binary.
case "$jobs" in
  ''|*[!0-9]*) die "--jobs must be a positive integer" ;;
esac
[ "$jobs" -ge 1 ] || die "--jobs must be at least 1"
[ "$jobs" -le 1024 ] || die "--jobs must be at most 1024"

tmp=$(mktemp -d "${TMPDIR:-/tmp}/r2w-plan-invariants.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

listing=$("$bin" presets --fixture "$fixture") || die "'$bin presets --fixture $fixture' failed"
ids=$(printf '%s\n' "$listing" | awk '
  /^  track [^ ]+ +util / { print $2; next }
  /^  no row yet:/ { for (i = 4; i <= NF; i++) print $i; next }
' | sort -u)
count=$(printf '%s\n' "$ids" | grep -c . || true)
circuits=$(printf '%s\n' "$listing" | awk '/^coverage: [0-9]+ circuits/ { print $2 }')

if [ -z "$circuits" ]; then
  die "could not read the circuit count from presets output"
fi
if [ "$count" -ne "$circuits" ]; then
  die "enumerated $count track ids but the fixture has $circuits circuits"
fi

echo "plan-invariants: $count circuits" >&3

# Per-circuit checker: reads the drive document and prints one tab-separated
# verdict line: status, detail, audit-numbers JSON, nodes JSON. Kept in a file so
# the worker processes can share it.
cat > "$tmp/check.py" <<'PY'
import json, math, os, sys

doc, err, rc, track = sys.argv[1], sys.argv[2], int(sys.argv[3]), sys.argv[4]


def fail(why):
    print("fail\t" + why)
    raise SystemExit(0)


def num(name):
    v = audit.get(name)
    if not isinstance(v, (int, float)) or isinstance(v, bool) or not math.isfinite(v):
        fail("audit.%s missing or not a finite number" % name)
    return float(v)


if rc != 0:
    fail("exit %d" % rc)
if os.path.getsize(err):
    with open(err, "r", errors="replace") as f:
        fail("stderr: " + (f.readline().strip() or "non-empty"))
try:
    with open(doc, "r") as f:
        d = json.load(f)
except Exception as e:
    fail("stdout is not one JSON document (%s)" % e)

if not d.get("ok"):
    fail("ok is false" + (": " + d["error"] if d.get("error") else ""))
plan = d.get("plan")
if not isinstance(plan, dict):
    fail("plan is null")
for key in ("centre", "fly", "stand"):
    v = plan.get(key)
    if not isinstance(v, (int, float)) or not math.isfinite(v) or v <= 0:
        fail("plan.%s is not a positive finite time" % key)

audit = d.get("audit")
if not isinstance(audit, dict):
    fail("no audit block in the document")
if audit.get("measured") is not True:
    fail("the plan was not audited (no per-node curvature)")
if not isinstance(audit.get("nodes"), int) or audit["nodes"] <= 0:
    fail("audit.nodes missing or not positive")
if audit.get("nonFinite") != 0:
    fail("audit.nonFinite is %r" % audit.get("nonFinite"))

max_util = num("maxUtil")
util_cap = num("utilCap")
if util_cap > 1.0 + 1e-9:
    fail("utilCap %.6f above full grip" % util_cap)
if max_util > 1.0 + 1e-6:
    fail("grip %.6f above full grip" % max_util)
util_frac = num("maxUtilFrac")
node_util = num("worstNodeUtil")
node_cap = num("worstNodeCap")
if util_frac > 1.0 + 1e-6:
    fail("node %r grip %.6f above its own %.6f (%.4f of the cap)"
         % (audit.get("worstNode"), node_util, node_cap, util_frac))
if not isinstance(audit.get("worstNode"), int) or audit["worstNode"] < 0:
    fail("worstNode %r is not a node index" % (audit.get("worstNode"),))
if node_cap <= 0:
    fail("worstNodeCap %.6f is not positive" % node_cap)
node_frac = node_util / max(1e-9, node_cap)
if abs(node_frac - util_frac) > 1e-5:
    fail("worst node %.6f/%.6f is %.6f of its cap but maxUtilFrac is %.6f"
         % (node_util, node_cap, node_frac, util_frac))

speed = num("maxSpeedFrac")
if speed > 1.0 + 1e-6:
    fail("speed %.7f of the cap" % speed)

brake = num("maxBrakeFrac")
if brake > 1.0 + 1e-3:
    fail("braking %.5f of the limit" % brake)

if audit.get("inside") is not True:
    fail("line is outside the corridor")
offset = num("maxOffsetFrac")
if offset > 1.0 + 1e-6:
    fail("line offset %.6f of the corridor" % offset)

boost_nodes = audit.get("boostNodes")
if not isinstance(boost_nodes, int) or boost_nodes < 0 or boost_nodes > audit["nodes"]:
    fail("boostNodes %r is not a node count" % (boost_nodes,))
boost_seconds = num("boostSeconds")
boost_uses = audit.get("boostUses")
if not isinstance(boost_uses, int) or boost_uses < 0:
    fail("boostUses %r is not a count" % (boost_uses,))
if boost_nodes == 0 and (boost_seconds > 0 or boost_uses > 0):
    fail("%d boost use(s) and %.3f s with no boost node" % (boost_uses, boost_seconds))
if boost_nodes > 0 and (boost_seconds <= 0 or boost_uses < 1):
    fail("%d boost node(s) with no timed use" % boost_nodes)

pn = d.get("nodes")
if not isinstance(pn, dict):
    fail("no per-node plan block in the document")
if pn.get("n") != audit["nodes"]:
    fail("nodes.n %r does not match audit.nodes %r" % (pn.get("n"), audit["nodes"]))
digest = pn.get("digest")
if (not isinstance(digest, str) or len(digest) != 16
        or any(c not in "0123456789abcdef" for c in digest)):
    fail("nodes.digest %r is not a 16-digit hex string" % (digest,))
for key in ("v", "offset", "steer", "throttle"):
    arr = pn.get(key)
    if not isinstance(arr, list) or len(arr) != audit["nodes"]:
        fail("nodes.%s is not a %d-entry array" % (key, audit["nodes"]))
    for x in arr:
        if not isinstance(x, (int, float)) or isinstance(x, bool) or not math.isfinite(x):
            fail("nodes.%s has a value that is not finite" % key)

print("ok\tgrip worst node %.4f/%.2f (lap max %.4f/%.2f), speed %.4f of cap, "
      "braking %.4f of limit, boost %d node(s), lap %.4f s\t%s\t%s"
      % (node_util, node_cap, max_util, util_cap, speed, brake, boost_nodes,
         plan["stand"],
         json.dumps({"worstNode": audit.get("worstNode"), "worstNodeUtil": node_util,
                     "worstNodeCap": node_cap, "maxUtilFrac": util_frac,
                     "lapTime": float(plan["stand"])},
                    sort_keys=True, separators=(",", ":")),
         json.dumps({"n": pn["n"], "digest": digest, "v": pn["v"],
                     "offset": pn["offset"], "steer": pn["steer"],
                     "throttle": pn["throttle"]},
                    sort_keys=True, separators=(",", ":"))))
PY

# Worker: solve one circuit and run the checker, writing verdict to a per-id file.
cat > "$tmp/worker.sh" <<'SH'
#!/usr/bin/env bash
id=$1
bin=$2; fixture=$3; tmp=$4; python=$5
# Native paths for a Windows Python, which cannot open an MSYS path.
to_native() {
  local out
  if command -v cygpath >/dev/null 2>&1 && out=$(cygpath -w "$1" 2>/dev/null); then
    printf '%s\n' "$out"
  else
    printf '%s\n' "$1"
  fi
}
doc=$tmp/raw.$id
err=$tmp/err.$id
rc=0
"$bin" drive --plan --fixture "$fixture" --track "$id" --json >"$doc" 2>"$err" || rc=$?
verdict=$("$python" "$(to_native "$tmp/check.py")" "$(to_native "$doc")" \
  "$(to_native "$err")" "$rc" "$id" 2>/dev/null)
if [ -z "$verdict" ]; then verdict="fail	checker failed"; fi
printf '%s\n' "$verdict" > "$tmp/verdict.$id"
SH
chmod +x "$tmp/worker.sh" 2>/dev/null || true

failed=0
results_file=$tmp/results.jsonl
: > "$results_file"

# Launch workers with xargs -P so at most $jobs circuits run at once. Per-id
# output files keep the report assembly below independent of completion order.
printf '%s\n' $ids > "$tmp/ids.txt"
xargs -P "$jobs" -I {} bash "$tmp/worker.sh" {} "$bin" "$fixture" "$tmp" "$python" \
  < "$tmp/ids.txt"

for id in $ids; do
  verdict=$(cat "$tmp/verdict.$id" 2>/dev/null)
  tab=$'\t'
  IFS=$tab read -r status detail numbers nodes <<<"$verdict" || true
  if [ -z "$status" ]; then status=fail; detail='checker produced no verdict'; fi

  if [ "$status" = ok ]; then
    printf 'ok   %-24s %s\n' "$id" "$detail" >&3
    printf '{"track":%s,"ok":true,"problems":null,"audit":%s,"nodes":%s}\n' \
      "$(json_str "$id")" "${numbers:-null}" "${nodes:-null}" >> "$results_file"
  else
    failed=$((failed + 1))
    printf 'FAIL %s: %s\n' "$id" "$detail" >&3
    printf '{"track":%s,"ok":false,"problems":%s,"audit":null,"nodes":null}\n' \
      "$(json_str "$id")" "$(json_str "$detail")" >> "$results_file"
  fi
done

if [ "$json" -eq 1 ]; then
  printf '{\n  "ok": %s,\n  "circuits": %d,\n  "failed": %d,\n  "results": [' \
    "$([ "$failed" -eq 0 ] && echo true || echo false)" "$count" "$failed"
  first=1
  while IFS= read -r line; do
    if [ "$first" -eq 1 ]; then first=0; else printf ','; fi
    printf '\n    %s' "$line"
  done < "$results_file"
  printf '\n  ]\n}\n'
fi

if [ "$failed" -ne 0 ]; then
  echo "plan-invariants: $failed/$count circuits failed" >&2
  exit 1
fi
if [ "$json" -eq 0 ]; then
  echo "plan-invariants: $count/$count circuits inside grip, speed, braking and corridor limits" >&3
fi
exit 0
