/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * The USSE2 backend (SGX543, SGX544, SGX554), not written yet: it refuses
 * every program. README.md says what it has to provide.
 */

#include <stdlib.h>
#include <string.h>

#include "nir.h"

#include "sgx_backend.h"

static int
usse2_compile(nir_shader *nir, const struct sgx_compile_options *opts,
              const struct sgx_varyings *vary, struct sgx_shader *out)
{
   (void)opts;
   (void)vary;
   memset(out, 0, sizeof(*out));
   out->stage = nir->info.stage;
   out->log = strdup("error: no USSE2 backend yet\n");
   return -1;
}

const struct sgx_backend sgx_usse2_backend = {
   .name = "USSE2",
   .compile = usse2_compile,
};
