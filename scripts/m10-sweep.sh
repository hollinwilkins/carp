#!/usr/bin/env bash
# Milestone 10's sweeps on the KV260, the ARM as host (docs/planning/
# milestone10.md section 5): tests/pscan (J, R, L) and tests/pcat (C, W1, W2)
# over block size, producers, uneven work, the monoid, and for pcat the
# spread of lengths and the fraction empty. One board run at a time.
#
#   scripts/m10-sweep.sh pscan|pcat
#
# On the test bed, manycore2c (hb-arm.sh's default; *from user*: "use it for
# all of our testing"): one cell of 2x2, 4 workers, 1-4 producers. Scans and
# length scans stay within a cell (milestone10.md section 2).
#
# Writes logs/m10-<test>-manycore2c-<timestamp>.tsv: the knobs, then cycles,
# cycles per element x100 and errors ("-" when the run failed).
set -uo pipefail
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TEST="${1:?usage: m10-sweep.sh pscan|pcat}"
W=4 PRODS=(1 2 3 4)
TSV="$REPO/logs/m10-$TEST-manycore2c-$(date +%Y%m%d-%H%M%S).tsv"
mkdir -p "$REPO/logs"
one() {   # one LABEL ARGS...: a run, and its row
    local label="$1"; shift
    local out line
    out="$(HB_TIMEOUT=60 timeout 240 "$REPO/scripts/hb-arm.sh" run "$TEST" -DWORKERS=$W "$@" 2>&1)"
    line="$(grep -E "^$TEST " <<< "$out" | tail -1)"
    if [[ -z "$line" ]]; then
        printf '%s\t-\t-\t-\n' "$label" >> "$TSV"; echo "$label: no result"; return
    fi
    local cyc per err
    cyc="$(grep -o 'cycles=[0-9]*' <<< "$line" | head -1 | cut -d= -f2)"
    per="$(grep -o 'per_[a-z]*_x100=[0-9]*' <<< "$line" | cut -d= -f2)"
    err="$(grep -o 'errors=[0-9]*' <<< "$line" | cut -d= -f2)"
    printf '%s\t%s\t%s\t%s\n' "$label" "$cyc" "$per" "$err" >> "$TSV"
    echo "$label: cycles=$cyc per_x100=$per errors=$err"
}
case "$TEST" in
    pscan)
        printf 'variant\tmonoid\tK\tprod\tslow\tcycles\tper_item_x100\terrors\n' > "$TSV"
        for v in J R L; do for k in 1 16 256; do for p in "${PRODS[@]}"; do for sl in 0 7; do
            one "$(printf '%s\tadd\t%s\t%s\t%s' $v $k $p $sl)" -DVARIANT="'$v'" -DK=$k -DPROD=$p -DSLOW=$sl -DN=16384
        done; done; done; done
        for v in J R L; do for p in "${PRODS[@]}"; do
            one "$(printf '%s\taffine\t16\t%s\t0' $v $p)" -DVARIANT="'$v'" -DK=16 -DPROD=$p -DMONOID_AFFINE -DN=16384
        done; done ;;
    pcat)
        printf 'variant\tprod\tspread\tempty\tcycles\tper_rec_x100\terrors\n' > "$TSV"
        for v in C 1 2; do for p in "${PRODS[@]}"; do for sp in 1 16; do for e in 0 30; do
            one "$(printf '%s\t%s\t%s\t%s' $v $p $sp $e)" -DVARIANT="'$v'" -DPROD=$p -DSPREAD=$sp -DEMPTY=$e
        done; done; done; done ;;
    *) echo "unknown test $TEST" >&2; exit 2 ;;
esac
echo "== $TSV"
