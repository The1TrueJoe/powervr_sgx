# OpenGL ES 3.0, OpenGL 3.0, 3.1 and 3.2 on the SGX545: what the hardware does

The first target is OpenGL ES 3.0, then desktop GL 3.1 (decision, 2026-11-16:
Firefox's hardware WebRender and Chromium's GPU process need ES ≥ 3.0 or
desktop GL ≥ 3.2, and GL 3.1 reaches neither; see "OpenGL ES 3.0"). 3.2 is
not planned: a probe of the hardware (H10) found adjacency primitives but no
geometry-shader stage, so geometry shaders would run as extra GPU passes (see
"GL 3.2" and "Verdict").

For each feature that GL 3.0, 3.1 and 3.2 add, this says whether the SGX545
does it in hardware, what the driver does if it doesn't, the evidence for
both, and the test that would settle what is open. The verdict and the order
of work are at the end. The compiler's side of the same features (integer
ALU, texelFetch, UBO loads, gl_InstanceID) is in `COMPILER-GL3.md`; this
document covers the hardware capability, the state and the resources.

## How each fact is established

The tags of `STATE.md` and `TEX.md`, plus two kinds of second-hand evidence:

- **hardware**: confirmed on a CE5300 board (replay, native run, or `hwt_*`
  black-box test), with the output checked.
- **hardware, open driver**: the open driver does it and runs on the board.
- **capture**: seen in the DDK's captured output.
- **listed**: an implementation of this core claims it, but nothing here
  shows how it is done. Two lists are used:
  - *ICD*: Intel's Windows GL 3.0 driver for this core (`ig4icd32.dll`
    8.14.10.2117), as reported by a public capability survey: GL 3.0, GLSL
    1.30, `MAX_DRAW_BUFFERS` 8, `MAX_SAMPLES` 4, `MAX_ARRAY_TEXTURE_LAYERS`
    256, transform feedback 4 separate attributes × 4 components or 64
    interleaved, 16 vertex texture units, 6 clip planes, `MAX_3D_TEXTURE_SIZE`
    256, texture size 8192, renderbuffer size 2048. Its extension string has
    `ARB_draw_buffers`, `ARB_texture_float`, `ARB_color_buffer_float`,
    `ARB_half_float_pixel`, `ARB_framebuffer_object`,
    `EXT_framebuffer_multisample`, `EXT_packed_depth_stencil`,
    `ARB_occlusion_query`, `EXT_texture3D`, `ARB_texture_rectangle`. It does
    **not** list `EXT_texture_integer`, `EXT_texture_array`,
    `EXT_transform_feedback`, `ARB_texture_rg`, `EXT_texture_sRGB`,
    `EXT_framebuffer_sRGB`, `NV_conditional_render`, `ARB_draw_instanced`,
    `ARB_depth_clamp` or `ARB_seamless_cube_map`. A GL 3.0 driver has the
    3.0 features in core whether or not it lists their extensions, but a
    driver can do any of them in software, so *ICD* says "possible", never
    "native".
  - *DDK GL*: the DDK's own desktop GL (`PIGLIT.md`, "The DDK's desktop GL"),
    a GL 2.0 set with `ARB_draw_buffers`, `ARB_texture_float`,
    `ARB_color_buffer_float`, `EXT_framebuffer_multisample`,
    `ARB_occlusion_query`.
- **unconfirmed**, **guess**: as in `STATE.md`. Shipping code must not rely
  on them.

**Confidence** in the "can we do it" column: **high** (hardware or a
driver-only path with no hardware unknown), **medium** (a hardware path
one test away from usable, with a fallback), **low** (needs facts nobody has
yet, and the fallback is expensive), **none** (no known path).

## What Mesa checks

Mesa computes the version from extensions and limits
(`src/mesa/main/version.c`, `compute_version`). These are the gates, so they
are the list below. Each one also appears in the GL spec's core features.

- **3.0:** GLSL 1.30; `MaxColorAttachments` ≥ 4 (the spec says 8; Mesa
  allows 4); `MaxSamples` ≥ 4, or Mesa's fake MSAA; `ARB_color_buffer_float`,
  `ARB_depth_buffer_float`, `ARB_half_float_vertex`, `ARB_map_buffer_range`,
  `ARB_shader_texture_lod`, `ARB_texture_float`, `ARB_texture_rg`,
  `ARB_texture_compression_rgtc`, `EXT_draw_buffers2`,
  `ARB_framebuffer_object`, `EXT_framebuffer_sRGB`, `EXT_packed_float`,
  `EXT_texture_array`, `EXT_texture_integer`, `EXT_texture_shared_exponent`,
  `EXT_transform_feedback`, `NV_conditional_render`.
- **3.1:** GLSL 1.40; `ARB_draw_instanced`, `ARB_uniform_buffer_object`,
  `EXT_texture_snorm`, `NV_primitive_restart`, `NV_texture_rectangle`; 16
  vertex texture units.
- **3.2:** GLSL 1.50 (geometry shaders); `ARB_depth_clamp`,
  `ARB_draw_elements_base_vertex`, `ARB_fragment_coord_conventions`,
  `EXT_provoking_vertex`, `ARB_seamless_cube_map`, `ARB_sync`,
  `ARB_texture_multisample`, `EXT_vertex_array_bgra`.

Occlusion queries are GL 1.5 and Mesa doesn't gate on them, but GL 3.0's
conditional render is built on them, so they're listed under 3.0. Without a
counter the driver's counts are conservative ("Status").

## OpenGL ES 3.0

Mesa's ES gate (`compute_version_es2()`, Mesa 26.2.5) is 24 conditions, marked
"FINISHME: This list isn't quite right" in the source. On dev, 2026-11-16:

- **Met:** `ARB_half_float_vertex`, `ARB_internalformat_query`,
  `ARB_map_buffer_range`, `ARB_texture_rg`, `EXT_texture_sRGB`,
  `ARB_framebuffer_object`, `ARB_draw_instanced`, `ARB_instanced_arrays`,
  primitive restart, `MaxColorAttachments` ≥ 4 (a pass per target).
- **On by default since the ES 3.0 switch (2026-11-25; off with
  `SGX_DEBUG=noubo`, `novtf`):** `ARB_uniform_buffer_object`; 16 vertex
  texture units, which ES 3.0 needs though the gate doesn't check them.
- **Free with GLSL 1.30 (off with `noglsl130`):** `OES_depth_texture_cube_map`
  (st turns it on in its GLSL ≥ 1.30 block).
- **Driver work, no hardware unknown:** `EXT_texture_snorm`, `EXT_sRGB`,
  `EXT_texture_shared_exponent` (sampling only), `OES_texture_float`,
  `OES_texture_half_float`, `OES_texture_half_float_linear` (four taps),
  `EXT_packed_float`, `EXT_texture_type_2_10_10_10_REV`.
- **Unknown:** `ARB_shader_texture_lod` (an explicit LOD in a fragment
  sample), `ARB_depth_buffer_float`.
- **Expensive:** `EXT_texture_array`, `EXT_transform_feedback` (as for GL 3.0).

What the gate doesn't check but ES 3.0 needs:
- **GLSL ES 3.00 with native integers.** st sets `NativeIntegers` only at
  GLSL ≥ 1.30, so the integer path is on by default since 2026-11-25
  (`SGX_DEBUG=noglsl130` turns it off), and `essl_feature_level` is 300.
- **ES 3.0 core features beyond the gate:**
  - 3D textures with `MAX_3D_TEXTURE_SIZE` ≥ 256: 256 by default
    (TEX.md section 14, "Status"), one texel with `SGX_DEBUG=notex3d`;
  - occlusion queries (`ANY_SAMPLES_PASSED`): a store from every pixel
    shaded ("Status"); ES 3.0 contexts also need the cap for their state
    (dEQP's state reset asks for the query);
  - `MAX_SAMPLES` ≥ 4;
  - integer formats.

  Mesa reports 3.0 without them; an honest 3.0 has them.

Only ES 3.0 needs: 3D textures ≥ 256, `essl_feature_level` 300, depth cube
maps, and the R11G11B10F / RGB9E5 / 2_10_10_10_REV sampling formats. Only
GL 3.1 needs: GLSL 1.40, rectangle textures, texture buffer objects. The rest
is shared.

## The pixel path is the main unknown

Most of 3.0's render-target features (MRT, float and integer color buffers,
64- and 128-bit formats) come down to one question: **can a pixel carry more
than one 32-bit output to the PBE?**

What is known:

- The fragment program ends with its result in `o0`, and the PBE stores o0
  unchanged (ISA.md; **hardware, open driver**). Blending is shader code that
  reads the tile's o0 (STATE.md §3, "Blending and the color mask are shader
  code"; **hardware, open driver**).
- The end-of-tile program is four LIMMs (the PBE words) and two `emit.t0`
  (STATE.md §4; **capture**, **hardware, open driver**). Every capture has one
  surface and one emit pair.
- The PBE sideband has a field, b6-11, "a per-surface value added for format
  codes 3-14", 0 in every capture (STATE.md §4, PBE words; **unconfirmed**).
  It is the candidate for "which output register this surface takes"
  (**guess**).
- *ICD* and *DDK GL* both list `ARB_draw_buffers` (8 on the ICD), so the
  core can write several targets somehow (**listed**).

Because the PBE writes o0 raw, **any 32-bit-per-pixel format can already be
rendered by packing in the fragment shader**: R32F, RG16F, R11G11B10F,
RGB10A2, RGBA8UI, RG16UI, R32UI and so on, with blending done in the shader
(it already is) after unpacking o0. That needs no new hardware fact. It's how
the driver would do float and integer render targets of 32 bits or less.
Formats wider than 32 bits, and more than one draw buffer, need either:

1. **More than one output per pixel** (o1, o2, …) and one PBE emit per
   surface. Test **H1** below. This is the real path.
2. **A 3D pass per output**, all from one TA pass: the parameter buffer is
   reused, and each pass's end-of-tile program stores a different output.
   The fragment program's choice of output would come from a secondary
   constant the driver changes between passes. This depends on rendering the
   same parameter buffer more than once, which the microkernel doesn't do
   today (`UKERNEL.md`). It's the fallback, and costs one 3D pass per extra
   32-bit target word.

## GL 3.0

