// koivg's CPU backend as a koibl graph (docs/planning/milestone3.md 4.1-4.3):
// the stages run on the tiles, main() on BlackParrot. Built by koiblcc:
//
//   koibl/driver/koiblcc tests/kvg/kvg.c -I$PWD/dependencies/koivg -I$PWD/tests/kvg \
//       -I$PWD/build/kvg/sweep/shapes-16-256 [-DKVG_PNG=0] [-DKVG_CONFIGS=1] [--cpu]
//   (scripts/kvg-sweep.sh makes the scene directories)
//
//   draw[0..D-1] --q[k][f]--> fine[0..F-1]
//
// draw and fine are two stage protos (milestone14.md P5), with D and F
// instances, bound all to all (koibl_bind_all: draw k's output f is fine f's
// input k). The draws run in cell 0; the fines in cell 0, or with
// KVG_SPREAD in cell 1. An instance finds its k or f from its index
// (koibl_instance_index) and its cell's buffers from its cell
// (koibl_cell_index). A config with `pin` keeps the draws and the fines on
// separate tiles (koibl_proto_tiles): draws on the cell's first column.
//
// draw k takes the draws the owner table gives it, in order, and runs the CPU
// backend's per-draw work on each (flatten, tile, sort, strips: the loop body
// of kvg__cpu_batch_draws, koivg.h:44615). It sends each strip, in pieces
// that fit an output's part of the output buffer, to the fine instance that owns the strip's
// tile row, then an end-of-draw marker to every fine instance. fine f merges
// the draws in order: draw d comes from queue q[owner[d]][f] (koibl_pop waits
// on that queue), and blends into its rows of the float target as the CPU
// backend's fine does (kvg__cpu_fine_strips, koivg.h:45356). It then encodes
// its rows to RGBA8 as kvg_encode does (kvg__cpu_encode_rows, koivg.h:46571).
// BlackParrot loads the scene kvg-tool encoded, runs the graph in several
// configurations, checks every row against the reference's CRCs, and prints
// the image as a PNG in hex.
#include "koibl.h"
#include "kvg_dev.h"
#include "kvg_scene.h"
#include "png.h"

// The scene: kvg-tool's NAME.scene.h, copied as kvg_scene_data.h into a
// directory on the include path (a fixed name: quotes don't survive -D
// through koiblcc's make).
#include "kvg_scene_data.h"

#define MAX_D 4
#define MAX_F 4
#define MAX_CELLS 2
#define END_OF_DRAW 0xffffffffu
#define DRAWN(dr) (((dr)->flags & (KVGS_DRAW_PATH | KVGS_DRAW_SKIP)) == KVGS_DRAW_PATH)

_Static_assert(sizeof(kvg__frame_info) == KVGS_INFO_WORDS * 4, "kvg__frame_info differs from the scene's");
_Static_assert(sizeof(kvg__coverage_monoid) == 20, "kvg__coverage_monoid differs from the scene's");

// States hold only 32-bit words: BlackParrot (RV64) writes them, the tiles
// (RV32) and x86 read them.
typedef struct {
    koibl_dptr scene, owner, scratch;
    koibl_dptr scratch_k[MAX_D];   // each instance's; scratch: its own (set at its start)
    uint32_t temp_cap, alphas_cap, strips_cap;   // bytes, words, strips
    uint32_t k, F, part;       // its index (set at its start), fine instances, words in an output's part of the buffer
    uint32_t lines_path;       // the path whose lines are in the scratch (~0: none)
    uint32_t lines_n, draw_mark;
    uint32_t overflow;         // kvg__cpu_overflow bits seen (a draw dropped)
    uint32_t temp_hwm, alphas_hwm, strips_hwm, draws, words;
} draw_t;

typedef struct {
    koibl_dptr scene, owner, target, out;      // its cell's (set at its start)
    koibl_dptr scene_c[MAX_CELLS], owner_c[MAX_CELLS], target_c[MAX_CELLS], out_c[MAX_CELLS];
    uint32_t f, F;             // its index (set at its start), fine instances
    uint32_t error;            // inputs ended before every draw's marker
    uint32_t popped[MAX_D];    // words popped per input (sizes bulk queues)
} fine_t;

static inline uint32_t align16(uint32_t n) { return (n + 15u) & ~15u; }

