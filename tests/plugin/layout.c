#include <stddef.h>
#include "koibl.h"
typedef struct { int32_t n; int32_t *p; } with_ptr_t;              // expected-note {{field declared here}}
typedef struct { long n; } with_long_t;                            // expected-note {{field declared here}}
typedef struct { uint32_t a : 3; } with_bits_t;                    // expected-note {{field declared here}}
typedef struct { int32_t n; struct { size_t s; } inner; } nested_t; // expected-note {{field declared here}}
__stage__ void lp(with_ptr_t *s, koibl_io *io) { }    // expected-error {{holds a pointer}}
__stage__ void ll(with_long_t *s, koibl_io *io) { }   // expected-error {{holds a long or size_t}}
__stage__ void lb(with_bits_t *s, koibl_io *io) { }   // expected-error {{has a bit-field}}
__stage__ void ln(nested_t *s, koibl_io *io) { }      // expected-error {{holds a size_t}}
