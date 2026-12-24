# ES 3.0: RGB10_A2 as a render target

**2026-12-08, a CE5300 board, on dev d7d883ff.**

## The gap

ES 3.0 needs R10G10B10A2_UNORM sampled (`EXT_texture_type_2_10_10_10_REV`), but it
wasn't a render target. With ES 3.0 on by default (#64), st picks R10G10B10A2 for
GL_RGB10 and GL_RGB10_A2. An FBO with one is then unsupported. So piglit's GL 2.1
`fbo-alphatest-formats` and `fbo-blending-formats` RGB10 subtests went pass → skip, and
dEQP-GLES3's `rgb10_a2` fbo cases were NotSupported.

## What changed

- **The format.** RGB10_A2 renders as F32 planes, a pass a plane, as RGBA16F does.
  The planes come back packed on readback (`sgx_tex_f32_conv`, `util_format_pack_rgba`).
  It is under `glsl130`, which #64 turns on by default.
- **Clamping and steps.** It's unorm, so the program clamps the output to [0, 1]
  before and after blending, and rounds it to the 10-bit (RGB) and 2-bit (alpha) step
  (`rt_unorm10`). A later blend then reads what readback would. A clear is rounded the
  same way, and the blend color is clamped.
- **Blending.** It's blended in the program (`blend_plane`), the plane's channel with the
  tile's word, so it claims BLENDABLE. A factor that reads another plane's channel reads
  1 there. DST_ALPHA on an R, G or B plane is wrong, as it already is for RGBA16F and
  LA16F (#254).
- **textureOffset under the shader's wrap.** A renderable RGB10_A2 texture is strided F32,
  which the program wraps for REPEAT and MIRRORED_REPEAT (`lower_word32_wrap`). The TPU
  then added a textureOffset to the wrapped, clamped coordinate. `texwrap formats offset`
  failed for every such format and would have failed for RGB10 too. The offset now goes
  into the coordinate first, in base-level texels.

## Results

piglit (`glsl130,ubo,vtf,tex3d,xfb,bigvary,tbo,cbf`), `--jobs 3`, clean builds:

| | dev | this |
|---|---|---|
| GL 2.1 list, pass / fail | 682 / 1,592 | 737 / 1,538 |
| fbo alphatest + blending formats, pass / fail / skip | 86 / 6 / 92 | 88 / 8 / 88 |

- GL 2.1: 54 fail → pass, no pass → fail. That covers every `texwrap ... offset` case for
  R16F, R32F, RG16F, RG32F, the R/RG 16- and 32-bit integers, the depth formats,
  DEPTH24_STENCIL8, and RGB10/RGB10_A2 NPOT.
- `fbo-alphatest-formats` RGB10 and RGB10_A2 and `fbo-blending-formats` RGB10:
  skip → pass.
- `fbo-blending-formats` RGB10_A2: skip → fail, on DST_ALPHA (#254). Its parent test goes
  pass → fail. Expected `0.867 0.367 0.633 0.444`, observed `0.800 0.300 0.500 0.333`.
- Default flags (no `glsl130`): no change.

dEQP-GLES3 mustpass `texture.format`, `fbo` and `fragment_out` (3,561 cases,
`glsl130,ubo,vtf,tex3d,xfb,bigvary`, run before the offset commit): 19 NotSupported → Pass,
1 Fail → Pass (`fbo.completeness.renderable.texture.color0.rgb10_a2`), no pass → fail.

`sgx_gl1bench -c 0`, three runs each: 34.3 ms a frame on both. No GPU resets.
