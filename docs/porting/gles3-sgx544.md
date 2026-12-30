<!--
SPDX-License-Identifier: MIT
Copyright © 2026 Andrew Haines
-->
# OpenGL ES 3.0 on the SGX544: what the shared driver has, what USSE2 lacks

A survey of the SGX544's OpenGL ES 3.0 state on the `es3on` build (the `restruct` build with `es3` and
`unified` in, then the default switch below), rewritten 2026-12-23 from the code. The first survey
was of the `gles3` build (`joe1` with dev dbf0567a merged); its notes on integer varyings are kept
below. It is the starting list for the roadmap's last GLES step (GLES2, GL 2.1, GLES2 extensions,
then GLES3 with shader or software fill-ins where the hardware lacks a feature). Hardware facts are
from docs/porting (cores/usse2-isa.md, cores/sgx544-a31.md, gl21.md) and docs/ISA.md, and each
says where.

## Where things stand

- **dev on the SGX545** (USSE, the shared gallium driver and the SGX545 backend, sgx_compile.c)
  reports ES 3.0 by default and passes 44,179 of the 44,768 dEQP-GLES3 mustpass cases (docs/GL3.md,
  "ES 3.0 remaining"). The switches behind it (`glsl130`, `ubo`, `vtf`, `tex3d`, `xfb`,
  `bigvary`) all hang off `sgx_glsl130()` (sgx_screen.c).
- **The SGX544** (USSE2, its own backend sgx2_compile.c and draw sgx_draw544.c) still gets
  `SGX_DEBUG_NO_GLSL130` forced at screen creation: everything behind `sgx_glsl130()` stays off
  for it (vertex texture fetch, buffer textures, the sRGB, float and integer render
  formats of the SGX545 path, Z32F depth, 16-bit norm formats). Its own ES 3.0 pieces hang off
  `sgx_es3_544()` instead (sgx_screen.h), which is now **on by default**: `SGX_ES3` defaults to
  1, and `SGX_DEBUG=noes3` (or `SGX_ES3=0`) gives back ES 2.0's feature set exactly, native
  integers off.
- With the pieces on, the native integers default to AUTO (`SGX_NATIVE_INTS` unset): a GLSL ES
  3.00 program, or one that needs what only integers do, has them; a GLSL ES 1.00 program keeps its
  integers as floats (sgx_program.c `float_ints`). `SGX_NATIVE_INTS=0` or `1` still forces them.
- On: uniform blocks, 2D arrays (256 layers, sampled only), the ES 3.0 sampler formats,
  gl_InstanceID and gl_VertexID, transform feedback (captured by a pass, sgx_draw544.c), textureSize
  and texelFetch, `essl_feature_level` 300, four color buffers (a pass a buffer) and the 32-bit
  word render targets (R32, RG32, RGBA32 int, uint and float; a pass a channel).
- **What the context reports.** Mesa now computes OpenGL ES 3.0 itself (main/version.c,
  `compute_version_es2`): an ES context is "OpenGL ES 3.0", GLSL ES 3.00, four draw buffers and
  color attachments, 256 array layers, 12 vertex uniform blocks, with no
  `MESA_GLES_VERSION_OVERRIDE`. Desktop OpenGL stays 2.1 (the compatibility profile's GLSL level
  stays 1.20). **A request for ES 2.0 gets a 3.0 context too** (Mesa gives the highest version
  it has), so every GLES2 program runs with ES 3.0's sampling rules: cube maps are seamless (st
  turns a cube's wrap into CLAMP_TO_EDGE) and magnification stops at a LOD of 0, not 0.5. The
  SGX544 has no seamless cube filter, so the program does it (the seamless cube filter, below).
  `SGX_ES3_VERSION=0` keeps the GLSL level at 1.20, so Mesa stops at ES 2.0 again; ES 3.0 then
  needs the override, as before. On the emulator, with the defaults: the CI's 302 GLES2 cases 298
  Pass and 4 QualityWarning (the three vertex cube cases the ES 3.0 rules broke, and
  shaders.texture_functions.vertex.texturecubelod, pass), and the 1,010-case GLES2 sample as ES 2.0
  contexts gave it.

  The state tracker asks for a texture's format as a target and a sampler at once first, so a
  GLES2 program's half floats (GL_RGBA, GL_HALF_FLOAT_OES: GL_RGBA16F) took RGBA32F, the only
  float format that was both, which is two F32F32 planes sampled NEAREST
  (texture.specification.basic_texsubimage2d.rgba16f_2d failed). RGBA32F is now a target or a
  sampler, not both at once (sgx_screen.c), so it is RGBA16F again. (Refusing every word target
  with more than one word that way is too much: EXT_packed_float's check asks R11G11B10F for
  both, and Mesa drops to ES 2.0.)

### What Mesa waited for, and how each is filled in

Each of these is a format or level the state tracker checks (st_extensions.c) before it turns on
an extension ES 3.0 requires:

1. `ARB_texture_rg`: R8 and RG8 render targets. They are stored as BGRA8888 words when they can
   be rendered into (sgx_tex544.c `sgx544_tex_rt8`, the `widen8` encode: blue 0, alpha opaque), drawn
   as an 8888 target with red (and green) alone kept (`target_mask`), and sampled as BGRA8888 with
   the view's swizzle. 2D or rectangle, one sample; arrays and other R8 textures keep L8 and LA88.
   This also unblocked the R32 and RG32 integer renderbuffers dEQP's shader executor reads.
2. `OES_texture_float`: RGBA32F sampled. No four-channel F32 code is known (sgx544-a31.md), so
   it is stored as two F32F32 (0x1e) planes, R, G then B, A (`sgx544_tex_fmt.halves`,
   `sgx_tex544_plane_stride`: every layer of plane 0, then plane 1), and each read becomes two
   reads, the second with T2 a plane stride on (sgx_program.c `lower_tex_halves`). NEAREST only
   (0x1e is never filtered), which is all ES 3.0 asks of RGBA32F. **Not checked on the PC**: the
   emulator does not model T1 0x12 or 0x1e (below); the next tablet job carries a probe.
3. `ARB_depth_buffer_float`: Z32F and Z32F_S8X24 as depth buffers and samplers. The ISP and the
   ZLS keep float32 depth whatever the format (sgx544-a31.md Q1, the DF32 store), so the depth
   buffer is the 24-bit one's; the sampled copy is the 24-bit depth's word (`sgx544_tex_fmt.zf32`,
   the float clamped to [0, 1], as GL clamps it on upload, and rounded to 24 bits), unpacked and
   compared as one, the reference not clamped (ES 3.0 3.8.16: only a fixed-point depth's is;
   `SGX_SPEC_COMPARE_FLOAT_FLAG`). The 24 bits are a precision loss against GL's float.
