/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * The USSE2 NIR passes of sgx_nir_usse2.c that sgx_nir.c's pipeline runs
 * behind opts->usse2. The ones the gallium driver runs itself
 * (sgx_lower_npot_wrap and the others) are in sgx_compiler.h.
 */

#ifndef SGX_NIR_USSE2_H
#define SGX_NIR_USSE2_H

#include <stdbool.h>

#include "nir.h"
#include "nir_builder.h"

struct sgx_ctx;

struct remat_uses {
   bool every_use; /* SGX_DBG_REMAT_EVERY_USE */
   bool keep;      /* make no copies, only find out whether there would be any */
   bool found;
};

bool lower_dep_wrap(nir_shader *s, struct sgx_ctx *c);
bool remat_uses_pass(nir_builder *b, nir_alu_instr *a, void *data);
bool merge_discards(nir_shader *s);
bool usse2_ftrunc_instr(nir_builder *b, nir_alu_instr *alu, void *data);
bool usse2_fround_even_instr(nir_builder *b, nir_alu_instr *alu, void *data);
bool usse2_abs_of_mod_instr(nir_builder *b, nir_alu_instr *alu, void *data);
bool usse2_fcsel_instr(nir_builder *b, nir_alu_instr *alu, void *data);
bool usse2_float_select_instr(nir_builder *b, nir_alu_instr *alu, void *data);
bool undef_feeds_phi(nir_undef_instr *u);
bool uniform_ladder_instr(nir_builder *b, nir_intrinsic_instr *in, void *data);
bool uniform_mem_split(nir_builder *b, nir_intrinsic_instr *in, void *data);
bool uniform_mem_instr(nir_builder *b, nir_intrinsic_instr *in, void *data);
bool uniform_mem_group(nir_function_impl *impl);
bool mem_varying_access(nir_shader *s, struct sgx_ctx *c);
bool mem_varying_address(nir_builder *b, nir_intrinsic_instr *in, void *data);
bool int_varying_halves(nir_builder *b, nir_intrinsic_instr *in, void *data);

#endif
