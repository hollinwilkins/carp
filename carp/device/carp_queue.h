// carp queues (docs/research/r5-queues.md). Header-only so every call inlines.
// Items are 32-bit words. Counters are free-running ints compared by
// subtraction; capacities are powers of two.
//
//   Q1 ring  : one producer, one consumer; the buffer lives in the
//              consumer's tile memory. Producer: remote stores, then the
//              tail. Consumer: local loads, sleeps on its tail word.
//   Q3 mpmc  : many producers and consumers; slots in DRAM. amoadd credits
//              (with refund) bound the producers, amoadd tickets claim slots,
//              a per-slot sequence word marks a slot filled.
//   Q4 count : amoadd work counter over an index range.
// Q2 (lanes) is several Q1 rings plus a doorbell word; see bench/manycore/q_lanes.
#ifndef CARP_QUEUE_H
#define CARP_QUEUE_H

#include "prim.h"

/* ------------------------------------------------------------ Q1 ring */

// In the consumer's memory. Declare one per queue as a global (the same
// address on every tile, since all tiles run one program image).
#define CARP_RING_DECLARE(name, cap) \
    struct { volatile int tail; volatile int data[(cap)]; } name

typedef struct {
    volatile int *rtail;      // consumer's tail word, remote
    volatile int *rdata;      // consumer's data[0], remote
    volatile int *head;       // this tile's copy of the consumer's head (consumer writes it)
    int tail, cap, fence;
} carp_ring_prod;

typedef struct {
    volatile int *tail;       // local
    volatile int *data;       // local
    volatile int *rhead;      // producer's head copy, remote
    int head, cap, published, publish_every;
} carp_ring_cons;

// ring: the CARP_RING_DECLARE'd global; head_word: a global int in the
// producer's memory; (cx, cy) the consumer tile, (px, py) the producer.
#define carp_ring_prod_init(p, ring, cap_, cx, cy, head_word, fence_) do { \
    (p)->rtail = carp_tile_ptr((cx), (cy), &(ring).tail);                  \
    (p)->rdata = carp_tile_ptr((cx), (cy), &(ring).data[0]);               \
    (p)->head = &(head_word); (p)->tail = 0; (p)->cap = (cap_);            \
    (p)->fence = (fence_); } while (0)
#define carp_ring_cons_init(c, ring, cap_, px, py, head_word, every) do {  \
    (c)->tail = &(ring).tail; (c)->data = &(ring).data[0];                 \
    (c)->rhead = carp_tile_ptr((px), (py), &(head_word));                  \
    (c)->head = 0; (c)->cap = (cap_); (c)->published = 0;                  \
    (c)->publish_every = (every); } while (0)

static inline int carp_ring_space(const carp_ring_prod *p) {
    return p->cap - (p->tail - *p->head);
}
// Pushes k items; the caller has checked carp_ring_space() >= k.
static inline void carp_ring_push(carp_ring_prod *p, const int *items, int k) {
    int m = p->cap - 1;
    for (int j = 0; j < k; j++) p->rdata[(p->tail + j) & m] = items[j];
    if (p->fence) carp_fence();
    p->tail += k;
    *p->rtail = p->tail;
}
// Waits (sleeping) for space, then pushes.
static inline void carp_ring_push_wait(carp_ring_prod *p, const int *items, int k) {
    int h;
    while ((h = *p->head), p->cap - (p->tail - h) < k) carp_wait_change(p->head, h);
    carp_ring_push(p, items, k);
}
static inline int carp_ring_avail(const carp_ring_cons *c) { return *c->tail - c->head; }
static inline int carp_ring_peek(const carp_ring_cons *c, int j) {
    return c->data[(c->head + j) & (c->cap - 1)];
}
// Consumes n items (after reading them with carp_ring_peek).
static inline void carp_ring_pop(carp_ring_cons *c, int n) {
    c->head += n;
    if (c->head - c->published >= c->publish_every) {
        *c->rhead = c->head;
        c->published = c->head;
    }
}
static inline void carp_ring_flush(carp_ring_cons *c) {
    if (c->published != c->head) { *c->rhead = c->head; c->published = c->head; }
}
// Sleeps until at least one item is there; returns how many.
static inline int carp_ring_wait(carp_ring_cons *c) {
    int t;
    while ((t = *c->tail) == c->head) {
        carp_ring_flush(c);             // the producer may be waiting for space
        carp_wait_change(c->tail, t);
    }
    return t - c->head;
}

