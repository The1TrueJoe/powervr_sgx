# SGX530: the stock's consecutive transfers

**2026-11-30, the OMAP3630 test board: two observation-only capture boots (Joseph's OK),
RAM-booted. The SD boot was restored and verified after each.** It follows 2026-11-30-0500,
where only our first transfer after a module load runs.

The stock driver and microkernel ran our own GLES client. Our sampler read 36 named
registers (3D, PDS, USE, events, clocks, BIF) every ~12 µs:
- run 1: an upload, a frame copy, and an upload again, each in its own process, each process
  rendering before and after its transfer;
- run 2: one process that renders, then does an upload, a frame copy and a second upload with
  no render between, then a textured draw.
Every run drew right.

## The stock runs transfers back to back (O)

In run 2 the stock's 3D runs **two transfers about 1 s apart, with no render between** (the
two uploads; the frame copy does no 3D work), and both complete. What changes:
- **Transfer 1:** ISP_RENDER 3, ISP_RGN_BASE 0, RENDBOX2 0x00030003, IPFMISC 0x100,
  BGOBJ 0x200, BGOBJTAG 0x02002200, 0x63c 0, pixel-event exec 0, DPM_STATE_CONTEXT_ID 5 to 7.
  USE0 and USE1 SERV_PIXEL each rise by 0x23a.
- **Transfer 2:** the same 3D words stay in place. SERV_PIXEL rises by 0x110 in each, and
  DPM_STATE_CONTEXT_ID goes from 7 to 2 about 30 µs later.
- **The render after them:** it puts the render's words back (ISP_RENDER 0, region headers,
  0x63c 3, the pixel-event exec 0x141a0).

DMS_CTRL is set once after boot: 0x003f8200 to 0x083f8200 at the first TA (4 vertex
partitions), then 0x09bf8200 at the first 3D (6 pixel), and it stays there. CACHE_CTRL
(0x1000ffff), USE_CTRL (0x0007c000), the PDS register (0x40) and CLKGATECTL (0x00222220) stay
fixed through all of it. SOFT_RESET, BIF_CTRL, TSP
cache invalidate and ISP_START_RENDER never read nonzero at this rate; a pulse shorter than
12 µs wouldn't show. Our transfer state matches the stock's in every 3D word above.

## Tried on ours from this (C)

Before each transfer's kick, DPM_STATE_CONTEXT_ID = 7, or = 2: the second transfer still
hangs. With the stock's other values already tried (0500), no register in the sampled set
explains the hang.

## What's left

The difference is not in the registers I can sample, so it is in memory or in what the
microkernel does between them. Candidates:
- the PDS or USE state that a transfer's end leaves allocated: the end-of-tile task and the
  pixel-event program, whose registers already overlap output partitions (0500);
- the transfer command's other words: the stock fills source syncs, and its layout puts the
  size and flags elsewhere;
- a pulse the microkernel makes and undoes within 12 µs.
