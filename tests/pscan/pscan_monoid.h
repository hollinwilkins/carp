// pscan's monoid and its join (milestone10.md 4.1): a 32-bit add, or with
// MONOID_AFFINE the map x -> a*x + b mod 2^32 (two words).
#ifndef PSCAN_MONOID_H
#define PSCAN_MONOID_H
#include "koibl.h"

#ifdef MONOID_AFFINE
typedef struct { uint32_t a, b; } mv;          // x -> a*x + b
static inline mv mv_op(mv x, mv y) { return (mv){ y.a * x.a, y.a * x.b + y.b }; }   // x, then y
static const mv MV_ID = { 1, 0 };
#define MONOID_NAME "affine"
#else
typedef uint32_t mv;
static inline mv mv_op(mv x, mv y) { return x + y; }
static const mv MV_ID = 0;
#define MONOID_NAME "add"
#endif
#define MW ((int)(sizeof(mv) / 4))           // words per value

KOIBL_MJOIN_DEFINE(scan, mv, mv_op)

#endif
