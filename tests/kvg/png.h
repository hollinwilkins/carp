// A minimal PNG writer: RGBA8, no filtering, stored (uncompressed) deflate
// blocks. Small enough for BlackParrot; kvg-tool uses it too, so both sides
// write the same bytes for the same pixels.
//
// png_write(pixels, w, h, put, ctx) calls put(ctx, bytes, n) with the file
// in order.
#ifndef KVG_PNG_H
#define KVG_PNG_H
#include <stdint.h>

typedef void (*png_put_fn)(void *ctx, const uint8_t *p, uint32_t n);

typedef struct {
    png_put_fn put;
    void *ctx;
    uint32_t crc;                   // running CRC of the current chunk
} png__out;

static uint32_t png__crc_update(uint32_t crc, const uint8_t *p, uint32_t n) {
    while (n--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return crc;
}
static void png__raw(png__out *o, const uint8_t *p, uint32_t n) { o->put(o->ctx, p, n); }
static void png__u32be(uint8_t *b, uint32_t v) { b[0] = v >> 24; b[1] = v >> 16; b[2] = v >> 8; b[3] = v; }
static void png__chunk_begin(png__out *o, const char *type, uint32_t len) {
    uint8_t b[8];
    png__u32be(b, len);
    for (int i = 0; i < 4; i++) b[4 + i] = (uint8_t)type[i];
    png__raw(o, b, 8);
    o->crc = png__crc_update(0xffffffffu, b + 4, 4);
}
static void png__chunk_data(png__out *o, const uint8_t *p, uint32_t n) {
    o->crc = png__crc_update(o->crc, p, n);
    png__raw(o, p, n);
}
static void png__chunk_end(png__out *o) {
    uint8_t b[4];
    png__u32be(b, ~o->crc);
    png__raw(o, b, 4);
}

// row(row_ctx, y): row y's w RGBA8 texels (BlackParrot reads one row at a
// time from the device: its heap is too small for the image)
typedef const uint8_t *(*png_row_fn)(void *row_ctx, uint32_t y);

static void png_write_rows(png_row_fn row_of, void *row_ctx, uint32_t w, uint32_t h, png_put_fn put, void *ctx) {
    static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
    png__out o = { put, ctx, 0 };
    png__raw(&o, sig, 8);
    uint8_t ihdr[13];
    png__u32be(ihdr, w);
    png__u32be(ihdr + 4, h);
    ihdr[8] = 8; ihdr[9] = 6; ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;   // 8-bit RGBA
    png__chunk_begin(&o, "IHDR", 13);
    png__chunk_data(&o, ihdr, 13);
    png__chunk_end(&o);

    // zlib stream: header, stored blocks of at most one row each, adler32
    const uint32_t row = 1 + 4 * w;                 // filter byte + pixels
    if (row > 65535u) return;                        // a row must fit one stored block
    const uint32_t len = 2 + h * (5 + row) + 4;
    png__chunk_begin(&o, "IDAT", len);
    const uint8_t zh[2] = { 0x78, 0x01 };
    png__chunk_data(&o, zh, 2);
    uint32_t a = 1, b = 0;
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t hd[5] = { (uint8_t)(y + 1 == h), (uint8_t)row, (uint8_t)(row >> 8),
                                (uint8_t)~row, (uint8_t)(~row >> 8) };
        png__chunk_data(&o, hd, 5);
        const uint8_t filter = 0;
        png__chunk_data(&o, &filter, 1);
        b = (b + a) % 65521u;                        // adler32 of the filter byte (0)
        const uint8_t *p = row_of(row_ctx, y);
        png__chunk_data(&o, p, 4 * w);
        for (uint32_t i = 0; i < 4 * w; i++) { a = (a + p[i]) % 65521u; b = (b + a) % 65521u; }
    }
    uint8_t ad[4];
    png__u32be(ad, (b << 16) | a);
    png__chunk_data(&o, ad, 4);
    png__chunk_end(&o);
    png__chunk_begin(&o, "IEND", 0);
    png__chunk_end(&o);
}

typedef struct { const uint8_t *pixels; uint32_t w; } png__image;
static const uint8_t *png__image_row(void *c, uint32_t y) {
    const png__image *im = (const png__image *)c;
    return im->pixels + (uint64_t)y * 4 * im->w;
}

// pixels: h rows of w RGBA8 texels, tightly packed
static void png_write(const uint8_t *pixels, uint32_t w, uint32_t h, png_put_fn put, void *ctx) {
    png__image im = { pixels, w };
    png_write_rows(png__image_row, &im, w, h, put, ctx);
}

#endif
