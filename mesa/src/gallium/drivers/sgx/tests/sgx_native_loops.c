/*
 * Copyright © 2026 servidorjarvis1-svg
 * Copyright © 2026 Andrew Haines
 *
 * Based on sgx_cube_atlas.c by servidorjarvis1-svg; its copyright line
 * was restored here because this file started from that code.
 * SPDX-License-Identifier: MIT
 */

/*
 * A vertex program with a divergent integer loop runs through the driver's
 * real lowering and compiler (no GPU).  On USSE2 the vertex task has no
 * group slots, so the loop must keep its plain break: a quad_vote_any
 * intrinsic would fail to compile (the USSE2 backend has no form for it).
 * The driver's compile_shader_ints() sets the options and runs the passes;
 * this test calls the same entry point.
 */
#include "compiler/glsl_types.h"
#include "gallium/drivers/sgx/sgx_context.h"
#include "gallium/drivers/sgx/sgx_program.h"
#include "gallium/drivers/sgx/sgx_screen.h"
#include "nir.h"
#include "nir_builder.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "sgx_core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static struct sgx_screen screen;
static struct sgx_core core;
static struct sgx_context ctx;
static struct sgx_pipe_shader so;

static void
init(void)
{
   memset(&screen, 0, sizeof(screen));
   memset(&core, 0, sizeof(core));
   memset(&ctx, 0, sizeof(ctx));
   memset(&so, 0, sizeof(so));
   core.usse = SGX_USSE2;
   screen.core = &core;
   /* the driver compiles native integers when the stage's caps say so */
   ((struct pipe_shader_caps *)screen.base.shader_caps)[MESA_SHADER_VERTEX]
      .integers = 1;
   ctx.base.screen = &screen.base;
}

/* the dEQP for_dynamic_iterations shape: the loop bound comes from an
 * attribute, so its break is divergent and it has no static bound */
static struct nir_shader *
make_loop_shader(unsigned trips)
{
   nir_builder b = nir_builder_init_simple_shader(
      MESA_SHADER_VERTEX, sgx_get_nir_options(false), "native_loop");
   nir_variable *a_pos = nir_variable_create(
      b.shader, nir_var_shader_in, glsl_vec4_type(), "a_position");
   nir_variable *a_coords = nir_variable_create(
      b.shader, nir_var_shader_in, glsl_vec4_type(), "a_coords");
   nir_variable *a_one = nir_variable_create(
      b.shader, nir_var_shader_in, glsl_float_type(), "a_one");
   nir_variable *pos = nir_variable_create(
      b.shader, nir_var_shader_out, glsl_vec4_type(), "gl_Position");
   nir_variable *col = nir_variable_create(
      b.shader, nir_var_shader_out, glsl_vec_type(3), "v_color");
   nir_variable *res;
   nir_variable *ndx;

   a_pos->data.location = VERT_ATTRIB_GENERIC0;
   a_pos->data.driver_location = 0;
   a_coords->data.location = VERT_ATTRIB_GENERIC1;
   a_coords->data.driver_location = 1;
   a_one->data.location = VERT_ATTRIB_GENERIC2;
   a_one->data.driver_location = 2;
   a_one->data.precision = GLSL_PRECISION_MEDIUM;
   pos->data.location = VARYING_SLOT_POS;
   col->data.location = VARYING_SLOT_VAR0;
   col->data.precision = GLSL_PRECISION_MEDIUM;

   nir_store_var(&b, pos, nir_load_var(&b, a_pos), 0xf);
   nir_def *one = nir_f2i32(&b, nir_fadd_imm(&b, nir_load_var(&b, a_one), 0.5f));
   nir_def *bound = nir_imul(&b, one, nir_imm_int(&b, trips));

   res = nir_local_variable_create(b.impl, glsl_vec4_type(), "res");
   ndx = nir_local_variable_create(b.impl, glsl_int_type(), "ndx");
   nir_store_var(&b, res, nir_load_var(&b, a_coords), 0xf);
   nir_store_var(&b, ndx, nir_imm_int(&b, 0), 1);
   nir_push_loop(&b);
   nir_def *i = nir_load_var(&b, ndx);
   nir_push_if(&b, nir_ige(&b, i, bound));
   nir_jump(&b, nir_jump_break);
   nir_pop_if(&b, NULL);
   nir_def *r = nir_load_var(&b, res);
   nir_store_var(&b, res, nir_swizzle(&b, r, (unsigned[]){1, 2, 3, 0}, 4), 0xf);
   nir_store_var(&b, ndx, nir_iadd_imm(&b, i, 1), 1);
   nir_pop_loop(&b, NULL);
   nir_store_var(&b, col, nir_trim_vector(&b, nir_load_var(&b, res), 3), 0x7);
   return b.shader;
}

