# SGX530: the host-tiled stall is the end-of-tile task's attribute allocation

**2026-12-01, the OMAP3630 test board: one capture boot (observation only, the stock render's
pixel-event data rows, coordinator's OK), then RAM-only runs. Restored and verified.
Released clean.** It follows
[2026-12-01-2350](2026-12-01-2350-sgx530-stock-render-pixel-settings.md).

## The stock render's pixel-event data (O)

The stock render's pixel-event program has 4 data rows (`0xa60`), 16 words. Read as data
only, never the code after them:
- a task word for the end-of-tile task;
- the tile word's pieces: the x and y field masks (b11-18, b19-26) and flag constants for b27
  and b28;
- the event-bit tests on in1 b3, b1 and b2, as in ours.

There is no DMA source/control pair. So the stock's end-of-tile task gets only the tile word
from the event program, which fits its attribute size of 2. Its PBE words must come from the
end-of-tile program itself.

## Our end-of-tile, the old way, at the stock's attribute size (C)

The end-of-tile program from before 2026-12-01-1000 (the PBE words by `limm` into temporaries,
`powervr_sgx_blit -P 4=0x204`), against the DMA one. The driver's pass start (#157); twelve runs
of the untextured triangle and six of the textured quad per row:

| end-of-tile | 0xa64 attribute size | `DMS_CTRL` | untextured | quad | blit test |
|---|---|---|---|---|---|
| DMA (ours) | 128 | ours | 0 of 12 stall (1 in 24 overall) | 2 of 6 stall | exact |
| `limm` | 128 | ours | 0 of 12 | 2 of 6 stall | exact |
| **`limm`** | **2** | ours | **0 of 12** | **no stall; 1 wrong pixel each run** | 8 bad cases |
| `limm` | 2 | the stock's | 2 of 12 stop after tile 2 | 1 run with 5 wrong | (not run) |
| `limm` | 128 | the stock's | 3 of 12 stall | 6 of 6 stall | (not run) |

**With an attribute size of 2, nothing stalls:** 18 of 18 frames. So the stall comes from the end-of-tile
task's attribute allocation of 128. That's consistent with the missing-tail pattern
(2026-12-01-2300): the end-of-tile task can't get its space while later tiles' pixel tasks
hold it. The DMA end-of-tile needs the large allocation for its five words, and the stock's
design avoids needing one.

What's left at size 2 is the old stray word: one wrong pixel per quad, and wrong words in
copies. That's the end-of-tile temporaries meeting the microkernel's registers in output
partition 0 (2026-11-30, 2026-12-01-0700). It's why #152 moved to DMA.

## So

The stall and the strays have one root: where the end-of-tile task's working storage lives.
- With DMA'd attributes it needs 128 and can deadlock.
- With temporaries it needs little, but meets the microkernel's registers.

Moving the microkernel's registers out of output partition 0 would let the `limm` end-of-tile
run at attribute size 2, with no stall and no strays. That's a microkernel change on the
SGX530 branch.
