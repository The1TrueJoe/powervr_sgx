# SGX530: the partial-cover stall is the pixel-task limit, 32; 63 ends it

**2026-12-03, the OMAP3630 test board, RAM only. Released clean.** It follows
[2026-12-03-0300](2026-12-03-0300-sgx530-mesa-triangles.md).

## Where it pointed (C)

Frames stalled when a later triangle hid part of an earlier one in a tile, and its vertical
edge sat at x = 8 (mod 16): rect 8..40, r8-24, r40-56, overlap, strip. Rectangles at any other
x offset were exact, and swapping the two triangles' order passed. The PDS control word's
`PDSTASK` moved which offsets failed. At the stall the USE service counters (0xb08, 0xb14)
were 4 apart: tasks issued and never done.

These made no difference:
- the colour programs without `skipinv`;
- `ISP_IPFMISC`'s `TTE_SCALE` (b24-25, named in the GPL header; 1, 2 and 3);
- `DMS_CTRL`'s EDM-task limit at 63 alone.

## `DMS_CTRL`'s pixel-task limit (C)

`DMS_CTRL` (0xa74; field names from the GPL header) holds the maximum vertex, EDM and pixel
**tasks** (b10-15, b16-21, b4-9) beside the partitions. The SGX530 init script writes
0x208200: 32 of each. Scratch microkernel images forced the pixel-task field after the
transfer's own partition write (two runs of each scene):

| pixel tasks | the x = 8 scenes, overlap, strip | full, blit, half |
|---|---|---|
| 4, 8 | stall | stall |
| 16 | stall | some stall |
| 32 (the script's) | stall | pass |
| **63** | **pass** (overlap 1 of 2) | pass |

Then through the init script alone, the stock microkernel (`probe_a74`), against the frame's
own scenes:

| 0xa74 at init | frames right (64x64) | timeouts |
|---|---|---|
| **0x2083f0** (pixel tasks 63) | **56 of 56**, and 54 of 56 in a first batch | 0 (2) |
| 0x3f83f0 (EDM tasks 63 too) | 55 of 56 | 0 |
| 0x20fff0 (vertex tasks 63 too) | 52 of 56 | 1 |

"Right" means every pixel, except the edge pixels while the fill rule is open (blit 40,
half 32, slant 1, t5 9). Clears pass either way.

## Back to back: the rare stall is left (C)

`sgx_tricheck` with every scene in one process (seven frames in one context), at 0x2083f0:
- 14 of 20 runs were all right, and so were 7 of 10 in another batch;
- 4 timeouts in 140 frames, and a stall often costs the next frame too.

These make it no better:
- the end-of-tile attribute size at 64 (14 of 20) or 32 (4 of 10);
- 2 pixel partitions (6 of 10) instead of 3 (5 of 10 through the same scratch-image route);
- 4 or 6 partitions (0 of 10).

That's the rare stall the blit tool had too (2026-12-01-2300).

## The change

The SGX530 init table writes `DMS_CTRL` = 0x2083f0: 63 pixel tasks, 32 vertex and EDM tasks.
The transfer's partition write (b22-26) leaves b4-9 alone. The microkernel is unchanged. The
SGX545's init table is untouched.

## Still open

- The rare stall, about 1 frame in 35 back to back.
- The fill rule (edge pixels against pixel-centre sampling).
- The iterated colour (Gouraud).
- Targets over 16 tiles (16 region headers a transfer).
