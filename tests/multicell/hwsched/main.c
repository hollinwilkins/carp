// Host for tests/multicell/hwsched (milestone15.md H2): lay out design C's
// words in DRAM (each tile's home ready and running words, the allow rows,
// the summary and the done count), start the kernel on a 4x2 group of
// koibl_tiles, and check that every stage ran exactly ROUNDS times, never on
// two tiles at once, and that every word is clear at the end.
// Needs the machine pod_X1Y1_ruche_X4Y2_hbm_one_pseudo_channel_koibl
// (patches/replicant/0005) and the vcache's amoand
// (patches/zynq-parrot/import/bsg_manycore/0001).

#include <bsg_manycore_regression.h>
#include <bsg_manycore_cuda.h>
#include <stdio.h>
#include <string.h>

#define TX 4
#define TY 2
#define TILES (TX * TY)
#define SPT 5          // stages per tile (one home word: W = 1)
#define ROUNDS 4

static int put(hb_mc_device_t *d, hb_mc_eva_t *eva, const uint32_t *v, int words)
{
        int err = hb_mc_device_pod_malloc(d, 0, words * 4, eva);
        if (err != HB_MC_SUCCESS) return err;
        return hb_mc_device_pod_memcpy_to_device(d, 0, *eva, v, words * 4);
}

int kernel_hwsched_main(int argc, char **argv)
{
        struct arguments_path args = {NULL};
        int r = argp_parse(&argp_path, argc, argv, 0, 0, &args);
        if (r != HB_MC_SUCCESS) return r;
        bsg_pr_test_info("Running %s\n", args.name);

        hb_mc_device_t device;
        BSG_CUDA_CALL(hb_mc_device_init(&device, args.name, HB_MC_DEVICE_ID));
        BSG_CUDA_CALL(hb_mc_device_pod_program_init(&device, 0, args.path));

        const int n = TILES * SPT;
        static uint32_t home[TILES * 2], allow[TILES * TILES], zero[TILES * SPT + TILES * 8];
        for (int t = 0; t < TILES; t++) { home[2 * t] = (1u << SPT) - 1; home[2 * t + 1] = 0; }
        for (int i = 0; i < TILES * TILES; i++) allow[i] = ~0u;
        uint32_t summary = (1u << TILES) - 1;
        memset(zero, 0, sizeof zero);

        hb_mc_eva_t e_home, e_allow, e_sum, e_done, e_runs, e_inuse, e_arrive, e_stats;
        BSG_CUDA_CALL(put(&device, &e_home, home, TILES * 2));
        BSG_CUDA_CALL(put(&device, &e_allow, allow, TILES * TILES));
        BSG_CUDA_CALL(put(&device, &e_sum, &summary, 1));
        BSG_CUDA_CALL(put(&device, &e_done, zero, 1));
        BSG_CUDA_CALL(put(&device, &e_runs, zero, n));
        BSG_CUDA_CALL(put(&device, &e_inuse, zero, n));
        BSG_CUDA_CALL(put(&device, &e_arrive, zero, 1));
        BSG_CUDA_CALL(put(&device, &e_stats, zero, TILES * 8));

        hb_mc_dimension_t grid = {.x = 1, .y = 1}, tg = {.x = TX, .y = TY};
        uint32_t kargs[11] = {e_home, e_allow, e_sum, e_done, e_runs, e_inuse, e_arrive, e_stats,
                              n, SPT, ROUNDS};
        BSG_CUDA_CALL(hb_mc_device_pod_kernel_enqueue(&device, 0, grid, tg, "kernel_hwsched", 11, kargs));
        BSG_CUDA_CALL(hb_mc_device_pods_kernels_execute(&device));

        uint32_t runs[TILES * SPT], inuse[TILES * SPT], stats[TILES * 8], done = 0;
        BSG_CUDA_CALL(hb_mc_device_pod_memcpy_to_host(&device, 0, home, e_home, sizeof home));
        BSG_CUDA_CALL(hb_mc_device_pod_memcpy_to_host(&device, 0, runs, e_runs, sizeof runs));
        BSG_CUDA_CALL(hb_mc_device_pod_memcpy_to_host(&device, 0, inuse, e_inuse, sizeof inuse));
        BSG_CUDA_CALL(hb_mc_device_pod_memcpy_to_host(&device, 0, stats, e_stats, sizeof stats));
        BSG_CUDA_CALL(hb_mc_device_pod_memcpy_to_host(&device, 0, &done, e_done, 4));

        int fail = 0, taken = 0, utakes = 0, usteals = 0;
        for (int t = 0; t < TILES; t++) {
                const uint32_t *o = stats + 8 * t;
                bsg_pr_test_info("tile %d: bad %x taken %u empty %u; unit takes %u steals %u lost %u gave %u empty %u; home ready %08x running %08x\n",
                                 t, o[0], o[1], o[2], o[3], o[4], o[5], o[6], o[7], home[2 * t], home[2 * t + 1]);
                if (o[0] || home[2 * t] || home[2 * t + 1]) fail = 1;
                if (o[1] != o[3]) fail = 1;
                taken += o[1]; utakes += o[3]; usteals += o[4];
        }
        for (int s = 0; s < n; s++)
                if (runs[s] != ROUNDS || inuse[s] != 0) {
                        bsg_pr_test_info("stage %d: runs %u (want %d) inuse %u\n", s, runs[s], ROUNDS, inuse[s]);
                        fail = 1;
                }
        if (done != (uint32_t) n || taken != n * ROUNDS) fail = 1;
        bsg_pr_test_info("%d stages x %d runs: taken %d, unit takes %d (steals %d), done %u of %d: %s\n",
                         n, ROUNDS, taken, utakes, usteals, done, n, fail ? "FAIL" : "ok");

        BSG_CUDA_CALL(hb_mc_device_pod_program_finish(&device, 0));
        BSG_CUDA_CALL(hb_mc_device_finish(&device));
        return fail ? HB_MC_FAIL : HB_MC_SUCCESS;
}

declare_program_main("hwsched", kernel_hwsched_main);
