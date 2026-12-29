# R10: one C file for BlackParrot and the tiles

**Status:** complete (2026-12-27). It combines source reading (koicc at `04840f8`, HammerBlade RTL) with three measurements on the board and one prototype.
**Question:** How does a single C file become a BlackParrot program plus a tile program? What must a Clang plugin built on koicc's architecture do, and what stops data from being shared between the two?
**Answer:**
- **Keep koicc's split.** A device pass runs Clang with the plugin on the source and writes generated files. The host pass compiles the unmodified source with the ordinary host compiler, and a driver links the results.
  - A prototype plugin builds in 5 seconds against koicc's LLVM 21.1.8 as a `MODULE` loaded by that `clang`.
  - It sees `annotate("koibl_stage")` on a function under `--target=riscv32-unknown-elf`.
- **The tile program is the source with the host-only definitions removed**, not code pieced together from the source. Macros, types and helpers stay as written. The plugin decides which functions are device code by walking the call graph from the stage functions.
- **The two sides share data only through DRAM laid out identically for RV64 and RV32.** Pointers, `long` and `size_t` change size between the two, so shared types may not contain them. That check is the plugin's main job besides finding stages.
- **BlackParrot reaches DRAM through the vcache window.** It's coherent with the tiles and costs 59 cycles per word to load and 24 to store ([bringup.md B11](../bringup.md#b11b12-blackparrot-as-host-m1-p6-2026-12-27)). That's enough for graph descriptors and results, but not for bulk data.

## Contents

