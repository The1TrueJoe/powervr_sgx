<!--
SPDX-License-Identifier: MIT
Copyright © 2026 Andrew Haines
-->
# OpenGL ES 3.0 on the SGX544

The SGX544 was not sold as an OpenGL ES 3.0 GPU: its vendor's driver offers OpenGL ES 2.0. Much
of what ES 3.0 asks for has no hardware on the core, so this driver reports ES 3.0 by filling those
pieces in, in the compiler (lowered in the shader) or in the driver (on the CPU, or as extra
passes). This page lists what is filled in and how, for the SGX544's USSE2 path
(`sgx_es3_544()` in `sgx_screen.c`, the backend `sgx2_compile.c`, the draw `sgx_draw544.c`). The
SGX545 reaches ES 3.0 through the shared driver's own switches (`sgx_glsl130()`, docs/GL3.md);
none of this changes it.

## What the core reports

With its ES 3.0 pieces on, the default, the SGX544 reports GLSL 1.30 for the core and ES profiles
(`SGX544_ES3_GLSL_LEVEL`). That is where the state tracker turns on what GLSL ES 3.00 needs of the
API, and Mesa then computes OpenGL ES 3.0 itself: an ES context is "OpenGL ES 3.0" with GLSL ES
3.00, four draw buffers, 256 array layers and uniform blocks, with no
`MESA_GLES_VERSION_OVERRIDE`. Desktop OpenGL stays 2.1 (the compatibility profile keeps GLSL
1.20).

A request for an ES 2.0 context gets a 3.0 one too, as Mesa gives the highest version it has, so
every ES 2.0 program runs with ES 3.0's sampling rules: cube maps are seamless and magnification
stops at a LOD of 0, not 0.5. Both are handled for ES 2.0 programs as well (below).

Switches:

- `SGX_ES3=0` or `SGX_DEBUG=noes3`: ES 2.0's feature set, as the core had before: no native
  integers unless `SGX_NATIVE_INTS` or `SGX_DEBUG=nativeints` asks, no GLSL ES 3.00, uniform
  blocks, 2D arrays, ES 3.0 texture formats, `gl_InstanceID` or transform feedback.
- `SGX_ES3_VERSION=0`: the pieces stay on but the GLSL level stays 1.20, so ES contexts are 2.0
  unless `MESA_GLES_VERSION_OVERRIDE=3.0` asks for 3.0.

## What is filled in, and where

**Integers.** The USSE2 has integer add, multiply, logic, shift and compare words, so the native
integers run on them (`sgx2_compile.c`); its test words give 1.0 where GL's booleans want ~0
(docs/porting/cores/usse2-isa.md, "test and testmask"). No 32-bit integer to float conversion is known, so `i2f` and `f2i` are
built from 16-bit halves through 2^23, and integer division is lowered (`nir_lower_idiv`, and
fixed sequences for constant divisors). With the ES 3.0 pieces on, the integers are AUTO: a GLSL
ES 3.00 program, or one that needs what only integers do, has them; a GLSL ES 1.00 program keeps
running its integers as floats (`sgx_program.c` `float_ints`).

**Flat and integer varyings.** The PDS iterates floats only, across the primitive. An integer
varying, or a flat float that must arrive bit for bit, travels as two exact 16-bit halves, each
a float row the iteration can't change, and the pixel program joins them again with integer ops
(`sgx_nir.c` `int_varying_halves`, `sgx_program.c` `split_integer`). Flat shading itself is made
by the draw, which gives a flat set the provoking vertex's value.

**Varying layout beside transform feedback.** A varying alone in its coordinate set is a texture
coordinate the PDS can sample before the shader runs, so the driver keeps varyings unpacked.
Transform feedback used to force them packed; `mesa/patches/0028` adds `max_unpacked_varyings`,
which the SGX544 sets to its pixel task's eight sets, and the linker packs only a program that
needs more.

**Several color buffers (MRT).** The end-of-tile task stores one target, so a draw into several
is a pass a buffer (`sgx_draw544_vbo`, `sgx_usse2_mrt_variant`): each written buffer is drawn by a
variant whose color is that buffer's output, and the later passes test depth EQUAL and write no
depth or stencil. Four buffers (`SGX544_RENDER_TARGETS_MAX`).

