# Looking for a geometry-shader path on the SGX545

**2026-12-24 07:20-08:10 UTC. A CE5300 board on its normal boot (kernel 7.3.3, the
open microkernel), dev Mesa 5aae67d6 and this branch's `sgx_hwt`. Under the box
lock and the GPU lock; every TA hang below was recovered by the driver's reset,
and the board ended healthy.**

## Why

Imagination's spec sheet and Wikipedia credit the SGX545 with OpenGL 3.2 and
DirectX 10.1, which need geometry shaders. docs/GL3.md said 3.2 was "not
planned" because no hardware geometry-shader path was known; its two leads
were an `emit.t1` the vendor assembler calls a geometry vertex emit, and a USP
program type 2. Running geometry shaders on the CPU (gallium's `draw` module)
was ruled out earlier for speed. This entry is a black-box search of the
vertex, MTE and VDM paths on the hardware.

## How

`sgx_hwt` draws one triangle with a test's own vertex program (`vs` lines,
the H4 rig) and reads the frame back. This branch adds these test lines to it:

- `vdm N OR [AND]` and `doutu N OR`: change the test draw's six VDM
  index-list words and its vertex task's DOUTU words, nothing else;
- `vert X Y`: give each vertex index its own position, so a drawn triangle
  names the indices it took;
- `prim N`: draw with lines, points or a strip and the state that goes with
  them.

`tools/isa/hwt_gs.py` writes every probe as its own test file. Each ran alone,
with a known-good draw between any two that might hang, and dmesg read after
each. A frame is compared by hash and by its covered pixels.

## The emit lead

`emit.t1 r0, #0, #0 [end f12 f10 f3_20]` is the last word of **every** vertex
program the driver runs, and the state-emit program ends with `emit.t1 o0`
too: t1 is the MTE, where every vertex goes. It is not a geometry-only
instruction. What a geometry shader needs from it is a task that emits a
variable number of vertices. The hardware doesn't do that from a vertex task:

| probe | result |
|---|---|
| two `emit.t3`, outputs moved right between them | only the moved triangle: 69,984 pixels, exactly the moved one alone, no union with the first |
| the same with the move before the first emit | only the unmoved triangle |
| two `emit.t3` with the same outputs; one without `end` | the normal triangle |
| two `emit.t1`, outputs moved between them | only the moved triangle |
| `f13` (the "cut" candidate) on `emit.t1` or on `emit.t3` | TA lockup, job timeout, reset |
| `n` = 1..5 on either emit | no change |
| src0's value: each of the 32 bits, on either emit | no change (32 + 32 frames identical to the control) |
| `emit.t1` immediate: each of bits 0-13 | no change |
| `op0xd6 #0` after the emit (as the state-emit program has) | no change; `#1`-`#5` are refused by the kernel's validator |
| `op0xf3.s6` (ISA.md: "writes an output") | refused by the kernel's validator (`UPLOAD_CODE` -22), so not run |

A vertex instance has one output slot. A later emit sends the slot's last
contents again, and the MTE takes one vertex per instance. Nothing here adds a
vertex, ends a strip, or tells the MTE more than one vertex is coming.

## The VDM

The draw is six words (docs/STATE.md "VDM draw"). Each unseen bit was set on
the test draw alone:

