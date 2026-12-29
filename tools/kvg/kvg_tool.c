// kvg-tool: koivg on x86 for koibl's M3 (docs/planning/milestone3.md 3.1).
//
//   kvg-tool scene NAME W H OUTDIR   the scene on koivg's CPU backend: the
//                                    reference image (PNG, raw RGBA8, raw
//                                    float target), the encoded scene for the
//                                    koibl program (blob and C header), sizes
//   kvg-tool gpu NAME W H            the same scene on koivg's Vulkan backend
//                                    (the RTX 2080 SUPER): buffer high-water marks
//
// Scenes are named shapes-N: N random closed paths, filled and sometimes
// stroked, seeded by N and the size.
//
// This is the one translation unit that holds koivg's implementation (it
// reads the CPU backend's batches, which are internal), so it is slow to
// compile (about 25 s).
#define HWDS_IMPLEMENTATION
#define MEMS_IMPLEMENTATION
#define WINDZ_IMPLEMENTATION
#define SCRIPZ_IMPLEMENTATION
#define HWRP_IMPLEMENTATION
#define HWOTF_IMPLEMENTATION
#define KOIVG_IMPLEMENTATION
/* The reference uses the device's float libm: kvgm.c overrides sinf & co. */
#include "koivg.h"
#include "../../tests/kvg/kvg_scene.h"
#include "../../tests/kvg/png.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef char kvgs_info_check[sizeof(kvg__frame_info) == KVGS_INFO_WORDS * 4 ? 1 : -1];
typedef char kvgs_seed_check[sizeof(kvg__coverage_monoid) == 5 * 4 ? 1 : -1];

#define CHECK(x) do { kvg_result r_ = (x); if (r_ != kvg_ok) { fprintf(stderr, "%s:%d: %s -> %u\n", __FILE__, __LINE__, #x, r_); exit(1); } } while (0)
#define DIE(...) do { fprintf(stderr, "kvg-tool: " __VA_ARGS__); fputc('\n', stderr); exit(1); } while (0)

/* ------------------------------------------------------------ the scene */

static uint32_t rng;
static float frand(void) {
    rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
    return (float)(rng >> 8) * (1.0f / 16777216.0f);
}

static const kvg_color CLEAR = { { 1.0f, 1.0f, 1.0f, 1.0f } };

// skew: every fourth shape is big (a larger radius and 96 points), so work
// per path is uneven and a split by path mod 4 puts every big one on the
// same instance (docs/research/r15-ordered-queues.md, load balance).
static void scene_generate(int n, int w, int h, int skew) {
    rng = 0x9e3779b9u ^ ((uint32_t)n * 2654435761u) ^ ((uint32_t)w * 40503u + (uint32_t)h) ^ (skew ? 0x5bd1e995u : 0u);
    const float size = (float)(w < h ? w : h);
    for (int i = 0; i < n; i++) {
        const int big = skew && i % 4 == 0;
        const float cx = frand() * w, cy = frand() * h;
        const float r = (big ? 0.2f + 0.2f * frand() : 0.03f + 0.15f * frand()) * size;
        const int k = big ? 96 : 3 + (int)(frand() * 6.0f);
        const float a0 = frand() * 6.2831853f;
        CHECK(kvg_set_fill(frand() < 0.3f ? kvg_fill_even_odd : kvg_fill_non_zero));
        CHECK(kvg_set_fill_color((kvg_color){ { frand(), frand(), frand(), 0.4f + 0.6f * frand() } }));
        if (frand() < 0.25f) {
            CHECK(kvg_set_stroke(&(kvg_stroke){ .width = 1.0f + 5.0f * frand(), .join = (kvg_join)(rng % 3u),
                                               .miter_limit = 4.0f, .start_cap = kvg_cap_butt, .end_cap = kvg_cap_butt }));
            CHECK(kvg_set_stroke_color((kvg_color){ { 0.3f * frand(), 0.3f * frand(), 0.3f * frand(), 1.0f } }));
        } else {
            CHECK(kvg_set_stroke(&(kvg_stroke){ .width = 0.0f }));
        }
        CHECK(kvg_begin_path());
        // a star-ish loop: k points at alternating radii, joined by curves
        float px = cx + r * cosf(a0), py = cy + r * sinf(a0);
        CHECK(kvg_move_to(px, py));
        for (int j = 1; j <= k; j++) {
            const float a = a0 + 6.2831853f * (float)j / (float)k;
            const float rr = j == k ? r : r * (0.5f + 0.6f * frand());
            const float x = cx + rr * cosf(a), y = cy + rr * sinf(a);
            const float bend = (frand() - 0.5f) * r;
            const float mx = 0.5f * (px + x) + bend * -sinf(a), my = 0.5f * (py + y) + bend * cosf(a);
            const float kind = frand();
            if (kind < 0.4f) CHECK(kvg_cubic_to(mx + 0.3f * bend, my - 0.3f * bend, mx - 0.3f * bend, my + 0.3f * bend, x, y));
            else if (kind < 0.8f) CHECK(kvg_quad_to(mx, my, x, y));
            else CHECK(kvg_line_to(x, y));
            px = x; py = y;
        }
        CHECK(kvg_end_path());
    }
}

