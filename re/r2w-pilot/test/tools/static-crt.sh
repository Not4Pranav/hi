#!/usr/bin/env bash
# Static CRT check for the shipped Windows exe: dumpbin /dependents must not
# list the dynamic CRT DLLs, so the binary stays statically linked (/MT).
#
#   test/tools/static-crt.sh [--bin build/r2w_pilot.exe]
#
# Exit 0 on a full pass, 1 on any failure, 2 on a usage or setup error.
set -uo pipefail

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
pilot=$(cd "$script_dir/../.." && pwd)
bin=$pilot/build/r2w_pilot.exe

while [ $# -gt 0 ]; do
  case $1 in
    --bin) bin=$2; shift 2 ;;
    -h|--help) sed -n '2,12p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "static-crt: unknown argument $1" >&2; exit 2 ;;
  esac
done

dumpbin=$(command -v dumpbin 2>/dev/null || command -v dumpbin.exe 2>/dev/null || true)
if [ -z "$dumpbin" ]; then
  # Fall back to a common MSVC install location when PATH was not set up.
  for cand in \
    "/c/Program Files/Microsoft Visual Studio"/*/VC/Tools/MSVC/*/bin/Hostx64/x64/dumpbin.exe \
    "/c/Program Files (x86)/Microsoft Visual Studio"/*/VC/Tools/MSVC/*/bin/Hostx64/x64/dumpbin.exe; do
    if [ -x "$cand" ]; then dumpbin=$cand; break; fi
  done
fi
[ -n "$dumpbin" ] || { echo "static-crt: dumpbin not found on PATH" >&2; exit 2; }
[ -f "$bin" ] || { echo "static-crt: no binary at $bin (run build.bat first)" >&2; exit 2; }

tmp=$(mktemp -d "${TMPDIR:-/tmp}/r2w-static-crt.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

out=$tmp/deps.txt
if ! "$dumpbin" /dependents "$bin" >"$out" 2>"$tmp/err.txt"; then
  echo "static-crt: dumpbin failed (rc=$?)" >&2
  cat "$tmp/err.txt" >&2
  cat "$out" >&2
  exit 2
fi

failed=0
# Forbidden dynamic CRT imports. Match case-insensitively as a word boundary
# so a name like "VCRUNTIME140.dll" still trips the check.
forbidden="VCRUNTIME140|MSVCP140|ucrtbase"
hits=$(tr -d '\r' < "$out" | grep -iE "$forbidden" || true)
if [ -n "$hits" ]; then
  echo "FAIL static CRT: dynamic CRT import found:" >&2
  printf '%s\n' "$hits" >&2
  failed=1
else
  echo "ok   no VCRUNTIME140, MSVCP140 or ucrtbase import"
fi

# Sanity: dumpbin must actually have reported dependencies, so an empty or
# failed parse cannot pass as "static".
if ! grep -qi "dependencies" "$out" 2>/dev/null; then
  echo "FAIL static CRT: dumpbin output has no dependency list" >&2
  failed=1
fi

if [ "$failed" -ne 0 ]; then
  echo "----- dumpbin output -----" >&2
  cat "$out" >&2
  exit 1
fi
exit 0
