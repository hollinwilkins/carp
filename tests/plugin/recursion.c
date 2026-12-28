#include "carp.h"
static int even(int n);
static int odd(int n) { return n ? even(n - 1) : 0; }  // expected-error {{device code may not be recursive: 'even' can reach itself}}
static int even(int n) { return n ? odd(n - 1) : 1; }
__stage__ carp_status rec(void *s, carp_io *io) { return even(4) ? CARP_DONE : CARP_CONTINUE; }
