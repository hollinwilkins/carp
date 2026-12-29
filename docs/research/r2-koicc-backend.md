# R2: koicc internals and where a HammerBlade backend fits

> **Direction changed after this was written (User, 2026-12-27):** koibl is graph-only. There is no GPU-style kernel model on HammerBlade, and koicc itself isn't used. koibl gets a new Clang plugin built on koicc's architecture ([overview](../planning/overview.md#32-m2-koibl-the-graph-api-and-its-compiler-plugin)). The compile-pipeline sections below still describe that architecture. The sections on workgroups, barriers, subgroups and textures no longer apply.

**Status:** complete from source reading (2026-12-27), koicc at `04840f8`.
**Question:** How does koicc compile and run kernels today? Which parts can a HammerBlade backend reuse, and what must be new?
**Answer:**
- **The closest model is the CPU runtime (koicc M11).** koicc already compiles every kernel body as plain C, and the CPU runtime calls it once per invocation with the built-ins in thread-local variables. A HammerBlade backend can reuse that model, with two differences:
  - the kernel bodies must be compiled a **third time**, for the tiles' RV32IMAF target;
  - the invocations of a workgroup must run on a tile that has 4 KB of local memory.
- **Barriers are the hard part.** The CPU runtime gives each invocation its own 256 KB fiber stack and switches stacks at each barrier. That can't fit in a tile's memory. The two workable options are:
  - fibers with small stacks in DRAM: simple, slow, enough for M1;
  - having koicc split kernels at barriers (loop fission), the same transformation that `koi_yield()` needs later.
- **Subgroups already have a size-1 fallback** (`koi.h:3264, 21872`). koivg checks the subgroup size and uses non-subgroup sort variants when it isn't 32 (`koivg.h:43535-43537`).
- **Textures and draws are new work.** koivg's GPU path needs textures and a few vertex/fragment draws ([R6](r6-koivg-anatomy.md)). HammerBlade has neither, so the backend must emulate textures as buffers, and koivg's draws must become compute kernels in our copy.

## Contents

- [How koicc compiles a file](#how-koicc-compiles-a-file)
- [How the CPU runtime runs kernels](#how-the-cpu-runtime-runs-kernels)
- [What a HammerBlade backend needs](#what-a-hammerblade-backend-needs)
  - [A device compile for the tiles](#a-device-compile-for-the-tiles)
  - [Mapping workgroups and invocations to tiles](#mapping-workgroups-and-invocations-to-tiles)
  - [Barriers](#barriers)
  - [Workgroup memory and subgroups](#workgroup-memory-and-subgroups)
  - [Host runtime, memory and copies](#host-runtime-memory-and-copies)
  - [Textures and draws](#textures-and-draws)
- [Open questions](#open-questions)

## How koicc compiles a file

From `koicc/docs/planning/plan.md` ("Toolchain", lines 1244-1340) and `driver/koicc.cpp`:

1. **Device pass:** Clang (pinned LLVM 21.1.8) runs with the `koi-device` plugin. It checks the device-language rules and emits shader code for each GPU backend:
   - WGSL from `device/emitter.cpp`;
   - GLSL, MSL, HLSL and GLES from `device/glsl.cpp`, `device/msl.cpp`, `device/hlsl.cpp` and `device/gles.cpp`.
   It also writes `foo.stub.c`, which holds the shader fragments, launch stubs and link anchors.
2. **Host pass:** the user's own C compiler compiles the unmodified source. Under this pass `koi.h` defines `__device__`, `__compute__` and the rest as plain C. So **every kernel body is also compiled as host C** and linked into the program as code that GPU contexts never call (plan.md, "Attributes and the plugin-free host pass").
3. **Stub compile and merge:** `cc -r` joins the host object and the stub object into `foo.o`.

The device language already rejects what tiles can't do either: recursion, function pointers, `double`, 64-bit integers, `goto` and mutable globals (plan.md, "Goals and non-goals"). The vanilla core is RV32IMAF, so `float` and 32-bit integers are native.

## How the CPU runtime runs kernels

`koi.h:19443-19470` describes it:

- A launch calls the kernel's host body (`koi__kernel.host`, a thunk in the launch stub) **once per invocation**. The built-ins (`koi_global_id`, `koi_local_id`, `koi_subgroup_size`, …) are `_Thread_local` variables that the runtime sets first (`koi.h:2793`).
- Workgroups run in parallel on a thread pool. Invocations of one workgroup run one after another.
- If a kernel may reach a barrier (flag `KOI__BARRIER`, `koi.h:7050`), each invocation becomes a **fiber with a 256 KB stack** (`KOI__FIBER_STACK`, `koi.h:19474`). A barrier switches to the next fiber; minicoro provides the context switch.
- `__workgroup__` variables are `_Thread_local` in a section `koi_wg`, cleared at the start of each workgroup (`koi.h:2696`).
- A subgroup is one invocation (`koi.h:3264`; `__koi_builtin_subgroup_size = 1`, `koi.h:21872`).
- Launches are synchronous.

The same runtime runs compute kernels for the GLES 2.0 and GLES 3.0 backends (`koi.h:3529-3530`). So kernels written for GPUs already run correctly with subgroups of one and with fiber barriers.

## What a HammerBlade backend needs

### A device compile for the tiles

The host pass builds for the host (ARM in M1, BlackParrot later). The tiles need **the same kernel bodies compiled for RV32IMAF** and linked into a manycore ELF with the manycore's start-up code and linker script ([R3](r3-tile-execution-model.md#local-memory)). That's a third compile per file. Two ways to do it:

| Option | For | Against |
|---|---|---|
| Clang 21 (koicc's pinned compiler) with `--target=riscv32 -march=rv32imaf -mabi=ilp32f` | One front end for all passes; same diagnostics | Must link with the manycore GCC toolchain's newlib and start-up code; check that address-space handling matches `manycore-llvm-pass` |
| The manycore GCC 9.2 (`riscv32-unknown-elf-dramfs`) | Proven with upstream's libraries | An old GCC; koi.h must parse with it |

Each kernel needs a **tile-side entry**: a function that reads the argument block, sets the built-ins and loops over invocations. CUDA-Lite's idle loop ([R3, tile side](r3-tile-execution-model.md#tile-side)) can call it like any kernel.

### Mapping workgroups and invocations to tiles

A koi kernel has a fixed workgroup size; koivg uses 256 for most kernels ([R6](r6-koivg-anatomy.md)). The board has 4 tiles. Options:

| Option | Workgroup | Invocation | Notes |
|---|---|---|---|
| A | one tile | a loop iteration on that tile | Works with any workgroup size. Like the CPU runtime. **(Claude, tentative)** |
| B | a tile group | one tile | Needs workgroup size ≤ tiles: 4 on the board, 128 in a Cell. koivg's 256 doesn't fit. |
| C | a tile group | a loop iteration, spread over the group's tiles | Later: for large tile groups that share work |

With option A, the grid's workgroups are spread over the tiles by the persistent-worker scheme ([R4](r4-forward-progress.md)), not by one host round trip per workgroup.

### Barriers

| Option | How | Cost |
|---|---|---|
| Fibers in DRAM | One small stack per invocation in DRAM (256 invocations × ~1 KB = 256 KB per tile). Context switch saves 13 callee-saved registers and `sp`. | Every local spill and switch goes to DRAM through the vcaches. Simple; enough for correctness in M1. |
| Loop fission | koicc splits the kernel at each barrier. Each piece runs as a loop over all invocations, and variables live across a barrier move into per-invocation arrays (MCUDA; [R7](r7-related-work.md)). | Real compiler work in `koi-device`. It's the same transformation as lowering `koi_yield()`, so it pays twice. |
| Smaller workgroups | The backend reports a smaller maximum workgroup size | koivg hard-codes 256 and would need changes everywhere |

### Workgroup memory and subgroups

- **Workgroup memory:** koivg asks for up to 16 KB (the `smem16k` sort variants), and tiles have 4 KB in total. With option A, `__workgroup__` variables live in DRAM per tile (through the vcache), or in local memory when they fit. The backend reports the workgroup-memory limit in `koi_limits` from what fits.
- **Subgroups:** report subgroup size 1 as the CPU runtime does. koivg then skips its 32-wide subgroup sort variants (`koivg.h:43535-43537`).

### Host runtime, memory and copies

- **Host runtime:** a new context type in our copy of `koi.h`, `KOI_BACKEND_HAMMERBLADE`. In M1 it calls a C version of CUDA-Lite's launch path on the ARM (decision Q3). From M2 it runs on BlackParrot ([R1](r1-blackparrot-host.md)).
- **Device memory:** `koi_malloc` returns a manycore DRAM address (a 32-bit EVA). Device pointers are already a distinct type (`koi_dptr`, koicc M20).
- **Copies:**
  - **Through the network:** the ARM writes manycore DRAM with packets, one word each, slow.
  - **Directly:** on the KV260 the manycore's DRAM *is* the u-dma-buf region the ARM can map ([bringup.md](../bringup.md)), so a bulk copy can be a plain memory copy.
  - The vcaches don't see direct writes, so a direct copy needs a vcache flush or invalidate around it (R2-Q3).

### Textures and draws

koivg's GPU path declares `koi_texture2d` parameters (about 100 uses) and draws with vertex/fragment shaders in a few places ([R6](r6-koivg-anatomy.md)). The HammerBlade backend can treat a texture as a buffer with a known layout, and support `koi_texture_load` and nearest/linear sampling in software. koivg's draw calls (`koi_draw`) have to be rewritten as compute in our copy of koivg. They're mostly copies and effect passes.

## Open questions

| ID | Question | Where |
|---|---|---|
| R2-Q1 | Clang 21 or the manycore GCC for the tile compile? Try both on `koi.h` with a small kernel. | M1 |
| R2-Q2 | Barriers in M1: fibers with stacks in DRAM, or loop fission in `koi-device` right away? | M1 open question |
| R2-Q3 | How does the ARM flush or invalidate the vcaches around a direct DRAM copy? (Upstream has a vcache flush via tag packets; find the API.) | M1 |
| R2-Q4 | Which koi texture operations does koivg's compute path use (load, sample, store, formats)? That sets the size of the texture emulation. | M3 |
