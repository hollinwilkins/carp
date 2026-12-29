#include "koibl.h"
__host__ static int host_helper(void) { return 1; }
__stage__ void hc(void *s, koibl_io *io) {
    koibl_graph *g = koibl_graph_new();     // expected-error {{calls 'koibl_graph_new', which is host-only}}
    (void)g;
    if (host_helper()) koibl_yield();      // expected-error {{calls 'host_helper', which is host-only}}
}
