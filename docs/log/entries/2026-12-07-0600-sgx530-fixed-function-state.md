# SGX530: blending, the colour mask and the depth test; a pixel-code leak behind the page faults

**2026-12-07, the OMAP3630 test board, RAM only. Released clean.** It follows
[2026-12-07-0400](2026-12-07-0400-sgx530-compiled-fragment-programs.md).

## The breadth map with compiled programs (C)

The 2026-12-05-0300 groups again, on dev with #222 and #223 (the same runner; `shaders` sampled
1 in 5 over all of it, 2,021 cases):

| group | cases | Pass | Pass, with a reset | Fail | Fail, with a reset | Skip |
|---|---|---|---|---|---|---|
| color_clear | 19 | 8 | | 9 | | 2 |
| depth_stencil_clear | 11 | | | 10 | | 1 |
| rasterization | 52 | 36 | | 15 | | 1 |
| texture.format, texture.size | 110 | | | | | 110 |
| fragment_ops | 1,923 | 1 | | 1,438 | 481 | 3 |
| shaders, the first 836 of the sample | 836 | 449 | 61 | 5 | 295 | 26 |

The `shaders` run was stopped at 836: the reset streaks had slowed it to 10 cases a minute.
Skips by warning: 109 texture samples (all of `texture.*`), 15 over 16 registers a pixel, 13
over 64 colours in a frame, 2 more varyings than five sets, 2 points and lines.

Two things stood out:
- **`fragment_ops` drew without its state:** 1 Pass in 1,923. Blending, depth, stencil, the
  colour mask and scissor were all ignored.
- **GPU resets came in streaks** of a few hundred cases (481 in `fragment_ops`, about 300 in the
  first 836 `shaders` cases). Each was a page fault at one address, repeated frame after frame:
  `0x0fc12000`, `0x0fc14000`, ... and `0x0f407000`.

## The page faults: pixel code past the code windows (C)

The kernel gives the SGX530's pixel code ten code base registers, 32 KiB windows each (bases
10-13 are the vertex heap's). So only the pixel heap's first 320 KiB is reachable. A DOUTU for
code past it names a vertex window, or wraps past 16 back to window 0:
- `0x0fc12000` = window 12 (the vertex heap's third), +0x2000: pixel code at 0x62000;
- `0x0f407000` = the window index wrapping to 0: pixel code at 0x87000.

The code got there by leaking. Each frame uploaded a one-instruction `limm` program per flat
colour and never freed it, so over a long run the code crept up the heap. A streak ended when
the process restarted.

The fixes:
- **The frame's colour programs are freed** once its render is done.
- **On a core with small windows (the SGX530's), a code chunk is a page**, or a power of two
  up to a window. Aligned to its size, no program straddles two windows.
- **A chunk past the pixel heap's code base registers is refused.** The count is the vertex
  heap's first index less the pixel heap's.

The SGX545's chunks are unchanged.

## Blending, the colour mask and depth (C)

The SGX530's objects take ISP words A and B per triangle now, from the same state the other
cores' draws use (`sgx_draw_build_state`):
- the depth compare (b22-24) and write disable (b20);
- pass type 1 when blending;
- b21 and ISPB b4-7 for the colour mask.

Blending and a partial mask are the program's epilogue, as on the SGX545 (STATE.md "Blending
and the color mask are shader code"): the `sop2` blend, then the `sopwm` mask, in place of the
`mov o0`. `sgxws_fs_epilogue` is now shared by both cores' uploads. So such a draw takes the
compiled program, and a fragment shader is compiled on this core even when a fixed program
draws it. Its blended variants come from `sgx_fs_program`, as on the SGX545.

The clear object writes its depth now (ISPA `01c00200`). A depth- or stencil-only clear no
longer replaces an earlier colour clear's colour.

`ff530`: a 32x32 pbuffer, every pixel checked (more than 2/255 off counts), each test twice in a
process, with a uniform colour (a fixed program) and a compiled one:

| test | pixels off |
|---|---|
| no state | 0 |
| ONE, ONE | 0 |
| SRC_ALPHA, ONE_MINUS_SRC_ALPHA | 0 |
| REVERSE_SUBTRACT | 0 |
| colour mask (1, 0, 1, 0) | 0 |
| colour mask 0 | 0 |
| depth LESS against a 0.5 clear | 0 |
| depth write, then LESS | 0 |
| depth mask off, then LESS | 0 |
| depth GREATER | 0 |

There were no GPU resets in those 40 frames.

### Not yet: stencil, constant-colour blends

- **Stencil:** with ISPA b8 and ISPC after ISPB (the SGX545's layout), the objects with ISPC
  stalled the 3D. Most frames were redrawn after a reset, and some came out empty. Single-sided
  replace worked on compiled objects but not on the fixed colour ones, or on the clear. Its
  draws go without it, with a warning.
- **Constant-colour blends** need the colour in sa2 and two temporaries. They're refused with
  a warning.

## The map now (C)

The same groups with this build (`shaders` ran to the end of the sample this time):

| group | cases | Pass, before | Pass | Fail | Skip |
|---|---|---|---|---|---|
| color_clear | 19 | 8 | 9 | 8 | 2 |
| depth_stencil_clear | 11 | | 3 | 7 | 1 |
| rasterization | 52 | 36 | 36 | 15 | 1 |
| texture.format, texture.size | 110 | | | | 110 |
| fragment_ops | 1,923 | 1 | 567 | 1,352 | 4 |
| shaders, the sample | 2,021 | 449, and 61 with a reset, in the first 836 | 1,858 | 15 | 138 (and 10 not supported) |

**None of the 4,136 cases had a GPU reset.** The `shaders` sample took about 18 minutes.

What's left in each:
- **`fragment_ops.blend` (548 of 1,060):** 500 of the 512 failures are the constant-colour
  factors, refused. The other 12 are `reverse_subtract` with `SRC_ALPHA_SATURATE`, and the two
  mixed `subtract` / `reverse_subtract` equations.
- **`fragment_ops.depth_stencil`, `.stencil` (0 of 638), `.random` and `.interaction`:**
  stencil, and the constant colours.
- **`fragment_ops.scissor` (11 of 17)** and the scissored clears: scissor isn't applied.
- **The masked clears** (`color_clear.masked_*`): a clear with a partial colour mask.
- **`shaders` skips:** 51 over 16 registers a pixel, 36 over 64 colours in a frame, 29 texture
  samples, 20 `sin` / `cos` / `tan` (FSIN has no SGX530 form yet), 2 more than five varying sets.
- **`shaders` failures (15):** 6 trigonometry, 5 `discard.*_never` (discard is refused), one
  each in constants, scoping, loops and `abs`.

The skips undercount: each warning is once a context, and dEQP runs a group in one context.
So a refused draw after the first shows as a Fail.

## Next

- **Stencil.** ISPC on this core needs more than the SGX545's per-object word; the stock
  captures' render setup is where to look next.
  That's 638 `fragment_ops` cases, and most of `.random` and `.interaction`.
- **Constant-colour blends:** the colour into sa2, and the epilogue's two temporaries inside
  the pixel size. 500 `blend` cases.
- **Scissor**, and a masked or scissored clear.
- **Texture samples in a compiled program:** all of `texture.*`, and 29 `shaders` skips.
- **FSIN:** lower `sin` / `cos` to the forms the SGX530 has.
- **Over 16 registers a pixel:** 51 `shaders` skips.
