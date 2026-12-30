/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * The USSE2 cores' programs (the SGX544; the SGX543 and SGX554 to follow):
 * what sgx_program.c does for a shader that only a USSE2 core needs. A
 * vertex shader's transform-feedback capture program (sgx_capture544), what
 * the SGX544's draws can't run yet (usse2_unsupported), a compiled program's
 * finishing and upload (usse2_finish), its constants and uniform blocks
 * (usse2_constants, usse2_push_blocks), its integers (usse2_settle_ints),
 * and its specialization to a draw's state: textures, blending, depth and
 * the draw's uniform values (usse2_specialize, the spec_* keys and patches,
 * sgx_spec_patch.h). sgx_program.c calls these where a USSE2 core takes
 * another path (sgx_program_usse2.h).
 */

#include "sgx_program_usse2.h"

#define XXH_INLINE_ALL
#include "util/xxhash.h"

#define SGX_FS_WORDS_ENV    "SGX_FS_WORDS" /* PREFIX: fs_words_probe */
#define FS_WORDS_NAME       "fsw_" /* with a number: a pixel program's uniform */
#define FS_WORDS_MAX        256u
#define FS_WORDS_TEMPS      40u /* what such a program may use, r0-r39 */
#define SGX_LATE_PA_TEXT_BYTES 64u /* the late pa counts in the SGX_DEBUG=nir line */
/* SGX_FS_WORDS_TEMPS=N: such a program's temporaries are its own compile's or N, the larger, in
 * place of FS_WORDS_TEMPS (a probe running a real program's own words at its own window) */
#define FS_WORDS_TEMPS_ENV  "SGX_FS_WORDS_TEMPS"
#define FS_WORDS_PATH_MAX   256u
#define FS_WORDS_HIGH_SHIFT 32


/* every use of def is a texture's coordinate, directly or through moves and vectors of it */
static bool
only_sample_coords(nir_def *def, unsigned depth)
{
   nir_foreach_use (use, def) {
      if (nir_src_is_if(use))
         return false;
      nir_instr *p = nir_src_use_instr(use);

      if (p->type == nir_instr_type_tex) {
         nir_tex_instr *tex = nir_instr_as_tex(p);

         if (tex->src[0].src_type != nir_tex_src_coord || &tex->src[0].src != use)
            return false;
         continue;
      }
      if (p->type != nir_instr_type_alu || !depth)
         return false;
      nir_alu_instr *a = nir_instr_as_alu(p);

      if ((a->op != nir_op_mov && a->op != nir_op_vec2 && a->op != nir_op_vec3 &&
           a->op != nir_op_vec4) || !only_sample_coords(&a->def, depth - 1))
         return false;
   }
   return true;
}

#define DEP_CLAMP_MAX (1.0f - 1.0f / 16384.0f)

bool
clamp_dep_coord(nir_builder *b, nir_instr *instr, void *data)
{
   (void)data;
   if (instr->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *tex = nir_instr_as_tex(instr);
   int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);

   if (ci < 0 || tex->op != nir_texop_tex || tex->sampler_dim != GLSL_SAMPLER_DIM_2D ||
       nir_def_instr(tex->src[ci].src.ssa)->type != nir_instr_type_alu)
      return false;
   b->cursor = nir_before_instr(instr);
   nir_def *c = tex->src[ci].src.ssa;
   nir_def *lo = nir_fmax(b, c, nir_imm_float(b, 0.0f));

   nir_src_rewrite(&tex->src[ci].src, nir_fmin(b, lo, nir_imm_float(b, DEP_CLAMP_MAX)));
   return true;
}

#define SAMPLE_COORD_ALU_DEPTH 3u

/* A noperspective input that only picks a texture's coordinate is smooth (the texture unit
 * iterates a coordinate perspective-correct, and takes nothing computed from it).  Only the state
 * tracker's own blit and upload shaders have such an input (GLES2 has no noperspective), and they
 * draw with w = 1 everywhere, where the two are the same.  The fragment layout carries the
 * choice to the vertex shader, which then writes no w. */
void
demote_sample_noperspective(nir_shader *nir)
{
   if (nir->info.stage != MESA_SHADER_FRAGMENT)
      return;
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);

   nir_foreach_shader_in_variable (var, nir) {
      if (var->data.interpolation != INTERP_MODE_NOPERSPECTIVE || var->data.location < VARYING_SLOT_VAR0)
         continue;
      unsigned first = var->data.location, n = glsl_count_vec4_slots(var->type, false, false);
      bool only = true, any = false;

      nir_foreach_block (blk, impl) {
         nir_foreach_instr (instr, blk) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);

            /* (before nir_lower_io the input is a load_deref of the variable) */
            if (in->intrinsic == nir_intrinsic_load_deref) {
               if (nir_deref_instr_get_variable(nir_src_as_deref(in->src[0])) == var) {
                  any = true;
                  only &= only_sample_coords(&in->def, SAMPLE_COORD_ALU_DEPTH);
               }
               continue;
            }
            if (in->intrinsic != nir_intrinsic_load_input &&
                in->intrinsic != nir_intrinsic_load_interpolated_input)
               continue;
            unsigned loc = nir_intrinsic_io_semantics(in).location;

            if (loc + nir_intrinsic_io_semantics(in).num_slots <= first || loc >= first + n)
               continue;
            any = true;
            only &= only_sample_coords(&in->def, SAMPLE_COORD_ALU_DEPTH);
         }
      }
      if (any && only)
         var->data.interpolation = INTERP_MODE_SMOOTH;
   }
}


/*
 * gl_PointCoord on a USSE2 core: no state is known that makes the hardware generate it
 * (sgx544-a31.md "Points and lines"), so the pixel program computes it. The point draw's vertex
 * program writes the point's window center and the reciprocal of its size into a varying of the
 * driver's own, the same at all of the point's pixels, and the pixel program takes
 * (gl_FragCoord.xy - center) / size + 0.5.
 */
#define SGX_POINT_VARYING_NAME  "sgx_point"
#define SGX_POINT_VARYING_SLOT  VARYING_SLOT_VAR31 /* the same in both stages: they are matched by slot */
#define SGX_POINT_VARYING_COMPS 3u
#define SGX_POINT_INV_SIZE_COMP 2u
#define SGX_POINT_COORD_CENTER  0.5f
#define SGX_POINT_SIZE_MIN      1.0f

/* the point varying; NULL if the program has one of its own in the slot */
static nir_variable *
add_point_varying(nir_shader *nir, nir_variable_mode mode)
{
   nir_foreach_variable_with_modes (var, nir, mode) {
      if (var->data.location + (int)glsl_count_vec4_slots(var->type, false, false) >
          SGX_POINT_VARYING_SLOT)
         return NULL;
   }
   nir_variable *v = nir_variable_create(nir, mode, glsl_vec_type(SGX_POINT_VARYING_COMPS),
                                         SGX_POINT_VARYING_NAME);

   v->data.location = SGX_POINT_VARYING_SLOT;
   v->data.precision = GLSL_PRECISION_HIGH;
   return v;
}

/* a pixel program: every load of gl_PointCoord becomes the computed coordinate; lower_left: t grows
 * up the window (gallium's sprite_coord_mode), not down. Whether it reads the point varying */
bool
lower_point_coord_fs(nir_shader *nir, bool lower_left)
{
   nir_variable *pntc = nir_find_variable_with_location(nir, nir_var_shader_in, VARYING_SLOT_PNTC);

   if (!pntc || !frag_input_used(nir, pntc))
      return false;
   nir_variable *point = add_point_varying(nir, nir_var_shader_in);

   if (!point)
      return false; /* (refused later: a point coordinate iteration) */
   nir_variable *pos = nir_get_variable_with_location(nir, nir_var_shader_in, VARYING_SLOT_POS,
                                                      glsl_vec4_type());
   nir_variable *coord = nir_variable_create(nir, nir_var_shader_temp, pntc->type, "sgx_pointcoord");
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_builder b = nir_builder_at(nir_before_impl(impl));
   nir_def *pt = nir_load_var(&b, point);
   nir_def *at = nir_fsub(&b, nir_trim_vector(&b, nir_load_var(&b, pos), 2),
                          nir_trim_vector(&b, pt, 2));
   nir_def *pc = nir_fadd_imm(&b, nir_fmul(&b, at, nir_channel(&b, pt, SGX_POINT_INV_SIZE_COMP)),
                              SGX_POINT_COORD_CENTER);

   if (lower_left)
      pc = nir_vec2(&b, nir_channel(&b, pc, 0), nir_fsub_imm(&b, 1.0, nir_channel(&b, pc, 1)));
   nir_store_var(&b, coord, pc, nir_component_mask(2));
   nir_foreach_function_impl (f, nir) {
      nir_foreach_block (block, f) {
         nir_foreach_instr (instr, block) {
            if (instr->type != nir_instr_type_deref)
               continue;
            nir_deref_instr *d = nir_instr_as_deref(instr);

            if (d->deref_type == nir_deref_type_var && d->var == pntc)
               d->var = coord;
         }
      }
      nir_progress(true, f, nir_metadata_control_flow);
   }
   exec_node_remove(&pntc->node);
   nir_fixup_deref_modes(nir);
   NIR_PASS(_, nir, nir_lower_vars_to_ssa);
   NIR_PASS(_, nir, nir_opt_dce);
   return true;
}

/* the point draw's vertex program: the varying above, from the position and size st stores once
 * each at the program's end, and the draw's viewport (vp: x and y scale, then translate) */
void
lower_point_coord_vs(nir_shader *nir, const float vp[SGX_SPEC_POINT_VP_WORDS], float size_max)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_intrinsic_instr *pos = NULL, *size = NULL;
   nir_instr *last = NULL;

   nir_foreach_block (block, impl) {
      nir_foreach_instr (instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);

         if (in->intrinsic != nir_intrinsic_store_deref)
            continue;
         nir_variable *var = nir_deref_instr_get_variable(nir_src_as_deref(in->src[0]));

         if (!var || var->data.mode != nir_var_shader_out)
            continue;
         if (var->data.location == VARYING_SLOT_POS)
            pos = in;
         else if (var->data.location == VARYING_SLOT_PSIZ)
            size = in;
         else
            continue;
         last = instr;
      }
   }
   nir_variable *point = pos && size && pos->instr.block == size->instr.block
                            ? add_point_varying(nir, nir_var_shader_out)
                            : NULL;

   if (!point) {
      fprintf(stderr, "sgx: gl_PointCoord: the vertex program's position and size are not stored "
                      "together, the coordinate is undefined\n");
      return;
   }
   nir_builder b = nir_builder_at(nir_after_instr(last));
   nir_def *p = pos->src[1].ssa, *rw = nir_frcp(&b, nir_channel(&b, p, 3));
   nir_def *s = nir_fmin(&b, nir_fmax(&b, nir_channel(&b, size->src[1].ssa, 0),
                                      nir_imm_float(&b, SGX_POINT_SIZE_MIN)),
                         nir_imm_float(&b, size_max));
   nir_def *c[2];

   for (unsigned k = 0; k < 2; k++)
      c[k] = nir_fadd_imm(&b, nir_fmul_imm(&b, nir_fmul(&b, nir_channel(&b, p, k), rw), vp[k]),
                          vp[2 + k]);
   nir_store_var(&b, point, nir_vec3(&b, c[0], c[1], nir_frcp(&b, s)),
                 nir_component_mask(SGX_POINT_VARYING_COMPS));
   nir_progress(true, impl, nir_metadata_control_flow);
}

/*
 * glLineStipple on a USSE2 core. A discarding program's lines are not drawn (sgx_draw544_vbo), so the
 * gaps put the tile's color back (discard_keeps_tile). The pixel program counts the pixels from the
 * line's start along its longer axis: the vertex program writes (w x, w y, w) of the window position
 * at the start and zero at the end, and the varying is that of the start at every pixel but for a
 * factor, whatever the perspective, which the division by its w takes out.
 *
 * The count starts again at each segment of a strip or loop (OpenGL 2.1 3.4.2 goes on), as no vertex
 * has the length of the ones before it.
 */
#define SGX_LINE_VARYING_NAME  "sgx_line_start"
#define SGX_LINE_VARYING_SLOT  VARYING_SLOT_VAR28
#define SGX_LINE_VARYING_COMPS 3u
/* the first pixel's center is 0 to 1 past the start: half the room for an inexact division each way */
#define SGX_LINE_COUNT_BIAS    0.125f

static nir_variable *
add_line_varying(nir_shader *nir, nir_variable_mode mode)
{
   nir_foreach_variable_with_modes (var, nir, mode) {
      if (var->data.location == SGX_LINE_VARYING_SLOT)
         return NULL;
   }
   nir_variable *v = nir_variable_create(nir, mode, glsl_vec_type(SGX_LINE_VARYING_COMPS),
                                         SGX_LINE_VARYING_NAME);

   v->data.location = SGX_LINE_VARYING_SLOT;
   v->data.precision = GLSL_PRECISION_HIGH;
   return v;
}

/* whether the program reads the varying now */
bool
lower_line_stipple_fs(nir_shader *nir, uint32_t stipple)
{
   const uint32_t pattern = FIELD_GET(SGX_LINE_STIPPLE_PATTERN_MASK, stipple);
   const unsigned factor = FIELD_GET(SGX_LINE_STIPPLE_FACTOR_MASK, stipple);
   nir_variable *start = add_line_varying(nir, nir_var_shader_in);
   uint32_t rows[SGX_STIPPLE_SIZE], row = 0;

   if (!start)
      return false;
   /* a polygon stipple of one row, its first pixel the highest bit */
   for (unsigned k = 0; k < SGX_STIPPLE_SIZE; k++)
      row = row << 1 | (pattern >> k % SGX_LINE_STIPPLE_BITS & 1);
   for (unsigned k = 0; k < SGX_STIPPLE_SIZE; k++)
      rows[k] = row;

   nir_variable *pos = nir_get_variable_with_location(nir, nir_var_shader_in, VARYING_SLOT_POS,
                                                      glsl_vec4_type());
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_builder b = nir_builder_at(nir_before_impl(impl));
   nir_def *s = nir_load_var(&b, start);
   nir_def *from = nir_fmul(&b, nir_trim_vector(&b, s, 2), nir_frcp(&b, nir_channel(&b, s, 2)));
   nir_def *d = nir_fabs(&b, nir_fsub(&b, nir_trim_vector(&b, nir_load_var(&b, pos), 2), from));
   nir_def *n = nir_ffloor(&b, nir_fadd_imm(&b, nir_fmax(&b, nir_channel(&b, d, 0),
                                                         nir_channel(&b, d, 1)),
                                            SGX_LINE_COUNT_BIAS));

   if (factor > 1) /* (the half as in slice_tile) */
      n = nir_ffloor(&b, nir_fmul_imm(&b, nir_fadd_imm(&b, n, 0.5), 1.0 / factor));
   nir_discard_if(&b, nir_inot(&b, sgx_stipple_bit(&b, n, nir_imm_float(&b, 0.0f), rows)));
   nir->info.fs.uses_discard = true;
   nir_progress(true, impl, nir_metadata_none);
   return true;
}

/* the lines' vertex program: the varying above; the slot of the input the draw gives 1 at a line's
 * start, plus 1, or 0 */
unsigned
lower_line_start_vs(nir_shader *nir, const float vp[SGX_SPEC_POINT_VP_WORDS])
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_intrinsic_instr *pos = NULL;

   nir_foreach_block (block, impl) {
      nir_foreach_instr (instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);

         if (in->intrinsic != nir_intrinsic_store_deref)
            continue;
         nir_variable *var = nir_deref_instr_get_variable(nir_src_as_deref(in->src[0]));

         if (var && var->data.mode == nir_var_shader_out && var->data.location == VARYING_SLOT_POS)
            pos = in;
      }
   }
   nir_variable *line = pos ? add_line_varying(nir, nir_var_shader_out) : NULL;

   if (!line) {
      fprintf(stderr, "sgx: glLineStipple: the vertex program has no room for the line's start, the "
                      "pattern is undefined\n");
      return 0;
   }
   nir_variable *at_start = add_vertex_input(nir, glsl_float_type(), "sgx_line_at_start");
   nir_builder b = nir_builder_at(nir_after_instr(&pos->instr));
   nir_def *p = pos->src[1].ssa, *w = nir_channel(&b, p, 3), *on = nir_load_var(&b, at_start);
   nir_def *c[2];

   for (unsigned k = 0; k < 2; k++)
      c[k] = nir_fadd(&b, nir_fmul_imm(&b, nir_channel(&b, p, k), vp[k]), nir_fmul_imm(&b, w, vp[2 + k]));
   nir_store_var(&b, line, nir_fmul(&b, nir_vec3(&b, c[0], c[1], w), on),
                 nir_component_mask(SGX_LINE_VARYING_COMPS));
   nir_progress(true, impl, nir_metadata_control_flow);
   return at_start->data.driver_location + 1;
}


/* the clip distances of one stage as the driver's varyings; false if the program has one of its own
 * in a slot, or distances that are not a vec4 a set */
bool
move_clip_distances(nir_shader *nir, nir_variable_mode mode)
{
   nir_variable *clip[SGX_CLIP_SETS];
   bool any = false;

   for (unsigned h = 0; h < SGX_CLIP_SETS; h++) {
      clip[h] = nir_find_variable_with_location(nir, mode, VARYING_SLOT_CLIP_DIST0 + h);
      any |= clip[h] != NULL;
      if (clip[h] && clip[h]->type != glsl_vec4_type())
         return false;
   }
   if (!any)
      return true;
   nir_foreach_variable_with_modes (var, nir, mode) {
      const int end = var->data.location + (int)glsl_count_vec4_slots(var->type, false, false);

      if (var->data.location < (int)(SGX_CLIP_VARYING_SLOT + SGX_CLIP_SETS) &&
          end > (int)SGX_CLIP_VARYING_SLOT)
         return false;
   }
   for (unsigned h = 0; h < SGX_CLIP_SETS; h++) {
      if (!clip[h])
         continue;
      clip[h]->data.location = SGX_CLIP_VARYING_SLOT + h;
      clip[h]->data.precision = GLSL_PRECISION_HIGH;
   }
   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
   return true;
}


void
add_halfz_distance(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_variable *clip = NULL;

   if (nir_find_variable_with_location(nir, nir_var_shader_out,
                                       VARYING_SLOT_CLIP_DIST0 + SGX_HALFZ_CLIP_SET))
      return;
   nir_foreach_block (block, impl) {
      nir_foreach_instr_safe (instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);

         if (in->intrinsic != nir_intrinsic_store_deref)
            continue;
         nir_variable *var = nir_deref_instr_get_variable(nir_src_as_deref(in->src[0]));

         if (!var || var->data.mode != nir_var_shader_out ||
             var->data.location != VARYING_SLOT_POS)
            continue;
         if (!clip) {
            clip = nir_variable_create(nir, nir_var_shader_out, glsl_vec4_type(), "sgx_halfz");
            clip->data.location = VARYING_SLOT_CLIP_DIST0 + SGX_HALFZ_CLIP_SET;
         }
         nir_builder b = nir_builder_at(nir_after_instr(instr));
         nir_def *zero = nir_imm_float(&b, 0.0f);

         nir_store_var(&b, clip,
                       nir_vec4(&b, nir_channel(&b, in->src[1].ssa, 2), zero, zero, zero),
                       nir_component_mask(SGX_CLIP_SET_PLANES));
      }
   }
   nir_progress(clip != NULL, impl, nir_metadata_control_flow);
}


/* The SGX544's 24-bit depth texture (sgx544_tex_is_z24): the sampler reads its word as an 8888
 * texel, B, G, R, A, so the depth's bytes come back from high to low in X, Y and Z, each n / 255.
 * The depth is their sum, each byte at its weight over the 24-bit maximum. */
#define Z24_BYTE_MAX      255.0
#define Z24_DEPTH_MAX     16777215.0 /* (1 << 24) - 1 */
#define Z24_HIGH_WEIGHT   65536.0    /* the high byte's place */
#define Z24_MID_WEIGHT    256.0
#define Z24_LOW_WEIGHT    1.0
#define Z24_HIGH_CHAN     0u
#define Z24_MID_CHAN      1u
#define Z24_LOW_CHAN      2u
/* a view swizzle word's channels (sgx544_tex_view_swizzle): three bits each from b0 */
#define Z24_SWZ_CHAN_BITS 3u
#define Z24_SWZ_CHAN_MASK 7u

/* lower_z24_unpack's state: the depth units, the ones sampled for a compare, and the view
 * swizzles (sgx544_tex_view_swizzle's words, 0 for none) */
struct z24_unpack_data {
   uint32_t units, shadow;
   const uint16_t *swz;
   const struct sgx_depth_inplace *inplace; /* the units read where they were rendered: size not 0 */
};

/* the stored depth's image (sgx_zls_image): the pixels a side of a block and the words of one */
#define ZLS_BLOCK_PIXELS 32.0
#define ZLS_BLOCK_WORDS  1024.0

/* a coordinate's texel along axes of size n, a whole number, as the sampler wraps and picks the nearest */
static nir_def *
depth_texel(nir_builder *b, nir_def *c, unsigned wrap, nir_def *n)
{
   if (wrap == SGX_SLICE_WRAP_REPEAT) {
      c = nir_ffract(b, c);
   } else if (wrap == SGX_SLICE_WRAP_MIRROR) {
      c = nir_fmul_imm(b, nir_ffract(b, nir_fmul_imm(b, c, 0.5)), 2.0);
      c = nir_fmin(b, c, nir_fsub_imm(b, 2.0, c));
   }
   c = nir_fmul(b, c, n);
   if (wrap == SGX_SLICE_WRAP_CLAMP)
      c = nir_fmax(b, c, nir_imm_zero(b, c->num_components, 32));
   return nir_ffloor(b, nir_fmin(b, c, nir_fadd_imm(b, n, -1.0)));
}

/* texel indices (whole numbers, a vecN) as their places in their blocks and their blocks, each over 32 */
static void
depth_texel_split(nir_builder *b, nir_def *at, nir_def **in, nir_def **block)
{
   at = nir_fmul_imm(b, at, 1.0 / ZLS_BLOCK_PIXELS);
   *in = nir_ffract(b, at);
   *block = nir_fsub(b, at, *in);
}

/* the image coordinate of the word of the texel in[a] of block[a] on each axis (depth_texel_split's) */
static nir_def *
depth_word_uv(nir_builder *b, const struct sgx_depth_inplace *d, nir_def *in[2], nir_def *block[2])
{
   const unsigned per_row = d->image[0] / (unsigned)ZLS_BLOCK_WORDS;
   const double rows = d->image[1];
   /* (a row of pixels, 32 words, is 1/32 of the block's: in[1] as it is) */
   nir_def *u = nir_ffma(b, in[0], nir_imm_float(b, 1.0 / ZLS_BLOCK_PIXELS),
                         nir_fadd_imm(b, in[1], 0.5 / ZLS_BLOCK_WORDS));
   nir_def *v;

   if (per_row == 1) {
      v = nir_ffma(b, block[1], nir_imm_float(b, d->across / rows),
                   nir_ffma(b, block[0], nir_imm_float(b, 1.0 / rows), nir_imm_float(b, 0.5 / rows)));
   } else {
      nir_def *n = nir_ffma(b, block[1], nir_imm_float(b, d->across), block[0]);
      nir_def *row = nir_ffloor(b, nir_fmul_imm(b, n, 1.0 / per_row));

      u = nir_fmul_imm(b, nir_fadd(b, u, nir_fsub(b, n, nir_fmul_imm(b, row, per_row))), 1.0 / per_row);
      v = nir_ffma(b, row, nir_imm_float(b, 1.0 / rows), nir_imm_float(b, 0.5 / rows));
   }
   return nir_vec2(b, u, v);
}

/* the F32 word at image coordinate uv, through tex's unit */
static nir_def *
depth_word_read(nir_builder *b, const nir_tex_instr *tex, nir_def *uv)
{
   nir_tex_instr *t = nir_tex_instr_create(b->shader, 1);

   t->op = nir_texop_tex;
   t->sampler_dim = GLSL_SAMPLER_DIM_2D;
   t->coord_components = 2;
   t->dest_type = nir_type_float32;
   t->texture_index = tex->texture_index;
   t->sampler_index = tex->sampler_index;
   t->backend_flags = SGX_TEX_WORD;
   t->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, uv);
   nir_def_init(&t->instr, &t->def, 4, 32);
   nir_builder_instr_insert(b, &t->instr);
   return nir_channel(b, &t->def, 0);
}

/*
 * The depth of a read of a texture in its ZLS buffer: blocks of 32 x 32 pixels, across of them in a row,
 * each 1024 words with its rows in order. As a linear image 1024 texels wide a row is a block, 2048
 * wide two of them and 4096 wide four. Pixel (32 bx + px, 32 by + py) is word 32 py + px of block
 * across by + bx. All of it is exact in F32 but the row's division by the height, which is far within
 * half a texel. The word is the depth, F32: no byte is put back together.
 */
static nir_def *
depth_read_inplace(nir_builder *b, nir_tex_instr *tex, const struct sgx_depth_inplace *d)
{
   nir_def *st = nir_f2f32(b, tex->src[nir_tex_instr_src_index(tex, nir_tex_src_coord)].src.ssa);
   const int pi = nir_tex_instr_src_index(tex, nir_tex_src_projector);

   if (pi >= 0)
      st = nir_fmul(b, st, nir_frcp(b, nir_f2f32(b, tex->src[pi].src.ssa)));
   nir_def *size = nir_imm_vec2(b, d->size[0], d->size[1]), *at;

   st = nir_trim_vector(b, st, 2);
   if (d->wrap[0] == d->wrap[1])
      at = depth_texel(b, st, d->wrap[0], size);
   else
      at = nir_vec2(b, depth_texel(b, nir_channel(b, st, 0), d->wrap[0], nir_channel(b, size, 0)),
                    depth_texel(b, nir_channel(b, st, 1), d->wrap[1], nir_channel(b, size, 1)));
   nir_def *px, *blk;

   depth_texel_split(b, at, &px, &blk);
   nir_def *in[2] = {nir_channel(b, px, 0), nir_channel(b, px, 1)};
   nir_def *block[2] = {nir_channel(b, blk, 0), nir_channel(b, blk, 1)};

   return depth_word_read(b, tex, depth_word_uv(b, d, in, block));
}

/* one channel of a view swizzle (a PIPE_SWIZZLE_*) of the vector v */
static nir_def *
z24_swizzle_chan(nir_builder *b, nir_def *v, unsigned sw)
{
   if (sw <= PIPE_SWIZZLE_W)
      return nir_channel(b, v, sw);
   return nir_imm_float(b, sw == PIPE_SWIZZLE_1 ? 1.0f : 0.0f);
}

static bool
lower_z24_unpack(nir_builder *b, nir_tex_instr *tex, void *data)
{
   const struct z24_unpack_data *zd = data;
   const unsigned u = tex->texture_index;

   if (u >= PIPE_MAX_SAMPLERS || !(zd->units >> u & 1) || nir_tex_instr_is_query(tex) ||
       tex->def.num_components != 4 || tex->is_shadow || (tex->backend_flags & SGX_TEX_WORD))
      return false;
   const bool inplace = zd->inplace && u < SGX_SPEC_TEX_UNITS && zd->inplace[u].size[0];
   nir_def *t = &tex->def, *d;

   b->cursor = inplace ? nir_before_instr(&tex->instr) : nir_after_instr(&tex->instr);
   if (inplace && nir_tex_instr_src_index(tex, nir_tex_src_backend1) >= 0) {
      /* (a tap of lower_depth_taps' SHARED form: its word's image coordinate) */
      d = depth_word_read(b, tex, tex->src[nir_tex_instr_src_index(tex, nir_tex_src_backend1)].src.ssa);
   } else if (inplace) {
      d = depth_read_inplace(b, tex, &zd->inplace[u]);
   } else {
      d = nir_fmul_imm(b, nir_channel(b, t, Z24_HIGH_CHAN),
                       Z24_BYTE_MAX * Z24_HIGH_WEIGHT / Z24_DEPTH_MAX);
      d = nir_ffma(b, nir_channel(b, t, Z24_MID_CHAN),
                   nir_imm_float(b, Z24_BYTE_MAX * Z24_MID_WEIGHT / Z24_DEPTH_MAX), d);
      d = nir_ffma(b, nir_channel(b, t, Z24_LOW_CHAN),
                   nir_imm_float(b, Z24_BYTE_MAX * Z24_LOW_WEIGHT / Z24_DEPTH_MAX), d);
   }
   /* GL's depth texture before its mode's swizzle: the depth in X, Y and Z, 1 in W */
   nir_def *v = nir_vec4(b, d, d, d, nir_imm_float(b, 1.0f));

   /* a plain sample takes the view's swizzle (the mode's: LUMINANCE X X X 1, INTENSITY
    * X X X X, ALPHA 0 0 0 X) here, as nir_lower_tex's would go on the raw bytes; a compare's
    * goes on the compare's result (lower_shadow_in_shader) */
   if (zd->swz && zd->swz[u] && !(zd->shadow >> u & 1)) {
      const uint16_t s = zd->swz[u];

      v = nir_vec4(b, z24_swizzle_chan(b, v, s & Z24_SWZ_CHAN_MASK),
                   z24_swizzle_chan(b, v, s >> Z24_SWZ_CHAN_BITS & Z24_SWZ_CHAN_MASK),
                   z24_swizzle_chan(b, v, s >> (2 * Z24_SWZ_CHAN_BITS) & Z24_SWZ_CHAN_MASK),
                   z24_swizzle_chan(b, v, s >> (3 * Z24_SWZ_CHAN_BITS) & Z24_SWZ_CHAN_MASK));
   }
   if (inplace)
      nir_def_replace(t, v);
   else
      nir_def_rewrite_uses_after(t, v);
   return true;
}

