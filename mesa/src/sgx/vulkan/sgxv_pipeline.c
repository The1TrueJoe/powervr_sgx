/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * Graphics pipelines: SPIR-V to NIR through Mesa's front end, into the form the
 * sgx compiler takes from the GL state tracker (variables, matched by name),
 * compiled by the core's backend (sgxv_path), and finished by the core's path
 * into the winsys's programs.
 *
 * GL and Vulkan differ in the places this file bridges:
 *  - interfaces match by location in Vulkan and by name in the compiler's
 *    layout: every input and output is named for its location;
 *  - Vulkan's clip-space depth is 0 to w, GL's -w to w: the vertex program
 *    writes 2z - w, and the viewport maps GL's depth range, so the hardware
 *    clips and maps depth as it does for GL;
 *  - Vulkan's window y runs down from NDC -1 as a GL framebuffer object's
 *    memory does, so the viewport is the same. The winsys's winding (front_ccw)
 *    is in that same window, so Vulkan's front face maps straight onto it
 *    (measured: sgx_vk544 cull on the tablet, 2026-12-23);
 *  - descriptors: a uniform buffer is load_ubo of its number among those the pipeline reads
 *    (sgxv_pipeline.ubo), which the compiler reads from memory at the address in constant
 *    SGXV_UBO_BASE_K + n; a push constant is constant k, its dword; an image with its sampler is a
 *    texture unit (sgxv_pipeline.tex; sgxv_tex.c). An index the program computes, of a buffer or an
 *    image, becomes a read of each and a choice;
 *  - gl_VertexIndex and gl_InstanceIndex are attributes of the driver's own, fetched from the
 *    device's table of numbers (sgxv_device.vertex_id) by the vertex DMA;
 *  - a vertex attribute that isn't 32-bit words is fetched as the words its bytes are and unpacked
 *    by the vertex program (unpack_attrs);
 *  - the color goes out as the attachment stores it (sgxv_nir.c).
 *
 * The SGX544's programs have their uniforms as immediates, so each stage is
 * kept as NIR and compiled for each set of values it is drawn with
 * (sgxv_pipeline_variant).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/nir/nir_format_convert.h"
#include "compiler/spirv/nir_spirv.h"
#include "util/ralloc.h"

#include "vk_pipeline.h"
#include "vk_render_pass.h"
#include "vk_shader_module.h"
#include "vk_util.h"

#include "sgx_compiler.h"

#include "sgxv_private.h"

#include "util/hash_table.h"
#include "util/u_atomic.h"

/* the names the compiler's layout matches (sgx_nir.c find_varying) */
#define SGXV_ATTR_NAME_FMT    "sgxv_a%u"
#define SGXV_VARYING_NAME_FMT "sgxv_v%u_%u"
#define SGXV_NAME_BYTES       32u
/* the members a varying struct may have to be split (split_io_structs) */
#define SGXV_IO_STRUCT_FIELDS_MAX 8u
/* the temporary arrays an indirect access of becomes a choice of the direct ones (an input
 * matrix's columns); longer ones are the compiler's (a constant table, GSK's corners) */
#define SGXV_INDIRECT_TREE_LEN_MAX 4u
/* the components of an attribute slot */
#define SGXV_SLOT_DWORDS 4u
/* gl_Position's components, and the factor of z in GL's clip depth (2z - w) */
#define SGXV_POS_COMPS        4u
#define SGXV_POS_Z            2u
#define SGXV_POS_W            3u
#define SGXV_GL_DEPTH_Z_SCALE 2.0

/* ---- the layout: attribute slot = location ---- */

static int
layout_place(void *data, enum sgx_layout_kind kind, const char *name)
{
   unsigned loc;

   if (kind == SGX_LAYOUT_ATTRIB && name &&
       sscanf(name, SGXV_ATTR_NAME_FMT, &loc) == 1)
      return (int)loc;
   return -1;
}

static unsigned
layout_first_free(void *data, enum sgx_layout_kind kind)
{
   /* (nothing is left to the compiler: past every location) */
   return kind == SGX_LAYOUT_ATTRIB ? SGXV_VERTEX_ATTRS_MAX : 0;
}

static const struct sgx_layout layout = {
   .place = layout_place,
   .first_free = layout_first_free,
};

/* ---- linking the stages ---- */

/* the user varyings a link looks at: VARYING_SLOT_VAR0 on */
#define SGXV_USER_VARYINGS (VARYING_SLOT_MAX - VARYING_SLOT_VAR0)

/* a user varying the link may shrink: a vector or scalar of its own location, whole */
static int
shrinkable_varying(const nir_variable *var)
{
   if (var->data.location < VARYING_SLOT_VAR0 ||
       var->data.location >= VARYING_SLOT_MAX || var->data.location_frac ||
       !glsl_type_is_vector_or_scalar(var->type))
      return -1;
   return var->data.location - VARYING_SLOT_VAR0;
}

/* the components of each user varying the fragment program reads (all of one it reads through
 * anything but a direct load) */
static void
fs_read_masks(nir_shader *fs, uint8_t masks[SGXV_USER_VARYINGS])
{
   nir_foreach_function_impl (impl, fs) {
      nir_foreach_block (blk, impl) {
         nir_foreach_instr (instr, blk) {
            if (instr->type == nir_instr_type_deref) {
               nir_deref_instr *d = nir_instr_as_deref(instr);
               nir_variable *var = d->deref_type == nir_deref_type_var ? d->var : NULL;
               int u = var && var->data.mode == nir_var_shader_in ? shrinkable_varying(var) : -1;

               if (u < 0)
                  continue;
               nir_foreach_use (use, &d->def) {
                  nir_instr *ui = nir_src_use_instr(use);
                  nir_intrinsic_instr *ld = ui->type == nir_instr_type_intrinsic
                                               ? nir_instr_as_intrinsic(ui)
                                               : NULL;

                  masks[u] |= ld && ld->intrinsic == nir_intrinsic_load_deref
                                 ? nir_def_components_read(&ld->def)
                                 : BITFIELD_MASK(SGXV_VEC4_COMPS);
               }
            }
         }
      }
   }
}

/* the variable's type cut to its first n components, its derefs, loads and stores with it */
static void
shrink_varying(nir_shader *nir, nir_variable *var, unsigned n)
{
   const struct glsl_type *t = glsl_vector_type(glsl_get_base_type(var->type), n);

   var->type = t;
   nir_foreach_function_impl (impl, nir) {
      nir_builder b = nir_builder_create(impl);

      nir_foreach_block (blk, impl) {
         nir_foreach_instr_safe (instr, blk) {
            if (instr->type != nir_instr_type_deref ||
                nir_instr_as_deref(instr)->deref_type != nir_deref_type_var ||
                nir_instr_as_deref(instr)->var != var)
               continue;
            nir_deref_instr *d = nir_instr_as_deref(instr);

            d->type = t;
            nir_foreach_use_safe (use, &d->def) {
               nir_intrinsic_instr *io = nir_instr_as_intrinsic(nir_src_use_instr(use));

               if (io->intrinsic == nir_intrinsic_load_deref) {
                  /* (fs_read_masks: nothing reads the components cut) */
                  io->num_components = n;
                  io->def.num_components = n;
               } else if (io->intrinsic == nir_intrinsic_store_deref) {
                  unsigned wrmask = nir_intrinsic_write_mask(io) & BITFIELD_MASK(n);

                  if (!wrmask) {
                     nir_instr_remove(&io->instr);
                     continue;
                  }
                  b.cursor = nir_before_instr(&io->instr);
                  nir_src_rewrite(&io->src[1], nir_trim_vector(&b, io->src[1].ssa, n));
                  io->num_components = n;
                  nir_intrinsic_set_write_mask(io, wrmask);
               }
            }
         }
      }
      nir_progress(true, impl, nir_metadata_control_flow);
   }
}

/*
 * The varyings cut to the components the fragment program reads (vkcube's vec4 texture
 * coordinate read as .xy): an iteration is a whole set, and the PDS samples a texture at a
 * two-component set of its own (sgx2_pds_merge_pick), as the GL linker's packing gives it.
 * A load or store of the variable is all there is: derefs of a whole vector, before the
 * compiler lowers its IO.
 */
static void
shrink_varyings(nir_shader *vs, nir_shader *fs)
{
   uint8_t masks[SGXV_USER_VARYINGS] = {0};
   uint8_t comps[SGXV_USER_VARYINGS] = {0};

   fs_read_masks(fs, masks);
   nir_foreach_shader_in_variable (var, fs) {
      int u = shrinkable_varying(var);
      unsigned n = u >= 0 ? util_last_bit(masks[u]) : 0;

      if (n && n < glsl_get_vector_elements(var->type)) {
         shrink_varying(fs, var, n);
         comps[u] = n;
      }
   }
   nir_foreach_shader_out_variable (var, vs) {
      int u = shrinkable_varying(var);

      if (u >= 0 && comps[u] && comps[u] < glsl_get_vector_elements(var->type))
         shrink_varying(vs, var, comps[u]);
   }
}

/* ---- NIR from SPIR-V, as the compiler takes it ---- */

static const struct spirv_to_nir_options spirv_options = {
   .environment = NIR_SPIRV_VULKAN,
   .ubo_addr_format = nir_address_format_32bit_index_offset,
   .ssbo_addr_format = nir_address_format_32bit_index_offset,
   .push_const_addr_format = nir_address_format_32bit_offset,
   .shared_addr_format = nir_address_format_32bit_offset,
};

static void
name_io(nir_shader *nir)
{
   nir_foreach_variable_with_modes (var, nir,
                                    nir_var_shader_in | nir_var_shader_out) {
      char name[SGXV_NAME_BYTES];
      bool user_vertex_input = nir->info.stage == MESA_SHADER_VERTEX &&
                               var->data.mode == nir_var_shader_in;
      bool varying = (nir->info.stage == MESA_SHADER_VERTEX &&
                      var->data.mode == nir_var_shader_out) ||
                     (nir->info.stage == MESA_SHADER_FRAGMENT &&
                      var->data.mode == nir_var_shader_in);

      if (user_vertex_input && var->data.location >= VERT_ATTRIB_GENERIC0)
         snprintf(name, sizeof(name), SGXV_ATTR_NAME_FMT,
                  var->data.location - VERT_ATTRIB_GENERIC0);
      else if (varying && var->data.location >= VARYING_SLOT_VAR0)
         snprintf(name, sizeof(name), SGXV_VARYING_NAME_FMT,
                  var->data.location - VARYING_SLOT_VAR0,
                  var->data.location_frac);
      else if (varying)
         snprintf(name, sizeof(name), "gl_%s",
                  gl_varying_slot_name_for_stage(var->data.location,
                                                 nir->info.stage));
      else
         snprintf(name, sizeof(name), "gl_out%d", var->data.location);
      var->name =
         ralloc_strdup(nir, name); /* (variables are not ralloc contexts) */
   }
}

/* gl_Position.z = 2z - w: Vulkan's depth (0 to w) as GL's (-w to w) */
static bool
gl_clip_depth(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   if (intr->intrinsic != nir_intrinsic_store_deref)
      return false;
   nir_variable *var = nir_intrinsic_get_var(intr, 0);

   if (!var || var->data.mode != nir_var_shader_out ||
       var->data.location != VARYING_SLOT_POS ||
       intr->src[1].ssa->num_components != SGXV_POS_COMPS ||
       nir_intrinsic_write_mask(intr) != BITFIELD_MASK(SGXV_POS_COMPS))
      return false;
   b->cursor = nir_before_instr(&intr->instr);
   nir_def *v = intr->src[1].ssa;
   nir_def *z = nir_fsub(
      b, nir_fmul_imm(b, nir_channel(b, v, SGXV_POS_Z), SGXV_GL_DEPTH_Z_SCALE),
      nir_channel(b, v, SGXV_POS_W));
   nir_src_rewrite(&intr->src[1], nir_vector_insert_imm(b, v, z, SGXV_POS_Z));
   return true;
}

/* The coverage a program or its pipeline takes away. It is a sample's on no known word, so of a pixel's four
 * samples it takes all or none: which of the four bits a pixel goes by is its place in a lattice of 2 x 2
 * pixels, and an area keeps the share of its samples the mask has (as the gallium driver's lower_coverage).
 * Of one sample it is that sample's bit. */
struct coverage {
   bool four, alpha; /* samples a pixel; alpha to coverage */
   uint32_t mask;    /* the pipeline's */
};

/* the pipeline layout as the lowering reads it */
struct desc_ctx {
   uint8_t colors;  /* the color attachments, a bit each (lower_color_output) */
   uint8_t outputs; /* ... those the fragment program writes */
   bool robust;    /* robustBufferAccess: no access past a descriptor's range */
   uint32_t zeros, sink; /* what is read and written where a range has no room (addresses) */
   bool points;    /* the vertex program's primitives are points */
   bool faces_front; /* ... or lines: every one faces front (the hardware's bit is a triangle's) */
   uint32_t flat;  /* the user varyings the fragment program has flat (a bit each) */
   /* the vertex attributes' formats, NONE: words the program reads as they are */
   enum pipe_format attrs[SGXV_VERTEX_ATTRS_MAX];
   struct coverage coverage;
   const struct vk_pipeline_layout *layout;
   struct sgxv_pipeline *p; /* its buffers and texture units are numbered as they are met */
   /* the arrays of buffers an index the program computes may pick from (lower_descriptor) */
   struct {
      uint8_t first, count;
   } arrays[SGXV_UBOS_MAX];
   unsigned n_arrays;
   uint32_t tex_units, push_dwords;
   BITSET_DECLARE(values, SGXV_VALUES_MAX); /* the key's that the stage reads */
   bool point_coord;
   uint8_t tex_kinds[SGXV_TEX_UNITS_MAX]; /* of each unit: enum sgxv_tex_kind */
   bool multiview; /* the pipeline's render has views (a subpass's or VkPipelineRenderingCreateInfo's viewMask) */
   const char *why;
};

static const struct sgxv_binding_layout *
binding_of(struct desc_ctx *d, unsigned set, unsigned binding)
{
   const struct sgxv_descriptor_set_layout *l;

   if (!d->layout || set >= d->layout->set_count || !d->layout->set_layouts[set])
      return NULL;
   l = container_of(d->layout->set_layouts[set],
                    struct sgxv_descriptor_set_layout, vk);
   return binding < l->n_bindings ? &l->bindings[binding] : NULL;
}

static bool
same_ref(const struct sgxv_desc_ref *a, const struct sgxv_desc_ref *b)
{
   return a->set == b->set && a->binding == b->binding && a->elem == b->elem;
}

/* the number of a buffer among those the pipeline reads: n of them in a row, from ref's element */
static int
buffer_slot(struct desc_ctx *d, struct sgxv_desc_ref ref, unsigned n)
{
   struct sgxv_pipeline *p = d->p;

   for (unsigned k = 0; k + n <= p->n_ubos; k++)
      if (same_ref(&p->ubo[k], &ref) &&
          (n == 1 || (p->ubo[k + n - 1].set == ref.set && p->ubo[k + n - 1].binding == ref.binding &&
                      p->ubo[k + n - 1].elem == ref.elem + n - 1)))
         return (int)k;
   if (p->n_ubos + n > SGXV_UBOS_MAX) {
      d->why = "more buffers read than a pipeline takes";
      return -1;
   }
   for (unsigned k = 0; k < n; k++, ref.elem++)
      p->ubo[p->n_ubos++] = ref;
   return (int)(p->n_ubos - n);
}

/* A computed index is its array's number + 1 in the high byte and the element below it, so that lower_buffer
 * reads only that array's buffers; an index with no array in it is the buffer's number itself. */
#define ARRAY_INDEX_SHIFT 24
#define ARRAY_INDEX(a, elem) ((((a) + 1u) << ARRAY_INDEX_SHIFT) + (elem))

static int
array_number(struct desc_ctx *d, unsigned first, unsigned count)
{
   for (unsigned k = 0; k < d->n_arrays; k++)
      if (d->arrays[k].first == first && d->arrays[k].count == count)
         return (int)k;
   if (d->n_arrays == ARRAY_SIZE(d->arrays)) {
      d->why = "more arrays of buffers than a pipeline takes";
      return -1;
   }
   d->arrays[d->n_arrays].first = first;
   d->arrays[d->n_arrays].count = count;
   return (int)d->n_arrays++;
}

/* a buffer's index (32bit_index_offset: (index, offset)) is its number among the pipeline's */
static bool
lower_descriptor(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct desc_ctx *d = data;

   b->cursor = nir_before_instr(&in->instr);
   switch (in->intrinsic) {
   case nir_intrinsic_vulkan_resource_index: {
      struct sgxv_desc_ref ref = {.set = nir_intrinsic_desc_set(in), .binding = nir_intrinsic_binding(in)};
      const struct sgxv_binding_layout *bl = binding_of(d, ref.set, ref.binding);
      const bool known = nir_src_is_const(in->src[0]);
      bool reindexed = false;

      if (!bl) {
         d->why = "a descriptor its layout has no binding for";
         return false;
      }
      nir_foreach_use (use, &in->def)
         reindexed |= nir_src_use_instr(use)->type == nir_instr_type_intrinsic &&
                      nir_instr_as_intrinsic(nir_src_use_instr(use))->intrinsic ==
                         nir_intrinsic_vulkan_resource_reindex;
      const bool whole = !known || reindexed;

      if (!whole)
         ref.elem = nir_src_as_uint(in->src[0]);
      const int slot = buffer_slot(d, ref, whole ? bl->count : 1);

      if (slot < 0)
         return false;
      nir_def *index = nir_imm_int(b, slot);

      if (whole) {
         const int a = array_number(d, slot, bl->count);

         if (a < 0)
            return false;
         d->p->ubo_array |= bl->count > 1;
         index = nir_iadd_imm(b, in->src[0].ssa, ARRAY_INDEX(a, 0));
      }
      nir_def_replace(&in->def, nir_vec2(b, index, nir_imm_int(b, 0)));
      return true;
   }
   case nir_intrinsic_vulkan_resource_reindex: {
      nir_def *v = in->src[0].ssa;

      nir_def_replace(&in->def,
                      nir_vec2(b, nir_iadd(b, nir_channel(b, v, 0), in->src[1].ssa),
                               nir_channel(b, v, 1)));
      return true;
   }
   case nir_intrinsic_load_vulkan_descriptor:
      nir_def_replace(&in->def, in->src[0].ssa);
      return true;
   default:
      return false;
   }
}

