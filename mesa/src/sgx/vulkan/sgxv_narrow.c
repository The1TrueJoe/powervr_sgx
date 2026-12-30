/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * 8- and 16-bit values in buffers and push constants (VK_KHR_8bit_storage, VK_KHR_16bit_storage), for a
 * compiler whose registers and words are 32 bits. After nir_lower_explicit_io:
 *
 * - a load of narrow values is a dword load per value, at the value's address rounded down to four bytes,
 *   shifted down by the bytes it is into the dword (loads zero-extend nothing here: the shift leaves what
 *   is above the value, which no user reads);
 * - a store of narrow values is a store per value, of its 8 or 16 bits only: the compiler's byte and
 *   halfword st (ISA.md, the ld/st h4-5 size; sgx2_compile.c s2_emit_store_global), so two
 *   invocations storing the two halves of one dword do not race;
 * - every other narrow value lives in 32 bits, its low 8 or 16 bits the value and the rest whatever an
 *   operation left there. Arithmetic is done on 32 bits (nir_lower_bit_size), and the conversions read
 *   the low bits: an unsigned one masks them, a signed one extends their sign, a half float is converted
 *   to a float (sgxv_half_to_f32) and back (sgxv_f32_to_half).
 *
 * The stores keep their narrow value as the u2u8 or u2u16 of its 32 bits, which the compiler reads as
 * the 32-bit register.
 */

#include "compiler/nir/nir_builder.h"
#include "util/hash_table.h"
#include "util/u_dynarray.h"

#include "sgxv_private.h"

#define NARROW_BITS_MAX     16u
#define BYTE_BITS           SGXV_BYTE_BITS
#define DWORD_ALIGN_MASK    (SGXV_DWORD_BYTES - 1u)
#define HALF_BITS           16u
#define BYTE_MASK           0xffu
#define HALF_MASK           0xffffu
#define WIDE_BITS           32u

static bool
narrow(unsigned bits)
{
   return bits == BYTE_BITS || bits == HALF_BITS;
}

/* ---- memory ---- */

/* the narrow loads and stores of buffers and push constants */
static bool
narrow_mem(const nir_intrinsic_instr *in)
{
   switch (in->intrinsic) {
   case nir_intrinsic_load_ssbo:
   case nir_intrinsic_load_ubo:
   case nir_intrinsic_load_push_constant:
      return narrow(in->def.bit_size);
   case nir_intrinsic_store_ssbo:
      return narrow(in->src[0].ssa->bit_size);
   default:
      return false;
   }
}

struct narrow_store {
   nir_intrinsic_instr *in;
   unsigned bits;
};

/* a dword of the load's at byte address `at` of its buffer or of the push constants */
static nir_def *
load_dword(nir_builder *b, nir_intrinsic_instr *in, nir_def *at)
{
   nir_intrinsic_instr *ld = nir_instr_as_intrinsic(nir_instr_clone(b->shader, &in->instr));
   nir_def *aligned = nir_iand_imm(b, at, ~(uint64_t)DWORD_ALIGN_MASK);

   ld->num_components = 1;
   nir_def_init(&ld->instr, &ld->def, 1, WIDE_BITS);
   if (in->intrinsic == nir_intrinsic_load_push_constant) {
      /* (the base folded into the offset: it need not be on four bytes) */
      nir_intrinsic_set_range(ld, ALIGN_POT(nir_intrinsic_base(in) + nir_intrinsic_range(in), SGXV_DWORD_BYTES));
      nir_intrinsic_set_base(ld, 0);
      ld->src[0] = nir_src_for_ssa(aligned);
   } else {
      ld->src[1] = nir_src_for_ssa(aligned);
      nir_intrinsic_set_align(ld, SGXV_DWORD_BYTES, 0);
      /* (a block's range out to whole dwords at both ends: its last value may end inside one) */
      if (in->intrinsic == nir_intrinsic_load_ubo && nir_intrinsic_range(in) != ~0u) {
         const unsigned first = nir_intrinsic_range_base(in) & ~DWORD_ALIGN_MASK;

         nir_intrinsic_set_range(ld, ALIGN_POT(nir_intrinsic_range_base(in) + nir_intrinsic_range(in),
                                               SGXV_DWORD_BYTES) - first);
         nir_intrinsic_set_range_base(ld, first);
      }
   }
   nir_builder_instr_insert(b, &ld->instr);
   return &ld->def;
}

