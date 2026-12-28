# R1: BlackParrot as the host

**Status:** complete from source reading (2026-12-27). Nothing measured yet. Per Q3 (User), the ARM drives launches in M1, so this research feeds M2.

> **Measured in M1 P6 (2026-12-27): corrections and answers.** See [bringup.md B11–B12](../bringup.md#b11b12-blackparrot-as-host-m1-p6-2026-12-27).
> - **Correction: tiles cannot reach the scratchpad.** An incoming packet keeps 12 address bits per device (`bp_me_manycore_mmio.sv:316-353`), and the scratchpad is at bridge offset 0x1000 (`bp_me_manycore_bridge.sv:46`). Statements below that tiles can store into the scratchpad are wrong. Completion uses a word in a tile's DMEM that BlackParrot polls (B11: 55–73-cycle round trip). A CLINT wake-up (device 3, offset < 0x1000) is still reachable but is untested.
> - **R1-Q1 answered.** Tile window: bits [39:38] = `11`; word EPA in [2,18), x in [18,25), y in [25,32). Vcache window: `10` (`bp_me_manycore_mmio.sv:143-155, 231-232`). Tile (0,0) is global (2,2).
> - **R1-Q4 answered.** MMIO load 22–26 cycles, store about 19 cycles (not pipelined).
> - **New: BlackParrot's caches survive `ps.cpp`'s reset.** Reload the bitstream whenever the BlackParrot program changes (`hb-board.sh` does this).
> - **New: the ARM starts BlackParrot only after `NUM_MC_FINISH` tile finish packets.** Tiles send one early, then wait for BlackParrot.
**Question:** Can the BlackParrot core act as `__host__` for the manycore? That means loading and launching tile programs, reading results, and doing it without the ARM in the loop. What stands in the way?
**Answer:** Yes. The hardware already gives BlackParrot what the ARM has, and more:
- **Uncached access to any tile.** BlackParrot's physical addresses with the top bit set go out as manycore packets. They can be remote loads or stores to any tile's local memory, or uncached accesses to a vcache.
- **A raw packet FIFO.**
- **A 4 KB scratchpad that tiles can store into,** which makes a natural mailbox for finish signals.

BlackParrot's own DRAM is served by the **same vcaches as the tiles**, at an offset of 32 MB. So host and device share memory physically. But BlackParrot's 32 KB L1 caches are not coherent with tile stores, so shared data must be read uncached or after a flush.

Missing today:
- a BlackParrot-side CUDA-Lite runtime (upstream's runs only on the ARM, in C++);
- a way to load a new tile program without the ARM.

The upstream example runs BlackParrot and the tiles independently, with no communication between them.

## Contents

- [How BlackParrot is attached](#how-blackparrot-is-attached)
- [BlackParrot's address map](#blackparrots-address-map)
  - [Outgoing: what BlackParrot can reach](#outgoing-what-blackparrot-can-reach)
  - [Incoming: what tiles can reach on BlackParrot](#incoming-what-tiles-can-reach-on-blackparrot)
- [Shared DRAM and coherence](#shared-dram-and-coherence)
- [How the upstream example loads and runs both](#how-the-upstream-example-loads-and-runs-both)
- [What a BlackParrot host runtime needs](#what-a-blackparrot-host-runtime-needs)
- [Open questions](#open-questions)

## How BlackParrot is attached

`bsg_hammerblade` (`import/black-parrot-subsystems/manycore/v/bsg_hammerblade.sv`) puts one BlackParrot core below the pod, at pod row 3 (`:395-400`). It connects to the manycore network through **four manycore endpoints** (`bsg_manycore_tile_blackparrot.sv`):

| Endpoint | Module | Role |
|---|---|---|
| 0 | `bp_me_manycore_mmio` | BlackParrot's uncached loads and stores to the manycore. Also receives packets addressed to BlackParrot's devices. |
| 1 | `bp_me_manycore_fifo` | Raw packet FIFOs: BlackParrot builds or reads whole manycore packets |
| 2, 3 | `bp_me_manycore_dram` ×2 | BlackParrot's cache misses to DRAM, one link per vcache row (north and south) |

The configuration `e_bp_unicore_hammerblade_cfg` (`cosim/hammerblade-example/v/bp_common_pkg.sv:21-46`) has:
- 40-bit physical addresses;
- 32 KB instruction and data caches (64 sets × 8 ways × 64 B);
- no L2 (`l2_features: 0`).

This is the core that uses ~39k LUTs on the KV260 ([bringup.md](../bringup.md)).

## BlackParrot's address map

### Outgoing: what BlackParrot can reach

The routing is decided in `bsg_manycore_tile_blackparrot.sv:140-170`:

| Condition | Goes to |
|---|---|
| Address below the DRAM base | Local devices: configuration, CLINT, the bridge (including its scratchpad), the FIFO |
| Top physical address bit (bit 39) set (`is_mc_addr`, `:147`) | **MMIO**: an uncached manycore packet |
| Otherwise | DRAM, through the vcaches. The DRAM0 or DRAM1 link is chosen by the vcache row bit (`:158-161`). |

For an MMIO access, `bp_me_manycore_mmio.sv:137-148` decodes the address into a manycore packet:
- **To a tile:** EPA = address bits [2, 18), X = the next 7 bits, Y = the 7 bits after that.
- **To a vcache:** a 29-bit EPA, then X, with the pod Y in the bits above.

So **any 32-bit uncached load or store from BlackParrot becomes one remote load or store to a tile's local memory or to a vcache.** Only 32-bit accesses are supported (`bp_me_manycore_bridge.sv:93`).

The comment table at `bsg_manycore_tile_blackparrot.sv:5-41` lists 42-bit ranges (`0x200_0000_0000` vcache, `0x300_0000_0000` compute). This configuration uses 40-bit addresses, so the exact constants must come from the decode logic, not the comment ([R1-Q1](#open-questions)).

### Incoming: what tiles can reach on BlackParrot

A packet addressed to one of BlackParrot's coordinates is decoded by device number, bits [12, 16) of the byte EPA (`bp_me_manycore_mmio.sv:313-360`):

| Device | Base | Use |
|---|---|---|
| 1 HOST | 0x0010_0000 | Host I/O |
| 2 CFG | 0x0020_0000 | Freeze, boot PC, cache modes |
| 3 CLINT | 0x0030_0000 | Timer and software interrupts (`MIPI` at 0x0030_0000) |
| 4 BRIDGE | 0x0040_0000 | Includes a **4 KB scratchpad** at 0x0040_1000–0x0040_1fff, readable by BlackParrot |
| 5 FIFO | 0x0050_0000 | Request and response FIFOs |

Two consequences:
- **Finish signals and completion counters can target BlackParrot's scratchpad** instead of the ARM. A tile stores to (BlackParrot X, Y, bridge EPA), and BlackParrot polls its scratchpad locally.
- **A tile can interrupt BlackParrot** by storing to the CLINT's software-interrupt register. This comes from the address map only; it isn't tested.

Only 32-bit loads and stores are supported for incoming packets (`bp_me_manycore_mmio.sv:342`).

## Shared DRAM and coherence

`cosim/hammerblade-example/Makefile.collateral:58-60, 77-78` links the manycore ELF and BlackParrot's binary into one image:
- the manycore program at DRAM base 0x80000000;
- BlackParrot's binary at **0x80000000 + 0x02000000** (32 MB higher).

BlackParrot's cache misses travel to the same vcaches the tiles use, so the two share one physical memory. That gives three ways to share data:

| Path | Coherent with the tiles? | Cost |
|---|---|---|
| BlackParrot cached load or store to DRAM | **No.** BlackParrot's L1 may hold stale data, and its dirty lines aren't visible to the tiles until written back. | Fast when it hits |
| BlackParrot MMIO load or store to a vcache address | Yes: it goes straight to the vcache the tiles use | One network round trip per 32-bit word |
| BlackParrot MMIO to a tile's local memory | Yes | One round trip per word |

For a launch protocol and per-frame readback, the plan should use MMIO for control words and small results. Large buffers can use cached access with explicit flush or invalidate (R1-Q2).

## How the upstream example loads and runs both

From `zynq-parrot/cosim/hammerblade-example/ps.cpp` (the ARM program):

1. Reset BlackParrot and the manycore through bsg_tag (`ps.cpp:140-155`).
2. `nbf_load` streams the NBF file. It holds every packet needed to write the tile programs, the DRAM image (both programs) and the tile configuration. It also unfreezes the tiles and BlackParrot (`ps.cpp:178`).
3. Wait for `NUM_MC_FINISH` manycore finish packets (EPA 0xead0) while printing tile `putchar`s (`ps.cpp:181-199`).
4. Then serve BlackParrot's I/O: putchar at EPA 0x1000, finish at 0x2000, and configuration-ROM reads at 0x3000–0x3fff (`ps.cpp:202-226`).

So in the example the tiles run an SPMD program from reset, and BlackParrot runs its own bare-metal program (`hello_world` from black-parrot-sdk). They never talk to each other. BlackParrot's I/O goes to the ARM because BlackParrot's "host" coordinate points there.

## What a BlackParrot host runtime needs

| Piece | Today | Needed |
|---|---|---|
| Write tile configuration and launch symbols | ARM C++ (`bsg_manycore_cuda.cpp`) | The same writes as BlackParrot MMIO stores ([R3, host side](r3-tile-execution-model.md#host-side)): a small C library on BlackParrot |
| Find kernel symbol addresses | ARM reads the ELF at run time | Resolve at build time: the tile ELF's symbol table becomes a generated header in BlackParrot's program |
| Load tile program text and data | ARM, through the NBF | Keep using the NBF for the first load. Swapping programs at run time is a later question (R1-Q3). |
| Receive finish signals | ARM, through the host FIFO | Tiles store into BlackParrot's scratchpad. BlackParrot polls it, or is woken through the CLINT. |
| Allocate device memory | ARM, in the CUDA-Lite allocator | A bump or arena allocator in BlackParrot over the manycore DRAM range |
| Print and finish | Already works (`ps.cpp:202-226`) | Unchanged |

BlackParrot runs bare metal from black-parrot-sdk. Linux would need more DRAM and isn't needed for this work.

## Open questions

| ID | Question | Where |
|---|---|---|
| R1-Q1 | Exact 40-bit MMIO base constants for the tile and vcache windows. Write a one-word test from BlackParrot to a tile. | M2 |
| R1-Q2 | Does BlackParrot have cache-flush/invalidate instructions or CSRs we can use for bulk readback (e.g., `fence.i`, cache mode CFG registers at 0x0020_0204/0404)? | M2 |
| R1-Q3 | Can BlackParrot load a new tile program at run time (write `.text` through MMIO to DRAM, invalidate tile instruction caches)? | M2 or later |
| R1-Q4 | Cost of one BlackParrot→tile store and one tile→BlackParrot scratchpad store, compared with the ARM path. | M2 microbenchmark |
