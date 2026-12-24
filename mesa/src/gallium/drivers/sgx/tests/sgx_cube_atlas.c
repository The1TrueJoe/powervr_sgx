/*
 * Copyright © 2026 servidorjarvis1-svg
 * SPDX-License-Identifier: MIT
 */

/*
 * The NPOT cube atlas: native test for the atlas decision and the plane
 * stack of an NPOT cube of a 32-bit word or depth format.  Fails on the base
 * (b2e7c68c): sgx_tex_npot_cube() excludes those formats, so their six faces
 * get no w x 6h atlas and sgx_draw.c skips the draw.
 */
#include "compiler/glsl_types.h"
#include "gallium/drivers/sgx/sgx_context.h"
#include "gallium/drivers/sgx/sgx_program.h"
#include "nir.h"
#include "nir_builder.h"
#include "sgx_compiler.h"
#include "gallium/drivers/sgx/sgx_screen.h"
#include "gallium/drivers/sgx/sgx_texture.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "sgx_core.h"

#include <stdio.h>
#include <string.h>

static struct sgx_screen screen;
static struct sgx_core core;

/* the frame and texture properties of the SGX530 entry, or the SGX545's */
static void
use_core(bool sgx530)
{
   const struct sgx_core *c = sgx_core_by_name(sgx530 ? "sgx530" : "sgx545");

   memset(&core, 0, sizeof(core));
   core.host_tiled = c->host_tiled;
   core.pbe_bgra_only = c->pbe_bgra_only;
   core.pbe_rows_only = c->pbe_rows_only;
   core.zls_morton = c->zls_morton;
   core.twiddle_square_morton = c->twiddle_square_morton;
   core.tex_shadow_compare = c->tex_shadow_compare;
   core.tex_old_layouts = c->tex_old_layouts;
   screen.core = &core;
}

static void
init(bool host_tiled, bool integers)
{
   memset(&screen, 0, sizeof(screen));
   use_core(host_tiled);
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

/* A planar NPOT cube's sample, run through the real driver lowering and the
 * real compiler (no GPU).  The broken pass built plane c's state AFTER its
 * own clone: nir_builder_instr_insert advances the cursor, so the state SSA
 * did not dominate the read and sgx_compile died with "use of a value with
 * no register".  Four channels (RGBA32F / RGBA32I) and two-channel integer
 * (RG32I) samples catch it; a one-channel (R32F) sample is the control. */
static void
compile_cube_planes(unsigned np4, unsigned np2, enum glsl_base_type type,
                    const char *name)
{
   struct nir_builder b = nir_builder_init_simple_shader(
      MESA_SHADER_FRAGMENT, sgx_get_nir_options(false), "%s", name);
   nir_variable *dir = nir_variable_create(b.shader, nir_var_shader_in,
                                           glsl_vec_type(3), "dir");
   nir_variable *smp = nir_variable_create(
      b.shader, nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_CUBE, false, false, type), "t");
   nir_variable *col = nir_variable_create(b.shader, nir_var_shader_out,
                                           glsl_vec4_type(), "gl_FragColor");
   struct nir_tex_builder tb = {};
   struct sgx_pipe_shader so = {};
   struct sgx_compile_options opts = {};
   struct sgx_varyings vary = {};
   struct sgx_shader out = {};
   nir_def *r;
   nir_tex_instr *tex;
   int rc;

   dir->data.location = VARYING_SLOT_VAR0;
   col->data.location = FRAG_RESULT_COLOR;
   tb.coord = nir_load_var(&b, dir);
   tb.texture_deref = nir_build_deref_var(&b, smp);
   tb.sampler_deref = tb.texture_deref;
   tb.dim = GLSL_SAMPLER_DIM_CUBE;
   tb.dest_type = type == GLSL_TYPE_INT ? nir_type_int32 : nir_type_float32;
   r = nir_build_tex_struct(&b, nir_texop_tex, tb);
   tex = nir_instr_as_tex(nir_def_instr(r));
   tex->texture_index = tex->sampler_index = 0;
   nir_store_var(&b, col, r, 0xf);

   so.npot_cube = 1u;
   so.r32x4 = np4;
   so.r32x2 = np2;
   nir_shader_tex_pass(b.shader, sgx_lower_npot_cube, nir_metadata_control_flow,
                       &so);
   nir_opt_dce(b.shader);

   opts.driver_consts = true;
   opts.native_integers = true;
   opts.tex_r32x4 = np4;
   opts.tex_r32x2 = np2;
   sgx_assign_varyings(b.shader, false, &vary);
   rc = sgx_compile(b.shader, &opts, &vary, &out);
   if (rc) {
      fprintf(stderr, "FAIL %s: sgx_compile rc=%d: %s\n", name, rc,
              out.log ? out.log : "(no log)");
      fails++;
   } else {
      printf("  %s: compiled (%u samples)\n", name, out.n_samples);
   }
   sgx_shader_free(&out); /* also frees out.log */
   ralloc_free(b.shader);
}

int
main(void)
{
   struct pipe_resource r;

   glsl_type_singleton_init_or_ref();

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

   /* Ronda 2: the plane states must dominate their reads; 4-channel word32
    * (float and integer) and 2-channel integer samples used to fail to compile */
   compile_cube_planes(1, 0, GLSL_TYPE_FLOAT, "rgba32f-cube");
   compile_cube_planes(1, 0, GLSL_TYPE_INT, "rgba32i-cube");
   compile_cube_planes(0, 1, GLSL_TYPE_INT, "rg32i-cube");
   compile_cube_planes(0, 0, GLSL_TYPE_FLOAT, "r32f-cube-control");

   if (fails)
      fprintf(stderr, "%d check(s) failed\n", fails);
   else
      printf("sgx_cube_atlas: all checks passed\n");
   glsl_type_singleton_decref();
   return fails != 0;
}
