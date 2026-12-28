// The monoid for tests/order (in a header: the carp plugin rewrites the
// main file declaration by declaration, and a macro that expands to several
// declarations doesn't survive that).
#ifndef ORDER_MONOID_H
#define ORDER_MONOID_H
#include "carp_order.h"

static inline uint32_t mix(uint32_t x) {
    x *= 0x9E3779B1u; x ^= x >> 15; x *= 0x85EBCA6Bu; x ^= x >> 13;
    return x;
}

typedef struct { uint32_t a, b; } affine;           // x -> a x + b (mod 2^32)
// l then r: x -> r.a (l.a x + l.b) + r.b. Associative, not commutative.
static inline affine affine_then(affine l, affine r) { return (affine){ l.a * r.a, r.a * l.b + r.b }; }
static inline affine value_of(uint32_t s) { return (affine){ mix(s) | 1u, mix(s ^ 0x5bd1e995u) }; }
CARP_MJOIN_DEFINE(aff, affine, affine_then)

#endif