/* ------------------------------------------------------------ Q3 mpmc */

// In DRAM: the counters each on their own line (their own bank, too, when
// the struct starts on a 128-byte boundary), then cap slots of
// {seq, value}. Slot t & (cap - 1) is free for ticket t when seq == t and
// filled for it when seq == t + 1; the consumer of t sets seq = t + cap
// after reading it. Credits alone bound how many items are in flight, not
// which slots: without the free mark, a consumer slow between taking
// ticket t and reading it lets the other consumers refund cap credits and a
// producer overwrite slot t with ticket t + cap (found on the CPU runtime,
// bringup.md B27). A producer with a reservation waits for that mark only
// as long as the consumer of t - cap takes to read: that ticket is taken.
typedef struct {
    volatile int credits;  int _p0[7];
    volatile int tail;     int _p1[7];
    volatile int ready;    int _p2[7];
    volatile int head;     int _p3[7];
    volatile int open;     int _p5[7];   // producer instances still running
    volatile int hwm;      int _p6[7];   // most slots reserved or filled at once (approximate)
    int cap;               int _p4[7];
    volatile int slot[];   // 2 * cap words
} carp_mpmc;

static inline unsigned carp_mpmc_bytes(int cap) { return sizeof(carp_mpmc) + 8u * cap; }

// One tile initializes, then fences before anyone uses it.
static inline void carp_mpmc_init(carp_mpmc *q, int cap) {
    q->credits = cap; q->tail = 0; q->ready = 0; q->head = 0; q->cap = cap; q->open = 0; q->hwm = 0;
    for (int i = 0; i < cap; i++) { q->slot[2 * i] = i; q->slot[2 * i + 1] = 0; }   // free for ticket i
    carp_fence();
}

// Waits until slots t..t+n-1 are free (seq == ticket). The four loads of a
// group go out before any is compared, so their round trips overlap.
static inline void carp_mpmc_wait_free(carp_mpmc *q, int t, int n, int m) {
    int j = 0;
    for (; j + 4 <= n; j += 4) {
        volatile int *s0 = &q->slot[2 * ((t + j) & m)], *s1 = &q->slot[2 * ((t + j + 1) & m)];
        volatile int *s2 = &q->slot[2 * ((t + j + 2) & m)], *s3 = &q->slot[2 * ((t + j + 3) & m)];
        int q0 = s0[0], q1 = s1[0], q2 = s2[0], q3 = s3[0];
        if ((q0 ^ (t + j)) | (q1 ^ (t + j + 1)) | (q2 ^ (t + j + 2)) | (q3 ^ (t + j + 3)))
            while (s0[0] != t + j || s1[0] != t + j + 1 || s2[0] != t + j + 2 || s3[0] != t + j + 3) { }
    }
    for (; j < n; j++) { volatile int *s = &q->slot[2 * ((t + j) & m)]; while (s[0] != t + j) { } }
}
// Marks slots t..t+n-1 free for the next round, after their values are
// read. On the tiles a load whose data has come back has been performed, and
// the caller has stored every value to out[] already (which waits for it), so
// a compiler barrier keeps the marks after the reads; no fence. The CPU's
// memory model needs the fence (it is free on x86).
static inline void carp_mpmc_free(carp_mpmc *q, int t, int n, int m) {
#ifdef CARP_CPU
    carp_fence();
#else
    __asm__ __volatile__("" ::: "memory");
#endif
    for (int j = 0; j < n; j++) q->slot[2 * ((t + j) & m)] = t + j + q->cap;
}

