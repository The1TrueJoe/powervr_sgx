/*
 * Copyright © 2026 servidorjarvis1-svg
 * SPDX-License-Identifier: MIT
 */

/*
 * Native test for the depth-cube word layout (no GPU, no dEQP).
 * The mesa job builds and runs it (<mesa>: the tree mesa/build.sh unpacks;
 * no generated headers, no GPU, no dEQP):
 *   cc -O2 -DHAVE_ENDIAN_H -I mesa/src/gallium/drivers/sgx \
 *      -I <mesa>/src/gallium/include \
 *      -I <mesa>/src -I <mesa>/include -o sgx_depth_cube_layout \
 *      mesa/tests/sgx_depth_cube_layout.c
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
   struct { const char *n; unsigned t; bool full, tw, ht, want; } ch[] = {
      {"depth POT cube chain", PIPE_TEXTURE_CUBE, true, true, false, true},
      {"depth POT 2D chain", PIPE_TEXTURE_2D, true, true, false, true},
      {"depth POT array chain", PIPE_TEXTURE_2D_ARRAY, true, true, false, true},
      {"depth POT 1D chain", PIPE_TEXTURE_1D, true, true, false, true},
      {"depth POT 1D array chain", PIPE_TEXTURE_1D_ARRAY, true, true, false, true},
      {"1D chain host_tiled", PIPE_TEXTURE_1D, true, true, true, false},
      {"depth POT 3D (no chain)", PIPE_TEXTURE_3D, true, true, false, false},
      /* a cube's words read twiddled, at any level count */
      {"short chain cube", PIPE_TEXTURE_CUBE, false, true, false, true},
      {"short chain 2D", PIPE_TEXTURE_2D, false, true, false, false},
      {"NPOT (not twiddled)", PIPE_TEXTURE_CUBE, true, false, false, false},
      {"cube chain host_tiled", PIPE_TEXTURE_CUBE, true, true, true, false},
   };
   for (unsigned i = 0; i < sizeof(ch) / sizeof(ch[0]); i++) {
      bool got = sgx_tex_depth_chain(ch[i].t, ch[i].full, ch[i].tw,
                                     ch[i].ht);
      printf("%-28s target=%u full=%d twiddled=%d host_tiled=%d -> chain=%d (want %d)\n",
             ch[i].n, ch[i].t, ch[i].full, ch[i].tw, ch[i].ht, got,
             ch[i].want);
      if (got != ch[i].want)
         fails++;
   }

   /* which levels count as the full chain: a cube's base level alone too */
   struct { const char *n; unsigned t, last, top; bool want; } fc[] = {
      {"cube 256 one level", PIPE_TEXTURE_CUBE, 0, 8, true},
      {"cube 256 full chain", PIPE_TEXTURE_CUBE, 8, 8, true},
      {"cube 256 short chain", PIPE_TEXTURE_CUBE, 3, 8, false},
      {"2D 256 one level", PIPE_TEXTURE_2D, 0, 8, false},
      {"2D 256 full chain", PIPE_TEXTURE_2D, 8, 8, true},
      {"array 256 one level", PIPE_TEXTURE_2D_ARRAY, 0, 8, false},
   };
   for (unsigned i = 0; i < sizeof(fc) / sizeof(fc[0]); i++) {
      bool got = sgx_tex_depth_full_chain(fc[i].t, fc[i].last, fc[i].top);
      printf("%-28s target=%u last=%u top=%u -> full=%d (want %d)\n",
             fc[i].n, fc[i].t, fc[i].last, fc[i].top, got, fc[i].want);
      if (got != fc[i].want)
         fails++;
   }

   printf("%s: %d failed\n", fails ? "FAIL" : "PASS", fails);
   return fails != 0;
}
