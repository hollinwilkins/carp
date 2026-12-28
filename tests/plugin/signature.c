#include "carp.h"
__stage__ int bad_ret(void *s, carp_io *io) { return 0; }     // expected-error {{must be 'void bad_ret(State *state, carp_io *io)'}}
__stage__ void bad_args(void *s) { }                          // expected-error {{must be 'void bad_args(State *state, carp_io *io)'}}
__stage__ carp_status step(void *s, carp_io *io) { return CARP_DONE; }   // expected-error {{must be 'void step(State *state, carp_io *io)'}}
