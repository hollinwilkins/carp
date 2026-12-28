// expected-no-diagnostics
#include "carp.h"
typedef struct { int32_t a; float f; double d; int64_t big; uint8_t bytes[3]; struct { int16_t x, y; } p; } st_t;
static const int table[4] = { 1, 2, 3, 4 };       // const globals are fine
__device__ int tile_local;                         // explicitly per tile
static inline int helper(int x) { return table[x & 3] + tile_local; }
__stage__ carp_status ok_stage(st_t *s, carp_io *io) {
    s->a += helper(s->a);
    return CARP_DONE;
}
__stage__ carp_status ok_void(void *unused, carp_io *io) { return CARP_DONE; }
static int host_only_counter;                      // used only by host code
int main(void) { host_only_counter++; carp_graph *g = carp_graph_new(); (void)g; return 0; }
