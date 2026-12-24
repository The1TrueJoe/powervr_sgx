# SGX530: the rare stall is parked; a frame lost to a reset now goes again

**2026-12-03, the OMAP3630 test board, RAM only. Released clean.** It follows
[2026-12-03-0600](2026-12-03-0600-sgx530-pixel-task-limit.md).

## The rare stall: parked (C)

With `DMS_CTRL` at 63 pixel tasks (#171), `sgx_tricheck` with all seven scenes in a process,
20 runs (140 frames), stays at 4 to 6 timeouts, 13 to 15 runs all right. One frame a process
stalls too (strip, overlap and half about 1 in 10), so it isn't frames interacting. Each
setting had its own module load and 20 runs. Chaining settings in one load isn't reliable
after a few resets: the GPU degrades. None of these changed the rate:

| setting | where | 20 runs all right |
|---|---|---|
| (#171 alone) | | 13-15 |
| PDSTASK 12, 14, 15 (control word b25-29) | Mesa | 10, 13, 7 |
| USE task size 1, 2 | Mesa | worse |
| `ISP_IPFMISC` 0x000f0000 (the stock's: no PROCESSEMPTY) | transfer word 5 | 13 |
| `EUR_CR_PDS` 0x40 (DOUT_TIMEOUT_DISABLE, the stock's) | init | 13 |
| `DMS_AGE` 0x2c | init | 15 |
| `ISP_TAGCTRL` 1, 2, 4 (SAFE, FORCE_PT_OFF, SLOWFPT) | init | 16, 13, 13 |
| `ISP_OGL_MODE` 1, `PERPENDICULAR`/`CULLVALUE` 0x1e3ce500, `DBIAS` 0xed (the stock render's) | init | 11 |
| `ISP_VISTEST_CTRL` 0xff | init | 15 |
| end-of-tile attribute size 64, 32 | transfer word 11 | 14, 4 of 10 |
| 2, 4, 6 pixel partitions | scratch microkernel | worse |

The render path's other 3D registers are the USE filter tables (0xa84-0xa9c, 0xb24-0xb28,
texture filtering) and `PDS_PC_BASE`. 0x50c, 0x520 and 0x820-0x868 aren't in the SGX530's GPL
header. None of them was set. The stall is parked at about 1 frame in 35. The recovery below
makes it cost time, not pixels.

## A frame lost to a reset (C)

A hung host-tiled transfer is reset by the kernel once its job timeout (2 s) runs out. Two
things lost frames:
- **A readback waited 2 s too, and gave up first.** The next frame then went to the hung GPU,
  and the reset lost it as well. With the pre-#171 setting (rect always stalls):
  `sgx_tricheck 64 64 full,rect,full,...` showed the frame after rect wrong in 3 of 3 runs.
- **Once a reset was over, the submit that found the context reset (`-ECANCELED`)** replaced
  the context and dropped its frame. A frame that hung was never redone.

The winsys now handles both, for a host-tiled core only:
- a frame wait that times out waits once more (3 s) for the kernel's reset;
- the submit that finds the context reset submits its frame again on the new one;
- the last 8 transfers are kept. After a wait, if the frame's context was reset, or already
  replaced by a later submit, the frame and that context's later frames go again, oldest
  first, up to twice. Each frame redraws its target whole, so redoing one is safe.

A frame that goes again is submitted as it was the first time. It carries the same cache
ranges, which are saved with it, because the first submit clears the buffers' CPU-dirty
marks. Its shared buffers (dma-buf) wait on the fences they hold now, and they get the new
job's fence. A saved frame is dropped when its context is destroyed or its target is freed.
The saving and its walks run on a host-tiled core only, so the SGX545 path doesn't change.
The board tests use pbuffers, so the shared-buffer part isn't board-tested yet. It's the
same code as the first submit's.

Re-run with these changes:
- **Forced resets, 3 runs** (pre-#171 setting, `full,rect,full,blit,half,full,slant,full,half,full`):
  every frame after rect is right in all 3 runs. Rect itself went again and came out right in
  run 1, and gave up after its tries in runs 2 and 3. No oops or warnings.
- **#171, all scenes x 20:** 20 of 20, 4 timeouts, 7 frames redone, 0 that couldn't go
  again. clearcheck PASS.

| run | before | after |
|---|---|---|
| pre-#171 setting, rect then 8 frames | the frame after rect wrong, 3 of 3 | every frame after rect right; rect itself (always stalls) gives up after its tries |
| #171, all scenes x 20 (140 frames) | 13-15 runs all right, the rest lose frames | **20 of 20**, 8 timeouts, 10 frames redone |
| #171, all scenes x 10 | | **10 of 10**, 7 timeouts, 12 frames redone |

`sgx_tricheck` takes a scene list in order, repeats allowed, so a test can put good frames
after one that resets the GPU.
