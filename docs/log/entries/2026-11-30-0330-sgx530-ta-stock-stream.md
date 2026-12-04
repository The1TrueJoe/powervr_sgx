# SGX530: the TA's state update, against the stock VDM stream

**2026-11-30, the OMAP3630 test board, RAM only, plus one observation-only capture boot.
Released clean, the SD image verified afterward.** It follows the TA sections of
2026-11-30-0030 (#112).

Every run here uses the scratch microkernel that goes quiet after the TA kick, after 32
register reads (the earlier no-delay version stopped the state task). The TA recipe is the
pointer-mode one of 11-27.

## Tried on the quiet microkernel (C): no change

Each one still hangs with the VDM past one entry, no MTE signature and no DPM page:
- **`DMS_CTRL` with 4 vertex partitions.** The microkernel's power-up log shows 0x083f8200 at
  the TA kick, so 4 were in place at the start. The hardware clears b27 during the TA; 2 and 3
  are kept.
- **A stock-sized PB** (0x3dc pages), and the stock's DPM thresholds just before the kick:
  0x614 = 0x27, 0x624 = 0x200. Ours, scaled from the PB, were 0x2dc and 0x3dc.
- **`CACHE_CTRL`** (0x804) = 0x1000ffff (or 0xffff, which reads back with the invalidate bit
  set).
- **0x630 = 5, 0x250 = 0x88.**
- **The state task's emit.**
  - Its `incp` field at 1, 2, 3, and `f10`, `f12`, `f13`.
  - Its `mov o0, pa0` replaced by `or o0, pa0, pa0` (`mov` hangs pixel tasks, see 0030).
  - A positive control (`emit.t3` in the same slot faults at the PDS base) shows each patch
    reaches the task.
- **The state update's info word** in the stock's form, 0x2c200 | size (ours is 0x2a200 | size).

## The stock TA's control stream (O)

A capture boot ran our mix scene on the stock stack and read the TA's VDM control stream
(`VDM_CTRL_STREAM_BASE`, 0x238, then 0x334) through the GPU's page tables. Only the stream
words were kept. The page around them holds unrelated memory, which wasn't kept.

Both of the frame's TAs have the same shape, and **no draw entry**:

| entry | word 0 | word 1 (info) | what it is |
|---|---|---|---|
| 1 | 0x400c0014 | 0x0c016100 | type 4, a vertex secondary update (our `SGXGEN_VSEC530` form, size 0) |
| 2 | 0x400c0010 | **0x0c02c201** | type 4, a state update of one unit |
| 3 | 0x600c000c | 0x0c02a201 | type 6 (b29), the terminate state update |
| 4 | 0xc0000000 | | the end |

(The second TA's words are the same, with PDS addresses 8 lower.) So the stock frame's
geometry doesn't go through a VDM draw entry.

## Ours, laid out like it (C)

Our clear's stream is its state block, then a draw, then the end: no vertex secondary update.
With one added first (scratch `SGXGEN_CLEAR_VSEC`, the stock's 0x16100 form):
- **the VDM consumes it** (0x334 = base + 0x10);
- **it stops at the state update,** as before.

So the VDM waits at our state update for the state to reach the MTE, and it never does.

## Where the TA stands

What's left between the stock's state update and ours:
- its info word's other bits (b14 against b13 is ruled out);
- **what its PDS program DMAs:** one 4-dword unit for the stock, one dword in our pointer mode;
- the task that PDS program starts.

The last two are in the stock's PDS program data, which I won't read. The next tests are:
- our state update with a one-unit DMA of 4 words, filled in different ways
  (`SGXGEN_STATE_PTR_WORDS`, now on a quiet microkernel);
- a draw-less frame shaped like the stock's.
