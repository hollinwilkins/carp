// koivg's CPU backend as a carp graph (docs/planning/milestone3.md 4.1-4.3):
// the stages run on the tiles, main() on BlackParrot. Built by carpcc:
//
//   carp/driver/carpcc tests/kvg/kvg.c -I$PWD/third_party/koivg -I$PWD/tests/kvg \
//       -I$PWD/build/kvg/sweep/shapes-16-256 [-DKVG_PNG=0] [-DKVG_CONFIGS=1] [--x86]
//   (scripts/kvg-sweep.sh makes the scene directories)
//
//   draw[0..D-1] --q[k][f]--> fine[0..F-1]
//
// draw k takes the draws the owner table gives it, in order, and runs the CPU
// backend's per-draw work on each (flatten, tile, sort, strips: the loop body
// of kvg__cpu_batch_draws, koivg.h:44615). It sends each strip, in pieces
// that fit a step, to the fine instance that owns the strip's tile row, then
// an end-of-draw marker to every fine instance. fine f merges the draws in
// order: draw d comes from queue q[owner[d]][f] (CARP_BLOCKED while that
// queue is empty), and blends into its rows of the float target as the CPU
// backend's fine does (kvg__cpu_fine_strips, koivg.h:45356). It then encodes
// its rows to RGBA8 as kvg_encode does (kvg__cpu_encode_rows, koivg.h:46571).
// BlackParrot loads the scene kvg-tool encoded, runs the graph in several
// configurations, checks every row against the reference's CRCs, and prints
// the image as a PNG in hex.
#include "carp.h"
#include "kvg_dev.h"
#include "kvg_scene.h"
#include "png.h"

// The scene: kvg-tool's NAME.scene.h, copied as kvg_scene_data.h into a
// directory on the include path (a fixed name: quotes don't survive -D
// through carpcc's make).
#include "kvg_scene_data.h"

#define MAX_D 4
#define MAX_F 4
#define END_OF_DRAW 0xffffffffu
#define FINE_RECORDS 16           // records a fine step blends at most
#define DRAWN(dr) (((dr)->flags & (KVGS_DRAW_PATH | KVGS_DRAW_SKIP)) == KVGS_DRAW_PATH)

_Static_assert(sizeof(kvg__frame_info) == KVGS_INFO_WORDS * 4, "kvg__frame_info differs from the scene's");
_Static_assert(sizeof(kvg__coverage_monoid) == 20, "kvg__coverage_monoid differs from the scene's");

// States hold only 32-bit words: BlackParrot (RV64) writes them, the tiles
// (RV32) and x86 read them.
typedef struct {
    carp_dptr scene, owner, scratch, stack;
    uint32_t temp_cap, alphas_cap, strips_cap;   // bytes, words, strips
    uint32_t stack_bytes;      // its DRAM stack, for the per-draw work (carp_deep_call)
    uint32_t k, F, bound;      // its index, fine instances, words per output a step
    uint32_t d;                // the draw it is on (global index)
    uint32_t phase;            // 0: find the next draw; 1: send its strips; 2: its markers
    uint32_t strip, col;       // send cursor: strip, dense columns of it sent
    uint32_t strips_n;         // the current draw's strips
    uint32_t marks;            // markers sent (a bit per fine instance)
    uint32_t lines_path;       // the path whose lines are in the scratch (~0: none)
    uint32_t lines_n, draw_mark;
    uint32_t overflow;         // kvg__cpu_overflow bits seen (a draw dropped)
    uint32_t temp_hwm, alphas_hwm, strips_hwm, draws, words;
} draw_t;

typedef struct {
    carp_dptr scene, owner, target, out;
    uint32_t f, F;
    uint32_t d;                // the next draw to merge
    uint32_t phase;            // 0: clear its rows; 1: merge; 2: encode
    uint32_t row;              // encode cursor (tile row)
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
    uint8_t *base = (uint8_t *)carp_ptr(s->scratch);
    memset(x, 0, sizeof *x);
    x->temp = base;
    x->temp_cap = s->temp_cap;
    x->alphas = (kvg_u32 *)(base + s->temp_cap);
    x->alphas_cap = s->alphas_cap;
    x->strips = (kvg__strip *)(base + s->temp_cap + 4u * s->alphas_cap);
    x->strips_cap = s->strips_cap;
    x->strips_n = s->strips_n;
}

