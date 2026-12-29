#include "koibl.h"
static int even(int n);
static int odd(int n) { return n ? even(n - 1) : 0; }  // expected-error {{device code may not be recursive: 'even' can reach itself}}
static int even(int n) { return n ? odd(n - 1) : 1; }
__stage__ void rec(void *s, koibl_io *io) { if (even(4)) koibl_yield(); }
