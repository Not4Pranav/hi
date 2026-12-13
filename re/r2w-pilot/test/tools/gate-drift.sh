#!/usr/bin/env bash
# Gate self-check: prove the `verify` gate fails on drift, not only that a
# matching reference passes. Each case below runs verify with one input changed
# and must exit 1, print "gate: FAIL" and print the reason line for the arm it
# trips, so a crash or a usage error (exit 2) cannot count as a rejection:
#
#   1. the committed reference, which must exit 0 and print "gate: PASS";
#   2. a reference built from the port's own solve, whose every delta is
#      exactly zero. The JS tool never matches to the last bit, so this is a
#      regenerated reference and must fail instead of passing as the JS one;
#   3. a copy with one flying lap time moved by 50 ms -- the worst-case gate;
#   4. a copy with every flying lap time moved by 0.5 ms, which must report a
#      median over the median gate with a worst case still under the max gate,
#      so this run trips the median gate and nothing else;
#   5. a copy with one circuit removed, which must name the missing circuit;
#   6. a copy with one circuit that the fixture does not have, which must name
#      it as not in the fixture;
#   7. a copy with one circuit listed twice, which must name it as listed more
#      than once;
#   8. the fixture solved at 1.2 of the lateral grip, with a reference built
#      from that same run, so only the flying grip gate can reject it;
#   9. a fixture copy whose tracks are narrower than twice the clearance, with
#      the same reference treatment, so only the corridor gate can reject it.
#
# Then it runs these meta-checks:
#
#  10. a copy with one flying lap time moved by 0.02 ms, which must still exit 0
#      and print "gate: PASS", so the gate is not too tight for rounding noise;
#  11. the same reference at --jobs 1 and --jobs 8, whose reports must carry
#      identical medians and maxima, so the gate does not depend on the thread
#      count;
#  12. the plan-invariants report at --jobs 1 and --jobs 8, which must be
#      byte-identical, so the solved plan does not depend on the thread count;
#  13. that same report twice at --jobs 8, which must also be byte-identical,
#      and the verify report twice at --jobs 8, which must match in every field
#      but the elapsed seconds, so one run cannot depend on what ran before it;
#  14. this script again, with a fake binary that always exits 0 and prints
#      "gate: PASS", which must exit 1, so the checks above are proven to be
#      able to fail;
#  15. the pin check against a changed copy of the reference, fixture and
#      manifest, which must exit non-zero and name the file, so the pin is proven
#      to fail on a file that changed without a new checksums.sha256;
#  16. the gate limits in that run's report, which must be exactly 0.0001 s
#      median and 0.001 s max, so a widened gate cannot pass this script.
#
# Before any of that it checks the committed reference, fixture and manifest
# against test/fixture/checksums.sha256, so a regenerated file still passes only
# when its hash is updated in the same change.
#   test/tools/gate-drift.sh [--bin build/r2w_pilot] [--laps <file>]
#
# Exit 0 on a full pass, 1 on any failure, 2 on a usage or setup error.
set -uo pipefail

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
pilot=$(cd "$script_dir/../.." && pwd)
bin=$pilot/build/r2w_pilot
fixture=$pilot/test/fixture/tracks.bin
laps=$pilot/test/fixture/perfect-laps.json
pin=$pilot/test/fixture/checksums.sha256

while [ $# -gt 0 ]; do
  case $1 in
    --bin) bin=$2; shift 2 ;;
    --laps) laps=$2; shift 2 ;;
    -h|--help) sed -n '2,51p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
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
[ -f "$pin" ] || { echo "gate-drift: no checksum pin at $pin" >&2; exit 2; }
cd "$pilot"