/* a push constant is a uniform the program has as an immediate: constant k is
 * its dword k */
static bool
lower_push_constant(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct desc_ctx *d = data;

   if (in->intrinsic != nir_intrinsic_load_push_constant)
      return false;
   if (in->def.bit_size != 32) {
      d->why = "a push constant of other than 32 bits";
      return false;
   }
   b->cursor = nir_before_instr(&in->instr);
   if (!nir_src_is_const(in->src[0])) {
      /* a computed offset picks among the dwords of the range */
      const unsigned first = nir_intrinsic_base(in) / SGXV_DWORD_BYTES, comps = in->def.num_components;
      const unsigned n = MIN2(nir_intrinsic_range(in) / SGXV_DWORD_BYTES, SGXV_PUSH_DWORDS_MAX - first);
      nir_def *dword = nir_ushr_imm(b, in->src[0].ssa, 2), *c[NIR_MAX_VEC_COMPONENTS];

      for (unsigned k = 0; k < comps; k++) {
         c[k] = nir_imm_int(b, 0);
         for (unsigned i = k; i < n; i++)
            c[k] = nir_bcsel(b, nir_ieq_imm(b, dword, i - k),
                             nir_load_uniform(b, 1, 32, nir_imm_int(b, 0), .base = first + i, .range = 1,
                                              .dest_type = nir_type_float32),
                             c[k]);
      }
      nir_def_replace(&in->def, nir_vec(b, c, comps));
      d->push_dwords = MAX2(d->push_dwords, first + n);
      BITSET_SET_COUNT(d->values, first, n);
      return true;
   }
   const unsigned at = nir_intrinsic_base(in) + nir_src_as_uint(in->src[0]);

   if (at / SGXV_DWORD_BYTES + in->def.num_components > SGXV_PUSH_DWORDS_MAX) {
      d->why = "a push constant past the push constant block";
      return false;
   }

   nir_def_replace(&in->def, nir_load_uniform(b, in->def.num_components, 32,
                                              nir_imm_int(b, 0),
                                              .base = at / SGXV_DWORD_BYTES,
                                              .range = in->def.num_components,
                                              .dest_type = nir_type_float32));
   d->push_dwords = MAX2(d->push_dwords,
                         at / SGXV_DWORD_BYTES + in->def.num_components);
   for (unsigned k = at / SGXV_DWORD_BYTES; k < MIN2(d->push_dwords, SGXV_PUSH_DWORDS_MAX); k++)
      BITSET_SET(d->values, k);
   return true;
}

/* nir_format_unpack_rgba, and the half float formats */
nir_def *
sgxv_unpack_rgba(nir_builder *b, nir_def *words, enum pipe_format format)
{
   const struct util_format_description *desc = util_format_description(format);
   const unsigned n = desc->nr_channels;
   nir_def *c[SGXV_VEC4_COMPS];

   if (format == PIPE_FORMAT_R11G11B10_FLOAT) {
      /* (a half float without its sign and last mantissa bits) */
      nir_def *w = nir_channel(b, words, 0);

      return nir_vec4(b, sgxv_half_to_f32(b, nir_iand_imm(b, nir_ishl_imm(b, w, 4), SGXV_HALF_MAGNITUDE_BITS)),
                      sgxv_half_to_f32(b, nir_iand_imm(b, nir_ushr_imm(b, w, 11 - 4), SGXV_HALF_MAGNITUDE_BITS & ~0xfu)),
                      sgxv_half_to_f32(b, nir_iand_imm(b, nir_ushr_imm(b, w, 22 - 5), SGXV_HALF_MAGNITUDE_BITS & ~0x1fu)),
                      nir_imm_float(b, 1.0f));
   }
   if (desc->layout != UTIL_FORMAT_LAYOUT_PLAIN || desc->channel[0].type != UTIL_FORMAT_TYPE_FLOAT ||
       desc->channel[0].size != 16)
      return nir_format_unpack_rgba(b, words, format);
   for (unsigned k = 0; k < SGXV_VEC4_COMPS; k++) {
      if (k >= n)
         c[k] = nir_imm_float(b, k == 3 ? 1.0f : 0.0f);
      else
         c[k] = sgxv_half_to_f32(b, nir_iand_imm(b, nir_ushr_imm(b, nir_channel(b, words, k / 2), 16 * (k % 2)), 0xffff));
   }
   return nir_vec(b, c, SGXV_VEC4_COMPS);
}

/* nir_format_pack_rgba, two half floats a word */
nir_def *
sgxv_pack_rgba(nir_builder *b, nir_def *rgba, enum pipe_format format)
{
   const struct util_format_description *desc = util_format_description(format);
   nir_def *w[2];

   if (desc->layout != UTIL_FORMAT_LAYOUT_PLAIN || desc->channel[0].type != UTIL_FORMAT_TYPE_FLOAT ||
       desc->channel[0].size != 16)
      return nir_format_pack_rgba(b, format, rgba);
   for (unsigned k = 0; k < DIV_ROUND_UP(desc->nr_channels, 2); k++)
      w[k] = nir_pack_half_2x16(b, nir_vec2(b, nir_channel(b, rgba, 2 * k),
                                            2 * k + 1 < desc->nr_channels ? nir_channel(b, rgba, 2 * k + 1)
                                                                          : nir_imm_float(b, 0.0f)));
   return nir_vec(b, w, DIV_ROUND_UP(desc->nr_channels, 2));
}

/* words from memory at address base + off bytes: the compiler's uniform memory load, which any stage has
 * (sgx2_compile.c s2_emit_load_global), its constant part up to SGXV_LOAD_IMM_BYTES_MAX in the load */
#define SGXV_LOAD_IMM_BYTES_MAX 496u

nir_def *
sgxv_load_words(nir_builder *b, unsigned n, nir_def *base, nir_def *off, uint32_t at)
{
   if (at > SGXV_LOAD_IMM_BYTES_MAX) {
      base = nir_iadd_imm(b, base, at);
      at = 0;
   }
   if (off)
      base = nir_iadd(b, off, base);
   return nir_load_global_constant_offset(b, n, 32, base, nir_imm_int(b, at),
                                          .access = ACCESS_CAN_REORDER | ACCESS_CAN_SPECULATE,
                                          .align_mul = SGXV_DWORD_BYTES);
}

/* the array a computed index picks from, and the index's value for its element 0; -1: not to be seen */
static int
index_array(struct desc_ctx *d, nir_def *index)
{
   nir_scalar x = nir_scalar_resolved(index, 0);

   if (!nir_scalar_is_alu(x) || nir_scalar_alu_op(x) != nir_op_iadd)
      return -1;
   for (unsigned k = 0; k < 2; k++) {
      const nir_scalar f = nir_scalar_chase_alu_src(x, k);

      if (nir_scalar_is_const(f)) {
         const unsigned a = nir_scalar_as_uint(f) >> ARRAY_INDEX_SHIFT;

         return a && a <= d->n_arrays ? (int)a - 1 : -1;
      }
   }
   return -1;
}

/* A buffer's reads: of a buffer the program computes the number of, a read of each it may be and a
 * choice (a store: under a branch each). The rest are loads and stores at the buffer's address, constant
 * SGXV_UBO_BASE_K + n; an offset into a uniform block that the program computes stays inside the member it
 * is of. (Not the compiler's own load_ubo: it takes whole 16-byte slots.) */
static bool
lower_buffer(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct desc_ctx *d = data;
   nir_def *res = NULL;
   unsigned is = 0; /* the source that is the buffer's index */
   bool load = false;

   switch (in->intrinsic) {
   case nir_intrinsic_load_ubo:
   case nir_intrinsic_load_ssbo:
      load = true;
      break;
   case nir_intrinsic_store_ssbo:
      is = 1;
      break;
   case nir_intrinsic_get_ssbo_size:
   case nir_intrinsic_ssbo_atomic:
   case nir_intrinsic_ssbo_atomic_swap:
      break;
   default:
      return false;
   }
   const bool writes = !load && in->intrinsic != nir_intrinsic_get_ssbo_size;

   b->cursor = nir_before_instr(&in->instr);
   if (!nir_src_is_const(in->src[is])) {
      nir_def *index = in->src[is].ssa;

      const int only = index_array(d, index);

      for (unsigned a = only < 0 ? 0 : only; a < (only < 0 ? d->n_arrays : only + 1u); a++) {
         for (unsigned e = 0; e < d->arrays[a].count; e++) {
            nir_intrinsic_instr *ld = nir_instr_as_intrinsic(nir_instr_clone(b->shader, &in->instr));
            nir_def *slot = nir_imm_int(b, d->arrays[a].first + e);

            if (writes) {
               const bool has = nir_intrinsic_infos[in->intrinsic].has_dest;

               nir_push_if(b, nir_ieq_imm(b, index, ARRAY_INDEX(a, e)));
               ld->src[is] = nir_src_for_ssa(slot);
               nir_builder_instr_insert(b, &ld->instr);
               nir_push_else(b, NULL);
               nir_def *other = !has ? NULL : res ? res : nir_imm_int(b, 0);
               nir_pop_if(b, NULL);
               res = has ? nir_if_phi(b, &ld->def, other) : index;
               continue;
            }
            ld->src[is] = nir_src_for_ssa(slot);
            nir_builder_instr_insert(b, &ld->instr);
            res = res ? nir_bcsel(b, nir_ieq_imm(b, index, ARRAY_INDEX(a, e)), &ld->def, res) : &ld->def;
         }
      }
      if (!res) {
         d->why = "a buffer picked by an index of no array";
         return false;
      }
      if (nir_intrinsic_infos[in->intrinsic].has_dest)
         nir_def_replace(&in->def, res);
      else
         nir_instr_remove(&in->instr);
      return true;
   }
   unsigned slot = nir_src_as_uint(in->src[is]);

   if (slot >> ARRAY_INDEX_SHIFT) {
      const unsigned a = (slot >> ARRAY_INDEX_SHIFT) - 1, e = slot & BITFIELD_MASK(ARRAY_INDEX_SHIFT);

      if (a >= d->n_arrays || e >= d->arrays[a].count) {
         d->why = "a buffer past its array";
         return false;
      }
      slot = d->arrays[a].first + e;
   }
   if (slot >= SGXV_UBOS_MAX) {
      d->why = "a buffer past the driver's";
      return false;
   }
   if (in->intrinsic == nir_intrinsic_get_ssbo_size) {
      BITSET_SET(d->values, SGXV_BUFFER_SIZE_K + slot);
      nir_def_replace(&in->def, nir_load_uniform(b, 1, 32, nir_imm_int(b, 0), .base = SGXV_BUFFER_SIZE_K + slot,
                                                 .range = 1, .dest_type = nir_type_uint32));
      return true;
   }
   BITSET_SET(d->values, SGXV_UBO_BASE_K + slot);
   const unsigned value_bits = writes && !nir_intrinsic_infos[in->intrinsic].has_dest ? in->src[0].ssa->bit_size
                                                                                     : in->def.bit_size;
   /* (a store of 8 or 16 bits, one value: sgxv_narrow.c) */
   const bool narrow_store = in->intrinsic == nir_intrinsic_store_ssbo && value_bits < 32 &&
                             in->src[0].ssa->num_components == 1;

   if (value_bits != 32 && !narrow_store) {
      d->why = "a buffer's value of other than 32 bits";
      return false;
   }
   nir_def *base = nir_load_uniform(b, 1, 32, nir_imm_int(b, 0), .base = SGXV_UBO_BASE_K + slot, .range = 1,
                                    .dest_type = nir_type_uint32);

   if (d->robust) {
      /* an access past the range is one inside it, which the feature allows of loads and stores */
      const unsigned bytes = narrow_store ? value_bits / SGXV_BYTE_BITS
                             : (nir_intrinsic_infos[in->intrinsic].has_dest
                                   ? in->def.num_components
                                   : util_last_bit(nir_intrinsic_write_mask(in))) * SGXV_DWORD_BYTES;
      nir_def *size = nir_load_uniform(b, 1, 32, nir_imm_int(b, 0), .base = SGXV_BUFFER_SIZE_K + slot, .range = 1,
                                       .dest_type = nir_type_uint32);
      nir_def *fits = nir_uge_imm(b, size, bytes);
      nir_def *last = nir_iand_imm(b, nir_iadd_imm(b, size, -(int)bytes),
                                   ~(uint64_t)((narrow_store ? bytes : SGXV_DWORD_BYTES) - 1));

      BITSET_SET(d->values, SGXV_BUFFER_SIZE_K + slot);
      nir_src_rewrite(&in->src[is + 1],
                      nir_bcsel(b, fits, nir_umin(b, in->src[is + 1].ssa, last), nir_imm_int(b, 0)));
      base = nir_bcsel(b, fits, base, nir_imm_int(b, (int)(writes ? d->sink : d->zeros)));
   }

   if (writes || (in->intrinsic == nir_intrinsic_load_ssbo && b->shader->info.stage == MESA_SHADER_COMPUTE &&
                  !(nir_intrinsic_access(in) & ACCESS_NON_WRITEABLE))) {
      /* (memory the program may write: every access in its place) */
      nir_def *at = nir_iadd(b, base, in->src[is + 1].ssa);

      if (in->intrinsic == nir_intrinsic_store_ssbo) {
         nir_store_global(b, in->src[0].ssa, at, .write_mask = nir_intrinsic_write_mask(in),
                          .align_mul = narrow_store ? value_bits / SGXV_BYTE_BITS : SGXV_DWORD_BYTES);
         nir_instr_remove(&in->instr);
         return true;
      }
      if (writes && ((d->p->cs.locked && b->shader->info.stage == MESA_SHADER_COMPUTE) ||
                     (in->intrinsic != nir_intrinsic_store_ssbo && b->shader->info.stage == MESA_SHADER_FRAGMENT))) {
         /* (under the GPU's lock, an instance at a time: sgxv_compute.c) */
         nir_def_replace(&in->def, sgxv_locked_atomic(b, at, nir_intrinsic_atomic_op(in), in->src[2].ssa,
                                                      in->intrinsic == nir_intrinsic_ssbo_atomic_swap
                                                         ? in->src[3].ssa
                                                         : NULL));
         return true;
      }
      res = nir_load_global(b, in->def.num_components, 32, at, .align_mul = SGXV_DWORD_BYTES);
      if (writes)
         nir_store_global(b,
                          sgxv_atomic(b, nir_intrinsic_atomic_op(in), res, in->src[2].ssa,
                                      in->intrinsic == nir_intrinsic_ssbo_atomic_swap ? in->src[3].ssa : NULL),
                          at, .align_mul = SGXV_DWORD_BYTES);
      nir_def_replace(&in->def, res);
      return true;
   }
   const unsigned n = in->def.num_components, bytes = n * SGXV_DWORD_BYTES;
   nir_def *off = NULL;
   uint32_t at = 0;

   if (nir_src_is_const(in->src[1])) {
      at = nir_src_as_uint(in->src[1]);
   } else {
      nir_scalar x = nir_scalar_resolved(in->src[1].ssa, 0);

      for (unsigned k = 0; k < 2 && nir_scalar_is_alu(x) && nir_scalar_alu_op(x) == nir_op_iadd; k++) {
         const nir_scalar f = nir_scalar_chase_alu_src(x, k);

         if (nir_scalar_is_const(f) && nir_scalar_as_uint(f) <= SGXV_LOAD_IMM_BYTES_MAX) {
            at = nir_scalar_as_uint(f);
            x = nir_scalar_chase_alu_src(x, 1 - k);
            break;
         }
      }
      off = nir_channel(b, x.def, x.comp);
      if (in->intrinsic == nir_intrinsic_load_ubo && nir_intrinsic_range(in) != ~0u) {
         const uint32_t end = nir_intrinsic_range_base(in) + nir_intrinsic_range(in);

         if (end >= at + bytes)
            off = nir_umin(b, off, nir_imm_int(b, end - at - bytes));
      }
   }
   nir_def_replace(&in->def, sgxv_load_words(b, n, base, off, at));
   return true;
}

/* an image or sampler of an array at an index the program computes: a read of each and a choice */
static bool
split_tex_arrays(nir_builder *b, nir_tex_instr *tex, void *data)
{
   for (unsigned i = 0; i < tex->num_srcs; i++) {
      if (tex->src[i].src_type != nir_tex_src_texture_deref && tex->src[i].src_type != nir_tex_src_sampler_deref)
         continue;
      nir_deref_instr *deref = nir_src_as_deref(tex->src[i].src);

      if (deref->deref_type != nir_deref_type_array || nir_src_is_const(deref->arr.index))
         continue;
      nir_deref_instr *parent = nir_deref_instr_parent(deref);
      nir_def *index = deref->arr.index.ssa, *res = NULL;
      const unsigned n = glsl_get_length(parent->type);

      b->cursor = nir_before_instr(&tex->instr);
      for (unsigned k = 0; k < n; k++) {
         nir_def *elem = &nir_build_deref_array_imm(b, parent, k)->def;
         nir_tex_instr *t = nir_instr_as_tex(nir_instr_clone(b->shader, &tex->instr));

         /* (the other of the pair is often the same deref) */
         for (unsigned j = 0; j < t->num_srcs; j++)
            if (t->src[j].src.ssa == &deref->def)
               t->src[j].src = nir_src_for_ssa(elem);
         nir_builder_instr_insert(b, &t->instr);
         res = res ? nir_bcsel(b, nir_ieq_imm(b, index, k), &t->def, res) : &t->def;
      }
      if (!res)
         return false;
      nir_def_replace(&tex->def, res);
      return true;
   }
   return false;
}

