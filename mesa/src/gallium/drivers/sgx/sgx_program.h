/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

#ifndef SGX_PROGRAM_H
#define SGX_PROGRAM_H

#include <stdbool.h>
#include <stdint.h>

#include "sgx_compiler.h"

struct nir_builder;
struct nir_tex_instr;
struct nir_shader;
struct nir_shader_compiler_options;
struct sgx_context;
struct sgx_pipe_shader;
struct sgxws_blend;
struct sgx2_blend;

const struct nir_shader_compiler_options *sgx_get_nir_options(bool host_tiled);
uint32_t sgx_fs_program(struct sgx_context *ctx, struct sgx_pipe_shader *so,
                        const struct sgxws_blend *b, bool ms4, uint32_t *doutu1);

/* Lower and compile a stage's NIR with the driver's passes and compiler
 * options, without uploading the program (for host tests: the same code path
 * as a real compile).  False and a log on failure. */
bool sgx_program_compile_nir(struct sgx_context *ctx, struct sgx_pipe_shader *so,
                             struct nir_shader *orig);

/* The same for a USSE2 draw's specialization (sgx_usse2_specialize):
 * fs_vary is the fragment shader's varying layout for a vertex program, and
 * ctx->usse2_spec holds the draw's constant values and texture words.  No
 * upload.  For the compile-reproduction harness (sgx_pcrepro). */
bool sgx_program_compile_nir_draw(struct sgx_context *ctx,
                                  struct sgx_pipe_shader *so,
                                  struct nir_shader *orig,
                                  const struct sgx_varyings *fs_vary);

/* whether a vertex unit's explicit LOD up to 0.5 magnifies (GLES 2.0, an ES 2.0 context) */
bool sgx_es2_mag_unit(const struct pipe_sampler_state *s);
/* whether a USSE2 program filters unit's cube view v seamless itself (sgx_usse2_spec.seamless), and
 * its filters then; ints: the program has native integers (not float_ints') */
bool sgx_seamless_unit(const struct pipe_sampler_view *v, const struct pipe_sampler_state *s,
                       unsigned unit, bool ints, uint8_t *filt);

/* the NPOT-cube atlas pass, exposed for the native plane-order test */
bool sgx_lower_npot_cube(struct nir_builder *b, struct nir_tex_instr *tex, void *data);

/* the compiled vertex shader vs as it goes with the compiled fragment shader
 * fs (or NULL) and inputs in vtx_fmt (or NULL, f32 x 4): itself when their
 * varyings' sets agree and the inputs are f32 x 4, else a variant writing
 * fs's sets (gl_PointCoord's set 0 included) and unpacking vtx_fmt; NULL if
 * it can't.  For points it keeps the point size st's program writes, which
 * every other draw goes without.  poly_off: a variant adding the polygon
 * offset's constant term, z += units*r*w (lower_poly_offset).  line_clamp: a
 * line draw's, moving a window x or y in [0, 0.5) out of the strip the
 * hardware drops: SGX_LINE_ALONE a vertex on its own (lower_line_clamp),
 * SGX_LINE_ENDS knowing its line's other end (copy_line_inputs) */
#define SGX_LINE_ALONE 1
#define SGX_LINE_ENDS  2
/* gl_Color, gl_SecondaryColor, their back colors and gl_FogFragCoord */
#define SGX_BUILTIN_VARYING_SLOTS 5u

struct sgx_pipe_shader *sgx_vs_for(struct sgx_context *ctx,
                                   struct sgx_pipe_shader *vs,
                                   const struct sgx_pipe_shader *fs,
                                   const uint8_t *vtx_fmt, bool points,
                                    bool clip_halfz, bool poly_off,
                                   unsigned line_clamp);

/* SGX_VS_PROBE=1 or 2: the vertex programs' memory probe, its buffer made and, at the context's end,
 * checked and printed */
void sgx_vs_probe_init(struct sgx_context *ctx);
void sgx_vs_probe_fini(struct sgx_context *ctx);

/* whether a USSE2 pixel program may discard (SGX_DISCARD) */
bool sgx_usse2_discard_on(void);
/* a test that sets SGX_DISCARD in its own process: the switches the draws read once are read
 * again, and the programs' specialization memos (usse2_specialize) are dropped */
void sgx_usse2_env_reset(void);
/* up by one at each sgx_usse2_env_reset */
extern uint32_t sgx_usse2_env_gen;

/* whether the draw with pixel program so reads unit's texture, a rendered depth one, where it was rendered:
 * ctx->inplace[unit] and its address (sgx_resource_depth_inplace). Its render is submitted */
bool sgx_depth_unit_inplace(struct sgx_context *ctx, struct sgx_pipe_shader *so, unsigned unit);

/* the texture units a shader, of either stage, samples (all, when it isn't known) */
/* a geometry shader's draw (docs/GL3.md "Geometry shaders on the GPU"):
 * the pass, a vertex shader drawn once per input primitive that runs vs and
 * gs and stores gs's primitives into slots, and the copy, the vertex shader
 * drawing the slots (sgx_nir_gs.c) */
