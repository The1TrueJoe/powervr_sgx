# SGX530: the ISP's pass start, most of the host-tiled stall

**2026-12-01, the OMAP3630 test board, RAM only. Released clean.** It follows
[2026-12-01-1900](2026-12-01-1900-sgx530-host-tiling-stall.md).

## The fix (C)

`ISP_IPFMISC` (0x414; L, TI's header) holds:
- `VALIDID` in b0-5;
- `PROCESSEMPTY` in b8;
- `UPASSSTART` in b16-19.

A transfer writes 0x100: process empty tiles, pass start 0. The stock's render of a
multi-object scene wrote 0x000f0000 (O, the 11-29 register capture). So the pass start is 15,
and empty tiles aren't processed.

In host-tiled transfers through `probe_xfer` word 5:

| scene | 0x100 (before) | 0x000f0000 | **0x000f0100** |
|---|---|---|---|
| untextured triangle over the clear background | about a third stall | 8 of 8 | **8 of 8**, every pixel exact |
| full-screen object + textured triangle | 4 of 6 stall | 1 of 5 wrong | **5 of 5 exact** |
| textured triangle over an untextured background | 1 of 4 stall | - | **6 of 6 exact** |
| the textured quad | 9 of 9 | - | **3 of 3** |
| the blit test (plain transfers) | exact | only tile 0 written | **exact** (it doesn't take this value) |

Plain transfers need `PROCESSEMPTY`: without it a copy writes only its first tile. So
host-tiled transfers now get 0x000f0100 and plain ones keep 0x100.

**With the driver's own value** (modules from the change, no probes):

| scene | result |
|---|---|
| untextured triangle | 7 of 8 finished, every finished run exact |
| full-screen object + textured triangle | 5 of 5 exact |
| textured triangle over the clear | 5 of 5 exact |
| the textured quad | 3 of 3 finished; one run has 8 wrong pixels |
| the blit test, 3 rounds | exact |

Over every 0x000f0100 run so far, the untextured triangle stalled 1 time in 24, against
about a third at 0x100. So most of the stall was the pass start, but not all of it.

## Pixel tasks per tile (C)

The batching guess from 1900, tested on tile 0 alone, counting tasks through the USE service
counters (0xb08 + 0xb14):

| tile 0 | tasks |
|---|---|
| one object over the whole tile | 68 |
| two objects, half each, the background hidden | 76 |
| one object partly hidden by another | 76 |

So the PDS issues no extra batches for a partly hidden source. The count follows the visible
(2x2 block, object) pairs.

## Still open

- **A rare stall** (1 in 24 on the untextured triangle; followed up in
  [2026-12-01-2300](2026-12-01-2300-sgx530-host-tiling-partitions.md)). With the PDS task size equal to the USE
  task's (0x08030001, img-sgx's rule, L), the untextured triangle finished 8 of 8. But then
  the textured quad stalled 2 of 4 and sampled wrong in places, so it isn't a fix.
- **Wrong texels in a 4x2 block**, now and then in textured frames: the quad's one bad run
  sampled 6 texels to the right there. That looks like img-sgx's warning (L): a PDS task that
  spans several USE tasks can read its texels before they land.
- **The textured triangle over the textured background** (a blit-style frame) still stalls 2
  of 5 runs. A real frame's background is the clear, which is untextured, and that case is
  exact.
- **An empty stream** (only the terminator) hangs the 3D, at either value. A stream holding
  one zero-area object renders the tile's background (3 of 3). So the winsys gives every tile
  at least that.
