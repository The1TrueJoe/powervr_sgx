# Interleaved client arrays go into one zero-copy block

2026-11-30, a CE5300 board (SGX545), our Mesa (x86_64, glvnd), surfaceless EGL, desktop GL 2.1.
Issue #131 (Cedarview, N2600). SuperTuxKart draws from a single interleaved client array, a
36-byte `S3DVertex`. Mesa passes each attribute as its own binding, and `zc_draw` made one block
per binding, so each draw copied the same vertices into the ring four times; `memcpy` was about
15% of the game's CPU time. danilolc designed and measured the change.

**Change.** A client array now joins a block it overlaps or comes within 64 bytes of, as long as
its offset in that block stays a multiple of 4. It still joins a block of its own binding, as
before. Offsets are computed once the blocks are final. A gap is at most 64 bytes, so it lies on
pages the arrays themselves are on.

**Results.** `mesa/tests/sgx_zc_interleave` draws a grid from four client arrays in seven layouts
(interleaved, interleaved in reverse order, indexed from vertex 100, planar, planar with gaps,
a color array 2 bytes off the 4-byte grid, and two allocations). Every pixel must match the same
bytes drawn from a buffer object.

| | zero-copy | `SGX_DEBUG=nozerocopy` | blocks per client draw |
|---|---|---|---|
| dev 0fb638d0 | 7/7 | 7/7 | 4 |
| this change | 7/7 | 7/7 | 1 (2 for two allocations; 4 off the grid, by design) |

These give the same results on dev and with the change:
- piglit's vertex format and vertex array selection, 153 tests: 71 pass, 72 skip, 10 missing.
- dEQP-GLES2 `functional.vertex_arrays`: 571/571.

A Minecraft session on X (glamor) with this change and #136 ran with no GPU hangs and no kernel
messages; the game draws from interleaved client arrays.
On the reporter's N2600, Black Forest goes from 4.9 to 6.5 rendered FPS.
