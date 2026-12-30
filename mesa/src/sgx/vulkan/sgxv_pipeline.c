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
 *  - descriptors: a uniform buffer is load_ubo of its number among the
 *    pipeline's (sgxv_layout_bases), which the compiler reads from memory at
 *    the address in constant SGXV_UBO_BASE_K + n; a push constant is constant
 *    k, its dword; a combined image sampler is its texture unit;
 *  - gl_VertexIndex is an attribute of the driver's own, fetched from the
 *    device's table of indices (sgxv_device.vertex_id) by the vertex DMA.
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
#include "compiler/spirv/nir_spirv.h"
#include "util/ralloc.h"

#include "vk_pipeline.h"
#include "vk_render_pass.h"
#include "vk_shader_module.h"
#include "vk_util.h"

#include "sgx_compiler.h"

#include "sgxv_private.h"

/* the names the compiler's layout matches (sgx_nir.c find_varying) */
#define SGXV_ATTR_NAME_FMT    "sgxv_a%u"
#define SGXV_VARYING_NAME_FMT "sgxv_v%u_%u"
#define SGXV_NAME_BYTES       32u
/* the members a varying struct may have to be split (split_io_structs) */
#define SGXV_IO_STRUCT_FIELDS_MAX 8u
/* the temporary arrays an indirect access of becomes a choice of the direct ones (an input
 * matrix's columns); longer ones are the compiler's (a constant table, GSK's corners) */
#define SGXV_INDIRECT_TREE_LEN_MAX 4u
/* the variants a stage keeps; a recorded command holds its program's address, so none can
 * be evicted, and a stage past this refuses the draw instead of compiling a new one */
#define SGXV_VARIANTS_MAX 256u
/* the components of an attribute slot */
#define SGXV_SLOT_DWORDS 4u
/* gl_Position's components, and the factor of z in GL's clip depth (2z - w) */
#define SGXV_POS_COMPS        4u
#define SGXV_POS_Z            2u
#define SGXV_POS_W            3u
#define SGXV_GL_DEPTH_Z_SCALE 2.0
/* a push constant's bytes a dword */
#define SGXV_DWORD_BYTES 4u
/* ISPB's color mask (sgxws_state.color_mask): R8 G4 B2 A1 */
#define SGXV_ISPB_COLOR_MASK_A_SHIFT 0
#define SGXV_ISPB_COLOR_MASK_B_SHIFT 1
#define SGXV_ISPB_COLOR_MASK_G_SHIFT 2
#define SGXV_ISPB_COLOR_MASK_R_SHIFT 3
#define SGXV_ISPB_COLOR_MASK_A_FLAG  BITFIELD_BIT(SGXV_ISPB_COLOR_MASK_A_SHIFT)
#define SGXV_ISPB_COLOR_MASK_B_FLAG  BITFIELD_BIT(SGXV_ISPB_COLOR_MASK_B_SHIFT)
#define SGXV_ISPB_COLOR_MASK_G_FLAG  BITFIELD_BIT(SGXV_ISPB_COLOR_MASK_G_SHIFT)
#define SGXV_ISPB_COLOR_MASK_R_FLAG  BITFIELD_BIT(SGXV_ISPB_COLOR_MASK_R_SHIFT)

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
   .push_const_addr_format = nir_address_format_32bit_offset,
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

