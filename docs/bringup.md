# HammerBlade + BlackParrot bring-up: lab notebook

Commands run from the repo root unless noted. Times are wall-clock on this
machine: 16 threads, 30 GB RAM, Ubuntu 26.04.1, kernel 7.0, host GCC 15.2.

Quick start (after the one-time setup in §2.2):

```
scripts/hb-sim.sh                    # manycore hello (1 tile) + BP hello_world
scripts/hb-sim.sh hello hello_world 2 2
scripts/hb-sim.sh bsg_barrier_amoadd_test hello_world 2 2
```

## Layout

| Path | What |
|---|---|
| `zynq-parrot/` | Our fork of ZynqParrot, [koivg/zynq-parrot](https://github.com/koivg/zynq-parrot), as a git submodule on its `koibl` branch: upstream plus our commits. Inside it, `import/bsg_manycore` is our fork too, [koivg/bsg_manycore](https://github.com/koivg/bsg_manycore), also on `koibl`. `.gitmodules` has `ignore = dirty`, because the toolchain builds edit nested submodules; `git status --ignore-submodules=none` shows that |
| `patches/replicant/NNNN-*.patch` | Our patches to bsg_replicant, for the clone in `build/replicant`; `scripts/hb-multicell.sh setup` applies them |
| `scripts/` | `build-host-tools.sh`, `env.sh`, `hb-sim.sh`, `hb-fpga.sh` (bitstream), `hb-board.sh` (KV260 package/install/load/run) |
| `board/kv260/` | PYNQ-free `bsg_zynq_pl.h`, on-board Makefile, overlay `.dts`, probe tools |
| `sim/debug/` | Debug-only SV (e.g. a `bind`-based BP trap monitor) |
| `docs/` | This notebook |
| `tools/` (gitignored) | Project-local host-tool prefix `tools/host` and source tarballs |
| `logs/` (gitignored) | Raw build and run logs |
| `build/` (gitignored) | `kv260/fw` (bit.bin, dtbo, shell.json) and `kv260/stage` (what gets copied to the board) |
| `CMakeLists.txt`, `.clangd.template` | The compile database for clangd only (`cmake -S . -B build/cmake`, then `cp .clangd.template .clangd`); the real builds are koiblcc, bench.mk and `scripts/` |

ZynqParrot's build writes into `zynq-parrot/{install,work,riscv,bsg_cadenv}`,
which upstream's `.gitignore` already covers. Generated machine files land in
`import/bsg_replicant/machines/<machine>/`, which that repo also ignores. So
`git -C zynq-parrot status` stays clean.

### Changing zynq-parrot and bsg_manycore

Our changes to zynq-parrot were patches 0001–0008 in `patches/zynq-parrot/`
until 2027-01-01. They are now commits on the fork's `koibl` branch, and older
notes that say "patch 0006" mean these:

| Patch | Commit | What |
|---|---|---|
| 0001 | `3929b66` | `ps.cpp` fails on nonzero finish codes; timestamps |
| 0002 | `46c0a0b` | The KV260 board |
| 0003 | `a98f810` | No `FREQ_HZ` on `CLK.RT_CLK` |
| 0004 | `6bd8a2c` | `bsg_mem_1rw_sync_mask_write_bit_from_1r1w` in the file list |
| 0005 | `aacfcd4` | Tile output while BlackParrot runs |
| 0006 | `7417d23` | manycore-example on the KV260 |
| 0007 | `95aa6ed` | manycore-example: pods in a row |
| 0008 | `7d2d4ad` | manycore-example: machines with koibl tiles |
| bsg_manycore 0001 | `a25a7e05`, in koivg/bsg_manycore | The vcache's `amoand` |

To change one, commit on its `koibl` branch and push it, then commit the new
submodule pointer in the repo around it, from the inside out: bsg_manycore,
zynq-parrot, koi-blade. To take in upstream, merge its `master` into `koibl`.
Merge, don't rebase: older commits point at commits on those branches.
The last merge was upstream's `795245e9` on 2027-01-02 (B56). A merge of
bsg_manycore may need a newer BaseJump STL too, which is upstream's repo at a
newer commit.

The hardware contexts are commit `96df6d48` in bsg_manycore. They are a build
option: `KOIBL_HWCTX=1 scripts/hb-fpga.sh` builds tiles with eight contexts,
and without it the core is upstream's.

A checkout from before the change: run `scripts/zp-patches.sh revert` before
pulling (the pull deletes the patches and the script). Then
`git submodule sync zynq-parrot`, `git submodule update zynq-parrot`, and the
same two for `import/bsg_manycore` from inside `zynq-parrot/`.

---

## Phase 1: repository setup (2026-12-27)

```
git submodule add https://github.com/black-parrot-hdk/zynq-parrot.git zynq-parrot   # now koivg's fork, see Layout
cd zynq-parrot && make checkout          # 4m32s, logs/checkout.log
```

ZynqParrot is pinned at **`88e21981ff19b3d7fe408cda251c3ddade05ba88`** (master,
2026-06-16, "Merge pull request #127 … add-bp-minimal-readme").

Its submodules, at the commits it recorded then (bsg_manycore and basejump_stl
have moved since, see B56):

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
- Remote: `origin = git@github-hammerblade:hollinwilkins/koi-blade.git`
  (ssh alias with deploy key `~/.ssh/id_ed25519_hammerblade`). The repo was
  `hammerblade-bringup` until 2026-12-28, then `carp`, then `koi-blade`
  the same day (user renames); the runtime's prefix went from `carp_` to
  `koibl_` with it (`koibl/koibl.h`, `koiblcc`). Log files from before the
  rename keep their `carp` names.
- `koibl_input`/`koibl_output` became `koibl_consume`/`koibl_produce`
  (2026-12-28, user's pick). Pub/sub names were turned down, because they
  suggest a broadcast, but the consumers of a queue split its records. The
  docs use the new names throughout.
- Working copy: `~/.t3/projects/koi-blade`. The old paths
  `~/.t3/projects/carp` and `~/.t3/projects/hammerblade-bringup` are
  symlinks to it, and the second must stay:
  `tools/host` (libtool `.la`, Boost cmake) and the builds under
  `zynq-parrot/` have the old absolute path baked in.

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
- Patch 0001 (now commit `3929b66` in the fork)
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

---

## Phase 3: KV260 port (2026-12-27)

### 3.1 The board

- AMD Kria KV260 (K26 SOM, `xck26-sfvc784-2LV-c`), Ubuntu 24.04.2 LTS,
  kernel `6.8.0-1036-xilinx`. ssh alias `kv260` (shared with pico-f8).
  Power is through pico-f8's smart plug:
  `/home/hollin/.t3/projects/pico-f8/scripts/kv260-power.sh {on,off,cycle}`.
  Serial console at `/dev/ttyUSB1`, 115200.
- Designs load with `xmutil loadapp <name>` (dfx-mgr) from
  `/lib/firmware/xilinx/<name>/{<name>.bit.bin,<name>.dtbo,shell.json}`,
  as pico-f8 does (`pico-f8/hw/board/build.sh`). Only one app is loaded at a
  time, so `xmutil unloadapp` comes first.
- Board packages added (apt, with sudo on the board): `g++` 13.3 and `make`,
  to build the control program natively.

### 3.2 Things measured on the board before writing any tcl

Loading a bitstream through the FPGA manager does **not** reprogram the PS
(clocks, AXI port widths). Those keep whatever the boot firmware set, so the
design has to match them. Read through `/dev/mem` on the running board:

| Register | Value | Meaning |
|---|---|---|
| `AFI_FS` 0xFD61_5000 | 0x0A00 | M_AXI_HPM0_FPD and HPM1_FPD are **128-bit** |
| AFIFM (HP) `RDCTRL`/`WRCTRL` | 0x3B0 | S_AXI_HP ports are **128-bit** |
| `pl_clk0` (clk debugfs) | 99,999,999 Hz | PL0 is IOPLL / 100 MHz |

Upstream's Ultra96v2/KR260 BD leaves the PS at its defaults: pl_clk0 comes
from RPLL at 96.97 MHz, and the ports are 32/64-bit. A width mismatch
between the PS and the PL's AXI interconnect does not show up as an error;
it corrupts or hangs transactions. So the KV260 board file pins all three
(patch 0002).

### 3.3 Patches (now commits in the fork, see [Layout](#layout))

- **0002-add-kv260-board.patch**:
  - `Makefile.env`: `BOARDNAME=kv260` gives `PART=xck26-sfvc784-2LV-c`
    and `HOST=zynq`.
  - `cosim/hammerblade-example/vivado/Makefile`: kv260 joins the
    `ultra96v2 mercuryxu1` board filter.
  - `cosim/tcl/bd/vps_zynq_bd.kv260.tcl`: a copy of the kr260 file (itself
    identical to ultra96v2: GP0 at 0x4_0000_0000 / 4 KB, GP1 at
    0x5_0000_0000 / 1 GB, the PL's DRAM port on S_AXI_HP1_FPD). It adds PL0
    = IOPLL 100 MHz and 128-bit HPM0, HPM1 and SAXIGP3 (§3.2), and it uses
    `axi_interconnect` in place of the three SmartConnects (§3.4).
  - `cosim/xdc/board.kv260.xdc`: an empty stub; the design uses no PL pins.
- **0003-hammerblade-example-rt_clk-propagated-freq.patch**: `bd.tcl`'s
  `vivado_ipx_customize` also strips `FREQ_HZ` from `CLK.RT_CLK`, the same
  thing upstream already does for `CLK.ACLK` in that file, and for both
  clocks in `black-parrot-example/tcl/bd.tcl:66-67`.
  - Without it, validation fails with `BD 41-238`: the top IP says rt_clk =
    8,000,000 Hz, but the clk_wiz output is 7,999,942 Hz. That check needs
    exact equality.
  - Things that did **not** fix it: making pl_clk0 exactly 100 MHz (IOPLL
    still gives 99,999,992 Hz in the BD), more digits on PSS_REF_CLK, and
    `FREQ_TOLERANCE_HZ` on the ports (ignored).

- **0004-hammerblade-example-add-mask-write-bit-from-1r1w.patch**: adds
  `bsg_mem/bsg_mem_1rw_sync_mask_write_bit_from_1r1w.sv` to
  `Makefile.hardware`.
  - `vivado_create_design` swaps in basejump's hardened UltraScale+
    memories (`tcl/vivado-utils.tcl:141-158`).
  - The hardened `bsg_mem_1rw_sync_mask_write_bit`
    (`hard/ultrascale_plus/bsg_mem/bsg_mem_1rw_sync_mask_write_bit.sv:92-99`)
    instantiates that module when `els_p*width_p >= 512`, and nothing listed
    it. Synthesis failed with `Synth 8-439 module ... not found` under the
    vcache's `bsg_cache`.
  - Verilator never sees the hardened files, which is why the sim was fine.

### 3.4 Bitstream build

```
scripts/hb-fpga.sh            # make -C .../hammerblade-example/vivado fpga_build
```

`hb-fpga.sh` sets `BOARDNAME=kv260`, `VIVADO_MODE=batch`,
`THREADS=$(nproc)` and `IGNORE_CADENV=1`. `config.tcl` is generated once
and never refreshed (`Makefile.vivado:12-18`), so the script deletes it on
each run; this costs about 80 s of IP repackaging.

**SmartConnect `sc_ultralite` vs. a packaged BD (Vivado 2026.2).** The first
full build failed in the BD-wrapper elaboration (`ELAB=1`,
`tcl/vivado-utils.tcl:76-81`) with `Synth 8-5809 Error generated from
encrypted envelope` in `sc_ultralite_v1_0_vl_rfs.sv`. With `ELAB=0`, the
real `synth_1` run failed the same way.
- ZynqParrot builds the PS side as its own block design and packages it as
  the `vps` IP (`ipx::package_project -module`,
  `vivado_package_ip` in `tcl/vivado-utils.tcl`). The top-level BD
  instantiates that IP, and `synth_checkpoint_mode None` (`:70`)
  synthesizes the result globally.
- In 2026.2, a 1:1 SmartConnect toward an AXI-Lite master expands to
  `sc_ultralite` ("sc_ul").
- Minimal reproduction in a scratch project (PS + one SmartConnect → 32-bit
  AXI-Lite port):
  - The plain BD elaborates.
  - The same BD packaged as an IP and instantiated in a new BD fails with
    the same errors.
- Ruled out:
  - Adding the imported `sc_util` directory to the include path did not
    help.
  - The file properties (`LIBRARY`, `FILE_TYPE`, `USED_IN`) are the same in
    both projects.
  - SmartConnect's other encrypted modules (`sc_node`, `sc_mmu`, …)
    elaborate fine.
- The root cause is not visible from outside the encrypted source.
- Workaround: the KV260 `vps` file uses `axi_interconnect` (1 SI, 1 MI,
  automatic width and protocol conversion) for GP0, GP1 and HP0. In the
  same packaged-IP test that elaborates. Upstream's other boards are
  untouched.

Result (run 5, after the fixes above): **bitstream built in 1412 s wall**
(IP packaging ~1.5 min, `synth_1` 9m18s, then place, route and bitstream).
- No errors and no critical warnings in `synth_1`.
- Timing met: WNS **+12.179 ns**, WHS +0.010 ns, 0 failing endpoints of
  122,616. aclk is 20 MHz (50 ns), rt_clk 8 MHz, from pl_clk0 at 100 MHz.
- Utilization (placed, xck26):

| Resource | Used | Available | % |
|---|---|---|---|
| CLB LUTs | 82,359 | 117,120 | 70.3 |
| CLB registers | 26,588 | 234,240 | 11.4 |
| Block RAM tiles | 40.5 | 144 | 28.1 |
| URAM | 0 | 64 | 0 |

- Handoff map: `-DHP0_ADDR_BASE=0x00000000 -DGP0_ADDR_BASE=0x400000000
  -DGP1_ADDR_BASE=0x500000000`.
- The LUTs are the limit: a 2×2 pod plus BP uses 70%, so larger grids will
  need a smaller BP config or fewer FPU features (phase 4).
- A build in progress was killed when the T3 server restarted, even though
  it had been `disown`ed. Run long builds with
  `setsid nohup … < /dev/null &`.

### 3.5 DRAM for the PL without PYNQ

Upstream's zynq backend (`cosim/include/zynq/bsg_zynq_pl.h`) embeds Python
(pybind11) to call `pynq.Overlay` (bitstream) and `pynq.allocate`
(physically contiguous DRAM). Upstream's `hammerblade-example/zynq/Makefile`
contains only `$(error FPGA run not currently supported)`. The board has no
PYNQ. Options tried:

- **dma-heap** (`/dev/dma_heap/*`): allocation works, but
  `/proc/self/pagemap` gives no PFNs for dma-buf mmaps (every page
  "unresolved", even as root). So the physical address is unknown. Probe:
  `board/kv260/tools/dmaheap_probe.c`.
- **`/dev/mem` on RAM**: blocked by `STRICT_DEVMEM`. PL register windows
  are fine.
- **u-dma-buf** (github.com/ikwzm/udmabuf, v5.9.0,
  `0c45271c2331a002baedb9253dcfda9155802dad`, built on the board against
  the running kernel's headers in `~/hb/udmabuf`): **used**.
  - `sudo insmod u-dma-buf.ko udmabuf0=134217728` gives `/dev/udmabuf0` with
    `phys_addr=0x44a00000`, 128 MiB, `dma_coherent=0`. Opened with
    `O_SYNC`, the mapping is uncached, which is what `pynq.allocate` gives
    upstream.
  - Not persistent across reboots: `hb-board.sh load` insmods it when
    `/dev/udmabuf0` is missing.
  - The address is below 4 GB, which matters because `ps.cpp` writes it into
    a 32-bit CSR.

**Correction (M1 P6, 2026-12-27): 128 MiB was too small.** `bsg_cache_to_axi`
puts each DMA client (a vcache) in its own window:
`{cache_id, addr[25:0]} + dram_base` (`cosim/hammerblade-example/v/top_zynq.sv:691-695`).
This machine has `num_dma_lp` = 8 ids (`top_zynq.sv:261`), so the windows span
8 × 64 MiB = 512 MiB from `dram_base`. With a 128 MiB buffer, writebacks
from the vcaches with ids 2–7 went to physical memory at 0x4ca00000–0x64a00000.
That memory is inside the kernel's CMA pool (0x44200000–0x761fffff,
`cma=800M`), which Linux lends to movable pages. So earlier runs may have
overwritten other processes' pages. Results were still correct, because the
writes went to real RAM and read back intact. No crash was seen.
- Fix: `hb-board.sh` now insmods `udmabuf0=536870912` (512 MiB). CMA had
  675 MiB free. The board was rebooted before the change.
- A run that clears the buffer with an O_SYNC scan found only one written page,
  at offset 64 MiB: the start of window id 1. This fits the window layout.

### 3.6 Board-side control program

- `board/kv260/include/bsg_zynq_pl.h` replaces upstream's zynq
  `bsg_zynq_pl.h`. It has no Python:
  - The constructor only maps GP0/GP1 through `/dev/mem`, as the base
    class `bsg_zynq_pl_hardware.h` does; `xmutil` has already loaded the
    PL.
  - `allocate_dram` maps `/dev/udmabuf0`, zeroes it, and returns
    `phys_addr` from sysfs.
- `board/kv260/Makefile` builds `main.cpp` + `ps.cpp` on the board with
  `g++`. It stands in for `mk/Makefile.zynq` + `Makefile.host`. Inputs:
  - The defines from `Makefile.design`'s `DEFINES +=` lines.
  - The Vivado handoff `hammerblade_bd_1.map`, which gives the
    `-D<port>_ADDR_BASE` values.
  - `-D_BSD_SOURCE -D_DEFAULT_SOURCE`, required by `bsg_manycore_features.h`.
  - `HP1_ADDR_BASE=0`, a dummy: HP1 is PL-internal (top → bram_0), but
    `zynq_headers.h` wants it defined.
- The headers needed come from `g++ -MM` and are copied by
  `scripts/hb-board.sh stage`. A trial build with placeholder addresses
  took 9 s on the board.
- `scripts/hb-board.sh`:
  - `package`: bootgen `.bit.bin`, `dtc` overlay
    (`board/kv260/fpga/hammerblade.dts`), `shell.json`.
  - `install`: firmware → `/lib/firmware/xilinx/hammerblade`, then sources
    → `~/hb/stage` and `make`.
  - `load`: u-dma-buf + `xmutil loadapp hammerblade`.
  - `run MC BP X Y`: makes the NBF locally with `skip_zeros=0`, as in sim,
    then runs `sudo ./control-program +c_args=<nbf>` under a timeout.
- Recovery if the PL hangs the AXI bus (and with it the board):
  `kv260-power.sh cycle`.

### 3.7 Results

```
scripts/hb-fpga.sh                                   # ~24 min
scripts/hb-board.sh package && scripts/hb-board.sh install
scripts/hb-board.sh load                             # u-dma-buf + xmutil loadapp
scripts/hb-board.sh run                              # hello hello_world 1 1
scripts/hb-board.sh run hello hello_world 2 2
scripts/hb-board.sh run bsg_barrier_amoadd_test hello_world 2 2
```

| Run (KV260) | Result | Wall (incl. ssh + NBF load) | Verilator, for comparison |
|---|---|---|---|
| hello 1×1 + BP hello_world | **BSG PASS**, BP code 0, "Hello World!" | 3.0 s | 1m31s |
| hello 2×2 | **BSG PASS**: four 0x1260 stores (x=0,1,0,1), core (1,1) prints | 1.2 s | 1m47s |
| bsg_barrier_amoadd_test 2×2 | **BSG PASS**, MC finish, then BP code 0 | 1.2 s | 1m13s |

The output matches the Verilator runs line for line, apart from the virtual
addresses. Logs: `logs/hb-board-*.log`.

Problems hit on the board:
- **SIGBUS in `allocate_dram`.** The first version zeroed the u-dma-buf
  buffer with `memset`. On aarch64, glibc's `memset` uses `DC ZVA`, which
  faults on the non-cacheable (`O_SYNC`) mapping. It now zeroes with
  volatile 64-bit stores. The same applies to any future code that touches
  this buffer from the PS: no `memset`/`memcpy` on it.
- **Wrong program in the NBF.** `make <prog>.<bp>.nbf` alone builds `hello`,
  because `Makefile.collateral:73-74` takes the program names from
  `NBF_FILE`, not from the target. `hb-board.sh` now passes `NBF_FILE`, as
  `hb-sim.sh` already did. The first "barrier" run was really hello and is
  not counted.
- `ps.cpp: nbf finish command, line 0`: `line_count` is never incremented in
  `ps.cpp`, in sim too. Cosmetic.

Board state after these runs:
- `hammerblade` is loaded through xmutil, and u-dma-buf is inserted.
- Neither survives a reboot; `hb-board.sh load` redoes both.
- After a reboot, `k26-starter-kits` is the default app again.

---

## Benchmarks

### B1. Tile-to-tile wake-up latency: polling vs `lr.w.aq` (2026-12-27)

`bench/manycore/wake_latency/main.c`; run with
`scripts/hb-board.sh run wake_latency hello_world 2 2`.

Setup:
- Tile (0,0) ping-pongs 100,000 round trips with a partner tile.
- Each side stores the iteration number into the other's DMEM `flag`, then
  waits for its own `flag` to change.
- The wait is either a load loop (**poll**) or the `lr.w` / `lr.w.aq`
  sequence (`software/spmd/bsg_lr_acq/main.c`), where `lr.w.aq` stalls the
  core until a remote store clears the reservation.

Timing:
- The vanilla core has no cycle CSR (`bsg_vanilla_defines.svh:147-163`
  lists every CSR it has). So each phase is bracketed by host-I/O stores, and
  the ARM timestamps them with `CLOCK_MONOTONIC` (patch 0001, now
  `0001-hammerblade-example-ps-reporting.patch`).
- Cycles per round trip = elapsed × 20 MHz / N. With N = 10⁵, the ARM's µs
  polling jitter is < 0.01 cycle.
- `hb-sim.sh` and `hb-board.sh` build `bench/manycore/<prog>` out of tree
  (`scripts/hb-bench.sh`) when that directory exists. Pass
  `HB_BENCH_ARGS="N_ITERS=200"` for sim.

Results (KV260, aclk 20 MHz, 3 runs each):

| Partner | Wait | Round trip (cycles) | Runs |
|---|---|---|---|
| (1,0), 1 hop | poll | **22.99** | 22.986, 22.984, 22.986 |
| (1,0), 1 hop | `lr.w.aq` | **20.00** | 19.998, 19.998, 19.997 |
| (1,1), 2 hops | poll | **25.00** | 24.998 ×3 |
| (1,1), 2 hops | `lr.w.aq` | **22.00** | 21.998 ×3 |

Observations:
- **`lr.w.aq` wakes faster than polling**, by exactly 3 cycles per round
  trip (1.5 per wake). The stalled core resumes as soon as the reservation
  clears. A poll loop only notices the change at its next load, and pays a
  load-use stall plus a branch.
- **Each extra mesh hop adds 1 cycle each way** (2 per round trip), in both
  modes.
- So the one-way tile-to-tile notify plus wake is about 10 cycles with
  `lr.w.aq` at 1 hop, and most of it is fixed per-message overhead, not
  distance.
- The results are deterministic: no variation beyond timestamp noise.
- Verilator (N = 200) gives the same functional behaviour; its wall-clock
  timestamps are meaningless.
- A cycle-level breakdown is still to do (Verilator waveform or trace).

### B2–B10. M1 microbenchmarks (2026-12-27)

All on the KV260, manycore at 20 MHz, timed with the marker packets of B1.
The harness is new:
- `bench/manycore/common/bench.h` and `bench.mk` give every benchmark the same markers and build.
- `scripts/hb-bench-run.sh PROG [VAR=VALUE]` builds the program, runs it on the board, and prints cycles per operation, with phase names from `PROG/phases.tsv`.

The design these feed is [milestone1.md](planning/milestone1.md).

**B2. Primitive latency from tile (0,0)** (`prim_latency`, M1-I1/I2/I5). Every number is a chain of 20,000 dependent operations, so it includes about 3 cycles of loop:

| Operation | Bank 0 (north x0) | Bank 1 (north x1) | Bank 2 (south x0) | Bank 3 (south x1) |
|---|---|---|---|---|
| DRAM load, vcache hit | 9.98 | 11.98 | 11.98 | 13.98 |
| `amoadd` (next address depends on the result) | 13.98 | 15.98 | 15.98 | 17.98 |
| DRAM load, vcache miss | 40.15 | 42.19 | 42.19 | 44.21 |
| store + `fence` | 12.98 | 14.99 | 14.99 | 16.99 |

| Other | Cycles |
|---|---|
| Local load chain (the loop's own cost) | 2.92 |
| Remote load chain into tile (1,0) / (1,1) | 8.99 / 10.98 |
| `fence` with nothing outstanding | 2.98 |

Findings:
- **The DRAM-to-bank mapping is as read from the source** (`bsg_manycore_dram_hash_function.sv`, IPOLY off): bank = (address >> 5) & 3. The latencies grow by 2 cycles per extra hop exactly as the bank's position predicts.
- An `amoadd` costs 4 cycles more than a load. A vcache miss to DDR adds about 30 cycles, because DDR is fast next to a 20 MHz fabric.

**B3. Store ordering** (`prim_order`, M1-I3). 100,000 rounds each of "value, then flag, no fence":
- with the value in the consumer's own memory (the same destination as the flag): **0 stale reads**;
- with the value in DRAM bank 3, the most adverse path (3 hops from the producer, 1 hop from the consumer): also **0 stale reads**.

With a fence the round costs 49 cycles instead of 35. Same-destination order follows from dimension-ordered routing. The DRAM case is only observed, not guaranteed, so the queues keep their fences.

**B4. Instruction-cache miss** (`prim_icache`, M1-I4):
- straight-line code that fits runs at 1.01 cycles per instruction;
- 8 KB of straight-line code runs at 5.27;
- so **a line miss costs about 17 cycles** when the line is in a vcache.

Refilling a whole 4 KB instruction cache costs about 4,400 cycles. That's the worst case for a worker switching to a stage whose code isn't cached.

**B5. Q1, the tile-memory ring** (`q_ring`, M1-I6). Producer (0,0) to consumer (1,0), 65,536 items; the checksums are right:

| Batch k | 1 | 4 | 16 | 64 |
|---|---|---|---|---|
| No fence before tail (cycles/item) | 35.98 | 17.99 | 13.50 | 12.38 |
| Fence before tail | 38.00 | 18.49 | 13.62 | 12.41 |

**B6. Q2, lanes** (`q_lanes`): 3 producers into 1 consumer run at **7.25 cycles/item**, a single producer at 13.43. The consumer's local reads are the limit.

**B7. Q3, the DRAM many-to-many queue** (`q_mpmc`). 2 producers and 2 consumers; aggregate cycles per item; checksums right:

| Batch k | 1 | 4 | 16 |
|---|---|---|---|
| Loads one at a time (first version) | 53.1 | 28.2 | 22.1 |
| Loads four at a time (current) | 54.5 | 18.2 | **12.2** |

**B8. Q4, the work counter** (`q_count`). 4 tiles, 65,536 items, cycles per item:

| Chunk K | 1 | 4 | 16 | 64 | 256 | static split |
|---|---|---|---|---|---|---|
| Work W = 1 | 10.72 | 4.74 | 3.24 | 2.87 | 2.78 | 2.74 |
| Work W = 16 | 25.74 | 19.74 | 18.25 | 17.88 | 17.78 | 17.74 |

K = 16 is within 0.5 cycles per item of a static split.

**B9. Progress and state** (`deadlock`, `park_cost`, `scan_lookback`, M1-I8/I9/I10):
- **Deadlock reproduced, and removed by the rules.** Graph: source A (3 instances) → a 16-slot queue → sink B, on 3 workers, with a watchdog tile.
  - Rules on (A reserves its bound of 16 and never waits): completes with the right sum.
  - Rules off (A pushes 32 items per step and waits for space): all three workers claim A, fill the queue and wait. B's count stays at **0** and the watchdog reports the deadlock.
  - The "rules on" time in that benchmark is the watchdog's polling interval, not a speed measurement.
- **Parking a stage's state:**

  | State size | 16 B | 64 B | 256 B | 1 KB |
  |---|---|---|---|---|
  | DRAM → tile (cycles) | 32 | 88 | 320 | 1232 |
  | Tile → DRAM (cycles) | 36 | 77 | 235 | 859 |

- **Decoupled look-back scan:** correct with 1, 2, 3 and 4 workers, at 31.3, 18.6, 14.9 and 13.0 cycles per element.

**B10. G1 on the M1 runtime** (`tests/g1`, M1 P5; the graph is in [milestone1.md 4.5](planning/milestone1.md#45-the-test-graph-g1)). The graph is source → expand ×2 → bin ×2 → accumulate ×4: 4,096 ids become 14,378 sub-items. Every run matches a sequential reference.

| Workers | Streaming (cycles/sub-item) | Bulk (cycles/sub-item) |
|---|---|---|
| 1 | 452 | 453 |
| 2 | 230 | 243 |
| 3 | 151 | 221 |
| 4 | **110** | 199 |

| Queue | src→exp | exp→bin | bin→acc (each of 4) |
|---|---|---|---|
| Capacity, streaming | 64 | 128 | 64 |
| Peak use, streaming | 16–64 | 16–126 | 8–23 |
| Capacity, bulk (worst case) | 4,096 | 32,768 | 32,768 |
| Peak use, bulk | 4,096 | 14,394 | ~3,600 |

Streaming uses **about 100× less queue memory** than bulk and is 1.8× faster with 4 workers.

How the runtime got there:
- The first version ran at 165 cycles per sub-item (4 workers).
- Caching each stage's static descriptor in tile memory gave 140.
- Preferring full input batches in a first scan, while still taking any work in a second scan, gave 110.
- Most of the remaining cost is three DRAM-queue hops per sub-item (about 12–20 cycles each with batching) plus the scheduler's scan, which reads remote flags.

### B11–B12. BlackParrot as host (M1 P6, 2026-12-27)

The tile side and BlackParrot's side are built together. `hb-board.sh run MC BP`
builds `tests/BP/bp/*.c` with the rv64 toolchain (`hb_prebuild_bp` in
`scripts/hb-bench.sh`). The tile ELF's `koibl_mbox` address goes into a generated
`mbox.h`, and `ZP_RISCV_DIR` points `Makefile.collateral` at `build/bp`.
The host library is `koibl/host/bp/koibl_bp.h`.

**How BlackParrot reaches the tiles.**
- An address with bits [39:38] = `11` is a compute-tile packet: word EPA in
  bits [2,18), global x in [18,25), global y in [25,32)
  (`bp_me_manycore_mmio.sv:143-146, 231`).
- `10` selects the vcache window (`:149-155`, not used yet).
- Tile (0,0) is global (2,2) (`bsg_bladerunner_pkg.sv:57-58`).
- A tile's DMEM EPA starts at 0 (`network_rx.sv:86`).
- `bp_pma.sv` makes these addresses uncached.

**Tiles cannot store into BlackParrot's scratchpad** (this corrects R1). An
incoming packet's EPA is split into a 4-bit device and 12 address bits
(`bp_me_manycore_mmio.sv:316-353`). The bridge scratchpad sits at bridge offset
0x1000 (`bp_me_manycore_bridge.sv:46`), so no tile packet can reach it.
Completion runs the other way: a tile writes a word in its own DMEM, and
BlackParrot polls it.

**The ARM starts BlackParrot only after the tiles finish** (`ps.cpp`: MC loop
until `NUM_MC_FINISH`=1, then `configure_blackparrot`). The tiles therefore
send the 0xEAD0 finish packet themselves without halting, and then sleep in
`lr.w.aq` on their mailbox word. Patch 0005 makes `ps.cpp` timestamp tile
markers and print tile putchars during the BlackParrot phase as well.

**BlackParrot runs a stale program unless the bitstream is reloaded.** Every
BlackParrot run this session printed "Hello World!", whatever program the NBF
held. That included upstream `l2_uncached` and our own `bp_mmio`.
- After a board reboot (a fresh bitstream), `bp_mmio` ran correctly.
- The next run, `g1_bp`, ran `bp_mmio` again: the build output and the NBF
  were both checked and correct.
- After `xmutil unloadapp/loadapp`, `g1_bp` ran correctly.

BlackParrot's caches keep their contents across `ps.cpp`'s reset (presumably
valid L1/L2 tags; not traced in RTL). `hb-board.sh run` now reloads the
bitstream whenever the BlackParrot image's md5 differs from the last run's,
which it records in `~/hb/last_bp.md5` on the board.

**B11. BlackParrot ↔ tile MMIO costs** (`tests/bp_mmio`; BlackParrot's
`rdcycle`, which shares the manycore clock):

| Operation | Cycles |
|---|---|
| MMIO load from a tile's DMEM (tiles 0–3) | 24.2, 26.0, 22.0, 24.0 |
| MMIO store, back-to-back ×200 + fence, per store | 18.9 |
| Ping-pong (store ping → tile wakes from `lr.w.aq` → stores pong → BlackParrot polls), tiles 0–3 | 55, 66, 70, 73 |
| Polls per ping-pong | 2.00 |
| Ping all 4 tiles, then wait for all 4 pongs | 216 |

Tile row 1 (global y = 3) is nearest BlackParrot (y = 6), which is why tile 2
is the fastest. BlackParrot's uncached stores are not pipelined: one per
~19 cycles.

**B12. G1 launched by BlackParrot** (`tests/g1_bp`, the same phases as B10).
BlackParrot stores a command to all 4 tiles, then polls tile 0's done word
every ~256 cycles.

| Phase | BlackParrot: cycles/sub-item, end to end | ARM markers: scheduler only | Errors |
|---|---|---|---|
| stream w=1 | 453.1 | 452.3 | 0 |
| stream w=2 | 231.2 | 230.4 | 0 |
| stream w=3 | 152.5 | 151.8 | 0 |
| stream w=4 | 110.4 | 109.6 | 0 |
| bulk w=1 | 594.0 | 453.3 | 0 |
| bulk w=2 | 384.1 | 243.4 | 0 |
| bulk w=3 | 361.0 | 220.3 | 0 |
| bulk w=4 | 340.9 | 200.3 | 0 |

- Launch (4 command stores) takes 64 cycles.
- Streaming end to end is within 1% of the scheduler-only time.
- Bulk end to end adds about 2.0 M cycles (≈140 cycles per sub-item). That is
  tile 0 initializing 4,096 + 5 × 32,768 queue slots, about 12 cycles per slot.
  **Bulk mode's worst-case queues cost as much to set up as the work itself**,
  a second cost of bulk mode next to its 100× memory.
- The ARM-hosted G1 after the `g1_run.c` refactor and the 512 MiB fix:
  452/230/152/109 and 453/243/220/199, unchanged.

### B13–B14. koibl API, plugin and single-source G1 (M2, 2026-12-27)

Design: [milestone2.md](planning/milestone2.md). Research: [R10](research/r10-single-source.md).

**BlackParrot reads and writes DRAM coherently with the tiles through the
vcache window** (`koibl_bp_dram_ptr`, `bp_me_manycore_mmio.sv:149-155`; the
EVA → vcache/EPA mapping is `bsg_manycore_dram_hash_function.sv` with IPOLY
off). In `bp_mmio`, tile 0 wrote 256 words that BlackParrot read back with 0
mismatches, and BlackParrot wrote 256 that tile 0 checked with 0 mismatches.
Costs: **59 cycles per word to load, 24 to store.** In the same run, the
back-to-back tile-store test gave 39.9 cycles per store against 18.9 in B11:
BlackParrot's MMIO store cost varies between runs (not investigated).

**B13. G1 through the API** (`tests/g1_api`, hand-split; `tests/g1_koibl`,
one source file built by `koiblcc`). Cycles per sub-item end to end, as
measured by BlackParrot (B12's method):

| Phase | M1 `g1_bp` | `g1_api`, first link order | `g1_api`, fixed link order | `g1_koibl` (one file) |
|---|---|---|---|---|
| stream w=1 | 453.1 | 494.4 | 451.4 | 437.5 |
| stream w=2 | 231.2 | 250.5 | 231.1 | 224.3 |
| stream w=3 | 152.5 | 165.7 | 151.8 | 147.2 |
| stream w=4 | 110.4 | 120.5 | 110.9 | **107.2** |
| bulk w=1 | 594.0 | 632.6 | 592.3 | 578.4 |
| bulk w=4 | 340.9 | 348.7 | 341.0 | 334.8 |
| BlackParrot alone (`koibl_run_host`) | — | — | — | 548.8 |

Every run gave 0 errors against the sequential reference, with the same
queue high-water marks as M1.

**The 9% in the second column was the I-cache.** With `koibl_main.o` linked
between `worker.o` and the stage code, `g1_step_acc` sat at 0x1180–0x1448,
which wraps modulo 4 KB onto `has_work` and `koibl_worker` (0x128–0x77c). The
worker loop and a stage then evicted each other on every step. Moving the cold
code last fixed it. The worker plus G1's four steps take about 4.1 KB of code
(`koibl_worker` 1,432 bytes; steps 112, 924, 696 and 712 bytes; the steps are
large because `koibl_mpmc_try_pop` is inlined with its 4-wide pipelined loads).
`koiblcc` links the worker, then the stages, then cold code.

**B14. Build costs and checks.**
- `koiblcc tests/g1_koibl/g1_koibl.c`: plugin pass 0.07 s, tile build 0.55 s,
  BlackParrot build 0.4 s.
- The plugin's 8 check tests pass (`tests/plugin/run.sh`).
- Stack report (`build/koibl/g1_koibl/stack.txt`):
  - DMEM data and bss end at 1,664 bytes (the worker's stage cache and
    output buffer are most of it);
  - runtime frames below a step are 832 bytes;
  - stages use 0 (`g1_src`), 64, 80 and 128 bytes;
  - so at least 1,472 bytes of the 4 KB are free.


### M3: koivg's CPU backend as a koibl graph

**B15. First image on the board** (2026-12-27, `tests/kvg/kvg.c`, scene
`shapes-16` at 256×256: 21 draws, 16 paths, 407 strips, 3,988 alpha words).
The graph is `draw[D] -> q[k][f] -> fine[F]` ([milestone3.md 4.2](planning/milestone3.md#42-the-graph)).
BlackParrot loads the scene, runs five configurations, and checks every RGBA8
row against the CRCs of koivg's own CPU-backend render. It also prints the
first image as PNG hex; `tools/kvg/png-from-log.py` extracts it.

| Config | Workers | BlackParrot cycles | Steps | Queue words | Rows wrong |
|---|---|---|---|---|---|
| stream D=1 F=1 | 1 | 133,427,619 | 153 | 4,411 | 0 |
| stream D=2 F=2 | 4 | 66,287,924 | 151 | 4,432 | 0 |
| bulk D=2 F=2 | 4 | 68,704,805 | 141 | 4,432 | 0 |
| stream D=1 F=3 | 4 | 61,982,302 | 182 | 4,459 | 0 |
| stream D=3 F=1 | 4 | 117,040,038 | 142 | 4,411 | 0 |

- **Bit-exact everywhere.** On x86 and the board, every row of every
  configuration matches, and the board's PNG is byte-identical to
  `kvg-tool`'s. This took three things:
  - no `-ffast-math`, plus `-ffp-contract=off` and `-fno-math-errno`
    (koiblcc);
  - one float libm for all three machines: `kvg_math.h`, newlib's fdlibm
    sources (`tools/kvg/mkmath.py`). glibc's `sinf`/`powf` differ by up to
    1 ulp;
  - koivg's portable `kvg__f4` variants on the tiles. GCC 9.2 lacks
    `__builtin_shufflevector`; lane for lane, the variants are the same IEEE
    operations.
- **Stack: koivg is too deep for DMEM.** `kvg__cpu_flatten_path` is an
  896-byte frame even uninlined, and the chain through the stroker and
  Euler flattener is 2.7 KB. Only 1.6 KB of DMEM is free under the runtime.
  `koibl_deep_call` runs `draw_strips` on a 16 KB DRAM stack per draw
  instance; the tile stack of `kvg_draw` is then 144 bytes.
- **Code: 48.8 KB of tile text** against a 4 KB I-cache (flatten 7.7 KB,
  strips 7.2 KB, Euler 5.6 KB, fine 2.8 KB).
- **A hang that x86 missed.** The MPMC queue masks slot indices with
  `cap - 1`, so capacities must be powers of two. A bulk queue of 1,127
  hung the board. `koibl_queue_new` now rounds up.
- **Console.** The 263 KB PNG printed as hex in the same 36 s wall run as
  the five configurations, so console speed (M3-Q1) is not a limit at this
  size.
- Scaling with D and F is the subject of P4: F (fine instances) helps,
  D does not here, because 16 paths give little draw-side parallelism and
  draw steps are long (DRAM stack).

### Multi-cell HammerBlade in Verilator, on the workstation

**B16. Four cells in one simulation** (2026-12-27,
`scripts/hb-multicell.sh`, [R13](research/r13-multi-cell.md)).
bsg_replicant's `bigblade-verilator` platform simulates a whole multi-pod
machine. An x86 host program drives it over DPI through the cuda-lite API;
there is no BlackParrot. The machine `pod_X2Y2_ruche_X4Y2_hbm` is 2×2 cells
(pods), each 4×2 tiles with its own vcaches and HBM channel: 32 tiles.

- **Setup.** The script clones the submodule's bsg_replicant into
  `build/replicant` at the same commit and applies `patches/replicant/`.
  The submodule itself stays clean. Verilator 5.032 from the system is used
  as bladerunner's. Building the 4-cell model takes about 2 minutes.
- **Three fixes were needed** (`patches/replicant/README.md`):
  - libdramsim3 built at -O0 trips a libstdc++ assertion that this GCC 15
    enables at -O0 only. The cause is upstream DRAMSim3 code that `reserve()`s
    a `vector<bool>` and then indexes it.
  - BaseJump's DPI clock generator pops past the end of its priority queue
    whenever all clocks have an edge at the same time
    (`basejump_stl/bsg_test/bsg_nonsynth_dpi_clock_gen.cpp:31-41`). The
    multi-pod machines have two clocks, 666 ps and 1,000 ps, so they hit it
    at the first common edge. The platform now builds a fixed copy.
  - The Verilator thread count is now a variable (upstream fixed it at 16).
- **Speed**, on an idle machine, from timestamps on `test_empty_parallel`:
  about 5 s to reset and load, then:

  | Verilator threads | Pod-clock cycles/s (all 4 cells simulated) |
  |---|---|
  | 4 | ≈ 2.5 K |
  | 8 (one per core) | ≈ 2.8 K |
  | 16 (SMT) | ≈ 2.4 K |

  Under load from other jobs, the same run took 4–10 times longer. The
  model's threads spin, so they need the cores to themselves.
- **Cells really talk.** `tests/multicell/interpod` runs one tile per cell.
  Each tile stores 16 words and a flag into the next cell's tile DMEM with
  `bsg_global_pod_ptr`, then waits on its own flag. All four cells launch
  together (`hb_mc_device_pods_kernels_execute`). The ring would deadlock if
  they ran one after another, and cell 0 did spin 314 times waiting for
  cell 3. All four cells received the right words. 12 s wall.
- **What a koivg frame would cost here.** M3's 256×256 scene takes about
  66 M cycles on four tiles. At about 2.8 K cycles/s, a few tens of millions
  of cycles is a few hours. So small multi-cell frames are overnight jobs on
  the workstation, and the big CPU is for sweeps and bigger cells.

#### B17. koibl on the simulator: one cell, then four

(2026-12-27, [milestone4.md](planning/milestone4.md) P1–P2.) `koiblcc --hb`
builds a koibl program for bsg_replicant: the host side links
`koibl/host/hb` (x86 over cuda-lite), and the tiles run `koibl_kernel`, koibl's
unchanged worker loop as a cuda-lite kernel on the cell's 4×2 tile group.
`tests/g1_koibl` with 256 ids (`-DN_IDS=256`), 4 workers per cell:

| Run | Cells | Cycles per item | Steps | Errors |
|---|---|---|---|---|
| stream | 1 | 138.5 | 273 | 0 |
| bulk | 1 | 2,415.9 | 257 | 0 |
| stream, accumulators in cells 1–3 (`-DG1_SPREAD=1`) | 4 | 215.9 | 992 | 0 |

- Cycles are the simulator's manycore cycles around
  `hb_mc_device_podv_kernels_execute`, so they include cuda-lite's launch
  and finish. With 256 ids that overhead is large, which is probably why
  bulk looks so slow here; not yet measured.
- Wall time: about 2 minutes to build, then 2 to 18 minutes per run. Peak
  simulator memory 8.2 GB, no swap.
- **Tiles take no remote atomics.** The first cross-cell design put the
  queue itself in a consumer tile's DMEM. It stopped with `Unexpected op_v2
  received at bsg_manycore_endpoint_standard: 0101` (`amoadd`): a tile's
  endpoint handles remote loads, stores, and `amoswap` as a lock only
  (`bsg_manycore_endpoint_standard.sv:232-273`). Queues between cells are now
  bridges: a `send` stage and a `recv` stage around a ring in tile memory,
  written with plain stores ([milestone4.md 4.3](planning/milestone4.md#43-bridge-queues)).
  The 4-cell G1 above runs through 4 of them.
- The cross-cell run costs more per item (216 against 139 cycles): every
  item is copied twice more, and the 4 accumulators wait on the bridges.
  Measuring the bridge itself is P4.

### M5: koibl_yield, code layout and stale tile programs

**B18. kvg is 3–10% slower when libc moves in the I-cache** (2026-12-27,
`tests/kvg` on shapes-16-256 with the sweep configs, compared with
`build/kvg/sweep/shapes-16-256.txt`).
- `koibl_yield` (cee2177) added 0x1e0 bytes of assembly to `koibl_main.c`'s
  `.text`. Every function below 0xaf00 kept its address. `memcpy`,
  `memset`, `ceilf`, `fmaxf` and `fminf` moved up by 0x1e0, and kvg got
  about 10% slower in every config (D2F2 w1: 133.6M → 147M cycles).
- Moving the assembly to its own section, `.text.koibl_deep`, puts it after
  libc: `bsg_link.ld` puts `*(.text)` before `*(.text.*)`. libc then sits
  0x30 below its M3 address, because the old 0x30-byte `koibl_deep_call`
  left `.text`. kvg runs 1.8–3.2% slower than M3.
- Padding `.text` back by 0x30 bytes, a scratch experiment not kept, gives
  M3's layout exactly. kvg is then within ±0.5% of M3 in all 19 configs. So
  the whole slowdown is code placement: the tile I-cache is 4 KB, and the
  hot code is about 0xb000 bytes.
- Decision: keep `.text.koibl_deep` and add no padding. A pad would only fit
  this binary. Compare kvg variants built from the same koibl runtime, and
  treat differences of a few percent between builds as layout noise unless
  a layout-matched build confirms them.

**Tiles run a stale program unless the bitstream is reloaded.** This is
B12's BlackParrot problem, seen in the tiles. `hb-board.sh` reloaded only
when the BlackParrot image changed. Two kvg builds that differed only in
tile code, run back to back, gave "draw: scratch overflow": first in the
last config, then in the first config of every later run, whichever of the
two builds ran. After `hb-board.sh load` the same build passed. Tile code
and data are fetched through the manycore's caches, which presumably keep
lines across `ps.cpp`'s reset (not traced in RTL). `hb-board.sh run` now
reloads whenever the NBF's md5 changes, since the NBF holds both programs,
and after any failed run. The M3 sweep and the regressions before this ran
after BlackParrot-image changes, which forced a reload, so they are
unaffected.

**B19. koivg's draw step split into geom → band** (2026-12-27,
`tests/kvg2/kvg2.c`, [milestone5.md](planning/milestone5.md) P2–P3;
logs in `build/kvg2/sweep/`).
- The new graph is `geom[G]` → 7-word tile records by tile row → `band[F]`.
  geom runs koivg's `kvg__cpu_flatten_path` unchanged on its DRAM stack. Its
  lines go to a window of *L* lines through `extract.py`'s hook on
  `kvg__line_put`, and it calls `koibl_yield` when the window is full. The
  step tile-walks the window and sends the tiles. Each band sorts its rows'
  tiles per draw, builds strips with `kvg__cpu_draw_strips`, blends, and
  encodes.
- It is byte-identical to koivg's CPU backend on x86 for shapes-16, -64,
  -256 and -1024, at *L* = 1, 4 and 32. On the board it is byte-identical in
  all 19 sweep configs of shapes-16-256.
- **The frame was mostly encode.** Dropping the encode (`-DKVG2_SKIP=1`,
  timing only) cut G1F1 w1 from 141.5M to 38.9M cycles; dropping the blend
  as well cut it to 34.0M. Encode is linear float to sRGB RGBA8: a `powf` per
  channel, a dither, and four clamps per pixel, about 1,560 cycles a pixel.
  M3's `fine` does the same encode, so M3's times were mostly encode too.
- **GCC 9.2 doesn't lower `fminf`/`fmaxf` on RV32F.** The tile binary
  called newlib's versions at 91 sites, each with a stack frame and two
  `__fpclassifyf` calls. `kvg_dev.h` now maps both to `fmin.s`/`fmax.s` on
  RISC-V (5432923). The rows' CRCs still match.
- **Encode memo** (`KVG2_MEMO`, kvg2 only): a pixel whose color bits equal
  the previous pixel's reuses its sRGB transfer. Only the dither is per
  pixel, so the output bytes are unchanged.

shapes-16-256, 4 workers unless noted, cycles in millions ("M3" columns use
*D* where kvg2 uses *G*):

| Config | M3 (M3 P4) | M3, fmin/fmax | kvg2, fmin/fmax, no memo | kvg2 |
|---|---|---|---|---|
| G2 F2 w1 | 133.6 | 96.4 | 96.0 | 54.2 |
| G2 F2 | 66.3 | 47.0 | 48.4 | 27.8 |
| G2 F2 bulk | 68.8 | 49.4 | 48.9 | 28.2 |
| G1 F1 | 131.0 | 94.8 | 93.4 | 52.0 |
| G1 F2 | 77.7 | 53.8 | 48.4 | 27.7 |
| G1 F3 | 61.8 | 41.2 | 33.9 | 19.7 |
| G1 F4 | 54.8 | 36.4 | 27.3 | 16.8 |
| G2 F1 | 121.3 | 88.6 | 93.3 | 51.6 |
| G3 F1 | 117.1 | 86.4 | 93.8 | 51.5 |
| G2 F4 | 42.1 | 29.3 | 26.3 | 15.9 |
| G4 F2 | 60.6 | 44.0 | 48.7 | 27.8 |
| G4 F4 | 36.1 | 26.2 | 26.1 | 15.8 |

- With the same code generation, the split by itself is no faster in
  general. It helps where M3's one draw stage was the bottleneck (G1 F2–F4:
  1.1–1.33×). It is a little slower with one band (G2–G3 F1: about 0.93×),
  because that band now also does all the sorting and strips.
- kvg2's time depends on *F* and hardly at all on *G*, so on this scene
  geom (flatten and tile walk) is cheap. The bands carry the frame.
- Memory, all configs: the window is 32 lines (768 B). Tiles per window peak
  at 190 (2.3 KB). Each queue holds 256 words. A band's records peak at
  1,757 words for one group, and its temp at 11.9 KB. M3's draw instance
  kept a whole draw's lines, tiles and strips in a 2 MB scratch, whose
  high-water mark was 11 KB on this scene.

**B20. M3 P4: koivg on koibl across the scene set** (2026-12-27,
`scripts/kvg-sweep.sh`, results in `build/kvg/sweep/*.txt`; GPU and CPU
baselines from `kvg-tool gpu` and `kvg-tool scene` in
`build/kvg/baselines/gpu-cpu.txt`). Eight generated scenes: 16 to 1,024
random filled and stroked shapes at 256² and 512². All 19 configs of every
scene are byte-identical to koivg's CPU backend. These are M3's numbers,
built before B19's `fmin.s`/`fmax.s`. Rerun on manycore2c in B39: the same memory.

Time, in millions of manycore cycles (2×2 tiles; *w* = worker tiles):

| Scene | Draws | D2 F2 w1 | D2 F2 w2 | D2 F2 w4 | bulk D2 F2 w4 | D1 F1 w4 | D1 F4 w4 | D4 F2 w4 | D4 F4 w4 | Board wall, 19 configs |
|---|---|---|---|---|---|---|---|---|---|---|
| shapes-16-256 | 21 | 134 | 69 | 66 | 69 | 131 | 55 | 61 | 36 | 97 s |
| shapes-16-512 | 20 | 467 | 242 | 237 | 245 | 463 | 155 | 226 | 127 | 343 s |
| shapes-64-256 | 84 | 282 | 150 | 141 | 146 | 271 | 155 | 120 | 77 | 183 s |
| shapes-64-512 | 73 | 808 | 422 | 401 | 408 | 792 | 318 | 377 | 218 | 529 s |
| shapes-256-256 | 311 | 623 | 344 | 309 | 320 | 585 | 441 | 232 | 187 | 385 s |
| shapes-256-512 | 329 | 1,684 | 937 | 851 | 890 | 1,629 | 978 | 712 | 482 | 1,050 s |
| shapes-1024-256 | 1,295 | 2,128 | 1,211 | 1,077 | 1,092 | 1,979 | 1,800 | 714 | 652 | 1,299 s |
| shapes-1024-512 | 1,308 | 4,509 | 2,680 | 2,319 | 2,317 | 4,316 | 3,331 | 1,810 | 1,433 | 2,772 s |

- D4 F4 is the fastest config on every scene: 3.1–3.7× over one worker.
  With four workers and twelve stages, koibl keeps all the tiles busy.
- Fine-heavy scenes (few shapes) want F; draw-heavy scenes (many shapes)
  want D. With 1,024 shapes, D1 F4 is barely faster than D1 F1. B19 found
  that fine's time is mostly the sRGB encode.
- Streaming and bulk take about the same time (within ±5%): the work is
  the same, and only the queues differ.

Memory (streaming and bulk at D2 F2 w4; GPU from koivg's Vulkan backend on
the RTX 2080 SUPER, one frame, its bump counts after the rerun policy):

| Scene | GPU used (lines, tiles, strips, alphas) | GPU allocated | CPU backend arena | M3 streaming queues | M3 draw temp, peak | M3 bulk queues |
|---|---|---|---|---|---|---|
| shapes-16-256 | 52.9 KB | 224 KB | 1,593 KB | 3.9 KB | 10.8 KB | 18.3 KB |
| shapes-16-512 | 97.4 KB | 416 KB | 1,650 KB | 4.0 KB | 19.8 KB | 37.7 KB |
| shapes-64-256 | 211 KB | 832 KB | 1,757 KB | 4.0 KB | 15.0 KB | 69.1 KB |
| shapes-64-512 | 299 KB | 896 KB | 1,955 KB | 4.0 KB | 21.1 KB | 118 KB |
| shapes-256-256 | 714 KB | 3,328 KB | 2,321 KB | 4.0 KB | 15.9 KB | 235 KB |
| shapes-256-512 | 1,422 KB | 3,584 KB | 3,221 KB | 4.0 KB | 24.9 KB | 535 KB |
| shapes-1024-256 | 3,170 KB | 13,312 KB | 4,851 KB | 4.0 KB | 19.7 KB | 1,015 KB |
| shapes-1024-512 | 5,668 KB | 14,336 KB | 8,019 KB | 4.0 KB | 28.9 KB | 2,121 KB |

- **Streaming holds the frame's intermediate data in 4 KB of queues on
  every scene.** The four queues hold 256 words each, and they are what
  bounds it. The GPU's intermediate buffers grow with the scene: 53 KB to
  5.7 MB used, up to 14 MB allocated. Bulk mode has to hold everything one
  stage makes before the next runs: 18 KB to 2.1 MB.
- Each draw instance also needs scratch for one draw (its lines, tiles and
  strips): peak 29 KB here, out of the 2 MB allocated. Every config also
  has the same float target (16 bytes a pixel, 1–4 MB) and image.
- On shapes-16-256, kvg2's geom counted 502 lines and 1,634 tiles, the GPU's
  own `lines` and `tiles` bump counts.

**B21. kvg2 against M3 on the geometry-heavy scene** (2026-12-27,
shapes-1024-512: 1,308 draws, 40,652 lines, 169,790 tiles; logs in
`build/kvg2/sweep/`). Both are built with B19's `fmin.s`/`fmax.s`; kvg2
also has the encode memo. All 19 configs of both are byte-identical.

| Config (G or D, F, workers) | M3 (B20) | M3, fmin/fmax | kvg2 | M3 / kvg2 |
|---|---|---|---|---|
| 2, 2, w1 | 4,509 | 3,073 | 3,061 | 1.00 |
| 2, 2, w4 | 2,319 | 1,414 | 1,563 | 0.90 |
| 2, 2, w4 bulk | 2,317 | 1,568 | 1,599 | 0.98 |
| 1, 1 | 4,316 | 2,832 | 2,842 | 1.00 |
| 1, 2 | 3,392 | 2,022 | 1,556 | 1.30 |
| 1, 3 | 3,201 | 1,862 | 1,135 | 1.64 |
| 1, 4 | 3,331 | 2,011 | 1,040 | 1.93 |
| 2, 1 | 3,166 | 2,142 | 2,844 | 0.75 |
| 3, 1 | 2,764 | 1,924 | 2,847 | 0.68 |
| 2, 4 | 2,097 | 1,311 | 971 | 1.35 |
| 4, 2 | 1,810 | 1,174 | 1,564 | 0.75 |
| 3, 3 | 1,751 | 1,107 | 1,143 | 0.97 |
| 4, 4 | 1,433 | 953 | 956 | 1.00 |

(millions of cycles, 4 workers unless noted)

- **kvg2's time depends on F, not G, here too.** 1,024 shapes didn't make
  geom the bottleneck: flatten and the tile walk are cheap. M3's draw stage
  was expensive because of the sort and strips. kvg2 moved those to the
  bands, which split them by rows.
- So kvg2 wins where M3 had one draw stage (D = 1: up to 1.93×). It loses
  where it has one band (F = 1: down to 0.68×), and ties at the best config
  of each (4, 4: 956M against 953M).
- The memo saves little here: at w1, kvg2 equals M3. Many small shapes
  leave few runs of equal pixels.
- Memory: geom holds a 32-line window (768 B), and its tile buffer peaks at
  399 tiles (4.8 KB). The queues hold 255 words each at most: 1–16 KB in
  total, depending on G × F. A band's records peak at 4,592 words (18 KB),
  and its temp at 30 KB (F = 1). The GPU used 5.7 MB on this scene.
- **Bulk needs more queue memory for kvg2 than for M3**: 1.19M words
  (4.8 MB) of tile records against M3's 2.1 MB of strips. The tile edge
  carries more data than the strip edge, and it is the GPU's biggest buffer
  too ([R14](research/r14-draw-stage-split.md#memory-against-the-gpus-buffers)).
  Streaming bounds it at 1–16 KB.

**B22. kvg2's line window, and the cost of a yield** (2026-12-27,
shapes-256-256: 311 draws, 7,003 lines; `-DKVG2_L=`; logs
`build/kvg2/sweep/shapes-256-256.L*.log`). All byte-identical.

| *L* | Yields | Steps (G1 F1 w1) | G1 F1 w1 | G2 F2 w4 | G1 F3 w4 | G3 F1 w4 | Geom tile buffer, peak |
|---|---|---|---|---|---|---|---|
| 1 | 6,747 | 13,625 | 449.5M | 225.6M | 167.7M | 412.9M | 23 tiles |
| 4 | 1,585 | 4,163 | 409.5M | 209.7M | 151.2M | 387.5M | 46 |
| 32 | 87 | 2,762 | 396.4M | 198.3M | 143.0M | 362.9M | 208 |
| 128 | 0 | 2,684 | 395.4M | 187.3M | 135.8M | 351.6M | 356 |

- **A yield costs about 8–9K cycles**, from the one-worker column:
  - L = 1 against L = 128: 54.1M more cycles for 6,747 yields;
  - L = 4: 14.1M more for 1,585 yields.

  Each yield includes the step it ends and the step that resumes. That is
  koibl's scheduling (claiming the stage, checking room), geom's per-step
  setup (it rebuilds the batch descriptor from the scene in DRAM), and
  `koibl_deep_call`'s 54 register saves and loads to DRAM. The context
  switch itself is the small part.
- At *L* = 32 the yields cost under 1% (87 of them). geom then needs a
  768-byte window and a tile buffer of about 208 tiles (2.5 KB).
- Longer paths yield more: shapes-1024-512 yields 709 times at *L* = 32.
  The window bounds geom's memory however long a path is, where M3's
  flatten needs room for a whole path's lines.

**B23. koivg across four cells in simulation** (2026-12-27,
`pod_X2Y2_ruche_X4Y2_hbm`, `tests/kvg2` with `-DKVG_SPREAD=1
-DKVG_CONFIGS=2`; log `build/kvg2/mc/run1-exec.log`).
- The config is G = 2, F = 3, with 4 workers per cell. Both geom instances
  are in cell 0, and band *f* is in cell 1 + *f*. Every geom → band queue
  crosses cells: 6 send/recv bridges, 2 recvs in each band's cell.
- The scene is shapes-16 at 64×64: 21 draws, 335 lines, 577 tiles.
- **Byte-identical**: every row matches, and the PNG printed by the
  simulation is identical to koivg's reference
  (`build/kvg2/mc/shapes-16-64.cells4.png`).
- 3.35M manycore cycles, 457 steps, 5 yields. The same config in one cell
  of the same simulator (`-DKVG_SPREAD=0`, 4 workers, no bridges) takes
  3.64M cycles in 161 steps. Four cells are only 8% faster, with 4× the
  workers. On this small scene, geom in cell 0 sets the pace, and the
  bridges add 296 steps of send and recv.
- The run took 2,036 s in all, about 1.8K simulated cycles per second with
  16 busy tiles. Peak memory was 8.2 GB, with no swap.
- **M3's graph across cells was stopped after 3.5 hours** (`tests/kvg`,
  shapes-16 at 128×128, D2 F3, 8 workers per cell, built before B19's
  `fmin.s`/`fmax.s`). The same scene on the board needs about 17M cycles in
  one cell. At the roughly 1K cycles/s that 32 busy tiles allowed, the run
  needed about 5.5 hours. kvg2 runs the same bridges and the same koivg
  code, so it replaced this run as the koivg check across cells.
- **Simulator output was fully buffered.** `execution.mk` pipes `simsc`
  into `tee`, so stdout is a pipe, and nothing appeared until the run
  ended. That is why the stopped run showed no progress. `hb-multicell.sh`
  now runs make under `stdbuf -oL -eL`, so host lines show as they are
  printed. The tiles themselves print nothing during a run.
- DRAMSim3's `dramsim3epoch.json` doesn't measure progress either. It
  covers 8 channels that saw almost no traffic, even while the program
  loaded.

### R15: out-of-order work and in-order joins

#### B24. koibl_order.h and tests/order

(2026-12-28, [R15](research/r15-ordered-queues.md) plan step 1; log
`logs/hb-board-order.order.2x2-20261228-082437.log`.) `koibl/include/koibl_order.h`
has a ticket counter, a chunk pool with a reserve for the head ticket, the
concatenation join and `KOIBL_MJOIN_DEFINE`, the monoid join that merges a
ticket with its neighbours' runs. `koibl.h` gained `koibl_atomic_add` and
`koibl_mem_fence` for stage code (an `amoadd` and a fence on the tiles, plain
operations under `koibl_run_host`).

`tests/order`, 400 tickets, 3 producers each holding two tickets and
favouring the younger, against sequential results:

| Run | Workers | Cycles | Out of order | Pool misses | Errors |
|---|---|---|---|---|---|
| scan (affine maps, not commutative), window 8 | 1 / 2 / 3 / 4 | 879K / 441K / 274K / 265K | 350 / 288 / 337 / 350 | n/a | 0 |
| concatenation, 8 chunks of 16 words, reserve 2 | 1 / 2 / 3 / 4 | 3.62M / 1.98M / 1.38M / 1.07M | n/a | 27 / 855 / 1,392 / 1,803 | 0 |

- PASS on x86 and the board. "Out of order": inserts whose ticket wasn't
  the head. "Pool misses": takes that found no chunk outside the reserve.
- **A join stage must set `io->pending` when it stops for room.** The first
  board run hung at 3 workers: the join had chunks left to emit, its output
  was full, and no new descriptor arrived, so the scheduler (which runs a
  stage only with input or `pending`, `worker.c:232`) never ran it again.
  On x86 more input happened to arrive. Any stage that holds output it
  couldn't emit needs the flag.
- A macro that expands to several declarations doesn't survive the koibl
  plugin's rewrite of the main file (it blanked the line), so the monoid
  instance is in a header (`tests/order/order_monoid.h`).

#### B25. kvg2 with tickets and joins (KVG2_ORDER=1)

(2026-12-28, R15 plan step 2; logs `build/kvg2/order/*.log`.) Geoms take
draw groups from a counter; each band's tile records go into chunks of that
band's pool (64 chunks of 36 records, reserve 4, window 32 groups); one
`order` stage per band joins them into draw order and streams records and
end-of-group markers to the band, which is unchanged. F + F queues instead
of G×F. Byte-identical on x86 (shapes-16-256, -64-256, -256-512,
-1024-512, skew-256-512) and on the board (every run below).

Board cycles, 4 workers, the old `path % G` split and G×F queues against
tickets and joins:

| Scene | G×F | path % G | ordered | Change |
|---|---|---|---|---|
| shapes-16-256 | 2×2 | 27.3M | 24.7M | −10% |
| | 1×4 | 16.2M | 16.1M | −1% |
| | 4×4 | 15.6M | 14.7M | −6% |
| shapes-1024-512 | 1×4 | 1,028M | 1,017M | −1% |
| | 2×4 | 957M | 876M | −8% |
| | 4×4 | 942M | 842M | −11% |
| | 4×2 | 1,554M | 1,397M | −10% |
| | 3×3 | 1,129M | 976M | −14% |
| skew-256-512 | 1×4 | 1,390M | 1,363M | −2% |
| | 2×4 | 1,378M | 1,087M | −21% |
| | 4×4 | 1,381M | 1,054M | −24% |
| | 4×2 | 2,018M | 1,723M | −15% |
| | 3×3 | 1,572M | 1,174M | −25% |

- On shapes-16-256 every one of the 16 streaming sweep configs is 1-10%
  faster (`build/kvg2/order/shapes-16-256.order{0,1}.log`).
- **skew-N** (`kvg-tool scene skew-N`, new): every fourth shape is big (96
  points, radius 0.2-0.4 of the image). Under `path % G` all of them land
  on geom 0, so G = 1, 2 and 4 take the same time (1.38-1.39G). With
  tickets, the big paths spread over the geoms and G = 2 or 4 is 21-24%
  faster.
- With G = 1 the two differ only in the extra hop and the band's simpler
  merge: 1-2%.
- "starved" counts pool takes that failed: up to 2.9M at G4F2 on skew, i.e.
  geoms ahead of the head spinning for chunks. It costs steps, not
  correctness; a bigger pool or a backoff would cut it (R15-Q1).

#### B26. kvg2 with tickets and joins across four cells in simulation

(2026-12-28, R15 plan step 3; `pod_X2Y2_ruche_X4Y2_hbm`, `tests/kvg2` with
`-DKVG_SPREAD=1 -DKVG_CONFIGS=2 -DKVG2_ORDER=1`, shapes-16 at 64×64; log
`logs/hb-multicell-carp-kvg2omc.pod_X2Y2_ruche_X4Y2_hbm-20261228-084244.log`.)
G = 2, F = 3, 4 workers per cell. The geoms, the counter, the pools, the
joins and the three `order` stages are in cell 0; band *f* is in cell 1 + *f*.
Each order stage's output queue crosses cells through a bridge, so there are
3 bridges instead of B23's 6.

- **Byte-identical**: every row matches, and the printed PNG
  (`build/kvg2/order/shapes-16-64.cells4.png`) is identical to B23's, which
  matched koivg's reference.
- 3.11M manycore cycles in 350 steps, against 3.35M in 457 steps for B23's
  G×F graph: 7% fewer cycles, 23% fewer steps. 58 descriptors arrived
  before their group was the head.
- **The bridges' 64-word frame limit applies.** The first run stopped at
  once: `koibl_run: a bound on a queue between cells is over
  KOIBL_BRIDGE_MAX_BATCH`. An order stage feeding a band in another cell
  now emits at most 9 records (63 words) a step, 18 in one cell.
- 4,407 s wall, peak 8.2 GB and 2.5 GB of swap: an unrelated compile ran on
  the workstation for most of the run and was paused near the end, so this
  wall time says nothing about the simulator's speed.

## The CPU runtime: koibl on threads for testing (2026-12-28)

#### B27. koibl_run on x86 runs the tiles' worker loop on threads

(*From user:* "a CPU runtime for koibl that we can use for testing".) Until
now x86 `koibl_run` was `koibl_run_host`: one thread, which always scans
downstream first and always picks the first producer. That order hid B25's
hang (a join out of room without `pending`), which showed only on the board
at w = 3.

- **`koibl/host/x86/koibl_cpu.c`**: `koibl_run` starts `opts.workers` threads.
  Each runs worker.c's loop: scan downstream first, claim a stage with an
  atomic swap, check input (or `pending`, or closed inputs) and room,
  reserve `bound` credits, step, commit, close the outputs on `KOIBL_DONE`,
  and give the credits back on `KOIBL_BLOCKED`. The queues are the tiles'
  own Q3 mpmc code (`koibl/device/koibl_queue.h`), built with `KOIBL_CPU`, so
  `prim.h`'s amoadd, amoswap and fence become sequentially consistent
  compiler atomics. The stage code is the host pass's, as before; only
  `koibl_pop` and `koibl_emit` go through `koibl_hio`'s new `pop`/`buf`.
- **Per-tile state is per thread.** `__device__` globals (one copy per tile
  on the board) are `_Thread_local` on x86 (`koibl.h`). `koibl_atomic_add`
  and `koibl_mem_fence` are real atomics on x86 (`koibl_order.h`'s tickets
  and pools). `koibl_deep_call` and `koibl_yield` (`koibl_deep.c`) keep the
  current context per thread and lock the stack table: a stage that yields
  on one thread resumes on whichever thread claims it next, as on the tiles.
- **For tests**: a watchdog stops a run when no step has finished for
  `KOIBL_CPU_TIMEOUT` s (default 5). It returns error −2 and prints each
  stage's done/pending flags and each queue's ready/credits/open counts.
  `KOIBL_CPU_WORKERS=N` overrides the thread count (1–64).
  `KOIBL_CPU_JITTER=1` with `KOIBL_CPU_SEED` starts each scan at a random
  stage and yields the CPU at random between steps. `KOIBL_X86_SERIAL=1`
  restores `koibl_run_host`. Cycles are nanoseconds, from launch to the
  last stage done.
- `scripts/koibl-cpu-test.sh` builds order, g1_koibl, yield, kvg, kvg2 and kvg2
  with `KVG2_ORDER=1` for x86. Each runs once as written, then with jitter
  for `SEEDS` seeds at 2, 3 and 8 threads.

What it found and checked:

- **A bug only threads show**: kvg2's `geom_win`, a `__device__` global,
  was one process global on x86. With two geoms on two threads, one geom's
  flattener wrote lines into the other's window: G = 2 configs lost 26–30
  of 502 lines and failed (`geom: error 1`). The board was never affected,
  since each tile has its own copy. Fixed by the `_Thread_local` above.
- **A bug in the tiles' Q3 queue** (`koibl_queue.h`). g1_koibl at 8 threads
  under jitter hung in about one run in five. The watchdog's report showed
  one worker in `koibl_pop` holding 8 tickets of q1, with every item
  committed (tail = head) and the other stages starved. Credits bound how
  many items are in flight, but not which slots. A consumer stalled between
  taking ticket *t* and reading it lets the others read and refund ahead,
  and a producer reuses slot *t* for ticket *t + cap*. The stalled consumer
  then waits forever for `seq == t + 1`, and ticket *t*'s item is lost. R5's
  design had a free mark but no producer wait; the code had neither.
  - Fix: slot *i* starts free for ticket *i* (`seq = i`).
  - The consumer marks it free for ticket *t + cap* after reading, with a
    fence before the marks.
  - A producer (`koibl_mpmc_commit`, `try_push`) waits for `seq == t` before
    writing. That wait is bounded, because ticket *t − cap* has already
    been taken.
  - On a 2×2 board the stall would have to outlast about 120 other items,
    so it is unlikely there but possible on bigger meshes. After the fix:
    60 of 60 jitter runs pass at 8 threads, and the full suite passes with
    6 seeds.
  - Cost on the board (`build/cpu/board/`, the old queue rebuilt from HEAD
    as the baseline, same session). kvg2's shapes-16-256 sweep is within
    noise: mean +0.6% with ORDER=0 and −0.5% with ORDER=1, every config
    within ±4%. All runs PASS and are byte-identical.
  - g1_koibl, which does nothing but queue traffic, pays for the producer's
    free-mark loads: stream 441→520 cycles/item at w=1 and 109→129 at w=4
    (+18%); bulk +7–13%. tests/order is +11–22%.
  - The four loads of a group go out before any compare. The consumer's
    marks need only a compiler barrier on the tiles: a remote load whose
    data has come back has been performed. Dropping the fence saved under
    1%, so the remaining cost is the producer's wait.
- The watchdog also reports a worker that never returns after the stop (one
  spinning in a queue or a step): it prints the dump with each busy
  worker's stage and place (in a step, in `koibl_pop`, committing), then
  exits.
- **B25 again, on the workstation**: tests/order with `pending` removed from
  `c_reorder` passes under `KOIBL_X86_SERIAL=1`. On threads it deadlocks at
  w = 3 and 4, and the watchdog reports it after 5 s with `errors=1002`,
  which matches the board.
- Pass on threads: tests/order (and 30 jitter seeds × 2/4/8/16 threads),
  g1_koibl, yield (stacks resumed across threads), kvg, kvg2 with ORDER 0 and 1
  on shapes-16-256, and with `KVG_CONFIGS=3` on skew-256-512 and 1024-512
  (with ORDER 0 and 1, bad_rows = 0). Under jitter: 3 and 16 threads on skew.
  The `--hb` and BlackParrot builds still compile.
- Speed: kvg2 on 1024-512 (ORDER=1, the five 4-worker configs) takes
  0.35 s wall on threads, against 0.69 s under `KOIBL_X86_SERIAL=1`. The
  whole `koibl-cpu-test.sh` (6 tests × 13 runs, builds included) takes about
  3.5 min, most of it building.

#### B28. Per-curve flattening: a path split into blocks of tags (R15 step 4)

(2026-12-28, `tests/kvg2` with `-DKVG2_ORDER=1 -DKVG2_CURVES=K`; logs
`build/kvg2/curves/<scene>.k<K>.log`, K = 0 being B25's ordered kvg2 rerun
in the same session.) A ticket was a whole draw group, so one long path
was flattened by one geom while the others waited at the window. Now:

- **Tickets are blocks of K path tags.** The host cuts each group's path
  tags into blocks of K, giving units `{first draw, first tag, end tag, the
  group's end if this is its last block}`. A geom flattens only its block's
  tags (`flatten_range`), which copies `kvg__cpu_flatten_path`,
  `koivg.h:44505`. It replays tags `tag_first..ta-1` without emitting
  lines, using the same operations (point offset, subpath start, the fill's
  last end), so the block's lines are the whole-path loop's lines, bit for
  bit. A stroke's ends are made for the whole path, because a join reads
  the next tag's and a closed subpath reads its first tag's.
- **Line numbers come from a scan in the join.** A block numbers its lines
  from 0, and its close descriptor carries its line count. `kvg_order`
  releases blocks in ticket order and adds the group's running count to
  each record's line, then sends the end-of-group marker after the group's
  last block. This is R15's line-count scan, done in the concatenation
  join's release. The band renumbers lines by arrival and needs adjacent
  lines to differ, so without it, lines at block boundaries would merge.
- Byte-identical on x86 (K = 4 and 16, every scene; the same lines and
  tiles: skew has 80,795 lines and 230,088 tiles either way; jitter at 3 and 8
  threads) and on the board: shapes-16-256's 16-config sweep at K = 4, and
  everything below.

Board, 4 workers, cycles (millions):

| Scene | G×F | K = 0 (per group) | K = 16 | K = 4 |
|---|---|---|---|---|
| skew-256-512 | 1×4 | 1,379 | 1,406 (+2%) | 1,476 (+7%) |
| | 2×4 | 1,105 | 1,100 | 1,130 |
| | 4×4 | 1,082 | 984 (−9%) | 1,005 (−7%) |
| | 4×2 | 1,752 | 1,585 (−10%) | 1,558 (−11%) |
| | 3×3 | 1,222 | 1,103 (−10%) | 1,099 (−10%) |
| shapes-1024-512 | 1×4 | 1,019 | 1,021 | |
| | 2×4 | 883 | 884 | |
| | 4×4 | 850 | 853 | |
| | 4×2 | 1,414 | 1,413 | |
| | 3×3 | 987 | 986 | |

- **R15-Q5's answer: yes, when paths are uneven.** On skew, splitting the
  big paths takes another 9–10% off ordered kvg2 with 3–4 geoms (on top of
  B25's 21–25% over `path % G`). On 1024-512 nearly every path fits in one
  block, so nothing changes (±0.3%).
- The cost is the replay and the stroke prepass per block: +2% at K = 16
  and +7% at K = 4 with one geom, where splitting can't help. K = 16 is
  the better default.
- "starved" (pool takes refused) drops to 0 at 4×4 with blocks: smaller
  tickets keep each geom's chunk demand small, so younger geoms rarely run
  out of pool.

## koibl in one header (2026-12-28)

#### B29. koibl.h, laid out like koicc's koi.h (*from user*)

The request: koibl's runtime as a single-header source file, structured as
koicc and koivg structure theirs. koicc's `koi.h` is the model: a long
comment on usage and keywords, the public API inside the include guard,
then the runtime after `#ifdef KOI_IMPLEMENTATION` in `/* ==== */` banner
sections with a `#ifdef` per backend, and `runtime/koi.c` is just the define
and the include.

- **`koibl/koibl.h` is the whole C side** (about 3,080 lines). It replaces
  `koibl/include/` (koibl.h, koibl_desc.h, koibl_order.h), `koibl/device/`
  (prim.h, koibl_queue.h, koibl_sync.h, koibl_runtime.h, worker.c,
  koibl_main.c, koibl_bridge.c) and `koibl/host/` (koibl_host_internal.h,
  koibl_graph.c, koibl_emu.c, koibl_deep.c, bp/koibl_bp.h, bp/koibl_host.c,
  x86/koibl_x86.c, x86/koibl_cpu.c, hb/koibl_hb.c). The code moved
  unchanged, apart from what's listed below. `koibl/koibl.c` is
  `#define KOIBL_IMPLEMENTATION` plus `#include "koibl.h"`. The plugin and
  koiblcc stay separate tools.
- **Layout.** The public part: Platform, Keywords, the descriptor, the tile
  primitives and queues (tiles, and x86's implementation), the step API
  (tiles or host), shared words, the host API, ordered queues, and the
  BlackParrot helpers. The implementation: tiles (worker loop, bridges,
  main), then the host (graph objects, building a graph, `koibl_run_host`,
  deep calls), then the platform: BlackParrot, x86 (buffers, then the CPU
  runtime) or cuda-lite.
- **Platforms come from the target.** RV32 means the tiles (`KOIBL__TILE`),
  RV64 means `KOIBL_PLATFORM_BP`, and x86-64 or AArch64 means
  `KOIBL_PLATFORM_X86`. koiblcc's `--hb` build sets `KOIBL_PLATFORM_HB`,
  since it's x86 too. x86's implementation defines `KOIBL_CPU`,
  `KOIBL_STATS` and `_GNU_SOURCE` before any include, as koibl_cpu.c did. A
  program that includes koibl.h still sees what it saw before: on a host,
  no tile primitives or queues.
- **The tiles' implementation is built as separate objects.** koibl.c is
  compiled with `KOIBL_IMPL_WORKER` into `koibl_worker.o` and with
  `KOIBL_IMPL_MAIN` into `koibl_main.o`; under `--hb` it is also compiled
  with `KOIBL_IMPL_BRIDGE`. The link order stays worker loop, then stages,
  then cold code, which B18's I-cache layout depends on. With none of
  these macros defined, koibl.c builds every part. bench.mk has the two
  rules (Makefile.builddefs' `%.o` recipe plus the define). `--hb` writes
  one-line wrappers (`koibl_worker.c` and the rest, plus `koibl_host.c`)
  because replicant's makefiles build each object from a `.c` of the same
  name.
- **Renamed:** koibl_deep.c's static `find` and `find_locked` became
  `deep_find` and `deep_find_locked`, because the BlackParrot and cuda-lite
  hosts define their own `find` and everything is now one translation
  unit. koibl_runtime.h's copy of the `koibl_status` enum is gone; it is
  declared once for both sides. Comments that named another file now name
  its section. Docs written before B29 still cite the old paths; the list
  of replaced files above maps each one to its section.
- **Checked:**
  - Tile code is byte-identical (`.text` and `.text.dram`, objcopy and
    cmp) for g1_koibl, order, yield, kvg and kvg2 (ORDER=1, CURVES=16), for
    every hand-written tile program (g1, g1_api, g1_bp, bp_mmio, deadlock
    and the nine microbenchmarks), and for the `--hb` kernel. So the
    I-cache layout and every board timing so far still hold.
  - The tile symbol maps (`nm -n -S`) are identical.
  - BlackParrot's ELF differs only in what one translation unit changes:
    a few small functions are now inlined (`koibl_cycles`, `koibl__hq_hwm`,
    `koibl_cells`), and the deep-call statics appear because BlackParrot
    now links them.
  - The cuda-lite host objects need the same external symbols as before.
  - `scripts/koibl-cpu-test.sh` passes (SEEDS=2), and so does
    `tests/plugin/run.sh`.
  - Board (after powering the KV260 back on through the smart plug, which
    was off): g1_koibl passes, with cycles/item within 1% of its last run
    (w=1 520.35 against 520.34). kvg2 with ORDER=1 and CURVES=16 on
    shapes-16-256 passes all 16 configs with bad_rows=0 and errors=0.

#### B30. Stages in blocking style (M6, *from user*)

(2026-12-28, [milestone6.md](planning/milestone6.md); board logs
`logs/hb-board-{g1_carp,order,yield,switch,kvg,kvg2}.*-20261228-14*` and
`-15*`; baselines from a worktree at 9a730c1, run the same day.) Every
stage is now `void f(State *, koibl_io *)`, a coroutine: `koibl_pop` waits
for input and returns 0 at end of stream, `koibl_emit` waits for room.
- **The runtime made step functions slower first, through the I-cache.**
  The first M6 runtime was ~4.7 KB of hot code ahead of the stages. The
  step version of tests/order then ran scan w=1 in 1.41M cycles against
  0.98M at 9a730c1: `s_scan` sat on the worker loop's sets (`nm -S -n`,
  addresses mod 4096). One copy of `koibl_mpmc_try_pop` and of the commit,
  the cold paths in `.text.koibl_cold`, and `koibl__coro_switch` moved from
  `.text.koibl_deep` (after libc, where it shared sets with the worker
  loop) into `.text` brought blocking order to 0.90M at w=1. B18's lesson
  again: the hot set must fit in 4 KB, and code after libc isn't
  automatically out of the way.
- **A switch costs ~190 cycles more than a step** (`tests/switch`: 404
  against 214), after both coroutine modes moved to one register switch
  that keeps the worker's registers in DMEM and loads the stage's
  `koibl_coro` in one round trip. Before, a resume through
  `koibl_deep_call` saved the worker's registers in DRAM too: 636 cycles.
- **DMEM mode is slower than DRAM mode** in every streaming run: 752
  cycles a switch, because the live stack is copied out at every wait
  (and in when another stage used the area). The default is DRAM mode
  (`KOIBL_CORO_DMEM` 0); see milestone6.md section 6 for the user's
  scratchpad question.
- **Refill** (commit and re-reserve in place when a reservation fills)
  cut g1_koibl's streaming steps from ~3,000 to ~800: stream w=1 355.77
  cycles per item against 520.35 for step style.
- **Locals in DRAM.** kvg2's band runs all its code on its DRAM stack
  now, encode included. The memo's `memcpy(bits, p, 12)` compiled to 12
  byte loads from DRAM plus 12 byte stores and 3 word loads on the stack;
  with `fbits()` per word, `#pragma GCC unroll` on the 3- and 4-channel
  loops and the row mask computed instead of stored, the per-pixel loop
  has no stack access (objdump). kvg2 then went from 10–22% slower than
  step style to 5–8% slower than step style with the same fix.
- **End of stream:** `koibl_pop` treats a closed input as exhausted only
  when `head == tail` (a refund from another consumer's over-claim may be
  in flight), so two consumers can't each see the queue empty because of
  the other's overshoot. Found by reading the Q3 counters, not by a
  failure.
- **Removed:** `koibl_deep_call` (tile assembly, host versions, the plugin's
  `deep` call-graph lines). The plugin now rejects
  `koibl_status f(...)` stages. `koibl_step_fn` stays internal for the
  bridges and M1's hand-written tests (tests/g1 still builds and runs).
- **Checked:** `scripts/koibl-cpu-test.sh` (SEEDS=3 and 4) passes for
  order, g1_koibl, yield, kvg, kvg2, kvg2-order and switch;
  `KVG2_CURVES=8` passes jittered on x86; `tests/plugin/run.sh` passes;
  every program passes on the board.
- **Across cells** (simulator, pod X2Y2, `-DN_IDS=256 -DG1_SPREAD=1`,
  accumulators in cells 1–3): g1_koibl stream w=4 passes at 137.49 cycles
  per item in 173 steps, against 215.9 in 992 steps for step style (table
  above). The host phase passes too (`errors=0`; its cycle count reads 0
  in the simulator, so no number). Bulk mode is left out: it refuses
  queues between cells by design (`koibl_run: bulk mode can't run queues
  between cells`).

#### B31. The host as a stage, on the board (M7 P1–P2)

(2026-12-28, [milestone7.md](planning/milestone7.md) section 5.1; board
logs `logs/hb-board-{hostq,hostq_bench,switch,g1_carp,order,yield,kvg,kvg2}.*-20261228-1[6-9]*`.)
A graph runs until the host closes its outputs: `koibl_host_stage(g)`,
`koibl_start` returns the host's `koibl_io`, and the host uses `koibl_emit`,
`koibl_pop` and `koibl_close` on it like any stage; `koibl_wait` ends the run.
- **`tests/hostq` passes on the KV260 at 1–4 workers**, with 1024- and
  24-word host rings, and with the same job, echo and tick counts as x86.
  `tests/hostq_bench` moves 1M items each way and ends cleanly.
- **Tiles to host is BlackParrot's uncached loads**: stream 228 cycles per
  item at w=1 against 128 host to tiles; round trip ~4,400 cycles.
- **Bug: the host buffered without bound.** BlackParrot exited with 128
  and thousands of "Errant request packet" lines: the host drained output
  rings into a buffer nobody popped until malloc ran into the koibl heap.
  Now inputs are drained only while their buffer is empty (everything
  inside `koibl_wait`, so a full ring can't deadlock the run), and
  BlackParrot fails loudly if a buffer reaches 0x84000000.
- **The closed mask is in the pending word** (bits 16 and up), so
  `koibl_rt_stage` stays 192 bytes and the scan loads nothing more.
- **tests/switch: 4% slower than M6 (423 against 405 cycles).** Bisected on
  the board: an `int *` out-parameter from `has_work` alone grew
  `koibl_worker` by ~200 bytes and cost 16 cycles per switch; a DMEM static
  instead, branch hints and a cold `finish_stage` brought 448 down to 423.
- **g1_koibl streaming is 2–4% slower, from placement only**: one P2 build
  ran stream w=1 at 348 (faster than M6), the last at 371, with only the
  worker loop changed. The hot set is ~5 KB against the 4 KB I-cache (B18,
  B30). Bulk, order, yield, kvg and kvg2 are within 1% of M6 or faster.
- **Across cells** (M7 P3, simulator `pod_X2Y2_ruche_X4Y2_hbm`): `tests/hostq
  -DHOSTQ_SPREAD=1` passes with its host rings in cells 1 and 2, through
  replicant patch 0004 (a kernel launch that returns, a poll, and a DPI
  receive with a timeout). The first timeout stopped outside the clock
  window, and the next cycle-counter read failed its assertion (`read()
  must be called when clk_i == 1`); it now counts only in-window empty
  tries. g1_koibl across cells: 124.00 cycles per item against M6's 137.49,
  since the bridges wait on the ring's word.
- **An idle host queue** (M7 P4, `tests/hostq_idle`, board) costs a busy
  graph ~2% at one worker (its recv's tail word is loaded on every scan),
  and nothing measurable at four workers.

#### B32. Host coroutines on minicoro; the CPU runtime on any host (2026-12-29)

*From user:* "Use minicoro.h for coroutines so it will work on any
platform."

- **minicoro** (`dependencies/minicoro`, edubart/minicoro 02dad0f, verbatim)
  replaces ucontext on x86 and the hand-written `koibl__swap` on BlackParrot
  for blocking stages on a host (`koibl_run_host`, the CPU runtime). Its
  functions are static (`MCO_API static`), so a program can bring its own
  copy. BlackParrot keeps its static pool of 16 stacks (32 KB each, now plus
  4 KB for minicoro's context) through minicoro's allocator hooks, with
  `MCO_NO_MULTITHREAD`. minicoro keeps no thread-local state across a switch
  (`_mco_prepare_jumpin`/`_mco_prepare_jumpout` set `mco_current_co` before
  the switch, `minicoro.h:567-612`), so a stage resumed on another thread
  goes on correctly. The tiles' coroutines (RV32) are unchanged.
- **Platforms:** `KOIBL_PLATFORM_X86` is now `KOIBL_PLATFORM_CPU`, chosen for
  any target that isn't the tiles or bare-metal RV64 (RV64 Linux is a CPU
  host now). `KOIBL__HOSTED` (not the tiles, not BlackParrot) replaces the
  `__x86_64__ || __aarch64__` tests for `__device__` as `_Thread_local`, the
  atomics and the running stage's per-thread pointers.
- **koiblcc:** `KOIBLCC_CC` (default `cc`) compiles `--x86`'s program, so a
  cross compiler builds it for another host. `--emit[=DIR]` (like koicc's
  `--koi-emit`) runs only the plugin and writes `NAME.koibl.dev.c` and
  `NAME.koibl.host.c`; any C compiler then builds the CPU program from
  `NAME.koibl.host.c` and `koibl/koibl.c`.
- **`--x86` is now `--cpu`** (and its program `NAME.cpu`, was `NAME.x86`),
  since it builds for whatever host runs koiblcc.
  Earlier entries keep the old name.
- **Tests:** `koibl-cpu-test.sh` passes on x86 (SEEDS=2). The same ten
  programs, cross-built with `KOIBLCC_CC="aarch64-linux-gnu-gcc -static"`,
  pass on the KV260's Cortex-A53 cores (Ubuntu, aarch64): each as written,
  with KOIBL_X86_SERIAL=1 for hostq*, and jittered with seeds 1-2 on 2, 3 and
  8 threads, 74 runs. On BlackParrot, `tests/yield` passes, with its
  `koibl_run_host` run on minicoro's RV64 switch; tile cycles are M7's
  (w=1 1,492,150).


#### B33. The tile program without bench.mk (M8, 2026-12-29)

- koiblcc compiles and links the tile program itself with the HammerBlade
  GCC, against `dependencies/bsg_manycore` and `koibl/driver/koibl-tile.ld`.
  The mailbox `koibl_mbox` sits at 0x10, after crt.S's 8-byte interrupt
  table, padded (the linker script asserts both).
- Tile 0 hands out the coroutine stacks at setup from a stack heap the host
  allocates (`koibl_run_opts.stack_heap`, default 1 MB), sized from the
  `koibl__kind_stack` table koibl-stack.py links into the program. A short
  heap is `KOIBL_ERR_STACKS`, reported with the bytes needed.
- BlackParrot's side of a koibl program is built by `hb_prebuild_bp`
  (scripts/hb-bench.sh) from `NAME.koibl.host.c`, not by koiblcc.

#### B34. The ARM as host; the manycore alone at 4×2 (M9, 2026-12-29)

- **The ARM as host.** koibl's cuda-lite host runs on the A53 over
  bsg_replicant's runtime, on `board/zynq-replicant/bsg_manycore_platform.cpp`
  (GP0's FIFOs and CSRs). All ten board programs pass on the BlackParrot
  bitstream with BlackParrot held in reset (milestone9.md 5.1).
- **At most 2 loads in flight.** The PL holds about 4 load responses (the
  endpoint's returned FIFO and the shell's FIFO). Past that it drops them
  (`returned_fifo_full_o` is a "TODO: Assert"). The ROM's 8 hung the host;
  the platform clamps the cap to 2.
- **4×2 without BlackParrot.** manycore-example on the KV260 (patch 0006: 40
  MHz, a 512 MB DRAM window, the masked-write memory) with the machine in
  `board/kv260/machines`: 78,334 LUTs (67%), WNS +11.85 ns at 40 MHz,
  about 33 minutes to build.
- **Vcaches sharing a DRAM window.** On the first 4×2 bitstream, every koibl
  program hung, and so did replicant's own koibl kernel. Replicant's stock
  empty and hw_barrier kernels passed, and so did upstream's SPMD hello from
  an NBF. With `-DKOIBL_TILE_TRACE`, tiles 1–7 waited at the final barrier
  while tile 0 never left its worker. `dram-probe` passed every vcache alone,
  hits and evictions, but with evictions in many vcaches at once vcache x=4
  read x=5's data, and x=6 read x=7's. Cause: manycore-example's
  `top_zynq.sv` takes lg(ruche factor) with `BSG_SAFE_CLOG2`, which gives 1
  for 1 (`bsg_defines.sv:48`). So the DMA id came from x[2:1], and two
  vcaches on one wormhole link shared an id, and with it a DRAM window
  ({cache_id, addr} + dram_base). On 2×2 each link has one vcache, so it
  never shows. Patch 0006 uses `$clog2`.

#### B35. One program, two backends (M12, 2026-12-29)

- **koibl_api.** A hosted build with `KOIBL_PLATFORM_HB` has the CPU and
  HammerBlade backends; the public calls go through the current api's ops
  table. `KOIBL_BACKEND=cpu|hb` picks one with no fallback. The default is
  hb if the device opens, else cpu. On the board the dispatch costs nothing
  measurable: yield 1,540,303 → 1,540,089 cycles, g1 and switch identical
  (milestone12.md 5).
- **One binary, both ways.** `scripts/hb-arm.sh compare PROG` runs the
  ARM binary with `KOIBL_BACKEND=hb`, then `=cpu`; `HB_ENV` passes other
  variables. All ten programs pass both ways on both bitstreams. The A53's
  four threads beat the tiles at 40 MHz by 8–48× in time per unit of work.
- **koiblcc builds `NAME.cpu` by default** (`--no-cpu` skips it). hb-arm
  and hb-bench pass `--no-cpu`.
- **One hb api per process.** bsg_replicant's device maps the PL and the
  u-dma-buf once; a second hb api fails at init.
- The 4×2 Vivado products were moved to `build/kv260/vivado-manycore-4x2/`
  (firmware `build/kv260/fw/manycore-4x2.*`) for M13's build in the same
  directory: manycore-example's generated collateral has no prerequisites, so
  a machine change is ignored unless it is deleted.

#### B36. Two cells on the KV260 (M13, 2026-12-29)

- **The machine** `board/kv260/machines/pod_X2Y1_mesh_X2Y2_hbm_one_pseudo_channel`:
  two pods of 2×2 tiles side by side, 8 tiles and 8 vcaches like the 4×2.
  **Patch 0007** widens manycore-example's I/O row and north/south links to
  both pods' columns and broadcasts the one reset tag to both pods. pods_y
  must be 1.
- **The bitstream**: 78,277 LUTs (66.8%), WNS +12.05 ns at 40 MHz, 31.5
  minutes. Firmware `manycore2c` (`HB_FW`), next to the 4×2's `manycore`.
- **No host changes.** Replicant reads two pods from the ROM, and koibl's hb
  backend opens two cells. dram-probe passes on all 8 vcaches. g1_koibl,
  hostq, kvg and kvg2 pass with stages in the second cell, kvg and kvg2
  byte-identical. Each run takes 2–7 s, against ~100 s and 8 GB for a
  Verilator multi-cell run.
- **The test bed** (*from user*): `scripts/hb-arm.sh` defaults to
  manycore2c. The old 2×2 only checks that the HB backend takes other grid
  shapes. No more hardware simulations (*from user*).

#### B37. Parallel scans and concatenation on the board (M10, 2026-12-29)

- `tests/pscan` (an exclusive scan as the join J, reduce-scan-propagate R
  and decoupled look-back L) and `tests/pcat` (ordered concatenation: the
  join, W1, W2), swept with `scripts/m10-sweep.sh` on one manycore2c cell:
  132 runs, every output right.
- `koibl_lookback` (koibl.h): one descriptor per ticket; walkers park on a
  predecessor's state word with `koibl_yield_on`.
- The join's owner costs about 700 cycles per ticket. L wins for even work
  (4.3× at one item per ticket, 12–20% from 16), loses for uneven work
  (2.6×). W1 beats the join by 43% on near-even segment lengths and ties it
  on very uneven ones, so kvg2 keeps its join (milestone10.md 5.3).

#### B38. Queue kinds and handles (M11, 2026-12-29)

- **Blocks per port.** The tiles' `koibl_io` has one block per input and
  output, a union of the kinds (`mpmc`, `spsc`), with a 4-bit kind per port
  in one word (`koibl_io.kinds`). It is 240 bytes, against M10's 268.
- **`spsc` is the bridge ring.** Send and recv are one ordinary step,
  `koibl__copy`. A single-instance producer writes the other cell's ring
  itself, and a sole consumer reads it if the ring holds the queue's
  capacity (`KOIBL_BRIDGE_DIRECT`). kvg2 across cells takes 57% fewer
  steps. The host rings already had the same layout, so host queues are
  `spsc` too, and the tiles' `koibl__send` and `koibl__recv` are gone.
- **Spans**: `koibl_out_span` / `koibl_out_wrote` on every backend, and
  `koibl_io_get_{out,in}_{mpmc,spsc}`. `-DKOIBL_DEBUG_HANDLES` fails a run
  that writes a span after a wait (`KOIBL_ERR_HANDLE`, `tests/handles`).
- **`spmc` dropped**: in-place emits save 13–16 cycles an item
  (`tests/emitbench`), but only with a strided typed emit.
- **Cost**: against M10 on manycore2c, switch is +9.7% (I-cache placement:
  the hot runtime and stage code exceed the 4 KB I-cache) and hostq_bench's
  one-worker round trip +5%. Everything else is within ±1% or faster. x86
  suite, board set and the 4×2 and BlackParrot 2×2 grid checks pass
  (milestone11.md 5).
- **After M11** (milestone11.md 4.12–4.16):
  - `spmc` is back behind `-DKOIBL_SPMC`, still no faster than the copy.
  - Why the macro slows other queues 3–12%: not the slot layout
    (`tests/slotbench`: every layout within 0.2% on the same instructions).
    It's I-cache placement. The extra kind test in `koibl__commit` reorders
    the hot code (5.7 KB against a 4 KB direct-mapped I-cache), and that
    alone is yield +7%, g1 +5%. P5's emitbench +8% was a register spill to
    a DRAM stack.
  - The hot runtime's order is pinned: each function has its own
    `.text.koibl_hot.NN` section, and `koibl-tile.ld` links them in HEAD's
    order. The release tile code is unchanged, and gcc can no longer
    reorder these functions. With the pin and its tests moved, the macro
    costs g1 nothing and yield +2.9%. A single-producer commit for the
    release build was slower and was dropped.
  - BlackParrot ran as host on the board. Its host-queue round trip had
    regressed 44% in P4. The scan now tests work before room, and an
    empty recv on a DRAM ring waits on the tail word.
  - A host queue with one stage on the other end uses the ring directly.
    BlackParrot's round trip is 2,979 cycles (M10: 4,756).
  - A direct producer spills to an overflow ring in its own DRAM when the
    ring between cells is full (kvg2 across cells −7.3%).

#### B39. B20's memory comparison again, on manycore2c (2026-12-30)

*From user*: rerun the streaming/bulk comparison on the 2×2×2 grid.
`KVG_CONFIGS=4 scripts/kvg-sweep.sh` (stream and bulk D2 F2 w4; the ARM is
the host now; `KVG_SPREAD=1`: draws in cell 0, fine in cell 1). Results in
`build/kvg/sweep-m4c1/` (one cell) and `build/kvg/sweep-m4c2/` (two cells).
Every run is byte-identical. Bulk can't spread: `koibl_run` refuses bulk
queues between cells, so kvg skips bulk configs when it spreads. GPU
columns are B20's (RTX 2080 SUPER; not rerun).

Memory:

| Scene | GPU used | GPU allocated | Streaming, 1 cell | Streaming, 2 cells | Bulk, 1 cell | Draw temp, peak |
|---|---|---|---|---|---|---|
| shapes-16-256 | 52.9 KB | 224 KB | 4.0 KB | 4.0 KB | 18.0 KB | 10.8 KB |
| shapes-16-512 | 97.4 KB | 416 KB | 4.0 KB | 4.0 KB | 37.2 KB | 19.8 KB |
| shapes-64-256 | 211 KB | 832 KB | 4.0 KB | 4.0 KB | 68.5 KB | 15.0 KB |
| shapes-64-512 | 299 KB | 896 KB | 4.0 KB | 4.0 KB | 117.8 KB | 21.1 KB |
| shapes-256-256 | 714 KB | 3,328 KB | 4.0 KB | 4.0 KB | 234.5 KB | 15.9 KB |
| shapes-256-512 | 1,422 KB | 3,584 KB | 4.0 KB | 4.0 KB | 533.8 KB | 24.9 KB |
| shapes-1024-256 | 3,170 KB | 13,312 KB | 4.0 KB | 4.0 KB | 1,014.2 KB | 19.7 KB |
| shapes-1024-512 | 5,668 KB | 14,336 KB | 4.0 KB | 4.0 KB | 2,120.5 KB | 28.9 KB |

Time, millions of cycles (40 MHz):

| Scene | Stream, 1 cell | Bulk, 1 cell | Bulk vs stream | Stream, 2 cells | B20 stream (2×2, M3 runtime) |
|---|---|---|---|---|---|
| shapes-16-256 | 59 | 63 | +5.9% | 56 | 66 |
| shapes-16-512 | 216 | 223 | +3.0% | 200 | 237 |
| shapes-64-256 | 123 | 130 | +5.8% | 113 | 141 |
| shapes-64-512 | 364 | 379 | +4.1% | 328 | 401 |
| shapes-256-256 | 264 | 297 | +12.4% | 244 | 309 |
| shapes-256-512 | 791 | 843 | +6.7% | 637 | 851 |
| shapes-1024-256 | 912 | 1,016 | +11.4% | 791 | 1,077 |
| shapes-1024-512 | 2,178 | 2,260 | +3.7% | 1,623 | 2,319 |

- **Memory is B20's to the word.** Streaming holds 4 KB of queues on every
  scene, in one cell or two (the four queues' bound, 256 words each). Bulk
  holds 18 KB to 2.1 MB, and the GPU 53 KB to 5.7 MB (14 MB allocated).
  Across cells, the bridge rings come on top of that, and their size is
  fixed: the 1 KB DMEM arena (`KOIBL_BRIDGE_WORDS`) and a direct
  producer's 4 KB DRAM spill ring (`KOIBL_BRIDGE_SPILL_WORDS`). `qsum`
  doesn't count them.
- **Streaming is now faster than bulk on every scene, by 3–12%**. In B20 the
  two were within ±5%. The cause wasn't measured.
- **Two cells are 5–25% faster than one.** The gain is largest on the
  biggest scene, with fine in the second cell.
- The current runtime (B19's `fmin.s`/`fmax.s`, blocking stages, `koibl_io`
  ports, the ARM host) is 6–15% faster than B20 on one cell.

#### B40. kvg streaming on all 8 tiles of manycore2c (2026-12-30)

*From user*: how fast is streaming on all 8 tiles? `KVG_SPREAD=1` runs the
draws in cell 0 and fine in cell 1, 4 workers per cell
(`KOIBL_HB_WORKERS` is per cell). `KVG_CONFIGS=5` (D2 F2, D2 F4, D4 F2),
`6` (D3 F3, with `-DKOIBL_BRIDGE_SPILL=0`) and `7` (D4 F4, one cell only).
Results in `build/kvg/sweep-c{5,6,7}c{1,2}/`. Every run is byte-identical.

Millions of cycles at 40 MHz. "Best" includes the queues' memory:

| Scene | 8 tiles D2 F2 | D2 F4 | D4 F2 | D3 F3 | Best, 8 tiles | Best, 4 tiles | 4 tiles / 8 tiles |
|---|---|---|---|---|---|---|---|
| shapes-16-256 | 56 | 35 | 52 | 40 | D2 F4 35 (0.9 s, 6.1 KB) | D4 F4 33 | 0.94× |
| shapes-16-512 | 200 | 115 | 196 | 140 | D2 F4 115 (2.9 s, 7.6 KB) | D4 F4 118 | 1.03× |
| shapes-64-256 | 113 | 82 | 96 | 81 | D3 F3 81 (2.0 s, 9.0 KB) | D4 F4 70 | 0.87× |
| shapes-64-512 | 331 | 195 | 314 | 241 | D2 F4 195 (4.9 s, 7.8 KB) | D4 F4 201 | 1.03× |
| shapes-256-256 | 241 | 198 | 169 | 174 | D4 F2 169 (4.2 s, 8.0 KB) | D4 F4 157 | 0.93× |
| shapes-256-512 | 662 | 488 | 523 | 494 | D2 F4 488 (12.2 s, 7.4 KB) | D4 F4 453 | 0.93× |
| shapes-1024-256 | 790 | 768 | 476 | 596 | D4 F2 476 (11.9 s, 8.0 KB) | D4 F4 545 | 1.15× |
| shapes-1024-512 | 1,591 | 1,420 | 1,081 | 1,356 | D4 F2 1,081 (27.0 s, 8.0 KB) | D4 F4 1,314 | 1.22× |

- **8 tiles are 0.87–1.22× the best 4-tile run.** One cell with D4 F4 has 8
  stages for 4 tiles, so every tile stays busy. Split by function, cell 0
  has only the draws and cell 1 only fine. Whichever half the scene loads
  more sets the pace, and the other cell's tiles idle. Draw-heavy scenes
  (1,024 shapes) gain the most with D4 F2. Fine-heavy scenes gain with
  D2 F4.
- **D4 F4 can't spread.** Its 16 queues between cells take 16 + 48 queue
  slots with the spill on, and 32 with it off, against
  `KOIBL_MAX_QUEUES` 32. Off, the bridge arena gives each ring too little
  room for a direct consumer, so cell 1 needs 16 recv stages, against
  `KOIBL_MAX_STAGES` 12. D3 F3 needs the spill off (9 + 27 > 32).
- What would use 8 tiles: D4 F4 across cells (bigger limits, or fewer
  bridged queues, for example a merge per fine before the bridge), or a
  placement that puts both draws and fine in each cell.

#### B41. Ready masks in place of the stage cache (M14, 2026-12-30)

[milestone14.md](planning/milestone14.md) §4.5–4.6. The tiles' worker no longer copies every stage into DMEM (`ls[12]`, about 1,200 bytes) and scans them. Each cell has ready masks in DRAM, and a worker claims a set bit, copies that stage's 128-byte descriptor image, and runs a step.
- **No stage limit and no per-stage table in tile memory.** 71 stages run in one cell (tests/protos `many`). Yield's free DMEM went from 512 to 1,664 bytes.
- **kvg D4 F4 runs across manycore2c's two cells**, which B40 couldn't: 30.2M cycles on shapes-16-256 and 905M on shapes-1024-512, 0.86× and 0.84× of B40's best 8-tile runs.
- **The runtime's microbenchmarks are slower than on the scan:** switch 1.65×, yield 1.30–1.34×, g1_koibl stream 1.22–1.37×. kvg, kvg2, prefix-sum and hostq are within 3%. The cost is the I-cache, not atomics:
  - `tests/opbench` times DRAM operations on one tile. A load or a dependent atomic costs 15–17 cycles, an atomic nothing waits on 2–3, and a fence 3–4. An I-cache line miss costs about 17.
  - The scan's step path was already larger than the 4 KB I-cache in these programs, so each step refetches it, and the masks' path is about 1.1 KB longer.
  - Where every step changes stage (switch), the descriptor fetch adds about 260 cycles.
- **The vanilla core has no `amoand`** (as R3 says: the vcache has `amoswap`, `amoadd` and `amoor`). The first P3 build hung on it. A bit stays set while its stage runs, a claim word keeps two tiles off one stage, and only the claim's holder clears the bit, with `amoadd`.
- `__builtin_ctz` on the tiles calls libgcc's `__ctzsi2`, which the linker put on the hot runtime's I-cache lines. koibl uses an inline loop.
- Board steps now have timeouts in `scripts/hb-arm.sh`: copy 60 s, build 120 s, load 90 s. A wedged board (one needed a power cycle during P4) fails a run instead of hanging it.

#### B42. Pinning's cost, and the scheduler unit alone (M15 H0–H1, 2026-12-30)

[milestone15.md](planning/milestone15.md) §3.1–3.2.
- **Pinning every instance to one tile** (`KOIBL_PIN=1`) costs kvg and kvg2 0–13% on shapes-16-256: D4 F4 1.027 in one cell, 1.009 across cells. M14's 58.0M "pinned" figure was the draws on one tile column and the fines on the other (`KVG_CONFIGS=8`, 1.77× again here), a whole-proto split rather than per-instance pinning. In the board set, pinning loses where the stages are few or uneven against the tiles: backends 1.6×, kvg2 G2 F3 across cells 1.55×, yield w=2/3 1.3×.
- **kvg's F can't go past 4:** a stage has at most 4 inputs and 4 outputs (`KOIBL_STAGE_IO`, in the descriptor and the tiles' stage image), so over-decomposed bands need wider ports first.
- **`-Os` for the runtime alone** shrinks the hot code by 412 B and makes almost everything slower (g1 1.12–1.19×, backends 1.3×). Switch gains (0.75×). This rules out code size alone as the cost: -Os code runs more instructions per step. Dropped.
- **Running a runnable stage again in place** (`-DKOIBL_RERUN`): handles across cells 0.77×, but switch 1.25× and g1 stream 1.04–1.06×. Off.
- **The scheduler unit, design B** (`rtl/koibl_sched/`; the user then chose design C, stealing over home words in DRAM, milestone15.md §4.0): its RTL agrees with koibl.h's C model on 10^6 random operations (32 and 64 stages; 3×10^5 at 512) in a Verilator testbench, and synthesizes alone to 734 LUTs and 248 FFs for 64 stages with 22.8 ns slack at 40 MHz.
- **The x86 runtime on the model** (then `KOIBL_CPU_HWSCHED=1`, now `=2`: one unit per tile, every stage pinned): `KOIBL_CPU_HWSCHED=1 SEEDS=2 scripts/koibl-cpu-test.sh` passes every test (`logs/h1-cpu-hwsched.txt`). The model runs on each test's ready-mask runs: once as written, then 2, 3 and 8 threads under jitter for 2 seeds. Its scan runs are unchanged.

#### B43. Design C: stealing over home words, in x86 and RTL (M15 H1c, 2026-12-30)

[milestone15.md](planning/milestone15.md) §3.3, §4.0. The user chose design C. Every stage has a home tile, and its ready and running bits live in that tile's words in memory. A tile's unit takes with atomics on them, and steals from other tiles' words when its own are empty.
- **x86 (`KOIBL_CPU_HWSCHED=1`):** lock-free, with `__atomic_fetch_and` and `_or`, and no claim word. A running count per stage would fail the run if two tiles ever stepped one stage. The suite passes under jitter (`logs/h1c-cpu-hwsched.txt`). Steals, lost claims and give-backs all occur, and dropping the give-back makes a stage run twice on every seed.
- **RTL (`rtl/koibl_sched/koibl_sched_c.sv`):** a protocol engine with a memory port. The testbench runs 10^5 operations exactly against a C++ reference, and 9×10^5 concurrently over 2 and 4 units with random memory latency. It checks claim by claim that nothing runs twice, nothing is lost, and nothing is left after a drain. Synthesized alone: 1,173 LUTs, 533 FFs, 19.0 ns slack at 40 MHz.
- **The vcache's `amoand` (Q13):** `bsg_cache` has it. bsg_manycore's link to the cache doesn't decode it (an `amoand` packet stops the simulation: "Invalid packet op: 0111"), and the vcache array doesn't pass the amo mask down. `patches/zynq-parrot/import/bsg_manycore/0001-vcache-amoand.patch` fixes both, and `tests/multicell/amoand` checks it from the host in cosim on the 4×2 ruche pod in about 30 s. The 2×2 mesh machine doesn't build in the bigblade flow (Verilator stops on ruche-row width warnings).

#### B44. The unit in every tile, in cosim (M15 H2, 2026-12-31)

[milestone15.md](planning/milestone15.md) §3.4.
- **`koibl_tile`** (`rtl/koibl_sched/koibl_tile.sv`, hetero type 9): the stock vanilla core, the design C unit and its `bsg_manycore_endpoint_standard`, joined to the router by a switch. Tile EPA words 0x2000–0x20ff go to the unit, from the network or straight from the tile's own core. The unit's DRAM atomics use reg_id 31, and a core load or atomic into x31 waits while the unit has one out. The router's P port is plain valid/ready for any type but 0, so the switch gives the core the credits a vanilla router would.
- **Two traps:**
  - `bsg_manycore_endpoint_standard` takes only loads, stores and amoswap. The unit's port is loads (TAKE, config) and stores (RELEASE, WAKE), so that is enough.
  - zynq-parrot's manycore-example top passes no `hetero_type_vec_p` to the pods, so every tile on the board is type 0 whatever the machine says. Passing it doesn't help either, because synthesis can't see the parameter (B45).
- **Machines:** `patches/replicant/0005`, `0006` (one and two cells of koibl_tiles in bigblade-verilator); `board/kv260/machines/pod_X2Y1_mesh_X2Y2_hbm_one_pseudo_channel_koibl` (manycore2c with type 9). The vcache `amoand` patch must be applied.
- **Cosim** (`scripts/hb-cosim-set.sh`, `KOIBL_SET_ARGS=-DKOIBL_HWSCHED`): `tests/multicell/hwsched` (the unit alone) and the board set's programs pass, one cell and across two. The unit endpoints print "counter overflow" once at time 3330, before reset is raised. It is harmless.
- **Cosim is slow for these:** about 2–25 minutes per program at board sizes (prefix-sum 24 min), against seconds on the board. g1 needs `-DN_IDS=256`. `-DN=...` breaks prefix-sum's host build: `N` is used elsewhere.

#### B45. manycore2ck: the bitstream and the board set (M15 H3, 2026-12-31)

[milestone15.md](planning/milestone15.md) §3.5.
- **Tile types on the FPGA:** upstream hides `hetero_type_vec_p` from synthesis (`ifndef SYNTHESIS` in pod_mesh_array, pod_mesh_row, pod_mesh), so every tile takes `bsg_manycore_tile_compute_array_mesh`'s default. `patches/zynq-parrot/0008` (now only `Makefile.hardware`) swaps in `rtl/koibl_sched/bsg_manycore_tile_compute_array_mesh.sv`, a copy that defaults to type 9, when `KOIBL_TILE_RTL` is set (hb-fpga.sh sets it for a `_koibl` machine). The Makefile's DEFINES don't reach Vivado as Verilog defines.
- **Vivado ran out of memory:** synthesis with koibl_tiles takes 18.9 GB plus four 2.6 GB parallel-synthesis helpers. A `~/.Xilinx/Vivado/Vivado_init.tcl` with `set_param general.maxThreads 1` and `catch { set_param synth.maxThreads 1 }` removes the helpers. Use it only for the build, then delete it. `THREADS=4` doesn't help. The build takes 51 min.
- **Cost:** 93,310 LUTs (79.7%) against 78,277, so 1.9k LUTs per tile, and CLBs 97.5% used. WNS +11.94 ns.
- **Firmware:** `HB_APP=manycore HB_FW=manycore2ck scripts/hb-board.sh package firmware`. hb-arm loads manycore2ck for the `_koibl` machine. The GP0 map and the machine header are the same as manycore2c's.
- **The board set passes** on manycore2ck, with and without `-DKOIBL_HWSCHED`. Its switch alone costs 4–14% on memory-bound programs: every core packet passes through a FIFO. The unit's own effect ranges from 0.86 (switch) to 1.17 (kvg2-spread).
- **H3b:** the switch's FIFOs now have a same-cycle bypass (`koibl_tile_bypass_fifo`). In cosim, koibl_tiles without the unit match stock tiles' cycles (switch 974 = 974, g1 stream within 2%). It was never built into a bitstream: M15 is closed (*from user*).

#### B46. koibl on hardware contexts (M16 step 1, 2026-12-31)

[milestone16.md](planning/milestone16.md).

- **Run:** `scripts/hb-arm.sh run PROG -DKOIBL_HWCTX`, or `KOIBL_SET_ARGS=-DKOIBL_HWCTX scripts/koibl-board-set.sh OUT`. The firmware is `manycore2ctx`.
- **The board set passes,** 15 of 15, and so does the new `tests/ctxmix`.
- **I-cache placement again:** the first version had `koibl__try_pop` and yield's stage code on the same lines, one of three reasons it ran 1.6× slower than vanilla. The contexts' code now comes first and the stages right after it.

#### B47. Host placement, lanes across cells, and stealing for koibl's stages (M16 steps 2–3, 2026-12-31)

[milestone16.md](planning/milestone16.md) §2–5.

- **New bitstream,** still firmware `manycore2ctx`: a thief can give a context back with a new wait. 86,991 LUTs (74.3%), +6.5 ns of slack at 40 MHz. The unit test passes on the board (`rtl/koibl_ctx/board.sh run ctx`).
- **The board set passes,** 15 of 15, at 0.75× vanilla (geometric mean). `tests/ctxsteal` is new.
- **Host switches** (environment; `HB_ENV=` for hb-arm.sh): `KOIBL_HWCTX_MAP=1` prints the placement, `KOIBL_HWCTX_NONE=1` leaves all stages to the workers, `KOIBL_HWCTX_NOSTEAL=1` turns stealing off, `KOIBL_HWCTX_DUMP=SECONDS` prints every context of a run that hangs, `KOIBL_WAIT_ITEMS=1..511` sets how many items a producer may have waiting beside a full queue, a buffer-full at least (milestone16.md 4.5).
- **Run it more than once.** Stealing depends on timing, and two of its problems showed in only some runs (g1 across cells: 78 or 128 cycles an item). One run a program is not enough here.

#### B48. Turns in a full DRAM queue, and records split at a bridge (M16 step 4, 2026-12-31)

[milestone16.md](planning/milestone16.md) §4.

- **Split records, vanilla too:** two producers that commit at once can finish out of order, and then `ready` ends inside a commit. The bridge's send took that as a frame. It now takes everything up to the queue's tail.
- **Finding it:** a changed copy of the test never failed (0 of 40), because its timing was different. Dumping the queue's slots and the consumer's state from the host, after an unchanged test had hung, showed a record without its last item. A delay in the commit then made vanilla split frames in both runs tried.
- **Soak a queue change.** The failure came once in 2 to 36 runs, so a clean board set said nothing about it.
- **A killed run can wedge the board.** Every later run then fails at the copy step and looks like a failing test. Check that it answers, and power-cycle it if not.
- **`-DKOIBL__HELP`:** 1 (default) asks another tile to hand out turns, 0 leaves it to the consumer, 2 asks nobody. `-DKOIBL__TEST_STRICT` turns off the exception that keeps a graph from stopping, and must hang `tests/ctxturns`.

#### B49. A stage that never wakes after koibl_yield_on (2026-12-31)

`koibl-cpu-test.sh`'s hostq-small failed in about 1 of 75 runs: "the run ended while the host was still sending", or a deadlock. The watchdog's dump had a send stage asleep (bit 0, pending 0) with 60 items in its queue.

- **Cause:** worker A reads the ready word. Worker B runs the same stage, which now waits on a word, and clears its bit. The word changes. A still has the old bits, takes the stage and runs it. The stage has stopped waiting on a word, so idle workers no longer look at it, and its bit is 0. If its next input is there already, nothing sets the bit again.
- **The tiles' worker had it too,** vanilla and the workers of `-DKOIBL_HWCTX`. `tests/wordwait` (pairs of stages that wait on each other's word, then yield) hung in all 5 runs that got going on the KV260, with 3 workers. Bridges and host queues on the tiles were safe: they are polled all the time.
- **Fix:** whoever ends a stage's wait on a word also sets its ready bit (`wait_bit`, and `worker_ready` on the CPU). That path is cold, so a normal step costs nothing more.
- **Widening the gap is a good test:** with a sleep between reading the bits and the claim, hostq-small failed in 26 of 30 runs, and in none with the fix. At normal timing: 0 of 800, against 4 of 300.

#### B50. A producer that closes a full queue never wakes (2026-12-31)

With `-DKOIBL_HWCTX`, a stage whose items waited beside a full koibl_mpmc could call `koibl_close` on that output and go on with another one. Then it could sleep for good.

- **Cause:** whoever moved its last items into the queue looked at one flag: closed, so close the queue, otherwise wake the producer. A producer that had closed the output and still waited for the move got the close and no wake-up.
- **Fix:** two flags. `KOIBL__WAITS` says that the stage waits, `KOIBL__SHUT` that it closed the queue, and the mover acts on both.
- **Test:** the graph `shut` in `tests/ctxturns`. The version before (67827d2) hung in 2 of 6 runs, with one step's room for everyone. This one passed all.

Two things this work showed about the cost of code that runs when a queue is full:

- **A stage's stack is in DRAM.** One more call level, or a register more to save, costs at least 100 cycles. One flat function was faster than three small ones.
- **That code is rarely in the I-cache,** so its size counts more than its instructions: about 35–40 cycles for every 16 bytes that run. `-Os` beat `-O2` there.

#### B51. koibl_yield_on that never lets anyone else run (2027-01-01)

`tests/order` with `-DKOIBL_HWCTX` hung at `concat w=1`. The test wasn't in the board set, so nobody had seen it.

- **Cause:** in a context, `koibl_yield_on(p, old)` returned at once, without a switch, if the word had already changed. A stage that changes the word itself between reading it and waiting (`koibl_pool_take` counts the pool's `gen` up) then called it in a loop, and no other stage of its tile ever ran.
- **Fix:** it gives the other contexts at least one turn, whatever the word says.
- `order` and `sharedq` are in the board set now.

#### B52. 30% from two functions on the same I-cache lines (2027-01-01)

While the bound was being removed (milestone16.md 4.5), ctxmix at w=4 became 30% slower. Several changes to the design that should have helped didn't.

- **Cause:** the contexts' hot code had grown by about 1 KB. The linker puts the stages right after it, so one of the test's busiest stages moved onto the same sets of the 4 KB I-cache as `koibl__try_pop` and `ctx_mq_pop`, which it calls for every item.
- **How to see it:** compare `nm -S` of the two builds, address modulo 4,096, for the functions that call each other in a loop. Do that before changing a design because of one program's number.
- **Fix:** the group marks and the lanes' window moved into functions of their own, which made the hot code small again.

#### B53. A stage's stack was too small (2027-01-01)

With the new bridges, `tests/hostq` with `-DKOIBL_HWCTX` hung in every run. From the host it looked as if the run had never started: the queues' headers were back in the state that setup leaves.

- **Cause:** `koiblcc` gives a stage its own depth plus a margin for koibl's code under it. The margin was 384 bytes. A wait that commits, parks items and hands out another producer's turn takes 496. So one stage wrote over the saved registers of the next one, which then jumped to a wrong address.
- **It was there before.** The version before the bridges (373748c) could already need 464 bytes. No test hit it.
- **Fix:** the margin is 640 bytes with `-DKOIBL_HWCTX` (vanilla needs 240 of its 384). `koiblcc` now measures the real depth in every linked program (`koibl-stack-check.py`) and warns if it is over the margin. It checks the worker's stack too: 512 of 576 bytes.
- **`KOIBL_HWCTX_DUMP=SECONDS`** also prints the headers of the queues in DRAM now. That is what showed the restart.

#### B54. Producers that keep each other out for good (2027-01-01)

`tests/bridge` on vanilla tiles hung about once in 30–150 runs of one case: queues of 4 items, groups of 3, three workers, and producers with several outputs. It hangs without a bridge too, and in the version before (373748c).

- **What a dump of a hung run showed:** every queue empty, three producers ready to run, and the queues' free slots moving between 2 and 4 all the time.
- **Cause:** a step reserved one slot on every output before it ran. Three producers at once took one slot each in every queue, so none of them found the 3 it needed in one queue. Each gave up, gave its slots back and tried again.
- **Fix:** no reservation before a step (milestone16.md 4.9). A stage takes room when it emits, on that output only, and holds none while it waits.
- **`koibl_emit_n` needs room for the whole group at once,** so anything that holds slots while it waits for more can do this. A retry that gives up everything first was tried as well, but not holding anything in the first place is simpler.

#### B55. Copy loops that spill to DRAM (2027-01-01)

A pop cost 26 cycles an item, although it sends eight loads at once and a round trip is 17 cycles.

- **Cause:** the loop kept a pointer for each of four slots, the values, their marks and the expected marks. That is more than the registers, so the compiler put three values on the stack in the middle of the loop. A stage's stack is in DRAM: storing a value waits for its load, and reading it back is another round trip.
- **How to see it:** look for `(sp)` inside the loop in the tile's disassembly. The C code shows nothing.
- **Fix:** slots are contiguous up to the array's end, so one pointer does, and the comparison works in the registers that hold the marks (`koibl__in_row`).
- **The same rule for a stage's own code:** an array on its stack is in DRAM. Load several elements before using the first one, as `koibl_emit_n` does now.
- Addresses of globals can end up on the stack too, when a loop uses them (`KOIBL__ADDR`).

#### B56. Upstream's bsg_manycore under our changes (2027-01-02)

Upstream's `master` (`795245e9`, 92 commits) is merged into our bsg_manycore
fork, and the hardware contexts are on top as a commit instead of a patch that
a script applied.

| Submodule | Before | Now |
|---|---|---|
| import/bsg_manycore (`koibl`) | a25a7e05 | 96df6d48 |
| import/basejump_stl | b17588e1 | 9b141608 (upstream's; the new bsg_manycore needs its cache and tag master) |
| import/bsg_replicant | 83e2441b | the same: its 38 newer commits are mostly simulator and macOS work |

- **Contexts are a build option** (`KOIBL_HWCTX=1`). The number comes from a package, `koibl_cfg_pkg.sv` (0) or `koibl_cfg_ctx_pkg.sv` (8), because the Makefiles' defines don't reach Vivado through the IP packaging.
- **Fixes in the core that came with it:** an older floating-point result could overwrite a newer `flw`; a result could be written back twice in a stall; an `.aq` fence could clear too early; FP flags were lost when another CSR instruction issued; flags and signs of `fcvt` and `fmul`.
- **What the contexts needed:** upstream changed when the FP write-back stages move. The context number beside the `flw` write-back now follows the remote response when one is forced in, and the one beside the FPU's last stage moves every cycle.
- **Checked in the one-tile testbench** (short runs): with 0 and with 8 contexts, the same trace, cycle for cycle, as upstream's core on 750 random programs and 146 directed cases. `make ctx` in `testbenches/single_tile` mixes random programs over the contexts: 300 mixes, 12,568 switches, nothing wrong. Nine of twelve planted bugs are caught; the other three look like they can't change anything (a remote response can't arrive before MEM holds the running context).

Bitstreams at 40 MHz:

| Firmware | LUTs before | LUTs now | Slack now |
|---|---|---|---|
| manycore2ctx | 86,991 (74.3%) | 90,403 (77.2%) | +6.38 ns |
| manycore2c | 78,277 (66.8%) | 79,694 (68.0%) | +11.09 ns |
| hammerblade (BlackParrot) | not compared | 82,861 (70.8%) | +14.06 ns |

On the KV260, all of it passes: the board set (18 of 18) on both machines, the
cases that used to hang, the soak programs, the contexts' own unit test, and
`hello` with `hello_world` on BlackParrot.

Cycles on the new hardware ÷ the old, same programs (under 1 is faster):

| Program | manycore2c | manycore2ctx |
|---|---|---|
| kvg2, two cells | 0.978 | 0.991 |
| kvg2, in order | 1.005 | 1.000 |
| g1 (9 results) | 1.000 | 1.001 |
| sharedq (16) | 1.000 | 1.001 |
| bridge (48) | 0.998 | 1.003 |
| geometric mean of all programs | 0.998 | 1.000 |

So the merge costs area and no speed. Single results move by up to 6%, one run
each. The firmware from before is in `build/kv260/fw-before-merge/` on the
workstation.