struct sgx_gs_variant {
   uint32_t vs_id;
   bool flatshade_first;
   struct sgx_pipe_shader *pass, *copy;
   /* the copy with the geometry shader's capture (NULL: none), for
    * transform feedback (gs_draw) */
   struct sgx_pipe_shader *copy_xfb;
   /* the copy that keeps one layer's primitives (SGX_K_LAYER), when the
    * geometry shader writes gl_Layer */
   struct sgx_pipe_shader *copy_layered;
   struct sgx_gs_pass_info info;
   uint8_t record_vec4s; /* a corner's record: its vec4s, then the vertex id */
   bool vertex_id;
   uint8_t tex_base; /* the geometry shader's first texture unit in the pass */
};
/* gs's variant for vs (NULL with *why when the pair can't be drawn) */
const struct sgx_gs_variant *sgx_gs_for(struct sgx_context *ctx,
                                        struct sgx_pipe_shader *vs,
                                        struct sgx_pipe_shader *gs,
                                        bool flatshade_first, const char **why);

/* the texture units a fragment shader samples (all, when it isn't known) */
uint32_t sgx_fs_textures_used(const struct sgx_pipe_shader *fs);
/* the units a shader only queries (textureSize): no TPU read */
uint32_t sgx_shader_query_units(const struct sgx_pipe_shader *so);

/* the bound fragment shader as the draw samples its textures: itself, or a
 * variant decoding the sRGB views it samples (for lines, one without its
 * discards); NULL if it can't */
struct sgx_pipe_shader *sgx_fs_for(struct sgx_context *ctx,
                                   struct sgx_pipe_shader *fs, bool lines);

/* a host-tiled core's: itself, or a variant reading the NPOT cubes it
 * samples as their atlases (lower_npot_cube_ht); NULL if it can't */
struct sgx_pipe_shader *sgx_fs_for_ht(struct sgx_context *ctx, struct sgx_pipe_shader *fs);

/* A USSE2 program as the draw needs it: made again when the values it was made
 * for have changed: the constant buffer dwords it reads (per-value immediates
 * stand in for the SA load the draws do not have yet).  false if it cannot be
 * made */
bool sgx_usse2_specialize(struct sgx_context *ctx, struct sgx_pipe_shader *so);
/* a vertex shader's transform feedback programs (SGX_ES3), made at its first capture; NULL: none */
struct sgx_pipe_shader *sgx_capture544(struct sgx_context *ctx, struct sgx_pipe_shader *so);
/* the same for a pixel program, made for the draw's shape (its texture words but the bases,
 * blend state and per-unit flags): so itself, or the variant of so for that shape; NULL if it
 * cannot be made */
struct sgx_pipe_shader *sgx_usse2_specialize_fs(struct sgx_context *ctx,
                                                struct sgx_pipe_shader *so);
/* pack_int_outputs' kinds of a target of words (sgx_usse2_spec.rt_pack): output 0's first
 * channel as one word, or channel (kind - SGX_RT_PACK_PLANE0) as its plane's word */
#define SGX_RT_PACK_WORD   2u
#define SGX_RT_PACK_PLANE0 3u
/* or, of an 8-bit integer target (sgx544_rt_bytes), all four channels as the word's R, G, B, A bytes */
#define SGX_RT_PACK_BYTES  (SGX_RT_PACK_PLANE0 + 4u)
/* or of a target of packed texels (sgx544_rt_packing): this + the packing, and for a texel of two
 * words SGX_RT_PACK_HIGH_FLAG in the second's pass */
#define SGX_RT_PACK_TEXEL0    (SGX_RT_PACK_BYTES + 1u)
#define SGX_RT_PACK_HIGH_FLAG 0x40u

/* MRT: the shader that draws color buffer t of so (so itself for buffer 0, or one for a buffer);
 * NULL when none could be made */
struct sgx_pipe_shader *sgx_usse2_mrt_variant(struct sgx_context *ctx, struct sgx_pipe_shader *so,
                                              unsigned t);
/* an SGX544 pixel program's hoisted values (sgx_pipe_shader.hoist544) for the draw's uniform values,
 * into its secondary's values (prog.xsa544) */
void sgx_usse2_hoist_values(struct sgx_context *ctx, struct sgx_pipe_shader *so);

/* the SGX544 pixel program's kind of target for the draw's color buffer and plane
 * (sgx_usse2_spec.rt_pack) */
unsigned sgx544_rt_pack(const struct sgx_context *ctx);
/* the packing of such a kind, SGX544_RT_PACKING_NONE of another */
enum sgx544_rt_packing sgx544_rt_pack_packing(unsigned kind);
/* The SGX544 pixel program's blend epilogue for the bound blend state:
 * false when blending is off or ONE/ZERO with ADD (opaque pass, no
 * epilogue); true with *b filled when the epilogue is needed. An
 * unrepresentable factor or equation leaves *b with an invalid value for
 * the compiler to refuse. */
bool sgx544_blend_options(const struct sgx_context *ctx, struct sgx2_blend *b);

#endif
