# Examples

Small koibl programs, one folder each: `examples/NAME/NAME.c`, plus any headers
it includes (koiblcc adds the source's folder to the include path).

| Example | What it shows |
|---|---|
| [prefix-sum](prefix-sum/prefix-sum.c) | The host streams u32 values into a graph and reads back their running sums. Two stages pass `[index, value]` records on out of order; a monoid join (`KOIBL_MJOIN`) puts them back in order and sums them. |

Run one on the CPU runtime (threads, as the tiles run it), on the KV260 with
BlackParrot or the ARM as host, or in the CPU test suite:

    koibl/driver/koiblcc examples/prefix-sum/prefix-sum.c && build/koibl/prefix-sum/prefix-sum.cpu
    scripts/hb-board.sh run prefix-sum prefix-sum 2 2
    scripts/hb-arm.sh compare prefix-sum
    scripts/koibl-cpu-test.sh prefix-sum

koiblcc builds the CPU program (`NAME.cpu`) by default; `--no-cpu` skips it.
On the ARM one binary has both backends: `hb-arm.sh compare` runs it on the
tiles (`KOIBL_BACKEND=hb`), then on the A53's threads (`KOIBL_BACKEND=cpu`).
A program can also choose for itself with `koibl_api` (koibl.h, "Backends";
[tests/backends](../tests/backends/backends.c)).