// A batch's kvg__cpu_batch, its arrays pointing into the scene
static void scene_batch(uint32_t *sc, uint32_t bi, kvg__cpu_batch *b) {
    const kvgs_header *hd = (const kvgs_header *)sc;
    const kvgs_batch *kb = (const kvgs_batch *)(sc + hd->batches_off) + bi;
    memset(b, 0, sizeof *b);
    memcpy(&b->info, kb->info, sizeof b->info);
    memcpy(&b->seed, kb->seed, sizeof b->seed);
    b->first_draw = kb->first_draw;
    b->draws_n = kb->draws_n;
    b->tags_n = kb->tags_n;
    b->points_n = kb->points_n;
    b->paths_n = kb->paths_n;
    b->transforms_n = kb->transforms_n;
    b->stroke_base = kb->stroke_base;
    b->tag_words = sc + kb->tag_words;
    b->coverage_words = sc + kb->coverage_words;
    b->points = (kvg_point *)(sc + kb->points);
    b->draw_tags = sc + kb->draw_tags;
    b->trims = (kvg__bbox *)(sc + kb->trims);
    b->transforms = (kvg_transform *)(sc + kb->transforms);
    b->styles = (kvg__style *)(sc + kb->styles);
}

static void draw_scratch(draw_t *s, kvg__cpu_scratch *x) {
    uint8_t *base = (uint8_t *)koibl_ptr(s->scratch);
    memset(x, 0, sizeof *x);
    x->temp = base;
    x->temp_cap = s->temp_cap;
    x->alphas = (kvg_u32 *)(base + s->temp_cap);
    x->alphas_cap = s->alphas_cap;
    x->strips = (kvg__strip *)(base + s->temp_cap + 4u * s->alphas_cap);
    x->strips_cap = s->strips_cap;
}

// Separate frames, so the stack holds one of them at a time
#define NOINLINE __attribute__((noinline))
static NOINLINE kvg_u32 flatten(const kvg__cpu_batch *b, const kvg__coverage_monoid *cm, const kvg__path_monoid *pm,
                                kvg__path_entry entry, kvg_u32 first, kvg_u32 end, kvg__segment *segments,
                                kvg__line *lines, unsigned capacity, kvg_bool *failed) {
    return kvg__cpu_flatten_path(b, cm, pm, entry, first, end, segments, lines, capacity, failed);
}
static NOINLINE void draw_path(kvg__cpu_scratch *x, const kvg__cpu_batch *b, const kvg__coverage_monoid *cm,
                               const kvg__line *lines, kvg_u32 lines_n, kvg_u32 d) {
    kvg__cpu_draw_path(x, b, cm, lines, lines_n, d);
}

// The CPU backend's work on one draw (kvg__cpu_batch_draws, koivg.h:44692-44721):
// its path's lines (unless the draw before, of the same path, made them),
// then its strips.
static NOINLINE void draw_strips(draw_t *s, uint32_t *sc, kvg__cpu_scratch *x, uint32_t di) {
    const kvgs_header *hd = (const kvgs_header *)sc;
    const kvgs_draw *dr = (const kvgs_draw *)(sc + hd->draws_off) + di;
    const kvgs_batch *kb = (const kvgs_batch *)(sc + hd->batches_off) + dr->batch;
    kvg__cpu_batch b;
    scene_batch(sc, dr->batch, &b);
    const kvg__coverage_monoid *cm = (const kvg__coverage_monoid *)(sc + kb->coverage_monoids);
    const kvg__path_monoid *pm = (const kvg__path_monoid *)(sc + kb->path_monoids);
    const kvg__path_entry *entries = (const kvg__path_entry *)(sc + kb->entries);
    const uint32_t *path_first = sc + kb->path_first;
    const uint32_t d = dr->local;
    x->strips_n = 0;
    x->alphas_n = 0;
    // the batch's segments, then the lines
    const uint32_t path_mark = align16(b.tags_n * (uint32_t)sizeof(kvg__segment));
    if (path_mark > x->temp_cap) { s->overflow |= kvg__cpu_overflow_temp; return; }
    kvg__line *lines = (kvg__line *)(x->temp + path_mark);
    const uint32_t tag = kvg__tag_byte(b.coverage_words, d);
    if ((tag & kvg__coverage_tag_previous) == 0u || s->lines_path != dr->path) {
        const uint32_t path = kvg__coverage_tag_prefix_tag_monoid_inclusive(b.coverage_words, cm, d).path_index - 1u;
        kvg_bool failed = kvg_false;
        s->lines_path = ~0u;
        s->lines_n = flatten(&b, cm, pm, entries[path], path_first[path], path_first[path + 1u],
                                           (kvg__segment *)x->temp, lines,
                                           (x->temp_cap - path_mark) / (uint32_t)sizeof(kvg__line), &failed);
        if (failed) { s->overflow |= kvg__cpu_overflow_temp; return; }
        s->draw_mark = path_mark + align16(s->lines_n * (uint32_t)sizeof(kvg__line));
        s->lines_path = dr->path;
    }
    x->temp_used = s->draw_mark;
    draw_path(x, &b, cm, lines, s->lines_n, d);
    if (x->overflow) { s->overflow |= x->overflow; x->strips_n = 0; }
    if (x->temp_used > s->temp_hwm) s->temp_hwm = (uint32_t)x->temp_used;
    if (x->alphas_n > s->alphas_hwm) s->alphas_hwm = x->alphas_n;
    if (x->strips_n > s->strips_hwm) s->strips_hwm = x->strips_n;
}

