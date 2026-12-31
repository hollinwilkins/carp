// hwsched (milestone15.md H2): every tile of a 4x2 group is a koibl_tile;
// each configures its design C unit (tile EPA words 0x2000-0x20ff) and then
// takes, "runs" and releases stages through it until the unit answers -2
// (every stage done). A stage runs R times: odd runs end with a rerun
// release; even runs with a plain release and then a WAKE sent to the next
// tile's unit, over the network. While it holds a stage, a tile checks that
// no other tile holds it (an amoadd on inuse[s], into x31, the register the
// units' own responses use) and counts the run.

#include "bsg_manycore.h"
#include "bsg_manycore_arch.h"
#include "bsg_manycore_atomic.h"
#include "bsg_set_tile_x_y.h"

#define TILES (bsg_tiles_X * bsg_tiles_Y)
#define UNIT 0x8000   // byte offset of tile EPA word 0x2000

enum { TAKE = 0, RELEASE = 1, WAKE = 2, HOME_BASE = 8, STRIDE = 9, WORDS = 10, ALLOW = 11,
       SUMMARY = 12, DONE = 13, N = 14, ME = 15, NTILES = 16, STAT = 24 };

static inline volatile int *unit(int t)
{
  return (volatile int *) bsg_remote_ptr(t % bsg_tiles_X, t / bsg_tiles_X, UNIT);
}

// amoadd with rd = x31
static inline int amoadd_x31(int *p, int v)
{
  register int r asm("t6");
  asm volatile("amoadd.w %0, %2, %1" : "=r"(r), "+A"(*p) : "r"(v) : "memory");
  return r;
}

static inline unsigned wa(const void *p) { return ((unsigned) p) >> 2; }

extern "C" __attribute__ ((noinline))
int kernel_hwsched(int *home, int *allow, int *summary, int *done, int *runs, int *inuse,
                   int *arrive, int *stats, int n, int spt, int rounds)
{
  const int me = __bsg_id;
  volatile int *u = unit(me);

  // this tile's unit: the cell's layout (home words: ready word, then running word)
  u[HOME_BASE] = wa(home);
  u[STRIDE] = 2;
  u[WORDS] = 1;
  u[ALLOW] = wa(allow + me * TILES);
  u[SUMMARY] = wa(summary);
  u[DONE] = wa(done);
  u[N] = n;
  u[ME] = me;
  u[NTILES] = TILES;
  int bad = 0;
  if (u[HOME_BASE] != (int) wa(home) || u[ME] != me || u[NTILES] != TILES) bad |= 1;

  // every unit configured before anyone sends a WAKE to another tile's
  bsg_amoadd(arrive, 1);
  while (*(volatile int *) arrive != TILES) ;

  int empty = 0, taken = 0;
  for (;;) {
    int t = u[TAKE];
    if (t == -2) break;
    if (t == -1) { empty++; continue; }
    const int slot = t & 0xffff, h = (t >> 16) & 0xff;
    if (h >= TILES || slot >= spt) { bad |= 2; break; }
    const int s = h * spt + slot;
    taken++;
    if (amoadd_x31(&inuse[s], 1) != 0) bad |= 4;           // two holders
    const int r = bsg_amoadd(&runs[s], 1) + 1;              // this run's number
    if (r > rounds) bad |= 8;
    if (amoadd_x31(&inuse[s], -1) != 1) bad |= 4;
    if (r == rounds)
      u[RELEASE] = slot | h << 16 | 1 << 25;                // done
    else if (r & 1)
      u[RELEASE] = slot | h << 16 | 1 << 24;                // rerun
    else {
      u[RELEASE] = slot | h << 16;
      unit((me + 1) % TILES)[WAKE] = slot | h << 16;        // woken by another tile's unit
    }
  }

  int *o = stats + me * 8;
  o[0] = bad;
  o[1] = taken;
  o[2] = empty;
  for (int k = 0; k < 5; k++) o[3 + k] = u[STAT + k];
  bsg_fence();
  return 0;
}
