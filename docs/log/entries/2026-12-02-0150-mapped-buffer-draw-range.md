# A still-mapped vertex buffer is copied only where a draw reads it

2026-12-02, a CE5300 board (SGX545), our Mesa (x86_64, glvnd), surfaceless EGL, desktop GL 2.1.
Issue #72 (Cedarview, N2600): Counter-Strike: Source ran at 2.5-4 FPS. Thread CPU time was
about equal to wall time, `ms: draw` was 1,800-2,000 per 2 s window, and flush+wait was 2-4 ms.
The GPU sat idle while each draw cost 1-4 ms of CPU.

**Cause.** A resident zero-copy draw (16-bit indices in a buffer, every vertex buffer in
device memory) asked `sgx_buffer_vbo` for each vertex buffer from its binding to the end of
the buffer. While a buffer has a write map open, `sgx_buffer_vbo` copies its CPU copy into its
device copy, so each draw copied that whole range. A persistent map stays open for good.
Mesa exposes `GL_ARB_buffer_storage`, and Source maps its dynamic vertex buffer once, so every
small draw copied megabytes into write-combined memory. The log's "vertices" count fits: 486
draws × 65,536 (the resident path's stats count) is exactly the 31,457,304 in the menu windows.

**Change.** When any vertex buffer of a resident draw has an open write map, the draw scans
its indices for the lowest and highest vertex and copies only those. It scans the indices
themselves, not `glDrawRangeElements`' start and end, so a wrong range from the app cannot
leave stale vertices. A buffer read by several fetches (an interleaved vertex) is copied once,
for the union of their bytes. Draws from buffers with no open map are unchanged. The stats line
now shows `zero-copy draws N (K KB copied from mapped buffers)`.

**Results.** `mesa/tests/sgx_sharedvbo` uses a 65,536-vertex ring (48-byte vertices, 3 MiB).
Each frame is 500 `glDrawRangeElements` calls of 40 vertices, each drawn right after its
vertices are written. CPU time per draw call:

| buffer written by | dev 34a3c7dc | this change |
|---|---|---|
| persistent coherent map (`-m persist`, Source's way) | 8,446 us (0.2 FPS) | 32 us (52 FPS) |
| `glMapBufferRange` unsynchronized each draw (`-m map`) | 36 us (47 FPS) | 38 us (46 FPS) |
| `glBufferData` once (`-m static`) | 16 us (92 FPS) | 17 us (89 FPS) |

The bytes copied per draw are 1,908, which is the draw's 40 vertices. Before the per-buffer
merge they were 5,652 (one copy per attribute). The test's pixel check, which rewrites
vertices in place and draws them, passes on both builds. dEQP-GLES2 `functional.buffer`,
`vertex_arrays`, `draw` and `implementation_limits` (737 cases) give 735 passes and the same
two known fails (`draw_elements.points.*`) on dev and with the change.