| feature | hardware | the driver's path | evidence | confidence |
|---|---|---|---|---|
| GLSL 1.30 | integer ALU, bitwise, int↔float conversion exist | gl3-compiler's work | ISA.md "What a backend would use beyond GLSL ES 1.0" (encoder; hardware for the bitwise ops, hwt_p7) | medium (compiler) |
| 8 draw buffers (MRT), `EXT_draw_buffers2` | unknown how; **listed** (ICD: 8) | H1; fallback a 3D pass per target. Mesa accepts 4. `EXT_draw_buffers2` (per-target blend and mask) is free once MRT works: blend and mask are shader code per output | see "The pixel path" | medium |
| float textures, RGBA32F / RGBA16F / R32F … (`ARB_texture_float`) | one F32 one-channel sampler format, 0x12, unfiltered | done (`SGX_DEBUG=glsl130`): RG32F / RGBA32F are F32 planes as RGBA32UI; R16F / RG16F / RGBA16F, R11G11B10F, RGB9E5 and RGB10_A2 converted to F32 planes on upload (`sgx_tex_f32_conv`), back on readback; LINEAR at one level by four taps in the shader (`lower_srgb_filter`, `OES_texture_half_float_linear`). A 2D one of power-of-two levels is a twiddled chain of planes sampled through 0x0c, NEAREST, so its levels are sampled (`sgx_tex_word_chain`, "Status"), and a cube one is six faces of such chains a plane (#187, TEX.md §8); others are strided F32, one level: a mipmapped NPOT one samples its base level | `mesa/tests/sgx_es3fmt.c` on Clover Trail; TEX.md §15 (0x12 unfiltered) | done (glsl130), mips open |
| float render targets (`ARB_color_buffer_float`) | unknown PBE codes | 32-bit formats by shader packing (above); wider ones need H1. Clamping control is shader work. Done (glsl130, `EXT_color_buffer_float`): R32F and R16F a word, RG16F / RG32F / RGBA16F / RGBA32F F32 planes a pass a plane, as R11G11B10F; the 16F ones and R11G11B10F blended in the program, the plane's channel with the tile's word (`blend_plane`), the 32F ones not (no `EXT_float_blend`); R11G11B10F's negatives stored 0. RGB10_A2 as F32 planes too, blended in the program, clamped to [0, 1] before and after the blend and rounded to its 10- and 2-bit steps (`rt_unorm10`), so a later blend and readback see the stored value; an R, G or B plane's blend reads the destination alpha from the alpha plane at the pixel, as the previous draw stored it (`rt_dst_alpha`, `SGX_RT_ALPHA_UNIT`). Not multisampled (`EXT_color_buffer_float` wants 4× of R16F, RG16F and R11G11B10F, so it is off on ES by default: "ES float render targets" below), not array or volume layers | STATE.md §4 PBE words (o0 raw); listed; dEQP-GLES3 `fbo`, `fragment_out` (2026-12-07) | done (glsl130) |
| half-float vertex attributes (`ARB_half_float_vertex`) | — | the driver gathers vertices on the CPU (`sgx_draw.c`) and converts | hardware, open driver (the gather) | high |
| integer textures (`EXT_texture_integer`) | no integer sampler format known | 8-bit: sample the unorm format (0x0d, 0x1a, 0x1b) NEAREST and scale by 255 in the shader; 32-bit one-channel: 0x12 if it returns the stored bits unchanged (**H2**); wider, or as a general path: `texelFetch` through `ld` from the texel's address. Integer textures are never filtered, so NEAREST is all GL asks | TEX.md §1 (formats), §15 (0x12); ISA.md `ld` (capture); the ICD doesn't list the extension | medium |
| integer render targets | — | ≤ 32 bits per pixel by shader packing; no blending, no dither | STATE.md §4 | high (≤ 32 bit) |
| `ARB_texture_rg` (R8, RG8, R16F, RG16F, R32F, RG32F) | R8 and RG8 as L8 (0x1a) and LA88 (0x1b) with a swizzle | sampler-view swizzle (already done in the shader, `sgx_fs_for`); render R8/RG8 by packing; the float ones as above | TEX.md §1 (hardware, open driver: 0x1a, 0x1b) | high (R8, RG8) |
| RGTC (`ARB_texture_compression_rgtc`) | none known | done (`SGX_DEBUG=glsl130`): st decompresses to R8 / RG8 and their SNORM forms on upload, as the screen refuses RGTC (`st_format.c`) | `mesa/tests/sgx_rgtc.c` on a CE5300 board | done (glsl130) |
| sRGB textures and framebuffers (`EXT_framebuffer_sRGB`) | sRGB decode in the shader; no TPU sRGB format known; the PBE writes o0 raw. Rendering (`SGX_DEBUG=glsl130`): the program encodes its color (`lower_srgb_output`); blended, it reads the tile's word (o0, `rt_packed`), decodes it, blends in linear and packs the word itself, in place of the sop2 epilogue, in a translucent pass; clears encoded; `dest_surface_srgb_control` | sampling: as today (M10); rendering: done, `mesa/tests/sgx_srgb.c` exact on Clover Trail (clear, opaque, every factor and equation, constant color, color mask, discard, MRT) | UPSTREAM-READINESS M10 (hardware, open driver); neither list has it | done (glsl130) |
| `EXT_packed_float` (R11G11B10F), `EXT_texture_shared_exponent` (RGB9E5) | no sampler format known | done (glsl130): sampled as F32 planes converted on upload; R11G11B10F also rendered, a pass a plane as RGBA32 (not blended), quantized on readback | `mesa/tests/sgx_es3fmt.c` | done (glsl130) |
| `ARB_depth_buffer_float` (D32F, D32F_S8) | the ISP and ZLS keep float32 depth; it samples as F32 (0x12) | done (glsl130): Z32_FLOAT and Z32_FLOAT_S8X24_UINT as depth/stencil formats; depth and stencil tests as D24S8 | `mesa/tests/sgx_es3fmt.c` | done (glsl130) |
| texture arrays (`EXT_texture_array`, 256 layers listed) | no layer field known in T0-T3 | done (`SGX_DEBUG=glsl130`): a layer a 2D texture (with its chain) at a layer stride (`sgx_tex_offset`); the driver's NIR (`lower_tex_array`) builds the sample's state from the unit's words (`SGX_K_TEXSTATE`) with T2 moved to layer clamp(floor(z + 0.5), 0, n - 1), and the compiler samples with the state in temporaries (a `texture_handle` source; smp's state operand in r, as hwt_smp ran it). texelFetch, textureSize, shadow arrays, rendering into a layer; 1D arrays as 2D ones a texel high. A mipmapped array picks its level in the fragment program (#195's `npot_levels`, each level's T2 moved to its layer), as the sampler has no chain across layers; vertex samples stay on the old path. The planar (32-bit word) formats too: a channel's plane is the whole layer stack (a layer's chain 4 KiB-aligned, `face_stride_levels`), so plane c of layer l is at (c * layers + l) * the layer stride and the program moves T2 on by plane * layers * the stride, the layer count being one of the unit's words (a packed 10:10:10:2 stays out: its planes would have to come back packed) | `mesa/tests/sgx_texarray.c` (case 16: an NPOT array; case 17: an RGBA32F one) on Clover Trail; ISA.md (dependent smp, state in r: hardware, hwt_smp) | done (glsl130) |
| transform feedback (`EXT_transform_feedback`; ICD 4 × 4 separate, 64 interleaved; the driver 4 × 32 separate, 64 interleaved) | no stream-out unit known | the vertex program stores its outputs with `st` at `vertex index × stride`; the driver unrolls strips, fans and indices on the CPU (it gathers them already) so the index is the output slot; counts and `PRIMITIVES_WRITTEN` are known on the CPU. Needs `st` to a driver address from a vertex program (**H4**). Fallback: gallium's `draw` module runs the vertex shader on the CPU and writes the buffers | ISA.md `ld`/`st` (corpus `st.l.d`); the ICD's small limits fit a store-based path | medium |
| `NV_conditional_render`, `ARB_conditional_render_inverted` | no predicate known in the VDM or ISP | done: `render_condition` reads the query's result on the CPU before each draw, clear and blit that honors it. The wait modes flush the query's frame and wait; the no-wait modes draw while the result isn't in, as the spec allows | piglit `nv_conditional_render` (13), `mesa/tests/sgx_condrender.c` (64 cases), a CE5300 board | done |
| occlusion queries (GL 1.5, `SAMPLES_PASSED`) | **listed** (ICD, DDK GL: `ARB_occlusion_query`); no capture, no register known | **H5**. `ANY_SAMPLES_PASSED`: a store of 1 from every pixel shaded, in a translucent pass, which shades in order ("Status"; `SGX_DEBUG=noocclusion` turns them off). A count needs atomics or a counter in the hardware: `SAMPLES_PASSED` gets the framebuffer's samples when any passed | hardware, open driver (the boolean) | high (the boolean); low (the count) |
| `ARB_shader_texture_lod` | `smp .lod` and `.grad` forms exist | done: `fragment_shader_texture_lod`; a 2D textureGrad is smp's gradient form, the others an explicit LOD (`sgx_txd_lowered`) | `mesa/tests/sgx_es3fmt.c` 1a/1b | done |
| `ARB_map_buffer_range`, `ARB_framebuffer_object` | — | gallium generic; FBO needs mixed attachment sizes, which the render target handles by its own size | — | high |
| `MAX_SAMPLES` ≥ 4 (`EXT_framebuffer_multisample`) | **native 4×**: 2×2 samples a pixel, resolved by the PBE at the end of the tile (box filter). TE AA b31 + b30 (`e0000000`), PBE word 2 b30-31 = 1 (downscale), X macrotile boundaries 6/12/18 and 0x30 tiles a macrotile, TA flags 2 b25, region headers and tail pointers 3× and 4×, per-sample depth/stencil (4× the 1-sample buffer) stored through ZLS. The color target, its pitch and the tile grid stay the pixels' | the TA tail, RT data, region arrays and ZLS words as STATE.md "Multisampling (4x)" lists them. Under powervr_sgx the kernel computes TE AA, MTILE and the region arrays: uAPI rev 3 adds a samples field (1 or 4, 0 = 1, behind a per-core cap bit) and the kernel's K-calc follows it (`CREATE_RT_DATASET` samples 1 or 4, `rt_max_samples` 4, depth/stencil extents scaled by the samples; KUnit matches every captured 1×/4× word at 720×480). A 4× render then needs, from the client, a per-sample depth/stencil buffer on every 4× render (`depth_addr` mapped for 4·pad_w·pad_h·4 bytes of depth, 4·pad_w·pad_h of stencil, and a nonzero `zls_control`; the kernel refuses a 4× render without them, so a target with no depth buffer gets an internal one, as the DDK's 0x6bd000 bytes at 720×480), PBE word 2 b30 for the resolve in the end-of-tile program, and the ZLS 3D flags (b7, b8). TE AA, the macrotiles, the region and tail-pointer sizes, RT +0x10/+0x14/+0x18 and the ZLS tile count are the kernel's. The driver's part, on rev 3's winsys: MSAA renderbuffers and FBOs, the resolve, the per-sample ZLS allocation, a replay of `ms4` and a smaller 4× surface (256×256) on hardware. 2 and 8 samples, MSAA FBOs and the per-sample ZLS layout are not captured | capture (`ms1`/`ms4`, `ms1d`/`ms4d`: 480 edge pixels at exactly 1/4, 2/4 and 3/4 coverage); STATE.md "Multisampling (4x)" (dev ba9c83a4) | high (window surfaces); medium (FBOs, resolve blits) |
| 8 clip distances | 8 planes in the TA (`fdpc` → cp0-7, output select b0-7) | done: all 8 in the TA, the results before the point size | STATE.md §3 "Clip planes" (capture; hardware, `mesa/tests/sgx_ucp.c`) | done |
| flat varyings (GLSL 1.30 `flat`; every integer varying is flat) | flat iteration works only on the TA's vertex-color source, one vec4: DOUTI b25-26 on a texcoord set's iteration does nothing | one flat vec4 through the color source; the rest by making the provoking vertex's values reach all three vertices (see "Flat varyings" below). Done (glsl130) for flat outputs whose inputs no other output reads: the draw gives those inputs from the provoking vertex (`flat_draw`); for the others the program runs twice, the second copy on copies of the inputs (`copy_flat_inputs`) | hardware (2026-11-11: the color source flat, a texcoord set's flat bit no effect); STATE.md §3 "Clip planes, shading…" (DOUTI b25-26); dEQP-GLES3 `fragment_out` (2026-12-07) | done (within 16 attribute slots) |

### Flat varyings

The hardware keeps one vec4 flat, the vertex-color source, so the driver has
to make other flat varyings come out equal at a triangle's three vertices.
Then a smooth iteration returns the provoking vertex's value: the plane
through three equal values is constant (exact in F32 for whole numbers up to
2^24 and the 16-bit halves the compiler passes integers as; **unconfirmed**
until a test reads back such a varying across a triangle).

1. **The color source** takes the first flat vec4, or up to four flat
   scalars packed into it. What precision the color source iterates at (F32,
   or clamped or narrowed the way a vertex color may be) is **unknown**, and
   decides whether integers and arbitrary floats can use it: a test that
   passes 0x3f800001, -3.5, 1e20 and 65535.0 through it flat and reads them
   back exactly.
2. **The rest, by replicating the provoking vertex.** The driver already
   unindexes draws on the CPU, so a draw whose program has more flat outputs
   than the color source holds becomes a triangle list in which each vertex
   also carries the provoking vertex's inputs. A vertex-program variant
   computes the flat outputs from those copies (a second copy of the shader's
   NIR, reading the copied inputs and writing only the flat outputs). Only
   the inputs the flat outputs depend on are copied, within the 16 attributes.
   Lines take the second vertex, points need nothing.
3. **When that doesn't fit** (too many inputs to copy), the draw is refused
   with a message, not drawn wrong.

The provoking vertex is the last one (STATE.md §3); `flatshade_first` is a
rotation of each triangle's vertices on the CPU before step 2.

**Done (2026-12-07), the simple half of step 2.** When a vertex program's
flat outputs are computed only from inputs that no smooth output (nor the
position) reads, no second copy of the program is needed: the draw is
expanded to a list, and those inputs are fetched from each primitive's
provoking vertex (`flat_draw`, with `flatshade_first`). The variant finds
the inputs by walking each output's SSA sources back to its input loads
(`flat_only_inputs`); flatness comes from the fragment layout
(`sgx_varying.flat`), as a GLSL vertex output carries no interpolation
and a TGSI one (u_blitter's) reads flat. The plane through three equal
values is exact for the 16-bit halves integers travel as: dEQP-GLES3
`fragment_out`'s 8- and 32-bit integer outputs pass. A flat output that
shares an input with a smooth one still interpolates (the variant of
step 2 isn't done). A draw that captures goes twice: the capture with
nothing drawn (each vertex's own outputs), then the flat draw with its
stores in the scratch buffer. Points need nothing.

**Done (2026-12-21), the rest of step 2, on by default since v0.3.0 (`SGX_DEBUG=noflatmixed` turns it off).** A flat output that shares an
input with a smooth one or the position (piglit `interpolation-mixed`: a
flat, a smooth and a noperspective float all from one attribute) runs the
vertex program twice (`copy_flat_inputs`). The second copy reads copies
of the inputs the flat outputs read, in new attribute slots, and stores
only those outputs; the first no longer stores them. The draw fills each
copy from its input (`sgx_pipe_shader.flat_copy`) and `flat_draw` takes
the copies, not the inputs, from the provoking vertex. Not done when the
copies don't fit 16 slots, or the program has globals or more than one
function: those still interpolate. The color source's flat color isn't
copied (it is flat already), so `glShadeModel(GL_FLAT)` draws whose
color shares inputs with the position compile as before. A program
with no such output compiles as before. Opt-in because a mixed shader's
draws then pay the second copy and the CPU gather, where a flat value
that doesn't vary within a primitive (piglit `fs-int-interpolation`) was
already right and fast.

### Varyings past the ten sets (class J)

GL 3.0 and 3.1 ask for `MAX_VARYING_COMPONENTS` 64, 16 vectors; desktop GL
offers 32 today and ES 3.0 64 (`bigvary`), and an ES program past what the
sets hold fails at link. The iterators hold 40: ten texture coordinate sets
of four components (TSP word 0 has 3 bits a set and uses 30 of its bits; a
DOUTI's source is a set + 1, 1 to 10; ISA.md "Vertex shaders"). A
full-width integer takes two rows (its 16-bit halves, "Flat varyings"), so
16 `ivec4` take 32 rows. The design: the varyings that don't fit go through
memory, the vertex program storing them and the pixel program loading and
interpolating them.

What else was weighed:

- **More iterated sets.** None known. An 11th set would need a TSP field
  past word 0's 30 bits and a DOUTI source 11, and iterating a set the
  vertex program doesn't output locks the GPU (CLEANROOM-COVERAGE.md,
  `varyings_match`), so the probe (below, H-J3) is a risk to the board
  for at most a few more components. Not needed by this design.
- **Tighter packing.** The sets hold 40 components however they are
  packed, and `sgx_pack_varyings` already packs rows into free components
  past the tenth set. 64 can't fit.
- **The color source.** One more vec4 at most (44), iterated as packed
  BGRA8 at the only precision measured (STATE.md "Output select and TSP
  words"), and the flat color already uses it.
- **Two F16 values a component.** The iteration of a packed pair is not
  the pair iterated.

**The memory path.** Nothing changes for a program whose layout fits the
sets: the path starts where `sgx_pack_varyings` overflows today, so every
program that links now compiles to the same words.

1. **Which varyings spill** (the fragment layout, `assign_varyings`, both
   stages alike). First the flat ones, integers included: from memory a
   flat component is one load of the provoking vertex's word, exact at 32
   bits, where in a set a full-width integer takes two rows and a flat
   value needs `flat_draw`. Then smooth floats from the last slot down,
   until the rest packs with one more varying, `sgx_ov` (highp, three
   components): the provoking vertex's record number and two barycentric
   weights. `noperspective` varyings, the legacy built-ins and the flat
   color stay in sets; a program whose sets don't fit even then fails at
   link as today. A spilled varying gets 32-bit words in a record per
   vertex, at most 64 words.
2. **The draw.** A program with spilled varyings draws as a list of its
   primitives' vertices, each gathered on its own, in pieces of at most
   3,072 vertices, as transform feedback's `xfb_draw` does (with a capture
   the two share the expansion). Each vertex gets one more input: its
   record number in the piece (a raw integer), its primitive's provoking
   vertex's record number (a float) and its weights `(b0, b1)` (an
   attribute slot: a program that reads all 16 fails at link). A
   triangle's corners take records 3p, 3p + 1 and 3p + 2, the provoking
   one 3p + 2 whatever its place in the primitive (`flatshade_first`
   needs no rotation), and weights (1, 0), (0, 1) and (0, 0); a line's take
   2p and 2p + 1 (provoking), weights (1, 0) and (0, 0); a point's p, (0, 0).
   Each piece's records are a block of the frame's ring with no copy
   (an `sgxws_ubo` with no data), its address in an SA word of both
   programs, like a uniform block both read.
3. **The vertex program** stores each spilled output word with `st` at the
   block + record × stride (`emit_xfb`'s form) and writes `sgx_ov` from
   its input. No output register for the spilled ones.
4. **The pixel program** reads `sgx_ov` as a set, P = the record number
   rounded to the nearest whole number, and loads the provoking vertex's
   word at P and, for a smooth one, the two others' at P + A and P + B,
   A and B a draw constant each (triangle -2, -1; line -1, -1; point 0, 0):
   v = vP + b0 (vA - vP) + b1 (vB - vP). The weights are perspective-correct
   iterations, so v is. Clipping makes new vertices with the weights
   interpolated alike, and P constant.

Cost, for the programs that take it only: a load and 4 ALU per smooth
spilled component a pixel (3 loads), one load for a flat one, an integer
conversion and three address computations a pixel; a store per spilled
component a vertex; every draw expanded and gathered on the CPU. Before,
such a program failed at link.

**Open hardware questions**, each with the board probe that settles it:

- **H-J1: a pixel program loads what the same frame's vertex programs
  stored**, with no cache flush from the driver: the 3D phase of a frame
  runs after its TA phase, and `st` from a vertex program (transform
  feedback, the instance slots) and `ld` from a pixel program (uniform
  blocks) are each **hardware**, but not one after the other through the
  same memory. Probe: `mesa/tests/sgx_bigvary.c`, 16 vec4 varyings (12
  smooth floats, 2 flat `ivec4`, 2 flat `uvec4`) on 2,000 small triangles
  a frame with values per vertex, three frames with new values, every
  pixel read back against the interpolation on the CPU (floats within
  1e-5, integers exact); one frame large enough that the ring flushes and
  the parameter buffer renders a part early. With piglit
  `varying-packing-mixed-types`, `glsl-max-varyings` and the 26
  `glsl-1.10` `varying-packing` cases.
- **H-J2: a whole number iterated at F32 over a primitive** comes back
  within 0.5 at every pixel, clipped primitives included (the rounding
  in step 4 needs no more). Same probe: record numbers to 3,071 in a
  piece, with near-plane-clipped triangles.
- Measured (#449, a CE5300 board): **H-J1 and H-J2 hold.** The piglit
  cases above, `ext_transform_feedback-max-varyings` and the 63
  `varying-packing-simple` cases all pass with flat integers and smooth
  floats in memory; dEQP-GLES3 `transform_feedback` (points, lines,
  triangles) renders the same with capture on and off. The probe wasn't
  needed.
- **H-J3 (not needed): an 11th set.** A draw with TSP word 0 b30-31 set and
  a DOUTI source 11, after one with the vertex program writing 44 words
  of output; a lock-up is the expected result, so only with power to the
  board at hand.

## GL 3.1

| feature | hardware | the driver's path | evidence | confidence |
|---|---|---|---|---|
| GLSL 1.40 | — | done, on by default (#262): the driver reports 1.40 with uniform blocks and buffer textures on; the compiler needed nothing more. See "Status" | piglit `glsl-1.40` ("Status") | done |
| instancing, `gl_InstanceID` (`ARB_draw_instanced`) | the PDS vertex program's `in1` is the instance index (**unconfirmed**); no instance count is known in the VDM draw words | one VDM draw per instance, each with its own small PDS vertex program that writes the instance number with DOUTA into the primary attribute the compiler reads `gl_InstanceID` from. Native instancing, if H7 finds the count, replaces it | PDS.md (DOUTA: hardware; `in1`: unconfirmed); STATE.md §2 VDM draw | high (per-instance draws) |
| instance divisors (`ARB_instanced_arrays`, 3.3, but cheap here) | PDS has the divisor's reciprocal sequence (capture) | per-instance draws: the per-instance stream's base moves on the CPU | PDS.md | high |
| uniform buffers (`ARB_uniform_buffer_object`, 16 KiB, 12 per stage) | `ld.a.d` from a driver address: the state-emit programs the driver runs already use it | the driver puts the address of each block's copy in the frame in the constant the compiler loads from; the compiler loads with `ld.a.d` (in, `SGX_DEBUG=ubo,glsl130`: see "Status"). Small UBOs could be copied into SA, but 16 KiB doesn't fit | STATE.md §2 (the state-emit program's `ld.a.d`: hardware, open driver); `sgxws_const_mem` already loads constants that don't fit in SA | high |
| `EXT_texture_snorm` | no signed sampler format known | done (glsl130): R8 / RG8 / RGBA8 snorm stored offset binary (each byte XOR 0x80) in the RGBA8 format, the TPU filtering it right (the map is linear), decoded in the shader after the view swizzle, max(v·255/127 − 128/127, −1) (`lower_snorm_texel`) | `mesa/tests/sgx_es3fmt.c` 8a-8d | done (glsl130) |
| primitive restart (`NV_primitive_restart`) | none known | split on the CPU (`util_draw_vbo_without_prim_restart`); the driver already reads indices on the CPU | `sgx_draw.c` | high |
| rectangle textures (`NV_texture_rectangle`) | NPOT linear layout (T1 layout 3) | unnormalized coordinates scaled in NIR (`nir_lower_tex` `lower_rect`) | TEX.md §1 (hardware) | high |
| texture buffer objects (3.1 core; Mesa doesn't gate on them) | `ld.a.d` from a computed address reads a buffer's device copy | done, on by default (#262): `texelFetch` is `ld.a.d` from the buffer's vertex-heap copy, whose address the driver puts in constant `SGX_K_TBO` + u; the program unpacks the texel's channels for the view's format and swizzles them (`lower_tbo`), and a texel past the end reads 0. See "Status" | ISA.md "Address" (hardware, `mesa/tests/sgx_tbo.c`) | done (tbo) |
| 16 vertex texture units | the vertex program samples with `smp` (h8-9 = 2) | the compiler emits vertex samples (dependent `smp`); the driver's vertex sampler views and states, their DOUTT words in the vertex program's SA, and the size constants (lower_txs_int) for vertex units (in, `SGX_DEBUG=vtf,glsl130`: see "Status") | ISA.md "Vertex texture fetch" (corpus; hardware, open stack: `mesa/tests/sgx_vtf.c`); listed (ICD: 16) | high |

## GL 3.2

| feature | hardware | the driver's path | evidence | confidence |
|---|---|---|---|---|
| geometry shaders (GLSL 1.50) | **no stage found** (H10, 2026-12-24): `emit.t1` is the MTE emit that every vertex task already ends with, not a geometry-only one; a vertex instance sends one vertex however many times it emits; `f13` on an emit (the "emit and cut" candidate) locks up the TA; no VDM draw bit or DOUTU bit hands a primitive's vertices to a program; and the VDM drops adjacent vertices before any program runs (next row). The USP's program type 2 is the vendor container's, which the hardware never reads. Not in the ICD (GL 3.0) | GPU passes, no CPU ("Geometry shaders on the GPU" below): a per-primitive vertex program `ld`s its primitive's inputs, runs the vertex and geometry shaders, and `st`s the emitted strips as whole triangles into fixed slots, unused slots degenerate; then a pass-through draw of that buffer. The CPU `draw` module stays ruled out | log `2026-12-24-0700-geometry-shader-probe`, `tools/isa/hwt_gs.py`; H4 (`st` from a vertex program) | native: none (high, for the paths probed); GPU passes: medium |
| adjacency primitives (`GL_*_ADJACENCY`) | **native**: VDM draw word 0 b24 on the triangle or strip code draws `GL_TRIANGLES_ADJACENCY` / `GL_TRIANGLE_STRIP_ADJACENCY` as GL does without a geometry shader (triangles (0, 2, 4), (6, 8, 10) ... pixel-exact), and only the drawn vertices are shaded. **Lines too**: b24 on the lines code is `GL_LINES_ADJACENCY` (line 1-2 of each four, only 1 and 2 shaded) | without a geometry shader: a 16-bit index buffer drawn as it is (`zc_draw_resident`) is the b24 draw (lines and triangles with adjacency); every draw whose indices the CPU reads anyway drops the adjacent vertices there (`expanded_vertex`), and the strips are unrolled into lists as line strips already are. With one, the geometry pass reads all six (four) indices itself. Tests: `mesa/tests/gl32/*-adjacency.shader_test` | log `2026-12-24-0700-geometry-shader-probe` (hardware, open stack) | high |
| layered rendering (`gl_Layer` from a geometry shader, `glFramebufferTexture`) | the PBE writes one surface a render; no layer select known | a pass a layer, as MRT is a pass a target: a draw whose geometry shader writes `gl_Layer` into a layered framebuffer runs once per layer (the fewest of its attachments'), each pass a render into that layer, the depth buffer's and a volume's copies moved to it (`layer_attach`); its copy draw keeps the primitives whose layer is the pass's (`SGX_K_LAYER`, `sgx_gs_copy_opts.layer_k`) and puts the rest behind the eye. A clear of a layered framebuffer clears every layer of each attachment. Costs a render a layer and the geometry pass again each, only in those draws; others pay nothing. Completeness (`FRAMEBUFFER_INCOMPLETE_LAYER_TARGETS`) is core Mesa's | piglit `spec/!opengl 3.2/layered-rendering` | done (`SGX_DEBUG=gs`) |
| depth clamp (`ARB_depth_clamp`) | no z-clip control known | in the programs, a variant pair while the rasterizer clamps (`depth_clip_near` off): the vertex program keeps z inside the clip volume (`clamp(z, -w, w)`, and no `clip_halfz` plane) and passes `z * scale + w * translate` and `w` (the viewport's z, `SGX_K_DCLAMP`) as a vec2 varying; the fragment program writes their quotient clamped to the depth range as `gl_FragDepth`, or clamps its own (`lower_dclamp_vs`, `lower_dclamp_fs`). Costs the feedback point a depth write takes, only in clamped draws. Not yet: `gl_FragCoord.z` reads the clamped vertex depth, the polygon offset's constant term is not in the written depth, a geometry pass doesn't write the varying | piglit `spec/arb_depth_clamp` | done (glsl130) |
| seamless cube maps (`ARB_seamless_cube_map`) | none found: no T0 or T3 bit and no T1 layout filters across faces (**H8**, done) | in the program when the sampler asks (`seamless_cube_map`: ES 3.0 contexts, and desktop GL's `GL_TEXTURE_CUBE_MAP_SEAMLESS` or `AMD_seamless_cubemap_per_texture`): `lower_seamless_cube`, four NEAREST taps a level turned back into directions, corners averaged | TEX.md §8; `tools/isa/hwt_cubeseam.py`; piglit `spec/arb_seamless_cube_map` | done |
| multisample textures (`ARB_texture_multisample`) | no unresolved 4x store known: with `downscale` 0 the PBE keeps one quarter of a tile's samples, and a second emit from the end-of-tile program hangs (issue #696) | the samples are a 1-sample texture twice as wide and high (`sgx_resource.ms`), sample s of texel (x, y) at (2x + (s & 1), 2y + (s >> 1)). A render into one is supersampled at one sample a pixel (`sgx_ss`): viewport, scissor, line width, point size and the polygon offset slope doubled, and in the fragment program `gl_FragCoord.xy` halved, derivatives doubled and implicit LODs +1 (`lower_ss`). The coverage dither (`lower_coverage`) is then exact per sample. `texelFetch` reads the sample (`lower_tex_ms`), a resolve filters 2x2 (`ms_blit`). Sample positions are the ordered grid for these renders, the hardware's rotated grid for 4x renderbuffers. Costs 4x the fragment shading in renders into a multisample texture only; 4x renderbuffers keep the hardware resolve. Color formats of a word or less only: no 8-byte (RGBA16F, RGBA16I/UI), 32-bit float, integer or depth multisample textures, so `MAX_INTEGER_SAMPLES` and `MAX_DEPTH_TEXTURE_SAMPLES` are 0, under GL 3.2's minimum of 1 | piglit `spec/arb_texture_multisample`: 91 pass; the fails are those formats (texelfetch, texturesize, large-float-texture, sample-depth, stencil-clear, minmax) | done (glsl130) |
| `EXT_provoking_vertex` (first vertex) | the last vertex provokes; no word selects it | rotate each triangle's vertices on the CPU (a, b, c → b, c, a keeps the winding); lines swap | STATE.md §3 (the MTE and VDM words don't select it: hardware) | high |
| `ARB_draw_elements_base_vertex` | — | already: the draw adds `index_bias` on the CPU (`sgx_draw.c`) | hardware, open driver | high |
| `ARB_fragment_coord_conventions` | upper-left, half-integer origin | st lowers the other conventions | `sgx_screen.c` | high |
| `ARB_sync` | fences on the completion of a kick | already (fence objects in the winsys) | hardware, open driver | high |
| `EXT_vertex_array_bgra` | — | the CPU gather swizzles | — | high |
| `ARB_transform_feedback2` (GL 4.0, but WebGL 2 on desktop GL needs it: Firefox's `transform_feedback2`) | not needed | a resume appends at the target's written offset; `glDrawTransformFeedback` draws written / stride vertices, both known on the CPU (`stream_output_pause_resume`) | `mesa/tests/sgx_xfb2.c`; piglit `spec/arb_transform_feedback2` | high |

### Geometry shaders on the GPU

No hardware stage runs a geometry shader (H10), but the parts a GPU path needs
are all known: a vertex program can `ld` (UBOs) and `st` (H4, transform
feedback) at addresses it computes, and its index comes in pa2. So a draw with
a geometry shader becomes two draws:

1. **The geometry pass.** One vertex-program invocation per input primitive,
   through an identity index list of n primitives. The program `ld`s its
   primitive's indices from the application's index buffer (or computes them
   for arrays, strips, fans and the adjacency forms), `ld`s each input
   vertex's attributes, runs the vertex shader on each, then the geometry
   shader. Each `EmitVertex` that completes a triangle (a line, a point)
   `st`s a whole primitive into the primitive's fixed slots, so strips are
   unrolled and `EndPrimitive` only resets the strip; the slots it doesn't
   fill get a degenerate position. Its own output to the MTE is one point
   outside the clip volume, so the TA draws nothing.
2. **The draw.** A pass-through vertex program draws the slots as a plain
   triangle (line, point) list, `max_vertices`-bound slots per primitive.

What it needs:

- **Compiler.** NIR's `nir_lower_gs_intrinsics` gives per-stream vertex and
  primitive counts. A new lowering turns the vertex and geometry shaders into
  one vertex program: index and attribute loads as `ld` (the UBO path), the
  geometry shader's outputs as `st` at `slot * stride` (the transform-feedback
  path), and the strip unrolling. Instancing (`gl_InvocationID` is GL 4.0) and
  streams other than 0 are not needed for 3.2.
- **Gallium.** Geometry shader CSOs; at a draw with one bound, a slot buffer of
  `n * max_vertices * stride` (GL 3.2 needs 256 output vertices and 1024
  output components), the geometry pass, then the draw. The two must be in
  order, and **one TA kick does not order them** (hardware, 2026-12-24,
  `tools/isa/hwt_gs_order.py`): a draw's loads and PDS fetch see the draw
  before it's stores only when enough vertices lie between them, and the
  load/store cache bits and `idf` change nothing. **Separate jobs do**, with no
  CPU wait: the kernel runs a context's jobs in order. So every geometry pass
  of a flush goes into one pre-pass job, submitted ahead of the scene's job;
  flushes without a geometry shader pay nothing. Transform feedback and
  `PRIMITIVES_GENERATED` read the slots.
  Without a geometry shader, the adjacency primitives use the VDM's own
  adjacency (b24) and need no pass.
- **Microkernel, kernel, uAPI:** nothing new.
- **Cost:** every primitive pays `max_vertices` slots in memory and in the
  pass-through draw whatever it emits, and shared input vertices are shaded
  once per primitive. Fine for the small expansions most programs use
  (`max_vertices` 3-6), slow for large ones.
- **Effort,** roughly: compiler lowering 2-3 weeks, gallium 1-2, piglit and
  dEQP-GL geometry tests 1-2.
- **Status:** the pass and copy programs (`sgx_nir_gs.c`), the winsys
  pre-pass job (`sgxws_pre_draw`) and the draw (`sgx_draw.c` `gs_draw`: the
  corners' inputs gathered into records on the CPU, the copy draw a DMA from
  the slots; with outputs past the varying sets, a copy that loads its slot
  by `gl_VertexID` instead, drawn gathered so its spill input is fed) are in, behind `SGX_DEBUG=gs` until GL 3.2 is advertised (run
  with `MESA_GL_VERSION_OVERRIDE=3.2`). One instance decides each branch for
  its group of four, so the pass's stores are branch-free (a store that
  doesn't land goes to a spare primitive after the slots). An EmitVertex
  under the shader's own divergent if holds off by itself, and the pass
  drops the if; one under a loop with a divergent trip count is not
  handled yet. Samplers in either shader of a pass read as
  a vertex program's (the geometry shader's units after the vertex
  shader's, 16 in all); not yet buffer textures there. Uniform blocks
  likewise: the geometry shader's after the vertex shader's, 12 in all.
  Not yet: instancing.
  Under primitive restart (split on the CPU) `gl_PrimitiveIDIn` counts on
  across the pieces, as across the one draw (`gs_prim_base`).
- **Transform feedback of a geometry shader's outputs:** a second copy
  program carries the geometry shader's capture (`copy_xfb`). A draw that
  captures waits for its pass, reads the counts, and draws the filled slots
  in order as an indexed list through that copy, capture only (`gs_capture`;
  `xfb_draw` gathers them from the slots on the CPU). The plain copy then
  draws as before. Only draws with both a geometry shader and a capture
  wait; the others don't change.
  A captured flat output (`gl_Layer`, `gl_PrimitiveID`, an integer) is
  also stored as each vertex's own after the slot's vec4s (`raw_of`): the
  capture takes every vertex's, the draw the provoking one's.
- **`PRIMITIVES_GENERATED` with a geometry shader** counts what it emitted:
  the pass stores its completed primitives' vertices in the x of the spare
  primitive's first position (`count_vec4`; w keeps it behind the eye).
  While a query that counts them is active, each piece's place is noted
  (`sgx_gs_gen`). The counts are read only when the query's result is, or
  when their chunk is used again (done by then, no wait). A query nobody
  reads never waits; with none active, nothing is noted.
- **`gl_PrimitiveID` in the fragment shader:** a built-in varying both sides
  place in a VAR slot (`legacy_slots`). A geometry shader writes it; the pass
  stores the provoking vertex's in every corner. Without one, the vertex
  variant gets an input of its own copied to the output
  (`add_primitive_id`); only that flat output reads it, so the draw goes as
  `flat_draw`, which fills it with each primitive's number (a quad's two
  triangles one number, a polygon 0). Not yet: point draws, which don't go
  through `flat_draw`, read 0.

### Known failures at GL 3.2

The piglit `spec@glsl-1.50@` and `spec@arb_geometry_shader4@` groups on a
CE5300 board, with the geometry shader on, leave these (tracked in #801):

- **No register spilling:** a program that runs out of temporaries doesn't
  compile. `spec@glsl-1.50@execution@geometry@max-input-components` (the
  vertex shader) and
  `spec@glsl-1.50@execution@geometry@gs-fs-max-in-out-components` (the
  geometry pass).
- **No indexed inputs in memory:** a fragment shader that indexes an input
  array past the ten iterated sets doesn't compile.
  `spec@glsl-1.50@execution@variable-indexing@gs-output-array-vec2-index-wr`,
  `-vec3-index-wr` and `-vec4-index-wr`.
- **Branches in the pass:** the inlined pass takes too many.
  `spec@glsl-1.50@uniform_buffer@gs-struct-copy-complicated`.

Also failing, not from the geometry pass:

- `spec@glsl-1.50@execution@varying-struct-basic-vs-fs`, `-vs-gs` and
  `-gs-fs`, `spec@glsl-1.50@execution@geometry@clip-distance-bulk-copy` and
  `clip-distance-itemized-copy`: the probe reads the shader's failure color.
- `spec@glsl-1.50@execution@compatibility@clipping@gs-clip-vertex-primitives-lines`:
  `gl_ClipVertex` from a geometry shader, a compatibility-profile feature.

## Tests that settle the open hardware questions

Each is a black-box test with the open stack on a CE5300 board (`tools/isa/hwt_*`
style), unless it says capture. In order of how much each unblocks:

- **H1, two outputs per pixel.** A fragment program writes o0 = A, o1 = B. The
  end-of-tile program emits two PBE word sets, to two buffers, the second with
  sideband b6-11 = 1 (then 2, 4, …). Read both buffers. If buffer 2 holds B,
  MRT and wide formats are native. Then: how many outputs (8 for 3.0; 4 for
  RGBA32F), and whatever sets the output buffer's size (DOUTU or render
  details). Unblocks MRT, 64/128-bit formats.
- **H2, sampler format codes** (`tools/isa/hwt_fmt.py`). Sample a pattern texture with every T1 format
  code from 0x00 to 0x1f and record what each returns; and check that 0x12
  returns stored bits unchanged (NaN payloads, denormals, 0x80000000). Codes
  that fault are noted and skipped. A shorter way to the float ones: the DDK's
  ES2 captures with `PROBE_TEXFMT=rgbaf32`, `rgbaf16`, `lf32`, `lf16`, which
  `tools/probe` can already make.
- **H3, PBE format codes.** Render a known o0 with sideband codes 2 and 6-0x1f;
  read back the bytes each writes. Some may be wider formats, which makes the
  "raw o0" path unnecessary for them.
- **H4, a store from a vertex program.** A vertex program `st`s its outputs to
  a driver buffer at `index × stride` (index from in0 via DOUTA). Read the
  buffer. Unblocks transform feedback.
  **Done** (Clover Trail tablet, SGX545, 2026-11-18, `tools/isa/hwt_h4.py`
  through `sgx_hwt`'s `vs` lines): a vertex program's `st.a.d` to a
  register address (`ima32 r1, index, #16, BUF`) lands exact for all 60
  vertices of 20 triangles, with no write past the last slot and nothing in
  dmesg; the same program without the stores leaves the buffer zero. The
  stores are visible to the CPU after the frame's flush with no extra fence.
  Used by transform feedback (SGX_DEBUG=xfb, `mesa/tests/sgx_xfb.c`): with
  `SGX_DEBUG=glsl130,ubo,xfb` Mesa computes ES 3.0 itself, no override.
  Varying packing, which st turns on with the extension, changes nothing in
  dEQP-GLES2.functional.shaders (10196/3/53 with and without xfb; the 3
  fail on dev too).
  On a CE5300 board (2026-12-04, dev 04bec68b with `xfb`): dEQP-GLES3
  `transform_feedback` and `rasterizer_discard` (1,371 cases, with
  `glsl130,ubo,vtf,tex3d,xfb`) 849 pass, 189 fail, 333 not supported; the
  fails are captures whose varyings don't fit the ten sets (with `bigvary`
  they fail to link instead: 849 / 9 / 513). piglit `ext_transform_feedback`
  141 pass, 4 fail. Open: a primitive past the room left in a buffer is
  neither captured nor drawn (GL draws it; piglit's `*-bufferrange`), and
  the copy of the capture into the buffer waits for the GPU.
- **H5, occlusion queries.** No counter is known. A DDK desktop-GL capture
  of `glBeginQuery(GL_SAMPLES_PASSED)` would show it, but that DDK needs X
  (it's GLX only). Otherwise, look for a counter in the render details'
  unknown words after a render with a visibility test: the kernel writes
  those words (`pvrsgx_render.c`; rd+0x6c..0xc8 are 0 and load the 3D
  registers 0xa84-0xa9c, 0xb24-0xb2c and 0x820-0x868), so the test needs a
  kernel knob or a microkernel build. Until then, the boolean is a store
  from the fragment program (done, "Status").
- **H6, multisampling.** Done as a capture: the DDK's ES2 renders 4× (see the
  table). Still open: an MSAA FBO and a resolve blit (`glBlitFramebuffer`),
  the per-sample ZLS layout (for multisample textures, which read samples
  one by one), and a replay of `ms4` on the open stack.
- **H7, an instance count in the VDM draw.** Lower priority: the per-instance
  path needs nothing.
- **H8, seamless cube filtering.** A LINEAR sample on a cube map's face edge,
  with the T0 and T3 bits that no capture sets swept one at a time.
  **Done, no bit** (a CE5300 board, rev 1014, 2026-12-04,
  `tools/isa/hwt_cubeseam.py`, results in `hwt_out/open/hwt_cubeseam.txt`):
  an 8x8 LINEAR cube over the `idx` heap, sampled on +X a quarter texel from
  its edge with -Z, reads +X's texels alone with every unknown T0 bit (0-2,
  11, 13-16, 27-29, 31), every T3 bit but the return's b11 and b23, and T1
  layouts 1, 4, 5 and 7. Along the way: T0 b13 samples NEAREST, T0 b27 and
  T3 b10 return 0, T3 b13 and b14 return the filtered channel with eight
  more fraction bits in the byte below it (0x35 becomes 0x3540), T3 b16,
  b18 and b19 shift or scale the result. So seamless filtering is the
  program's (`lower_seamless_cube`, "Seamless cube maps" below).
- **H9, the ZLS buffer's layout** (`mesa/tests/sgx_zls_layout.c`,
  `SGX_DEBUG=zlsdump`, `tools/zls_layout.py`). The depth and stencil a render
  stores exist only in its ZLS buffer. TEX.md section 7 gives the depth's
  order at 1 and 4 samples from window captures; stencil, FBOs and 16-bit
  depth are not covered. Depth
  readback, CopyPixels, DrawPixels into depth, depth/stencil blits and the
  4x resolve all need that order. A depth plane whose every value names its
  window position, plus stencil in 8×8 blocks, is drawn at 1x and 4x and
  at two sizes that aren't whole tiles. The buffer is written out after the
  render, and the script fits the order. Unblocks ARB_framebuffer_object
  (with mixed attachment sizes) and the depth/stencil resolve.
- **H10, a geometry-shader path** (`tools/isa/hwt_gs.py`, `sgx_hwt`'s `vdm`,
  `doutu`, `vert` and `prim` lines). **Done, none found** (a CE5300 board,
  2026-12-24, log `2026-12-24-0700-geometry-shader-probe`): a vertex task's
  emits, the VDM draw words and the vertex DOUTU words, swept a bit at a
  time. Found instead: VDM draw word 0 b24 is lines, triangles and
  triangle strips with adjacency (adjacent vertices never shaded), and the
  code with b28 on lines takes indices in fours. Not tried: unseen VDM block types (wedge risk on a board
  without remote power), op0xf3.s6/s7 and op0xd6 #1-#5 (the kernel's
  validator refuses them).

### Results (a CE5300 board, 2026-11-11)

Open stack: powervr_sgx (uAPI rev 3, the samples field) and the open
microkernel, `sgx_hwt` from this tree. Log `2026-11-11-2120-gl3-driver`.

**H2.** Every code 0x00-0x1f samples without a fault. The texel is 0xc0804020
in every dword of a 2x2 strided texture with an 8-dword pitch. Nearest at
(0.5, 0.5) reads texel (1, 1), which starts at byte 34 of the heap, and the
plain sample's T3 (00800800) returns:

| codes | r0 (r1) | reading |
|---|---|---|
| 0x00, 0x01 | 0x00000040 | 8 bits, raw: byte 33 |
| 0x07-0x0b | 0x0000c080 | 16 bits, raw: bytes 34-35 |
| 0x02-0x06, 0x17-0x1b | 0xcc008800 … 0xffd18d49 | 16-bit packed formats expanded to 8888 (0x02, 0x04, 0x05, 0x19, 0x1a and 0x1b as TEX.md §1) |
| 0x0c, 0x0f, 0x10, 0x11, 0x12, 0x16, 0x1f | 0xc0804020 | the dword unchanged |
| 0x0d | 0xc0204080 | R and B swapped |
| 0x13 | 0x40804020 | alpha 0xc0 → 0x40 |
| 0x14 | 0xff8040c0 | byte 3 to byte 0, alpha forced to ff |
| 0x15 | 0x00804020 | alpha forced to 0 |
| 0x1e | 0xff804020 | alpha forced to ff (XRGB) |
| 0x1c, 0x1d | 0xff000000 | constant |
| 0x0e | 0x04010802 (r1 0xffff0200) | **RGB10_A2 unorm, returned as four 16-bit unorm channels in two registers**: 0x20, 0x10, 0x8 and 3 scale to 0x0802, 0x0401, 0x0200 and 0xffff |

0x12 returns NaN payloads, a signaling NaN, a denormal, -0, the largest
finite float, a negative integer and a plain bit pattern unchanged (7/7). So
**R32UI, R32I and R32F sample raw through 0x12**, and wider integer formats
can sample as R32 at four times the width: integer textures are NEAREST only,
so four fetches cost nothing in filtering. 0x0e shows that the sampler can
write two result registers. The register count follows the format, so the
wider float formats may have their own codes outside this T3.

**H2, filtering** (a CE5300 board, 2026-12-08, `tools/isa/hwt_filt16.py` and
`hwt_filt32.py`; strided 2x2 textures, LINEAR halfway between two texels):

| codes | texel | halfway between 0x0000 and 0x5a5a (16-bit) or 0x000 and 0x100 (low half of 32) |
|---|---|---|
| 0x07-0x0a | 16 bits | 0x2d2d: **filtered as unorm16** |
| 0x0b | 16 bits | 0x565a: **filtered as F16** (half of 203.25) |
| 0x0f, 0x10, 0x15, 0x16 | 32 bits | 0x0080: a 16-bit low channel filtered |
| 0x11 | 32 bits | 0x0000 (F16 pair? 0x100 is an F16 denormal) |
| 0x0c, 0x0d, 0x12, 0x13, 0x14, 0x1e, 0x1f | 32 bits | unfiltered here, or bytes (the carry is lost) |

So the TPU filters 16-bit channels.

**Both halves** (2026-12-09, `hwt_filt32h.py`). The 2x2 texture's row 0 is
0x00000000 then 0xa5a55a5a. LINEAR halfway between them gives:

| code | halfway | the two halves |
|---|---|---|
| 0x0f | 0x52d32d2d | **two unorm16** (0xa5a5 / 2, 0x5a5a / 2) |
| 0x10 | 0xd2d32d2d | **two snorm16**: 0xa5a5 is negative, and half of it is 0xd2d3 |
| 0x11 | 0xa1a5565a | **two F16** (half of -0.0222 and of 203.25) |
| 0x15 | 0x0052ad2d | top byte forced to 0, the rest not 16-bit |
| 0x16 | 0x5352ad2d | not two 16-bit halves |

NEAREST returns the texel unchanged with each of these codes. So 0x0f holds
two unorm16 channels that the TPU filters. An sRGB texture stored decoded as
two such planes (R and G, B and A) would be filtered after the decode, as GL
asks.

**In use** (2026-12-09, dEQP-GLES3 on hardware). The driver now does that
(`sgx_tex_srgb16`). Twiddled, mipmapped (trilinear), 2D array and cube
layouts all filter right with 0x0f. An NPOT texture with REPEAT or
MIRRORED_REPEAT doesn't. In `texture.wrap.astc_*_srgb.*repeat*_linear`, 19 of
the cases fail with 0x0f and pass when the same texels are sampled as RGBA8
through 0x0d. So those textures keep the shader's taps.

**H1.** Hook: a test-supplied end-of-tile program that writes the frame's own
target works (`eot_own`: RT 0x11111111). One that ends on RT2 alone works
too (`eot_rt2_only`: RT2 0x11111111), so the second target's PBE words are
right. **Any end-of-tile program with a PBE emit that does not end the
program hangs the GPU.** That covers two targets (`eot_twice_k0_f0`), the
same target twice (`eot_rt_twice`) and two targets with a `phas` wait
between them (`eot_twice_phas`). The kernel's job timeout resets it each
time, and the microkernel starts again. So sideband b6-11 is untested: a
second emit needs something the non-final emit lacks. MRT stays unknown, and
the fallback is a 3D pass per target.

## Verdict

- **GL 3.0 can be exposed honestly** if H1 (or the pass-per-target fallback)
  gives four or more color outputs. Real 4× multisampling is there (H6, a
  capture); it needs a uAPI samples field and the driver's half. Mesa's fake
  MSAA (`fake_sw_msaa`) is not an option. Everything else in 3.0 has a path that
  needs no fact we lack: shader packing for ≤ 32-bit float and integer
  targets, the 0x12 and unorm sampler formats plus shader conversion for
  sampling, st's RGTC decompression, sRGB in the shader, CPU-side vertex
  formats. Transform feedback has a `st` path (H4) and the CPU `draw`
  module as its fallback. Occlusion queries are the weakest link: no path is
  known, and conditional render depends on them.
- **GL 3.1 adds nothing the hardware has to do** beyond 3.0: instancing by
  per-instance draws, UBOs by `ld.a.d` (which runs today), snorm by shader
  conversion, primitive restart on the CPU. It's driver and compiler work.
- **GL 3.2 is not planned.** The hardware has the adjacency primitives (one
  VDM bit) but no geometry-shader stage that any probe reached
  (H10, 2026-12-24): a vertex task emits one vertex, and nothing hands a
  primitive to a program. Running geometry shaders on the CPU (the `draw`
  module) was ruled out (decision, 2026-11-11). What remains is the GPU path
  in "Geometry shaders on the GPU": compiler and gallium work, no microkernel
  or kernel change, a geometry draw costing two kicks. Depth clamp, seamless
  cube maps and the other 3.2 pieces in the table above stay recorded, but
  nothing is built for them until that is decided.

**Targets: OpenGL ES 3.0 first, then GL 3.1 (GLSL 1.40)** (2026-11-16). Until
the pieces below work, Mesa's versions stay at ES 2.0 and GL 2.1, but each
extension can be exposed on its own as it passes. ES 3.0 adds to the shared list
below: GLSL ES 3.00 with the integer path on by default, 3D textures ≥ 256 and
its sampling formats ("OpenGL ES 3.0"). The pieces a clean 3.1 needs: real 4× MSAA (H6), occlusion queries (H5), MRT and
the render and sampler formats (H1-H3), transform feedback (H4), UBOs,
instancing and primitive restart.

What's emulated, in one list: RGTC (st), R11G11B10F / RGB9E5 sampling (shader
unpack), snorm (shader), integer sampling (shader scale or `ld`), sRGB
(shader), float filtering beyond what the TPU filters (four taps), primitive
restart and provoking vertex (CPU), instancing (one draw per instance),
texture arrays (dependent samples at a layer address), clip distances 7-8
(discard).

## Order of work

Driver-side pieces that need no new hardware fact come first; each goes in
behind its cap only when piglit and dEQP pass it.

1. CPU-side vertex and draw features: `NV_primitive_restart`,
   `ARB_draw_elements_base_vertex`, half-float and BGRA vertex formats,
   provoking vertex first (see "Status").
2. Formats by swizzle and conversion: R8 and RG8 (`ARB_texture_rg`'s 8-bit
   part, and RGTC through st), rectangle textures, then 8-bit snorm (decode
   in the shader, four taps when filtered, as sRGB).
3. Instancing by per-instance draws, `gl_InstanceID` from a driver constant
   (see "Status").
4. UBOs (the driver's half: addresses in SA; the compiler's half: `ld.a.d`).
5. The box tests: H2 and H1 (one slot covers H1-H3), then a replay of the
   4× capture on the open stack and an MSAA FBO capture (H6), H5, H4. The
   uAPI samples field goes to the kernel driver's owners.
6. Render targets: shader packing for 32-bit float and integer formats, then
   MRT once H1 says how.
7. Float and integer sampling formats (H2), texture arrays, transform feedback
   (H4), occlusion queries (H5), conditional render.
8. For ES 3.0: the integer path (`glsl130`) and UBOs on by default,
   `essl_feature_level` 300, 3D textures ≥ 256 (the volume layout, TEX.md
   section 14), the ES sampling formats, then dEQP-GLES3. Items 6 and 7 come
   before GL 3.1's own pieces (GLSL 1.40, rectangle textures, TBOs).
9. GL 3.2 is not planned (see "Verdict"); if it is, "Geometry shaders on the
   GPU" is the plan.

Outside contributions go in the same way: small PRs on dev, one feature
each, behind its own cap.


## Default-on ledger: GL 3.1 and ES 3.0 with no `SGX_DEBUG`

What still stands between dev and Mesa reporting OpenGL 3.1 (core and
compatibility) and OpenGL ES 3.0 with no switches, and between that and an
honest 3.1 / 3.0. Checked: on dev by default. Measured on a CE5300 board
(SGX545 rev 1014) unless it says otherwise; the piglit numbers are the GL 3.0
and 3.1 lists (3,721 tests) on dev 44f883b4 with every switch, 2026-12-07:
3,049 pass, 502 fail, 17 crash, 5 flake, 4 missing, 144 skip.

### The switches

ES 3.0 is on by default (#64): `glsl130`, `ubo`, `vtf`, `tex3d`, `xfb` and
`bigvary` need no switch. GL 3.1 / GLSL 1.40 is on by default (#262), which
turns on `tbo` and `cbf` as well. With all eight, Mesa reports GL 3.1 / GLSL
1.40 in both profiles and ES 3.0 with no version override.

- [x] `glsl130`, `ubo`, `vtf`, `tex3d`, `xfb`, `bigvary` on by default, each
  with a `no…` switch to turn it off: ES 3.0 default on (#64, "The ES 3.0
  switch" in "Status").
  dEQP-GLES2 against dev: no pass → fail, 319 skip → pass. What it still
  costs on the GL 2.1 piglit list (default switches against all of them, 43
  pass → not pass on the 7,209 tests both run):
  - [x] 26 `glsl-1.10` `varying-packing` cases and 2 `glsl-max-varyings`:
    `bigvary` advertised more varyings than desktop GL could pack; the
    ones past the sets now go through memory (class J, #449);
  - [x] 7 format subtests went to skip (RGB10, RGB10_A2, SRGB, SRGB8 alpha
    test and blending, `fbo-srgb`);
  - [x] `generatemipmap` RGB565 NPOT and R3_G3_B2 NPOT,
    `user-clip-all-planes`, `sized-texture-format-channels`: these and the
    7 pass on dev 89310bcc with the default switches (2026-12-22, a CE5300
    board, piglit `!opengl 1.0`-`2.1`, the fbo, sRGB and texture lines of
    the GL 2.1 list and `temp-array-indexing`, 10,780 results). The same
    run with `SGX_DEBUG=noglsl130` on the same boot passes nothing the
    default run doesn't, but for the flake below;
  - [ ] `temp-array-indexing` in a loop: a flake, not a cost of the
    switches. The vertex loop cases drop a rect now and then (the probe
    reads the clear color), about 1 run in 20-70, with and without
    `noglsl130`; the NIR and the program are the same either way. Not a
    lost `I1` after an efo chain: with the chain's last efo `nosched` it
    still dropped 2 in 72. Open;
  - [ ] `streaming-texture-leak`: not a cost of the switches either. Out of
    memory in 20 s in both modes: the textures destroyed in a frame waited
    for its submission, and nothing submitted it. #489.

  Not on dev 89310bcc in either mode, though they passed on the Dec 7 GL
  2.1 run: `arb_depth_texture` `fbo-generatemipmap-formats` (all four
  depth formats: 15 where 7 is expected), `fbo-stencil` `copypixels` and
  `drawpixels` for `STENCIL_INDEX1`/`4`/`8`/`16` (since Dec 8: stencil 0x01
  where 0x33 is drawn), and `copypixels-draw-sync`, a timeout with three
  jobs (107 s alone).
- [x] `tbo` on by default (#262), `notbo` to turn it off. GLSL 1.40
  needs buffer textures, so GL 3.1 does. piglit's buffer-texture lists pass
  with it (97 pass, 11 skip, no fail; "Buffer textures" in "Status").
- [x] `cbf` on by default (#262), `nocbf` to turn it off:
  `ARB_color_buffer_float` is a GL 3.0 gate. st clamps colors in the shader;
  Mesa leaves it out of core contexts.
  With both, dev reports GL 3.1 / GLSL 1.40 with no switch. On the GL 3.0
  and 3.1 lists against dev ac28cf9d (GL 2.1 there): 2,497 skip → pass and
  no pass → fail; dEQP-GLES2 is test for test the same.

- [x] `flatmixed` on by default for v0.3.0, `SGX_DEBUG=noflatmixed` to
  turn it off: `interpolation-mixed` (class D, "Flat varyings") passes.
  Only a program whose flat outputs share inputs with interpolated ones
  pays, and that program was drawn wrong without it: the vertex program
  goes twice and the draw is gathered on the CPU (sgx_flatbench mixed,
  3.41 → 15.27 ms a draw, as an own-input flat output costs). Against dev
  cb138197 on a CE5300 board: glmark2's full suite at 76 with it and
  without, every scene within noise; 14 of 4,308 dEQP-GLES3 programs
  differ, at the same sizes.
- [ ] Off by default for their cost, and so known failures in v0.3.0 (on,
  the rows they fix pass):
  - `SGX_COMPILER_DEBUG=fsanyloops`: `fs-discard-exit-2` (class H). Every
    fragment loop with no bound gets the quad vote, not only one whose exit
    depends on a discard. Since #540 the vote skips its memory while the
    deciding instance still runs the loop, but it still costs: an unbounded
    `while` in `sgx_divloop b 3000 w`, 3.56 ms a frame with the plain
    break, 4.73 with the vote (it was 6.00 before #540; a CE5300 board,
    2026-12-23). The 78 of 3,481 dEQP-GLES3 loop, discard and function
    fragment programs it touches are 3.3 times the words. The fast path
    that would let it go on by default: the vote only on loops whose exit
    depends on a discard, found at compile time, so other loops pay
    nothing (not started);
  - `SGX_DEBUG=cubelod`: `tex-miplevel-selection` `texture() Cube` and
    `GL2:texture() Cube` (class A, one subtest each). A cube sample of a
    varying is the PDS's, and the hardware's cube LOD is coarse at large
    derivatives. Measured on a CE5300 board against the exact LOD (the
    derivative of the face coordinates), with 2 to 4 pixel rectangles on a
    32 cube: about 1% of pixels miss at LOD 1 and 45% at LOD 4. The rate
    is the same in quads that are fully covered and on one face as in
    partly covered or face-crossing ones, so neither coverage nor seams
    predict a miss, and no test cheaper than the program's own LOD does.
    A face edge alone doesn't move it: with a quad's edge cutting any one
    pixel, the hardware read the right level. The TPU's LOD is the quad's
    own difference of d/|ma| (the projected direction): a program taking
    that difference missed the same pixels as the hardware on every
    one-face quad, at every LOD. It leaves out how the face coordinates
    bend inside the quad, which grows with the angle a pixel spans.
    piglit's small cubes at high levels are that regime. With the switch
    the program works the LOD out (`cube_lod`): about 28 instructions
    where the PDS sampled alone, 857 → 116 fps on a cube-only fill of
    nearest mipmapped cubes (#525). It touches desktop GL's mipmapped
    cubes without seamless filtering, and ES's with both filters NEAREST;
    ES's LINEAR cubes are seamless, their LOD the program's already.
    The program's LOD is exact (the face coordinates' derivative, each
    pixel's own major axis) where the shader gives a bias or gradients
    (#565). Where it doesn't (`cubelod`, MIN_LOD, seamless LINEAR) it is
    the direction's derivative over |ma|, which reads a level low at
    turning face edges and missed 19% of a 54,000-pixel cube probe's
    pixels; dEQP's tolerance and piglit pass it. `SGX_DEBUG=cubelodexact`
    makes those exact too: about 17 instructions more each (24 → 41 for a
    `cubelod` sample, 175 → 182 for seamless LINEAR), 116 → 58.5 fps on
    that fill with `cubelod`, 58.7 → 57.8 fps seamless (docs/PERF.md, "Cube
    LOD"). It fixes no conformance row.

### GL 3.1's features

- [x] `ARB_draw_instanced` (a draw per instance), instance divisors
- [x] primitive restart (split on the CPU)
- [x] `NV_texture_rectangle`
- [x] `EXT_texture_snorm` (with `glsl130`)
- [x] `ARB_copy_buffer` (gallium's copy)
- [x] `ARB_uniform_buffer_object` (`ubo`, #64); dEQP-GLES3 `ubo` 2,357 of
  2,357
- [x] 16 vertex texture units (`vtf`, #64)
- [x] buffer textures (`tbo`, #262)
- [x] GLSL 1.40 (follows from `ubo` and `tbo`, #262)

### Limits GL 3.0 and 3.1 ask for that Mesa doesn't check

- [x] `MAX_FRAGMENT_UNIFORM_COMPONENTS` 1024: 896 (ES 3.0's 224 vectors).
  Constants past SA already load from memory, so 256 vectors cost nothing
  new (#244).
- [x] `MAX_DRAW_BUFFERS` 8: 4. A draw already runs once a buffer it writes
  (#245).
- [x] `MAX_VARYING_COMPONENTS` 64. The ten coordinate sets hold 40; the
  rest go through memory (class J, "Varyings past the ten sets", #449).
- [x] `MAX_ARRAY_TEXTURE_LAYERS` 256, 16 vertex and fragment texture units,
  32 combined, 12 uniform blocks a stage, 2^27 buffer texels, 8 clip
  distances, `MAX_SAMPLES` 4.

piglit's `minmax` (3.0, 3.1, `arb_uniform_buffer_object`), `bound-resource-limits`
and the six `built-in constants` cases (`gl_MaxDrawBuffers`,
`gl_MaxFragmentUniformComponents`, GLSL 1.30 and 1.40) are class G below.

### Conformance: the piglit GL 3.0 / 3.1 failures by class

| class | tests | what | with |
|---|---:|---|---|
| A | 225 | non-2D texture levels: 1D, 1D/2D arrays, 3D and cube pick or fetch the wrong level; `*Offset` on 2D; cube `textureSize`; 2DShadow `tex-miplevel-selection` crashes (16) | #289; 119 left, below |
| B | 188 | integer textures: 16-bit formats draw nothing, border colors, 32-bit LA/RGB | #234, #238; 55 left, below |
| D | 44 | `flat` ignored (interpolated) | #232; `interpolation-mixed` passes with `flatmixed`, on by default since v0.3.0, below |
| F | 19 | transform feedback: `BindBufferRange`, `order`, structs, primitive restart with xfb, max varyings | fixed, below |
| C | 18 | integer and float render targets (`required-*-attachment-formats`, `clearbuffer-mixed-format`) | #234, #235, #238; the last 2 (16-bit norm sizes) pass with #474, below |
| E | 10 | clip distances that vary per vertex don't clip | fixed, below |
| G | 10 | limits (above) | J only, below |
| H | 10 | compiler: `isinf` (6) and `isnan`, open-coded `bitfieldReverse`, a `uint` loop that wraps, `fs-discard-exit-2`; `varying-packing-mixed-types` is D and J (flat varyings packed to the limit) | 2 left, below |
| I | 3+1 | `BindFragDataLocation` / `GetFragDataLocation` (each stops at `MAX_DRAW_BUFFERS` < 8); `gl30basic` aborts | fixed, below |
| J | — | desktop GL's 64 varying components (above) | #449: `minmax` 3.0/3.1, `built-in constants` 1.30/1.40, `varying-packing-mixed-types` and 24 `varying-packing-simple` integer cases fail → pass |

Class F passes on dev 1933fba3 with no switches (2026-12-21, under Xorg/GLX,
each test alone): all 15 that failed on 44f883b4 (`position` `range`,
`render range`, `primgen range` and `primwritten range`; `order` with arrays
and elements for points, lines and triangles; `primitive-restart-xfb`
`generated`, `written` and `flush`; `max-varyings`), and the plain
`position` and `position render` controls. Not bisected: 635 commits apart.
- [x] `structs_gles3 basic-struct` (`error`, `get`, `run`, `run-no-fs`):
  piglit-runner recorded no result on 44f883b4; all four pass on 1933fba3
  (same run as class E below).

Class E passes on dev 1933fba3 with no switches too (2026-12-21, same setup):
all 10 that failed on 44f883b4 (`vs-clip-distance-` `all-planes-enabled`,
`bulk-assign`, `in-param`, `inout-param`, `out-param`, `retval`,
`uint-index` and `primitives`; `fs-clip-distance-interpolated`;
`clip-plane-transformation pos`), and the `vs-clip-distance-enables`
control. The NIR dump of `all-planes-enabled` shows the driver compiled it
(`clip_distance_array_size: 8`). Not bisected.

Every other class, rerun on dev 030005e0 with no switches (2026-12-21,
same setup, 311 runs; 0 job timeouts, 0 faults). Of the Dec 7 not-pass
results (44f883b4, every switch) these are left:

- A: 119 of 225. Shadow samplers in `tex-miplevel-selection` (54: 1D,
  1D array, 2D, 2D array, rect and cube shadow; the 2DShadow cases fail
  now, no crash), `cube` (4), `2D` and `3D` `textureProj` (one each); `texelFetch`
  on 1D, 1D array and 3D (2D array passes), vertex and fragment; vertex
  `textureSize` on cubes (fragment passes); `copyteximage 1D_ARRAY`,
  `array-depth-roundtrip`, `depth-cube-map`, `sampler-cube-shadow`,
  `fbo-generatemipmap-array RGB9_E5`. `*Offset` on 2D, 1D and 1D array
  levels, 2D array and 3D levels pass.
- B: 55 subtests of `texwrap formats`: 16-bit and 32-bit RGB, RGBA
  and LA (and alpha, intensity and luminance in a few variants), and the
  swizzled border color on RGB and RGBA. `fbo-integer-attachments` isn't in
  the board's piglit. Cause (2026-12-22, a CE5300 board, `sgx_wrapprobe`):
  not the wrap. The TPU clamps planar reads at and past every edge, and
  repeat, mirror and border match too. texwrap samples in an else arm
  (`if (use_offset) ... else texture(...)`), these formats are planar
  (dependent samples), and the driver's branch to the arm landed past the
  `smp` it had put in at the arm's start (`insert_samples`), so the unpack
  read a stale register. Fixed: a branch lands on the samples at its target
  (#458). The swizzled border color was a second bug: the program put the
  border in after the view's swizzle had gone on the texel, so it came out
  unswizzled. st now swizzles the border (`texture_border_color_quirk`,
  #458).
- C: `required-sized-texture-formats` (3.0, 3.1) wanted the 16-bit norm
  formats (`R16`, `RG16`, `RGB16`, `RGBA16` and the snorm ones) stored with
  16 bits; they were 8-bit stand-ins. #431 stored them as F32 planes, a
  plane per channel, which the TPU does not filter: a `LINEAR` sample was a
  dependent read a plane and four taps a channel in the program, 6–13x
  slower than the stand-in on the draws that sample them (other draws were
  unchanged). #474 samples a 2D texture from a copy laid out as RGBA8 of the
  same size, 16-bit pairs a word (one word for `R16`/`RG16`, two for
  `RGBA16`), read with T1 0x0f (unorm16) or 0x10 (snorm16), which the TPU
  filters (H2 above). On a CE5300 board, 256x256 `LINEAR`, 512x512 target,
  ms a draw: `R16`/`RG16` 2.51 (stand-in 2.01, F32 planes 12.3/14.0),
  `RGBA16` 3.50 (2.01, 20.4), mipmapped 5.49 (2.01), `RGBA16_SNORM` 3.76
  (3.49, 20.4); RGBA8 draws unchanged. The F32 planes render a pass a
  channel (H1: a second PBE emit hangs the GPU), so rendering into `RGBA16`
  was 8.0 against 2.0 ms; a 16-bit unorm texture is instead moved to a
  hidden 8-bit twin (RGBA8 for `RGBA16`, RGBX8 for the others: an R8 or RG8
  target is a read-modify-write of the tile, and X keeps a `DST_ALPHA` blend
  at 1) the first time it is bound as a color buffer or blitted into, and
  framebuffers, views and GPU blits use the twin from then on, R16's and
  RG16's missing channels read as 0, 0, 1 through the view's swizzle; maps
  carry texels across, so CPU paths still see 16-bit data. Rendered into,
  such a texture keeps 8 bits a channel, as the stand-in did. Render ms
  (512x512): `R16`, `RG16`, `RGBA16` 2.01, 2.01, 2.01 against 2.01 on dev.
  Memory: the copy on top of the planes, 2x (`R16`), 3x (`RG16`), 6x
  (`RGBA16`) the stand-in, and the twin on top of those once rendered into
  (the planes and copy are kept). The F32 planes are still read for arrays,
  cubes, 3D, the vertex stage, border wrap, and NPOT repeat (0x0f filters
  across the word seam). On by default; `SGX_DEBUG=nonorm16` keeps the 8-bit
  stand-ins and with them no `ARB_ES3_compatibility` / `EXT_texture_norm16`,
  `SGX_NO_N16=1` turns the copy off and `SGX_NO_RT8=1` the twin. Board runs
  (2026-12-22, a CE5300 board, surfaceless, dev 89310bcc against #474
  0e4cb194, 0 job timeouts): both cases pass, `teximage-colors` for the
  16-bit formats goes from warn to pass, `fbo-blending-formats
  GL_ARB_texture_rg` from fail to pass, dEQP-GLES3 `fbo.*`,
  `fragment_ops.*`, `color_clear.*` and `texture.format.*` give the same
  5736 pass, 27 fail, 51 skip on both, and the 1764 programs of
  `color_clear.*` and `fbo.color.*` are the same words on both;
  `sgx_perfmicro` `rows` 76.20 against 76.47 fps on dev (3 ABBA passes). A
  plain read of a varying goes to the PDS like any 2D sample
  (`tex_n16_pds`): plane 0 with the unit's state, `RGBA16`'s plane 1 with
  that state one plane on, in state slot unit + 16; the others stay the
  program's (dependent, a mipmapped one with gradients), as with
  `SGX_NO_N16_PDS=1`. ms a draw, PDS against dependent (stand-in 2.01):
  `R16`/`RG16` 2.50 (2.51), mipmapped 2.50 (3.26), `RGBA16` 3.01 (3.49),
  mipmapped 3.01 (5.49), `R16_SNORM` 2.51 (2.75), `RG16_SNORM` 2.75 (2.98),
  `RGBA16_SNORM` 3.47 (3.76), mipmapped 3.47 (5.51), the same pixels either
  way. dEQP-GLES3 `texture.format`, `filtering`, `mipmap`, `specification`
  and `fbo.color` pass on both (3444); the only programs that change are the
  2D EAC R11/RG11 ones (st stores those as R16/RG16).
- D (rerun on its own, same day and kit: 44 runs, 0 job timeouts, 0 faults;
  the generated tests are under piglit's `generated_tests`, and
  `glsl-packed-back-color` was run from a local copy): 42 of 44 pass:
  the 42 generated `interpolation-{flat,none}-*` cases.
  `interpolation-mixed` failed: a `flat` float next to a `smooth` and a
  `noperspective` one was interpolated (0.36 to 0.58 where 0.75, the last
  vertex's, is expected). It passes with `flatmixed` ("Flat
  varyings"; a351b4e5 over dev 8105153b, 2026-12-21; opt-in from #433,
  on by default for v0.3.0). `glsl-packed-back-color`
  isn't a result: the board's `shader_runner` doesn't know `frontface cw`.
- G: `bound-resource-limits` and `max-samplers` (both) pass. `minmax` (3.0,
  3.1) and `built-in constants` (1.30, 1.40) fail only on
  `MAX_VARYING_COMPONENTS` 32 < 64, which is J.
- H: `fs-discard-exit-2` (below) and `varying-packing-mixed-types` (64
  components where the ten sets hold 40: J). `isinf`, `isnan`,
  `bitfieldReverse` and the `uint` loop pass.
- I: all pass, `gl30basic` too under X.

Class A, by part. On ac28cf9d the GL 3.1 list fails 127
`tex-miplevel-selection` cases, about 60 `texelFetch` / `texelFetchOffset`
and 8 `textureSize`.

- [x] A 1D and 1D array levels (`tex-miplevel-selection` without an offset
  or a shadow sampler, 16 cases). A 1D texture is a 2D one a texel high
  (`lower_1d`), but its samples missed two of the 2D paths. MAX_LEVEL below
  the chain: a 2D texture gets a tail, a cube or volume the shader's LOD
  clamp (`lod_ctl_unit`), a 1D view neither, so it read past MAX_LEVEL; it
  takes the clamp now. Implicit LOD: `lower_1d` builds the coordinate, so
  the sample is dependent, and the hardware takes a dependent sample's LOD
  from the covered pixels of a quad only (base level on a small primitive);
  1D samples take theirs from the derivatives now (`lower_dep_lod`), a
  projected one divided in NIR first (#289)
- [x] A `*Offset` on 2D, 2D array and float (planar) textures: an offset is
  in texels of the level the sample reads, where `nir_lower_tex`'s
  `lower_offset` divided it by the base level's size. The program picks the
  level from an explicit LOD and adds offset / max(size >> level, 1)
  (`lower_offset_level`, `npot_sample`, `plane_texels`). dEQP-GLES3
  `texture_functions` 445 → 541 of 586 on dev adea4e0b; the 45 left fail
  without an offset too (vertex `textureGrad`, float 2D-array and 3D LOD,
  `samplerCubeShadow`). SGX545 only
- [x] A `1DShadow` and `1DArrayShadow` `tex-miplevel-selection` (24):
  all pass since #438. Two causes: a render into a depth texture only
  reached level 0 of a 2D one (the ZLS buffer now follows the attached
  level and layer), and a 1D depth texture kept rows, which the sampler
  reads at the base level for every LOD (it now gets the twiddled chain a
  2D one has)
- [x] A 2DShadow `tex-miplevel-selection` (16): 15 pass since #438 (the
  ZLS cause), `textureProj` 2DShadow since #572: the PDS never projects a
  shadow sample, so a projected one was dependent and read the base level
  at every LOD; it now takes `lower_dep_lod`'s LOD from the divided
  coordinate's derivatives (the GL2 `textureProj` 2DShadow case too)
- [x] A rectangle and cube shadow `tex-miplevel-selection` (12 on the GL 3.1
  list, and the GL2 and `*GradARB` rectangle ones): every compare came back
  0 at level 0. A render into a rectangle's or a cube face's depth stayed
  in the ZLS buffer: only 1D and 2D depth textures and their arrays
  brought it to the sampled copy (`zls_texture`), so the samples compared
  with stale depth. Rectangles and cubes take that path now, with the face
  as the layer. On a CE5300 board under Xorg, every gpu-profile test with
  shadow or depth in its name (1,074) against dev cb138197: 15 fail → pass,
  none the other way. A draw that samples a rendered rectangle or cube
  depth texture now pays the readback and re-encode a 2D one does
- [ ] A LINEAR shadow sample is one compare of the nearest texel by
  default, not the four filtered compares (percentage closer) ES 3.0 asks
  for. The TPU filters neither the F32 depth nor the compare's result
  (TEX.md section 15), so the filter is four `smp.pcf` taps and their mix
  in the shader (`lower_shadow_filter`, #385). That costs a LINEAR shadow
  sample about 4x: 2.49 → 9.34 ms a draw for a 512x512 quad sampling a
  256x256 depth16 texture, and 5.7x with a NEAREST minifier, where the
  shader also works out the LOD from derivatives. It is opt-in:
  `SGX_DEBUG=shadowpcf`, or driconf `sgx_shadow_pcf` (an environment
  variable of that name works too). With it, dEQP-GLES3
  `texture.shadow.2d*` gains 84 QualityWarning → Pass. Without it those
  cases stay QualityWarning, a verdict that passes conformance. SGX545 only
- [ ] A 3D and cube levels (taken: GL 3.1 class A session, 2026-12-21)
- [ ] A `texelFetch` on 1D, 1D array, 2D array and 3D, every sampler type
  (taken: GL 3.1 class A session, 2026-12-21)
- [ ] A vertex `textureSize` on cubes (taken: GL 3.1 class A session,
  2026-12-21)

Class G, H and I, test by test. #244 to #247 together, against dev
2b204289 on a CE5300 board with every switch: 20 fail → pass, 0 pass → fail
on 778 piglit tests, none on dEQP-GLES2.

- [x] G `built-in constants` (1.30, 1.40) `gl_MaxDrawBuffers`: 8 draw buffers
  (#245)
- [x] G `built-in constants` (1.30, 1.40) `gl_MaxFragmentUniformComponents`:
  1024 components (#244)
- [x] G `minmax` (3.0, 3.1, `arb_uniform_buffer_object`): #244 and #245
- [x] G `bound-resource-limits` passes on 030005e0 (not bisected).
  Before: its vertex program samples 8 `RGBA32F` textures. Each is four R32 planes (`tex_r32x4`), and each plane has its
  own dependent texture state, so 32 states take 128 SA words after sa10 and
  the program would need up to sa137. The driver skips the draw. The counts
  agree; SA just can't hold that much state. To fix it, keep the states that
  don't fit in memory and load each into temps before its `smp`, the way
  the compiler already samples with a state in registers (`state_reg`)
- [x] G `!opengl 2.0` `max-samplers` and `max-samplers border` pass on
  030005e0. Before: a loop over
  the 16 sampler units stays a loop past `max_unroll_iterations` 8, and
  GLSL 1.10 refuses its sampler indexing at link. Unroll up to 16
  (#268)
- [x] H `fs-isinf-vec2/3/4`, `vs-isinf-vec2/3/4`: a float compare is a test
  of a - b, and inf - inf is NaN, so `abs(x) == inf` is never true. Compare
  with infinity as integers (#247)
- [x] H `isinf-and-isnan`: `x != x` is true of an infinity for the same
  reason; once `isinf` works the test sees both. Test the magnitude bits
  (#247)
- [x] H `open-coded-bitfieldReverse`: `nir_opt_algebraic` makes a
  `bitfield_reverse` the backend lacks; lower it (#246)
- [x] H `vs-loop-uint-induction-overflow` hung the GPU (job timeout and
  reset): ima32's src2 negate subtracts, but a constant found with its float
  sign bit flipped was used negated there, so `i += 0x7fffffffu` became
  `i += 1` and the loop ran 2^31 times. Use the two's complement (#250)
- [ ] H `fs-discard-exit-2` (#279): not discard. Its loop count differs
  from pixel to pixel, and the hardware decides a branch once per 2x2 quad,
  from one pixel of it (ISA.md, "A divergent branch";
  `mesa/tests/sgx_divloop.c`). Every pixel of a quad runs the loop as many
  times as that pixel does. That holds for any loop whose trip count
  differs inside a quad, with or without discard (`for (i = 0; i < n; i++)`
  with n per pixel), so such loops are wrong in GL 3.1 and ES 3.0 today;
  loops with a uniform count are right. Pixels that should stop earlier
  could be kept right by predicating the loop's values on a per-pixel
  "still running" flag. Pixels that should run longer need the quad to keep
  looping while any of its pixels runs, and nothing known gives one pixel
  the other three's state: the derivatives never read the fourth pixel, and
  `f1_22`, `syncs`, `syncend` and `xsyncend` on the branch don't change it
  (they time out or behave like a plain branch). The compiler now runs a
  loop with a divergent break and a known bound to that bound for the
  whole quad, each pixel's values held once it is done (`quad_loops`;
  vertex shader loops are grouped too and get the same). The bound is
  NIR's, or a counter's against a limit whose range is known.
  `sgx_divloop` passes. A vertex loop with no bound (the `order` tests'
  hailstone loop) runs until none of its group's four does, the four
  sharing their flags through memory (ISA.md "Instance slots"). This
  test's loop is still wrong: it steps by a per-pixel `inc` that is 0 at
  one pixel (the one it discards), so no bound can be proven, and fragment
  loops without one keep the plain break. `SGX_COMPILER_DEBUG=fsanyloops`
  gives them the vote too, and the test passes with it (ISA.md "Instance
  slots"). It is off by default for its cost: a store, a load and a wait
  each trip, about twice a 16-trip loop's frame time, paid by every
  fragment loop with no bound, though few of them diverge inside a quad
- [x] I `bindfragdata-link-error`, `bindfragdata-nonexistent-variable`,
  `getfragdatalocation`: 8 draw buffers (#245)
- [x] I `gl30basic` crashes: it asks for a displayed window, which the
  surfaceless runs don't have. It passes under X on 030005e0

### Conformance: the Khronos GL CTS, KHR-GL30 and KHR-GL31

VK-GL-CTS `glcts` (opengl-cts-4.6.8.0, built for x11_glx by
`.github/workflows/glcts.yml`), the `gl30-main` and `gl31-main` mustpass
lists, under Xorg (glamor) on GLX on a CE5300 board with dev 88afa017,
2026-12-23. The context is "3.1 (Core Profile)". No job timeouts, page
faults or GPU restarts. With #539 on top, one more case passes in each list
(`framebuffer_blit.scissor_blit`) and none fails that passed.

| list | cases | pass | fail | skip |
|---|---:|---:|---:|---:|
| `gl30-main` | 878 | 826 | 36 | 16 |
| `gl31-main` | 888 | 831 | 36 | 21 |

**Run it with `--deqp-terminate-on-device-lost=disable`.** Without it every
case crashes, calling through a null pointer: by default glcts calls
glGetGraphicsResetStatus after each case, but it only loads that entry
point for GL 4.5 or `GL_KHR_robustness`. We expose `GL_ARB_robustness`
only. Mesa exposes `KHR_robustness` only with robust buffer access
(`robust_buffer_access_behavior`), and we bound uniform block reads but not
vertex, index or texture buffer fetches yet, so we leave it off rather than
claim it.

The fails by cause (the GL31 names; GL30's are the same):

- Depth textures at mip levels 1 and 2 (24): `texture_repeat_mode`'s
  `depth24_stencil8` and `depth_component16` cases at levels 1 and 2, every
  wrap mode. Level 0 and the color formats pass. A compare on a depth
  texture's rows read the base level, and a level picked for a repeated or
  mirrored axis came from the wrapped coordinate. Fixed by #551.
- Transform feedback of vertex outputs (4): `transform_feedback`'s
  `capture_vertex_*` and `query_vertex_*`, with no message logged; the
  geometry, discard and draw cases pass.
- A scissored depth blit (1): `framebuffer_blit.scissor_blit`. The depth
  and stencil blit refused a scissor and left the destination as it was.
  Fixed by #539.
- The LOD step (1): `texture_lod_basic.lod_selection` samples at a LOD of
  exactly 0.5, and one quad of the readback blends at about 31/64 (131 and
  124 of 255), the other at 1/2. The sample is dependent, so the program
  works out the LOD and the TPU blends at it: this fits a LOD fraction cut
  to steps of 1/64 (the coarse blend weight under "NPOT mipmaps"). Not
  measured further.
- Test bugs (6), features we don't have and the tests don't check for:
  - `transform_feedback3.*` (3) query `GL_MAX_TRANSFORM_FEEDBACK_BUFFERS`
    and `GL_MAX_VERTEX_STREAMS` before checking for
    `ARB_transform_feedback3` or GL 4.0 (INVALID_ENUM). Fixed in VK-GL-CTS
    after 4.6.8.0 (7ec99dff68, "Check proper context for
    transform_feedback3 tests").
  - `frag_coord_conventions.multisample` requires `GL_ARB_sample_shading`
    on GL 3.0-3.2 without checking for it. Fixed after 4.6.8.0
    (fe3269bbf8, "Check required extensions in frag_coord test").
  - `framebuffer_blit.multisampled_to_singlesampled_blit_color_config_test`
    and `_depth_config_test` take multisample textures as given on desktop
    GL (`GL_TEXTURE_2D_MULTISAMPLE` is GL 3.2) and get INVALID_ENUM from
    glBindTexture. Not fixed upstream.

Skipped: `ext_texture_shadow_lod` (15, not exposed), `clip_distance` (3,
GL31), `transform_feedback2`, `CommonBugs` and `texture_lod_bias` (1 each).

### ES 3.0

- [x] The switches above (#64).
- [x] A map or readback waits for the renders it needs until the kernel
  ends them. It gave up after 2 s and decoded what was there before:
  glReadPixels after a render of 4 s returned the old pixels
  (`mesa/tests/sgx_readback_deep`). The wait now goes on while jobs finish
  and gives up only after 12 s with none, past the kernel's five 2 s
  timeouts for a render still drawing (`frame_wait`, SGX545 only).
- [ ] dEQP-GLES3, full mustpass (44,768), on dev 32cfa62a (kernel d333e7da) with
  no switch: 42,705 pass, 1,229 fail, 6 timeouts (the four named below, plus
  `srgb_r8` and `srgb_rg8`), no GPU reset. Earlier, on dev ac28cf9d: 42,173
  pass, 1,682 fail, 4 timeouts. The fails are mostly `texture` (1,220: class
  A and B's ES side) and `shaders` (368), then `fbo` (43) and `fragment_ops`
  (33); `fragment_out` has none left. The timeouts are 3D
  `linear_mipmap_linear` filtering of `r11f_g11f_b10f`, `rgb9_e5`, `rgba16f`
  and `srgb8_alpha8`: on ac28cf9d each job page-faulted at address 0 and the
  GPU reset.
  (On dev 613141d6 with the switches: 39,239 pass, 3,593 fail.) Now 10
  left, on dev c538f14e: "ES 3.0 remaining" below.

### ES 3.0 remaining

dEQP-GLES3, the full mustpass (44,768), on dev c538f14e with no switch
(installed kernel 7.3.3, a CE5300 board, 2026-12-22, deqp-runner, jobs of
50, the CI kit's dEQP data, no skips list): 44,179 pass, 9 fail, no
timeout, 1 flake, 362 warn, 217 skip. No restart, no GPU fault.

Against dev 6be9103a (the same day's earlier run, 34 fail): no case went
from pass to fail. 25 fails now pass: highp float precision (8) and
`packUnorm2x16` (2) with mesa patch 0020 dropped (#516), the float 2D
array `*_mipmap_linear` cases (6, #518), 6 of the 15 `texture.units`
cases (#478), the cube `base_level` cases (2, #498) and the 16-bit depth
blit (1, #501). 24 warnings now pass (`builtin_functions.precision`: the
21 that 0020 caused and 3 `mix.mediump_fragment`), and so do the six 3D
`linear_mipmap_linear` cases that were skipped. The 10 that don't pass:

| group | cases | likely cause | who |
|---|---:|---|---|
| 1 texture units | 9 | cube and explicit-gradient states that don't fit in SA | fixed (#524) |
| 2 flake | 1 | `matrix.mul.dynamic.*_mat3_mat4x3_vertex`, highp this time | open |

Every case, by group: `mesa/src/gallium/drivers/sgx/ci/sgx-gles3-fails.txt`
(and the flake in `sgx-gles3-flakes.txt`), the expectations
`mesa/tests/deqp/run-deqp.sh` runs against. The notes on the groups
fixed since 5f73fe31 are in this file at 3750fadd and at cb138197.

1. `texture.units.all_units` (`only_2d` 3, 4, 8; `only_cube` 1, 2, 3,
   5, 8; `mixed` 7). These programs need more texture state blocks than
   SA holds. #478 compiles such a program again with its 3D samples'
   states from the unit's constants, in registers. The rest kept a
   block per plane in SA: a cube's planar units, and planar units
   sampled with explicit gradients (the 2D ones). #524 moves those too.
   The cubes had faulted when moved before: from the constants a plane
   was the view's 6 layers on, not one face set.
2. `matrix.mul.dynamic.{lowp,mediump,highp}_mat3_mat4x3_vertex`: one of
   the three fails once and passes once in a run (5f73fe31 mediump,
   6be9103a lowp, c538f14e highp). All three are in the flakes list.

### KHR-GLES3 known failure: unsized half-float textures

glcts KHR-GLES3 (mustpass `gles3-khr-main`, 6,498 cases), first run, on dev
15e03aa4 (a CE5300 board, 2026-12-23): 6,262 pass, 3 fail, 233 skip. Two of
the three are a known failure:

- `packed_pixels.varied_rectangle.rgb_format_rgb` and `.rgba_format_rgba`:
  "FBO is complete but expected incomplete". The test makes a texture with
  an unsized `GL_RGB` or `GL_RGBA` internal format and type
  `GL_HALF_FLOAT_OES`, attaches it, and wants the framebuffer incomplete,
  whatever extensions the context has. We expose `OES_texture_half_float`
  and `EXT_color_buffer_half_float`, and the latter says (Dependencies on
  OES_texture_half_float) that textures created with internal format and
  format `RGBA` and type `HALF_FLOAT_OES` are renderable. Mesa's framebuffer
  check (`gles_check_float_renderable` in `main/fbobject.c`) follows it, and
  takes unsized `RGB` the same way as `RGB16F`, which the extension makes
  color-renderable. Unsized float, `UNSIGNED_INT_2_10_10_10_REV` and
  `UNSIGNED_INT_10F_11F_11F_REV` uploads are incomplete, as the test wants.
  The `rgba` case can't pass without breaking the extension; the CTS has
  not changed this check (VK-GL-CTS main, 2026-12).

The third, `framebuffer_blit.multisampled_to_singlesampled_blit_color_config_test`,
was a 4x `R11F_G11F_B10F` renderbuffer, which `EXT_color_buffer_float`
requires; it is not supported now that the extension is off by default (below).

### ES float render targets: `EXT_color_buffer_float` off by default

`EXT_color_buffer_float` leaves out only `RGBA16F`, `R32F`, `RG32F` and
`RGBA32F` from the rule that a renderbuffer format works with up to
`MAX_SAMPLES` samples, so `R11F_G11F_B10F`, `RG16F` and `R16F` must work at
4x. The driver stores float targets as words and F32 planes, which the PBE's
4x resolve can't average, so it renders them with one sample only
(`sgx_is_format_supported`). Mesa patch 0023 has st expose the extension only
when those three formats are render targets at `MaxSamples`, so an ES context
doesn't get it:

- An ES 3.0 context no longer renders to `R32F`, `RG32F`, `RGBA32F` or
  `R11F_G11F_B10F` (renderbuffer storage of them is `GL_INVALID_ENUM`, a
  texture of them attached is an incomplete framebuffer). A WebGL2 page
  that asks for `EXT_color_buffer_float` doesn't get it.
- `RGBA16F`, `RG16F` and `R16F` stay renderable through
  `EXT_color_buffer_half_float`, which promises no multisampling, so they
  are still single-sample only.
- Desktop GL is unchanged: GL 3.0 and 3.1 render every float format, as
  before.
- Mesa patches 0024 and 0025 keep dEQP-GLES3 passing without it: an `R32F`,
  `RG32F` or `RGBA32F` texture attached is `GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT`,
  not unsupported, and `glClearBufferfv` reports a bad buffer or draw
  buffer before an incomplete framebuffer.

To turn it on again for an application that wants float render targets
without multisampling: `MESA_EXTENSION_OVERRIDE=+GL_EXT_color_buffer_float`,
or in drirc, per executable:

```xml
<application name="..." executable="...">
    <option name="mesa_extension_override" value="+GL_EXT_color_buffer_float" />
</application>
```

With it on, 4x `R11F_G11F_B10F`, `RG16F` and `R16F` framebuffers are
`GL_FRAMEBUFFER_UNSUPPORTED`, as before. Real 4x float targets (an
unresolved surface and a resolve in a program at the blit): #585.

## Status

Done in the driver and run on a CE5300 board (2026-11-11): the piglit gate
of 39 `arb_draw_instanced`, `arb_instanced_arrays`, `arb_base_instance`,
`nv_primitive_restart` and `drawelements-instanced` tests gives 30 pass, 7
skip and 2 not built, with no fail or crash. The skips are
`point-vertex-id` (×4) and `arb_base_instance` (×2), which need GLSL 1.40
or GL 3.1, plus `no-core-profile`. dEQP-GLES2 is test for test the uAPI
rev 3 baseline (78 fail, 16638 pass). The fixed-function piglit list loses
five crashes (`getteximage-depth`, `texsubimage-depth-formats`,
`teximage-errors` pass, `copyteximage 1d/2d` fail). Two tests,
`fbo-alphatest-nocolor` and its `-ff` variant, now start and fail: a
framebuffer with no color buffer wasn't drawn (`begin_frame`).

Run 3 (a CE5300 board, 2026-11-12, 2fca2ad9; `docs/log/entries/2026-11-12-0130-gl3-driver.md`):

- A framebuffer with only a depth buffer renders into a color buffer of
  the context's own (`dummy_cb`, made in `set_framebuffer_state` at the
  framebuffer's size and the depth buffer's samples).
- A render is the framebuffer's size, the attachments' intersection. A ZLS
  buffer is loaded only by a render of the size that stored it, so a depth
  buffer used at two render sizes loses its contents but can't be corrupted.
- Depth and stencil reach the CPU copy (`sgx_resource.c`, `zls_read` and
  `zls_write`) in TEX.md section 7's order (`zls_index`). A map of a depth or
  stencil buffer reads back what renders stored (sample 0 of a 4x one), and
  a write goes into the ZLS buffer, which the next render of the buffer's
  size loads. So glReadPixels, CopyPixels and DrawPixels of depth and
  stencil, copies, and depth/stencil blits and 4x resolves (`sgx_blit_zs`,
  nearest, any scale) all go through it.
- **H9 passes**: the order holds for FBOs, 16-bit depth (stored as float32),
  depth-only FBOs and the stencil (one byte per sample after the depth, in
  the depth's order), at 1 and 4 samples, every word (TEX.md section 7).
- dEQP-GLES2 78 F / 16638 P, 0 differences from run 2. The ff list has 4
  differences, all `copyteximage 1d/2d` fail → pass. The GL 2.1 list has 26,
  all fail → pass: the 12 `depthstencil-default_fb` `blit`, `drawpixels-24_8`,
  `readpixels-24_8` and `readpixels-float-and-ushort` cases at 1, 2 and 4
  samples, and `gl-2.0-two-sided-stencil`. No regressions, no GPU resets.
- `sgx_msaa` passes all six cases, the scaled resolve
  (`GL_SCALED_RESOLVE_FASTEST_EXT`) included.

The depth/stencil gate, per test at 1, 2 and 4 samples:

| `depthstencil-default_fb-` | run 2 | run 3 |
|---|---|---|
| `blit`, `drawpixels-24_8`, `readpixels-24_8`, `readpixels-float-and-ushort` | fail | **pass** |
| `clear` | pass | pass |
| `copypixels`, `drawpixels-float-and-ushort` | fail | fail: st draws the depth with a gl_FragDepth shader, which isn't written (ISA.md, `depthf` a guess) |
| `drawpixels-32f_24_8_rev`, `readpixels-32f_24_8_rev` | skip | skip (no ARB_depth_buffer_float) |

Still failing: `fbo-depthtex` (a sampled depth texture rendered into: its
sampler copy isn't brought up from the ZLS buffer), `fbo-alphatest-nocolor`
and `-ff`, `glsl-1.10-fragdepth`. 63 of the 157 gate tests didn't run: the
FBO depth tests (`fbo-depth-*`, `fbo-depthstencil-*` under
`arb_depth_texture`, `ext_packed_depth_stencil`, `arb_depth_buffer_float`,
`ext_texture_array@fbo-depth-array`) were in a chunk where `piglit-runner`
panicked (`lib.rs:1163`, an unwrap of `None`, not a box fault).

Runs 4 and 5 (the second CE5300 board, 2026-11-12; `docs/log/entries/2026-11-12-0800-gl3-driver.md`):

- **gl_FragDepth** is written: `depthf` at the feedback point, pass type 5
  (ISA.md, test H10, exact on hardware), the driver's default since
  a012e986. The ten tests that write it pass, the gate's `copypixels` and
  `drawpixels-float-and-ushort` at 1, 2 and 4 samples included.
- **A depth texture rendered into** is sampled from its ZLS buffer: a draw
  reads it into the CPU copy and rewrites level 0's sampled copy first
  (`sgx_resource_zls_for_sampling`), also after a map (glReadPixels) has
  brought the CPU copy up (62021488). `fbo-depthtex` and
  `fbo-depth-sample-compare` pass (run 33).
  - Level 0 of a 2D texture only: rendering into another level
    (`depthstencil-render-miplevels`) or a layer isn't decoded, and the ZLS
    buffer isn't checked against the attached level and layer.
- **`mixed_framebuffer_sizes` is on** (5de10967), so ARB_framebuffer_object
  and `GL_RENDERBUFFER_SAMPLES`. On the final stack (a012e986), against runs
  2 and 3, nothing goes from pass to fail in the gate (157 tests), the
  multisample list (156), the fixed-function list or the GL 2.1 list. 17
  tests go from fail to pass (the gl_FragDepth ones, `fbo-depthtex`,
  `fbo-alphatest-nocolor` and `-ff`, and the 4x `samples`,
  `renderbuffer-samples`, `renderbufferstorage-samples` and `dlist`) and 17
  from skip to pass (`fbo-deriv`, `depth-clear-precision-check`, five
  `fbo-alphatest-formats` intensity formats, and the 4x `alpha-blending`
  twice, `alpha-to-one-single-sample-buffer 4` and seven `interpolation 0`
  tests); 10 FBO depth tests that never ran before pass.
- **Known failures that the cap lets run** (they skipped before). Against
  plain dev (run 34, 2026-11-13: dev 489bf56f with and without this
  branch, full dEQP-GLES2 and the zs, ms, ff and gl21 lists), these five are
  the only tests that go from skip to fail; nothing goes from pass to fail:
  - `tex-miplevel-selection` (`-nobias -nolod`): the sampled level is one
    below the base level at the top of the chain (level 4 for base level 5,
    max level 5). Fixed (2026-11-25): the driver's MAX_LEVEL tail, see
    "LOD bias and clamps" below.
  - `tex-miplevel-selection-lod` and `-lod-bias`: the LOD bias isn't
    applied (level 0 where bias 1 selects level 1). Fixed (2026-11-25),
    below.
  - `ext_framebuffer_multisample-clip-and-scissor-blit 4 normal`: a 4x blit
    whose rectangles are clipped (source or destination off the
    framebuffer) leaves the destination at its clear color
    (`sgx_blit_resolve`); not diagnosed further.
  - `ext_framebuffer_multisample-alpha-to-coverage-no-draw-buffer-zero 4`
    (four color buffers make it run): alpha to coverage from buffer 0
    when the shader doesn't write buffer 0; not looked at.
- **The FBO depth tests** (64): 28 pass, 31 skip (`ARB_depth_buffer_float`,
  `EXT_texture_array`), 5 fail with and without the cap, so they are known
  failures that don't come from it:
  - `fbo-depth-*-tex1d` for the four depth formats: the failing half is the
    1D **color** texture the FBO rendered into (16×1): texels 0, 2, 8 and
    10 come back green, the rest black. The PBE twiddles a destination by
    its clip width (TEX.md section 10), so it puts texel x of a 16-wide
    target where a 16×16 twiddled tile has (x, 0), x's bits in the odd
    positions; the sampler reads a texture one texel high as a plain row
    (section 1's tiles are min(w, h) square). Those are the only four
    texels where the two agree. A texture level one texel high is now
    rendered linear (`sgx_resource_target`; one row is the same either
    way), **not yet on a board**. A power-of-two level with a side from 2 to 8 (32×4, say)
    can't be rendered in the sampler's layout with either PBE mode and is
    still wrong.
- **Known intermittent: `clipping@fixed-clip-enables`** fails in about 6 to
  14 of 20 runs with the cap and passes 20 of 20 without it (runs 7-15,
  2026-11-12). Every failure is the same probe, (200,175) in the third
  enable set (planes 0-3), white where plane 2 should clip. What is known:
  - It is the render, not the read: the frame is flushed and waited for
    before the probes, the probes read the buffer the frame rendered into,
    and a 10 ms sleep after the wait changes nothing (`SGX_DEBUG=rbsleep`).
  - The driver's `SGX_DEBUG=frame,sync,draw` logs of a failing and a passing
    run are identical apart from the result, so the same command stream
    renders differently run to run.
  - Without the cap piglit renders into the pbuffer; with it, into an FBO.
    `mesa/tests/sgx_clipfbo` repeats the test in an FBO (the planes, the
    four enable sets, a depth/stencil attachment, client vertex arrays,
    piglit's twelve 1x1 float probes, then every pixel) and never fails.
  - Fixed on the way: a vertex program storing only `CLIP_DIST1` enabled
    planes 0-3 without writing them (`fill_clip_dist0`), and a frame that
    goes on for the same memory now takes the new target's buffer
    (`sgxws_begin`). Neither changed this test.
  Not diagnosed further: GPU-side state the driver doesn't log (constants,
  programs, output registers) would need a dump of the job stream.
- **MRT, a pass a color buffer** (four buffers by default, `SGX_DEBUG=nomrt`
  for one; H1 found a
  second PBE emit in one end-of-tile program hangs the GPU). A draw runs once
  for each buffer the shader writes (`gl_FragColor` writes them all), into
  that buffer, with a fragment variant whose output 0 is `FRAG_RESULT_DATA0
  + t` (`remap_outputs`, `gl_FragData` split into a variable an element
  first); the first pass tests and writes depth and stencil, later ones test
  depth EQUAL (a draw that writes no depth: its own test again) and write
  neither, stencil off unless its test writes nothing
  (as the planes: an approximation). Clears go a buffer at a time. On a CE5300 board (run 18,
  2026-11-12): `sgx_mrt` exact in all four buffers with the near quad kept
  where the two overlap; piglit's draw-buffers list goes from 19 skip to 13
  pass, 6 skip, 0 fail under the option; dEQP, the gate, ms, ff and gl21 with
  the option off unchanged against run 11. Run 19 (2026-11-12), every list
  with four buffers, against run 18 with one: no pass → fail.
  - dEQP 78 F / 16637 P: `fragdata.invalid_assign_to_1` pass → skip, as it
    should (it only runs with one draw buffer).
  - ff `arb_draw_buffers@fbo-mrt-alphatest` and ms
    `negative-mismatched-samples` skip → pass.
  - ms `alpha-to-coverage-no-draw-buffer-zero 4` skip → **fail**, not yet
    looked at (alpha-to-coverage from buffer 0 when the shader doesn't
    write buffer 0).
  - zs unchanged; gl21 only fixed-clip-enables (the intermittent above).
- **Integer textures and render targets** (`SGX_DEBUG=glsl130` only, with
  `MESA_GL_VERSION_OVERRIDE=3.0 MESA_GLSL_VERSION_OVERRIDE=130`;
  `mesa/tests/sgx_inttex`, every case passing, run 14):
  - sampled: RGBA8UI, RGBA8I, RG8UI, R8UI (RGBA8 storage, T1 0x0d, the
    compiler's byte unpack), R32UI, R32I (T1 0x12, the raw word), and RG32UI,
    RGBA32UI, RGBA32I stored **planar**, an R32 plane a channel at
    `sgx_tex_plane_stride`, a dependent read a plane (the compiler's
    `tex_r32x2` / `tex_r32x4`; the read's plane is added to its state's
    address);
  - **mipmapped** (2026-11-25): a 2D R32, RG32 or RGBA32 texture (integer
    or float) of power-of-two levels is stored as an RGBA8 one is, each
    plane a twiddled chain to 1x1, and sampled through 0x0c, which returns
    the word unchanged (H2), with NEAREST forced: the sampler picks the
    level and wraps (`sgx_tex_word_chain`). The strided layout has no
    chain, so every level read the base level. A plane read is dependent,
    so it takes its LOD from the derivatives (`lower_dep_lod`), plain
    samples included. Depth textures, NPOT ones and the rest stay strided.
    dEQP-GLES3, the 648 integer-format texture cases (on dev with 2D
    arrays, transform feedback and the ES 3.0 switch merged in): 16 fail
    → pass, `basic_teximage2d` and `basic_texsubimage2d` 2D of R32, RG32,
    RGB32 (stored RGBA32) and RGBA32, signed and unsigned; none pass →
    fail. A single level of each already passed `texture.format.sized.2d`.
    Still failing there: 16-bit integer formats (no driver format: st has
    no fallback for R16UI; since 2026-12-07 R16, RG16 and RGBA16 UI/I and
    RGB10_A2UI are a 32-bit word a channel, as R32 and the RG32 / RGBA32
    planes, widened on upload and narrowed on readback
    (`sgx_tex_int_conv`), sampled and rendered, one sample), NPOT mipmaps;
    cubes of the 32-bit ones since #187, below;
  - **cube maps** (2026-12-04, #187): R32, RG32 and RGBA32 cubes, integer
    and float, the half floats among them, are six faces of word chains a
    plane, sampled through 0x0c with the face and level the sampler's
    (TEX.md §8); the compiler's plane reads take a cube's direction as it is
    (`tex_r32x2` / `x4`), and LINEAR on a float cube is four taps in the
    shader (`lower_srgb_filter`). With the ES 3.0 switch (#64) and transform
    feedback merged in for the run: dEQP-GLES2 `texture.*` (807 cases) 21
    fail → pass, the half-float cubes of #187 and none other, none pass →
    fail; dEQP-GLES3, the 1,137 cube cases of `texture.*` and
    `texture_functions`, 417 → 535 pass (`format.sized.cube`,
    `filtering.cube.formats`, `units.*.only_cube`, cube `texture_functions`
    of float samplers, `specification` of the float cubes), none pass → fail;
  - rendered: RGBA8UI, RG8UI, R8UI (the word's B, G, R, A bytes, PBE format
    1), R32UI (format 0), RG32UI and RGBA32UI a pass a channel into their
    planes (a later pass tests depth EQUAL, writes no depth or stencil, and
    keeps a stencil test only when the test writes nothing: an approximation), no dither, no blending, integer clears;
  - piglit `EXT_texture_integer`: 7 of 24 pass under the overrides (run 9).
  - Not exposed: Mesa takes GLSL 1.30 only with GL 3.0, and st exposes
    `EXT_texture_integer` only with RGBA32UI/I render targets, which the
    plane passes now give; the switch stays off until the GL 3.0 set is
    there.
- **Uniform blocks** (`SGX_DEBUG=ubo,glsl130`: 12 a stage of 64 KiB,
  `ARB_uniform_buffer_object`). The compiler loads a block with `ld.a.d`
  from the address in constant `SGX_K_UBO + n`. For each draw the winsys
  copies every block the program reads into the frame's general ring and
  writes the copy's address where that constant lives, in SA or in the
  program's memory block (`sgxws_ubo`). A block nothing has written since
  is copied once a frame (keyed on the buffer's id and write count). The
  copies give each draw the contents it was recorded with, so a
  `glBufferSubData` between two draws of one frame is right without a
  flush, at the cost of a copy a draw for blocks written every draw.
  - `load_ubo`'s block n is constant buffer 1 + n: st binds the default
    uniforms as buffer 0 (`load_uniform`) and block i as 1 + i, and nothing
    lowers the default uniforms to a block. So a fixed fragment program
    never reads a `load_ubo` as buffer 0.
  - A load at an offset in a register is clamped to the array it indexes
    (NIR's range; `umin`, so a negative index clamps too), so it can't
    leave the block's copy (#279; `noubocl` turns it off). A pixel that has
    left a loop `quad_loops` runs on reads at its last index, which for
    `a[i]` after `i < n` is one past the array. Such a load, and one at a
    constant offset inside the block, is marked speculatable, so an `if`
    around it is flattened: kept as a branch, it followed one pixel of its
    quad, and a loop of up to 16 trips unrolled into nested `if`s gave the
    quad one pixel's sum (`mesa/tests/sgx_uboclamp`). A block whose bound
    range is smaller than its declaration is not covered.
  - Only with the native integers: the float path's `nir_lower_int_to_float`
    turns a block's byte offset into a float (1280 arrives as 0x44a00000).
  - On a CE5300 board (runs 20-22, 2026-11-12): `mesa/tests/sgx_ubo` exact
    (a vertex block rewritten before every draw of one frame, a fragment
    block, a member at byte 1280, past the load's immediate, a block array
    indexed by a uniform, a block rewritten between two draws of one frame).
  - piglit's 316 `arb_uniform_buffer_object` tests, with the option: 33
    pass, 282 skip, 1 fail. Under GL 3.1 / GLSL 1.40 overrides: **315
    pass, 1 fail** (run 27).
    - Run 21 had 41 pass. 270 of its fails checked the block in the vertex
      program and passed the result on in a `flat out int`, which the
      driver's varying layout sent through an F32 iterator as a raw word.
      With integer varyings split (below), they pass.
    - Two more needed blocks over 16 KiB (32,336 bytes): the size is now
      64 KiB, as in most drivers.
  - The one fail is `minmax`: GL 3.x's 1024 fragment uniform components,
    where the default uniforms give 508 (128 vec4, less st's alpha-test
    slot). Not a block limit. The driver's constants are numbered from 2008
    now (below), so more default uniforms need only the cap and the memory
    block's windows.
  - The default path with this in (run 23): dEQP 78 F / 16637 P and zs, ms,
    ff, gl21 against run 19 unchanged, apart from fixed-clip-enables (the
    intermittent above).
- **Vertex texture fetch** (`SGX_DEBUG=vtf,glsl130`: 16 vertex units,
  `MAX_VERTEX_TEXTURE_IMAGE_UNITS`). The compiler already emitted a vertex
  sample as a dependent `smp` at LOD c48 (or the shader's LOD) under the
  native integers; the driver now takes it. The vertex stage has its own
  samplers and views; a vertex program's texture state blocks go in its SA
  after its constants (from sa10), its smps go in as a fragment program's
  (`insert_samples`), and the draw writes the state words from the vertex
  views. Sizes and level counts (`lower_txs`, `SGX_K_SIZE`, `SGX_K_LEVELS`)
  come from the stage's own views, and a vertex variant is compiled for the
  views bound to its units as a fragment one is (`tex_key`: BGRA order,
  swizzles, depth and the R32 planes, sRGB).
  - On the Clover Trail tablet (SGX545, 2026-11-17), `mesa/tests/sgx_vtf.c` (a
    GLES2 and an ES 3.00 context under `MESA_GLES_VERSION_OVERRIDE=3.0`): a
    color per quad from a 4x1 RGBA8 texture, the sampler's LINEAR filter
    between two texels, a displacement by a height texture (glmark2's
    terrain), a vertex and a fragment unit bound to different textures,
    `texelFetch` and `textureSize`, `textureLod` at levels 0-3 of a 32x32
    texture: all exact. (A texture under 16 on a side that may be rendered
    into is linear and so has no mipmaps: a `textureLod` past level 0 of a 2x2
    one reads level 0, in either stage.)
  - glmark2's terrain runs (1 FPS: its render-to-texture passes are copied on
    the CPU, `SGX_DEBUG=stats`), and Chromium's Skia programs no longer fail
    on `MAX_VERTEX_TEXTURE_IMAGE_UNITS` under ANGLE's GLES backend.

- primitive restart, the NV extension and the fixed index: split on the CPU
  (`sgx_draw_vbo`);
- instancing: one draw per instance, `gl_InstanceID` in vertex constant
  `SGX_K_INSTANCE` as a float (`lower_instance_id`), instanced elements
  fetched at base instance + instance / divisor (`setup_fetch`). A vertex
  shader that doesn't read `gl_InstanceID` gets its instances gathered into
  one draw (`batch_draw`; glamor's text and rectangles, `SGX_DEBUG=noinstbatch`
  to compare); caps
  `vs_instanceid`, `vertex_element_instance_divisor`, `start_instance`. The
  cost is one draw an instance: a draw of thousands of instances becomes
  thousands of draws;
- pure integer vertex attributes keep their bits, with an integer 1 for a
  missing w.

Already there before this work: base vertex (`index_bias`), any plain vertex
format through the CPU gather (half-float and BGRA among them), R8 and RG8
stored as RGBA8 (so st's RGTC decompression has its formats), rectangle
textures (`lower_rect` with the size from `SGX_K_TEXSIZE`).

4x MSAA (4f6cbf2c, on uAPI rev 3's winsys and wip/msaa4-kcalc's header):
4-sample color and depth/stencil renderbuffers when the kernel reports
`rt_max_samples` 4, resolved by the PBE, a per-sample ZLS buffer (the
context's own when no depth buffer is bound), resolves through
`glBlitFramebuffer` as copies. On a CE5300 board (2026-11-11),
`mesa/tests/sgx_msaa.c` passes color and depth at 720×480 and at 256×256
(edge pixels at one, two and three quarters: 311/461/311 and 126/197/123;
per-sample depth keeps red out of the covered samples). Its scaled case
used GL_LINEAR, which the spec refuses for a multisampled source
(GL_INVALID_OPERATION, correctly). It now uses
`GL_SCALED_RESOLVE_FASTEST_EXT` and hasn't been run again yet. piglit
`ext_framebuffer_multisample` (4 samples and the count-agnostic tests):
`minmax` and the three `negative-*` tests pass. The `accuracy`, `blit`,
`turn-on-off` and similar tests skip, since they require
ARB_framebuffer_object, so that cap is also what opens the 4x piglit
coverage. `samples`, `renderbuffer-samples` and
`renderbufferstorage-samples` fail because Mesa answers
`GL_RENDERBUFFER_SAMPLES` only with ARB_framebuffer_object, which st turns on
with the `mixed_framebuffer_sizes` cap. `dlist` fails in display-list
compile. The cap needs mixed attachment sizes to work first: the render
takes the color buffer's size, and a depth buffer's ZLS layout follows the
render, so a depth buffer of another size would be stored in the wrong
layout. Not done: multisampled window surfaces (EGL configs), depth/stencil resolves,
GL_MULTISAMPLE off on a 4x target (the render target's samples are fixed
per render).

**Sample coverage and alpha to coverage** (the fragment program, a dither):
no TA or ISP state word picks samples per fragment (STATE.md "Multisampling
(4x)"), so `lower_coverage` gives each pixel one of the render's four sample
bits from its position (a 2x2 lattice) and discards the fragment unless that
bit is in st's mask, with alpha to coverage keeping the bit when the alpha is
past the bit's quarter.  The discard sits before the program's one color
store, at its end, so every path takes it and alpha to coverage reads the
final alpha.  k bits of mask keep k/4 of the pixels and an inverted mask
keeps exactly the pixels its complement dropped: dEQP-GLES2 `multisample`,
4x, 12/16 -> 16/16 (a CE5300 board, 2026-12-02).  It is a dither, not
sample coverage: a kept pixel keeps its four samples (depth and stencil
too), and a dropped one shows what is under it.  A draw that needs it
compiles the variant, st's fixed color programs (FS_CONSTANT / FS_UNIFORM)
included; a line draw takes no discard and keeps every pixel.

**GL_EXT_multisampled_render_to_texture** (`surface_sample_count`): st asks
for a 4-sample surface over a 1-sample texture
(`glFramebufferTexture2DMultisampleEXT`), and the frame renders 4x as a 4x
renderbuffer's does, but with the surface's samples, not the resource's:
`frame_samples` and `begin_frame` take `nr_samples` from the color surface
(a 4x renderbuffer's resource and surface agree), so the rt is the 4x one and
the PBE resolves each tile into the 1-sample texture as it stores it (PBE
word 2 downscale).  No 4x buffer exists: the texture holds the resolved
pixels, `glReadPixels` reads them (the texture's `nr_samples` is still 1, so
st's PBO readback path samples it), and so does any draw that samples it
afterwards.  `is_format_supported` admits `PIPE_BIND_SAMPLER_VIEW` on a 4x
surface for that reason; the 4x *storage* it doesn't make, and nothing asks
for it in ES2.  A 4x tile loads a 1-sample texture's old contents the way any
tile does, by copying the surface's pixels in (the background program), so a
render that doesn't clear keeps them.  Depth is not resolved by the PBE: a
1-sample depth texture attached the same way stores four samples a pixel in
the per-sample ZLS buffer, so the driver converts that buffer when the sample
count changes — 4 -> 1 keeps sample 0 (a depth resolve takes any one), 1 -> 4
replicates the pixel — and the texture's CPU copy is brought up from sample 0
(`sgx_resource_zls_recount`).  Measured on a Clover Trail tablet
(2026-12-02): dEQP-GLES2 `multisampled_render_to_texture.readpixels` not
supported -> pass; the 16 `multisample` cases on a 4x config stay 16/16; the
`functional.fbo` group 620 pass, 91 not supported, 0 fail; the whole mustpass
16,676 pass / 56 fail / 429 not supported, case for case the same as d67a1d8f
except that one case (qpa-diff).  `mesa/tests/sgx_msrtt.c` (1x1 readback, the
quarter steps at a 4x triangle's edges 311/461/311 and 126/197/123, the
sampled texture equal to the readback, a 4x pass over a 1-sample one that
keeps its pixels) passes.

**3D textures** (`SGX_DEBUG=tex3d`: `MAX_3D_TEXTURE_SIZE` 256, TEX.md
section 14; a CE5300 board, 2026-11-20):

- The volume layout is measured (`tools/isa/hwt_vol4.py`, `hwt_vol5.py`):
  T1 layout 1, T3's low bits the depth - 1, T0 b0-2 wrap R; cubes of side
  min(w, h, d, 16) in Morton order, the cubes in raster order; levels one
  after another. LINEAR filters across r.
- An NPOT volume's levels overlap in the sampler's addressing, so the
  driver stores them apart; since 2026-12-04 the program picks the level
  ("NPOT mipmaps" below), where it sampled the view's base level only.
- Sampled only: rendering into a volume's layer isn't done (its draws are
  skipped). Not the 32-bit word formats (depth, R32, the planar float and
  integer ones).
- `mesa/tests/sgx_tex3d.c`: 28 of 28, 2,224,043 texels: 15 sizes to
  256x256x256 (NPOT among them), two mipmapped volumes, wrap R, LINEAR
  across r, a sub-box upload, RGB565, through a varying and through a
  vertex program (`SGX_DEBUG=vtf,glsl130`).
- piglit (the 141 tests that use 3D textures, desktop GL): 41 pass without
  the cap, 61 with it, no pass → fail. Fail → pass: `tex3d`,
  `tex3d-maxsize` (a crash), `tex3d-npot`, `texwrap 3d` and `3d proj`,
  `copyteximage 3d`, `getteximage-targets 3d`, `texture-packed-formats`,
  the four `texture-storage@3D` cases, `glsl-1.10 texture3d` and
  `texture3d-computed-coord`. Still failing: `tex3d-depth1` and
  `texwrap 3d bordercolor` (no border color on dev at all),
  `fbo-3d` and `fbo-generatemipmap-3d` (rendering into a layer),
  `tex-miplevel-selection` 3D (as its 2D variants: LOD bias and clamps,
  since done: "LOD bias and clamps" below).
- dEQP-GLES3, the 1,528 mustpass cases with "3d" in the name (1,292 of
  them not 2D arrays), with the cap and without, on dev with 2D arrays and
  transform feedback merged in for the run (an ES 3.0 context needs them):
  the 3D cases go from 79 to 511 pass, nothing from pass to fail (all
  1,528: 149 to 581). The 54 NPOT `filtering.3d.combinations` cases with
  LINEAR_MIPMAP_LINEAR were skipped (each takes minutes in dEQP's CPU check
  and fails: NPOT mipmaps); 7 more time out at 60 s. What still fails:
  - NPOT volumes with mipmaps (`specification.basic_teximage3d` and
    `texstorage3d` are 63x29x11-like, `filtering.3d.combinations` 63x57x67,
    `mipmap.3d.basic.*_npot`): the base level only, as above (since
    done: "NPOT mipmaps" below);
  - the float, integer and 16-bit-a-channel formats (`format.sized.3d`,
    `texture.units`, most `texture_functions`): not volume formats yet;
  - `mipmap.3d.bias`, `min_lod`, `max_lod`, `max_level`: LOD bias and
    clamps, as for 2D textures (since done: "LOD bias and clamps" below);
  - `fbo.color.tex3d`: rendering into a layer;
  - `texture.vertex.3d` skipped (vertex texture fetch wasn't in that run's
    tree; the vertex case of `sgx_tex3d` covers it).
- A computed coordinate's LOD is wrong on some 2x2 quads, for 2D textures
  as for volumes (`sgx_tex3d`'s mip case through gl_FragCoord): not the
  volumes', and not looked at further here.

**GL_EXT_clip_control** (`clip_halfz`): both clip depth ranges are the
viewport's z offset and scale, which st fills from the mode, and the clip
origin is the sign of the y scale, which st flips (STATE.md "Viewport"), so
the viewport goes through as it is.  dEQP-GLES2 `clip_control`: 8 not
supported -> 8 pass (a CE5300 board, 2026-12-02).  `depth_mode_zero_to_one`
is the clip box's: the TA clips to [-w,w] in z whatever the mode, so a
[0,1] clip's z < 0 would reach the ISP and its depth write would clamp it to
0 instead of keeping the clear's 0.5.  A fragment discard on gl_FragCoord.z
cannot see it -- the value is window depth, already clamped, and the same
image comes back with and without one (measured).  The TA's user clip planes
do it: with `clip_halfz` the vertex program gets one more clip distance (a
compact gl_ClipDistance[1], add_halfz_clip_plane) holding the position's z,
stored beside every gl_Position store, and the outselect enables it, so the
TA keeps only z >= 0.  The flag is part of the vertex variant's key
(sgx_vs_for): [-1,1] draws keep the base program.  A vertex program writing
clip distances of its own (an application's planes) is left alone.

**Occlusion queries** (`ARB_occlusion_query2` and
`EXT_occlusion_query_boolean`; a CE5300 board, 2026-11-20, behind
`SGX_DEBUG=occlusion` then; on by default since 0.2.4, off with
`SGX_DEBUG=noocclusion`):

- While a query counts, every draw's fragment program begins (or, past a
  discard's or gl_FragDepth's feedback, its phase 1 begins) with
  `st.a.d sa6, #0, #1 [skipinv]`, a store of 1 at sa6 + 4, the query's slot
  (`SGXWS_VISIBLE_SA`, `sgxws_blend.visible`). `skipinv` keeps a 2x2 quad's
  helper pixels out. Phase 1 runs only for the pixels that pass the
  depth/stencil tests and the discard, so the slot is set iff a sample
  passed. The draw is a translucent pass (pass type 1 for an opaque one),
  shaded in submission order: a pixel a later draw covers has counted.
- A slot a begin (4096 a context, taken in turn; one a frame in flight may
  still write is waited for). A result waits for the last frame the query,
  or an earlier one, was drawn in: results come in order.
- `ANY_SAMPLES_PASSED` (and `_CONSERVATIVE`) is exact. `SAMPLES_PASSED` has
  no counter (H5): when the slot is set it gets the most samples any of the
  query's draws' framebuffers has (width × height × samples), else 0. An
  engine that culls what passes fewer than some number of samples (Red
  Eclipse's `oqfrags`, 8) needs more than 1 for what it can see. Before 0.2.4
  the queries were off by default, and Mesa, which exposes
  `ARB_occlusion_query` without the cap, answered every one 0 itself: Red
  Eclipse culled the map and models it could see (issue #5).
  `mesa/tests/sgx_samplespassed.c` checks the counts; its `bench` mode puts
  a number on the translucent pass (log 2026-11-24 "Occlusion queries on by
  default").
- `mesa/tests/sgx_occlusion.c` (GLES2, EXT_occlusion_query_boolean): 17 of
  17 (visible, none, clipped, failing the depth test, hidden by a later
  draw, behind an earlier one, color mask 0 with no depth writes, discard
  of every pixel and of half, the stencil test, scissor, a sliver covering
  no pixel center, 200 queries in a frame, polling for the result).
- dEQP-GLES3 `functional.occlusion_query` (62): 62 pass, with the ES 3.0
  pieces that are elsewhere (2D arrays, transform feedback) merged in for
  the run.
- piglit (the 26 occlusion and conditional-render tests, desktop GL):
  `arb_occlusion_query2` `api` and `render`, `occlusion_query_order`,
  `occlusion_query_meta_no_fragments`, `occlusion-query-discard` (with the
  framebuffer's count; it failed with 1) and `GetQueryCounterBits` go from
  skip to pass. `occlusion_query_meta_fragments` and
  `occlusion_query_meta_save` check exact counts and go from skip to fail.
  `occlusion_query` goes from pass to fail: without the cap
  `GL_QUERY_COUNTER_BITS` is 0, and the test then doesn't check the counts.
  Every check that wants 0 gets 0 (2026-11-24).
  `occlusion_query_conform@GetObjivAval_multi2` fails with the cap and
  without.
- Conditional render (`NV_conditional_render`,
  `ARB_conditional_render_inverted`) on either query: the driver reads the
  result on the CPU (`sgx_render_condition_passes`), as llvmpipe does, so it
  doesn't depend on how the count is made. piglit's 13 `nv_conditional_render`
  tests go from skip to pass; `mesa/tests/sgx_condrender.c` passes 64 of 64
  (both targets, all 8 modes, visible and hidden, a quad and a glClear)
  (log 2026-11-26 "Conditional render").

**GL_EXT_debug_marker** (the Mesa core's, not the driver's): Mesa 26.2.5
has no entry point or extension bit for it, and
`0011-mesa-ext-debug-marker.patch` adds the three calls as no-ops.
dEQP-GLES2 `debug_marker`: 3 not supported -> 3 pass (a CE5300 board,
2026-12-02).

**Buffer textures** (`SGX_DEBUG=tbo`, with `glsl130`; a CE5300 board,
SGX545 rev 1014, 2026-11-26, `docs/log/entries/2026-11-26-0500-buffer-textures.md`):

- `texelFetch` on a `samplerBuffer` is lowered in the driver (`lower_tbo`):
  `ld.a.d` from the buffer's vertex-heap copy (`sgx_buffer_vbo`, the one
  vertex buffers use), at the address the draw puts in constant
  `SGX_K_TBO` + u plus the texel's byte offset. The program unpacks the
  view's format (8-, 16- and 32-bit channels; unorm, snorm, half, float and
  integer) and applies its swizzle. A texel past the end reads 0 and loads
  texel 0, so nothing outside the buffer is read, and the load can be
  hoisted out of an `if`. `textureSize` is the size in texels from the
  native-integer block.
- `ARB_texture_buffer_object`, `_range` and `_rgb32`: 2^27 texels, offsets
  of 16 bytes, every GL 3.1 buffer format, and the legacy alpha, luminance
  and intensity ones (compatibility contexts refuse `rgba_only`).
- `mesa/tests/sgx_tbo.c`: 34 formats bit for bit, texels past the end,
  `textureSize`, `glTexBufferRange` at an offset, a rewrite between two
  draws of one frame, and a fetch in a vertex program: all pass.
- piglit (`arb_texture_buffer_object`, `_range`, `ext_texture_buffer_object`,
  at GL 3.1 / GLSL 1.40 by override): 2 pass on dev; 97 pass, 11 skip and
  no fail with `tbo`. `data-sync` and `subdata-sync` go from fail to pass,
  the rest from skip. The `ext_gpu_shader4` variants of `formats` skip until
  the driver reports GLSL 1.40, and pass with it (165 pass in all).
  `ranges` first failed: an `if` kept as a branch around the load gave its
  result to pixels that skip it (ISA.md "Branches"), so the load is marked
  speculatable and the `if` becomes a select.
- dEQP-GLES2 with the default switches: the same as dev (16,636 pass, 70
  expected fails).

**GL 3.0 and 3.1 gates** (`compute_version`, read back by
`mesa/tests/sgx_glversion.c` with no version override, on a CE5300 board,
dev 0c90066b, 2026-12-08):

- With the default switches Mesa offers GL 3.1 and GLSL 1.40, as a
  compatibility context and as a 3.1 core one. Every GL 3.0 and 3.1 gate
  is met. `SGX_DEBUG=glsl130,ubo,vtf,tex3d,xfb,bigvary,tbo,cbf` reads back
  the same: those switches are on by default (#64, #262).
- GL 3.2 lacks GLSL 1.50, `ARB_depth_clamp`, `ARB_seamless_cube_map` and
  `ARB_texture_multisample`.
- `cbf` is `ARB_color_buffer_float`: the driver sets
  `vertex_color_unclamped`, and st clamps vertex and fragment colors with
  `fsat` in the shader when GL's clamp state asks. The driver had no clamp
  before (it ignored the rasterizer's). Mesa leaves the extension out of
  core contexts and doesn't gate them on it.
- Limits GL 3.x asks for that Mesa doesn't check: none still short.
  Met: 64 varying components (class J, #449), 1024 fragment uniform
  components (#244), 8 draw buffers (#245), 256 array layers, 16 fragment and vertex texture units, 32 combined, 12
  uniform blocks a stage, 2^27 texels a buffer texture, 2048 for a
  rectangle texture, 8 clip distances.

2026-12-07, dev 44f883b4: GL 3.1 with every switch on, GL 2.1 and GLSL 1.20
with the defaults; 896 fragment uniform components, 4 draw buffers, and 64
varying components while `bigvary` still raised desktop GL's.

2026-11-26 (an earlier program, not kept): with `glsl130,ubo,vtf,tex3d` GL 2.1;
with `tbo` and `cbf` as well every GL 3.1 gate but three GL 3.0 ones
(texture arrays, transform feedback, conditional render); 508 fragment
uniform components, 32 varying components, 32 layers.

**GLSL 1.40** (`glsl130,ubo,tbo`): the driver reports 1.40, and the
compiler needed nothing more. piglit's `glsl-1.40` at GL 3.1 by override:
90 pass, 13 fail, 17 skip, 1 crash (dev before #58 with the same switches and
the override: 83 pass, 14 fail). The fails are limits (`built-in constants`:
draw buffers, fragment uniforms, varyings) and the cube `textureSize` tests,
whose 32-texel NPOT cube maps the driver didn't draw then (PIGLIT.md, "Open
bug: NPOT cube maps lock the 3D"; drawn since 2026-12-08); the crash is `tf-no-position` (transform
feedback). The whole list (GL 3.0 and 3.1, buffer textures, rectangle
textures, uniform blocks, instancing, `arb_color_buffer_float`): 649 pass, 46
fail, 81 skip and 2 crash, against 467, 49, 114 and 2 on dev, with no test
worse. dEQP-GLES2 with the default switches is the same as dev.

**LOD bias and clamps** (a CE5300 board, 2026-11-25; on by default):

- A sampler's LOD bias, MIN_LOD and MAX_LOD have no texture-word field: T0
  b21-26 only biases down (STATE.md), and nothing clamps. A sample on a unit
  whose sampler sets one of them takes an explicit LOD (smp's LOD mode 2,
  `lower_lod_ctl`): the shader's (textureLod), or log2 of the coordinate's
  coarse derivatives scaled by the base level's size, plus the shader's
  bias; then the sampler's bias, clamped to [MIN_LOD, MAX_LOD], MAX_LOD no
  further than the view's last level (driver constants `SGX_K_LOD` + 3u).
  The same goes for a cube or volume view whose MAX_LEVEL is short of the
  chain the TPU takes from the size, and for a cube view from a later
  BASE_LEVEL (a cube's words start at level 0; its constants are offset by
  the base level). A 2D view keeps its MAX_LEVEL tail.
- The tail: a 2D view of levels l..m with mipmaps has the device's levels
  past m box-filtered from m (`sgx_resource_tail`). A later view that
  samples one of those levels gets it back now; before, a draw at
  BASE = MAX = 4 left level 5 of a 32x32 texture level 4's texels for a
  later BASE_LEVEL 5 (piglit `tex-miplevel-selection`, `-nobias -nolod`),
  and the tail never went back once it reached the chain's end.
- A volume's dependent implicit-LOD sample takes its LOD from the
  derivatives, as 2D and cube ones did (`lower_dep_lod`).
- piglit, the 711 tests with miplevel, lod, mipmap, base or max level in
  their names, against dev: 19 fail → pass (`tex-miplevel-selection`,
  `-lod` and `-lod-bias`, `levelclamp`, `lodclamp`, `lodclamp-between`,
  `lodclamp-between-max`, `mipmap-setup`, `fbo-mipmap-copypix`,
  `sampler-objects`, six `arb_shader_texture_lod` and three GLSL 1.20
  `tex-miplevel-selection` 2D cases), none pass → fail, and the same 8
  crashes as dev (the 2D shadow `tex-miplevel-selection` ones among them).
- dEQP-GLES3 `texture.mipmap` (236 cases, on dev with 2D arrays and
  transform feedback merged in for an ES 3.0 context): 149 → 183 pass,
  nothing from pass to fail. Fail → pass: 2D, 3D and cube `min_lod` and
  `max_lod`, 2D and 3D `max_level`, 3D `bias`, cube `base_level` and
  `max_level` with NEAREST minification. Still failing: NPOT mipmaps (the
  base level only; since done, below), and every cube case with LINEAR
  minification, `basic` among them (not LOD control: not looked at).

**NPOT mipmaps** (a CE5300 board, rev 1014, 2026-12-04; on by default):

- The sampler mipmaps an NPOT 2D chain stored as a volume one slice deep
  (TEX.md section 1, "NPOT mipmaps": hwt_npot2d), where a linear chain locks
  the 3D. A mipmapped linear 2D texture of 32-bit texels is laid out so
  (`sgx_tex_flat_chain`): RGBA8 and its kin, R8 and RG8 (stored as RGBA8),
  and the R32 and planar word formats, whose planes become such chains
  (sampled through 0x0c). It costs the program nothing and needs no native
  integers. Rendering into a level gives the PBE the chain's even pitch;
  the background object reads it back strided.
- Other mipmapped views the TPU can't mipmap pick their level in the
  program (`sgx_tex_level_select`, `npot_levels`): 8- and 16-bit NPOT 2D
  textures (their chain isn't measured) and NPOT volumes (whose levels
  overlap: TEX.md section 14). lower_lod_ctl's explicit LOD, clamped to the
  view, chooses GL's level (two, blended, for LINEAR_MIPMAP_*), and each is
  sampled as a texture of its own, its state built in the program from the
  base level's words and the level's size and address (`SGX_K_NPOT`). A
  LOD that may differ inside a quad reads the four pixels' levels. Needs
  the native integers; without them those views read their base level.
- An NPOT volume's levels one slice deep are even rows as the flat chain's
  (a 63x29x11 volume's 7x3x1 level 3 read at pitch 8).
- `mesa/tests/sgx_npotmip`: every texel of every level of 63x29, 13x9,
  100x30, 5x7, 1x17 and 20x16 chains in RGBA8, L8, RGB 565 uploads and
  L32F; bias
  blends (uniform, and one a pixel) on RGBA8 and L8; rendering into each
  level of an RGBA8 chain in two passes; glGenerateMipmap of a level 0
  drawn on the GPU; three NPOT volumes: 58 of 58. The TPU's mip blend
  weight is coarse at some LODs, on power-of-two textures too (bias 0.25
  and 3.125 off by more than 3 of 255).
- dEQP-GLES3 `texture.mipmap`, `specification` and `vertex` (not cubes) and
  the NPOT `filtering` cases, 1,253 (with transform feedback and the ES 3.0
  switch merged in): 705 → 837 pass, none pass → fail (`mipmap.2d.basic`
  36 of 36, `mipmap.3d.basic` 24 of 24, `mipmap.2d.generate` 48 of 48,
  `texstorage2d`, `basic_teximage3d` of 8-bit-a-channel and RGBA8 volumes).
  dEQP-GLES2: `texture.*` with the ES 3.0 switch, and the full list with the
  default switches against dev: the same, case for case.
- Still failing there: `basic_teximage3d.rgb565_3d` and the other 16-bit
  volumes (not diagnosed; their levels one slice deep are unmeasured), the
  volume and
  2D array formats that aren't ones yet, and 2D arrays' NPOT mipmaps (an
  array's levels aren't picked in the program).
- `mesa/tests/sgx_baselevel`: BASE_LEVEL and MAX_LEVEL at every level of
  uploaded chains (TEX.md "A chain from any level"), and the tail case.

**The ES 3.0 switch** (a CE5300 board, 2026-11-26; a draft, not on by
default yet): `SGX_DEBUG`'s `glsl130`, `ubo`, `vtf` and `tex3d` become
`noglsl130`, `noubo`, `novtf` and `notex3d` on the same bits, and the screen's
`essl_feature_level` is 300 with the native integers. Mesa reports ES 3.0 only
with 2D arrays and transform feedback as well (servidorjarvis1-svg's, #61 and
#184); since 2026-12-04 `xfb` and `bigvary` (#185) are on with the rest
(`noxfb`, `nobigvary`, bits 30 and 31). Measured on dev alone against dev, default flags:

- **dEQP-GLES2 regresses:** 16,644 → 16,186 pass, 721 pass → fail, 263 skip →
  pass, 47 skip → fail. The pass → fail are nearly all fragment-shader integer
  and boolean cases (`shaders.operator.*`, `conversions`, `conditionals.if`, at
  every precision), plus about 20 vertex-shader loops with a `continue` or a
  conditional body. It's the compiler's native integers in a fragment program
  that computes mediump in F16: with `SGX_DEBUG=nof16`, 289 of the first 300
  pass, and the 10 left are the vertex loops. GLSL ES 1.00 programs get the
  native integers too, since the cap is screen-wide ("Crossing the
  driver/compiler line"). This blocks the switch.
- piglit, against dev: fixed-function list 7 pass → fail (`texwrap formats`
  RGB10 and RGB10_A2, now F32 planes) and 50 skip → pass. GL 2.1 list 10 pass
  → fail (the same `texwrap formats`, `gl-1.0-user-clip-all-planes`,
  `max-samplers` and its `border` case), 6 fail → pass (`tex3d`, `tex3d-npot`,
  `texwrap 3d` and its `proj` case, `minmax`, `fixed-clip-enables`). Depth and
  stencil list 31 skip → pass, nothing lost. Multisample list unchanged.
- dEQP-GLES3, full mustpass, on dev with #61, transform feedback (merged by
  hand against the occlusion queries), the LOD control and word-chain changes
  and this switch, `SGX_DEBUG=xfb`, on a CE5300 board (rev 1014),
  2026-11-26: 34,052 pass, 8,745 fail, 1,555 skip, 252 warn, 157 flake, 7
  timeouts of 44,768, with no crashes or hangs. Dev has no ES 3.0 context, so
  there is nothing to compare with. The largest failing groups:
  - `shaders.*` (2,442 of 21,239): operators, matrices, conversions and
    texture functions, at every precision and in both stages.
  - `texture.*` (2,821 of 5,895): specification, filtering, wrap, shadow,
    format and units. The 7 timeouts: 6 are 3D `linear_mipmap_linear`
    filtering, 1 is `flush_finish.flush_wait`.
  - `ubo.*` (1,685 of 2,357): `ubo.random` fails all 325 of its cases.
  - `fbo`, `fragment_out` and `fragment_ops.blend` (955): float and
    integer render targets, blits.
  - `transform_feedback` (279 of 1,320).
  Parts of it measured earlier: the 648 integer-format texture cases, 192
  pass with the switch alone and 216 with the word-chain and LOD changes;
  `texture.mipmap` 183 of 236.

**The switch on dev 613141d6** (a CE5300 board, rev 1014, 7.3.3, open
microkernel v0.2.1, 2026-12-04; `xfb` and `bigvary` on with the rest, no
`MESA_GLES_VERSION_OVERRIDE`: Mesa reports ES 3.0):

- **dEQP-GLES2 against dev:** 16,925 pass, 45 fail, 119 skip (dev 16,651 /
  0 / 438). #164 removed the 721 pass → fail above. What's left, 8 pass → fail
  and 15 skip → fail, is transform feedback being on: the same cases fail on
  dev with `SGX_DEBUG=xfb` and pass with `noxfb`. The 21 half-float cubes
  (#187) and `texture_functions.vertex.texturecubelod` were in
  `ci/sgx-fails.txt` until they passed (below).
  - `fbo.completeness.renderable.{renderbuffer,texture}.color0.r11f_g11f_b10f`
  - `texture.mipmap.cube.{basic,bias,projected}.linear_{linear,nearest}`
  - `texture.vertex.cube.filtering.linear_mipmap_linear_*` (6) and
    `texture.vertex.cube.wrap.*` (9)
- **dEQP-GLES3, full mustpass (44,768):** 39,239 pass, 3,593 fail, 1,664
  skip, 200 warn, 61 timeouts, 11 flakes; no crashes or hangs.

| group | cases | pass | fail | skip | other |
|---|---:|---:|---:|---:|---:|
| `shaders` | 21,239 | 20,642 | 501 | 0 | 96 |
| `texture` | 5,895 | 3,251 | 2,414 | 64 | 166 |
| `fragment_ops` | 3,174 | 3,139 | 35 | 0 | 0 |
| `ubo` | 2,357 | 2,357 | 0 | 0 | 0 |
| `uniform_api` | 2,181 | 2,181 | 0 | 0 | 0 |
| `fbo` | 2,075 | 1,214 | 253 | 608 | 0 |
| `transform_feedback` | 1,320 | 798 | 9 | 513 | 0 |
| `vertex_arrays` | 1,005 | 1,005 | 0 | 0 | 0 |
| `state_query` | 952 | 948 | 2 | 2 | 0 |
| `fragment_out` | 940 | 218 | 311 | 411 | 0 |
| `buffer` | 695 | 695 | 0 | 0 | 0 |
| `clipping` | 602 | 602 | 0 | 0 | 0 |
| `primitive_restart` | 504 | 504 | 0 | 0 | 0 |
| `draw` | 323 | 320 | 3 | 0 | 0 |
| `negative_api` | 314 | 313 | 1 | 0 | 0 |
| `rasterization` | 108 | 85 | 14 | 0 | 9 |
| `draw_buffers_indexed` | 76 | 41 | 25 | 10 | 0 |
| `multisample` | 64 | 22 | 10 | 32 | 0 |
| `occlusion_query` | 62 | 62 | 0 | 0 | 0 |
| `pbo` | 54 | 34 | 10 | 10 | 0 |
| `polygon_offset` | 20 | 16 | 4 | 0 | 0 |
| the other 18 groups | 808 | 792 | 1 | 14 | 1 |

**The switch on dev 44f883b4** (a CE5300 board, 7.3.3, open microkernel
v0.2.2, 2026-12-07; dev and the switch on the same board):

- **dEQP-GLES2 against dev:** 16,971 pass, 56 expected fails, 119 skip
  (dev 16,652 / 56 / 438). Nothing goes from pass to fail, the expected
  fails are the same, and 319 skips pass (`uniform_api` 135, `texture` 131,
  `shaders` 53). The fixes on dev since 2026-12-04 took the 45 fails:
  R11F_G11F_B10F renderable only with `EXT_color_buffer_float` (#209), the
  seamless cube filter (#212), and the cube planes (#193) for the 21
  half-float cubes. `ci/sgx-fails.txt` is dev's again.

Provoking vertex first waits for flat shading of the color source, which
stays the last vertex's (DOUTI b25-26, STATE.md §3); the other flat
varyings follow `flatshade_first` ("Flat varyings").

## Crossing the driver/compiler line

Agreed with the compiler (2026-11-11):

- **Integers:** the compiler's `native_integers` option is set for every
  shader once the screen reports integers. Gallium's cap is screen-wide, so
  GLSL ES 1.00 shaders then come with integers too, and dEQP-GLES2 has to
  stay where the float path has it.
- **gl_InstanceID** is the driver constant `SGX_K_INSTANCE`, lowered in the
  driver (`lower_instance_id`): a float today, raw int bits under
  `native_integers`.
- **gl_VertexID** is not the PDS's `in0`: the driver rebases indices on most
  paths (the CPU gather, the vertex cache, expanded primitives). The driver
  lowers `load_vertex_id` to an extra vertex input it gathers itself, the
  original index plus the base vertex.
- **textureSize, texelFetch:** driver constants in a block above the
  user constants, the base level's width, height and depth
  per unit; level sizes are computed in the shader. A texelFetch is a
  dependent sample at (i + 0.5) / size with its own texture state from the
  driver (NEAREST, no mips, clamp, the level's address), never the bound
  sampler's filter or wrap; the compiler marks those samples.
- **Driver constants**, numbered above every uniform (a uniform is its
  dword in constant buffer 0; a vertex program has 384 + 9 vec4, 1572
  dwords) and under `SGX_MAX_CONST_K` = 2704: 2008 + 2u unit u's level-0
  width and height as floats (`SGX_K_TEXSIZE`, units 0-15); 2040
  gl_InstanceID as a float (`SGX_K_INSTANCE`); 2048 + 3u the base level's
  width, height and depth of unit u (0-15); 2096 gl_InstanceID; 2104 + n
  UBO n's GPU address (`ubo_base_k`, up to 12); 2120 + u unit u's level
  count (textureQueryLevels); 2304 + 3u unit u's sampler LOD bias, MIN_LOD
  and MAX_LOD as floats (`SGX_K_LOD`, `lower_lod_ctl`); 2368 + u unit u's
  buffer texture address (`SGX_K_TBO`); 2640 + 4u unit u's border color,
  raw words for an integer view (`SGX_K_BORDER`, units 0-15, `lower_border`);
  the rest reserved. `sgx_context.h`
  checks that the block clears the uniforms. Until 0.2.4 the block began at 1000
  and the vertex limit was 256 + 9 vec4 (1060 dwords), so a vertex
  program's last 15 vec4 shared numbers with the block; librw's skinning
  (about 304 vec4) didn't link (issue #5, reVC). Under `native_integers` the sizes and
  gl_InstanceID are raw integers, otherwise floats. The compiler's
  `sgx_lower_tex` runs first (textureGrad, offsets, rect, 1D, texelFetch); a
  texelFetch sample (`sgx_sample_info.fetch`) gets NEAREST, MIPMAP_NEAREST
  and clamp on the bound texture.
- **Flat varyings:** the compiler puts the first flat varying that fits one
  vec4 (a split int or ivec2 counts as four floats) on the color source and
  says which in `sgx_varyings` and `sgx_shader`; the driver sets output
  select b11 and the DOUTI source 0x20 iteration for it. The driver
  replicates the provoking vertex for every other flat varying, with a
  vertex-program variant made on plain NIR before `sgx_compile` whose
  outputs, names and types are the original's.
- **Render-target formats:** the fragment variant is keyed on the bound
  surfaces' formats; the compiler's color epilogue packs each output into
  its surface's 32-bit word, and the driver names the o register of each
  output (o0 alone until H1).
- **UBOs:** `load_ubo` is an `ld.a.d` from the address in constant
  `ubo_base_k + n`.
- **Integer varyings** pass as two exact 16-bit halves
  (`sgx_varying.split`), as an F32 iteration keeps whole numbers to 65535.
  A raw word doesn't survive one: -1 is a NaN and comes back as 0x7fffffff,
  and small values are denormals (run 24). The driver's layout gives a
  slot that holds an integer two sets, the low halves in the first; a float
  in the same slot (another component) stays in the first set. The
  compiler refuses an integer varying the layout doesn't split. A constant
  is split into two, one a half, where the halves are packed (the
  compiler's c4944e3f; its first fix, 941af328, broke GLES2 textures, run
  28). Exact in both stages on a board (run 32: 1, -1, 0x01020304,
  0x12345678, 0x8080c0c0, alone and after another flat varying), with
  dEQP unchanged. A word copied intact through one F32 iteration with every
  vertex holding the provoking value is still not safe to carry raw: read
  as a scalar through integer ALU it is exact, but the same word sent to an
  R8I/RGBA32I output comes back with NaN as 0x7fffffff and denormals as 0
  (14-dec, 618/640, 900 and 730 wrong pixels, two-row layout intact). The
  two rows travel as ordinary 0..65535 floats and are joined after the
  iteration; a layout that overflows the ten sets is refused, not carried
  as one raw dword.

Still open:

- the o registers of outputs past the first, and of formats wider than 32
  bits (H1). The compiler's `rt_packed` (bit i: output i arrives as one
  packed 32-bit word, moved to o0 as it is; a `load_output` of it reads o0)
  is in; the driver wires it together with integer sampling after H2, since
  neither integer nor float color buffers are reachable from GL before
  `EXT_texture_integer` / `ARB_texture_float`;
- transform feedback turns Mesa's varying packing back on: st disables
  packing only while `EXT_transform_feedback` is off (`st_extensions.c`, next
  to `max_tex_indirections`). The compiler's varying map has to handle packed
  slots first.

### Seamless cube maps

ES 3.0 filters cube maps across their faces; st asks for it in every ES 3.0
context (`pipe_sampler_state.seamless_cube_map`), and the TPU filters within
a face (H8). With `SGX_DEBUG=xfb` Mesa computes ES 3.0 and dEQP-GLES2 gets
an ES 3.0 context, whose cube references filter seamlessly: 21 of its
LINEAR cube cases failed there and passed with xfb off.

`lower_seamless_cube` (`sgx_program.c`) filters a LINEAR sample on such a
unit in the program: the LOD from the direction's coarse derivatives
(`cube_lod`, a NaN from no derivative counting as 0) or the sample's,
clamped to the view's levels; each level GL reads is four taps at texel
centers turned back into directions (`filter_taps`, shared with
`lower_srgb_filter`), read NEAREST at an explicit level (the taps carry
`SGX_TEX_FETCH`, so the driver gives them `fetch_sampler`'s words); a tap
past a corner reads the mean of the other three. LINEAR_MIPMAP_LINEAR is
eight taps; mag NEAREST beside a LINEAR min filter rounds the level-0 taps'
weights where the sample magnifies. Units of a level-0 view of an 8888-path
format only; desktop GL 2.1 and ES 2.0 contexts never ask, and keep the
TPU's filtering.

A tap's level is read from a temporary (`emit_tex`): smp3d with a fetch's
level in a constant register (c48 for level 0) read other texels, which
failed the cases whose taps read level 0 at a constant level (no mipmaps,
and mag LINEAR over a NEAREST min filter): 50 dEQP-GLES2 cases with xfb on,
15 dEQP-GLES3 vertex cube cases.

On a CE5300 board (2026-12-04, with the R11F fix of `mesa/patches/0010`):
the 24 dEQP-GLES2 cases that failed with xfb on all pass; `mesa/tests/
sgx_cubeseam`'s edge sample reads a quarter of the face across the edge
(191, 0, 64); four LINEAR_MIPMAP_LINEAR cube samples a pixel over 256x256
take 20.3 ms a draw against the TPU's 5.55 (3.7 times).