static int scene_count(const char *name) {
    int n;
    if ((sscanf(name, "shapes-%d", &n) != 1 && sscanf(name, "skew-%d", &n) != 1) || n < 0)
        DIE("unknown scene %s (want shapes-N or skew-N)", name);
    return n;
}
static int scene_skew(const char *name) { return strncmp(name, "skew-", 5) == 0; }

static kvg_api *api_init(int w, int h, kvg_backend backend) {
    kvg_options o = { 0 };
    kvg_options_init(&o);
    o.backend = backend;
    o.overflow_policy = kvg_overflow_policy_rerun;
    o.max_dimensions = (kvg_point_u16){ (kvg_u16)w, (kvg_u16)h };
    o.cpu_frame_capacity = (kvg_size)256 << 20;
    kvg_api *api;
    CHECK(kvg_api_init_alloc(&api, &o, &mems_system_allocator));
    kvg_set_api(api);
    CHECK(kvg_set_viewport(0, 0, (kvg_u32)w, (kvg_u32)h));
    return api;
}

static void render(const char *name, int w, int h) {
    CHECK(kvg_clear(CLEAR));
    CHECK(kvg_begin_frame());
    scene_generate(scene_count(name), w, h, scene_skew(name));
    CHECK(kvg_end_frame());
}

/* ------------------------------------------------------------ files */

static void put_file(void *ctx, const uint8_t *p, uint32_t n) { fwrite(p, 1, n, (FILE *)ctx); }

static FILE *open_out(const char *dir, const char *name, const char *ext) {
    char path[1024];
    snprintf(path, sizeof path, "%s/%s%s", dir, name, ext);
    FILE *f = fopen(path, "wb");
    if (!f) DIE("can't write %s", path);
    return f;
}

/* ------------------------------------------------------------ the blob */

typedef struct { uint32_t *w; uint32_t n, cap; } blob;

static uint32_t blob_put(blob *b, const void *p, size_t bytes) {
    const uint32_t words = (uint32_t)((bytes + 3) / 4), at = b->n;
    while (b->n + words > b->cap) { b->cap = b->cap ? 2 * b->cap : 1024; b->w = realloc(b->w, b->cap * 4u); }
    memset(b->w + at, 0, words * 4u);
    if (p) memcpy(b->w + at, p, bytes);
    b->n += words;
    return at;
}

