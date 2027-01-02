<p align="center">
    <img src="assets/icon.png" width="128px" style="margin: auto" alt="">
    <h1 align="center">koi-blade</h1>
</p>


koi-blade provides streaming graph execution for Bespoke Silicon Group's tiled manycore chip [HammerBlade](https://github.com/bespoke-silicon-group/bsg_bladerunner). Write host and device code in a single C source file and deploy persistent, streaming graphs to HammerBlade.

Graphs are composed of stages and specialized queues for joining, sorting, and load balancing. Queues can work between tiles or cells. Stages are fibers that can yield and resume depending on queue availability and tile capacity. Data can be streamed to and from a materialized (running) graph using a special host stage.

## Getting Started

A koi-blade program is both host and device code in a single C source file, similar to how CUDA works. `koibl.h` provides both the API definitions and implemention in a single file. `koiblcc` compiles host and device code. A CPU runtime is available for quickly testing programs, this is especially useful because the HammerBlade manycore exists only in a lab. The `--cpu` flag for `koiblcc` compiles device stages for use on the CPU runtime.

### Requirements

`koiblcc` needs LLVM 21.1.8 for its compiler plugin. It looks in `~/.cache/koi-deps/llvm-21.1.8`, or wherever `LLVM=/path/to/llvm` points. It also needs the RISC-V toolchains from the `zynq-parrot` submodule ([docs/bringup.md](docs/bringup.md), section 2.2).

### Simple Program

Stream numbers into a graph that doubles them and read the results back.

```c
#include "koibl.h"
#include <stdio.h>

typedef struct ex_scale {
    int factor;
} ex_scale;

/**

__stage__ defines code that runs on the device.
it is not compiled for the host unless `--cpu` is passed to `koiblcc`.
 
 Arguments:
    args - host-provided arguments to the materialized stage
    io - input/output ports to queues

 **/
__stage__ void scale(ex_scale * args, koibl_io * io) {
    int v;

    // - pops values from input 0
    // - yields when queue is empty
    // - resumes when queue is available
    while (koibl_pop(io, 0, &v, 1) == 1)
    {
        // - emits values to output 0
        // - yields when buffer is full
        // - resumes when buffer has space
        koibl_emit(io, 0, v * args->factor);
    }
}

int main(void) {
    // create a graph
    koibl_graph * g = koibl_graph_new();

    // create a queue for input numbers
    koibl_queue * in = koibl_queue_new(g, 64), *out = koibl_queue_new(g, 64);

    // create a special host stage,
    // which can stream data in/out of a materialized graph
    koibl_stage * host = koibl_host_stage(g);

    // attach the host stage to write to the in queue at output port 0
    koibl_produce(host, in, 16);

    // attach the host stage to read from the out queue at input port 0
    koibl_consume(host, out);

    // create a scale stage instance
    koibl_stage * scale = koibl_stage_new(g, scale, &(scale_t){ 2 }, sizeof(scale_t));

    // attach the scale stage to read from the in queue at input port 0
    koibl_consume(scale, in);

    // attach the scale stage to write to the out queue at output port 0
    koibl_produce(scale, out, 16);

    // materialize the graph, either on the CPU or HammerBlade device depending on configuration
    koibl_io *io = koibl_start(g, (koibl_run_opts){ .workers = 2 });

    // emit 5 integers to output port 0 (the in queue)
    for (int i = 1; i <= 5; i++)
    {
        koibl_emit(io, 0, i);
    }

    // close output stream at port 0 on the host stage
    koibl_close(io, 0);

    int v;

    // read scaled values from input port 0 (the out queue)
    while (koibl_pop(io, 0, &v, 1) == 1)
    {
        printf("%d\n", v);
    }

    // closes host stage output ports and waits for graph to complete execution
    koibl_wait(io);

    return 0;
}
```

### Build and run on the CPU

The CPU runtime runs on any host with threads (tested on x86-64 and aarch64 Linux). `--cpu` builds for the machine you're on.

```sh
koibl/driver/koiblcc double.c --cpu
build/koibl/double/double.cpu
```

`KOIBLCC_CC` picks the compiler, so `KOIBLCC_CC="aarch64-linux-gnu-gcc -static"` cross-builds for ARM. `--emit=DIR` only writes the generated sources, `double.koibl.dev.c` (the device code) and `double.koibl.host.c`, for builds of your own. On any host:

```sh
koibl/driver/koiblcc double.c --emit=gen
cc -Ikoibl gen/double.koibl.host.c koibl/koibl.c -lm -pthread
```

`KOIBL_CPU_WORKERS` overrides the number of worker threads the program asks for. `KOIBL_CPU_JITTER=1` with a `KOIBL_CPU_SEED` shuffles the scheduling, which helps shake out ordering bugs. `scripts/koibl-cpu-test.sh` runs the test suite this way.

### Editor setup

