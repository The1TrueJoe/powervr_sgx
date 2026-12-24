# SGX530: scissor with the ISP's visible bit, for color-only draws

**2026-12-14, the OMAP3630 test board, RAM and SD only.** Refs #330.

## Why

After the tile window (#351), `fragment_ops.scissor.partial_lines` still
differed in 3 pixels. All 3 were in tiles that the scissor's edges cross, on
lines whose slope isn't 1. There the driver drew a fan cut to the scissor. The
core snaps each cut vertex to the 1/16-pixel grid, which moves it off the edge
it was cut from, so pixel centers on that edge could flip [observation].

## Change

- `sgx_frame530.c`, `sgxws.h`: `sgxws_ht_visible()` sets or resets the ISP's
  visible bit over a pixel rectangle with two pass-type-3 triangles (ISPA
  `07f00300`, ISPC b25 set or clear), binned to the current tile window.
- `sgx_draw530.c` `ht_scissor`: around a scissored draw, the bit is reset over
  the scissor's tiles and set over the scissor. The draw's triangles go to
  those tiles whole, and afterward the bit is set again over those tiles.
- Only for draws that can't write depth or stencil (`ht_writes_zs`: no depth
  write, the stencil test off on both faces). The bit keeps a hidden pixel's
  color but not its depth and stencil (below), so every other scissored draw
  is still cut to the scissor, as in #351.
- A scissor that covers the whole framebuffer counts as no scissor.

This is for host-tiled cores only, so SGX545 output is unchanged.

## The first try, and what it showed

The first version used the bit for every scissored draw. One isolated draw
was clean (6 of 6 pixels inside the scissor, 0 wrong, no fault). Its gate
against dev (651423b7, same boot) gave:

- scissor 17: 15→17;
- lines and points 780: 761→761;
- the 4153 list: 4017→4016, with 3 pass→fail:
  `fragment_ops.random.61`, `.82` and `interaction.basic_shader.41`.

Run alone, the 3 failed every time on the change and passed on dev. Every
wrong pixel was just outside the scissor, inside an edge tile, under the
scissored draw's quad: x 4–5 for a scissor from x 6, x 22 for one from x 23,
and x 112–120 for one from x 121. Each scissored draw had stencil ops, and
some had depth writes. The later draws that tested stencil or depth were wrong
exactly there. So the reset bit kept those pixels' color but not their
stencil and depth [hardware]. STATE.md records this under "Scissor and
partial viewports".

The 4153 run also had one GPU reset, a transfer job's page fault
(BIF_FAULT `0x0f204000`) in `fbo.render.color_clear.tex2d_rgb_depth_component16`,
after the 3 failures. An earlier build without the bit had the same fault in
another `fbo.render` case, so it isn't this change.

## Results

The 3 cases alone, on the same boot: they pass on dev and on this change.

Gated against dev (651423b7, before #351) on the same boot, with the same
kernel module and firmware image. The change's build has #351 too:

| List | dev | change | pass→fail | fail→pass |
|---|---|---|---|---|
| scissor cases (17) | 15 | 17 | 0 | 2 |
| lines and points (780) | 761 | 761 | 0 | 0 |
| gate list (4153) | 4017 | 4019 | 0 | 2 |
| shaders (6114) | 6040 | 6040 | 0 | 0 |

The 2 fail→pass on both lists are `scissor.partial_line` (#351's) and
`scissor.partial_lines` (this change's). There were no kernel errors, no GPU
resets and no devcoredumps.

## Left

A scissored draw that may write depth or stencil is still cut, so it can keep
#351's few-pixel error along the scissor's edges. Whether the stock words
(ISPA `07e00100`, no ISPB, depth write on) keep hidden pixels' depth and
stencil too is untried. That needs one isolated scissored stencil draw first.
