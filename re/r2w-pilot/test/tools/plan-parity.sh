#!/usr/bin/env bash
# Cross-compiler parity check for the plan-invariant sweep.
#
# The Linux job audits a g++ build; the Windows job audits the MSVC x64 binary
# that ships. Both solve the same fixture with the same solver, so their per-node
# grip numbers must agree: if the shipped exe solves a different plan, the Linux
# invariant sweep says nothing about what users actually run.
#
#   test/tools/plan-parity.sh --linux <linux.json> --windows <windows.json> \
#                             [--tol 1e-4] [--lap-tol 1e-3] [--json] \
#                             [--summary <file.md>]
#
# --summary writes the max-delta table and the node-index tie count to that
# file as markdown, appending to it. In CI pass $GITHUB_STEP_SUMMARY, so drift
# inside the tolerance is visible on the run page without opening the log.
#
# Both inputs are `plan-invariants.sh --json` reports. Each circuit's worst-node
# utilisation, that node's cap and the lap-wide utilisation fraction must agree
# within --tol (absolute), and its standing lap time within --lap-tol seconds.
# The grip fractions often sit exactly at a cap, so the lap time is the value
# that shows a slow solver difference those fractions cannot. A circuit that
# names a different node with the same numbers is allowed and counted: the
# fixture has many nodes at the same cap.
#
# Exit 0 when the two reports agree on every circuit, 1 on any difference or a
# sweep that did not pass, 2 on a usage or setup error.
set -euo pipefail

linux=
windows=
tol=1e-4
lap_tol=1e-3
json=0
summary=

while [ $# -gt 0 ]; do
  case $1 in
    --linux) linux=$2; shift 2 ;;
    --windows) windows=$2; shift 2 ;;
    --tol) tol=$2; shift 2 ;;
    --lap-tol) lap_tol=$2; shift 2 ;;
    --json) json=1; shift ;;
    --summary) summary=$2; shift 2 ;;
    -h|--help) sed -n '2,26p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "plan-parity: unknown argument $1" >&2; exit 2 ;;
  esac
done

[ -n "$linux" ] || { echo "plan-parity: --linux <report.json> is required" >&2; exit 2; }
[ -n "$windows" ] || { echo "plan-parity: --windows <report.json> is required" >&2; exit 2; }

python=$(command -v python3 || command -v python || true)
[ -n "$python" ] || { echo "plan-parity: no python3 or python on PATH" >&2; exit 2; }

exec "$python" - "$linux" "$windows" "$tol" "$lap_tol" "$json" "$summary" <<'PY'
import json
import math
import sys

linux_path, win_path, tol_arg, lap_tol_arg, json_mode, summary_path = (
    sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4], sys.argv[5] == "1",
    sys.argv[6])


def report_error(msg):
    if json_mode:
        print(json.dumps({"ok": False, "error": msg}, sort_keys=True))
    print("plan-parity: " + msg, file=sys.stderr)
    raise SystemExit(2)


def tolerance(arg, name):
    try:
        value = float(arg)
    except ValueError:
        report_error("%s must be a number, got %r" % (name, arg))
    if not math.isfinite(value) or value < 0:
        report_error("%s must be a finite, non-negative number" % name)
    return value


tol = tolerance(tol_arg, "--tol")
lap_tol = tolerance(lap_tol_arg, "--lap-tol")


def load(path, label):
    try:
        with open(path, "r") as f:
            doc = json.load(f)
    except OSError as e:
        report_error("cannot read the %s report %s: %s" % (label, path, e))
    except ValueError as e:
        report_error("the %s report %s is not JSON: %s" % (label, path, e))
    if not isinstance(doc, dict) or not isinstance(doc.get("results"), list):
        report_error("the %s report %s has no results list" % (label, path))
    rows = {}
    for row in doc["results"]:
        if not isinstance(row, dict) or not isinstance(row.get("track"), str):
            report_error("the %s report has a row without a track id" % label)
        if row["track"] in rows:
            report_error("the %s report lists %s twice" % (label, row["track"]))
        rows[row["track"]] = row
    return doc, rows


linux_doc, linux_rows = load(linux_path, "linux")
windows_doc, windows_rows = load(win_path, "windows")

# (field, tolerance, unit). The grip fractions are dimensionless; lap time is
# seconds and needs its own, larger tolerance.
CHECKS = (("worstNodeUtil", tol, ""), ("worstNodeCap", tol, ""),
          ("maxUtilFrac", tol, ""), ("lapTime", lap_tol, " s"))
failures = []
max_delta = {field: (0.0, "") for field, _, _ in CHECKS}
node_ties = 0


