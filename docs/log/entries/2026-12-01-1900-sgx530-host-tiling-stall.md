# SGX530: the host-tiled stall narrowed, not solved

**2026-12-01, the OMAP3630 test board, RAM only. Released clean.** It follows
[2026-12-01-1600](2026-12-01-1600-sgx530-host-tiling-extension-colour.md). That entry had the
stall as "two pixel programs in a frame".

## What it isn't (C)

The base case is the 11-29 triangle, untextured, over the clear background, in render type
0. It stops partway in about a third of runs: 1 in 6 to 4 in 8 per batch. Each stall times out
at a different tile, with no fault.

- **Two programs:** with the object using the background's own program, 1 of 6 still stalls.
- **Code placement:** the object's shader in the same code window, next to the background's,
  stalls 4 of 8.
- **The pixel-event "ptoff" branch:** never taken (its in1 test on an unused bit), 2 of 6; run
  as the end-of-tile program, 2 of 6.
- **PDS task size** (b25-29 of both pixel control words): 4 blocks, 2 of 6; 8 (ours), about a
  third. 5, 6 and 7 stop in the first rows every time; 1 and 2, almost at once.
- **The end-of-tile attribute size** (0xa64): 64, 32, 16 and 8 gave no stall in 24 runs of
  the untextured triangle, against 1 in 6 at 128. But they don't help the textured scenes, and
  at 16 and 8 the full blit test then fails its second round (wrong pixels, then a timeout).
  128 stays.

## Pixel partitions make it worse (C)

The transfer's pixel partitions (`DMS_CTRL` b22-24), set by a scratch microkernel after the
transfer's own write, with 3 vertex partitions kept. Six runs of the untextured triangle, four
of the full-screen-object scene:

| pixel partitions | untextured triangle | full-screen object + textured triangle |
|---|---|---|
| 2 | 2 of 6 stall | 1 of 4 |
| 3 (ours) | about a third | 4 of 6 (earlier batch) |
| 4, 5, 6, 7 | 6 of 6 | 2 to 3 of 4 |

So it gets worse the more tiles the USE can hold at once. On 12-01, copies at 5 or 6
partitions stalled the same way. That was with the old end-of-tile program, before the DMA
change.

## Where the tasks stop (C)

At the hang, both USE pixel service queues read empty (`USE0/1_SERV_PIXEL`, 0xb08 and 0xb14,
L: TI's header). Their counts read 259 and 271 tasks serviced. A finished run reads 390 and 390.
The event queue reads 2 tasks against a finished run's 3. The ISP, TSP and USE clocks are
still on. So pixel tasks stop reaching the USE: the PDS and the data master hold them.

## What works reliably (C)

In these, each source in a tile is either wholly visible or wholly hidden:
- the two-triangle quad (9 of 9), where the background is hidden everywhere;
- one triangle over the whole target (3 of 3);
- the plain transfers: the blit test, run hundreds of times, with only the background.

Every stalling scene has a tile where a source is partly hidden: the background behind part of
the triangle, or the full-screen object behind part of the textured one. The one triangle
inside tile 0 has only one such tile, and finished 3 of 3.

## Next

- The data master's state at the hang: which resource the held tasks wait for. Partitions,
  attribute space and the end-of-tile task are the candidates. A partly hidden source means
  the ISP resolves the tile in more than one pass of tags. That is where to look first.
- The stock's settings for a render with overdraw (an observation-only capture of the register
  values, as on 11-30), set against ours.
