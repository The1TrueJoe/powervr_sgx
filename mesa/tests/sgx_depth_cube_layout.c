/*
 * SPDX-License-Identifier: MIT
 *
 * Native test for the depth-cube word layout (no GPU, no dEQP).
 * Build: cc -O2 -I mesa/src/gallium/drivers/sgx -o sgx_depth_cube_layout \
 *           mesa/tests/sgx_depth_cube_layout.c
 *
 * On the base tree this test does not compile: the rule lives inline in
 * sgx_texture.c and a depth cube is sent through strided rows, so all six
 * faces read face 0.  With the fix it compiles and all rows pass.
 */
#include <stdio.h>
#include "sgx_tex_layout.h"

static int fails;

static void
check(const char *name, bool cube, bool chain, bool volume, bool host_tiled,
      bool want)
{
   bool got = sgx_tex_word_strided(cube, chain, volume, host_tiled);

   printf("%-28s cube=%d chain=%d vol=%d host_tiled=%d -> strided=%d (want %d)\n",
          name, cube, chain, volume, host_tiled, got, want);
   if (got != want)
      fails++;
}

int
main(void)
{
   /* the case this piece fixes */
   check("depth cube POT", true, false, false, false, false);
   check("depth cube NPOT", true, false, false, false, false);
   /* controls: what must not change */
   check("depth 2D", false, false, false, false, true);
   check("depth 2D array", false, false, false, false, true);
   check("word chain cube", true, true, false, false, false);
   check("volume", false, false, true, false, false);
   /* SGX530 (host tiled) keeps the old words bit for bit */
   check("depth cube host_tiled", true, false, false, true, true);
   check("depth 2D host_tiled", false, false, false, true, true);

   /* the twiddled chain, now also on a POT depth cube */
   struct { const char *n; bool full, tw, ht, want; } ch[] = {
      {"depth POT cube chain", true, true, false, true},
      {"depth POT 2D chain", true, true, false, true},
      {"short chain", false, true, false, false},
      {"NPOT (not twiddled)", true, false, false, false},
      {"cube chain host_tiled", true, true, true, false},
   };
   for (unsigned i = 0; i < sizeof(ch) / sizeof(ch[0]); i++) {
      bool got = sgx_tex_depth_chain(ch[i].full, ch[i].tw, ch[i].ht);
      printf("%-28s full=%d twiddled=%d host_tiled=%d -> chain=%d (want %d)\n",
             ch[i].n, ch[i].full, ch[i].tw, ch[i].ht, got, ch[i].want);
      if (got != ch[i].want)
         fails++;
   }

   printf("%s: %d failed\n", fails ? "FAIL" : "PASS", fails);
   return fails != 0;
}