/* the indices of the two texels of each axis a 2 x 2 filter mixes, the low one's (i0, whole numbers) and the
 * next, wrapped as the unit read in place wraps: lo and hi, each a vec2 */
static void
depth_tap_texels(nir_builder *b, const struct sgx_depth_inplace *d, nir_def *i0, nir_def **lo, nir_def **hi)
{
   nir_def *t[2][2];

   if (d->wrap[0] == SGX_SLICE_WRAP_CLAMP && d->wrap[1] == SGX_SLICE_WRAP_CLAMP) {
      nir_def *zero = nir_imm_zero(b, 2, 32), *last = nir_imm_vec2(b, d->size[0] - 1.0f, d->size[1] - 1.0f);

      *lo = nir_fmin(b, nir_fmax(b, i0, zero), last);
      *hi = nir_fmin(b, nir_fmax(b, nir_fadd_imm(b, i0, 1.0), zero), last);
      return;
   }
   /* (the other wraps: each texel's center wrapped and rounded down, as a nearest read of it; both axes at
    * once where they wrap alike) */
   if (d->wrap[0] == d->wrap[1]) {
      nir_def *size = nir_imm_vec2(b, d->size[0], d->size[1]);
      nir_def *inv = nir_imm_vec2(b, 1.0f / d->size[0], 1.0f / d->size[1]);
      nir_def *c = nir_fmul(b, nir_fadd_imm(b, i0, 0.5), inv);

      *lo = depth_texel(b, c, d->wrap[0], size);
      *hi = depth_texel(b, nir_fadd(b, c, inv), d->wrap[0], size);
      return;
   }
   for (unsigned a = 0; a < 2; a++) {
      const double n = d->size[a];

      for (unsigned k = 0; k < 2; k++)
         t[a][k] = depth_texel(b, nir_fmul_imm(b, nir_fadd_imm(b, nir_channel(b, i0, a), k + 0.5), 1.0 / n),
                               d->wrap[a], nir_imm_float(b, n));
   }
   *lo = nir_vec2(b, t[0][0], t[1][0]);
   *hi = nir_vec2(b, t[0][1], t[1][1]);
}

/* SGX_DEPTH_PCF: a sample of a LINEAR depth texture as the four texels of the bilinear filter, each at its
 * center, mixed with the filter's weights; of a compared texture the four compares. Before the compares are
 * made and the texels read, either way. TAPS: each tap's coordinate its own, read as any sample of the unit.
 * SHARED: the coordinates are two values an axis, the low texel's and the next one's; a unit read in place
 * has its two texels an axis wrapped and split into block and place once, and each tap carries its word's
 * image coordinate as its backend1 source, which lower_z24_unpack reads (the same words as TAPS reads, with
 * no wrap or split done four times). */
/* one level's four taps of lower_depth_taps' level form: each a read at that level's texel center, at the
 * level (an explicit LOD, as a tap's own coordinate has no derivative the TPU could take it from), mixed with
 * the bilinear weights; or, where lin is false, the nearest of them. st: the coordinate in the base level's
 * units (0..1), base: the base level's size, level: the level past the base (a whole number, 32-bit float);
 * lin NULL: never LINEAR, unless always_lin */
/* 2^-l is raised by this before a level's size is floored (sgx_program.c level_size's LEVEL_EXP2_ROOM: the
 * fraction of size * 2^-l is a multiple of 2^-l, and with a size of at most 4096 texels the room adds at most
 * 2^-8 of that) */
#define DEPTH_MIP_EXP2_ROOM (1.0f + 0x1p-20f)

static nir_def *
depth_mip_level(nir_builder *b, nir_tex_instr *tex, nir_def *st, nir_def *base, nir_def *level, nir_def *lin,
                bool always_lin)
{
   const int at = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   nir_def *coord = tex->src[at].src.ssa;
   /* the level's size: the base's halved level times, rounded down, at least 1 (2^-level raised by
    * DEPTH_MIP_EXP2_ROOM first: the SGX544's exp2 of -3, -5, -6 and -7 is a hair short of the power of
    * two, which made a level's size a texel less and its taps the wrong texels) */
   nir_def *k = nir_fmul_imm(b, nir_fexp2(b, nir_fneg(b, level)), DEPTH_MIP_EXP2_ROOM);
   nir_def *sz = nir_fmax(b, nir_ffloor(b, nir_fmul(b, base, nir_replicate(b, k, 2))), nir_imm_float(b, 1.0f));
   nir_def *p = nir_fadd_imm(b, nir_fmul(b, st, sz), -0.5);
   nir_def *i0 = nir_ffloor(b, p), *f = nir_fsub(b, p, i0), *t[4];

   for (unsigned k = 0; k < ARRAY_SIZE(t); k++) {
      nir_tex_instr *tap = nir_instr_as_tex(nir_instr_clone(b->shader, &tex->instr));
      nir_def *c = nir_fdiv(b, nir_fadd(b, i0, nir_imm_vec2(b, (k & 1) + 0.5f, (k >> 1) + 0.5f)), sz);
      int li;

      /* (a 2D array's layer stays the sample's) */
      if (coord->num_components > 2)
         c = nir_vec3(b, nir_channel(b, c, 0), nir_channel(b, c, 1), nir_channel(b, coord, 2));
      while ((li = nir_tex_instr_src_index(tap, nir_tex_src_bias)) >= 0 ||
             (li = nir_tex_instr_src_index(tap, nir_tex_src_lod)) >= 0)
         nir_tex_instr_remove_src(tap, li);
      tap->op = nir_texop_txl;
      nir_builder_instr_insert(b, &tap->instr);
      nir_src_rewrite(&tap->src[nir_tex_instr_src_index(tap, nir_tex_src_coord)].src, c);
      nir_tex_instr_add_src(tap, nir_tex_src_lod, level);
      t[k] = &tap->def;
   }
   const unsigned n = tex->def.num_components;
   nir_def *fx = nir_replicate(b, nir_channel(b, f, 0), n), *fy = nir_replicate(b, nir_channel(b, f, 1), n);
   nir_def *mix = nir_flrp(b, nir_flrp(b, t[0], t[1], fx), nir_flrp(b, t[2], t[3], fx), fy);

   if (always_lin)
      return mix;
   /* the nearest texel: the high one of an axis where the coordinate is past the middle of the two */
   nir_def *hi = nir_fge_imm(b, f, 0.5f);
   nir_def *sx = nir_channel(b, hi, 0), *sy = nir_channel(b, hi, 1);
   nir_def *one = nir_bcsel(b, sy, nir_bcsel(b, sx, t[3], t[2]), nir_bcsel(b, sx, t[1], t[0]));

   return lin ? nir_bcsel(b, lin, mix, one) : one;
}

/* lower_depth_taps' level form (usse2_spec depth_mip): the program picks the level as GL does and filters in
 * it. The sample's LOD (lambda) is its own (textureLod), else the coordinate's derivatives' at the base level
 * plus its bias and the sampler's, clamped to the sampler's MIN_LOD and MAX_LOD. Magnified (lambda <= 0: dEQP's
 * threshold) it is the magnifier's filter in the base level; minified the minifier's in the nearest level, or
 * in the two a LINEAR mip filter mixes. A LINEAR filter is the four taps of depth_mip_level, a NEAREST one the
 * nearest of them. Each tap is compared after (lower_shadow_in_shader), so a compare's result is the
 * percentage closer filter GL asks for. Up to eight reads, where the sampler alone gives the nearest
 * texel's compare. A level's taps are read at an explicit LOD at that level's texel centers, its size
 * from the program's exp2 (DEPTH_MIP_EXP2_ROOM). Not a mipmapped 2D array (sgx544_depth_reads).
 * SGX_DEBUG=depthmipbase keeps round 2's form: of a mipmap only the magnified side is the program's, the
 * minified side the sampler's own read. */
static bool
lower_depth_taps_mip(nir_builder *b, nir_tex_instr *tex, const uint16_t size[2], const struct sgx_depth_mip *m)
{
   const int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   const bool min_lin = m->flags & SGX_DEPTH_MIP_MIN_LIN_FLAG, mag_lin = m->flags & SGX_DEPTH_MIP_MAG_LIN_FLAG;
   const bool mip_lin = (m->flags & SGX_DEPTH_MIP_LIN_FLAG) && m->top;

   if (tex->op != nir_texop_tex && tex->op != nir_texop_txb && tex->op != nir_texop_txl)
      return false;
   b->cursor = nir_before_instr(&tex->instr);
   nir_def *q = nir_steal_tex_src(tex, nir_tex_src_projector);

   if (q) {
      nir_def *inv = nir_frcp(b, q);
      const int c = nir_tex_instr_src_index(tex, nir_tex_src_coord);
      const int r = nir_tex_instr_src_index(tex, nir_tex_src_comparator);

      nir_src_rewrite(&tex->src[c].src, nir_fmul(b, tex->src[c].src.ssa, inv));
      if (r >= 0)
         nir_src_rewrite(&tex->src[r].src, nir_fmul(b, tex->src[r].src.ssa, inv));
   }
   nir_def *coord = tex->src[nir_tex_instr_src_index(tex, nir_tex_src_coord)].src.ssa;
   nir_def *st = nir_f2f32(b, nir_trim_vector(b, coord, 2));
   nir_def *base = nir_imm_vec2(b, size[0], size[1]);
   nir_def *zero = nir_imm_float(b, 0.0f), *level0 = zero, *level1 = NULL, *f = NULL, *lin = NULL;

   (void)ci;
   if (m->top || min_lin != mag_lin) {
      const int li = nir_tex_instr_src_index(tex, nir_tex_src_lod);
      const int bi = nir_tex_instr_src_index(tex, nir_tex_src_bias);
      nir_def *lod;

      if (tex->op == nir_texop_txl && li >= 0) {
         lod = nir_f2f32(b, tex->src[li].src.ssa);
      } else {
         nir_def *s = nir_fmul(b, st, base);
         nir_def *dx = nir_ddx(b, s), *dy = nir_ddy(b, s);

         lod = nir_fmul_imm(b, nir_flog2(b, nir_fmax(b, nir_fdot(b, dx, dx), nir_fdot(b, dy, dy))), 0.5);
         if (bi >= 0)
            lod = nir_fadd(b, lod, nir_f2f32(b, tex->src[bi].src.ssa));
      }
      lod = nir_fadd_imm(b, lod, m->lod[SGX_DEPTH_MIP_LOD_BIAS]);
      lod = nir_fmin(b, nir_fmax(b, lod, nir_imm_float(b, m->lod[SGX_DEPTH_MIP_LOD_MIN])),
                     nir_imm_float(b, m->lod[SGX_DEPTH_MIP_LOD_MAX]));
      nir_def *mag = nir_fge(b, zero, lod);

      /* (depthmipbase: a mipmap's magnified side alone, the base level's taps; minified, the sample as it
       * was, the TPU's level and the nearest texel's compare) */
      if (m->top && (sgx_drv_debug2 & SGX_DEBUG2_DEPTH_MIP_BASE)) {
         nir_def *r0 = depth_mip_level(b, tex, st, base, zero, NULL, mag_lin);

         b->cursor = nir_after_instr(&tex->instr);
         nir_def_rewrite_uses_after(&tex->def, nir_bcsel(b, mag, r0, &tex->def));
         return true;
      }
      /* (the in-level filter: the magnifier's or the minifier's) */
      if (min_lin != mag_lin)
         lin = mag_lin ? mag : nir_inot(b, mag);
      if (m->top) {
         nir_def *top = nir_imm_float(b, m->top);

         if (mip_lin) {
            /* (magnified, the base level alone: the weight is 0 there) */
            level0 = nir_fmin(b, nir_fmax(b, nir_ffloor(b, lod), zero), top);
            level1 = nir_fmin(b, nir_fadd_imm(b, level0, 1.0), top);
            f = nir_fsat(b, nir_fsub(b, lod, level0));
         } else {
            /* GL's nearest level: ceil(lambda + 0.5) - 1, the base where magnified */
            level0 = nir_fmin(b, nir_fmax(b, nir_fadd_imm(b, nir_fceil(b, nir_fadd_imm(b, lod, 0.5)), -1.0), zero),
                              top);
         }
      }
   }
   const bool always_lin = min_lin && mag_lin;
   nir_def *r = depth_mip_level(b, tex, st, base, level0, lin, always_lin);

   if (level1) {
      nir_def *r1 = depth_mip_level(b, tex, st, base, level1, lin, always_lin);

      r = nir_flrp(b, r, r1, nir_replicate(b, f, r->num_components));
   }
   nir_def_replace(&tex->def, r);
   return true;
}

bool
lower_depth_taps(nir_builder *b, nir_tex_instr *tex, void *data)
{
   const struct depth_taps_data *td = data;
   const uint16_t(*size)[2] = td->size;
   const unsigned u = tex->texture_index;
   const int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   const int mi = nir_tex_instr_src_index(tex, nir_tex_src_comparator);

   if (u >= SGX_SPEC_TEX_UNITS || !size[u][0] || ci < 0 || tex->sampler_dim != GLSL_SAMPLER_DIM_2D)
      return false;
   if (td->mip && (td->mip[u].flags & SGX_DEPTH_MIP_ON_FLAG))
      return lower_depth_taps_mip(b, tex, size[u], &td->mip[u]);
   if (tex->is_array || (tex->op != nir_texop_tex && tex->op != nir_texop_txb && tex->op != nir_texop_txl))
      return false;
   b->cursor = nir_before_instr(&tex->instr);
   nir_def *q = nir_steal_tex_src(tex, nir_tex_src_projector);

   if (q) {
      nir_def *inv = nir_frcp(b, q);
      const int c = nir_tex_instr_src_index(tex, nir_tex_src_coord);
      const int m = nir_tex_instr_src_index(tex, nir_tex_src_comparator);

      nir_src_rewrite(&tex->src[c].src, nir_fmul(b, tex->src[c].src.ssa, inv));
      if (mi >= 0)
         nir_src_rewrite(&tex->src[m].src, nir_fmul(b, tex->src[m].src.ssa, inv));
   }
   const int at = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   nir_def *st = nir_trim_vector(b, tex->src[at].src.ssa, 2);
   nir_def *p = nir_fadd_imm(b, nir_fmul(b, st, nir_imm_vec2(b, size[u][0], size[u][1])), -0.5);
   nir_def *i0 = nir_ffloor(b, p), *f = nir_fsub(b, p, i0), *t[4];
   const bool shared = td->mode == SGX_DEPTH_PCF_VAL_SHARED;
   const struct sgx_depth_inplace *d = shared && td->inplace && td->inplace[u].size[0] ? &td->inplace[u] : NULL;
   /* SHARED: each axis's two values, low and high: the in-place unit's places and blocks, or the centers */
   nir_def *in[2], *block[2], *center[2];

   if (d) {
      nir_def *lo, *hi;

      depth_tap_texels(b, d, i0, &lo, &hi);
      depth_texel_split(b, lo, &in[0], &block[0]);
      depth_texel_split(b, hi, &in[1], &block[1]);
   } else if (shared) {
      nir_def *inv = nir_imm_vec2(b, 1.0f / size[u][0], 1.0f / size[u][1]);

      center[0] = nir_fmul(b, nir_fadd_imm(b, i0, 0.5), inv);
      center[1] = nir_fadd(b, center[0], inv);
   }
   for (unsigned k = 0; k < ARRAY_SIZE(t); k++) {
      nir_tex_instr *tap = nir_instr_as_tex(nir_instr_clone(b->shader, &tex->instr));
      const unsigned kx = k & 1, ky = k >> 1;
      nir_def *c, *word = NULL;

      if (d) {
         nir_def *tin[2] = {nir_channel(b, in[kx], 0), nir_channel(b, in[ky], 1)};
         nir_def *tblock[2] = {nir_channel(b, block[kx], 0), nir_channel(b, block[ky], 1)};

         c = NULL;
         word = depth_word_uv(b, d, tin, tblock);
      } else if (shared) {
         c = kx == ky ? center[kx] : nir_vec2(b, nir_channel(b, center[kx], 0), nir_channel(b, center[ky], 1));
      } else {
         c = nir_fmul(b, nir_fadd(b, i0, nir_imm_vec2(b, kx + 0.5f, ky + 0.5f)),
                      nir_imm_vec2(b, 1.0f / size[u][0], 1.0f / size[u][1]));
      }
      nir_builder_instr_insert(b, &tap->instr);
      if (word)
         nir_tex_instr_add_src(tap, nir_tex_src_backend1, word);
      else
         nir_src_rewrite(&tap->src[at].src, c);
      t[k] = &tap->def;
   }
   const unsigned n = tex->def.num_components;
   nir_def *fx = nir_replicate(b, nir_channel(b, f, 0), n), *fy = nir_replicate(b, nir_channel(b, f, 1), n);

   nir_def_replace(&tex->def, nir_flrp(b, nir_flrp(b, t[0], t[1], fx), nir_flrp(b, t[2], t[3], fx), fy));
   return true;
}

/* the units a spec has sgx_lower_npot_wrap filter, or work out the LOD of */
uint32_t
npot_wrap_units(const struct sgx_usse2_spec *spec)
{
   uint32_t units = 0;

   for (unsigned u = 0; u < SGX_SPEC_TEX_UNITS; u++)
      if (spec->npot_wrap[u].axes || spec->npot_wrap[u].lod_fix)
         units |= BITFIELD_BIT(u);
   return units;
}

/* On the SGX544, a 24-bit depth unit's shadow samples become plain samples and compares
 * (lower_shadow_in_shader, each unit's function from the draw's sampler: spec compare), then
 * every sample of those units is put back together as the depth (lower_z24_unpack), which the
 * compare reads. (A unit read where it was rendered, inplace: its depth is a word of the ZLS buffer, the
 * rest is the same.) A fixed-point depth's reference is clamped, as GL clamps it. Before
 * nir_lower_tex: the units' swizzles are taken here, so swz_out (the swizzles left to
 * nir_lower_tex) has them cleared */
void
lower_z24_samples(nir_shader *nir, uint32_t zunpack, const struct sgx_depth_inplace *inplace,
                  const uint8_t *compare, const uint16_t *swz, uint16_t swz_out[PIPE_MAX_SAMPLERS])
{
   uint8_t cmp[PIPE_MAX_SAMPLERS] = {0};
   struct z24_unpack_data zd = {.units = zunpack, .shadow = shadow_units(nir) & zunpack,
                                .swz = swz, .inplace = inplace};
   /* (a fixed-point depth's reference is clamped, a float one's is not) */
   uint32_t ref_clamp = zunpack;

   for (unsigned u = 0; u < PIPE_MAX_SAMPLERS; u++)
      swz_out[u] = swz && !(zunpack >> u & 1) ? swz[u] : 0;
   for (unsigned u = 0; compare && u < SGX_SPEC_TEX_UNITS; u++) {
      cmp[u] = compare[u] & SGX_SPEC_COMPARE_FUNC_MASK;
      if (compare[u] & SGX_SPEC_COMPARE_FLOAT_FLAG)
         ref_clamp &= ~BITFIELD_BIT(u);
   }
   if (zd.shadow)
      lower_shadow_in_shader(nir, cmp, swz, ref_clamp, false);
   NIR_PASS(_, nir, nir_shader_tex_pass, lower_z24_unpack, nir_metadata_control_flow, &zd);
}

/* an integer texel's channel: sampled as n / max, n a whole number of these many steps */
#define INT_TEXEL_U8_MAX  255.0f
#define INT_TEXEL_U16_MAX 65535.0f
#define INT_TEXEL_U10_MAX 1023.0f
#define INT_TEXEL_U2_MAX  3.0f
#define INT_TEXEL_W_CHAN  3u
/* and the numbers of bits those are */
#define INT_TEXEL_U8_BITS  8u
#define INT_TEXEL_U16_BITS 16u
#define INT_TEXEL_U10_BITS 10u
#define INT_TEXEL_U2_BITS  2u
/* 2^23: a float's unit there is 1, so 2^23 + n has the integer n in its low bits */
#define INT_TEXEL_2P23 8388608.0f
/* n / max * max can come out a little below n: raised by this it is n whether the add to 2^23 rounds
 * to the nearest or down (65535 steps at most: a quarter of one) */
#define INT_TEXEL_ROOM (1.0f + 0x1p-18f)
/* A 2_10_10_10 texel's channels come as half floats, up to a quarter of a step off either way, and
 * the add rounds down: taken in quarter steps from the middle of n's four */
#define INT_TEXEL_HALF_SCALE_LOG2 2u
#define INT_TEXEL_HALF_SCALE      4.0f
#define INT_TEXEL_HALF_MIDDLE     2.0f
/* SGX_INT_TEXEL_FLOAT=1: each channel rounded and converted by the generic float to integer */
DEBUG_GET_ONCE_BOOL_OPTION(sgx_int_texel_float, "SGX_INT_TEXEL_FLOAT", false)

/* lower_int_texel's state: each unit's enum sgx544_int_texel (NULL: none known) and the view
 * swizzles (sgx544_tex_view_swizzle's words, 0 for none) */
struct int_texel_data {
   const uint8_t *kind;
   const uint16_t *swz;
};

/* The SGX544's integer textures (sgx544_tex_int_texel): the sample is made a float one, each channel
 * turned back into its integer, and the view's swizzle taken here, its 1 an integer one. A sample
 * whose unit has no integer texture (undefined in GL, or the program before its first draw) is
 * read as 8-bit, so that it compiles */
static bool
lower_int_texel(nir_builder *b, nir_tex_instr *tex, void *data)
{
   const struct int_texel_data *d = data;
   const unsigned u = tex->texture_index;
   const nir_alu_type base = nir_alu_type_get_base_type(tex->dest_type);

   if (nir_tex_instr_is_query(tex) || tex->is_shadow || tex->sampler_dim == GLSL_SAMPLER_DIM_BUF ||
       (base != nir_type_int && base != nir_type_uint) || tex->def.num_components != 4 ||
       tex->def.bit_size != 32)
      return false;
   const enum sgx544_int_texel kind =
      d->kind && u < SGX_SPEC_TEX_UNITS ? d->kind[u] : SGX544_INT_TEXEL_NONE;
   nir_def *v[4];

   tex->dest_type = nir_type_float32;
   b->cursor = nir_after_instr(&tex->instr);
   for (unsigned c = 0; c < ARRAY_SIZE(v); c++) {
      nir_def *t = nir_channel(b, &tex->def, c);
      const bool is_signed = kind == SGX544_INT_TEXEL_S8 || kind == SGX544_INT_TEXEL_S16;
      float max = INT_TEXEL_U8_MAX;
      unsigned bits = INT_TEXEL_U8_BITS;

      if (kind == SGX544_INT_TEXEL_W32) {
         v[c] = t;
         continue;
      }
      if (kind == SGX544_INT_TEXEL_U16 || kind == SGX544_INT_TEXEL_S16)
         max = INT_TEXEL_U16_MAX, bits = INT_TEXEL_U16_BITS;
      else if (kind == SGX544_INT_TEXEL_U10_2)
         max = c == INT_TEXEL_W_CHAN ? INT_TEXEL_U2_MAX : INT_TEXEL_U10_MAX,
         bits = c == INT_TEXEL_W_CHAN ? INT_TEXEL_U2_BITS : INT_TEXEL_U10_BITS;
      if (!debug_get_option_sgx_int_texel_float() && kind == SGX544_INT_TEXEL_U10_2) {
         t = nir_fadd_imm(b, nir_fmul_imm(b, t, max * INT_TEXEL_HALF_SCALE),
                          INT_TEXEL_2P23 + INT_TEXEL_HALF_MIDDLE);
         v[c] = nir_iand_imm(b, nir_ushr_imm(b, t, INT_TEXEL_HALF_SCALE_LOG2), BITFIELD_MASK(bits));
         continue;
      }
      if (!debug_get_option_sgx_int_texel_float()) {
         /* one fma, and the integer's bits taken out of it: an and, or for a signed one the two
          * shifts that spread its sign; the rounding, compare and conversion below are over
          * twenty words a channel */
         t = nir_fadd_imm(b, nir_fmul_imm(b, t, max * INT_TEXEL_ROOM), INT_TEXEL_2P23);
         v[c] = is_signed ? nir_ishr_imm(b, nir_ishl_imm(b, t, 32 - bits), 32 - bits)
                          : nir_iand_imm(b, t, BITFIELD_MASK(bits));
         continue;
      }
      t = nir_ffloor(b, nir_fadd_imm(b, nir_fmul_imm(b, t, max), 0.5f));
      if (is_signed)
         /* the top half of the range is the negative numbers */
         t = nir_bcsel(b, nir_fge_imm(b, t, (max + 1.0f) / 2.0f), nir_fadd_imm(b, t, -(max + 1.0f)), t);
      v[c] = nir_f2i32(b, t);
   }
   nir_def *r[4];
   const uint16_t s = d->swz && u < PIPE_MAX_SAMPLERS ? d->swz[u] : 0;

   for (unsigned c = 0; c < ARRAY_SIZE(r); c++) {
      const unsigned sw = s ? s >> (Z24_SWZ_CHAN_BITS * c) & Z24_SWZ_CHAN_MASK : c;

      r[c] = sw <= PIPE_SWIZZLE_W ? v[sw] : nir_imm_int(b, sw == PIPE_SWIZZLE_1);
   }
   nir_def *whole = nir_vec(b, r, ARRAY_SIZE(r));

   nir_def_rewrite_uses_after(&tex->def, whole);
   return true;
}

/* every integer sample of a USSE2 program, before nir_lower_tex: the units of kind have their
 * swizzles taken here, and swz_out (the swizzles left to nir_lower_tex) has them cleared */
void
lower_int_samples(nir_shader *nir, const uint8_t kind[SGX_SPEC_TEX_UNITS], const uint16_t *swz,
                  uint16_t swz_out[PIPE_MAX_SAMPLERS])
{
   struct int_texel_data d = {.kind = kind, .swz = swz};

   NIR_PASS(_, nir, nir_shader_tex_pass, lower_int_texel, nir_metadata_control_flow, &d);
   for (unsigned u = 0; u < PIPE_MAX_SAMPLERS; u++)
      swz_out[u] = swz && !(u < SGX_SPEC_TEX_UNITS && kind && kind[u]) ? swz[u] : 0;
}

/*
 * Transform feedback on a USSE2 core (SGX_ES3). A capture is a pass of its own (sgx_draw544.c
 * capture_draws) with this program made of the vertex shader: each vertex stores its captured outputs
 * at addresses the draw gives it, an input with the vertex's place in each buffer, so neither the
 * order the vertices run in nor one that runs twice matters. It has no other outputs: every vertex
 * is the same point, outside the view.
 */
#define CAPTURE544_INPUT   "sgx_capture"
#define CAPTURE544_OUTSIDE 4.0f /* clip x, y and z, with w 1 */

/* component comp of slot slot of the output var, a vector's, with the first component in *first */
static nir_deref_instr *
capture544_deref(nir_builder *b, nir_variable *var, unsigned slot, unsigned comp, unsigned *first)
{
   nir_deref_instr *d = nir_build_deref_var(b, var);

   if (var->data.compact) {
      *first = 0;
      return nir_build_deref_array_imm(b, d, slot * SGX_CLIP_SET_PLANES + comp - var->data.location_frac);
   }
   while (!glsl_type_is_vector_or_scalar(d->type)) {
      if (glsl_type_is_struct_or_ifc(d->type)) {
         unsigned f = 0, n;

         while (slot >= (n = glsl_count_attribute_slots(glsl_get_struct_field(d->type, f), false))) {
            slot -= n;
            f++;
         }
         d = nir_build_deref_struct(b, d, f);
      } else {
         const unsigned n = glsl_count_attribute_slots(glsl_get_array_element(d->type), false);

         d = nir_build_deref_array_imm(b, d, slot / n);
         slot %= n;
      }
   }
   *first = comp - var->data.location_frac;
   return d;
}

/* the output that holds component comp of slot loc (NULL: none), and which of its slots that is */
static nir_variable *
capture544_output(nir_shader *nir, unsigned loc, unsigned comp, unsigned *slot)
{
   nir_foreach_shader_out_variable (var, nir) {
      const unsigned n = var->data.compact
                            ? DIV_ROUND_UP(var->data.location_frac + glsl_get_length(var->type),
                                           SGX_CLIP_SET_PLANES)
                            : glsl_count_attribute_slots(var->type, false);
      const glsl_type *t = glsl_without_array_or_matrix(var->type);

      if (loc < (unsigned)var->data.location || loc >= var->data.location + n ||
          comp < var->data.location_frac)
         continue;
      if (!var->data.compact && glsl_type_is_vector_or_scalar(t) &&
          comp >= var->data.location_frac + glsl_get_vector_elements(t))
         continue;
      *slot = loc - var->data.location;
      return var;
   }
   return NULL;
}

