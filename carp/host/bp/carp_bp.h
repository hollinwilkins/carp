// carp host side on BlackParrot (docs/planning/milestone1.md, P6).
//
// BlackParrot reaches the tiles with uncached loads and stores. A physical
// address with its top two bits 0b11 becomes a manycore packet to a compute
// tile (bp_me_manycore_mmio.sv:231, 143-146):
//   bits [2, 18)   word EPA in the tile (the tile's local byte address >> 2)
//   bits [18, 25)  global x
//   bits [25, 32)  global y
// bp_pma.sv makes such addresses uncached. Only 32-bit accesses are useful:
// one packet carries one word.
//
// Tiles cannot store into BlackParrot's bridge scratchpad: an incoming
// packet's EPA keeps 12 address bits per device (bp_me_manycore_mmio.sv:
// 316-319, 345-353), and the scratchpad is at bridge offset 0x1000
// (bp_me_manycore_bridge.sv:46). So completion is signalled the other way:
// a tile writes a word in its own memory, and BlackParrot polls it.
#ifndef CARP_BP_H
#define CARP_BP_H

#include <stdint.h>
#include "bp_utils.h"

// Tile (0, 0)'s global coordinates (bsg_bladerunner_pkg.sv:57-58,
// bsg_machine_origin_coord_{x,y}_gp).
#ifndef CARP_BP_ORIGIN_X
#define CARP_BP_ORIGIN_X 2
#endif
#ifndef CARP_BP_ORIGIN_Y
#define CARP_BP_ORIGIN_Y 2
#endif

#define CARP_BP_MMIO_TILE (3ull << 38)

// A pointer to the word at byte address `local` in tile (x, y)'s memory
// (x, y relative to the tile group origin).
static inline volatile uint32_t *carp_bp_tile_ptr(int x, int y, uint32_t local) {
    uint64_t a = CARP_BP_MMIO_TILE
               | ((uint64_t)(CARP_BP_ORIGIN_Y + y) << 25)
               | ((uint64_t)(CARP_BP_ORIGIN_X + x) << 18)
               | (local & 0x3fffcu);
    return (volatile uint32_t *)(uintptr_t)a;
}

// A pointer to the word at manycore DRAM address `eva` (bit 31 set, e.g. the
// carp heap at 0x81800000), through the vcache window: top bits 0b10, word
// EPA in bits [2, 29), vcache x in [29, 36), and bit 36 selecting the south
// vcache row (bp_me_manycore_mmio.sv:149-155). The EPA and vcache follow the
// tiles' own hash with IPOLY off (bsg_manycore_dram_hash_function.sv): bit 5
// picks the column, bit 6 north (0) or south (1), and the word EPA is
// {eva[30:7], eva[4:2]}. Loads and stores go to the same vcache lines the
// tiles use, so they are coherent with the tiles; BlackParrot's own caches
// are not involved.
static inline volatile uint32_t *carp_bp_dram_ptr(uint32_t eva) {
    uint64_t epa = ((uint64_t)((eva >> 7) & 0xffffffu) << 3) | ((eva >> 2) & 7u);
    uint64_t a = (2ull << 38)
               | ((uint64_t)((eva >> 6) & 1u) << 36)
               | ((uint64_t)(CARP_BP_ORIGIN_X + ((eva >> 5) & 1u)) << 29)
               | (epa << 2);
    return (volatile uint32_t *)(uintptr_t)a;
}
static inline void carp_bp_dram_write(uint32_t eva, const uint32_t *src, uint32_t words) {
    for (uint32_t i = 0; i < words; i++) *carp_bp_dram_ptr(eva + 4 * i) = src[i];
}
static inline void carp_bp_dram_read(uint32_t eva, uint32_t *dst, uint32_t words) {
    for (uint32_t i = 0; i < words; i++) dst[i] = *carp_bp_dram_ptr(eva + 4 * i);
}

static inline void carp_bp_store(int x, int y, uint32_t local, uint32_t v) {
    *carp_bp_tile_ptr(x, y, local) = v;
}
static inline uint32_t carp_bp_load(int x, int y, uint32_t local) {
    return *carp_bp_tile_ptr(x, y, local);
}
// BlackParrot and the manycore share one clock (bsg_hammerblade.sv: both
// take clk_i), so cycle counts are manycore cycles.
static inline uint64_t carp_bp_cycles(void) {
    uint64_t c;
    __asm__ __volatile__("rdcycle %0" : "=r"(c));
    return c;
}
static inline void carp_bp_fence(void) { __asm__ __volatile__("fence" ::: "memory"); }

// Poll a tile word until it equals `want`; returns the number of loads.
static inline uint32_t carp_bp_wait_eq(int x, int y, uint32_t local, uint32_t want) {
    uint32_t n = 1;
    while (carp_bp_load(x, y, local) != want) n++;
    return n;
}

// Printing without printf: through BlackParrot's putchar (host EPA 0x1000).
static inline void carp_bp_puts(const char *s) { while (*s) bp_cprint(*s++); }
static inline void carp_bp_putu(uint64_t v) {
    char b[24]; int i = 0;
    do { b[i++] = '0' + v % 10; v /= 10; } while (v);
    while (i) bp_cprint(b[--i]);
}
static inline void carp_bp_putx(uint32_t v) {
    carp_bp_puts("0x");
    for (int s = 28; s >= 0; s -= 4) bp_hprint((v >> s) & 0xf);
}
// v / d with two decimals
static inline void carp_bp_putfix(uint64_t v, uint64_t d) {
    uint64_t c = (v * 100 + d / 2) / d;
    carp_bp_putu(c / 100); bp_cprint('.');
    bp_cprint('0' + (c / 10) % 10); bp_cprint('0' + c % 10);
}

#endif