/* the dEQP 101_iterations shape: a constant-bounded vertex loop */
static struct nir_shader *
make_constant_loop_shader(unsigned trips)
{
   nir_builder b = nir_builder_init_simple_shader(
      MESA_SHADER_VERTEX, sgx_get_nir_options(false), "native_constant_loop");
   nir_variable *a_pos = nir_variable_create(
      b.shader, nir_var_shader_in, glsl_vec4_type(), "a_position");
   nir_variable *a_coords = nir_variable_create(
      b.shader, nir_var_shader_in, glsl_vec4_type(), "a_coords");
   nir_variable *pos = nir_variable_create(
      b.shader, nir_var_shader_out, glsl_vec4_type(), "gl_Position");
   nir_variable *col = nir_variable_create(
      b.shader, nir_var_shader_out, glsl_vec_type(3), "v_color");
   nir_variable *res;
   nir_variable *ndx;

   a_pos->data.location = VERT_ATTRIB_GENERIC0;
   a_pos->data.driver_location = 0;
   a_coords->data.location = VERT_ATTRIB_GENERIC1;
   a_coords->data.driver_location = 1;
   pos->data.location = VARYING_SLOT_POS;
   col->data.location = VARYING_SLOT_VAR0;
   col->data.precision = GLSL_PRECISION_MEDIUM;

   nir_store_var(&b, pos, nir_load_var(&b, a_pos), 0xf);
   res = nir_local_variable_create(b.impl, glsl_vec4_type(), "res");
   ndx = nir_local_variable_create(b.impl, glsl_int_type(), "ndx");
   nir_store_var(&b, res, nir_load_var(&b, a_coords), 0xf);
   nir_store_var(&b, ndx, nir_imm_int(&b, 0), 1);
   nir_push_loop(&b);
   nir_def *i = nir_load_var(&b, ndx);
   nir_push_if(&b, nir_ige(&b, i, nir_imm_int(&b, trips)));
   nir_jump(&b, nir_jump_break);
   nir_pop_if(&b, NULL);
   nir_def *r = nir_load_var(&b, res);
   nir_store_var(&b, res, nir_swizzle(&b, r, (unsigned[]){1, 2, 3, 0}, 4), 0xf);
   nir_store_var(&b, ndx, nir_iadd_imm(&b, i, 1), 1);
   nir_pop_loop(&b, NULL);
   nir_store_var(&b, col, nir_trim_vector(&b, nir_load_var(&b, res), 3), 0x7);
   return b.shader;
}

/* an int-free vertex shader: float position and color only */
static struct nir_shader *
make_float_shader(void)
{
   nir_builder b = nir_builder_init_simple_shader(
      MESA_SHADER_VERTEX, sgx_get_nir_options(false), "nicheck_float");
   nir_variable *a_pos = nir_variable_create(
      b.shader, nir_var_shader_in, glsl_vec4_type(), "a_position");
   nir_variable *a_col = nir_variable_create(
      b.shader, nir_var_shader_in, glsl_vec4_type(), "a_color");
   nir_variable *pos = nir_variable_create(
      b.shader, nir_var_shader_out, glsl_vec4_type(), "gl_Position");
   nir_variable *col = nir_variable_create(
      b.shader, nir_var_shader_out, glsl_vec_type(3), "v_color");

   a_pos->data.location = VERT_ATTRIB_GENERIC0;
   a_pos->data.driver_location = 0;
   a_col->data.location = VERT_ATTRIB_GENERIC1;
   a_col->data.driver_location = 1;
   pos->data.location = VARYING_SLOT_POS;
   col->data.location = VARYING_SLOT_VAR0;
   col->data.precision = GLSL_PRECISION_MEDIUM;

   nir_store_var(&b, pos, nir_load_var(&b, a_pos), 0xf);
   nir_def *c = nir_fadd_imm(&b, nir_load_var(&b, a_col), 1.0f);
   nir_store_var(&b, col, nir_trim_vector(&b, c, 3), 0x7);
   return b.shader;
}

/* compile through the driver with stderr captured, returning its text */
static char *
compile_capture(struct sgx_context *c, struct sgx_pipe_shader *shader,
                struct nir_shader *nir, bool *ok)
{
   FILE *tmp = tmpfile();
   char *text = NULL;
   int saved;

