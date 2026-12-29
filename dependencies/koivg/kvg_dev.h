// kvg_dev.h: the part of koivg's CPU backend that carp's stages run
// (docs/planning/milestone3.md). It compiles for the tiles (RV32IMAF), for
// BlackParrot (RV64) and for x86.
//
// The code itself is in kvg_dev_gen.h, extracted from koivg.h by
// tools/kvg/extract.py (each item cites its koivg.h line). This file supplies
// what koivg.h gets from elsewhere:
//   - the koi.h vector types and helpers it uses (koi.h:678-860, the plain C
//     versions at koi.h:742-760);
//   - single-threaded stand-ins for the C11 atomics on its bump counters (the
//     CPU backend uses them from one thread; a carp step is one thread too);
//   - an incomplete kvg__cpu, which kvg__cpu_batch points to but the stages
//     never use.
#ifndef KVG_DEV_H
#define KVG_DEV_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <math.h>
/* Same float libm on tiles, BlackParrot and the x86 reference. */
#define KVG_MATH_REPLACE
#include "kvg_math.h"
/* fminf and fmaxf as the F extension's fmin.s and fmax.s. The tiles' GCC 9.2
   lowers neither (it calls newlib's, which calls __fpclassifyf twice: kvg2's
   encode was ~40% clamps; bringup.md B19). The instructions return the
   other operand for one NaN, as C does; for (+0, -0) they order -0 below +0
   where newlib returns its second operand. Every use here clamps or bounds,
   and the rows' CRCs check it. */
#if defined(__riscv) && defined(__riscv_flen)
static inline float kvgm_fminf(float a, float b) { float r; __asm__("fmin.s %0, %1, %2" : "=f"(r) : "f"(a), "f"(b)); return r; }
static inline float kvgm_fmaxf(float a, float b) { float r; __asm__("fmax.s %0, %1, %2" : "=f"(r) : "f"(a), "f"(b)); return r; }
#define fminf kvgm_fminf
#define fmaxf kvgm_fmaxf
#endif

/* ------------------------------------------------------------ koivg.h:15-60 */

#define kvg_size size_t
#define kvg_ptr uintptr_t
#define kvg_u8 uint8_t
#define kvg_u16 uint16_t
#define kvg_u32 unsigned   /* koivg.h:87; uint32_t is unsigned long on RV32 newlib */
#define kvg_u64 uint64_t
#define kvg_i8 int8_t
#define kvg_i16 int16_t
#define kvg_i32 int
#define kvg_bool bool
#define kvg_true true
#define kvg_false false
#define KVG_NULL NULL
#define KVG_MIN(a, b) ((a) < (b) ? (a) : (b))
#define KVG_MAX(a, b) ((a) > (b) ? (a) : (b))
#define KVG_MEMCPY memcpy
#define KVG_MEMSET memset

/* ------------------------------------------------------------ koi.h subset */

/* koi.h:2723: address-space qualifiers, empty off the GPU */
#define __arena__

typedef struct koi_f32_2 { _Alignas(8) float x; float y; } koi_f32_2;
typedef struct koi_f32_3 { _Alignas(16) float x; float y, z; } koi_f32_3;
typedef struct koi_f32_4 { _Alignas(16) float x; float y, z, w; } koi_f32_4;
typedef struct koi_i32_2 { _Alignas(8) int x; int y; } koi_i32_2;
typedef struct koi_u32_2 { _Alignas(8) unsigned x; unsigned y; } koi_u32_2;
typedef struct koi_u32_4 { _Alignas(16) unsigned x; unsigned y, z, w; } koi_u32_4;

static inline koi_f32_2 koi_f32_2_make(float x, float y) { koi_f32_2 r = {x, y}; return r; }
static inline koi_f32_2 koi_f32_2_add(koi_f32_2 a, koi_f32_2 b) { koi_f32_2 r = {a.x + b.x, a.y + b.y}; return r; }
static inline koi_f32_2 koi_f32_2_sub(koi_f32_2 a, koi_f32_2 b) { koi_f32_2 r = {a.x - b.x, a.y - b.y}; return r; }
static inline koi_f32_2 koi_f32_2_scale(koi_f32_2 a, float k) { koi_f32_2 r = {a.x * k, a.y * k}; return r; }
static inline koi_f32_2 koi_f32_2_neg(koi_f32_2 a) { koi_f32_2 r = {-a.x, -a.y}; return r; }
static inline float koi_f32_2_dot(koi_f32_2 a, koi_f32_2 b) { return a.x * b.x + a.y * b.y; }
static inline float koi_f32_2_length(koi_f32_2 a) { return sqrtf((float)koi_f32_2_dot(a, a)); }
static inline koi_f32_2 koi_f32_2_normalize(koi_f32_2 a) { float l = koi_f32_2_length(a); koi_f32_2 r = {a.x / l, a.y / l}; return r; }
static inline koi_f32_4 koi_f32_4_make(float x, float y, float z, float w) { koi_f32_4 r = {x, y, z, w}; return r; }

// koi.h:2420, 2450-2464: a pair of IEEE halves
typedef struct koi_float16x2 { unsigned bits; } koi_float16x2;
static inline float koi__f16_bits_to_f32(unsigned h)
{
    const unsigned sign = (h & 0x8000u) << 16, exp = (h >> 10) & 0x1fu;
    unsigned man = h & 0x3ffu;
    unsigned bits;
    if (exp == 0u) {
        if (man == 0u) bits = sign;
        else { int e = -1; do { e++; man <<= 1; } while ((man & 0x400u) == 0u); bits = sign | ((unsigned)(127 - 15 - e) << 23) | ((man & 0x3ffu) << 13); }
    } else if (exp == 31u) bits = sign | 0x7f800000u | (man << 13);
    else bits = sign | ((exp + 112u) << 23) | (man << 13);
    float f; memcpy(&f, &bits, 4); return f;
}
static inline koi_f32_2 koi_float16x2_unpack(koi_float16x2 p) { koi_f32_2 r = {koi__f16_bits_to_f32(p.bits & 0xffffu), koi__f16_bits_to_f32(p.bits >> 16)}; return r; }

/* ------------------------------------------------------------ atomics */

#define _Atomic
#define memory_order_relaxed 0
static inline unsigned kvg__dev_fetch_add(unsigned *p, unsigned v) { unsigned o = *p; *p = o + v; return o; }
static inline unsigned kvg__dev_fetch_or(unsigned *p, unsigned v) { unsigned o = *p; *p = o | v; return o; }
#define atomic_fetch_add_explicit(p, v, o) kvg__dev_fetch_add((unsigned *)(p), (v))
#define atomic_fetch_or_explicit(p, v, o) kvg__dev_fetch_or((unsigned *)(p), (v))

/* ------------------------------------------------------------ the rest */

typedef struct kvg__cpu kvg__cpu;

/* With KVG_DEV_LINE_PUT defined, kvg__line_put hands each line to the
   device program's kvg_dev_line_put instead of storing it in the lines
   array (tools/kvg/extract.py's hook; milestone5.md 4.3). */
#ifdef KVG_DEV_LINE_PUT
static void kvg_dev_line_put(unsigned line_i, koi_f32_2 p0, koi_f32_2 p1, unsigned coverage_index);
#endif

#include "kvg_dev_gen.h"

#undef _Atomic

#endif