// Sends the draw's strips. A strip goes out in pieces of at most part - 3
// dense columns; only the last keeps the solid run (milestone3.md 4.3).
// Each queue has one producer, so a piece's words stay together.
static void send_strips(draw_t *s, const kvg__cpu_scratch *x, koibl_io *io) {
    for (uint32_t si = 0; si < x->strips_n; si++) {
        const kvg__strip p = x->strips[si];
        const int q = (int)(((p.xy >> 16) / KVG__TILE_HEIGHT) % s->F);
        const uint32_t dense = kvg__strip_dense(p), most = s->part - 3u;
        uint32_t col = 0;
        do {
            const uint32_t m = dense - col < most ? dense - col : most;
            const uint32_t solid = col + m == dense ? kvg__strip_solid(p) : 0u;
            koibl_emit(io, q, (int)m);
            koibl_emit(io, q, (int)(((p.xy & 0xffffu) + col) | (p.xy & 0xffff0000u)));
            koibl_emit(io, q, (int)(m | (solid << 12) | (kvg__strip_rows(p) << 24)));
            for (uint32_t j = 0; j < m; j++) koibl_emit(io, q, (int)x->alphas[p.alpha + col + j]);
            s->words += 3u + m;
            col += m;
        } while (col < dense);
    }
}

// The per-draw work runs on the stage's own stack, in DRAM: koivg's
// flattener and stroker need more than 2 KB of it (koiblcc's stack report).
__stage__ void kvg_draw(draw_t *s, koibl_io *io) {
    s->k = (uint32_t)koibl_instance_index();
    s->scratch = s->scratch_k[s->k];
    uint32_t *sc = (uint32_t *)koibl_ptr(s->scene);
    const kvgs_header *hd = (const kvgs_header *)sc;
    const kvgs_draw *draws = (const kvgs_draw *)(sc + hd->draws_off);
    const uint32_t *owner = (const uint32_t *)koibl_ptr(s->owner);
    kvg__cpu_scratch x;
    draw_scratch(s, &x);
    for (uint32_t d = 0; d < hd->draws_n; d++) {
        if (owner[d] != s->k || !DRAWN(&draws[d])) continue;
        draw_strips(s, sc, &x, d);
        send_strips(s, &x, io);
        for (uint32_t f = 0; f < s->F; f++) koibl_emit(io, (int)f, (int)END_OF_DRAW);
        s->words += s->F;
        s->draws++;
    }
}

