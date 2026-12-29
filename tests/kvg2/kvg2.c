// koivg's draw step split into a pipeline (docs/planning/milestone5.md,
// docs/research/r14-draw-stage-split.md): the stages run on the tiles,
// main() on BlackParrot. Built by koiblcc like tests/kvg:
//
//   koibl/driver/koiblcc tests/kvg2/kvg2.c -I$PWD/dependencies/koivg -I$PWD/tests/kvg \
//       -I$PWD/build/kvg/sweep/shapes-16-256 [-DKVG_PNG=0] [-DKVG_CONFIGS=1] [-DKVG2_L=32] [--cpu]
//
//   geom[0..G-1] --q[g][b]--> band[0..F-1]
//
// geom g owns every path with path mod G = g. For each group of draws that
// share one flatten (a draw and the following draws of the same path that
// reuse its lines, as M3's draw stage reuses them), it runs koivg's
// kvg__cpu_flatten_path unchanged, on the stage's stack in DRAM. Lines go to
// a window of L lines (kvg_dev_line_put, through extract.py's hook on
// kvg__line_put); when the window is full the hook tile-walks its lines
// (kvg__tile_walk, inside each draw's clip as kvg__cpu_draw_path does) and
// sends each tile, with its line, to the band that owns the tile's row (rows
// r with r mod F = b), then the flattener goes on. After the group: an
// end-of-group marker to every band.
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
// into chunks of that band's pool (koibl.h, ordered queues), and send descriptors to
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
#include "koibl.h"
#include "kvg_dev.h"
#include "kvg_scene.h"
#include "png.h"
#include "kvg_scene_data.h"

#define MAX_G 4
#define MAX_F 4
#define END_OF_GROUP 0xffffffffu
#define REC 7                      // words per tile record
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
    koibl_dptr scene, owner, scratch;
    uint32_t seg_bytes;        // scratch: the flattener's segments, then the window, then the tiles
    uint32_t L, tiles_cap;     // window lines; tiles one window makes at most
    uint32_t g, F;
    uint32_t d, e;             // the group: draws d..e-1 (global indices)
    uint32_t error, overflow;
    uint32_t groups, yields, lines, tiles, words, tiles_hwm;   // yields: windows sent mid-flatten
    // KVG2_ORDER
    koibl_dptr counter, group_start, pool[MAX_F], join[MAX_F];
    uint32_t n_groups, ticket, starved;
    int32_t chunk[MAX_F];      // the chunk each band's records go to (-1: none)
    uint32_t fill[MAX_F];
} geom_t;