   if (!tmp)
      return NULL;
   saved = dup(STDERR_FILENO);
   if (saved < 0) {
      fclose(tmp);
      return NULL;
   }
   fflush(stderr);
   dup2(fileno(tmp), STDERR_FILENO);
   *ok = sgx_program_compile_nir(c, shader, nir);
   fflush(stderr);
   dup2(saved, STDERR_FILENO);
   close(saved);
   if (fseek(tmp, 0, SEEK_END) == 0) {
      long len = ftell(tmp);

      if (len >= 0 && fseek(tmp, 0, SEEK_SET) == 0) {
         text = calloc((size_t)len + 1, 1);

         if (text && fread(text, 1, (size_t)len, tmp) != (size_t)len) {
            free(text);
            text = NULL;
         }
      }
   }
   fclose(tmp);
   return text;
}

/* the verdict word of the first sgx: nicheck line in text, or NULL */
static const char *
nicheck_verdict(const char *text)
{
   static char verdict[32];
   const char *p = text ? strstr(text, "sgx: nicheck ") : NULL;
   const char *end, *start;
   size_t len;

   if (!p)
      return NULL;
   end = strchr(p, '\n');
   if (!end)
      end = p + strlen(p);
   start = end;
   while (start > p && start[-1] != ' ')
      start--;
   len = (size_t)(end - start);
   if (len == 0 || len >= sizeof(verdict))
      return NULL;
   memcpy(verdict, start, len);
   verdict[len] = 0;
   return verdict;
}

int
main(void)
{
   struct nir_shader *nir;
   int fails = 0;

   glsl_type_singleton_init_or_ref();
   init();

   nir = make_loop_shader(3);
   if (!sgx_program_compile_nir(&ctx, &so, nir)) {
      fprintf(stderr, "FAIL: native integer vertex loop did not compile\n");
      fails++;
   } else {
      printf("  native integer vertex loop: compiled through the driver pipeline\n");
   }
   ralloc_free(nir);

   nir = make_loop_shader(101);
   if (!sgx_program_compile_nir(&ctx, &so, nir)) {
      fprintf(stderr, "FAIL: 101-iteration dynamic vertex loop did not compile\n");
      fails++;
   } else {
      printf("  101-iteration dynamic vertex loop: compiled through the driver pipeline\n");
   }
   ralloc_free(nir);

   nir = make_constant_loop_shader(101);
   if (!sgx_program_compile_nir(&ctx, &so, nir)) {
      fprintf(stderr, "FAIL: 101-iteration constant vertex loop did not compile\n");
      fails++;
   } else {
      printf("  101-iteration constant vertex loop: compiled through the driver pipeline\n");
   }
   ralloc_free(nir);

   /* SGX_DEBUG=nicheck: an int-free shader compiles the same either way, a
    * loop's integers differ (native integer ops, or floats) */
   sgx_drv_debug2 |= SGX_DEBUG2_NI_CHECK;
   {
      static const struct {
         const char *what;
         bool loop;
         const char *want;
      } checks[] = {
         {"int-free vertex shader", false, "same"},
         {"integer loop vertex shader", true, "differs"},
      };

      for (unsigned i = 0; i < sizeof(checks) / sizeof(checks[0]); i++) {
         bool ok = false;
         const char *verdict;
         char *log;

         nir = checks[i].loop ? make_loop_shader(3) : make_float_shader();
         log = compile_capture(&ctx, &so, nir, &ok);
         verdict = nicheck_verdict(log);

         if (!ok) {
            fprintf(stderr, "FAIL: %s did not compile\n", checks[i].what);
            fails++;
         } else if (!verdict) {
            fprintf(stderr, "FAIL: %s: no nicheck line (log: %s)\n",
                    checks[i].what, log ? log : "");
            fails++;
         } else if (strcmp(verdict, checks[i].want)) {
            fprintf(stderr, "FAIL: %s: nicheck %s, expected %s\n",
                    checks[i].what, verdict, checks[i].want);
            fails++;
         } else {
            printf("  %s: nicheck %s\n", checks[i].what, verdict);
         }
         free(log);
         ralloc_free(nir);
      }
   }
   sgx_drv_debug2 &= ~SGX_DEBUG2_NI_CHECK;
   free(so.vary);

   if (fails)
      fprintf(stderr, "%d check(s) failed\n", fails);
   else
      printf("sgx_native_loops: all checks passed\n");
   glsl_type_singleton_decref();
   return fails != 0;
}