/* the pipeline layout as the lowering reads it */
struct desc_ctx {
   const struct vk_pipeline_layout *layout;
   const struct sgxv_layout_bases *bases;
   uint32_t ubos, tex_units, push_dwords;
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

/* a uniform buffer's index (32bit_index_offset: (index, offset)) is its number
 * among the pipeline's */
static bool
lower_descriptor(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct desc_ctx *d = data;

   b->cursor = nir_before_instr(&in->instr);
   switch (in->intrinsic) {
   case nir_intrinsic_vulkan_resource_index: {
      const unsigned set = nir_intrinsic_desc_set(in);
      const struct sgxv_binding_layout *bl =
         binding_of(d, set, nir_intrinsic_binding(in));

      if (!bl) {
         d->why = "a descriptor its layout has no binding for";
         return false;
      }
      nir_def *index =
         nir_iadd_imm(b, in->src[0].ssa, d->bases->ubo[set] + bl->ubo);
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
   if (!nir_src_is_const(in->src[0]) || in->def.bit_size != 32) {
      d->why = "a push constant read at a computed offset";
      return false;
   }
   const unsigned at = nir_intrinsic_base(in) + nir_src_as_uint(in->src[0]);

   if (at / SGXV_DWORD_BYTES + in->def.num_components > SGXV_PUSH_DWORDS_MAX) {
      d->why = "a push constant past the push constant block";
      return false;
   }

   b->cursor = nir_before_instr(&in->instr);
   nir_def_replace(&in->def, nir_load_uniform(b, in->def.num_components, 32,
                                              nir_imm_int(b, 0),
                                              .base = at / SGXV_DWORD_BYTES,
                                              .range = in->def.num_components,
                                              .dest_type = nir_type_float32));
   d->push_dwords = MAX2(d->push_dwords,
                         at / SGXV_DWORD_BYTES + in->def.num_components);
   return true;
}

/* the uniform buffers the program reads; each read's range from the block's start, as the
 * compiler takes it (sgx_nir.c uniform_mem_instr: range_base is a constant part the offset
 * leaves out, where nir_lower_explicit_io's is in the offset already) */
static bool
scan_ubo(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct desc_ctx *d = data;

   if (in->intrinsic != nir_intrinsic_load_ubo)
      return false;
   if (!nir_src_is_const(in->src[0])) {
      d->why = "a uniform buffer array read at a computed index";
      return false;
   }
   if (nir_src_as_uint(in->src[0]) >= SGXV_UBOS_MAX) {
      d->why = "a uniform buffer past the driver's";
      return false;
   }
   d->ubos |= BITFIELD_BIT(nir_src_as_uint(in->src[0]));
   if (!nir_intrinsic_range_base(in))
      return false;
   nir_intrinsic_set_range(in, nir_intrinsic_range_base(in) + nir_intrinsic_range(in));
   nir_intrinsic_set_range_base(in, 0);
   return true;
}

/* a combined image sampler's texture unit, in place of its derefs */
static bool
lower_tex_deref(nir_builder *b, nir_tex_instr *tex, void *data)
{
   struct desc_ctx *d = data;
   bool progress = false;

   for (int i = tex->num_srcs - 1; i >= 0; i--) {
      const nir_tex_src_type t = tex->src[i].src_type;

      if (t != nir_tex_src_texture_deref && t != nir_tex_src_sampler_deref)
         continue;
      nir_deref_instr *deref = nir_src_as_deref(tex->src[i].src);
      nir_variable *var = nir_deref_instr_get_variable(deref);
      unsigned k = 0;

      if (deref->deref_type == nir_deref_type_array) {
         if (!nir_src_is_const(deref->arr.index)) {
            d->why = "a sampler array read at a computed index";
            return false;
         }
         k = nir_src_as_uint(deref->arr.index);
      }
      const struct sgxv_binding_layout *bl =
         var ? binding_of(d, var->data.descriptor_set, var->data.binding)
             : NULL;

      if (!bl || bl->type != VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {
         d->why = "a sampled image that is not a combined image sampler";
         return false;
      }
      const unsigned unit = d->bases->tex[var->data.descriptor_set] + bl->tex + k;

      tex->texture_index = tex->sampler_index = unit;
      d->tex_units |= BITFIELD_BIT(unit);
      nir_tex_instr_remove_src(tex, i);
      progress = true;
   }
   return progress;
}

/* gl_VertexIndex: the driver's attribute (a 32-bit integer: the table's values) */
static bool
lower_vertex_id(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   nir_variable *var = data;

   if (in->intrinsic != nir_intrinsic_load_vertex_id)
      return false;
   b->cursor = nir_before_instr(&in->instr);
   nir_def_replace(&in->def, nir_load_var(b, var));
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

/* A flat float varying as a plain one: no flat iteration is known on the SGX544 (the GL driver
 * copies the provoking vertex's inputs, sgx_draw544.c draw_flat), and one F32 set iterates a
 * value every vertex of the primitive has exactly (GSK's flat varyings, an instance's values),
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

static VkResult
stage_nir(struct sgxv_device *dev, const VkPipelineShaderStageCreateInfo *info,
          struct desc_ctx *d, void *mem, int *vertex_id_slot, nir_shader **out)
{
   VkResult r = vk_pipeline_shader_stage_to_nir(
      &dev->vk, 0, info, &spirv_options, sgx_nir_options(), mem, out);
   nir_shader *nir;

   if (r != VK_SUCCESS)
      return r;
   nir = *out;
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
   NIR_PASS(_, nir, split_io_structs,
            nir->info.stage == MESA_SHADER_VERTEX ? nir_var_shader_out : nir_var_shader_in);
   NIR_PASS(_, nir, unflat_floats,
            nir->info.stage == MESA_SHADER_VERTEX ? nir_var_shader_out : nir_var_shader_in);
   NIR_PASS(_, nir, nir_lower_indirect_derefs_to_if_else_trees,
            nir_var_function_temp | nir_var_shader_temp, SGXV_INDIRECT_TREE_LEN_MAX);
   NIR_PASS(_, nir, nir_lower_system_values);
   NIR_PASS(_, nir, nir_lower_vars_to_ssa);
   NIR_PASS(_, nir, nir_opt_dce);
   NIR_PASS(_, nir, nir_remove_dead_variables, nir_var_function_temp, NULL);
   if (nir->info.stage == MESA_SHADER_VERTEX) {
      /* (a whole-vector store after vars_to_ssa: split ones are not rewritten) */
      NIR_PASS(_, nir, nir_shader_intrinsics_pass, gl_clip_depth,
               nir_metadata_control_flow, NULL);
   }
   /* the descriptors and push constants as the compiler numbers them */
   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_push_const,
            nir_address_format_32bit_offset);
   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_ubo,
            nir_address_format_32bit_index_offset);
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_descriptor,
            nir_metadata_control_flow, d);
   NIR_PASS(_, nir, nir_opt_copy_prop);
   NIR_PASS(_, nir, nir_opt_constant_folding);
   NIR_PASS(_, nir, nir_opt_dce);
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_push_constant,
            nir_metadata_control_flow, d);
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, scan_ubo, nir_metadata_all, d);
   NIR_PASS(_, nir, nir_shader_tex_pass, lower_tex_deref,
            nir_metadata_control_flow, d);
   NIR_PASS(_, nir, nir_opt_dce);
   NIR_PASS(_, nir, nir_remove_dead_variables,
            nir_var_uniform | nir_var_mem_ubo | nir_var_mem_push_const, NULL);
   if (d->why)
      return vk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT, "sgxv: %s", d->why);
   if (d->ubos)
      nir->info.num_ubos = util_last_bit(d->ubos);

   *vertex_id_slot = -1;
   if (nir->info.stage == MESA_SHADER_VERTEX &&
       reads_intrinsic(nir, nir_intrinsic_load_vertex_id)) {
      const int slot = free_attr_slot(nir);
      char name[SGXV_NAME_BYTES];

      if (slot < 0)
         return vk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT,
                          "sgxv: no attribute slot left for gl_VertexIndex");
      snprintf(name, sizeof(name), SGXV_ATTR_NAME_FMT, (unsigned)slot);
      nir_variable *var =
         nir_variable_create(nir, nir_var_shader_in, glsl_int_type(), name);

      var->data.location = VERT_ATTRIB_GENERIC0 + slot;
      NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_vertex_id,
               nir_metadata_control_flow, var);
      *vertex_id_slot = slot;
   }
   if (reads_intrinsic(nir, nir_intrinsic_load_vertex_id_zero_base) ||
       reads_intrinsic(nir, nir_intrinsic_load_instance_id) ||
       reads_intrinsic(nir, nir_intrinsic_load_base_vertex) ||
       reads_intrinsic(nir, nir_intrinsic_load_first_vertex))
      return vk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT,
                       "sgxv: gl_InstanceIndex or a base vertex is not run yet");
   name_io(nir);
   if (sgxv_debug & SGXV_DEBUG_NIR)
      nir_print_shader(nir, stderr);
   return VK_SUCCESS;
}

