#!/usr/bin/env bash
# The board set: koibl's programs on manycore2c (scripts/hb-arm.sh), one cell
# and across cells, with their result lines in one file.
#
#   scripts/koibl-board-set.sh OUT [NAME...]   (default: every entry below)
#
# OUT gets, per program, "== NAME : PASS|FAIL rc=N LOG" and its result
# lines. Extra koiblcc flags for every program: KOIBL_SET_ARGS (e.g.
# -DKOIBL_READY_STATS). The KV260 must be on (hb-arm.sh loads the firmware).
set -uo pipefail
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT="${1:?usage: koibl-board-set.sh OUT [NAME...]}"; shift
SCENE="$REPO/build/kvg/sweep/shapes-16-256"
[[ -f "$SCENE/kvg_scene_data.h" ]] || "$REPO/scripts/kvg-sweep.sh" --prepare shapes-16-256 >/dev/null
KVG=(-I"$REPO/dependencies/koivg" -I"$REPO/tests/kvg" -I"$SCENE" -DKVG_PNG=0)
EXTRA=(${KOIBL_SET_ARGS:-})

# name | timeout s | program | koiblcc flags | result-line pattern
SET=(
  "switch|60|switch||^coro"
  "yield|60|yield||^yield"
  "g1|60|g1_koibl||^(stream|bulk|BlackParrot)"
  "prefix|60|prefix-sum||^prefix-sum"
  "backends|60|backends||(PASS|FAIL|cycles)"
  "handles|60|handles||(PASS|FAIL|cycles)"
  "spill|60|spill||(PASS|FAIL|cycles)"
  "protos|60|protos||(ok|FAIL)"
  "order|60|order||(PASS|FAIL)"
  "sharedq|60|sharedq||^sharedq"
  "hostq_bench|180|hostq_bench||(round|cycles|PASS|FAIL)"
  "g1-spread|60|g1_koibl|-DG1_SPREAD=1 -DG1_PHASES=0x108|^(stream|bulk|BlackParrot)"
  "hostq-spread|60|hostq|-DHOSTQ_SPREAD=1|^hostq"
  "handles-spread|60|handles|-DHANDLES_SPREAD=1|(PASS|FAIL|cycles)"
  "bridge|60|bridge||^bridge"
  "kvg-spread|60|kvg|${KVG[*]} -DKVG_SPREAD=1 -DKVG_CONFIGS=2|^(stream|bulk)"
  "kvg2-spread|60|kvg2|${KVG[*]} -DKVG_SPREAD=1 -DKVG_CONFIGS=2|^(stream|bulk)"
  "kvg2-order-spread|60|kvg2|${KVG[*]} -DKVG_SPREAD=1 -DKVG_CONFIGS=2 -DKVG2_ORDER=1|^(stream|bulk)"
)

: > "$OUT"
fails=0
for e in "${SET[@]}"; do
    IFS='|' read -r name tmo prog flags pat <<< "$e"
    if [[ $# -gt 0 ]]; then
        hit=0; for n in "$@"; do [[ "$n" == "$name" ]] && hit=1; done
        [[ $hit == 1 ]] || continue
    fi
    # shellcheck disable=SC2086
    HB_TIMEOUT="$tmo" "$REPO/scripts/hb-arm.sh" run "$prog" $flags "${EXTRA[@]}" > /dev/null 2>&1
    rc=$?
    log="$(ls -t "$REPO"/logs/hb-arm-"$prog"-*.log 2>/dev/null | head -1)"
    res=FAIL; [[ $rc == 0 ]] && res=PASS
    [[ $rc == 0 ]] || fails=$((fails + 1))
    echo "== $name : $res rc=$rc ${log#$REPO/}" | tee -a "$OUT"
    [[ -n "$log" ]] && grep -E "$pat" "$log" | grep -v "^BSG" >> "$OUT"
done
echo "== $fails failed" | tee -a "$OUT"
exit $((fails > 0))
