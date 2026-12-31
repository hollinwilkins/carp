// Work stealing in the version for hardware contexts (docs/planning/
// milestone16.md): six stages on four tiles, with steps of very different
// lengths, so that tiles run out of work while others have two stages
// ready. Each stage notes the tiles it ran on: none outside its tiles
// (koibl_proto_tiles), and with -DKOIBL_HWCTX some on more than one. Plain
// koibl, so the vanilla version and the CPU backend check the test itself.
//
//   src --q0--> work 0 --q1--> work 1 --q2--> join
//   gen 0, gen 1 ---------------q3----------> join
//
// Items count up on each queue; a record of a gen is 1-4 words, kept whole.
#include "koibl.h"

#ifndef ITEMS
#define ITEMS 400
#endif
#ifndef SPIN                       // loop turns of the longest steps' items
#define SPIN 400
#endif

typedef struct { uint32_t id, n, spin, tiles, outside, bad, items, next[3], acc; uint32_t x, y, w, h; } st_t;

// Notes the tile, and works: `spin` turns that nobody can drop.
static void work(st_t *s, uint32_t turns) {
    const uint32_t x = (uint32_t)koibl_tile_x(), y = (uint32_t)koibl_tile_y();
    s->tiles |= 1u << (2u * y + x);
    if (s->w && !(x >= s->x && x < s->x + s->w && y >= s->y && y < s->y + s->h)) s->outside++;
    uint32_t a = s->acc;
    for (uint32_t k = 0; k < turns; k++) a = a * 1664525u + 1013904223u;
    s->acc = a;
}

__stage__ void cs_src(st_t *s, koibl_io *io) {
    for (uint32_t k = 0; k < s->n; k++) { work(s, s->spin / 8u); koibl_emit(io, 0, (int)k); }
}
__stage__ void cs_work(st_t *s, koibl_io *io) {
    int v[7], n;
    while ((n = koibl_pop(io, 0, v, 7)) > 0)
        for (int i = 0; i < n; i++) {
            if ((uint32_t)v[i] != s->next[0]++) s->bad++;
            work(s, v[i] % 5 == 0 ? s->spin : s->spin / 16u);
            koibl_emit(io, 0, v[i]);
            s->items++;
        }
}
__stage__ void cs_gen(st_t *s, koibl_io *io) {
    for (uint32_t k = 0; k < s->n; k++) {
        int v[4];
        const int len = 1 + (int)((k + s->id) % 4u);
        for (int j = 0; j < len; j++) v[j] = (int)((s->id << 24 | k << 4 | (uint32_t)len) + ((uint32_t)j << 28));
        work(s, s->spin / 4u);
        koibl_emit_n(io, 0, v, len);
        if (k % 17u == 0) koibl_yield();
    }
}
__stage__ void cs_join(st_t *s, koibl_io *io) {
    int v[4], in;
    while (koibl_pop_any(io, &in, v, 1) > 0) {
        s->items++;
        work(s, s->spin / 32u);
        if (in == 0) { if ((uint32_t)v[0] != s->next[0]++) s->bad++; continue; }
        const uint32_t h = (uint32_t)v[0], id = h >> 24 & 15u, k = h >> 4 & 0xfffffu;
        const int len = (int)(h & 15u);
        if (id > 1 || k != s->next[1 + id]) { s->bad++; return; }
        s->next[1 + id]++;
        if (len > 1 && koibl_pop_n(io, 1, v + 1, len - 1) != len - 1) { s->bad++; return; }
        for (int j = 1; j < len; j++) if ((uint32_t)v[j] != h + ((uint32_t)j << 28)) s->bad++;
    }
}

static uint32_t run(int kind) {
    koibl_graph *g = koibl_graph_new_grid(1, 1);
    static const koibl_rect masks[3][6] = {
        { { 0 } },                                                                                         // any tile
        { { 0, 0, 1, 2 }, { 0, 0, 2, 1 }, { 1, 0, 1, 2 }, { 0, 1, 2, 1 }, { 0, 0, 1, 2 }, { 0, 0, 2, 1 } },  // two each
        { { 0, 0, 1, 1 }, { 0, 0, 1, 1 }, { 0, 0, 2, 2 }, { 1, 1, 1, 1 }, { 0, 0, 2, 2 }, { 0, 0, 1, 1 } },  // some pinned
    };
    static const koibl_cell C0 = { 0, 0 };
    koibl_stage_proto *s[6];
    koibl_queue *q[4];
    for (int i = 0; i < 4; i++) q[i] = koibl_queue_new(g, i == 3 ? 32 : 16);
    st_t a[6];
    for (int i = 0; i < 6; i++) {
        const koibl_rect m = masks[kind][i];
        a[i] = (st_t){ .id = (uint32_t)(i < 4 ? i : i - 4), .n = ITEMS, .spin = SPIN, .x = (uint32_t)m.x, .y = (uint32_t)m.y, .w = (uint32_t)m.w, .h = (uint32_t)m.h };
    }
    const koibl_any_fn fn[6] = { (koibl_any_fn)cs_src, (koibl_any_fn)cs_work, (koibl_any_fn)cs_work, (koibl_any_fn)cs_join, (koibl_any_fn)cs_gen, (koibl_any_fn)cs_gen };
    for (int i = 0; i < 6; i++) {
        s[i] = koibl_stage_proto_new_(g, fn[i], &a[i], sizeof(st_t));
        if (masks[kind][i].w) koibl_proto_tiles(s[i], masks[kind][i]);
        koibl_proto_instances(s[i], C0, 1);
    }
#define END(i) ((koibl_end){ s[i], C0, 0 })
    for (int i = 0; i < 3; i++) { koibl_proto_produce(END(i), q[i], 5); koibl_proto_consume(END(i + 1), q[i]); }
    koibl_proto_consume(END(3), q[3]);
    for (int i = 4; i < 6; i++) koibl_proto_produce(END(i), q[3], 6);
    const koibl_run_stats rs = koibl_run(g, (koibl_run_opts){ .workers = 4 });
    uint32_t bad = rs.error ? 1000u : 0u, outside = 0;
    koibl_print("ctxsteal "); koibl_print_u((uint64_t)kind); koibl_print(" tiles=");
    for (int i = 0; i < 6; i++) {
        koibl_state_read(koibl_proto_stage(s[i], C0, 0), &a[i], sizeof(st_t));
        bad += a[i].bad; outside += a[i].outside;
        koibl_print_u(a[i].tiles); koibl_print(i < 5 ? "," : "");
    }
    bad += (a[1].items != ITEMS) + (a[2].items != ITEMS) + (a[3].next[0] != ITEMS) + (a[3].next[1] != ITEMS) + (a[3].next[2] != ITEMS);
    koibl_print(" cycles="); koibl_print_u(rs.cycles); koibl_print(" steps="); koibl_print_u(rs.steps);
    koibl_print(" error="); koibl_print_u(rs.error); koibl_print(" outside="); koibl_print_u(outside);
    koibl_print(" bad="); koibl_print_u(bad); koibl_print("\n");
    return bad + outside;
}

int main(void) {
    uint32_t bad = 0;
    for (int k = 0; k < 3; k++) bad += run(k);
    koibl_print(bad ? "ctxsteal: FAIL\n" : "ctxsteal: PASS\n");
    koibl_exit(bad != 0);
}
