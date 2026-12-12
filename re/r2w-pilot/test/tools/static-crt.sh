#!/usr/bin/env bash
# Static CRT check for the shipped Windows exe: dumpbin /dependents must not
# list the dynamic CRT DLLs, so the binary stays statically linked (/MT).
#
#   test/tools/static-crt.sh [--bin build/r2w_pilot.exe]
#
# Exit 0 on a full pass, 1 on any failure, 2 on a usage or setup error.
set -uo pipefail
# Git Bash (MSYS) rewrites arguments that start with / into Windows paths,
# which would turn /dependents into a file path. Disable that conversion.
export MSYS_NO_PATHCONV=1
export MSYS2_ARG_CONV_EXCL='*'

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

fail_setup() {
  echo "static-crt: $1" >&2
  if [ -n "${GITHUB_ACTIONS:-}" ]; then echo "::error title=static-crt::$1"; fi
  exit 2
}

dumpbin=""
# 1. PATH lookup (ilammy/msvc-dev-cmd puts dumpbin on PATH).
for name in dumpbin dumpbin.exe; do
  if cand=$(command -v "$name" 2>/dev/null) && [ -n "$cand" ]; then dumpbin=$cand; break; fi
done

# 2. vswhere, if present.
if [ -z "$dumpbin" ]; then
  for vswhere in \
    "/c/Program Files (x86)/Microsoft Visual Studio/Installer/vswhere.exe" \
    "/c/Program Files/Microsoft Visual Studio/Installer/vswhere.exe"; do
    if [ -x "$vswhere" ]; then
      vsdir=$("$vswhere" -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2>/dev/null | tr -d '\r')
      if [ -n "$vsdir" ]; then
        cand=$(find "$vsdir" -name dumpbin.exe -type f 2>/dev/null | head -1)
        if [ -n "$cand" ] && [ -x "$cand" ]; then dumpbin=$cand; break; fi
      fi
    fi
  done
fi

# 3. Common install locations.
if [ -z "$dumpbin" ]; then
  for cand in \
    /c/Program\ Files/Microsoft\ Visual\ Studio/*/VC/Tools/MSVC/*/bin/Hostx64/x64/dumpbin.exe \
    /c/Program\ Files\ \(x86\)/Microsoft\ Visual\ Studio/*/VC/Tools/MSVC/*/bin/Hostx64/x64/dumpbin.exe; do
    if [ -x "$cand" ]; then dumpbin=$cand; break; fi
  done
fi

[ -n "$dumpbin" ] || fail_setup "dumpbin not found on PATH or in a Visual Studio install"
[ -f "$bin" ] || fail_setup "no binary at $bin (run build.bat first)"

tmp=$(mktemp -d "${TMPDIR:-/tmp}/r2w-static-crt.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

out=$tmp/deps.txt
# dumpbin needs its own directory on PATH for mspdb*.dll and friends.
export PATH="$(dirname "$dumpbin"):$PATH"
rc=0
"$dumpbin" /dependents "$bin" >"$out" 2>&1 || rc=$?
if [ "$rc" -ne 0 ]; then
  msg="dumpbin exited $rc on $bin"
  echo "static-crt: $msg" >&2
  cat "$out" >&2
  # Surface the tool output in the run annotations, since the step log is
  # not readable without admin rights.
  if [ -n "${GITHUB_ACTIONS:-}" ]; then
    while IFS= read -r line; do
    [ -n "$line" ] && echo "::warning title=static-crt::$line"
  done < "$out"
  echo "::error title=static-crt::$msg"
  fi
  exit 2
fi

failed=0
forbidden_hits=$(tr -d '\r' < "$out" | grep -iE 'VCRUNTIME140|MSVCP140|ucrtbase' || true)
if [ -n "$forbidden_hits" ]; then
  echo "FAIL static CRT: dynamic CRT import found:" >&2
  printf '%s\n' "$forbidden_hits" >&2
  failed=1
else
  echo "ok   no VCRUNTIME140, MSVCP140 or ucrtbase import"
fi

if ! tr -d '\r' < "$out" | grep -qi 'dependenc'; then
  msg="dumpbin output has no dependency list"
  echo "FAIL static CRT: $msg" >&2
  cat "$out" >&2
  failed=1
  if [ -n "${GITHUB_ACTIONS:-}" ]; then echo "::error title=static-crt::$msg"; fi
fi

if [ "$failed" -ne 0 ]; then
  exit 1
fi
exit 0