| change | result |
|---|---|
| word 0 b22-23 = 0 (3 in every draw) | TA lockup |
| word 0 b22-23 = 1 or 2 | page fault at 0x07000000: the VDM reads the block differently |
| word 0 b25 | page fault at 0 |
| word 5 b22-23 = 0, 1, 2 | no change |
| DOUTU word 0 b22, b23 | no change |
| DOUTU word 1 b0 | nothing drawn: the task runs vertex 0's instance only (its stores land, vertices 1 and 2 never store) |
| DOUTU word 1 b23 | the triangle with a few stray pixels, then a TA lockup |
| DOUTU word 1 b24, b25 (the pixel task's iteration and sample flags) | TA lockup |
| DOUTU word 1, every other bit | no change |

The primitive field is where the hardware answered. Word 0 b26-27 is the
primitive and b28 the fan bit (triangles 0, lines 1, points 2, strip 3, fan
4). With a position per index:

![triangle lists of 6 and 12, a strip of 12, a fan of 12](../img/2026-12-24-0700-geometry-shader-probe-0.png)

The controls draw what the layout predicts (the list's triangles (3, 4, 5)
and (9, 10, 11), the strip's and the fan's). Then:

**Word 0 b24 is triangles with adjacency.** With b24 set on the triangle
code, six indices draw triangle (0, 2, 4) and twelve draw (0, 2, 4) and
(6, 8, 10); three draw nothing, without an error. On the strip code it draws
the strip-with-adjacency pattern ((0, 2, 4), (2, 6, 4), (4, 6, 8),
(6, 10, 8)). These are GL's `GL_TRIANGLES_ADJACENCY` and
`GL_TRIANGLE_STRIP_ADJACENCY`, drawn as GL draws them when no geometry shader
is bound. Rasterizing the predicted triangles differs from the frames in no
pixel (48 shared-edge pixels, 0.07%, on the strip); the same check holds for
code 5 below and the controls above.

![b24: a list of 6, a list of 12, a strip of 12; b24 on the fan code](../img/2026-12-24-0700-geometry-shader-probe-1.png)

**Code 5 (b28 on lines) takes indices in fours.** Under the triangle state,
twelve indices draw triangles (0, 1, 2), (4, 5, 6) and (8, 9, 10); index 4k+3
takes no part. Nine or fifteen indices (not a multiple of four) lock up the TA,
and so do six; three draw nothing.

![code 5 under triangle state: a list of 12, code 5 of 12, code 5 of 24](../img/2026-12-24-0700-geometry-shader-probe-2.png)

Code 6 (b28 on points) draws nothing for 3, 6 or 12 indices, without an
error. Code 7 (b28 on the strip) locks up the TA. The lines code under the
triangle state locks up the TA too, so codes 5-7 are only partly read here;
see "Under line state" below.

**The adjacent vertices are never shaded.** A vertex program that stores
each index it runs for (H4's `st`) shows which indices reach the USE:

| draw, 12 indices | indices shaded |
|---|---|
| triangle list | 0-11 |
| b24 (list or strip) | 0, 2, 4, 6, 8, 10 |
| code 5 | 0, 1, 2, 4, 5, 6, 8, 9, 10 |

The VDM drops the adjacency at index assembly, before any program runs. That
is what GL asks for without a geometry shader, and it means the adjacent
vertices reach no program at all on this path.

## Under line state

`prim 1` draws the test with the line state (8 pixels wide) and the four-
column layout (v0 (bx, -.8), v1 (bx + .5, -.8), v2 (bx, 0), v3 (bx + .5, .8)):

![lines of 12; lines with b24 of 12; code 5 of 12](../img/2026-12-24-0700-geometry-shader-probe-3.png)

- Plain lines: (0, 1), (2, 3) ... as expected.
- **Lines with b24 are lines with adjacency**: four indices a line, drawn from
  1 to 2 (`GL_LINES_ADJACENCY`); 4, 8 and 12 indices draw one, two and three.
  Only indices 1, 2, 5, 6, 9, 10 are shaded.
- Code 5 under line state draws (4, 5) and (8, 9) from twelve indices, (4, 5)
  from eight and nothing from four, and shades 0, 1, 2 of each four as under
  the triangle state. With b24 as well it locks up the TA. What code 5 is for
  stays open; it isn't an adjacency form GL has.

## What this says

- The SGX545 **does** have DX10's adjacency input assembly in the VDM:
  lines, triangles and triangle strips with adjacency are one bit (word 0
  b24) on the line, triangle and strip codes, and the VDM throws the adjacent
  vertices away itself. (Line strips with adjacency have no code, as line
  strips have none: the driver unrolls both.)
- No probe found a stage that runs a program per primitive, or a vertex task
  that can emit more than one vertex. The vertex task's emits send one output
  slot; the "cut" candidate (f13) only locks up the TA; no DOUTU or VDM bit
  hands a primitive's vertices to a program; and the adjacent vertices are
  discarded before shading.
- So there is **no usable hardware geometry-shader path** reachable from the
  vertex pipeline as documented. If the design had one, it sits behind state
  this search didn't reach: an unseen VDM block type, a microkernel or TA
  mode, or instructions the kernel's validator refuses (op0xf3.s6/s7,
  op0xd6 #1-#5).
- What remains: a geometry shader can still run **on the GPU**, as
  passes of vertex programs that load and store memory (H4 shows the stores),
  the way Mesa's Asahi driver runs geometry shaders as compute work. See
  docs/GL3.md "GL 3.2".

## Not tried

- VDM block types 0, 1, 5, 7 (b29-31 of word 0) and word 0 b29-30 on a draw:
  an unknown block can wedge the VDM, and this board has no remote power.
- op0xf3.s6/s7 and op0xd6 #1-#5: they need the validator relaxed (a kernel
  build), and an output write the validator doesn't know is exactly what it
  exists to stop.
- A vendor geometry program: the stock Linux stack for this core is GLES 2
  only and compiles no geometry shader, so there is no capture to compare.