/* the descriptor a deref of an image or sampler names; false: none in the layout */
static bool
deref_descriptor(struct desc_ctx *d, nir_deref_instr *deref, struct sgxv_desc_ref *ref)
{
   nir_variable *var = nir_deref_instr_get_variable(deref);
   unsigned stride = 1;

   if (!var || !binding_of(d, var->data.descriptor_set, var->data.binding))
      return false;
   *ref = (struct sgxv_desc_ref){.set = var->data.descriptor_set, .binding = var->data.binding};
   for (; deref->deref_type == nir_deref_type_array; deref = nir_deref_instr_parent(deref)) {
      if (!nir_src_is_const(deref->arr.index))
         return false;
      ref->elem += stride * nir_src_as_uint(deref->arr.index);
      stride *= glsl_get_length(nir_deref_instr_parent(deref)->type);
   }
   return true;
}

/* an image's texture unit with its sampler, in place of its derefs: a texelFetch or a query has none,
 * though the image be combined with one */
static bool
lower_tex_deref(nir_builder *b, nir_tex_instr *tex, void *data)
{
   struct desc_ctx *d = data;
   struct sgxv_pipeline *p = d->p;
   const int ti = nir_tex_instr_src_index(tex, nir_tex_src_texture_deref);
   const int si = nir_tex_instr_src_index(tex, nir_tex_src_sampler_deref);
   const bool samples = si >= 0 && tex->op != nir_texop_txf && tex->op != nir_texop_txf_ms &&
                        !(nir_tex_instr_is_query(tex) && tex->op != nir_texop_lod);
   struct sgxv_desc_ref image = {0}, sampler = {0};
   unsigned unit;

   if (ti < 0)
      return false;
   if (!deref_descriptor(d, nir_src_as_deref(tex->src[ti].src), &image) ||
       (samples && !deref_descriptor(d, nir_src_as_deref(tex->src[si].src), &sampler))) {
      d->why = "an image or a sampler its layout has no binding for";
      return false;
   }
   for (unit = 0; unit < p->n_tex; unit++)
      if (same_ref(&p->tex[unit], &image) && !!(p->tex_sampled & BITFIELD_BIT(unit)) == samples &&
          same_ref(&p->tex_sampler[unit], &sampler))
         break;
   if (unit == p->n_tex) {
      if (unit == SGXV_TEX_UNITS_MAX) {
         d->why = "more images with their samplers than a pipeline takes";
         return false;
      }
      p->tex[unit] = image;
      p->tex_sampler[unit] = sampler;
      p->tex_sampled |= samples ? BITFIELD_BIT(unit) : 0;
      d->tex_kinds[unit] = tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE ? SGXV_TEX_CUBE
                           : tex->sampler_dim == GLSL_SAMPLER_DIM_3D ? SGXV_TEX_3D
                                                                     : SGXV_TEX_2D;
      p->n_tex++;
   }
   tex->texture_index = tex->sampler_index = unit;
   d->tex_units |= BITFIELD_BIT(unit);
   nir_tex_instr_remove_src(tex, MAX2(ti, si));
   if (si >= 0)
      nir_tex_instr_remove_src(tex, MIN2(ti, si));
   return true;
}

/* a storage image of an array at an index the program computes: each under its own branch */
static bool
split_image_arrays(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   switch (in->intrinsic) {
   case nir_intrinsic_image_deref_store:
   case nir_intrinsic_image_deref_atomic:
   case nir_intrinsic_image_deref_atomic_swap:
   case nir_intrinsic_image_deref_load:
   case nir_intrinsic_image_deref_size:
      break;
   default:
      return false;
   }
   nir_deref_instr *deref = nir_src_as_deref(in->src[0]);

   (void)data;
   if (deref->deref_type != nir_deref_type_array || nir_src_is_const(deref->arr.index))
      return false;
   nir_deref_instr *parent = nir_deref_instr_parent(deref);
   const bool has = nir_intrinsic_infos[in->intrinsic].has_dest;
   nir_def *index = deref->arr.index.ssa, *res = NULL;

   b->cursor = nir_before_instr(&in->instr);
   for (unsigned k = 0; k < glsl_get_length(parent->type); k++) {
      nir_def *elem = &nir_build_deref_array_imm(b, parent, k)->def;
      nir_def *before = res ? res : has ? nir_imm_zero(b, in->def.num_components, in->def.bit_size) : NULL;
      nir_intrinsic_instr *one = nir_instr_as_intrinsic(nir_instr_clone(b->shader, &in->instr));

      one->src[0] = nir_src_for_ssa(elem);
      nir_push_if(b, nir_ieq_imm(b, index, k));
      nir_builder_instr_insert(b, &one->instr);
      nir_pop_if(b, NULL);
      if (has)
         res = nir_if_phi(b, &one->def, before);
   }
   if (has && res)
      nir_def_replace(&in->def, res);
   else if (!has)
      nir_instr_remove(&in->instr);
   return !has || res;
}

/* a storage image's number in place of its deref */
static bool
lower_image_deref(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct desc_ctx *d = data;
   struct sgxv_pipeline *p = d->p;
   struct sgxv_desc_ref ref;
   bool writes = false;
   unsigned k;

   switch (in->intrinsic) {
   case nir_intrinsic_image_deref_store:
   case nir_intrinsic_image_deref_atomic:
   case nir_intrinsic_image_deref_atomic_swap:
      writes = true;
      break;
   case nir_intrinsic_image_deref_load:
   case nir_intrinsic_image_deref_size:
   case nir_intrinsic_image_deref_samples:
      break;
   default:
      return false;
   }
   if (!deref_descriptor(d, nir_src_as_deref(in->src[0]), &ref)) {
      d->why = "a storage image its layout has no binding for, or of an index the program computes";
      return false;
   }
   for (k = 0; k < p->n_images && !same_ref(&p->image[k], &ref); k++)
      ;
   if (k == SGXV_IMAGES_MAX) {
      d->why = "more storage images than a pipeline takes";
      return false;
   }
   p->image[k] = ref;
   p->n_images = MAX2(p->n_images, k + 1);
   p->images_written |= writes ? BITFIELD_BIT(k) : 0;
   b->cursor = nir_before_instr(&in->instr);
   nir_rewrite_image_intrinsic(in, nir_imm_int(b, k), false);
   return true;
}

/* The varying gl_PointCoord is made of, as the GL driver has it (sgx_program_usse2.c lower_point_coord_fs):
 * the point's center in the window and 1 / its size, the same at its every pixel */
#define SGXV_POINT_VARYING_SLOT  VARYING_SLOT_VAR31
#define SGXV_POINT_VARYING_COMPS 3u
#define SGXV_POINT_SIZE_MAX      511.0f /* the vertex program's clamp (sgx2_compile.c) */

static nir_variable *
point_varying(nir_shader *nir, nir_variable_mode mode)
{
   return nir_get_variable_with_location(nir, mode, SGXV_POINT_VARYING_SLOT,
                                         glsl_vec_type(SGXV_POINT_VARYING_COMPS));
}

/* ... written by the vertex program, from its position and size (each stored once, at its end) */
static void
write_point_varying(nir_shader *nir, struct desc_ctx *d)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_def *pos = NULL, *size = NULL;
   nir_builder b = nir_builder_at(nir_after_impl(impl));

   nir_foreach_block (block, impl) {
      nir_foreach_instr (instr, block) {
         nir_intrinsic_instr *in =
            instr->type == nir_instr_type_intrinsic ? nir_instr_as_intrinsic(instr) : NULL;
         nir_variable *var =
            in && in->intrinsic == nir_intrinsic_store_deref ? nir_intrinsic_get_var(in, 0) : NULL;

         if (!var || var->data.mode != nir_var_shader_out)
            continue;
         if (var->data.location == VARYING_SLOT_POS)
            pos = in->src[1].ssa;
         else if (var->data.location == VARYING_SLOT_PSIZ)
            size = in->src[1].ssa;
      }
   }
   if (!pos || !size) {
      d->why = "gl_PointCoord of a vertex program that writes no position";
      return;
   }
   nir_def *rw = nir_frcp(&b, nir_channel(&b, pos, 3)), *c[SGXV_POINT_VARYING_COMPS];
   nir_def *px = nir_fmin(&b, nir_fmax(&b, nir_channel(&b, size, 0), nir_imm_float(&b, 1.0f)),
                          nir_imm_float(&b, SGXV_POINT_SIZE_MAX));

   for (unsigned k = 0; k < 2; k++) {
      nir_def *vp[2];

      for (unsigned i = 0; i < ARRAY_SIZE(vp); i++)
         vp[i] = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = SGXV_VIEWPORT_K + 2 * i + k,
                                  .range = 1, .dest_type = nir_type_float32);
      c[k] = nir_ffma(&b, nir_fmul(&b, nir_channel(&b, pos, k), rw), vp[0], vp[1]);
   }
   c[2] = nir_frcp(&b, px);
   nir_store_var(&b, point_varying(nir, nir_var_shader_out), nir_vec(&b, c, SGXV_POINT_VARYING_COMPS),
                 BITFIELD_MASK(SGXV_POINT_VARYING_COMPS));
   BITSET_SET_COUNT(d->values, SGXV_VIEWPORT_K, SGXV_VIEWPORT_DWORDS);
   nir_progress(true, impl, nir_metadata_control_flow);
}

/* gl_FragCoord as the input the compiler has it as, gl_PointCoord from it and the point's varying, and
 * gl_Layer, always 0 (a render draws into one) */
static bool
lower_fragment_values(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct desc_ctx *d = data;
   nir_variable *var;

   b->cursor = nir_before_instr(&in->instr);
   switch (in->intrinsic) {
   case nir_intrinsic_load_frag_coord:
      var = nir_get_variable_with_location(b->shader, nir_var_shader_in, VARYING_SLOT_POS, glsl_vec4_type());
      var->data.interpolation = INTERP_MODE_SMOOTH;
      nir_def_replace(&in->def, nir_load_var(b, var));
      return true;
   case nir_intrinsic_load_point_coord: {
      if (!d->points) {
         nir_def_replace(&in->def, nir_imm_vec2(b, 0.0f, 0.0f)); /* (undefined) */
         return true;
      }
      var = nir_get_variable_with_location(b->shader, nir_var_shader_in, VARYING_SLOT_POS, glsl_vec4_type());
      nir_def *pt = nir_load_var(b, point_varying(b->shader, nir_var_shader_in));
      nir_def *at = nir_fsub(b, nir_trim_vector(b, nir_load_var(b, var), 2), nir_trim_vector(b, pt, 2));

      nir_def_replace(&in->def,
                      nir_fadd_imm(b, nir_fmul(b, at, nir_replicate(b, nir_channel(b, pt, 2), 2)), 0.5f));
      d->point_coord = true;
      return true;
   }
   case nir_intrinsic_load_layer_id:
      nir_def_replace(&in->def, nir_imm_int(b, 0));
      return true;
   default:
      return false;
   }
}

/* subgroups: each invocation a subgroup of its own (SGXV_SUBGROUP_SIZE, sgxv_props.c), so the basic
 * operations are constants: its size, its index in it, the one elected. (A barrier of a subgroup alone
 * orders nothing: sgxv_compute.c drop_barrier) */
static bool
lower_subgroup(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   nir_def *v;

   b->cursor = nir_before_instr(&in->instr);
   switch (in->intrinsic) {
   case nir_intrinsic_load_subgroup_size:
      v = nir_imm_int(b, SGXV_SUBGROUP_SIZE);
      break;
   case nir_intrinsic_load_subgroup_invocation:
      v = nir_imm_int(b, 0);
      break;
   case nir_intrinsic_elect:
      v = nir_imm_true(b);
      break;
   case nir_intrinsic_load_num_subgroups:
      v = nir_imm_int(b, (int)(b->shader->info.workgroup_size[0] * b->shader->info.workgroup_size[1] *
                               b->shader->info.workgroup_size[2]));
      break;
   case nir_intrinsic_load_subgroup_id:
      v = nir_load_local_invocation_index(b);
      break;
   default:
      return false;
   }
   nir_def_replace(&in->def, v);
   return true;
}

/* gl_ViewIndex: the draw's value SGXV_VIEW_INDEX_K, the view the replay draws it for (0 outside a render of
 * views), so each view is a variant of its own (sgxv_cmd.c "Views") */
static bool
lower_view_index(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct desc_ctx *d = data;

   if (in->intrinsic != nir_intrinsic_load_view_index)
      return false;
   b->cursor = nir_before_instr(&in->instr);
   nir_def_replace(&in->def, nir_load_uniform(b, 1, 32, nir_imm_int(b, 0), .base = SGXV_VIEW_INDEX_K, .range = 1,
                                              .dest_type = nir_type_uint32));
   BITSET_SET(d->values, SGXV_VIEW_INDEX_K);
   return true;
}

/* an index system value's: the driver's attribute (a 32-bit integer: the table's values) */
struct index_attr {
   nir_intrinsic_op op;
   nir_variable *var;
};

static bool
lower_index(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   const struct index_attr *ia = data;

   if (in->intrinsic != ia->op)
      return false;
   b->cursor = nir_before_instr(&in->instr);
   nir_def_replace(&in->def, nir_load_var(b, ia->var));
   return true;
}

/*
 * A vertex program's push constants and buffer addresses and sizes as attributes of the driver's, not
 * immediates: the draw writes them in the command buffer's memory and DMAs of no stride give every vertex
 * the same slots (sgxv_draw.c fetches). So a draw with other values draws with the same program: a
 * transform in push constants that changes every frame made a variant a draw a frame, and 64 KiB of a
 * uniform buffer in 1 KiB descriptor sets a 9 KiB variant a set (memory.pipeline_barrier). A value the
 * program also reads otherwise (an index it computes) stays the key's. SGXV_NO_FETCHED_VALUES=1: off.
 */
static bool
fetched_value(unsigned k)
{
   return k < SGXV_PUSH_DWORDS_MAX || (k >= SGXV_UBO_BASE_K && k < SGXV_UBO_BASE_K + SGXV_UBOS_MAX) ||
          (k >= SGXV_BUFFER_SIZE_K && k < SGXV_BUFFER_SIZE_K + SGXV_UBOS_MAX);
}

static int free_attr_slots(nir_shader *nir, unsigned n);

struct fetch_ctx {
   struct sgxv_pipeline *p;
   nir_variable *var[SGXV_FETCHED_SLOTS_MAX];
   BITSET_DECLARE(read, SGXV_VALUES_MAX); /* the values still read otherwise */
};

/* the first value a load of the key's values reads (a constant offset), or -1 */
static int
value_load_k(const nir_intrinsic_instr *in)
{
   if (in->intrinsic != nir_intrinsic_load_uniform || !nir_src_is_const(in->src[0]) || in->def.bit_size != 32)
      return -1;
   return (int)(nir_intrinsic_base(in) + nir_src_as_uint(in->src[0]));
}

static int
fetched_index(const struct sgxv_pipeline *p, unsigned k)
{
   for (unsigned j = 0; j < p->n_fetched; j++)
      if (p->fetched[j] == k)
         return (int)j;
   return -1;
}

static bool
find_fetched_values(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct sgxv_pipeline *p = data;
   const int k0 = value_load_k(in);

   for (unsigned c = 0; k0 >= 0 && c < in->def.num_components; c++) {
      const unsigned k = (unsigned)k0 + c;

      if (fetched_value(k) && fetched_index(p, k) < 0 && p->n_fetched < SGXV_FETCHED_VALUES_MAX)
         p->fetched[p->n_fetched++] = (uint8_t)k;
   }
   return false;
}

static bool
lower_fetched_value(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct fetch_ctx *f = data;
   const int k0 = value_load_k(in);
   nir_def *c[NIR_MAX_VEC_COMPONENTS];

   if (k0 < 0)
      return false;
   b->cursor = nir_before_instr(&in->instr);
   for (unsigned i = 0; i < in->def.num_components; i++) {
      const int j = fetched_value((unsigned)k0 + i) ? fetched_index(f->p, (unsigned)k0 + i) : -1;

      if (j < 0)
         return false;
      c[i] = nir_channel(b, nir_load_var(b, f->var[j / SGXV_SLOT_DWORDS]), j % SGXV_SLOT_DWORDS);
   }
   nir_def_replace(&in->def, nir_vec(b, c, in->def.num_components));
   return true;
}

/* the values a load the lowering left reads */
static bool
mark_read_values(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct fetch_ctx *f = data;

   if (in->intrinsic != nir_intrinsic_load_uniform)
      return false;
   const int k0 = value_load_k(in);
   const unsigned first = k0 >= 0 ? (unsigned)k0 : nir_intrinsic_base(in);
   const unsigned n = k0 >= 0 ? in->def.num_components : MAX2(nir_intrinsic_range(in), 1);

   for (unsigned k = first; k < first + n && k < SGXV_VALUES_MAX; k++)
      BITSET_SET(f->read, k);
   return false;
}