// Exports what the device needs, and checks the scene is within M3's scope
// (docs/research/r11-koivg-cpu-backend.md, feature scope).
static void export_scene(kvg_api *api, blob *out, int w, int h, uint32_t *stats) {
    kvg__cpu *const cpu = &api->cpu;
    uint32_t batches_n = 0, draws_n = (uint32_t)api->encoder.draw_tags.len;
    for (kvg__cpu_batch *b = cpu->batches; b; b = b->next) batches_n++;
    if (batches_n == 0) DIE("no batches");
    if (api->encoder.projected != KVG_NULL) DIE("projections are out of scope");

    // paints, as the CPU backend decodes them for fine (koivg.h:44917-44950)
    kvg__cpu_frame f = { 0 };
    CHECK(kvg__cpu_write_draws(api, &f));
    CHECK(kvg__cpu_paints(api, &f));

    kvgs_header hd = { .magic = KVGS_MAGIC, .width = (uint32_t)w, .height = (uint32_t)h,
                       .draws_n = draws_n, .batches_n = batches_n };
    memcpy(hd.clear, cpu->clear_color.c, sizeof hd.clear);
    blob_put(out, &hd, sizeof hd);
    const uint32_t draws_at = blob_put(out, NULL, draws_n * sizeof(kvgs_draw));
    const uint32_t batches_at = blob_put(out, NULL, batches_n * sizeof(kvgs_batch));
    const uint32_t crc_at = blob_put(out, NULL, (uint32_t)h * 4u);

    uint32_t bi = 0, path_base = 0, strips = 0, alphas = 0;
    for (kvg__cpu_batch *b = cpu->batches; b; b = b->next, bi++) {
        kvgs_batch kb = { .first_draw = b->first_draw, .draws_n = b->draws_n, .tags_n = b->tags_n,
                          .points_n = b->points_n, .paths_n = b->paths_n, .transforms_n = b->transforms_n,
                          .stroke_base = b->stroke_base };
        memcpy(kb.seed, &b->seed, sizeof kb.seed);
        memcpy(kb.info, &b->info, sizeof kb.info);
        if (b->projections != KVG_NULL) DIE("projections are out of scope");
        strips += b->strips_n;
        alphas += b->alphas_n;

        // the tag scans: kvg__cpu_batch_draws' first part (koivg.h:45207-45235)
        const uint32_t tag_words_n = (b->tags_n + 3u) / 4u, coverage_words_n = (b->draws_n + 3u) / 4u;
        kvg__path_monoid *pm = calloc(tag_words_n + 1, sizeof *pm);
        kvg__coverage_monoid *cm = calloc(coverage_words_n + 1, sizeof *cm);
        kvg__path_entry *entries = malloc((b->paths_n + 1) * sizeof *entries);
        uint32_t *path_first = calloc(b->paths_n + 1, 4);
        kvg__path_tag_prefix_sum_sequential(b->tag_words, pm, tag_words_n);
        kvg__coverage_tag_prefix_sum_sequential(b->coverage_words, cm, coverage_words_n);
        for (uint32_t i = 0; i < coverage_words_n; i++) cm[i] = kvg__coverage_monoid_combine(b->seed, cm[i]);
        memset(entries, 0xff, (b->paths_n + 1) * sizeof *entries);
        for (uint32_t d = 0; d < b->draws_n; d++) kvg__flatten_path_entries_at(b->coverage_words, cm, entries, b->draws_n, b->paths_n, d);
        uint32_t p = 0;
        for (uint32_t t = 0; t < b->tags_n; t++)
            if ((kvg__tag_byte(b->tag_words, t) & kvg__path_tag_path) != 0u && p < b->paths_n) path_first[p++] = t;
        for (; p <= b->paths_n; p++) path_first[p] = b->tags_n;

        // the styles: how many (fills then strokes; koivg.h:44793-44795)
        uint32_t styles_n = 0;
        for (uint32_t d = 0; d < b->draws_n; d++) {
            const kvg__coverage_monoid m = kvg__coverage_tag_prefix_tag_monoid_inclusive(b->coverage_words, cm, d);
            const uint32_t s = b->stroke_base + m.stroke_style_index;
            if (m.fill_style_index > styles_n) styles_n = m.fill_style_index;
            if (s > styles_n) styles_n = s;
        }
        kb.styles_n = styles_n + 1;

        kb.tag_words = blob_put(out, b->tag_words, tag_words_n * 4u);
        kb.coverage_words = blob_put(out, b->coverage_words, coverage_words_n * 4u);
        kb.points = blob_put(out, b->points, b->points_n * sizeof(kvg_point));
        kb.draw_tags = blob_put(out, b->draw_tags, b->draws_n * 4u);
        kb.trims = blob_put(out, b->trims, b->draws_n * sizeof(kvg__bbox));
        kb.transforms = blob_put(out, b->transforms, b->transforms_n * sizeof(kvg_transform));
        kb.styles = blob_put(out, b->styles, kb.styles_n * sizeof(kvg__style));
        kb.path_monoids = blob_put(out, pm, tag_words_n * sizeof *pm);
        kb.coverage_monoids = blob_put(out, cm, coverage_words_n * sizeof *cm);
        kb.entries = blob_put(out, entries, b->paths_n * sizeof *entries);
        kb.path_first = blob_put(out, path_first, (b->paths_n + 1) * 4u);
        memcpy(out->w + batches_at + bi * (sizeof(kvgs_batch) / 4), &kb, sizeof kb);

        // the draws
        for (uint32_t d = 0; d < b->draws_n; d++) {
            const uint32_t g = b->first_draw + d;
            const uint32_t tag = kvg__tag_byte(b->coverage_words, d);
            const uint32_t kind = tag & kvg__coverage_tag_kind_mask;
            const uint32_t dkind = b->draw_tags[d] & kvg__draw_tag_kind_mask;
            const kvg__bbox t = b->trims[d];
            kvgs_draw kd = { .batch = bi, .local = d };
            if (dkind != kvg__draw_tag_solid) DIE("draw %u: kind %u is out of scope (solid only)", g, dkind);
            if (kind != kvg__coverage_tag_path && kind != kvg__coverage_tag_none) DIE("draw %u: coverage %u is out of scope", g, kind);
            if (t.x0 != -0x40000000 || t.y0 != -0x40000000 || t.x1 != 0x40000000 || t.y1 != 0x40000000) DIE("draw %u: clips are out of scope", g);
            const koi_u32_4 t0 = f.paints[(kvg_size)g * KVG__PAINT_TEXELS];
            if ((t0.x & KVG__PAINT_KIND_MASK) != KVG__PAINT_SOLID || (t0.x & KVG__PAINT_HDR) || (t0.x & KVG__PAINT_MIX_MASK))
                DIE("draw %u: paint 0x%x is out of scope", g, t0.x);
            const koi_f32_4 c = kvg__cpu_paint_eval(KVG_NULL, t0.x, t0.y, koi_f32_2_make(0.0f, 0.0f));
            kd.color[0] = c.x; kd.color[1] = c.y; kd.color[2] = c.z; kd.color[3] = c.w;
            if (kind == kvg__coverage_tag_path) {
                kd.flags |= KVGS_DRAW_PATH;
                kd.path = path_base + kvg__coverage_tag_prefix_tag_monoid_inclusive(b->coverage_words, cm, d).path_index - 1u;
            } else kd.path = path_base;
            if (kvg__paint_color(t0).w == 0.0f) kd.flags |= KVGS_DRAW_SKIP;
            memcpy(out->w + draws_at + g * (sizeof(kvgs_draw) / 4), &kd, sizeof kd);
        }
        path_base += b->paths_n;
        free(pm); free(cm); free(entries); free(path_first);
    }
    kvgs_header *ph = (kvgs_header *)out->w;
    ph->paths_n = path_base;
    ph->draws_off = draws_at;
    ph->batches_off = batches_at;
    ph->row_crc_off = crc_at;
    ph->strips_n = strips;
    ph->alphas_n = alphas;
    stats[0] = batches_n; stats[1] = draws_n; stats[2] = path_base; stats[3] = strips; stats[4] = alphas;
}

