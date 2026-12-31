// Stage protos (milestone14.md P1): a graph on a grid of two cells, protos
// with instances per cell, the index macros, koibl_bind with instance
// indexes, the four binding patterns, and placements koibl_run refuses.
// On one cell (x86, BlackParrot) the grid's two cells run on that one.
#include "koibl.h"

#ifndef PR_N
#define PR_N 20                       // items per output
#endif

// indexes: every instance sends its indexes to its cell's collector
typedef struct { uint32_t unused; } idx_t;
typedef struct { uint32_t n; uint32_t rec[8][6]; } coll_t;

__stage__ void pr_idx(idx_t *s, koibl_io *io) {
    (void)s;
    const int r[6] = { koibl_cell_index(), koibl_cell_x(), koibl_instance_index(), koibl_instance_count(),
                       koibl_global_index(), koibl_global_count() };
    koibl_emit_n(io, 0, r, 6);
}

__stage__ void pr_coll(coll_t *s, koibl_io *io) {
    int r[6];
    while (koibl_pop_n(io, 0, r, 6) == 6) {
        if (s->n < 8)
            for (int k = 0; k < 6; k++) s->rec[s->n][k] = (uint32_t)r[k];
        s->n++;
    }
}

// fan: instance a sends PR_N items to each output o: a's global index, o, k
typedef struct { uint32_t outs; } fan_t;
// chk: mode 0 (all): input i is producer i, its port is my index;
// mode 1 (each): input 0 is producer (my index), port 0;
// mode 2 (split): input i is producer i, its port is my cell; read to the end
typedef struct { uint32_t ins, mode, got, bad; } chk_t;

__stage__ void pr_fan(fan_t *s, koibl_io *io) {
    const int ga = koibl_global_index();
    for (int o = 0; o < (int)s->outs; o++)
        for (int k = 0; k < PR_N; k++) koibl_emit(io, o, ga << 16 | o << 8 | k);
}

__stage__ void pr_chk(chk_t *s, koibl_io *io) {
    const int me = koibl_instance_index(), cell = koibl_cell_index();
    for (int i = 0; i < (int)s->ins; i++) {
        const int src = s->mode == 1 ? me : i, port = s->mode == 0 ? me : s->mode == 1 ? 0 : cell;
        int v, k = 0;
        while (koibl_pop(io, i, &v, 1) == 1) {
            if ((v >> 16) != src || (v >> 8 & 255) != port || (s->mode != 2 && (v & 255) != k)) s->bad++;
            s->got++;
            k++;
            if (s->mode != 2 && k == PR_N) break;
        }
        if (s->mode != 2 && k != PR_N) s->bad++;
    }
}

// many: PR_MANY producers (pr_fan, one output) merged into one counter
#ifndef PR_MANY
#define PR_MANY 70                    // with the counter, 71 stages in one cell: three mask words
#endif
typedef struct { uint32_t got, bad, per[PR_MANY]; } cnt_t;

__stage__ void pr_cnt(cnt_t *s, koibl_io *io) {
    int v;
    while (koibl_pop(io, 0, &v, 1) == 1) {
        const int src = v >> 16;
        if (src < 0 || src >= PR_MANY || (v & 255) != (int)s->per[src] || (v >> 8 & 255)) s->bad++;
        else s->per[src]++;
        s->got++;
    }
}

// tiles: each step records the tile it ran on (bit y * 4 + x)
typedef struct { uint32_t n, tiles; } tsrc_t;
typedef struct { uint32_t got, tiles; } tdst_t;

__stage__ void pr_tsrc(tsrc_t *s, koibl_io *io) {
    for (; s->n < PR_N * 4; s->n++) {
        s->tiles |= 1u << (koibl_tile_y() * 4 + koibl_tile_x());
        koibl_emit(io, 0, (int)s->n);
        if (s->n % 8 == 7) koibl_yield();     // go on at a later step, maybe on another tile
    }
}

__stage__ void pr_tdst(tdst_t *s, koibl_io *io) {
    int v;
    while (koibl_pop(io, 0, &v, 1) == 1) {
        s->tiles |= 1u << (koibl_tile_y() * 4 + koibl_tile_x());
        s->got++;
    }
}

static int fails;
static void check(const char *what, int ok) {
    koibl_print(ok ? "  ok   " : "  FAIL "); koibl_print(what); koibl_print("\n");
    if (!ok) fails++;
}

static const koibl_cell C0 = { 0, 0 }, C1 = { 1, 0 };

