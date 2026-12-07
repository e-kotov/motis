#!/usr/bin/env bash
# Link launcher (CMake RULE_LAUNCH_LINK):
#   link_last.sh ARCHIVE... -- <link command>
# Moves each ARCHIVE (by file name) from where CMake put it to the end of the
# link line, in the given order, followed by every other archive of the line
# again for the moved archives' own references. Symbols the executable's
# objects and the earlier archives use are thus resolved, as without the moved
# archives, from the archives that come first; the moved archives' copies of
# shared template code are not chosen for them.
# Response files (@FILE arguments, as Ninja writes with
# CMAKE_NINJA_FORCE_RESPONSE_FILE or for long lines) are expanded first, so
# archives listed there are found and moved too; the expanded line is run
# directly. Each ARCHIVE must occur exactly once, or the link fails.
set -euo pipefail
last=()
while [ $# -gt 0 ] && [ "$1" != "--" ]; do
  last+=("$1")
  shift
done
[ "${1:-}" = "--" ] || { echo "link_last.sh: missing --" >&2; exit 1; }
shift
args=()
for a in "$@"; do
  if [[ $a == @* && -f ${a#@} ]]; then
    # the GCC/libiberty response-file syntax: whitespace-separated, with
    # single and double quotes and backslash escapes (as xargs parses it)
    mapfile -d '' -t toks < <(xargs -r printf '%s\0' < "${a#@}")
    args+=("${toks[@]}")
  else
    args+=("$a")
  fi
done
cmd=()
moved=()
for a in "${args[@]}"; do
  hit=0
  for l in "${last[@]}"; do
    if [ "$(basename -- "$a")" = "$l" ]; then
      hit=1
      moved+=("$a")
      break
    fi
  done
  [ "$hit" = 1 ] || cmd+=("$a")
done
ordered=()
for l in "${last[@]}"; do
  found=()
  for a in "${moved[@]}"; do
    [ "$(basename -- "$a")" = "$l" ] && found+=("$a")
  done
  if [ "${#found[@]}" != 1 ]; then
    echo "link_last.sh: $l occurs ${#found[@]} times on the link line (expected 1)" >&2
    exit 1
  fi
  ordered+=("${found[0]}")
done
archives=()
for a in "${cmd[@]}"; do
  case "$a" in *.a) archives+=("$a") ;; esac
done
exec "${cmd[@]}" "${ordered[@]}" "${archives[@]}"