- [koicc's architecture, and what koibl keeps](#koiccs-architecture-and-what-koibl-keeps)
- [Which functions are device code](#which-functions-are-device-code)
- [Making the tile source: strip, don't extract](#making-the-tile-source-strip-dont-extract)
- [Data the two sides share](#data-the-two-sides-share)
- [How BlackParrot names a stage](#how-blackparrot-names-a-stage)
- [Compilers](#compilers)
- [Running stages on BlackParrot](#running-stages-on-blackparrot)
- [Open questions](#open-questions)

## koicc's architecture, and what koibl keeps

From [R2](r2-koicc-backend.md#how-koicc-compiles-a-file) and koicc's `device/plugin.cpp`, `device/main.cpp`, `device/attrs.cpp`, `device/stub.cpp`:

| koicc | koibl |
|---|---|
| Keywords in `koi.h` become `annotate(...)` attributes when `__KOI_DEVICE__` is defined (`attrs.cpp:1-8`) | `koibl.h` maps `__stage__` to `annotate("koibl_stage")` and `__host__` to `annotate("koibl_host")` |
| One core (`koi::createConsumer`) with two front ends: a plugin (`plugin.cpp`, `-fplugin=`) and a standalone tool (`main.cpp`) | The plugin front end only: `clang -fsyntax-only -fplugin=koibl-plugin.so`. A standalone tool can come later, as in koicc. |
| The device pass emits shader code plus `foo.stub.c` (launch stubs, link anchors) | It emits `foo.koibl.dev.c` (the tile source) and `foo.koibl.host.c` (BlackParrot's stage table) |
| The host pass compiles the unmodified source; device bodies also become host C (plan.md, "plugin-free host pass") | The same. Stage bodies compile for BlackParrot too, which allows running a graph on BlackParrot ([below](#running-stages-on-blackparrot)). |
| `koicc` (C++) runs the passes and merges objects with `cc -r` | `koiblcc` runs the plugin, the tile build and the BlackParrot build, and passes the tile program's addresses to the host build |

The plugin on Linux is a `MODULE` without Clang's libraries: Clang's symbols come from the `clang` that loads it (`koicc/device/CMakeLists.txt`, `KOI_BUILD_PLUGIN`). Prototype build:

    clang++ -shared -fPIC -std=c++17 -fno-rtti -I$LLVM/include $(llvm-config --cxxflags | grep -o '\-D[^ ]*') -o koibl-plugin.so p.cpp
    clang --target=riscv32-unknown-elf -fsyntax-only -fplugin=./koibl-plugin.so -Xclang -plugin -Xclang koibl t.c
    → step : koibl_stage (def)

## Which functions are device code

- The stage functions are the roots (`__stage__`).
- Device code is every function reachable from a root through direct calls.
- A function marked `__host__` or reached only from host code is host-only.

Rules the plugin enforces on device code, and why:

| Rule | Why |
|---|---|
| No recursion (no cycle in the call graph) | Tile stacks share 4 KB with globals and on-chip queues. Stack depth must be bounded and computable later (R10-Q2). |
| No indirect calls | The call graph must be complete for the reachability above. |
| No calls to `__host__` functions or to BlackParrot's library (`koibl_bp_*`) | They don't exist on the tiles |
| No mutable globals, except those marked `__device__` | A tile's globals are in its own 4 KB. A global that BlackParrot sets wouldn't be seen by the tiles. |
| Stage signature `koibl_status f(S *state, koibl_io *io)` | The worker loop calls every stage the same way ([milestone1.md 4.2](../planning/milestone1.md#42-stages-state-and-the-stage-table)) |

These match koicc's device-language rules (no recursion, no function pointers, no mutable globals; R2) except for 64-bit integers and `double`. Those are allowed but slow on RV32IMAF (software routines), so the plugin warns.

## Making the tile source: strip, don't extract

Two ways to get the tile source:

| Option | How | Problem |
|---|---|---|
| Extract | Print the device functions and the declarations they use | Must also find every macro, type, `enum` and `static inline` helper used. Clang's AST printer drops macros and comments. |
| **Strip** (chosen) | Copy the file and delete the bodies of host-only function definitions and host-only globals, using Clang's `Rewriter` on source ranges | Host-only code must still parse for RV32. Plain C that calls BlackParrot's library through `koibl.h` declarations does. |

Stripping keeps every line number the same, which keeps tile-side compiler errors pointing at the user's file: deleted text becomes blank lines, and the generated additions come after the last line. The plugin appends:
- the device stage table `koibl__kinds[] = { step0, step1, ... }`;
- the tile `main()`, which calls the runtime's `koibl_device_main(koibl__kinds, n)`.

## Data the two sides share

BlackParrot is RV64 (LP64) and the tiles are RV32 (ILP32F):

| C type | RV64 LP64 | RV32 ILP32F |
|---|---|---|
| `int`, `int32_t`, `float` | 4 / 4 | 4 / 4 |
| `long`, `size_t`, pointers | **8** / 8 | **4** / 4 |
| `long long`, `int64_t`, `double` | 8 / 8 | 8 / 8 (aligned to 8 in both ABIs) |

Every type that crosses between the two sides must have the same layout in both ABIs. Those are a stage's `State`, queue item types, and parameters in `State`. So **shared types may contain only fixed-width integers, `float`, `double`, arrays and structs of those**. A reference to device memory is a `koibl_dptr` (`uint32_t`, a manycore address). The plugin checks every `State` type (the pointee of a stage's first parameter) and reports the offending field.

## How BlackParrot names a stage

BlackParrot can't hold a tile function's address in a useful way, and it doesn't need to. The plugin numbers the stage functions 0..n−1 in source order:
- the tile table `koibl__kinds[k]` holds the device function;
- BlackParrot's table `koibl__host_kinds[k]` (in `foo.koibl.host.c`) holds the host function's address, its name and `sizeof(State)`.

`koibl_stage_new(g, my_step, &state, sizeof state)` on BlackParrot looks `my_step` up in that table and stores the number `k` in the graph descriptor. A tile's runtime turns `k` back into `koibl__kinds[k]`. No address crosses between the programs, except the tile mailbox's, which the driver takes from the tile ELF's symbol table as in M1 P6 (`hb_prebuild_bp`).

## Compilers

| Pass | Compiler | Why |
|---|---|---|
| Plugin | koicc's Clang 21.1.8, `--target=riscv32-unknown-elf`, `-D__KOIBL_DEVICE__`, `-fsyntax-only` | The device ABI decides sizes in the checks. LLVM 21.1.8 has the RISC-V targets (`llc --version`). |
| Tiles | The manycore GCC (`zynq-parrot/install/bin`, through `bench.mk`) | Proven with the manycore's start-up code, linker script and libraries in M1. Clang for the tiles (R2-Q1) isn't needed now. |
| BlackParrot | `riscv64-unknown-elf-gcc` 15 with `dramfs.specs` and `perch.specs` | As `hb_prebuild_bp` in M1 P6 |

## Running stages on BlackParrot

Because the host pass compiles stage bodies for BlackParrot too, BlackParrot can run a whole graph itself: the same `koibl_io` interface over queues in its own memory, with a sequential scheduler that follows the same rules. This gives:
- a **reference result** from the same source, which tests compare against the tiles;
- a way to debug a stage without the manycore.

The cost is a second, small implementation of `koibl_pop`, `koibl_emit` and queues for BlackParrot. Without one, the host pass doesn't link, because stage bodies call those functions.

## Open questions

| ID | Question | Where |
|---|---|---|
| R10-Q1 | Can BlackParrot use its cached DRAM path plus a cache flush for bulk data (scene input, output image), instead of the vcache window at 24–59 cycles per word? Related: R1-Q2. | M3 (the image readback) |
| R10-Q2 | Per-stage stack depth from the call graph plus GCC's `-fstack-usage`, checked against the 4 KB DMEM budget | M2 P3 if cheap, else M3 |
| R10-Q3 | Does the plugin need the standalone-tool form (as koicc's `koi-device`) for distribution? | Later |
