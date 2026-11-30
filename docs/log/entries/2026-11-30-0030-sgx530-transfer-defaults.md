# SGX530: the PBE transfer as the default, and where its stray pixels come from

**2026-11-30, the OMAP3630 test board, RAM only. Released clean.** It follows
[2026-11-29-2345](2026-11-29-2345-sgx530-host-triangle-every-tile.md).

## The transfer path's SGX530 defaults

`sgxtex` gains a core flag, `sgx530`. `powervr_sgx_blit` sets it for core 0x0112. Every
change is behind it, and the SGX545's words are byte-identical (`sgxtex_test`'s output
matches dev's).

| what | the SGX545 | the SGX530 |
|---|---|---|
| PBE word 1 | `(h−1) << 16 \| (w−1)` | `(h−1) << 12 \| (w−1)` |
| PBE word 2 | the pitch in b16-27, write enable b15 | b15 only |
| the pitch | in word 2 | `pitch/2 − 1`, the emits' third operand (r0) |
| the end-of-tile program | `phas`, then r0-r3, `emitpix2` ×2 | r0 the pitch, r4-r7 the words, **`emitpix1`**, then `emitpix2` with the sideband (0x204) |
| the end-of-tile task's temporaries | 4 | 8 (it uses r0-r7) |
| the background's PDS control word | 0x00030001 | 0x10030001 (`PDSTASK` 8) |
| the end-of-tile tile word | the SGX545's | the SGX535's (`-G`'s, now the default here) |
| the ptoff event's task | the emit task | `ptoff [end]` |
| the blit's built-in clear shader | `limm o0, #c` | `limm r0, #c` (below) |
| the blit's copy shader | `mov o0, pa0` | `mov r0, pa0` |

The driver already writes 0xa64 = 0x4ffe for the SGX530 (7d80f6f6, 2026-11-26). The modules
these runs loaded predate it, so they passed it with `probe_xfer=11,0x4ffe`, which writes the
same command word. The CI's `hc250` module set is built for the kernel in its own artifact, not
the board's running one ("invalid module format"). The driver default itself wasn't loaded here.

**Result (C):** `powervr_sgx_blit -c` (64x64, 16 tiles) completes with no other probe flag:
3822 to 3880 of 4096 pixels right, the rest stray (below). Before, the same clear stalled
after its first tile. About one run in five still times out after two tiles (470 pixels).

**The copy doesn't work yet**: 0 of 4096 pixels right, with the copy shader's `mov o0, pa0`
changed to `mov r0, pa0` on this core as well. Texture sampling (the copy's DOUTT) hasn't
been tried on the SGX530.

## Every host-PB image so far relied on the probe page (C)

The 11-27 finding holds: a pixel task's `limm o0, #c` makes requestor b1 read the address c,
masked to 28 bits. For our green 0xff00ff00 that's page 0x0f00f000. Every bring-up run since
11-26 mapped a page there (`probe_kpage`), filled with 0x0e900000 + 0x100·i.

**The stray words in the host-PB images of 11-29 were that page's contents:** 0x0e93c000,
0x0e93c100, 0x0e93d500 are its words 0x3c0, 0x3c1, 0x3d5. Without the page, `limm o0` faults
at 0x0f00f000.

The register bank doesn't matter for what reaches the tile: r0 or pa0 work as well as o0, and
only o0 is read as an address. So the SGX530's built-in clears now write r0.

## The stray pixels that remain (C)

With r0 (or pa0), 216 to 274 pixels of the 4096 are wrong. They're:
- in the same places inside every tile (top rows, a diagonal);
- off by a few dozen from run to run;
- values like 0xf83fffff, 0x00208200, 0x0ec10000 and 0x0f002000, which our microkernel holds
  in its own registers (a mask in `k_transfer`, the 0xa74 image, the event kicker).

So the PBE reads output slots that hold another task's register values. These don't change it:
- the pixel task's temporaries (`-t 8`);
- `PDSTASK` 4, 8 or 16, and `USETASK` 2 or 3. 12 blocks, and `USETASK` 0 with 1 block, time out;
- `DMS_CTRL` at the stock's values (0x09bf8200, 0x05208200);
- `EVENT_PIXEL_PDS_INFO`'s SD bit (0x4fff). Its PNS bit off (0x4bfe) stalls after one tile;
- `skipinv` off (`limm r0, #c [end]` stalls after a few tiles).

`limm o0` with the page mapped gave 9-16 stray pixels instead. That fits a race between the
pixel tasks' writes and the end-of-tile emits, with the b1 read slowing the pixel task down.
A test with a delay before the emits needs a looping end-of-tile program in a code object of
its own. Thirty-two `nop`s overrun the 128-byte slot.

## Next

- **The stray pixels:** the delay test, then what orders the end-of-tile emits after the
  tile's pixel tasks.
- **The copy:** a copy shader that writes r0, then texture sampling (DOUTT) on this core.
- **A design for a host-tiled 3D path:**
  [sgx530-host-tiling.md](../../porting/cores/sgx530-host-tiling.md) (for Joseph to decide on).
