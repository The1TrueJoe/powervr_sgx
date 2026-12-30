/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_pcrepro: compile a GLSL ES 1.00 vertex/fragment pair the way the
 * SGX544 driver does on the tablet, with no GPU, and print the machine
 * words ("hi lo" hex per instruction).
 *
 *   sgx_pcrepro [-n] [-v] [-u hex,hex,...] [-t unit:t0,t1,t2,t3]... \
 *               -o OUTDIR a.vert b.frag
 *
 *   -n  the native-integer switch off (SGX_NATIVE_INTS unset); default on
 *   -v  print the driver's NIR and disassembly (SGX_DEBUG=nir)
 *   -u  the draw's constant buffer dwords (the USSE2 specialization's
 *       uniform immediates)
 *   -t  a dependent-read texture unit's T0..T3 words (hex)
 *
 * It links the pair like Mesa's state tracker, hands each stage's NIR to the
 * driver's own compile entry points (the base compile and the USSE2 draw
 * specialization, no upload) and writes vs-base/fs-base/fs-draw/vs-draw .code
 * files into OUTDIR.  Build it against a Mesa 26.2.5 tree with the sgx
 * driver overlay, linking the glsl standalone, nir, gallium and sgx driver
 * static libraries (sgx_program.c and sgx_screen.c from this tree).
 */
#include <getopt.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "main/mtypes.h"
#include "nir.h"
#include "gl_nir.h"
#include "gl_nir_linker.h"
#include "linker_util.h"
#include "standalone.h"
#include "standalone_scaffolding.h"
#include "glsl_parser_extras.h"
#include "pipe/p_screen.h"
#include "sgx_compiler.h"

extern "C" {
int pcrepro_drv_init(int native_ints, int verbose);
void pcrepro_drv_fini(void);
int pcrepro_drv_compile_base(int stage, struct nir_shader *nir);
int pcrepro_drv_compile_draw(int stage, struct nir_shader *nir,
                             const uint32_t *uniforms, unsigned n_uniforms,
                             uint32_t dep_tex_mask, const uint32_t *dep_tex_words);
}

static unsigned
vec4_slots(const struct glsl_type *type, bool bindless)
{
   return glsl_count_vec4_slots(type, false, bindless);
}

static void
usage(void)
{
   fprintf(stderr,
           "usage: sgx_pcrepro [-n] [-v] [-u hex,...] [-t unit:t0,t1,t2,t3]... "
           "-o OUTDIR a.vert b.frag\n");
}

static unsigned
parse_words(const char *s, uint32_t *out, unsigned max)
{
   unsigned n = 0;

   while (*s && n < max) {
      char *end;
      unsigned long v = strtoul(s, &end, 0);

      if (end == s)
         break;
      out[n++] = (uint32_t)v;
      s = end;
      while (*s == ',' || *s == ' ')
         s++;
   }
   return n;
}

/* read OUTDIR/<stage>-<seq>.code, save it as <stage>-<kind>.code and print
 * its words */
static int
collect(const char *outdir, const char *stage, int seq, const char *kind)
{
   char src[1024], dst[1024], line[256];
   FILE *in, *out;
   unsigned n = 0;

   snprintf(src, sizeof(src), "%s/%s-%d.code", outdir, stage, seq);
   snprintf(dst, sizeof(dst), "%s/%s-%s.code", outdir, stage, kind);
   in = fopen(src, "r");
   if (!in) {
      fprintf(stderr, "pcrepro: missing %s\n", src);
      return -1;
   }
   out = fopen(dst, "w");
   while (fgets(line, sizeof(line), in)) {
      n++;
      if (out)
         fputs(line, out);
   }
   fclose(in);
   if (out)
      fclose(out);
   printf("# %s-%s %u\n", stage, kind, n);
   in = fopen(dst, "r");
   if (!in) {
      fprintf(stderr, "pcrepro: cannot reopen %s\n", dst);
      return -1;
   }
   while (fgets(line, sizeof(line), in))
      fputs(line, stdout);
   fclose(in);
   return 0;
}

