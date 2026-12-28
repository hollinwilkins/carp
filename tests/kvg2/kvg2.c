// koivg's draw step split into a pipeline (docs/planning/milestone5.md,
// docs/research/r14-draw-stage-split.md): the stages run on the tiles,
// main() on BlackParrot. Built by carpcc like tests/kvg:
//
//   carp/driver/carpcc tests/kvg2/kvg2.c -I$PWD/third_party/koivg -I$PWD/tests/kvg \
//       -I$PWD/build/kvg/sweep/shapes-16-256 [-DKVG_PNG=0] [-DKVG_CONFIGS=1] [-DKVG2_L=32] [--x86]
//
//   geom[0..G-1] --q[g][b]--> band[0..F-1]
//
// geom g owns every path with path mod G = g. For each group of draws that
// share one flatten (a draw and the following draws of the same path that
// reuse its lines, as M3's draw stage reuses them), it runs koivg's
// kvg__cpu_flatten_path unchanged on its DRAM stack. Lines go to a window of
// L lines (kvg_dev_line_put, through extract.py's hook on kvg__line_put);
// when the window is full the flattener calls carp_yield(), and the step
// tile-walks the window's lines (kvg__tile_walk, inside each draw's clip as
// kvg__cpu_draw_path does) and sends each tile, with its line, to the band
// that owns the tile's row (rows r with r mod F = b). The next step resumes
// the flattener where it stopped, on whichever tile runs it. After the
// group: an end-of-group marker to every band.
//
// band b merges groups in draw order (the group of draw d comes from
// q[owner[d]][b]), collects the group's tiles in its scratch, then for each
// draw of the group sorts its tiles as kvg__cpu_draw_path does (rows, then
// column and line), builds its strips with kvg__cpu_draw_strips, and blends
// them into its rows of the float target as M3's fine stage does. It then
// encodes its rows to RGBA8.
//
// Records on q[g][b] (u32 words; floats as bits):
//   tile:  coverage index (the draw's index in its batch), xy, line (index
//          within the group's flatten << 1 | winding, kvg__tile_line),
//          p0.x p0.y p1.x p1.y
//   end of group: 0xffffffff, the first draw after the group
//
// KVG2_ORDER=1 (docs/research/r15-ordered-queues.md): geoms take draw groups
// from a ticket counter instead of path mod G, write each band's records
// into chunks of that band's pool (carp_order.h), and send descriptors to
// order[b], which joins the tickets back into draw order and streams the
// records, with the same end-of-group markers, to band b:
//
//   counter -> geom[G] --chunks--> order[b] --records, in order--> band[b]
//
// KVG2_CURVES=K (with KVG2_ORDER): a ticket is a block of K path tags of a
// draw group, not the whole group, so one long path is flattened by several
// geoms at once. A block's lines are numbered from 0. order[b] adds a running
// line count (a scan of the blocks' line counts, which each block's close
// descriptor carries) to each record's line as it releases the blocks in
// order, and sends the end-of-group marker after a group's last block.
#define KVG_DEV_LINE_PUT 1
#include "carp.h"
#include "carp_order.h"
#include "kvg_dev.h"
#include "kvg_scene.h"
#include "png.h"
#include "kvg_scene_data.h"

#define MAX_G 4
#define MAX_F 4
#define END_OF_GROUP 0xffffffffu
#define REC 7                      // words per tile record
#define BAND_RECORDS 32            // records a band step pops at most
#define DRAWN(dr) (((dr)->flags & (KVGS_DRAW_PATH | KVGS_DRAW_SKIP)) == KVGS_DRAW_PATH)
#ifndef KVG2_L
#define KVG2_L 32                  // the line window (R14-Q1)
#endif
#ifndef KVG2_ORDER
#define KVG2_ORDER 0               // 1: tickets and joins (R15) instead of path mod G and G x F queues
#endif
#ifndef KVG2_CURVES
#define KVG2_CURVES 0              // with KVG2_ORDER: > 0 splits a path into blocks of this many tags, one ticket each (R15 step 4)
#endif
#if KVG2_CURVES && !KVG2_ORDER
#error "KVG2_CURVES needs KVG2_ORDER=1"
#endif
#define ORD_W 32                   // join window: tickets in flight
#define ORD_CW (36 * REC)          // chunk words: whole records
#define ORD_POOL 64                // chunks per band
#define ORD_KEEP 4                 // chunks only the head group's geom may take
#ifndef KVG2_SKIP
#define KVG2_SKIP 0                // measurement only (the image is then wrong): 1 no encode, 2 no blend, 3 neither
#endif

_Static_assert(sizeof(kvg__frame_info) == KVGS_INFO_WORDS * 4, "kvg__frame_info differs from the scene's");
_Static_assert(sizeof(kvg__coverage_monoid) == 20, "kvg__coverage_monoid differs from the scene's");
_Static_assert(sizeof(kvg__tile) == 12 && sizeof(kvg__line) == 24, "koivg's tile or line changed");

// States hold only 32-bit words: BlackParrot (RV64) writes them, the tiles
// (RV32) and x86 read them.
typedef struct {
    carp_dptr scene, owner, scratch, stack;
    uint32_t stack_bytes;
    uint32_t seg_bytes;        // scratch: the flattener's segments, then the window, then the tiles
    uint32_t L, tiles_cap;     // window lines; tiles one window makes at most
    uint32_t g, F;
    uint32_t d, e;             // the group: draws d..e-1 (global indices)
    uint32_t phase;            // 0: find the next group; 1: flatten (start or resume); 2: send the window's tiles; 3: markers
    uint32_t suspended;        // the last carp_deep_call yielded: more lines to come
    uint32_t tn, tc;           // tiles in the buffer, sent so far
    uint32_t marks;            // markers sent (a bit per band)
    uint32_t error, overflow;
    uint32_t groups, yields, lines, tiles, words, tiles_hwm;
    // KVG2_ORDER
    carp_dptr counter, group_start, pool[MAX_F], join[MAX_F];
    uint32_t n_groups, ticket, has_ticket, starved;
    uint32_t ta, tb;           // KVG2_CURVES: the ticket's tags (0, 0: the whole path)
    int32_t chunk[MAX_F];
    uint32_t fill[MAX_F];
} geom_t;

typedef struct {
    carp_dptr scene, owner, target, out, scratch, stack;
    uint32_t stack_bytes;
    uint32_t rec_words, temp_cap, alphas_cap, strips_cap;   // scratch: records, then kvg__cpu_scratch's
    uint32_t f, F;
    uint32_t d, e;             // the next draw to merge; the end of its group
    uint32_t phase;            // 0: clear its rows; 1: merge; 2: encode
    uint32_t row;              // encode cursor (tile row)
    uint32_t rec_n;            // words of the current group's records
    uint32_t error, overflow;
    uint32_t groups, rec_hwm, temp_hwm, alphas_hwm, strips_hwm;
    uint32_t popped[MAX_G];    // words popped per input (sizes bulk queues)
} band_t;

typedef struct {
    uint32_t base, n, cap;     // the window holds lines base..base+n-1 of the flatten
    uint32_t error;            // a line out of order
    kvg__line lines[];
} window;

