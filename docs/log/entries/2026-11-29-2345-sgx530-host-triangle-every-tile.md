# SGX530: a host-built triangle over every tile, and the end-of-tile stall solved

**2026-11-29, the OMAP3630 test board, RAM only. Released clean.** It follows
[2026-11-29-2330](2026-11-29-2330-sgx530-first-host-triangle.md).

![](../img/sgx530-host-triangle-64x64.svg)

The whole 64x64 target, 16 tiles of 16x16 (white lines). One triangle, (4,4) / (60,20) /
(20,60), written by the host into a parameter buffer with a stream and region header per tile.
Shaded blue by its own program over the green background object, in render type 0. The
render completes. The triangle covers 1418 pixels, about its area (1440). Gray marks three
stray words (see Open).

## The end-of-tile stall was `emitpix2` (C)

Since 11-26, a transfer that covers more than one tile has stopped after its first
end-of-tile task or two: no more event tasks, and the job times out. It was the end-of-tile
program's first emit. In a 64x64 transfer (render type 3, 16 tiles):

| first end-of-tile emit | result |
|---|---|
| `emit.t0 r4, r5, r0 [f3_20 imm=2048]` (`emitpix2`, ours since 11-26) | 2 tiles written, then the stall: the job times out |
| `emit.t0 r4, r5, r0 [f3_20 imm=16]` (`emitpix1`) | **all 16 tiles, the transfer completes** |

So `emitpix1` is what the PBE needs in render type 0 (previous entry), and what keeps the
events flowing past the first tile in a transfer.

## Every tile in render type 0 (C)

`powervr_sgx_blit -L` (with `-H`) gives the host PB a stream and a region header for every
tile of the target, in the stock frame's layout:
- headers row by row at 8-pixel positions, the last one with b31 and b28;
- each stream holds the one object, then 0xc0000000.

With the first emit as `emitpix1` and b27 of the tile word only from the event's last-tile
bit:

| `PDSTASK` (object and background) | result |
|---|---|
| 16 (0x20030001) | 7 to 9 tiles, in order, then the stall |
| **8 (0x10030001)** | **all 16 tiles, the render completes** |

Each vertex word's low half is x and the high half y (12.4 fixed point, 0x4000 bias).

## The TA, retried with the two facts: no change (C)

Our TA state task's MTE emit already had img-sgx's SGX535 form, but its immediate field had
never been swept. On the pointer-mode recipe of 11-27, each from a fresh boot, these all give
the same hang:
- the clear's pixel PDS control word in the TA state block with a nonzero `PDSTASK`
  (`SGXGEN_PIXDMS=0x20030001`; it was 0x00030001);
- the state task's last emit with w0 b22, b23, b24, b25, b26 or b27 set (`SGXGEN_STATE_LAST`);
- both together.

The control, the known `emit.t3` ending, still faults at the PDS base, so the patch reaches
the task. The TA stays parked. A frame can be tiled on the CPU, the path shown here, until it
runs.

## Open

- **Stray words**: 3 to 16 a frame land at the same dst offsets run to run. They hold values
  like 0x0e93c000 / 0x0e93c100 / 0x0e93d500 / 0x0ec10000, and fall in a diagonal pattern
  inside tiles: (2,0), (4,4), (6,8), and (51,0), (53,4), (55,8). These don't change them:
  - the shader's `skipinv`;
  - the event program's `DOUTA`;
  - img-sgx's DMA form of the PBE words.

  With `EVENT_PIXEL_PDS_INFO`'s attribute size at 0, the left 8 columns of every tile are
  lost instead.
- **Per-vertex TSP data:** iterated colour and texture coordinates, in place of a constant
  colour per object.
