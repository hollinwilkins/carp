// The prefix sum's monoid join: u32 addition. In a header because the koibl
// plugin rewrites the main file declaration by declaration, and a macro
// that expands to several declarations doesn't survive that.
#ifndef SUM_JOIN_H
#define SUM_JOIN_H
#include "koibl.h"

static inline uint32_t add_u32(uint32_t a, uint32_t b) { return a + b; }
KOIBL_MJOIN_DEFINE(sum, uint32_t, add_u32)

#endif
