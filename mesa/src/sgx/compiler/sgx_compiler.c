/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/* The API's entry: the backend for the core's instruction set. */

#include <stdlib.h>
#include <string.h>

#include "nir.h"

#include "sgx_backend.h"
#include "sgx_core.h"

/* (no core: the SGX545's) */
static const struct sgx_backend *
backend(const struct sgx_compile_options *opts)
{
   if (opts->usse2 || (opts->core && opts->core->usse == SGX_USSE2))
      return &sgx_usse2_backend;
   return &sgx_usse1_backend;
}

int
sgx_compile(nir_shader *nir, const struct sgx_compile_options *opts,
            const struct sgx_varyings *vary, struct sgx_shader *out)
{
   return backend(opts)->compile(nir, opts, vary, out);
}

void
sgx_shader_free(struct sgx_shader *s)
{
   free(s->blocks);
   free(s->code);
   free(s->blocks1);
   free(s->code1);
   free(s->log);
   memset(s, 0, sizeof(*s));
}