tmp=$(mktemp -d "${TMPDIR:-/tmp}/r2w-gate-drift.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

failed=0
fail() {
  echo "FAIL $1: $2" >&2
  failed=$((failed + 1))
  # Surface the case on the run page: the step log is not readable without
  # admin rights, and the case name plus message is what a reader needs.
  if [ -n "${GITHUB_ACTIONS:-}" ]; then echo "::error title=gate-drift $1::$2"; fi
}
ok() { echo "ok   $1"; }
# Match a whole line with the CR stripped: the MSVC exe writes CRLF to a
# redirected file, and `grep -x` would then see a trailing carriage return.
has_line() { tr -d '\r' < "$1" | grep -qx "$2"; }
has_text() { tr -d '\r' < "$1" | grep -q "$2"; }

# check_reject <name> <rc> <out> <reason-regex>
# A rejection must be exit 1, the code verify uses for a gate failure, and must
# print the reason line for the arm under test. A crash, a bad argument (exit 2)
# or a missing option then fails here instead of passing as a rejection.
check_reject() {
  local name=$1 rc=$2 out=$3 want=$4
  if [ "$rc" -eq 1 ]; then
    ok "$name exits 1"
  else
    fail "$name" "exited $rc; expected exit 1 from a gate failure"
  fi
  if has_text "$out" "$want"; then
    ok "$name gives its reason ($want)"
  else
    fail "$name" "did not print the reason /$want/"
    tail -5 "$out" >&2
  fi
}

# Write a reference whose lap times are the C++ times in a verify report, so a
# case that changes the fixture can gate only the arm it is testing.
make_ref() {
  "$python" - "$1" "$2" <<'PY'
import json, sys
with open(sys.argv[1], encoding="utf-8") as f:
    d = json.load(f)
rows = [{"id": t["id"], "time": t["fly_cpp"], "standing": t["stand_cpp"],
         "centreTime": t["centre_cpp"]} for t in d["tracks"] if "error" not in t]
with open(sys.argv[2], "w", encoding="utf-8") as f:
    json.dump({"tracks": rows}, f)
PY
}

# check_arm <slug> <fixture> <grip|corridor> [extra verify args...]
# The reference is built from the probe run on the same fixture, so the lap-time
# gates have nothing to reject: only the named arm may be out of its bound.
check_arm() {
  local slug=$1 fx=$2 arm=$3
  shift 3
  "$bin" verify --fixture "$fx" --laps "$laps" --out "$tmp/$slug-probe.json" "$@" \
    >"$tmp/$slug-probe.out" 2>&1 || true
  if ! make_ref "$tmp/$slug-probe.json" "$tmp/$slug-ref.json"; then
    fail "$slug" "cannot build a reference from the probe run"
    return
  fi
  # This case tests one gate arm. A reference built from the same solve would
  # also trip the regenerated-reference check, so move one flying lap by
  # 0.02 ms: inside both lap gates, and no longer exactly zero.
  if ! "$python" - "$tmp/$slug-ref.json" <<'PY'
import json, sys
with open(sys.argv[1], encoding="utf-8") as f:
    d = json.load(f)
d["tracks"][0]["time"] += 0.00002
with open(sys.argv[1], "w", encoding="utf-8") as f:
    json.dump(d, f)
PY
  then
    fail "$slug" "cannot move one lap off the exact-zero case"
    return
  fi
  local rc=0
  "$bin" verify --fixture "$fx" --laps "$tmp/$slug-ref.json" --out "$tmp/$slug-report.json" "$@" \
    >"$tmp/$slug.out" 2>&1 || rc=$?
  if [ "$arm" = grip ]; then
    reason='^reason: flying grip .* is over 1$'
  else
    reason='^reason: a line left the corridor$'
  fi
  check_reject "$slug" "$rc" "$tmp/$slug.out" "$reason"
  if has_line "$tmp/$slug.out" 'gate: FAIL'; then
    ok "$slug prints gate: FAIL"
  else
    fail "$slug" "did not print 'gate: FAIL'"
    tail -5 "$tmp/$slug.out" >&2
  fi
  if result=$("$python" - "$tmp/$slug-report.json" "$arm" <<'PY'
import json, sys
with open(sys.argv[1], encoding="utf-8") as f:
    d = json.load(f)
arm = sys.argv[2]
if d["gate"] != "FAIL":
    raise SystemExit("report gate is PASS")
if d["median_fly"] >= 0.0001 or d["max_fly"] >= 0.001:
    raise SystemExit(f'lap times also out of bounds: median {d["median_fly"]}, max {d["max_fly"]}')
if arm == "grip":
    if d["max_fly_vk"] <= 1.0 + 1e-9:
        raise SystemExit(f'flying grip {d["max_fly_vk"]} is inside its gate')
    if not all(t["inside"] for t in d["tracks"]):
        raise SystemExit("a line also left the corridor")
    print(f'flying grip {d["max_fly_vk"]:.4f} over 1, corridor yes, lap deltas inside both gates')
else:
    if all(t["inside"] for t in d["tracks"]):
        raise SystemExit("every line still reports inside")
    if d["max_fly_vk"] > 1.0 + 1e-9:
        raise SystemExit(f'flying grip {d["max_fly_vk"]} is also over 1')
    print(f'lines outside the corridor, flying grip {d["max_fly_vk"]:.4f}, lap deltas inside both gates')
PY
  ); then
    result=${result//$'\r'/}
    ok "$slug fails on its own arm ($result)"
  else
    fail "$slug" "$result"
  fi
}

# Hash each file that the pin names, under $1, and compare it with the pin.
# Prints "<file> is <hash>, pinned <hash>" for every mismatch and exits 1.
check_pin() {
  "$python" - "$1" "$pin" <<'PY'
import hashlib, os, sys
root, pin = sys.argv[1], sys.argv[2]
bad = []
with open(pin, encoding="utf-8") as f:
    for line in f:
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        want, name = line.split(None, 1)
        with open(os.path.join(root, name), "rb") as g:
            got = hashlib.sha256(g.read()).hexdigest()
        if got != want:
            bad.append(f"{name} is {got}, pinned {want}")
if bad:
    raise SystemExit("; ".join(bad))
PY
}

# Changed references. The first moves one lap by 50 ms: 50 times the 1 ms max
# gate, so no rounding noise can explain the failure. The second moves every
# lap by 0.5 ms: over the 0.1 ms median gate, under the 1 ms max gate, so only
# the median gate can reject it. The third drops one circuit, so the reference
# no longer covers the fixture. The fourth adds a circuit the fixture does not
# have, so the reference covers more than the fixture. The fifth repeats one
# circuit with the same values, so only a duplicate check can reject it. The
# sixth moves one lap by 0.02 ms, well inside both gates, so it must still pass.
changes=$("$python" - "$laps" "$tmp/one-lap.json" "$tmp/median.json" "$tmp/missing.json" \
  "$tmp/extra.json" "$tmp/duplicate.json" "$tmp/near.json" <<'PY'
import json, sys
src, one_lap, median, missing, extra, duplicate, near = sys.argv[1:8]
with open(src, encoding="utf-8") as f:
    data = json.load(f)
rows = [dict(t) for t in data["tracks"]]
ids = {t["id"] for t in rows}
track = rows[0]
old = track["time"]

def dump(path, tracks):
    with open(path, "w", encoding="utf-8") as f:
        json.dump({**data, "tracks": tracks}, f, indent=1)

one = [dict(t) for t in rows]
one[0]["time"] = old + 0.05
dump(one_lap, one)

dump(median, [{**t, "time": t["time"] + 0.0005} for t in rows])

dropped = rows[1]["id"]
dump(missing, rows[2:])

ghost = "gate-drift-extra"
while ghost in ids:
    ghost += "-x"
dump(extra, rows + [{**rows[0], "id": ghost}])

dump(duplicate, rows + [dict(rows[0])])

near_rows = [dict(t) for t in rows]
near_rows[0]["time"] = old + 0.00002
dump(near, near_rows)

print(f'one {track["id"]} {old:.6f} {old + 0.05:.6f}')
print(f'duplicate {track["id"]}')
print(f'near {track["id"]}')
print(f'median {len(rows)}')
print(f'missing {dropped}')
print(f'extra {ghost}')
PY
) || { echo "gate-drift: cannot build the changed references" >&2; exit 2; }
changes=${changes//$'\\r'/}  # Windows Python may print CRLF
one_desc=$(printf '%s\n' "$changes" | sed -n 's/^one //p')
median_laps=$(printf '%s\n' "$changes" | sed -n 's/^median //p')
missing_id=$(printf '%s\n' "$changes" | sed -n 's/^missing //p')
extra_id=$(printf '%s\n' "$changes" | sed -n 's/^extra //p')
dupe_id=$(printf '%s\n' "$changes" | sed -n 's/^duplicate //p')
near_id=$(printf '%s\n' "$changes" | sed -n 's/^near //p')

if result=$(check_pin "$pilot/test/fixture" 2>&1); then
  ok "committed reference and fixture match checksums.sha256"
else
  fail "checksum pin" "$result; update test/fixture/checksums.sha256 only for a deliberate change"
fi

# Control run: the unchanged reference must pass, or a non-zero exit below
# would prove nothing about the gate.
if "$bin" verify --fixture "$fixture" --laps "$laps" --out "$tmp/matched-report.json" \
  >"$tmp/matched.out" 2>&1; then
  if has_line "$tmp/matched.out" 'gate: PASS'; then
    ok "unchanged reference exits 0 and prints gate: PASS"
  else
    fail "unchanged reference" "exited 0 without printing 'gate: PASS'"
  fi
else
  fail "unchanged reference" "exited non-zero, so the drift runs below prove nothing"
fi

# Regenerated reference: built from the port's own solve, so every flying,
# standing and centre delta is exactly zero. That must fail: the JS tool does
# not agree to the last bit, so a perfect match means the reference came from
# the port and proves nothing about parity with the JS one.
# The control run writes the report this case needs. The liar self-check runs a
# fake binary that writes no report, so skip this case there; the cases above
# already prove the liar is rejected.
if [ -z "${GATE_DRIFT_NO_META:-}" ]; then
  make_ref "$tmp/matched-report.json" "$tmp/port-ref.json" \
    || { echo "gate-drift: cannot build a reference from the port" >&2; exit 2; }
  rc=0
  "$bin" verify --fixture "$fixture" --laps "$tmp/port-ref.json" >"$tmp/port.out" 2>&1 || rc=$?
  check_reject "reference built from the port's own times" "$rc" "$tmp/port.out" \
    '^reason: every delta is exactly zero'
  if has_line "$tmp/port.out" 'gate: FAIL'; then
    ok "reference built from the port prints gate: FAIL"
  else
    fail "reference built from the port" "did not print 'gate: FAIL'"
    tail -5 "$tmp/port.out" >&2
  fi
fi

# Max-gate drift: exactly one lap time changed.
rc=0
"$bin" verify --fixture "$fixture" --laps "$tmp/one-lap.json" >"$tmp/one-lap.out" 2>&1 || rc=$?
check_reject "one lap moved by 50 ms ($one_desc)" "$rc" "$tmp/one-lap.out" \
  '^reason: flying max drift .* is over the 1.00 ms gate$'
if has_line "$tmp/one-lap.out" 'gate: FAIL'; then
  ok "one lap moved by 50 ms prints gate: FAIL"
else
  fail "one lap moved by 50 ms" "did not print 'gate: FAIL'"
  tail -5 "$tmp/one-lap.out" >&2
fi

# Median-gate drift: every lap time moved by 0.5 ms. The report must show the
# median over its gate and the worst case still under the max gate, or this run
# would not prove that the median gate rejects drift on its own.
rc=0
"$bin" verify --fixture "$fixture" --laps "$tmp/median.json" --out "$tmp/median-report.json" \
  >"$tmp/median.out" 2>&1 || rc=$?
check_reject "all $median_laps laps moved by 0.5 ms" "$rc" "$tmp/median.out" \
  '^reason: flying median drift .* is over the 0.10 ms gate$'
if has_line "$tmp/median.out" 'gate: FAIL'; then
  ok "all laps moved by 0.5 ms prints gate: FAIL"
else
  fail "all laps moved by 0.5 ms" "did not print 'gate: FAIL'"
  tail -5 "$tmp/median.out" >&2
fi
if result=$("$python" - "$tmp/median-report.json" <<'PY'
import json, sys
with open(sys.argv[1], encoding="utf-8") as f:
    d = json.load(f)
med = d["median_fly"]
mx = d["max_fly"]
print(f'median {1000 * med:.3f} ms, max {1000 * mx:.3f} ms')
if d.get("gate") != "FAIL":
    raise SystemExit("report gate is not FAIL")
if med < 0.0001:
    raise SystemExit("median is not over its 0.1 ms gate")
if mx >= 0.001:
    raise SystemExit("max is over its 1 ms gate, so this is not a median-only failure")
PY
); then
  result=${result//$'\\r'/}
  ok "median gate rejects the drift on its own ($result)"
else
  fail "median gate" "$result"
fi

# Missing circuit: the reference no longer covers the fixture, so verify must
# fail and say which circuit it could not compare.
rc=0
"$bin" verify --fixture "$fixture" --laps "$tmp/missing.json" >"$tmp/missing.out" 2>&1 || rc=$?
check_reject "circuit $missing_id removed" "$rc" "$tmp/missing.out" \
  '^reason: a circuit could not be compared$'
if has_line "$tmp/missing.out" 'gate: FAIL'; then
  ok "circuit $missing_id removed prints gate: FAIL"
else
  fail "circuit removed" "did not print 'gate: FAIL'"
  tail -5 "$tmp/missing.out" >&2
fi
if has_text "$tmp/missing.out" "^$missing_id .*ERROR: track missing from perfect-laps.json"; then
  ok "circuit $missing_id removed is reported as a missing track"
else
  fail "circuit removed" "did not report '$missing_id' as a missing track"
  tail -5 "$tmp/missing.out" >&2
fi

# Extra circuit: the reference names a circuit the fixture does not have, so
# verify must fail and say that the circuit is not in the fixture.
rc=0
"$bin" verify --fixture "$fixture" --laps "$tmp/extra.json" >"$tmp/extra.out" 2>&1 || rc=$?
check_reject "extra circuit $extra_id" "$rc" "$tmp/extra.out" \
  '^reason: a circuit could not be compared$'
if has_line "$tmp/extra.out" 'gate: FAIL'; then
  ok "extra circuit $extra_id prints gate: FAIL"
else
  fail "extra circuit" "did not print 'gate: FAIL'"
  tail -5 "$tmp/extra.out" >&2
fi
if has_text "$tmp/extra.out" "reference circuit $extra_id is not in the fixture"; then
  ok "extra circuit $extra_id is reported as not in the fixture"
else
  fail "extra circuit" "did not report '$extra_id' as not in the fixture"
  tail -5 "$tmp/extra.out" >&2
fi

# Duplicate circuit: the reference names one circuit twice, with the same
# values. The map keeps only the last row, so without a check this would pass.
rc=0
"$bin" verify --fixture "$fixture" --laps "$tmp/duplicate.json" >"$tmp/duplicate.out" 2>&1 || rc=$?
check_reject "duplicate circuit $dupe_id" "$rc" "$tmp/duplicate.out" \
  '^reason: a circuit could not be compared$'
if has_line "$tmp/duplicate.out" 'gate: FAIL'; then
  ok "duplicate circuit $dupe_id prints gate: FAIL"
else
  fail "duplicate circuit" "did not print 'gate: FAIL'"
  tail -5 "$tmp/duplicate.out" >&2
fi
if has_text "$tmp/duplicate.out" "reference circuit $dupe_id has more than one row"; then
  ok "duplicate circuit $dupe_id is reported as listed more than once"
else
  fail "duplicate circuit" "did not report '$dupe_id' as listed more than once"
  tail -5 "$tmp/duplicate.out" >&2
fi

# Flying grip: the plan is solved at 1.2 of the lateral grip, so it asks for
# grip the car does not have. Only the flying-grip gate can reject it.
check_arm "flying grip over the limit (--lat-util 1.2)" "$fixture" grip --lat-util 1.2

# Corridor: every track in the copy is 1 m wide, narrower than twice the 0.55 m
# clearance. The line cannot keep the clearance from the walls, so only the
# corridor gate can reject this run.
if "$python" - "$fixture" "$tmp/narrow.bin" <<'PY'
import struct, sys
src, dst = sys.argv[1], sys.argv[2]
with open(src, "rb") as f:
    data = bytearray(f.read())
if data[:8] != b"R2WTRK1\0":
    raise SystemExit("fixture magic changed")
count = struct.unpack_from("<i", data, 8)[0]
off = 12
for _ in range(count):
    n = struct.unpack_from("<i", data, off + 64)[0]
    width = off + 180 + 16 * n  # after the x and y arrays
    for i in range(n):
        struct.pack_into("<d", data, width + 8 * i, 1.0)
    off += 180 + n * 32
with open(dst, "wb") as f:
    f.write(data)
PY
then
  check_arm "tracks narrower than the clearance" "$tmp/narrow.bin" corridor
else
  fail "tracks narrower than the clearance" "cannot write the narrow fixture copy"
fi

# The meta-checks run only in the outer run. The liar run re-enters this
# script with GATE_DRIFT_NO_META set, so it checks the drift cases and stops
# instead of recursing.
if [ -z "${GATE_DRIFT_NO_META:-}" ]; then
  # Gate limits: the drift cases above move a lap by fixed amounts, so they
  # still pass when the limits are widened. Read the limits the run was gated
  # with and require the documented values.
  if result=$("$python" - "$tmp/matched-report.json" 2>&1 <<'PY'
import json, sys
with open(sys.argv[1], encoding="utf-8") as f:
    d = json.load(f)
med, mx = d["gate_median"], d["gate_max"]
if med != 0.0001 or mx != 0.001:
    raise SystemExit(f"gate limits are median {med!r} s, max {mx!r} s; expected 0.0001 s and 0.001 s")
print("median 0.0001 s, max 0.001 s")
PY
  ); then
    result=${result//$'\r'/}
    ok "gate limits are 0.1 ms median and 1 ms max ($result)"
  else
    fail "gate limits" "$result; a wider gate would let real drift pass"
  fi

  # Near-miss drift: one lap moved by 0.02 ms, well inside both gates. It must
  # still pass, or the gate is too tight and rounding noise would fail runs.
  rc=0
  "$bin" verify --fixture "$fixture" --laps "$tmp/near.json" >"$tmp/near.out" 2>&1 || rc=$?
  if [ "$rc" -eq 0 ]; then
    ok "one lap moved by 0.02 ms ($near_id) still exits 0"
  else
    fail "one lap moved by 0.02 ms" "exited $rc; the gate rejects drift inside its own limit"
    tail -5 "$tmp/near.out" >&2
  fi
  if has_line "$tmp/near.out" 'gate: PASS'; then
    ok "one lap moved by 0.02 ms still prints gate: PASS"
  else
    fail "one lap moved by 0.02 ms" "did not print 'gate: PASS'"
    tail -5 "$tmp/near.out" >&2
  fi

  # Thread count: the same reference solved with one worker and with eight must
  # give the same medians and maxima, or the gate can fail at random.
  rc1=0
  "$bin" verify --fixture "$fixture" --laps "$laps" --jobs 1 --out "$tmp/jobs1.json" \
    >"$tmp/jobs1.out" 2>&1 || rc1=$?
  rc8=0
  "$bin" verify --fixture "$fixture" --laps "$laps" --jobs 8 --out "$tmp/jobs8.json" \
    >"$tmp/jobs8.out" 2>&1 || rc8=$?
  if [ "$rc1" -ne 0 ] || [ "$rc8" -ne 0 ]; then
    fail "thread count" "verify exited $rc1 at --jobs 1 and $rc8 at --jobs 8"
  elif result=$("$python" - "$tmp/jobs1.json" "$tmp/jobs8.json" <<'PY'
import json, sys
with open(sys.argv[1], encoding="utf-8") as f:
    one = json.load(f)
with open(sys.argv[2], encoding="utf-8") as f:
    eight = json.load(f)
for key in ("median_fly", "max_fly"):
    if one[key] != eight[key]:
        raise SystemExit(f"{key} differs: {one[key]!r} at --jobs 1, {eight[key]!r} at --jobs 8")
print(f'median {one["median_fly"]:.3e} s, max {one["max_fly"]:.3e} s')
PY
  ); then
    result=${result//$'\r'/}
    ok "medians and maxima match at --jobs 1 and --jobs 8 ($result)"
  else
    fail "thread count" "$result"
  fi

  # Plan report determinism: the per-circuit plan-invariants report has no
  # jobs or seconds field, so it can be compared byte for byte. It must not
  # depend on the thread count, or a parallel run could differ from a serial one.
  rc1=0
  bash "$script_dir/plan-invariants.sh" --bin "$bin" --json --jobs 1 \
    >"$tmp/plan-jobs1.json" 2>"$tmp/plan-jobs1.err" || rc1=$?
  rc8=0
  bash "$script_dir/plan-invariants.sh" --bin "$bin" --json --jobs 8 \
    >"$tmp/plan-jobs8.json" 2>"$tmp/plan-jobs8.err" || rc8=$?
  if [ "$rc1" -ne 0 ] || [ "$rc8" -ne 0 ]; then
    fail "plan thread count" "plan-invariants exited $rc1 at --jobs 1 and $rc8 at --jobs 8"
    tail -5 "$tmp/plan-jobs1.err" >&2
    tail -5 "$tmp/plan-jobs8.err" >&2
  elif cmp -s "$tmp/plan-jobs1.json" "$tmp/plan-jobs8.json"; then
    ok "plan reports are byte-identical at --jobs 1 and --jobs 8"
  else
    fail "plan thread count" "plan-invariants report differs between --jobs 1 and --jobs 8"
    diff "$tmp/plan-jobs1.json" "$tmp/plan-jobs8.json" | head -20 >&2
  fi

  # Repeated runs: a second run at the same thread count must give the same
  # bytes. The plan report is fully fixed, so it can be compared byte for byte.
  # The verify report carries the elapsed seconds, so compare every other field.
  rc=0
  bash "$script_dir/plan-invariants.sh" --bin "$bin" --json --jobs 8 \
    >"$tmp/plan-repeat.json" 2>"$tmp/plan-repeat.err" || rc=$?
  if [ "$rc" -ne 0 ]; then
    fail "plan repeated run" "plan-invariants exited $rc on the second run"
    tail -5 "$tmp/plan-repeat.err" >&2
  elif cmp -s "$tmp/plan-jobs8.json" "$tmp/plan-repeat.json"; then
    ok "plan reports are byte-identical on a repeated run"
  else
    fail "plan repeated run" "plan-invariants report differs between two runs at --jobs 8"
    diff "$tmp/plan-jobs8.json" "$tmp/plan-repeat.json" | head -20 >&2
  fi

  rc=0
  "$bin" verify --fixture "$fixture" --laps "$laps" --jobs 8 --out "$tmp/verify-repeat.json" \
    >"$tmp/verify-repeat.out" 2>&1 || rc=$?
  if [ "$rc" -ne 0 ]; then
    fail "verify repeated run" "verify exited $rc on the second run"
    tail -5 "$tmp/verify-repeat.out" >&2
  elif result=$("$python" - "$tmp/jobs8.json" "$tmp/verify-repeat.json" <<'PY'
import json, sys
with open(sys.argv[1], encoding="utf-8") as f:
    first = json.load(f)
with open(sys.argv[2], encoding="utf-8") as f:
    second = json.load(f)
for d in (first, second):
    d.pop("seconds", None)
if first != second:
    keys = sorted(k for k in set(first) | set(second) if first.get(k) != second.get(k))
    raise SystemExit("fields differ: " + ", ".join(keys))
print(f'{len(first["tracks"])} tracks, gate {first["gate"]}')
PY
  ); then
    result=${result//$'\r'/}
    ok "verify reports match on a repeated run, apart from the elapsed seconds ($result)"
  else
    fail "verify repeated run" "$result"
  fi

  # Liar: a fake binary that always exits 0 and prints "gate: PASS". This
  # script must reject it, or the checks above could all be passing by accident.
  liar=$tmp/liar
  printf '#!/usr/bin/env bash\necho "gate: PASS"\nexit 0\n' > "$liar"
  chmod +x "$liar" 2>/dev/null || true
  if [ ! -x "$liar" ]; then
    fail "liar binary" "cannot make $liar executable"
  else
    rc=0
    GATE_DRIFT_NO_META=1 bash "$script_dir/gate-drift.sh" --bin "$liar" \
      >"$tmp/liar.out" 2>&1 || rc=$?
    if [ "$rc" -eq 1 ]; then
      ok "liar binary that always passes is rejected (rc=$rc)"
    else
      fail "liar binary" "this script exited $rc against a binary that always passes; expected 1"
      tail -5 "$tmp/liar.out" >&2
    fi
  fi

  # Pin self-check: the pin check before the control run would prove nothing if
  # it passed a changed file. Copy the committed three into a temp root, change
  # one copy at a time, and require the pin check to fail and name that file.
  for kind in reference fixture manifest; do
    probe=$tmp/pin-$kind
    mkdir -p "$probe"
    cp "$fixture" "$probe/tracks.bin"
    cp "$laps" "$probe/perfect-laps.json"
    cp "$pilot/test/fixture/manifest.json" "$probe/manifest.json"
    if [ "$kind" = reference ]; then
      # A real change: the reference with one lap time moved by 50 ms.
      cp "$tmp/one-lap.json" "$probe/perfect-laps.json"
      changed_file=perfect-laps.json
    elif [ "$kind" = fixture ]; then
      # Any byte change breaks the hash, so flip the last fixture byte.
      "$python" - "$probe/tracks.bin" <<'PY'
import sys
with open(sys.argv[1], "rb") as f:
    data = bytearray(f.read())
data[-1] ^= 0xff
with open(sys.argv[1], "wb") as f:
    f.write(data)
PY
      changed_file=tracks.bin
    else
      # A real change: the manifest now claims one track fewer.
      "$python" - "$probe/manifest.json" <<'PY'
import sys
p = sys.argv[1]
with open(p, encoding="utf-8") as f:
    s = f.read()
with open(p, "w", encoding="utf-8", newline="\n") as f:
    f.write(s.replace('"tracks": 58', '"tracks": 57', 1))
PY
      changed_file=manifest.json
    fi
    rc=0
    result=$(check_pin "$probe" 2>&1) || rc=$?
    result=${result//$'\r'/}
    if [ "$rc" -ne 0 ] && printf '%s\n' "$result" | grep -Fq "$changed_file is"; then
      ok "checksum pin rejects a changed $kind ($changed_file)"
    else
      fail "checksum pin/$kind" "rc=$rc for a changed $changed_file: $result"
    fi
  done
fi

[ "$failed" -eq 0 ]