static bool
lower_mem(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct util_dynarray *stores = data;

   if (!narrow_mem(in))
      return false;
   b->cursor = nir_before_instr(&in->instr);
   if (in->intrinsic == nir_intrinsic_store_ssbo) {
      nir_def *v = in->src[0].ssa;
      const unsigned bytes = v->bit_size / BYTE_BITS;

      u_foreach_bit (k, nir_intrinsic_write_mask(in)) {
         nir_intrinsic_instr *st = nir_instr_as_intrinsic(nir_instr_clone(b->shader, &in->instr));

         st->num_components = 1;
         st->src[0] = nir_src_for_ssa(nir_channel(b, v, k));
         st->src[2] = nir_src_for_ssa(nir_iadd_imm(b, in->src[2].ssa, k * bytes));
         nir_intrinsic_set_write_mask(st, 1);
         nir_intrinsic_set_align(st, bytes, 0);
         nir_builder_instr_insert(b, &st->instr);
         util_dynarray_append_typed(stores, struct narrow_store, ((struct narrow_store){st, v->bit_size}));
      }
      nir_instr_remove(&in->instr);
      return true;
   }
   const unsigned bits = in->def.bit_size, bytes = bits / BYTE_BITS;
   nir_def *off = in->intrinsic == nir_intrinsic_load_push_constant
                     ? nir_iadd_imm(b, in->src[0].ssa, nir_intrinsic_base(in))
                     : in->src[1].ssa;
   nir_def *c[NIR_MAX_VEC_COMPONENTS];

   for (unsigned k = 0; k < in->def.num_components; k++) {
      nir_def *at = nir_iadd_imm(b, off, k * bytes);
      nir_def *shift = nir_imul_imm(b, nir_iand_imm(b, at, DWORD_ALIGN_MASK), BYTE_BITS);

      c[k] = nir_u2uN(b, nir_ushr(b, load_dword(b, in, at), shift), bits);
   }
   nir_def_replace(&in->def, nir_vec(b, c, in->def.num_components));
   return true;
}

/* ---- arithmetic ---- */

/* whether an operation's sources or result have a size of their own (the packs): those are lowered here */
static bool
sized_op(nir_op op)
{
   if (nir_alu_type_get_type_size(nir_op_infos[op].output_type))
      return true;
   for (unsigned i = 0; i < nir_op_infos[op].num_inputs; i++)
      if (nir_alu_type_get_type_size(nir_op_infos[op].input_types[i]))
         return true;
   return false;
}

/* nir_lower_bit_size: arithmetic on narrow values done on 32 bits; not the conversions, moves and vecs,
 * which lower_alu takes */
static unsigned
wide_op(const nir_instr *instr, void *data)
{
   (void)data;
   if (instr->type != nir_instr_type_alu)
      return 0;
   const nir_alu_instr *alu = nir_instr_as_alu(instr);

   if (nir_op_infos[alu->op].is_conversion || nir_op_is_vec_or_mov(alu->op) || sized_op(alu->op))
      return 0;
   bool has = narrow(alu->def.bit_size);

   for (unsigned i = 0; i < nir_op_infos[alu->op].num_inputs; i++)
      has |= narrow(nir_src_bit_size(alu->src[i].src));
   return has ? WIDE_BITS : 0;
}

/* the 32-bit value of narrow bits x of type t */
static nir_def *
widen(nir_builder *b, nir_def *x, nir_alu_type t, unsigned bits)
{
   if (bits == WIDE_BITS)
      return x;
   switch (nir_alu_type_get_base_type(t)) {
   case nir_type_int:
      return nir_ishr_imm(b, nir_ishl_imm(b, x, WIDE_BITS - bits), WIDE_BITS - bits);
   case nir_type_float:
      return sgxv_half_to_f32(b, nir_iand_imm(b, x, HALF_MASK));
   default:
      return nir_iand_imm(b, x, BITFIELD_MASK(bits));
   }
}

/* narrow bits of type t of the 32-bit value x of the same type (the integers' are its low bits) */
static nir_def *
narrow_value(nir_builder *b, nir_def *x, nir_alu_type t, bool rtz)
{
   if (nir_alu_type_get_base_type(t) != nir_type_float)
      return x;
   return rtz ? sgxv_f32_to_half_rtz(b, x) : sgxv_f32_to_half(b, x);
}

