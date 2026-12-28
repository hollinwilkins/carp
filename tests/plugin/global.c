#include "carp.h"
int shared_counter;
__stage__ carp_status gl(void *s, carp_io *io) {
    shared_counter++;   // expected-error {{uses the mutable global 'shared_counter'}}
    return CARP_DONE;
}
