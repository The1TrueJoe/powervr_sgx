# SGX530: Mesa's first frame, a glClear, every pixel right

**2026-12-02, the OMAP3630 test board, RAM only. Released clean.** It follows
[2026-12-02-1200](2026-12-02-1200-sgx530-end-of-tile-no-temps.md).

## The frame (C)

`sgx_clearcheck` (`mesa/tests`) makes an EGL pbuffer and a GLES2 context through the gallium
sgx driver. It then clears three times (green, red, and 0.2/0.4/0.6/0.8) and reads back every
pixel with `glReadPixels`. On the SGX530 the winsys builds each frame on the CPU:
- the background object;
- a zero-area object in one shared stream;
- a region header per tile;
- the DMA end-of-tile's PBE words.

It submits the frame as one host-tiled transfer.

| target | runs | result |
|---|---|---|
| 64x64 (16 tiles) | 6 (18 frames) | **4096/4096 every frame**, no timeouts |
| 64x60 | 1 (3 frames) | 3840/3840 |
| 32x128 | 1 (3 frames) | PASS |
| 100x60 (28 tiles) | 1 | skipped (over 16 tiles), no timeout |

## What was in the way: PDS program alignment (C)

Before this, every frame wrote only its first 3 to 5 tiles and timed out. The firmware command
matched the blit tool's word for word, and so did the PDS and USSE programs, all but their
addresses. Changing these did nothing:
- the clear shader's form (`phas`, `skipinv`);
- the nop's `phas`;
- the objects' depth;
- per-tile streams;
- the code windows.

The difference was the pixel event program's address: 0x...190, 16 bytes past a 64-byte
boundary. The blit tool's PDS programs all sit on 64-byte boundaries. The SGX530's 8-word data
layout comes in 16-word groups. With the PDS ring's allocations 64-byte aligned, the 64x64
frame is right every time.

## A transfer takes 16 region headers (C)

With alignment fixed, larger targets still stall:

| target | tiles | tiles written before the stall |
|---|---|---|
| 128x32, 32x128 | 16 | all (PASS) |
| 64x80 | 20 | 17 |
| 80x64 | 20 | 16 |
| 96x48 | 18 | 16 |
| 100x60 | 28 | 15 |
| 128x64 | 32 | 17-18 |

On the 128x64 target, with the header list cut:

| headers | result |
|---|---|
| tiles 0-15 | those 16 right |
| tiles 8-23 | those 16 right |
| tiles 16-31 | those 16 right |
| tiles 0-16 (17 headers) | 16 right, then a stall |
| tiles 0-19 | 17 right, then a stall |

So any 16 tiles render, and a 17th header stalls the 3D. It doesn't depend on the target's
shape or on which tiles are listed. These made no difference:
- b28 on every header, or on every 16th;
- b30 on every 16th;
- the end-of-tile attribute size at 32 or 64 (`0xa64`).

The winsys skips a frame of more than 16 tiles, with a warning, rather than hang the GPU.

## Still open

- **The 16-header limit.** Either split a frame into transfers of at most 16 tiles each, or
  find what the 3D wants after 16 headers. A header field (word 2, or a macrotile marker) or the
  microkernel's transfer setup are the candidates.
- **Draws.** Triangles through the gallium draw module come next, at 64x64.
