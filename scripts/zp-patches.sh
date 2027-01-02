#!/usr/bin/env bash
# Apply / revert / check our patches against submodules we have no fork of.
# Changes to zynq-parrot itself are commits on its koibl branch instead
# (docs/bringup.md, "Changing zynq-parrot").
#
#   scripts/zp-patches.sh apply   # before building
#   scripts/zp-patches.sh revert  # leaves the submodules clean again
#   scripts/zp-patches.sh status
#
# Layout: patches/<path-of-submodule-relative-to-repo>/NNNN-*.patch, made with
# paths relative to that submodule's root (git diff style a/ b/ prefixes).
# Never commit a submodule's patched files: its parent records the upstream
# commit.
set -euo pipefail
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cmd="${1:-status}"

mapfile -t patches < <(cd "$REPO/patches" && find . -name '*.patch' | sort)
for p in "${patches[@]}"; do
  p="${p#./}"
  sub="$(dirname "$p")"
  dir="$REPO/$sub"
  file="$REPO/patches/$p"
  # patches/replicant is for build/replicant's clone (scripts/hb-multicell.sh setup)
  [[ -d "$dir" ]] || continue
  if git -C "$dir" apply --check --reverse "$file" 2>/dev/null; then state=applied
  elif git -C "$dir" apply --check "$file" 2>/dev/null; then state=unapplied
  else state=CONFLICT; fi
  case "$cmd" in
    status) echo "$state  $p" ;;
    apply)
      if [[ $state == unapplied ]]; then git -C "$dir" apply "$file"; echo "applied  $p"
      elif [[ $state == applied ]]; then echo "already  $p"
      else echo "CONFLICT $p" >&2; exit 1; fi ;;
    revert)
      if [[ $state == applied ]]; then git -C "$dir" apply --reverse "$file"; echo "reverted $p"
      elif [[ $state == unapplied ]]; then echo "clean    $p"
      else echo "CONFLICT $p" >&2; exit 1; fi ;;
    *) echo "usage: $0 apply|revert|status" >&2; exit 2 ;;
  esac
done
