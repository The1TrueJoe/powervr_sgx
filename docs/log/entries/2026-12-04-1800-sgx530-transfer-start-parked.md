# SGX530: the transfer-start pixels: the once-a-frame leads, parked

**2026-12-04, the OMAP3630 test board, RAM only. Released clean. No driver change.** It follows
[2026-12-04-1500](2026-12-04-1500-sgx530-transfer-start-pixels.md).

The two cheap leads for a once-a-frame cause, each 300 runs of the `many` grid at 320x240
(dev: about 3 wrong frames in 300):

| tried | wrong frames |
|---|---|
| no cache ranges on the frame's first transfer (the last keeps them) | 3 of 300 |
| one transfer a submit, not up to 64 | 2 of 300 |

Neither moves it. The wrong pixels are the same as before: `00000020` at in-tile (5,1), (6,0)
and (7,0) of a transfer's slots 0 and 1. One frame had `0020000f` there instead. Parked at
about 1 frame in 100. It costs a few pixels, never a reset.
