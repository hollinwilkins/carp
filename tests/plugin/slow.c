#include "carp.h"
typedef struct { double d; int64_t i; } st_t;
__stage__ carp_status sl(st_t *s, carp_io *io) {
    s->d = s->d * 2.0;   // expected-warning {{double arithmetic in device code}}
    s->i = s->i + 1;     // expected-warning {{64-bit integer arithmetic in device code}}
    return CARP_DONE;
}
