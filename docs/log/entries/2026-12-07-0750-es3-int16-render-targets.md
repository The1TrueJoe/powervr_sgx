# ES 3.0: 16-bit integer and RGB10_A2UI textures and render targets

**2026-12-07, a CE5300 board, `SGX_DEBUG=glsl130,ubo,vtf,tex3d,xfb,bigvary`, on dev 44f883b4.**

## The failures

The driver had no format for R16, RG16 and RGBA16 UI/I or RGB10_A2UI, and st has no
fallback for them. In `fragment_out` and `fbo` that was 77 fails (incomplete or
unsupported framebuffers: `fbo.color`, `repeated_clear`, `invalidate`, `recreate`,
`resize`, `completeness`) and 305 skips (168 of them `fragment_out`).

## What changed

They are stored as R32, RG32 and RGBA32 are: a 32-bit word a channel, in one word or in
planes (`sgx_tex_raw32` 1, 2, 4, 4). Upload widens each texel and readback narrows it
again, through `util_format`'s integer unpack and pack (`sgx_tex_int_conv`, alongside
`sgx_tex_f32_conv`). They sample through format 0x12, which returns the word as stored,
and render as the 32-bit ones do: R16 one word, the others a pass a plane. Behind
`glsl130`, one sample.

**8-bit integer targets clamp.** The packed word took each channel's low byte, so piglit
`render-integer`'s 1000 came back as 233 (RGBA8UI) and -23 (RGBA8I) where GL's conversion
gives 255 and 127. The channels are now clamped to the byte's range first, signed by the
output's type (`clamp_bytes`). The 16-bit ones already clamped when narrowed on readback.
Only integer-typed outputs are clamped: st's clear shader writes an integer clear's words
through a float output, and clamping those as unsigned broke `fbo.color.clear.{r,rg,rgba}8i`.
Found by es3-xfb's piglit GL 3.0 run (class C, "render-target formats").

## Numbers

`fragment_out` + `fbo`, ES 3.0 flags:

| build | fail | pass | skip |
|---|---:|---:|---:|
| dev 44f883b4 | 535 | 1,460 | 1,020 |
| this branch | 787 | 1,560 | 668 |
| with all five branches of this batch | 52 | 2,868 | 95 |

On its own: 65 fail → pass, 35 skip → pass, and 317 skip → fail, none pass → fail. The
317 are the new formats meeting two other groups:
- 168 `fragment_out` integer outputs and 47 `random`: flat varyings, fixed by
  `es3/flat-provoking`;
- 102 `blit.conversion` between integer formats: fixed by `es3/int-blit`.

With those two merged, all 417 cases that change here pass. Still failing, as on dev:
2D array and volume layers of these formats (`fbo.color.tex2darray`, `tex3d`), since a
planar format isn't a layer yet. Merge this after `es3/flat-provoking` and `es3/int-blit`.

piglit (every switch, `glsl130,ubo,vtf,tex3d,xfb,bigvary,tbo,cbf`, another CE5300
board): `render-integer`'s 16- and 32-bit subtests pass on dev and here; the 8-bit ones
with the clamp: see the PR. Those numbers came after the dEQP ones above, which predate the
clamp (it changes only values outside a byte's range).