struct widen_ctx {
   uint8_t *bits;             /* each def's size before (by index) */
   unsigned n;                /* the defs there were */
   struct hash_table *narrow; /* the 32 bits made here for a narrow value: its size */
   bool failed;
};

/* a def's size before the pass: of one made here, that of the value it stands for */
static unsigned
bits_of(const struct widen_ctx *w, const nir_def *d)
{
   if (d->index < w->n)
      return w->bits[d->index];
   struct hash_entry *e = _mesa_hash_table_search(w->narrow, d);

   return e ? (unsigned)(uintptr_t)e->data : d->bit_size;
}

/* alu's result replaced by x, the 32 bits of a value of its narrow size */
static void
replace_narrow(struct widen_ctx *w, nir_alu_instr *alu, nir_def *x)
{
   const unsigned bits = bits_of(w, &alu->def);

   if (narrow(bits))
      _mesa_hash_table_insert(w->narrow, x, (void *)(uintptr_t)bits);
   nir_def_replace(&alu->def, x);
}

static bool
lower_conversion(nir_builder *b, nir_alu_instr *alu, struct widen_ctx *w)
{
   const nir_alu_type st = nir_op_infos[alu->op].input_types[0], dt = nir_op_infos[alu->op].output_type;
   const unsigned sbits = bits_of(w, alu->src[0].src.ssa), dbits = bits_of(w, &alu->def);

   if (!narrow(sbits) && !narrow(dbits))
      return false;
   if (sbits > WIDE_BITS || dbits > WIDE_BITS) {
      w->failed = true;
      return false;
   }
   const nir_alu_type sb = nir_alu_type_get_base_type(st), db = nir_alu_type_get_base_type(dt);
   nir_def *x = nir_ssa_for_alu_src(b, alu, 0);

   if (sb != nir_type_bool)
      x = widen(b, x, st, sbits);
   /* the conversion on 32 bits, of the 32-bit types (a bool source keeps its 1 bit) */
   const nir_op op = nir_type_conversion_op(sb == nir_type_bool ? st : sb | WIDE_BITS, db | WIDE_BITS,
                                            nir_rounding_mode_undef);

   if (op != nir_op_mov)
      x = nir_build_alu1(b, op, x);
   if (narrow(dbits))
      x = narrow_value(b, x, dt, alu->op == nir_op_f2f16_rtz);
   replace_narrow(w, alu, x);
   return true;
}

/* the packs of two halves or four bytes and their unpacks, on 32 bits */
static bool
lower_pack(nir_builder *b, nir_alu_instr *alu, struct widen_ctx *w)
{
   nir_def *v, *x;

   switch (alu->op) {
   case nir_op_pack_32_2x16_split:
      v = nir_ior(b, nir_iand_imm(b, nir_ssa_for_alu_src(b, alu, 0), HALF_MASK),
                  nir_ishl_imm(b, nir_ssa_for_alu_src(b, alu, 1), HALF_BITS));
      break;
   case nir_op_pack_32_2x16:
      x = nir_ssa_for_alu_src(b, alu, 0);
      v = nir_ior(b, nir_iand_imm(b, nir_channel(b, x, 0), HALF_MASK), nir_ishl_imm(b, nir_channel(b, x, 1), HALF_BITS));
      break;
   case nir_op_pack_32_4x8_split:
      v = nir_iand_imm(b, nir_ssa_for_alu_src(b, alu, 0), BYTE_MASK);
      for (unsigned k = 1; k < 4; k++)
         v = nir_ior(b, v, nir_ishl_imm(b, nir_iand_imm(b, nir_ssa_for_alu_src(b, alu, k), BYTE_MASK), k * BYTE_BITS));
      break;
   case nir_op_pack_32_4x8:
      x = nir_ssa_for_alu_src(b, alu, 0);
      v = nir_iand_imm(b, nir_channel(b, x, 0), BYTE_MASK);
      for (unsigned k = 1; k < 4; k++)
         v = nir_ior(b, v, nir_ishl_imm(b, nir_iand_imm(b, nir_channel(b, x, k), BYTE_MASK), k * BYTE_BITS));
      break;
   case nir_op_unpack_32_2x16_split_x:
      v = nir_ssa_for_alu_src(b, alu, 0);
      break;
   case nir_op_unpack_32_2x16_split_y:
      v = nir_ushr_imm(b, nir_ssa_for_alu_src(b, alu, 0), HALF_BITS);
      break;
   case nir_op_unpack_32_2x16:
      x = nir_ssa_for_alu_src(b, alu, 0);
      v = nir_vec2(b, x, nir_ushr_imm(b, x, HALF_BITS));
      break;
   case nir_op_unpack_32_4x8:
      x = nir_ssa_for_alu_src(b, alu, 0);
      v = nir_vec4(b, x, nir_ushr_imm(b, x, BYTE_BITS), nir_ushr_imm(b, x, 2 * BYTE_BITS),
                   nir_ushr_imm(b, x, 3 * BYTE_BITS));
      break;
   default:
      w->failed = true;
      return false;
   }
   replace_narrow(w, alu, v);
   return true;
}

