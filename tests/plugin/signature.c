#include "koibl.h"
__stage__ int bad_ret(void *s, koibl_io *io) { return 0; }     // expected-error {{must be 'void bad_ret(State *state, koibl_io *io)'}}
__stage__ void bad_args(void *s) { }                          // expected-error {{must be 'void bad_args(State *state, koibl_io *io)'}}
__stage__ koibl_status step(void *s, koibl_io *io) { return KOIBL_DONE; }   // expected-error {{must be 'void step(State *state, koibl_io *io)'}}
