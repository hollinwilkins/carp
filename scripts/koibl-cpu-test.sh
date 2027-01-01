#!/usr/bin/env bash
# koibl's tests on the CPU runtime (koibl.h, on this host; bringup.md B27):
# each test built for the CPU runtime, run once as written (1-4 workers), then with
# KOIBL_CPU_JITTER for several seeds and 2, 3 and 8 threads; each on the ready masks
# and on the scan (KOIBL_CPU_READY=0; the ready masks are the default, milestone14.md P5).
#
#   scripts/koibl-cpu-test.sh [TEST...]   (default: order g1_koibl yield kvg kvg2 kvg2-order hostq hostq-small hostq_idle prefix-sum ... handles handles-debug handles-misuse spmc spmc-on spill protos wordwait)
#
# hostq also runs once on koibl_run_host (KOIBL_X86_SERIAL=1); hostq-small is
# hostq with 24-word host rings, so they wrap and fill often.
#
# Environment: SEEDS (default 4), SCENE (default shapes-16-256, from
# build/kvg/sweep; made with kvg-sweep.sh --prepare if missing). Builds go to
# CPU_BUILD/<test> (default build/cpu). Exits non-zero if any run fails.
set -euo pipefail
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TESTS=("$@")
[[ ${#TESTS[@]} -gt 0 ]] || TESTS=(order g1_koibl yield kvg kvg2 kvg2-order hostq hostq-small hostq_idle prefix-sum backends pscan-J pscan-R pscan-L pscan-L-affine-slow pcat-C pcat-1 pcat-2 pcat-C-empty pcat-2-empty handles handles-debug handles-misuse spmc spmc-on spill protos wordwait)
SEEDS="${SEEDS:-4}" SCENE="${SCENE:-shapes-16-256}"
SD="$REPO/build/kvg/sweep/$SCENE"
CC="$REPO/koibl/driver/koiblcc"
KVG=(-I"$REPO/dependencies/koivg" -I"$REPO/tests/kvg" -I"$SD" -DKVG_PNG=0)
fails=0

build() {   # build NAME SOURCE ARGS...
    local name="$1" src="$2"; shift 2
    local out="${CPU_BUILD:-$REPO/build/cpu}/$name"
    mkdir -p "$out"
    if ! "$CC" "$src" --cpu -o "$out" "$@" > "$out/build.log" 2>&1; then
        echo "$name: build failed ($out/build.log)"; return 1
    fi
    BIN="$(ls "$out"/*.cpu)"
}

check() {   # check NAME [ENV...]: runs $BIN, which must print "<x>: PASS" last
    local name="$1"; shift
    local last
    last="$(env "$@" timeout "${CPU_TIMEOUT:-120}" "$BIN" 2>&1 | tail -1)" || true
    if [[ "$last" != *": PASS" ]]; then
        echo "FAIL $name $* : $last"; fails=$((fails + 1))
    fi
}

for t in "${TESTS[@]}"; do
    case "$t" in
        order)      build order "$REPO/tests/order/order.c" -I"$REPO/tests/order" || { fails=$((fails + 1)); continue; } ;;
        kvg|kvg2|kvg2-order)
            [[ -f "$SD/kvg_scene_data.h" ]] || "$REPO/scripts/kvg-sweep.sh" --prepare "$SCENE"
            case "$t" in
                kvg)        build kvg "$REPO/tests/kvg/kvg.c" "${KVG[@]}" ;;
                kvg2)       build kvg2 "$REPO/tests/kvg2/kvg2.c" "${KVG[@]}" ;;
                kvg2-order) build kvg2-order "$REPO/tests/kvg2/kvg2.c" "${KVG[@]}" -DKVG2_ORDER=1 ;;
            esac || { fails=$((fails + 1)); continue; } ;;
        pscan-*)    # pscan-VARIANT[-affine][-slow][-k1] (milestone10.md)
            a=(-DVARIANT="'${t:6:1}'")
            [[ $t == *-affine* ]] && a+=(-DMONOID_AFFINE)
            [[ $t == *-slow* ]] && a+=(-DSLOW=7)
            [[ $t == *-k1* ]] && a+=(-DK=1)
            build "$t" "$REPO/tests/pscan/pscan.c" "${a[@]}" || { fails=$((fails + 1)); continue; } ;;
        pcat-*)     # pcat-VARIANT[-empty] (milestone10.md): C, 1 (W1), 2 (W2)
            a=(-DVARIANT="'${t:5:1}'")
            [[ $t == *-empty* ]] && a+=(-DEMPTY=30 -DSPREAD=16)
            build "$t" "$REPO/tests/pcat/pcat.c" "${a[@]}" || { fails=$((fails + 1)); continue; } ;;
        handles-debug)  build "$t" "$REPO/tests/handles/handles.c" -DKOIBL_DEBUG_HANDLES || { fails=$((fails + 1)); continue; } ;;
        handles-misuse) build "$t" "$REPO/tests/handles/handles.c" -DKOIBL_DEBUG_HANDLES -DHANDLES_MISUSE=1 || { fails=$((fails + 1)); continue; } ;;
        spmc-on)    build "$t" "$REPO/tests/spmc/spmc.c" -DKOIBL_SPMC -DSPMC_MIX=1 || { fails=$((fails + 1)); continue; } ;;
        hostq-small) build hostq-small "$REPO/tests/hostq/hostq.c" -DKOIBL_HOST_RING_WORDS=24 || { fails=$((fails + 1)); continue; } ;;
        *)          src="$REPO/tests/$t/$t.c"; [[ -f "$src" ]] || src="$REPO/examples/$t/$t.c"
                    build "$t" "$src" || { fails=$((fails + 1)); continue; } ;;
    esac
    n0=$fails
    check "$t"
    check "$t" KOIBL_CPU_READY=0
    runs=$((2 + 6 * SEEDS))
    if [[ $t == hostq* ]]; then check "$t" KOIBL_X86_SERIAL=1; runs=$((runs + 1)); fi
    for seed in $(seq 1 "$SEEDS"); do
        for rd in 0 1; do
            for w in 2 3 8; do check "$t" KOIBL_CPU_READY="$rd" KOIBL_CPU_JITTER=1 KOIBL_CPU_SEED="$seed" KOIBL_CPU_WORKERS="$w"; done
        done
    done
    ((fails == n0)) && echo "$t: PASS ($runs runs)"
done
((fails == 0)) || { echo "koibl-cpu-test: $fails failed"; exit 1; }
echo "koibl-cpu-test: PASS"