// The grid's cells: instances in both, collectors' records checked.
static void test_indexes(void) {
    koibl_graph *g = koibl_graph_new_grid(2, 1);
    koibl_stage_proto *idx = koibl_stage_proto_new(g, pr_idx, &(idx_t){ 0 }, sizeof(idx_t));
    koibl_proto_instances(idx, C0, 3);
    koibl_proto_instances(idx, C1, 2);
    koibl_stage_proto *coll = koibl_stage_proto_new(g, pr_coll, &(coll_t){ 0 }, sizeof(coll_t));
    koibl_proto_instances(coll, C0, 1);
    koibl_proto_instances(coll, C1, 1);
    koibl_queue *q0 = koibl_bind_merge(g, (koibl_end){ idx, C0, 0 }, (koibl_end){ coll, C0, 0 }, 64, 6);
    koibl_queue *q1 = koibl_bind_merge(g, (koibl_end){ idx, C1, 0 }, (koibl_end){ coll, C1, 0 }, 64, 6);
    check("indexes: merge made two queues", q0 && q1);
    koibl_run_stats rs = koibl_run(g, (koibl_run_opts){ .workers = 4 });
    check("indexes: run", !rs.error);
    const int n[2] = { 3, 2 }, off[2] = { 0, 3 };
    for (int c = 0; c < 2; c++) {
        coll_t r;
        koibl_state_read(koibl_proto_stage(coll, (koibl_cell){ c, 0 }, 0), &r, sizeof r);
        int ok = r.n == (uint32_t)n[c];
        uint32_t seen = 0;
        for (uint32_t k = 0; ok && k < r.n; k++) {
            const uint32_t *e = r.rec[k];
            ok = e[0] == (uint32_t)c && e[1] == (uint32_t)c && e[2] < (uint32_t)n[c] && e[3] == (uint32_t)n[c] &&
                 e[4] == (uint32_t)off[c] + e[2] && e[5] == 5 && !(seen >> e[2] & 1);
            seen |= 1u << e[2];
        }
        check(c ? "indexes: cell 1's two instances" : "indexes: cell 0's three instances", ok);
    }
}

// koibl_bind_all, koibl_bind_each: producers in cell 0, consumers in cell 1.
static void test_all_each(int each) {
    koibl_graph *g = koibl_graph_new_grid(2, 1);
    const int na = 2, nb = each ? 2 : 3;
    koibl_stage_proto *fan = koibl_stage_proto_new(g, pr_fan, &(fan_t){ (uint32_t)(each ? 1 : nb) }, sizeof(fan_t));
    koibl_proto_cells(fan, (koibl_rect){ 0, 0, 1, 1 });
    koibl_proto_instances(fan, C0, na);
    koibl_stage_proto *chk = koibl_stage_proto_new(g, pr_chk, &(chk_t){ (uint32_t)(each ? 1 : na), (uint32_t)each, 0, 0 }, sizeof(chk_t));
    koibl_proto_cells(chk, (koibl_rect){ 1, 0, 1, 1 });
    koibl_proto_instances(chk, C1, nb);
    koibl_queue *qs[6];
    const int k = each ? koibl_bind_each(g, (koibl_end){ fan, C0, 0 }, (koibl_end){ chk, C1, 0 }, 64, 4, qs)
                       : koibl_bind_all(g, (koibl_end){ fan, C0, 0 }, (koibl_end){ chk, C1, 0 }, 64, 4, qs);
    check(each ? "each: two queues" : "all: six queues", k == (each ? 2 : 6));
    koibl_run_stats rs = koibl_run(g, (koibl_run_opts){ .workers = 4 });
    check(each ? "each: run" : "all: run", !rs.error);
    uint32_t got = 0, bad = 0;
    for (int b = 0; b < nb; b++) {
        chk_t r;
        koibl_state_read(koibl_proto_stage(chk, C1, b), &r, sizeof r);
        got += r.got; bad += r.bad;
    }
    check(each ? "each: every item, from instance i to instance i" : "all: every item, every pair",
          !bad && got == (uint32_t)(each ? na : na * nb) * PR_N);
}

