/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * Driver side of sgx_pcrepro: a fake SGX544 screen/core/context (no GPU, no
 * winsys calls) that compiles NIR through the gallium driver's own entry
 * points, the base compile a shader state gets at creation and the USSE2
 * draw specialization (sgx_usse2_specialize's compile_shader call), without
 * uploading the programs.  The driver's SGX_DUMP_CODE writes the words.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "nir.h"
#include "gallium/drivers/sgx/sgx_context.h"
#include "gallium/drivers/sgx/sgx_program.h"
#include "gallium/drivers/sgx/sgx_screen.h"
#include "sgx_core.h"

static struct sgx_screen screen;
static struct sgx_core core;
static struct sgx_context ctx;
static struct sgx_pipe_shader vs_so, fs_so;

int
pcrepro_drv_init(int native_ints, int verbose)
{
   memset(&screen, 0, sizeof(screen));
   memset(&core, 0, sizeof(core));
   memset(&ctx, 0, sizeof(ctx));
   memset(&vs_so, 0, sizeof(vs_so));
   memset(&fs_so, 0, sizeof(fs_so));
   core.usse = SGX_USSE2;
   screen.core = &core;
   ((struct pipe_shader_caps *)screen.base.shader_caps)[MESA_SHADER_VERTEX].integers =
      native_ints;
   ((struct pipe_shader_caps *)screen.base.shader_caps)[MESA_SHADER_FRAGMENT].integers =
      native_ints;
   ctx.base.screen = &screen.base;
   ctx.vs = &vs_so;
   ctx.fs = &fs_so;
   sgx_drv_debug = (native_ints ? SGX_DEBUG_NATIVE_INTS : 0) |
                   (verbose ? SGX_DEBUG_NIR : 0);
   return 0;
}

void
pcrepro_drv_fini(void)
{
   free(vs_so.vary);
   free(fs_so.vary);
   vs_so.vary = fs_so.vary = NULL;
}

int
pcrepro_drv_compile_base(int stage, struct nir_shader *nir)
{
   struct sgx_pipe_shader *so = stage == MESA_SHADER_VERTEX ? &vs_so : &fs_so;
   bool ok;

   memset(&ctx.usse2_spec, 0, sizeof(ctx.usse2_spec));
   memset(so, 0, sizeof(*so));
   so->discard_pa = -1;
   so->depth_pa = -1;
   ok = sgx_program_compile_nir(&ctx, so, nir);
   so->kind = ok ? SGX_SHADER_COMPILED : SGX_SHADER_UNSUPPORTED;
   return ok ? 1 : 0;
}

int
pcrepro_drv_compile_draw(int stage, struct nir_shader *nir,
                         const uint32_t *uniforms, unsigned n_uniforms,
                         uint32_t dep_tex_mask, const uint32_t *dep_tex_words)
{
   struct sgx_pipe_shader *so = stage == MESA_SHADER_VERTEX ? &vs_so : &fs_so;
   const struct sgx_varyings *fs_vary = NULL;
   bool ok;

   memset(&ctx.usse2_spec, 0, sizeof(ctx.usse2_spec));
   ctx.usse2_spec.values = uniforms;
   ctx.usse2_spec.n_values = n_uniforms;
   ctx.usse2_spec.specialized = true;
   if (stage == MESA_SHADER_FRAGMENT) {
      sgx544_blend_options(&ctx, &ctx.usse2_spec.blend);
      /* the draw's texture views are not bound here: a color texture's
       * flags (srgb and not_bgra) are zero */
      ctx.usse2_spec.srgb = 0;
      ctx.usse2_spec.not_bgra = 0;
      if (dep_tex_mask && dep_tex_words) {
         ctx.usse2_spec.tex_mask = dep_tex_mask;
         for (unsigned u = 0; u < SGX_SPEC_TEX_UNITS; u++)
            for (unsigned w = 0; w < SGX_SPEC_TEX_WORDS; w++)
               ctx.usse2_spec.tex[u][w] = dep_tex_words[u * SGX_SPEC_TEX_WORDS + w];
      }
   }
   if (stage == MESA_SHADER_VERTEX && ctx.fs &&
       ctx.fs->kind == SGX_SHADER_COMPILED)
      fs_vary = ctx.fs->vary;
   ok = sgx_program_compile_nir_draw(&ctx, so, nir, fs_vary);
   so->kind = ok ? SGX_SHADER_COMPILED : SGX_SHADER_UNSUPPORTED;
   memset(&ctx.usse2_spec, 0, sizeof(ctx.usse2_spec));
   return ok ? 1 : 0;
}
