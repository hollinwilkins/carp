// The testbench's reference: koibl_hw_op from koibl/koibl.h (milestone15.md H1),
// compiled as C, in a TU of its own.
#define KOIBL_PLATFORM_CPU
#define KOIBL_IMPLEMENTATION
#include "koibl.h"

// no stages of its own: the kinds table koiblcc would generate, empty
const koibl_kind_info koibl__host_kinds[1];
const int koibl__n_kinds = 0;

koibl_hw_unit *tb_model_new(int max) {
    koibl_hw_unit *u = malloc(sizeof *u);
    koibl_hw_init(u, max);
    return u;
}
uint32_t tb_model_op(koibl_hw_unit *u, int store, uint32_t addr, uint32_t data) { return koibl_hw_op(u, store, addr, data); }
