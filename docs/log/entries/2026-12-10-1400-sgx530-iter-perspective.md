# SGX530: perspective-correct varyings (DOUTI b24)

**2026-12-10, the OMAP3630 test board, RAM and SD only.** It follows
[2026-12-08-0400](2026-12-08-0400-sgx530-rhw.md).

## Why

`rasterization.interpolation.projected` (triangles, strip, fan) failed on dev. Every pixel was
off by one to a few steps. At one failing pixel the four colors read (2, 252, 1), (2, 251, 2),
(2, 250, 3), (1, 249, 4). Interpolating the triangle's colors in screen space gives (1.9,
252.1, 0.9), (1.8, 251.1, 2.1), (1.7, 250.0, 3.3), (1.5, 249.0, 4.5). Interpolating them
perspective-correct gives 2.7 to 12.6 for blue. The same pixels came back from a compiled
program (`SGX_DEBUG=htcompile`).

`persp530` checked perspective on 2026-12-08 with a texture, sampled by the PDS at an
iterated coordinate. Two new modes draw the same quad (w 1 on the left, Q on the right)
without a texture:
- `M=3`: the coordinate as the color itself (a varying color, the core's color iterator);
- `M=4`: a vec2 varying the program reads (a plain iteration of a coordinate set).

| | Q 3 | Q 0.4 |
|---|---|---|
| `M=0` (texture, sampled) | 0 off | 0 off |
| `M=3` | 45 of 48 off | 45 off |
| `M=4` | 45 off | 45 off |

The off values are the affine ones. So the TSP divides by 1/w only for what it samples.

## The bit

`M=4` with each DOUTI bit that no field is known for flipped in turn (b16-21, b24, b26-31),
Q 3:

- b24 set: 0 off;
- b17, b21, b28, b29 change some pixels (42 to 48 off), and nothing else changes anything.

On the SGX545, DOUTI b24 is "plain iteration enabled" (PDS.md). Here it's perspective.

## Change

Host-tiled cores only (`sgx_program.c` `ht_finish_fs`, `sgx_frame530.c`):
- the compiler's plain iterations set b24 (`0x0d00000f`);
- the iterated-color objects' DOUTI is `0x0fc0a00f` (was `0x0ec0a00f`), both of them.

Samples are unchanged. The SGX545's programs don't change.

## Results

`persp530`, all three modes, Q 3 and 0.4: 0 off.

`rasterization.interpolation.projected`: `triangles`, `triangle_strip` and `triangle_fan`
pass (they failed on dev).

dEQP-GLES2 on one boot, the same module and image, dev 592abceb and the change:

| list | dev | the change | Crashes |
|---|---|---|---|
| gate list (texture, fbo, fragment_ops, vertex_arrays, draw, buffer; 4,153) | 3,940 | 3,944 | 0, 0 |
| `shaders` without `_vertex` (6,114) | 6,033 | 6,033 | 0, 0 |

The four that went from Fail to Pass are `texture.mipmap.cube.projected` (all four filters).
None went from Pass to anything else, and the smoke tests gave the same results. Dev's half
of the gate list hit one job page fault (reset); the change's halves hit none.

`interpolation.projected.lines` and its strip and loop are drawn once points and lines are
(the lines/points change); on dev nothing is drawn there.
