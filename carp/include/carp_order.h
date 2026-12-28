// carp_order.h: out-of-order work and in-order joins
// (docs/research/r15-ordered-queues.md).
//
// Tickets are an item's place in an order: 0, 1, 2, ... Producers take them
// from a counter (carp_ticket_take) and work on them in any order. A join
// releases what they made in ticket order. Two joins:
//
//   carp_cjoin  concatenation: each ticket makes a sequence of words, written
//               into chunks of a carp_pool; the join's owner reads the
//               oldest ticket's chunks as they come (the head streams).
//   CARP_MJOIN  a monoid: each ticket makes a value; the join keeps the
//               disjoint runs of tickets it has, each with the in-order
//               combination of its values. A ticket merges with its
//               neighbours' runs: at most two combines. Released in order as
//               an exclusive scan, or read as the head run's total.
//
// A join has one owner: the stage instance that inserts into it and reads
// from it (an instance runs on one tile at a time, so it needs no atomics).
// Producers send it descriptors through an ordinary carp queue. A join
// holds tickets h .. h + W - 1, h the oldest it hasn't released; a producer
// may write ticket s only once s < h + W (carp_join_admits).
//
// The pool's rule keeps it from deadlocking (R15 "Bounds and forward
// progress"): a chunk for a ticket younger than the head is taken only if
// more than `keep` chunks are free, so the head's producer always finds one.
// Every layout here is 32-bit words, so BlackParrot (RV64), the tiles and
// x86 agree on it.
#ifndef CARP_ORDER_H
#define CARP_ORDER_H
#include "carp.h"

/* ------------------------------------------------------------ tickets */

// The next ticket from a counter word (in the producers' cell's DRAM).
static inline uint32_t carp_ticket_take(carp_dptr counter) {
    return (uint32_t)carp_atomic_add((volatile int32_t *)carp_ptr(counter), 1);
}

/* ------------------------------------------------------------ chunk pool */

// cap chunks of `words` data words each. avail and take are shared (amoadd);
// put is the freeing owner's. The ring holds the free chunks' indices.
typedef struct {
    volatile int32_t avail;  int32_t _p0[7];
    volatile int32_t take;   int32_t _p1[7];
    int32_t put;             int32_t _p2[7];
    uint32_t cap, words;     int32_t _p3[6];
    volatile int32_t ring[];               // cap, then the chunks
} carp_pool;

_Static_assert(sizeof(carp_pool) == 128, "carp_pool_setup writes a 32-word header");

// A chunk: [0] words used, [1] next chunk in its ticket's list (-1: none),
// then the data.
#define CARP_CHUNK_HEAD 2u
static inline uint32_t carp_pool_bytes(uint32_t cap, uint32_t words) {
    return (uint32_t)sizeof(carp_pool) + 4u * cap + 4u * cap * (CARP_CHUNK_HEAD + words);
}
static inline uint32_t *carp_chunk(carp_pool *p, int32_t c) {
    return (uint32_t *)(p->ring + p->cap) + (uint32_t)c * (CARP_CHUNK_HEAD + p->words);
}
// A free chunk, or -1. keep: chunks that must stay free (0 for the head
// ticket's producer, the reserve for the others).
static inline int32_t carp_pool_take(carp_pool *p, uint32_t keep) {
    const int32_t r = carp_atomic_add(&p->avail, -1);
    if (r <= (int32_t)keep) { carp_atomic_add(&p->avail, 1); return -1; }
    const int32_t t = carp_atomic_add(&p->take, 1);
    return p->ring[(uint32_t)t & (p->cap - 1u)];
}
// The owner gives a chunk back (it is the only one that does).
static inline void carp_pool_give(carp_pool *p, int32_t c) {
    p->ring[(uint32_t)p->put & (p->cap - 1u)] = c;
    p->put++;
    carp_mem_fence();                      // the ring entry before the credit
    carp_atomic_add(&p->avail, 1);
}

/* ------------------------------------------------------------ join header */

// Every join starts with this. h is published for producers (carp_join_admits).
typedef struct {
    volatile int32_t h;      int32_t _p0[7];
    uint32_t W, off, error;   int32_t _p1[5];
} carp_join_head;

_Static_assert(sizeof(carp_join_head) == 64, "carp_join_head");

static inline int carp_join_admits(const carp_join_head *j, uint32_t s) { return s - (uint32_t)j->h < j->W; }
static inline uint32_t carp_join_h(const carp_join_head *j) { return (uint32_t)j->h; }

