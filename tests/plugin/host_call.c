#include "carp.h"
__host__ static int host_helper(void) { return 1; }
__stage__ carp_status hc(void *s, carp_io *io) {
    carp_graph *g = carp_graph_new();     // expected-error {{calls 'carp_graph_new', which is host-only}}
    (void)g;
    return host_helper() ? CARP_DONE : CARP_CONTINUE;  // expected-error {{calls 'host_helper', which is host-only}}
}
