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
struct nir_shader_compiler_options;
struct sgx_context;
struct sgx_pipe_shader;
struct sgxws_blend;

const struct nir_shader_compiler_options *sgx_get_nir_options(bool host_tiled);
uint32_t sgx_fs_program(struct sgx_context *ctx, struct sgx_pipe_shader *so,
                        const struct sgxws_blend *b, bool ms4, uint32_t *doutu1);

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
struct sgx_pipe_shader *sgx_vs_for(struct sgx_context *ctx,
                                   struct sgx_pipe_shader *vs,
                                   const struct sgx_pipe_shader *fs,
                                   const uint8_t *vtx_fmt, bool points,
                                    bool clip_halfz, bool poly_off,
                                   unsigned line_clamp);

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

#endif