typedef struct {
    koibl_dptr scene, owner, target, out, scratch;
    uint32_t rec_words, temp_cap, alphas_cap, strips_cap;   // scratch: records, then kvg__cpu_scratch's
    uint32_t f, F;
    uint32_t d, e;             // the group being merged: draws d..e-1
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

// The window the flattener's lines go to, and the tiles its lines make, in
// geom's scratch after the segments
static window *geom_window(const geom_t *s) { return (window *)((uint8_t *)koibl_ptr(s->scratch) + s->seg_bytes); }
static kvg__tile *geom_tiles(const geom_t *s, window *w) {
    return (kvg__tile *)((uint8_t *)w + align16((uint32_t)sizeof(window) + s->L * (uint32_t)sizeof(kvg__line)));
}

static void geom_drain(geom_t *s, koibl_io *io);

// koivg's flattener calls this for every line (extract.py's hook). A full
// window is sent first; the flattener then goes on where it was.
static void kvg_dev_line_put(unsigned line_i, koi_f32_2 p0, koi_f32_2 p1, unsigned coverage_index) {
    geom_t *s = (geom_t *)koibl_state();
    window *w = geom_window(s);
    if (w->n == w->cap) {
        s->yields++;
        geom_drain(s, koibl_stage_io());
    }
    if (line_i != w->base + w->n) w->error = 1;
    w->lines[w->n++] = (kvg__line){ .p0 = p0, .p1 = p1, .coverage_index = coverage_index };
}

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
// draw_strips calls it); its lines go to kvg_dev_line_put.
static void geom_flatten(uint32_t *sc, kvg__segment *segs, uint32_t seg_cap, uint32_t d, uint32_t ta, uint32_t tb, window *w) {
    const kvgs_header *hd = (const kvgs_header *)sc;
    const kvgs_draw *dr = (const kvgs_draw *)(sc + hd->draws_off) + d;
    const kvgs_batch *kb = (const kvgs_batch *)(sc + hd->batches_off) + dr->batch;
    kvg__cpu_batch b;
    scene_batch(sc, dr->batch, &b);
    const kvg__coverage_monoid *cm = (const kvg__coverage_monoid *)(sc + kb->coverage_monoids);
    const kvg__path_monoid *pm = (const kvg__path_monoid *)(sc + kb->path_monoids);
    const kvg__path_entry *entries = (const kvg__path_entry *)(sc + kb->entries);
    const uint32_t *path_first = sc + kb->path_first;
    if (2u * b.tags_n > seg_cap) { w->error |= 2u; return; }
    const uint32_t path = kvg__coverage_tag_prefix_tag_monoid_inclusive(b.coverage_words, cm, dr->local).path_index - 1u;
    kvg_bool failed = kvg_false;
    if (KVG2_CURVES)
        flatten_range(&b, cm, pm, entries[path], path_first[path], path_first[path + 1u], ta, tb, segs, &failed);
    else
        kvg__cpu_flatten_path(&b, cm, pm, entries[path], path_first[path], path_first[path + 1u],
                              segs, KVG_NULL, 0x7fffffffu, &failed);
    if (failed) w->error |= 4u;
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

// Sends the tiles, each to its row's band, in order (a band's records stay
// in line order). q[g][b] has one producer, so a record's words stay together.
static void geom_send(geom_t *s, koibl_io *io, const window *w, const kvg__tile *tiles, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        const kvg__tile t = tiles[i];
        const int q = (int)(kvg__tile_y(t.xy) % s->F);
        const kvg__line ln = w->lines[kvg__tile_line_index(t.line) - w->base];
        koibl_emit(io, q, (int)t.coverage_index);
        koibl_emit(io, q, (int)t.xy);
        koibl_emit(io, q, (int)t.line);
        koibl_emit(io, q, (int)fbits(ln.p0.x));
        koibl_emit(io, q, (int)fbits(ln.p0.y));
        koibl_emit(io, q, (int)fbits(ln.p1.x));
        koibl_emit(io, q, (int)fbits(ln.p1.y));
        s->words += REC;
    }
}

// KVG2_ORDER: band f's chunk sent to order[f] (descriptor {ticket, chunk};
// every geom sends to order[f], so a record).
static void geom_flush(geom_t *s, koibl_io *io, uint32_t f) {
    koibl_pool *p = (koibl_pool *)koibl_ptr(s->pool[f]);
    koibl_chunk(p, s->chunk[f])[0] = s->fill[f];
    koibl_emit_n(io, (int)f, (const int[]){ (int)s->ticket, s->chunk[f] }, 2);
    s->chunk[f] = -1;
}

// KVG2_ORDER: geom_send's records into each band's chunks. Out of chunks, it
// waits: the head group's geom for a chunk to come back (it may take the
// reserve), any other for the head to move.
static void geom_send_ordered(geom_t *s, koibl_io *io, const window *w, const kvg__tile *tiles, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        const kvg__tile t = tiles[i];
        const uint32_t f = kvg__tile_y(t.xy) % s->F;
        koibl_pool *p = (koibl_pool *)koibl_ptr(s->pool[f]);
        if (s->chunk[f] >= 0 && s->fill[f] + REC > ORD_CW) geom_flush(s, io, f);
        while (s->chunk[f] < 0) {
            const koibl_join_head *j = (const koibl_join_head *)koibl_ptr(s->join[f]);
            const int32_t h = j->h, avail = p->avail;   // before the take: a later change wakes us
            const int head = (uint32_t)h == s->ticket;
            const int32_t c = koibl_pool_take(p, head ? 0u : ORD_KEEP);
            if (c >= 0) { s->chunk[f] = c; s->fill[f] = 0; break; }
            s->starved++;
            if (head) koibl_yield_on(&p->avail, avail);
            else koibl_yield_on(&j->h, h);
        }
        const kvg__line ln = w->lines[kvg__tile_line_index(t.line) - w->base];
        uint32_t *q = koibl_chunk(p, s->chunk[f]) + KOIBL_CHUNK_HEAD + s->fill[f];
        q[0] = t.coverage_index; q[1] = t.xy; q[2] = t.line;
        q[3] = fbits(ln.p0.x); q[4] = fbits(ln.p0.y); q[5] = fbits(ln.p1.x); q[6] = fbits(ln.p1.y);
        s->fill[f] += REC;
        s->words += REC;
    }
}

