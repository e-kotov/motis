#!/usr/bin/env bash
# Link launcher for motis-accessibility (CMake RULE_LAUNCH_LINK):
#   link_ext_last.sh ARCHIVE -- <link command>
# Moves ARCHIVE (the tool's additions, motis-accessibility-ext) from where
# CMake put it to the end of the link line, followed by every archive of the
# line again for its own references. Symbols main.cc uses are thus resolved,
# as before the additions existed, from the archives that come first; the
# additions' copies of shared template code are not chosen for main.cc.
set -euo pipefail
ext="$1"
shift
[ "$1" = "--" ] && shift
cmd=()
found=0
for a in "$@"; do
  if [ "$(basename -- "$a")" = "$(basename -- "$ext")" ]; then
    found=1
    continue
  fi
  cmd+=("$a")
done
if [ "$found" != 1 ]; then
  echo "link_ext_last.sh: $ext is not on the link line" >&2
  exit 1
fi
archives=()
for a in "${cmd[@]}"; do
  case "$a" in *.a) archives+=("$a") ;; esac
done
exec "${cmd[@]}" "$ext" "${archives[@]}"
