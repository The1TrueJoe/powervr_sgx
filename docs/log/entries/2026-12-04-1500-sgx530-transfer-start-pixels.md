# SGX530: the rare wrong frame is three pixels at a transfer's start; gmix is right

**2026-12-04, the OMAP3630 test board, RAM only. Released clean. No driver change.** It follows
[2026-12-04-1200](2026-12-04-1200-sgx530-obj-ctl-b15.md).

## The wrong frame (C)

`sgx_tricheck` with the `many` grid at 320x240, one frame a process, with dev's build (b15):
3 wrong frames in 291 runs, none with a reset. Each time:
- **3 or 4 pixels are wrong**, all `00000020` in the readback (RGBA), where blue (the clear)
  or red (a triangle) was wanted;
- **they're in the first two tiles of one transfer** (region header slots 0 and 1 of its
  16), at the same places in the tile: (5,1), (6,0) and (7,0). So it's one 4x4 block, the
  second in the tile's top row, and its instances 2, 3 and 5;
- **the transfer differs from frame to frame** (transfers 0, 4, 8, 13, 17 of 19). The
  frame's other transfers, and the other 300-odd pixels of those two tiles, are right.

In all 15 wrong frames below, the first wrong pixel has x = 5 + 64k and a top-down y of 1 mod
16. Those are these tiles and no others.

It doesn't depend on what's drawn:
- `full` (one triangle over the clear): 1 wrong frame in 300, the same pixel (5,1) of
  tile 0;
- a clear pixel goes wrong as well as a triangle pixel;
- the value is the same constant whatever the colours.

## What it isn't (C)

| tried | wrong frames |
|---|---|
| (dev, b15) | 3 of 300 |
| `phas.i #0, #0 [wait=7]` first in the end-of-tile program, as on the SGX545 | 2 of 300 |
| the background object's control word as the objects' (0x20038001, was 0x10030001) | 5 of 300 |
| 1280x720 (225 transfers a frame, against 19) | 0 of 40 |

- **Not a race between the emits and the tile's pixel tasks:** the end-of-tile wait doesn't
  change it.
- **Not the background object.**
- **Not a hazard at every transfer start:** at 225 transfers a frame, the per-transfer odds
  320x240 shows would give 2 to 5 wrong frames in 40, not none. It's about one event a
  frame (and a process), landing on whichever transfer is starting.

## gmix (C)

gmix's wrong blocks (2026-12-03-2330) are gone with b15:
- 30 of 30 right at 320x240 and 30 of 30 at 640x480;
- gquad and gouraud at 640x480: 10 of 10 each.

The one gmix failure at 640x480 since then is this same artifact, three `00000020` pixels in
slot 0 of transfer 11.

## Next leads

- Which once-a-frame event it follows. Candidates: the frame's first and last transfers
  carry the cache ranges, the batch submit, and the process's own setup.
- The output buffer's initial contents. Instances 2, 3 and 5 of block 1 keep a constant,
  as if no pixel task wrote them, in a tile that the clear object covers whole.
