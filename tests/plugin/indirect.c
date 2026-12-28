#include "carp.h"
static int twice(int x) { return 2 * x; }
static int (*const fp)(int) = twice;
__stage__ carp_status ind(void *s, carp_io *io) {
    return fp(1) ? CARP_DONE : CARP_CONTINUE;  // expected-error {{may not call through a function pointer}}
}
