# R3: Tile execution model and the CUDA-Lite runtime

**Status:** complete from source reading (2026-12-27). Nothing here was measured except the wake latency (B1 in [bringup.md](../bringup.md)).
**Question:** What does one HammerBlade tile give a program to work with, how does upstream's CUDA-Lite runtime launch work on tiles, and which of the plan's assumptions about the hardware hold for *our* machine?
**Answer:**
- Each tile in our machine is a single-issue RV32IMAF core. It has 4 KB of local data memory (shared by the stack, globals and scratch data) and a 4 KB instruction cache that fills from DRAM.
- Tiles talk by remote loads, stores and atomics over a mesh with dimension-ordered routing.
- DRAM is reached through cache banks ("vcaches", 8 KB each, four in our machine). They support only `amoswap`, `amoadd` and `amoor`. A tile's local memory supports only `amoswap`, and only as a 1-bit lock.
- CUDA-Lite launches a tile group by writing a kernel pointer into each tile's local memory. That wakes the tile from an `lr.w.aq` sleep. If the grid has more tile groups than fit, the host launches the extra groups one at a time as finish packets arrive.
- Two of the plan's assumptions are wrong for our build:
  - **IPOLY hashing is off.** DRAM is striped across the vcaches by low address bits, so data placement can choose a bank.
  - **Tiles can be interrupted remotely.** A store to word 0x3fff of a tile raises an interrupt, even while the tile sleeps in `lr.w.aq`. So preemption is possible in hardware, although the design doesn't plan to rely on it.

## Contents