def fail(msg):
    failures.append(msg)


def number(row, field, label):
    audit = row.get("audit")
    if not isinstance(audit, dict):
        fail("%s: %s has no audit block" % (label, row["track"]))
        return None
    v = audit.get(field)
    if not isinstance(v, (int, float)) or isinstance(v, bool) or not math.isfinite(v):
        fail("%s: %s has no finite %s" % (label, row["track"], field))
        return None
    return float(v)


for label, doc in (("linux", linux_doc), ("windows", windows_doc)):
    if doc.get("ok") is not True:
        fail("%s sweep did not pass (%r of %r circuits failed)"
             % (label, doc.get("failed"), doc.get("circuits")))
    if doc.get("circuits") != len(doc["results"]):
        fail("%s report counts %r circuits but lists %d rows"
             % (label, doc.get("circuits"), len(doc["results"])))

for track in sorted(set(linux_rows) | set(windows_rows)):
    left = linux_rows.get(track)
    right = windows_rows.get(track)
    if left is None:
        fail("%s is only in the windows report" % track)
        continue
    if right is None:
        fail("%s is only in the linux report" % track)
        continue

    bad = False
    for label, row in (("linux", left), ("windows", right)):
        if row.get("ok") is not True:
            fail("%s: %s did not pass (%s)" % (label, track, row.get("problems") or "no detail"))
            bad = True
    if bad:
        continue

    for field, field_tol, unit in CHECKS:
        a = number(left, field, "linux")
        b = number(right, field, "windows")
        if a is None or b is None:
            bad = True
            continue
        delta = abs(a - b)
        if delta > max_delta[field][0]:
            max_delta[field] = (delta, track)
        if delta > field_tol:
            bad = True
            fail("%s: %s linux %.6f%s vs windows %.6f%s (|delta| %.6f > tol %.6f)"
                 % (track, field, a, unit, b, unit, delta, field_tol))
    if bad:
        continue

    if left["audit"].get("worstNode") != right["audit"].get("worstNode"):
        node_ties += 1

outcome = {
    "ok": not failures,
    "circuits": len(set(linux_rows) | set(windows_rows)),
    "tolerance": tol,
    "lapTolerance": lap_tol,
    "maxDelta": {field: max_delta[field][0] for field, _, _ in CHECKS},
    "nodeIndexTies": node_ties,
    "failures": failures,
}


def write_summary():
    # Markdown for $GITHUB_STEP_SUMMARY: the same digits the log prints, so a
    # drift that stays inside the tolerance is visible on the run page.
    lines = ["### Plan parity: Linux (g++) vs Windows (MSVC)", "",
             "| field | max abs delta | tolerance | circuit |",
             "| --- | --- | --- | --- |"]
    for field, field_tol, unit in CHECKS:
        delta, track = max_delta[field]
        lines.append("| `%s` | %.6f%s | %g%s | %s |"
                     % (field, delta, unit, field_tol, unit, track or "-"))
    lines.append("")
    if failures:
        lines.append("**FAIL**: %d problem(s) across %d circuits"
                     % (len(failures), outcome["circuits"]))
        lines.extend("- " + msg for msg in failures)
    else:
        lines.append("%d circuits agree within %g (lap within %g s)."
                     % (outcome["circuits"], tol, lap_tol))
    lines.append("")
    lines.append("%d circuit(s) name a different worst node with the same numbers."
                 % node_ties)
    try:
        with open(summary_path, "a") as f:
            f.write("\n".join(lines) + "\n")
    except OSError as e:
        print("plan-parity: cannot write the summary %s: %s"
              % (summary_path, e), file=sys.stderr)

if json_mode:
    print(json.dumps(outcome, indent=2, sort_keys=True))
else:
    for field, field_tol, unit in CHECKS:
        delta, track = max_delta[field]
        where = " at " + track if track else ""
        print("ok   %-14s max |delta| %.6f%s (tol %.6g)%s"
              % (field, delta, unit, field_tol, where))
    if node_ties:
        print("note %d circuit(s) name a different worst node with the same numbers" % node_ties)

if summary_path:
    write_summary()

if failures:
    for msg in failures:
        print("FAIL " + msg, file=sys.stderr)
    print("plan-parity: %d problem(s) across %d circuits (tolerance %g, lap %g s)"
          % (len(failures), outcome["circuits"], tol, lap_tol), file=sys.stderr)
    raise SystemExit(1)

if not json_mode:
    print("plan-parity: %d circuits agree within %g (lap within %g s)"
          % (outcome["circuits"], tol, lap_tol))
PY