static inline uint32_t align16(uint32_t n) { return (n + 15u) & ~15u; }
static inline uint32_t fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static inline float bitsf(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

// A batch's kvg__cpu_batch, its arrays pointing into the scene (tests/kvg)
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

static kvg__bbox draw_clip(const kvg__cpu_batch *b, uint32_t local) {
    return kvg__bbox_intersect(kvg__target_bbox(b->info, kvg__draw_tag_target_kind(b->draw_tags[local])), b->trims[local]);
}

/* ------------------------------------------------------------ geom */

// The window the flattener's lines go to. A tile global: geom sets it before
// every carp_deep_call, on whichever tile runs the step.
__device__ static window *geom_win;

static void kvg_dev_line_put(unsigned line_i, koi_f32_2 p0, koi_f32_2 p1, unsigned coverage_index) {
    window *w = geom_win;
    if (w->n == w->cap) {
        carp_yield();          // the step sends the window and empties it
        w = geom_win;
    }
    if (line_i != w->base + w->n) w->error = 1;
    w->lines[w->n++] = (kvg__line){ .p0 = p0, .p1 = p1, .coverage_index = coverage_index };
}

typedef struct { uint32_t *sc; kvg__segment *segs; uint32_t seg_cap, d, ta, tb; } flat_args;

// KVG2_CURVES: kvg__cpu_flatten_path (koivg.h:44505) for tags [ta, tb) of
// the path only, with the same lines, bit for bit, numbered from 0. The
// stroke's ends are made for the whole path (joins read the next tag's and a
// closed subpath its first's). Tags tag_first..ta-1 are replayed without
// lines: the same operations carry the offset, the subpath and the fill's
// last end to ta as the whole-path loop would.
static kvg_u32 flatten_range(
    const kvg__cpu_batch * const b, const kvg__coverage_monoid * const cm, const kvg__path_monoid * const pm,
    const kvg__path_entry entry, const kvg_u32 tag_first, const kvg_u32 tag_end, const kvg_u32 ta, const kvg_u32 tb,
    kvg__segment * const segments, kvg_bool * const failed)
{
    const kvg_u32 * const words = b->tag_words;
    const kvg_point * const points = b->points;
    const kvg_bool fill = entry.fill != KVG__NOT_FOUND;
    const kvg_bool stroke = entry.stroke != KVG__NOT_FOUND;
    const kvg_transform fill_transform = kvg__path_transform(entry, b->transforms);
    const unsigned projections_n = b->projections != KVG_NULL ? b->transforms_n : 0u;
    const kvg__projection fill_projection = kvg__transform_projection(b->projections, projections_n, entry.transform_index);
    kvg__projection stroke_projection = fill_projection;
    kvg_transform stroke_transform = kvg__transform_identity();
    kvg__style style = {0};
    const unsigned capacity = 0x7fffffffu;
    kvg__line * const lines = KVG_NULL;
    if (stroke)
    {
        const kvg__coverage_monoid scm = kvg__entry_monoid(b->coverage_words, cm, entry.stroke);
        stroke_projection = kvg__transform_projection(b->projections, projections_n, scm.transform_index);
        stroke_transform = kvg__entry_transform(scm, b->transforms);
        style = b->styles[b->stroke_base + scm.stroke_style_index - 1u];
    }
    const kvg_u32 first_offset = kvg__path_tag_prefix_tag_monoid(words, pm, tag_first).segment_offset;
    kvg__segment * const mapped = segments + b->tags_n;
    if (stroke)
    {
        kvg__line_sink sink = kvg__line_sink_make(0u, entry.stroke);
        kvg__line_sink_project(&sink, stroke_projection);
        const float half = 0.5f * style.line_width;
        kvg_u32 offset = first_offset;
        for (kvg_u32 t = tag_first; t < tag_end; t++)
        {
            const kvg_u32 tag = kvg__tag_byte(words, t);
            const kvg_u32 seg = tag & kvg__path_tag_segment_mask;
            if (seg == 0u) continue;
            const koi_f32_2 p0 = kvg__point_load(points, offset);
            const koi_f32_2 n = kvg__stroke_normal(kvg__tangent_or_x(kvg__segment_start_tangent(points, offset, seg)), half);
            segments[t].stroke_front = kvg__transform_apply(stroke_transform, koi_f32_2_add(p0, n));
            segments[t].stroke_back = kvg__transform_apply(stroke_transform, koi_f32_2_sub(p0, n));
            if (sink.w_min > 0.0f)
            {
                mapped[t].stroke_front = kvg__map(&sink, segments[t].stroke_front).m;
                mapped[t].stroke_back = kvg__map(&sink, segments[t].stroke_back).m;
            }
            offset += seg + ((tag & kvg__path_tag_subpath_end) != 0u ? 1u : 0u);
        }
    }

    kvg__bump bump = {0};
    kvg__subpath subpath = {0};
    kvg__line_sink fill_sink = kvg__line_sink_make(capacity, entry.fill);
    kvg__line_sink_project(&fill_sink, fill_projection);
    kvg__mapped subpath_start = kvg__mapped_make(koi_f32_2_make(0.0f, 0.0f), koi_f32_2_make(0.0f, 0.0f));
    kvg__mapped last_end = subpath_start;
    kvg_u32 offset = first_offset;
    const kvg_u32 end = tb < tag_end ? tb : tag_end;
    for (kvg_u32 t = tag_first; t < end && bump.failed == 0u; t++)
    {
        const kvg_u32 tag = kvg__tag_byte(words, t);
        const kvg_u32 seg = tag & kvg__path_tag_segment_mask;
        if (seg == 0u) continue;
        const int emit = t >= ta;
        subpath.is_start = (tag & kvg__path_tag_subpath_start) != 0u;
        subpath.is_end = (tag & kvg__path_tag_subpath_end) != 0u;
        if (subpath.is_start)
        {
            subpath.start_tag = t;
            subpath.start_offset = offset;
            subpath.is_closed = (tag & kvg__path_tag_subpath_closed) != 0u;
            if (fill) subpath_start = kvg__map(&fill_sink, kvg__transform_apply(fill_transform, kvg__point_load(points, offset)));
        }
        const kvg__cubic cubic = kvg__segment_cubic(points, offset, seg);
        if (fill)
        {
            kvg__line_sink sink = fill_sink;
            const kvg__mapped start = subpath.is_start ? subpath_start : last_end;
            const kvg__mapped e = subpath.is_end && subpath.is_closed ? subpath_start : kvg__map(&sink, kvg__transform_apply(fill_transform, cubic.p3));
            last_end = e;
            if (emit)
            {
                if (seg == kvg__path_tag_line_to)
                {
                    kvg__line_write(lines, (unsigned *)&bump, &sink, kvg__lines_alloc((unsigned *)&bump, &sink, 1u), start, e);
                }
                else
                {
                    kvg__flatten_euler(lines, (unsigned *)&bump, &sink, cubic, fill_transform, 0.0f, start, e);
                }
                if (subpath.is_end && !subpath.is_closed && !kvg__f2_equal(cubic.p3, kvg__point_load(points, subpath.start_offset)))
                {
                    kvg__line_write(lines, (unsigned *)&bump, &sink, kvg__lines_alloc((unsigned *)&bump, &sink, 1u), e, subpath_start);
                }
            }
        }
        if (stroke && emit)
        {
            kvg__line_sink sink = kvg__line_sink_make(capacity, entry.stroke);
            kvg__line_sink_project(&sink, stroke_projection);
            kvg__stroke_segment(
                lines, (unsigned *)&bump, &sink, words, points, segments, mapped, t, seg, offset, subpath, cubic, style, stroke_transform
            );
        }
        offset += seg + (subpath.is_end ? 1u : 0u);
    }
    *failed = bump.failed != 0u;
    return bump.lines;
}


// The group's path flattened (kvg__cpu_flatten_path, as tests/kvg's
// draw_strips calls it). Runs on geom's DRAM stack and may yield; the
// arguments are copied first, because the step's frame is gone after a yield.
static void geom_flatten(void *p) {
    const flat_args a = *(const flat_args *)p;
    const kvgs_header *hd = (const kvgs_header *)a.sc;
    const kvgs_draw *dr = (const kvgs_draw *)(a.sc + hd->draws_off) + a.d;
    const kvgs_batch *kb = (const kvgs_batch *)(a.sc + hd->batches_off) + dr->batch;
    kvg__cpu_batch b;
    scene_batch(a.sc, dr->batch, &b);
    const kvg__coverage_monoid *cm = (const kvg__coverage_monoid *)(a.sc + kb->coverage_monoids);
    const kvg__path_monoid *pm = (const kvg__path_monoid *)(a.sc + kb->path_monoids);
    const kvg__path_entry *entries = (const kvg__path_entry *)(a.sc + kb->entries);
    const uint32_t *path_first = a.sc + kb->path_first;
    if (2u * b.tags_n > a.seg_cap) { geom_win->error |= 2u; return; }
    const uint32_t path = kvg__coverage_tag_prefix_tag_monoid_inclusive(b.coverage_words, cm, dr->local).path_index - 1u;
    kvg_bool failed = kvg_false;
    if (KVG2_CURVES)
        flatten_range(&b, cm, pm, entries[path], path_first[path], path_first[path + 1u], a.ta, a.tb, a.segs, &failed);
    else
        kvg__cpu_flatten_path(&b, cm, pm, entries[path], path_first[path], path_first[path + 1u],
                              a.segs, KVG_NULL, 0x7fffffffu, &failed);
    if (failed) geom_win->error |= 4u;
}

// The window's lines tile-walked into the tile buffer: each line inside its
// draw's clip, the drawn draws of the group only (kvg__cpu_draw_path)
static uint32_t geom_walk(geom_t *s, uint32_t *sc, const window *w, kvg__tile *tiles) {
    const kvgs_header *hd = (const kvgs_header *)sc;
    const kvgs_draw *draws = (const kvgs_draw *)(sc + hd->draws_off);
    const kvgs_draw *d0 = &draws[s->d];
    kvg__cpu_batch b;
    scene_batch(sc, d0->batch, &b);
    uint32_t n = 0, cov = ~0u;
    int drawn = 0;
    kvg__tile_bounds tb = { 0, 0, 0, 0 };
    for (uint32_t j = 0; j < w->n; j++) {
        const kvg__line line = w->lines[j];
        if (line.coverage_index != cov) {
            cov = line.coverage_index;
            const uint32_t gd = s->d + (cov - d0->local);
            drawn = cov >= d0->local && gd < s->e && DRAWN(&draws[gd]);
            if (drawn) tb = kvg__tile_bounds_from_clip(draw_clip(&b, cov));
        }
        if (!drawn) continue;
        n += kvg__tile_walk(line, w->base + j, tb, tiles, n, s->tiles_cap, kvg_true);
    }
    if (n > s->tiles_cap) { s->overflow |= 1u; n = s->tiles_cap; }
    if (n > s->tiles_hwm) s->tiles_hwm = n;
    s->lines += w->n;
    s->tiles += n;
    return n;
}

// Sends the buffer's tiles from the cursor on, each to its row's band.
// Returns 0 when an output is out of room (in order: a band's records stay
// in line order).
static int geom_send(geom_t *s, carp_io *io, const window *w, const kvg__tile *tiles) {
    for (; s->tc < s->tn; s->tc++) {
        const kvg__tile t = tiles[s->tc];
        const int q = (int)(kvg__tile_y(t.xy) % s->F);
        if (carp_room(io, q) < REC) return 0;
        const kvg__line ln = w->lines[kvg__tile_line_index(t.line) - w->base];
        carp_emit(io, q, (int)t.coverage_index);
        carp_emit(io, q, (int)t.xy);
        carp_emit(io, q, (int)t.line);
        carp_emit(io, q, (int)fbits(ln.p0.x));
        carp_emit(io, q, (int)fbits(ln.p0.y));
        carp_emit(io, q, (int)fbits(ln.p1.x));
        carp_emit(io, q, (int)fbits(ln.p1.y));
        s->words += REC;
    }
    return 1;
}

// KVG2_ORDER: band f's chunk sent to order[f] (descriptor {ticket, chunk}).
static int geom_flush(geom_t *s, carp_io *io, uint32_t f) {
    if (carp_room(io, (int)f) < 2) return 0;
    carp_pool *p = (carp_pool *)carp_ptr(s->pool[f]);
    carp_chunk(p, s->chunk[f])[0] = s->fill[f];
    carp_emit(io, (int)f, (int)s->ticket);
    carp_emit(io, (int)f, s->chunk[f]);
    s->chunk[f] = -1;
    return 1;
}

// KVG2_ORDER: geom_send's records into each band's chunks. Returns 0 when it
// must stop (no chunk free, or no room for a descriptor); *any: it placed some.
static int geom_send_ordered(geom_t *s, carp_io *io, const window *w, const kvg__tile *tiles, int *any) {
    for (; s->tc < s->tn; s->tc++) {
        const kvg__tile t = tiles[s->tc];
        const uint32_t f = kvg__tile_y(t.xy) % s->F;
        carp_pool *p = (carp_pool *)carp_ptr(s->pool[f]);
        if (s->chunk[f] >= 0 && s->fill[f] + REC > ORD_CW && !geom_flush(s, io, f)) return 0;
        if (s->chunk[f] < 0) {
            const carp_join_head *j = (const carp_join_head *)carp_ptr(s->join[f]);
            const int32_t c = carp_pool_take(p, carp_join_h(j) == s->ticket ? 0u : ORD_KEEP);
            if (c < 0) { s->starved++; return 0; }
            s->chunk[f] = c;
            s->fill[f] = 0;
        }
        const kvg__line ln = w->lines[kvg__tile_line_index(t.line) - w->base];
        uint32_t *q = carp_chunk(p, s->chunk[f]) + CARP_CHUNK_HEAD + s->fill[f];
        q[0] = t.coverage_index; q[1] = t.xy; q[2] = t.line;
        q[3] = fbits(ln.p0.x); q[4] = fbits(ln.p0.y); q[5] = fbits(ln.p1.x); q[6] = fbits(ln.p1.y);
        s->fill[f] += REC;
        s->words += REC;
        *any = 1;
    }
    return 1;
}

__stage__ carp_status kvg_geom(geom_t *s, carp_io *io) {
    uint32_t *sc = (uint32_t *)carp_ptr(s->scene);
    const kvgs_header *hd = (const kvgs_header *)sc;
    const kvgs_draw *draws = (const kvgs_draw *)(sc + hd->draws_off);
    const uint32_t *owner = (const uint32_t *)carp_ptr(s->owner);
    uint8_t *base = (uint8_t *)carp_ptr(s->scratch);
    window *w = (window *)(base + s->seg_bytes);
    kvg__tile *tiles = (kvg__tile *)((uint8_t *)w + align16((uint32_t)sizeof(window) + s->L * (uint32_t)sizeof(kvg__line)));
    if (s->phase == 0u && KVG2_ORDER) {        // the next draw group by ticket, once every join admits it
        if (!s->has_ticket) {
            s->ticket = carp_ticket_take(s->counter);
            if (s->ticket >= s->n_groups) return CARP_DONE;
            s->has_ticket = 1;
        }
        for (uint32_t f = 0; f < s->F; f++)
            if (!carp_join_admits((const carp_join_head *)carp_ptr(s->join[f]), s->ticket)) return CARP_BLOCKED;
        if (KVG2_CURVES) {                     // units: {first draw, ta, tb, e or 0}
            const uint32_t *u = (const uint32_t *)carp_ptr(s->group_start) + 4u * s->ticket;
            s->d = u[0]; s->ta = u[1]; s->tb = u[2];
        } else {
            s->d = ((const uint32_t *)carp_ptr(s->group_start))[s->ticket];
        }
    }
    if (s->phase == 0u) {
        if (!KVG2_ORDER) {
            while (s->d < hd->draws_n && !(owner[s->d] == s->g && DRAWN(&draws[s->d]))) s->d++;
            if (s->d == hd->draws_n) return CARP_DONE;
        }
        // the group: the draws after d that reuse d's lines (tests/kvg's
        // draw_strips flattens again unless the previous-tag is set and the
        // path is the same)
        const kvgs_draw *d0 = &draws[s->d];
        const kvgs_batch *kb = (const kvgs_batch *)(sc + hd->batches_off) + d0->batch;
        const uint32_t *cw = sc + kb->coverage_words;
        s->e = s->d + 1u;
        while (s->e < hd->draws_n && draws[s->e].batch == d0->batch && draws[s->e].path == d0->path &&
               (kvg__tag_byte(cw, draws[s->e].local) & kvg__coverage_tag_previous) != 0u)
            s->e++;
        w->base = w->n = w->error = 0;
        w->cap = s->L;
        s->phase = 1;
    }
    int flattened = 0;
    if (s->phase == 1u) {
        flattened = 1;
        // the flattener runs until the window is full (it yields) or it
        // ends; a finished carp_deep_call leaves the stack not suspended, so
        // the next group's call starts geom_flatten afresh
        geom_win = w;
        flat_args a = { sc, (kvg__segment *)base, s->seg_bytes / (uint32_t)sizeof(kvg__segment), s->d, s->ta, s->tb };
        s->suspended = (uint32_t)carp_deep_call(geom_flatten, &a, s->stack, s->stack_bytes);
        if (s->suspended) s->yields++;
        if (w->error) s->error |= w->error;
        s->tn = geom_walk(s, sc, w, tiles);
        s->tc = 0;
        s->phase = 2;
    }
    if (s->phase == 2u) {
        if (KVG2_ORDER) {
            int any = 0;
            if (!geom_send_ordered(s, io, w, tiles, &any)) return any || flattened ? CARP_CONTINUE : CARP_BLOCKED;
        } else if (!geom_send(s, io, w, tiles)) return CARP_CONTINUE;
        w->base += w->n;
        w->n = 0;
        if (s->suspended) { s->phase = 1; return CARP_CONTINUE; }
        s->marks = 0;
        s->phase = 3;
    }
    for (uint32_t f = 0; f < s->F; f++) {
        if (s->marks & (1u << f)) continue;
        if (KVG2_ORDER) {                      // the last chunk, then the close: {ticket, CLOSE | e}
            if (s->chunk[f] >= 0 && !geom_flush(s, io, f)) continue;
            if (carp_room(io, (int)f) < 2) continue;
            carp_emit(io, (int)f, (int)s->ticket);
            // (KVG2_CURVES: the block's line count; order looks up the group's end)
            carp_emit(io, (int)f, (int)(CARP_CJOIN_CLOSE | (KVG2_CURVES ? w->base : s->e)));
        } else {
            if (carp_room(io, (int)f) < 2) continue;
            carp_emit(io, (int)f, (int)END_OF_GROUP);
            carp_emit(io, (int)f, (int)s->e);
        }
        s->marks |= 1u << f;
        s->words += 2;
    }
    if (s->marks == (1u << s->F) - 1u) {
        s->d = s->e;
        s->groups++;
        s->phase = 0;
        s->has_ticket = 0;
    }
    return CARP_CONTINUE;
}

/* ------------------------------------------------------------ order (KVG2_ORDER) */

typedef struct {
    carp_dptr pool, join, units;   // units: KVG2_CURVES's table (geom's group_start)
    uint32_t n_groups, started, released, error, ahead;
    uint32_t base;                 // KVG2_CURVES: lines of the group's blocks released so far
} order_t;

// Band b's join (carp_cjoin): descriptors from every geom in any order in,
// band b's records out in draw-group order, whole records only, each
// group's end-of-group marker after its last record.
__stage__ carp_status kvg_order(order_t *s, carp_io *io) {
    carp_pool *p = (carp_pool *)carp_ptr(s->pool);
    carp_cjoin *j = (carp_cjoin *)carp_ptr(s->join);
    if (!s->started) { carp_cjoin_init(j, ORD_W); s->started = 1; }
    int progress = 0, stuck = 0, t[2];
    while (carp_pop(io, 0, t, 2) == 2) {
        if ((uint32_t)t[0] != carp_join_h(&j->hd)) s->ahead++;
        carp_cjoin_insert(j, p, (uint32_t)t[0], (uint32_t)t[1]);
        progress = 1;
    }
    for (;;) {
        uint32_t n, e;
        const uint32_t *w = carp_cjoin_peek(j, p, &n);
        if (n) {
            uint32_t k = (uint32_t)carp_room(io, 0) / REC * REC;
            if (k == 0) { io->pending = 1; break; }
            if (k > n) k = n;
            // chunks hold whole records, so w starts at one; KVG2_CURVES: a
            // block's lines, numbered from 0, follow the group's earlier blocks'
            for (uint32_t i = 0; i < k; i++)
                carp_emit(io, 0, (int)(KVG2_CURVES && i % REC == 2u ? w[i] + (s->base << 1) : w[i]));
            carp_cjoin_consume(j, p, k);
            progress = 1;
        } else if (carp_cjoin_head_done(j, &e)) {
            if (KVG2_CURVES) {                 // e: the block's lines; its group's end if it is the last block
                const uint32_t ge = ((const uint32_t *)carp_ptr(s->units))[4u * carp_join_h(&j->hd) + 3u];
                if (ge) {
                    if (carp_room(io, 0) < 2) { io->pending = 1; break; }
                    carp_emit(io, 0, (int)END_OF_GROUP);
                    carp_emit(io, 0, (int)ge);
                    s->base = 0;
                } else {
                    s->base += e;
                }
            } else {
                if (carp_room(io, 0) < 2) { io->pending = 1; break; }
                carp_emit(io, 0, (int)END_OF_GROUP);
                carp_emit(io, 0, (int)e);
            }
            carp_cjoin_release(j);
            s->released++;
            progress = 1;
        } else {
            stuck = 1;
            break;
        }
    }
    s->error |= j->hd.error;
    if (s->released == s->n_groups) return CARP_DONE;
    if (io->final && stuck) { s->error |= 2u; return CARP_DONE; }
    return progress ? CARP_CONTINUE : CARP_BLOCKED;
}

/* ------------------------------------------------------------ band */

// One strip blended into the target (M3's fine_blend, tests/kvg/kvg.c, on a
// whole strip: kvg__cpu_fine_strips' solid, normal-mix path,
// koivg.h:45410-45447; the same operations per lane)
static void band_blend(const band_t *s, const kvg__strip p, const uint32_t *alphas, const float *color) {
    const kvgs_header *hd = (const kvgs_header *)carp_ptr(s->scene);
    float *target = (float *)carp_ptr(s->target);
    const uint32_t sx = p.xy & 0xffffu, y0 = p.xy >> 16;
    const uint32_t m = kvg__strip_dense(p), solid = kvg__strip_solid(p), rows = kvg__strip_rows(p);
    const uint32_t W = hd->width, h = hd->height - y0 < 4u ? hd->height - y0 : 4u;
    const uint32_t hmask = (1u << h) - 1u, rm = rows & hmask;
    const int full = rm == hmask, opaque = color[3] == 1.0f;
    const float row_mask[4] = { (rm & 1u) ? 1.0f : 0.0f, (rm & 2u) ? 1.0f : 0.0f,
                                (rm & 4u) ? 1.0f : 0.0f, (rm & 8u) ? 1.0f : 0.0f };
    for (uint32_t i = 0; i < m + solid; i++) {
        const uint32_t aw = i < m ? alphas[p.alpha + i] : 0u;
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

typedef struct { band_t *s; uint32_t *sc; } band_args;

// The group's draws, in order: each one's tiles from the records (its lines
// renumbered in order, so the sort is the same), sorted as
// kvg__cpu_draw_path sorts them (koivg.h:44480-44497), its strips
// (kvg__cpu_draw_strips), blended. Runs on band's DRAM stack (no yields).
static void band_group(void *p) {
    band_t *s = ((band_args *)p)->s;
    uint32_t *sc = ((band_args *)p)->sc;
    const kvgs_header *hd = (const kvgs_header *)sc;
    const kvgs_draw *draws = (const kvgs_draw *)(sc + hd->draws_off);
    const kvgs_batch *kb = (const kvgs_batch *)(sc + hd->batches_off) + draws[s->d].batch;
    uint8_t *base = (uint8_t *)carp_ptr(s->scratch);
    const uint32_t *rec = (const uint32_t *)base;
    const uint32_t nrec = s->rec_n / REC;
    kvg__cpu_scratch x;
    memset(&x, 0, sizeof x);
    x.temp = base + 4u * s->rec_words;
    x.temp_cap = s->temp_cap;
    x.alphas = (kvg_u32 *)(x.temp + s->temp_cap);
    x.alphas_cap = s->alphas_cap;
    x.strips = (kvg__strip *)((uint8_t *)x.alphas + 4u * s->alphas_cap);
    x.strips_cap = s->strips_cap;
    kvg__cpu_batch b;
    scene_batch(sc, draws[s->d].batch, &b);
    const kvg__coverage_monoid *cm = (const kvg__coverage_monoid *)(sc + kb->coverage_monoids);
    for (uint32_t gd = s->d; gd < s->e; gd++) {
        const kvgs_draw *dr = &draws[gd];
        if (!DRAWN(dr)) continue;
        const uint32_t local = dr->local;
        uint32_t n = 0;
        for (uint32_t r = 0; r < nrec; r++) n += rec[r * REC] == local;
        if (n == 0u) continue;
        x.temp_used = 0;
        x.alphas_n = 0;
        x.strips_n = 0;
        x.overflow = 0;
        kvg__tile *tiles = (kvg__tile *)kvg__scratch_temp(&x, (kvg_size)n * sizeof(kvg__tile));
        kvg__line *lines = (kvg__line *)kvg__scratch_temp(&x, (kvg_size)n * sizeof(kvg__line));
        if (!tiles || !lines) { s->overflow |= x.overflow; continue; }
        uint32_t k = 0, li = ~0u, last = ~0u, y0 = 0xffffffffu, y1 = 0;
        for (uint32_t r = 0; r < nrec; r++) {
            const uint32_t *q = rec + r * REC;
            if (q[0] != local) continue;
            const uint32_t gl = kvg__tile_line_index(q[2]);
            if (gl != last) {
                last = gl;
                li++;
                lines[li] = (kvg__line){ .p0 = koi_f32_2_make(bitsf(q[3]), bitsf(q[4])),
                                         .p1 = koi_f32_2_make(bitsf(q[5]), bitsf(q[6])), .coverage_index = local };
            }
            tiles[k++] = (kvg__tile){ .coverage_index = local, .xy = q[1], .line = kvg__tile_line(li, kvg__tile_winding(q[2])) };
            const uint32_t ty = kvg__tile_y(q[1]);
            if (ty < y0) y0 = ty;
            if (ty > y1) y1 = ty;
        }
        // rows counted, then the tiles placed by row; each row by column and line
        const uint32_t rows = y1 - y0 + 1u;
        kvg_u32 *starts = (kvg_u32 *)kvg__scratch_temp(&x, ((kvg_size)rows + 1u) * sizeof(kvg_u32));
        kvg__tile *sorted = (kvg__tile *)kvg__scratch_temp(&x, (kvg_size)n * sizeof(kvg__tile));
        if (!starts || !sorted) { s->overflow |= x.overflow; continue; }
        memset(starts, 0, ((size_t)rows + 1u) * sizeof(kvg_u32));
        for (uint32_t i = 0; i < n; i++) starts[kvg__tile_y(tiles[i].xy) - y0 + 1u]++;
        for (uint32_t r = 0; r < rows; r++) starts[r + 1u] += starts[r];
        for (uint32_t i = 0; i < n; i++) sorted[starts[kvg__tile_y(tiles[i].xy) - y0]++] = tiles[i];
        uint32_t from = 0;
        for (uint32_t r = 0; r < rows; r++) {
            const uint32_t end = starts[r];
            kvg__cpu_sort_tiles(sorted + from, tiles + from, end - from);
            from = end;
        }
        const kvg__bbox clip = draw_clip(&b, local);
        kvg__cpu_draw_strips(&x, sorted, n, lines, clip, kvg__strip_even_odd(b.coverage_words, cm, b.styles, local),
                             b.first_draw + local);
        if (x.overflow) { s->overflow |= x.overflow; continue; }
        if (x.temp_used > s->temp_hwm) s->temp_hwm = (uint32_t)x.temp_used;
        if (x.alphas_n > s->alphas_hwm) s->alphas_hwm = x.alphas_n;
        if (x.strips_n > s->strips_hwm) s->strips_hwm = x.strips_n;
        if (!(KVG2_SKIP & 2))
            for (uint32_t i = 0; i < x.strips_n; i++) band_blend(s, x.strips[i], x.alphas, dr->color);
    }
}

#ifndef KVG2_MEMO
#define KVG2_MEMO 1                // band_encode reuses the last pixel's sRGB transfer (bit-exact; 0: koivg's call per pixel)
#endif

// Tile row tr to RGBA8, as kvg_encode (sRGB, dithered, koivg.h:46571).
// kvg__encode_pixel (koivg.h:40757) is, per color channel, the sRGB transfer
// (kvg__encode_channel, a powf) plus the pixel's dither; alpha passes
// through. The transfer depends on the channel value only, so with
// KVG2_MEMO a pixel whose color equals the previous pixel's (bit for bit)
// reuses its transfer: the same operations on the same inputs, so the same
// bytes. On the tiles the powf was ~70% of the frame (bringup.md B19).
static void band_encode(band_t *s, uint32_t tr) {
    const kvgs_header *hd = (const kvgs_header *)carp_ptr(s->scene);
    const float *target = (const float *)carp_ptr(s->target);
    uint32_t *out = (uint32_t *)carp_ptr(s->out);
    const uint32_t W = hd->width, y1 = tr * 4u + 4u < hd->height ? tr * 4u + 4u : hd->height;
    uint32_t last[3] = { 0, 0, 0 };
    float e[3] = { 0, 0, 0 };
    int have = 0;
    for (uint32_t y = tr * 4u; y < y1; y++)
        for (uint32_t x = 0; x < W; x++) {
            const float *p = target + ((size_t)y * W + x) * 4u;
            float v[4];
            if (KVG2_MEMO) {
                uint32_t bits[3];
                memcpy(bits, p, sizeof bits);
                if (!have || bits[0] != last[0] || bits[1] != last[1] || bits[2] != last[2]) {
                    for (int k = 0; k < 3; k++) { e[k] = kvg__encode_channel(p[k], kvg_encoding_srgb); last[k] = bits[k]; }
                    have = 1;
                }
                const float d = kvg__encode_dither(x, y, 255.0f);
                for (int k = 0; k < 3; k++) v[k] = e[k] + d;
                v[3] = p[3];
            } else {
                const koi_f32_4 c = kvg__encode_pixel(koi_f32_4_make(p[0], p[1], p[2], p[3]), kvg_encoding_srgb, x, y, 255.0f, 0u);
                v[0] = c.x; v[1] = c.y; v[2] = c.z; v[3] = c.w;
            }
            uint32_t word = 0;
            for (int k = 0; k < 4; k++) word |= (uint32_t)(uint8_t)(fminf(fmaxf(v[k], 0.0f), 1.0f) * 255.0f + 0.5f) << (8 * k);
            out[(size_t)y * W + x] = word;
        }
}

__stage__ carp_status kvg_band(band_t *s, carp_io *io) {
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
        uint32_t *rec = (uint32_t *)carp_ptr(s->scratch);
        for (int n = 0; n < BAND_RECORDS;) {
            while (s->d < hd->draws_n && !DRAWN(&draws[s->d])) s->d++;
            if (s->d == hd->draws_n) break;
            const int in = (int)owner[s->d];
            int w0;
            if (!carp_pop(io, in, &w0, 1)) break;
            progress = 1;
            n++;
            if ((uint32_t)w0 == END_OF_GROUP) {
                int e;
                carp_pop(io, in, &e, 1);
                s->popped[in] += 2;
                s->e = (uint32_t)e;
                band_args a = { s, sc };
                carp_deep_call(band_group, &a, s->stack, s->stack_bytes);
                if (s->rec_n > s->rec_hwm) s->rec_hwm = s->rec_n;
                s->rec_n = 0;
                s->d = (uint32_t)e;
                s->groups++;
                break;                     // a group's strips a step
            }
            s->popped[in] += REC;
            if (s->rec_n + REC > s->rec_words) {   // dropped: counted as overflow
                int drop[REC - 1];
                carp_pop(io, in, drop, REC - 1);
                s->overflow |= 8u;
                continue;
            }
            rec[s->rec_n] = (uint32_t)w0;
            carp_pop(io, in, (int *)&rec[s->rec_n + 1u], REC - 1);
            s->rec_n += REC;
        }
        if (s->d < hd->draws_n) {
            if (io->final) { s->error = 1; return CARP_DONE; }   // a geom stage stopped early
            return progress ? CARP_CONTINUE : CARP_BLOCKED;
        }
        s->phase = 2;
        s->row = s->f;
    }
    if (s->row < rows) {                   // a tile row a step
        if (!(KVG2_SKIP & 1)) band_encode(s, s->row);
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
#define SEG_BYTES (256u << 10)      // geom: the flattener's segments
#define TILES_CAP (16u << 10)       // geom: tiles a window makes
#define REC_WORDS (256u << 10)      // band: a group's records
#define TEMP_BYTES (1u << 20)       // band: kvg__cpu_scratch's temp, alphas, strips
#define ALPHA_WORDS (128u << 10)
#define STRIPS_N (32u << 10)
#define STACK_BYTES (16u << 10)     // each instance's DRAM stack
#define STREAM_CAP 256              // a queue's words, streaming

typedef struct { int G, F, workers, bulk; } config;
// KVG_CONFIGS 0: the check set; 1: the sweep (workers, then G x F at 4
// workers); 2: across cells; 3: a few 4-worker configs for big scenes. A
// bulk run sizes its queues from the last streaming run with the same G and
// F, so each bulk config follows one.
#ifndef KVG_CONFIGS
#define KVG_CONFIGS 0
#endif
static const config configs[] = {
#if KVG_CONFIGS == 0
    { 1, 1, 1, 0 }, { 2, 2, 4, 0 }, { 2, 2, 4, 1 }, { 1, 3, 4, 0 }, { 3, 1, 4, 0 },
#elif KVG_CONFIGS == 2
    { 2, 3, 4, 0 },                 // across cells (KVG_SPREAD): 4 workers per cell
#elif KVG_CONFIGS == 3
    { 1, 4, 4, 0 }, { 2, 4, 4, 0 }, { 4, 4, 4, 0 }, { 4, 2, 4, 0 }, { 3, 3, 4, 0 },   // the big scenes (R15 step 2)
#else
    { 2, 2, 1, 0 }, { 2, 2, 1, 1 }, { 2, 2, 2, 0 }, { 2, 2, 3, 0 }, { 2, 2, 4, 0 }, { 2, 2, 4, 1 },
    { 1, 1, 4, 0 }, { 1, 2, 4, 0 }, { 1, 3, 4, 0 }, { 1, 3, 4, 1 }, { 1, 4, 4, 0 }, { 2, 1, 4, 0 }, { 3, 1, 4, 0 },
    { 2, 3, 4, 0 }, { 3, 2, 4, 0 }, { 2, 4, 4, 0 }, { 4, 2, 4, 0 }, { 3, 3, 4, 0 }, { 4, 4, 4, 0 },
#endif
};

static const kvgs_header *hd;
#ifndef KVG_SPREAD
#define KVG_SPREAD 0                // 1: geom in cell 0, band f in cell 1 + f mod (cells - 1) (milestone5.md P4)
#endif
#define MAX_CELLS 4
// Per cell: each cell's stages read the scene and owner table, and its
// bands write the target and image rows, in their own cell's DRAM (cell 0
// only, unless KVG_SPREAD).
static carp_dptr d_scene[MAX_CELLS], d_owner[MAX_CELLS], d_target[MAX_CELLS], d_out[MAX_CELLS];
static carp_dptr d_gscratch[MAX_G], d_gstack[MAX_G], d_bscratch[MAX_F], d_bstack[MAX_F];
static carp_dptr d_counter, d_groups, d_pool[MAX_F], d_join[MAX_F];   // KVG2_ORDER, in cell 0
static uint32_t n_groups;
static int n_cells = 1, cur_F = 1;
static int band_cell(int f) { return n_cells > 1 ? 1 + f % (n_cells - 1) : 0; }
static uint32_t popped[MAX_G][MAX_F];          // words per queue, from the last streaming run
static uint8_t row_buf[4 * MAX_W];

static const uint8_t *read_row(void *unused, uint32_t y) {
    (void)unused;
    const int f = (int)((y / KVG__TILE_HEIGHT) % (uint32_t)cur_F);   // the band that wrote row y
    carp_read(row_buf, d_out[band_cell(f)] + y * hd->width * 4u, hd->width * 4u);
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

// KVG2_ORDER: the draw groups in draw order (kvg_geom's grouping: a drawn
// draw and the following draws of its path that reuse its lines), their
// first draws written for the geoms. A group's ticket is its index here.
//
// KVG2_CURVES: a ticket per block of KVG2_CURVES tags of a group's path
// instead, as units {first draw, first tag, end tag, the group's end if it
// is its last block, else 0}.
#define MAX_UNITS 16384
static uint32_t start[4u * MAX_UNITS];
static void build_groups(void) {
    uint32_t *sc = (uint32_t *)hd;
    const kvgs_draw *draws = (const kvgs_draw *)(sc + hd->draws_off);
    n_groups = 0;
    for (uint32_t d = 0; d < hd->draws_n;) {
        if (!DRAWN(&draws[d])) { d++; continue; }
        const kvgs_batch *kb = (const kvgs_batch *)(sc + hd->batches_off) + draws[d].batch;
        const uint32_t *cw = sc + kb->coverage_words;
        uint32_t e = d + 1u;
        while (e < hd->draws_n && draws[e].batch == draws[d].batch && draws[e].path == draws[d].path &&
               (kvg__tag_byte(cw, draws[e].local) & kvg__coverage_tag_previous) != 0u)
            e++;
        if (!KVG2_CURVES) {
            start[n_groups++] = d;
        } else {
            kvg__cpu_batch b;
            scene_batch(sc, draws[d].batch, &b);
            const kvg__coverage_monoid *cm = (const kvg__coverage_monoid *)(sc + kb->coverage_monoids);
            const uint32_t path = kvg__coverage_tag_prefix_tag_monoid_inclusive(b.coverage_words, cm, draws[d].local).path_index - 1u;
            const uint32_t pf = sc[kb->path_first + path], pe = sc[kb->path_first + path + 1u];
            uint32_t a = pf;
            do {
                const uint32_t z = pe - a > (uint32_t)KVG2_CURVES ? a + (uint32_t)KVG2_CURVES : pe;
                if (n_groups == MAX_UNITS) { carp_print("kvg2: too many curve blocks\n"); carp_exit(1); }
                uint32_t *u = start + 4u * n_groups++;
                u[0] = d; u[1] = a; u[2] = z; u[3] = z == pe ? e : 0u;
                a = z;
            } while (a < pe);
        }
        d = e;
    }
    carp_write(d_groups, start, n_groups * (KVG2_CURVES ? 16u : 4u));
}

static void zero_ctx(carp_dptr stack) {
    static const uint32_t zero[CARP_DEEP_CTX_BYTES / 4];
    carp_write(stack, zero, sizeof zero);           // not suspended (carp_deep_call)
}

static int run(const config *c, int print_png) {
    const int G = c->G, F = c->F, bound = 128 / F;
    static uint32_t owner[4096];
    for (uint32_t d = 0; d < hd->draws_n; d++) {
        const kvgs_draw *dr = (const kvgs_draw *)((const uint32_t *)hd + hd->draws_off) + d;
        owner[d] = KVG2_ORDER ? 0u : dr->path % (uint32_t)G;   // ordered: every band reads its one order stage
    }
    for (int c = 0; c < n_cells; c++) carp_write(d_owner[c], owner, hd->draws_n * 4u);
    cur_F = F;

    carp_graph *g = carp_graph_new();
    carp_queue *q[MAX_G][MAX_F], *oq[MAX_F];
    carp_stage *gs[MAX_G], *bs[MAX_F], *os[MAX_F];
    if (KVG2_ORDER) {                          // q[0][f]: descriptors to order[f]; oq[f]: records to band f
        const int32_t zero = 0;
        carp_write(d_counter, &zero, 4);
        for (int f = 0; f < F; f++) {
            carp_pool_setup(d_pool[f], ORD_POOL, ORD_CW);
            carp_join_setup(d_join[f], ORD_W);
            q[0][f] = carp_queue_new(g, STREAM_CAP);
            oq[f] = carp_queue_new(g, STREAM_CAP);
            order_t st = { .pool = d_pool[f], .join = d_join[f], .units = d_groups, .n_groups = n_groups };
            os[f] = carp_stage_new(g, kvg_order, &st, sizeof st);
            carp_input(os[f], q[0][f]);
            // whole records; a queue that crosses cells carries at most
            // CARP_BRIDGE_MAX_BATCH words a step
            carp_output(os[f], oq[f], band_cell(f) != 0 ? 9 * REC : 18 * REC);
        }
    } else {
        for (int k = 0; k < G; k++)
            for (int f = 0; f < F; f++)
                q[k][f] = carp_queue_new(g, c->bulk ? (int)popped[k][f] + bound : STREAM_CAP);
    }
    for (int k = 0; k < G; k++) {
        zero_ctx(d_gstack[k]);
        geom_t st = { .scene = d_scene[0], .owner = d_owner[0], .scratch = d_gscratch[k], .stack = d_gstack[k],
                      .stack_bytes = STACK_BYTES, .seg_bytes = SEG_BYTES, .L = KVG2_L, .tiles_cap = TILES_CAP,
                      .g = (uint32_t)k, .F = (uint32_t)F,
                      .counter = d_counter, .group_start = d_groups, .n_groups = n_groups };
        for (int f = 0; f < F; f++) { st.pool[f] = d_pool[f]; st.join[f] = d_join[f]; st.chunk[f] = -1; }
        gs[k] = carp_stage_new(g, kvg_geom, &st, sizeof st);
        for (int f = 0; f < F; f++) carp_output(gs[k], q[KVG2_ORDER ? 0 : k][f], bound);
    }
    for (int f = 0; f < F; f++) {
        const int c = band_cell(f);
        zero_ctx(d_bstack[f]);
        band_t st = { .scene = d_scene[c], .owner = d_owner[c], .target = d_target[c], .out = d_out[c],
                      .scratch = d_bscratch[f], .stack = d_bstack[f], .stack_bytes = STACK_BYTES,
                      .rec_words = REC_WORDS, .temp_cap = TEMP_BYTES, .alphas_cap = ALPHA_WORDS, .strips_cap = STRIPS_N,
                      .f = (uint32_t)f, .F = (uint32_t)F };
        bs[f] = carp_stage_new(g, kvg_band, &st, sizeof st);
        carp_place(bs[f], c);
        if (KVG2_ORDER) carp_input(bs[f], oq[f]);
        else for (int k = 0; k < G; k++) carp_input(bs[f], q[k][f]);
    }
    carp_run_stats rs = carp_run(g, (carp_run_opts){ .workers = c->workers, .bulk = c->bulk });

    uint32_t errors = rs.error ? 1000u : 0u, hwm = 0, qsum = 0, words = 0, yields = 0, lines = 0, tiles = 0, thwm = 0;
    uint32_t rec = 0, temp = 0, alphas = 0, strips = 0, starved = 0, ahead = 0;
    for (int k = 0; k < G; k++) {
        geom_t st;
        carp_state_read(gs[k], &st, sizeof st);
        if (st.error) { errors += 100; carp_print("geom: error "); carp_print_u(st.error); carp_print("\n"); }
        if (st.overflow) { errors += 100; carp_print("geom: tile buffer overflow\n"); }
        words += st.words; yields += st.yields; lines += st.lines; tiles += st.tiles;
        if (st.tiles_hwm > thwm) thwm = st.tiles_hwm;
        starved += st.starved;
        for (int f = 0; f < F && (!KVG2_ORDER || k == 0); f++) {
            const uint32_t h = carp_queue_hwm(q[k][f]);
            if (h > hwm) hwm = h;
            qsum += h;
        }
    }
    for (int f = 0; f < F && KVG2_ORDER; f++) {
        order_t st;
        carp_state_read(os[f], &st, sizeof st);
        if (st.error) { errors += 100; carp_print("order: error "); carp_print_u(st.error); carp_print("\n"); }
        if (st.released != n_groups) errors += 100;
        ahead += st.ahead;
        const uint32_t h = carp_queue_hwm(oq[f]);
        if (h > hwm) hwm = h;
        qsum += h;
    }
    for (int f = 0; f < F; f++) {
        band_t st;
        carp_state_read(bs[f], &st, sizeof st);
        if (st.error) errors += 10;
        if (st.overflow) { errors += 100; carp_print("band: scratch overflow\n"); }
        if (st.rec_hwm > rec) rec = st.rec_hwm;
        if (st.temp_hwm > temp) temp = st.temp_hwm;
        if (st.alphas_hwm > alphas) alphas = st.alphas_hwm;
        if (st.strips_hwm > strips) strips = st.strips_hwm;
        if (!c->bulk) for (int k = 0; k < G; k++) popped[k][f] = st.popped[k];
    }
    const uint32_t bad = bad_rows();
    errors += bad;
    carp_print(c->bulk ? "bulk   " : "stream "); carp_print("G="); carp_print_u((uint64_t)G);
    carp_print(" F="); carp_print_u((uint64_t)F); carp_print(" w="); carp_print_u((uint64_t)c->workers);
    carp_print(" L="); carp_print_u(KVG2_L);
    carp_print(" cycles="); carp_print_u(rs.cycles); carp_print(" steps="); carp_print_u(rs.steps);
    carp_print(" yields="); carp_print_u(yields); carp_print(" lines="); carp_print_u(lines);
    carp_print(" tiles="); carp_print_u(tiles); carp_print(" words="); carp_print_u(words);
    carp_print(" qhwm="); carp_print_u(hwm); carp_print(" qsum="); carp_print_u(qsum);
    carp_print(" wtiles="); carp_print_u(thwm); carp_print(" rec="); carp_print_u(rec);
    carp_print(" temp="); carp_print_u(temp); carp_print(" alphas="); carp_print_u(alphas);
    carp_print(" strips="); carp_print_u(strips);
    if (KVG2_ORDER) { carp_print(" groups="); carp_print_u(n_groups); carp_print(" ahead="); carp_print_u(ahead);
                      carp_print(" starved="); carp_print_u(starved); }
    carp_print(" bad_rows="); carp_print_u(bad);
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
        carp_print("kvg2: bad scene\n");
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
    const uint32_t gbytes = SEG_BYTES + align16((uint32_t)sizeof(window) + KVG2_L * (uint32_t)sizeof(kvg__line)) +
                            TILES_CAP * (uint32_t)sizeof(kvg__tile);
    for (int k = 0; k < MAX_G; k++) {
        d_gscratch[k] = carp_alloc(gbytes);
        d_gstack[k] = carp_alloc(STACK_BYTES);
    }
    for (int f = 0; f < MAX_F; f++) {      // in the cell band f runs in
        d_bscratch[f] = carp_alloc_in(band_cell(f), 4u * REC_WORDS + TEMP_BYTES + 4u * ALPHA_WORDS + STRIPS_N * (uint32_t)sizeof(kvg__strip));
        d_bstack[f] = carp_alloc_in(band_cell(f), STACK_BYTES);
    }
    if (KVG2_ORDER) {
        d_counter = carp_alloc(32);
        d_groups = carp_alloc(KVG2_CURVES ? 16u * MAX_UNITS : hd->draws_n * 4u + 4u);
        for (int f = 0; f < MAX_F; f++) {
            d_pool[f] = carp_alloc(carp_pool_bytes(ORD_POOL, ORD_CW));
            d_join[f] = carp_alloc(carp_cjoin_bytes(ORD_W));
        }
        build_groups();
    }
    carp_print("kvg2: "); carp_print_u(hd->width); carp_print("x"); carp_print_u(hd->height);
    carp_print(" draws="); carp_print_u(hd->draws_n); carp_print(" strips="); carp_print_u(hd->strips_n);
    carp_print(" alphas="); carp_print_u(hd->alphas_n); carp_print(" cells="); carp_print_u((uint64_t)n_cells); carp_print("\n");
    int bad = 0;
    for (unsigned i = 0; i < sizeof configs / sizeof configs[0]; i++)
        if (!(KVG2_ORDER && configs[i].bulk))   // ordered: streaming only
            bad += run(&configs[i], KVG_PNG && i == 0);
    carp_print(bad ? "kvg2: FAIL\n" : "kvg2: PASS\n");
    carp_exit(bad);
}
