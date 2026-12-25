# The SGX544 clear program ends on its output instruction

**2026-12-17, SGX544 (A31 tablet, SGX544MP2) Mesa winsys and USSE2 compiler; the
missing-pixel glitch in dEQP-GLES2.**

## What was seen

About 160 dEQP-GLES2 shader cases failed now and then with a few pixels of the
clear colour inside a drawn quad, and passed on a rerun. The cases draw two
triangles over a 128 x 128 viewport at `(vx, vy)` on a 256 x 256 pbuffer, cleared
to `#204080`. In the logged images the lost pixels were a short run on the
viewport's top row, and the failures came mostly at odd `vy`.

## How it was found

The analysis on the PC started from the geometry. Our pbuffer is y-flipped, so the
viewport's GL top row is memory row `128 - vy`. With `vy` odd, the 2-row pixel
block on that edge is only half inside the quad: a *partially covered* block. With
the vertices at ±1.01 instead of ±1.0 the block is fully covered, which fitted a
hand observation that ±1.01 never failed. dEQP's failures fell on `vy mod 16` = 15,
13 and 11, so the first guess was a race between the PBE's 16-row strips and the
late pixel task of a partial block. Seven other causes were ranked behind it: the
pixel primary's DOUTU select 3 (ours 1, 0 in the stock driver's copy, a **capture**
in sgx544-a31.md), the clear being our 3D background object
where the stock driver clears with a TA stream object, the pixel-event and
end-of-tile programs, the missing region clip group, viewport rounding, region
flags, and the two-core split.

The probe is `sgx_tri544 glitch` (`mesa/tests/sgx_tri544.c`). It takes `pbuf` or
`fbo`, `vp=WxH`, `vpx`, `vpy` or a `vpy` sweep, `target`, `quad=S`, `tri=one|two`,
`twopass` (clear in a render of its own, so the draw frame loads), `nodraw`,
`scissor`, `vary` and `runs`. It prints, for each `vpy`, how many pixels went
missing, on which edge, and their memory-row residues mod 16.

## Results on the tablet (hardware)

- `vpx=0` was almost clean, 0 of 1600 frames. `vpx=37` failed 551 of 1600 at every
  odd `vpy`. **The 16-row band bias did not reproduce.**
- The lost pixels are an aligned block **8 wide and 4 tall** at a quad edge: on the
  top edge, 8 top-row pixels with x a multiple of 8; on a side edge, one column of 4
  rows. They keep the clear colour.
- Failures per 100 by `vpx`: 0 → 0, 1 → 1, 4 → 2, 32 → 65, 37 → 90, 64 → 84,
  100 → 79, 127 → 54, 128 → 7.
- `quad=1.0` and `1.001` failed 90 and 86 of 100. `1.01` and `1.5` failed 0: the
  block must be partially covered.
- `twopass` failed 0 of 100 on a pbuffer and on an FBO. A clear and a draw in one
  frame failed 90 of 100.
- `SGX544_DOUTU_SEL3_STOCK=1` (select 3 = 0 on the pixel DOUTUs) changed nothing.
- One core failed 100 of 100 at `vpx=37 vpy=5`, on the top edge only. Two cores
  added the side-edge losses.

## The A/B

Two switches took the glitch to 0 of 100. They did so on two cores and on one,
over a `vpy=0..31` sweep and on an FBO, with exact colours and no faults:

- `SGX544_CLEAR_END=1`: the clear pixel program ends on its output instruction,
  not on a separate `nop [end]`;
- `SGX544_DRAW_ISPA=03d00200`: the draw gets pass type 1 (translucent).

On the 164 cases that had gone from pass to fail, each switch took the passes from
77 to 152. The other candidates were no help or made it worse. `SGX544_BG_ITER=1`
lost far more (9181 pixels in 100 runs). `SGX544_BG_B17=1` moved the losses to the
side edges. `SGX544_TA_CLIP=1` faulted the GPU 150 times. A clear in the stream, a
`nop` background, a copy of the stock driver's state block and a depth background
did not fix it.

## Cause

The clear is the 3D background object's pixel task. It runs for every tile before
the tile's stream objects and writes the clear colour to o0 for every pixel. The
draw then writes the pixels it covers. On this core the background and the draw are
resolved in 8 x 4 blocks. A block that the draw covers fully always ends with the
draw's colour. A block it covers only partly must merge the background's output for
the uncovered pixels with the draw's output for the covered ones.

Our clear program was the one-phase opener, `limm o0, #argb`, the opener again, and
`nop [end]`. The output write did not carry the end flag (h18), so the task ended
one instruction later, on the `nop`. With that form a partly covered block's
background output is not merged with the draw, and the draw's covered pixels in that
block keep the clear colour. Ending the task on the output instruction itself,
`limm r0, #argb [skipinv]` then `or o0, r0, #0 [skipinv end_guess]`, commits the output
with the task's end. Then the partial block merges: 0 of 100 on the tablet
(**hardware**, 2026-12-17). What happens inside the ISP's hidden-surface removal is
**probable**, not observed.

Pass type 1 works for a related reason. A translucent pass starts o0 at the tile's
colour and the program's blend combines its own colour with it, so the draw's
partial blocks avoid the opaque merge. Pass type 0 is cheaper, so the clear's ending
is the fix.

This is also the stock compiler's form (**oracle**: it packs the colour into pa and
ends the program on the move to o0). The stock driver's clear object also ends on its
output instruction (**capture**, sgx544-a31.md round 34).

## What changed

- `sgx544_clear_program` ends on `or o0, r0, #0 [skipinv end_guess]`: 3 instructions and
  16 tail `nop`s. The losing probe switches and the DOUTU select switch
  are gone. `SGX544_DRAW_ISPA` stays, as a debug override.
- `sgx544_load_program` (the background load) ended with `or o0, pa0, #0
  [skipinv]; nop [end]` and now ends on the `or`.
- The USSE2 fragment epilogue (`sgx2_compile.c`) used to pack the colour straight to
  o0 and then issue `nop [end]`. It now packs into pa0 and ends on `or o0, pa0, #0
  [skipinv end_guess]`. A program with no colour output keeps `nop [end]`.

Checked and left alone: the blend epilogue's final `sop2` already ends the program.
The SGX545 and SGX530 pixel epilogues and the copy shaders in `tools/tex/sgxtex.c`
already end on their output instruction. No other pixel program in the driver or the
tools ends with a separate `nop [end]` after its output. The remaining `nop [end]`s
are in tasks with no output and in secondary or vertex programs.

The facts are in sgx544-a31.md, "The missing-pixel glitch: the clear program's
ending".
