# A vec4 varying's .xy is still a non-dependent sample

**2026-12-15, SGX545 Mesa driver; Doom 3 regression report in #72.**

## Why

On a CE5300 board, `mesa/tests/sgx_borderbench -c 3` (an ARB fragment program
reading three `fragment.texcoord[n]` samples, one of them mipmapped) takes
42.8 ms a frame with 0.2.2's Mesa and 51.2 ms with 0.2.4's and dev's. With the
light images mipmapped too (`-m`), it's 42.8 ms against 59.1 ms.

The dumped programs show the cause. 0.2.2 has all three samples
non-dependent. Since c1beb15e (11-21), a mipmapped unit that `pds_sample()`
calls dependent gets `lower_dep_lod`: gradients from `fdsx`/`fdsy` and a
dependent `txd`. `pds_sample()` wants the coordinate to be the varying load
itself. An ARB program's `TEX r, fragment.texcoord[n], texture[n], 2D` (and
GLSL's `texture2D(s, v.xy)` with a vec4 `v`) reads the vec4 and takes its
`.xy` with a mov (`nir_channels`). The compiler later shrinks that load to two
components and samples it non-dependently, but by then the variant has already
made it a `txd`.

## What changed

`pds_sample()` looks through a mov of the load's first components
(`prefix_mov`), as long as every use of the load is such a mov or a plain
sample's coordinate. Fixed-function programs aren't affected: their samples
carry a projector.