int
main(int argc, char **argv)
{
   int native_ints = 1, verbose = 0;
   const char *outdir = "out";
   static uint32_t uniforms[1024];
   unsigned n_uniforms = 0;
   static uint32_t dep_tex[16 * 4];
   uint32_t dep_tex_mask = 0;
   int c, status = 0;

   while ((c = getopt(argc, argv, "nvu:t:o:")) != -1) {
      switch (c) {
      case 'n': native_ints = 0; break;
      case 'v': verbose = 1; break;
      case 'o': outdir = optarg; break;
      case 'u': n_uniforms = parse_words(optarg, uniforms, 1024); break;
      case 't': {
         char *colon = strchr(optarg, ':');
         unsigned unit;
         char *end;

         if (!colon) {
            usage();
            return 2;
         }
         unit = (unsigned)strtoul(optarg, &end, 0);
         if (end != colon || unit >= 16) {
            usage();
            return 2;
         }
         if (parse_words(colon + 1, &dep_tex[unit * 4], 4) != 4) {
            usage();
            return 2;
         }
         dep_tex_mask |= 1u << unit;
         break;
      }
      default:
         usage();
         return 2;
      }
   }
   if (argc - optind != 2) {
      usage();
      return 2;
   }
   if (mkdir(outdir, 0777) && access(outdir, F_OK) != 0) {
      perror(outdir);
      return 1;
   }
   setenv("SGX_DUMP_CODE", outdir, 1);

   struct standalone_options so;
   memset(&so, 0, sizeof(so));
   so.glsl_version = 100;
   so.do_link = 0;
   so.lower_precision = false;

   struct gl_context local_ctx;
   struct gl_context *ctx = &local_ctx;
   struct gl_shader_program *prog =
      standalone_compile_shader(&so, argc - optind, &argv[optind], ctx);
   if (!prog) {
      fprintf(stderr, "pcrepro: GLSL compile failed\n");
      return 1;
   }

   /* the screen's NIR options and integer switch, as the sgx screen and st
    * set them, before compiling the shaders again */
   ctx->screen->nir_options[MESA_SHADER_VERTEX] = sgx_nir_options();
   ctx->screen->nir_options[MESA_SHADER_FRAGMENT] = sgx_nir_options();
   ((struct pipe_shader_caps *)&ctx->screen->shader_caps[MESA_SHADER_VERTEX])->integers =
      native_ints;
   ((struct pipe_shader_caps *)&ctx->screen->shader_caps[MESA_SHADER_FRAGMENT])->integers =
      native_ints;
   ctx->Const.NativeIntegers = native_ints;
   ctx->Const.UniformBooleanTrue = native_ints ? ~0u : 0x3f800000u;
   /* st_extensions.c: the sgx screen reports max_tex_indirections 8 and no
    * transform feedback, so st disables varying packing */
   ctx->Const.DisableVaryingPacking = true;

   for (unsigned i = 0; i < prog->NumShaders; i++) {
      struct gl_shader *sh = prog->Shaders[i];

      /* force the recompile: the first one used the standalone frontend's
       * own NIR options, not the driver's */
      sh->CompileStatus = COMPILE_FAILURE;
      _mesa_glsl_compile_shader(ctx, sh, NULL, false, false, true);
      if (!sh->CompileStatus) {
         fprintf(stderr, "pcrepro: GLSL compile failed: %s\n", sh->InfoLog);
         return 1;
      }
   }

   _mesa_clear_shader_program_data(ctx, prog);
   prog->SeparateShader = false;
   prog->data->LinkStatus = LINKING_SUCCESS;
   link_shaders_init(ctx, prog);
   if (!gl_nir_link_glsl(ctx, prog) || !prog->data->LinkStatus) {
      fprintf(stderr, "pcrepro: link failed: %s\n", prog->data->InfoLog);
      return 1;
   }

   nir_shader *nir[MESA_SHADER_STAGES] = {NULL};
   for (unsigned st = MESA_SHADER_VERTEX; st <= MESA_SHADER_FRAGMENT; st++) {
      struct gl_linked_shader *ls = prog->_LinkedShaders[st];
      nir_shader *n;

      if (!ls)
         continue;
      n = ls->Program->nir;
      n->options = sgx_nir_options();
      /* st_link_glsl_to_nir */
      NIR_PASS(_, n, nir_remove_dead_variables,
               nir_var_shader_in | nir_var_shader_out, NULL);
      NIR_PASS(_, n, gl_nir_lower_buffers, prog);
      NIR_PASS(_, n, nir_lower_system_values);
      /* st_glsl_to_nir_post_opts */
      if (n->options->lower_int64_options || n->options->lower_doubles_options) {
         bool lowered = false;

         if (n->options->lower_int64_options)
            NIR_PASS(lowered, n, nir_lower_int64);
         if (lowered)
            gl_nir_opts(n);
      }
      NIR_PASS(_, n, nir_opt_intrinsics);
      nir_remove_dead_variables(n, nir_var_function_temp, NULL);
      /* st_finalize_nir: texture lowering for a non-rect, non-tg4 driver */
      {
         nir_lower_tex_options to = {.lower_rect = true,
                                     .lower_tg4_offsets = true};
         NIR_PASS(_, n, nir_lower_tex, &to);
      }
      /* st_nir_assign_uniform_locations: samplers get their index,
       * uniforms their vec4 slot */
      unsigned shaderidx = 0, loc = 0;

      nir_foreach_variable_with_modes (var, n, nir_var_uniform | nir_var_image) {
         const struct glsl_type *type = glsl_without_array(var->type);

         if (glsl_type_is_sampler(type)) {
            var->data.driver_location = shaderidx;
            shaderidx += glsl_count_attribute_slots(var->type, false);
         } else if (glsl_type_is_image(type)) {
            var->data.driver_location = 0;
         } else if (!var->state_slots) {
            var->data.driver_location = loc;
            loc += glsl_count_vec4_slots(var->type, false, false);
         }
      }
      /* st_nir_lower_uniforms (unpacked) and st_nir_lower_samplers */
      NIR_PASS(_, n, nir_lower_io, nir_var_uniform, vec4_slots,
               (nir_lower_io_options)0);
      NIR_PASS(_, n, nir_opt_constant_folding);
      NIR_PASS(_, n, gl_nir_lower_samplers, prog);
      /* st_create_common_variant: the driver takes variables, not IO
       * intrinsics, so st lowers IO back to variables and optimizes */
      if (n->info.io_lowered &&
          !(n->options->io_options & nir_io_has_intrinsics)) {
         NIR_PASS(_, n, nir_opt_dce);
         NIR_PASS(_, n, nir_unlower_io_to_vars, false);
         gl_nir_opts(n);
      }
      nir_shader_gather_info(n, nir_shader_get_entrypoint(n));
      nir[st] = n;
   }
   if (!nir[MESA_SHADER_VERTEX] || !nir[MESA_SHADER_FRAGMENT]) {
      fprintf(stderr, "pcrepro: missing vertex or fragment shader\n");
      return 1;
   }

   pcrepro_drv_init(native_ints, verbose);
   int seq = 0;

   if (!pcrepro_drv_compile_base(MESA_SHADER_VERTEX, nir[MESA_SHADER_VERTEX])) {
      fprintf(stderr, "pcrepro: vertex base compile failed\n");
      status = 1;
      goto done;
   }
   collect(outdir, "vs", seq++, "base");

   if (pcrepro_drv_compile_base(MESA_SHADER_FRAGMENT, nir[MESA_SHADER_FRAGMENT])) {
      collect(outdir, "fs", seq++, "base");
      if (!pcrepro_drv_compile_draw(MESA_SHADER_FRAGMENT, nir[MESA_SHADER_FRAGMENT],
                                    uniforms, n_uniforms, dep_tex_mask, dep_tex)) {
         fprintf(stderr, "pcrepro: fragment draw compile failed\n");
         status = 1;
      } else {
         collect(outdir, "fs", seq++, "draw");
         if (!pcrepro_drv_compile_draw(MESA_SHADER_VERTEX, nir[MESA_SHADER_VERTEX],
                                       uniforms, n_uniforms, dep_tex_mask, dep_tex)) {
            fprintf(stderr, "pcrepro: vertex draw compile failed\n");
            status = 1;
         } else {
            collect(outdir, "vs", seq++, "draw");
         }
      }
   } else {
      fprintf(stderr, "pcrepro: fragment base compile failed (skipping draw compiles)\n");
   }

done:
   pcrepro_drv_fini();
   standalone_compiler_cleanup(prog, ctx);
   return status;
}
