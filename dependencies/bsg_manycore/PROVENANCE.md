# Our copy of bsg_manycore's tile pieces

*From user:* "If the library for HammerBlade is small, we should include it in
`koiblcc` so it has no external dependencies." koiblcc builds the tile
program from these files and the HammerBlade toolchain, without the
zynq-parrot checkout (docs/planning/milestone8.md).

- Source: `github.com/bespoke-silicon-group/bsg_manycore`, commit
  `5f7572bd11e692bd843d7a7f399cd317280f44c1` (2025-09-24, "Bumping
  riscv-gnu-toolchain"), the one the zynq-parrot submodule pins at
  `import/bsg_manycore`.
- Copied, with their paths: `LICENSE` (Solderpad Hardware License 0.51),
  `software/spmd/common/crt.S`, and from `software/bsg_manycore_lib/`:
  `bsg_manycore.h`, `bsg_manycore_arch.h`, `bsg_mutex.h`,
  `bsg_set_tile_x_y.c`, `bsg_set_tile_x_y.h`, `bsg_tile_config_vars.c`,
  `bsg_tile_config_vars.h`. These are the bsg_manycore files clang's
  dependency output lists for every koiblcc tile compile (koibl.c's three
  parts, a program's dev.c, the library, crt.S); `bsg_printf.c` isn't
  linked, since nothing in koibl calls it.
- The first commit of this folder is the verbatim copy. Changes since: none.
- Not copied: the linker-script generator
  (`software/py/bsg_manycore_link_gen.py`). koiblcc's script,
  `koibl/driver/koibl-tile.ld`, is its output for the board's parameters
  with the mailbox's place added; its header gives the command.