- [The machine we build](#the-machine-we-build)
- [One tile](#one-tile)
  - [Local memory](#local-memory)
  - [Instruction cache](#instruction-cache)
  - [Waiting and waking](#waiting-and-waking)
  - [Interrupts](#interrupts)
- [Memory system](#memory-system)
  - [Cache banks and DRAM striping](#cache-banks-and-dram-striping)
  - [Atomics](#atomics)
  - [Ordering and fences](#ordering-and-fences)
- [How CUDA-Lite launches kernels](#how-cuda-lite-launches-kernels)
  - [Host side](#host-side)
  - [Tile side](#tile-side)
  - [Oversubscription](#oversubscription)
- [Consequences for the plan](#consequences-for-the-plan)
- [Open questions](#open-questions)

## The machine we build

All values come from the machine `pod_X1Y1_mesh_X2Y2_hbm_one_pseudo_channel`, as generated into `zynq-parrot/cosim/hammerblade-example/verilator/bsg_bladerunner_pkg.sv` and set in `import/bsg_replicant/machines/pod_X1Y1_mesh_X2Y2_hbm_one_pseudo_channel/Makefile.machine.include`.

| Parameter | Value | Source |
|---|---|---|
| Tiles | 2 × 2, one pod | `bsg_bladerunner_pkg.sv:19-20` |
| Network | mesh (no ruche links) | `bsg_bladerunner_pkg.sv:25` |
| Tile local memory | 1024 words = 4 KB | `bsg_bladerunner_pkg.sv:63` |
| Instruction cache | 1024 entries = 4 KB, 4-word lines | `bsg_bladerunner_pkg.sv:64-66` |
| Cache banks (vcaches) | 4 (2 per column, north and south), 64 sets × 4 ways × 8-word lines = 8 KB each | `bsg_bladerunner_pkg.sv:36-39`; `Makefile.machine.include` `NUM_VCACHE` |
| IPOLY hashing | **off** | `bsg_bladerunner_pkg.sv:44`; also hard-wired `ipoly_hashing_p(0)` at `top_zynq.sv:351` |
| Hardware barrier | **off** | `Makefile.machine.include:58` (`BSG_MACHINE_ENABLE_HW_BARRIER = 0`) |
| Host (ARM bridge) coordinate | (2, 0) | `Makefile.machine.include` `HOST_COORD` |
| Clock on the KV260 | 20 MHz manycore domain (measured in B1) | [bringup.md](../bringup.md) |

Bigger configurations (a 16 × 8 Cell, ruche networks, the hardware barrier) exist upstream only as simulation machines. Research item R8 (before M6) covers them.

## One tile

The core is "vanilla": a single-issue, in-order RV32IMAF pipeline (`bsg_manycore/v/vanilla_bean/vanilla_core.sv`). It has no cycle counter CSR. The only CSRs are `fcsr`, `mstatus`, `mtvec`, `mie`, `mip`, `mepc`, the pod and credit-limit registers and the barrier configuration (`bsg_vanilla_defines.svh:147-163`).

### Local memory

The linker script the manycore build generates (`bench/manycore/wake_latency/bsg_link.ld:13-16, 137`) gives:

| Region | Range | Holds |
|---|---|---|
| `DMEM_VMA` | 0x0000–0x0fff (4 KB) | `.data`, `.bss`, the CUDA-Lite runtime variables, and the stack, which starts at `_sp = 0x1000` and grows down |
| `DRAM_T_LMA` | 0x80000000, 16 MB | program text, fetched through the instruction cache |
| `DRAM_D_LMA` | 0x81000000+ | data placed in DRAM with `__attribute__((section(".dram")))` |

So 4 KB is the **whole** fast memory of a tile: the stack, globals and any scratch buffers share it. Other tiles can read and write it remotely, which makes it the natural home for a queue's receive end ([R5](r5-queues.md)).

### Instruction cache

There are 1024 instruction words (4 KB) per tile, filled from DRAM through the vcaches. A program, or a worker that runs several stages, bigger than 4 KB will miss. This is the main cost of running fewer resident tiles than stages: a tile that switches stage refills its instruction cache. Upstream ships miss benchmarks (`software/spmd/icache_miss_*`, `hb_mc_06_icache_miss`) that M2 can reuse.

### Waiting and waking

`lr.w` followed by `lr.w.aq` on the same word stalls the core until another tile's store breaks the reservation. The stall is `stall_lr_aq` (`vanilla_core.sv:1413`). It is part of `stall_id`, not `stall_all` (`vanilla_core.sv:1141-1159`). B1 measured a wake-up through it at **20 cycles round trip for 1 hop** (10 one way). That is 3 cycles faster than polling, and each extra hop adds 1 cycle each way.

### Interrupts

The core has two interrupt sources, *remote* and *trace* (`mcsr.sv`):

- **Remote interrupt:** any packet that stores to word address 0x3fff of a tile sets `mip.remote` (`network_rx.sv:100-108, 243-245`). If `mstatus.mie` and `mie.remote` are set, the core jumps to `mtvec` and saves the next PC in `mepc` (`vanilla_core.sv:471-476, 1166, 1182`).
- **Trace interrupt:** fires after every instruction while enabled (for profiling and single-stepping).

The interrupt is taken when `~stall_all` (`vanilla_core.sv:1558`). Waiting in `lr.w.aq` stalls only `stall_id`, so **a remote interrupt can wake a tile sleeping in `lr.w.aq`**. This comes from reading the source and hasn't been tested yet.

Upstream's `software/spmd/interrupt_tests/dual_threading_test.S` builds a two-thread switcher this way: the handler swaps registers and `mepc` on each remote interrupt. So hardware preemption of a tile by another tile is possible.

## Memory system

### Cache banks and DRAM striping

DRAM is reached only through the vcaches. With IPOLY hashing off, consecutive `VCACHE_STRIPE_WORDS = 8` word blocks (one cache line) go to consecutive vcaches (`Makefile.machine.include`, `BSG_MACHINE_VCACHE_STRIPE_WORDS`). That has two consequences:

- A data structure can be **placed in a chosen bank** by choosing its address. The PhD-thread review assumed IPOLY hashing, which would rule this out. It doesn't apply to our build.
- The vcaches are caches, not scratchpads. Nothing can be pinned, so a queue "in the vcache" can still be evicted to DRAM.

Our total cache is small: 4 × 8 KB = 32 KB for the whole machine.

BlackParrot's DRAM is also served by these vcaches, 32 MB above the manycore's base ([R1](r1-blackparrot-host.md)).

### Atomics

| Target | Operations | Source |
|---|---|---|
| vcache (DRAM) | `amoswap`, `amoadd`, `amoor` (32-bit) | `bsg_manycore_tile_vcache.sv:53-55`; `bsg_manycore_link_to_cache.sv:164, 310-318` |
| Tile local memory, remotely | `amoswap` on a 1-bit lock only; other AMOs have no effect | `bsg_manycore_endpoint_standard.sv:182-183, 259` |

Measured on the board (milestone14.md 4.5, `tests/opbench`; one tile, a DRAM word that hits in its vcache, cycles each): a load or an atomic whose result is used, 15–17 (a round trip); an atomic or a store nothing waits on, 2–3; a `fence` with nothing outstanding, 3–4, and after a store, about 17. Remote operations are cheap next to an instruction-cache miss (about 17 cycles a 16-byte line), so a runtime path's code size can cost more than its atomics.

`bsg_cache` itself can do the full set, including min/max (`basejump_stl/bsg_cache/bsg_cache_pkg.sv:14-37`). The manycore wrapper instantiates it with only these three, so adding `amomin`/`amomax` would be a one-parameter hardware change. There is **no compare-and-swap** anywhere. Upstream builds a ticket barrier (`bsg_barrier_amoadd`) and an MCS lock (`bsg_mcs_mutex.S`) from these primitives.

### Ordering and fences

- The mesh router uses dimension-ordered routing (`basejump_stl/bsg_noc/bsg_mesh_router_decoder_dor.sv`). So packets from one tile to one destination follow one path and should arrive in order. This is an assumption to test in M2. Packets to *different* destinations, such as data to a vcache and a flag to a tile, can arrive in any order.
- A remote store is posted: the core keeps running and counts outstanding credits. `fence` stalls until every outstanding request is acknowledged (`stall_fence = is_fence_op & (remote_credit_pending | remote_req_in_exe)`, `vanilla_core.sv:1416`). `bsg_fence()` is a plain `fence` (`bsg_manycore.h:153`).
- So to publish data and then a flag: write the data, `fence`, then store the flag. The cost is one round trip to the farthest data destination.

## How CUDA-Lite launches kernels

CUDA-Lite is upstream's CUDA-like model. The host side is `bsg_replicant/libraries/bsg_manycore_cuda.cpp`; the tile side is `bsg_manycore/software/bsg_manycore_lib/bsg_cuda_lite_runtime.h`. A **tile group** is a rectangle of tiles that runs one kernel together, playing the role of a CUDA thread block. A **grid** is a set of tile groups.

### Host side

1. **Load.** The program's ELF is loaded into DRAM, and every tile's local memory is initialized from it.
2. **Enqueue.** `hb_mc_kernel_enqueue` records a grid of tile groups and their arguments (`bsg_manycore_cuda.cpp:1404`).
3. **Place.** `hb_mc_device_pod_tile_group_allocate_tiles` (`:1456-1541`) scans origins in order and takes the first free rectangle of the right shape (first-fit). For each tile it writes configuration symbols into the tile's local memory: `__bsg_x`, `__bsg_y`, `__bsg_id`, the tile-group and grid IDs and dimensions, and the finish-signal value (`tile_set_config_symbols`, `:377-436`).
4. **Launch.** `hb_mc_device_pod_tile_group_launch` (`:1637-1680`):
   - allocates the argument vector in DRAM and copies it there;
   - sets up the barrier;
   - looks up the kernel's address in the ELF;
   - writes `cuda_argc`, `cuda_argv_ptr`, `cuda_finish_signal_addr` and, last, `cuda_kernel_ptr` into each tile (`tile_set_runtime_symbols`, `:346-371`). The comment at `:367` says: "this write wakes up the kernel and 'launches' it".
5. **Wait.** `hb_mc_device_pod_kernels_execute` (`:1751-1770`) loops:
   - launch every waiting tile group that fits (`try_launch_tile_groups`, `:1705-1740`);
   - wait for any finish packet (`:1812-1890`);
   - repeat until every tile group is done.

Every symbol write is a separate remote store from the host. Launching one tile group costs about 18 host→tile stores per tile (13 configuration symbols plus the origin registers, then 4–5 runtime symbols).

### Tile side

`__wait_until_valid_func` (`bsg_cuda_lite_runtime.h:81-140`) is the tile's idle loop:

1. Sleep with `lr.w` / `lr.w.aq` on `cuda_kernel_ptr` until it differs from `cuda_kernel_not_loaded_val`.
2. Load `argc`, `argv` and the finish address. Copy the first 8 arguments into `a0`–`a7` and the rest onto the stack.
3. `jalr` to the kernel.
4. On return, reset `cuda_kernel_ptr`. Tile 0 of the group stores `cuda_finish_signal_val` to the finish address (`write_finish_signal`, `:68-75`). Then it goes back to sleep.

So the device side is already a persistent loop that waits for work. It's just fed from the host, one tile group at a time.

### Oversubscription

When a grid has more tile groups than fit, step 5 runs extra groups as earlier ones finish. Each one costs a round trip to the host (finish packet in, configuration and launch stores out) plus the scan. On the KV260 a host round trip is microseconds, i.e. hundreds of 20 MHz cycles at least. That's fine for coarse kernels, but far too slow to dispatch fine-grained work.

## Consequences for the plan

- **Persistent workers are needed** ([R4](r4-forward-progress.md)). Launch exactly as many workers as there are tiles, and hand out work on the device: `amoadd` on a counter in a vcache, or queues in tile memory. The CUDA-Lite idle loop is a ready-made way to start them.
- **4 KB local memory** limits a worker to a small stack plus a few small buffers. Queues that live in tile memory are tiny. Stage state larger than that must live in DRAM (through the vcaches).
- **4 KB instruction cache:** time-multiplexing stages on one tile costs instruction misses. M2 should measure the cost of switching stages.
- **Without CAS,** multi-producer structures must be built from `amoadd`/`amoswap`/`amoor` plus fences ([R5](r5-queues.md)).
- **Bank placement is possible** (no IPOLY), which opens a locality knob that the PhD-thread review thought didn't exist.
- **Remote interrupts** make real preemption possible. The [stage-as-state-machine design](r4-forward-progress.md#stages-as-state-and-step) avoids needing it, but it's a fallback, for example to stop a stage that runs too long.

## Open questions

| ID | Question | Where |
|---|---|---|
| R3-Q1 | Are packets from one tile to one destination really delivered in order? (Dimension-ordered routing suggests so; also check the vcache's handling of a store followed by an `amo`.) | M2 microbenchmark |
| R3-Q2 | Does a remote interrupt really wake a tile in `lr.w.aq`, and what does a minimal handler cost? | M2 microbenchmark, only if preemption is needed |
| R3-Q3 | What exactly is the DRAM-address-to-vcache mapping without IPOLY? It's needed to place data in a bank. | M2 |
| R3-Q4 | What does an instruction-cache refill cost per line on the board? | M2 |