// The window's lines walked and sent; the window then starts after them.
static void geom_drain(geom_t *s, koibl_io *io) {
    window *w = geom_window(s);
    kvg__tile *tiles = geom_tiles(s, w);
    const uint32_t n = geom_walk(s, (uint32_t *)koibl_ptr(s->scene), w, tiles);
    if (KVG2_ORDER) geom_send_ordered(s, io, w, tiles, n);
    else geom_send(s, io, w, tiles, n);
    w->base += w->n;
    w->n = 0;
}

__stage__ void kvg_geom(geom_t *s, koibl_io *io) {
    uint32_t *sc = (uint32_t *)koibl_ptr(s->scene);
    const kvgs_header *hd = (const kvgs_header *)sc;
    const kvgs_draw *draws = (const kvgs_draw *)(sc + hd->draws_off);
    const uint32_t *owner = (const uint32_t *)koibl_ptr(s->owner);
    window *w = geom_window(s);
    uint32_t d = 0;
    for (;;) {
        uint32_t ta = 0, tb = 0;               // KVG2_CURVES: the ticket's tags (0, 0: the whole path)
        if (KVG2_ORDER) {                      // the next draw group by ticket, once every join admits it
            s->ticket = koibl_ticket_take(s->counter);
            if (s->ticket >= s->n_groups) return;
            for (uint32_t f = 0; f < s->F; f++) {
                const koibl_join_head *j = (const koibl_join_head *)koibl_ptr(s->join[f]);
                for (;;) {
                    const int32_t h = j->h;    // before the check: a later change wakes us
                    if (koibl_join_admits(j, s->ticket)) break;
                    koibl_yield_on(&j->h, h);
                }
            }
            if (KVG2_CURVES) {                 // units: {first draw, ta, tb, e or 0}
                const uint32_t *u = (const uint32_t *)koibl_ptr(s->group_start) + 4u * s->ticket;
                d = u[0]; ta = u[1]; tb = u[2];
            } else {
                d = ((const uint32_t *)koibl_ptr(s->group_start))[s->ticket];
            }
        } else {
            while (d < hd->draws_n && !(owner[d] == s->g && DRAWN(&draws[d]))) d++;
            if (d == hd->draws_n) return;
        }
        // the group: the draws after d that reuse d's lines (tests/kvg's
        // draw_strips flattens again unless the previous-tag is set and the
        // path is the same)
        const kvgs_draw *d0 = &draws[d];
        const kvgs_batch *kb = (const kvgs_batch *)(sc + hd->batches_off) + d0->batch;
        const uint32_t *cw = sc + kb->coverage_words;
        uint32_t e = d + 1u;
        while (e < hd->draws_n && draws[e].batch == d0->batch && draws[e].path == d0->path &&
               (kvg__tag_byte(cw, draws[e].local) & kvg__coverage_tag_previous) != 0u)
            e++;
        s->d = d;
        s->e = e;
        w->base = w->n = w->error = 0;
        w->cap = s->L;
        geom_flatten(sc, (kvg__segment *)koibl_ptr(s->scratch), s->seg_bytes / (uint32_t)sizeof(kvg__segment), d, ta, tb, w);
        geom_drain(s, io);                     // the last window
        if (w->error) s->error |= w->error;
        for (uint32_t f = 0; f < s->F; f++) {
            if (KVG2_ORDER) {                  // the last chunk, then the close: {ticket, CLOSE | e}
                if (s->chunk[f] >= 0) geom_flush(s, io, f);
                // (KVG2_CURVES: the block's line count; order looks up the group's end)
                koibl_emit_n(io, (int)f, (const int[]){ (int)s->ticket, (int)(KOIBL_CJOIN_CLOSE | (KVG2_CURVES ? w->base : e)) }, 2);
            } else {
                koibl_emit_n(io, (int)f, (const int[]){ (int)END_OF_GROUP, (int)e }, 2);
            }
            s->words += 2;
        }
        d = e;
        s->groups++;
    }
}

