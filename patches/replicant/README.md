# Patches to bsg_replicant

Applied by `scripts/hb-multicell.sh setup` to the clone in `build/replicant/bsg_replicant`
(same commit as `zynq-parrot/import/bsg_replicant`). The submodule itself is never edited.

| Patch | Why |
|---|---|
| 0001-dramsim3-build-with-O2 | libdramsim3 was built with no -O flag. The workstation's GCC 15 defines `_GLIBCXX_ASSERTIONS` at -O0 but not at -O2 (checked with `g++ -dM -E`), and the assertion trips on DRAMSim3's BloodGraph `vector<bool>`, which is `reserve()`d where it needed `resize()`. -O2 also makes it faster. The out-of-range access is still there; it is in a stats path we don't use. |
| 0002-verilator-sim-O2-and-thread-count | Builds the Verilator model glue and the platform runtime at -O2. Makes the exec model's `--threads 16` a variable, `BSG_VERILATOR_THREADS` (default still 16). |
| 0003-dpi-clock-gen-no-top-on-empty-queue | `basejump_stl/bsg_test/bsg_nonsynth_dpi_clock_gen.cpp:31-41` calls `pq.top()` after popping the last clock generator, whenever every clock has an edge at the same time. The multi-pod machines have two clocks (666 ps and 1000 ps), so this happens at their common multiples: undefined behaviour, and an assertion abort at -O0. The platform now builds a fixed local copy. |
| 0004-cuda-kernels-start-and-poll | koibl's host stage (docs/planning/milestone7.md P3) needs the kernels to run while the host feeds and reads their queues. `hb_mc_device_podv_kernels_execute` blocks until they finish (`libraries/bsg_manycore_cuda.cpp:1900-1918`), and the launch and wait it uses are static (`hb_mc_device_podv_try_launch_tile_groups`, `hb_mc_device_podv_wait_for_tile_group_finish_any`). Adds `hb_mc_device_podv_kernels_start` (the launch alone) and `hb_mc_device_podv_kernels_poll` (handles at most one packet, waiting at most `timeout` evaluations). The DPI `hb_mc_platform_receive` accepted only timeout -1 (`libraries/platforms/common/dpi/library/bsg_manycore_platform.cpp:343-366`); now timeout >= 0 bounds the `top->eval()` calls and returns `HB_MC_TIMEOUT`. The simulator advances only inside such calls, so the poll is also how time passes while the host thinks. |