/* the values a vertex program reads by fetch, out of the stage's key (d->values) */
static void
fetch_values(nir_shader *nir, struct desc_ctx *d, struct sgxv_pipeline *p)
{
   struct fetch_ctx f = {.p = p};
   int slot;

   p->n_fetched = 0;
   p->values_reg = -1;
   if (getenv("SGXV_NO_FETCHED_VALUES"))
      return;
   nir_shader_intrinsics_pass(nir, find_fetched_values, nir_metadata_all, p);
   const unsigned slots = DIV_ROUND_UP(p->n_fetched, SGXV_SLOT_DWORDS);

   if (!p->n_fetched || (slot = free_attr_slots(nir, slots)) < 0) {
      p->n_fetched = 0;
      return;
   }
   for (unsigned s = 0; s < slots; s++) {
      f.var[s] = nir_variable_create(nir, nir_var_shader_in, glsl_vector_type(GLSL_TYPE_UINT, SGXV_SLOT_DWORDS),
                                     "values");
      f.var[s]->data.location = VERT_ATTRIB_GENERIC0 + slot + s;
   }
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_fetched_value, nir_metadata_control_flow, &f);
   BITSET_ZERO(f.read);
   nir_shader_intrinsics_pass(nir, mark_read_values, nir_metadata_all, &f);
   for (unsigned j = 0; j < p->n_fetched; j++)
      if (!BITSET_TEST(f.read, p->fetched[j]))
         BITSET_CLEAR(d->values, p->fetched[j]);
   p->values_reg = (int)(SGXV_SLOT_DWORDS * slot);
}

/* gl_InstanceIndex is the instance's number and the draw's first one: the attribute has their sum */
static bool
lower_base_instance(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   if (in->intrinsic != nir_intrinsic_load_base_instance)
      return false;
   b->cursor = nir_before_instr(&in->instr);
   nir_def_replace(&in->def, nir_imm_int(b, 0));
   return true;
}

static bool
reads_intrinsic(nir_shader *nir, nir_intrinsic_op op)
{
   nir_foreach_function_impl (impl, nir)
      nir_foreach_block (block, impl)
         nir_foreach_instr (instr, block)
            if (instr->type == nir_instr_type_intrinsic &&
                nir_instr_as_intrinsic(instr)->intrinsic == op)
               return true;
   return false;
}

/* the first attribute slot no vertex input uses */
/* the first of n free attribute slots in a row, or -1 */
static int
free_attr_slots(nir_shader *nir, unsigned n)
{
   uint32_t used = 0;

   nir_foreach_variable_with_modes (var, nir, nir_var_shader_in)
      if (var->data.location >= VERT_ATTRIB_GENERIC0)
         used |= BITFIELD_RANGE(var->data.location - VERT_ATTRIB_GENERIC0,
                                MAX2(glsl_count_attribute_slots(var->type, true), 1));
   for (unsigned k = 0; k + n <= SGXV_VERTEX_ATTRS_MAX; k++)
      if (!(used & BITFIELD_RANGE(k, n)))
         return (int)k;
   return -1;
}

static int
free_attr_slot(nir_shader *nir)
{
   uint32_t used = 0;

   nir_foreach_variable_with_modes (var, nir, nir_var_shader_in)
      if (var->data.location >= VERT_ATTRIB_GENERIC0)
         used |= BITFIELD_RANGE(var->data.location - VERT_ATTRIB_GENERIC0,
                                MAX2(glsl_count_attribute_slots(var->type, true), 1));
   for (unsigned k = 0; k < SGXV_VERTEX_ATTRS_MAX; k++)
      if (!(used & BITFIELD_BIT(k)))
         return (int)k;
   return -1;
}

/* A varying struct (GSK's Rect and RoundedRect) as a varying of each member's, at the member's
 * location: the varying layout (sgx_assign_varyings) has vectors and matrices only. Run after the
 * copies are lowered, so every access is a member's (deref_struct of the variable); a variable
 * read or written whole, or a struct inside one, is left as it is, and its stage then fails to
 * compile. */
static bool
split_io_structs(nir_shader *nir, nir_variable_mode modes)
{
   bool progress = false;

   nir_foreach_variable_with_modes_safe (var, nir, modes) {
      const struct glsl_type *t = var->type;
      nir_variable *fields[SGXV_IO_STRUCT_FIELDS_MAX];
      unsigned n, location = var->data.location;
      bool whole = false;

      if (!glsl_type_is_struct(t) || (n = glsl_get_length(t)) > SGXV_IO_STRUCT_FIELDS_MAX)
         continue;
      for (unsigned i = 0; i < n; i++)
         if (glsl_type_is_struct_or_ifc(glsl_without_array(glsl_get_struct_field(t, i))))
            whole = true;
      if (whole)
         continue;
      for (unsigned i = 0; i < n; i++) {
         const struct glsl_type *ft = glsl_get_struct_field(t, i);

         fields[i] = nir_variable_clone(var, nir);
         fields[i]->type = ft;
         nir_variable_set_namef(nir, fields[i], "%s.%s", var->name ? var->name : "io",
                                glsl_get_struct_elem_name(t, i));
         fields[i]->data.location = location;
         location += glsl_count_attribute_slots(ft, false);
         nir_shader_add_variable(nir, fields[i]);
      }
      nir_foreach_function_impl (impl, nir) {
         nir_builder b = nir_builder_create(impl);

         nir_foreach_block (block, impl) {
            nir_foreach_instr_safe (instr, block) {
               if (instr->type != nir_instr_type_deref)
                  continue;
               nir_deref_instr *d = nir_instr_as_deref(instr);
               nir_deref_instr *parent = nir_deref_instr_parent(d);

               if (d->deref_type != nir_deref_type_struct || !parent ||
                   parent->deref_type != nir_deref_type_var || parent->var != var)
                  continue;
               b.cursor = nir_before_instr(instr);
               nir_def_rewrite_uses(&d->def,
                                    &nir_build_deref_var(&b, fields[d->strct.index])->def);
               nir_instr_remove(instr);
            }
         }
         nir_remove_dead_derefs_impl(impl);
         nir_foreach_block (block, impl)
            nir_foreach_instr (instr, block)
               if (instr->type == nir_instr_type_deref &&
                   nir_instr_as_deref(instr)->deref_type == nir_deref_type_var &&
                   nir_instr_as_deref(instr)->var == var)
                  whole = true;
         nir_progress(true, impl, nir_metadata_control_flow);
      }
      /* (read or written whole too: the variable stays for that) */
      if (!whole)
         exec_node_remove(&var->node);
      progress = true;
   }
   return progress;
}

/* the attribute slot a vertex input's load reads, -1 when it isn't one known */
static int
load_attr_slot(nir_intrinsic_instr *in)
{
   nir_deref_instr *d;
   nir_variable *var;

   if (in->intrinsic != nir_intrinsic_load_deref)
      return -1;
   d = nir_src_as_deref(in->src[0]);
   var = nir_deref_instr_get_variable(d);
   if (!var || var->data.mode != nir_var_shader_in || var->data.location < VERT_ATTRIB_GENERIC0)
      return -1;
   unsigned slot = var->data.location - VERT_ATTRIB_GENERIC0;

   if (d->deref_type == nir_deref_type_array && nir_src_is_const(d->arr.index)) {
      nir_deref_instr *up = nir_deref_instr_parent(d);

      slot += (unsigned)nir_src_as_uint(d->arr.index);
      /* (a matrix of an array of them) */
      if (up->deref_type == nir_deref_type_array) {
         if (!nir_src_is_const(up->arr.index))
            return -1;
         slot += (unsigned)nir_src_as_uint(up->arr.index) * glsl_count_attribute_slots(up->type, true);
      }
   } else if (d->deref_type != nir_deref_type_var) {
      return -1;
   }
   return slot < SGXV_VERTEX_ATTRS_MAX ? (int)slot : -1;
}

/* the attributes that aren't 32-bit words, fetched as the words their bytes are and unpacked: each
 * a variable of its own */
static bool
unpack_attrs(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   const struct desc_ctx *d = data;
   const int slot = load_attr_slot(in);

   if (slot < 0 || d->attrs[slot] == PIPE_FORMAT_NONE)
      return false;
   const unsigned words = DIV_ROUND_UP(util_format_get_blocksize(d->attrs[slot]), SGXV_DWORD_BYTES);
   const unsigned frac = nir_intrinsic_get_var(in, 0)->data.location_frac;
   const struct glsl_type *t = glsl_vector_type(GLSL_TYPE_UINT, words);
   nir_variable *raw = NULL;

   nir_foreach_shader_in_variable (var, b->shader)
      if (var->data.location == VERT_ATTRIB_GENERIC0 + slot && var->type == t && !var->data.location_frac)
         raw = var;
   if (raw && nir_intrinsic_get_var(in, 0) == raw)
      return false;
   if (!raw) {
      raw = nir_variable_create(b->shader, nir_var_shader_in, t, "raw");
      raw->data.location = VERT_ATTRIB_GENERIC0 + slot;
   }
   b->cursor = nir_before_instr(&in->instr);
   nir_def *v = sgxv_unpack_rgba(b, nir_load_var(b, raw), d->attrs[slot]);

   nir_def_replace(&in->def, nir_channels(b, v, BITFIELD_RANGE(frac, in->def.num_components)));
   return true;
}

/* ---- flat varyings ---- */

/* what a value of the vertex program is made of: a bit for each attribute slot, and gl_VertexIndex */
#define FROM_VERTEX_ID BITFIELD_BIT(SGXV_VERTEX_ATTRS_MAX)

struct from_ctx {
   uint32_t *defs;
   bool changed;
};

static bool
src_from(nir_src *src, void *data)
{
   uint32_t *from = ((void **)data)[1];

   *from |= ((struct from_ctx *)((void **)data)[0])->defs[src->ssa->index];
   return true;
}

/* The attribute slots (and gl_VertexIndex) that only the flat varyings are made of. No flat
 * iteration is known on the SGX544: a flat varying is iterated as any other, and gives its value when
 * the primitive's vertices all have it. So the draw gives them the first one's of what it is made of
 * (sgxv_draw.c gather). A varying made of what the others or the position are made of too is
 * interpolated. */
static void
flat_attrs(nir_shader *vs, const struct desc_ctx *d, struct sgxv_pipeline *p)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(vs);
   struct from_ctx c = {.changed = true};
   uint32_t flat = 0, smooth = 0;

   if (!d->flat)
      return;
   nir_index_ssa_defs(impl);
   c.defs = calloc(impl->ssa_alloc, sizeof(*c.defs));
   while (c.defs && c.changed) {
      uint32_t control = 0; /* what the program's branches are made of: in every phi */

      c.changed = false;
      nir_foreach_block (block, impl) {
         nir_if *nif = nir_block_get_following_if(block);

         if (nif)
            control |= c.defs[nif->condition.ssa->index];
      }
      nir_foreach_block (block, impl) {
         nir_foreach_instr (instr, block) {
            nir_intrinsic_instr *in =
               instr->type == nir_instr_type_intrinsic ? nir_instr_as_intrinsic(instr) : NULL;
            nir_def *def = nir_instr_def(instr);
            uint32_t from = instr->type == nir_instr_type_phi ? control : 0;
            void *data[] = {&c, &from};

            nir_foreach_src(instr, src_from, data);
            if (in && in->intrinsic == nir_intrinsic_load_vertex_id)
               from |= FROM_VERTEX_ID;
            if (in && load_attr_slot(in) >= 0)
               from |= BITFIELD_BIT(load_attr_slot(in));
            if (in && in->intrinsic == nir_intrinsic_store_deref) {
               const nir_variable *var = nir_intrinsic_get_var(in, 0);

               if (var && var->data.mode == nir_var_shader_out) {
                  if (var->data.location >= VARYING_SLOT_VAR0 &&
                      d->flat & BITFIELD_BIT(var->data.location - VARYING_SLOT_VAR0))
                     flat |= from;
                  else
                     smooth |= from;
               }
            }
            if (def && (from | c.defs[def->index]) != c.defs[def->index]) {
               c.defs[def->index] |= from;
               c.changed = true;
            }
         }
      }
   }
   free(c.defs);
   flat &= ~smooth;
   for (unsigned k = 0; k < p->n_attrs; k++)
      if (p->attrs[k].per_instance)
         flat &= ~BITFIELD_BIT(p->attrs[k].reg / SGXV_SLOT_DWORDS);
   p->flat_slots = flat & BITFIELD_MASK(SGXV_VERTEX_ATTRS_MAX);
   p->flat_vertex_id = flat & FROM_VERTEX_ID;
}

/* A flat float varying as a plain one: its values are made the same (flat_attrs), and one F32 set
 * iterates a value every vertex of the primitive has exactly,
 * where the split into two exact 16-bit rows (sgx_split_flat_float) would cost two sets and only
 * keep infinities, NaN payloads and denormals. Integers keep the split. */
static bool
unflat_floats(nir_shader *nir, nir_variable_mode modes)
{
   bool progress = false;

   nir_foreach_variable_with_modes (var, nir, modes) {
      if (var->data.location < VARYING_SLOT_VAR0 ||
          var->data.interpolation != INTERP_MODE_FLAT ||
          glsl_get_base_type(glsl_without_array(var->type)) != GLSL_TYPE_FLOAT)
         continue;
      var->data.interpolation = INTERP_MODE_NONE;
      progress = true;
   }
   /* (the variables alone change) */
   nir_shader_preserve_all_metadata(nir);
   return progress;
}

/*
 * A flat half (float16_t) varying as its 16 bits, a whole number 0 to 65535 that one F32 set
 * iterates exactly, the fragment program taking the bits back. As a value its sign could be lost:
 * the set's plane holds a flat value in its constant term alone, and 0 x + 0 y + -0 is +0
 * (16bit_storage.input_output_float_32_to_16 *_vert, a value under the half's range made -0). The
 * fragment program's variables say which are flat (d->flat for the vertex program, compiled
 * after it). Before sgxv_widen_io. A scalar or vector alone; an array or matrix of halves keeps
 * its value.
 */
#define SGXV_HALF_BITS_ROUND 0.5f /* an iterated whole number may come out a little off */

static bool
flat_half_bits(nir_shader *nir, const struct desc_ctx *d)
{
   const bool vertex = nir->info.stage == MESA_SHADER_VERTEX;
   const nir_variable_mode mode = vertex ? nir_var_shader_out : nir_var_shader_in;
   struct set *vars = _mesa_pointer_set_create(NULL);
   bool progress = false;

   nir_foreach_variable_with_modes (var, nir, mode) {
      if (var->data.location < VARYING_SLOT_VAR0 || !glsl_type_is_vector_or_scalar(var->type) ||
          glsl_get_base_type(var->type) != GLSL_TYPE_FLOAT16 ||
          (vertex ? !(d->flat & BITFIELD_BIT(var->data.location - VARYING_SLOT_VAR0))
                  : var->data.interpolation != INTERP_MODE_FLAT))
         continue;
      var->type = glsl_vector_type(GLSL_TYPE_FLOAT, glsl_get_vector_elements(var->type));
      /* (still flat: d->flat is the fragment program's; then one set, unflat_floats) */
      _mesa_set_add(vars, var);
   }
   if (!vars->entries) {
      _mesa_set_destroy(vars, NULL);
      return nir_no_progress(nir_shader_get_entrypoint(nir));
   }
   nir_fixup_deref_types(nir);
   nir_foreach_function_impl (impl, nir) {
      nir_builder b = nir_builder_create(impl);

      nir_foreach_block (block, impl)
         nir_foreach_instr_safe (instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            if (in->intrinsic != nir_intrinsic_store_deref && in->intrinsic != nir_intrinsic_load_deref)
               continue;
            nir_variable *var = nir_deref_instr_get_variable(nir_src_as_deref(in->src[0]));
            if (!var || !_mesa_set_search(vars, var))
               continue;
            if (in->intrinsic == nir_intrinsic_store_deref) {
               b.cursor = nir_before_instr(instr);
               nir_src_rewrite(&in->src[1], nir_u2f32(&b, in->src[1].ssa));
            } else {
               b.cursor = nir_after_instr(instr);
               in->def.bit_size = 32;
               nir_def *bits = nir_u2u16(&b, nir_f2u32(&b, nir_fadd_imm(&b, &in->def,
                                                                         SGXV_HALF_BITS_ROUND)));
               nir_def_rewrite_uses_after(&in->def, bits);
            }
            progress = true;
         }
      nir_progress(true, impl, nir_metadata_control_flow);
   }
   _mesa_set_destroy(vars, NULL);
   return progress;
}

/* a point's size when the program doesn't write it: 1 */
static void
write_point_size(nir_shader *nir)
{
   nir_builder b = nir_builder_at(nir_after_impl(nir_shader_get_entrypoint(nir)));

   nir_foreach_block (block, nir_shader_get_entrypoint(nir))
      nir_foreach_instr (instr, block)
         if (instr->type == nir_instr_type_intrinsic) {
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            nir_variable *var =
               in->intrinsic == nir_intrinsic_store_deref ? nir_intrinsic_get_var(in, 0) : NULL;

            if (var && var->data.mode == nir_var_shader_out && var->data.location == VARYING_SLOT_PSIZ)
               return;
         }
   nir_variable *size = nir_variable_create(nir, nir_var_shader_out, glsl_float_type(), "size");

   size->data.location = VARYING_SLOT_PSIZ;
   nir->info.outputs_written |= VARYING_BIT_PSIZ;
   nir_store_var(&b, size, nir_imm_float(&b, 1.0f), 1);
   nir_progress(true, b.impl, nir_metadata_control_flow);
}

/* the color attachment an output at loc is for, past FRAG_RESULT_DATA0 (FRAG_RESULT_COLOR is 0's); -1
 * for one that is not a color */
static int
color_att(int loc)
{
   return loc == FRAG_RESULT_COLOR ? 0 : loc >= FRAG_RESULT_DATA0 ? loc - FRAG_RESULT_DATA0 : -1;
}

/* The colors a fragment program writes, as the attachments store them: every write of the output at
 * location k (its components may be several variables', or an array's elements) gathered into one vec4
 * stored once, at the end, as the output of location k (sgxv_lower_color's, after select_color_output
 * has kept one). An output with no attachment (atts, a bit each) is not written. *outputs: the
 * attachments written. */