For [clangd](https://clangd.llvm.org/) (the VS Code clangd extension, for example):

```sh
cmake -S . -B build/cmake
cp .clangd.template .clangd
```

## Background

General-Purpose computing on Graphics Processor Units (GPGPU) has its roots in graphics programming, it's even in the name! Using a Graphics Processing Unit (GPU) effectively for compute and rendering requires a style of programming that is very different from programming a CPU.

1. Programs for the GPU are called kernels, and they are often written in specialized C-like languages without much tooling available.
2. Resources need to be managed on the CPU, and they need to be sized ahead of time for your compute and rendering pipelines.
3. Executing code involves creating a buffer of commands to execute kernels and move data, then issuing the commands with a slow syscall.
4. Careful management of memory fences is required to make sure your code is correct.
5. Reading data back from the GPU is avoided at all costs.
6. Scalar (CPU) code is often very slow on the GPU, and even something as simple as sorting can turn into thousands of lines of code to do efficiently.

In recent years there have been efforts in industry and academia to provide easier APIs and more flexible programming models for GPUs:

- [NVidia's Compute Unified Device Architecture (CUDA)](https://developer.nvidia.com/cuda), and [AMD's Radeon Open Compute (ROCm)](https://www.amd.com/en/products/software/rocm.html) provide a unified C++ API for both host and device code.
- [CUDA streams](https://docs.nvidia.com/cuda/cuda-programming-guide/02-basics/asynchronous-execution.html) and [device graph launch](https://developer.nvidia.com/blog/enabling-dynamic-control-flow-in-cuda-graphs-with-device-graph-launch/) provide graph and streaming execution on NVidia GPUs.
- [D3D12 Work Graphs](https://devblogs.microsoft.com/directx/d3d12-work-graphs/) allow building graph topologies for executing kernels on the GPU.
- [Tawa](https://www.csl.cornell.edu/~zhiruz/pdfs/tawa-cgo2026.pdf) and [Allo](https://github.com/cornell-zhang/allo) provide DSLs for building execution graphs and streams on FPGAs and GPUs.

All of these solutions make programming certain tasks on the GPU easier and more efficient, but they fail to make data-dependent and order-dependent workloads easier.

### Data-dependent workloads

Produce variable-size data between processing stages, this is sometimes known as data amplification. Routing in mixture-of-experts models, curve flattening in vector graphics, geometry tesselation, ray tracing, and miriad other algorithms all have this property. Because there is no way to reallocate existing buffers or allocate new buffers on the GPU, this requires conservative buffer allocations on the host for worst case scenarios. It also means developers must choose how to handle failures, either by reading back failures from the GPU and rerunning a pipeline or computing partial, incorrect results.

### Order-dependent workloads

Require advanced sorting algorithms with specific hardware requirements and sometimes tens of thousands of lines of code for what is normally a simple operation on CPU. If two arrays of data need to join together, both arrays must have all of their data available before joining any items.

### Streaming Graphs

Streaming graph architectures provide an elegant solution to data-dependent and order-dependent workloads. Streaming graphs are composed of stages and queues. A stage is the compute unit, similar to a kernel on a GPU. A queue connects stage inputs and outputs to each other. Specialized queues allow for load balancing, joins, and sorts between stages. Defining a program is building a graph where stages are the nodes and queues are the edges. Once a graph is defined, it can be materialized (instantiated) to start processing data. Data can be streamed into input queues and out of output queues. Materialized graphs can be persistent or one-shot depending on the use-case.

Unfortunately, GPUs either do not have the required hardware to execute streaming graphs, or they do not provide an API to access it. In order to implement streaming graphs on a GPU, the CPU would need to act as the scheduler for stages and move data through queues. This would be prohibitively expensive, as CPU/GPU roundtrips are far too slow for this task. The scheduler and the queues must exist on the same hardware that is running the stages of the graph. [HammerBlade](https://github.com/bespoke-silicon-group/bsg_bladerunner) from the [Bespoke Silicon Group](https://bsg.ai/) is a manycore GPGPU that provides a hardware platform capable of implementing streaming graphs efficiently.

### References

- ["I want a good parallel computer"](https://raphlinus.github.io/gpu/2025/03/21/good-parallel-computer.html) (Raph Levien)
- [GRAMPs: A Programming Model for Graphics
Pipelines and Heterogeneous Parallelism](https://graphics.stanford.edu/~yoel/notes/090305-gramps-davis.pdf) (Sugerman et al.)
- [Single-pass Parallel Prefix Scan with Decoupled Look-back](https://research.nvidia.com/sites/default/files/pubs/2016-03_Single-pass-Parallel-Prefix/nvr-2016-002.pdf) (Merrill and Garland)
- [Fast segmented sort on GPUs](https://www.ssslab.cn/assets/papers/2017-hou-fastsegsort.pdf) (Hou et al.)
- [Faster segmented sort on GPUs](https://dl.acm.org/doi/10.1007/978-3-031-39698-4_45) (Kobus et al.)
- [ModernGPU's Segmented Sort](https://moderngpu.github.io/segsort.html) (Sean Baxter)
- [Introduction to GPU Radix Sort](https://gpuopen.com/download/Introduction_to_GPU_Radix_Sort.pdf) (Harada and Howes)
