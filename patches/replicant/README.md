# Patches to bsg_replicant

Applied by `scripts/hb-multicell.sh setup` to the clone in `build/replicant/bsg_replicant`
(same commit as `zynq-parrot/import/bsg_replicant`). The submodule itself is never edited.

| Patch | Why |
|---|---|
| 0001-dramsim3-build-with-O2 | libdramsim3 was built with no -O flag. The workstation's GCC 15 defines `_GLIBCXX_ASSERTIONS` at -O0 but not at -O2 (checked with `g++ -dM -E`), and the assertion trips on DRAMSim3's BloodGraph `vector<bool>`, which is `reserve()`d where it needed `resize()`. -O2 also makes it faster. The out-of-range access is still there; it is in a stats path we don't use. |
| 0002-verilator-sim-O2-and-thread-count | Builds the Verilator model glue and the platform runtime at -O2. Makes the exec model's `--threads 16` a variable, `BSG_VERILATOR_THREADS` (default still 16). |
| 0003-dpi-clock-gen-no-top-on-empty-queue | `basejump_stl/bsg_test/bsg_nonsynth_dpi_clock_gen.cpp:31-41` calls `pq.top()` after popping the last clock generator, whenever every clock has an edge at the same time. The multi-pod machines have two clocks (666 ps and 1000 ps), so this happens at their common multiples: undefined behaviour, and an assertion abort at -O0. The platform now builds a fixed local copy. |