/* ---- variants ---- */

/*
 * An sRGB texture's texels decoded after the read, its rgb only: c / 12.92 at or under the
 * knee, ((c + 0.055) / 1.055)^2.4 over it (the format's transfer function). Mesa's
 * nir_format_srgb_to_linear is the same curve with a saturate after it, which costs a max and
 * a min a channel here (the USSE2 has no clamp); a texel is in [0, 1] and so is its decode, so
 * this leaves it out, and its add and multiply are one fma.
 */
#define SGXV_SRGB_KNEE      0.04045f
#define SGXV_SRGB_LINEAR    12.92f
#define SGXV_SRGB_OFFSET    0.055f
#define SGXV_SRGB_SCALE     1.055f
#define SGXV_SRGB_GAMMA     2.4f
#define SGXV_RGB_CHANNELS   3u
#define SGXV_ALPHA_CHANNEL  3u

static bool
srgb_decode_instr(nir_builder *b, nir_instr *instr, void *data)
{
   const uint32_t mask = *(const uint32_t *)data;

   if (instr->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *tex = nir_instr_as_tex(instr);

   if (!(mask & BITFIELD_BIT(tex->texture_index)) || nir_tex_instr_is_query(tex) ||
       tex->is_shadow || nir_tex_instr_dest_size(tex) != 4 ||
       nir_alu_type_get_base_type(tex->dest_type) != nir_type_float)
      return false;
   b->cursor = nir_after_instr(&tex->instr);
   nir_def *c = nir_trim_vector(b, &tex->def, SGXV_RGB_CHANNELS);
   nir_def *linear = nir_fmul_imm(b, c, 1.0f / SGXV_SRGB_LINEAR);
   nir_def *base = nir_ffma(b, c, nir_imm_float(b, 1.0f / SGXV_SRGB_SCALE),
                            nir_imm_float(b, SGXV_SRGB_OFFSET / SGXV_SRGB_SCALE));
   nir_def *curved = nir_fexp2(b, nir_fmul_imm(b, nir_flog2(b, base), SGXV_SRGB_GAMMA));
   nir_def *rgb = nir_bcsel(b, nir_fle_imm(b, c, SGXV_SRGB_KNEE), linear, curved);
   nir_def *res = nir_vec4(b, nir_channel(b, rgb, 0), nir_channel(b, rgb, 1),
                           nir_channel(b, rgb, 2), nir_channel(b, &tex->def, SGXV_ALPHA_CHANNEL));

   nir_def_rewrite_uses_after(&tex->def, res);
   return true;
}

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

static VkResult
compile_variant(struct sgxv_device *dev, struct sgxv_pipeline *p, bool vertex,
                const struct sgxv_key *key, struct sgxws_prog *prog)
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
   /* the draw's values: push constants, then the uniform buffers' addresses */
   opts.uniform_values = key->values;
   opts.uniform_dwords = SGXV_VALUES_MAX;
   if (p->ubos)
      opts.ubo_base_k = SGXV_UBO_BASE_K;
   if (!vertex) {
      /* an sRGB texture's texels decoded after the read (before a filter's
       * blend of them: right for NEAREST, close for LINEAR) */
      if (key->srgb)
         NIR_PASS(_, nir, nir_shader_instructions_pass, srgb_decode_instr,
                  nir_metadata_control_flow, (void *)&key->srgb);
      opts.tex_bgra = key->bgra;
      opts.tex_float = key->tex_float;
      /* a dependent read's texture words, written to sa by the draw's
       * secondary (the gallium driver's USSE2 defaults, sgx_program.c) */
      opts.dep_tex_mask = p->tex_units;
      opts.dep_tex_words = (const uint32_t(*)[SGX_DEP_TEX_WORDS])key->tex;
      opts.dep_state_sa = true;
      opts.dep_variant = SGX_DEP_VARIANT_STATE_FIRST;
      opts.dep_pa0 = true;
      opts.blend = key->blend;
   }

   if (sgx_compile(nir, &opts, p->vary, &out)) {
      r = vk_errorf(
         dev, VK_ERROR_UNKNOWN, "sgxv: the %s shader didn't compile: %s",
         vertex ? "vertex" : "fragment", out.log ? out.log : "(no log)");
   } else if (dump_code(&out, vertex), !path->finish_shader(dev, &out, vertex, key->values,
                                   SGXV_VALUES_MAX, prog, &why)) {
      r = vk_errorf(dev, VK_ERROR_UNKNOWN,
                    "sgxv: the %s shader can't be drawn on %s yet: %s",
                    vertex ? "vertex" : "fragment", dev->pdev->core->name, why);
   } else if (vertex) {
      /* (an attribute past the ones the program reads: the fetched slots are
       * the bound) */
      uint32_t dwords = p->vertex_id_reg >= 0
                           ? (uint32_t)p->vertex_id_reg + SGXV_SLOT_DWORDS
                           : 0;

      for (unsigned k = 0; k < p->n_attrs; k++)
         dwords = MAX2(dwords, p->attrs[k].reg + ALIGN_POT(p->attrs[k].dwords, SGXV_SLOT_DWORDS));
      if (prog->attr_dwords < dwords)
         prog->attr_dwords = prog->in_dwords = dwords;
   }
   sgx_shader_free(&out);
   ralloc_free(nir);
   return r;
}