// One strip piece blended into the target (kvg__cpu_fine_strips' solid,
// normal-mix path, koivg.h:45410-45447; the same operations per lane).
static void fine_blend(fine_t *s, koibl_io *io, int in, const float *color, uint32_t m) {
    const kvgs_header *hd = (const kvgs_header *)koibl_ptr(s->scene);
    float *target = (float *)koibl_ptr(s->target);
    int w2[2];
    koibl_pop_n(io, in, w2, 2);
    const uint32_t xy = (uint32_t)w2[0], widths = (uint32_t)w2[1];
    const uint32_t sx = xy & 0xffffu, y0 = xy >> 16;
    const uint32_t solid = (widths >> 12) & 0xfffu, rows = (widths >> 24) & 0xfu;
    const uint32_t W = hd->width, h = hd->height - y0 < 4u ? hd->height - y0 : 4u;
    const uint32_t hmask = (1u << h) - 1u, rm = rows & hmask;
    const int full = rm == hmask, opaque = color[3] == 1.0f;
    const float row_mask[4] = { (rm & 1u) ? 1.0f : 0.0f, (rm & 2u) ? 1.0f : 0.0f,
                                (rm & 4u) ? 1.0f : 0.0f, (rm & 8u) ? 1.0f : 0.0f };
    int alphas[8];
    uint32_t have = 0, used = 0;
    for (uint32_t i = 0; i < m + solid; i++) {
        uint32_t aw = 0;
        if (i < m) {
            if (used == have) {
                have = m - i < 8u ? m - i : 8u;
                koibl_pop_n(io, in, alphas, (int)have);
                used = 0;
            }
            aw = (uint32_t)alphas[used++];
        }
        const uint32_t x = sx + i;
        if (x >= W) continue;
        float *t = target + ((size_t)y0 * W + x) * 4u;
        if (opaque && full && i >= m && h == 4u) {
            for (uint32_t r = 0; r < 4u; r++, t += (size_t)W * 4u)
                for (uint32_t k = 0; k < 4u; k++) t[k] = color[k];
            continue;
        }
        for (uint32_t r = 0; r < h; r++, t += (size_t)W * 4u) {
            const float a = i < m ? ((float)((aw >> (8u * r)) & 0xffu) * (1.0f / 255.0f)) * row_mask[r] : row_mask[r];
            const float inv = 1.0f - color[3] * a;
            for (uint32_t k = 0; k < 4u; k++) t[k] = color[k] * a + t[k] * inv;
        }
    }
}

// Tile row tr to RGBA8, as kvg_encode (sRGB, dithered, koivg.h:46571)
static void fine_encode(fine_t *s, uint32_t tr) {
    const kvgs_header *hd = (const kvgs_header *)koibl_ptr(s->scene);
    const float *target = (const float *)koibl_ptr(s->target);
    uint32_t *out = (uint32_t *)koibl_ptr(s->out);
    const uint32_t W = hd->width, y1 = tr * 4u + 4u < hd->height ? tr * 4u + 4u : hd->height;
    for (uint32_t y = tr * 4u; y < y1; y++)
        for (uint32_t x = 0; x < W; x++) {
            const float *p = target + ((size_t)y * W + x) * 4u;
            const koi_f32_4 c = kvg__encode_pixel(koi_f32_4_make(p[0], p[1], p[2], p[3]), kvg_encoding_srgb, x, y, 255.0f, 0u);
            const float v[4] = { c.x, c.y, c.z, c.w };
            uint32_t word = 0;
            for (int k = 0; k < 4; k++) word |= (uint32_t)(uint8_t)(fminf(fmaxf(v[k], 0.0f), 1.0f) * 255.0f + 0.5f) << (8 * k);
            out[(size_t)y * W + x] = word;
        }
}

__stage__ void kvg_fine(fine_t *s, koibl_io *io) {
    const int c = koibl_cell_index();
    s->f = (uint32_t)koibl_instance_index();
    s->scene = s->scene_c[c]; s->owner = s->owner_c[c]; s->target = s->target_c[c]; s->out = s->out_c[c];
    uint32_t *sc = (uint32_t *)koibl_ptr(s->scene);
    const kvgs_header *hd = (const kvgs_header *)sc;
    const kvgs_draw *draws = (const kvgs_draw *)(sc + hd->draws_off);
    const uint32_t *owner = (const uint32_t *)koibl_ptr(s->owner);
    const uint32_t rows = (hd->height + 3u) / 4u;
    float *target = (float *)koibl_ptr(s->target);
    for (uint32_t tr = s->f; tr < rows; tr += s->F) {   // its rows cleared (the target's clear color)
        const uint32_t y1 = tr * 4u + 4u < hd->height ? tr * 4u + 4u : hd->height;
        for (size_t i = (size_t)tr * 4u * hd->width; i < (size_t)y1 * hd->width; i++)
            for (int k = 0; k < 4; k++) target[i * 4u + k] = hd->clear[k];
    }
    for (uint32_t d = 0; d < hd->draws_n; d++) {      // the draws in order
        const kvgs_draw *dr = &draws[d];
        if (!DRAWN(dr)) continue;
        const int in = (int)owner[d];
        for (;;) {
            int hdr;
            if (!koibl_pop(io, in, &hdr, 1)) { s->error = 1; return; }   // a draw stage stopped early
            if ((uint32_t)hdr == END_OF_DRAW) { s->popped[in]++; break; }
            fine_blend(s, io, in, dr->color, (uint32_t)hdr);
            s->popped[in] += 3u + (uint32_t)hdr;
        }
    }
    for (uint32_t row = s->f; row < rows; row += s->F) {
        fine_encode(s, row);
        koibl_yield();                  // a tile row at a time, as the step version
    }
}