static bool
widen_instr(nir_builder *b, nir_instr *instr, void *data)
{
   struct widen_ctx *w = data;

   b->cursor = nir_before_instr(instr);
   switch (instr->type) {
   case nir_instr_type_load_const: {
      nir_load_const_instr *lc = nir_instr_as_load_const(instr);

      if (!narrow(lc->def.bit_size))
         return false;
      for (unsigned k = 0; k < lc->def.num_components; k++)
         lc->value[k].u32 = lc->def.bit_size == HALF_BITS ? lc->value[k].u16 : lc->value[k].u8;
      lc->def.bit_size = WIDE_BITS;
      return true;
   }
   case nir_instr_type_undef: {
      nir_undef_instr *u = nir_instr_as_undef(instr);

      if (!narrow(u->def.bit_size))
         return false;
      u->def.bit_size = WIDE_BITS;
      return true;
   }
   case nir_instr_type_phi: {
      nir_phi_instr *phi = nir_instr_as_phi(instr);

      if (!narrow(phi->def.bit_size))
         return false;
      phi->def.bit_size = WIDE_BITS;
      return true;
   }
   case nir_instr_type_alu: {
      nir_alu_instr *alu = nir_instr_as_alu(instr);

      if (nir_op_infos[alu->op].is_conversion)
         return lower_conversion(b, alu, w);
      bool has = narrow(bits_of(w, &alu->def));

      for (unsigned i = 0; i < nir_op_infos[alu->op].num_inputs; i++)
         has |= narrow(bits_of(w, alu->src[i].src.ssa));
      if (!has)
         return false;
      if (sized_op(alu->op))
         return lower_pack(b, alu, w);
      if (!nir_op_is_vec_or_mov(alu->op) || !narrow(alu->def.bit_size)) {
         w->failed = true;
         return false;
      }
      alu->def.bit_size = WIDE_BITS;
      return true;
   }
   case nir_instr_type_intrinsic: {
      nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);

      /* (only the narrow stores' values, which lower_mem made, are narrow here) */
      if (nir_intrinsic_infos[in->intrinsic].has_dest && narrow(in->def.bit_size))
         w->failed = true;
      return false;
   }
   default:
      return false;
   }
}

/* ---- inputs and outputs (storageInputOutput16) ---- */

/* t with 32-bit components where it has 16-bit ones; NULL: none */
static const glsl_type *
wide_type(const glsl_type *t)
{
   if (glsl_type_is_array(t)) {
      const glsl_type *e = wide_type(glsl_get_array_element(t));

      return e ? glsl_array_type(e, glsl_get_length(t), 0) : NULL;
   }
   if (glsl_type_is_struct(t)) {
      const unsigned n = glsl_get_length(t);
      struct glsl_struct_field *f = calloc(n, sizeof(*f));
      bool any = false;

      for (unsigned k = 0; k < n; k++) {
         const glsl_type *w = wide_type(glsl_get_struct_field(t, k));

         f[k] = *glsl_get_struct_field_data(t, k);
         if (w) {
            f[k].type = w;
            any = true;
         }
      }
      const glsl_type *r = any ? glsl_struct_type(f, n, glsl_get_type_name(t), glsl_struct_type_is_packed(t)) : NULL;

      free(f);
      return r;
   }
   enum glsl_base_type base;

   switch (glsl_get_base_type(t)) {
   case GLSL_TYPE_FLOAT16:
      base = GLSL_TYPE_FLOAT;
      break;
   case GLSL_TYPE_INT16:
      base = GLSL_TYPE_INT;
      break;
   case GLSL_TYPE_UINT16:
      base = GLSL_TYPE_UINT;
      break;
   default:
      return NULL;
   }
   return glsl_type_is_matrix(t) ? glsl_matrix_type(base, glsl_get_vector_elements(t), glsl_get_matrix_columns(t))
                                 : glsl_vector_type(base, glsl_get_vector_elements(t));
}