static int cmd_scene(const char *name, int w, int h, const char *dir) {
    kvg_api *api = api_init(w, h, kvg_backend_cpu);
    render(name, w, h);

    // the reference: float target, then RGBA8 as kvg_encode writes it (sRGB, dithered)
    kvg_pixels px;
    CHECK(kvg_get_target_pixels(&px));
    FILE *ff = open_out(dir, name, ".ref.f32");
    for (int y = 0; y < h; y++) fwrite(px.data + (size_t)y * px.stride, 4, (size_t)w * 4, ff);
    fclose(ff);
    uint8_t *rgba = malloc((size_t)w * h * 4);
    CHECK(kvg_encode(&(kvg_texture){ .cpu = &(kvg_cpu_texture){ .pixels = rgba, .format = kvg_pixel_format_rgba8,
                                                                .width = (kvg_u32)w, .height = (kvg_u32)h } },
                     kvg_encoding_srgb));
    FILE *fr = open_out(dir, name, ".ref.rgba");
    fwrite(rgba, 4, (size_t)w * h, fr);
    fclose(fr);
    FILE *fp = open_out(dir, name, ".ref.png");
    png_write(rgba, (uint32_t)w, (uint32_t)h, put_file, fp);
    fclose(fp);

    blob b = { 0 };
    uint32_t st[5];
    export_scene(api, &b, w, h, st);
    kvgs_header *hd = (kvgs_header *)b.w;
    for (int y = 0; y < h; y++) b.w[hd->row_crc_off + y] = kvgs_crc32(0, rgba + (size_t)y * w * 4, (uint32_t)w * 4);
    hd->words = b.n;
    FILE *fb = open_out(dir, name, ".scene.bin");
    fwrite(b.w, 4, b.n, fb);
    fclose(fb);
    FILE *fh = open_out(dir, name, ".scene.h");
    fprintf(fh, "// %s, %dx%d: generated by tools/kvg/kvg_tool.c (kvg-tool scene)\n", name, w, h);
    fprintf(fh, "static const uint32_t kvg_scene_words = %u;\nstatic const uint32_t kvg_scene_blob[%u] = {\n", b.n, b.n);
    for (uint32_t i = 0; i < b.n; i++) fprintf(fh, "0x%08x,%s", b.w[i], i % 8 == 7 ? "\n" : "");
    fprintf(fh, "\n};\n");
    fclose(fh);

    printf("scene %s %dx%d: batches=%u draws=%u paths=%u strips=%u alpha_words=%u blob_words=%u arena_bytes=%zu\n",
           name, w, h, st[0], st[1], st[2], st[3], st[4], b.n, (size_t)api->cpu.arena_used);
    return 0;
}

