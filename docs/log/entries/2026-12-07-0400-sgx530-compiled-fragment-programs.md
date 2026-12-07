# SGX530: the compiler's fragment programs run unchanged

**2026-12-07, the OMAP3630 test board, RAM only. Released clean.** It follows
[2026-12-07-0200](2026-12-07-0200-sgx530-isa-subset.md), and uses its compiler option (#222).

A host-tiled draw now compiles a fragment shader that no fixed program draws, with the
SGX530 option, and runs the compiler's code as it is. It adds an iteration per varying, the
constants by DMA, and a `mov o0, pa<colour>` at the end.

## Float iteration (C)

The 2026-12-01 "two floats delivers 0" was the pixel size. A one-word DOUTI with a
`or o0, pa<n>, pa<n>` program, at pixel (4, 12) of a 16x16 quad whose coordinate set 0 runs
0 to 1:

| DOUTI word | pa0 | pa1 | pa2 | pa3 |
|---|---|---|---|---|
| `0x0e40000f`: issue 0, 2 components | u (0.28125) | v (0.78125) | | |
| `0x0ec0000f`: issue 0, 4 components | u | v | 0 | 1 |
| `0x0e40d00f`: issue 13 | x (4.5) | y (3.5, rows from the top) | | |
| `0x0e40a00f`: issue 10 | the packed colour | | | |
| `0x0e400000`: b0-3 = 0 | GPU reset | | | |

- **b0-3** is the sample: 15 is none. With 0 and no texture state, the GPU resets.
- **b12-15** is the USE issue: k = coordinate set k (0-9), 10 = the packed colour, 13 = the
  pixel's position.
- **b22-23** is the components less 1; **b26-27** is 3, interpolated; **b25** marks the
  last DOUTI.
- **Chained DOUTIs fill pa in order**: two of 2 components put the first in pa0-1 and the
  second in pa2-3.

**The TSP's sets hold two components.** With five words a vertex (`[1.0, a, b, c, d]`,
vertex format 5), issue 0 gives (a, b) and issue 1 (c, d). A 4-component iteration of
set 0 gives (a, b, 0, 1). So one of the compiler's sets (four components) is two of the
TSP's, and two DOUTIs into consecutive pa registers.

## The pixel size covers pa and the temporaries (C)

| program | pa | temps | fails at | works from |
|---|---|---|---|---|
| prog 1 | 2 | 3 | 4 | 5 |
| prog 2 | 2 | 3 | 4 | 5 |
| prog 4 | 6 | 1 | | 6 (rounded up to 8) |

The core rounds the pixel size up to fours, so pa + temps is enough. Over 16 nothing renders
(2026-12-03); the driver refuses such a program.

## Constants: a secondary DOUTD, and the SA size in the control word (C)

The secondary program DMAs the program's SA image into sa9 and up, then runs the nop task.
Two things were needed:
- **A DOUTD moves at most 16 dwords.** A 24-word one loads nothing. The secondary uses one
  DOUTD per 16 words.
- **The object control word's b18-21 sizes the secondary attributes, in 32s.** Ours had 0
  (`0x20038000`); the stock triangles have 1 (`0x20078001`). With `gl_FragColor = sum of
  a[N]` (4N words from sa9):

  | b18-21 | loads up to | fails at | so |
  |---|---|---|---|
  | 0 | sa12 | sa16 | sa0-15 |
  | 1 | sa28 | sa32 | sa0-31 |
  | 2 | sa56 | sa72 | sa0-63 |
  | 3 | sa72 | sa104 | sa0-95 |
  | 4 | sa120 | | sa0-127 |
  | 15 | GPU reset | | |

  So the driver sets ceil((9 + words) / 32), at least 1. Bits 16-17 must stay set: any value without
  both resets the GPU.

## Repeats the SGX530 can't step are split (C)

The 2026-12-07-0200 subset made the encoder refuse a repeat that steps only some of its
operands. Every `unary_operator` fragment case hit one: `fmad` and `fsubflr` over a vector
with a scalar operand. Those repeats are now one instruction a lane, each stepping operand
offset by the lane (`sgx_ins_lanes`). The SGX545's code is unchanged; a compiler test
checks both.

## Results (C)

`prog530`: a 32x32 quad, v = (x, y) / 32, w a colour a corner. Every pixel is checked
against the C reference (more than 2/255 off counts):

| program | pa, temps, SA words | pixels off |
|---|---|---|
| `v.xyxy` | 3, 0, 0 | 0 |
| `vec4(v.x * v.y, sqrt(v.x), max(v.x, v.y), v.y)` | 2, 3, 0 | 0 |
| `vec4(min(v.x, v.y), v.x * v.x + v.y * v.y, v.x + v.y - v.x, v.x)` | 2, 3, 0 | 0 |
| `w` (compiled with `SGX_DEBUG=htcompile`) | 4, 0, 0 | 0 |
| `vec4(w.x * v.x, w.y + v.y * w.z, abs(w.w - v.x), w.x)` | 6, 1, 0 | 0 |
| `u * v.x + vec4(0.25) * v.y` | 2, 4, uniform + literal | 0 |
| `vec4(v.x * 2.0, 0.5, v.y * 0.5 + 0.25, 1.0)` | 2, 2, literals | 0 |
| `vec4(1.0 / (1.0 + 3.0 * v.x), u.y - v.y * u.z * 2.0, v.x > v.y ? u.w : u.x, 1.0)` | 2, 2, uniform + literals | 0 |
| sum of `a[N]`, N = 6, 16, 28 (24-112 words) | | 0 |

dEQP-GLES2, must-pass cases, the same runner as 2026-12-05-0300:

| cases | before (2026-12-05-0300) | now |
|---|---|---|
| `color_clear`, `rasterization` (71) | 21 Pass | 44 Pass, 27 Fail |
| `shaders.operator.unary_operator.*_fragment` (241) | 1 Pass | 241 Pass |
| `shaders.operator.binary_operator.{add,mul}.*_fragment` (120) | (not run) | 102 Pass, 18 refused: over 16 registers a pixel |

None of these runs had a GPU reset or a crash.

## What a compiled program can't do yet on this core

The driver refuses these, with the reason: texture samples, discard and `gl_FragDepth`,
`gl_FrontFacing`, `gl_PointCoord`, built-in varyings, more than five varying sets, and
over 16 registers a pixel. Interpolation is linear in screen space (TSP word 0 is 1.0), so
perspective-correct varyings are still to do.

## Next

- Samples in a compiled program: the PDS's non-dependent sample, then `smp` for dependent
  ones. That's all of `texture.*`.
- Perspective-correct iteration (TSP word 0 as 1/w).
- Fixed-function state: the depth and stencil ISP words, blending, scissor.