/* ------------------------------------------------------------ BlackParrot */

#ifndef KVG_PNG
#define KVG_PNG 1                  // print the first run's image (as PNG hex)
#endif
#define MAX_W 1024
#define TEMP_BYTES (2u << 20)       // a draw instance's scratch: temp, alphas, strips
#define ALPHA_WORDS (128u << 10)
#define STRIPS_N (32u << 10)
#define STREAM_CAP 256              // a queue's words, streaming
#ifndef KVG_SPREAD
#define KVG_SPREAD 0                // 1: draws in cell 0, the fines in cell 1 (milestone4.md 4.4)
#endif

typedef struct { int D, F, workers, bulk, pin; } config;
// KVG_CONFIGS 0: the check set; 1: the P4 sweep (workers, then D x F at 4
// workers); 2: the multi-cell check; 4: the memory comparison (B20's
// streaming and bulk D2 F2 w4; F = 2 keeps an output's part at 64, so it spreads);
// 5-7: streaming, the D x F that fill two cells (B40); 8: draws and fines
// on separate tiles (pin). A bulk run sizes its queues from the last
// streaming run with the same D and F, so each bulk config follows one.
#ifndef KVG_CONFIGS
#define KVG_CONFIGS 0
#endif
static const config configs[] = {
#if KVG_CONFIGS == 0
    { 1, 1, 1, 0 }, { 2, 2, 4, 0 }, { 2, 2, 4, 1 }, { 1, 3, 4, 0 }, { 3, 1, 4, 0 },
#elif KVG_CONFIGS == 2
    { 2, 3, 8, 0 },                 // the multi-cell check (KVG_SPREAD): 8 workers per cell
#elif KVG_CONFIGS == 4
    { 2, 2, 4, 0 }, { 2, 2, 4, 1 },
#elif KVG_CONFIGS == 5
    { 2, 2, 4, 0 }, { 2, 4, 4, 0 }, { 4, 2, 4, 0 },   // more stages for all 8 tiles of manycore2c
#elif KVG_CONFIGS == 6
    { 3, 3, 4, 0 },                 // (B40: across cells only with -DKOIBL_BRIDGE_SPILL=0, until M14 P0 took the queue limit away)
#elif KVG_CONFIGS == 7
    { 4, 4, 4, 0 },                 // across cells since M14 P5 (B40: 16 recvs > the 12-stage cache)
#elif KVG_CONFIGS == 8
    { 2, 2, 4, 0, 1 }, { 4, 4, 4, 0, 1 },   // pinned apart: draws on tile column 0, fines on the rest
#else
    { 2, 2, 1, 0 }, { 2, 2, 1, 1 }, { 2, 2, 2, 0 }, { 2, 2, 3, 0 }, { 2, 2, 4, 0 }, { 2, 2, 4, 1 },
    { 1, 1, 4, 0 }, { 1, 2, 4, 0 }, { 1, 3, 4, 0 }, { 1, 3, 4, 1 }, { 1, 4, 4, 0 }, { 2, 1, 4, 0 }, { 3, 1, 4, 0 },
    { 2, 3, 4, 0 }, { 3, 2, 4, 0 }, { 2, 4, 4, 0 }, { 4, 2, 4, 0 }, { 3, 3, 4, 0 }, { 4, 4, 4, 0 },
#endif
};

static const kvgs_header *hd;
// Per cell: each cell's fine stages read the scene and owner table and
// write the target and image rows in their own cell's DRAM (cell 0 only,
// unless KVG_SPREAD).
static koibl_dptr d_scene[MAX_CELLS], d_owner[MAX_CELLS], d_target[MAX_CELLS], d_out[MAX_CELLS];
static koibl_dptr d_scratch[MAX_D];
static int n_cells = 1, cur_F = 1;

static int fine_cell(void) { return n_cells > 1 ? 1 : 0; }
static uint32_t popped[MAX_D][MAX_F];          // words per queue, from the last streaming run
static uint8_t row_buf[4 * MAX_W];

