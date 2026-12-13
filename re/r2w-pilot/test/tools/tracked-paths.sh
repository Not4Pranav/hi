#!/usr/bin/env bash
# Forbidden-path guard: fail when a path that must stay out of git is tracked.
#
#   .browsers/     Chrome, fetched by test/tools/chrome-env.sh (~400 MB)
#   rare2win/      the untracked JS reference the port was made from
#
# Either one anywhere in the tree fails the check, so a copy at another level
# is caught too. `git ls-files` reads the index, so a path that is only added
# and not committed fails here as well.
#
# The check then proves it can fail: it builds a throwaway repo, commits one
# file under each forbidden path, and requires the check to reject that repo.
# A throwaway repo with only allowed files must still pass, so a check that
# rejects everything fails too.
#
#   test/tools/tracked-paths.sh [--repo <dir>]
#
# Exit 0 when every forbidden path is untracked and the self-checks pass, 1 on
# a forbidden path or a failed self-check, 2 on a usage or setup error.
set -uo pipefail

repo=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
while [ $# -gt 0 ]; do
  case $1 in
    --repo) repo=$2; shift 2 ;;
    -h|--help) sed -n '2,19p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "tracked-paths: unknown argument $1" >&2; exit 2 ;;
  esac
done

command -v git >/dev/null 2>&1 || { echo "tracked-paths: no git on PATH" >&2; exit 2; }
[ -d "$repo" ] || { echo "tracked-paths: no directory at $repo" >&2; exit 2; }
git -C "$repo" rev-parse --git-dir >/dev/null 2>&1 \
  || { echo "tracked-paths: $repo is not a git repository" >&2; exit 2; }

failed=0
fail() {
  echo "FAIL $1: $2" >&2
  failed=$((failed + 1))
  # Surface the case on the run page: the step log is not readable without
  # admin rights, and the case name plus message is what a reader needs.
  if [ -n "${GITHUB_ACTIONS:-}" ]; then echo "::error title=tracked-paths $1::$2"; fi
}
ok() { echo "ok   $1"; }

# check_repo <dir>: print every tracked path under a forbidden name, exit 1 if
# there is one. Quiet on a clean tree.
check_repo() {
  local dir=$1 bad=0 path
  while IFS= read -r -d '' path; do
    case $path in
      .browsers/*|*/.browsers/*|rare2win/*|*/rare2win/*)
        echo "  tracked: $path"
        bad=$((bad + 1))
        ;;
    esac
  done < <(git -C "$dir" ls-files -z)
  [ "$bad" -eq 0 ]
}

if bad=$(check_repo "$repo"); then
  ok "no .browsers/ or rare2win/ path is tracked in $repo"
else
  printf '%s\n' "$bad" >&2
  fail "forbidden path" "a .browsers/ or rare2win/ path is tracked; remove it and keep it ignored"
fi

# Self-check: a throwaway repo proves the check rejects a tracked forbidden
# path and accepts a clean tree.
tmp=$(mktemp -d "${TMPDIR:-/tmp}/r2w-tracked-paths.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

make_repo() {
  local dir=$1
  git -C "$dir" init -q || return 1
  git -C "$dir" -c user.name=guard -c user.email=guard@example.invalid \
    commit -q --allow-empty -m base || return 1
}

# A clean tree with a file that merely mentions the names must pass.
clean=$tmp/clean
mkdir -p "$clean" && make_repo "$clean" || { echo "tracked-paths: cannot build the clean repo" >&2; exit 2; }
printf 'Chromium lives in .browsers/ and the JS tool in rare2win/\n' > "$clean/notes.txt"
git -C "$clean" add notes.txt || { echo "tracked-paths: cannot stage in the clean repo" >&2; exit 2; }
git -C "$clean" -c user.name=guard -c user.email=guard@example.invalid \
  commit -q -m clean || { echo "tracked-paths: cannot commit in the clean repo" >&2; exit 2; }
if check_repo "$clean" >/dev/null 2>&1; then
  ok "self-check: a clean repo with allowed files passes"
else
  fail "self-check/clean" "the check rejects a repo with no forbidden path"
fi

# One repo per forbidden path, each with that path committed.
for kind in browsers rare2win; do
  probe=$tmp/$kind
  mkdir -p "$probe" && make_repo "$probe" || { echo "tracked-paths: cannot build the $kind repo" >&2; exit 2; }
  if [ "$kind" = browsers ]; then
    mkdir -p "$probe/.browsers/chrome"
    printf 'binary\n' > "$probe/.browsers/chrome/chrome"
    want=.browsers/chrome/chrome
  else
    mkdir -p "$probe/rare2win/sim"
    printf 'code\n' > "$probe/rare2win/sim/lap.mjs"
    want=rare2win/sim/lap.mjs
  fi
  git -C "$probe" add -A || { echo "tracked-paths: cannot stage in the $kind repo" >&2; exit 2; }
  git -C "$probe" -c user.name=guard -c user.email=guard@example.invalid \
    commit -q -m "$kind" || { echo "tracked-paths: cannot commit in the $kind repo" >&2; exit 2; }
  rc=0
  result=$(check_repo "$probe" 2>&1) || rc=$?
  result=${result//$'\r'/}
  if [ "$rc" -eq 1 ] && printf '%s\n' "$result" | grep -Fq "tracked: $want"; then
    ok "self-check: a tracked $want is rejected"
  else
    fail "self-check/$kind" "rc=$rc for a tracked $want: $result"
  fi
done

[ "$failed" -eq 0 ]