static void
capture544_const_output(nir_builder *b, const struct glsl_type *type, const char *name, unsigned loc,
                        nir_def *value)
{
   nir_variable *var = nir_variable_create(b->shader, nir_var_shader_out, type, name);

   var->data.location = loc;
   nir_store_var(b, var, value, nir_component_mask(value->num_components));
}

/* the most attributes, the addresses' one too, a capture program takes where its outputs can be split:
 * 48 of the 64 registers of a vertex task's window (SGX544_VDM_DRAW_WINDOW_REGS_MAX), 16 left for the
 * temporaries */
#define CAPTURE544_ATTRS_MAX 12u

/* nir, a vertex shader with transform feedback as st gave it, becomes the capture's for count of the
 * captured outputs from first on, with the attributes those need, whose slots are put in attr; the
 * attribute slot of the addresses + 1, or 0 for a capture it can't make */
static unsigned
lower_capture544(nir_shader *nir, unsigned first_output, unsigned n_outputs, uint8_t attr[PIPE_MAX_ATTRIBS])
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   const nir_xfb_info *x = nir->xfb_info;
   nir_builder b = nir_builder_at(nir_after_impl(impl));
   nir_variable *at = add_vertex_input(nir, glsl_vector_type(GLSL_TYPE_INT, NIR_MAX_XFB_BUFFERS),
                                       CAPTURE544_INPUT);
   nir_def *addr = nir_load_var(&b, at);

   for (unsigned i = first_output; i < first_output + n_outputs; i++) {
      const nir_xfb_output_info *o = &x->outputs[i];
      unsigned offset = o->offset;

      for (unsigned mask = o->component_mask; mask;) {
         int start, count;
         unsigned slot, first;

         u_bit_scan_consecutive_range(&mask, &start, &count);
         nir_variable *var = capture544_output(nir, o->location, start, &slot);

         if (!var)
            return 0;
         if (var->data.compact)
            count = 1;
         nir_deref_instr *d = capture544_deref(&b, var, slot, start, &first);

         if (glsl_get_bit_size(d->type) != 32 ||
             first + count > glsl_get_vector_elements(d->type))
            return 0;
         nir_def *value = nir_channels(&b, nir_load_deref(&b, d),
                                       nir_component_mask(count) << first);

         nir_store_global(&b, value, nir_iadd_imm(&b, nir_channel(&b, addr, o->buffer), offset),
                          .align_mul = sizeof(uint32_t));
         offset += count * sizeof(uint32_t);
         /* (a compact array's elements one by one) */
         if (var->data.compact)
            mask |= o->component_mask & ~BITFIELD_MASK(start + count);
      }
   }
   /* the outputs become plain variables, and the point is the program's own */
   nir_foreach_shader_out_variable_safe (var, nir) {
      var->data.mode = nir_var_shader_temp;
      var->data.compact = false;
   }
   nir_fixup_deref_modes(nir);
   capture544_const_output(&b, glsl_vec4_type(), "sgx_capture_pos", VARYING_SLOT_POS,
                           nir_imm_vec4(&b, CAPTURE544_OUTSIDE, CAPTURE544_OUTSIDE,
                                        CAPTURE544_OUTSIDE, 1.0f));
   capture544_const_output(&b, glsl_float_type(), "sgx_capture_size", VARYING_SLOT_PSIZ,
                           nir_imm_float(&b, 1.0f));
   nir_progress(true, impl, nir_metadata_control_flow);
   nir->xfb_info = NULL;
   NIR_PASS(_, nir, nir_lower_global_vars_to_local);
   NIR_PASS(_, nir, nir_split_var_copies);
   NIR_PASS(_, nir, nir_lower_var_copies);
   NIR_PASS(_, nir, nir_lower_vars_to_ssa);
   NIR_PASS(_, nir, nir_opt_dce);
   NIR_PASS(_, nir, nir_remove_dead_variables,
            nir_var_shader_temp | nir_var_function_temp | nir_var_shader_in, NULL);
   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));

   /* the attributes left, in slots without gaps: the addresses, the last added, last */
   unsigned n = 0, slot = 0;

   for (unsigned s = 0; s < PIPE_MAX_ATTRIBS; s++) {
      nir_foreach_shader_in_variable (var, nir) {
         if (var == at || var->data.driver_location != s)
            continue;
         const unsigned slots = glsl_count_attribute_slots(var->type, true);

         if (n + slots >= PIPE_MAX_ATTRIBS)
            return 0;
         for (unsigned k = 0; k < slots; k++)
            attr[n + k] = s + k;
         slot = n;
         n += slots;
         var->data.driver_location = slot + PIPE_MAX_ATTRIBS; /* (not met again below) */
      }
   }
   nir_foreach_shader_in_variable (var, nir)
      if (var != at)
         var->data.driver_location -= PIPE_MAX_ATTRIBS;
   at->data.driver_location = n;
   return n + 1;
}

static struct sgx_pipe_shader *
capture544_make(struct sgx_context *ctx, const nir_shader *from, unsigned first, unsigned count)
{
   struct pipe_shader_state cso = {.type = PIPE_SHADER_IR_NIR, .ir.nir = nir_shader_clone(NULL, from)};
   uint8_t attr[PIPE_MAX_ATTRIBS] = {0};
   const unsigned slot = lower_capture544(cso.ir.nir, first, count, attr);

   if (!slot || (slot > CAPTURE544_ATTRS_MAX && count > 1)) {
      ralloc_free(cso.ir.nir);
      if (!slot)
         return NULL;
      /* too many attributes: half of the outputs each, in a pass of their own */
      struct sgx_pipe_shader *a = capture544_make(ctx, from, first, count / 2), *last = a;
      struct sgx_pipe_shader *b = a ? capture544_make(ctx, from, first + count / 2, count - count / 2) : NULL;

      if (!b) {
         if (a)
            sgx_delete_shader_state(&ctx->base, a);
         return NULL;
      }
      while (last->capture_next544)
         last = last->capture_next544;
      last->capture_next544 = b;
      return a;
   }
   struct sgx_pipe_shader *cvs = ctx->base.create_vs_state(&ctx->base, &cso);

   if (cvs) {
      cvs->capture_slot544 = slot;
      memcpy(cvs->capture_attr544, attr, sizeof(attr));
   }
   return cvs;
}

struct sgx_pipe_shader *
sgx_capture544(struct sgx_context *ctx, struct sgx_pipe_shader *so)
{
   if (so->capture544 || !so->capture_nir544)
      return so->capture544;
   so->capture544 = capture544_make(ctx, so->capture_nir544, 0, so->capture_nir544->xfb_info->output_count);
   /* (once: a capture it can't make is not tried again) */
   ralloc_free(so->capture_nir544);
   so->capture_nir544 = NULL;
   return so->capture544;
}

/* What a USSE2 program needs that the SGX544's draws don't do yet: no SA
 * load (constants read garbage), no samples, and of the varyings only F32
 * ones the PDS iterates in order */
const char *
usse2_unsupported(const struct sgx_shader *out, bool vertex)
{
   /* (a spilling program's only sa is its scratch base, which the draw's secondary loads) */
   if (out->n_consts || (out->sa_slots && !out->spill_sa) || out->mem_dwords || out->n_samples ||
       out->n_dep_states || out->uses_front_face)
      return "it reads constants through SA or memory (uniforms are immediates), or has a dependent texture read";
   if (out->code1 || out->n_code1)
      return "it runs in two phases";
   if (vertex) {
      /* (the point size, the last output, is the TA's for a point draw: usse2_specialize) */
      if (out->n_clip)
         return "it writes clip distances";
      for (unsigned k = SGXWS_544_ITERS_MAX; k < SGX_MAX_SETS; k++)
         if (out->set_comps[k])
            return "it writes more sets than the TA's state describes here";
      /* LOUD STUB: the set sizes word has no code run for one component */
      for (unsigned k = 0; k < SGXWS_544_ITERS_MAX && k < SGX_MAX_SETS; k++)
         if (out->set_comps[k] == 1)
            return "it writes a one-component set: no SGX544 TA set size for that yet";
      return NULL;
   }
   if (out->discards && !out->phase1)
      return "it discards without the two-phase kill";
   /* LOUD STUB: two sets at most (each a varying of up to 4 components, or
    * several the compiler packed into one set): the primary's data and MOVS
    * for a third DOUTI are not known (sgx544-a31.md round 34) */
   /* the plain samples the PDS performs (sgx544-a31.md round 45), and beside them one
    * four-component varying the same DOUTI iterates (round 47): the varying first in pa, then
    * each texel's registers */
   /* two samples beside one F32 varying (pds_two_samples): the first sample's DOUTI iterates
    * the varying, its texel and the second's F32 after it (sgx544_primary_sampled) */
   if (out->n_iters == SGXWS_544_TWO_SAMPLE_ITERS && !out->iters[0].sample &&
       out->iters[1].sample && out->iters[2].sample) {
      const struct sgx_iter_info *v = &out->iters[0];

      if (v->f16 || v->flat || v->pointcoord || v->proj || v->pa != 0 || v->regs != v->comps ||
          !v->comps || v->comps > 4)
         return "it iterates beside two samples other than one plain F32 set";
      for (unsigned k = 1; k < SGXWS_544_TWO_SAMPLE_ITERS; k++) {
         const struct sgx_iter_info *smp = &out->iters[k];

         if (smp->f16 || smp->flat || smp->pointcoord || smp->proj || smp->cube ||
             smp->regs != SGX_TEXEL_F32_REGS || smp->pa != v->regs + SGX_TEXEL_F32_REGS * (k - 1))
            return "its two samples beside the varying are not plain 2D reads returning F32";
      }
      return NULL;
   }
   if (out->n_iters >= 2 && out->iters[out->n_iters - 1].sample && !out->iters[0].sample &&
       (out->n_iters > 2 || out->dep_tex_read)) {
      /* a sample merged after plain F32 iterations (pds_sample_merge): each in pa order, the F32
       * texel after them (sgx544_primary_merged) */
      unsigned pa = 0;

      if (out->n_iters - 1 > SGXWS_544_MERGED_ITERS_MAX)
         return "it iterates more than four sets beside a sample";
      for (unsigned k = 0; k + 1 < out->n_iters; k++) {
         const struct sgx_iter_info *it = &out->iters[k];

         if (it->sample || it->f16 || it->flat || it->pointcoord || it->proj || it->pa != pa ||
             it->regs != it->comps)
            return "it iterates beside a sample other than plain F32 sets in pa order";
         pa += it->regs;
      }
      const struct sgx_iter_info *smp = &out->iters[out->n_iters - 1];

      if (smp->f16 || smp->flat || smp->pointcoord || smp->proj || smp->cube || smp->pa != pa ||
          smp->regs != SGX_TEXEL_F32_REGS)
         return "its sample beside the iterations is not a plain 2D read returning F32";
      return NULL;
   }
   if (out->n_iters && (out->iters[0].sample || out->iters[out->n_iters - 1].sample)) {
      unsigned first = out->iters[0].sample ? 0 : 1, pa = 0;

      if (first) {
         const struct sgx_iter_info *v = &out->iters[0];

         if (out->n_iters != 2 || v->flat || v->pointcoord || v->proj || v->comps != 4 ||
             v->pa != 0 || (v->regs != 4 && !(v->f16 && v->regs == 2)))
            return "it samples beside varyings other than one four-component highp varying: not run on the SGX544";
         pa = v->regs;
      }
      if (out->n_iters - first > SGXWS_544_SAMPLES_MAX)
         return "it samples more textures than the SGX544 pixel task's two so far";
      for (unsigned k = first; k < out->n_iters; k++) {
         const struct sgx_iter_info *it = &out->iters[k];

         if (!it->sample || it->f16 || it->flat || it->pointcoord || it->proj ||
             (it->regs != 1 && it->regs != SGX_TEXEL_F16_REGS && it->regs != SGX_TEXEL_F32_REGS) ||
             it->pa != pa + it->regs * (k - first))
            return "it mixes a texture sample with other iterations, or projects: not run on the SGX544";
      }
      return NULL;
   }
   STATIC_ASSERT(SGX2_PIXEL_SETS_MAX == SGXWS_544_PIXEL_ITERS_MAX);
   if (out->n_iters > SGXWS_544_PIXEL_ITERS_MAX)
      return "it reads more than eight varying sets: the SGX544 pixel task iterates eight";
   for (unsigned k = 0, pa = 0; k < out->n_iters; k++) {
      const struct sgx_iter_info *it = &out->iters[k];

      /* LOUD STUB: F16 (mediump packed two a register) has no DOUTI form on this core yet, and no
       * sprite is known that writes gl_PointCoord into set 0 (the SGX545's object type 4
       * doesn't: sgx544-a31.md "Points and lines"). A flat set is iterated as a plain one
       * (no flat DOUTI form is known), its values made equal over each primitive by the draw
       * (sgx_draw544.c draw_flat) */
      if (it->sample || it->f16 || it->pointcoord || it->proj)
         return "it reads a varying as F16 or the point coordinate, or samples one: "
                "no SGX544 iteration form for that yet";
      if (it->pa != pa || it->regs != it->comps)
         return "its iterations are not in pa order";
      pa += it->regs;
   }
   return NULL;
}

/* Spilling is the stock `l` form (`l` words, a packed offset register, a base moved by
 * region); its scratch is sgx_core_spill_local_slots() slots of S bytes (the SGX544's 512,
 * 8 regions of 64). SGX_SPILL_MODE=a (debug): the `a`-mode form with SGX_SPILL_KEY's key
 * instead */
bool
spill_mode_a_key(void)
{
   const char *m = getenv("SGX_SPILL_MODE");

   return m && !strcmp(m, "a");
}

/* SGX_SPILL_KEY="g:shift,...": the special registers and shifts of a spill slot key, into
 * opts; returns how many keys there can be, each part taken as at most SPILL_KEY_PART_MAX (the
 * largest any g register has read on the SGX544, sgx2-spilling.md), 1 with no key */
#define SPILL_KEY_PART_MAX 31u
#define SPILL_KEY_SHIFT_MAX 26u /* (a larger one is past any buffer) */
uint32_t
spill_key_parse(struct sgx_compile_options *opts)
{
   const char *p = getenv("SGX_SPILL_KEY");
   uint32_t top = 0;

   if (opts)
      opts->n_spill_key = 0;
   for (unsigned n = 0; p && *p && n < SGX_SPILL_KEY_PARTS_MAX; n++) {
      char *e;
      unsigned g = (unsigned)strtoul(p, &e, 0);
      unsigned shift = *e == ':' ? (unsigned)strtoul(e + 1, &e, 0) : 0;

      shift = MIN2(shift, SPILL_KEY_SHIFT_MAX);
      top |= SPILL_KEY_PART_MAX << shift;
      if (opts) {
         opts->spill_key_g[n] = (uint8_t)g;
         opts->spill_key_shift[n] = (uint8_t)shift;
         opts->n_spill_key = n + 1;
      }
      if (*e != ',')
         break;
      p = e + 1;
   }
   return top + 1;
}

/* a compiled USSE2 program loaded for the SGX544's draws (sgx_draw544.c) */
/* SGX_DEBUG=specpatch: a probe compile's program (ctx->usse2_capture) */
struct sgx_usse2_capture {
   bool valid;
   /* a probe compile that makes the program too (spec_patch_build_for's probe A of moving values) */
   bool keep;
   uint64_t *code;
   unsigned n_code, n_out, phase1;
   uint64_t shape;
};

/* the FNV-1a hash's start and multiplier, 64-bit */
#define SPEC_SHAPE_FNV_START 0xcbf29ce484222325ull
#define SPEC_SHAPE_FNV_PRIME 0x100000001b3ull

static uint64_t
shape_bytes(uint64_t h, const void *p, size_t n)
{
   const uint8_t *b = p;

   for (size_t i = 0; i < n; i++)
      h = (h ^ b[i]) * SPEC_SHAPE_FNV_PRIME;
   return h;
}

static uint64_t
shape_u32(uint64_t h, uint32_t v)
{
   return shape_bytes(h, &v, sizeof(v));
}

/* a program compiled for textures at address 0 (compile_shader's), made the one for the addresses of
 * tex: in its limms and its sa words. False if an address a read takes has no place listed */
bool
tex_bases_fill(struct sgx_shader *out, const uint32_t (*tex)[SGX_DEP_TEX_WORDS])
{
   uint32_t placed = out->tex_base_units | out->tex_own_units;

   for (unsigned k = 0; k < out->n_tex_base; k++) {
      const uint32_t base = tex[out->tex_base[k].unit][SGX544_TEX_BASE_WORD];

      /* (an address 0 is page 0, the texture unit's fault: not a program's) */
      if (!base) {
         assert(!"a texture state of base 0");
         return false;
      }
      if (!sgx_spec_limm_rewrite(&out->code[out->tex_base[k].word], 0, base))
         return false;
   }
   for (unsigned q = 0; q < MIN2(out->n_dep_sa, SGX_DEP_SA_MAX) / SGX544_TEX_WORDS; q++) {
      const unsigned unit = out->dep_read_unit[q];

      out->dep_sa[q * SGX544_TEX_WORDS + SGX544_TEX_BASE_WORD] = tex[unit][SGX544_TEX_BASE_WORD];
      placed |= BITFIELD_BIT(unit);
   }
   return !(out->dep_tex_read & ~placed);
}

/* a new program's words, kept if it has texture addresses in them (sgx_pipe_shader.words544) */
static void
tex_bases_keep(struct sgx_pipe_shader *so, const struct sgx_shader *out)
{
   free(so->words544);
   so->words544 = NULL;
   so->words_stale = false;
   so->n_tex_base = out->n_tex_base;
   so->tex_base_units = 0;
   if (!out->n_tex_base || (sgx_drv_debug2 & SGX_DEBUG2_NO_BASE_PATCH))
      return;
   so->words544 = malloc(out->n_code * sizeof(*so->words544));
   if (!so->words544)
      return;
   memcpy(so->words544, out->code, out->n_code * sizeof(*so->words544));
   so->n_words544 = out->n_code;
   so->words_n_out = out->n_out_regs;
   so->tex_base_units = out->tex_base_units;
   memcpy(so->tex_base, out->tex_base, out->n_tex_base * sizeof(so->tex_base[0]));
}

/* everything usse2_finish keeps of a program but its words: two compiles of
 * one shader for different uniform values that differ here are not one
 * program with other immediates */
static uint64_t
spec_shape(const struct sgx_shader *out)
{
   uint64_t h = SPEC_SHAPE_FNV_START;

   h = shape_u32(h, out->n_code);
   h = shape_u32(h, out->n_temps);
   h = shape_u32(h, out->n_temps_used);
   h = shape_u32(h, out->n_out_regs);
   h = shape_u32(h, out->n_pa);
   h = shape_u32(h, out->n_iters);
   h = shape_bytes(h, out->iters, MIN2(out->n_iters, ARRAY_SIZE(out->iters)) * sizeof(out->iters[0]));
   h = shape_bytes(h, out->set_comps, sizeof(out->set_comps));
   h = shape_u32(h, out->dep_tex_read);
   /* the units whose wrap (clamp to edge, repeat, mirror) the texture state does (their wrap is
    * in the program's words otherwise) */
   h = shape_u32(h, out->dep_hw_clamp);
   h = shape_u32(h, out->dep_sa_base);
   h = shape_u32(h, out->n_dep_sa);
   /* (a dependent read's T2, its texture's base, is not the program's: a new one is written to
    * its sa word alone, sgx_usse2_specialize) */
   for (unsigned k = 0; k < MIN2(out->n_dep_sa, SGX_DEP_SA_MAX); k++)
      h = shape_u32(h, k % SGX544_TEX_WORDS == SGX544_TEX_BASE_WORD ? 0 : out->dep_sa[k]);
   h = shape_bytes(h, out->dep_read_unit, sizeof(out->dep_read_unit));
   /* where the addresses of the others are in the words (spec_patch_apply writes them there) */
   h = shape_u32(h, out->tex_base_units);
   h = shape_u32(h, out->tex_own_units);
   for (unsigned k = 0; k < out->n_tex_base; k++) {
      h = shape_u32(h, out->tex_base[k].word);
      h = shape_u32(h, out->tex_base[k].unit);
   }
   /* the program's own sa values: its literals, and its hoisted expressions (their values are
    * the draw's, not the program's: sgx_usse2_hoist_values) */
   h = shape_u32(h, out->n_sec_sa);
   for (unsigned k = 0; k < MIN2(out->n_sec_sa, SGX_SEC_SA_WIDE_MAX); k++) {
      h = shape_u32(h, out->sec_sa_reg[k]);
      h = shape_u32(h, (uint32_t)out->sec_sa_node[k]);
      h = shape_u32(h, out->sec_sa_node[k] < 0 ? out->sec_sa[k] : 0);
   }
   h = shape_u32(h, out->n_hoist);
   for (unsigned k = 0; k < MIN2(out->n_hoist, SGX_HOIST_NODES_MAX); k++) {
      const struct sgx_hoist_node *n = &out->hoist[k];

      h = shape_u32(h, n->op);
      h = shape_u32(h, n->n_src);
      for (unsigned i = 0; i < MIN2(n->n_src, SGX_HOIST_SRCS_MAX); i++) {
         h = shape_u32(h, n->src[i].kind);
         h = shape_u32(h, n->src[i].index);
         h = shape_u32(h, n->src[i].bits);
      }
   }
   h = shape_u32(h, out->spill_sa);
   h = shape_u32(h, out->spill_dwords);
   h = shape_u32(h, out->spill_slot_bytes);
   h = shape_u32(h, out->uniform_dwords_read);
   h = shape_u32(h, out->uniform_folded);
   /* a discard's phase split and the kill's sa words */
   h = shape_u32(h, out->phase1);
   h = shape_u32(h, out->kill_sa);
   return h;
}

/* a pixel task's window: its temporaries, then at least the pa pair at its top, in fours
 * (sgx544_pctl_iterated) */
#define SGX_WINDOW_PA_PAIR_REGS 2u
#define SGX_WINDOW_ALIGN_REGS   4u

/* SGX_FS_WORDS=PREFIX (an instruction probe): a pixel program with a uniform named fsw_N runs the
 * words in the file PREFIX.N in place of its own, an instruction a line as sgx2-asm prints them (the
 * low word, then the high one, in hex). The number of instructions, 0 for a program that is not one */
static unsigned
fs_words_probe(const nir_shader *nir, uint64_t words[FS_WORDS_MAX])
{
   const char *prefix = getenv(SGX_FS_WORDS_ENV), *name = NULL;
   char path[FS_WORDS_PATH_MAX];
   unsigned n = 0, low, high;
   FILE *f;

   if (!prefix || !nir)
      return 0;
   nir_foreach_variable_with_modes (var, nir, nir_var_uniform)
      if (var->name && !strncmp(var->name, FS_WORDS_NAME, strlen(FS_WORDS_NAME)))
         name = var->name + strlen(FS_WORDS_NAME);
   if (!name)
      return 0;
   snprintf(path, sizeof(path), "%s.%s", prefix, name);
   f = fopen(path, "r");
   if (!f) {
      fprintf(stderr, SGX_FS_WORDS_ENV ": no file %s\n", path);
      return 0;
   }
   while (n < FS_WORDS_MAX && fscanf(f, "%x %x", &low, &high) == 2)
      words[n++] = (uint64_t)high << FS_WORDS_HIGH_SHIFT | low;
   fclose(f);
   fprintf(stderr, SGX_FS_WORDS_ENV ": %s: %u instructions\n", path, n);
   return n;
}


