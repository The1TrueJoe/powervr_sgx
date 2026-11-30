# SGX530: the TA's state reaches the MTE

**2026-11-30, the OMAP3630 test board, RAM only, a fresh boot before each run. Released
clean.** It follows 2026-11-30-0330. Every run uses the quiet microkernel of 0330 (scratch,
ending its task 32 register reads after the TA kick) and the clear-only frame.

## The state block, delivered as the SGX535 does it (L, then C)

The cleared SGX535 driver (img-sgx) hands the MTE its state in two parts:
- **The PDS copies the whole block** into the state task's primary attributes: the
  TACTLPRES presence mask, then the groups it names, in bit order (ISP A, B, C, the PDS
  state, region clip, viewport, wrap, output selects, W clamp, MTE control, texture sizes).
- **The state task** is `mov o0, pa0 [repeat]` (one mov per 16 dwords), then
  `emitst #n [end]` with the block's exact dword count. Nothing else.

Our generator's block already has that layout. Two things were different:
- **Pointer mode** (`SGXGEN_STATE_PTR`, `SGXGEN_END_PTR`). It DMAs a pointer instead of the
  block. It came in on 11-27 against "the MTE reads o0 as an address", which turned out to be
  the microkernel's own loads through registers the state task clobbered (0030).
- **The SGX545 prologue** before the copy: a predicated `ld pa0, [pa0]` that dereferences
  the pointer. In direct mode it faults (a cache-requestor read at 0xd000).

tools/gen's `=state1` state task is now the SGX535's form, without that prologue. With
direct mode (the recipe without the two pointer flags), 2/2 runs on this branch's build:
- **The MTE takes the state:** MTE_SIG1 (0x26c) reads 0x40, and the DPM allocates
  (0x724 = 0x00020002, the stock's value at its TA).
- **Then the TA faults at 0** (BIF_INT_STAT 0x4004: the TA requestor). The clip signature
  stays 0, so no primitive gets as far as the clip.

The same build in pointer mode: MTE_SIG1 0, no DPM allocation, the TA hangs as before.

## Requestors

The EMGD register header names the SGX535's fault requestor bits (L): b1 cache, b2 TA, b3 VDM,
b4 2D, b5 PBE, b6 TSP, b7 ISP, b8 USSE/PDS, b9 host. The microkernel's clobbered loads were
b1 (cache), which fits. Earlier entries that read a b2 fault as a code fetch should be read
again with this map.

## The TA fault at 0 (C): what it isn't

It stays the same:
- **without the draw**, though then the DPM allocates nothing;
- **with the vertex secondary update first**, the stock's stream shape;
- **with 0x230 and 0x234 at 0, or at a mapped page.** On the SGX530 these are the MTE's OTPM
  CSM flush and load bases. Our 530 core still writes them from the SGX545's TA register
  table (a command word into 0x230, 0x80 here, and the render target's tail pointer into
  0x234), where the stock leaves both at 0;
- **with 0x62c and 0x634 at 0.** These are the DPM state and control table bases on the 530;
  they also come from the SGX545's render-target table, and the stock leaves them at 0;
- **with DPM_STATE_CONTEXT_ID** (0x630) written 4 then 5, the stock's value during its TA.

The TE and MTE registers otherwise match the stock's at its TA. The parameter buffer is
bigger than the stock's (0x1022 pages against 0x3dd).

## Next

What the TA writes to page 0 after the state. The DPM's free list and page table, and the
tail pointers the TE starts from, are the candidates.
