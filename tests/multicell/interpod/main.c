// Host for tests/multicell/interpod: load the kernel on every pod, enqueue
// one 1x1 tile group per pod with its ring neighbours, and run all pods at
// once (hb_mc_device_pods_kernels_execute), so the cells really overlap.

#include <bsg_manycore_regression.h>
#include <bsg_manycore_cuda.h>
#include <stdio.h>


int kernel_interpod(int argc, char **argv)
{
        struct arguments_path args = {NULL};
        int r = argp_parse(&argp_path, argc, argv, 0, 0, &args);
        if (r != HB_MC_SUCCESS) return r;
        char *bin_path = args.path, *test_name = args.name;
        bsg_pr_test_info("Running %s\n", test_name);

        hb_mc_device_t device;
        BSG_CUDA_CALL(hb_mc_device_init(&device, test_name, HB_MC_DEVICE_ID));
        const hb_mc_config_t *cfg = hb_mc_manycore_get_config(device.mc);
        hb_mc_dimension_t pods = hb_mc_config_pods(cfg);
        int npx = hb_mc_dimension_get_x(pods), npy = hb_mc_dimension_get_y(pods);
        int n = npx * npy;
        bsg_pr_test_info("%d x %d pods\n", npx, npy);

        eva_t out[64];
        hb_mc_pod_id_t pod;
        hb_mc_device_foreach_pod_id(&device, pod) {
                hb_mc_coordinate_t c = device.pods[pod].pod_coord;
                int px = hb_mc_coordinate_get_x(c), py = hb_mc_coordinate_get_y(c);
                int me = px + py * npx;
                int dst = (me + 1) % n, src = (me + n - 1) % n;
                BSG_CUDA_CALL(hb_mc_device_pod_program_init(&device, pod, bin_path));
                BSG_CUDA_CALL(hb_mc_device_pod_malloc(&device, pod, 4 * sizeof(int), &out[pod]));
                int zero[4] = {0};
                BSG_CUDA_CALL(hb_mc_device_pod_memcpy_to_device(&device, pod, out[pod], zero, sizeof zero));
                hb_mc_dimension_t grid = {.x = 1, .y = 1}, tg = {.x = 1, .y = 1};
                uint32_t argv_k[8] = {px, py, npx, npy, dst % npx, dst / npx, src, out[pod]};
                bsg_pr_test_info("pod %d = cell %d at (%d,%d): sends to cell %d, expects cell %d\n",
                                 pod, me, px, py, dst, src);
                BSG_CUDA_CALL(hb_mc_device_pod_kernel_enqueue(&device, pod, grid, tg,
                                                              "kernel_interpod", 8, argv_k));
        }

        BSG_CUDA_CALL(hb_mc_device_pods_kernels_execute(&device));

        // A ring deadlocks unless the pods really run at the same time.
        int fail = 0;
        hb_mc_device_foreach_pod_id(&device, pod) {
                int res[4];
                BSG_CUDA_CALL(hb_mc_device_pod_memcpy_to_host(&device, pod, res, out[pod], sizeof res));
                int want = 0;
                for (int i = 0; i < 16; i++) want += res[0] * 1000 + i;
                bsg_pr_test_info("pod %d: from cell %d sum %d (want %d) bad %d spins %d\n",
                                 pod, res[0], res[1], want, res[2], res[3]);
                if (res[2] || res[1] != want) fail = 1;
        }
        hb_mc_device_foreach_pod_id(&device, pod)
                BSG_CUDA_CALL(hb_mc_device_pod_program_finish(&device, pod));
        BSG_CUDA_CALL(hb_mc_device_finish(&device));
        return fail ? HB_MC_FAIL : HB_MC_SUCCESS;
}

declare_program_main("interpod", kernel_interpod);
