# SGX530: the stray words in copies, and the pixel partitions

**2026-12-01, the OMAP3630 test board, RAM only, with the driver's USE reset (so many
transfers run in one load). Released clean.** Copies have come out 4086 to 4096/4096 since
2026-11-30-0500: a few stray words per copy.

## What the strays are (C)

Ten 64×64 copies, every wrong pixel listed:
- The stray value is a register of the end-of-tile task. With the PBE words in r4-r7 it is
  r7's (PBE word 3, the destination address). With the same program moved to r1-r4 it becomes
  r3's (PBE word 2, 0x8000).
- They land at fixed places inside a tile (rows 0 and 2, every fourth column in the first
  case), in some tiles and not others.

So the end-of-tile task's temporaries share storage with tile output that is still in flight,
and its `limm`s land in another tile's pixels when the timing lines up. The microkernel's
registers overlap output partition 0 the same way (2026-11-30-0030).

## Pixel partitions decide it (C)

`DMS_CTRL`'s pixel-partition count for a transfer (scratch microkernel images that set it after
the transfer's own write), ten copies each:

| pixel partitions | copies |
|---|---|
| 3 (ours) | every copy completes; 1 to 6 stray words in most |
| 4 | the first exact, then stalls |
| 5 | every copy that completes is exact; 3 of 10 stall partway |
| 6 (the stock's, also with its whole 0x09bf8200) | the same; 4 of 10 stall |
| 6, with the stock's `USE_CTRL` | the same; 4 to 6 of 10 stall |

A stall leaves part of the image written (256 to 3840 pixels) and times out. With the stock's
partition count the strays are gone, so the overlap comes from too few partitions; what stalls
with more is open. One reading: the end-of-tile task's eight temporaries come from the same
storage, and with more partitions there is sometimes no room for them.

## Ruled out (C)

- `EVENT_PIXEL_PDS_INFO` (0xa64) ODS 0 or 0x80: strays as before; 0x40 breaks the copy.
- The SGX535's way (L): the PBE words DMA'd into pa0-pa3 by the pixel-event program, the
  end-of-tile program only two emits. Clears come out exact (5/5); copies lose whole tiles
  (zeros), with the pitch in pa4 or in r0, and at attribute sizes 2 to 6.
- The PBE words in r8-r11 (12 temporaries): the copy hangs.

## Next

Make the end-of-tile task need fewer temporaries, or find what the stalls at 5-6 partitions
wait for. The SGX535's program writes one temporary (r0) and takes its PBE words from
attributes; why our attribute version drops tiles in copies is the open question there.
