#include <stddef.h>
#include "carp.h"
typedef struct { int32_t n; int32_t *p; } with_ptr_t;              // expected-note {{field declared here}}
typedef struct { long n; } with_long_t;                            // expected-note {{field declared here}}
typedef struct { uint32_t a : 3; } with_bits_t;                    // expected-note {{field declared here}}
typedef struct { int32_t n; struct { size_t s; } inner; } nested_t; // expected-note {{field declared here}}
__stage__ carp_status lp(with_ptr_t *s, carp_io *io) { return CARP_DONE; }    // expected-error {{holds a pointer}}
__stage__ carp_status ll(with_long_t *s, carp_io *io) { return CARP_DONE; }   // expected-error {{holds a long or size_t}}
__stage__ carp_status lb(with_bits_t *s, carp_io *io) { return CARP_DONE; }   // expected-error {{has a bit-field}}
__stage__ carp_status ln(nested_t *s, carp_io *io) { return CARP_DONE; }      // expected-error {{holds a size_t}}