/* ------------------------------------------------------------ concatenation */

typedef struct { int32_t first, last; uint32_t closed, word; } carp_cslot;
typedef struct { carp_join_head hd; carp_cslot slot[]; } carp_cjoin;

static inline uint32_t carp_cjoin_bytes(uint32_t wn) { return (uint32_t)sizeof(carp_cjoin) + wn * (uint32_t)sizeof(carp_cslot); }
static inline carp_cslot *carp_cjoin_slot(carp_cjoin *j, uint32_t s) { return &j->slot[s & (j->hd.W - 1u)]; }

// Descriptors producers send the owner: {ticket, chunk} or {ticket, CLOSE | word}.
#define CARP_CJOIN_CLOSE 0x80000000u
static inline void carp_cjoin_insert(carp_cjoin *j, carp_pool *p, uint32_t s, uint32_t d) {
    if (s - (uint32_t)j->hd.h >= j->hd.W) { j->hd.error |= 1u; return; }   // outside the window
    carp_cslot *sl = carp_cjoin_slot(j, s);
    if (d & CARP_CJOIN_CLOSE) { sl->closed = 1; sl->word = d & ~CARP_CJOIN_CLOSE; return; }
    const int32_t c = (int32_t)d;
    carp_chunk(p, c)[1] = (uint32_t)-1;
    if (sl->first < 0) sl->first = c; else carp_chunk(p, sl->last)[1] = (uint32_t)c;
    sl->last = c;
}
// The head ticket's next words: a pointer and a count (0: none yet).
static inline const uint32_t *carp_cjoin_peek(carp_cjoin *j, carp_pool *p, uint32_t *n) {
    carp_cslot *sl = carp_cjoin_slot(j, (uint32_t)j->hd.h);
    if (sl->first < 0) { *n = 0; return 0; }
    const uint32_t *c = carp_chunk(p, sl->first);
    *n = c[0] - j->hd.off;
    return c + CARP_CHUNK_HEAD + j->hd.off;
}
// k of those words read; a chunk read to its end goes back to the pool.
static inline void carp_cjoin_consume(carp_cjoin *j, carp_pool *p, uint32_t k) {
    carp_cslot *sl = carp_cjoin_slot(j, (uint32_t)j->hd.h);
    const uint32_t *c = carp_chunk(p, sl->first);
    j->hd.off += k;
    if (j->hd.off < c[0]) return;
    const int32_t next = (int32_t)c[1], done = sl->first;
    j->hd.off = 0;
    sl->first = next;
    if (next < 0) sl->last = -1;
    carp_pool_give(p, done);
}
// 1 if the head ticket is closed and read to its end; *word: its close word.
static inline int carp_cjoin_head_done(carp_cjoin *j, uint32_t *word) {
    carp_cslot *sl = carp_cjoin_slot(j, (uint32_t)j->hd.h);
    if (sl->first >= 0 || !sl->closed) return 0;
    *word = sl->word;
    return 1;
}
// Releases the head ticket (after carp_cjoin_head_done).
static inline void carp_cjoin_release(carp_cjoin *j) {
    carp_cslot *sl = carp_cjoin_slot(j, (uint32_t)j->hd.h);
    sl->first = sl->last = -1;
    sl->closed = 0;
    j->hd.h = j->hd.h + 1;
}
// Owner's first step: an empty join (h = 0 was written by the host).
static inline void carp_cjoin_init(carp_cjoin *j, uint32_t wn) {
    j->hd.W = wn; j->hd.off = 0; j->hd.error = 0;
    for (uint32_t i = 0; i < wn; i++) j->slot[i] = (carp_cslot){ -1, -1, 0, 0 };
}

/* ------------------------------------------------------------ monoid join */