**Render target formats.**

- 32-bit word targets (R32, RG32 and RGBA32, int, uint and float) are drawn a channel a pass into
  planes of 32-bit words; the program writes the word as it is.
- R8 and RG8 targets are stored as BGRA8888 words with the missing channels masked, and sampled
  with the view's swizzle (`sgx544_tex_rt8`).
- R11G11B10F, RGB10A2 and the 16-bit integer formats are rendered as planes and converted on the
  CPU when read back (`sgx544_rt_words`).
- An sRGB BGRA8888 target has its color encoded in the program before the pack
  (`lower_srgb_output`); it is not blended.

**Texture formats.** ES 3.0's small, float, signed and integer formats are sampled through the
core's format codes where one fits (`sgx544_tex_is_es3`). RGBA32F has no four-channel 32-bit code,
so it is two F32F32 planes and each read becomes two (`lower_tex_halves`), NEAREST only, which is
all ES 3.0 asks of it. sRGB 8888 textures are kept decoded as half floats. Z32F and Z32F_S8X24
are sampled as the 24-bit depth's word.

**3D textures.** The sampler has only the 2D and cube layouts, so a volume's slices are tiles of
one 2D texture of at most 2048 x 2048 (`sgx544_tex_slice_grid`), up to 128 a side, and the program
works out the slice, the wrap and the filter between slices (`sgx_nir.c` `slice_wrap`).

**2D texture arrays.** No layer field is known in the texture words, so each layer is a 2D texture
at a layer stride, and the program builds the sample's state with the layer's address
(`lower_tex_array`). The sampler takes a 2 x 2 quad's state from its first covered pixel, so where
the layer may change inside a quad each pixel keeps its own layer. Depth arrays are compared in
the program. 256 layers, sampled only.

**Seamless cube maps.** The texture unit filters a cube within a face. In an ES 3.0 context, every
ES context now, a LINEAR cube read near an edge is three samples a level, the direction and one
just past each minor axis's edge, mixed by the edge bands' weights, with a corner's missing texel
the mean of the other three (`lower_seamless_cube544`). A quad wholly inside one face keeps the
texture unit's own sample.

**Other sampling.** Shadow compares run in the program for 2D, cube and array textures.
`textureGrad` is lowered to an explicit LOD. `texelFetch` and `textureSize` read the level's size
from driver constants, in pixel programs (not yet in a vertex program, or of a cube). An NPOT REPEAT or MIRRORED_REPEAT axis is wrapped and filtered in the
program where the sampler's own wrap is wrong.

**Uniform blocks.** Copied into the program's constants, or read from memory with the USSE2's
loads when they don't fit (`usse2_push_blocks`).

**Transform feedback.** A capture is a pass of its own (`sgx_draw544.c` `capture_draws`): a
program made from the vertex shader stores each vertex's captured outputs at addresses the draw
gives it, so the order vertices run in, or one running twice, doesn't matter. It works with the
TA/3D overlap on.

**Instancing.** `gl_InstanceID` and `gl_VertexID` come from the draw, and an instanced draw is
drawn an instance at a time. Primitive restart splits a draw on the CPU.

**Occlusion queries.** Boolean (mesa/patches 0026), counted in the ISP's visibility registers when
the kernel collects them (`sgx_vis_counters`), else by a store from every pixel.

## Not filled in yet

- `gl_FragDepth`: refused (no depth output from a pixel program is known).
- User clip distances.
- More than eight varying sets (15 or 16 varying vectors).
- Rendering into a 2D array's layers, and multisample storage.
- A blended sRGB target, `GL_FRAMEBUFFER_SRGB`.

## Tests

`mesa/tests/sgx_e3probe544.c` prints what a vertex program gives for special values (infinities,
values just under whole numbers) and what volume reads give at texel centers with each wrap and
filter. `mesa/tests/sgx_gl21_544.c`'s ES 3 cases cover transform feedback, integer and flat
varyings bit for bit, and float texels. Conformance is dEQP-GLES3's mustpass on the board.