// Separate frames, so the tile stack holds one of them at a time (4 KB DMEM)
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
static NOINLINE void draw_strips(draw_t *s, uint32_t *sc, kvg__cpu_scratch *x) {
    const kvgs_header *hd = (const kvgs_header *)sc;
    const kvgs_draw *dr = (const kvgs_draw *)(sc + hd->draws_off) + s->d;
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

// Sends the current draw's strips from the cursor on. A strip goes out in
// pieces of at most bound - 3 dense columns; only the last keeps the solid
// run (milestone3.md 4.3). Returns 0 when an output is out of room.
static int send_strips(draw_t *s, const kvg__cpu_scratch *x, carp_io *io) {
    for (; s->strip < s->strips_n; s->strip++, s->col = 0) {
        const kvg__strip p = x->strips[s->strip];
        const int q = (int)(((p.xy >> 16) / KVG__TILE_HEIGHT) % s->F);
        const uint32_t dense = kvg__strip_dense(p), most = s->bound - 3u;
        do {
            const uint32_t m = dense - s->col < most ? dense - s->col : most;
            if (carp_room(io, q) < (int)(3u + m)) return 0;
            const uint32_t solid = s->col + m == dense ? kvg__strip_solid(p) : 0u;
            carp_emit(io, q, (int)m);
            carp_emit(io, q, (int)(((p.xy & 0xffffu) + s->col) | (p.xy & 0xffff0000u)));
            carp_emit(io, q, (int)(m | (solid << 12) | (kvg__strip_rows(p) << 24)));
            for (uint32_t j = 0; j < m; j++) carp_emit(io, q, (int)x->alphas[p.alpha + s->col + j]);
            s->words += 3u + m;
            s->col += m;
        } while (s->col < dense);
    }
    return 1;
}

// draw_strips on the stage's DRAM stack: koivg's flattener and stroker need
// more than 2 KB of stack, more than the tile's DMEM has left
typedef struct { draw_t *s; uint32_t *sc; kvg__cpu_scratch *x; } deep_args;
static void draw_strips_deep(void *p) {
    deep_args *a = (deep_args *)p;
    draw_strips(a->s, a->sc, a->x);
}

__stage__ carp_status kvg_draw(draw_t *s, carp_io *io) {
    uint32_t *sc = (uint32_t *)carp_ptr(s->scene);
    const kvgs_header *hd = (const kvgs_header *)sc;
    const kvgs_draw *draws = (const kvgs_draw *)(sc + hd->draws_off);
    const uint32_t *owner = (const uint32_t *)carp_ptr(s->owner);
    kvg__cpu_scratch x;
    draw_scratch(s, &x);
    if (s->phase == 0u) {
        while (s->d < hd->draws_n && !(owner[s->d] == s->k && DRAWN(&draws[s->d]))) s->d++;
        if (s->d == hd->draws_n) return CARP_DONE;
        deep_args a = { s, sc, &x };
        carp_deep_call(draw_strips_deep, &a, s->stack, s->stack_bytes);
        s->strips_n = x.strips_n;
        s->strip = s->col = s->marks = 0;
        s->phase = 1;
    }
    if (s->phase == 1u) {
        if (!send_strips(s, &x, io)) return CARP_CONTINUE;
        s->phase = 2;
    }
    for (uint32_t f = 0; f < s->F; f++)
        if (!(s->marks & (1u << f)) && carp_room(io, (int)f) > 0) {
            carp_emit(io, (int)f, (int)END_OF_DRAW);
            s->marks |= 1u << f;
            s->words++;
        }
    if (s->marks == (1u << s->F) - 1u) {
        s->d++;
        s->draws++;
        s->phase = 0;
    }
    return CARP_CONTINUE;
}

// One strip piece blended into the target (kvg__cpu_fine_strips' solid,
// normal-mix path, koivg.h:45410-45447; the same operations per lane).
static void fine_blend(fine_t *s, carp_io *io, int in, const float *color, uint32_t m) {
    const kvgs_header *hd = (const kvgs_header *)carp_ptr(s->scene);
    float *target = (float *)carp_ptr(s->target);
    int w2[2];
    carp_pop(io, in, w2, 2);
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
                carp_pop(io, in, alphas, (int)have);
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
    const kvgs_header *hd = (const kvgs_header *)carp_ptr(s->scene);
    const float *target = (const float *)carp_ptr(s->target);
    uint32_t *out = (uint32_t *)carp_ptr(s->out);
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

__stage__ carp_status kvg_fine(fine_t *s, carp_io *io) {
    uint32_t *sc = (uint32_t *)carp_ptr(s->scene);
    const kvgs_header *hd = (const kvgs_header *)sc;
    const kvgs_draw *draws = (const kvgs_draw *)(sc + hd->draws_off);
    const uint32_t *owner = (const uint32_t *)carp_ptr(s->owner);
    const uint32_t rows = (hd->height + 3u) / 4u;
    int progress = 0;
    if (s->phase == 0u) {                  // its rows cleared (the target's clear color)
        float *target = (float *)carp_ptr(s->target);
        for (uint32_t tr = s->f; tr < rows; tr += s->F) {
            const uint32_t y1 = tr * 4u + 4u < hd->height ? tr * 4u + 4u : hd->height;
            for (size_t i = (size_t)tr * 4u * hd->width; i < (size_t)y1 * hd->width; i++)
                for (int k = 0; k < 4; k++) target[i * 4u + k] = hd->clear[k];
        }
        s->phase = 1;
        progress = 1;
    }
    if (s->phase == 1u) {
        for (int n = 0; n < FINE_RECORDS && s->d < hd->draws_n;) {
            const kvgs_draw *dr = &draws[s->d];
            if (!DRAWN(dr)) { s->d++; continue; }
            const int in = (int)owner[s->d];
            int hdr;
            if (!carp_pop(io, in, &hdr, 1)) break;
            progress = 1;
            n++;
            if ((uint32_t)hdr == END_OF_DRAW) { s->d++; s->popped[in]++; continue; }
            fine_blend(s, io, in, dr->color, (uint32_t)hdr);
            s->popped[in] += 3u + (uint32_t)hdr;
        }
        if (s->d < hd->draws_n) {
            if (io->final) { s->error = 1; return CARP_DONE; }   // a draw stage stopped early
            return progress ? CARP_CONTINUE : CARP_BLOCKED;
        }
        s->phase = 2;
        s->row = s->f;
    }
    if (s->row < rows) {                   // a tile row a step
        fine_encode(s, s->row);
        s->row += s->F;
    }
    if (s->row < rows) { io->pending = 1; return CARP_CONTINUE; }
    return CARP_DONE;
}

/* ------------------------------------------------------------ BlackParrot */

#ifndef KVG_PNG
#define KVG_PNG 1                  // print the first run's image (as PNG hex)
#endif
#define MAX_W 1024
#define TEMP_BYTES (2u << 20)       // a draw instance's scratch: temp, alphas, strips
#define ALPHA_WORDS (128u << 10)
#define STRIPS_N (32u << 10)
#define STACK_BYTES (16u << 10)    // a draw instance's DRAM stack
#define STREAM_CAP 256              // a queue's words, streaming
#ifndef KVG_SPREAD
#define KVG_SPREAD 0                // 1: draws in cell 0, fine f in cell 1 + f mod (cells - 1) (milestone4.md 4.4)
#endif
#define MAX_CELLS 4

typedef struct { int D, F, workers, bulk; } config;
// KVG_CONFIGS 0: the check set; 1: the P4 sweep (workers, then D x F at 4
// workers). A bulk run sizes its queues from the last streaming run with
// the same D and F, so each bulk config follows one.
#ifndef KVG_CONFIGS
#define KVG_CONFIGS 0
#endif
static const config configs[] = {
#if KVG_CONFIGS == 0
    { 1, 1, 1, 0 }, { 2, 2, 4, 0 }, { 2, 2, 4, 1 }, { 1, 3, 4, 0 }, { 3, 1, 4, 0 },
#elif KVG_CONFIGS == 2
    { 2, 3, 8, 0 },                 // the multi-cell check (KVG_SPREAD): 8 workers per cell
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
static carp_dptr d_scene[MAX_CELLS], d_owner[MAX_CELLS], d_target[MAX_CELLS], d_out[MAX_CELLS];
static carp_dptr d_scratch[MAX_D], d_stack[MAX_D];
static int n_cells = 1, cur_F = 1;

static int fine_cell(int f) { return n_cells > 1 ? 1 + f % (n_cells - 1) : 0; }
static uint32_t popped[MAX_D][MAX_F];          // words per queue, from the last streaming run
static uint8_t row_buf[4 * MAX_W];

static const uint8_t *read_row(void *unused, uint32_t y) {
    (void)unused;
    const int f = (int)((y / KVG__TILE_HEIGHT) % (uint32_t)cur_F);   // the fine instance that wrote row y
    carp_read(row_buf, d_out[fine_cell(f)] + y * hd->width * 4u, hd->width * 4u);
    return row_buf;
}

static void put_hex(void *unused, const uint8_t *p, uint32_t n) {
    static char line[2 * 32 + 2];
    static uint32_t at;
    (void)unused;
    for (uint32_t i = 0; i < n; i++) {
        line[at++] = "0123456789abcdef"[p[i] >> 4];
        line[at++] = "0123456789abcdef"[p[i] & 15];
        if (at == 64) { line[at++] = '\n'; line[at] = 0; carp_print(line); at = 0; }
    }
    if (!p) { line[at++] = '\n'; line[at] = 0; if (at > 1) carp_print(line); at = 0; }
}

static uint32_t bad_rows(void) {
    const uint32_t *crc = (const uint32_t *)hd + hd->row_crc_off;
    uint32_t bad = 0;
    for (uint32_t y = 0; y < hd->height; y++)
        if (kvgs_crc32(0, read_row(0, y), hd->width * 4u) != crc[y]) bad++;
    return bad;
}

static int run(const config *c, int print_png) {
    const int D = c->D, F = c->F, bound = 128 / F;
    uint32_t owner[4096];
    for (uint32_t d = 0; d < hd->draws_n; d++) {
        const kvgs_draw *dr = (const kvgs_draw *)((const uint32_t *)hd + hd->draws_off) + d;
        owner[d] = dr->path % (uint32_t)D;
    }
    for (int c = 0; c < n_cells; c++) carp_write(d_owner[c], owner, hd->draws_n * 4u);
    cur_F = F;

    carp_graph *g = carp_graph_new();
    carp_queue *q[MAX_D][MAX_F];
    for (int k = 0; k < D; k++)
        for (int f = 0; f < F; f++)
            q[k][f] = carp_queue_new(g, c->bulk ? (int)popped[k][f] + bound : STREAM_CAP);
    carp_stage *ds[MAX_D], *fs[MAX_F];
    for (int k = 0; k < D; k++) {
        draw_t st = { .scene = d_scene[0], .owner = d_owner[0], .scratch = d_scratch[k],
                      .stack = d_stack[k], .stack_bytes = STACK_BYTES,
                      .temp_cap = TEMP_BYTES, .alphas_cap = ALPHA_WORDS, .strips_cap = STRIPS_N,
                      .k = (uint32_t)k, .F = (uint32_t)F, .bound = (uint32_t)bound, .lines_path = ~0u };
        ds[k] = carp_stage_new(g, kvg_draw, &st, sizeof st);
        for (int f = 0; f < F; f++) carp_output(ds[k], q[k][f], bound);
    }
    for (int f = 0; f < F; f++) {
        const int c = fine_cell(f);
        fine_t st = { .scene = d_scene[c], .owner = d_owner[c], .target = d_target[c], .out = d_out[c],
                      .f = (uint32_t)f, .F = (uint32_t)F };
        fs[f] = carp_stage_new(g, kvg_fine, &st, sizeof st);
        carp_place(fs[f], c);
        for (int k = 0; k < D; k++) carp_input(fs[f], q[k][f]);
    }
    carp_run_stats rs = carp_run(g, (carp_run_opts){ .workers = c->workers, .bulk = c->bulk });

    uint32_t errors = rs.error ? 1000u : 0u, temp = 0, alphas = 0, strips = 0, words = 0, hwm = 0, qsum = 0;
    for (int k = 0; k < D; k++) {
        draw_t st;
        carp_state_read(ds[k], &st, sizeof st);
        if (st.overflow) { errors += 100; carp_print("draw: scratch overflow\n"); }
        if (st.temp_hwm > temp) temp = st.temp_hwm;
        if (st.alphas_hwm > alphas) alphas = st.alphas_hwm;
        if (st.strips_hwm > strips) strips = st.strips_hwm;
        words += st.words;
        for (int f = 0; f < F; f++) {
            const uint32_t h = carp_queue_hwm(q[k][f]);
            if (h > hwm) hwm = h;
            qsum += h;
        }
    }
    for (int f = 0; f < F; f++) {
        fine_t st;
        carp_state_read(fs[f], &st, sizeof st);
        if (st.error) errors += 10;
        if (!c->bulk) for (int k = 0; k < D; k++) popped[k][f] = st.popped[k];
    }
    const uint32_t bad = bad_rows();
    errors += bad;
    carp_print(c->bulk ? "bulk   " : "stream "); carp_print("D="); carp_print_u((uint64_t)D);
    carp_print(" F="); carp_print_u((uint64_t)F); carp_print(" w="); carp_print_u((uint64_t)c->workers);
    carp_print(" cycles="); carp_print_u(rs.cycles); carp_print(" steps="); carp_print_u(rs.steps);
    carp_print(" words="); carp_print_u(words); carp_print(" qhwm="); carp_print_u(hwm); carp_print(" qsum="); carp_print_u(qsum);
    carp_print(" temp="); carp_print_u(temp); carp_print(" alphas="); carp_print_u(alphas);
    carp_print(" strips="); carp_print_u(strips); carp_print(" bad_rows="); carp_print_u(bad);
    carp_print(" errors="); carp_print_u(errors); carp_print("\n");
    if (print_png && bad == 0) {
        carp_print("PNG-BEGIN\n");
        png_write_rows(read_row, 0, hd->width, hd->height, put_hex, 0);
        put_hex(0, 0, 0);
        carp_print("PNG-END\n");
    }
    return errors != 0;
}

int main(void) {
    hd = (const kvgs_header *)kvg_scene_blob;
    if (hd->magic != KVGS_MAGIC || hd->width > MAX_W || hd->draws_n > 4096) {
        carp_print("kvg: bad scene\n");
        carp_exit(1);
    }
    if (KVG_SPREAD) n_cells = carp_cells() < MAX_CELLS ? carp_cells() : MAX_CELLS;
    for (int c = 0; c < n_cells; c++) {
        d_scene[c] = carp_alloc_in(c, kvg_scene_words * 4u);
        carp_write(d_scene[c], kvg_scene_blob, kvg_scene_words * 4u);
        d_owner[c] = carp_alloc_in(c, hd->draws_n * 4u);
        d_target[c] = carp_alloc_in(c, hd->width * hd->height * 16u);
        d_out[c] = carp_alloc_in(c, hd->width * hd->height * 4u);
    }
    for (int k = 0; k < MAX_D; k++) {
        d_scratch[k] = carp_alloc(TEMP_BYTES + 4u * ALPHA_WORDS + STRIPS_N * (uint32_t)sizeof(kvg__strip));
        d_stack[k] = carp_alloc(STACK_BYTES);
        static const uint32_t zero[CARP_DEEP_CTX_BYTES / 4];
        carp_write(d_stack[k], zero, sizeof zero);      // not suspended (carp_deep_call)
    }
    carp_print("kvg: "); carp_print_u(hd->width); carp_print("x"); carp_print_u(hd->height);
    carp_print(" draws="); carp_print_u(hd->draws_n); carp_print(" strips="); carp_print_u(hd->strips_n);
    carp_print(" alphas="); carp_print_u(hd->alphas_n);
    carp_print(" cells="); carp_print_u((uint64_t)n_cells); carp_print("\n");
    int bad = 0;
    for (unsigned i = 0; i < sizeof configs / sizeof configs[0]; i++) bad += run(&configs[i], KVG_PNG && i == 0);
    carp_print(bad ? "kvg: FAIL\n" : "kvg: PASS\n");
    carp_exit(bad);
}