4. `EXT_sRGB`: an sRGB BGRA8888 render target, its color encoded before the pack
   (`lower_srgb_output`, the specialization's `rt_srgb`), one sample, 2D. Blended, the blend is the
   program's (`lower_srgb_blend544`): the epilogue's sop2 would mix encoded bytes, so the program
   reads the tile's color word from o0 (in a blended draw's translucent pass o0 holds the tile's
   B, G, R, A word until the epilogue, the program's color going to pa0 meanwhile; NIR's
   `load_output`, which sgx2_compile.c unpacks into four unorm floats with `s2_tile_u8_channel`),
   decodes it, blends in linear with the draw's factors, equations and blend color, encodes the
   result, and hands the epilogue ONE and ZERO, so the pass stays translucent and a color mask's
   kept bytes still come from the tile. A blend of ONE and ZERO, and a logic op, keep the plain
   encode. Emulator: `fragment_ops.blend.fbo_srgb` 1,152 of 1,152 (the full run had 101); tablet
   (2026-12-25): 144 of a 144-case sample, with `fbo.color.blend.srgb8_alpha8_src_over` and the
   three `shared_colorbuffer.rbo_srgb8_alpha8` renders now passing, and 200 passing blend cases
   unchanged. A texture of `SRGB8_ALPHA8` as a target is still reported incomplete
   (`fbo.completeness.renderable.texture.color0.srgb8_alpha8`).
5. `EXT_packed_float`: R11G11B10F rendered as four F32 planes, a pass a plane, converted on the
   CPU when read back (the word targets' path, `sgx544_rt_words`), as RGB10A2 and the 16-bit
   integer formats are now as well. The packed-word form (one pass, the pack in the program) is
   still to write.
6. `OES_depth_texture_cube_map`: the state tracker sets it only with GLSL 1.30, so the SGX544
   with its ES 3.0 pieces reports GLSL 1.30 for the core and ES profiles (`SGX544_ES3_GLSL_LEVEL`),
   which is what tips Mesa over to ES 3.0 (above).

Depth 2D arrays are sampled now (Z24, Z24S8, Z32F, Z32F_S8X24; GL_DEPTH_COMPONENT16 gets one of them): sgx_screen.c
refused them, so the state tracker found no format and Mesa called a texel store of no
function (the crash). Each layer is put back together and compared as a 2D depth texture is.

### dEQP-GLES3 on this tree

dEQP-GLES3 runs as a batch on the tablet and, since the `emu` build a73f17d5 (the emulator's
`DRM_POWERVR_SGX_EXT_VIS_RESULTS`), on the PC's emulator too. The emulator does not model the
F32 texture codes (T1 0x12 and 0x1e, "T1 format 0x1e is not modeled yet"), nor 0x1a, 0x19 or
the 10-bit codes, so every R32F, RG32F, RGBA32F, R11G11B10F, RGB9E5 and RGB10A2 sampling case
fails there whatever the driver does; nor the sampler's NPOT quirks (the padded-size LOD and the
wrap at a period's edge, sgx_compiler.h `SGX_NPOT_*`), so the NPOT fix-ups pass there with or
without the program's correction.

On the emulator, a sample of every eighth case of the 44,768-case mustpass (5,596 cases), with the
override: **4,747 Pass**, 637 Fail, 181 NotSupported, 16 QualityWarning, 1 CompatibilityWarning,
14 Crash. By group (Pass / all): shaders.operator 810/810, shaders.matrix 331/331, ubo 294/294,
uniform_api 273/273, shaders.random 228/228, transform_feedback 141/165 (23 NotSupported),
vertex_arrays 126/126, primitive_restart 63/63, shaders.builtin_functions 109/205,
fragment_ops 253/397, texture.wrap 162/180, texture.filtering 112/141, texture.specification
88/154, fragment_out 24/118, fbo.* 100/247. The 14 crashes are all depth or depth-stencil 2D arrays
(texture.shadow.2d_array, a depth_component16 array's format and PBO cases): Mesa's texel store is
called with no store function and the process dies (open). The builtin_functions failures are
mostly the infinities (floor, trunc and the like of ±inf give NaN) and scalar or two-component
outputs (the R32UI renderbuffer, item 1 above).

### The seamless cube filter

GL's seamless filter (ES 3.0 3.8.10) takes the texels across a face's edge from the face beside
it, and at a corner, where the fourth texel is on no face, the mean of the other three. The TPU's
LINEAR sample of a cube stays within the face, CLAMP_TO_EDGE (an ES 3.0 context's cube state):
in the half-texel band along an edge it takes the edge column twice, where GL takes it once and
the column across the edge for a weight f (0 to 1/2, how far into the band). The column across is
the TPU's own LINEAR sample of the face beside at its edge, along the edge where this one is: the
direction with that minor axis pushed out to just past the major one's magnitude
(`SEAM544_EDGE_PUSH_LOG2`, 2^-12 past: the face beside is picked, its across coordinate in its edge
texel's clamped half, its along coordinate within half a texel at 4,096 texels, 1/32 at 256). The TPU picks the face
from magnitudes coarser than a float's: job-es3c's e3cube passed 2 of 50 on the tablet at 2^-16
(the default then), 48 at 2^-12 and 47 at 2^-10 (`SGX_SEAM_PUSH=n` sets 2^-n). The emulator
picks it from magnitudes cut to 14 mantissa bits, a tie going to z, then y, which gives the same 2
of 50 at 2^-16, 50 at 2^-12, and the tablet's image of `mipmap.cube.basic.linear_linear`
(`SGX_SEAMLESS=2`, 2^-16) pixel for pixel. So a level is
three samples, A at the direction, B past the first minor axis's edge and C past the second's:

    A (1 - fu)(1 - fv) + B fu (1 - fv) + C (1 - fu) fv + (A + B + C) fu fv / 3

with fu, fv each band's weight, (|q| - 1) size / 2 + 1/2 for q the direction over its major axis,
0 outside the band, and size the level's, max(floor(base size × 2^-l), 1) (`level_size`). The
program's exp2 of some negative integers is a hair short of the power of two on the tablet (2^-3,
2^-5, 2^-6 and 2^-7; not 2^-1, 2^-2 or 2^-4), which made those levels one texel narrower, so the
bands too wide: job-es3e failed GLES2 and GLES3 `mipmap.cube.basic.linear_nearest`,
`bias.linear_linear`, GLES2 `projected.linear_nearest` and `vertex.texturecubelod` so, and the
emulator, with that exp2 (the `emu-cube` build), gives the tablet's images to within 3 and
fails them too. 2^-l is now raised by 2^-20 before the floor (`LEVEL_EXP2_ROOM`): far less than a
fraction of the size can be (a multiple of 2^-l), up to 4,096 texels. Away from every edge that
is A alone. Each sample is a txl at a whole-number
level, so a LINEAR mip filter reads that level alone, and LINEAR_MIPMAP_LINEAR mixes two levels
here (six samples). Where the mag and min filters differ, a level's LOD is the level + 1/4 (past 0:
the min filter, and the NEAREST mip filter's own level) or -1 (the mag filter), the weights 0 for a
NEAREST level, and a LINEAR mip filter is cleared from the samples' state. That state is the
unit's own with T0's LINEAR mip filter cleared: the program's own (the unit's words as integers
in a texture handle) where it has native integers (GLSL ES 3.00), else the compiler's, for a read
marked `SGX_TEX_NO_MIP_LINEAR` (the compiler's in a GLSL ES 3.00 vertex program read nothing like
the texture on the emulator, GLES3 `vertex.cube.filtering.linear_mipmap_linear_nearest_*`: not
looked into). The handle alone, in a program running its integers as floats (`float_ints`, most
GLSL ES 1.00 ones), was turned into floats' and so into an address of nothing: job-es3w's tex50p faulted the
GPU six times so (`filtering.cube.linear_mipmap_linear_nearest_clamp_etc1`), and the emulator
6,120 times. Such a program then kept the TPU's own filter for that combination, which failed
dEQP-GLES2's `mipmap.cube.*.linear_linear` (a NEAREST magnifier) and the vertex
`linear_mipmap_linear_nearest_*` cases in an ES 3.0 context, on the tablet (job-es3d) as on the
emulator; with the compiler's state they pass on the emulator.

GLES 2.0 magnifies up to a LOD of 0.5 where a LINEAR magnifier sits beside a NEAREST minifier
with mipmaps, GLES 3.0 up to 0. The compiler used to read every such vertex LOD up to 0.5 as 0,
whatever the context, so an ES 3.0 context's vertex reads magnified where GL minifies
(dEQP-GLES2 and GLES3 `vertex.cube.filtering.nearest_mipmap_*_linear_*`). The rule is now the
driver's alone (`lower_es2_mag`, its units `sgx_es2_mag_unit`: an ES 2.0 context's sampler),
which a USSE2 program gets from its specialization (`sgx_usse2_spec.es2_mag`; until now only the
older vertex-variant path, which the SGX544 does not take, had it). A texture state of address 0 is never sent now: `sgx544_tex_words` refuses the unit,
and `tex_bases_fill` the program (an assertion in a debug build). (Refusing a program-made state
with a constant address 0 in the backend as well is too much: a 2D array's program is compiled so
before its address is written in, and 20 array cases of the GLES3 sample drew nothing.) A pixel program keeps the
TPU's sample where its quad is on one face and its filter inside it (the 545's fast path: the same
test), and runs the rest in a branch. No select or face basis is needed: the masks of the major
axis come from compares on |d|. The SGX545's `lower_seamless_cube` (four NEAREST taps a level, as
directions) needs a fetch the SGX544 has not got, and came to 467 instructions and 58 temporaries
for a vertex LINEAR_MIPMAP_LINEAR read (over the 64-register window); a four-sample form with no
masks (one sample an axis) came to 269.

