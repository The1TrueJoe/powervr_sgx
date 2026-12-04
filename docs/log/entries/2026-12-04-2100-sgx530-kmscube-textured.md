# SGX530: kmscube's textured mode renders: texel times colour, and the GBM map

**2026-12-04, the OMAP3630 test board, RAM only. Released clean.** It follows
[2026-12-04-1900](2026-12-04-1900-sgx530-textures.md).

`kmscube -M rgba` (a 512x512 RGBA dma-buf imported as an external texture, times the
diffuse lighting per vertex) renders right on the SGX530. It runs 60 frames with no job
timeouts, at 3.47 fps on 1280x720 KMS. An offscreen 640x480 frame shows the colour-bar
texture with the right channel order, shaded per face.

## The texel times a varying colour (C)

`c * texture2D(s, v)` (either order) is now `SGX_SHADER_FS_TEXTURE` too, with the colour's
varying.
- **The object block:** `[1.0, colour, u, v]` a vertex, vertex format 0x44 (b6 the colour;
  2026-12-01-1600). That's 26 dwords, so an object's slot is 28 now, not 24.
- **The primary program:**
  - DOUTU waits on the iterator and the texture (w0 b19 and b20);
  - DOUTI ds1[1] is the packed colour (the iterated colour's word, 0x0ec0a00f);
  - DOUTI ds1[4] is the sample (0x0c00f900);
  - then DOUTT. Two primary attributes a pixel.
- **The USE program:** `sop2 o0, pa0, pa1 [skipinv end c1=s2 c2=zero a1=s2a a2=zero]`, the
  SGX545's byte by byte multiply (ISA.md "sop2"). Its order doesn't matter, so which
  attribute lands first doesn't either.

Our assembler's SGX545 words for `or`, `limm`, `phas` and `nop` are the ones proven on the
SGX530, and `sop2` works there too. `sgx_texcheck` with `SGX_TEXCHECK_MOD=1` (each vertex
(0.5, 0.75, 1.0, 1.0)) is right within 1 a byte on every size, 3 of 3 runs.

## Two crashes on the way (C)

- **`gbm_bo_map`**, which kmscube uses to fill its texture, crashed in `dri2_map_image`.
  - GBM maps through a desktop GL context of its own, which the SGX530's screen doesn't
    create; the NULL was only asserted.
  - A GLES2 context needs the version given: with none, it's 1.0, a bad API.
  - Local Mesa patch `0003-gbm-map-gles2-context`: fall back to a GLES2 2.0 context, and
    fail the map if there is none.
- **`ht_resubmit`** (the host-tiled frame recovery) took an unused, zeroed saved frame as
  point 0's.
  - A wait on a buffer no frame has rendered yet (the GBM map's) dereferenced its NULL
    context.
  - Saved frames now match only with a context.

## No regressions (C)

- The 12 colour scenes at 64x64, 320x240 and 640x480, 2 runs each: right, no resets.
- kmscube's untextured mode: 60 frames, no timeouts, 3.62 fps.

## Open

- Mipmaps aren't sampled (level 0, `no_mipmaps`), and only one sampler a draw.
- A texture's sample combined with anything but a varying colour (a uniform, a constant,
  alpha tests, blending) still goes undrawn, with a warning.
- The coordinates' precision near texel edges on large textures (2026-12-04-1900).