// koibl_bind_split: two producers in cell 0, one output per cell; two
// consumer instances in each cell share each queue.
static void test_split(void) {
    koibl_graph *g = koibl_graph_new_grid(2, 1);
    koibl_stage_proto *fan = koibl_stage_proto_new(g, pr_fan, &(fan_t){ 2 }, sizeof(fan_t));
    koibl_proto_cells(fan, (koibl_rect){ 0, 0, 1, 1 });
    koibl_proto_instances(fan, C0, 2);
    koibl_stage_proto *chk = koibl_stage_proto_new(g, pr_chk, &(chk_t){ 2, 2, 0, 0 }, sizeof(chk_t));
    koibl_proto_instances(chk, C0, 2);
    koibl_proto_instances(chk, C1, 2);
    const int k = koibl_bind_split(g, (koibl_end){ fan, C0, 0 }, chk, (koibl_rect){ 0, 0, 2, 1 }, 64, 4, NULL);
    check("split: four queues", k == 4);
    koibl_run_stats rs = koibl_run(g, (koibl_run_opts){ .workers = 4 });
    check("split: run", !rs.error);
    for (int c = 0; c < 2; c++) {
        uint32_t got = 0, bad = 0;
        for (int b = 0; b < 2; b++) {
            chk_t r;
            koibl_state_read(koibl_proto_stage(chk, (koibl_cell){ c, 0 }, b), &r, sizeof r);
            got += r.got; bad += r.bad;
        }
        check(c ? "split: cell 1 got its share" : "split: cell 0 got its share", !bad && got == 2u * PR_N);
    }
}

// More stages in a cell than one mask word holds (milestone14.md P5: no
// stage limit): PR_MANY producers into one queue, whose producers' range
// spans three mask words.
static void test_many(void) {
    koibl_graph *g = koibl_graph_new_grid(1, 1);
    koibl_stage_proto *fan = koibl_stage_proto_new(g, pr_fan, &(fan_t){ 1 }, sizeof(fan_t));
    koibl_proto_instances(fan, C0, PR_MANY);
    koibl_stage_proto *cnt = koibl_stage_proto_new(g, pr_cnt, &(cnt_t){ 0 }, sizeof(cnt_t));
    koibl_proto_instances(cnt, C0, 1);
    koibl_queue *q = koibl_bind_merge(g, (koibl_end){ fan, C0, 0 }, (koibl_end){ cnt, C0, 0 }, 64, 4);
    check("many: one merged queue", q != NULL);
    koibl_run_stats rs = koibl_run(g, (koibl_run_opts){ .workers = 4 });
    check("many: run", !rs.error);
    cnt_t r;
    koibl_state_read(koibl_proto_stage(cnt, C0, 0), &r, sizeof r);
    int ok = !r.bad && r.got == (uint32_t)PR_MANY * PR_N;
    for (int i = 0; ok && i < PR_MANY; i++) ok = r.per[i] == PR_N;
    check("many: every item of every producer, in order", ok);
}

// koibl_proto_tiles: the producers only on tile (0, 0), the consumers only on
// the cell's last tile; every step lands on its proto's tile.
static void test_tiles(void) {
    int tx, ty;
    koibl_cell_tiles(&tx, &ty);
    koibl_graph *g = koibl_graph_new_grid(1, 1);
    koibl_stage_proto *src = koibl_stage_proto_new(g, pr_tsrc, &(tsrc_t){ 0, 0 }, sizeof(tsrc_t));
    koibl_proto_tiles(src, (koibl_rect){ 0, 0, 1, 1 });
    koibl_proto_instances(src, C0, 2);
    koibl_stage_proto *dst = koibl_stage_proto_new(g, pr_tdst, &(tdst_t){ 0, 0 }, sizeof(tdst_t));
    koibl_proto_tiles(dst, (koibl_rect){ tx - 1, ty - 1, 1, 1 });
    koibl_proto_instances(dst, C0, 2);
    koibl_queue *qs[2];
    check("tiles: two queues", koibl_bind_each(g, (koibl_end){ src, C0, 0 }, (koibl_end){ dst, C0, 0 }, 16, 4, qs) == 2);
    koibl_run_stats rs = koibl_run(g, (koibl_run_opts){ .workers = tx * ty });
    check("tiles: run", !rs.error);
    uint32_t st = 0, dt = 0, got = 0;
    for (int i = 0; i < 2; i++) {
        tsrc_t a; tdst_t b;
        koibl_state_read(koibl_proto_stage(src, C0, i), &a, sizeof a);
        koibl_state_read(koibl_proto_stage(dst, C0, i), &b, sizeof b);
        st |= a.tiles; dt |= b.tiles; got += b.got;
    }
    check("tiles: every item", got == 2u * 4 * PR_N);
    check("tiles: the producers on tile (0, 0) only", st == 1u);
    check("tiles: the consumers on the last tile only", dt == 1u << ((ty - 1) * 4 + (tx - 1)));
}