/* a load or store of an input or output now 32 bits: its value converted from and to its 16 */
static bool
widen_io_access(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   (void)data;
   if (in->intrinsic != nir_intrinsic_load_deref && in->intrinsic != nir_intrinsic_store_deref)
      return false;
   nir_deref_instr *deref = nir_src_as_deref(in->src[0]);

   if (!nir_deref_mode_is_one_of(deref, nir_var_shader_in | nir_var_shader_out) ||
       !glsl_type_is_vector_or_scalar(deref->type) || glsl_get_bit_size(deref->type) != WIDE_BITS)
      return false;
   const enum glsl_base_type base = glsl_get_base_type(deref->type);
   const bool is_float = base == GLSL_TYPE_FLOAT;

   if (in->intrinsic == nir_intrinsic_load_deref) {
      if (in->def.bit_size != HALF_BITS)
         return false;
      b->cursor = nir_after_instr(&in->instr);
      in->def.bit_size = WIDE_BITS;
      nir_def *v = is_float ? nir_f2f16(b, &in->def) : nir_u2u16(b, &in->def);

      nir_def_rewrite_uses_after(&in->def, v);
      return true;
   }
   nir_def *v = in->src[1].ssa;

   if (v->bit_size != HALF_BITS)
      return false;
   b->cursor = nir_before_instr(&in->instr);
   /* (a signed value keeps its sign in 32 bits: a signed attachment's pack clamps) */
   nir_src_rewrite(&in->src[1], is_float ? nir_f2f32(b, v) : base == GLSL_TYPE_INT ? nir_i2i32(b, v) : nir_u2u32(b, v));
   return true;
}

/* 16-bit inputs and outputs as 32-bit ones, before they are lowered: the varyings and attributes are
 * 32 bits a component (a half float is a float there, which interpolates the same) */
void
sgxv_widen_io(nir_shader *nir)
{
   bool any = false;

   nir_foreach_variable_with_modes (var, nir, nir_var_shader_in | nir_var_shader_out) {
      const glsl_type *w = wide_type(var->type);

      if (w) {
         var->type = w;
         any = true;
      }
   }
   if (!any)
      return;
   nir_fixup_deref_types(nir);
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, widen_io_access, nir_metadata_control_flow, NULL);
}

/*
 * The narrow values of a program as above; false where something narrow is left that this does not
 * take (a narrow shared or temporary variable)
 */
bool
sgxv_lower_narrow(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   struct util_dynarray stores;
   bool any = false;

   nir_foreach_block (block, impl)
      nir_foreach_instr (instr, block) {
         nir_def *def = nir_instr_def(instr);

         if ((instr->type == nir_instr_type_intrinsic && narrow_mem(nir_instr_as_intrinsic(instr))) ||
             (def && narrow(def->bit_size)))
            any = true;
      }
   if (!any)
      return true;
   util_dynarray_init(&stores, NULL);
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_mem, nir_metadata_control_flow, &stores);
   NIR_PASS(_, nir, nir_lower_bit_size, wide_op, NULL);

   nir_index_ssa_defs(impl);
   struct widen_ctx w = {.bits = calloc(impl->ssa_alloc, 1), .n = impl->ssa_alloc,
                         .narrow = _mesa_pointer_hash_table_create(NULL)};

   nir_foreach_block (block, impl)
      nir_foreach_instr (instr, block) {
         nir_def *def = nir_instr_def(instr);

         if (def)
            w.bits[def->index] = def->bit_size;
      }
   nir_foreach_block (block, impl)
      nir_foreach_instr_safe (instr, block) {
         nir_builder b = nir_builder_create(impl);

         widen_instr(&b, instr, &w);
      }
   util_dynarray_foreach (&stores, struct narrow_store, s) {
      nir_builder b = nir_builder_at(nir_before_instr(&s->in->instr));

      nir_src_rewrite(&s->in->src[0], nir_u2uN(&b, s->in->src[0].ssa, s->bits));
   }
   free(w.bits);
   _mesa_hash_table_destroy(w.narrow, NULL);
   util_dynarray_fini(&stores);
   nir_progress(true, impl, nir_metadata_none);
   NIR_PASS(_, nir, nir_opt_dce);
   return !w.failed;
}
