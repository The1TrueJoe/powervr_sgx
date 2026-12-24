# SGX530: the end-of-tile task asks for no temporaries; the host-tiled stall mostly goes

**2026-12-02, the OMAP3630 test board, RAM only. Released clean.** It follows
[2026-12-01-2355](2026-12-01-2355-sgx530-end-of-tile-attribute-stall.md).

## What didn't help (C)

- **The DMA end-of-tile at attribute sizes 5, 6 and 8**, sized for its five words. Quads lose
  half a tile and the blit test fails in every case. 32 and 64 (2026-12-01-2350) were
  better, and 128 stays.
- **`DMS_CTRL` b16-20 set, as the stock's are** (0x06ff8200, 0x06f08200, 0x06ef8200, with our
  3 and 3 partitions):
  - the `limm` end-of-tile at size 2 still has its stray words;
  - with the DMA one, b20 looked clean in one batch of 6 quads, but stalled 4 of 12 in the next.

## The end-of-tile task's temporaries (C)

The DMA end-of-tile program uses no temporaries, and neither does the `ptoff` task. But their
task words (DOUTU word 0, b24-31) still asked for the eight and four that the `limm` program
had needed. Asking for none (`sgxtex` now does that on the SGX530 with the DMA program; the
`powervr_sgx_blit -i 0` flag did it first), at the driver's 3 pixel partitions:

| scene | before (task words asking for 8 and 4) | no temporaries |
|---|---|---|
| untextured triangle | 1 in 24 stall | 0 of 24 (and 1 of 24 in an earlier batch) |
| textured quad | 2 to 4 of 12 stall | 0 of 12, 0 of 12 and 0 of 12; one run lost half a tile |
| full-screen object + textured triangle | exact | 6 of 6 finish |
| textured triangle over the clear | exact | 6 of 6 exact |
| blit test, 3 rounds | exact | exact, twice |

Across those batches that's 1 stall in 48 untextured frames and none in 36 quads. At 4 and 6
pixel partitions it still stalls most of the time, so the driver keeps 3.

## Still open

- **Wrong texels now and then:** a quad with 8 wrong pixels, a full-screen-object frame with
  3. That's the texture race seen before, not a stall. Setting the PDS task size equal to the
  USE task's (img-sgx's rule, L) brings the textured quad's stalls back (8 of 12).
- **The rare stall** at 3 partitions, and the common one at more.
