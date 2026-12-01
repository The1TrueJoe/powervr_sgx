# SGX530: the second transfer, leads ruled out

**2026-11-30, the OMAP3630 test board, RAM only. Released clean.** It follows
2026-11-30-1700: a USE soft reset while idle lets the next transfer run. This entry looks for
the free the stock does instead. Each run is a module load with three 64×64 clears (one
transfer each) unless it says otherwise, on the open microkernel from `sgx530`.

## The free-partition flag (L, C)

- img-sgx's emit encoding names w0 b21 `.freep` (L). Our ISA's `f3_20` is that bit, and both
  of our SGX530 end-of-tile emits already set it. The earlier b14 test (2026-11-30-1700) set a
  bit of src0's field, not this flag.
- Cleared on the last emit, the first transfer stops after one tile: 256 pixels right, then a
  timeout (C). So b21 frees the tile's output partition.
- Cleared on the first emit, or on the emit task's emit: no change (C).

## What job 2 doesn't depend on (C)

- The ptoff event's task as a one-instruction `ptoff.end` (img-sgx's SGX535 slot, L), or as
  `nop.end`: no change.
- The pixel-event program's last branch launching a task instead of halting: no change.
- Job size: a 4-tile first transfer leaves the second hanging too. The leak is per job, not
  per tile.
- `PDS_CACHE_STATUS` (0x138, K) holds 0x110 after a transfer: the DSC0 and DSC1 INV3 done
  bits. Clearing them through 0x140 before the transfer doesn't help, and they're back within
  the same transfer. The stock sampler read 0 there throughout (O).
- 0x404, 0x410 and 0x4e4 keep their setup values (3, 0x30003, 0x303) between our jobs. The
  stock zeroes all three when a render ends (O). Zeroing them before the transfer: no change.
- `DMS_CTRL` back to its idle value (0x00208200) before the transfer's own write: no change.
- `3D_AA_MODE` (0x42c) = 0, as the stock writes it: no change.
- The second transfer from a new process, with the background block 1 MiB higher: it still
  hangs. The stuck state isn't tied to those addresses.

## Where job 2 stops (C)

During the hang, `USE0_SERV_PIXEL` and `USE1_SERV_PIXEL` (0xb08, 0xb14, K) both read
`EMPTY` with a count of 0x120: the first transfer's tasks, and none since. So job 2's pixel
tasks never reach the USE. They stop in the PDS or the data-master scheduler, and a USE reset
clears whatever holds them.

## Other facts on the way

- A one-tile transfer writes its tile but never completes. It does once the tile word's b27
  (end of render) is set on every tile (C).
- 0xa64 is `EVENT_PIXEL_PDS_INFO` (K): the stock's 0x4ffe is attribute size 2, data master
  pixel, PNS set, both pipes, ODS 0x7f, SD clear. 0xa70 is `EVENT_OTHER_PDS_INFO`, whose
  `OBUFFER_REQD` (b22-24) is 0 in the value we use (0x00013d01).
- `CLKGATESTATUS` reads 0x00110000 while ours is idle: the USE's clock (b20) stays on next to
  the DPM's (C). The stock idles at 0 and turns the USE's clock on only for its timer events (O).

## Next

The resource the PDS waits for on the second transfer: attribute space, a task slot, or an
output partition that the data-master scheduler still counts as taken. The interim USE reset
(`sgx530_use_reset()` in the driver) stays until that free is found.
