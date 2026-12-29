// The encoded scene as kvg-tool exports it and the koibl program reads it
// (docs/planning/milestone3.md 4.3). One blob of 32-bit words; every offset
// is in words from the blob's start. Only u32s and floats, so x86, BlackParrot
// and the tiles see the same layout.
#ifndef KVG_SCENE_H
#define KVG_SCENE_H
#include <stdint.h>

#define KVGS_MAGIC 0x6b767331u     // "kvs1"
#define KVGS_INFO_WORDS 24         // sizeof(kvg__frame_info) / 4, checked on both sides

typedef struct {
    uint32_t magic, words, width, height;
    uint32_t draws_n, batches_n, paths_n, strips_n;   // strips_n, alphas_n: the CPU backend's totals
    float clear[4];                // the target's clear color (premultiplied)
    uint32_t draws_off;            // kvgs_draw[draws_n]
    uint32_t batches_off;          // kvgs_batch[batches_n]
    uint32_t row_crc_off;          // u32[height]: CRC-32 of each RGBA8 row of the reference
    uint32_t alphas_n;             // alpha words (4 rows of a column each)
} kvgs_header;

// A batch: the arrays the CPU backend's batch job reads (kvg__cpu_batch,
// koivg.h:3705), plus the tag scans kvg__cpu_batch_draws starts with
// (koivg.h:45207-45235), done by kvg-tool.
typedef struct {
    uint32_t first_draw, draws_n, tags_n, points_n;
    uint32_t paths_n, transforms_n, stroke_base, styles_n;
    uint32_t seed[5], _pad[3];     // kvg__coverage_monoid
    uint32_t info[KVGS_INFO_WORDS];// kvg__frame_info
    // offsets
    uint32_t tag_words, coverage_words, points, draw_tags;
    uint32_t trims, transforms, styles, path_monoids;
    uint32_t coverage_monoids, entries, path_first, _pad2;
} kvgs_batch;

#define KVGS_DRAW_PATH 1u          // has path coverage (else: nothing to draw)
#define KVGS_DRAW_SKIP 2u          // fully transparent: binned nowhere (koivg.h:45695)

typedef struct {
    uint32_t batch;                // its batch
    uint32_t local;                // its index in the batch
    uint32_t path;                 // its path, numbered over the frame (fill and stroke share one)
    uint32_t flags;                // KVGS_DRAW_*
    float color[4];                // premultiplied solid color (kvg__cpu_paint_eval)
} kvgs_draw;

// CRC-32 (IEEE, reflected), for the reference rows
static inline uint32_t kvgs_crc32(uint32_t crc, const uint8_t *p, uint32_t n) {
    crc = ~crc;
    while (n--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

#endif
