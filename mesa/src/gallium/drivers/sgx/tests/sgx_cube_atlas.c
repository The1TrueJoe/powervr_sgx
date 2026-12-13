/*
 * SPDX-License-Identifier: MIT
 *
 * cube-npot-planar-atlas: native test for the atlas decision and the plane
 * stack of an NPOT cube of a 32-bit word or depth format.  Fails on the base
 * (b2e7c68c): sgx_tex_npot_cube() excludes those formats, so their six faces
 * get no w x 6h atlas and sgx_draw.c skips the draw.
 */
#include "gallium/drivers/sgx/sgx_screen.h"
#include "gallium/drivers/sgx/sgx_texture.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "sgx_core.h"

#include <stdio.h>
#include <string.h>

static struct sgx_screen screen;
static struct sgx_core core;

static void
init(bool host_tiled, bool integers)
{
   memset(&screen, 0, sizeof(screen));
   memset(&core, 0, sizeof(core));
   core.host_tiled = host_tiled;
   screen.core = &core;
   /* pipe_screen::shader_caps is const in Gallium; the test's screen is
    * writable, so set the cap through a non-const view of it. */
   ((struct pipe_shader_caps *)screen.base.shader_caps)[MESA_SHADER_FRAGMENT]
      .integers = integers;
}

static struct pipe_resource
cube(enum pipe_format format, unsigned side, unsigned levels)
{
   struct pipe_resource r;

   memset(&r, 0, sizeof(r));
   r.screen = &screen.base;
   r.target = PIPE_TEXTURE_CUBE;
   r.format = format;
   r.width0 = r.height0 = side;
   r.depth0 = 1;
   r.array_size = 6;
   r.last_level = levels - 1;
   return r;
}

static int fails;

#define CHECK(c)                                                            \
   do {                                                                     \
      if (!(c)) {                                                           \
         fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);        \
         fails++;                                                           \
      }                                                                     \
   } while (0)

int
main(void)
{
   struct pipe_resource r;

   init(false, true); /* SGX545, native integers (ES3 base) */

   /* the control byte format already had an atlas */
   r = cube(PIPE_FORMAT_R8G8B8A8_UNORM, 57, 4);
   CHECK(sgx_tex_npot_cube(&r));

   /* the cases this piece adds */
   r = cube(PIPE_FORMAT_R32_FLOAT, 57, 1);
   CHECK(sgx_tex_npot_cube(&r));
   r = cube(PIPE_FORMAT_R16_SINT, 57, 4);
   CHECK(sgx_tex_npot_cube(&r));
   r = cube(PIPE_FORMAT_R32G32B32A32_FLOAT, 57, 4);
   CHECK(sgx_tex_npot_cube(&r));
   r = cube(PIPE_FORMAT_Z32_FLOAT, 57, 4);
   CHECK(sgx_tex_npot_cube(&r));
   r = cube(PIPE_FORMAT_R16_UNORM, 57, 4); /* EAC/ETC2 decompressed */
   CHECK(sgx_tex_npot_cube(&r));

   /* power-of-two cubes still take the TPU's cube layout */
   r = cube(PIPE_FORMAT_R32_FLOAT, 64, 1);
   CHECK(!sgx_tex_npot_cube(&r));
   r = cube(PIPE_FORMAT_R8G8B8A8_UNORM, 64, 1);
   CHECK(!sgx_tex_npot_cube(&r));

   /* the SGX530 (host-tiled, no integers) keeps its old stopgap for words */
   init(true, false);
   r = cube(PIPE_FORMAT_R32_FLOAT, 57, 4);
   CHECK(!sgx_tex_npot_cube(&r));
   r = cube(PIPE_FORMAT_R8G8B8A8_UNORM, 57, 4);
   CHECK(sgx_tex_npot_cube(&r));

   /* a planar cube's planes are whole atlases, so its heap size is the
    * plane count times the plane stride (not six face chains) */
   init(false, true);
   r = cube(PIPE_FORMAT_R32G32B32A32_FLOAT, 57, 4);
   CHECK(sgx_tex_plane_stride(&r) > 0);
   CHECK(sgx_tex_size(&r) == 4 * sgx_tex_plane_stride(&r));
   /* face 5 of level 0 is one face's bytes into the atlas */
   CHECK(sgx_tex_offset(&r, 0, 5) == 5 * sgx_tex_offset(&r, 0, 1));

   if (fails)
      fprintf(stderr, "%d check(s) failed\n", fails);
   else
      printf("sgx_cube_atlas: all checks passed\n");
   return fails != 0;
}
