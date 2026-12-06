#!/usr/bin/env bash
# Regression sweep for the reserve clamp: every circuit in the fixture must
# clamp a deliberately huge --reserve to a feasible offset and say so, instead
# of throwing or collapsing the corridor. Run it after any change to the
# solver's reserve handling:
#
#   test/tools/reserve-sweep.sh [--bin build/r2w_pilot] \
#                               [--fixture test/fixture/tracks.bin] \
#                               [--reserve 1000] [--json]
#
# One `drive --plan` per circuit, offline (no browser, no game session). Each
# run must exit 0, print exactly one clamp message naming the applied offset,
# keep the line inside the corridor and write nothing to stderr. Every failure
# is reported with the circuit's own log lines and the run exits nonzero.
#
# With --json, a single machine-readable document is written to stdout (progress
# and diagnostics go to stderr); the exit code is 0 on a full pass, 1 on any
# failure, 2 on a usage or setup error.
#
# The circuit list comes from `presets --fixture`, which covers rows and the
# no-row fallbacks alike, and its count is checked against the coverage total so
# a parsing drift cannot quietly sweep fewer tracks than the fixture holds.
set -euo pipefail

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
pilot=$(cd "$script_dir/../.." && pwd)
bin=$pilot/build/r2w_pilot
fixture=test/fixture/tracks.bin
reserve=1000
json=0

while [ $# -gt 0 ]; do
  case $1 in
    --bin) bin=$2; shift 2 ;;
    --fixture) fixture=$2; shift 2 ;;
    --reserve) reserve=$2; shift 2 ;;
    --json) json=1; shift ;;
    -h|--help) sed -n '2,22p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "reserve-sweep: unknown argument $1" >&2; exit 2 ;;
  esac
done

if [ "$json" -eq 1 ]; then exec 3>&2; else exec 3>&1; fi

json_str() { printf '"%s"' "$(printf '%s' "$1" | sed 's/\\/\\\\/g; s/"/\\"/g')"; }

die() {
  if [ "$json" -eq 1 ]; then printf '{"ok":false,"error":%s}\n' "$(json_str "$1")"; fi
  echo "reserve-sweep: $1" >&2
  exit 2
}

[ -x "$bin" ] || die "no binary at $bin (run ./build.sh first)"
cd "$pilot"
[ -f "$fixture" ] || die "no fixture at $fixture"

# The clamp message prints the asked reserve with two decimals; reject non-positive
# (or non-numeric) input up front.
if ! asked=$(awk -v r="$reserve" 'BEGIN { if (r + 0 <= 0) exit 1; printf "%.2f", r }'); then
  die "--reserve must be a positive number, got '$reserve'"
fi

tmp=$(mktemp -d "${TMPDIR:-/tmp}/r2w-reserve-sweep.XXXXXX")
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

echo "reserve-sweep: $count circuits, --reserve $asked m (clamp expected on every one)" >&3

failed=0
results_file=$tmp/results.jsonl
: > "$results_file"

for id in $ids; do
  log=$tmp/$id.log
  err=$tmp/$id.err
  rc=0
  "$bin" drive --plan --fixture "$fixture" --track "$id" --reserve "$reserve" \
    >"$log" 2>"$err" || rc=$?

  problems=""
  msg=$(grep -F -c "reserve $asked m is wider than the corridor allows" "$log" || true)
  [ "$msg" -eq 1 ] || problems+="clamp messages $msg (want 1); "
  grep -q 'inside corridor: yes' "$log" || problems+='line outside corridor; '
  if [ -s "$err" ]; then
    problems+="stderr: $(head -1 "$err"); "
  fi

  applied=$(sed -n 's/.*widest offset that fits, \([0-9][0-9.]*\) m.*/\1/p' "$log")
  if [ -z "$applied" ]; then
    problems+='no applied offset in the clamp message; '
  elif ! awk -v v="$applied" 'BEGIN { exit !(v + 0 > 0) }'; then
    problems+="applied offset $applied is not positive; "
  fi
  if [ "$rc" -ne 0 ]; then
    problems="exit $rc; $problems"
  fi

  if [ -n "$problems" ]; then
    failed=$((failed + 1))
    printf 'FAIL %s: %s\n' "$id" "${problems%; }" >&3
    sed -n '/reserve .* is wider than the corridor allows/p; /inside corridor/p' \
      "$log" | sed 's/^/     | /' >&3
    printf '{"track":%s,"ok":false,"applied":%s,"problems":%s}\n' \
      "$(json_str "$id")" \
      "$([ -n "$applied" ] && printf '%s' "$applied" || printf 'null')" \
      "$(json_str "${problems%; }")" >> "$results_file"
  else
    printf 'ok   %-24s clamped to %s m\n' "$id" "$applied" >&3
    printf '{"track":%s,"ok":true,"applied":%s,"problems":null}\n' \
      "$(json_str "$id")" "$applied" >> "$results_file"
  fi
done

if [ "$json" -eq 1 ]; then
  # Assemble the single JSON document on stdout.
  printf '{\n  "ok": %s,\n  "circuits": %d,\n  "failed": %d,\n  "reserve": %s,\n  "results": [' \
    "$([ "$failed" -eq 0 ] && echo true || echo false)" "$count" "$failed" "$asked"
  first=1
  while IFS= read -r line; do
    if [ "$first" -eq 1 ]; then first=0; else printf ','; fi
    printf '\n    %s' "$line"
  done < "$results_file"
  printf '\n  ]\n}\n'
fi

if [ "$failed" -ne 0 ]; then
  echo "reserve-sweep: $failed/$count circuits failed" >&2
  exit 1
fi
if [ "$json" -eq 0 ]; then
  echo "reserve-sweep: $count/$count circuits clamped --reserve $asked m instead of throwing" >&3
fi
exit 0