# SGX_DEBUG=noborder

**2026-12-15, SGX545 and SGX530 Mesa driver; Doom 3 regression report in #72.**

## Why

A tester's Doom 3 (dhewm3, ARB2 renderer) went from about 30 FPS on the
2026-11-18 build to 13-20 FPS now, and its stats show the GPU is the limit.
Since then, `lower_border` (12-07) puts CLAMP_TO_BORDER's border color in the
fragment program. dhewm3 samples every light's projection and falloff images
with CLAMP_TO_BORDER, border 0, so each lit pixel of each interaction pass runs
it. No switch turned it off, so the tester couldn't measure it.

## What changed

`SGX_DEBUG=noborder` skips the border variant bits, so CLAMP_TO_BORDER clamps
to the edge in the texture unit, as 0.2.4 and earlier did. The default doesn't
change.

## Measured

`mesa/tests/sgx_borderbench` (new) draws a light pass shaped like Doom 3's ARB2
interaction at 640x480: an ARB fragment program reads a projected light image
(TXP) and a falloff image (TEX), both LINEAR, times a REPEAT diffuse map, eight
additive passes a frame. Run on a CE5300 board, milliseconds a frame:

| Mesa | CLAMP_TO_EDGE | CLAMP_TO_BORDER, border 0 | border (1, 1, 1, 0) |
|---|---|---|---|
| 0.2.2 | 42.8 | 42.8 | 42.9 |
| 0.2.4 | 51.5 | 51.5 | 51.5 |
| dev | 51.2 | 104.4 | 113.4 |

With the light images mipmapped (`-m`), dev takes 59.1 ms clamped to the edge
and 106.9 ms with the border. The border is exact: a pixel past the edge reads
0 (border) against the edge texel (edge).

In the dumped program, the border case adds 23 issue slots (53 against 30),
all F32:
- 1/q;
- three instructions for each axis's weight, and their product, for both images;
- a four-wide multiply of each texel by its weight.

The program is ALU-bound, so the frame time follows the slot count. The step
from 0.2.2 to 0.2.4 isn't the border; it's a separate log entry.

## Correction (later the same day)

dhewm3 doesn't use CLAMP_TO_BORDER for its light images. `TR_CLAMP_TO_ZERO`
and `TR_CLAMP_TO_ZERO_ALPHA` images are uploaded with CLAMP_TO_EDGE, after
`R_SetBorderTexels` writes the border color into their outer texels. Its one
CLAMP_TO_BORDER image, `_borderClamp`, isn't drawn with. So the border
emulation isn't what slowed Doom 3. The dependent samples of mipmapped
textures in its ARB programs are: the 0.2.2 to 0.2.4 step above, fixed in
#401. `noborder` and the bench still measure the border for applications
that do use it.
