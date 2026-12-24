# SGX530: what's left of the host-tiled stall follows the tiles in flight

**2026-12-01, the OMAP3630 test board, RAM only. Released clean.** It follows
[2026-12-01-2100](2026-12-01-2100-sgx530-host-tiling-pass-start.md). The driver now sets
the pass start (#157); the modules are from that change.

## Pixel partitions, again (C)

The transfer's pixel partitions (`DMS_CTRL` b22-24) were forced by scratch microkernel images
after the transfer's own write, with 3 vertex partitions kept. Twelve runs of the untextured
triangle and six of the textured quad per image:

| pixel partitions | untextured triangle | textured quad |
|---|---|---|
| 1 | nothing renders | nothing renders |
| 2 | 1 of 12 stall | **0 of 6** |
| 3 (ours) | 0 of 12 | 2 of 6 |
| 4 | 3 of 12 | 6 of 6 |
| 5 | 2 of 12 | 6 of 6 |
| 6 (the stock's) | 4 of 12 | 6 of 6 |

The quad, exact 12 of 12 times before, stalls too at 3 partitions or more. The more tiles the
USE holds at once, the more stalls.

## Where a frame stops (C)

In every stalled quad run, the tiles left unwritten are a contiguous run up to the frame's
end:
- at 4 to 6 partitions, mostly tiles 13-15 or 14-15;
- at 3, from tile 7, 10 or 13 on.

So the pipe stops at one tile and nothing after it completes. With more partitions, that tile
is nearer the frame's end. That looks like the tiles still in flight when the last tile goes
in never getting their end-of-tile tasks.

## Ruled out (C)

The end-of-tile program's first emit without its free-partition bit (w0 b21; the
`powervr_sgx_blit -e 10=0x200000` flag): no change. That's the quad 6 of 6 stalls at 6
partitions, the triangle 1 of 12 at 3.

## Next

- The last-tile event: in render type 0, which end-of-tile event carries the last-tile bit
  (in1 b2, our b27 end-of-render), and whether it can come before tiles in flight finish.
- Whether 2 pixel partitions for host-tiled transfers is worth having meanwhile. It's not a
  fix, and it costs parallelism.
