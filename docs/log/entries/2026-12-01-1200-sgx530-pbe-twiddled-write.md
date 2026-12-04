# SGX530: the PBE's twiddled write, not found

**2026-12-01, the OMAP3630 test board: RAM only, plus one observation-only capture boot. The SD
boot was restored and verified after it.** It follows 2026-12-01-1000 (exact copies). A
transfer to a twiddled 64×64 destination (`up`) still writes it linear.

## Swept on ours (C)

With the end-of-tile words by DMA and 0xa64's attribute size 128, `up` comes out exactly
linear (4096/4096 read as linear) for every setting below, or the job breaks:
- the sideband: each bit 0-13, the SGX545's twiddle bit with each of b6, b8, b10, b11, b12;
- PBE word 0: b24-31; word 1: log2 and 16-bit extent forms; word 2: each bit 0-31 and the
  values 2 and 3 at b7 to b24;
- the pitch register: each bit 5-31;
- the first emit's immediate: each bit 0-13;
- both emits' flags (f10, f12, f13), `n`, nosched and target bits.

The texture side is right: a CPU-twiddled texture samples exactly (2026-12-01, the whole-level
twiddle order).

## The stock (O)

A capture boot ran a stock upload and read only its transfer pixel-event program's data rows
(four, at `PDS_EXEC_BASE` + 0 for a transfer), never the code. They hold the tile-word masks
and the event tests in the SGX535's layout, and no DMA source: the stock's transfer doesn't DMA
its PBE words, so they aren't in data that could be read. Nothing beyond the rows was read.
Inconclusive for the twiddle encoding.

## What's done instead

Uploads are twiddled on the CPU. `powervr_sgx_blit` on the SGX530 does its upload that way and
checks down and mipl from it; the GPU twiddled write stays open.
