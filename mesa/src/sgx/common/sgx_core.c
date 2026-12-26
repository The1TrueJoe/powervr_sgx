/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

#include <stddef.h>
#include <strings.h>

#include "sgx_core.h"

/* one file per core (docs/MESA-LAYOUT.md), in the order they are looked up */
#include "cores/sgx545.h"
#include "cores/sgx530.h"
#include "cores/sgx544.h"

static const struct sgx_core *const sgx_cores[] = {
   &sgx_core_sgx545,
   &sgx_core_sgx530,
   &sgx_core_sgx544,
};

/* in this build (SGX_WITH_*) */
static bool
core_built(const struct sgx_core *c)
{
   if (c == &sgx_core_sgx545)
      return SGX_WITH_SGX545;
   if (c == &sgx_core_sgx530)
      return SGX_WITH_SGX530;
   return SGX_WITH_SGX544;
}

const struct sgx_core *
sgx_core_lookup(uint32_t core_id, uint32_t core_revision)
{
   for (size_t i = 0; i < sizeof(sgx_cores) / sizeof(sgx_cores[0]); i++) {
      const struct sgx_core *c = sgx_cores[i];

      if (c->id == core_id >> 16 && core_revision >= c->rev_min &&
          core_revision <= c->rev_max)
         return core_built(c) ? c : NULL;
   }
   return NULL;
}

const struct sgx_core *
sgx_core_by_name(const char *name)
{
   for (size_t i = 0; i < sizeof(sgx_cores) / sizeof(sgx_cores[0]); i++) {
      if (!strcasecmp(sgx_cores[i]->name, name))
         return sgx_cores[i];
   }
   return NULL;
}