const struct sgxws_prog *
sgxv_pipeline_variant(struct sgxv_device *dev, struct sgxv_pipeline *p,
                      bool vertex, const struct sgxv_key *key)
{
   struct sgxv_stage *st = vertex ? &p->vs : &p->fs;
   struct sgxv_variant *v = NULL;

   simple_mtx_lock(&p->lock);
   util_dynarray_foreach (&st->variants, struct sgxv_variant *, it) {
      if (!memcmp(&(*it)->key, key, sizeof(*key))) {
         v = *it;
         break;
      }
   }
   if (!v && util_dynarray_num_elements(&st->variants, struct sgxv_variant *) < SGXV_VARIANTS_MAX) {
      v = calloc(1, sizeof(*v));
      struct sgxv_variant **slot =
         v ? util_dynarray_grow(&st->variants, struct sgxv_variant *, 1) : NULL;

      if (slot) {
         v->key = *key;
         if (compile_variant(dev, p, vertex, key, &v->prog) == VK_SUCCESS) {
            *slot = v;
         } else {
            (void)util_dynarray_pop(&st->variants, struct sgxv_variant *);
            free(v);
            v = NULL;
         }
      } else {
         free(v);
         v = NULL;
      }
   }
   simple_mtx_unlock(&p->lock);
   return v ? &v->prog : NULL;
}