static bool
lower_color_output(nir_shader *nir, uint8_t atts, uint8_t *outputs)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_builder b = nir_builder_create(impl);
   nir_variable *tmp[SGXV_COLOR_ATTACHMENTS_MAX] = {0}, *tmp1 = NULL;
   enum glsl_base_type base[SGXV_COLOR_ATTACHMENTS_MAX];
   bool progress = false, any = false;

   *outputs = 0;
   nir_foreach_shader_out_variable_safe (var, nir) {
      const int k = color_att(var->data.location);
      const unsigned n = glsl_type_is_array(var->type) ? glsl_get_length(var->type) : 1;
      bool kept = false;

      if (k < 0)
         continue;
      /* (the second color of attachment 0, for a blend that reads it: sgxv_lower_color) */
      if (var->data.index && !k && (atts & BITFIELD_BIT(0))) {
         if (!tmp1)
            tmp1 = nir_local_variable_create(impl, glsl_vec4_type(), "sgxv_color1");
         any = true;
         continue;
      }
      for (unsigned i = 0; i < n && !var->data.index; i++) {
         if (k + i >= SGXV_COLOR_ATTACHMENTS_MAX || !(atts & BITFIELD_BIT(k + i)))
            continue;
         kept = true;
         if (!(*outputs & BITFIELD_BIT(k + i)))
            base[k + i] = glsl_get_base_type(glsl_without_array(var->type));
         *outputs |= BITFIELD_BIT(k + i);
      }
      if (!kept) {
         /* (nothing reads what becomes a temporary: its writes go as dead code) */
         var->data.mode = nir_var_shader_temp;
         progress = true;
         continue;
      }
      any = true;
   }
   if (progress)
      nir_fixup_deref_modes(nir);
   if (!any)
      return progress;
   u_foreach_bit (k, *outputs)
      tmp[k] = nir_local_variable_create(impl, glsl_vector_type(base[k], SGXV_VEC4_COMPS), "sgxv_color");
   nir_foreach_block (block, impl) {
      nir_foreach_instr_safe (instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);

         if ((in->intrinsic != nir_intrinsic_store_deref && in->intrinsic != nir_intrinsic_load_deref) ||
             !nir_deref_mode_is(nir_src_as_deref(in->src[0]), nir_var_shader_out))
            continue;
         nir_deref_instr *d = nir_src_as_deref(in->src[0]);
         nir_variable *var = nir_deref_instr_get_variable(d);
         const unsigned frac = var->data.location_frac;
         int k = color_att(var->data.location);

         if (k < 0)
            continue;
         /* (an array of outputs: an element at a known index is its location's; the program's arrays
          * of outputs are temporaries until their end, stage_nir) */
         if (d->deref_type != nir_deref_type_var)
            k = nir_src_is_const(d->arr.index) ? k + (int)nir_src_as_uint(d->arr.index) : -1;
         nir_variable *t = var->data.index                              ? tmp1
                           : k >= 0 && k < (int)SGXV_COLOR_ATTACHMENTS_MAX ? tmp[k]
                                                                         : NULL;

         b.cursor = nir_before_instr(instr);
         if (in->intrinsic == nir_intrinsic_load_deref) {
            /* (a program that changes some of its output reads the rest back) */
            nir_def_replace(&in->def, t ? nir_channels(&b, nir_load_var(&b, t),
                                                       BITFIELD_RANGE(frac, in->def.num_components))
                                        : nir_undef(&b, in->def.num_components, in->def.bit_size));
            continue;
         }
         if (t) {
            nir_def *v = in->src[1].ssa, *c[SGXV_VEC4_COMPS];

            for (unsigned i = 0; i < SGXV_VEC4_COMPS; i++)
               c[i] = i >= frac && i - frac < v->num_components ? nir_channel(&b, v, i - frac)
                                                               : nir_undef(&b, 1, 32);
            nir_store_var(&b, t, nir_vec(&b, c, SGXV_VEC4_COMPS),
                          (nir_intrinsic_write_mask(in) << frac) & BITFIELD_MASK(SGXV_VEC4_COMPS));
         }
         nir_instr_remove(instr);
      }
   }
   nir_foreach_shader_out_variable_safe (var, nir)
      if (color_att(var->data.location) >= 0)
         exec_node_remove(&var->node);
   nir_remove_dead_derefs_impl(impl);
   b.cursor = nir_after_impl(impl);
   u_foreach_bit (k, *outputs) {
      nir_variable *color = nir_variable_create(nir, nir_var_shader_out, tmp[k]->type, "sgxv_color");

      color->data.location = FRAG_RESULT_DATA0 + k;
      nir_store_var(&b, color, nir_load_var(&b, tmp[k]), BITFIELD_MASK(SGXV_VEC4_COMPS));
   }
   if (tmp1) {
      nir_variable *color1 = nir_variable_create(nir, nir_var_shader_out, tmp1->type, "sgxv_color1");

      color1->data.location = FRAG_RESULT_DATA0;
      color1->data.index = 1;
      nir_store_var(&b, color1, nir_load_var(&b, tmp1), BITFIELD_MASK(SGXV_VEC4_COMPS));
   }
   nir_progress(true, impl, nir_metadata_control_flow);
   return true;
}

/* A variant's color (sgxv_key.att): the output of attachment att is the program's one, location 0,
 * and the others' stores go (lower_color_output made each one store of its own) */
static void
select_color_output(nir_shader *nir, unsigned att)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   bool other = false;

   nir_foreach_shader_out_variable (var, nir)
      other |= color_att(var->data.location) > 0 && color_att(var->data.location) != (int)att;
   if (!att && !other)
      return;
   nir_foreach_block (block, impl) {
      nir_foreach_instr_safe (instr, block) {
         nir_intrinsic_instr *in =
            instr->type == nir_instr_type_intrinsic ? nir_instr_as_intrinsic(instr) : NULL;

         if (!in || in->intrinsic != nir_intrinsic_store_deref ||
             !nir_deref_mode_is(nir_src_as_deref(in->src[0]), nir_var_shader_out))
            continue;
         const int k = color_att(nir_intrinsic_get_var(in, 0)->data.location);

         if (k >= 0 && k != (int)att)
            nir_instr_remove(instr);
      }
   }
   nir_foreach_shader_out_variable_safe (var, nir) {
      const int k = color_att(var->data.location);

      if (k >= 0 && k != (int)att) {
         exec_node_remove(&var->node);
      } else if (k == (int)att) {
         var->data.location = FRAG_RESULT_DATA0;
         var->name = ralloc_asprintf(nir, "gl_out%d", FRAG_RESULT_DATA0);
      }
   }
   nir_remove_dead_derefs_impl(impl);
   nir_progress(true, impl, nir_metadata_control_flow);
   NIR_PASS(_, nir, nir_opt_dce);
}

/* a component of an attribute declared as a variable of its own (layout(component)): the attribute's */
static bool
whole_attr(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   nir_variable *var = in->intrinsic == nir_intrinsic_load_deref ? nir_intrinsic_get_var(in, 0) : NULL;

   (void)data;
   if (!var || var->data.mode != nir_var_shader_in || !glsl_type_is_vector_or_scalar(var->type))
      return false;
   bool shared = var->data.location_frac != 0;
   nir_variable *whole = NULL;

   nir_foreach_shader_in_variable (v, b->shader) {
      shared |= v != var && v->data.location == var->data.location;
      if (v->data.location == var->data.location && !v->data.location_frac &&
          v->type == glsl_vector_type(glsl_get_base_type(var->type), SGXV_VEC4_COMPS))
         whole = v;
   }
   if (!shared || whole == var)
      return false;
   if (!whole) {
      whole = nir_variable_create(b->shader, nir_var_shader_in,
                                  glsl_vector_type(glsl_get_base_type(var->type), SGXV_VEC4_COMPS), "whole");
      whole->data.location = var->data.location;
   }
   b->cursor = nir_before_instr(&in->instr);
   nir_def_replace(&in->def, nir_channels(b, nir_load_var(b, whole),
                                          BITFIELD_RANGE(var->data.location_frac, in->def.num_components)));
   return true;
}

static nir_def *
lattice_place(nir_builder *b)
{
   nir_def *at = nir_f2u32(b, nir_trim_vector(b, nir_load_frag_coord(b), 2));

   return nir_ior(b, nir_iand_imm(b, nir_channel(b, at, 0), 1),
                  nir_ishl_imm(b, nir_iand_imm(b, nir_channel(b, at, 1), 1), 1));
}

static void
cover(nir_builder *b, const struct coverage *cov, nir_def *mask)
{
   nir_def *bit = cov->four ? nir_ushr(b, mask, lattice_place(b)) : mask;

   nir_terminate_if(b, nir_ieq_imm(b, nir_iand_imm(b, bit, 1), 0));
}

static bool
lower_coverage_store(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   nir_variable *var = in->intrinsic == nir_intrinsic_store_deref ? nir_intrinsic_get_var(in, 0) : NULL;
   const struct coverage *cov = data;

   if (!var || var->data.mode != nir_var_shader_out)
      return false;
   b->cursor = nir_before_instr(&in->instr);
   if (var->data.location == FRAG_RESULT_SAMPLE_MASK) {
      cover(b, cov, nir_channel(b, in->src[1].ssa, 0));
      nir_instr_remove(&in->instr);
      return true;
   }
   const unsigned comp = SGXV_VEC4_COMPS - 1 - var->data.location_frac;

   if (!cov->alpha || (var->data.location != FRAG_RESULT_DATA0 && var->data.location != FRAG_RESULT_COLOR) ||
       var->data.index || comp >= in->src[1].ssa->num_components)
      return false;
   /* the alpha a pixel needs: an eighth, and a quarter more for each place, in the lattice's checked order */
   nir_def *least = nir_imm_float(b, 0.5f);

   if (cov->four) {
      const nir_const_value at[] = {nir_const_value_for_float(0.125, 32), nir_const_value_for_float(0.625, 32),
                                    nir_const_value_for_float(0.875, 32), nir_const_value_for_float(0.375, 32)};
      nir_def *place = lattice_place(b);

      least = nir_build_imm(b, 1, 32, &at[0]);
      for (unsigned k = 1; k < ARRAY_SIZE(at); k++)
         least = nir_bcsel(b, nir_ieq_imm(b, place, k), nir_build_imm(b, 1, 32, &at[k]), least);
   }
   nir_terminate_if(b, nir_flt(b, nir_channel(b, in->src[1].ssa, comp), least));
   return true;
}

/* a point's or a line's gl_FrontFacing */
static bool
lower_front_face(nir_builder *b, nir_intrinsic_instr *in, UNUSED void *data)
{
   nir_variable *var = in->intrinsic == nir_intrinsic_load_deref ? nir_intrinsic_get_var(in, 0) : NULL;

   if (in->intrinsic != nir_intrinsic_load_front_face &&
       !(var && var->data.mode == nir_var_system_value && var->data.location == SYSTEM_VALUE_FRONT_FACE))
      return false;
   b->cursor = nir_before_instr(&in->instr);
   nir_def_replace(&in->def, nir_imm_true(b));
   return true;
}

static void
lower_coverage(nir_shader *nir, struct coverage *cov)
{
   const uint32_t all = cov->four ? BITFIELD_MASK(SGXV_SAMPLES) : 1;

   if ((cov->mask & all) != all) {
      nir_builder b = nir_builder_at(nir_before_impl(nir_shader_get_entrypoint(nir)));

      cover(&b, cov, nir_imm_int(&b, cov->mask & all));
      nir_progress(true, b.impl, nir_metadata_none);
   }
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_coverage_store, nir_metadata_control_flow, cov);
}

/* the components of each attribute slot the vertex program reads (its shader_in loads) */
static void
attr_reads(nir_shader *nir, uint8_t reads[SGXV_VERTEX_ATTRS_MAX])
{
   memset(reads, 0, SGXV_VERTEX_ATTRS_MAX);
   nir_foreach_function_impl (impl, nir) {
      nir_foreach_block (block, impl) {
         nir_foreach_instr (instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);

            if (in->intrinsic != nir_intrinsic_load_deref)
               continue;
            nir_deref_instr *d = nir_src_as_deref(in->src[0]);
            nir_variable *var = nir_deref_instr_get_variable(d);

            if (!var || var->data.mode != nir_var_shader_in ||
                var->data.location < VERT_ATTRIB_GENERIC0)
               continue;
            const unsigned base = var->data.location - VERT_ATTRIB_GENERIC0;
            const unsigned slots = MAX2(glsl_count_attribute_slots(var->type, true), 1);
            const uint8_t mask = (uint8_t)nir_def_components_read(&in->def);
            unsigned first = base, last = base + slots - 1;

            /* a column or element: its slot alone, when the index is known */
            if (d->deref_type == nir_deref_type_array && nir_src_is_const(d->arr.index))
               first = last = base + (unsigned)nir_src_as_uint(d->arr.index);
            for (unsigned s = first; s <= last && s < SGXV_VERTEX_ATTRS_MAX; s++)
               reads[s] |= mask;
         }
      }
   }
}

/* The vertex DMAs of the pipeline's attributes (p->attrs, one an attribute until here): an
 * attribute the program doesn't read is not fetched; the defaults (0, 0, 0, 1) fill only the
 * components the program reads past its format's; and attributes next to each other in a
 * binding's memory and in the registers become one DMA (GSK's instance structs), each a whole
 * vec4 but the last, at most SGXV_FETCH_MERGE_DWORDS_MAX dwords. */
static void
plan_fetches(struct sgxv_pipeline *p, const struct desc_ctx *d, nir_shader *vs)
{
   uint8_t reads[SGXV_VERTEX_ATTRS_MAX];
   unsigned n = 0;

   attr_reads(vs, reads);
   for (unsigned k = 0; k < p->n_attrs; k++) {
      struct sgxv_vertex_attr a = p->attrs[k];
      const unsigned slot = a.reg / SGXV_SLOT_DWORDS;
      struct sgxv_vertex_attr *g = n ? &p->attrs[n - 1] : NULL;

      if (!reads[slot])
         continue;
      /* (one the program unpacks has every component there) */
      a.defaults = d->attrs[slot] == PIPE_FORMAT_NONE && util_last_bit(reads[slot]) > a.dwords;
      if (g && !g->defaults && g->binding == a.binding && g->per_instance == a.per_instance &&
          !(g->dwords % SGXV_SLOT_DWORDS) && a.offset == g->offset + g->dwords * sizeof(uint32_t) &&
          a.reg == g->reg + g->dwords && g->bytes == g->dwords * sizeof(uint32_t) && g->dwords + a.dwords <= SGXV_FETCH_MERGE_DWORDS_MAX) {
         g->dwords += a.dwords;
         g->bytes += a.bytes;
         g->defaults = a.defaults;
         continue;
      }
      p->attrs[n++] = a;
   }
   p->n_attrs = n;
}

static VkResult
stage_nir(struct sgxv_device *dev, const VkPipelineShaderStageCreateInfo *info,
          struct desc_ctx *d, void *mem, struct sgxv_pipeline *p, nir_shader **out)
{
   VkResult r = VK_SUCCESS;
   nir_shader *nir;

   if (info) {
      r = vk_pipeline_shader_stage_to_nir(&dev->vk, 0, info, &spirv_options, sgx_nir_options(), mem,
                                          out);
   } else {
      /* no fragment stage: one that writes nothing */
      nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, sgx_nir_options(), "sgxv none");

