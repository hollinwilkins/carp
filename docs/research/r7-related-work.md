# R7: Related work

**Status:** first pass (2026-12-27), written from memory, not from the papers. Before anything here goes into the thesis, the bibliographic details must be checked and each "takeaway" confirmed against the paper (R7-Q1). Items marked *(PhD thread)* came from the Mac-side review.
**Question:** What prior work does this project build on or have to be compared with? What does each piece contribute to the plan?
**Answer:**
- **GRAMPS** is the closest prior system: bounded queues between programmable stages, with reserve/commit and static priority.
- **The progress theory** comes from Kahn process networks and Parks' bounded scheduling, plus punctuation from stream databases.
- **GPU software pipelines** show the design space on GPUs: persistent threads, Whippletree, megakernels vs wavefronts, CUDARaster, cuRE, Piko, Work Graphs.
- **koivg's own lineage** is Vello-style compute 2D rendering with a segmented sort.
- **The compiler side** (splitting kernels at barriers and yields) is MCUDA/POCL loop fission and coroutine lowering.

What none of them target: a **cache-light manycore with tiny local memories and no compare-and-swap**, with a **stated progress guarantee under bounded memory**, running a **real 2D renderer**.

## Contents

- [Pipelines with bounded queues](#pipelines-with-bounded-queues)
- [Progress and memory theory](#progress-and-memory-theory)
- [GPU task scheduling and software pipelines](#gpu-task-scheduling-and-software-pipelines)
- [2D rendering on compute](#2d-rendering-on-compute)
- [Scans, sorts and queues](#scans-sorts-and-queues)
- [Compiling barriers and yields](#compiling-barriers-and-yields)
- [Manycores and dataflow hardware](#manycores-and-dataflow-hardware)
- [Positioning](#positioning)
- [Open questions](#open-questions)

## Pipelines with bounded queues

| Work | What it is | Takeaway for us |
|---|---|---|
| **GRAMPS** (Sugerman, Fatahalian, Boulos, Akeley, Hanrahan; ACM TOG 2009) | Programmable graphics pipelines as graphs of *thread* stages (stateful, long-running) and *shader* stages (stateless, data-parallel), linked by bounded queues. Reserve/commit on queue windows; a static-priority scheduler that prefers downstream stages to keep queues small. | The model we start from (User: "GRAMPS is the inspiration"). Its shader/thread split is our stateless/stateful split ([R4](r4-forward-progress.md#classifying-stages)). It ran on simulated many-cores and CPUs, not on a machine like ours. |
| **D3D12 Work Graphs** (Microsoft, 2024) | GPU-side producer/consumer nodes; the runtime sizes backing memory and nodes launch work for other nodes | The industry version: the device schedules, the host builds the graph. Its memory sizing rules are worth comparing with our bounds. |
| **StreamIt** (Thies, Karczmarek, Amarasinghe; CC 2002) | Stream language of filters with declared push/pop/peek rates; the compiler schedules statically | Declared rates are our per-step bound `b`. Static rates allow deadlock-free capacities to be computed (SDF below). |
| **Tawa** *(PhD thread)* (arXiv 2025) | Automatic warp specialization on GPUs; stages connected by asynchronous references ("arefs") | Producer/consumer specialization inside one kernel. Our addition: per-stage *state* as a first-class value, and fine-grained dispatch across tiles. |
| **Allo** *(PhD thread)* (PLDI 2024) | Composable accelerator design language with dataflow between kernels | Dataflow composition for spatial hardware; a comparison point for the koicc side. |

## Progress and memory theory

| Work | Takeaway |
|---|---|
| **Kahn process networks** (Kahn; IFIP 1974) | Deterministic processes over unbounded FIFOs with blocking reads compute a unique result regardless of schedule. Our stages are Kahn processes when they don't peek at queue state. |
| **Parks' bounded scheduling** (Parks; PhD thesis, UC Berkeley 1995) | With bounded FIFOs, "artificial deadlock" can happen in a network that would run with unbounded ones. Fix: on deadlock, grow the smallest full buffer. This is our [joins](r4-forward-progress.md#joins) case, and spilling is its practical form. |
| **Synchronous dataflow** (Lee and Messerschmitt; Proc. IEEE 1987) | With fixed rates, buffer sizes that guarantee no deadlock can be computed statically. It applies to stages with fixed rates. |
| **Punctuation** (Tucker, Maier, Sheard, Fegaras; IEEE TKDE 2003) | Markers in a stream saying "no more items with key ≤ k", which let blocking operators (sort, group, join) emit and free state early. It's our option for bounding sort state ([R4](r4-forward-progress.md#sorts-and-other-whole-input-stages)). |

## GPU task scheduling and software pipelines

| Work | Takeaway |
|---|---|
| **Persistent threads** (Gupta, Stuart, Owens; InPar 2012) | Launch only as many workgroups as fit and loop over work. That's our persistent-worker model; it also documents the lack of progress guarantees between GPU workgroups. |
| **Softshell** and **Whippletree** (Steinberger et al.; SIGGRAPH Asia 2012, 2014) | Dynamic task scheduling on GPUs with persistent megakernels and per-task-type queues. The closest GPU analog to a device-side scheduler. |
| **Megakernels Considered Harmful** (Laine, Karras, Aila; HPG 2013) | Wavefront path tracing: split a megakernel into stages with state in memory between them. Supports keeping stage state in memory, not registers. |
| **CUDARaster** (Laine and Karras; HPG 2011) | A full sort-middle triangle rasterizer in CUDA with binning stages. Shows the binning-and-ordering costs a software pipeline pays. |
| **cuRE** (Kenzel, Kerbl, Schmalstieg, Steinberger; ACM TOG 2018) | A streaming software graphics pipeline on GPUs with bounded queues and order preservation. The most direct "bounded queues for rendering" precedent. |
| **Piko** (Patney et al.; ACM TOG 2015) | Graphics pipelines written as bin-based stages that the compiler fuses and schedules. Relevant to "bin as early as possible" (User). |

## 2D rendering on compute

| Work | Takeaway |
|---|---|
| **Vello** (Levien and the Linebender project; open source, no formal paper) | Compute-shader 2D renderer: scene encoding, prefix-scan monoids, flatten, bin, coarse per-tile command lists (PTCL), fine. koivg follows this structure ([R6](r6-koivg-anatomy.md)); its "bump allocate, detect overflow, rerun" scheme is what we want to replace. |
| **Sparse strips** (Linebender research, 2024–2025) | 2D rendering by strips of 4-pixel rows. koivg's strips stage is this. |

## Scans, sorts and queues

| Work | Takeaway |
|---|---|
| **Single-pass prefix scan with decoupled look-back** (Merrill and Garland; NVIDIA tech report NVR-2016-002) | The scan whose progress argument we reuse ([R4](r4-forward-progress.md#decoupled-look-back)). |
| **Segmented sort** (Hou, Wang, Feng, et al.; ICS 2017) | The sort koivg's segmented tile sort follows (`koivg.h:19251` comment). |
| **Bounded MPMC queue** (Vyukov, 1024cores.net) and **LMAX Disruptor** (Thompson et al., 2011) | A sequence number per slot makes out-of-order commits safe; our [Q3](r5-queues.md#q3-many-to-many-queue-in-dram) uses it with `amoadd` in place of compare-and-swap. |

## Compiling barriers and yields

| Work | Takeaway |
|---|---|
| **MCUDA** (Stratton, Stone, Hwu; LCPC 2008) | Runs CUDA on CPUs by loop fission at barriers. Variables live across a barrier become per-thread arrays. It's the transformation for [R2's barrier option](r2-koicc-backend.md#barriers). |
| **POCL** (Jääskeläinen et al.; IJPP 2015) | The same idea in an LLVM-based OpenCL implementation, with "work-item loops" and region analysis. |
| **Protothreads** (Dunkels, Schmidt, Voigt, Alonso; SenSys 2006); Tatham, "Coroutines in C" (2000) | Stackless coroutines in plain C with `switch`/`case __LINE__`. Our prototype for `step` functions. |

## Manycores and dataflow hardware

| Work | Takeaway |
|---|---|
| **Raw** (Taylor et al.; IEEE Micro 2002) | Tiled processor with a software-exposed network; stream programs mapped spatially. |
| **J-Machine** (Dally et al.; 1992) | Message-driven execution: arriving messages dispatch handlers. A precedent for wake-on-message, like our `lr.w.aq` sleep. |
| **Celerity / HammerBlade** (Davidson et al., IEEE Micro 2018, and later Bespoke Silicon Group papers) | The manycore we run. CUDA-Lite is its programming model ([R3](r3-tile-execution-model.md#how-cuda-lite-launches-kernels)). |

## Positioning

*(User: "SPMD extended with structure and communication between workers", and data-dependent fine-grained dispatch across a manycore, the gap Tawa leaves.)*

| | GRAMPS | Work Graphs | cuRE / Whippletree | **This project** |
|---|---|---|---|---|
| Hardware | Simulated many-core / CPU | GPU | GPU | Manycore with 4 KB tiles, no CAS |
| Queues | Bounded, reserve/commit | Runtime-sized | Bounded (cuRE) | Bounded, tile-memory rings + DRAM spill |
| Progress argument | Informal | Runtime's | Informal | **Stated and proven** (User: required) |
| Stage state | Thread stages | Node records | Implicit | **Explicit `State` + `step`**, movable between tile memory and DRAM |
| Workload | Rendering pipelines | Games | Triangle rendering | A full 2D vector renderer (koivg) |

## Open questions

| ID | Question | Where |
|---|---|---|
| R7-Q1 | Check every citation and takeaway above against the papers; get the full author lists, venues and years right. | Before any thesis text |
| R7-Q2 | Does cuRE or Whippletree state a progress guarantee? If so, how does it compare with [R4](r4-forward-progress.md)? | M4 |
| R7-Q3 | Which recent HammerBlade papers describe the scheduling or runtime work already done on this hardware? | Before M2 |