/* ------------------------------------------------------------ order (KVG2_ORDER) */

typedef struct {
    koibl_dptr pool, join, units;   // units: KVG2_CURVES's table (geom's group_start)
    uint32_t n_groups, released, error, ahead;
    uint32_t base;                 // KVG2_CURVES: lines of the group's blocks released so far
} order_t;

// Band b's join (koibl_cjoin): descriptors from every geom in any order in,
// band b's records out in draw-group order, each group's end-of-group marker
// after its last record. order[b] is band b's only producer, so records stay
// whole.
__stage__ void kvg_order(order_t *s, koibl_io *io) {
    koibl_pool *p = (koibl_pool *)koibl_ptr(s->pool);
    koibl_cjoin *j = (koibl_cjoin *)koibl_ptr(s->join);
    koibl_cjoin_init(j, ORD_W);
    int t[2];
    while (koibl_pop_n(io, 0, t, 2) == 2) {
        if ((uint32_t)t[0] != koibl_join_h(&j->hd)) s->ahead++;
        koibl_cjoin_insert(j, p, (uint32_t)t[0], (uint32_t)t[1]);
        for (;;) {                             // all of the head's that has come
            uint32_t n, e;
            const uint32_t *w = koibl_cjoin_peek(j, p, &n);
            if (n) {
                // chunks hold whole records, so w starts at one; KVG2_CURVES: a
                // block's lines, numbered from 0, follow the group's earlier blocks'
                for (uint32_t i = 0; i < n; i++)
                    koibl_emit(io, 0, (int)(KVG2_CURVES && i % REC == 2u ? w[i] + (s->base << 1) : w[i]));
                koibl_cjoin_consume(j, p, n);
            } else if (koibl_cjoin_head_done(j, &e)) {
                if (KVG2_CURVES) {             // e: the block's lines; its group's end if it is the last block
                    const uint32_t ge = ((const uint32_t *)koibl_ptr(s->units))[4u * koibl_join_h(&j->hd) + 3u];
                    if (ge) {
                        koibl_emit(io, 0, (int)END_OF_GROUP);
                        koibl_emit(io, 0, (int)ge);
                        s->base = 0;
                    } else {
                        s->base += e;
                    }
                } else {
                    koibl_emit(io, 0, (int)END_OF_GROUP);
                    koibl_emit(io, 0, (int)e);
                }
                koibl_cjoin_release(j);
                s->released++;
            } else {
                break;                         // the head's next chunk or close hasn't come
            }
        }
    }
    s->error |= j->hd.error;
    if (s->released != s->n_groups) s->error |= 2u;
}

/* ------------------------------------------------------------ band */