      ralloc_steal(mem, b.shader);
      *out = b.shader;
   }

   if (r != VK_SUCCESS)
      return r;
   nir = *out;
   if (nir->info.stage == MESA_SHADER_COMPUTE)
      sgxv_compute_prepare(nir, &p->cs);
   /* a vertex program's outputs written once, at its end: gl_clip_depth changes the position
    * stored there and not what the program reads back of it (vkcube's frag_pos =
    * gl_Position.xyz) */
   if (nir->info.stage == MESA_SHADER_VERTEX)
      NIR_PASS(_, nir, nir_lower_io_vars_to_temporaries, nir_shader_get_entrypoint(nir),
               nir_var_shader_out);
   /* an input read at an index the program computes (GSK's border colors, a mat4's column):
    * the inputs copied to temporaries first, whose indirect reads become a choice of the direct
    * ones (the attributes and varyings are read at fixed registers) */
   NIR_PASS(_, nir, nir_lower_io_vars_to_temporaries, nir_shader_get_entrypoint(nir),
            nir_var_shader_in);
   NIR_PASS(_, nir, nir_lower_global_vars_to_local);
   /* (a matrix or struct copy split into its vectors first: GSK's mat3x4 outputs) */
   NIR_PASS(_, nir, nir_split_var_copies);
   NIR_PASS(_, nir, nir_lower_var_copies);
   /* (16-bit inputs and outputs: storageInputOutput16; a flat half's bits first) */
   if (nir->info.stage == MESA_SHADER_VERTEX || nir->info.stage == MESA_SHADER_FRAGMENT)
      NIR_PASS(_, nir, flat_half_bits, d);
   sgxv_widen_io(nir);
   if (nir->info.stage == MESA_SHADER_FRAGMENT) {
      if (d->faces_front)
         NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_front_face, nir_metadata_control_flow, NULL);
      lower_coverage(nir, &d->coverage);
      NIR_PASS(_, nir, nir_remove_dead_variables, nir_var_shader_out, NULL);
      /* (an array of colors goes through temporaries: its elements are each an attachment's) */
      bool arrays = false;

      nir_foreach_shader_out_variable (var, nir)
         arrays |= color_att(var->data.location) >= 0 && glsl_type_is_array(var->type);
      if (arrays) {
         NIR_PASS(_, nir, nir_lower_io_vars_to_temporaries, nir_shader_get_entrypoint(nir),
                  nir_var_shader_out);
         NIR_PASS(_, nir, nir_lower_global_vars_to_local);
         NIR_PASS(_, nir, nir_split_var_copies);
         NIR_PASS(_, nir, nir_lower_var_copies);
      }
      NIR_PASS(_, nir, lower_color_output, d->colors, &d->outputs);
      NIR_PASS(_, nir, nir_lower_global_vars_to_local);
   }
   if (nir->info.stage != MESA_SHADER_COMPUTE)
      NIR_PASS(_, nir, split_io_structs,
            nir->info.stage == MESA_SHADER_VERTEX ? nir_var_shader_out : nir_var_shader_in);
   if (nir->info.stage == MESA_SHADER_FRAGMENT)
      nir_foreach_shader_in_variable (var, nir)
         if (var->data.location >= VARYING_SLOT_VAR0 && var->data.interpolation == INTERP_MODE_FLAT)
            d->flat |= BITFIELD_RANGE(var->data.location - VARYING_SLOT_VAR0,
                                      MAX2(glsl_count_attribute_slots(var->type, false), 1));
   NIR_PASS(_, nir, unflat_floats,
            nir->info.stage == MESA_SHADER_VERTEX ? nir_var_shader_out : nir_var_shader_in);
   NIR_PASS(_, nir, nir_lower_indirect_derefs_to_if_else_trees,
            nir_var_function_temp | nir_var_shader_temp, SGXV_INDIRECT_TREE_LEN_MAX);
   NIR_PASS(_, nir, nir_lower_system_values);
   /* (frexp as the exponent's bits: the backend has no selection for it) */
   NIR_PASS(_, nir, nir_lower_frexp);
   if (nir->info.stage == MESA_SHADER_COMPUTE)
      sgxv_compute_sysvals(nir, &p->cs);
   NIR_PASS(_, nir, nir_lower_vars_to_ssa);
   NIR_PASS(_, nir, nir_opt_dce);
   NIR_PASS(_, nir, nir_remove_dead_variables, nir_var_function_temp, NULL);
   if (nir->info.stage == MESA_SHADER_VERTEX) {
      NIR_PASS(_, nir, nir_shader_intrinsics_pass, whole_attr, nir_metadata_control_flow, NULL);
      NIR_PASS(_, nir, nir_remove_dead_variables, nir_var_shader_in, NULL);
      /* (a whole-vector store after vars_to_ssa: split ones are not rewritten) */
      NIR_PASS(_, nir, nir_shader_intrinsics_pass, gl_clip_depth,
               nir_metadata_control_flow, NULL);
      if (d->points)
         write_point_size(nir);
      if (d->point_coord)
         write_point_varying(nir, d);
      NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_base_instance, nir_metadata_control_flow,
               NULL);
   }
   if (nir->info.stage == MESA_SHADER_FRAGMENT) {
      /* (an input attachment of a render of views: its layer of the view, gl_ViewIndex) */
      const nir_input_attachment_options input = {.use_view_id_for_layer = d->multiview};

      NIR_PASS(_, nir, nir_lower_input_attachments, &input);
      NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_fragment_values, nir_metadata_control_flow, d);
   }
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_view_index, nir_metadata_control_flow, d);
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_subgroup, nir_metadata_control_flow, NULL);
   sgxv_lower_integers(nir);
   /* the descriptors and push constants as the compiler numbers them */
   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_push_const,
            nir_address_format_32bit_offset);
   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_ubo | nir_var_mem_ssbo,
            nir_address_format_32bit_index_offset);
   /* (8- and 16-bit values of buffers and push constants: sgxv_narrow.c) */
   if (!sgxv_lower_narrow(nir) && !d->why)
      d->why = "an 8- or 16-bit value other than a buffer's or a push constant's";
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_descriptor,
            nir_metadata_control_flow, d);
   NIR_PASS(_, nir, nir_opt_copy_prop);
   NIR_PASS(_, nir, nir_opt_constant_folding);
   NIR_PASS(_, nir, nir_opt_dce);
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_push_constant,
            nir_metadata_control_flow, d);
   /* (twice: the choice's reads are of known buffers) */
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_buffer, nir_metadata_none, d);
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_buffer, nir_metadata_none, d);
   for (bool again = true; again;) {
      again = false;
      NIR_PASS(again, nir, nir_shader_tex_pass, split_tex_arrays, nir_metadata_control_flow, NULL);
   }
   NIR_PASS(_, nir, nir_shader_tex_pass, lower_tex_deref,
            nir_metadata_control_flow, d);
   for (bool again = true; again;) {
      again = false;
      NIR_PASS(again, nir, nir_shader_intrinsics_pass, split_image_arrays, nir_metadata_none, NULL);
   }
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_image_deref, nir_metadata_control_flow, d);
   NIR_PASS(_, nir, nir_opt_dce);
   if (nir->info.stage == MESA_SHADER_COMPUTE && !d->why) {
      d->why = sgxv_compute_wrap(nir, &p->cs);
      BITSET_SET(d->values, SGXV_QUAD_K);
      if (p->cs.stride)
         BITSET_SET(d->values, SGXV_SCRATCH_K);
   }
   NIR_PASS(_, nir, nir_remove_dead_variables,
            nir_var_uniform | nir_var_image | nir_var_mem_ubo | nir_var_mem_ssbo | nir_var_mem_push_const, NULL);
   if (d->why)
      return vk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT, "sgxv: %s", d->why);
   nir->info.num_ubos = d->p->n_ubos;

   if (nir->info.stage == MESA_SHADER_VERTEX) {
      flat_attrs(nir, d, p);
      plan_fetches(p, d, nir);
      NIR_PASS(_, nir, nir_shader_intrinsics_pass, unpack_attrs, nir_metadata_control_flow, d);
      NIR_PASS(_, nir, nir_opt_dce);
      NIR_PASS(_, nir, nir_remove_dead_variables, nir_var_shader_in, NULL);

      const struct {
         nir_intrinsic_op op;
         int *reg;
      } index[] = {
         {nir_intrinsic_load_vertex_id, &p->vertex_id_reg},
         {nir_intrinsic_load_instance_id, &p->instance_id_reg},
      };

      for (unsigned k = 0; k < ARRAY_SIZE(index); k++) {
         struct index_attr ia = {.op = index[k].op};
         const int slot = reads_intrinsic(nir, ia.op) ? free_attr_slot(nir) : -1;

         if (!reads_intrinsic(nir, ia.op))
            continue;
         if (slot < 0)
            return vk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT,
                             "sgxv: no attribute slot left for gl_VertexIndex or gl_InstanceIndex");
         ia.var = nir_variable_create(nir, nir_var_shader_in, glsl_int_type(), "index");
         ia.var->data.location = VERT_ATTRIB_GENERIC0 + slot;
         NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_index, nir_metadata_control_flow, &ia);
         *index[k].reg = (int)(SGXV_SLOT_DWORDS * slot);
      }
      fetch_values(nir, d, p);
   }
   if (reads_intrinsic(nir, nir_intrinsic_load_vertex_id_zero_base) ||
       reads_intrinsic(nir, nir_intrinsic_load_base_vertex) ||
       reads_intrinsic(nir, nir_intrinsic_load_first_vertex))
      return vk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT, "sgxv: a base vertex is not run yet");
   name_io(nir);
   if (sgxv_debug & SGXV_DEBUG_NIR)
      nir_print_shader(nir, stderr);
   return VK_SUCCESS;
}

/* ---- variants ---- */

/* SGXV_DUMP_CODE=dir: each compiled program's words to dir/{vs,fs}-N.code, "hi lo" hex an
 * instruction, as the gallium driver's SGX_DUMP_CODE writes them (sgx2-disasm -x reads them), and a
 * line on stderr with its instruction count, temporaries and iterations */
#define SGXV_DUMP_PATH_MAX 512u
#define SGXV_WORD_HI_SHIFT 32u

static void
dump_code(const struct sgx_shader *out, bool vertex)
{
   static unsigned seq;
   const char *dir = getenv("SGXV_DUMP_CODE");
   char path[SGXV_DUMP_PATH_MAX];
   FILE *fp;

   if (!dir)
      return;
   snprintf(path, sizeof(path), "%s/%s-%u.code", dir, vertex ? "vs" : "fs", seq++);
   fp = fopen(path, "w");
   if (!fp)
      return;
   for (unsigned i = 0; i < out->n_code; i++)
      fprintf(fp, "%08x %08x\n", (unsigned)(out->code[i] >> SGXV_WORD_HI_SHIFT),
              (unsigned)out->code[i]);
   fclose(fp);
   fprintf(stderr, "sgxv code: %s: %u instructions, %u temporaries, %u iterations\n", path,
           out->n_code, out->n_temps, out->n_iters);
}

/* what a compile made besides its program: the words and the secondary's sa values' places and nodes
 * (to tell whether two compiles made the same program, learn_hoisted), the hoisted expressions */
struct compiled {
   bool code_wanted; /* the caller's: keep the words too */
   uint64_t *code;
   unsigned n_code, n_sec;
   uint8_t sec_reg[SGXWS_544_SA_MAX];
   int16_t sec_node[SGXWS_544_SA_MAX];
   uint32_t sec_lit[SGXWS_544_SA_MAX]; /* a literal's bits (0 a hoisted value's) */
   struct sgx_hoist_node *hoist;
   unsigned n_hoist;
   /* the compiler folded a constant from uniform values (sgx_shader.uniform_folded): a packed color
    * of them, say, which a changed value need not change (1.0 and 1.125 both pack to 255) */
   bool folded;
};

static void
compiled_free(struct compiled *c)
{
   free(c->code);
   free(c->hoist);
   memset(c, 0, sizeof(*c));
}

static bool
compiled_same(const struct compiled *a, const struct compiled *b)
{
   return a->code && b->code && a->n_code == b->n_code && a->n_sec == b->n_sec && a->n_hoist == b->n_hoist &&
          !memcmp(a->code, b->code, a->n_code * sizeof(*a->code)) &&
          !memcmp(a->sec_reg, b->sec_reg, a->n_sec * sizeof(*a->sec_reg)) &&
          !memcmp(a->sec_node, b->sec_node, a->n_sec * sizeof(*a->sec_node)) &&
          !memcmp(a->sec_lit, b->sec_lit, a->n_sec * sizeof(*a->sec_lit));
}

static void
compiled_keep(const struct sgx_shader *out, struct compiled *c)
{
   c->n_code = out->n_code;
   c->code = c->code_wanted && out->n_code ? malloc(out->n_code * sizeof(*c->code)) : NULL;
   if (c->code)
      memcpy(c->code, out->code, out->n_code * sizeof(*c->code));
   c->n_sec = MIN2(out->n_sec_sa, SGXWS_544_SA_MAX);
   for (unsigned k = 0; k < c->n_sec; k++) {
      c->sec_reg[k] = out->sec_sa_reg[k];
      c->sec_node[k] = out->sec_sa_node[k];
      c->sec_lit[k] = out->sec_sa_node[k] < 0 ? out->sec_sa[k] : 0;
   }
   c->n_hoist = out->n_hoist;
   c->folded = out->uniform_folded;
   c->hoist = out->n_hoist ? malloc(out->n_hoist * sizeof(*c->hoist)) : NULL;
   if (c->hoist)
      memcpy(c->hoist, out->hoist, out->n_hoist * sizeof(*c->hoist));
   else
      c->n_hoist = 0;
}

/* the attribute dwords a pipeline's vertex task fetches: an attribute past the ones the program reads
 * (the fetched slots are the bound) */
static uint32_t
fetched_dwords(const struct sgxv_pipeline *p)
{
   const int last = MAX2(p->vertex_id_reg, p->instance_id_reg);
   uint32_t dwords = last >= 0 ? (uint32_t)last + SGXV_SLOT_DWORDS : 0;

   if (p->values_reg >= 0)
      dwords = MAX2(dwords, (uint32_t)p->values_reg + SGXV_FETCHED_SLOTS(p->n_fetched) * SGXV_SLOT_DWORDS);
   for (unsigned k = 0; k < p->n_attrs; k++)
      dwords = MAX2(dwords, p->attrs[k].reg + ALIGN_POT(p->attrs[k].dwords, SGXV_SLOT_DWORDS));
   return dwords;
}

/* a spilling vertex program's scratch (sgxv_vertex_spill_bytes), aligned to its size so the program's
 * region key ORs into its address (sgx2_compile.c s2_spill_prologue) */
static VkResult
vertex_spill_bo(struct sgxv_device *dev)
{
   /* (the slot probe's area past the scratch's twice: SGXV_VS_SLOT_PROBE_SCAN_MIN at least) */
   const uint32_t scan = MAX2((uint32_t)debug_get_num_option("SGXV_VERTEX_SPILL_SCAN", 0),
                              getenv(SGXV_VS_SLOT_PROBE_ENV) ? SGXV_VS_SLOT_PROBE_SCAN_MIN : 0u);
   const uint32_t mult = scan && util_is_power_of_two_nonzero(scan) ? scan : 1u;
   const uint32_t bytes = sgxv_vertex_spill_bytes(dev) * mult;
   int e = 0;

   if (sgxws_bo_valid(&dev->vertex_spill))
      return VK_SUCCESS;
   simple_mtx_lock(&dev->pdev->ws_lock);
   if (!sgxws_bo_valid(&dev->vertex_spill)) {
      e = sgxws_bo_alloc(dev->pdev->ws, &dev->vertex_spill, SGXWS_MEM_VERTEX, bytes, bytes);
      if (!e && scan) {
         dev->vertex_spill_scan = mult;
         for (uint32_t k = 0; k < bytes / sizeof(uint32_t); k++)
            dev->vertex_spill.map[k] = SGXV_VERTEX_SPILL_GUARD;
         sgxws_bo_cpu_written(&dev->vertex_spill);
      }
   }
   simple_mtx_unlock(&dev->pdev->ws_lock);
   return e ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_SUCCESS;
}

static VkResult
compile_variant(struct sgxv_device *dev, struct sgxv_pipeline *p, bool vertex,
                const struct sgxv_key *key, struct sgxws_prog *prog, struct compiled *made)
{
   const struct sgxv_path *path = dev->pdev->sgx_path;
   struct sgxv_stage *st = vertex ? &p->vs : &p->fs;
   nir_shader *nir = nir_shader_clone(NULL, st->nir);
   struct sgx_compile_options opts = {
      .layout = &layout,
      .core = dev->pdev->core,
      .usse2 = path->usse2,
      .driver_consts = true,
      /* SPIR-V's integers and booleans in the integer units; the push constants' and uniform
       * buffers' integers are their words as they are */
      .native_integers = true,
      /* (Vulkan keeps IEEE 754's infinities: inf == inf) */
      .exact_inf_equal = true,
      .saturate_f2i = true,
      .int_uniform_words = true,
      /* SGXV_DEBUG=nir: the lowered NIR too, as the compiler takes it to the backend */
      .verbose = (sgxv_debug & SGXV_DEBUG_NIR) != 0,
   };
   const char *why = NULL;
   struct sgx_shader out = {0};
   VkResult r = VK_SUCCESS;

   if (!nir)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   if (path->compile_options)
      path->compile_options(&opts, vertex);
   if (vertex)
      opts.vertex_attr_dwords = fetched_dwords(p);
   /* a draw whose side effects a draw of their own made (sgxv_cmd.c "Late tests") */
   if (!vertex && key->no_stores)
      NIR_PASS(_, nir, sgxv_drop_stores);
   if (!vertex && key->effects)
      NIR_PASS(_, nir, sgxv_drop_depth_output);
   /* the draw's values: push constants, then the uniform buffers' addresses */
   opts.uniform_values = key->values;
   opts.uniform_dwords = SGXV_VALUES_MAX;
   /* (made again for other values: what the stage's first such compile chose, not the choice again) */
   opts.sel_fold_choice = st->sel_fold_choice;
   /* the texture units: their words written by a pixel program's draw's secondary to sa for its dependent
    * reads (the gallium driver's USSE2 defaults, sgx_program.c), by a vertex program itself */
   uint32_t words[SGXV_TEX_UNITS_MAX][SGX_DEP_TEX_WORDS];
   const uint32_t units = vertex ? p->vs_units : p->fs_units;

   if (units) {
      /* (textureGatherOffsets: four gathers, one at each offset, sgxv_lower_tex's) */
      const nir_lower_tex_options tg4 = {.lower_tg4_offsets = true};

      NIR_PASS(_, nir, nir_lower_tex, &tg4);
      NIR_PASS(_, nir, sgxv_lower_tex, key->tex);
      memset(words, 0, sizeof(words));
      u_foreach_bit (u, units) {
         memcpy(words[u], key->tex[u].t, sizeof(words[u]));
         opts.tex_bgra |= key->tex[u].bgra ? BITFIELD_BIT(u) : 0;
         opts.tex_float |= key->tex[u].is_float ? BITFIELD_BIT(u) : 0;
      }
      opts.dep_tex_mask = units;
      opts.dep_tex_words = (const uint32_t(*)[SGX_DEP_TEX_WORDS])words;
   }
   if (p->n_images) {
      NIR_PASS(_, nir, sgxv_lower_images, key->image, p->cs.locked && !vertex);
      sgxv_lower_integers(nir);
   }
   if (p->cs.quad && !vertex) {
      nir_builder b = nir_builder_at(nir_before_impl(nir_shader_get_entrypoint(nir)));

      sgxv_gate_stores(nir, sgxv_compute_leads(&b), dev->sink.va);
   } else if (vertex || !p->cs.serial) {
      /* (a serial dispatch's one pixel is its group's first) */
      sgxv_flatten(nir, dev->sink.va);
   }
   if (!vertex) {
      opts.dep_state_sa = true;
      opts.dep_variant = SGX_DEP_VARIANT_STATE_FIRST;
      opts.dep_pa0 = true;
      opts.front_face_invert = key->front_invert;
      opts.front_sa = SGXV_FRONT_SA_READ;
      opts.discard_keeps_tile = key->keeps_tile;
      const struct sgxv_format *color = key->att < SGXV_COLOR_ATTACHMENTS_MAX ? p->colors[key->att] : NULL;

      select_color_output(nir, key->att);
      if (color && color->color == SGXV_COLOR_KIND_PLANES) {
         sgxv_select_plane(nir, color, key->plane);
         color = sgxv_format(color->plane_format);
      }
      if (color && sgxv_lower_color(nir, color, &key->blend, key->blend_constants, key->keeps_tile))
         opts.rt_packed = 1;
      else
         opts.blend = key->blend;
   }

   /* SGXV_VS_SLOT_PROBE=INDEX (debug, hex): each vertex instance first stores what ldr #INDEX and some g
    * registers read, to its `l` slot past the vertex scratch (SGX_VS_PROBE_SLOT; printed at the
    * device's end with the scan) */
   if (vertex && getenv(SGXV_VS_SLOT_PROBE_ENV) && vertex_spill_bo(dev) == VK_SUCCESS) {
      opts.vs_probe = SGX_VS_PROBE_SLOT;
      opts.vs_probe_va = (uint32_t)dev->vertex_spill.va + sgxv_vs_slot_probe_offset(dev);
      opts.vs_probe_src_va = (uint32_t)strtoul(getenv(SGXV_VS_SLOT_PROBE_ENV), NULL, 16);
   }
   /* a USSE2 vertex program past its window is compiled again to spill to the device's own scratch,
    * whose address is in its words (sgxv_vertex_spills) */
   nir_shader *again = vertex && sgxv_vertex_spills(dev) ? nir_shader_clone(NULL, nir) : NULL;
   bool compiled = !sgx_compile(nir, &opts, p->vary, &out);

   if (!compiled && again && vertex_spill_bo(dev) == VK_SUCCESS) {
      sgx_shader_free(&out);
      memset(&out, 0, sizeof(out));
      opts.spill = true;
      opts.vertex_spill_base = (uint32_t)dev->vertex_spill.va;
      compiled = !sgx_compile(again, &opts, p->vary, &out);
      if (compiled && out.spill_dwords)
         dev->vertex_spill_s = MAX2(dev->vertex_spill_s, out.spill_slot_bytes);
   }
   ralloc_free(again);

   if (compiled) {
      if (st->sel_fold_choice == SGX_SEL_FOLD_CHOICE_NONE)
         st->sel_fold_choice = out.sel_fold_choice;
      dump_code(&out, vertex);
      if (made)
         compiled_keep(&out, made);
   }
   if (!compiled) {
      r = vk_errorf(
         dev, VK_ERROR_UNKNOWN, "sgxv: the %s shader didn't compile: %s",
         vertex ? "vertex" : "fragment", out.log ? out.log : "(no log)");
   } else if (!path->finish_shader(dev, &out, vertex, key->values, SGXV_VALUES_MAX, prog, &why)) {
      r = vk_errorf(dev, VK_ERROR_UNKNOWN,
                    "sgxv: the %s shader can't be drawn on %s yet: %s",
                    vertex ? "vertex" : "fragment", dev->pdev->core->name, why);
   } else if (vertex) {
      const uint32_t dwords = fetched_dwords(p);

      if (prog->attr_dwords < dwords)
         prog->attr_dwords = prog->in_dwords = dwords;
   }
   sgx_shader_free(&out);
   ralloc_free(nir);
   return r;
}

