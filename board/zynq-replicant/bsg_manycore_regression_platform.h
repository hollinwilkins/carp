// bsg_replicant's regression entry point for the zynq platform: as
// platforms/bigblade-fpga/bsg_manycore_regression_platform.h, a plain main.
#pragma once
#ifdef __cplusplus
extern "C" {
#endif

#define declare_program_main(test_name, name)                  \
    int main(int argc, char *argv[]) {                         \
        bsg_pr_test_info("Regression Test: %s\n", test_name);  \
        int rc = name(argc, argv);                             \
        bsg_pr_test_pass_fail(rc == HB_MC_SUCCESS);            \
        return rc;                                             \
    }

#ifdef __cplusplus
}
#endif