// One strip blended into the target (M3's fine_blend, tests/kvg/kvg.c, on a
// whole strip: kvg__cpu_fine_strips' solid, normal-mix path,
// koivg.h:45410-45447; the same operations per lane)
static __attribute__((noinline)) void band_blend(const band_t *s, const kvg__strip p, const uint32_t *alphas, const float *color) {
    const kvgs_header *hd = (const kvgs_header *)koibl_ptr(s->scene);
    float *target = (float *)koibl_ptr(s->target);
    const uint32_t sx = p.xy & 0xffffu, y0 = p.xy >> 16;
    const uint32_t m = kvg__strip_dense(p), solid = kvg__strip_solid(p), rows = kvg__strip_rows(p);
    const uint32_t W = hd->width, h = hd->height - y0 < 4u ? hd->height - y0 : 4u;
    const uint32_t hmask = (1u << h) - 1u, rm = rows & hmask;
    const int full = rm == hmask, opaque = color[3] == 1.0f;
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
            const float row_mask = (rm >> r) & 1u ? 1.0f : 0.0f;   // (no array: it would sit on the stack, in DRAM)
            const float a = i < m ? ((float)((aw >> (8u * r)) & 0xffu) * (1.0f / 255.0f)) * row_mask : row_mask;
            const float inv = 1.0f - color[3] * a;
            for (uint32_t k = 0; k < 4u; k++) t[k] = color[k] * a + t[k] * inv;
        }
    }
}

// The group's draws, in order: each one's tiles from the records (its lines
// renumbered in order, so the sort is the same), sorted as
// kvg__cpu_draw_path sorts them (koivg.h:44480-44497), its strips
// (kvg__cpu_draw_strips), blended.
static void band_group(band_t *s, uint32_t *sc) {
    const kvgs_header *hd = (const kvgs_header *)sc;
    const kvgs_draw *draws = (const kvgs_draw *)(sc + hd->draws_off);
    const kvgs_batch *kb = (const kvgs_batch *)(sc + hd->batches_off) + draws[s->d].batch;
    uint8_t *base = (uint8_t *)koibl_ptr(s->scratch);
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
static __attribute__((noinline)) void band_encode(band_t *s, uint32_t tr) {
    const kvgs_header *hd = (const kvgs_header *)koibl_ptr(s->scene);
    const float *target = (const float *)koibl_ptr(s->target);
    uint32_t *out = (uint32_t *)koibl_ptr(s->out);
    const uint32_t W = hd->width, y1 = tr * 4u + 4u < hd->height ? tr * 4u + 4u : hd->height;
    uint32_t last[3] = { 0, 0, 0 };
    float e[3] = { 0, 0, 0 };
    int have = 0;
    for (uint32_t y = tr * 4u; y < y1; y++)
        for (uint32_t x = 0; x < W; x++) {
            const float *p = target + ((size_t)y * W + x) * 4u;
            float v[4];
            if (KVG2_MEMO) {
                const uint32_t bits[3] = { fbits(p[0]), fbits(p[1]), fbits(p[2]) };
                if (!have || bits[0] != last[0] || bits[1] != last[1] || bits[2] != last[2]) {
#pragma GCC unroll 3
                    for (int k = 0; k < 3; k++) { e[k] = kvg__encode_channel(p[k], kvg_encoding_srgb); last[k] = bits[k]; }
                    have = 1;
                }
                const float d = kvg__encode_dither(x, y, 255.0f);
#pragma GCC unroll 3
                for (int k = 0; k < 3; k++) v[k] = e[k] + d;
                v[3] = p[3];
            } else {
                const koi_f32_4 c = kvg__encode_pixel(koi_f32_4_make(p[0], p[1], p[2], p[3]), kvg_encoding_srgb, x, y, 255.0f, 0u);
                v[0] = c.x; v[1] = c.y; v[2] = c.z; v[3] = c.w;
            }
            uint32_t word = 0;
#pragma GCC unroll 4
            for (int k = 0; k < 4; k++) word |= (uint32_t)(uint8_t)(fminf(fmaxf(v[k], 0.0f), 1.0f) * 255.0f + 0.5f) << (8 * k);
            out[(size_t)y * W + x] = word;
        }
}

__stage__ void kvg_band(band_t *s, koibl_io *io) {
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
    uint32_t *rec = (uint32_t *)koibl_ptr(s->scratch);
    for (uint32_t d = 0;;) {                   // the groups in draw order
        while (d < hd->draws_n && !DRAWN(&draws[d])) d++;
        if (d == hd->draws_n) break;
        const int in = (int)owner[d];
        int w0;
        if (!koibl_pop(io, in, &w0, 1)) { s->error = 1; return; }   // a geom stage stopped early
        if ((uint32_t)w0 == END_OF_GROUP) {
            int e;
            koibl_pop_n(io, in, &e, 1);
            s->popped[in] += 2;
            s->d = d;
            s->e = (uint32_t)e;
            band_group(s, sc);
            if (s->rec_n > s->rec_hwm) s->rec_hwm = s->rec_n;
            s->rec_n = 0;
            d = (uint32_t)e;
            s->groups++;
            continue;
        }
        s->popped[in] += REC;
        if (s->rec_n + REC > s->rec_words) {   // dropped: counted as overflow
            int drop[REC - 1];
            koibl_pop_n(io, in, drop, REC - 1);
            s->overflow |= 8u;
            continue;
        }
        rec[s->rec_n] = (uint32_t)w0;
        koibl_pop_n(io, in, (int *)&rec[s->rec_n + 1u], REC - 1);
        s->rec_n += REC;
    }
    for (uint32_t row = s->f; row < rows; row += s->F) {
        if (!(KVG2_SKIP & 1)) band_encode(s, row);
        koibl_yield();                          // a tile row at a time, as the step version
    }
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
static koibl_dptr d_scene[MAX_CELLS], d_owner[MAX_CELLS], d_target[MAX_CELLS], d_out[MAX_CELLS];
static koibl_dptr d_gscratch[MAX_G], d_bscratch[MAX_F];
static koibl_dptr d_counter, d_groups, d_pool[MAX_F], d_join[MAX_F];   // KVG2_ORDER, in cell 0
static uint32_t n_groups;
static int n_cells = 1, cur_F = 1;
static int band_cell(int f) { return n_cells > 1 ? 1 + f % (n_cells - 1) : 0; }
static uint32_t popped[MAX_G][MAX_F];          // words per queue, from the last streaming run
static uint8_t row_buf[4 * MAX_W];

static const uint8_t *read_row(void *unused, uint32_t y) {
    (void)unused;
    const int f = (int)((y / KVG__TILE_HEIGHT) % (uint32_t)cur_F);   // the band that wrote row y
    koibl_read(row_buf, d_out[band_cell(f)] + y * hd->width * 4u, hd->width * 4u);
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
                if (n_groups == MAX_UNITS) { koibl_print("kvg2: too many curve blocks\n"); koibl_exit(1); }
                uint32_t *u = start + 4u * n_groups++;
                u[0] = d; u[1] = a; u[2] = z; u[3] = z == pe ? e : 0u;
                a = z;
            } while (a < pe);
        }
        d = e;
    }
    koibl_write(d_groups, start, n_groups * (KVG2_CURVES ? 16u : 4u));
}