// CARP_MJOIN_DEFINE(name, T, op): a join for values of type T (32-bit words
// only) with associative T op(T a, T b) (a first). Each slot holds its own
// value (for the scan) and, at a run's first slot, the run's last ticket and
// value; at its last slot, its first ticket. The run that starts at h holds
// acc op (its values), acc being every released ticket's values combined, so
// popping the head never needs an inverse.
#define CARP_MJOIN_DEFINE(name, T, op)                                                         \
typedef struct { uint32_t done, start, end, _p; T own, run; } name##_slot;                    \
typedef struct { carp_join_head hd; T acc; name##_slot slot[]; } name##_join;                  \
static inline uint32_t name##_bytes(uint32_t wn) {                                              \
    return (uint32_t)sizeof(name##_join) + wn * (uint32_t)sizeof(name##_slot);                  \
}                                                                                              \
static inline name##_slot *name##_at(name##_join *j, uint32_t s) { return &j->slot[s & (j->hd.W - 1u)]; } \
static inline void name##_init(name##_join *j, uint32_t wn, T identity) {                       \
    j->hd.W = wn; j->hd.off = 0; j->hd.error = 0; j->acc = identity;                            \
    for (uint32_t i = 0; i < wn; i++) j->slot[i].done = 0;                                      \
}                                                                                              \
/* Ticket s's value: merged with the run ending at s - 1 and the run starting at s + 1. */    \
static inline void name##_insert(name##_join *j, uint32_t s, T v) {                            \
    const uint32_t h = (uint32_t)j->hd.h;                                                      \
    if (s - h >= j->hd.W || name##_at(j, s)->done) { j->hd.error |= 1u; return; }              \
    uint32_t a = s, b = s;                                                                     \
    T run;                                                                                     \
    if (s != h && name##_at(j, s - 1u)->done) {                                                \
        a = name##_at(j, s - 1u)->start;                                                       \
        run = op(name##_at(j, a)->run, v);                                                     \
    } else if (s == h) {                                                                       \
        run = op(j->acc, v);                                                                   \
    } else {                                                                                   \
        run = v;                                                                               \
    }                                                                                          \
    if (s + 1u - h < j->hd.W && name##_at(j, s + 1u)->done) {                                  \
        b = name##_at(j, s + 1u)->end;                                                         \
        run = op(run, name##_at(j, s + 1u)->run);                                              \
    }                                                                                          \
    name##_slot *x = name##_at(j, s);                                                          \
    x->done = 1; x->own = v;                                                                   \
    name##_at(j, a)->end = b; name##_at(j, a)->run = run;                                      \
    name##_at(j, b)->start = a;                                                                \
}                                                                                              \
/* Tickets ready to release: the head run's length (0 if the head is missing). */             \
static inline uint32_t name##_ready(name##_join *j) {                                          \
    const uint32_t h = (uint32_t)j->hd.h;                                                      \
    return name##_at(j, h)->done ? name##_at(j, h)->end - h + 1u : 0u;                         \
}                                                                                              \
/* The head run's value: every value up to its last ticket combined (needs _ready). */        \
static inline T name##_head_total(name##_join *j) { return name##_at(j, (uint32_t)j->hd.h)->run; } \
/* Releases the head ticket: returns its exclusive prefix (needs _ready). */                  \
static inline T name##_pop(name##_join *j) {                                                   \
    const uint32_t h = (uint32_t)j->hd.h;                                                      \
    name##_slot *x = name##_at(j, h);                                                          \
    const T prefix = j->acc;                                                                   \
    j->acc = op(j->acc, x->own);                                                               \
    if (x->end != h) {                         /* the rest of the run keeps acc op (its values) */ \
        name##_slot *n = name##_at(j, h + 1u);                                                 \
        n->end = x->end; n->run = x->run;                                                      \
        name##_at(j, x->end)->start = h + 1u;                                                  \
    }                                                                                          \
    x->done = 0;                                                                               \
    j->hd.h = j->hd.h + 1;                                                                     \
    return prefix;                                                                             \
}

/* ------------------------------------------------------------ host setup */

// Before a run: a pool with every chunk free (cap a power of two), and a
// join's header: h = 0 and its window wn, a power of two (its owner
// initializes the slots on its first step).
__host__ static inline void carp_pool_setup(carp_dptr pool, uint32_t cap, uint32_t words) {
    int32_t hd[32] = { 0 };
    hd[0] = (int32_t)cap;                  // avail
    hd[16] = (int32_t)cap;                 // put: the ring's first cap entries are filled
    hd[24] = (int32_t)cap;
    hd[25] = (int32_t)words;
    carp_write(pool, hd, sizeof hd);
    for (uint32_t i = 0; i < cap; i++) {
        const int32_t c = (int32_t)i;
        carp_write(pool + (uint32_t)sizeof hd + 4u * i, &c, 4);
    }
}
__host__ static inline void carp_join_setup(carp_dptr join, uint32_t wn) {
    int32_t hd[16] = { 0 };
    hd[8] = (int32_t)wn;                   // W: producers read it before the owner's first step
    carp_write(join, hd, sizeof hd);
}

#endif