// Placements koibl_run refuses.
static void test_refused(void) {
    int tx, ty;
    koibl_cell_tiles(&tx, &ty);
    {
        koibl_graph *g = koibl_graph_new_grid(2, 1);
        koibl_stage_proto *p = koibl_stage_proto_new(g, pr_idx, &(idx_t){ 0 }, sizeof(idx_t));
        check("default instances: the tiles in a cell", koibl_proto_count(p, C0) == tx * ty);
        koibl_stage_proto *q = koibl_stage_proto_new(g, pr_coll, &(coll_t){ 0 }, sizeof(coll_t));
        koibl_proto_cells(q, (koibl_rect){ 1, 0, 2, 1 });          // leaves the grid
        check("refused: cell rectangle outside the grid", koibl_run(g, (koibl_run_opts){ .workers = 2 }).error != 0);
    }
    {
        koibl_graph *g = koibl_graph_new_grid(2, 1);
        koibl_stage_proto *p = koibl_stage_proto_new(g, pr_idx, &(idx_t){ 0 }, sizeof(idx_t));
        koibl_proto_instances(p, C0, 2);
        koibl_stage_proto *c = koibl_stage_proto_new(g, pr_coll, &(coll_t){ 0 }, sizeof(coll_t));
        koibl_proto_instances(c, C0, 1);
        koibl_bind(g, (koibl_end){ p, C0, 5 }, (koibl_end){ c, C0, 0 }, 64, 6);   // no instance 5
        check("refused: instance index out of range", koibl_run(g, (koibl_run_opts){ .workers = 2 }).error != 0);
    }
    {
        koibl_graph *g = koibl_graph_new_grid(1, 1);
        koibl_stage_proto *p = koibl_stage_proto_new(g, pr_idx, &(idx_t){ 0 }, sizeof(idx_t));
        koibl_proto_instances(p, C0, 2);
        koibl_stage_proto *c = koibl_stage_proto_new(g, pr_coll, &(coll_t){ 0 }, sizeof(coll_t));
        koibl_proto_instances(c, C0, 1);
        koibl_bind(g, (koibl_end){ p, C0, 0 }, (koibl_end){ c, C0, 0 }, 64, 6);   // instance 1 has no output
        check("refused: instances with different ports", koibl_run(g, (koibl_run_opts){ .workers = 2 }).error != 0);
    }
    {
        koibl_graph *g = koibl_graph_new_grid(2, 1);
        koibl_stage_proto *p = koibl_stage_proto_new(g, pr_idx, &(idx_t){ 0 }, sizeof(idx_t));
        koibl_proto_instances(p, C0, 1);
        koibl_stage_proto *c = koibl_stage_proto_new(g, pr_coll, &(coll_t){ 0 }, sizeof(coll_t));
        koibl_proto_cells(c, (koibl_rect){ 0, 0, 1, 1 });
        koibl_bind(g, (koibl_end){ p, C0, 0 }, (koibl_end){ c, C1, 0 }, 64, 6);   // c has no cell 1
        check("refused: a binding outside the proto's cells", koibl_run(g, (koibl_run_opts){ .workers = 2 }).error != 0);
    }
    if (koibl_cells() > 1) {
        koibl_graph *g = koibl_graph_new_grid(koibl_cells() + 1, 1);
        koibl_stage_proto *p = koibl_stage_proto_new(g, pr_idx, &(idx_t){ 0 }, sizeof(idx_t));
        koibl_proto_cells(p, (koibl_rect){ 0, 0, 1, 1 });
        koibl_proto_instances(p, C0, 1);
        koibl_stage_proto *c = koibl_stage_proto_new(g, pr_coll, &(coll_t){ 0 }, sizeof(coll_t));
        koibl_proto_cells(c, (koibl_rect){ 0, 0, 1, 1 });
        koibl_proto_instances(c, C0, 1);
        koibl_bind(g, (koibl_end){ p, C0, 0 }, (koibl_end){ c, C0, 0 }, 64, 6);
        check("refused: a grid with more cells than the machine", koibl_run(g, (koibl_run_opts){ .workers = 2 }).error != 0);
    }
}

int main(void) {
    koibl_print("protos cells="); koibl_print_u((uint64_t)koibl_cells()); koibl_print("\n");
    test_indexes();
    test_all_each(0);
    test_all_each(1);
    test_split();
    test_tiles();
    test_many();
    test_refused();
    koibl_print(fails ? "protos: FAIL\n" : "protos: PASS\n");
    koibl_exit(fails != 0);
}
