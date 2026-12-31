#!/usr/bin/env bash
# M3 P4: runs tests/kvg on the board for each scene and collects the result
# lines. The ARM is the host, on manycore2c (scripts/hb-arm.sh).
#
#   scripts/kvg-sweep.sh [--prepare] [SCENE...]   (--prepare: scenes only, no runs)     (default: shapes-{16,64,256,1024}-{256,512})
#
# Environment: KVG_CONFIGS (default 1, the P4 sweep; 4: streaming and bulk
# D2 F2 w4 only, the memory comparison), KVG_SPREAD (default 0; 1: draws in
# cell 0, fine in cell 1), KVG_ARGS (more koiblcc flags), KVG_TAG (results go to build/kvg/sweep<TAG>/),
# HB_TIMEOUT (per scene, default 60 s; the 1,024-shape scenes need more).
# Scenes come from build/kvg/scenes (tools/kvg/kvg_tool.c, `kvg-tool scene`).
# Results: build/kvg/sweep<TAG>/<scene>.txt; logs as hb-arm.sh writes them.
set -euo pipefail
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PREP=""; [[ "${1:-}" == --prepare ]] && { PREP=1; shift; }
SCENES=("$@")
[[ ${#SCENES[@]} -gt 0 ]] || for n in 16 64 256 1024; do for s in 256 512; do SCENES+=("shapes-$n-$s"); done; done
RES="$REPO/build/kvg/sweep${KVG_TAG:-}"
mkdir -p "$REPO/build/kvg/sweep" "$RES"
for sc in "${SCENES[@]}"; do
    name="${sc%-*}" size="${sc##*-}"
    dir="$REPO/build/kvg/sweep/$sc"
    mkdir -p "$dir"
    "$REPO/build/kvg/kvg-tool" scene "$name" "$size" "$size" "$dir" >/dev/null
    cp "$dir/$name.scene.h" "$dir/kvg_scene_data.h"
    [[ -n "$PREP" ]] && continue
    out="$RES/$sc.txt"
    echo "== $sc"
    "$REPO/scripts/hb-arm.sh" run kvg -I"$REPO/dependencies/koivg" -I"$REPO/tests/kvg" -I"$dir" -DKVG_PNG=0 \
        -DKVG_CONFIGS="${KVG_CONFIGS:-1}" -DKVG_SPREAD="${KVG_SPREAD:-0}" ${KVG_ARGS:-} > "$out.log" 2>&1 || true
    grep -E "^(kvg|stream|bulk|== rc)" "$out.log" | tee "$out"
done