bool
usse2_finish(struct sgx_context *ctx, struct sgx_pipe_shader *so,
             const struct sgx_shader *out, bool vertex)
{
   uint64_t probe[FS_WORDS_MAX];
   const unsigned n_probe = vertex ? 0 : fs_words_probe(so->nir, probe);
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   const char *why = usse2_unsupported(out, vertex);
   uint32_t old_code = so->prog.code;

   if (why) {
      if (!so->umem_may_help)
         fprintf(stderr, "sgx: %s shader: not drawn on this core yet: %s\n",
                 vertex ? "vertex" : "fragment", why);
      return false;
   }
   if (ctx->usse2_capture) {
      /* a probe compile (SGX_DEBUG=specpatch): its words, nothing uploaded or kept */
      struct sgx_usse2_capture *cap = ctx->usse2_capture;

      free(cap->code);
      cap->code = malloc(MAX2(out->n_code, 1) * sizeof(*cap->code));
      cap->valid = cap->code != NULL;
      if (cap->valid)
         memcpy(cap->code, out->code, out->n_code * sizeof(*cap->code));
      cap->n_code = out->n_code;
      cap->n_out = out->n_out_regs;
      cap->phase1 = vertex ? 0 : out->phase1;
      cap->shape = spec_shape(out);
      if (!cap->keep)
         return true;
   }
   /* a discard: the compiler's two-phase program, the kill in it; the draw is punch-through
    * and loads the kill's two sa words (sgx_draw544.c, sgx_frame544_rec.c) */
   so->discards544 = !vertex && out->discards;
   /* a depth output: the same two phases, depthf in the kill's place, the draw in pass type 5 */
   so->writes_depth544 = !vertex && out->writes_depth;
   so->keeps_tile544 = !vertex && ctx->usse2_spec.discard_keeps_tile;
   so->fetches_tile544 = !vertex && so->nir && so->nir->info.fs.uses_fbfetch_output;
   so->phase1_544 = so->discards544 ? out->phase1 : 0;
   so->flat544 = false;
   for (unsigned k = 0; !vertex && k < out->n_iters; k++)
      so->flat544 |= out->iters[k].flat;
   so->spec.uniform_dwords = out->uniform_dwords_read;
   so->spec.uniform_folded = out->uniform_folded;
   so->spec.shape = spec_shape(out);
   so->spec.tex_read = out->dep_tex_read;
   so->spec.tex_own = out->tex_own_units;
   memset(&so->prog, 0, sizeof(so->prog));
   simple_mtx_lock(&screen->lock);
   sgxws_code_free(ctx->hw, old_code);
   so->prog.code = sgxws_upload_usse2(ctx->hw, vertex, n_probe ? probe : out->code,
                                      n_probe ? n_probe : out->n_code, out->n_out_regs,
                                      so->phase1_544,
                                      &so->prog.code_fprint);
   simple_mtx_unlock(&screen->lock);
   so->prog.kill544 = so->discards544;
   so->prog.kill_sa544 = so->discards544 ? out->kill_sa : 0;
   so->prog.depth544 = so->writes_depth544;
   so->prog.vertex = vertex;
   so->prog.temps = !n_probe                   ? out->n_temps
                    : getenv(FS_WORDS_TEMPS_ENV) ? MAX2(out->n_temps, (unsigned)atoi(getenv(FS_WORDS_TEMPS_ENV)))
                                                 : MAX2(out->n_temps, FS_WORDS_TEMPS);
   /* SGX_FS_TEMPS_EXTRA=N (a probe): a pixel program declares N temporaries more than it uses,
    * to tell a window that is too small from other causes of a task clobbering another's */
   if (!vertex && getenv("SGX_FS_TEMPS_EXTRA"))
      so->prog.temps += (unsigned)atoi(getenv("SGX_FS_TEMPS_EXTRA"));
   if (!vertex) {
      /* the window the draw asks for: the temporaries, then the attributes (at least two, the
       * pa pair at the window's top), in fours (sgx544_pctl_iterated) */
      unsigned pa = MAX2(out->n_pa, SGX_WINDOW_PA_PAIR_REGS);

      SGX_DBG(DRAW, "pixel program (%s): highest temporary named r%d, %u declared (allocator %u), %u pa, window %u registers%s\n",
              ctx->usse2_spec.specialized ? "specialized for the draw" : "trial, no texture words", (int)out->n_temps_used - 1, so->prog.temps, out->n_temps, out->n_pa, ALIGN_POT(so->prog.temps + pa, SGX_WINDOW_ALIGN_REGS),
              out->dep_tex_read ? ", with dependent reads" : "");
   }
   if (vertex) {
      /* attribute k a vec4 in pa4k-pa4k+3; outputs o0-o3 the position,
       * then the sets in order (the winsys reads at least o0-o7) */
      so->prog.in_dwords = so->prog.attr_dwords = 4 * MAX2(so->n_attribs, 1);
      so->prog.out_dwords = out->n_out_regs;
      /* the point size, the last output (a point draw's program: usse2_specialize's points) */
      so->prog.point_size = out->point_size;
      for (unsigned k = 0; k < SGX_MAX_SETS && k < SGXWS_544_ITERS_MAX; k++)
         so->prog.set_comps544[k] = out->set_comps[k];
   } else {
      if (out->n_iters && (out->iters[0].sample || out->iters[out->n_iters - 1].sample)) {
         /* the samples the PDS performs, and the varyings it iterates before them, if any (one,
          * or several with a merged sample, sgx544_primary_merged) */
         unsigned first = 0;

         while (first < out->n_iters && !out->iters[first].sample)
            first++;
         so->prog.n_iter544 = first;
         for (unsigned k = 0; k < first; k++)
            so->prog.iter544[k] = (struct sgxws_iter544){
               out->iters[k].set, out->iters[k].comps, out->iters[k].f16};
         /* a merged sample's dependent reads: their pairs and texels past it, their state words
          * in sa from the draw's secondary (as below) */
         if (out->dep_tex_read) {
            so->prog.pa544 = out->n_pa;
            so->prog.n_sa544 = MIN2(out->n_dep_sa, SGXWS_544_SA_MAX);
            so->prog.sa544_base = out->dep_sa_base;
            memcpy(so->prog.sa544, out->dep_sa, MIN2(sizeof(so->prog.sa544), sizeof(out->dep_sa)));
            memcpy(so->prog.sa544_unit, out->dep_read_unit, sizeof(so->prog.sa544_unit));
         }
         so->prog.n_sample544 = out->n_iters - first;
         for (unsigned k = first; k < out->n_iters; k++)
            so->prog.sample544[k - first] = (struct sgxws_sample544){
               .set = out->iters[k].set, .unit = out->iters[k].sampler, .proj = out->iters[k].proj,
               .cube = out->iters[k].cube, .regs = out->iters[k].regs,
            };
      } else {
         /* the sets the PDS iterates, in pa order (usse2_unsupported) */
         so->prog.n_iter544 = out->n_iters;
         for (unsigned k = 0; k < out->n_iters; k++)
            so->prog.iter544[k] = (struct sgxws_iter544){out->iters[k].set, out->iters[k].comps};
         /* a dependent read's pairs and texels are pa registers past the iterations' */
         so->prog.pa544 = out->dep_tex_read ? out->n_pa : 0;
         /* a dependent read's state words, in the sa registers its draw's secondary fills */
         so->prog.n_sa544 = MIN2(out->n_dep_sa, SGXWS_544_SA_MAX);
         so->prog.sa544_base = out->dep_sa_base;
         memcpy(so->prog.sa544, out->dep_sa, MIN2(sizeof(so->prog.sa544), sizeof(out->dep_sa)));
         memcpy(so->prog.sa544_unit, out->dep_read_unit, sizeof(so->prog.sa544_unit));
         /* SGX_FS_PA_EXTRA=N (a probe): the window is sized for N more pa registers */
         if (so->prog.pa544 && getenv("SGX_FS_PA_EXTRA"))
            so->prog.pa544 += (unsigned)atoi(getenv("SGX_FS_PA_EXTRA"));
      }
   }
   if (!vertex) {
      /* the program's own sa values (its literals, hoisted uniform expressions), for the draw's
       * secondary; the hoisted ones are worked out again each draw (sgx_usse2_hoist_values) */
      STATIC_ASSERT(SGX_SEC_SA_WIDE_MAX == SGXWS_544_SA_MAX);
      so->prog.n_xsa544 = MIN2(out->n_sec_sa, SGXWS_544_SA_MAX);
      for (unsigned k = 0; k < so->prog.n_xsa544; k++) {
         so->prog.xsa544[k] = out->sec_sa[k];
         so->prog.xsa544_reg[k] = out->sec_sa_reg[k];
         so->xsa544_node[k] = out->sec_sa_node[k];
      }
      free(so->hoist544);
      so->hoist544 = NULL;
      so->n_hoist544 = 0;
      if (out->n_hoist) {
         so->hoist544 = malloc(out->n_hoist * sizeof(*so->hoist544));
         if (!so->hoist544)
            return false;
         memcpy(so->hoist544, out->hoist, out->n_hoist * sizeof(*so->hoist544));
         so->n_hoist544 = out->n_hoist;
      }
   }
   if (!vertex) { /* a spilling program's scratch base and size, for the draw's secondary */
      so->prog.spill_sa544 = out->spill_sa;
      so->prog.spill_dwords544 = out->spill_dwords;
      so->prog.spill_slot_bytes544 = out->spill_slot_bytes;
      so->prog.spill_keys544 = !out->spill_slot_bytes ? 0
                               : !spill_mode_a_key() ? sgx_core_spill_local_slots(screen->core)
                                                     : spill_key_parse(NULL);
      /* a slot key's base is a pa register past the rest: the window covers it */
      if (out->spill_slot_bytes)
         so->prog.pa544 = MAX2(so->prog.pa544, out->n_pa);
      if (out->spill_dwords)
         SGX_DBG(DRAW, "SGX544: the pixel program spills %u dwords an instance, its base in sa%u: %s\n",
                 out->spill_dwords, out->spill_sa, out->spill_form);
   }
   if (out->dep_tex_read && !vertex)
      for (unsigned k = 0; k < out->n_code; k++)
         SGX_DBG(DRAW, "dependent read program %03u: %08x %08x\n", k, (uint32_t)out->code[k],
                 (uint32_t)(out->code[k] >> 32));
   /* (a pixel program's pa and window too, as the draw asks for them: the stats of a real
    * application's programs without SGX_DEBUG=draw's line per draw) */
   /* (and with dependent reads, the pairs of its own values in dead pa from the first read on:
    * live across it, written after it, its coordinate; usse2-isa.md "A late pa write corrupts
    * other pixels") */
   char late_pa[SGX_LATE_PA_TEXT_BYTES];
   snprintf(late_pa, sizeof(late_pa), ", dependent reads, late pa %u/%u/%u", out->late_pa.across,
            out->late_pa.after, out->late_pa.coord);
   if (sgx_drv_debug & SGX_DEBUG_NIR)
      fprintf(stderr, "sgx: compiled %s shader for USSE2: %u instructions, %u temps, %u pa, "
                      "window %u%s%s%s\n",
              vertex ? "vertex" : "fragment", out->n_code, out->n_temps, out->n_pa,
              vertex ? 0 : ALIGN_POT(so->prog.temps + MAX2(out->n_pa, SGX_WINDOW_PA_PAIR_REGS),
                                     SGX_WINDOW_ALIGN_REGS),
              out->dep_tex_read ? late_pa : "",
              out->fallback == SGX_FALLBACK_NO_MERGE   ? ", made again without the merged sample"
              : out->fallback == SGX_FALLBACK_NO_IREGS ? ", made again without the merged sample and internal registers"
                                                       : "",
              out->remat == SGX_REMAT_USES ? ", cheap values computed again at each use" : "");
   if (so->prog.code)
      tex_bases_keep(so, out);
   so->kind = so->prog.code ? SGX_SHADER_COMPILED : SGX_SHADER_UNSUPPORTED;
   return so->kind == SGX_SHADER_COMPILED;
}

#define UNIFORM_SLOT_WORDS 4 /* a uniform variable's location counts vec4 slots in st's NIR */

/* whether a USSE2 shader's integers run as floats, and which words of its constants are
 * integers then */
void
usse2_settle_ints(const struct pipe_screen *pscreen, struct sgx_pipe_shader *so, bool floats)
{
   nir_shader *nir = so->nir;

   so->float_ints544 = floats && pscreen->shader_caps[nir->info.stage].integers &&
                       float_ints(nir, so, true);
   so->n_int_words544 = 0;
   if (!so->float_ints544)
      return;
   if (!so->int_words544)
      so->int_words544 = rzalloc_array(nir, uint8_t, SGX_MAX_CONST_K);
   nir_foreach_variable_with_modes (var, nir, nir_var_uniform)
      sgx_mark_int_words(var->type, var->data.driver_location * UNIFORM_SLOT_WORDS,
                         so->int_words544, SGX_MAX_CONST_K);
   for (unsigned k = 0; k < SGX_MAX_CONST_K; k++)
      if (so->int_words544[k])
         so->n_int_words544 = k + 1;
}

/* ---- USSE2: uniform blocks ----
 *
 * A block's words are read as more of the program's uniforms: each vec4 slot of a block that the
 * program can read gets a slot after st's own constants (usse2_push_blocks, when the shader is
 * made), and the draw copies the bound buffers' words there (usse2_constants). An index known only
 * at run time takes the whole range it can reach, slot after slot, and is read as any indexed
 * uniform is (sgx_nir.c uniform_ladder_instr). A read whose range is unknown, or of more slots than
 * there is room for, stays a load_ubo, which the backend refuses: it needs a load from memory, and
 * that has run from a pixel task only (usse2-isa.md, "Loads and stores from a pixel task"). */
#define UBO_SLOT_BYTES      16u /* a vec4 slot */
#define UBO_SLOT_SHIFT      4
#define UBO_WORD_SHIFT      2
#define UBO_SLOTS           (SGX_UBO_BYTES / UBO_SLOT_BYTES)
#define UBO_RANGE_UNKNOWN   (~0u) /* nir_intrinsic_range's */
/* the numbers from SGX_K_COVERAGE are the driver's own constants' */
#define UBO_UNIFORM_SLOTS_MAX (SGX_K_COVERAGE / UNIFORM_SLOT_WORDS)

struct ubo_push {
   BITSET_DECLARE(used[SGX_MAX_UBOS], UBO_SLOTS);
   unsigned first[SGX_MAX_UBOS]; /* the uniform slot of a block's first pushed one */
   unsigned uniform_slots;       /* st's own */
};

/* the slots of its block a load can read: [*s0, *s1); false when that is not known */
static bool
ubo_push_range(nir_intrinsic_instr *in, unsigned *s0, unsigned *s1)
{
   unsigned from, bytes;

   if (in->intrinsic != nir_intrinsic_load_ubo || in->def.bit_size != 32 ||
       !nir_src_is_const(in->src[0]) || nir_src_as_uint(in->src[0]) >= SGX_MAX_UBOS)
      return false;
   if (nir_src_is_const(in->src[1])) {
      from = nir_src_as_uint(in->src[1]);
      bytes = in->def.num_components * sizeof(uint32_t);
   } else {
      from = nir_intrinsic_range_base(in);
      bytes = nir_intrinsic_range(in);
      if (bytes == UBO_RANGE_UNKNOWN)
         return false;
   }
   if (!bytes || from >= SGX_UBO_BYTES || bytes > SGX_UBO_BYTES - from)
      return false;
   *s0 = from / UBO_SLOT_BYTES;
   *s1 = DIV_ROUND_UP(from + bytes, UBO_SLOT_BYTES);
   return true;
}

static bool
ubo_push_scan(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct ubo_push *p = data;
   unsigned s0, s1;

   if (in->intrinsic == nir_intrinsic_load_uniform) {
      const unsigned n = nir_src_is_const(in->src[0])
                            ? nir_src_as_uint(in->src[0]) + 1
                            : nir_intrinsic_range(in);

      p->uniform_slots = MAX2(p->uniform_slots, nir_intrinsic_base(in) + n);
   } else if (ubo_push_range(in, &s0, &s1)) {
      BITSET_SET_COUNT(p->used[nir_src_as_uint(in->src[0])], s0, s1 - s0);
   }
   return false;
}

/* the uniform slot of a block's slot */
static unsigned
ubo_push_slot(const struct ubo_push *p, unsigned block, unsigned slot)
{
   return p->first[block] +
          (slot ? BITSET_PREFIX_SUM(p->used[block], slot) : 0);
}

static bool
ubo_push_instr(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   const struct ubo_push *p = data;
   const unsigned nc = in->def.num_components;
   unsigned s0, s1;
   nir_def *res;

   if (!ubo_push_range(in, &s0, &s1))
      return false;
   const unsigned base = ubo_push_slot(p, nir_src_as_uint(in->src[0]), s0), n = s1 - s0;

   b->cursor = nir_before_instr(&in->instr);
   if (nir_src_is_const(in->src[1])) {
      const unsigned word =
         (nir_src_as_uint(in->src[1]) % UBO_SLOT_BYTES) / sizeof(uint32_t);
      nir_def *slot[1 + NIR_MAX_VEC_COMPONENTS / UNIFORM_SLOT_WORDS];
      nir_def *c[NIR_MAX_VEC_COMPONENTS];

      for (unsigned j = 0; j < n; j++)
         slot[j] = nir_load_uniform(b, UNIFORM_SLOT_WORDS, 32, nir_imm_int(b, 0),
                                    .base = base + j, .range = 1, .dest_type = nir_type_uint32);
      for (unsigned i = 0; i < nc; i++)
         c[i] = nir_channel(b, slot[(word + i) / UNIFORM_SLOT_WORDS],
                            (word + i) % UNIFORM_SLOT_WORDS);
      res = nir_vec(b, c, nc);
   } else {
      nir_def *off = in->src[1].ssa;
      nir_def *at = nir_iadd_imm(b, nir_ushr_imm(b, off, UBO_SLOT_SHIFT), -(int)s0);
      nir_def *slot = nir_load_uniform(b, UNIFORM_SLOT_WORDS, 32, at, .base = base, .range = n,
                                       .dest_type = nir_type_uint32);

      /* (std140 keeps a vector inside its slot; which word it starts at is known when every
       * stride of the index is whole slots) */
      if (nir_intrinsic_align_mul(in) >= UBO_SLOT_BYTES) {
         const unsigned word =
            (nir_intrinsic_align_offset(in) % UBO_SLOT_BYTES) / sizeof(uint32_t);

         if (word + nc > UNIFORM_SLOT_WORDS)
            return false;
         res = nir_channels(b, slot, BITFIELD_RANGE(word, nc));
      } else if (nc == 1) {
         res = nir_vector_extract(
            b, slot, nir_iand_imm(b, nir_ushr_imm(b, off, UBO_WORD_SHIFT), UNIFORM_SLOT_WORDS - 1));
      } else {
         return false;
      }
   }
   nir_def_replace(&in->def, res);
   return true;
}

/* A USSE2 shader's blocks as uniforms; so->ubo_slots544 names the block and slot of each uniform
 * slot from so->ubo_first544 on */
void
usse2_push_blocks(struct sgx_pipe_shader *so)
{
   nir_shader *nir = so->nir;
   unsigned n = 0;

   if (!nir->info.num_ubos)
      return;
   struct ubo_push *p = rzalloc(NULL, struct ubo_push);
   if (!p)
      return;
   nir_shader_intrinsics_pass(nir, ubo_push_scan, nir_metadata_all, p);
   for (unsigned i = 0; i < SGX_MAX_UBOS; i++) {
      p->first[i] = p->uniform_slots + n;
      n += BITSET_COUNT(p->used[i]);
   }
   if (n && p->uniform_slots + n <= UBO_UNIFORM_SLOTS_MAX) {
      so->ubo_slots544 = ralloc_array(nir, struct sgx_ubo_slot, n);
      if (so->ubo_slots544) {
         unsigned k = 0, slot;

         for (unsigned i = 0; i < SGX_MAX_UBOS; i++)
            BITSET_FOREACH_SET (slot, p->used[i], UBO_SLOTS)
               so->ubo_slots544[k++] = (struct sgx_ubo_slot){.block = i, .slot = slot};
         so->n_ubo_slots544 = n;
         so->ubo_first544 = p->uniform_slots;
         NIR_PASS(_, nir, nir_shader_intrinsics_pass, ubo_push_instr, nir_metadata_control_flow,
                  p);
      }
   } else if (n) {
      SGX_DBG(NIR, "SGX544: %u vec4 of uniform blocks on top of %u uniforms: no room\n", n,
              p->uniform_slots);
   }
   ralloc_free(p);
}

/* ---- USSE2: buffer textures ----
 *
 * A buffer texture's texelFetch is a load from the buffer's device copy (sgx_program.c lower_tbo, the
 * compiler's ld from memory, which a vertex and a pixel program both have: sgx2_compile.c
 * s2_emit_load_global), at an address the draw knows and the program can't: each unit the shader
 * reads one from gets a uniform slot of its own after st's constants and its blocks' slots, the
 * address in its x and the texel count in its y (usse2_tbo_words), which the draw fills
 * (usse2_constants, tbo_slot_words). */
#define TBO_SLOT_ADDRESS 0u
#define TBO_SLOT_TEXELS  1u
/* the zero buffer's size: a texel of the widest format, RGBA32 */
#define TBO_ZERO_BYTES   16u

static bool
tbo_scan(nir_builder *b, nir_instr *instr, void *data)
{
   uint32_t *units = data;

   if (instr->type != nir_instr_type_tex)
      return false;
   const nir_tex_instr *tex = nir_instr_as_tex(instr);

   if (tex->sampler_dim == GLSL_SAMPLER_DIM_BUF && tex->texture_index < SGX_SPEC_TEX_UNITS)
      *units |= BITFIELD_BIT(tex->texture_index);
   return false;
}

/* st's own uniform slots, past the ones it reads (its load_uniforms' bases are slots here) */
static bool
uniform_slots_scan(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   unsigned *slots = data;

   if (in->intrinsic == nir_intrinsic_load_uniform)
      *slots = MAX2(*slots, nir_intrinsic_base(in) + (nir_src_is_const(in->src[0])
                                                         ? nir_src_as_uint(in->src[0]) + 1
                                                         : nir_intrinsic_range(in)));
   return false;
}

/* A USSE2 shader's buffer texture units and their slots (so->tbo_units544 from so->tbo_first544 on),
 * after its blocks' (usse2_push_blocks); none when there is no room for them, and then a texelFetch
 * of one reads 0 */
void
usse2_push_tbos(struct sgx_pipe_shader *so)
{
   nir_shader *nir = so->nir;
   uint32_t units = 0;
   unsigned first = 0;

   so->tbo_units544 = 0;
   if (!sgx_tbo())
      return;
   nir_shader_instructions_pass(nir, tbo_scan, nir_metadata_all, &units);
   if (!units)
      return;
   if (so->n_ubo_slots544)
      first = so->ubo_first544 + so->n_ubo_slots544;
   else
      nir_shader_intrinsics_pass(nir, uniform_slots_scan, nir_metadata_all, &first);
   if (first + util_bitcount(units) > UBO_UNIFORM_SLOTS_MAX) {
      SGX_DBG(NIR, "SGX544: %u buffer textures on top of %u uniforms: no room\n",
              util_bitcount(units), first);
      return;
   }
   so->tbo_units544 = units;
   so->tbo_first544 = first;
}

/* the slot of unit's buffer texture as a uvec4 (address, texels, 0, 0), for a compile's lowering, which
 * runs after sgx_program.c rescale_uniform has made the uniforms' numbers components: NULL when it has
 * none */
nir_def *
usse2_tbo_words(nir_builder *b, const struct sgx_pipe_shader *so, unsigned unit)
{
   if (unit >= SGX_SPEC_TEX_UNITS || !(so->tbo_units544 >> unit & 1))
      return NULL;
   const unsigned slot = so->tbo_first544 + util_bitcount(so->tbo_units544 & BITFIELD_MASK(unit));

   return nir_load_uniform(b, UNIFORM_SLOT_WORDS, 32, nir_imm_int(b, 0), .base = slot * UNIFORM_SLOT_WORDS,
                           .range = UNIFORM_SLOT_WORDS, .dest_type = nir_type_uint32);
}

/* a buffer texture's texels in the view (bounded by the buffer and SGX544_TBO_MAX_TEXELS) */
static unsigned
tbo_view_texels(const struct pipe_sampler_view *v)
{
   const unsigned bpp = util_format_get_blocksize(v->format), end = v->texture->width0;
   const unsigned off = MIN2(v->u.buf.offset, end);

   if (!bpp || !sgx_tbo_format(v->format))
      return 0;
   return MIN2(MIN2(v->u.buf.size, end - off) / bpp, SGX544_TBO_MAX_TEXELS);
}

/* the draw's words of a program's buffer texture slots: each view's device copy made (or brought up to
 * date), the address of its first texel and its texel count; a unit with no buffer bound, or one whose copy
 * can't be made, has 0 texels at the address of a word every program may read (the frame's: no load leaves
 * the copy, lower_tbo), and a copy that can't be made skips the draw (ctx->tbo_failed). The buffers are
 * marked with the kick that reads them when the draw is in (draw_submit) */
static void
tbo_slot_words(struct sgx_context *ctx, const struct sgx_pipe_shader *so, uint32_t *to)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   struct pipe_sampler_view *const *views =
      so->nir->info.stage == MESA_SHADER_VERTEX ? ctx->vs_views : ctx->views;
   unsigned k = 0;

   u_foreach_bit (u, so->tbo_units544) {
      uint32_t *w = to + (so->tbo_first544 + k++) * UNIFORM_SLOT_WORDS;
      const struct pipe_sampler_view *v = views[u];
      const unsigned texels = v && v->target == PIPE_BUFFER && v->texture ? tbo_view_texels(v) : 0;
      struct sgx_resource *res = texels ? sgx_resource(v->texture) : NULL;
      bool ok = false;

      unsigned off = res ? v->u.buf.offset : 0;

      memset(w, 0, UNIFORM_SLOT_WORDS * sizeof(*w));
      if (!res) {
         if (!ctx->tbo_zero544) {
            ctx->tbo_zero544 = pipe_buffer_create(ctx->base.screen, PIPE_BIND_SAMPLER_VIEW,
                                                  PIPE_USAGE_DEFAULT, TBO_ZERO_BYTES);
            if (ctx->tbo_zero544)
               memset(sgx_resource(ctx->tbo_zero544)->data, 0, TBO_ZERO_BYTES);
         }
         res = ctx->tbo_zero544 ? sgx_resource(ctx->tbo_zero544) : NULL;
      }
      if (res) {
         simple_mtx_lock(&screen->lock);
         ok = sgx_buffer_vbo(ctx, res, off, texels ? v->u.buf.size : TBO_ZERO_BYTES);
         simple_mtx_unlock(&screen->lock);
      }
      if (!ok) {
         ctx->tbo_failed = true;
         continue;
      }
      w[TBO_SLOT_ADDRESS] = res->vbo.va + off;
      w[TBO_SLOT_TEXELS] = texels;
      SGX_DBG(DRAW, "SGX544: unit %u's buffer texture: %u texels at 0x%08x (slot %u)\n", u, texels,
              w[TBO_SLOT_ADDRESS], so->tbo_first544 + k - 1);
      bool listed = false;

      for (unsigned i = 0; i < ctx->n_draw_tbos; i++)
         listed |= ctx->draw_tbos[i] == res;
      if (!listed && ctx->n_draw_tbos < ARRAY_SIZE(ctx->draw_tbos))
         ctx->draw_tbos[ctx->n_draw_tbos++] = res;
      else if (!listed)
         ctx->tbo_failed = true;
   }
}

/* a block's bytes as bound for the draw, NULL when nothing is */
static const uint8_t *
ubo_data(const struct sgx_context *ctx, mesa_shader_stage stage, unsigned n, unsigned *bytes)
{
   const struct pipe_constant_buffer *cb = &ctx->ubos[stage][n];

   *bytes = 0;
   if (cb->user_buffer) {
      *bytes = cb->buffer_size;
      return (const uint8_t *)cb->user_buffer + cb->buffer_offset;
   }
   if (!cb->buffer)
      return NULL;
   const struct sgx_resource *res = sgx_resource(cb->buffer);
   const unsigned size = cb->buffer->width0;

   if (!res->data || cb->buffer_offset >= size)
      return NULL;
   *bytes = MIN2(cb->buffer_size, size - cb->buffer_offset);
   return (const uint8_t *)res->data + cb->buffer_offset;
}

/* the draw's words of the program's blocks, into its constants (a word past a block's end is 0) */
static void
usse2_block_words(const struct sgx_context *ctx, const struct sgx_pipe_shader *so, uint32_t *to)
{
   const mesa_shader_stage stage = so->nir->info.stage;
   const uint8_t *data = NULL;
   unsigned bytes = 0;

   for (unsigned k = 0; k < so->n_ubo_slots544; k++) {
      const struct sgx_ubo_slot *u = &so->ubo_slots544[k];
      uint32_t *w = to + (so->ubo_first544 + k) * UNIFORM_SLOT_WORDS;
      const unsigned at = u->slot * UBO_SLOT_BYTES;

      if (!k || u->block != u[-1].block)
         data = ubo_data(ctx, stage, u->block, &bytes);
      memset(w, 0, UBO_SLOT_BYTES);
      if (data && at < bytes)
         memcpy(w, data + at, MIN2(UBO_SLOT_BYTES, bytes - at));
   }
}

/* a USSE2 stage's constants for the draw and how many words there are: st's, or a copy
 * with the integer and boolean words converted (a program whose integers are floats) or with its
 * uniform blocks' words after them */
static const uint32_t *
usse2_constants(struct sgx_context *ctx, const struct sgx_pipe_shader *so, unsigned *avail)
{
   const mesa_shader_stage stage = so->nir->info.stage;
   const uint32_t *cb = (const uint32_t *)sgx_draw_constants(ctx, stage);
   uint32_t *to = ctx->float_consts544[stage == MESA_SHADER_FRAGMENT];

   *avail = cb ? MIN2(ctx->constants[stage].buffer_size / sizeof(uint32_t), SGX_MAX_CONST_K) : 0;
   if (so->n_ubo_slots544 || so->tbo_units544) {
      const unsigned own =
         (so->n_ubo_slots544 ? so->ubo_first544 : so->tbo_first544) * UNIFORM_SLOT_WORDS;
      const unsigned had = MIN2(*avail, own);

      if (had)
         memcpy(to, cb, had * sizeof(*to));
      memset(to + had, 0, (own - had) * sizeof(*to));
      usse2_block_words(ctx, so, to);
      *avail = own + so->n_ubo_slots544 * UNIFORM_SLOT_WORDS;
      /* (the buffer textures' slots after the blocks': usse2_push_tbos) */
      if (so->tbo_units544) {
         tbo_slot_words(ctx, so, to);
         *avail = (so->tbo_first544 + util_bitcount(so->tbo_units544)) * UNIFORM_SLOT_WORDS;
      }
      return to; /* (never with float_ints544: float_ints refuses blocks and texel fetches) */
   }
   if (!*avail || !so->float_ints544 || !so->n_int_words544)
      return cb;
   memcpy(to, cb, *avail * sizeof(*to));
   for (unsigned k = 0; k < MIN2(*avail, so->n_int_words544); k++)
      if (so->int_words544[k] == SGX_INT_WORD_BOOL)
         to[k] = cb[k] ? fui(1.0f) : 0;
      else if (so->int_words544[k] == SGX_INT_WORD_INT)
         to[k] = fui((float)(int32_t)cb[k]);
   return to;
}

/* a USSE2 program's key: the constant buffer dwords it reads */

#define SGX_DEP_T0_ENV     "SGX_DEP_T0"
#define SGX_DEP_T1_ENV     "SGX_DEP_T1"
#define SGX_DEP_T2_ENV     "SGX_DEP_T2"
#define SGX_DEP_T3_ENV     "SGX_DEP_T3"
#define SGX_DEP_ORDER_ENV  "SGX_DEP_ORDER"
#define SGX_DEP_T2_SHR_ENV "SGX_DEP_T2_SHR"
#define SGX_DEP_T2_SHL_ENV "SGX_DEP_T2_SHL"
#define SGX_TEX_PROBE_ENV  "SGX_TEX_PROBE"
#define SGX_TEX_PROBE_FIELDS 3 /* its numbers */
/* SGX_DEP_T3=t2hi's value */
#define SGX_DEP_T3_T2HI "t2hi"
/* the state words SGX_DEP_T3=t2hi and SGX_DEP_T2_SHR/SHL work on, and the bits of T2 that
 * t2hi copies to T3 (its top 12) */
#define SGX_DEP_T2_WORD 2u
#define SGX_DEP_T3_WORD 3u
#define SGX_DEP_T2HI_MASK GENMASK(31, 20)

/* the dependent-read and texture-format probes' knobs (sgx_draw_knobs), read once */
void
sgx_dep_knobs_read(struct sgx_draw_knobs *k)
{
   static const char *const word_env[SGX_SPEC_TEX_WORDS] = {SGX_DEP_T0_ENV, SGX_DEP_T1_ENV,
                                                            SGX_DEP_T2_ENV, SGX_DEP_T3_ENV};
   const char *t3 = getenv(SGX_DEP_T3_ENV);
   const char *o = getenv(SGX_DEP_ORDER_ENV);
   const char *shr = getenv(SGX_DEP_T2_SHR_ENV);
   const char *shl = getenv(SGX_DEP_T2_SHL_ENV);

   /* a state word replaced by the hexadecimal value of its variable, when it is set (T3's
    * unless it is t2hi) */
   k->dep_t3_t2hi = t3 && !strcmp(t3, SGX_DEP_T3_T2HI);
   for (unsigned w = 0; w < SGX_SPEC_TEX_WORDS; w++) {
      const char *v = getenv(word_env[w]);

      k->dep_word_set[w] = v && !(w == SGX_DEP_T3_WORD && k->dep_t3_t2hi);
      k->dep_word[w] = k->dep_word_set[w] ? (uint32_t)strtoul(v, NULL, 16) : 0;
      k->dep_any |= v != NULL;
   }
   k->dep_t2_shr_set = shr != NULL;
   k->dep_t2_shr = shr ? atoi(shr) : 0;
   k->dep_t2_shl_set = shl != NULL;
   k->dep_t2_shl = shl ? atoi(shl) : 0;
   k->dep_order = o && strlen(o) >= SGX_SPEC_TEX_WORDS ? o : NULL;
   k->dep_any |= shr || shl || o;

   const char *probe = getenv(SGX_TEX_PROBE_ENV);

   k->tex_probe = probe && sscanf(probe, "%x,%x,%x", &k->tex_probe_code, &k->tex_probe_select,
                                  &k->tex_probe_linear) == SGX_TEX_PROBE_FIELDS;
}