static void
stage_free(struct sgxv_device *dev, struct sgxv_stage *st)
{
   /* (the code goes once the renders that ran it are done: sgxws_code_free) */
   util_dynarray_foreach (&st->variants, struct sgxv_variant *, it) {
      sgxws_code_free(dev->code_ctx, (*it)->prog.code);
      free(*it);
   }
   util_dynarray_fini(&st->variants);
}

static void
pipeline_free(struct sgxv_device *dev, const VkAllocationCallbacks *alloc,
              struct sgxv_pipeline *p)
{
   simple_mtx_lock(&dev->pdev->ws_lock);
   stage_free(dev, &p->vs);
   stage_free(dev, &p->fs);
   simple_mtx_unlock(&dev->pdev->ws_lock);
   simple_mtx_destroy(&p->lock);
   ralloc_free(p->mem);
   vk_object_free(&dev->vk, alloc, p);
}

/* ---- the pipeline ---- */

static uint32_t
vk_prim(VkPrimitiveTopology t, bool *ok)
{
   /* lists only: the strips and fans are the gallium driver's CPU expansion
    * (sgx_prim.c) */
   *ok = true;
   switch (t) {
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST:
      return SGXWS_TRIANGLES;
   case VK_PRIMITIVE_TOPOLOGY_LINE_LIST:
      return SGXWS_LINES;
   case VK_PRIMITIVE_TOPOLOGY_POINT_LIST:
      return SGXWS_POINTS;
   default:
      *ok = false;
      return SGXWS_TRIANGLES;
   }
}

static uint32_t
ispb_color_mask(uint8_t write_mask)
{
   return (write_mask & VK_COLOR_COMPONENT_R_BIT ? SGXV_ISPB_COLOR_MASK_R_FLAG
                                                 : 0) |
          (write_mask & VK_COLOR_COMPONENT_G_BIT ? SGXV_ISPB_COLOR_MASK_G_FLAG
                                                 : 0) |
          (write_mask & VK_COLOR_COMPONENT_B_BIT ? SGXV_ISPB_COLOR_MASK_B_FLAG
                                                 : 0) |
          (write_mask & VK_COLOR_COMPONENT_A_BIT ? SGXV_ISPB_COLOR_MASK_A_FLAG
                                                 : 0);
}