// Tries to push k items. Returns k, or 0 if there wasn't room (nothing done).
static inline int carp_mpmc_try_push(carp_mpmc *q, const int *items, int k) {
    if (carp_amoadd(&q->credits, -k) < k) { carp_amoadd(&q->credits, k); return 0; }
    int t = carp_amoadd(&q->tail, k);
    int m = q->cap - 1;
    carp_mpmc_wait_free(q, t, k, m);
    for (int j = 0; j < k; j++) q->slot[2 * ((t + j) & m) + 1] = items[j];
    carp_fence();
    for (int j = 0; j < k; j++) q->slot[2 * ((t + j) & m)] = t + j + 1;
    carp_fence();
    carp_amoadd(&q->ready, k);
    return k;
}

// Tries to pop up to k items into out. Returns how many (0 if none ready).
// Loads go out four at a time so their round trips overlap.
static inline int carp_mpmc_try_pop(carp_mpmc *q, int *out, int k) {
    int r = carp_amoadd(&q->ready, -k);
    int got = r < k ? (r > 0 ? r : 0) : k;
    if (got < k) carp_amoadd(&q->ready, k - got);
    if (got == 0) return 0;
    int t = carp_amoadd(&q->head, got);
    int m = q->cap - 1, j = 0;
    for (; j + 4 <= got; j += 4) {
        volatile int *s0 = &q->slot[2 * ((t + j) & m)], *s1 = &q->slot[2 * ((t + j + 1) & m)];
        volatile int *s2 = &q->slot[2 * ((t + j + 2) & m)], *s3 = &q->slot[2 * ((t + j + 3) & m)];
        int q0 = s0[0], q1 = s1[0], q2 = s2[0], q3 = s3[0];
        int v0 = s0[1], v1 = s1[1], v2 = s2[1], v3 = s3[1];
        if (q0 != t + j + 1 || q1 != t + j + 2 || q2 != t + j + 3 || q3 != t + j + 4) {
            // a producer is mid-commit: bounded wait, then read again
            while (s0[0] != t + j + 1 || s1[0] != t + j + 2 || s2[0] != t + j + 3 || s3[0] != t + j + 4) { }
            v0 = s0[1]; v1 = s1[1]; v2 = s2[1]; v3 = s3[1];
        }
        out[j] = v0; out[j + 1] = v1; out[j + 2] = v2; out[j + 3] = v3;
    }
    for (; j < got; j++) {
        volatile int *s = &q->slot[2 * ((t + j) & m)];
        while (s[0] != t + j + 1) { }
        out[j] = s[1];
    }
    carp_mpmc_free(q, t, got, m);
    carp_amoadd(&q->credits, got);
    return got;
}

// Reserve before run (docs/research/r4-forward-progress.md, rule 2): take b
// credits, or none. A reservation guarantees the commit below never waits.
static inline int carp_mpmc_reserve(carp_mpmc *q, int b) {
    if (b == 0) return 1;
    int c = carp_amoadd(&q->credits, -b);
    if (c < b) { carp_amoadd(&q->credits, b); return 0; }
#ifdef CARP_STATS
    int used = q->cap - (c - b);              // racy max: a statistic only
    if (used > q->hwm) q->hwm = used;
#endif
    return 1;
}
static inline void carp_mpmc_unreserve(carp_mpmc *q, int b) {
    if (b) carp_amoadd(&q->credits, b);
}
// Commits n <= b items under a reservation of b, and returns the rest.
static inline void carp_mpmc_commit(carp_mpmc *q, const int *items, int n, int b, int cap) {
    if (n > 0) {
        int t = carp_amoadd(&q->tail, n);
        int m = cap - 1;
        carp_mpmc_wait_free(q, t, n, m);
        for (int j = 0; j < n; j++) q->slot[2 * ((t + j) & m) + 1] = items[j];
        carp_fence();
        for (int j = 0; j < n; j++) q->slot[2 * ((t + j) & m)] = t + j + 1;
        carp_fence();
        carp_amoadd(&q->ready, n);
    }
    if (b > n) carp_amoadd(&q->credits, b - n);
}

/* ------------------------------------------------------------ Q4 counter */

// Claims [*begin, *end) of up to k indices below n; returns 0 when done.
static inline int carp_count_claim(volatile int *next, int k, int n, int *begin, int *end) {
    int b = carp_amoadd(next, k);
    if (b >= n) return 0;
    *begin = b;
    *end = b + k < n ? b + k : n;
    return 1;
}

#endif