/* SGX_TEX_PROBE=CODE,SELECT,LINEAR (hex): the pixel program's textures read with that format code
 * and channel select, and with LINEAR 1 the linear filters, in their own layout: the format sweep's
 * (mesa/tests/sgx_fmt544.c) */

static void
tex_format_probe(const struct sgx_draw_knobs *k, uint32_t t[SGX_SPEC_TEX_WORDS])
{
   t[1] = (t[1] & ~SGX544_T1_FORMAT_MASK) | FIELD_PREP(SGX544_T1_FORMAT_MASK, k->tex_probe_code);
   t[3] = (t[3] & ~SGX544_T3_SELECT_MASK) | FIELD_PREP(SGX544_T3_SELECT_MASK, k->tex_probe_select);
   if (k->tex_probe_linear)
      t[0] |= SGX544_T0_MIN_LINEAR_FLAG | SGX544_T0_MAG_LINEAR_FLAG;
}

/* The dependent read's state words of one unit as the probes set them: SGX_DEP_T0 to
 * SGX_DEP_T3 replace a word; SGX_DEP_T3=t2hi: T3 is T2's top 12 bits; SGX_DEP_T2_SHR and
 * SHL=n: the address as the state word may hold it, shifted right or left by n bits;
 * SGX_DEP_ORDER=abcd: register k of the state quad takes word (the digit at k) of T0 to T3, to
 * find where the TPU reads each word */
static void
dep_words_probe(const struct sgx_draw_knobs *k, uint32_t t[SGX_SPEC_TEX_WORDS])
{
   uint32_t in[SGX_SPEC_TEX_WORDS];

   for (unsigned w = 0; w < SGX_SPEC_TEX_WORDS; w++) {
      if (k->dep_word_set[w])
         t[w] = k->dep_word[w];
   }
   if (k->dep_t3_t2hi)
      t[SGX_DEP_T3_WORD] = t[SGX_DEP_T2_WORD] & SGX_DEP_T2HI_MASK;
   if (k->dep_t2_shr_set)
      t[SGX_DEP_T2_WORD] >>= k->dep_t2_shr;
   if (k->dep_t2_shl_set)
      t[SGX_DEP_T2_WORD] <<= k->dep_t2_shl;
   if (!k->dep_order)
      return;
   memcpy(in, t, sizeof(in));
   for (unsigned w = 0; w < SGX_SPEC_TEX_WORDS; w++)
      t[w] = in[(k->dep_order[w] - '0') % SGX_SPEC_TEX_WORDS];
}

/* the blend words a specialization's key holds (sgx2_blend's fields) */
#define SGX_SPEC_BLEND_WORDS 10u
/* the flags a specialization's key holds (srgb, not_bgra, points, face_invert, tex_float,
 * point_coord, point_replace, point_lower_left, clip_planes, stipple, coverage,
 * discard_keeps_tile, line_stipple, line_start, halfz, vary_corners, rt_pack, rt_srgb, vs_uniforms,
 * point_vp) */
#define SGX_SPEC_FLAG_WORDS  (19u + SGX_SPEC_POINT_VP_WORDS)
/* SGX_VSUM_UNIFORMS=0: no uniform terms in the varying sums */
#define SGX_VSUM_UNIFORMS_ENV "SGX_VSUM_UNIFORMS"

static bool
usse2_vsum_uniforms_on(void)
{
   static int on = -1;

   if (on < 0) {
      const char *e = getenv(SGX_VSUM_UNIFORMS_ENV);
      on = !e || atoi(e) != 0;
   }
   return on;
}
/* a program of fewer inputs has none in memory: each takes two sets at most (a flat ivec4's halves) */
#define SPEC_VARY_MEM_INPUTS_MIN (SGX2_PIXEL_SETS_MAX / 2)
/* the per-unit view swizzles a specialization's key holds */
#define SGX_SPEC_SWZ_WORDS   PIPE_MAX_SAMPLERS
/* the depth units and their compare functions a specialization's key holds (zunpack, compare), then the
 * units read where they were rendered and those with four taps, each one's words after them (inplace: sizes,
 * image, across and wraps; depth_taps: the size) */
#define SGX_SPEC_INPLACE_WORDS 3u
#define SGX_SPEC_WRAP_S_SHIFT  16
#define SGX_SPEC_WRAP_T_SHIFT  24
#define SGX_SPEC_DEPTH_WORDS \
   (3u + SGX_SPEC_TEX_UNITS * (1u + SGX_SPEC_INPLACE_WORDS + 1u + 1u + SGX_DEPTH_MIP_LOD_WORDS))
#define SGX_SPEC_PAIR_SHIFT  16 /* the second of two 16-bit values in a word */
/* the taps word's SGX_DEPTH_PCF form, above its units (SGX_SPEC_TEX_UNITS bits) */
#define SGX_SPEC_TAPS_MODE_SHIFT 16
/* the units' integer texel kinds (int_texel), a byte each */
#define SGX_SPEC_INT_WORDS   DIV_ROUND_UP(SGX_SPEC_TEX_UNITS, 4u)
/* the border state a specialization's key holds: the axes (two words) and the units filtered, then
 * for each unit with a border axis its color and its size */
#define SGX_SPEC_BORDER_COLOR_WORDS 4u
#define SGX_SPEC_BORDER_SIZE_WORDS   2u
#define SGX_SPEC_BORDER_WORDS \
   (3u + SGX_SPEC_TEX_UNITS * (SGX_SPEC_BORDER_COLOR_WORDS + SGX_SPEC_BORDER_SIZE_WORDS))
/* a unit's axes in the border masks (s, t, r) */
#define SGX_BORDER_AXES 3u
#define SGX_BORDER_AXES_VAL_ALL 7u

/* the border state's words, for a key or a shape; the number of words */
static unsigned
spec_border_words(const struct sgx_usse2_spec *spec, uint32_t *w)
{
   unsigned n = 0;

   w[n++] = (uint32_t)spec->border;
   w[n++] = (uint32_t)(spec->border >> 32);
   w[n++] = spec->border_lin;
   for (unsigned u = 0; spec->border && u < SGX_SPEC_TEX_UNITS; u++) {
      if (!(spec->border >> (SGX_BORDER_AXES * u) & SGX_BORDER_AXES_VAL_ALL))
         continue;
      for (unsigned c = 0; c < SGX_SPEC_BORDER_COLOR_WORDS; c++)
         w[n++] = fui(spec->border_color[u][c]);
      for (unsigned k = 0; k < SGX_SPEC_BORDER_SIZE_WORDS; k++)
         w[n++] = spec->border_size[u][k];
   }
   return n;
}

static unsigned
spec_depth_words(const struct sgx_usse2_spec *spec, uint32_t *w)
{
   uint32_t *inplace = &w[0], *taps = &w[1];
   unsigned n = 2;

   *inplace = *taps = 0;
   for (unsigned u = 0; u < SGX_SPEC_TEX_UNITS; u++) {
      const struct sgx_depth_inplace *d = &spec->inplace[u];

      if (d->size[0]) {
         *inplace |= BITFIELD_BIT(u);
         w[n++] = d->size[0] | (uint32_t)d->size[1] << SGX_SPEC_PAIR_SHIFT;
         w[n++] = d->image[0] | (uint32_t)d->image[1] << SGX_SPEC_PAIR_SHIFT;
         w[n++] = d->across | (uint32_t)d->wrap[0] << SGX_SPEC_WRAP_S_SHIFT |
                  (uint32_t)d->wrap[1] << SGX_SPEC_WRAP_T_SHIFT;
      }
      if (spec->depth_taps[u][0]) {
         *taps |= BITFIELD_BIT(u);
         *taps |= sgx_depth_taps_mode() << SGX_SPEC_TAPS_MODE_SHIFT;
         w[n++] = spec->depth_taps[u][0] | (uint32_t)spec->depth_taps[u][1] << SGX_SPEC_PAIR_SHIFT;
         if (spec->depth_mip[u].flags) {
            w[n++] = spec->depth_mip[u].top | (uint32_t)spec->depth_mip[u].flags << SGX_DEPTH_MIP_FLAGS_SHIFT;
            for (unsigned k = 0; k < SGX_DEPTH_MIP_LOD_WORDS; k++)
               w[n++] = fui(spec->depth_mip[u].lod[k]);
         }
      }
   }
   return n;
}

/* the units read a level at a time: each one's level count, its last level's place, its magnification's
 * limit (the rest follows from its texture words) and its LOD's bias and clamps */
#define SGX_SPEC_LEVEL_WORDS  (3u + SGX_SPEC_LOD_WORDS)
#define SGX_SPEC_LEVELS_WORDS (1u + SGX_SPEC_TEX_UNITS * SGX_SPEC_LEVEL_WORDS)

static unsigned
spec_level_words(const struct sgx_usse2_spec *spec, uint32_t *w)
{
   unsigned n = 1;

   w[0] = 0;
   for (unsigned u = 0; u < SGX_SPEC_TEX_UNITS; u++) {
      const struct sgx_level_reads *r = &spec->level_reads[u];

      if (!r->levels)
         continue;
      w[0] |= BITFIELD_BIT(u);
      w[n++] = r->levels;
      w[n++] = r->at[r->levels - 1];
      w[n++] = r->mag_half;
      for (unsigned k = 0; k < SGX_SPEC_LOD_WORDS; k++)
         w[n++] = fui(spec->lod[u][k]);
   }
   return n;
}

/* the units whose LINEAR filter the program does along a repeated or mirrored NPOT axis
 * (sgx_lower_npot_wrap): a mask, then for each one its axes and filters, its top level, its size and its
 * LOD's bias and clamps */
#define SGX_SPEC_NPOT_WORDS        (3u + SGX_NPOT_WRAP_LOD_WORDS)
#define SGX_SPEC_NPOTS_WORDS       (1u + SGX_SPEC_TEX_UNITS * SGX_SPEC_NPOT_WORDS)
#define SGX_SPEC_NPOT_AXES_MASK         GENMASK(7, 0)
#define SGX_SPEC_NPOT_MIRROR_MASK       GENMASK(15, 8)
#define SGX_SPEC_NPOT_MIP_MASK          GENMASK(23, 16)
#define SGX_SPEC_NPOT_MAG_LINEAR_SHIFT  24
#define SGX_SPEC_NPOT_MAG_LINEAR_FLAG   BIT(SGX_SPEC_NPOT_MAG_LINEAR_SHIFT)
#define SGX_SPEC_NPOT_MIN_LINEAR_SHIFT  25
#define SGX_SPEC_NPOT_MIN_LINEAR_FLAG   BIT(SGX_SPEC_NPOT_MIN_LINEAR_SHIFT)
#define SGX_SPEC_NPOT_MAG_HALF_SHIFT    26
#define SGX_SPEC_NPOT_MAG_HALF_FLAG     BIT(SGX_SPEC_NPOT_MAG_HALF_SHIFT)
#define SGX_SPEC_NPOT_LOD_FIX_SHIFT     27
#define SGX_SPEC_NPOT_LOD_FIX_FLAG      BIT(SGX_SPEC_NPOT_LOD_FIX_SHIFT)
#define SGX_SPEC_NPOT_FORM_MASK         GENMASK(29, 28)
#define SGX_SPEC_NPOT_LEAN_SHIFT        30
#define SGX_SPEC_NPOT_LEAN_FLAG         BIT(SGX_SPEC_NPOT_LEAN_SHIFT)
/* the second word: the top level, BAND's band */
#define SGX_SPEC_NPOT_TOP_MASK          GENMASK(7, 0)
#define SGX_SPEC_NPOT_BAND_MASK         GENMASK(15, 8)

static unsigned
spec_npot_words(const struct sgx_usse2_spec *spec, uint32_t *w)
{
   unsigned n = 1;

   w[0] = 0;
   for (unsigned u = 0; u < SGX_SPEC_TEX_UNITS; u++) {
      const struct sgx_npot_wrap *nw = &spec->npot_wrap[u];

      if (!nw->axes && !nw->lod_fix)
         continue;
      w[0] |= BITFIELD_BIT(u);
      w[n++] = FIELD_PREP(SGX_SPEC_NPOT_AXES_MASK, nw->axes) | FIELD_PREP(SGX_SPEC_NPOT_MIRROR_MASK, nw->mirror) |
               FIELD_PREP(SGX_SPEC_NPOT_MIP_MASK, nw->mip) |
               (nw->mag_linear ? SGX_SPEC_NPOT_MAG_LINEAR_FLAG : 0) |
               (nw->min_linear ? SGX_SPEC_NPOT_MIN_LINEAR_FLAG : 0) |
               (nw->mag_half ? SGX_SPEC_NPOT_MAG_HALF_FLAG : 0) | (nw->lod_fix ? SGX_SPEC_NPOT_LOD_FIX_FLAG : 0) |
               FIELD_PREP(SGX_SPEC_NPOT_FORM_MASK, nw->form) | (nw->lean ? SGX_SPEC_NPOT_LEAN_FLAG : 0);
      w[n++] = FIELD_PREP(SGX_SPEC_NPOT_TOP_MASK, nw->top) | FIELD_PREP(SGX_SPEC_NPOT_BAND_MASK, nw->band);
      w[n++] = nw->size[0] | (uint32_t)nw->size[1] << SGX_SPEC_PAIR_SHIFT;
      for (unsigned k = 0; k < SGX_NPOT_WRAP_LOD_WORDS; k++)
         w[n++] = fui(nw->lod[k]);
   }
   return n;
}

/* the 2D arrays' words: their units, then each one's layers and stride */
#define SGX_SPEC_ARRAY_WORDS  3u
#define SGX_SPEC_ARRAYS_WORDS (1u + SGX_SPEC_TEX_UNITS * SGX_SPEC_ARRAY_WORDS)

static unsigned
spec_array_words(const struct sgx_usse2_spec *spec, uint32_t *w)
{
   unsigned n = 1;

   w[0] = 0;
   for (unsigned u = 0; u < SGX_SPEC_TEX_UNITS; u++) {
      if (!spec->array[u].layers && !spec->array[u].plane)
         continue;
      w[0] |= BITFIELD_BIT(u);
      w[n++] = spec->array[u].layers;
      w[n++] = spec->array[u].stride;
      w[n++] = spec->array[u].plane;
   }
   return n;
}

/* the words of the texture sizes the program reads (size_units544), four a unit */
#define SGX_SPEC_SIZES_WORDS (SGX_SPEC_TEX_UNITS * SGX_SPEC_SIZE_WORDS)

/* the seamless cube units (sgx_usse2_spec.seamless) and their filters, a byte a unit */
#define SGX_SPEC_SEAM_FILTS_A_WORD 4u
/* (and the vertex units of GLES 2.0's magnification rule, sgx_usse2_spec.es2_mag) */
#define SGX_SPEC_SEAM_WORDS        (2u + SGX_SPEC_TEX_UNITS / SGX_SPEC_SEAM_FILTS_A_WORD)

/* the key's words of the buffer textures' formats (spec->buf_fmt), a unit's a word */
#define SGX_SPEC_BUF_WORDS SGX_SPEC_TEX_UNITS

static unsigned
spec_buf_words(const struct sgx_usse2_spec *spec, uint32_t *w)
{
   for (unsigned u = 0; u < SGX_SPEC_TEX_UNITS; u++)
      w[u] = spec->buf_fmt[u];
   return SGX_SPEC_BUF_WORDS;
}

static unsigned
spec_seam_words(const struct sgx_usse2_spec *spec, uint32_t *w)
{
   w[0] = spec->seamless;
   memcpy(w + 1, spec->seam_filt, sizeof(spec->seam_filt));
   w[1 + SGX_SPEC_TEX_UNITS / SGX_SPEC_SEAM_FILTS_A_WORD] = spec->es2_mag;
   return SGX_SPEC_SEAM_WORDS;
}

static unsigned
spec_size_words(const struct sgx_pipe_shader *so, const struct sgx_usse2_spec *spec, uint32_t *w)
{
   unsigned n = 0;

   u_foreach_bit (u, so->size_units544)
      for (unsigned k = 0; k < SGX_SPEC_SIZE_WORDS; k++)
         w[n++] = spec->tex_size[u][k];
   return n;
}

/* the words of the units whose LOD the program works out: the units, those with an offset, and each
 * one's bias and clamps */
#define SGX_SPEC_LODS_WORDS (3u + SGX_SPEC_TEX_UNITS * SGX_SPEC_LOD_WORDS)

static unsigned
spec_lod_words(const struct sgx_usse2_spec *spec, uint32_t *w)
{
   unsigned n = 0;

   w[n++] = spec->lod_ctl;
   w[n++] = spec->ofs;
   w[n++] = spec->ofs_lin;
   u_foreach_bit (u, spec->lod_ctl)
      for (unsigned k = 0; k < SGX_SPEC_LOD_WORDS; k++)
         w[n++] = fui(spec->lod[u][k]);
   return n;
}

/* a packed target's words: the blend color, and the unit its alpha is read at with the address and
 * the state */
#define SGX_SPEC_PACKED_WORDS (4u + 3u + SGX_SPEC_TEX_WORDS)

static unsigned
spec_packed_words(const struct sgx_usse2_spec *spec, uint32_t *w)
{
   const unsigned unit = spec->rt_alpha_unit;
   unsigned n = 0;

   for (unsigned c = 0; c < ARRAY_SIZE(spec->rt_blend_color); c++)
      w[n++] = fui(spec->rt_blend_color[c]);
   w[n++] = unit;
   w[n++] = spec->rt_size[0];
   w[n++] = spec->rt_size[1];
   for (unsigned k = 0; k < SGX_SPEC_TEX_WORDS; k++)
      w[n++] = unit ? spec->tex[unit - 1][k] : 0;
   return n;
}

/* the 3D textures' words: their units, then each one's size and state */
#define SGX_SPEC_SLICE_WORDS  (SGX_SLICE_AXES * 2u + 11u)
#define SGX_SPEC_SLICES_WORDS (1u + SGX_SPEC_TEX_UNITS * SGX_SPEC_SLICE_WORDS)

static unsigned
spec_slices_words(const struct sgx_usse2_spec *spec, uint32_t *w)
{
   unsigned n = 1;

   w[0] = 0;
   for (unsigned u = 0; u < SGX_SPEC_TEX_UNITS; u++) {
      const struct sgx_slices *s = &spec->slices[u];

      if (!s->size[0])
         continue;
      w[0] |= BITFIELD_BIT(u);
      for (unsigned i = 0; i < SGX_SLICE_AXES; i++) {
         w[n++] = s->size[i];
         w[n++] = s->wrap[i];
      }
      w[n++] = s->linear; /* (the grid follows from the size and the levels) */
      w[n++] = s->levels;
      w[n++] = s->first;
      w[n++] = s->sampled;
      w[n++] = s->fetched;
      w[n++] = s->mip;
      w[n++] = s->snap;
      w[n++] = s->mag_half;
      w[n++] = fui(s->bias);
      w[n++] = fui(s->min_lod);
      w[n++] = fui(s->max_lod);
   }
   return n;
}

/* a specialization's key: the constant buffer dwords the program read, then, for each texture unit
 * its dependent reads took, whether the unit had words and the four of them, then the blend
 * epilogue's state and color, then the per-unit texture flags */
static unsigned
spec_key(const struct sgx_pipe_shader *so, const struct sgx_usse2_spec *spec, const uint32_t *cb,
         unsigned avail, uint32_t *key)
{
   unsigned n_key = 0;

   for (unsigned k = 0; k < so->spec.uniform_dwords; k++)
      key[n_key++] = k < avail ? cb[k] : 0;
   for (unsigned u = 0; u < SGX_SPEC_TEX_UNITS; u++) {
      if (!(so->spec.tex_read >> u & 1))
         continue;
      key[n_key++] = spec->tex_mask >> u & 1;
      for (unsigned w = 0; w < SGX_SPEC_TEX_WORDS; w++)
         key[n_key++] = spec->tex[u][w];
   }
   key[n_key++] = spec->blend.enable;
   key[n_key++] = spec->blend.rgb_func;
   key[n_key++] = spec->blend.alpha_func;
   key[n_key++] = spec->blend.rgb_src;
   key[n_key++] = spec->blend.rgb_dst;
   key[n_key++] = spec->blend.alpha_src;
   key[n_key++] = spec->blend.alpha_dst;
   key[n_key++] = spec->blend.color;
   key[n_key++] = spec->blend.keep;
   key[n_key++] = spec->blend.logicop;
   key[n_key++] = spec->srgb;
   key[n_key++] = spec->not_bgra;
   key[n_key++] = spec->points;
   key[n_key++] = spec->face_invert;
   key[n_key++] = spec->tex_float;
   key[n_key++] = spec->point_coord;
   key[n_key++] = spec->point_replace;
   key[n_key++] = spec->point_lower_left;
   key[n_key++] = spec->clip_planes;
   key[n_key++] = spec->stipple;
   key[n_key++] = spec->coverage;
   key[n_key++] = spec->discard_keeps_tile;
   key[n_key++] = spec->line_stipple;
   key[n_key++] = spec->line_start;
   key[n_key++] = spec->halfz;
   key[n_key++] = spec->vary_corners;
   key[n_key++] = spec->rt_pack;
   n_key += spec_packed_words(spec, key + n_key);
   key[n_key++] = spec->rt_srgb;
   key[n_key++] = spec->vs_uniforms;
   for (unsigned k = 0; k < SGX_SPEC_POINT_VP_WORDS; k++)
      key[n_key++] = fui(spec->point_vp[k]);
   for (unsigned u = 0; u < SGX_SPEC_SWZ_WORDS; u++)
      key[n_key++] = spec->swz[u];
   key[n_key++] = spec->zunpack;
   for (unsigned u = 0; u < SGX_SPEC_TEX_UNITS; u++)
      key[n_key++] = spec->compare[u];
   n_key += spec_depth_words(spec, key + n_key);
   memcpy(key + n_key, spec->int_texel, sizeof(spec->int_texel));
   n_key += SGX_SPEC_INT_WORDS;
   n_key += spec_border_words(spec, key + n_key);
   n_key += spec_slices_words(spec, key + n_key);
   n_key += spec_level_words(spec, key + n_key);
   n_key += spec_npot_words(spec, key + n_key);
   n_key += spec_array_words(spec, key + n_key);
   n_key += spec_size_words(so, spec, key + n_key);
   n_key += spec_lod_words(spec, key + n_key);
   n_key += spec_seam_words(spec, key + n_key);
   n_key += spec_buf_words(spec, key + n_key);
   return n_key;
}

/* the key words of a unit's texture (spec_key): its mask word, then T0 to T3 */
#define SPEC_KEY_TEX_MASK_WORDS 1u

/*
 * A dependent read's state words are in sa (dep_state_sa), written by the draw's secondary from
 * the program's sa544 words, and the code reads only T0, T1 and T3 of them (the wrap and size
 * lowering, lower_dep_wrap): a new texture base (T2) alone is not the program's. For each unit
 * whose key (spec_key's, key) differs from the program's only in T2 and whose words are in sa,
 * the new base goes to its sa words and to the program's key, so the program is kept as it is.
 * The units past the sa registers' room, and a vertex program's, have T2 in a limm: the new base is
 * written there, in the kept words (words544), which the caller uploads (words_stale).
 * A unit whose address the program makes (sgx_shader.tex_own_units) is left: a new program.
 * The number of units rebased in sa.
 */
static unsigned
spec_rebase_textures(struct sgx_pipe_shader *so, const uint32_t *key)
{
   const unsigned n_quads = MIN2(so->prog.n_sa544, SGXWS_544_SA_MAX) / SGXWS_544_SA_READ_WORDS;
   unsigned pos = so->spec.uniform_dwords, n = 0;

   for (unsigned u = 0; u < SGX_SPEC_TEX_UNITS; u++) {
      if (!(so->spec.tex_read >> u & 1))
         continue;
      const unsigned words = pos + SPEC_KEY_TEX_MASK_WORDS;
      const unsigned base = words + SGX544_TEX_BASE_WORD;
      bool others_same = key[pos] == so->spec.key[pos];

      for (unsigned w = 0; w < SGX_SPEC_TEX_WORDS; w++)
         others_same &= w == SGX544_TEX_BASE_WORD || key[words + w] == so->spec.key[words + w];
      pos = words + SGX_SPEC_TEX_WORDS;
      if (!others_same || key[base] == so->spec.key[base] ||
          (so->spec.tex_own >> u & 1))
         continue;
      bool in_sa = false;

      for (unsigned q = 0; q < n_quads; q++) {
         if (so->prog.sa544_unit[q] != u)
            continue;
         so->prog.sa544[q * SGXWS_544_SA_READ_WORDS + SGX544_TEX_BASE_WORD] = key[base];
         in_sa = true;
      }
      bool in_words = so->words544 && (so->tex_base_units >> u & 1);

      for (unsigned k = 0; in_words && k < so->n_tex_base; k++)
         if (so->tex_base[k].unit == u)
            in_words = sgx_spec_limm_rewrite(&so->words544[so->tex_base[k].word],
                                             so->spec.key[base], key[base]);
      so->words_stale |= in_words;
      if (!in_sa && !in_words)
         continue;
      so->spec.key[base] = key[base];
      n += in_sa;
   }
   return n;
}

/*
 * A program's shape for its specialization's state (spec_key's, but for the uniform values and
 * the texture bases, T2): the texture words but T2 of every unit it samples, the blend epilogue's
 * state and the per-unit flags, the words the compiler's refusals follow, hashed. (Of every unit
 * sampled, not only of the dependent reads' units, so the shape is not of what one compile read.)
 */
static uint64_t
spec_shape_hash(const struct sgx_pipe_shader *so, const struct sgx_usse2_spec *spec)
{
   uint32_t shape[SGX_SPEC_TEX_UNITS * (SPEC_KEY_TEX_MASK_WORDS + SGX_SPEC_TEX_WORDS) +
                  SGX_SPEC_BLEND_WORDS + SGX_SPEC_FLAG_WORDS + SGX_SPEC_SWZ_WORDS +
                  SGX_SPEC_DEPTH_WORDS + SGX_SPEC_INT_WORDS + SGX_SPEC_BORDER_WORDS +
                  SGX_SPEC_SLICES_WORDS + SGX_SPEC_ARRAYS_WORDS + SGX_SPEC_LEVELS_WORDS +
                  SGX_SPEC_NPOTS_WORDS + SGX_SPEC_SIZES_WORDS + SGX_SPEC_LODS_WORDS + SGX_SPEC_SEAM_WORDS + SGX_SPEC_PACKED_WORDS +
                  SGX_SPEC_BUF_WORDS];
   const uint32_t used = so->nir ? so->nir->info.textures_used[0] : 0;
   unsigned n = 0;

   for (unsigned u = 0; u < SGX_SPEC_TEX_UNITS; u++) {
      if (!(used >> u & 1))
         continue;
      shape[n++] = spec->tex_mask >> u & 1;
      for (unsigned w = 0; w < SGX_SPEC_TEX_WORDS; w++)
         shape[n++] = w == SGX544_TEX_BASE_WORD ? 0 : spec->tex[u][w];
   }
   shape[n++] = spec->blend.enable;
   shape[n++] = spec->blend.rgb_func;
   shape[n++] = spec->blend.alpha_func;
   shape[n++] = spec->blend.rgb_src;
   shape[n++] = spec->blend.rgb_dst;
   shape[n++] = spec->blend.alpha_src;
   shape[n++] = spec->blend.alpha_dst;
   shape[n++] = spec->blend.color;
   shape[n++] = spec->blend.keep;
   shape[n++] = spec->blend.logicop;
   shape[n++] = spec->srgb;
   shape[n++] = spec->not_bgra;
   shape[n++] = spec->points;
   shape[n++] = spec->face_invert;
   shape[n++] = spec->tex_float;
   shape[n++] = spec->point_coord;
   shape[n++] = spec->point_replace;
   shape[n++] = spec->point_lower_left;
   shape[n++] = spec->clip_planes;
   shape[n++] = spec->stipple;
   shape[n++] = spec->coverage;
   shape[n++] = spec->discard_keeps_tile;
   shape[n++] = spec->line_stipple;
   shape[n++] = spec->line_start;
   shape[n++] = spec->halfz;
   shape[n++] = spec->vary_corners;
   shape[n++] = spec->rt_pack;
   n += spec_packed_words(spec, shape + n);
   shape[n++] = spec->rt_srgb;
   for (unsigned k = 0; k < SGX_SPEC_POINT_VP_WORDS; k++)
      shape[n++] = fui(spec->point_vp[k]);
   for (unsigned u = 0; u < SGX_SPEC_SWZ_WORDS; u++)
      shape[n++] = spec->swz[u];
   shape[n++] = spec->zunpack;
   for (unsigned u = 0; u < SGX_SPEC_TEX_UNITS; u++)
      shape[n++] = spec->compare[u];
   n += spec_depth_words(spec, shape + n);
   memcpy(shape + n, spec->int_texel, sizeof(spec->int_texel));
   n += SGX_SPEC_INT_WORDS;
   n += spec_border_words(spec, shape + n);
   n += spec_slices_words(spec, shape + n);
   n += spec_level_words(spec, shape + n);
   n += spec_npot_words(spec, shape + n);
   n += spec_array_words(spec, shape + n);
   n += spec_size_words(so, spec, shape + n);
   n += spec_lod_words(spec, shape + n);
   n += spec_seam_words(spec, shape + n);
   n += spec_buf_words(spec, shape + n);
   return XXH64(shape, n * sizeof(*shape), 0);
}

