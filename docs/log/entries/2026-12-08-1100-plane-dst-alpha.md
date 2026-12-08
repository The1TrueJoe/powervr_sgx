# Planar render targets: the destination alpha in RGB blends (#254)

**2026-12-08, a CE5300 board, on dev 6d7dc2d8.**

## The failure

A float or RGB10_A2 render target is stored as F32 planes and drawn a pass a plane. Each pass
blends its own channel in the program with that plane's tile word (`blend_plane`). The other
channels aren't in the tile, so an R, G or B pass read the destination alpha as 1. DST_ALPHA,
ONE_MINUS_DST_ALPHA and SRC_ALPHA_SATURATE therefore blended RGB wrong. piglit
`fbo-blending-formats` failed on RGBA16F, LUMINANCE_ALPHA16F and RGB10_A2. RGBA16F, for
example, gave red 0.80 where 0.85 was expected.

## What changed

- **Why the alpha plane can be read.** A draw's plane passes run in channel order, so alpha
  comes last, and each pass's target switch stores the plane before it. When an R, G or B
  pass begins, the alpha plane in memory holds the previous draw's alpha, which is the
  destination alpha that pass needs.
- **The read.** That pass reads the alpha plane at the pixel. It's a dependent fetch at
  (floor(xy) + 0.5) / size, through a sampler unit past the API's (`SGX_RT_ALPHA_UNIT`).
  The draw fills the unit's state from the colour buffer's level and layer, plus the plane
  offset. 1 / the target's size goes in driver constants (`SGX_K_RT_SIZE`, two slots free
  below the native-integer block).
- **The texel is one raw F32 word,** as a planar RGBA32 unit's is: the unit is in the
  compiler's `tex_r32x4` and out of `tex_bgra`. The first build missed this, and the fetch
  came back byte-unpacked.
- **Only blends that need it** compile the read. The variant field is `rt_dst_alpha`: 1 + the
  format's alpha plane, set when an R, G or B plane's RGB factors read the destination
  alpha.

## Results

piglit and dEQP, `--jobs 3`, clean builds, no GPU resets:

| list | dev pass / fail | this pass / fail |
|---|---|---|
| fbo alphatest + blending formats, every flag | 90 / 8 | 95 / 3 |
| same, default flags | 85 / 8 | 90 / 3 |
| GL 2.1, every flag | 741 / 1,534 | 741 / 1,534 |
| dEQP-GLES3 texture.format + fbo + fragment_out | 3,352 / 138 | 3,352 / 138 |

- At both flag sets, 5 fail → pass:
  - `arb_texture_float fbo-blending-formats` with its RGBA16F and LUMINANCE_ALPHA16F
    subtests
  - `ext_framebuffer_object fbo-blending-formats` with its RGB10_A2 subtest, #256's one
    known pass → fail
- No pass → fail.

`sgx_gl1bench -c 0`, three runs each: 34.7 ms a frame on dev and 34.9 ms here, inside the
runs' spread (34.5 to 35.0). The bench draws no planar target, so it compiles no read.
