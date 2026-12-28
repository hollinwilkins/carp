#include "carp.h"
__stage__ int bad_ret(void *s, carp_io *io) { return 0; }     // expected-error {{must be 'carp_status bad_ret(State *state, carp_io *io)'}}
__stage__ carp_status bad_args(void *s) { return CARP_DONE; } // expected-error {{must be 'carp_status bad_args(State *state, carp_io *io)'}}
