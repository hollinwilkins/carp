# Milestone 12: one program, several backends (koibl_api)

Status: **done** (2026-12-29). First of M12, M13, M10, M11 (*from user*, 2026-12-29: "Reorder them to this though: m12,m10,m11", then "just get m13 done after the current milestone"). Everything below is *from Claude* unless marked otherwise. *From user:* Claude makes the milestones' decisions and reports them at the end. Labels are explained in [overview.md](overview.md).

## Contents

- [1. Goal](#1-goal)
- [2. Decisions this milestone starts from](#2-decisions-this-milestone-starts-from)
- [3. Phases and results](#3-phases-and-results)
- [4. Design](#4-design)
- [5. Measurements](#5-measurements)
- [6. Open questions](#6-open-questions)

## 1. Goal

*From user* (2026-12-29): "Support multiple backends during runtime. Look at koivg for how it manages multiple backends (WebGPU, WebGL, CPU) with kvg_api. Build a similar koibl_api struct that manages a CPU or HammerBlade runtime, that is configurable. This means that CPU stages should be output by default with koiblcc also."

Today a koibl program's backend is fixed when it is compiled. koibl.h defines the host API (`koibl_run`, `koibl_start`, `koibl_wait`, `koibl_state_read`, `koibl_queue_hwm`, `koibl_cycles`) once per platform: `KOIBL_PLATFORM_CPU` (koibl.h:3454), `KOIBL_PLATFORM_HB` (koibl.h:3970) or `KOIBL_PLATFORM_BP` (koibl.h:3061). koiblcc builds the CPU program only with `--cpu`. After M12, one host program carries both the CPU runtime and the HammerBlade (cuda-lite) runtime and picks one when it runs. The program, an environment variable, or the fallback order makes the pick.

Done when:

- `koibl_api` exists, after `kvg_api`: options, a backend enum, init and deinit, and a current api per thread. The existing entry points dispatch through the current api, and a program that never mentions `koibl_api` behaves as before.
- koiblcc builds the CPU program by default. With `--cuda` it also builds the kernel and a host that has both backends.
- On the KV260, one aarch64 binary per program runs all ten board programs both ways, `KOIBL_BACKEND=cpu` (the A53's threads) and `KOIBL_BACKEND=hb` (the tiles), with matching results. This is checked on the 4×2 manycore bitstream and on the hammerblade bitstream.
- `tests/backends` builds a graph and runs it on the CPU, then on HammerBlade, in one process, and compares the two results.
- The x86 suite passes unchanged. ~~One multi-cell simulation runs through the HammerBlade backend.~~ Dropped, *from user* (2026-12-29): "Don't bother with hardware simulation tests anymore, we will use the 2x2x2 FPGA when it is ready." Multi-cell runs move to M13's board.

## 2. Decisions this milestone starts from

- **koivg's pattern, adapted.** These are the pieces of `dependencies/koivg` that M12 follows:
  - `kvg_backend` is an enum whose `kvg_backend_default` is resolved at init (koivg.h:1058-1064).
  - `kvg_options` is filled by `kvg_options_init`, which leaves fields already set (koivg.h:1131-1187, 1217).
  - `kvg_api_init` takes a caller's buffer and returns `required_size`, and `kvg_api_init_alloc` wraps it (koivg.h:1219-1239).
  - The current api is thread-local, through `kvg_set_api`/`kvg_get_api`/`kvg_get_backend` (koivg.h:1241-1243, 4273, 5385-5399).
  - Each public call reads `kvg_get_api()` and branches on `api->backend` (for example koivg.h:4095-4097).

  koivg's default is "koi if a koi context is current, else CPU" (koivg.h:4322-4326). koi itself tries backends in order and honours `KOI_BACKEND=` without falling back (koi.h:3536-3547, 12790-12834). koibl takes both rules (§4.3).
- **koibl's names stay** (memory: koibl naming). The new names are `koibl_api`, `koibl_options`, `koibl_backend`, `koibl_api_init`, `koibl_set_api` and so on. Stage, queue, pop and emit are unchanged.
- **Stages are already in the host program.** `NAME.koibl.host.c` includes the user's source, and `__stage__` is empty on a host (koibl.h:105-110), so the CPU runtime needs nothing new from the plugin. The kind table `koibl__host_kinds` (koibl.h:865-866) is the CPU's stage table. Its order must match the tiles' `koibl__kinds`, which the plugin writes from the same list (checked in P2).
- **BlackParrot keeps one backend.** It is bare metal with no threads, and it drives the tiles through the mailbox, not cuda-lite. It gets the same `koibl_api` with `koibl_backend_bp` as its only backend, so programs read the same, but there is no runtime choice there (M12-Q2).
- **No hybrid.** One run is all on one backend. Splitting a graph's stages across the CPU and the tiles is out of scope, as koivg dropped its hybrid backend (PROVENANCE change 1) (M12-Q3).

## 3. Phases and results

| Phase | What | Status |
|---|---|---|
| P1 | `koibl_api`: options, backend enum, init/deinit (buffer and alloc), the thread-local current api, a default api made on first use; existing entry points dispatch through an ops table; the CPU backend alone | Done (c8f9823) |
| P2 | The HammerBlade backend beside the CPU one in one hosted build (`KOIBL_WITH_HB`): platform sections become backend sections; tile group and kernel path become run-time options | Done (c8f9823); one HB api at a time (§4.6) |
| P3 | koiblcc: the CPU program by default (`--no-cpu` to skip); `--cuda` adds the kernel and both-backend host objects; `hb-arm.sh` builds one binary | Done (3c13dfa); hb-arm builds the host objects, not koiblcc (§4.6) |
| P4 | Tests: x86; the board, each program with both backends from one binary, on both bitstreams; `tests/backends`; ~~one multi-cell simulation~~ (dropped, *from user*) | Done: x86 passes; 40 of 40 board runs (10 programs × 2 backends × 2 bitstreams); the BlackParrot flow unchanged (§5) |
| P5 | Docs: koibl.h's header, README, examples/README, overview, bringup | Done, except README.md, which has the user's uncommitted edits (§4.6) |

## 4. Design

### 4.1 The API

```c
typedef enum koibl_backend_enum {
    koibl_backend_default = 0,  // resolved at init (4.3)
    koibl_backend_cpu = 1,      // threads on this host (today's KOIBL_PLATFORM_CPU)
    koibl_backend_hb = 2,       // HammerBlade tiles through bsg_replicant's cuda-lite (KOIBL_PLATFORM_HB)
    koibl_backend_bp = 3,       // BlackParrot's tiles through the mailbox (bare metal only)
} koibl_backend_enum;
typedef uint32_t koibl_backend;

typedef struct koibl_options {
    int is_initialized;
    koibl_backend backend;
    koibl_run_opts run;          // the defaults for runs that pass {0}
    // cpu
    int cpu_threads;             // most worker threads (0: the host's cores)
    // hb
    const char *hb_kernel;       // kernel.riscv (NULL: KOIBL_HB_KERNEL, else the program's argv[1])
    int hb_device_id;
    int hb_tg_x, hb_tg_y;        // a cell's tile group (0: the machine's whole pod, from its ROM)
} koibl_options;

void koibl_options_init(koibl_options *o);       // fills what is 0, as kvg_options_init
int  koibl_api_init(koibl_api **api, const koibl_options *o,
                    size_t buffer_len, void *buffer, size_t *required_size);
int  koibl_api_init_alloc(koibl_api **api, const koibl_options *o);
void koibl_api_deinit(koibl_api *api);           // releases the device (hb: hb_mc_device_finish)
void koibl_set_api(koibl_api *api);              // this thread's
koibl_api *koibl_get_api(void);
koibl_backend koibl_get_backend(void);
const char *koibl_backend_name(koibl_backend b);
```

`koibl_run`, `koibl_start`, `koibl_wait`, `koibl_state_read`, `koibl_queue_hwm` and `koibl_cycles` keep their signatures and use `koibl_get_api()`. If no api is current, the first call makes a default one (`koibl_api_init_alloc` with zeroed options) and sets it. Existing programs therefore run unchanged, and `KOIBL_BACKEND` alone moves them between backends.

The per-run `koibl_run_opts` (workers, bulk, stack_heap) stay per run. `options.run` only supplies their defaults. The HammerBlade tile group was the compile-time `KOIBL_HB_TG_X/Y` (koibl.h:3996). It becomes `hb_tg_x/y`, defaulting to the pod read from the machine's ROM, so one host binary serves the 2×2 and the 4×2 bitstreams. The kernel's `bsg_tiles_X/Y` still come from koiblcc. The api checks the two match at launch and says so, rather than hanging.

### 4.2 Inside

```c
struct koibl_api {
    koibl_options options;
    koibl_backend backend;
    const koibl__backend_ops *ops;  // run, start, advance, finish, state_read, queue_hwm, cycles, ring ops
    void *impl;                     // the backend's own state (hb: hb_mc_device_t, the cells' heaps)
};
```

The platform sections of koibl.h's implementation become backend sections that can be compiled side by side. Their statics take prefixes (`koibl__cpu_`, `koibl__hb_`), and each exports one `koibl__backend_ops`. Today the HB section's globals (`dev`, `hb_podv`, `hb_live`, the heaps) move into `impl`, so an api owns its device.

The shared host layer (graphs, `koibl__sess`, `koibl_run_host`, minicoro) is untouched. The tile side (`KOIBL__TILE`) is untouched.

Two things need care in a build with both backends:

- `__device__` is `_Thread_local` on a host. That is right for the CPU runtime and harmless for HB, whose host never runs a stage.
- The `hb_mc_*` headers are included only under `KOIBL_WITH_HB`.

A hosted build without `KOIBL_WITH_HB` has only the CPU backend. Asking it for `hb` fails at init with "this program was built without the HammerBlade backend (koiblcc --cuda)", as koi does (koi.h:12814-12818).

### 4.3 Choosing the backend

These rules are applied in order:

1. `options.backend`, if it isn't `default`.
2. `KOIBL_BACKEND=cpu|hb|bp`, which picks that backend with no fallback, as `KOI_BACKEND` does.
3. Otherwise the order hb, then cpu: the first backend that was built and starts. hb starts if `hb_mc_device_init` succeeds and the kernel loads.

If the program chose a backend, or `KOIBL_BACKEND` named one, a failure is reported and koibl falls back to nothing. In the default order a failure is printed with `KOIBL_DEBUG=1` and the next backend is tried. `koibl_get_backend()` tells the program which one ran.

### 4.4 koiblcc

| Build | Today | M12 |
|---|---|---|
| `koiblcc foo.c` | the tile program (mailbox), `foo.koibl.host.c` | the same, and `foo.cpu`, the CPU program (`--no-cpu` skips it; `--cpu` is accepted and does nothing) |
| `koiblcc foo.c --cuda [--machine DIR]` | `tile/kernel.riscv` | the same, and `host/foo.o` and `host/koibl.o` with both backends (`-DKOIBL_WITH_HB`), for a replicant runtime to link (`scripts/hb-arm.sh`, the multi-cell simulation) |
| `koiblcc foo.c --emit` | the two generated files | unchanged |

`KOIBLCC_CC` still picks the compiler for the host objects, so `aarch64-linux-gnu-gcc` builds the ARM host. The program's `main` stays the user's. With the HB backend built in, koibl provides replicant's regression `main` (`-Dmain=koibl__user_main` today). It takes an optional kernel path and passes it to the default api's `hb_kernel`. The CPU backend ignores it.

### 4.5 Scripts

- `hb-arm.sh run PROG [--backend cpu|hb]` builds one binary and runs it with `KOIBL_BACKEND` set. Without the flag it runs both and compares the outputs.
- `hb-board.sh` (BlackParrot) is unchanged.
- `koibl-cpu-test.sh` builds through the default koiblcc output.

### 4.6 What changed from the plan, and why

- **One HB api at a time.** The HB section's globals stay static instead of moving into `impl`. bsg_replicant's device is one per process in practice: `hb_mc_device_init` maps the PL and the u-dma-buf. A second `koibl_api_init` for hb while one is open fails with `KOIBL_API_NO_BACKEND`. CPU apis are unlimited. This also answers M12-Q4: a CPU run beside an HB run is possible, but two HB runs at once are not.
- **No separate `KOIBL_WITH_HB` switch to remember.** `KOIBL_PLATFORM_HB` now means the CPU backend plus the HB one. `KOIBL_WITH_HB` is what the sections test.
- **koiblcc `--cuda` does not build host objects.** The ARM host needs the board's replicant headers and the cross compiler. hb-arm.sh already compiles them, and they already carry both backends. koiblcc builds `foo.cpu` by default; `--cpu` makes a failure an error.
- **`hb-arm.sh compare PROG`** (and `HB_ENV`, e.g. `HB_ENV=KOIBL_BACKEND=cpu`) instead of `run --backend`.
- **The HB main** takes `argv[1]` as the kernel and `argv[2]` as the test name, both optional. The kernel comes from `options.hb_kernel`, then `KOIBL_HB_KERNEL`, then `argv[1]`. `koibl_exit` in an HB program goes back to that main (setjmp), which closes the device.
- **README.md is not updated.** It has the user's uncommitted edits; koibl.h's header and examples/README carry the new API.

## 5. Measurements

All on 2026-12-29. The board logs are `logs/hb-arm-*-20261229-12*`.

**Dispatch costs nothing measurable.** The same programs on the 2×2 hammerblade bitstream, with koibl.h before M12 (e795aa7) and after:

| Program | Before | After |
|---|---|---|
| yield w=1, cycles | 1,540,303 | 1,540,089 |
| g1_koibl stream w=4, cycles/item | 90.67 | 90.67 |
| switch, cycles per switch | 425 | 425 |

The BlackParrot flow (hammerblade bitstream, BlackParrot as host) against M8: switch 421 (421), g1 stream w=4 91.42 (91.88), prefix-sum 5,652,703 (5,667,780).

**Both backends from one binary.** Every program passes on both, on both bitstreams. These are the A53's 4 threads (cpu) against the tiles (hb), in ns per unit of work. HB cycles are at 40 MHz on the 4×2, 25 ns each; CPU "cycles" are nanoseconds.

| Program (4×2 manycore bitstream) | hb | cpu | hb / cpu |
|---|---|---|---|
| switch, per switch | 617 cycles = 15.4 µs | 677 ns | 23× |
| g1_koibl stream w=4, per item | 133.06 cycles = 3.33 µs | 425 ns | 7.8× |
| yield w=1 | 2,314,956 cycles = 57.9 ms | 2.98 ms | 19× |
| prefix-sum n=10000 | 9,477,497 cycles = 237 ms | 4.93 ms | 48× |

Wall time per run, including the PL load and the device's start (hb), is 1.7–12 s on hb and 0.5–1.2 s on cpu. hostq_bench takes 53 s on the 4×2 and 93 s on the 2×2. At 40 MHz the tiles lose to the A53 on these programs. The FPGA's clock and every remote access crossing the PS–PL boundary (M9-Q1) dominate.

**Size.** The ARM `koibl.o` with both backends has 50,947 bytes of text, against 34,125 with HB alone (+16.8 KB, the CPU backend).

**One graph on two backends** (M12-Q1): yes. `tests/backends` runs one graph on hb, then cpu, and the other way round. Each run allocates its own device memory and starts from the stages' initial states, and `ran_on_host` tells `koibl_state_read` where the last run left them.

## 6. Open questions

- **M12-Q1** (P1): Can one `koibl_graph` run on two backends one after the other? A run writes the device side into the graph's objects (`state_eva`, `ran_on_host`, the queues' `eva`). Those must be reset per run or kept per api. `tests/backends` decides this. **Answered: yes** (§5). Each run writes them afresh.
- **M12-Q2**: Should BlackParrot get a second backend, `koibl_run_host` on its own core (one thread, minicoro), chosen at run time like the others?
- **M12-Q3**: A hybrid backend, where a graph's host-heavy stages run on CPU threads and the rest on the tiles. M7's host stage is a narrow case of this. It is out of scope until someone asks.
- **M12-Q4** (P2): Can two apis on two threads run at once (a CPU run beside an HB run)? The thread-local current api allows it, but bsg_replicant's device and koibl's host stage may not. **Partly answered:** one HB api per process (§4.6); a CPU run beside it is allowed but not tested.
