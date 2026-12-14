/*
 * SPDX-License-Identifier: MIT
 *
 * Native test for which shadow-sample references a shader lowering clamps.
 * No GPU, no dEQP: cc -std=c99 -O2 -I mesa/src/gallium/drivers/sgx \
 *   -o sgx_shadow_ref mesa/tests/sgx_shadow_ref.c
 *
 * On the base tree there is no sgx_shadow.h and nir_lower_tex_shadow is
 * called with its "clamp every reference" flag unconditionally, so this test
 * does not build.  Reverting either helper to that old behaviour makes the
 * corresponding rows below fail.
 */
#include <stdio.h>

#include "sgx_shadow.h"

static int fails;

static void
check(const char *name, bool fixed_point, bool host_tiled, bool want)
{
   bool got = sgx_shadow_ref_clamp(fixed_point, host_tiled);

   printf("%-30s fixed=%d host_tiled=%d -> clamp=%d (want %d)%s\n", name,
          fixed_point, host_tiled, got, want, got == want ? "" : "  FAIL");
   if (got != want)
      fails++;
}

int
main(void)
{
   /* the case this piece fixes: D32F's out-of-range references must reach
    * the compare verbatim (ES 3.0 section 3.8.16) */
   check("depth32f cube", false, false, false);
   check("depth32f_stencil8 cube", false, false, false);
   /* fixed-point depths keep clamping */
   check("depth16", true, false, true);
   check("depth24_stencil8", true, false, true);
   /* controls: the SGX530 all-clamped shader path is unchanged */
   check("depth32f host_tiled", false, true, true);
   check("depth16 host_tiled", true, true, true);

   /* core lowering never clamps every reference on the SGX545; that flag is
    * only for the historic host-tiled path */
   if (!sgx_shadow_core_clamp_all(false)) {
      printf("%-30s -> core clamp all = 0 (want 0)\n", "SGX545 core flag");
   } else {
      printf("%-30s -> core clamp all = 1 (want 0)  FAIL\n", "SGX545 core flag");
      fails++;
   }
   if (sgx_shadow_core_clamp_all(true)) {
      printf("%-30s -> core clamp all = 1 (want 1)\n", "SGX530 core flag");
   } else {
      printf("%-30s -> core clamp all = 0 (want 1)  FAIL\n", "SGX530 core flag");
      fails++;
   }

   printf("%s: %d failed\n", fails ? "FAIL" : "PASS", fails);
   return fails != 0;
}
