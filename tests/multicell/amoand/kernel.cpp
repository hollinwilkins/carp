// amoand (milestone15.md Q13): no work on the tiles; the host sends the
// atomics. A kernel only so the program loads and DRAM can be allocated.
#include "bsg_manycore.h"

extern "C" __attribute__ ((noinline))
int kernel_amoand(int *out)
{
        out[0] = 1;
        return 0;
}
