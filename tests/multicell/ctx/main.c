// Host for tests/multicell/ctx: run kernel_ctx on the whole group, print and
// check what each tile reports. ITEMS (a multiple of 4) and SETS as in the Makefile.
#include <bsg_manycore_regression.h>
#include <bsg_manycore_cuda.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ctx_results.h"

int kernel_ctx_main(int argc, char **argv)
{
        struct arguments_path args = {NULL};
        int r = argp_parse(&argp_path, argc, argv, 0, 0, &args);
        if (r != HB_MC_SUCCESS) return r;
        hb_mc_device_t device;
        BSG_CUDA_CALL(hb_mc_device_init(&device, args.name, HB_MC_DEVICE_ID));
        int fail = 0;
        hb_mc_pod_id_t pod;
        hb_mc_device_foreach_pod_id(&device, pod) {
                BSG_CUDA_CALL(hb_mc_device_pod_program_init(&device, pod, args.path));
                const int n = TX * TY;
                hb_mc_eva_t out, mem;
                BSG_CUDA_CALL(hb_mc_device_pod_malloc(&device, pod, n * RESULTS * 4, &out));
                BSG_CUDA_CALL(hb_mc_device_pod_malloc(&device, pod, n * MEM_WORDS * 4 + 0x84000, &mem));
                static uint32_t R[64 * RESULTS];
                memset(R, 0, sizeof R);
                BSG_CUDA_CALL(hb_mc_device_pod_memcpy_to_device(&device, pod, out, R, n * RESULTS * 4));
                hb_mc_dimension_t tg = { .x = TX, .y = TY }, grid = { .x = 1, .y = 1 };
                uint32_t a[] = { out, mem, SETS, ITEMS };
                BSG_CUDA_CALL(hb_mc_device_pod_kernel_enqueue(&device, pod, grid, tg, "kernel_ctx", 4, a));
                BSG_CUDA_CALL(hb_mc_device_pod_kernels_execute(&device, pod));
                BSG_CUDA_CALL(hb_mc_device_pod_memcpy_to_host(&device, pod, R, out, n * RESULTS * 4));
                uint32_t stolen = 0, lost = 0, ord = 0;
                for (int t = 0; t < n; t++) {
                        const uint32_t *q = R + t * RESULTS;
                        const int bad = q[R_DONE] != 0x600d || q[R_ISO_BAD] || q[R_CHAIN_BAD] || q[R_STREAM_BAD] || q[R_LANE_READ] != 100 || q[R_ST_BAD] || q[R_ORD_BAD];
                        fail |= bad;
                        printf("ctx: pod %u tile %d: %s\n", (unsigned)pod, t, bad ? "WRONG" : "ok");
                        printf("ctx:   isolation: %u wrong in %d sets (first %x: alone %08x, among eight %08x), %u switches\n",
                               q[R_ISO_BAD], SETS, q[R_ISO_AT], q[R_ISO_A], q[R_ISO_B], q[R_ISO_SWITCHES]);
                        printf("ctx:   yield: %u cycles for %u switches: %.2f each; alone %.2f a wait\n",
                               q[R_YIELD_CYC], q[R_YIELD_SW], q[R_YIELD_SW] ? (double)q[R_YIELD_CYC] / q[R_YIELD_SW] : 0., q[R_SELF_CYC] / 512.);
                        printf("ctx:   chain of 4 stages: %u wrong; by 1: %.1f cycles an item, %.2f switches an item; by 4: %.1f, %.2f\n",
                               q[R_CHAIN_BAD], (double)q[R_CHAIN1_CYC] / ITEMS, (double)q[R_CHAIN1_SW] / ITEMS,
                               (double)q[R_CHAIN4_CYC] / ITEMS, (double)q[R_CHAIN4_SW] / ITEMS);
                        printf("ctx:   stream: %u wrong, %.1f cycles an item, %u of %u idle; token: %.1f cycles a round trip; lane read %u\n",
                               q[R_STREAM_BAD], (double)q[R_STREAM_CYC] / ITEMS, q[R_STREAM_IDLE], q[R_STREAM_CYC], q[R_TOKEN_CYC] / 64., q[R_LANE_READ]);
                        printf("ctx:   stealing: %u wrong, %u cycles without, %u with; stole %u steps in %u asks; lost %u; its 3 stages ran on tiles %x\n",
                               q[R_ST_BAD], q[R_ST_CYC], q[R_ST_CYC_STEAL], q[R_ST_STEPS], q[R_ST_ASKS], q[R_ST_LOST], q[R_ST_WHO]);
                        if (!t) printf("ctx:   order: %u of %u steps saw old memory\n", q[R_ORD_BAD], ITEMS * 16);
                        else printf("ctx:   order: stole %u\n", q[R_ORD_STOLEN]);
                        ord += q[R_ORD_STOLEN];
                        stolen += q[R_ST_STEPS]; lost += q[R_ST_LOST];
                }
                if (!ord) fail = 1;
                if (stolen != lost || !stolen) { printf("ctx: %u steps stolen, %u lost\n", stolen, lost); fail = 1; }
                BSG_CUDA_CALL(hb_mc_device_pod_program_finish(&device, pod));
        }
        BSG_CUDA_CALL(hb_mc_device_finish(&device));
        printf("ctx: %s\n", fail ? "FAIL" : "PASS");
        return fail ? HB_MC_FAIL : HB_MC_SUCCESS;
}

declare_program_main("ctx", kernel_ctx_main);