static bool
blend_factor544(enum pipe_blendfactor f, uint8_t *out)
{
   switch (f) {
   case PIPE_BLENDFACTOR_ZERO:
      *out = SGX2_BLEND_FACTOR_ZERO;
      return true;
   case PIPE_BLENDFACTOR_ONE:
      *out = SGX2_BLEND_FACTOR_ONE;
      return true;
   case PIPE_BLENDFACTOR_SRC_COLOR:
      *out = SGX2_BLEND_FACTOR_SRC_COLOR;
      return true;
   case PIPE_BLENDFACTOR_INV_SRC_COLOR:
      *out = SGX2_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
      return true;
   case PIPE_BLENDFACTOR_SRC_ALPHA:
      *out = SGX2_BLEND_FACTOR_SRC_ALPHA;
      return true;
   case PIPE_BLENDFACTOR_INV_SRC_ALPHA:
      *out = SGX2_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
      return true;
   case PIPE_BLENDFACTOR_DST_COLOR:
      *out = SGX2_BLEND_FACTOR_DST_COLOR;
      return true;
   case PIPE_BLENDFACTOR_INV_DST_COLOR:
      *out = SGX2_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
      return true;
   case PIPE_BLENDFACTOR_DST_ALPHA:
      *out = SGX2_BLEND_FACTOR_DST_ALPHA;
      return true;
   case PIPE_BLENDFACTOR_INV_DST_ALPHA:
      *out = SGX2_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
      return true;
   case PIPE_BLENDFACTOR_SRC_ALPHA_SATURATE:
      *out = SGX2_BLEND_FACTOR_SRC_ALPHA_SATURATE;
      return true;
   case PIPE_BLENDFACTOR_CONST_COLOR:
      *out = SGX2_BLEND_FACTOR_CONST_COLOR;
      return true;
   case PIPE_BLENDFACTOR_INV_CONST_COLOR:
      *out = SGX2_BLEND_FACTOR_ONE_MINUS_CONST_COLOR;
      return true;
   case PIPE_BLENDFACTOR_CONST_ALPHA:
      *out = SGX2_BLEND_FACTOR_CONST_ALPHA;
      return true;
   case PIPE_BLENDFACTOR_INV_CONST_ALPHA:
      *out = SGX2_BLEND_FACTOR_ONE_MINUS_CONST_ALPHA;
      return true;
   default:
      *out = SGX2_BLEND_FACTOR_MAX;
      return false;
   }
}

static bool
blend_func544(enum pipe_blend_func f, uint8_t *out)
{
   switch (f) {
   case PIPE_BLEND_ADD:
      *out = SGX2_BLEND_FUNC_ADD;
      return true;
   case PIPE_BLEND_SUBTRACT:
      *out = SGX2_BLEND_FUNC_SUBTRACT;
      return true;
   case PIPE_BLEND_REVERSE_SUBTRACT:
      *out = SGX2_BLEND_FUNC_REVERSE_SUBTRACT;
      return true;
   case PIPE_BLEND_MIN:
      *out = SGX2_BLEND_FUNC_MIN;
      return true;
   case PIPE_BLEND_MAX:
      *out = SGX2_BLEND_FUNC_MAX;
      return true;
   default:
      *out = SGX2_BLEND_FUNC_COUNT;
      return false;
   }
}

unsigned
sgx544_rt_pack(const struct sgx_context *ctx)
{
   const struct pipe_surface *cb = sgx_cbuf(ctx);
   const unsigned planes = cb->texture ? sgx544_rt_words(cb->format) : 0;

   if (cb->texture && sgx544_rt_bytes(cb->format))
      return SGX_RT_PACK_BYTES;
   if (cb->texture && sgx544_rt_packing(cb->format))
      return (SGX_RT_PACK_TEXEL0 + sgx544_rt_packing(cb->format)) | (ctx->rt_plane ? SGX_RT_PACK_HIGH_FLAG : 0);
   return !planes ? 0 : planes == 1 ? SGX_RT_PACK_WORD : SGX_RT_PACK_PLANE0 + ctx->rt_plane;
}

enum sgx544_rt_packing
sgx544_rt_pack_packing(unsigned kind)
{
   kind &= ~SGX_RT_PACK_HIGH_FLAG;
   return kind > SGX_RT_PACK_TEXEL0 ? (enum sgx544_rt_packing)(kind - SGX_RT_PACK_TEXEL0) : SGX544_RT_PACKING_NONE;
}

bool
sgx544_blend_options(const struct sgx_context *ctx, struct sgx2_blend *b)
{
   memset(b, 0, sizeof(*b));
   /* (a target of words is not blended, and a channel masked off is its plane's pass left out:
    * sgx_draw544_vbo) */
   /* (but one of packed texels is, by the program, its channels masked there: lower_packed_output544) */
   const enum sgx544_rt_packing packing = sgx544_rt_pack_packing(sgx544_rt_pack(ctx));
   const bool bytes = sgx544_rt_pack(ctx) == SGX_RT_PACK_BYTES;
   const bool unblended = bytes || packing == SGX544_RT_PACKING_UINT10_2;

   if (!ctx->blend || (sgx544_rt_pack(ctx) && !bytes && !packing))
      return false;
   const struct pipe_rt_blend_state *rt =
      &ctx->blend->base.rt[sgx_blend_rt(ctx->blend, ctx->rt_index)];
   /* a color mask keeping some channels: the epilogue merges the tile's into them */
   const unsigned kept = sgx_draw_kept_channels(ctx);

   /* (an 8-bit integer target's word has red where a color's has blue) */
   b->keep = (kept & (bytes ? PIPE_MASK_R : PIPE_MASK_B) ? SGX2_BLEND_KEEP_B_FLAG : 0) |
             (kept & PIPE_MASK_G ? SGX2_BLEND_KEEP_G_FLAG : 0) |
             (kept & (bytes ? PIPE_MASK_B : PIPE_MASK_R) ? SGX2_BLEND_KEEP_R_FLAG : 0) |
             (kept & PIPE_MASK_A ? SGX2_BLEND_KEEP_A_FLAG : 0);
   /* a logic op takes blending's place; COPY is the program's color as it is */
   const bool logicop = ctx->blend->base.logicop_enable && !bytes && !packing;

   if (logicop && ctx->blend->base.logicop_func != PIPE_LOGICOP_COPY) {
      b->enable = true;
      b->logicop = ctx->blend->base.logicop_func + SGX2_LOGICOP_BIAS;
      return true;
   }
   /* ONE/ZERO with ADD leaves the program's color as it is */
   if (!rt->blend_enable || logicop || unblended ||
       (rt->rgb_func == PIPE_BLEND_ADD && rt->alpha_func == PIPE_BLEND_ADD &&
        rt->rgb_src_factor == PIPE_BLENDFACTOR_ONE &&
        rt->rgb_dst_factor == PIPE_BLENDFACTOR_ZERO &&
        rt->alpha_src_factor == PIPE_BLENDFACTOR_ONE &&
        rt->alpha_dst_factor == PIPE_BLENDFACTOR_ZERO)) {
      if (!b->keep)
         return false;
      b->enable = true;
      b->rgb_func = b->alpha_func = SGX2_BLEND_FUNC_ADD;
      b->rgb_src = b->alpha_src = SGX2_BLEND_FACTOR_ONE;
      b->rgb_dst = b->alpha_dst = SGX2_BLEND_FACTOR_ZERO;
      return true;
   }
   b->enable = true;
   blend_func544(rt->rgb_func, &b->rgb_func);
   blend_func544(rt->alpha_func, &b->alpha_func);
   blend_factor544(rt->rgb_src_factor, &b->rgb_src);
   blend_factor544(rt->rgb_dst_factor, &b->rgb_dst);
   blend_factor544(rt->alpha_src_factor, &b->alpha_src);
   blend_factor544(rt->alpha_dst_factor, &b->alpha_dst);
   const float *c = ctx->blend_color.color;

   b->color = (uint32_t)float_to_ubyte(c[3]) << 24 |
               (uint32_t)float_to_ubyte(c[0]) << 16 |
               (uint32_t)float_to_ubyte(c[1]) << 8 | float_to_ubyte(c[2]);
   return true;
}

/* A USSE2 fragment program's per-unit texture flags: the units bound to an
 * sRGB view (decoded in the shader, lower_srgb), and the units whose texel is
 * not in the color's channel order (sgx544_tex_raw_is_color: the compiler's
 * tex_bgra bit), of the program's stage: the fragment units or the vertex program's (vertex
 * texture fetch). */
static void
sgx544_tex_flags(const struct sgx_context *ctx, const struct sgx_pipe_shader *so,
                 uint32_t *srgb, uint32_t *not_bgra, uint32_t *tex_float, uint16_t *swz,
                 uint32_t *zunpack, uint8_t compare[SGX_SPEC_TEX_UNITS],
                 uint8_t int_texel[SGX_SPEC_TEX_UNITS])
{
   const nir_shader *nir = so->nir;
   uint32_t s = 0, nb = 0, z = 0, fl = 0;
   unsigned unit;

   *srgb = *not_bgra = *zunpack = *tex_float = 0;
   memset(compare, 0, SGX_SPEC_TEX_UNITS * sizeof(*compare));
   memset(int_texel, 0, SGX_SPEC_TEX_UNITS * sizeof(*int_texel));
   memset(swz, 0, PIPE_MAX_SAMPLERS * sizeof(*swz));
   if (!nir || (nir->info.stage != MESA_SHADER_FRAGMENT && nir->info.stage != MESA_SHADER_VERTEX))
      return;
   const bool vs = nir->info.stage == MESA_SHADER_VERTEX;
   struct pipe_sampler_view *const *views = vs ? ctx->vs_views : ctx->views;
   struct pipe_sampler_state *const *samplers = vs ? ctx->vs_samplers : ctx->samplers;

   BITSET_FOREACH_SET (unit, nir->info.textures_used, PIPE_MAX_SAMPLERS) {
      const struct pipe_sampler_view *v =
         unit < PIPE_MAX_SHADER_SAMPLER_VIEWS ? views[unit] : NULL;
      const uint8_t view_swz[4] = {v ? v->swizzle_r : PIPE_SWIZZLE_X,
                                   v ? v->swizzle_g : PIPE_SWIZZLE_Y,
                                   v ? v->swizzle_b : PIPE_SWIZZLE_Z,
                                   v ? v->swizzle_a : PIPE_SWIZZLE_W};

      if (!v || !v->texture)
         continue;
      /* sampled as the words of its ZLS buffer, blue first (SGX_DEPTH_RAW): nothing to put right */
      struct sgx_zls_image img;

      if (sgx544_tex_is_z24(v->format) && sgx_resource_zls_image(sgx_resource(v->texture), &img))
         continue;
      /* an sRGB texture kept decoded is read as the half floats it is stored as, with no decode
       * after the sample (sgx544_tex_srgb_half); a linear view of one would need the color
       * encoded again, which isn't done: such a view reads the decoded values */
      const enum pipe_format vf = sgx544_view_half(ctx, v, samplers[unit])
                                     ? PIPE_FORMAT_R16G16B16A16_FLOAT
                                     : sgx544_tex_view_stored(v->texture, v->format);

      if (util_format_is_srgb(vf))
         s |= 1u << unit;
      if (sgx544_tex_is_float(vf))
         fl |= 1u << unit;
      if (unit < SGX_SPEC_TEX_UNITS)
         int_texel[unit] = sgx544_tex_int_texel(vf);
      if (!sgx544_tex_raw_is_color(vf))
         nb |= 1u << unit;
      sgx544_tex_view_swizzle(vf, view_swz, &swz[unit]);
      if (sgx544_tex_is_z24(v->format) && unit < SGX_SPEC_TEX_UNITS) {
         const struct pipe_sampler_state *ss = samplers[unit];

         if (vs || !(ctx->inplace_units >> unit & 1))
            z |= 1u << unit;
         if (ss && ss->compare_mode == PIPE_TEX_COMPARE_R_TO_TEXTURE)
            compare[unit] = (ss->compare_func + 1) |
                            (util_format_is_float(v->format) ? SGX_SPEC_COMPARE_FLOAT_FLAG : 0);
      }
   }
   *srgb = s;
   *not_bgra = nb;
   *tex_float = fl;
   *zunpack = z;
}

/* a program's reads of unit are all of the kinds a read in place has a form for: a 2D texture at a coordinate,
 * without an offset (the level is of no account, with one) */
static uint32_t
depth_unfit_units(nir_shader *nir)
{
   uint32_t unfit = 0;

   nir_foreach_function_impl (impl, nir) {
      nir_foreach_block (block, impl) {
         nir_foreach_instr (instr, block) {
            if (instr->type != nir_instr_type_tex)
               continue;
            const nir_tex_instr *tex = nir_instr_as_tex(instr);
            const unsigned u = tex->texture_index;

            if (nir_tex_instr_src_index(tex, nir_tex_src_texture_deref) >= 0 ||
                nir_tex_instr_src_index(tex, nir_tex_src_texture_offset) >= 0 ||
                nir_tex_instr_src_index(tex, nir_tex_src_texture_handle) >= 0)
               return ~0u; /* (which unit is not known here) */
            if (tex->op == nir_texop_txs || tex->op == nir_texop_query_levels || u >= SGX_SPEC_TEX_UNITS)
               continue;
            if ((tex->op != nir_texop_tex && tex->op != nir_texop_txb && tex->op != nir_texop_txl &&
                 tex->op != nir_texop_txd) ||
                tex->sampler_dim != GLSL_SAMPLER_DIM_2D || tex->is_array ||
                nir_tex_instr_src_index(tex, nir_tex_src_offset) >= 0)
               unfit |= BITFIELD_BIT(u);
         }
      }
   }
   return unfit;
}

bool
sgx_depth_unit_inplace(struct sgx_context *ctx, struct sgx_pipe_shader *so, unsigned unit)
{
   const struct pipe_sampler_view *v = ctx->views[unit];
   const struct pipe_sampler_state *ss = ctx->samplers[unit];
   struct sgx_depth_inplace *d = &ctx->inplace[unit];
   unsigned wrap[2];
   bool flat;

   if (!so || !so->nir || !ss || ss->unnormalized_coords || v->target != PIPE_TEXTURE_2D ||
       v->u.tex.first_level || !sgx544_tex_is_z24(v->format) || !sgx544_tex_wrap(ss->wrap_s, &wrap[0]) ||
       !sgx544_tex_wrap(ss->wrap_t, &wrap[1]))
      return false;
   if (!so->depth_unfit_known) {
      so->depth_unfit = depth_unfit_units(so->nir);
      so->depth_unfit_known = true;
   }
   if ((so->depth_unfit >> unit & 1) ||
       !sgx_resource_depth_inplace(ctx, sgx_resource(v->texture), d, &ctx->inplace_va[unit], &flat))
      return false;
   ctx->inplace_flat |= flat ? BITFIELD_BIT(unit) : 0;
   d->wrap[0] = wrap[0];
   d->wrap[1] = wrap[1];
   return true;
}

/* the depth units of a USSE2 pixel program's draw that are read where they were rendered, and with
 * SGX_DEPTH_PCF those of either kind that are filtered LINEAR both ways, at one level */
static void
sgx544_depth_reads(const struct sgx_context *ctx, const struct sgx_pipe_shader *so,
                   struct sgx_usse2_spec *spec)
{
   unsigned unit;

   BITSET_FOREACH_SET (unit, so->nir->info.textures_used, SGX_SPEC_TEX_UNITS) {
      const struct pipe_sampler_view *v = ctx->views[unit];
      const struct pipe_sampler_state *ss = ctx->samplers[unit];

      if (ctx->inplace_units >> unit & 1)
         spec->inplace[unit] = ctx->inplace[unit];
      if (!sgx_depth_taps_on() || !v || !v->texture || !ss || !sgx544_tex_is_z24(v->format) ||
          (v->target != PIPE_TEXTURE_2D && v->target != PIPE_TEXTURE_2D_ARRAY))
         continue;
      const bool min_lin = ss->min_img_filter == PIPE_TEX_FILTER_LINEAR,
                 mag_lin = ss->mag_img_filter == PIPE_TEX_FILTER_LINEAR;
      const unsigned top = ss->min_mip_filter == PIPE_TEX_MIPFILTER_NONE
                              ? 0 : v->u.tex.last_level - v->u.tex.first_level;

      if (!min_lin && !mag_lin)
         continue;
      /* one level filtered LINEAR both ways: the four taps (or the shared form's) at the TPU's level */
      if (v->target == PIPE_TEXTURE_2D && min_lin && mag_lin && !top) {
         spec->depth_taps[unit][0] = u_minify(v->texture->width0, v->u.tex.first_level);
         spec->depth_taps[unit][1] = u_minify(v->texture->height0, v->u.tex.first_level);
         continue;
      }
      /* the level form (lower_depth_taps_mip): a mipmap, a 2D array, a LINEAR filter one way only; not a unit
       * read in place, whose taps are its own */
      if (spec->inplace[unit].size[0] || (sgx_drv_debug2 & SGX_DEBUG2_NO_DEPTH_MIP))
         continue;
      /* (not a mipmapped 2D array: its taps past the base level, read through the layer's state, are
       * wrong texels on the A31 (texture.shadow.2d_array.linear_mipmap_nearest fails, 2026-12-28) where
       * the emulator's are right, a hardware fact the emulator does not have yet) */
      if (v->target == PIPE_TEXTURE_2D_ARRAY && top)
         continue;
      struct sgx_depth_mip *m = &spec->depth_mip[unit];

      spec->depth_taps[unit][0] = u_minify(v->texture->width0, v->u.tex.first_level);
      spec->depth_taps[unit][1] = u_minify(v->texture->height0, v->u.tex.first_level);
      m->top = MIN2(top, UINT8_MAX);
      m->flags = SGX_DEPTH_MIP_ON_FLAG | (min_lin ? SGX_DEPTH_MIP_MIN_LIN_FLAG : 0) |
                 (mag_lin ? SGX_DEPTH_MIP_MAG_LIN_FLAG : 0) |
                 (ss->min_mip_filter == PIPE_TEX_MIPFILTER_LINEAR ? SGX_DEPTH_MIP_LIN_FLAG : 0);
      m->lod[SGX_DEPTH_MIP_LOD_BIAS] = ss->lod_bias;
      m->lod[SGX_DEPTH_MIP_LOD_MIN] = ss->min_lod;
      m->lod[SGX_DEPTH_MIP_LOD_MAX] = ss->max_lod;
   }
}

/* The border state of a USSE2 pixel program's draw: the units with a CLAMP_TO_BORDER axis (st/mesa
 * lowers GL_CLAMP to it), their colors through the view's format and their sizes. The sampler words
 * have no border wrap known, so the texture is clamped to its edge (sgx544_tex_words) and
 * lower_border puts the color in: one level's LINEAR filter by weight, anything else as NEAREST
 * picks (so a mipmapped LINEAR one has a hard border edge). Not for a cube map (no border), an sRGB
 * view (decoded after the sample) or a depth one: those keep the edge clamp. */
static void
sgx544_border(const struct sgx_context *ctx, const struct sgx_pipe_shader *so,
              struct sgx_usse2_spec *spec)
{
   unsigned unit;

   if (sgx_drv_debug & SGX_DEBUG_NO_BORDER)
      return;
   BITSET_FOREACH_SET (unit, so->nir->info.textures_used, SGX_SPEC_TEX_UNITS) {
      const struct pipe_sampler_view *v = ctx->views[unit];
      const struct pipe_sampler_state *ss = ctx->samplers[unit];

      if (!v || !v->texture || !ss || v->target == PIPE_TEXTURE_CUBE ||
          v->target == PIPE_TEXTURE_3D || util_format_is_pure_integer(v->format) ||
          util_format_is_srgb(v->format) || util_format_is_depth_or_stencil(v->format))
         continue;
      const unsigned wrap[2] = {ss->wrap_s, ss->wrap_t};
      const unsigned first = v->u.tex.first_level;
      uint64_t axes = 0;

      for (unsigned i = 0; i < ARRAY_SIZE(wrap); i++)
         if (wrap[i] == PIPE_TEX_WRAP_CLAMP_TO_BORDER)
            axes |= BITFIELD64_BIT(i);
      if (!axes)
         continue;
      spec->border |= axes << (SGX_BORDER_AXES * unit);
      if (ss->mag_img_filter == PIPE_TEX_FILTER_LINEAR &&
          ss->min_img_filter == PIPE_TEX_FILTER_LINEAR &&
          (ss->min_mip_filter == PIPE_TEX_MIPFILTER_NONE || first == v->u.tex.last_level))
         spec->border_lin |= BITFIELD_BIT(unit);
      memcpy(spec->border_color[unit], ss->border_color.f, sizeof(spec->border_color[unit]));
      spec->border_size[unit][0] = u_minify(v->texture->width0, first);
      spec->border_size[unit][1] = u_minify(v->texture->height0, first);
   }
}

/* unit u's levels, if the program has to read its mipmap a level at a time, and its sampler's LOD */
static void
spec_level_reads(const struct pipe_sampler_view *v, const struct pipe_sampler_state *ss, unsigned u,
                 struct sgx_usse2_spec *spec)
{
   const float top = v->u.tex.last_level - v->u.tex.first_level;
   const float least = CLAMP(ss->min_lod, 0.0f, top);

   /* (a decoded copy's levels have words of their own: sgx544_tex_copy_words) */
   if (u >= MIN2(SGX_K_LOD_UNITS, SGX_K_TEXSIZE_UNITS) || sgx544_tex_copy_half(v->texture, v->format) ||
       FIELD_GET(SGX544_T1_LAYOUT_MASK, spec->tex[u][1]) != SGX544_T1_LAYOUT_VAL_2D ||
       !sgx544_tex_level_reads(v, ss, &spec->level_reads[u]))
      return;
   /* (its LOD is the program's: lower_lod_ctl, whatever spec_lod_ctl finds) */
   spec->lod_ctl |= BITFIELD_BIT(u);
   spec->lod[u][0] = ss->lod_bias;
   spec->lod[u][1] = least;
   spec->lod[u][2] = CLAMP(ss->max_lod, least, top);
}

/* unit u of a pixel program's draw, if the program filters it along a repeated or mirrored NPOT axis
 * (sgx544_tex_npot_wrap), and its sampler's LOD. Float and 16-bit ones too, an sRGB texture's decoded half
 * floats among them, but not planar ones. Not a unit read a level at a time, decoded or unpacked after the read (sRGB, 24-bit depth), read where it was rendered, a 3D one
 * or one with a border axis: those keep their own lowering. After the units' flags are set. */
/* a 2D array's FLAT reads (spec_npot_wrap): the sampler's, per axis two texels, of two levels for a
 * LINEAR minification with a LINEAR mip filter, and lower_tex_array's read per pixel of a 2 x 2; at
 * most the compiler's dependent reads */
#define SGX_NPOT_ARRAY_TEXELS          2u
#define SGX_NPOT_ARRAY_LEVELS          2u
#define SGX_NPOT_ARRAY_LAYER_READS     4u
#define SGX_NPOT_ARRAY_FLAT_READS_MAX  32u /* sgx2_compile.c S2_DEP_READS_MAX */

/* BAND's band for a unit (SGX_NPOT_BAND, sgx_compiler.h SGX_NPOT_BAND_*): the knob's, AUTO by the
 * mipmap, past AUTO the default's */
static unsigned
npot_band_pick(unsigned knob, const struct sgx_npot_wrap *nw)
{
   if (knob > SGX_NPOT_BAND_AUTO)
      knob = SGX_NPOT_BAND_DEFAULT;
   if (knob != SGX_NPOT_BAND_AUTO)
      return knob;
   return nw->mip != SGX_NPOT_WRAP_MIP_NONE ? SGX_NPOT_BAND_HW : SGX_NPOT_BAND_TWO_SIDED;
}

static void
spec_npot_wrap(const struct pipe_sampler_view *v, const struct pipe_sampler_state *ss, unsigned u,
               const struct sgx_draw_knobs *k, struct sgx_usse2_spec *spec)
{
   if (!v || !v->texture || !ss || spec->level_reads[u].levels || (spec->srgb >> u & 1) ||
       sgx_tex544_plane_stride(v->texture) || (spec->zunpack >> u & 1) || spec->inplace[u].size[0] ||
       spec->slices[u].size[0] || (spec->border >> (SGX_BORDER_AXES * u) & SGX_BORDER_AXES_VAL_ALL) ||
       FIELD_GET(SGX544_T1_LAYOUT_MASK, spec->tex[u][1]) != SGX544_T1_LAYOUT_VAL_2D ||
       !sgx544_tex_npot_wrap(v, ss, k->npot_wrap, k->npot_lod, &spec->npot_wrap[u]))
      return;
   /* (GL's clamps of the LOD, not the levels': the filter is picked before the level is clamped to
    * the view's, which sgx_lower_npot_wrap does) */
   spec->npot_wrap[u].lod[0] = ss->lod_bias;
   spec->npot_wrap[u].lod[1] = ss->min_lod;
   spec->npot_wrap[u].lod[2] = MAX2(ss->max_lod, ss->min_lod);
   /* A 2D array's reads take FLAT, not BAND: BAND's reads are in a branch, divergent flow, where
    * lower_tex_array cannot give the 2 x 2's four layers a read each, so each pixel's read has its own
    * layer's state; and the sampler takes a 2 x 2's state from its first covered pixel, so the others
    * read that one's layer (tablet runs of dEQP-GLES3 2d_array.combinations.
    * nearest_mipmap_linear_linear_mirror_repeat and linear_mipmap_linear_linear_repeat_mirror, the
    * lone pixel of the other layer in a 2 x 2 on a layer's edge; the emulator since the `emu-cube` build's
    * smp_state). FLAT has no branch, so the reads get the four layers there; but its sampler read and
    * eight filter reads, four times over, are more dependent reads than a program has
    * (SGX_NPOT_ARRAY_FLAT_READS_MAX), so two axes minified LINEAR_MIPMAP_LINEAR take FULL (its eight;
    * its own filter is off by up to 4 of 255 at a few magnified pixels: a QualityWarning, not a
    * Fail, in linear_mipmap_linear_linear_repeat_mirror on the emulator) */
   if (spec->npot_wrap[u].form == SGX_NPOT_WRAP_FORM_BAND && sgx544_tex_is_array(v->target)) {
      const struct sgx_npot_wrap *nw = &spec->npot_wrap[u];
      const unsigned levels =
         nw->min_linear && nw->mip == SGX_NPOT_WRAP_MIP_LINEAR ? SGX_NPOT_ARRAY_LEVELS : 1u;
      const unsigned reads = (1u + SGX_NPOT_ARRAY_TEXELS * util_bitcount(nw->axes) * levels) *
                             SGX_NPOT_ARRAY_LAYER_READS;

      spec->npot_wrap[u].form = reads <= SGX_NPOT_ARRAY_FLAT_READS_MAX ? SGX_NPOT_WRAP_FORM_FLAT
                                                                       : SGX_NPOT_WRAP_FORM_FULL;
   }
   if (spec->npot_wrap[u].form == SGX_NPOT_WRAP_FORM_BAND) {
      spec->npot_wrap[u].band = npot_band_pick(k->npot_band, &spec->npot_wrap[u]);
      spec->npot_wrap[u].lean = k->npot_lean == SGX_NPOT_LEAN_ON;
   }
}

/* unit u's sampler LOD, when the program has to work it out (lower_lod_ctl) */
static void
spec_lod_ctl(const struct sgx_pipe_shader *so, const struct pipe_sampler_view *v,
             const struct pipe_sampler_state *ss, unsigned u, struct sgx_usse2_spec *spec)
{
   const float top = v->u.tex.last_level - v->u.tex.first_level;

   /* (a 3D texture's slices have their own) */
   if (!ss || u >= SGX_K_LOD_UNITS || !sgx544_tex_reads_mips(v, ss) ||
       (v->target != PIPE_TEXTURE_2D && !sgx544_tex_is_array(v->target) && v->target != PIPE_TEXTURE_CUBE))
      return;
   const bool ofs = so->offset_units >> u & 1;
   const float least = CLAMP(ss->min_lod, 0.0f, top);

   /* (the texture words clamp to the view's last level, and to a MAX_LOD of whole levels) */
   if (!ofs && ss->lod_bias == 0.0f && ss->min_lod <= 0.0f && !spec->level_reads[u].levels &&
       (ss->max_lod >= top ||
        (sgx544_tex_max_lod_fits(v, ss) && !BITSET_TEST(so->nir->info.textures_used_by_txf, u))))
      return;
   spec->lod_ctl |= BITFIELD_BIT(u);
   if (ofs) {
      spec->ofs |= BITFIELD_BIT(u);
      if (ss->min_mip_filter == PIPE_TEX_MIPFILTER_LINEAR)
         spec->ofs_lin |= BITFIELD_BIT(u);
   }
   spec->lod[u][0] = ss->lod_bias;
   spec->lod[u][1] = least;
   spec->lod[u][2] = CLAMP(ss->max_lod, least, top);
}

/* the 3D textures of a USSE2 program's draw (one that can't be sampled is left out, and the
 * draw refused: sgx544_stage_unit_words) */
