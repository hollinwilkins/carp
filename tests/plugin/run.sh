#!/usr/bin/env bash
# The plugin's checks (docs/planning/milestone2.md, P3): each file here
# carries its expected diagnostics as -verify comments.
set -uo pipefail
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
LLVM="${LLVM:-$HOME/.cache/koi-deps/llvm-21.1.8}"
M="$REPO/zynq-parrot/import/bsg_manycore/software"
make -s -C "$REPO/carp/plugin" OUT="$REPO/build/plugin" || exit 1
fail=0
for f in "$REPO"/tests/plugin/*.c; do
    if "$LLVM/bin/clang" --target=riscv32-unknown-elf -march=rv32imaf -mabi=ilp32f -fsyntax-only \
        -D__CARP_DEVICE__ -Dbsg_tiles_X=2 -Dbsg_tiles_Y=2 -Dbsg_global_X=2 -Dbsg_global_Y=2 \
        -DIO_X_INDEX=2 -DIO_Y_INDEX=0 -I"$REPO/carp/include" -I"$REPO/carp/device" \
        -I"$M/bsg_manycore_lib" -I"$M/spmd/common" \
        -fplugin="$REPO/build/plugin/carp-plugin.so" -Xclang -plugin -Xclang carp \
        -Xclang -verify "$f"; then
        echo "PASS $(basename "$f")"
    else
        echo "FAIL $(basename "$f")"; fail=1
    fi
done
exit $fail
