# SGX530: the first host-built triangle in a tile

**2026-11-29, the OMAP3630 test board, RAM only. Released clean.** It follows
[2026-11-29-2300](2026-11-29-2300-sgx530-render-pdstask-tile-ends.md).

In render type 0, a triangle written by the host into a parameter buffer, with no TA,
rasterizes and shades with its own pixel program. The PBE writes it into the tile, over the
background object.

![](../img/sgx530-first-host-triangle.svg)

Tile (0,0) of the 64x64 destination. The background object is green; the
(0,8) / (8,0) / (0,0) triangle is shaded blue by its own program.
Row y covers 7 − y pixels (pixel centers inside), 28 in all; gray marks the stray pixels (see
Open), one of which lands inside the triangle in this run.

## What it took (C)

1. **A nonzero `PDSTASK` in both PDS control words**, the object's and the background's (the
   previous entry). That ends the tile.
2. **The first end-of-tile emit as `emitpix1`.** In render type 0, the first of the
   end-of-tile program's two emits must have w0 b26 set (img-sgx's disassembler reads that bit
   as `emitpix1`, L). Our programs had used immediate 2048, an `emitpix2`.

   | first emit | type 3 (transfer) | type 0 (render) |
   |---|---|---|
   | `emit.t0 r4, r5, r0 [f3_20 imm=2048]` (`emitpix2`) | writes the tile | **nothing**: the PBE signatures stay 0 |
   | `emit.t0 r4, r5, r0 [f3_20 imm=16]` (`emitpix1`) | writes the tile | **writes the tile** |

   The second emit stays `[end f3_20 imm=516]` (sideband 0x204). Where the PBE words come
   from doesn't matter: DMA'd into pa0-pa3 by the event program (img-sgx's SGX535 form) or
   loaded into r4-r7 with `limm`.
3. **The object's own pixel program.** `powervr_sgx_blit -o words` puts a pixel shader for the
   host-PB object in its own code object, with its primary PDS program at the clear's + 0x200.
   The object's primary binding then points there.

The working run:
- render type 0, `ISP_RGN_BASE` at the host region header, `ISP_BGOBJ` 0x300;
- the stock frame's page 0 with the red object's vertices replaced by the 8-pixel triangle;
- PDS control word 0x20030001 in the object and the background block;
- background shader `limm o0, #0xff00ff00 [skipinv end]`;
- object shader `limm o0, #0xffff0000 [skipinv end]`;
- end-of-tile: `limm` r0 = 0x1f, then the four PBE words into r4-r7, then
  `emit.t0 r4, r5, r0 [f3_20 imm=16]` and `emit.t0 r6, r7, r0 [end f3_20 imm=516]`.

`PDSTASK` 8 or 16 works. 4, 1 and 31 hang, and so does `USETASK` 0.

## Dead ends on the way (C)

These don't make the PBE write in type 0:
- the tile word: every other bit with b28|b27;
- `ISP_BGOBJ` 0x200, 0x100, 0x3ff;
- the region header's b31/b28;
- render types 1 and 2;
- running the SGX545's emit task on in1 b2/b8 events: none come on the SGX530;
- `.freep` only on the last emit;
- a DPM page table for the PB's three pages with 3D deallocate on. The DPM status registers
  then move as in a stock render, with no fault, but the PBE still writes nothing.

A full-window register sample of our own type-0 and type-3 jobs, at about 340 µs a sample,
catches only the end states. In type 0, the ISP's FPU and SIG1/SIG2 signatures are set:
the triangle was rasterized.

## Open

- **Two or three stray pixels** in the tile hold a word like 0x0e93d500, instead of the shaded
  colour. They mostly stay at the same places from run to run, and don't come from the
  counting programs or `PDSTASK`.
- **More than one tile**, and the event stall after the first end-of-tile.
- **Vertices and TSP data from a real draw:** iterated colour or texture coordinates in place of
  a constant per object.
