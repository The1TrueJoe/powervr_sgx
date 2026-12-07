# ES 3.0: float render targets (EXT_color_buffer_float)

**2026-12-07, a CE5300 board, `SGX_DEBUG=glsl130,ubo,vtf,tex3d,xfb,bigvary`, on dev 44f883b4.**

## The failures

st exposes `EXT_color_buffer_float` only when R16F, RG16F, RGBA16F, R32F, RG32F and
RGBA32F are all render targets. None were, so 572 cases of `fragment_out` and `fbo` were
skipped and 13 `fbo.completeness` cases failed. Every `*.float` output of `fragment_out`,
most `blit.conversion` skips and the float `fbo.color`, `render` and `blit` cases were
among them.

## What changed

- **The formats.** R32F is a word, like R32UI. R16F is stored the same way: `sgx_tex_f32_conv`
  already widens it to an F32 word on upload and narrows it back on readback. RG16F, RG32F,
  RGBA16F and RGBA32F are F32 planes, a pass a plane, like R11G11B10F. All behind
  `glsl130`, as R11G11B10F is.
- **Blending.** The epilogue blends bytes, so these targets were drawn unblended. The
  16F ones and R11G11B10F are now blended in the program, like sRGB: each plane's channel
  with the tile's F32 word, unclamped (`blend_plane`). The blend colour is unclamped too.
  The 32F ones don't claim `PIPE_BIND_BLENDABLE`, so `EXT_float_blend` stays off. Before
  this, `fbo.color.blend.*16f*`, `r11f_g11f_b10f_src_over` and the 30
  `render.shared_colorbuffer` cases on these formats failed.
- **A later plane's stencil.** A later plane (or MRT) pass dropped the stencil test,
  since the first pass may have changed what it reads. A test that writes nothing is the
  same test again, so it now stays. `fbo.render.resize.tex2d_rgba16f_stencil_*` drew every
  later plane outside the stencil.
- **R11G11B10F's sign.** A draw into R11G11B10F stores a negative channel as 0. Its planes
  are F32, and the GPU blit samples them as they are, so `blit.conversion.r11f_g11f_b10f_to_rg16f`
  read negative values the format can't hold.

## Numbers

`fragment_out` + `fbo`, ES 3.0 flags:

| build | fail | pass | skip |
|---|---:|---:|---:|
| dev 44f883b4 | 535 | 1,460 | 1,020 |
| this branch | 554 | 2,004 | 457 |

13 fail → pass and 531 skip → pass (175 `blit.conversion`, 168 `fragment_out.*.float`,
46 `shared_colorbuffer*`, 29 `blit.default_framebuffer`, 27 `render.resize`, …). No pass → fail.
32 skip → fail:
- 14 `blit.default_framebuffer.*_out_of_bounds_*`: the scaled clipped blit, fixed by
  `es3/blit-scissor`.
- 10 `fragment_out.random`: they mix float and flat integer outputs, so they need
  `es3/flat-provoking` and `es3/int16-rt`.
- 8 left with every branch:
  - 6 `fbo.msaa.{2,4}_samples` of R16F, RG16F and R11G11B10F: dEQP takes 4 samples
    of these as required once the extension is on, and the 4x resolve is the PBE's,
    for its byte formats.
  - `fbo.color.tex2darray` and `tex3d` of R11G11B10F: a planar format isn't an array
    or volume layer yet (already failing for RG32/RGBA32).

With all five branches of this batch: 52 fail, 2,868 pass, 95 skip.
