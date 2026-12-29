// interpod: every cell (pod) sends a message to the next cell's tile, in a
// ring, by remote stores into that tile's DMEM (bsg_global_pod_ptr), and
// checks the message it receives from the previous cell. One tile per pod.
// This is the transport a cross-cell koibl queue would use: a ring in the
// consumer tile's DMEM, written by the producer cell over the global network.

#include "bsg_manycore.h"
#include "bsg_manycore_arch.h"
#include "bsg_set_tile_x_y.h"

#define N 16
#define EMPTY 0x0e0e0e0e

// .data, not .bss, so each pod's program load sets it before any pod runs.
volatile int box[N] = {1};
volatile int flag = EMPTY;

extern "C" __attribute__ ((noinline))
int kernel_interpod(int px, int py, int npx, int npy,
                    int dst_px, int dst_py, int src_id, int *out)
{
  int me = px + py * npx;

  // send: N words, a fence, then the flag
  volatile int *rbox = (volatile int *) bsg_global_pod_ptr(dst_px, dst_py, 0, 0, &box[0]);
  for (int i = 0; i < N; i++)
    rbox[i] = me * 1000 + i;
  bsg_fence();
  volatile int *rflag = (volatile int *) bsg_global_pod_ptr(dst_px, dst_py, 0, 0, &flag);
  *rflag = me;

  // receive: wait for our flag, then check the words
  int spins = 0;
  while (flag == EMPTY)
    spins++;
  int from = flag, bad = 0, sum = 0;
  for (int i = 0; i < N; i++) {
    sum += box[i];
    if (box[i] != from * 1000 + i) bad++;
  }
  out[0] = from;
  out[1] = sum;
  out[2] = bad + (from != src_id);
  out[3] = spins;
  return 0;
}
