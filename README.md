<p align="center">
    <img src="assets/icon.png" width="128px" style="margin: auto" alt="">
    <h1 align="center">koi-blade</h1>
</p>


koi-blade provides a streaming graph execution for the manycore [HammerBlade](https://github.com/bespoke-silicon-group/bsg_bladerunner) architecture. All of your host and device code is written in C in the same source files, similar to how CUDA bundle host/GPU code. koi-blade provides graph primitives with a scheduler which both execute on the device. Graphs are composed of stages connected by queues. Graphs are defined on the host machine and executed on the HammerBlade manycore.



Inspired by Raph Levien's ["I want a good parallel computer"](https://raphlinus.github.io/gpu/2025/03/21/good-parallel-computer.html). Graph execution architecture based on [GRAMPs](https://graphics.stanford.edu/~yoel/notes/090305-gramps-davis.pdf).
