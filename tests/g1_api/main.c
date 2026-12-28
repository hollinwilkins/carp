// G1 through the carp API, tile side, written by hand (M2 P1). In P2 the
// plugin generates this file's contents from one source.
#include "carp.h"
#include "g1.h"

carp_step_fn const carp__kinds[] = { g1_step_src, g1_step_exp, g1_step_bin, g1_step_acc };
const int carp__n_kinds = 4;

int main() { return carp_device_main(carp__kinds, carp__n_kinds); }
