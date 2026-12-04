# BGRA8 vertex colors stay on zero-copy

2026-11-29, a CE5300 board (SGX545 rev 1014), our Mesa (x86_64, glvnd), surfaceless EGL,
desktop GL 2.1. Issue #102 (Cedarview, N2600): SuperTuxKart is CPU-bound at 27-29 FPS on Cocoa
Temple. Irrlicht sends its vertex colors as `GL_BGRA` unsigned bytes
(`PIPE_FORMAT_B8G8R8A8_UNORM`). `vtx_format()` didn't know that format, so every such draw left
zero-copy and the gather converted each vertex on the CPU, the color through
`util_format_unpack_rgba`.

**Change.** `SGX_VF_BGRA8_4` is `SGX_VF_UNORM8_4` with bytes 0 and 2 swapped: the vertex shader
unpacks it with the same `pck.f32.u8 [scale]`, from byte `2 - k` for x and z. `vtx_format()` maps
B8G8R8A8_UNORM to it (4 bytes). The gather, for draws that still take it, unpacks BGRA8 directly:
`fetch_range` beside RGBA8, and `fetch_vertex` (the per-index path).

**Results.** `mesa/tests/sgx_bgra_vertex` draws a quad with four colored corners from an
S3DVertex-shaped 36-byte vertex. It uses fixed function, a GLSL program, and programs that read
only z and x, or only z. It draws from client arrays and from a VBO, with glDrawArrays and
glDrawElements, and compares each draw with the same draw using float colors.

| | zero-copy | `SGX_DEBUG=nozerocopy` | zero-copy draws (of 24) |
|---|---|---|---|
| dev fdc758b8 | 12/12 | 12/12 | 12 (only the float draws) |
| this change | 12/12 | 12/12 | 24 |

In all four runs every case matches its float draw, each byte within 1. The vertex
shader's unpack for RGBA8 and SSCALED16 was rearranged too, and these tests give the same results
on dev and with the change:

- piglit, 153 vertex format and vertex array tests (`ext_vertex_array_bgra`, `draw-vertices`,
  `attribs` and others): 71 pass, 72 skip, 10 missing, no failures.
- dEQP-GLES2 `functional.vertex_arrays`: 571 of 571 pass.

On the reporter's N2600, Cocoa Temple goes from 29.3 / 27.5 FPS to 39.4 / 42.2 FPS.