static int run(const config *c, int print_png) {
    const int G = c->G, F = c->F, bound = 128 / F;
    static uint32_t owner[4096];
    for (uint32_t d = 0; d < hd->draws_n; d++) {
        const kvgs_draw *dr = (const kvgs_draw *)((const uint32_t *)hd + hd->draws_off) + d;
        owner[d] = KVG2_ORDER ? 0u : dr->path % (uint32_t)G;   // ordered: every band reads its one order stage
    }
    for (int c = 0; c < n_cells; c++) koibl_write(d_owner[c], owner, hd->draws_n * 4u);
    cur_F = F;

    koibl_graph *g = koibl_graph_new();
    koibl_queue *q[MAX_G][MAX_F], *oq[MAX_F];
    koibl_stage *gs[MAX_G], *bs[MAX_F], *os[MAX_F];
    if (KVG2_ORDER) {                          // q[0][f]: descriptors to order[f]; oq[f]: records to band f
        const int32_t zero = 0;
        koibl_write(d_counter, &zero, 4);
        for (int f = 0; f < F; f++) {
            koibl_pool_setup(d_pool[f], ORD_POOL, ORD_CW);
            koibl_join_setup(d_join[f], ORD_W);
            q[0][f] = koibl_queue_new(g, STREAM_CAP);
            oq[f] = koibl_queue_new(g, STREAM_CAP);
            order_t st = { .pool = d_pool[f], .join = d_join[f], .units = d_groups, .n_groups = n_groups };
            os[f] = koibl_stage_new(g, kvg_order, &st, sizeof st);
            koibl_consume(os[f], q[0][f]);
            // whole records; a queue that crosses cells carries at most
            // KOIBL_BRIDGE_MAX_BATCH words a step
            koibl_produce(os[f], oq[f], band_cell(f) != 0 ? 9 * REC : 18 * REC);
        }
    } else {
        for (int k = 0; k < G; k++)
            for (int f = 0; f < F; f++)
                q[k][f] = koibl_queue_new(g, c->bulk ? (int)popped[k][f] + bound : STREAM_CAP);
    }
    for (int k = 0; k < G; k++) {
        geom_t st = { .scene = d_scene[0], .owner = d_owner[0], .scratch = d_gscratch[k], .seg_bytes = SEG_BYTES, .L = KVG2_L, .tiles_cap = TILES_CAP,
                      .g = (uint32_t)k, .F = (uint32_t)F,
                      .counter = d_counter, .group_start = d_groups, .n_groups = n_groups };
        for (int f = 0; f < F; f++) { st.pool[f] = d_pool[f]; st.join[f] = d_join[f]; st.chunk[f] = -1; }
        gs[k] = koibl_stage_new(g, kvg_geom, &st, sizeof st);
        for (int f = 0; f < F; f++) koibl_produce(gs[k], q[KVG2_ORDER ? 0 : k][f], bound);
    }
    for (int f = 0; f < F; f++) {
        const int c = band_cell(f);
        band_t st = { .scene = d_scene[c], .owner = d_owner[c], .target = d_target[c], .out = d_out[c],
                      .scratch = d_bscratch[f],
                      .rec_words = REC_WORDS, .temp_cap = TEMP_BYTES, .alphas_cap = ALPHA_WORDS, .strips_cap = STRIPS_N,
                      .f = (uint32_t)f, .F = (uint32_t)F };
        bs[f] = koibl_stage_new(g, kvg_band, &st, sizeof st);
        koibl_place(bs[f], c);
        if (KVG2_ORDER) koibl_consume(bs[f], oq[f]);
        else for (int k = 0; k < G; k++) koibl_consume(bs[f], q[k][f]);
    }
    koibl_run_stats rs = koibl_run(g, (koibl_run_opts){ .workers = c->workers, .bulk = c->bulk });

    uint32_t errors = rs.error ? 1000u : 0u, hwm = 0, qsum = 0, words = 0, yields = 0, lines = 0, tiles = 0, thwm = 0;
    uint32_t rec = 0, temp = 0, alphas = 0, strips = 0, starved = 0, ahead = 0;
    for (int k = 0; k < G; k++) {
        geom_t st;
        koibl_state_read(gs[k], &st, sizeof st);
        if (st.error) { errors += 100; koibl_print("geom: error "); koibl_print_u(st.error); koibl_print("\n"); }
        if (st.overflow) { errors += 100; koibl_print("geom: tile buffer overflow\n"); }
        words += st.words; yields += st.yields; lines += st.lines; tiles += st.tiles;
        if (st.tiles_hwm > thwm) thwm = st.tiles_hwm;
        starved += st.starved;
        for (int f = 0; f < F && (!KVG2_ORDER || k == 0); f++) {
            const uint32_t h = koibl_queue_hwm(q[k][f]);
            if (h > hwm) hwm = h;
            qsum += h;
        }
    }
    for (int f = 0; f < F && KVG2_ORDER; f++) {
        order_t st;
        koibl_state_read(os[f], &st, sizeof st);
        if (st.error) { errors += 100; koibl_print("order: error "); koibl_print_u(st.error); koibl_print("\n"); }
        if (st.released != n_groups) errors += 100;
        ahead += st.ahead;
        const uint32_t h = koibl_queue_hwm(oq[f]);
        if (h > hwm) hwm = h;
        qsum += h;
    }
    for (int f = 0; f < F; f++) {
        band_t st;
        koibl_state_read(bs[f], &st, sizeof st);
        if (st.error) errors += 10;
        if (st.overflow) { errors += 100; koibl_print("band: scratch overflow\n"); }
        if (st.rec_hwm > rec) rec = st.rec_hwm;
        if (st.temp_hwm > temp) temp = st.temp_hwm;
        if (st.alphas_hwm > alphas) alphas = st.alphas_hwm;
        if (st.strips_hwm > strips) strips = st.strips_hwm;
        if (!c->bulk) for (int k = 0; k < G; k++) popped[k][f] = st.popped[k];
    }
    const uint32_t bad = bad_rows();
    errors += bad;
    koibl_print(c->bulk ? "bulk   " : "stream "); koibl_print("G="); koibl_print_u((uint64_t)G);
    koibl_print(" F="); koibl_print_u((uint64_t)F); koibl_print(" w="); koibl_print_u((uint64_t)c->workers);
    koibl_print(" L="); koibl_print_u(KVG2_L);
    koibl_print(" cycles="); koibl_print_u(rs.cycles); koibl_print(" steps="); koibl_print_u(rs.steps);
    koibl_print(" yields="); koibl_print_u(yields); koibl_print(" lines="); koibl_print_u(lines);
    koibl_print(" tiles="); koibl_print_u(tiles); koibl_print(" words="); koibl_print_u(words);
    koibl_print(" qhwm="); koibl_print_u(hwm); koibl_print(" qsum="); koibl_print_u(qsum);
    koibl_print(" wtiles="); koibl_print_u(thwm); koibl_print(" rec="); koibl_print_u(rec);
    koibl_print(" temp="); koibl_print_u(temp); koibl_print(" alphas="); koibl_print_u(alphas);
    koibl_print(" strips="); koibl_print_u(strips);
    if (KVG2_ORDER) { koibl_print(" groups="); koibl_print_u(n_groups); koibl_print(" ahead="); koibl_print_u(ahead);
                      koibl_print(" starved="); koibl_print_u(starved); }
    koibl_print(" bad_rows="); koibl_print_u(bad);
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
        koibl_print("kvg2: bad scene\n");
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
    const uint32_t gbytes = SEG_BYTES + align16((uint32_t)sizeof(window) + KVG2_L * (uint32_t)sizeof(kvg__line)) +
                            TILES_CAP * (uint32_t)sizeof(kvg__tile);
    for (int k = 0; k < MAX_G; k++) {
        d_gscratch[k] = koibl_alloc(gbytes);
    }
    for (int f = 0; f < MAX_F; f++) {      // in the cell band f runs in
        d_bscratch[f] = koibl_alloc_in(band_cell(f), 4u * REC_WORDS + TEMP_BYTES + 4u * ALPHA_WORDS + STRIPS_N * (uint32_t)sizeof(kvg__strip));
    }
    if (KVG2_ORDER) {
        d_counter = koibl_alloc(32);
        d_groups = koibl_alloc(KVG2_CURVES ? 16u * MAX_UNITS : hd->draws_n * 4u + 4u);
        for (int f = 0; f < MAX_F; f++) {
            d_pool[f] = koibl_alloc(koibl_pool_bytes(ORD_POOL, ORD_CW));
            d_join[f] = koibl_alloc(koibl_cjoin_bytes(ORD_W));
        }
        build_groups();
    }
    koibl_print("kvg2: "); koibl_print_u(hd->width); koibl_print("x"); koibl_print_u(hd->height);
    koibl_print(" draws="); koibl_print_u(hd->draws_n); koibl_print(" strips="); koibl_print_u(hd->strips_n);
    koibl_print(" alphas="); koibl_print_u(hd->alphas_n); koibl_print(" cells="); koibl_print_u((uint64_t)n_cells); koibl_print("\n");
    int bad = 0;
    for (unsigned i = 0; i < sizeof configs / sizeof configs[0]; i++)
        if (!(KVG2_ORDER && configs[i].bulk))   // ordered: streaming only
            bad += run(&configs[i], KVG_PNG && i == 0);
    koibl_print(bad ? "kvg2: FAIL\n" : "kvg2: PASS\n");
    koibl_exit(bad);
}
