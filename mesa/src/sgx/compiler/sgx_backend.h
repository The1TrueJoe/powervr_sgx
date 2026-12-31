/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * A compiler backend: one per USSE generation, each in a directory of its own
 * (usse1/, usse2/; docs/MESA-LAYOUT.md). sgx_compile() picks one from the
 * core's instruction set. A backend takes the NIR the driver hands over and
 * fills the same struct sgx_shader, whatever its instruction set.
 */
#ifndef SGX_BACKEND_H
#define SGX_BACKEND_H

#include "sgx_compiler.h"

struct sgx_backend {
   const char *name; /* "USSE1" */
   /* sgx_compile() for this instruction set: 0, or -1 with out->log saying
    * why (malloc'd, as sgx_shader_free() frees it) */
   int (*compile)(struct nir_shader *nir, const struct sgx_compile_options *opts,
                  const struct sgx_varyings *vary, struct sgx_shader *out);
};

extern const struct sgx_backend sgx_usse1_backend; /* SGX530, SGX531, SGX535, SGX545 */
extern const struct sgx_backend sgx_usse2_backend; /* SGX543, SGX544, SGX554 */

#endif
