// Bridges between cells (docs/planning/milestone4.md 4.3), built only for
// cuda-lite (carpcc --hb).
//
// A tile's memory takes remote loads and stores but no remote atomics: an
// amoswap is a lock, and amoadd is an error (bsg_manycore_endpoint_standard.sv:
// 232-273). carp's queues need amoadd, so a queue can't live in another
// tile's DMEM, and a tile's DRAM addresses only reach its own cell. So the
// host splits each queue whose producers and consumer are in different cells:
//
//   producers -> q_p (DRAM, cell p) -> send ==ring==> recv -> q (DRAM, cell C) -> consumer
//
// The ring is in the DMEM of a tile in cell C, named by global address.
// send writes it with remote stores, recv reads it (also by global address:
// its worker may be any tile of cell C). One send and one recv per ring, and
// a worker claims a stage before stepping it, so the ring is single-producer,
// single-consumer and needs no atomics.
//
// Records: a producer's commit lands in q_p at once (ready += n), and send
// takes exactly `ready` items, so it only ever moves whole commits. It writes
// them as one frame, a length word then the items. recv emits whole frames,
// so the consumer of q sees the producer's commits unsplit, as without a
// bridge (milestone3.md 4.3 relies on this).
#include "carp.h"

// Ring layout in DMEM (carp_hb.c writes the header before the launch).
#define R_TAIL   0      // words written, as a count (send stores it)
#define R_CLOSED 2      // 1 when send is done (stored after the last tail)
#define R_HEAD   4      // words consumed (recv stores it; send reads it)
#define R_DATA   8

static inline volatile int *ring_word(uint32_t ring, int i) { return (volatile int *)(ring + 4u * (uint32_t)i); }

carp_status carp__send(carp_send_state *s, carp_io *io) {
    carp_mpmc *in = io->in[0];
    int r = in->ready;
    if (r == 0) {
        if (!io->final) return CARP_BLOCKED;
        carp_fence();                                   // every frame lands first
        *ring_word(s->ring, R_CLOSED) = 1;
        carp_fence();
        return CARP_DONE;
    }
    int size = (int)s->size, need = r + 1;
    if (size - (int)(s->tail - s->head) < need) {
        s->head = (uint32_t)*ring_word(s->ring, R_HEAD);   // a remote load: only when short
        if (size - (int)(s->tail - s->head) < need) return CARP_BLOCKED;
    }
    uint32_t t = s->tail;
    *ring_word(s->ring, R_DATA + (int)(t % s->size)) = r;
    int buf[16];
    for (int done = 0; done < r;) {
        int k = carp_mpmc_try_pop(in, buf, r - done < 16 ? r - done : 16);
        for (int j = 0; j < k; j++)
            *ring_word(s->ring, R_DATA + (int)((t + 1 + done + j) % s->size)) = buf[j];
        done += k;
    }
    carp_fence();                                       // the frame before the tail
    s->tail = t + 1 + (uint32_t)r;
    *ring_word(s->ring, R_TAIL) = (int)s->tail;
    return CARP_CONTINUE;
}

carp_status carp__recv(carp_recv_state *s, carp_io *io) {
    int closed = *ring_word(s->ring, R_CLOSED);        // before the tail: see carp__send
    uint32_t t = (uint32_t)*ring_word(s->ring, R_TAIL), h = s->head;
    if (t == h) return closed ? CARP_DONE : CARP_BLOCKED;
    while (h != t) {
        int n = *ring_word(s->ring, R_DATA + (int)(h % s->size));
        if (n > carp_room(io, 0)) break;                // the next frame waits for a later step
        for (int j = 0; j < n; j++)
            carp_emit(io, 0, *ring_word(s->ring, R_DATA + (int)((h + 1 + (uint32_t)j) % s->size)));
        h += 1 + (uint32_t)n;
    }
    if (h == s->head) return CARP_BLOCKED;
    s->head = h;
    *ring_word(s->ring, R_HEAD) = (int)h;
    return CARP_CONTINUE;
}
