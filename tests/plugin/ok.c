// expected-no-diagnostics
#include "koibl.h"
typedef struct { int32_t a; float f; double d; int64_t big; uint8_t bytes[3]; struct { int16_t x, y; } p; } st_t;
static const int table[4] = { 1, 2, 3, 4 };       // const globals are fine
__device__ int tile_local;                         // explicitly per tile
static inline int helper(int x) { return table[x & 3] + tile_local; }
__stage__ void ok_stage(st_t *s, koibl_io *io) {
    int v;
    while (koibl_pop(io, 0, &v, 1)) koibl_emit(io, 0, v + helper(s->a));
}
__stage__ void ok_void(void *unused, koibl_io *io) { koibl_yield(); }
static int host_only_counter;                      // used only by host code
int main(void) { host_only_counter++; koibl_graph *g = koibl_graph_new(); (void)g; return 0; }