/* the state this driver doesn't run yet; NULL when the pipeline's is all run */
static const char *
state_refusal(const struct vk_graphics_pipeline_state *st)
{
   if (st->rp && st->rp->color_attachment_count > 1)
      return "more than one color attachment (one output a pixel)";
   if (st->rp && st->rp->stencil_attachment_format != VK_FORMAT_UNDEFINED)
      return "a stencil attachment";
   if (st->ds && st->ds->stencil.test_enable)
      return "a stencil test";
   if (st->ds && st->ds->depth.bounds_test.enable)
      return "a depth bounds test";
   if (st->rs && st->rs->polygon_mode != VK_POLYGON_MODE_FILL)
      return "a polygon mode other than fill";
   if (st->rs && st->rs->depth_bias.enable)
      return "depth bias";
   if (st->rs && st->rs->depth_clamp_enable)
      return "depth clamp";
   if (st->rs && st->rs->cull_mode == VK_CULL_MODE_FRONT_AND_BACK)
      return "culling both faces";
   if (st->cb) {
      for (unsigned k = 0; k < st->cb->attachment_count; k++) {
         const struct vk_color_blend_attachment_state *a = &st->cb->attachments[k];

         /* (the epilogue blends the bytes of the one color: a channel kept by the color mask
          * too is the gallium driver's keep, not run here yet) */
         if (a->blend_enable && a->write_mask != BITFIELD_MASK(SGXV_VEC4_COMPS))
            return "blending with a color write mask";
         if (a->blend_enable &&
             (a->src_color_blend_factor >= VK_BLEND_FACTOR_SRC1_COLOR ||
              a->dst_color_blend_factor >= VK_BLEND_FACTOR_SRC1_COLOR ||
              a->src_alpha_blend_factor >= VK_BLEND_FACTOR_SRC1_COLOR ||
              a->dst_alpha_blend_factor >= VK_BLEND_FACTOR_SRC1_COLOR ||
              a->color_blend_op > VK_BLEND_OP_MAX || a->alpha_blend_op > VK_BLEND_OP_MAX))
            return "dual-source blending or an advanced blend op";
      }
      if (st->cb->logic_op_enable)
         return "a logic op";
   }
   if (st->ms && st->ms->rasterization_samples > VK_SAMPLE_COUNT_1_BIT)
      return "multisampling";
   if (st->ia && st->ia->primitive_restart_enable)
      return "primitive restart";
   return NULL;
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
plan_fetches(struct sgxv_pipeline *p, nir_shader *vs)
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
      a.defaults = util_last_bit(reads[slot]) > a.dwords;
      if (g && !g->defaults && g->binding == a.binding && g->per_instance == a.per_instance &&
          !(g->dwords % SGXV_SLOT_DWORDS) && a.offset == g->offset + g->dwords * sizeof(uint32_t) &&
          a.reg == g->reg + g->dwords && g->dwords + a.dwords <= SGXV_FETCH_MERGE_DWORDS_MAX) {
         g->dwords += a.dwords;
         g->defaults = a.defaults;
         continue;
      }
      p->attrs[n++] = a;
   }
   p->n_attrs = n;
}

unsigned
sgxv_pipeline_streams(const struct sgxv_pipeline *p)
{
   unsigned n = p->vertex_id_reg >= 0;

   for (unsigned k = 0; k < p->n_attrs; k++)
      n += 1 + (p->attrs[k].defaults && p->attrs[k].dwords % SGXV_SLOT_DWORDS);
   return n;
}

