#!/usr/bin/env bash
# Restore the Chrome run environment for `r2w_pilot drive` on a cloud VM with
# no root and no package lists:
#
#   source test/tools/chrome-env.sh
#   ./build/r2w_pilot drive --url https://race2win.xyz/game --track palmgrove-kart \
#       --laps 1 --no-sandbox --chrome "$R2W_CHROME" --out build/drive.json > build/drive.log 2>&1
#
# It pulls Chrome's shared-library closure -- plus the fonts fontconfig needs for
# a non-blank render -- into a private prefix with test/tools/fetch-libs.py,
# writes a fontconfig pointing at that prefix, sets the downloaded binary's exec
# bits and exports LD_LIBRARY_PATH, FONTCONFIG_FILE and R2W_CHROME.
#
# Sourcing it keeps those exports in the calling shell; running it only sets up
# the files. Everything lands in /tmp, which a workspace restore does not keep,
# so this is the first thing to run after one.
#
# Sourcing is idempotent: the marker fetch-libs.py writes only after a complete
# extraction is the fetch gate, re-sourcing does not stack LD_LIBRARY_PATH, and
# if Chrome cannot start from the prefix the marker is cleared so the next
# source refetches. A failed setup returns nonzero without exporting anything.

_r2w_chrome_env() {
  local here pilot root prefix fonts chrome_dir b filtered_ld _e version lib_path
  local -a _ld_entries

  here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
  pilot=$(cd "$here/../.." && pwd)
  root=$(cd "$pilot/../.." && pwd)

  R2W_LIBS=${R2W_LIBS:-/tmp/r2wlibs}
  R2W_LIBS=${R2W_LIBS%/}
  export R2W_LIBS  # fetch-libs.py reads the prefix from here
  prefix=$R2W_LIBS/root
  fonts=/tmp/fonts

  # The marker is written only after fetch-libs.py extracts the whole closure,
  # so a prefix left by an interrupted run is fetched again rather than trusted.
  # The libnss3 probe catches a marker that outlived its files.
  if [ ! -f "$prefix/.r2w-ready" ] || [ ! -e "$prefix/usr/lib/x86_64-linux-gnu/libnss3.so" ]; then
    echo "chrome-env: fetching Chrome's library closure into $prefix" >&2
    if ! python3 "$here/fetch-libs.py" \
         fonts-dejavu-core fontconfig fontconfig-config libglib2.0-0t64 >&2; then
      echo "chrome-env: fetch-libs.py failed; prefix is incomplete" >&2
      return 1
    fi
  fi

  # Chrome asks fontconfig for a system config; without fonts it renders blank
  # pages, which every text-based selector in the mapper depends on.
  mkdir -p "$fonts/cache" || return 1
  cat > "$fonts/fonts.conf" <<EOF || return 1
<?xml version="1.0"?>
<!DOCTYPE fontconfig SYSTEM "fonts.dtd">
<fontconfig>
 <dir>$prefix/usr/share/fonts</dir>
 <cachedir>$fonts/cache</cachedir>
</fontconfig>
EOF

  if [ -z "${R2W_CHROME:-}" ] || [ ! -e "$R2W_CHROME" ]; then
    R2W_CHROME=$(ls -d "$root"/.browsers/chrome/*/chrome-linux64/chrome 2>/dev/null | sort -V | tail -1 || true)
  fi
  if [ -z "${R2W_CHROME:-}" ] || [ ! -e "$R2W_CHROME" ]; then
    echo "chrome-env: no chrome binary found under $root/.browsers/chrome (set R2W_CHROME)" >&2
    return 1
  fi

  chrome_dir=$(dirname "$R2W_CHROME")
  for b in "$R2W_CHROME" "$chrome_dir/chrome_crashpad_handler" "$chrome_dir/chrome_sandbox"; do
    [ -e "$b" ] && chmod +x "$b"
  done

  # Re-sourcing must not stack duplicate prefix entries in LD_LIBRARY_PATH.
  filtered_ld=""
  IFS=':' read -ra _ld_entries <<< "${LD_LIBRARY_PATH:-}"
  for _e in "${_ld_entries[@]}"; do
    [ -z "$_e" ] && continue
    case "$_e" in "$prefix"*) continue ;; esac
    filtered_ld="${filtered_ld:+$filtered_ld:}$_e"
  done
  lib_path="$prefix/usr/lib/x86_64-linux-gnu:$prefix/lib/x86_64-linux-gnu${filtered_ld:+:$filtered_ld}"

  # Verify before exporting so a failed run leaves the caller's environment
  # untouched instead of pointing it at a broken prefix.
  if version=$(LD_LIBRARY_PATH="$lib_path" "$R2W_CHROME" --version 2>/dev/null); then
    export LD_LIBRARY_PATH="$lib_path"
    export FONTCONFIG_FILE="$fonts/fonts.conf"
    export R2W_CHROME
    echo "chrome-env: $version"
    return 0
  fi

  # Chrome will not start from this prefix. Clear the marker so the next source
  # refetches instead of trusting it again, and leave the environment untouched.
  rm -f "$prefix/.r2w-ready"
  echo "chrome-env: chrome did not start with $prefix; re-source to refetch" >&2
  return 1
}

if [ "${BASH_SOURCE[0]}" = "$0" ]; then
  _r2w_chrome_env
  exit $?
fi

_r2w_chrome_env
