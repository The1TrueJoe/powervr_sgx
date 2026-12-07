# SGX530: frames without a clear, clears after draws, and the scissor

**2026-12-07, the OMAP3630 test board, RAM only. Released clean.** It follows
[2026-12-07-1000](2026-12-07-1000-sgx530-constant-color-blend.md).

The `fragment_ops` cases still failing after 2026-12-07-1000 (`random`, `interaction`,
`scissor`) and the masked and scissored clears had three causes:

- **A frame without a color clear was dropped.** Mesa's state tracker makes a masked or
  scissored clear a quad: the sgx screen sets neither `clear_masked` nor `clear_scissored`. So
  does dEQP's `random` group, which clears depth and stencil and then draws the color. A
  depth- or stencil-only clear also counted as the frame's clear, in black. Now only a color
  clear sets the clear color. A frame without one starts from the target's pixels: its clear
  object samples the target as a texture (linear rows, the pitch a multiple of 8 texels).
  Each tile reads its own pixels before the PBE stores them.
- **A clear after draws went first.** The clear object is first in every tile's stream, so it
  went under the draws before it. It's now two triangles over the target, in draw order,
  with the clear object's ISP words (depth always, stencil replace). The frame can't end there
  instead: frames on this core don't store their depth and stencil. Ending it lost the stencil
  that earlier masked-clear quads wrote (`depth_stencil_clear.depth_stencil_masked`, one
  green step off over the whole image). A partial color mask would still end the frame, but
  the state tracker never hands the driver one.
- **The scissor wasn't applied.** Each triangle is now clipped to it on the CPU, in window
  space, before it's binned. The core interpolates in window space too, so the pieces cover
  the pixels the whole triangle would. The SGX545's pass type 3 objects aren't tried here.

`ff530` (32x32 pbuffer, fixed and compiled programs) has two new tests: draws over a
read-back frame without a clear, and a clear with color mask (1, 0, 1, 1). Both were 0
pixels off, and the other 17 tests stayed at 0. `random.0`, replayed call by call from its
log as a C program, matched too.

## dEQP-GLES2 (C)

The same runner as 2026-12-05-0300:

| group | cases | Pass, before | Pass |
|---|---|---|---|
| `fragment_ops` | 1,923 | 1,718 | 1,921 (one after a reset) |
| `color_clear` | 19 | 10 | 19 |
| `depth_stencil_clear` | 11 | 9 | 11 |

`random` passes all 100. `interaction` and `scissor` pass all but one case each, and both of
those are refused with a warning: `interaction.basic_shader.4` (a program with more than five
varying sets) and `scissor.partial_lines` (lines).

The reset was the rare stall, in `blend.rgb_func_alpha_func.src.constant_alpha_constant_color`.
Its frame was redrawn and the case passed.

Nothing else moved. `rasterization` stayed at 36 Pass, 15 Fail, 1 Skip, and the 2,021-case
`shaders` list at 1,858 Pass. One `rasterization.culling.both_triangle_fan` Fail, in a run
before the in-order clear, didn't come back in four more runs.