static void
sgx544_slices(const struct sgx_context *ctx, const struct sgx_pipe_shader *so,
              struct sgx_usse2_spec *spec)
{
   const bool vs = so->nir->info.stage == MESA_SHADER_VERTEX;
   unsigned unit;

   BITSET_FOREACH_SET (unit, so->nir->info.textures_used, SGX_SPEC_TEX_UNITS) {
      const struct pipe_sampler_view *v = (vs ? ctx->vs_views : ctx->views)[unit];
      const struct pipe_sampler_state *ss = (vs ? ctx->vs_samplers : ctx->samplers)[unit];
      struct sgx_slices s;

      if (v && v->texture && ss && v->target == PIPE_TEXTURE_3D &&
          sgx_tex544_slices(v->texture, &s) &&
          sgx544_tex_slice_state(ss, v->u.tex.first_level, v->u.tex.last_level, &s))
         spec->slices[unit] = s;
   }
}

/* SGX_DEBUG=specpatch: compile the program twice with probe values of t->sig, its words
 * captured, and keep the template they agree on (sgx_spec_patch.h); the shader is left as it
 * was.  The signature's classes and equality groups decide the probes, so every value set
 * with that signature has the same shape with its literals in the same words. */
static void
spec_patch_build_for(struct sgx_context *ctx, struct sgx_pipe_shader *so,
                     const struct sgx_usse2_spec *spec, const struct sgx_varyings *fs_vary,
                     struct sgx_spec_patch *t)
{
   const unsigned n = t->sig.n_values;
   struct sgx_usse2_capture cap[SGX_SPEC_PROBES];
   struct sgx_spec_probe probes[SGX_SPEC_PROBES];
   uint32_t *vals = malloc(SGX_SPEC_PROBES * MAX2(n, 1) * sizeof(*vals));
   struct sgx_pipe_shader saved = *so;
   struct sgx_varyings saved_vary;
   const char *why = "no memory";
   bool probes_ok = vals != NULL;

   memset(cap, 0, sizeof(cap));
   memset(probes, 0, sizeof(probes));
   if (so->vary)
      saved_vary = *so->vary;
   /* a template of moving values: probe B first, then probe A made the program as well as
    * captured, so that the program has the template's shape (and the draw's values are patched
    * in) without a third compile; SGX_DEBUG=nospecdyn: neither probe kept */
   const bool keep_a = sgx_spec_signature_has_dyn(&t->sig);

   for (unsigned pi = 0; vals && pi < SGX_SPEC_PROBES; pi++) {
      const unsigned p = !keep_a ? pi : pi == 0 ? SGX_SPEC_PROBE_B : SGX_SPEC_PROBE_A;
      const bool keep = keep_a && p == SGX_SPEC_PROBE_A;
      uint32_t *v = vals + p * MAX2(n, 1);

      if (!sgx_spec_probe_values(&t->sig, p, v)) {
         probes_ok = false;
         break;
      }
      ctx->usse2_spec = *spec;
      ctx->usse2_spec.values = v;
      ctx->usse2_spec.n_values = n;
      ctx->usse2_capture = &cap[p];
      cap[p].keep = keep;
      uint64_t t0 = os_time_get_nano();
      bool ok = compile_shader(ctx, so, so->nir, fs_vary, spec->srgb, 0, spec->swz,
                               spec->not_bgra, NULL, spec->points, 0, NULL, 0, 0, 0, 0, false,
                               false);
      ctx->usse2_capture = NULL;
      memset(&ctx->usse2_spec, 0, sizeof(ctx->usse2_spec));
      ctx->stats.spec_probes++;
      ctx->stats.spec_probe_ns += os_time_get_nano() - t0;
      ctx->stats.spec_adopts += keep;
      /* the shader as it was: a compile writes its varyings and inputs (the same for every
       * set of values) and may make its varyings; a kept probe's program is the shader's now
       * (the draw's values patched in by the caller, or a compile for them if no template) */
      if (!keep || !ok || !cap[p].valid) {
         if (!saved.vary && so->vary)
            FREE(so->vary);
         *so = saved;
         if (so->vary)
            *so->vary = saved_vary;
      }
      probes[p] = (struct sgx_spec_probe){
         .values = v, .n_values = n,
         .code = ok && cap[p].valid ? cap[p].code : NULL, .n_code = cap[p].n_code,
         .shape = cap[p].shape,
      };
      if (!ok || !cap[p].valid)
         probes_ok = false;
   }
   if (probes_ok && sgx_spec_patch_build(probes, t, &why)) {
      t->n_out = cap[SGX_SPEC_PROBE_A].n_out;
      t->phase1 = cap[SGX_SPEC_PROBE_A].phase1;
      t->shape = cap[SGX_SPEC_PROBE_A].shape;
   } else {
      sgx_spec_patch_clear(t);
      if (!probes_ok)
         why = "a probe compile failed or its values could not be generated";
   }
   SGX_DBG(DRAW, "SGX544: %s program: %s\n", so->prog.vertex ? "vertex" : "pixel",
           t->ok ? "new uniform values are patched in" : why);
   if (!t->ok && !(sgx_drv_debug & SGX_DEBUG_DRAW))
      fprintf(stderr, "sgx: SGX544: a %s program is compiled again for each change of its "
                      "uniform values: %s\n", so->prog.vertex ? "vertex" : "pixel", why);
   for (unsigned p = 0; p < SGX_SPEC_PROBES; p++)
      free(cap[p].code);
   free(vals);
}

/* upload a program's words in place of its current program */
static bool
spec_patch_upload_words(struct sgx_context *ctx, struct sgx_pipe_shader *so,
                        const uint64_t *code, unsigned n_code, unsigned n_out, unsigned phase1)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);

   simple_mtx_lock(&screen->lock);
   /* (a render in flight may still run the old program: freed after it) */
   sgxws_code_free(ctx->hw, so->prog.code);
   so->prog.code = sgxws_upload_usse2(ctx->hw, so->prog.vertex, code, n_code, n_out, phase1,
                                      &so->prog.code_fprint);
   simple_mtx_unlock(&screen->lock);
   so->kind = so->prog.code ? SGX_SHADER_COMPILED : SGX_SHADER_UNSUPPORTED;
   so->words_stale = false;
   return so->prog.code != 0;
}

/* SGX_DEBUG=specpatchcheck: the program compiled again for spec, its words compared with the patched
 * ones (n_code of them at code, of the program shape shape). False, reported and counted: they differ */
static bool
spec_patch_check(struct sgx_context *ctx, struct sgx_pipe_shader *so,
                 const struct sgx_usse2_spec *spec, const struct sgx_varyings *fs_vary,
                 const uint64_t *code, unsigned n_code, uint64_t shape)
{
   struct sgx_usse2_capture cap = {0};
   struct sgx_pipe_shader saved = *so;
   struct sgx_varyings saved_vary;
   bool have_vary = so->vary != NULL;

   if (have_vary)
      saved_vary = *so->vary;
   ctx->usse2_spec = *spec;
   ctx->usse2_capture = &cap;
   bool ok = compile_shader(ctx, so, so->nir, fs_vary, spec->srgb, 0, spec->swz, spec->not_bgra,
                            NULL, spec->points, 0, NULL, 0, 0, 0, 0, false, false);
   ctx->usse2_capture = NULL;
   memset(&ctx->usse2_spec, 0, sizeof(ctx->usse2_spec));
   ctx->stats.spec_probes++;
   if (!saved.vary && so->vary)
      FREE(so->vary);
   *so = saved;
   if (so->vary)
      *so->vary = saved_vary;
   bool same = ok && cap.valid && cap.n_code == n_code && cap.shape == shape &&
               memcmp(cap.code, code, n_code * sizeof(*code)) == 0;

   if (!same) {
      ctx->stats.spec_check_fails++;
      fprintf(stderr, "sgx: SGX544: specpatchcheck: a %s program's patched words differ "
                      "from a fresh compile (%u against %u words)\n",
              so->prog.vertex ? "vertex" : "pixel", n_code, cap.n_code);
   }
   free(cap.code);
   return same;
}

/* the program's kept words, new texture addresses written in them (spec_rebase_textures), uploaded
 * in place of the program */
static bool
tex_bases_upload(struct sgx_context *ctx, struct sgx_pipe_shader *so,
                 const struct sgx_usse2_spec *spec, const struct sgx_varyings *fs_vary)
{
   const uint64_t t0 = ctx->stats.on ? os_time_get_nano() : 0;

   if ((sgx_drv_debug2 & SGX_DEBUG2_SPEC_PATCH_CHECK) &&
       !spec_patch_check(ctx, so, spec, fs_vary, so->words544, so->n_words544, so->spec.shape))
      return false;
   if (!spec_patch_upload_words(ctx, so, so->words544, so->n_words544, so->words_n_out,
                                so->phase1_544))
      return false;
   ctx->stats.base_patches++;
   if (ctx->stats.on)
      ctx->stats.base_patch_ns += os_time_get_nano() - t0;
   return true;
}

/* the template's program for the values in cb, uploaded in place of the program; with
 * SGX_DEBUG=specpatchcheck, compile the program again for those values and compare the words
 * (a mismatch is reported, counted, and leaves the compile path to make the program) */
static bool
spec_patch_apply(struct sgx_context *ctx, struct sgx_pipe_shader *so,
                 const struct sgx_usse2_spec *spec, const struct sgx_varyings *fs_vary,
                 const struct sgx_spec_patch *t, const uint32_t *cb, bool check)
{
   uint64_t *code = malloc(MAX2(t->n_code, 1) * sizeof(*code));

   if (!code)
      return false;
   sgx_spec_patch_apply(t, cb, code);
   /* the texture addresses: the template's are those of the draw it was made for, the program's kept
    * words have this draw's (one shape: the same words hold them) */
   for (unsigned k = 0; so->words544 && k < so->n_tex_base; k++)
      code[so->tex_base[k].word] = so->words544[so->tex_base[k].word];
   /* (a moving component at a special constant: a compile for the values folds it, and its
    * words are not the template's, which are right for it as for any other value) */
   for (unsigned k = 0; check && k < t->sig.n_values; k++)
      check = t->sig.comp[k].cls != SGX_SPEC_CLASS_DYN || !sgx_spec_value_exact(cb[k]);
   if (check && !spec_patch_check(ctx, so, spec, fs_vary, code, t->n_code, t->shape)) {
      free(code);
      return false;
   }
   bool up = spec_patch_upload_words(ctx, so, code, t->n_code, t->n_out, t->phase1);

   if (up && so->words544)
      memcpy(so->words544, code, t->n_code * sizeof(*code));

   free(code);
   return up;
}


/* Mark the uniform components whose values differ from those the program holds (its key's first
 * u dwords) as moving (so->spec.dyn), and make each moving one its own value for the compiler
 * (distinct[k]): a moving component's template is built from probes of both signs, and the
 * program is made for it alone (spec_patch_adopt). */
static void
spec_dyn_mark(struct sgx_pipe_shader *so, const uint32_t *cb, unsigned u, uint8_t *distinct)
{
   if (so->spec.n_dyn != u) {
      free(so->spec.dyn);
      so->spec.dyn = calloc(MAX2(u, 1), 1);
      so->spec.n_dyn = so->spec.dyn ? u : 0;
   }
   for (unsigned k = 0; k < so->spec.n_dyn; k++) {
      if (so->spec.key[k] != cb[k])
         so->spec.dyn[k] = 1;
      if (so->spec.dyn[k])
         distinct[k] = 1;
   }
}

/* A template of moving values whose program is not of the program's shape (the program was
 * made for values of which some were special constants, a multiply by 1.0 folded away, or of
 * other signs): the program made for the template's probe A values, so that its shape is the
 * template's and the draw's values can be patched in, now and while they keep moving.  False if
 * the compile failed or gave another shape (the program then holds probe values, and is made
 * again for the draw's). */
static bool
spec_patch_adopt(struct sgx_context *ctx, struct sgx_pipe_shader *so,
                 const struct sgx_usse2_spec *spec, const struct sgx_varyings *fs_vary,
                 const struct sgx_spec_patch *t)
{
   const unsigned n = t->sig.n_values;
   uint32_t *v = malloc(MAX2(n, 1) * sizeof(*v));
   uint64_t t0 = os_time_get_nano();
   bool ok;

   if (!v || !sgx_spec_probe_values(&t->sig, SGX_SPEC_PROBE_A, v)) {
      free(v);
      return false;
   }
   ctx->usse2_spec = *spec;
   ctx->usse2_spec.values = v;
   ctx->usse2_spec.n_values = n;
   ok = compile_shader(ctx, so, so->nir, fs_vary, spec->srgb, 0, spec->swz, spec->not_bgra, NULL,
                       spec->points, 0, NULL, 0, 0, 0, 0, false, false);
   memset(&ctx->usse2_spec, 0, sizeof(ctx->usse2_spec));
   ctx->stats.spec_compiles++;
   ctx->stats.spec_adopts++;
   ctx->stats.spec_compile_ns += os_time_get_nano() - t0;
   free(v);
   SGX_DBG(DRAW, "SGX544: %s program made for a template of moving values: %s\n",
           so->prog.vertex ? "vertex" : "pixel",
           !ok ? "the compile failed" : so->spec.shape == t->shape ? "patched from now on"
                                                                   : "another shape");
   return ok && so->kind == SGX_SHADER_COMPILED && so->spec.shape == t->shape;
}
/* SGX_SPEC_SIG_LOG=1: each new value signature a program builds a template for, against its
 * most recently used one: the components whose class changed (a sign alone, or another class)
 * and those whose magnitude group changed, the first few named */
DEBUG_GET_ONCE_BOOL_OPTION(spec_sig_log, "SGX_SPEC_SIG_LOG", false)
#define SPEC_SIG_LOG_NAMED_MAX 12u

/* the first component of each component's magnitude group */
static void
spec_sig_group_firsts(const struct sgx_spec_signature *sig, uint16_t *first)
{
   for (unsigned k = 0; k < sig->n_values; k++) {
      first[k] = (uint16_t)k;
      for (unsigned j = 0; j < k; j++)
         if (sig->comp[j].group == sig->comp[k].group) {
            first[k] = (uint16_t)j;
            break;
         }
   }
}

static void
spec_sig_log_new(const struct sgx_pipe_shader *so, const struct sgx_spec_signature *sig)
{
   const struct sgx_spec_patch *prev = NULL;
   char named[256] = "";
   size_t len = 0;
   unsigned signs = 0, classes = 0, groups = 0, logged = 0;

   for (unsigned i = 0; i < SGX_SPEC_MAX_TEMPLATES; i++) {
      const struct sgx_spec_patch *e = &so->spec_patch.entries[i];

      if (e->present && e->sig.n_values == sig->n_values && (!prev || e->last_use > prev->last_use))
         prev = e;
   }
   if (!prev || !sig->n_values) {
      fprintf(stderr, "sgx: specsig: %s program: first signature, %u components, %u groups\n",
              so->prog.vertex ? "vertex" : "pixel", sig->n_values, sig->n_groups);
      return;
   }
   uint16_t *fa = malloc(2 * sig->n_values * sizeof(*fa));

   if (!fa)
      return;
   uint16_t *fb = fa + sig->n_values;

   spec_sig_group_firsts(&prev->sig, fa);
   spec_sig_group_firsts(sig, fb);
   for (unsigned k = 0; k < sig->n_values; k++) {
      uint8_t ca = prev->sig.comp[k].cls, cb = sig->comp[k].cls;
      bool sign_only = (ca == SGX_SPEC_CLASS_GENERIC_POS && cb == SGX_SPEC_CLASS_GENERIC_NEG) ||
                       (ca == SGX_SPEC_CLASS_GENERIC_NEG && cb == SGX_SPEC_CLASS_GENERIC_POS);
      bool group = fa[k] != fb[k];

      signs += ca != cb && sign_only;
      classes += ca != cb && !sign_only;
      groups += group;
      if ((ca != cb || group) && logged < SPEC_SIG_LOG_NAMED_MAX && len < sizeof(named)) {
         len += snprintf(named + len, sizeof(named) - len, " k%u:%u>%u/g%u>%u", k, ca, cb, fa[k],
                         fb[k]);
         logged++;
      }
   }
   free(fa);
   fprintf(stderr, "sgx: specsig: %s program: new signature, %u components: %u sign flips, "
                   "%u other class changes, %u group changes:%s\n",
           so->prog.vertex ? "vertex" : "pixel", sig->n_values, signs, classes, groups, named);
}

/* a pixel program's variant for another shape: the shader as it was created, with no program
 * yet (made by its first specialization) */
static struct sgx_pipe_shader *
spec_variant_new(const struct sgx_pipe_shader *so)
{
   struct sgx_pipe_shader *v = MALLOC_STRUCT(sgx_pipe_shader);

   if (!v)
      return NULL;
   *v = *so;
   v->spec_memo = NULL;
   v->kind = SGX_SHADER_UNSUPPORTED;
   memset(&v->prog, 0, sizeof(v->prog));
   v->code = v->code1 = NULL;
   v->n_code = v->n_code1 = 0;
   v->hoist544 = NULL;
   v->n_hoist544 = 0;
   v->words544 = NULL;
   v->words_stale = false;
   v->tex_base_units = 0;
   v->n_tex_base = 0;
   v->vary = NULL;
   v->ht_nir = NULL;
   v->ht_dvs = NULL;
   v->n_variants = v->next_variant = 0;
   memset(v->variants_vs, 0, sizeof(v->variants_vs));
   v->next_variant_vs = 0;
   memset(v->variants_srgb, 0, sizeof(v->variants_srgb));
   v->next_variant_srgb = 0;
   memset(v->spec_variants, 0, sizeof(v->spec_variants));
   v->next_spec_variant = 0;
   memset(&v->spec, 0, sizeof(v->spec));
   memset(&v->spec_patch, 0, sizeof(v->spec_patch));
   return v;
}

/* the pixel program to specialize for a draw of shape shape_hash: so itself while it has no shape
 * or has that one, else its variant of that shape, made in the next slot (the oldest one
 * forgotten) when it has none; NULL if one can't be made */
static struct sgx_pipe_shader *
spec_variant_for(struct sgx_context *ctx, struct sgx_pipe_shader *so, uint64_t shape_hash)
{
   if (!so->spec.shape_known || so->spec.shape_hash == shape_hash)
      return so;
   for (unsigned k = 0; k < SGX_SPEC_SHAPE_VARIANTS_MAX; k++) {
      struct sgx_pipe_shader *v = so->spec_variants[k];

      if (v && (!v->spec.shape_known || v->spec.shape_hash == shape_hash))
         return v;
   }
   struct sgx_pipe_shader **slot =
      &so->spec_variants[so->next_spec_variant++ % SGX_SPEC_SHAPE_VARIANTS_MAX];

   destroy_variant(ctx, *slot);
   *slot = spec_variant_new(so);
   if (*slot)
      ctx->stats.spec_variants++;
   return *slot;
}

/* whether the draw may write the stencil buffer, and that or the depth buffer */
static bool
draw544_writes_stencil(const struct sgx_context *ctx)
{
   const struct pipe_stencil_state *s = ctx->dsa ? ctx->dsa->base.stencil : NULL;

   return ctx->framebuffer.zsbuf.texture && s && s[0].enabled && (s[0].writemask || s[1].writemask);
}

static bool
draw544_writes_zs(const struct sgx_context *ctx)
{
   return draw544_writes_stencil(ctx) ||
          (ctx->framebuffer.zsbuf.texture && ctx->dsa && ctx->dsa->base.depth_enabled &&
           ctx->dsa->base.depth_writemask);
}

/* whether the draw is clipped at z = 0 by its pixel program (add_halfz_distance) */
static bool
draw544_halfz(const struct sgx_context *ctx)
{
   return sgx_usse2_discard_on() && ctx->rasterizer && ctx->rasterizer->base.clip_halfz &&
          ctx->rasterizer->base.depth_clip_near && ctx->vs && ctx->vs->nir &&
          !(ctx->vs->nir->info.outputs_written &
            BITFIELD64_BIT(VARYING_SLOT_CLIP_DIST0 + SGX_HALFZ_CLIP_SET));
}

/* A program whose integers run as floats is to pack a target's texel, which takes integers: they are
 * integers from now on. Its int and bool uniforms' words change with that, so what was made of them
 * is made again */
static void
integers_native(struct sgx_context *ctx, struct sgx_pipe_shader *so)
{
   const bool words = so->n_int_words544 > 0;

   for (unsigned k = 0; k <= SGX_SPEC_SHAPE_VARIANTS_MAX; k++) {
      struct sgx_pipe_shader *v = k ? so->spec_variants[k - 1] : so;

      if (!v)
         continue;
      usse2_settle_ints(ctx->base.screen, v, false);
      if (words) {
         v->spec.n_key = 0;
         sgx_spec_patch_cache_free(&v->spec_patch);
      }
   }
}

/* The unit a pixel program that blends the red and green word of an RGBA16F target by the tile's alpha
 * reads it at, + 1: the word of blue and alpha is another pass's, the draw's last, so its plane holds
 * the alpha the draws before left. Its texture words go into spec. 0: not needed, or no unit free */
static unsigned
packed_alpha_unit(struct sgx_context *ctx, const struct sgx_pipe_shader *so, struct sgx_usse2_spec *spec)
{
   const struct pipe_surface *cb = sgx_cbuf(ctx);
   const struct sgx2_blend *bl = &spec->blend;
   const uint32_t by_alpha = BITFIELD_BIT(SGX2_BLEND_FACTOR_DST_ALPHA) |
                             BITFIELD_BIT(SGX2_BLEND_FACTOR_ONE_MINUS_DST_ALPHA) |
                             BITFIELD_BIT(SGX2_BLEND_FACTOR_SRC_ALPHA_SATURATE);
   const unsigned unit = ffs(~so->nir->info.textures_used[0] & BITFIELD_MASK(SGX_SPEC_TEX_UNITS));
   struct sgx_resource *res = sgx_resource(cb->texture);

   if (cb->format != PIPE_FORMAT_R16G16B16A16_FLOAT || ctx->rt_plane || !unit ||
       !((BITFIELD_BIT(bl->rgb_src) | BITFIELD_BIT(bl->rgb_dst)) & by_alpha))
      return 0;
   /* (the rows the passes render into, as sgx_resource_target has them) */
   if (!sgx_tex544_rows_need(sgx_screen(ctx->base.screen), res) || !sgxws_bo_valid(&res->bo))
      return 0;
   const unsigned w = u_minify(cb->texture->width0, cb->level), h = u_minify(cb->texture->height0, cb->level);

   if (!sgx544_tex_target_words(PIPE_FORMAT_R16G16_FLOAT, w, h,
                                res->bo.va + sgx_tex_offset(cb->texture, cb->level, cb->first_layer) +
                                   sgx_tex_plane_stride(cb->texture),
                                sgx_tex_target_pitch(cb->texture, w, h), spec->tex[unit - 1]))
      return 0;
   spec->rt_size[0] = w;
   spec->rt_size[1] = h;
   spec->tex_mask |= BITFIELD_BIT(unit - 1);
   return unit;
}

/* whether a program samples a texture of more than one plane: it makes the second one's state words itself,
 * from the first's address, in integers (as floats they lost their low bits, and the read faulted) */
static bool
reads_planes(struct pipe_sampler_view *const *views, const struct sgx_pipe_shader *so)
{
   u_foreach_bit (u, so->nir->info.textures_used[0] & BITFIELD_MASK(SGX_SPEC_TEX_UNITS))
      if (views[u] && views[u]->texture && views[u]->target != PIPE_BUFFER &&
          sgx_tex544_plane_stride(views[u]->texture))
         return true;
   return false;
}

/* what a program is specialized for besides the uniform values, from the draw's state: the blend
 * epilogue, the render target's packing, clip planes, stipples, coverage, the point and line state
 * and every unit's texture words and flags (the shape, spec_shape_hash, and the key, spec_key) */
static void
spec_gather(struct sgx_context *ctx, struct sgx_pipe_shader *so, mesa_shader_stage stage,
            struct sgx_usse2_spec *sp)
{
   if (stage == MESA_SHADER_FRAGMENT) {
      sgx544_blend_options(ctx, &sp->blend);
      sp->rt_pack = sgx544_rt_pack(ctx);
      if (sgx544_rt_pack_packing(sp->rt_pack) && sp->blend.enable) {
         memcpy(sp->rt_blend_color, ctx->blend_color.color, sizeof(sp->rt_blend_color));
         sp->rt_alpha_unit = packed_alpha_unit(ctx, so, sp);
      }
      sp->rt_srgb = sgx_cbuf(ctx)->texture && util_format_is_srgb(sgx_cbuf(ctx)->format);
      if (ctx->vs && ctx->vs->nir && so->nir) {
         if (so->vsu_vs_id != ctx->vs->id) {
            so->vsu_vs_id = ctx->vs->id;
            so->vsu_ok = sgx_nir_vs_has_fs_uniforms(ctx->vs->nir, so->nir);
         }
         sp->vs_uniforms = so->vsu_ok && usse2_vsum_uniforms_on();
      }
      if (ctx->rasterizer && ctx->vs && ctx->vs->nir)
         for (unsigned h = 0; h < SGX_CLIP_SETS; h++)
            if (ctx->vs->nir->info.outputs_written & BITFIELD64_BIT(VARYING_SLOT_CLIP_DIST0 + h))
               sp->clip_planes |= ctx->rasterizer->base.clip_plane_enable &
                                   BITFIELD_RANGE(h * SGX_CLIP_SET_PLANES, SGX_CLIP_SET_PLANES);
      if (draw544_halfz(ctx))
         sp->clip_planes |= SGX_HALFZ_CLIP_FLAG;
      /* a stipple needs the discard; without it the polygon is drawn whole */
      if (ctx->rasterizer && ctx->rasterizer->base.poly_stipple_enable && ctx->stipple &&
          ctx->prim544 == SGXWS_TRIANGLES && sgx_usse2_discard_on()) {
         sp->stipple = ctx->stipple->id;
         sp->stipple_rows = ctx->stipple->rows;
      }
      /* a 4x target's sample coverage and alpha to coverage, on triangles: a discarding program's
       * lines and points are not drawn (sgx_draw544_vbo), so theirs stay whole */
      if (sgx_frame_samples(ctx) > 1 && sgx_usse2_discard_on() && ctx->prim544 == SGXWS_TRIANGLES) {
         const uint8_t mask = ctx->sample_mask & SGX_COVERAGE_MASK;
         const bool alpha = ctx->blend && ctx->blend->base.alpha_to_coverage;

         if (mask != SGX_COVERAGE_MASK || alpha)
            sp->coverage = SGX_COVERAGE_ON_FLAG | mask | (alpha ? SGX_COVERAGE_ALPHA_FLAG : 0);
      }
      if (ctx->prim544 == SGXWS_LINES && ctx->rasterizer &&
          ctx->rasterizer->base.line_stipple_enable && sgx_usse2_discard_on()) {
         const struct pipe_rasterizer_state *rs = &ctx->rasterizer->base;

         if (rs->line_stipple_pattern != SGX_LINE_STIPPLE_PATTERN_MASK)
            sp->line_stipple = FIELD_PREP(SGX_LINE_STIPPLE_PATTERN_MASK, rs->line_stipple_pattern) |
                                FIELD_PREP(SGX_LINE_STIPPLE_FACTOR_MASK, rs->line_stipple_factor + 1);
      }
      const bool discards = so->nir->info.fs.uses_discard || sp->clip_planes || sp->stipple ||
                            sp->coverage || sp->line_stipple;

      if (ctx->prim544 == SGXWS_TRIANGLES) {
         sp->discard_keeps_tile = sp->blend.enable && discards && !draw544_writes_zs(ctx) &&
                                   !(ctx->occlusion && !ctx->queries_off);
      } else if (discards && sgx_usse2_discard_on() && !draw544_writes_stencil(ctx)) {
         /* no discarding program draws lines or points (sgx_draw544_vbo): theirs put the tile's
          * color back, through a blend epilogue that otherwise replaces it */
         sp->discard_keeps_tile = true;
         if (!sp->blend.enable) {
            sp->blend.enable = true;
            sp->blend.rgb_func = sp->blend.alpha_func = SGX2_BLEND_FUNC_ADD;
            sp->blend.rgb_src = sp->blend.alpha_src = SGX2_BLEND_FACTOR_ONE;
            sp->blend.rgb_dst = sp->blend.alpha_dst = SGX2_BLEND_FACTOR_ZERO;
         }
      }
      if (ctx->prim544 != SGXWS_TRIANGLES && sgx_vary_mem(sgx_screen(ctx->base.screen)->core) &&
          util_bitcount64(so->nir->info.inputs_read) >= SPEC_VARY_MEM_INPUTS_MIN)
         sp->vary_corners = mesa_vertices_per_prim(ctx->prim544 == SGXWS_POINTS ? MESA_PRIM_POINTS
                                                                               : MESA_PRIM_LINES);
      sp->face_invert =
         BITSET_TEST(so->nir->info.system_values_read, SYSTEM_VALUE_FRONT_FACE) &&
         !(ctx->rasterizer && ctx->rasterizer->base.front_ccw);
      if (ctx->prim544 == SGXWS_POINTS && ctx->rasterizer) {
         const struct pipe_rasterizer_state *rs = &ctx->rasterizer->base;
         const uint64_t in = so->nir->info.inputs_read;
         const uint32_t tex_in = (in >> VARYING_SLOT_TEX0) & BITFIELD_MASK(SGX_SPEC_TEXCOORDS);

         sp->point_replace = rs->sprite_coord_enable & tex_in;
         sp->point_lower_left = (sp->point_replace || (in & VARYING_BIT_PNTC)) &&
                                 rs->sprite_coord_mode == PIPE_SPRITE_COORD_LOWER_LEFT;
      }
      sgx544_tex_flags(ctx, so, &sp->srgb, &sp->not_bgra, &sp->tex_float, sp->swz,
                      &sp->zunpack, sp->compare, sp->int_texel);
      sgx544_border(ctx, so, sp);
      sgx544_slices(ctx, so, sp);
      sgx544_depth_reads(ctx, so, sp);
   } else {
      sp->points = ctx->prim544 == SGXWS_POINTS && so->writes_psize;
      sp->point_coord = sp->points && ctx->fs && ctx->fs->point_coord544;
      sp->halfz = draw544_halfz(ctx);
      sp->line_start = ctx->prim544 == SGXWS_LINES && ctx->fs && ctx->fs->line_stipple544;
      for (unsigned k = 0; (sp->point_coord || sp->line_start) && k < 2; k++) {
         sp->point_vp[k] = ctx->viewport.scale[k];
         sp->point_vp[2 + k] = ctx->viewport.translate[k];
      }
      sgx544_tex_flags(ctx, so, &sp->srgb, &sp->not_bgra, &sp->tex_float, sp->swz,
                      &sp->zunpack, sp->compare, sp->int_texel);
      sgx544_slices(ctx, so, sp);
   }

