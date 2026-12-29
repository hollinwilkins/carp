#!/usr/bin/env bash
# M3 P4: runs tests/kvg on the board for each scene with the sweep configs
# (KVG_CONFIGS=1) and collects the result lines.
#
#   scripts/kvg-sweep.sh [--prepare] [SCENE...]   (--prepare: scenes only, no runs)     (default: shapes-{16,64,256,1024}-{256,512})
#
# Scenes come from build/kvg/scenes (tools/kvg/kvg_tool.c, `kvg-tool scene`).
# Results: build/kvg/sweep/<scene>.txt; logs as hb-board.sh writes them.
set -euo pipefail
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PREP=""; [[ "${1:-}" == --prepare ]] && { PREP=1; shift; }
SCENES=("$@")
[[ ${#SCENES[@]} -gt 0 ]] || for n in 16 64 256 1024; do for s in 256 512; do SCENES+=("shapes-$n-$s"); done; done
mkdir -p "$REPO/build/kvg/sweep"
for sc in "${SCENES[@]}"; do
    name="${sc%-*}" size="${sc##*-}"
    dir="$REPO/build/kvg/sweep/$sc"
    mkdir -p "$dir"
    "$REPO/build/kvg/kvg-tool" scene "$name" "$size" "$size" "$dir" >/dev/null
    cp "$dir/$name.scene.h" "$dir/kvg_scene_data.h"
    [[ -n "$PREP" ]] && continue
    out="$REPO/build/kvg/sweep/$sc.txt"
    echo "== $sc"
    HB_TIMEOUT=${HB_TIMEOUT:-7200} HB_BENCH_ARGS="-I$REPO/dependencies/koivg -I$REPO/tests/kvg -I$dir -DKVG_PNG=0 -DKVG_CONFIGS=1" \
        "$REPO/scripts/hb-board.sh" run kvg kvg 2 2 > "$out.log" 2>&1 || true
    grep -E "^(kvg|stream|bulk|== rc)" "$out.log" | tee "$out"
done
