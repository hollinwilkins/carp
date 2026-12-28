#include "carp.h"
static int twice(int x) { return 2 * x; }
static int (*const fp)(int) = twice;
__stage__ void ind(void *s, carp_io *io) {
    if (fp(1)) carp_yield();              // expected-error {{may not call through a function pointer}}
}
