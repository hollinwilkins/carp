// Host for tests/multicell/amoand (milestone15.md Q13): send the vcache an
// e_remote_amoand packet on a DRAM word, as design C's scheduler unit will,
// and check that it answers with the old value and leaves old & data. The
// same for amoor and amoadd, which the vcache already supports, as a control.
// Without patches/zynq-parrot/import/bsg_manycore/0001-vcache-amoand.patch
// the link to the cache doesn't decode amoand.

#include <bsg_manycore_regression.h>
#include <bsg_manycore_cuda.h>
#include <bsg_manycore_eva.h>
#include <bsg_manycore_request_packet.h>
#include <bsg_manycore_response_packet.h>
#include <stdio.h>

// One 32-bit atomic on a DRAM NPA, as hb_mc_manycore_amoadd32 does, with any op.
static int amo32(hb_mc_manycore_t *mc, const hb_mc_npa_t *npa, int op, uint32_t v, uint32_t *old)
{
        hb_mc_packet_t rq = {0}, rsp;
        hb_mc_coordinate_t host = hb_mc_manycore_get_host_coordinate(mc);
        hb_mc_request_packet_set_x_dst(&rq.request, hb_mc_npa_get_x(npa));
        hb_mc_request_packet_set_y_dst(&rq.request, hb_mc_npa_get_y(npa));
        hb_mc_request_packet_set_x_src(&rq.request, hb_mc_coordinate_get_x(host));
        hb_mc_request_packet_set_y_src(&rq.request, hb_mc_coordinate_get_y(host));
        hb_mc_request_packet_set_addr(&rq.request, hb_mc_npa_get_epa(npa) >> 2);
        hb_mc_request_packet_set_op(&rq.request, op);
        hb_mc_request_packet_set_data(&rq.request, v);
        int err = hb_mc_manycore_request_tx(mc, &rq.request, -1);
        if (err != HB_MC_SUCCESS) return err;
        err = hb_mc_manycore_response_rx(mc, &rsp.response, -1);
        if (err != HB_MC_SUCCESS) return err;
        *old = hb_mc_response_packet_get_data(&rsp.response);
        return HB_MC_SUCCESS;
}

int kernel_amoand_main(int argc, char **argv)
{
        struct arguments_path args = {NULL};
        int r = argp_parse(&argp_path, argc, argv, 0, 0, &args);
        if (r != HB_MC_SUCCESS) return r;
        bsg_pr_test_info("Running %s\n", args.name);

        hb_mc_device_t device;
        BSG_CUDA_CALL(hb_mc_device_init(&device, args.name, HB_MC_DEVICE_ID));
        hb_mc_pod_id_t pod = 0;
        BSG_CUDA_CALL(hb_mc_device_pod_program_init(&device, pod, args.path));
        hb_mc_eva_t buf;
        BSG_CUDA_CALL(hb_mc_device_pod_malloc(&device, pod, 8 * sizeof(uint32_t), &buf));

        static const struct { int op; const char *name; uint32_t init, data; } t[] = {
                { HB_MC_PACKET_OP_REMOTE_AMOOR,  "amoor",  0x0000f00fu, 0x00f000f0u },
                { HB_MC_PACKET_OP_REMOTE_AMOADD, "amoadd", 100u, 23u },
                { HB_MC_PACKET_OP_REMOTE_AMOAND, "amoand", 0xffff00ffu, ~(1u << 5) },
                { HB_MC_PACKET_OP_REMOTE_AMOAND, "amoand", 0x00000020u, ~(1u << 5) },   // clears the last bit
                { HB_MC_PACKET_OP_REMOTE_AMOAND, "amoand", 0x00000000u, ~(1u << 5) },   // already clear: the claim is lost
        };
        int fail = 0;
        for (int i = 0; i < (int)(sizeof t / sizeof t[0]); i++) {
                hb_mc_eva_t eva = buf + 4 * i;
                hb_mc_npa_t npa;
                size_t sz;
                BSG_CUDA_CALL(hb_mc_eva_to_npa(device.mc, &default_map, &device.pods[pod].mesh->origin, &eva, &npa, &sz));
                BSG_CUDA_CALL(hb_mc_device_pod_memcpy_to_device(&device, pod, eva, &t[i].init, 4));
                uint32_t old = 0, now = 0;
                BSG_CUDA_CALL(amo32(device.mc, &npa, t[i].op, t[i].data, &old));
                BSG_CUDA_CALL(hb_mc_device_pod_memcpy_to_host(&device, pod, &now, eva, 4));
                uint32_t want = t[i].op == HB_MC_PACKET_OP_REMOTE_AMOOR ? t[i].init | t[i].data
                              : t[i].op == HB_MC_PACKET_OP_REMOTE_AMOADD ? t[i].init + t[i].data : t[i].init & t[i].data;
                const int ok = old == t[i].init && now == want;
                bsg_pr_test_info("%s %08x on %08x (vcache %d,%d): old %08x, now %08x (want %08x) %s\n", t[i].name, t[i].data, t[i].init,
                                 hb_mc_npa_get_x(&npa), hb_mc_npa_get_y(&npa), old, now, want, ok ? "ok" : "WRONG");
                if (!ok) fail = 1;
        }
        BSG_CUDA_CALL(hb_mc_device_pod_program_finish(&device, pod));
        BSG_CUDA_CALL(hb_mc_device_finish(&device));
        return fail ? HB_MC_FAIL : HB_MC_SUCCESS;
}

declare_program_main("amoand", kernel_amoand_main);
