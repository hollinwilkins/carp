#!/usr/bin/env bash
# The board set's programs in cosim (bsg_replicant's bigblade-verilator, through
# scripts/hb-multicell.sh), smaller where the simulator is slow, with their
# result lines in one file. For milestone15.md H2: the same programs on the
# stock tiles and on koibl_tiles (-DKOIBL_HWSCHED).
#
#   scripts/hb-cosim-set.sh OUT MACHINE [NAME...]   (default: every entry below)
#
# MACHINE: a bsg_replicant machine, e.g. pod_X1Y1_ruche_X4Y2_hbm_one_pseudo_channel
# or ..._koibl; the "-spread" entries need two cells (pod_X2Y1_ruche_X4Y2_hbm,
# or pod_X2Y1_ruche_X4Y2_hbm_koibl), and so does protos. Extra koiblcc flags for every program:
# KOIBL_SET_ARGS (e.g. -DKOIBL_HWSCHED). One simulation at a time: each entry
# waits for any other simsc to end. Per-entry wall-clock limit: HB_COSIM_TIMEOUT
# (default 3600 s).
set -uo pipefail
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT="${1:?usage: hb-cosim-set.sh OUT MACHINE [NAME...]}"; MACHINE="${2:?machine}"; shift 2
EXTRA=(${KOIBL_SET_ARGS:-})
TMO="${HB_COSIM_TIMEOUT:-3600}"
# name | program | koiblcc flags | result-line pattern
SET=(
  "switch|switch||^coro"
  "yield|yield||^yield"
  "g1|g1_koibl|-DN_IDS=256|^(stream|bulk|BlackParrot)"
  "prefix|prefix-sum||^prefix-sum"
  "backends|backends||(PASS|FAIL|cycles)"
  "handles|handles||(PASS|FAIL|cycles)"
  "spill|spill|-DSPILL_N=1000|(PASS|FAIL|cycles)"
  "protos|protos||(ok|FAIL)"
  "g1-spread|g1_koibl|-DN_IDS=256 -DG1_SPREAD=1 -DG1_PHASES=0x108|^(stream|bulk|BlackParrot)"
  "handles-spread|handles|-DHANDLES_SPREAD=1|(PASS|FAIL|cycles)"
)
tag="$(echo "$MACHINE ${EXTRA[*]:-}" | tr -c 'A-Za-z0-9_\n' '_' | cut -c1-80)"
: > "$OUT"
fails=0
for e in "${SET[@]}"; do
    IFS='|' read -r name prog flags pat <<< "$e"
    if [[ $# -gt 0 ]]; then
        hit=0; for n in "$@"; do [[ "$n" == "$name" ]] && hit=1; done
        [[ $hit == 1 ]] || continue
    fi
    src="$REPO/tests/$prog/$prog.c"
    [[ -f "$src" ]] || src="$REPO/examples/$prog/$prog.c"
    dir="$REPO/build/cosim-set/$name-$tag"
    rm -rf "$dir"; mkdir -p "$(dirname "$dir")"
    # shellcheck disable=SC2086
    if ! "$REPO/koibl/driver/koiblcc" "$src" -o "$dir" --hb $flags ${EXTRA[@]+"${EXTRA[@]}"} > "$dir.koiblcc.log" 2>&1; then
        echo "== $name : FAIL (koiblcc) ${dir#$REPO/}.koiblcc.log" | tee -a "$OUT"; fails=$((fails + 1)); continue
    fi
    timeout 7200 sh -c 'while pgrep -x simsc >/dev/null; do sleep 15; done'
    t0=$(date +%s)
    timeout "$TMO" "$REPO/scripts/hb-multicell.sh" run "$dir/hb" "$MACHINE" > "$dir.run.log" 2>&1
    rc=$?
    log="$REPO/build/replicant/bsg_replicant/examples/cuda/koibl-$(basename "$dir")/exec.log"
    res=FAIL; grep -q "BSG REGRESSION TEST .*PASSED" "$log" 2>/dev/null && [[ $rc == 0 ]] && res=PASS
    [[ $res == PASS ]] || fails=$((fails + 1))
    echo "== $name : $res rc=$rc $(( $(date +%s) - t0 ))s ${log#$REPO/}" | tee -a "$OUT"
    [[ -f "$log" ]] && grep -aE "$pat" "$log" | grep -v "^BSG" >> "$OUT"
    [[ -f "$log" ]] && grep -aE "BSG_ERROR|\[koibl_tile\]|FAIL" "$log" | grep -v "counter overflow" | head -5 >> "$OUT"
done
echo "== $fails failed" | tee -a "$OUT"
exit $(( fails > 0 ))
