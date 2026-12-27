# HammerBlade + BlackParrot bring-up: lab notebook

Commands run from the repo root unless noted. Times are wall-clock on this
machine: 16 threads, 30 GB RAM, Ubuntu 26.04.1, kernel 7.0, host GCC 15.2.

Quick start (after the one-time setup in §2.2):

```
scripts/zp-patches.sh apply          # optional: stricter pass/fail (§2.5)
scripts/hb-sim.sh                    # manycore hello (1 tile) + BP hello_world
scripts/hb-sim.sh hello hello_world 2 2
scripts/hb-sim.sh bsg_barrier_amoadd_test hello_world 2 2
scripts/zp-patches.sh revert         # before committing
```

## Layout

| Path | What |
|---|---|
| `zynq-parrot/` | Upstream ZynqParrot as a git submodule. **Never edited in place.** |
| `patches/<submodule-path>/NNNN-*.patch` | Our patches to upstream; `scripts/zp-patches.sh apply/revert/status` |
| `scripts/` | `build-host-tools.sh`, `env.sh`, `hb-sim.sh`, `zp-patches.sh` |
| `sim/debug/` | Debug-only SV (e.g. a `bind`-based BP trap monitor) |
| `docs/` | This notebook |
| `tools/` (gitignored) | Project-local host-tool prefix `tools/host` and source tarballs |
| `logs/` (gitignored) | Raw build and run logs |

ZynqParrot's build writes into `zynq-parrot/{install,work,riscv,bsg_cadenv}`,
which upstream's `.gitignore` already covers. Generated machine files land in
`import/bsg_replicant/machines/<machine>/`, which that repo also ignores. So
`git -C zynq-parrot status` stays clean unless our patches are applied.

---

## Phase 1: repository setup (2026-12-27)

```
git submodule add https://github.com/black-parrot-hdk/zynq-parrot.git zynq-parrot
cd zynq-parrot && make checkout          # 4m32s, logs/checkout.log
```

ZynqParrot is pinned at **`88e21981ff19b3d7fe408cda251c3ddade05ba88`** (master,
2026-06-16, "Merge pull request #127 … add-bp-minimal-readme").

Its submodules, at the commits it records:

| Submodule | Commit | describe |
|---|---|---|
| import/black-parrot | e5b3d039 | |
| import/black-parrot-subsystems | cf7b1596 | 2026.12.08-2012d85~9 |
| import/black-parrot-tools | 95b515fe | 2026.12.06-60b4987~12 |
| import/black-parrot-sdk | 358fc159 | 2026.12.07-816dddc~19 |
| import/bsg_manycore | 5f7572bd | bigblade-rc1-…-225 |
| import/bsg_replicant | 83e2441b | bigblade-rc1-…-86 |
| import/basejump_stl | b17588e1 | bigblade-rc1-…-419 |
| import/HardFloat | aaf5736d | |

Tools pinned inside those: Verilator **v5.030** (black-parrot-tools),
Dromajo 8c0c1e3, the BP SDK riscv-gnu-toolchain 311e70f (tag 2026.01.23,
GCC 15.2.0, binutils 2.45). The manycore toolchain is BSG's fork
`bespoke-silicon-group/riscv-gnu-toolchain` branch
`bsg_custom_git_modules_noqemu`, HEAD bd655224 (GCC 9.2.0, binutils 2.32).

What didn't work:

- `make checkout` stopped at its last step,
  `make -C import/bsg_manycore/software/riscv-tools checkout-riscv-gnu-tools`.
  bsg_manycore's `machines/paths.mk:76-79` includes `../bsg_cadenv/cadenv.mk`
  unless `IGNORE_CADENV` is set. **Fix:** `export IGNORE_CADENV=1`; the
  hammerblade `Makefile.design` sets it too. Re-ran that step on its own
  (1m05s).