void
sgxv_variant_unref(struct sgxv_device *dev, const struct sgxws_prog *prog)
{
   struct sgxv_variant *v = prog ? container_of(prog, struct sgxv_variant, prog) : NULL;

   if (!v || !p_atomic_dec_zero(&v->refs))
      return;
   /* (the code goes once the renders that ran it are done: sgxws_code_free) */
   simple_mtx_lock(&dev->pdev->ws_lock);
   sgxws_code_free(dev->code_ctx, v->prog.code);
   simple_mtx_unlock(&dev->pdev->ws_lock);
   free(v->hoist);
   free(v);
}

/*
 * A draw's key is found by its words: the fields of struct sgxv_key that the stage's program can
 * read, in a fixed order (the values the stage reads, the texture units it samples, the images, then
 * the fields past them). The rest of a draw's key is 0 (draw_keys), so two keys with the same words
 * are the same key, and a lookup hashes and compares tens of words, not the whole key.
 */
#define SGXV_KEY_TAIL_WORDS                                                                         \
   DIV_ROUND_UP(sizeof(struct sgxv_key) - SGXV_KEY_TAIL_OFFSET, sizeof(uint32_t))
#define SGXV_TEX_UNIT_WORDS   (sizeof(struct sgxv_tex_unit) / sizeof(uint32_t))
#define SGXV_IMAGE_UNIT_WORDS (sizeof(struct sgxv_image_unit) / sizeof(uint32_t))
static_assert(sizeof(struct sgxv_tex_unit) % sizeof(uint32_t) == 0, "a texture unit is whole words");
static_assert(sizeof(struct sgxv_image_unit) % sizeof(uint32_t) == 0, "an image unit is whole words");

/* the words a variant is found by: the values the stage reads but those of skip (NULL none), then the rest */
static unsigned
key_words(const struct sgxv_pipeline *p, bool vertex, const struct sgxv_key *key, const BITSET_WORD *skip,
          uint32_t w[SGXV_KEY_WORDS_MAX])
{
   const struct sgxv_stage *st = vertex ? &p->vs : &p->fs;
   const uint32_t units = vertex ? p->vs_units : p->fs_units;
   unsigned n = 0;

   for (unsigned k = 0; k < SGXV_VALUES_MAX; k++)
      if (BITSET_TEST(st->values, k) && !(skip && BITSET_TEST(skip, k)))
         w[n++] = key->values[k];
   u_foreach_bit (u, units) {
      memcpy(&w[n], &key->tex[u], sizeof(key->tex[u]));
      n += SGXV_TEX_UNIT_WORDS;
   }
   for (unsigned k = 0; k < p->n_images; k++) {
      memcpy(&w[n], &key->image[k], sizeof(key->image[k]));
      n += SGXV_IMAGE_UNIT_WORDS;
   }
   w[n + SGXV_KEY_TAIL_WORDS - 1] = 0;
   memcpy(&w[n], (const uint8_t *)key + SGXV_KEY_TAIL_OFFSET, sizeof(*key) - SGXV_KEY_TAIL_OFFSET);
   return n + SGXV_KEY_TAIL_WORDS;
}

/* the index's key: a variant's n_words, then its words */
static uint32_t
variant_hash(const void *key)
{
   const uint32_t *k = key;

   return _mesa_hash_data(k + 1, k[0] * sizeof(uint32_t));
}

static bool
variant_equal(const void *a, const void *b)
{
   const uint32_t *x = a, *y = b;

   if (x[0] != y[0])
      return false;
   for (uint32_t i = 1; i <= x[0]; i++)
      if (x[i] != y[i])
         return false;
   return true;
}

/* the stage's index made again from its variants */
static void
stage_index(struct sgxv_stage *st)
{
   _mesa_hash_table_clear(st->index, NULL);
   util_dynarray_foreach (&st->variants, struct sgxv_variant *, it)
      _mesa_hash_table_insert_pre_hashed(st->index, (*it)->hash, &(*it)->n_words, *it);
}

/* past kept variants, those no command buffer draws with go, but the newest */
static void
stage_trim(struct sgxv_device *dev, struct sgxv_stage *st, unsigned kept)
{
   const unsigned n = util_dynarray_num_elements(&st->variants, struct sgxv_variant *);
   struct sgxv_variant **v = util_dynarray_begin(&st->variants);
   unsigned to = 0;

   if (n <= kept)
      return;
   for (unsigned k = 0; k < n; k++) {
      if (k < n - kept / 2 && p_atomic_read(&v[k]->refs) == 1)
         sgxv_variant_unref(dev, &v[k]->prog);
      else
         v[to++] = v[k];
   }
   st->variants.size = to * sizeof(*v);
   if (to != n)
      stage_index(st);
}

/*
 * Hoisted values. A pixel program reads a buffer's address or size where its hoisted expressions do
 * (sgx2_hoist.c): the draw's secondary writes the value to sa, and the program's words don't have it. Then
 * a draw with another buffer bound can draw with the same program, its sa values worked out from its own
 * values (sgxv_variant_xsa): one with 64 KiB of a uniform buffer in 1 KiB descriptor sets made a 9 KiB
 * variant a set. Whether the words have them is told by compiling the program for the first key and for the
 * same key with those values changed: the same words and secondary, they are hoisted only. Run once a
 * pipeline, before its first variant. SGXV_NO_HOISTED_VALUES=1: off.
 */
#define SGXV_HOIST_PROBE_XOR 0x00101000u /* what the second compile's values are changed by (4-byte aligned) */

/* whether the core's pixel programs have hoisted expressions (the SGX544's secondary sa values) */
static bool
path_hoists(const struct sgxv_device *dev)
{
   return dev->pdev->sgx_path->usse2;
}

/* whether two compiles' programs are the same but for where their code went and their hoisted values: a
 * value in the primary's sa values (sa544), or anything else the program takes from it, is not hoisted (a
 * push constant color written as it is, multiple_clears_within_render_pass) */
static bool
progs_same(const struct sgxws_prog *a, const struct sgxws_prog *b)
{
   struct sgxws_prog x, y;

   memcpy(&x, a, sizeof(x));
   memcpy(&y, b, sizeof(y));

   x.code = y.code = 0;
   x.code_fprint = y.code_fprint = 0;
   x.sec = y.sec = 0;
   memset(x.xsa544, 0, sizeof(x.xsa544));
   memset(y.xsa544, 0, sizeof(y.xsa544));
   return !memcmp(&x, &y, sizeof(x));
}

/* (the first compile, for key, is the first variant's: *first and *first_made, when it returns true) */
static bool
learn_hoisted(struct sgxv_device *dev, struct sgxv_pipeline *p, const struct sgxv_key *key,
              BITSET_WORD *hoisted, struct sgxws_prog *first, struct compiled *first_made)
{
   struct sgxv_stage *st = &p->fs;
   BITSET_DECLARE(cand, SGXV_VALUES_MAX);
   bool any = false;

   memset(hoisted, 0, BITSET_WORDS(SGXV_VALUES_MAX) * sizeof(BITSET_WORD));
   if (getenv("SGXV_NO_HOISTED_VALUES"))
      return false;
   BITSET_ZERO(cand);
   for (unsigned k = 0; k < SGXV_VALUES_MAX; k++) {
      if (BITSET_TEST(st->values, k) && fetched_value(k)) {
         BITSET_SET(cand, k);
         any = true;
      }
   }
   if (!any)
      return false;
   struct sgxv_key *alt = malloc(sizeof(*alt));
   struct compiled a = {.code_wanted = true}, b = {.code_wanted = true};
   struct sgxws_prog pa, pb;
   bool ok_a = false, ok_b = false;

   /* (zeroed whole, padding too: progs_same compares their bytes) */
   memset(&pa, 0, sizeof(pa));
   memset(&pb, 0, sizeof(pb));
   if (alt) {
      *alt = *key;
      for (unsigned k = 0; k < SGXV_VALUES_MAX; k++)
         if (BITSET_TEST(cand, k))
            alt->values[k] ^= SGXV_HOIST_PROBE_XOR;
      ok_a = compile_variant(dev, p, false, key, &pa, &a) == VK_SUCCESS;
      ok_b = ok_a && compile_variant(dev, p, false, alt, &pb, &b) == VK_SUCCESS;
   }
   if (ok_a && ok_b && !a.folded && compiled_same(&a, &b) && progs_same(&pa, &pb)) {
      memcpy(hoisted, cand, sizeof(cand));
   }
   if (ok_b) {
      simple_mtx_lock(&dev->pdev->ws_lock);
      sgxws_code_free(dev->code_ctx, pb.code);
      simple_mtx_unlock(&dev->pdev->ws_lock);
   }
   compiled_free(&b);
   free(alt);
   if (ok_a) {
      *first = pa;
      *first_made = a;
   } else {
      compiled_free(&a);
   }
   return ok_a;
}

bool
sgxv_variant_xsa(const struct sgxv_pipeline *p, const struct sgxws_prog *prog, const struct sgxv_key *key,
                 uint32_t xsa[SGXWS_544_SA_MAX])
{
   const struct sgxv_variant *v = prog ? container_of(prog, struct sgxv_variant, prog) : NULL;
   uint32_t vals[SGX_HOIST_NODES_MAX];

   if (!v || !v->n_hoist || !v->hoisted_values ||
       !sgx_hoist_eval(v->hoist, v->n_hoist, key->values, SGXV_VALUES_MAX, vals))
      return false;
   for (unsigned k = 0; k < prog->n_xsa544 && k < SGXWS_544_SA_MAX; k++)
      xsa[k] = v->xsa_node[k] >= 0 && (unsigned)v->xsa_node[k] < v->n_hoist ? vals[v->xsa_node[k]]
                                                                            : prog->xsa544[k];
   return true;
}

const struct sgxws_prog *
sgxv_pipeline_variant(struct sgxv_device *dev, struct sgxv_pipeline *p,
                      bool vertex, const struct sgxv_key *key)
{
   struct sgxv_stage *st = vertex ? &p->vs : &p->fs;
   struct sgxv_variant *v = NULL;
   uint32_t probe[1 + SGXV_KEY_WORDS_MAX];

   struct sgxws_prog first;
   struct compiled first_made;
   bool have_first = false;
   const BITSET_WORD *skip = NULL;
   uint16_t family = 0;

   simple_mtx_lock(&p->lock);
   if (!vertex && st->last_family) {
      /* (the last key's family first: a variant of it found by its words is of the key's family too, the
       * family's words being among them) */
      const struct sgxv_hoist_family *f =
         util_dynarray_element(&st->families, struct sgxv_hoist_family, st->last_family - 1u);
      const BITSET_WORD *fskip = BITSET_IS_EMPTY(f->hoisted) ? NULL : f->hoisted;

      probe[0] = key_words(p, false, key, fskip, probe + 1);
      struct hash_entry *e = _mesa_hash_table_search_pre_hashed(st->index, variant_hash(probe), probe);

      if (e && ((struct sgxv_variant *)e->data)->family == st->last_family) {
         v = e->data;
         p_atomic_inc(&v->refs);
         simple_mtx_unlock(&p->lock);
         return &v->prog;
      }
   }
   if (!vertex && path_hoists(dev)) {
      /* (the key's family: its words with no values, and the family's hoisted values) */
      static const BITSET_DECLARE(all, SGXV_VALUES_MAX) = {[0 ... BITSET_WORDS(SGXV_VALUES_MAX) - 1] = ~0u};
      const unsigned n = key_words(p, false, key, all, probe + 1);
      const uint32_t fh = _mesa_hash_data(probe + 1, n * sizeof(uint32_t));
      struct sgxv_hoist_family *f = NULL;

      util_dynarray_foreach (&st->families, struct sgxv_hoist_family, it)
         if (it->hash == fh && it->n_words == n && !memcmp(it->words, probe + 1, n * sizeof(uint32_t)))
            f = it;
      if (!f && util_dynarray_num_elements(&st->families, struct sgxv_hoist_family) < SGXV_HOIST_FAMILIES_MAX) {
         uint32_t *words = malloc(n * sizeof(uint32_t));

         f = words ? util_dynarray_grow(&st->families, struct sgxv_hoist_family, 1) : NULL;
         if (f) {
            f->hash = fh;
            f->n_words = n;
            f->words = words;
            memcpy(words, probe + 1, n * sizeof(uint32_t));
            have_first = learn_hoisted(dev, p, key, f->hoisted, &first, &first_made);
         } else {
            free(words);
         }
      }
      if (f && !BITSET_IS_EMPTY(f->hoisted))
         skip = f->hoisted;
      if (f)
         family = (uint16_t)(f - util_dynarray_element(&st->families, struct sgxv_hoist_family, 0) + 1);
      st->last_family = family;
   }
   probe[0] = key_words(p, vertex, key, skip, probe + 1);
   const uint32_t hash = variant_hash(probe);

   struct hash_entry *e = _mesa_hash_table_search_pre_hashed(st->index, hash, probe);

   if (e)
      v = e->data;
   if (!v) {
      stage_trim(dev, st, SGXV_VARIANTS_KEPT);
      v = calloc(1, sizeof(*v) + probe[0] * sizeof(uint32_t));
      struct sgxv_variant **slot =
         v ? util_dynarray_grow(&st->variants, struct sgxv_variant *, 1) : NULL;

      if (slot) {
         v->key = *key;
         v->hash = hash;
         v->refs = 1;
         memcpy(&v->n_words, probe, (1 + probe[0]) * sizeof(uint32_t));
         struct compiled made = {0};
         VkResult r = VK_SUCCESS;

         if (have_first) {
            /* (the hoist's first compile was for this key) */
            v->prog = first;
            made = first_made;
            have_first = false;
         } else {
            r = compile_variant(dev, p, vertex, key, &v->prog, &made);
         }
         if (r == VK_SUCCESS) {
            /* (its hoisted expressions, for a draw with other values of the hoisted ones) */
            v->hoist = made.hoist;
            v->n_hoist = made.n_hoist;
            v->hoisted_values = skip != NULL;
            v->family = family;
            made.hoist = NULL;
            for (unsigned k = 0; k < SGXWS_544_SA_MAX; k++)
               v->xsa_node[k] = k < made.n_sec ? made.sec_node[k] : -1;
            compiled_free(&made);
            *slot = v;
            _mesa_hash_table_insert_pre_hashed(st->index, hash, &v->n_words, v);
         } else {
            compiled_free(&made);
            (void)util_dynarray_pop(&st->variants, struct sgxv_variant *);
            free(v);
            v = NULL;
         }
      } else {
         free(v);
         v = NULL;
      }
   }
   if (have_first) {
      /* (not taken: no room for the variant) */
      simple_mtx_lock(&dev->pdev->ws_lock);
      sgxws_code_free(dev->code_ctx, first.code);
      simple_mtx_unlock(&dev->pdev->ws_lock);
      compiled_free(&first_made);
   }
   if (v)
      p_atomic_inc(&v->refs);
   simple_mtx_unlock(&p->lock);
   return v ? &v->prog : NULL;
}

