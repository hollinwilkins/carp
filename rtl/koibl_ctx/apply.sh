#!/usr/bin/env bash
# Put the hardware contexts (docs/research/r19-one-cycle-scheduling.md, design
# D) into a zynq-parrot tree, or take them out:
#   rtl/koibl_ctx/apply.sh apply|revert ZYNQ_PARROT_DIR
# Not one of patches/: the stock machine stays the default. Use a copy of the
# submodule (rsync), not the submodule itself.
set -euo pipefail
D="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ZP="$(cd "${2:?apply|revert ZYNQ_PARROT_DIR}" && pwd)"
MC="$ZP/import/bsg_manycore"
one() {   # DIR PATCH
    case "$cmd" in
        apply)  if patch -d "$1" -p1 -R -s -f --dry-run < "$2" >/dev/null 2>&1; then echo "already  $(basename "$2")"
                else patch -d "$1" -p1 -s < "$2"; echo "applied  $(basename "$2")"; fi ;;
        revert) patch -d "$1" -p1 -R -s < "$2"; echo "reverted $(basename "$2")" ;;
        *) sed -n '2,6p' "$0"; exit 2 ;;
    esac
}
cmd="$1"
one "$MC" "$D/patches/bsg_manycore.patch"
one "$ZP" "$D/patches/zynq-parrot.patch"
for f in koibl_ctx_unit.sv koibl_ctx_regfile.sv; do
    if [[ "$cmd" == apply ]]; then cp "$D/$f" "$MC/v/vanilla_bean/"; else rm -f "$MC/v/vanilla_bean/$f"; fi
done