- `make checkout` also runs `checkout-llvm` (BSG's LLVM fork). Skipped:
  only `prep_bsg` needs it, and `paths.mk:89-90` says it wants GCC < 12.

Other notes:

- The default checkout also clones Linux, Yocto, SPEC wrappers etc. inside
  black-parrot-sdk. The whole `zynq-parrot/` tree is now **23 GB**, including
  builds.
- Remote: `origin = git@github-hammerblade:hollinwilkins/hammerblade-bringup.git`
  (ssh alias with deploy key `~/.ssh/id_ed25519_hammerblade`). Nothing pushed yet.

---

## Phase 2: tools and Verilator cosim (2026-12-27)

### 2.1 Inventory

| Tool | Found | Upstream expects | Status |
|---|---|---|---|
| Verilator | `/usr/bin/verilator` 5.032 | 5.030 (built by `prep_lite` into `zynq-parrot/install/bin`) | **Using pinned 5.030** |
| Host GCC | 15.2.0 only (also clang 21) | bsg_manycore `paths.mk:85-87` says Verilator wants GCC < 14; LLVM wants < 12 | Works for everything built so far |
| Vivado / Vitis | `~/Xilinx/2026.2` (Vivado v2026.2, SW build 6713330; Vitis 2026.2.0) | `Makefile.env`: `VIVADO_VERSION ?= 2022.1`, `VIVADO_PATH ?= /tools/Xilinx/Vivado` | Phase 3: set `VIVADO_PATH`/`VIVADO_VERSION`; IP versions in tcl may need bumps |
| PetaLinux | none | 2022.1 | Probably not needed: KV260 runs Ubuntu + `xmutil` (pico-f8 flow) |
| RV64 newlib (BP) | none, built: `riscv64-unknown-elf-*` GCC 15.2.0 | black-parrot-sdk `gnudramfs` | OK |
| RV32 (manycore) | none, built: `riscv32-unknown-elf-dramfs-*` GCC 9.2.0 | bsg_manycore `riscv-tools` | OK; GCC 9.2 builds fine with host GCC 15 |
| Vivado's bundled RISC-V gcc | `~/Xilinx/2026.2/gnu/riscv` | unused | Not used |
| Python | 3.14.4, pyyaml 6.0.3 | `docker/requirements.txt` | OK. `python` (unversioned) **missing**, see §2.3 |
| Boost (coroutine2) | missing | 1.82.0 (Dockerfile) | Built locally |
| cmake / ccache / dtc / git | 4.2.3 / 4.12.3 / 1.7.2 / 2.53.0 | | OK |
| m4, autoconf, automake, libtool, bison, flex, texinfo, gawk, help2man, GMP/MPFR/MPC headers, expat | missing | Dockerfile apt list | Built locally |

**System packages that would replace the local builds.** Not installed,
because sudo needs a password. This is upstream's `docker/Dockerfile.ubuntu24.04`
list minus what's already here:

```
sudo apt install default-jre autoconf automake autotools-dev gawk help2man \
  libfl2 libfl-dev flex bison mold libgoogle-perftools-dev libtool tcl-dev \
  libreadline-dev gperf virtualenv texinfo libgmp-dev libmpfr-dev libmpc-dev \
  z3 opam gettext tcsh libtinfo-dev python3-dev python3-venv \
  libboost-dev libboost-context-dev libboost-coroutine-dev libexpat1-dev \
  libelf-dev python-is-python3
```

None of these are needed now that `tools/host` exists. `opam`/`z3`/sail
are only for `prog_bsg` (riscv-arch tests).

### 2.2 One-time setup (exact commands)

```
scripts/build-host-tools.sh          # 3m44s, + boost 1m12s; → tools/host
source scripts/env.sh                # PATH/CPATH/LIBRARY_PATH/LD_LIBRARY_PATH
export IGNORE_CADENV=1
cd zynq-parrot
make -j16 prep_lite                  # 31m47s: BP libs, verilator, dromajo,
                                     #   RV64 gnudramfs toolchain, bedrock,
                                     #   bootrom, bp-demos, bp-tests, riscv-tests
RISCV_INSTALL_DIR=$PWD/install \
  make -C import/bsg_manycore/software/riscv-tools build-riscv-gnu-tools
                                     # 10m24s (ran in parallel with prep_lite)
```

Notes:
- `build-host-tools.sh` sets `CFLAGS=-O2 -std=gnu17`. GCC 15 defaults to
  C23, and m4 1.4.19's gnulib fails with "expected identifier or '(' before
  'int'" in `gl_list.h`.
- **Run `make prep_lite` with `-j`.** Upstream's top-level recipe
  doesn't pass one, so a plain `make prep_lite` builds Verilator and GCC
  serially. I stopped a serial run after ~10 min; touchfiles let `-j16`
  resume where it left off.
- The manycore toolchain is the `prep` step, not `prep_lite`. Installing it
  into `zynq-parrot/install` (via `RISCV_INSTALL_DIR`) is what the
  hammerblade Makefiles expect (`Makefile.env`: `RISCV_INSTALL_DIR ?= $(ZP_INSTALL_DIR)`).

### 2.3 Building the hammerblade Verilator model

```
cd zynq-parrot/cosim/hammerblade-example/verilator
make build BUILD_ARGS="-j 16"        # clean build 35s (ccache cleared):
                                     #   744 modules, 2.4 GB of sources in
                                     #   → 68 MB C++, 145 files
```

Two failures on the way, both environment problems, not upstream RTL bugs:

1. `%Error: bsg_bladerunner_pkg.sv:14:558: Number is missing value digits: 32'b`.
   bsg_replicant `hardware/hardware.mk:119-121` (`charv2hex`) runs bare
   `python`. With no `python` on PATH, the memsys-ID ROM entry
   (`hardware.mk:130`) comes out empty. **Fix:** `build-host-tools.sh` links
   `tools/host/bin/python → python3` (the same thing `python-is-python3` does),
   then delete the stale generated `bsg_bladerunner_*.rom` files under
   `import/bsg_replicant/machines/<machine>/`.
2. `fatal error: boost/coroutine2/all.hpp: No such file or directory`
   (`cosim/include/common/bsg_axil.h:17`; the libs are named in
   `cosim/mk/Makefile.sim:51-53`). **Fix:** Boost 1.82.0 coroutine, context
   and system in `tools/host`. `env.sh` adds it to `LD_LIBRARY_PATH`.

### 2.4 Running: results

Commands and output (also `scripts/hb-sim.sh`, which does all of this):

```
make run skip_zeros=0                                         # 1x1, default NBF
make run skip_zeros=0 bsg_tiles_X=2 bsg_tiles_Y=2             # 2x2
make run skip_zeros=0 bsg_tiles_X=2 bsg_tiles_Y=2 \
     NBF_FILE=bsg_barrier_amoadd_test.hello_world.nbf
```

`NBF_FILE=<manycore spmd program>.<BP program>.nbf`. Delete `*.riscv32`,
`*.rv64o`, `combined.riscv` and `*.nbf` in the verilator dir when you change
the program or tile counts, because Make keeps the old ones (§2.6).

| Run | Result | Wall time | Sim time |
|---|---|---|---|
| `hello` 1×1 + BP `hello_world` | PASS, BP code 0 | 1m31s | 21 ms |
| `hello` 2×2 + BP `hello_world` | PASS, BP code 0, all 4 tiles report | 1m47s | — |
| `bsg_barrier_amoadd_test` 2×2 + BP `hello_world` | PASS, BP code 0 | 1m13s | 19 ms |

Simulation speed is ≈ 280 µs of simulated time per wall second, on one thread
(ACLK 20 MHz in the model, so about 5.6k cycles/s). Peak RSS is 1.3 GB, mostly
the 1 GB `bsg_nonsynth_axi_mem` array. Most of the wall time is NBF loading
over the simulated AXI-Lite link (~19 ms of sim time) before tiles are
unfrozen.

Output of the 2×2 `hello` run (patched harness, §2.5):

```
[INFO][RX] Unfreezing tile t=27807700000, x=  2, y=  2
[INFO][RX] Unfreezing tile t=27810150000, x=  3, y=  2
[INFO][RX] Unfreezing tile t=27812550000, x=  2, y=  3
[INFO][RX] Unfreezing tile t=27815000000, x=  3, y=  3
BSG-INFO:    Errant request packet: 1260 0      <- each tile's io_store of __bsg_x
BSG-INFO:    Errant request packet: 1260 1
BSG-INFO:    Errant request packet: 1260 0
BSG-INFO:    Errant request packet: 1260 1
Manycore>> Hello from core 1, 1 in group origin=(0,0).
Manycore>> Values in DRAM:ffffffff,00000001,0000000f,80000000,
Manycore stderr>> Hello!
BSG-INFO:    MC finish packet received 1
Hello World!                                     <- BlackParrot
BSG-INFO:    BP finish packet received 1 (code 0)
BSG-INFO:    BSG PASS
```

`bsg_barrier_amoadd_test` (`bsg_manycore/software/spmd/bsg_barrier_amoadd_test/main.c`):
for 7 rounds, every tile does `amoadd` on its own DRAM word, `fence`s, joins
an amoadd-based software barrier, and checks its neighbour's counter. Only
tile 0 calls `bsg_finish`, and only after all 7 rounds. A failing tile would
stop before the next barrier, so tile 0 would hang. A PASS therefore means
all four tiles completed every round.

Note: the machine `pod_X1Y1_mesh_X2Y2_hbm_one_pseudo_channel` has
`BSG_MACHINE_ENABLE_HW_BARRIER = 0` (its `Makefile.machine.include`), so the
`barsend`/`barrecv` hardware barrier isn't in this build. The amoadd software
barrier is what works here.

### 2.5 The BlackParrot "PASS" that wasn't (important)

With upstream defaults (`skip_zeros=1`), the run prints **BSG PASS**, but
BlackParrot never reaches `main`.

Symptoms: no BP characters. `ZYNQ_PS_DEBUG=1` shows the only BP packet is
EPA `0x2000` (finish) with payload `0x00000001`. `bp_me_manycore_mmio`
encodes a byte store with `bsg_manycore_reg_id_encode`, which fills the
unused lanes with `reg_id`, so the low byte is the code: `bp_finish(1)`.

To find the trap, I bound a monitor into `bp_be_csr`
(`sim/debug/bp_trap_monitor.sv`; `TRAPMON=1 REBUILD=1 scripts/hb-sim.sh`).
It printed:

```
[BP-TRAP] … mepc=ffffffe680000230 mcause=1 mtval=ffffffe680000230
```

mcause 1 is an **instruction access fault** at `register_fini`
(`0x80000230`), reached through a function pointer that `__libc_init_array`
loads from `.init_array`. The crt trap handler (`handle_trap`, `0x800002a2`
in `hello_world.riscv`) calls `exit(mcause)`, and that becomes
`bp_finish(1)`. The PC's upper 32 bits are garbage, so the upper word of the
64-bit pointer read from DRAM was non-zero.

Root cause:
- The Verilator harness calls `contextp->randReset(2)`
  (`cosim/include/verilator/bsg_zynq_pl.h:43`). That randomizes **all**
  initial state, including the DRAM model's `ram[]`.
- `bsg_nonsynth_axi_mem` (`basejump_stl/bsg_test/bsg_nonsynth_axi_mem.sv:200-203`)
  returns `init_data_p` (0 here) only for X bits. 2-state Verilator has no X,
  so unwritten DRAM reads back as random data.
- The NBF generator's `skip_zeros=1` (`Makefile.collateral`; `nbf.py:356`)
  doesn't write zero words, on the assumption that DRAM starts zeroed.
  That holds in VCS/Xcelium (4-state) but not in Verilator.
- `ps.cpp` counts any BP finish packet as done and never checks the code. So
  upstream CI, which only greps for "BSG PASS" (`ci/sim-example.sh`), passes
  anyway.

The manycore `hello` output is also corrupted with `skip_zeros=1` (stray bytes
and a duplicated line). Same cause, probably via the printf lock word in DRAM.

**Fix:**
- `skip_zeros=0`. `hb-sim.sh` always passes it. The NBF grows from 8087 to
  8683 lines for `hello` + `hello_world`.
- `patches/zynq-parrot/0001-hammerblade-example-report-finish-codes.patch`
  makes `ps.cpp` print the BP finish code and return nonzero, giving
  BSG FAIL, if it isn't 0. It also handles `bsg_fail()` (EPA `0xEAD8`) from
  the manycore. Verified: with `skip_zeros=1`, it turns the false PASS into
  `BP finished with nonzero code 1` / BSG FAIL. With `skip_zeros=0`, PASS
  with code 0.

Both are worth upstreaming (or zeroing the DRAM model in the harness instead).

### 2.6 Smaller notes and gotchas

- Three `[BSG_ERROR] When the returned_fifo is full …` / `$finish` lines
  appear **during reset**, from BP's endpoint
  (`bsg_manycore_endpoint_standard.sv:385-391`). That check isn't gated by
  `reset_i`, so it sees the randomized state. Verilator's `$finish` doesn't
  stop the cosim loop. They're harmless, but they show up in every log.
- `[BP-TRAP]` lines at t=50000 and 100000 (before reset ends) are the same
  kind of artifact; `hb-sim.sh` filters them out.
- `Errant request packet: 1260 …` is `hello`'s own
  `bsg_remote_ptr_io_store(IO_X_INDEX,0x1260,__bsg_x)`, which `ps.cpp`
  doesn't decode. Expected.
- Make doesn't notice `bsg_tiles_X/Y` or `BUILD_ARGS` changes. A stale
  `hello.riscv32` produced a 2×2 run of a 1×1 binary (tile (0,0) printed
  and only one 0x1260 store arrived). `hb-sim.sh` deletes the per-program
  collateral every time, and `REBUILD=1` forces re-verilation.
- `objcopy` warns "allocated section `.blackparrot.dram' not in segment" when
  building `combined.riscv`. Harmless: `nbf.py` picks sections with
  `objcopy -j '*.dram'` (`nbf.py:121,172`), not segments.
- `ps.cpp` writes the (truncated) 64-bit `malloc` pointer as the DRAM base in
  simulation. That's fine there because DRAM is the RTL AXI model, but on the
  board the address must be a real physical buffer below 4 GB.

### 2.7 Status at end of phase 2

Working:
- Verilator cosim of `hammerblade-example`: BlackParrot (RV64) runs
  `hello_world` and exits 0, and the 2×2 manycore runs `hello` and an
  amoadd + fence + barrier kernel on all four tiles.
- All toolchains built in the project, with no sudo.

Blocked or not done:
- No VCS/Xcelium, so 4-state behaviour can't be checked.
- BSG LLVM isn't built (GCC < 12 required; only needed for `prep_bsg`).
- CUDA-Lite (`hb_mc_kernel_enqueue`, the `lr.w.aq` wait loop) isn't wired up
  in this example. `ps.cpp` loads a static SPMD image via NBF. Getting the
  bsg_replicant runtime onto the PS (or onto BP) is phase 4 groundwork.