static const uint8_t *read_row(void *unused, uint32_t y) {
    (void)unused;
    const int f = (int)((y / KVG__TILE_HEIGHT) % (uint32_t)cur_F);   // the fine instance that wrote row y
    (void)f;                        // every fine instance writes its rows in the fines' cell
    koibl_read(row_buf, d_out[fine_cell()] + y * hd->width * 4u, hd->width * 4u);
    return row_buf;
}

static void put_hex(void *unused, const uint8_t *p, uint32_t n) {
    static char line[2 * 32 + 2];
    static uint32_t at;
    (void)unused;
    for (uint32_t i = 0; i < n; i++) {
        line[at++] = "0123456789abcdef"[p[i] >> 4];
        line[at++] = "0123456789abcdef"[p[i] & 15];
        if (at == 64) { line[at++] = '\n'; line[at] = 0; koibl_print(line); at = 0; }
    }
    if (!p) { line[at++] = '\n'; line[at] = 0; if (at > 1) koibl_print(line); at = 0; }
}

static uint32_t bad_rows(void) {
    const uint32_t *crc = (const uint32_t *)hd + hd->row_crc_off;
    uint32_t bad = 0;
    for (uint32_t y = 0; y < hd->height; y++)
        if (kvgs_crc32(0, read_row(0, y), hd->width * 4u) != crc[y]) bad++;
    return bad;
}

static int run(const config *c, int print_png) {
    const int D = c->D, F = c->F, part = 128 / F;
    uint32_t owner[4096];
    for (uint32_t d = 0; d < hd->draws_n; d++) {
        const kvgs_draw *dr = (const kvgs_draw *)((const uint32_t *)hd + hd->draws_off) + d;
        owner[d] = dr->path % (uint32_t)D;
    }
    for (int c = 0; c < n_cells; c++) koibl_write(d_owner[c], owner, hd->draws_n * 4u);
    cur_F = F;

    const int fc = fine_cell();
    const koibl_cell C0 = { 0, 0 }, FC = { fc, 0 };
    koibl_graph *g = koibl_graph_new_grid(fc + 1, 1);
    draw_t dst = { .scene = d_scene[0], .owner = d_owner[0],
                   .temp_cap = TEMP_BYTES, .alphas_cap = ALPHA_WORDS, .strips_cap = STRIPS_N,
                   .F = (uint32_t)F, .part = (uint32_t)part, .lines_path = ~0u };
    for (int k = 0; k < MAX_D; k++) dst.scratch_k[k] = d_scratch[k];
    koibl_stage_proto *draw = koibl_stage_proto_new(g, kvg_draw, &dst, sizeof dst);
    koibl_proto_cells(draw, (koibl_rect){ 0, 0, 1, 1 });
    koibl_proto_instances(draw, C0, D);
    fine_t fst = { .F = (uint32_t)F };
    for (int k = 0; k < n_cells; k++) {
        fst.scene_c[k] = d_scene[k]; fst.owner_c[k] = d_owner[k]; fst.target_c[k] = d_target[k]; fst.out_c[k] = d_out[k];
    }
    koibl_stage_proto *fine = koibl_stage_proto_new(g, kvg_fine, &fst, sizeof fst);
    koibl_proto_cells(fine, (koibl_rect){ fc, 0, 1, 1 });
    koibl_proto_instances(fine, FC, F);
    if (c->pin) {                       // draws on tile column 0, fines on the others
        int tx, ty;
        koibl_cell_tiles(&tx, &ty);
        koibl_proto_tiles(draw, (koibl_rect){ 0, 0, 1, ty });
        koibl_proto_tiles(fine, (koibl_rect){ 1, 0, tx - 1, ty });
    }
    int cap = STREAM_CAP;
    if (c->bulk) {                      // the largest queue the last streaming run saw
        cap = 0;
        for (int k = 0; k < D; k++)
            for (int f = 0; f < F; f++) if ((int)popped[k][f] + part > cap) cap = (int)popped[k][f] + part;
    }
    koibl_queue *qs[MAX_D * MAX_F];
    if (koibl_bind_all(g, (koibl_end){ draw, C0, 0 }, (koibl_end){ fine, FC, 0 }, cap, qs) != D * F) {
        koibl_print("kvg: binding failed\n");
        return 1;
    }
    koibl_run_stats rs = koibl_run(g, (koibl_run_opts){ .workers = c->workers, .bulk = c->bulk });

    uint32_t errors = rs.error ? 1000u : 0u, temp = 0, alphas = 0, strips = 0, words = 0, hwm = 0, qsum = 0;
    for (int k = 0; k < D; k++) {
        draw_t st;
        koibl_state_read(koibl_proto_stage(draw, C0, k), &st, sizeof st);
        if (st.overflow) { errors += 100; koibl_print("draw: scratch overflow\n"); }
        if (st.temp_hwm > temp) temp = st.temp_hwm;
        if (st.alphas_hwm > alphas) alphas = st.alphas_hwm;
        if (st.strips_hwm > strips) strips = st.strips_hwm;
        words += st.words;
        for (int f = 0; f < F; f++) {
            const uint32_t h = koibl_queue_hwm(qs[k * F + f]);
            if (h > hwm) hwm = h;
            qsum += h;
        }
    }
    for (int f = 0; f < F; f++) {
        fine_t st;
        koibl_state_read(koibl_proto_stage(fine, FC, f), &st, sizeof st);
        if (st.error) errors += 10;
        if (!c->bulk) for (int k = 0; k < D; k++) popped[k][f] = st.popped[k];
    }
    const uint32_t bad = bad_rows();
    errors += bad;
    koibl_print(c->bulk ? "bulk   " : "stream "); koibl_print("D="); koibl_print_u((uint64_t)D);
    koibl_print(" F="); koibl_print_u((uint64_t)F); koibl_print(" w="); koibl_print_u((uint64_t)c->workers);
    if (c->pin) koibl_print(" pinned");
    koibl_print(" cycles="); koibl_print_u(rs.cycles); koibl_print(" steps="); koibl_print_u(rs.steps);
    koibl_print(" words="); koibl_print_u(words); koibl_print(" qhwm="); koibl_print_u(hwm); koibl_print(" qsum="); koibl_print_u(qsum);
    koibl_print(" temp="); koibl_print_u(temp); koibl_print(" alphas="); koibl_print_u(alphas);
    koibl_print(" strips="); koibl_print_u(strips); koibl_print(" bad_rows="); koibl_print_u(bad);
    koibl_print(" errors="); koibl_print_u(errors); koibl_print("\n");
    if (print_png && bad == 0) {
        koibl_print("PNG-BEGIN\n");
        png_write_rows(read_row, 0, hd->width, hd->height, put_hex, 0);
        put_hex(0, 0, 0);
        koibl_print("PNG-END\n");
    }
    return errors != 0;
}

