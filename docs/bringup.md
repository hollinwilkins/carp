# HammerBlade + BlackParrot bring-up: lab notebook

Newest results at the end of each section. Commands run from the repo root
unless noted. Times are wall-clock on this machine (16 threads, 30 GB RAM,
Ubuntu 26.04.1, kernel 7.0).

## Layout

| Path | What |
|---|---|
| `zynq-parrot/` | Upstream ZynqParrot, git submodule, **never edited in place** |
| `patches/<submodule-path>/` | Our patches against upstream (applied by script, see below) |
| `scripts/` | Our build / run scripts |
| `docs/` | This notebook and other notes |
| `tools/` (gitignored) | Project-local host tools prefix (`tools/host`) and their source tarballs |
| `logs/` (gitignored) | Raw build / run logs |

ZynqParrot's own build writes into `zynq-parrot/install`, `zynq-parrot/work`,
`zynq-parrot/riscv` and `zynq-parrot/bsg_cadenv`. All four are in upstream's
`.gitignore`, so the submodule stays clean apart from nested-submodule state.

## Phase 1: repository setup (2026-12-27)

### ZynqParrot submodule

```
git submodule add https://github.com/black-parrot-hdk/zynq-parrot.git zynq-parrot
```

Pinned at **`88e21981ff19b3d7fe408cda251c3ddade05ba88`** (master, 2026-06-16,
"Merge pull request #127 from Anushka401/add-bp-minimal-readme").

Nested submodules were checked out with upstream's own flow, which also
recurses into each submodule's submodules and applies upstream's own patch sets:

```
cd zynq-parrot && make checkout      # log: logs/checkout.log
```

<!-- VERSIONS TABLE filled in below -->
