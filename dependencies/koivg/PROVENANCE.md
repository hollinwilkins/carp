# Our copy of koivg

*From user:* carp ports koivg's stages from its CPU backend, so this project keeps its own copy of koivg
(docs/planning/milestone3.md).

- Source: `github.com/hollinwilkins/hw`, commit `d177f61bc69d793c03daa1affccdd2b3ada82521`
  (2026-12-27, "Koi from koicc 4290680"), as vendored in koicc at `dependencies/hw`.
- Copied: `koivg.h` and the headers it includes (`koi.h`, `koi_algo.h`, `hw_mems.h`, `hw_ds.h`,
  `hw_simd.h`, `hw_rectpack.h`, `windz.h`, `scripz.h`, `hw_otf.h`), `dependencies/kb/kb_text_shape.h`,
  and hw's `README.md`. The first commit of this folder is the verbatim copy.
- Changes since, each in its own commit:
  1. The hybrid backend (`kvg_backend_hybrid`: CPU front end, GLES 3.0 fine) is removed (*from user*).
- `kvg_dev.h` is ours: the subset of `koivg.h` the carp stages run on the tiles, each piece citing
  its source lines in this copy's `koivg.h`.