int main(void) {
    hd = (const kvgs_header *)kvg_scene_blob;
    if (hd->magic != KVGS_MAGIC || hd->width > MAX_W || hd->draws_n > 4096) {
        koibl_print("kvg: bad scene\n");
        koibl_exit(1);
    }
    if (KVG_SPREAD) n_cells = koibl_cells() < MAX_CELLS ? koibl_cells() : MAX_CELLS;
    for (int c = 0; c < n_cells; c++) {
        d_scene[c] = koibl_alloc_in(c, kvg_scene_words * 4u);
        koibl_write(d_scene[c], kvg_scene_blob, kvg_scene_words * 4u);
        d_owner[c] = koibl_alloc_in(c, hd->draws_n * 4u);
        d_target[c] = koibl_alloc_in(c, hd->width * hd->height * 16u);
        d_out[c] = koibl_alloc_in(c, hd->width * hd->height * 4u);
    }
    for (int k = 0; k < MAX_D; k++) {
        d_scratch[k] = koibl_alloc(TEMP_BYTES + 4u * ALPHA_WORDS + STRIPS_N * (uint32_t)sizeof(kvg__strip));
    }
    koibl_print("kvg: "); koibl_print_u(hd->width); koibl_print("x"); koibl_print_u(hd->height);
    koibl_print(" draws="); koibl_print_u(hd->draws_n); koibl_print(" strips="); koibl_print_u(hd->strips_n);
    koibl_print(" alphas="); koibl_print_u(hd->alphas_n);
    koibl_print(" cells="); koibl_print_u((uint64_t)n_cells); koibl_print("\n");
    int bad = 0;
    for (unsigned i = 0; i < sizeof configs / sizeof configs[0]; i++)
        if (!(n_cells > 1 && configs[i].bulk))   // bulk mode keeps its queues in one cell
            bad += run(&configs[i], KVG_PNG && i == 0);
    koibl_print(bad ? "kvg: FAIL\n" : "kvg: PASS\n");
    koibl_exit(bad);
}