Instructions (the emulator's compiles, the whole program) against the plain read:

| program | plain | seamless |
|---|---|---|
| vertex, `textureCubeLod`, LINEAR | 26 (10 temps) | 118 (32) |
| vertex, LINEAR_MIPMAP_NEAREST | 26 (10) | 143 (42) |
| vertex, LINEAR_MIPMAP_LINEAR | 26 (10) | 228 (56) |
| pixel, LINEAR | 38 (6) | 233 (20) |
| pixel, mag NEAREST, min LINEAR | 38 (6) | 266 (22) |
| pixel, LINEAR_MIPMAP_NEAREST | 38 (6) | 288 (26) |
| pixel, LINEAR_MIPMAP_LINEAR | 38 (6) | 468 (56) |

A pixel whose quad is on one face (most of them) runs the fast path: about 55 instructions up to
the branch, the plain read and the test. Much of the rest is the U8 texel's unpack (shift, mask,
the 2^23 trick and a scale, about 25 instructions a sample): a pixel program's cube read comes
back packed (sgx2_compile.c: "the cube's float return has not run" on the hardware). A cube read
returned as F32 would save about 20 a sample; it wants a tablet check first.

On the emulator, 675 dEQP-GLES3 cube cases (texture.filtering, vertex, mipmap, units, size,
format, shaders.texture_functions, samplers), A/B with `SGX_SEAMLESS=0`: 168 Fail or
QualityWarning become Pass, none lost.

