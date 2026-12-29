# Our copy of minicoro

*From user:* koibl's host-side coroutines use minicoro.h, so blocking stages
run on any platform the CPU runtime builds on (x86-64, aarch64, macOS, ...)
and on BlackParrot (RV64).

- Source: `github.com/edubart/minicoro`, commit
  `02dad0f8b7cbb12fe6e216ae7a76db15ca55cd7b` (2024-12-07, "chore: update
  funding"; `git describe`: `v0.1.3-3-g02dad0f`).
- Copied: `minicoro.h`, `LICENSE` (Unlicense or MIT No Attribution, either),
  `README.md`. The first commit of this folder is the verbatim copy;
  `minicoro.h` sha256 `c4205e8db0a95456dfde9f73f071609c6d2cad2ebfd1d74ed0a9254f121caa2f`.
- Changes since: none. koibl configures it with macros where it includes it
  (koibl/koibl.h, "Host: coroutines for blocking stages").
- The tiles' coroutines (RV32, stacks in DRAM, koibl.h's worker) are koibl's
  own and don't use it.
