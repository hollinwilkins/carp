// G1 through the koibl API, tile side, written by hand (M2 P1). In P2 the
// plugin generates this file's contents from one source.
#include "koibl.h"
#include "g1.h"

koibl_step_fn const koibl__kinds[] = { g1_step_src, g1_step_exp, g1_step_bin, g1_step_acc };
const int koibl__n_kinds = 4;

int main() { return koibl_device_main(koibl__kinds, koibl__n_kinds); }
