# SGX530: compiled fragment programs that sample textures

**2026-12-07, the OMAP3630 test board, RAM only. Released clean.** It follows
[2026-12-07-1200](2026-12-07-1200-sgx530-frames-without-a-clear.md).

The biggest refusal left in the breadth map was "fragment shader: not run on this core yet
(texture samples)": all 110 `texture.format` and `texture.size` cases, and 29 in the shader
list. A compiled program now runs on this core with non-dependent samples: `texture2D` of
a varying, unprojected. The PDS issues each sample, and its raw texel lands in the program's
pa register, as on the SGX545.

## The sample DOUTI (C)

The textured draws' sample word, `0x0c00f900` (2026-12-04-1900), splits as:
- **b0-3:** the sample's coordinate set (the TSP's), 15 for none. It mirrors b12-15, the
  USE issue, which is 15 in a sample.
- **b8:** set.
- **b11:** the last sample. With two samples that both had it, the second texel came back 0.
  Set on the last one only, two samples of two textures are right. It's the sample half's
  counterpart of b25, the last iteration.

A sample of one of the compiler's sets (four components) samples the TSP's set 2k, its x
and y.

The DOUTT after each sampling DOUTI takes the texture's three words, the SGX535 form (no T3):
- **T0 and T1** are the DS0 pair of a row of their own, past the DOUTIs' rows.
- **T2** is the same row's DS1 low word.

DOUTU waits on the texture (b20) when a DOUTI samples, and on the iterator (b19) when one
iterates.

T0 now takes the sampler's state: the wrap of S and T (b6-8, b3-5: 0 repeat, 1 mirrored,
2 clamped), minification at b10 and magnification at b12. Before, it always clamped with
one filter. The fixed textured draws take it too.

`tex530` (new; 32x32 pbuffer, NEAREST 4x4 textures with every texel different, every pixel
against the CPU's):

| test | pixels off |
|---|---|
| `texture2D(t0, c)` | 0 |
| its texel times a second varying | 0 |
| a sample of the second set (VAR1) | 0 |
| two textures, 0.5 each | 0 (1024 with b11 on both) |
| `rg` of one, `ba` of the other | 0 |
| unit 1 alone | 0 |
| REPEAT, MIRRORED_REPEAT, CLAMP_TO_EDGE at 2.5x | 0 |
| blended (ONE, ONE) | 0 |

`ff530` stayed at 0 in both modes.

## A8, L8 and LA88 are refused

These sample as colors on this core, not as luminance or alpha. They also read past the
texture: the next cases had GPU resets. So the SGX545's T1 format numbers for them aren't
this core's. The other formats `texture.format` checks are right in 2D: RGB565, RGB888,
RGBA4444, RGBA5551, RGBA8888 and ETC1. A draw that samples A8, L8 or LA88 is refused with
a warning until their numbers are found.

## dEQP-GLES2 (C)

The same runner as 2026-12-05-0300:

| group | cases | Pass, before | Pass |
|---|---|---|---|
| `texture.format` | 36 | 0 (all refused) | 12 |
| `texture.size` | 74 | 0 (all refused) | 11 |

Every 2D case without mipmaps passes in the formats this core samples right (23 of 23).
What's left is refused:
- cube maps (60);
- mipmapped 2D textures (16);
- A8, L8 and LA88 (11).

These fail rather than skip in the table: the warning prints once a context.

Nothing else moved:
- `fragment_ops` stayed at 1,920 Pass and one after the rare reset (the same blend case as
  2026-12-07-1200);
- `depth_stencil_clear` stayed at 11 and `rasterization` at 36 Pass;
- the 2,021-case `shaders` list stayed at 1,858 Pass. Its 29 sampling programs are refused
  as dependent samples now: a coordinate the program computes, which takes an `smp` in the
  program.

`color_clear.scissored_rgba` failed once, with no warning or reset, in one run of five. It
passed in the other four runs of the group, and it doesn't sample a texture.