/* ------------------------------------------------------------ GPU */

static size_t dsize(koi_dptr(void) p) {
    size_t n = 0;
    if (p && koi_get_size(p, &n) != KOI_SUCCESS) n = 0;
    return n;
}

static int cmd_gpu(const char *name, int w, int h) {
    koi_context *ctx;
    koi_backend backends[] = { KOI_BACKEND_VULKAN, KOI_BACKEND_NONE };
    if (koi_init(backends, &ctx) != KOI_SUCCESS) DIE("no Vulkan device");
    kvg_api *api = api_init(w, h, kvg_backend_default);
    if (kvg_get_backend() != kvg_backend_koi) DIE("not on the koi backend");
    render(name, w, h);
    kvg__bump bump;
    CHECK(kvg__device_read_bump(&api->device, &bump));
    kvg_frame_stats fs;
    CHECK(kvg_get_frame_stats(&fs));
    const kvg__frame_buffers *fb = &api->device.buffers;
    printf("gpu %s %dx%d: runs=%u failed=%u lines=%u tiles=%u strips=%u locations=%u ptcl=%u table=%u blend=%u\n",
           name, w, h, fs.runs, bump.failed, bump.lines, bump.tiles, bump.strips, bump.locations, bump.ptcl, bump.table, bump.blend);
    printf("gpu %s used_bytes: lines=%zu tiles=%zu strips=%zu alphas=%zu ptcl=%zu\n", name,
           (size_t)bump.lines * sizeof(kvg__line), (size_t)bump.tiles * sizeof(kvg__tile),
           (size_t)bump.strips * sizeof(kvg__strip), (size_t)bump.locations * 16u, (size_t)bump.ptcl * 4u);
    printf("gpu %s capacity_bytes: lines=%zu tiles=%zu strips=%zu ptcl=%zu segments=%zu sorted_tiles=%zu tiles_scratch=%zu segsort_pool=%zu strip_pool=%zu\n", name,
           dsize(fb->lines), dsize(fb->tiles), dsize(fb->strips), dsize(fb->ptcl), dsize(fb->segments),
           dsize(fb->sorted_tiles), dsize(fb->tiles_scratch), dsize(fb->segsort_pool), dsize(fb->strip_pool));
    return 0;
}

int main(int argc, char **argv) {
    if (argc >= 5 && !strcmp(argv[1], "gpu")) return cmd_gpu(argv[2], atoi(argv[3]), atoi(argv[4]));
    if (argc >= 6 && !strcmp(argv[1], "scene")) return cmd_scene(argv[2], atoi(argv[3]), atoi(argv[4]), argv[5]);
    fprintf(stderr, "usage: kvg-tool scene NAME W H OUTDIR | kvg-tool gpu NAME W H\n");
    return 2;
}