static void
stage_free(struct sgxv_device *dev, struct sgxv_stage *st)
{
   util_dynarray_foreach (&st->variants, struct sgxv_variant *, it)
      sgxv_variant_unref(dev, &(*it)->prog);
   util_dynarray_fini(&st->variants);
   util_dynarray_foreach (&st->families, struct sgxv_hoist_family, it)
      free(it->words);
   util_dynarray_fini(&st->families);
   _mesa_hash_table_destroy(st->index, NULL);
}

static void
pipeline_free(struct sgxv_device *dev, const VkAllocationCallbacks *alloc,
              struct sgxv_pipeline *p)
{
   stage_free(dev, &p->vs);
   stage_free(dev, &p->fs);
   simple_mtx_destroy(&p->lock);
   ralloc_free(p->mem);
   vk_object_free(&dev->vk, alloc, p);
}

/* ---- the pipeline ---- */

/* the state this driver doesn't run yet; NULL when the pipeline's is all run */
static const char *
state_refusal(const struct sgxv_device *dev, const struct vk_graphics_pipeline_state *st)
{
   if (st->rp && st->rp->color_attachment_count > SGXV_COLOR_ATTACHMENTS_MAX)
      return "more color attachments than maxColorAttachments";
   if (st->ds && st->ds->depth.bounds_test.enable)
      return "a depth bounds test";
   if (st->rs && st->rs->polygon_mode != VK_POLYGON_MODE_FILL)
      return "a polygon mode other than fill";
   if (st->rs && st->rs->depth_clamp_enable)
      return "depth clamp";
   if (st->cb) {
      for (unsigned k = 0; k < st->cb->attachment_count; k++) {
         const struct vk_color_blend_attachment_state *a = &st->cb->attachments[k];

         if (a->blend_enable && (a->color_blend_op > VK_BLEND_OP_MAX || a->alpha_blend_op > VK_BLEND_OP_MAX))
            return "an advanced blend op";
      }
   }
   if (st->ms && st->ms->rasterization_samples > VK_SAMPLE_COUNT_1_BIT &&
       (st->ms->rasterization_samples != VK_SAMPLE_COUNT_4_BIT || dev->pdev->info.rt_max_samples < SGXV_SAMPLES))
      return "a sample count of other than 1 and 4";
   if (st->ms && st->ms->sample_shading_enable && st->ms->min_sample_shading > 0.25f)
      return "a program run for each sample";
   return NULL;
}

unsigned
sgxv_pipeline_streams(const struct sgxv_pipeline *p)
{
   unsigned n = (p->vertex_id_reg >= 0) + (p->instance_id_reg >= 0) +
                (p->values_reg >= 0 ? SGXV_FETCHED_DMAS(p->n_fetched) : 0);

   for (unsigned k = 0; k < p->n_attrs; k++)
      n += 1 + (p->attrs[k].defaults && p->attrs[k].dwords % SGXV_SLOT_DWORDS);
   return n;
}

/* whether a dispatch's program can't be without branches that a 2 x 2 of invocations parts at */
static bool
compute_parts(const struct sgxv_pipeline *p)
{
   static const struct sgxv_image_unit units[SGXV_IMAGES_MAX];
   nir_shader *nir = nir_shader_clone(NULL, p->fs.nir);
   bool r = true;

   if (nir) {
      /* (what reads and writes an image brings an if of its own) */
      if (p->n_images)
         NIR_PASS(_, nir, sgxv_lower_images, units, p->cs.locked);
      r = !sgxv_flatten(nir, 0);
      ralloc_free(nir);
   }
   return r;
}

/* a buffer of the device's, made the first time */
static VkResult
device_bo(struct sgxv_device *dev, struct sgxws_bo *bo, uint32_t bytes)
{
   int e = 0;

   simple_mtx_lock(&dev->pdev->ws_lock);
   if (!sgxws_bo_valid(bo))
      e = sgxws_bo_alloc(dev->pdev->ws, bo, SGXWS_MEM_RENDER_TARGET, bytes, SGXV_IMAGE_ALIGN_BYTES);
   simple_mtx_unlock(&dev->pdev->ws_lock);
   return e ? vk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY) : VK_SUCCESS;
}

/* A pipeline; csi: a compute one, its stage in the place of the fragment program's (sgxv_compute.c) */
static VkResult
create_pipeline(struct sgxv_device *dev, const VkGraphicsPipelineCreateInfo *ci,
                const VkPipelineShaderStageCreateInfo *csi, const VkAllocationCallbacks *alloc,
                VkPipeline *out)
{
   VK_FROM_HANDLE(vk_pipeline_layout, playout, ci->layout);
   struct vk_graphics_pipeline_all_state all;
   struct vk_graphics_pipeline_state st = {0};
   const VkPipelineShaderStageCreateInfo *vsi = NULL, *fsi = NULL;
   struct sgxv_pipeline *p;
   struct desc_ctx d = {.layout = playout};
   const char *why = NULL;
   VkResult r;

   r = vk_graphics_pipeline_state_fill(&dev->vk, &st, ci, NULL, NULL, 0, &all,
                                       NULL, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT,
                                       NULL);
   if (r != VK_SUCCESS)
      return r;
   why = state_refusal(dev, &st);
   if (why)
      return vk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT,
                       "sgxv: a pipeline with %s", why);
   for (uint32_t i = 0; i < ci->stageCount; i++) {
      if (ci->pStages[i].stage == VK_SHADER_STAGE_VERTEX_BIT)
         vsi = &ci->pStages[i];
      else if (ci->pStages[i].stage == VK_SHADER_STAGE_FRAGMENT_BIT)
         fsi = &ci->pStages[i];
      else
         /* no geometry or tessellation (docs/porting/vulkan-sgx544.md, blocker 2) */
         return vk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT,
                          "sgxv: a stage other than vertex and fragment");
   }
   if (!vsi)
      return vk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT,
                       "sgxv: a pipeline without a vertex stage");

   p = vk_object_zalloc(&dev->vk, alloc, sizeof(*p), VK_OBJECT_TYPE_PIPELINE);
   if (!p)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   p->compute = csi != NULL;
   p->mem = ralloc_context(NULL);
   simple_mtx_init(&p->lock, mtx_plain);
   util_dynarray_init(&p->vs.variants, NULL);
   util_dynarray_init(&p->fs.variants, NULL);
   p->vs.index = _mesa_hash_table_create(p->mem, variant_hash, variant_equal);
   p->fs.index = _mesa_hash_table_create(p->mem, variant_hash, variant_equal);
   if (!p->vs.index || !p->fs.index) {
      pipeline_free(dev, alloc, p);
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   }
   p->vertex_id_reg = p->instance_id_reg = p->values_reg = -1;
   d.points = st.ia && st.ia->primitive_topology == VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
   d.robust = dev->vk.enabled_features.robustBufferAccess;
   d.multiview = st.mv && st.mv->view_mask;
   if (d.robust) {
      r = device_bo(dev, &dev->sink, SGXV_SINK_BYTES);
      if (r == VK_SUCCESS)
         r = device_bo(dev, &dev->unwritten, SGXV_UNWRITTEN_BYTES);
      if (r != VK_SUCCESS)
         goto fail;
      d.sink = dev->sink.va;
      d.zeros = dev->unwritten.va;
   }
   d.faces_front = d.points || (st.ia && (st.ia->primitive_topology == VK_PRIMITIVE_TOPOLOGY_LINE_LIST ||
                                          st.ia->primitive_topology == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP));
   d.p = p;
   d.coverage.mask = ~0u;
   if (st.ms) {
      d.coverage.four = st.ms->rasterization_samples == VK_SAMPLE_COUNT_4_BIT;
      d.coverage.mask = st.ms->sample_mask;
      d.coverage.alpha = st.ms->alpha_to_coverage_enable;
   }

   /* the vertex input: a DMA each, from its binding (sgxv_draw.c) */
   if (st.vi) {
      u_foreach_bit (a, st.vi->attributes_valid) {
         const struct sgxv_format *fmt =
            sgxv_format(st.vi->attributes[a].format);
         unsigned b = st.vi->attributes[a].binding;

         if (!fmt || !fmt->vertex_bytes || a >= SGXV_VERTEX_ATTRS_MAX ||
             b >= SGXV_VERTEX_BINDINGS_MAX ||
             (st.vi->bindings[b].input_rate == VK_VERTEX_INPUT_RATE_INSTANCE &&
              st.vi->bindings[b].divisor != 1)) {
            r = vk_errorf(
               dev, VK_ERROR_FEATURE_NOT_PRESENT,
               "sgxv: vertex attribute %u: not a vertex format, or a divisor other than 1", a);
            goto fail;
         }
         p->attrs[p->n_attrs++] = (struct sgxv_vertex_attr){
            .binding = b,
            .dwords = DIV_ROUND_UP(fmt->vertex_bytes, SGXV_DWORD_BYTES),
            .bytes = fmt->vertex_bytes,
            .reg = SGXV_SLOT_DWORDS * a,
            .per_instance = st.vi->bindings[b].input_rate == VK_VERTEX_INPUT_RATE_INSTANCE,
            .offset = st.vi->attributes[a].offset,
         };
         d.attrs[a] = fmt->vertex_raw ? PIPE_FORMAT_NONE : fmt->api;
      }
   }

   for (unsigned k = 0; st.rp && k < MIN2(st.rp->color_attachment_count, SGXV_COLOR_ATTACHMENTS_MAX); k++) {
      const struct sgxv_format *f = sgxv_format(st.rp->color_attachment_formats[k]);

      p->colors[k] = f && f->color != SGXV_COLOR_KIND_NONE ? f : NULL;
      d.colors |= p->colors[k] ? BITFIELD_BIT(k) : 0;
   }
   p->color = p->colors[0];
   /* (the fragment program first: which varyings are flat is its to say) */
   r = stage_nir(dev, csi ? csi : fsi, &d, p->mem, p, &p->fs.nir);
   p->fs_units = d.tex_units;
   p->outputs = d.outputs;
   d.tex_units = 0;
   p->point_coord = d.point_coord;
   memcpy(p->fs.values, d.values, sizeof(p->fs.values));
   memset(d.values, 0, sizeof(d.values));
   if (r == VK_SUCCESS)
      r = stage_nir(dev, vsi, &d, p->mem, p, &p->vs.nir);
   if (r == VK_SUCCESS && p->cs.stride)
      r = device_bo(dev, &dev->scratch, SGXV_SCRATCH_BYTES);
   if (r == VK_SUCCESS)
      r = device_bo(dev, &dev->sink, SGXV_SINK_BYTES);
   if (r == VK_SUCCESS && csi && !p->cs.serial)
      p->cs.quad = compute_parts(p);
   if (r == VK_SUCCESS && p->n_ubos)
      r = device_bo(dev, &dev->unwritten, SGXV_UNWRITTEN_BYTES);
   if (r != VK_SUCCESS)
      goto fail;
   p->vs_units = d.tex_units;
   memcpy(p->vs.values, d.values, sizeof(p->vs.values));
   p->reads_view = BITSET_TEST(p->vs.values, SGXV_VIEW_INDEX_K) || BITSET_TEST(p->fs.values, SGXV_VIEW_INDEX_K);
   nir_shader_gather_info(p->fs.nir, nir_shader_get_entrypoint(p->fs.nir));
   p->discards = p->fs.nir->info.fs.uses_discard;
   p->fs_stores = !csi && p->fs.nir->info.writes_memory;
   /* early fragment tests: the tests and their writes are before the program, so its depth is not
    * the one tested or written */
   p->early_tests = !csi && p->fs.nir->info.fs.early_fragment_tests;
   if (p->early_tests && sgxv_drop_depth_output(p->fs.nir))
      nir_shader_gather_info(p->fs.nir, nir_shader_get_entrypoint(p->fs.nir));
   p->reads_front_face = reads_intrinsic(p->fs.nir, nir_intrinsic_load_front_face);
   shrink_varyings(p->vs.nir, p->fs.nir);
   p->push_dwords = d.push_dwords;
   /* the fragment program's layout of the varyings, the vertex program's too */
   p->vary = rzalloc(p->mem, struct sgx_varyings);
   if (!p->vary) {
      r = vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
      goto fail;
   }
   sgx_assign_varyings(p->fs.nir, false, p->vary);
   /* past the pixel task's sets: smaller varyings share sets (the gallium driver's USSE2 packing;
    * a layout that fits is left as it is) */
   if (!p->vary->overflow && sgx_varying_sets_used(p->vary) > SGX2_PIXEL_SETS_MAX)
      p->vary->overflow = !sgx_pack_varyings(p->vary, true);
   if (p->vary->overflow) {
      r = vk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT,
                    "sgxv: more varyings than the sets hold");
      goto fail;
   }
   /* (the size is the last output, past the sets: sgx_nir.c psize_reg) */
   p->vary->point_size = d.points;
   /* a first variant for values of 0 and textures of a texel, so that a program the core can't run
    * fails here and not at a draw */
   struct sgxv_key first;
   bool made = true;

   memset(&first, 0, sizeof(first));
   for (unsigned k = 0; k < p->n_tex; k++)
      first.tex[k].kind = d.tex_kinds[k];
   /* (an image of a texel too: every access of one of none goes, and the program with it) */
   for (unsigned k = 0; k < p->n_images; k++)
      first.image[k] = (struct sgxv_image_unit){.w = 1, .h = 1, .d = 1};
   for (unsigned v = 0; v < 2; v++) {
      const struct sgxws_prog *prog = sgxv_pipeline_variant(dev, p, v, &first);

      made &= prog != NULL;
      sgxv_variant_unref(dev, prog);
   }
   if (!made) {
      r = vk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT,
                    "sgxv: the pipeline's programs don't compile");
      goto fail;
   }
   vk_dynamic_graphics_state_fill(&p->dynamic, &st);
   *out = sgxv_pipeline_to_handle(p);
   return VK_SUCCESS;

fail:
   pipeline_free(dev, alloc, p);
   return r;
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_CreateGraphicsPipelines(VkDevice _device, VkPipelineCache cache,
                             uint32_t count,
                             const VkGraphicsPipelineCreateInfo *infos,
                             const VkAllocationCallbacks *pAllocator,
                             VkPipeline *pPipelines)
{
   VK_FROM_HANDLE(sgxv_device, dev, _device);
   VkResult result = VK_SUCCESS;

   for (uint32_t i = 0; i < count; i++) {
      VkResult r = create_pipeline(dev, &infos[i], NULL, pAllocator, &pPipelines[i]);

      if (r != VK_SUCCESS) {
         pPipelines[i] = VK_NULL_HANDLE;
         result = r;
      }
   }
   return result;
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_CreateComputePipelines(VkDevice _device, VkPipelineCache cache,
                            uint32_t count,
                            const VkComputePipelineCreateInfo *infos,
                            const VkAllocationCallbacks *pAllocator,
                            VkPipeline *pPipelines)
{
   VK_FROM_HANDLE(sgxv_device, dev, _device);

   VkVertexInputAttributeDescription attrs[SGXV_COMPUTE_VERTEX_VEC4S];
   const VkVertexInputBindingDescription bind = {0, SGXV_COMPUTE_VERTEX_BYTES, VK_VERTEX_INPUT_RATE_VERTEX};
   const VkPipelineVertexInputStateCreateInfo vi = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
      .vertexBindingDescriptionCount = 1,
      .pVertexBindingDescriptions = &bind,
      .vertexAttributeDescriptionCount = SGXV_COMPUTE_VERTEX_VEC4S,
      .pVertexAttributeDescriptions = attrs,
   };
   const VkPipelineInputAssemblyStateCreateInfo ia = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
      .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
   };
   const VkPipelineRasterizationStateCreateInfo rs = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
      .rasterizerDiscardEnable = VK_TRUE, /* (the state is the dispatch's own: plan_run) */
      .lineWidth = 1.0f,
   };
   const VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
   VkResult result = VK_SUCCESS;
   nir_shader *vs = sgxv_compute_vs();

   for (unsigned k = 0; k < SGXV_COMPUTE_VERTEX_VEC4S; k++)
      attrs[k] = (VkVertexInputAttributeDescription){k, 0, VK_FORMAT_R32G32B32A32_SFLOAT,
                                                     k * SGXV_VEC4_COMPS * (uint32_t)sizeof(float)};
   for (uint32_t i = 0; i < count; i++) {
      const VkPipelineShaderStageCreateInfo vsi = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_shader_module_handle_from_nir(vs),
         .pName = "main",
      };
      const VkGraphicsPipelineCreateInfo ci = {
         .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
         .pNext = &ri,
         .stageCount = 1,
         .pStages = &vsi,
         .pVertexInputState = &vi,
         .pInputAssemblyState = &ia,
         .pRasterizationState = &rs,
         .layout = infos[i].layout,
      };
      const VkResult r = create_pipeline(dev, &ci, &infos[i].stage, pAllocator, &pPipelines[i]);

      if (r != VK_SUCCESS) {
         pPipelines[i] = VK_NULL_HANDLE;
         result = r;
      }
   }
   ralloc_free(vs);
   return result;
}

VKAPI_ATTR void VKAPI_CALL
sgxv_DestroyPipeline(VkDevice _device, VkPipeline _pipeline,
                     const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(sgxv_device, dev, _device);
   VK_FROM_HANDLE(sgxv_pipeline, p, _pipeline);

   if (p)
      pipeline_free(dev, pAllocator, p);
}