   /* the texture words of the units the shader samples (a dependent read loads them as
    * immediates); a unit with no texture the SGX544 samples has none, and a read of it fails */
   if (stage == MESA_SHADER_FRAGMENT || stage == MESA_SHADER_VERTEX) {
      uint32_t used = so->nir->info.textures_used[0];

      for (unsigned u = 0; u < SGX_SPEC_TEX_UNITS; u++) {
         const struct pipe_sampler_view *v =
            (stage == MESA_SHADER_VERTEX ? ctx->vs_views : ctx->views)[u];
         const char *why;

         /* a buffer texture: its format, which the program's texelFetch unpacks (lower_tbo) */
         if ((used >> u & 1) && v && v->texture && v->target == PIPE_BUFFER && sgx_tbo_format(v->format))
            sp->buf_fmt[u] = v->format;
         /* (textureSize asks for no words: a view that has none has its size) */
         if ((used >> u & 1) && v && v->texture && v->target != PIPE_BUFFER) {
            sp->tex_size[u][0] = u_minify(v->texture->width0, v->u.tex.first_level);
            sp->tex_size[u][1] = u_minify(v->texture->height0, v->u.tex.first_level);
            sp->tex_size[u][2] = v->target == PIPE_TEXTURE_3D
                                     ? u_minify(v->texture->depth0, v->u.tex.first_level)
                                     : v->u.tex.last_layer - v->u.tex.first_layer + 1;
            sp->tex_size[u][SGX_SPEC_SIZE_LEVELS] = v->u.tex.last_level - v->u.tex.first_level + 1;
         }
         if ((used >> u & 1) && sgx544_stage_unit_words(ctx, stage, u, sp->tex[u], &why)) {
            sp->tex_mask |= 1u << u;
            const struct pipe_sampler_state *ss =
               (stage == MESA_SHADER_VERTEX ? ctx->vs_samplers : ctx->samplers)[u];

            if (!ctx->knobs.no_level_reads)
               spec_level_reads(v, ss, u, sp);
            if (stage == MESA_SHADER_FRAGMENT)
               spec_npot_wrap(ctx->views[u], ctx->samplers[u], u, &ctx->knobs, sp);
            /* (a unit the program filters across an NPOT wrap works its LOD out there,
             * sgx_lower_npot_wrap, bias and clamps included) */
            if (!sp->npot_wrap[u].axes && !sp->npot_wrap[u].lod_fix)
               spec_lod_ctl(so, v, ss, u, sp);
            if (sgx544_tex_is_array(v->target)) {
               sp->array[u].layers = v->u.tex.last_layer - v->u.tex.first_layer + 1;
               sp->array[u].stride = sgx_tex544_layer_stride(v->texture);
            }
            /* (a 3D texture's pages are read as a 2D array's layers: sgx_lower_slices) */
            struct sgx544_tex_fmt slice_fmt;

            if (sp->slices[u].pages > 1 && sgx544_tex_res_format(v->texture, &slice_fmt)) {
               sp->array[u].layers = sp->slices[u].pages;
               sp->array[u].stride = sgx544_tex_slices_page_bytes(&slice_fmt, &sp->slices[u]);
            }
            sp->array[u].plane = sgx_tex544_plane_stride(v->texture);
            if (sgx_seamless_unit(v, ss, u,
                                  ctx->base.screen->shader_caps[stage].integers &&
                                     !so->float_ints544,
                                  &sp->seam_filt[u]))
               sp->seamless |= BITFIELD_BIT(u);
            if (stage == MESA_SHADER_VERTEX && sgx_es2_mag_unit(ss))
               sp->es2_mag |= BITFIELD_BIT(u);
            /* the dependent read's state words are tried with another T0 or T3 while their
             * form is settled on the hardware (a stock program's dependent state has T3 3e000000
             * and no filter bits in T0; sgx544-a31.md "dependent reads") */
            if (ctx->knobs.dep_any)
               dep_words_probe(&ctx->knobs, sp->tex[u]);
            if (ctx->knobs.tex_probe && stage == MESA_SHADER_FRAGMENT)
               tex_format_probe(&ctx->knobs, sp->tex[u]);
         }
      }
   }
}

/* n words of a and b the same: the keys a draw compares (musl's memcmp compares a byte at a
 * time) */
static inline bool
words_same(const uint32_t *a, const uint32_t *b, unsigned n)
{
   uint32_t d = 0;

   for (unsigned i = 0; i < n; i++)
      d |= a[i] ^ b[i];
   return d == 0;
}

/* usse2_specialize's memo of a program (sgx_pipe_shader.spec_memo): what spec_gather made of the
 * last draw's state, the shape hash and the variant chosen for it, good for the next draw while
 * the context's spec_serial (every bind and set the gather reads, sgx_spec_dirty), its variant
 * counters, the draw's own state (primitive, color buffer pass, depth units read in place, the
 * other stage's program) and what the gather read of each texture are the same. The uniform values
 * are read at every draw, the constant buffers and blocks too. Not kept for a probe's knobs, for
 * depth or shared textures, or for a vertex program's textures, whose words are made only here. */
struct spec_memo_unit {
   const void *view, *sampler, *res;
   uint32_t va, shadow_va, write_gen, render_gen, rendered;
   bool targeted;
};

struct sgx_spec_memo {
   bool valid;
   uint32_t serial, fs_gen, vs_gen, env_gen;
   const void *vs, *fs;
   uint32_t inplace_units;
   uint8_t prim, rt_index, rt_plane;
   struct spec_memo_unit unit[SGX_SPEC_TEX_UNITS];
   uint64_t shape_hash;
   struct sgx_pipe_shader *chosen;
   struct sgx_usse2_spec spec;
};

/* SGX_SPEC_MEMO=0: the gather made again at every draw, as before */
#define SGX_SPEC_MEMO_ENV "SGX_SPEC_MEMO"

static bool
spec_memo_on(void)
{
   static int on = -1;

   if (on < 0) {
      const char *e = getenv(SGX_SPEC_MEMO_ENV);

      on = !e || atoi(e) != 0;
   }
   return on;
}

/* the units the gather reads, or false when the memo is not kept for them */
static bool
spec_memo_units(const struct sgx_context *ctx, const struct sgx_pipe_shader *so,
                mesa_shader_stage stage, uint32_t *units)
{
   const uint32_t used = so->nir->info.textures_used[0];

   *units = used & BITFIELD_MASK(SGX_SPEC_TEX_UNITS);
   if (ctx->knobs.dep_any || ctx->knobs.tex_probe || (used & ~BITFIELD_MASK(SGX_SPEC_TEX_UNITS)) ||
       (stage == MESA_SHADER_VERTEX && used) || (stage == MESA_SHADER_FRAGMENT && ctx->inplace_units))
      return false;
   u_foreach_bit (u, *units) {
      const struct pipe_sampler_view *v = ctx->views[u];
      const struct sgx_resource *res = v && v->texture ? sgx_resource(v->texture) : NULL;

      if (res && (res->shared || res->wrapped || util_format_is_depth_or_stencil(v->texture->format)))
         return false;
   }
   return true;
}

static void
spec_memo_unit_of(const struct sgx_context *ctx, unsigned u, struct spec_memo_unit *mu)
{
   const struct pipe_sampler_view *v = ctx->views[u];
   const struct sgx_resource *res = v && v->texture ? sgx_resource(v->texture) : NULL;

   memset(mu, 0, sizeof(*mu));
   mu->view = v;
   mu->sampler = ctx->samplers[u];
   if (!res)
      return;
   mu->res = res;
   mu->va = res->bo.va;
   mu->shadow_va = res->shadow544.va;
   mu->write_gen = res->write_gen544;
   mu->render_gen = res->render_gen544;
   mu->rendered = res->rendered;
   mu->targeted = res->targeted;
}

static bool
spec_memo_same_draw(const struct sgx_context *ctx, const struct sgx_spec_memo *m)
{
   return m->serial == ctx->spec_serial && m->fs_gen == ctx->fs_gen && m->vs_gen == ctx->vs_gen &&
          m->env_gen == sgx_usse2_env_gen && m->vs == ctx->vs && m->fs == ctx->fs &&
          m->inplace_units == ctx->inplace_units && m->prim == ctx->prim544 &&
          m->rt_index == ctx->rt_index && m->rt_plane == ctx->rt_plane;
}

static bool
spec_memo_hit(const struct sgx_context *ctx, const struct sgx_pipe_shader *so, mesa_shader_stage stage)
{
   const struct sgx_spec_memo *m = so->spec_memo;
   uint32_t units;

   if (!m || !m->valid || !spec_memo_same_draw(ctx, m) || !spec_memo_units(ctx, so, stage, &units))
      return false;
   u_foreach_bit (u, units) {
      struct spec_memo_unit now;

      spec_memo_unit_of(ctx, u, &now);
      if (!words_same((const uint32_t *)&now, (const uint32_t *)&m->unit[u], sizeof(now) / 4))
         return false;
   }
   return true;
}

/* after the gather (whose texture catch-ups and copies the units' state is read after) */
static void
spec_memo_take(struct sgx_context *ctx, struct sgx_pipe_shader *so, mesa_shader_stage stage,
               const struct sgx_usse2_spec *spec, uint64_t shape_hash, struct sgx_pipe_shader *chosen)
{
   uint32_t units;

   if (!spec_memo_on() || !spec_memo_units(ctx, so, stage, &units))
      return;
   if (!so->spec_memo && !(so->spec_memo = calloc(1, sizeof(*so->spec_memo))))
      return;
   struct sgx_spec_memo *m = so->spec_memo;

   m->serial = ctx->spec_serial;
   m->fs_gen = ctx->fs_gen;
   m->vs_gen = ctx->vs_gen;
   m->env_gen = sgx_usse2_env_gen;
   m->vs = ctx->vs;
   m->fs = ctx->fs;
   m->inplace_units = ctx->inplace_units;
   m->prim = ctx->prim544;
   m->rt_index = ctx->rt_index;
   m->rt_plane = ctx->rt_plane;
   memset(m->unit, 0, sizeof(m->unit));
   u_foreach_bit (u, units)
      spec_memo_unit_of(ctx, u, &m->unit[u]);
   m->shape_hash = shape_hash;
   m->chosen = chosen;
   m->spec = *spec;
   m->spec.values = NULL;
   m->spec.uniform_distinct = NULL;
   m->valid = true;
}

/* sgx_usse2_specialize, and with chosen (a pixel program) the variant of so for the draw's shape,
 * which it specializes, in *chosen */
static bool
usse2_specialize(struct sgx_context *ctx, struct sgx_pipe_shader *so,
                 struct sgx_pipe_shader **chosen)
{
   const mesa_shader_stage stage = so->nir->info.stage;
   unsigned avail;

   if (so->float_ints544 &&
       ((stage == MESA_SHADER_FRAGMENT && sgx544_rt_pack_packing(sgx544_rt_pack(ctx))) ||
        reads_planes(stage == MESA_SHADER_VERTEX ? ctx->vs_views : ctx->views, so)))
      integers_native(ctx, so);
   /* (st's words with the uniform arrays in memory, or as usse2_constants makes them: blocks or
    * integers as floats; the two are not made for one program together) */
   const uint32_t *cb = so->umem ? sgx_umem_constants(ctx, so, &avail) : usse2_constants(ctx, so, &avail);

   if (so->umem && !cb) {
      SGX_DBG(DRAW, "SGX544: no memory for a program's uniform arrays\n");
      return false;
   }
   uint32_t key[SGX_MAX_CONST_K + SGX_SPEC_TEX_UNITS * (1 + SGX_SPEC_TEX_WORDS) +
                 SGX_SPEC_BLEND_WORDS + SGX_SPEC_FLAG_WORDS + SGX_SPEC_SWZ_WORDS +
                 SGX_SPEC_DEPTH_WORDS + SGX_SPEC_INT_WORDS + SGX_SPEC_BORDER_WORDS + SGX_SPEC_SLICES_WORDS +
                 SGX_SPEC_ARRAYS_WORDS + SGX_SPEC_LEVELS_WORDS + SGX_SPEC_NPOTS_WORDS +
                 SGX_SPEC_SIZES_WORDS + SGX_SPEC_LODS_WORDS + SGX_SPEC_SEAM_WORDS + SGX_SPEC_PACKED_WORDS +
                  SGX_SPEC_BUF_WORDS];
   unsigned n_key = 0;
   /* the draw's state as spec_gather makes it (4.9 KiB), or the memo's own copy when that
    * serves: then neither is zeroed or copied for the draw */
   struct sgx_usse2_spec gathered;
   struct sgx_usse2_spec *sp = &gathered;
   /* every value but a special constant is its component's own: which of them happen to be
    * equal does not change the program (a value signature leaves that out), and the probes'
    * values, of the same classes, have the same marks */
   uint8_t distinct[SGX_MAX_CONST_K];

   for (unsigned k = 0; k < avail; k++)
      distinct[k] = !sgx_spec_value_exact(cb[k]);

   /* the rest from the draw's state, or from the memo of the last draw when none of it changed
    * (spec_memo_hit) */
   struct sgx_pipe_shader *const bound = so;
   uint64_t shape_hash;

   if (spec_memo_hit(ctx, bound, stage)) {
      struct sgx_spec_memo *m = bound->spec_memo;

      /* (the draw's own fields set again at every hit: what they pointed at is gone) */
      sp = &m->spec;
      sp->values = cb;
      sp->n_values = avail;
      sp->uniform_distinct = cb ? distinct : NULL;
      shape_hash = m->shape_hash;
      if (chosen)
         so = m->chosen;
      sp->no_uniform_fold = so->spec.no_uniform_fold;
      if (chosen)
         *chosen = so;
      ctx->stats.spec_memo_hits++;
   } else {
      if (bound->spec_memo)
         bound->spec_memo->valid = false;
      gathered = (struct sgx_usse2_spec){.values = cb, .n_values = avail, .specialized = true,
                                         .no_uniform_fold = so->spec.no_uniform_fold,
                                         .uniform_distinct = cb ? distinct : NULL};
      spec_gather(ctx, so, stage, sp);
      /* the shape: what the program is made for besides the values (the texture words but the
       * bases, blend state and flags); a pixel program drawn with another shape than its own takes
       * its variant of that shape (spec_variant_for) */
      shape_hash = spec_shape_hash(so, sp);
      if (chosen) {
         so = spec_variant_for(ctx, so, shape_hash);
         if (!so)
            return false;
         sp->no_uniform_fold = so->spec.no_uniform_fold;
         *chosen = so;
      }
      spec_memo_take(ctx, bound, stage, sp, shape_hash, so);
   }
   /* The vertex program is made for the bound fragment program's sets: this
    * draw path takes ctx->vs as it is, and a vertex program with a layout of
    * its own (v_in0..v_in2 in sets 0..2) feeds a fragment program that reads
    * only v_in1 at set 0 the wrong varying. The fragment program is made
    * first (sgx_draw544_vbo). */
   const struct sgx_varyings *fs_vary =
      stage == MESA_SHADER_VERTEX && ctx->fs && ctx->fs->kind == SGX_SHADER_COMPILED
         ? ctx->fs->vary
         : NULL;
   bool layout_same = !fs_vary || !so->vary ||
                      (same_varyings(so->vary, fs_vary) &&
                       so->vary->point_size == fs_vary->point_size);

   n_key = spec_key(so, sp, cb, avail, key);
   /* a new texture base for a dependent read whose words are in sa: written there, the
    * program kept (its words don't hold the base) */
   if (layout_same && so->kind == SGX_SHADER_COMPILED && so->spec.key && so->spec.n_key == n_key &&
       so->spec.uniform_dwords <= n_key)
      ctx->stats.spec_rebases += spec_rebase_textures(so, key);
   if (layout_same && so->spec.key && so->spec.n_key == n_key &&
       words_same(so->spec.key, key, n_key) &&
       (!so->words_stale || so->kind != SGX_SHADER_COMPILED ||
        tex_bases_upload(ctx, so, sp, fs_vary)))
      return so->kind == SGX_SHADER_COMPILED;

   /* specpatch (the default; SGX_DEBUG=nospecpatch is off): only the uniform values changed,
    * and the program has a template (or a marked non-patchable signature) for their signature */
   unsigned u = so->spec.uniform_dwords;
   bool values_only = layout_same && so->kind == SGX_SHADER_COMPILED && so->spec.key &&
                      so->spec.n_key == n_key && u <= n_key &&
                      words_same(so->spec.key + u, key + u, n_key - u);

   /* a shape whose compile failed (its texture words but the bases, blend state and flags):
    * not compiled again for new uniform values or after a draw of another shape (the compiler
    * refuses a program's shape, which the values don't change; trying again was a failed
    * compile for each draw) */
   const unsigned n_failed = MIN2(so->spec.n_failed_shapes, SGX_SPEC_FAILED_SHAPES_MAX);

   for (unsigned k = 0; layout_same && k < n_failed; k++) {
      if (so->spec.failed_shape[k] == shape_hash) {
         ctx->stats.spec_failed_kept++;
         return false;
      }
   }
   bool patch_on = !(sgx_drv_debug2 & SGX_DEBUG2_NO_SPEC_PATCH) ||
                   (sgx_drv_debug2 & SGX_DEBUG2_SPEC_PATCH_CHECK);

   /* new signatures that their patches don't pay for (two probe compiles each, and a compile
    * when the template's shape is not the program's): compiled from now on, no more probes */
   if (patch_on && values_only && !so->spec.spec_given_up &&
       so->spec.sig_builds >= SGX_SPEC_GIVE_UP_BUILDS &&
       so->spec.sig_patches < so->spec.sig_builds * SGX_SPEC_GIVE_UP_PATCHES_PER_BUILD) {
      so->spec.spec_given_up = true;
      ctx->stats.spec_give_ups++;
      sgx_spec_patch_cache_free(&so->spec_patch);
      fprintf(stderr, "sgx: SGX544: a %s program is compiled again for each change of its uniform "
                      "values: %u value signatures served %u patches\n",
              so->prog.vertex ? "vertex" : "pixel", so->spec.sig_builds, so->spec.sig_patches);
   }

   /* the program folded arithmetic on values that now change: the template is made at once, of
    * probes that keep that arithmetic, and probe A is the program (moving values: spec_patch_build_for),
    * not first a program that keeps it and at the next change the two probes. If it can't be, the
    * program is made again below. SGX_DEBUG=nospecearly: as before */
   const uint32_t tex_read = so->spec.tex_read;
   const bool early = patch_on && values_only && so->spec.uniform_folded &&
                      !so->spec.no_uniform_fold && !so->spec.spec_given_up &&
                      !(sgx_drv_debug2 & (SGX_DEBUG2_NO_SPEC_DYN | SGX_DEBUG2_NO_SPEC_EARLY));

   if (early) {
      so->spec.no_uniform_fold = sp->no_uniform_fold = true;
      ctx->stats.spec_unfolded++;
   }
   if (patch_on && values_only && (early || !so->spec.uniform_folded) && !so->spec.spec_given_up && cb &&
       u > 0 && u <= avail && u <= SGX_SPEC_MAX_VALUES) {
      struct sgx_spec_signature sig;
      const bool dyn_on = !(sgx_drv_debug2 & SGX_DEBUG2_NO_SPEC_DYN);
      /* (a value above gl_PointSize's clamp is one like any other where it can't be one) */
      const bool over_max_dyn = stage == MESA_SHADER_FRAGMENT || !so->writes_psize;

      if (dyn_on)
         spec_dyn_mark(so, cb, u, distinct);
      if (sgx_spec_signature_build_dyn(cb, u, dyn_on ? so->spec.dyn : NULL, over_max_dyn, &sig)) {
         struct sgx_spec_patch *t = sgx_spec_patch_cache_lookup(&so->spec_patch, &sig);

         if (!t) {
            if (debug_get_option_spec_sig_log())
               spec_sig_log_new(so, &sig);
            t = sgx_spec_patch_cache_insert(&so->spec_patch, &sig);
            if (t) {
               spec_patch_build_for(ctx, so, sp, fs_vary, t);
               so->spec.sig_builds++;
            }
         }
         if (t && t->ok && t->n_values <= avail && so->spec.uniform_dwords <= avail) {
            if (t->shape != so->spec.shape)
               SGX_DBG(DRAW, "specpatch: template shape %016" PRIx64 " against program %016" PRIx64 "\n",
                       t->shape, so->spec.shape);
         }
         /* (a template of moving values: the program made for it once, then patched) */
         if (t && t->ok && t->n_values <= avail && so->spec.uniform_dwords <= avail &&
             t->shape != so->spec.shape && sgx_spec_signature_has_dyn(&t->sig))
            spec_patch_adopt(ctx, so, sp, fs_vary, t);
         if (t && t->ok && t->n_values <= avail && so->spec.uniform_dwords <= avail &&
             t->shape == so->spec.shape &&
             /* (early: the key is of what the folded program read) */
             (!early || (!so->spec.uniform_folded && so->spec.uniform_dwords == u &&
                         so->spec.tex_read == tex_read))) {
            /* (the clock only for the stats: a system call each on the A31) */
            uint64_t t0 = ctx->stats.on ? os_time_get_nano() : 0;
            bool check = (sgx_drv_debug2 & SGX_DEBUG2_SPEC_PATCH_CHECK) != 0;

            if (spec_patch_apply(ctx, so, sp, fs_vary, t, cb, check)) {
               memcpy(so->spec.key, key, n_key * sizeof(*key));
               ctx->stats.spec_patches++;
               if (ctx->stats.on)
                  ctx->stats.spec_patch_ns += os_time_get_nano() - t0;
               so->spec.sig_patches++;
               sgx_spec_signature_free(&sig);
               return true;
            }
         }
         sgx_spec_signature_free(&sig);
      }
   }
   /* its values changed alone, but the program folded arithmetic on them: from now on the
    * program does that arithmetic, so its next new values can be patched in */
   if (patch_on && values_only && so->spec.uniform_folded && !so->spec.no_uniform_fold) {
      so->spec.no_uniform_fold = sp->no_uniform_fold = true;
      ctx->stats.spec_unfolded++;
   }

   /* made again, for these values */
   uint64_t t0 = os_time_get_nano();

   ctx->usse2_spec = *sp;
   bool ok = compile_shader(ctx, so, so->nir, fs_vary, sp->srgb, 0, sp->swz, sp->not_bgra,
                            NULL, sp->points, 0, NULL, 0, 0, 0, 0, false, false);
   memset(&ctx->usse2_spec, 0, sizeof(ctx->usse2_spec));
   ctx->stats.spec_compiles++;
   ctx->stats.spec_compile_ns += os_time_get_nano() - t0;
   if (stage == MESA_SHADER_FRAGMENT && (so->nir->info.textures_used[0] & ctx->inplace_units)) {
      ctx->stats.zinplace_programs++;
      ctx->stats.zinplace_program_ns += os_time_get_nano() - t0;
   }
   /* (templates are looked for again at the next change of values alone after a compile for
    * other texture words, blend state or varyings) */
   if (!values_only)
      sgx_spec_patch_cache_free(&so->spec_patch);
   /* (what it reads is known now: the key is of those; a program that failed for want of a
    * texture is tried again only when a unit it samples changes, so it keeps the key of them all) */
   if (!ok)
      so->spec.tex_read = so->nir->info.textures_used[0] & BITFIELD_MASK(SGX_SPEC_TEX_UNITS);
   n_key = spec_key(so, sp, cb, avail, key);
   free(so->spec.key);
   so->spec.key = malloc(MAX2(n_key, 1) * sizeof(*key));
   if (!so->spec.key)
      return false;
   memcpy(so->spec.key, key, n_key * sizeof(*key));
   so->spec.n_key = n_key;
   so->spec.shape_hash = shape_hash;
   so->spec.shape_known = true;
   if (!ok) {
      so->spec.failed_shape[so->spec.n_failed_shapes++ % SGX_SPEC_FAILED_SHAPES_MAX] = shape_hash;
      /* (its last program, of other values, is not drawn for these: the key is theirs now) */
      so->kind = SGX_SHADER_UNSUPPORTED;
   }
   return ok;
}

bool
sgx_usse2_specialize(struct sgx_context *ctx, struct sgx_pipe_shader *so)
{
   return usse2_specialize(ctx, so, NULL);
}

struct sgx_pipe_shader *
sgx_usse2_specialize_fs(struct sgx_context *ctx, struct sgx_pipe_shader *so)
{
   struct sgx_pipe_shader *v = so;

   return usse2_specialize(ctx, so, &v) ? v : NULL;
}

void
sgx_usse2_hoist_values(struct sgx_context *ctx, struct sgx_pipe_shader *so)
{
   if (!so->n_hoist544)
      return;
   unsigned avail;
   /* (a program with uniform arrays in memory takes st's words through them: sgx_umem_constants) */
   const uint32_t *cb = so->umem ? sgx_umem_values(ctx, so, &avail) : usse2_constants(ctx, so, &avail);
   uint32_t vals[SGX_HOIST_NODES_MAX];

   sgx_hoist_eval(so->hoist544, so->n_hoist544, cb, avail, vals);
   for (unsigned k = 0; k < so->prog.n_xsa544; k++)
      if (so->xsa544_node[k] >= 0 && (unsigned)so->xsa544_node[k] < so->n_hoist544)
         so->prog.xsa544[k] = vals[so->xsa544_node[k]];
}

/* A USSE2 shader's first compile. The arrays it reads at an index are in memory (sgx_umem.h), but those its
 * stage keeps as selects (sgx_umem_slots_kept: one vec4 in a vertex program, one or two in a pixel program). A
 * shader that has no program that way is tried with other sizes of them there, and with none.
 * SGX_UNIFORM_MEM says otherwise */
bool
compile_with_arrays(struct sgx_context *ctx, struct sgx_pipe_shader *so)
{
   const int by_size[] = {(int)sgx_umem_slots_kept(so->nir->info.stage == MESA_SHADER_FRAGMENT),
                          SGX_UNIFORM_LADDER_SLOTS_MAX, 0, SGX_UMEM_NEVER};
   static const int when_needed[] = {SGX_UMEM_NEVER, SGX_UNIFORM_LADDER_SLOTS_MAX, 0};
   const int mode = sgx_umem_mode();
   const int *limit = mode == SGX_UMEM_DEFAULT ? by_size : mode == SGX_UMEM_WHEN_NEEDED ? when_needed : &mode;
   const unsigned n = mode == SGX_UMEM_DEFAULT       ? ARRAY_SIZE(by_size)
                      : mode == SGX_UMEM_WHEN_NEEDED ? ARRAY_SIZE(when_needed)
                                                     : 1;
   const bool again = n > 1 && sgx_umem_indexed(so);
   nir_shader *st = again ? nir_shader_clone(NULL, so->nir) : NULL;
   bool ok = false, kept = false; /* kept: tried with no array in memory */

   so->umem_may_help = again;
   for (unsigned k = 0; !ok && k < (again ? n : 1); k++) {
      if (k) {
         /* (the copies' bookkeeping, so->umem, is the shader's child) */
         ralloc_free(so->nir);
         so->nir = nir_shader_clone(NULL, st);
         so->umem = NULL;
      }
      if (limit[k] < 0 || !sgx_umem_move(so, limit[k])) {
         if (kept)
            continue;
         kept = true;
      }
      ok = compile_shader(ctx, so, so->nir, NULL, 0, 0, NULL, 0, NULL, false, 0, NULL, 0, 0, 0, 0,
                          false, false);
   }
   ralloc_free(st);
   so->umem_may_help = false;
   /* (once more for the messages kept back) */
   if (!ok && again)
      ok = compile_shader(ctx, so, so->nir, NULL, 0, 0, NULL, 0, NULL, false, 0, NULL, 0, 0, 0, 0,
                          false, false);
   return ok;
}
