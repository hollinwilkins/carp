# Examples

Small koibl programs, one folder each: `examples/NAME/NAME.c`, plus any headers
it includes (koiblcc adds the source's folder to the include path).

| Example | What it shows |
|---|---|
| [prefix-sum](prefix-sum/prefix-sum.c) | The host streams u32 values into a graph and reads back their running sums. Two stages pass `[index, value]` records on out of order; a monoid join (`KOIBL_MJOIN`) puts them back in order and sums them. |

Run one on the CPU runtime (threads, as the tiles run it), on the KV260, or in the
CPU test suite:

    koibl/driver/koiblcc examples/prefix-sum/prefix-sum.c --cpu && build/koibl/prefix-sum/prefix-sum.cpu
    scripts/hb-board.sh run prefix-sum prefix-sum 2 2
    scripts/koibl-cpu-test.sh prefix-sum
