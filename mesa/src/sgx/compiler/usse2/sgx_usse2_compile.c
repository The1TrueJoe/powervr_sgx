/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * The USSE2 backend (SGX543, SGX544, SGX554). It shares the USSE1 driver
 * and NIR lowering for now, with opts->usse2 set: the lowered NIR goes to
 * sgx2_compile.c and the sgx2 encoder. README.md says what is here.
 */

#include "nir.h"

#include "sgx_backend.h"

static int
usse2_compile(nir_shader *nir, const struct sgx_compile_options *opts,
              const struct sgx_varyings *vary, struct sgx_shader *out)
{
   struct sgx_compile_options o = *opts;

   o.usse2 = true;
   return sgx_usse1_backend.compile(nir, &o, vary, out);
}

const struct sgx_backend sgx_usse2_backend = {
   .name = "USSE2",
   .compile = usse2_compile,
};
