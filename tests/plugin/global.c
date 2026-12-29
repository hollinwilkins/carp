#include "koibl.h"
int shared_counter;
__stage__ void gl(void *s, koibl_io *io) {
    shared_counter++;   // expected-error {{uses the mutable global 'shared_counter'}}
}