static VkResult
create_pipeline(struct sgxv_device *dev, const VkGraphicsPipelineCreateInfo *ci,
                const VkAllocationCallbacks *alloc, VkPipeline *out)
{
   VK_FROM_HANDLE(vk_pipeline_layout, playout, ci->layout);
   struct vk_graphics_pipeline_all_state all;
   struct vk_graphics_pipeline_state st = {0};
   const VkPipelineShaderStageCreateInfo *vsi = NULL, *fsi = NULL;
   struct sgxv_pipeline *p;
   struct desc_ctx d = {.layout = playout};
   const char *why = NULL;
   int vertex_id_slot, fs_slot;
   bool prim_ok;
   VkResult r;

   r = vk_graphics_pipeline_state_fill(&dev->vk, &st, ci, NULL, NULL, 0, &all,
                                       NULL, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT,
                                       NULL);
   if (r != VK_SUCCESS)
      return r;
   why = state_refusal(&st);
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
   if (!vsi || !fsi)
      return vk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT,
                       "sgxv: a pipeline without both stages");

   p = vk_object_zalloc(&dev->vk, alloc, sizeof(*p), VK_OBJECT_TYPE_PIPELINE);
   if (!p)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   p->mem = ralloc_context(NULL);
   simple_mtx_init(&p->lock, mtx_plain);
   util_dynarray_init(&p->vs.variants, NULL);
   util_dynarray_init(&p->fs.variants, NULL);
   p->vertex_id_reg = -1;
   p->prim = vk_prim(
      st.ia ? st.ia->primitive_topology : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
      &prim_ok);
   if (!prim_ok) {
      r = vk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT,
                    "sgxv: a topology other than a list");
      goto fail;
   }
   if (!sgxv_layout_bases(playout, &p->bases, &why)) {
      r = vk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT, "sgxv: %s", why);
      goto fail;
   }
   d.bases = &p->bases;

   /* the vertex input: one F32 DMA each, from its binding (sgxv_cmd.c) */
   if (st.vi) {
      u_foreach_bit (a, st.vi->attributes_valid) {
         const struct sgxv_format *fmt =
            sgxv_format(st.vi->attributes[a].format);
         unsigned b = st.vi->attributes[a].binding;

         if (!fmt || !fmt->vertex_f32s || a >= SGXV_VERTEX_ATTRS_MAX ||
             b >= SGXV_VERTEX_BINDINGS_MAX ||
             (st.vi->bindings[b].input_rate == VK_VERTEX_INPUT_RATE_INSTANCE &&
              st.vi->bindings[b].divisor != 1)) {
            r = vk_errorf(
               dev, VK_ERROR_FEATURE_NOT_PRESENT,
               "sgxv: vertex attribute %u: not a 32-bit format, or a divisor other than 1", a);
            goto fail;
         }
         p->attrs[p->n_attrs++] = (struct sgxv_vertex_attr){
            .binding = b,
            .dwords = fmt->vertex_f32s,
            .reg = SGXV_SLOT_DWORDS * a,
            .per_instance = st.vi->bindings[b].input_rate == VK_VERTEX_INPUT_RATE_INSTANCE,
            .offset = st.vi->attributes[a].offset,
         };
      }
      for (unsigned b = 0; b < SGXV_VERTEX_BINDINGS_MAX; b++)
         p->binding_stride[b] = st.vi->bindings[b].stride;
   }

   r = stage_nir(dev, vsi, &d, p->mem, &vertex_id_slot, &p->vs.nir);
   if (r == VK_SUCCESS)
      r = stage_nir(dev, fsi, &d, p->mem, &fs_slot, &p->fs.nir);
   if (r != VK_SUCCESS)
      goto fail;
   p->ubos = d.ubos;
   plan_fetches(p, p->vs.nir);
   if (vertex_id_slot >= 0)
      p->vertex_id_reg = SGXV_SLOT_DWORDS * vertex_id_slot;
   if (sgxv_pipeline_streams(p) > dev->pdev->sgx_path->vertex_fetches) {
      r = vk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT,
                    "sgxv: %u vertex streams, past the core's %u", sgxv_pipeline_streams(p),
                    dev->pdev->sgx_path->vertex_fetches);
      goto fail;
   }
   shrink_varyings(p->vs.nir, p->fs.nir);
   p->tex_units = d.tex_units;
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
   /* a first variant for values of 0, so that a program the core can't run
    * fails here and not at a draw */
   static const struct sgxv_key zero_key;
   if (!sgxv_pipeline_variant(dev, p, false, &zero_key) ||
       !sgxv_pipeline_variant(dev, p, true, &zero_key)) {
      r = vk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT,
                    "sgxv: the pipeline's programs don't compile");
      goto fail;
   }
   vk_dynamic_graphics_state_fill(&p->dynamic, &st);
   p->color_mask = st.cb && st.cb->attachment_count
                      ? ispb_color_mask(st.cb->attachments[0].write_mask)
                      : 0;
   if (st.rs) {
      p->cull = st.rs->cull_mode == VK_CULL_MODE_BACK_BIT    ? SGXWS_BACK
                : st.rs->cull_mode == VK_CULL_MODE_FRONT_BIT ? SGXWS_FRONT
                                                             : 0;
      /* (the same sense as Vulkan's: see the top) */
      p->front_ccw = st.rs->front_face == VK_FRONT_FACE_COUNTER_CLOCKWISE;
   }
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
      VkResult r = create_pipeline(dev, &infos[i], pAllocator, &pPipelines[i]);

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

   /* no compute unit (docs/porting/vulkan-sgx544.md, blocker 1) */
   for (uint32_t i = 0; i < count; i++)
      pPipelines[i] = VK_NULL_HANDLE;
   return vk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT,
                    "sgxv: no compute on this GPU");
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