**The TPU's own crossing (`SGX_SEAMLESS=2`, not the default yet).** With a REPEAT wrap a cube's
LINEAR tap past a face's edge reads the face across it, and a corner's tap the mean of the three
texels there: the tablet showed it in job-emuprobe-11 (2026-12-23: texturecubelod's REPEAT reads
blend across the faces, against ES 2.0's reference), and the emulator models it so (the `emu` build
sgx544_tex.c `seam_texel`). That is GL's seamless filter at no instruction. With
`SGX_SEAMLESS=2` a power-of-two cube minified and magnified LINEAR, not a depth one, is sampled
with REPEAT wraps and no program fill-in; the others (a NEAREST filter on either side, whose tap at
a face's edge REPEAT wraps to the far side of the face, and NPOT cubes, whose LINEAR taps REPEAT
reads wrongly in a mipmap) keep the program's. On the emulator that passes all the program's 490
of the 675 and three more (the sRGB8_ALPHA8 LINEAR cubes, which the program's filter leaves out),
and the 302 GLES2 CI cases as the default does. Forcing REPEAT on every cube instead lost 93 of the
675, every one a NEAREST minification. Whether the tablet's crossing passes
dEQP-GLES3's seamless checks is the tablet's to say (job-es3w step 9 runs both).

## Hand-written routines

Where the SGX544 has no hardware for a GLES3 feature, the fill-in is a short routine of our own,
written in the backend's encoder form with every constant and field named, rather than whatever the
generic compiler path happens to make of it. So far:

| routine | where | what it does | count | instead of |
|---|---|---|---|---|
| color word move | sgx2_compile.c `s2_emit_color`, `color_word` (rt_packed) | a 32-bit word target's channel to o0 as it is | 1 instruction after the value (sgx2_compile_test `packed_word_color`: `limm pa0`, `or o0`) | the 8888 path's four values and a pack, which would also have clamped and narrowed the word |
| partial color fill | sgx2_compile.c `s2_emit_color` | a color of fewer than four components gets 0 for the missing color channels and 1 for alpha before the pack | 0 extra instructions for a constant (the K file's 0 and 1) | a pack that wrote only some bytes (dEQP fragment_out rgba8 float, vec2 and vec3 failed by 0.99 in red) |
| a pass a color buffer | sgx_draw544.c `sgx_draw544_vbo`, sgx_program.c `sgx_usse2_mrt_variant` | MRT: each written buffer drawn by a variant whose color is that buffer's output; later passes depth EQUAL, no depth or stencil writes, no capture | one draw a buffer | (no second color output known when this was written; see below) |
| one clear, several buffers | sgx_draw.c `lazy_apply` (`sgxws_target.also_va`, `sgx544_eot_task_targets`) | held clears of several color buffers to one color, of one format and size and no depth buffer, done as one render whose end-of-tile task stores each tile to each buffer, a PBE emit each (as the Vulkan driver's clear-only render); `noclearstogether` a render each | one render for up to four buffers (sgx_mrtclear544 time 4: 4.0 ms a frame for 4 x 512x512, was 6.0) | a render a buffer |
| a pass a plane | sgx_draw544.c, `rt_plane` | RG32 and RGBA32 targets drawn a channel a pass into their planes, a masked channel's pass left out | one draw a channel | - |

| sRGB encode | sgx_program.c `lower_srgb_output` (USSE2: `rt_srgb`) | an sRGB 8888 target's color encoded before the pack | NIR (`nir_format_linear_to_srgb`), not yet in the encoder form; not counted | - |
| two planes a read | sgx_program.c `lower_tex_halves` | RGBA32F: two F32F32 reads, the second a plane stride on, R, G of each | two samples for one | (no four-channel F32 code) |
| integer texel | sgx_program_usse2.c `lower_int_texel` | the F32 the sampler makes of an 8-, 10- or 16-bit integer texel, back to the integer | one fma to where the low bits are the integer, then a mask, or two shifts for a signed one | a round and a float-to-integer conversion (`SGX_INT_TEXEL_FLOAT=1`): six reads a pixel at 1024 x 1024 on the tablet, RGBA8UI 345.6 ms before and 101.9 after, RGBA8I 463.6 and 134.2, RG16UI 204.2 and 81.9, RG16I 269.1 and 102.8, RGB10_A2UI 345.4 and 122.8 (mesa/tests/sgx_intbench.c) |
| integer multiply-add by a constant | sgx2_compile.c `s2_imad` | x × k + y, k below 2^16 | 1 ima32 | two ima32s, a mask and two shifts, then an add; twelve a pixel, 100.2 ms before and 68.0 after |
| 8-bit integer pack | sgx_program.c `pack_bytes544` | an R8I to RGBA8UI target's word from its channels | an ima32 and an `and` a channel | a mask, a shift and an or a channel |
| seamless cube filter | sgx_program.c `lower_seamless_cube544` (`seam544_*`) | an ES 3.0 context's LINEAR cube: per level the TPU's own LINEAR sample and one past each minor axis's edge, mixed by the edge bands' weights, a corner's missing texel the mean of three | see "The seamless cube filter" | (the TPU filters within a face) |

Still to write in this form: the sRGB encode as a fixed sequence, R11G11B10F and RGB10A2 packs into a word,
integer division and the 32-bit int/float conversions as fixed sequences, the 2D-array and large
3D texel addressing, varyings past eight sets through memory, and the transform-feedback store.

### More than one color output: a real plan now

usse2-isa.md "A third compiler (1.10, the S4) and more than one color output" (merged from
the `s4cc` build) settles the compiler side: up to eight color outputs, output i written unpacked, one
32-bit register per channel, as two moves (x,y then z,w) to output register pairs 2i and 2i+1; the
program header carries the output register span (4 × (highest + 1)) and the count of outputs
written. Routing each group of four registers to its own surface is the end-of-tile program's job,
and that emit is **not known yet**: it needs a hardware probe (an end-of-tile program with one
store per target, its source registers moved on by four each). Until it runs, the pass a buffer
above is the fill-in, and stays as the fallback.

## The table

State: **done** (works on the SGX544 now, on by default), **off** (the code has it, off for USSE2),
**partial**, **missing**. Needs: H hardware fact, C compiler, D driver. Size: S under a day, M a
few days, L a week or more.

| item | SGX545 (dev) | SGX544 state | what it needs | size | SGX544 hardware or fill-in |
|---|---|---|---|---|---|
| integer ALU (add, mul, logic, shifts, compares, min/max, selects) | done | **done**, AUTO by default (the programs that need them) | - | - | hardware: ima32, the bitwise classes; testmask gives 1.0 not ~0 (usse2-isa.md "test and testmask") |
| int/float conversions, division | done | **done** with native integers (`s2_i2f`, `s2_f2i`, nir_lower_idiv, the constant-divisor sequences) | hand-written fixed sequences (above) | M | fill-in: 16-bit halves through 2^23, no 32-bit convert form is known |
| integer and flat varyings | done | **done** with native integers (int_varying_halves, the flat-float split) | - | - | fill-in: the PDS iterates floats only; halves made and joined with 2^23 |
| GLSL ES 3.00 front end, `essl_feature_level` 300 | done | **done** (`sgx_es3_544`); the ES 3.0 context needs the override (Mesa's format checks, above) | the six formats above | M | - |
| uniform blocks | done | **done** (blocks copied into the constants, or `ld.a.d` from memory) | - | - | hardware: ld.a.d / wdf |
| gl_VertexID, gl_InstanceID | done | **done** (`vs_instanceid`) | - | - | fill-in: a draw per instance |
| instancing, divisors | done | **done** (one draw per instance) | - | - | fill-in (CPU) |
| primitive restart | done (CPU split) | **done** (emulator: 63 of 63 in the sample) | - | - | fill-in (CPU) |
| MRT (4 draw buffers) | done (a pass a buffer) | **done** as a pass a buffer (`SGX544_RENDER_TARGETS_MAX` 4; `nomrt`/`noes3` one) | H: the end-of-tile emit per target, for one pass (above) | M | compiler side known (usse2-isa.md, the S4 section); EOT emit unknown |
| float, half-float and integer render targets | done (shader packing, planes) | **partial**: 32-bit words (R32, RG32, RGBA32, int/uint/float) **done**, a pass a plane; 16-bit int, RGB10A2 and R11G11B10F as a plane a channel, converted on the CPU when read back; 8-bit int **done** in one pass, a word of R, G, B, A bytes (`sgx544_rt_bytes`); a pass loads its own plane back. RGB10A2 is never blended (`fbo.color.blend.rgb10_a2_src_over`, the `shared_colorbuffer` cases) | D+C: RGB10A2 and R11G11B10F packed in one pass | M | fill-in |
| sRGB render targets, `GL_FRAMEBUFFER_SRGB` | done (lower_srgb_output) | **done** for a BGRA8888 sRGB target (EXT_sRGB; the encode in NIR), blended in the program in linear (`lower_srgb_blend544`, the tile read from o0); `GL_FRAMEBUFFER_SRGB` off; a texture of SRGB8_ALPHA8 is not renderable yet | C: the encode as a fixed sequence | S | fill-in (shader encode and blend) |
| sRGB, float, snorm, integer, 2_10_10_10 sampling formats | done | **done** (`sgx544_tex_is_es3`; sRGB as half floats, so the filter sees linear values, for a texture st may render into in its sampled copy (`sgx544_tex_copy_half`), but one the GPU rendered into is read in place and decoded after the filter; EAC R11 and RG11, st's 16-bit norm, as UNORM16 and, signed, half floats; RGBA32F as two F32F32 planes, 2D, arrays, 3D slices and the cube's level-0 copy; 32-bit integers as their bits in F32 and F32F32, RGBA32I/UI as two F32F32 planes; RGBA16I/UI as two UNORM16X2 planes; see "Integer and planar textures" below) | none | none | format codes per gl21.md and the sgx_fmt544 table |
| 3D textures ≥ 256 | done (256) | **done**: 256 a side, slices as tiles of a 2D texture of at most 4096 x 4096, or of two; in vertex programs too, with texelFetch and offsets (`sgx_lower_slices`; "3D textures of 256 texels") | none | none | fill-in |
| 2D texture arrays | done (256 layers) | **done** sampled, 256 layers, depth arrays too (compared in the program); NPOT repeat and mirror take the program's wrap and LOD fix as 2D does, in the FLAT form (FULL for two axes minified LINEAR_MIPMAP_LINEAR), not BAND: the sampler takes a 2 x 2's state from its first covered pixel, and BAND's branch kept the reads from getting the 2 x 2's four layers (job-es3c/es3f e3arr's two MIRROR fails; `spec_npot_wrap`); **not** rendered into | D: layers as targets | M | fill-in (layers as tiles) |
| texelFetch, textureSize | done | **done** in pixel programs and, of 2D, 3D and 2D arrays, vertex programs; refused of a cube | C+D | M | fill-in (driver constants) |
| textureLod / textureGrad / Offset | done | **done** for 2D (grad lowered to LOD) | - | - | hardware: smp lod and grad forms |
| shadow samplers | done | **done** for 2D, cube and 2D arrays, Z32F's reference unclamped | - | - | fill-in |
| seamless cube maps (ES 3.0 rules, every ES context now) | done (`seamless`) | **done** in the program (`lower_seamless_cube544`), vertex and pixel programs, from the base level; not textureGrad, a depth or planar view, or a view from a later BASE_LEVEL | none | none | fill-in |
| Z32F, Z32F_S8X24 | done | **done** as the 24-bit depth's sampled word (24-bit precision) | D: an F32 (0x12) sampled copy for full precision | S | the ZLS keeps DF32 |
| sampler objects | done (st) | **done** | - | - | - |
| transform feedback | done (vertex stores) | **done** (a capture pass; emulator 141 of 165 in the sample, 23 NotSupported) | - | - | hardware: per-vertex stores |
| occlusion queries (boolean) | done | **done** when the kernel collects the ISP's results; more than eight in a frame split the render (the SGX544's draw has no store for a spilled query, sgx_state.c `vis_reg`) | - | - | hardware |
| `MAX_SAMPLES` ≥ 4, multisample renderbuffers | done | **done** at 4x (2 is 4), resolved by the end-of-tile emit, with the module's `sgx544_msaa` (on by default since 2026-12-26); see "Multisampled framebuffers". Not: 4x lines as GL's rectangles, samples kept unresolved in memory | D: storing unresolved samples | M | hardware 4x tiles |
| 15 or 16 varying vectors | done (`bigvary`) | **done**, 16: past the eight sets through memory (`sgx_vary_mem`, "Varyings past the eight sets") | none | none | fill-in: vertex stores, pixel loads |
| gl_FragDepth, GL_EXT_frag_depth | done | **done**: `depthf` in the kill's place, the draw in pass type 5 (see "Writing the pixel's depth") | - | - | hardware (`depthf`, A31 2026-12-27) |
| user clip distances | done | **missing** | C: lower to a discard | S | fill-in |
| `?:` on floats (bcsel / fcsel) | done | **done** with native integers (AUTO for ES 3.00); missing for float-int programs | - | S | fill-in: `s2_select_mask` |
| 16-bit (mediump) ALU | done | **missing** outside the samples | H+C | L | hardware, partly decoded |
| indexed uniform arrays | done | **done** (uniform ladder or memory) | - | - | fill-in |
| pack/unpack (half, snorm, unorm 2x16) | done | **done** with native integers; the vertex unpacksnorm/unorm2x16 cases fail on the emulator | C | S | fill-in |

### Multisampled framebuffers (2026-12-26)

**How it works.** A renderbuffer of 2 or 4 samples is a 4x target (2 asks for at least 2, and the
stock driver gives 2 the 4x state too). Its render runs at 4x as sgx544-a31.md "Multisampling (4x)"
describes: 16 x 16 pixel tiles, 2 x 2 samples a pixel at the positions 0x0250 and 0x04c8 give, depth
and stencil kept per sample in the ZLS buffer (twice the width and height), and the color resolved
by the end-of-tile emit (b22 of its low word), so the color buffer in memory holds one resolved
color a pixel. The kernel builds that state for an RT dataset of 4 samples (pvrsgx_transfer.c:
0x042c b1, 0x04dc b3, the sample positions, the ZLS stride); a one-sample render is not changed.
glBlitFramebuffer from such a buffer is therefore a copy of one-sample memory (sgx_state.c
`sgx_blit_resolve_gpu`), at any scale or format the blitter draws. Depth and stencil blits out of
it read sample 0 on the CPU (`sgx_blit_zs`), which is what ES 3.0 allows for a resolve of depth.

The module's `sgx544_msaa` has been on by default since 2026-12-26 (it was off until it had run).
Mesa offers 4 samples only when the kernel does (`rt_max_samples`), so with the parameter at 0
`GL_MAX_SAMPLES` is 1 and the ES 3.0 multisample cases fail as they did before.

**What changed on 2026-12-26.**

- `sgx544_msaa` on by default (drm/powervr_sgx/pvrsgx_transfer.c).
- SRGB8_ALPHA8 at 4x (sgx_screen.c): ES 3.0 asks every non-integer color format for every count
  up to `GL_MAX_SAMPLES`. The encode is in the program and the resolve averages the stored bytes,
  so an edge pixel is the mean of the encoded values, not of the linear ones; dEQP's
  fbo.msaa.{2,4}_samples.srgb8_alpha8 pass that way.
- A blit that writes all of a one-level texture which nothing rendered yet goes on the GPU
  (`blit_dst_ok`, `blit_covers_dst`). Before, such a texture was refused for fear of the layout
  of its earlier contents, and every resolve into a fresh renderbuffer went through the CPU: about
  100 ms a frame at 1024 x 1024 on the tablet, reading the source back from write-combined memory.
- Same-size blits take a program of our own (`blit_fs544`): u_blitter reads them with
  texelFetch, whose program here has a 24-register window, and it took 29 ms for 1024 x 1024 on
  the S4 and 47 ms on the tablet; a plain read at the texel's center takes 3.0 ms on the S4, little
  more than a clear and a quad of the destination (2.6 ms). `SGX_BLIT_TEX544=0` gives u_blitter's
  own program back. Every same-size GPU blit on the SGX544 gains, not only resolves.

**dEQP-GLES3.** Of the 165 cases the 2026-12-26 rerun classed as MSAA (runs-2026-12-26/msaa), 164
pass on both the tablet and the S4. The one left, fbo.completeness.samples.rbo0_tex_none, is not a
multisample case: its second color attachment is an RGB565 texture, which is not renderable here
(fbo.completeness.renderable.texture.color0.rgb565 fails the same way). Of 824 other cases whose
names touch multisampling, blits or internal-format queries, 32 that were NotSupported pass now (the 16
multisample.fbo_4_samples cases, 9 of rasterization.fbo.rbo_multisample_4 and 7 of
fbo.completeness.samples), and the two srgb8_alpha8 cases with them; one that was NotSupported
and one that passed fail (the lines, below).

**Not done, and why.**

- **4x lines.** rasterization.fbo.rbo_multisample_4.primitives.lines and
  rbo_multisample_max.primitives.lines fail with one wrong pixel an iteration (the second was a pass
  only while `GL_MAX_SAMPLES` was 1). The wrong pixel is past a line's end: at 4x the hardware's
  line covers samples about half a pixel beyond each end point (with the end point snapped to the
  4 subpixel bits), where GL's multisampled line is a rectangle that stops at the end points. No
  state for a line's ends is known. Drawing such lines as two triangles needs both end points in
  one vertex program run, which the driver does not have.
- **Unresolved samples in memory.** Nothing known stores the four samples of a pixel to memory, so a
  4x color buffer holds the resolved pixels only. ES 3.0 never reads samples one by one (no
  multisample textures before ES 3.1), so nothing in ES 3.0 needs it. A render that is split (a
  flush in the middle of a frame) loads the resolved color back into all four samples of each
  pixel, so an edge drawn before the split and covered again after it loses its partial coverage.
  Depth and stencil keep every sample across the split.
- **8 samples**, float formats at 4x (no `EXT_color_buffer_float`) and multiview stay
  NotSupported. The default framebuffer has no 4x pbuffer config, so
  multisample.default_framebuffer.* stays NotSupported.
- **Alpha to coverage and sample coverage** are still whole pixels in a 2 x 2 pattern
  (`lower_coverage`, gl21.md), not samples; the dEQP cases on 4x FBOs pass with that.

**The cost** (sgx_msfbo_es3 cost: a clear, 8 full quads with depth and the resolve blit, waited
for; runs-2026-12-26/msaa). At 1024 x 1024 on the S4 a 4x frame with its depth stored takes
19.9 ms against 8.0 ms at 1x (2.5 times), 12.0 ms with the depth invalidated before the resolve,
and 8.8 ms without depth (1.5 times). Without the resolve the render alone is 16.4 ms at 4x
against 5.0 ms (3.3 times), 8.4 ms with depth invalidated and 5.6 ms without depth. So of what 4x
adds, most is the per-sample depth: its store (16 MiB a frame at 1024) and its test. An application
that invalidates its depth before the resolve, as ES 3.0 lets it, saves the store.
On the tablet (MP2, 300 MHz) the same frame is 32.1 ms at 4x against 13.8 ms at 1x with the depth
stored, 20.1 against 10.3 ms with it invalidated and 13.0 against 8.8 ms without depth; before the
two blit changes the 4x frame with its depth stored took 134 ms there, nearly all of it the resolve.

### Integer and planar textures (2026-12-25)

The full dEQP-GLES3 run failed 154 `texture.units` cases and took five GPU page faults (lists
m548 to m550). Two causes:

1. **The cube's level-0 copy of a planar texture.** A cube with mip levels sampled without a
   mip filter reads `cube0`, a copy of level 0 (`sgx_tex544_cube0`). For RGBA32F (and RGB32F,
   stored as it) the program reads a second plane at `sgx_tex544_plane_stride` past the first,
   but the copy held plane 0 only and was sized for it, so the second read went past the buffer
   into an unmapped page. The copy now holds every plane at the same stride the program uses.
   Every failing case of the three faulting lists had such a cube; the emulator, with the F32
   codes modeled, took 50,688 texture-fetch faults on the 200 cases before and none after.
2. **No sampler format for 32-bit and four-channel 16-bit integers.** R32I/UI, RG32I/UI,
   RGBA32I/UI (and RGB32I/UI, stored as RGBA32) and RGBA16I/UI (RGB16I/UI) had no SGX544 format,
   so the texture got none and every program sampling it was refused; the more units a case
   draws with, the likelier it holds one. Codes 0x12 and 0x1e return every bit as written
   (sgx544-a31.md), so the 32-bit integers are sampled as F32 and F32F32, the bits passed
   through (`SGX544_INT_TEXEL_W32`), RGBA32 as two planes like RGBA32F; RGBA16I/UI is two
   UNORM16X2 planes, each read made an integer as the two-channel 16-bit formats are
   (`SGX544_TEX_HALVES_RGBA16`). 3D textures with planes now lay each plane's slices out in
   turn (`sgx_tex544_plane_stride`'s slice case).

A program may also take up to 128 dependent reads (`S2_DEP_READS_MAX`, was 32, then 64): eight
`all_units` cases read more than 32, and `only_2d_array` more than 64. Those ten compile now, but in
longer than dEQP's watchdog waits on the A7s: `.0` passes with the watchdog off.

Tablet (2026-12-25): the 200 `texture.units` cases 174 pass (46 before), no GPU errors. Three
more (`all_units.only_3d.0` and `.2`, `all_units.mixed.9`) pass with dEQP's watchdog off: their
draw takes about 34 s of compiling on the A7s, past the watchdog's interval. Of the other 23, ten
(`all_units.only_2d_array.*`) still read more than 64 times; six hold a four-channel 16-bit
integer texture in a 16-unit program and pass on the emulator (smaller programs with those
textures pass on the tablet: `texture.specification` 164 of 209 integer cases, as on the
emulator); seven hold formats the emulator does not model (0x0e, 0x19, 0x1a). `texture.format`
for the 32-bit and 16-bit integer and 32-bit float formats: 159 of 172 (68 before); the 13 left
are the 2D two- and four-channel 16-bit integers and failed before too (2D `rg16i` as well),
like the 2D `texstorage2d` mipmapped cases. 300 passing texture, shader and fragment output
cases still pass.

### Packed targets, levels, flat copies and compile time (2026-12-27)

A rerun of the 324 cases still not known to pass gave 93 failures on the `unified` build 3fd25d620.
65 of them pass now, and of 781 cases that were NotSupported for want of a target format 705 do.

- **Targets of one packed word a pass.** RGB10_A2, R11G11B10F, R16F, RG16F and RGBA16F (two
  words, so two passes) are stored as their own texels, packed by the pixel program
  (`lower_packed_output544`, `enum sgx544_rt_packing`). The program blends and masks too, from
  the tile's word (`load_output`); a destination alpha factor on RGBA16F's red and green is in
  the other word, which the pass samples. `EXT_color_buffer_float` and `_half_float` follow. The
  four-plane form of R11G11B10F (item 5 above) is gone. RGB565, RGB5_A1, RGBA4 and
  SRGB8_ALPHA8 textures are rendered through a BGRA8888 twin (`sgx_rt8_format`); 3D and 2D array
  layers and R8 and RG8 cube faces through the 2D stand-in that volumes had (`sgx_tex_layer_rt`).
- **Last level and base level** in the texture words (sgx544-a31.md round 45), for the cube
  mipmaps with LOD clamps or a base or max level, and the 2D max_level cases.
- **A flat and a smooth output of one attribute.** The flat one was made of zeros: the vertex
  program's copy of the attribute (`copy_flat_inputs`) had no vertex element and the SGX544's
  draw did not look at `flat_copy`. Any program with both was drawn wrong
  (mesa/tests/sgx_flatmix.c); in dEQP only vertex pack and unpackHalf2x16 showed it.
- **A rendered float depth read back** as 24-bit integers (`zls_read_rows`): the depth32f blits.
- **Compile time.** The scheduler and the copy coalescer walked the whole program for every word
  or copy. They go through lists by register now, with the same code out. dEQP's
  `texture.units.all_units.only_2d_array.1` (10,815 words) takes 15 s on the tablet, where it took
  36 s; all eleven cases that hit dEQP's watchdog pass with it on. What is left is the scheduler's
  own search, repeated for up to four tries of a program (about 0.6 s for a program of 1,000
  words); trying less would change programs and needs its own A/B.

**Not done, and why.**

- (gl_FragDepth was here; done since, "Writing the pixel's depth".)
- **sRGB R8 and RG8** (`EXT_texture_sRGB_R8`, `EXT_texture_sRGB_RG8`): done since (2026-12-28), sampled
  only, as OpenGL ES has them. The CPU copy keeps the texel decoded as four half floats (R, G, 0, 1),
  so the TPU filters linear values, as for SRGB8_ALPHA8 (`sgx544_tex_srgb_half`,
  `SGX544_SRGB_HALF_R`/`_RG`); st binds the texture as a target all the same, so the resource drops
  that bind (`sgx_resource_create`). dEQP texture.format.sized and texture.filtering's 64 cases pass.
- **Separate depth and stencil buffers** (12) stay NotSupported; ES 3.0 does not ask for them.
- **`KHR_blend_equation_advanced`** (2026-12-28): the pipe cap `fbfetch` is 1, so st lowers an
  advanced equation into the program, which reads the tile's color (`load_output` of
  `__blend_fb_fetch`). On the SGX544 that read is o0 in a translucent pass, as `lower_srgb_blend544`
  reads it: the draw is translucent (`fetches_tile544`), and with no other blend the epilogue keeps
  the program's color (ONE, ZERO). One color output only, so not `EXT_shader_framebuffer_fetch`
  (st wants it for every target); not coherent. `SGX_DEBUG=noadvblend` turns it off. The 12
  draw_buffers_indexed and indexed state cases that needed it pass on the A31.

### Varyings past the eight sets (2026-12-27)

ES 3.0 asks for 15 vectors of varyings; a pixel task iterates eight sets of four components. What a
program has past them goes through memory, as on the SGX545 (GL3.md, "Varyings past the ten sets"),
but nothing here interpolates or keeps a primitive's vertices together, so the draw is made a list:

- `spill_varyings544` (sgx_program.c) puts as few varyings into memory as let the rest fit: the flat ones
  first, then smooth ones no sample takes its coordinate from. A program that fits is as before.
- The draw is expanded on the CPU (`draw_flat`), and each vertex has one attribute more: its record's
  address, with the corner it is (0, the provoking one, to 2) in the two low bits.
- The vertex program stores the varyings in its record and writes one more smooth varying,
  `sgx_ov`: the record's place in the window as two digits of 8 bits, and the weights of the corners 1
  and 2. A place in one number of 16 bits came out one off on lines far past the view
  (usse2-isa.md "The add's rounding").
- The pixel program makes the address of the place, loads the three corners' values P, A and B
  (a line's two, a point's one, a flat varying's one) and works out P + a (A - P) + b (B - P); the
  weights are iterated with perspective, so this is too. The address is masked to
  the window: no pixel reads outside it whatever it iterates.
- The window is 4 MiB a context at a fixed address (sgx_vary_mem544.c), 16 segments, each used again when the last
  render that read it is done.

A smooth vec4 in memory is six loads of two dwords a pixel. What that costs, `sgx_varymem544 time`: 2,048 triangles over
512 x 512, both cores at 300 MHz, the program adding up its vec4s, with
`SGX_COMPILER_DEBUG2=novarysum` (the compiler otherwise adds most of them in the vertex program, and
fifteen take 34.1 ms):

| vec4s | in memory | ms a frame |
|---|---|---|
| 8 | 0 | 7.7 (the same before this) |
| 9 | 2 | 21.5 |
| 10 | 3 | 25.7 |
| 12 | 5 | 34.1 |
| 15 | 8 | 47.6 |

The first over the eighth moves two, since `sgx_ov` takes a set itself. A program with no more than eight sets has
no word more and no list made of its draw.

An int that is flat and iterated (as its 16-bit halves) is still off by one in places on lines that reach far past
the view: 402 of 22,149 pixels in the worst of `sgx_varymem544 check 2 800 4`, 4 of 65,536 for
triangles.

### 3D textures of 256 texels (2026-12-27)

A 256 x 256 x 256 texture's slices, a gutter around each, do not fit the sampler's 4096 x 4096. A
texture with no room in one image gets two of the same size, its pages (`sgx_slices.pages`), each
with every level's tiles: 128 MiB for 256 cubed in RGBA8, where the texels are 64. A read is one of each page,
the second's address the 2D array lowering's, and a pick between the two. The slice could choose the address
instead, but the sampler takes the state once a 2 x 2, and the array lowering's way round that is
four reads and is wrong where the slice is no affine function of the pixel
(37,888 of 2,359,296 pixels in `sgx_tex3d544`, none with the two reads). What fits one image is read as before.

### Writing the pixel's depth (2026-12-27)

`gl_FragDepth`, GLES2's `gl_FragDepthEXT` (`GL_EXT_frag_depth` is advertised now) and Vulkan's
`FragDepth` go through `depthf` (usse2-isa.md, "Writing pixel depth"): the pixel program is a two-phase
one like a discard's, with `depthf pa, sa, sa+1 [end]` where the kill's `atst8` goes. The compiler
(`s2_emit_depth`) copies the depth into a pa register of its own, past the color's, before the color
is packed; NIR clamps it to [0, 1] first (`clamp_depth_instr`, sgx_nir.c, after the I/O is lowered), as
the depth unit wraps a value over 1.0. A program that also discards puts the discard's keep test in p1
and predicates the `depthf` on it: a false predicate kills the pixel, depth and color, as `atst8`'s
does, so one word does both. The drivers draw such a program in pass type 5
(`SGXWS_PASS_TYPE_VAL_DEPTH_FEEDBACK`; 4 behaves the same on the A31). Lines and points of a
depth-writing program are refused, as a discarding one's are, and a depth write with blending is a
loud refusal (its pass type is not known).

Checked on the A31: `sgx_fdepth544 check 16|24|32f` reads the depth back through a depth texture after
each draw (ramps, a varying, a constant, a clamped ramp, a discard): exact to the readback's 16-bit
step, and a later draw tests against the written depth. dEQP-GLES3 `shaders.fragdepth.*` and
`fbo.depth.*` (with the ten clamp cases) 34 of 34; GLES2 `depth_range.*` 32 of 32; Vulkan
`renderpasses.renderpass1.depth_stencil_write_conditions.depth_*` 12 pass (24 NotSupported:
demote and terminate); `glsl.builtin_var.fragdepth.*` is NotSupported (it asks for
fragmentStoresAndAtomics). The emulator does not run `depthf` yet.

What it costs, `sgx_fdepth544 time`: full-screen 512 x 512 quads, 24-bit depth, LEQUAL, both cores at
the installed clock:

| program | 1 quad | 8 quads |
|---|---|---|
| flat color | 1.23 ms | 1.35 ms |
| `gl_FragDepth = gl_FragCoord.z` | 2.31 ms | 11.24 ms |
| a discard that never fires | 2.57 ms | 15.05 ms |

A depth-writing draw loses the hidden-surface removal as a discarding one does (every layer is
shaded), and here costs less than the discard (one feedback word, no test).

### Checks on the PC (2026-12-23)

The emulator CI's 302 GLES2 cases with the defaults (ES 3.0 pieces on): all 302 as expected.
sgx2_compile_test: 807 tests, 806 pass; `texture_computed_coordinate_is_a_dependent_read` fails in
a gcc build of the compiler and passes in the clang build (the `restruct` build's native build passes
all 806 of its tests); the same test fails with this branch's compiler changes taken out, so it is
the build, not them.

## What `gles3` adds, and why these two

1. **Integer varyings on USSE2** (sgx_nir.c `int_varying_halves`, ported from `es3`,
   where it passed `sgx_gl21_544 intvary` on the tablet). Every GLSL ES 3.00 program with
   an integer varying was refused, and every program dEQP-GLES3 runs through its shader executor
   carries its integer results that way, so it unblocks the most. It is compiler-only, checkable
   on the PC, and only reachable with the native integers.
2. **The flat-float split on USSE2** (sgx_program.c `split_integer`): with every program's
   native integers, a highp flat float travels as two 16-bit rows again, as dev does, so NaN
   payloads, denormals and infinities come through. The `joe1` build turned it off because the backend
   had no form for a split varying; item 1 is that form.

Both run only with `SGX_NATIVE_INTS=1` (or `SGX_DEBUG=nativeints`), which is off by default, so
GLES2's output is unchanged (the PC suites below). Checks: sgx2_compile_test `split_*` and
`narrow_int_varying_one_row`; `sgx_gl21_544 intvary` and `flatbits` taken over the fake GPU; and
the 58 dEQP-GLES3 `shaders.linkage.varying.{basic_types,interpolation,struct,usage}` and
`rasterization.flatshading` cases over the fake GPU, one a process, with `SGX_NATIVE_INTS=1`: 41
taken before (the 17 integer ones refused), 58 after.

The PC suites are as on `joe1` (meson `--suite sgx` 20 of 20, iregs, pareuse and depwrap 0
disagree, levels 0 of 120 wrong, f16src pass, depthin 1070 of 1070, umem and varyfit the same
lines, gl21 refusals 62 of 62). With `SGX_NATIVE_INTS=1` the 62 gl21 cases are 60 taken against
`joe1`'s 61: `grad` is refused on both (a uniform component past the constant buffer), and
`varyfitinterp` is the flat-float split's cost: its flat outputs take a second row each, and the
fragment program then reads more than the pixel task's eight sets. Letting the narrowing layout
drop the split was not enough to fit it; a flat float that only needs to compare equal could keep
one row when the sets run out (open).

## Next

1. The seamless filter on the tablet, and a cube read's F32 return in pixel programs (fewer
   instructions); textureGrad and a later BASE_LEVEL through it.
2. The packed-word targets: R11G11B10F and RGB10A2 in one pass with the pack in the program,
   and the sRGB encode, as fixed sequences with instruction counts.
3. RGBA32F and Z32F's F32 copy checked on the tablet (the emulator models neither code).
4. The end-of-tile probe for more than one color output (the S4 section's plan), then MRT in
   one pass.
5. The infinities in floor, trunc and the like; vertex unpackSnorm/Unorm2x16.
