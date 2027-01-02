/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * End-to-end tests of the compiler: shaders built with nir_builder,
 * compiled, and the program checked through the isaspec disassembler
 * (every word decodes) and through what struct sgx_shader reports.
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <cctype>
#include <sstream>
#include <string>
#include <vector>
#include <fcntl.h>
#include <unistd.h>
#include <gtest/gtest.h>

#include "compiler/glsl_types.h"
#include "nir.h"
#include "nir_builder.h"
#include "sgx_compiler.h"
#include "sgx_core.h"
#include "sgx_fixed.h"
#include "sgx_fixed_words.h"
#include "sgx_isa.h"

namespace {

class sgx_compile_test : public ::testing::Test {
 protected:
   sgx_compile_test()
   {
      glsl_type_singleton_init_or_ref();
   }

   ~sgx_compile_test()
   {
      if (compiled)
         sgx_shader_free(&out);
      ralloc_free(b.shader);
      glsl_type_singleton_decref();
   }

   void start(mesa_shader_stage stage)
   {
      b = nir_builder_init_simple_shader(stage, sgx_nir_options(), "test");
   }

   nir_variable *var(nir_variable_mode mode, const glsl_type *type,
                     const char *name, int location)
   {
      nir_variable *v = nir_variable_create(b.shader, mode, type, name);
      v->data.location = location;
      return v;
   }

   /* compile with the compiler's own layout; false on a compile error */
   bool compile(bool f16 = false, uint32_t tex_bgra = 0)
   {
      struct sgx_compile_options opts = {};
      struct sgx_varyings vary = {};

      opts.f16 = f16;
      opts.tex_bgra = tex_bgra;
      opts.pds_samples_alone = pds_alone;
      opts.f16_samples = f16_samples;
      opts.split_phases = split_phases;
      opts.dep_f16_samples = dep_f16;
      opts.tex_f32 = tex_f32;
      opts.tex_r32x4 = tex_r32x4;
      opts.tex_r32x2 = tex_r32x2;
      opts.driver_consts = true;
      opts.native_integers = native;
      opts.ubo_base_k = ubo_base_k;
      opts.rt_packed = rt_packed;
      opts.core = sgx530 ? sgx_core_by_name("sgx530") : NULL;
      opts.poly_offset = poly_offset;
      opts.line_clamp = line_clamp;
      opts.group_k = group_k;
      opts.verbose = verbose;
      opts.exact_exp2 = exact_exp2;
      sgx_assign_varyings(b.shader, b.shader->info.stage == MESA_SHADER_VERTEX,
                          &vary);
      compiled = true;
      return sgx_compile(b.shader, &opts, &vary, &out) == 0;
   }

   /* the program as text, one instruction a line */
   std::string disasm()
   {
      char *text = NULL;
      size_t len = 0;
      FILE *f = open_memstream(&text, &len);
      std::vector<uint32_t> w;
      for (unsigned i = 0; i < out.n_code; i++) {
         w.push_back((uint32_t)out.code[i]);
         w.push_back((uint32_t)(out.code[i] >> 32));
      }
      sgx_disasm(w.data(), out.n_code, f, NULL);
      fclose(f);
      std::string s(text, len);
      free(text);
      return s;
   }

   /* every word decodes to a known form with no stray bits */
   void expect_decodes()
   {
      std::string s = disasm();
      EXPECT_EQ(s.find("no match"), std::string::npos) << s;
      EXPECT_EQ(s.find("unexpected bits"), std::string::npos) << s;
      EXPECT_EQ(s.find("dontcare"), std::string::npos) << s;
   }

   nir_builder b = {};
   struct sgx_shader out = {};
   bool compiled = false;
   bool pds_alone = false;
   bool f16_samples = false;
   bool split_phases = false;
   bool dep_f16 = false;
   uint32_t tex_f32 = 0;
   uint32_t tex_r32x4 = 0, tex_r32x2 = 0;
   bool native = false;
   unsigned ubo_base_k = 0;
   uint8_t rt_packed = 0;
   bool sgx530 = false;
   unsigned poly_offset = 0;
   unsigned line_clamp = 0;
   unsigned group_k = 0;
   bool verbose = false;
   bool exact_exp2 = false;

   /* the lowered NIR: sgx_compile dumps it to stderr when verbose is set */
   std::string nir_dump(bool *ok)
   {
      int copy = dup(2), f = open("/tmp/sgx-p200-nir.txt",
                                  O_WRONLY | O_CREAT | O_TRUNC, 0600);
      fflush(stderr);
      dup2(f, 2);
      verbose = true;
      *ok = compile();
      verbose = false;
      fflush(stderr);
      dup2(copy, 2);
      close(copy); close(f);
      FILE *in = fopen("/tmp/sgx-p200-nir.txt", "r");
      std::string s;
      char buf[4096];
      size_t n;
      while ((n = fread(buf, 1, sizeof(buf), in)) > 0)
         s.append(buf, n);
      fclose(in);
      return s;
   }

   /* every float 3-source, dot and min/max word (hw 0, 2, 3, 4) has h21
    * set: the SGX530's count form */
   bool all_h21()
   {
      for (unsigned i = 0; i < out.n_code; i++) {
         uint32_t hi = (uint32_t)(out.code[i] >> 32);
         unsigned op = hi >> 27;
         if ((op == 0 || op == 2 || op == 3 || op == 4) && !(hi & (1u << 21)))
            return false;
      }
      return true;
   }

   /* a vertex shader with ivec4 attributes a, b (pa0-3, pa4-7) storing
    * fn(a, b) to a flat ivec4 varying */
   void int_vertex(nir_def *(*fn)(nir_builder *, nir_def *, nir_def *),
                   const glsl_type *t = glsl_ivec4_type())
   {
      start(MESA_SHADER_VERTEX);
      nir_variable *a = var(nir_var_shader_in, t, "a", VERT_ATTRIB_GENERIC0);
      nir_variable *bv = var(nir_var_shader_in, t, "b", VERT_ATTRIB_GENERIC1);
      nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(),
                              "gl_Position", VARYING_SLOT_POS);
      nir_variable *r = var(nir_var_shader_out, t, "r", VARYING_SLOT_VAR0);
      r->data.interpolation = INTERP_MODE_FLAT;
      nir_store_var(&b, pos, nir_imm_vec4(&b, 0, 0, 0, 1), 0xf);
      nir_store_var(&b, r, fn(&b, nir_load_var(&b, a), nir_load_var(&b, bv)),
                    0xf);
   }

   bool has(const char *text)
   {
      return disasm().find(text) != std::string::npos;
   }
};

TEST_F(sgx_compile_test, fragment_varying_to_color)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *in =
      var(nir_var_shader_in, glsl_vec4_type(), "v_coords", VARYING_SLOT_VAR0);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_store_var(&b, col, nir_load_var(&b, in), 0xf);

   ASSERT_TRUE(compile()) << out.log;
   EXPECT_GT(out.n_code, 0u);
   EXPECT_EQ(out.n_iters, 1u);
   EXPECT_EQ(out.n_flow, 0u);
   expect_decodes();
}

TEST_F(sgx_compile_test, vertex_position)
{
   start(MESA_SHADER_VERTEX);
   nir_variable *in = var(nir_var_shader_in, glsl_vec4_type(), "a_position",
                          VERT_ATTRIB_GENERIC0);
   nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(), "gl_Position",
                           VARYING_SLOT_POS);
   nir_store_var(&b, pos, nir_load_var(&b, in), 0xf);

   ASSERT_TRUE(compile()) << out.log;
   EXPECT_GT(out.n_code, 0u);
   EXPECT_GE(out.n_out_regs, 4u);
   expect_decodes();
}

/* mat4 * v from a uniform and an attribute: co-issued as efo (two result
 * lanes an instruction) */
TEST_F(sgx_compile_test, vertex_mat4_efo)
{
   start(MESA_SHADER_VERTEX);
   nir_variable *m = var(nir_var_uniform,
                         glsl_matrix_type(GLSL_TYPE_FLOAT, 4, 4), "u_mvp", -1);
   nir_variable *in = var(nir_var_shader_in, glsl_vec4_type(), "a_position",
                          VERT_ATTRIB_GENERIC0);
   nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(), "gl_Position",
                           VARYING_SLOT_POS);
   nir_deref_instr *md = nir_build_deref_var(&b, m);
   nir_def *v = nir_load_var(&b, in);
   nir_def *r = NULL;
   for (unsigned c = 0; c < 4; c++) {
      nir_def *col = nir_load_deref(&b, nir_build_deref_array_imm(&b, md, c));
      nir_def *t = nir_fmul(&b, col, nir_channel(&b, v, c));
      r = r ? nir_fadd(&b, r, t) : t;
   }
   nir_store_var(&b, pos, r, 0xf);

   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_NE(disasm().find("efo"), std::string::npos) << disasm();
}

/* A loop bounded by bool ? 3 : 0 over 32-bit ints, with mediump in F16: the
 * select must stay an integer one. Demoting it to F16 turned the bound into
 * 0.0 and folded the loop away (dEQP select_iteration_count_fragment). */
TEST_F(sgx_compile_test, fragment_int_select_loop_bound)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *in =
      var(nir_var_shader_in, glsl_vec4_type(), "v_coords", VARYING_SLOT_VAR0);
   in->data.precision = GLSL_PRECISION_MEDIUM;
   nir_variable *ub = var(nir_var_uniform, glsl_bool_type(), "ub_true", -1);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_variable *i = nir_local_variable_create(b.impl, glsl_int_type(), "i");
   nir_variable *res =
      nir_local_variable_create(b.impl, glsl_vec4_type(), "res");

   nir_store_var(&b, res, nir_load_var(&b, in), 0xf);
   nir_store_var(&b, i, nir_imm_int(&b, 0), 1);
   nir_loop *loop = nir_push_loop(&b);
   {
      nir_def *iv = nir_load_var(&b, i);
      nir_def *bound = nir_bcsel(&b, nir_load_var(&b, ub), nir_imm_int(&b, 3),
                                 nir_imm_int(&b, 0));
      nir_break_if(&b, nir_ige(&b, iv, bound));
      static const unsigned yzwx[] = {1, 2, 3, 0};
      nir_store_var(&b, res, nir_swizzle(&b, nir_load_var(&b, res), yzwx, 4),
                    0xf);
      nir_store_var(&b, i, nir_iadd_imm(&b, iv, 1), 1);
   }
   nir_pop_loop(&b, loop);
   nir_store_var(&b, col, nir_load_var(&b, res), 0xf);

   ASSERT_TRUE(compile(true)) << out.log;
   expect_decodes();
   EXPECT_GT(out.n_flow, 0u) << "the loop was folded away\n" << disasm();
}

/* px_cost: a loop of a known trip count counts each trip, one bounded by a
 * uniform only once (a lower bound, for the driver's split of a huge draw) */
static void
counted_loop(nir_builder *b, nir_variable *in, nir_variable *col, nir_def *n)
{
   nir_variable *i = nir_local_variable_create(b->impl, glsl_int_type(), "i");
   nir_variable *r = nir_local_variable_create(b->impl, glsl_vec4_type(), "r");

   nir_store_var(b, r, nir_imm_vec4(b, 0, 0, 0, 0), 0xf);
   nir_store_var(b, i, nir_imm_int(b, 0), 1);
   nir_loop *loop = nir_push_loop(b);
   {
      nir_def *iv = nir_load_var(b, i);
      nir_break_if(b, nir_ige(b, iv, n));
      nir_def *x = nir_fmul(b, nir_load_var(b, in), nir_load_var(b, r));
      nir_store_var(b, r, nir_fadd(b, x, nir_load_var(b, in)), 0xf);
      nir_store_var(b, i, nir_iadd_imm(b, iv, 1), 1);
   }
   nir_pop_loop(b, loop);
   nir_store_var(b, col, nir_load_var(b, r), 0xf);
}

TEST_F(sgx_compile_test, fragment_px_cost_counts_trips)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *in =
      var(nir_var_shader_in, glsl_vec4_type(), "v", VARYING_SLOT_VAR0);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);

   counted_loop(&b, in, col, nir_imm_int(&b, 1024));
   ASSERT_TRUE(compile(true)) << out.log;
   EXPECT_GE(out.px_cost, 1024u * 2) << disasm();
}

TEST_F(sgx_compile_test, fragment_px_cost_unknown_trips_once)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *in =
      var(nir_var_shader_in, glsl_vec4_type(), "v", VARYING_SLOT_VAR0);
   nir_variable *n = var(nir_var_uniform, glsl_int_type(), "n", -1);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);

   counted_loop(&b, in, col, nir_load_var(&b, n));
   ASSERT_TRUE(compile(true)) << out.log;
   EXPECT_GT(out.px_cost, 0u);
   EXPECT_LT(out.px_cost, 1024u) << disasm();
}

/* gl_FragColor with only some channels written (piglit
 * glsl-fs-post-increment-01): the others are undefined, not a crash */
TEST_F(sgx_compile_test, fragment_partial_color)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *in =
      var(nir_var_shader_in, glsl_vec4_type(), "v_coords", VARYING_SLOT_VAR0);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_store_var(&b, col, nir_load_var(&b, in), 0x7);

   ASSERT_TRUE(compile(true)) << out.log;
   expect_decodes();
}

/* A texel as the color: its bytes moved into BGRA order (two pck.u8.u8),
 * not unpacked to floats and packed again */
TEST_F(sgx_compile_test, fragment_texel_to_color)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *uv =
      var(nir_var_shader_in, glsl_vec_type(2), "uv", VARYING_SLOT_VAR0);
   nir_variable *smp =
      var(nir_var_uniform,
          glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT),
          "t", -1);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_deref_instr *sd = nir_build_deref_var(&b, smp);
   struct nir_tex_builder tb = {};
   tb.coord = nir_load_var(&b, uv);
   tb.texture_deref = sd;
   tb.sampler_deref = sd;
   tb.dim = GLSL_SAMPLER_DIM_2D;
   tb.dest_type = nir_type_float32;
   nir_store_var(&b, col, nir_build_tex_struct(&b, nir_texop_tex, tb), 0xf);

   ASSERT_TRUE(compile(true)) << out.log;
   expect_decodes();
   std::string s = disasm();
   EXPECT_EQ(out.n_code, 2u) << s;
   EXPECT_EQ(out.n_temps, 0u) << s;
   EXPECT_NE(s.find("pck.u8.u8"), std::string::npos) << s;
}

/* A uniform vec4 as the color: one mov from a slot the driver fills with
 * the color packed to BGRA8 (constant map format 0x12) */
TEST_F(sgx_compile_test, fragment_uniform_color_packed)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *u = var(nir_var_uniform, glsl_vec4_type(), "color", -1);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_store_var(&b, col, nir_load_var(&b, u), 0xf);

   ASSERT_TRUE(compile(true)) << out.log;
   expect_decodes();
   EXPECT_EQ(out.n_code, 1u) << disasm();
   bool packed = false;
   for (unsigned i = 0; i < out.n_consts; i++)
      packed |= out.consts[i].fmt == 0x12 && out.consts[i].k == 0;
   EXPECT_TRUE(packed);
}

/* for (i < 8) { if (r.x > a.x) break; r += b; }: a loop that can exit early
 * stays a loop (unrolled, its exits became a select tree holding all eight
 * partial sums, 31 temporaries) */
TEST_F(sgx_compile_test, fragment_early_exit_loop_kept)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *a =
      var(nir_var_shader_in, glsl_vec4_type(), "a", VARYING_SLOT_VAR0);
   nir_variable *bv =
      var(nir_var_shader_in, glsl_vec4_type(), "b", VARYING_SLOT_VAR1);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_variable *i = nir_local_variable_create(b.impl, glsl_int_type(), "i");
   nir_variable *r = nir_local_variable_create(b.impl, glsl_vec4_type(), "r");

   nir_store_var(&b, r, nir_imm_vec4(&b, 0, 0, 0, 0), 0xf);
   nir_store_var(&b, i, nir_imm_int(&b, 0), 1);
   nir_loop *loop = nir_push_loop(&b);
   {
      nir_def *iv = nir_load_var(&b, i);
      nir_break_if(&b, nir_ige_imm(&b, iv, 8));
      nir_def *rv = nir_load_var(&b, r);
      nir_break_if(&b, nir_flt(&b, nir_channel(&b, nir_load_var(&b, a), 0),
                               nir_channel(&b, rv, 0)));
      nir_store_var(&b, r, nir_fadd(&b, rv, nir_load_var(&b, bv)), 0xf);
      nir_store_var(&b, i, nir_iadd_imm(&b, iv, 1), 1);
   }
   nir_pop_loop(&b, loop);
   nir_store_var(&b, col, nir_load_var(&b, r), 0xf);

   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_GT(out.n_flow, 0u) << disasm();
   EXPECT_LE(out.n_temps, 8u) << disasm();
}

/* floor's result goes straight to the output: the one-instruction shortcut
 * (which needs every reader to take the negation) is unavailable, and the
 * generic x - fract(x) path turns inf into NaN (fsubflr(inf, inf)). Compute
 * -floor(x) with fsubflr(0, x) and negate the result instead. */
TEST_F(sgx_compile_test, fragment_floor_infinity_generic_path)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *a =
      var(nir_var_shader_in, glsl_vec4_type(), "a", VARYING_SLOT_VAR0);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_store_var(&b, col, nir_ffloor(&b, nir_load_var(&b, a)), 0xf);

   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   std::string s = disasm();
   EXPECT_NE(s.find("fsubflr"), std::string::npos) << s;
   /* the safe form: -floor(x) from fsubflr(0, x), a negated move, then +0
    * canonicalization so floor(0.5) is +0, not -0 */
   EXPECT_NE(s.find(", c48, pa0"), std::string::npos) << s;
   EXPECT_NE(s.find("-pa0, c48"), std::string::npos) << s;
   EXPECT_NE(s.find("movc.z.f32"), std::string::npos) << s;
   /* never x - fract(x), which gives inf - inf = NaN */
   EXPECT_EQ(s.find("fsubflr pa0, pa0, pa0"), std::string::npos) << s;
   EXPECT_EQ(s.find("-c52, pa0"), std::string::npos) << s;
}

/* ceil(x) is one fsubflr d, c48, -x (= -floor(-x)): the floor's negated
 * result and ceil's own negations cancel */
TEST_F(sgx_compile_test, fragment_ceil_one_instruction)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *a =
      var(nir_var_shader_in, glsl_vec4_type(), "a", VARYING_SLOT_VAR0);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_store_var(&b, col, nir_fceil(&b, nir_load_var(&b, a)), 0xf);

   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_EQ(out.n_code, 3u) << disasm(); /* fsubflr, two pck */
   EXPECT_EQ(out.n_temps, 0u) << disasm();
}

/* (a < b || c < d) ? x : y: the comparisons stay test masks and are or'ed
 * bitwise, no 1.0 / 0.0 floats (glamor's gradient repeat tests) */
TEST_F(sgx_compile_test, fragment_or_of_compares_as_masks)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *a =
      var(nir_var_shader_in, glsl_vec4_type(), "a", VARYING_SLOT_VAR0);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_def *v = nir_load_var(&b, a);
   nir_def *c1 = nir_flt(&b, nir_channel(&b, v, 0), nir_channel(&b, v, 1));
   nir_def *c2 = nir_flt(&b, nir_channel(&b, v, 2), nir_channel(&b, v, 3));
   nir_def *sel = nir_bcsel(&b, nir_ior(&b, c1, c2), v, nir_fneg(&b, v));
   nir_store_var(&b, col, sel, 0xf);

   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   std::string s = disasm();
   EXPECT_NE(s.find(" or "), std::string::npos) << s;
   EXPECT_EQ(s.find("fmaxmin"), std::string::npos) << s;
}

/* a texel whose unit arrives BGRA-ordered (tex_bgra) is the color as it
 * is: no instruction, the color register is the sampled one */
TEST_F(sgx_compile_test, fragment_bgra_texel_is_color)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *uv =
      var(nir_var_shader_in, glsl_vec_type(2), "uv", VARYING_SLOT_VAR0);
   nir_variable *smp =
      var(nir_var_uniform,
          glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT),
          "t", -1);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_deref_instr *sd = nir_build_deref_var(&b, smp);
   struct nir_tex_builder tb = {};
   tb.coord = nir_load_var(&b, uv);
   tb.texture_deref = sd;
   tb.sampler_deref = sd;
   tb.dim = GLSL_SAMPLER_DIM_2D;
   tb.dest_type = nir_type_float32;
   nir_store_var(&b, col, nir_build_tex_struct(&b, nir_texop_tex, tb), 0xf);

   ASSERT_TRUE(compile(true, 1)) << out.log;
   EXPECT_EQ(out.n_code, 0u) << disasm();
   ASSERT_EQ(out.n_samples, 1u);
   EXPECT_EQ(out.color_pa, (unsigned)out.samples[0].reg);
}

/* ... and read as a value, its red and blue come from bytes 2 and 0 */
TEST_F(sgx_compile_test, fragment_bgra_texel_unpacks_zyxw)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *uv =
      var(nir_var_shader_in, glsl_vec_type(2), "uv", VARYING_SLOT_VAR0);
   nir_variable *smp =
      var(nir_var_uniform,
          glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT),
          "t", -1);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_deref_instr *sd = nir_build_deref_var(&b, smp);
   struct nir_tex_builder tb = {};
   tb.coord = nir_load_var(&b, uv);
   tb.texture_deref = sd;
   tb.sampler_deref = sd;
   tb.dim = GLSL_SAMPLER_DIM_2D;
   tb.dest_type = nir_type_float32;
   nir_def *t = nir_build_tex_struct(&b, nir_texop_tex, tb);
   nir_store_var(&b, col, nir_fmul_imm(&b, t, 0.5), 0xf);

   ASSERT_TRUE(compile(false, 1)) << out.log;
   expect_decodes();
   std::string s = disasm();
   /* channel 0 (red) unpacked from byte 2 */
   size_t at = s.find("pck.f32.u8 r0, pa");
   ASSERT_NE(at, std::string::npos) << s;
   std::string line = s.substr(at, s.find('\n', at) - at);
   EXPECT_NE(line.find(".l2,"), std::string::npos) << s;
}

/* pds_samples_alone: a varying only a sample reads has no plain iteration;
 * the sample is the first PA register (a texture-only fs: one PDS sample
 * into pa0, the color) */
TEST_F(sgx_compile_test, fragment_sample_only_varying_not_iterated)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *uv =
      var(nir_var_shader_in, glsl_vec_type(2), "uv", VARYING_SLOT_VAR0);
   nir_variable *smp =
      var(nir_var_uniform,
          glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT),
          "t", -1);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_deref_instr *sd = nir_build_deref_var(&b, smp);
   struct nir_tex_builder tb = {};
   tb.coord = nir_load_var(&b, uv);
   tb.texture_deref = sd;
   tb.sampler_deref = sd;
   tb.dim = GLSL_SAMPLER_DIM_2D;
   tb.dest_type = nir_type_float32;
   nir_store_var(&b, col, nir_build_tex_struct(&b, nir_texop_tex, tb), 0xf);

   pds_alone = true;
   ASSERT_TRUE(compile(true, 1)) << out.log;
   ASSERT_EQ(out.n_iters, 1u);
   EXPECT_TRUE(out.iters[0].sample);
   EXPECT_EQ(out.iters[0].pa, 0u);
   EXPECT_EQ(out.color_pa, 0u);
   EXPECT_EQ(out.n_code, 0u) << disasm();
}

/* two mat4 * v back to back (position, then a texture coordinate): the
 * second chain's first efo stores the first chain's last lane (d=i1), so only
 * the last chain ends with mov oN, i1 */
TEST_F(sgx_compile_test, vertex_efo_chains_share_the_mov)
{
   start(MESA_SHADER_VERTEX);
   nir_variable *m = var(nir_var_uniform,
                         glsl_matrix_type(GLSL_TYPE_FLOAT, 4, 4), "u_mvp", -1);
   nir_variable *t = var(nir_var_uniform,
                         glsl_matrix_type(GLSL_TYPE_FLOAT, 4, 4), "u_tex", -1);
   nir_variable *in = var(nir_var_shader_in, glsl_vec4_type(), "a_position",
                          VERT_ATTRIB_GENERIC0);
   nir_variable *tc =
      var(nir_var_shader_in, glsl_vec4_type(), "a_tc", VERT_ATTRIB_GENERIC1);
   nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(), "gl_Position",
                           VARYING_SLOT_POS);
   nir_variable *vt =
      var(nir_var_shader_out, glsl_vec4_type(), "v_tc", VARYING_SLOT_VAR0);
   nir_variable *mats[2] = {m, t}, *srcs[2] = {in, tc}, *dsts[2] = {pos, vt};
   for (unsigned q = 0; q < 2; q++) {
      nir_deref_instr *md = nir_build_deref_var(&b, mats[q]);
      nir_def *v = nir_load_var(&b, srcs[q]);
      nir_def *r = NULL;
      for (unsigned c = 0; c < 4; c++) {
         nir_def *col =
            nir_load_deref(&b, nir_build_deref_array_imm(&b, md, c));
         nir_def *x = nir_fmul(&b, col, nir_channel(&b, v, c));
         r = r ? nir_fadd(&b, r, x) : x;
      }
      nir_store_var(&b, dsts[q], r, 0xf);
   }

   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   std::string s = disasm();
   unsigned movs = 0;
   for (size_t at = s.find(", i1"); at != std::string::npos;
        at = s.find(", i1", at + 1))
      movs += s.rfind("mov ", at) != std::string::npos &&
              s.rfind("mov ", at) > s.rfind('\n', at);
   EXPECT_EQ(movs, 1u) << s;
   EXPECT_NE(s.find("d=i1"), std::string::npos) << s;
}

/* x = x * a + b, steps times, each on the one before: one fmad a step */
static nir_def *
fmad_steps(nir_builder *b, nir_def *x, nir_def *a, nir_def *c, unsigned steps)
{
   for (unsigned k = 0; k < steps; k++)
      x = nir_fadd(b, nir_fmul(b, x, a), c);
   return x;
}

static nir_def *
mat4_times(nir_builder *b, nir_variable *m, nir_def *v)
{
   nir_deref_instr *md = nir_build_deref_var(b, m);
   nir_def *r = NULL;

   for (unsigned c = 0; c < 4; c++) {
      nir_def *col = nir_load_deref(b, nir_build_deref_array_imm(b, md, c));
      nir_def *t = nir_fmul(b, col, nir_channel(b, v, c));

      r = r ? nir_fadd(b, r, t) : t;
   }
   return r;
}

/* disasm()'s lines without the hex words they start with */
static std::vector<std::string>
words(const std::string &s)
{
   std::vector<std::string> w;
   std::istringstream in(s);

   for (std::string l; std::getline(in, l);)
      w.push_back(l.size() > 19 ? l.substr(19) : "");
   return w;
}

/* where the efo runs of a program start */
static std::vector<unsigned>
efo_starts(const std::vector<std::string> &w)
{
   std::vector<unsigned> at;
   bool in_run = false;

   for (unsigned i = 0; i < w.size(); i++) {
      bool efo = w[i].compare(0, 4, "efo ") == 0;

      if (efo && !in_run)
         at.push_back(i);
      in_run = efo && w[i].find(" nosched") != std::string::npos;
   }
   return at;
}

/* An efo run may not start at word 8 of 16, nor past word 28: the hardware
 * loses I0/I1 at some of those (ISA.md "Where an efo run may start"). mat4 * v
 * at every distance from the start: efos up to word 28, behind a nop where
 * they would start at 8 or 24, and the same sum as fmads from there. */
TEST_F(sgx_compile_test, vertex_efo_run_start)
{
   for (unsigned steps = 0; steps < 72; steps++) {
      start(MESA_SHADER_VERTEX);
      nir_variable *m = var(nir_var_uniform, glsl_matrix_type(GLSL_TYPE_FLOAT, 4, 4), "u_mvp", -1);
      nir_variable *in = var(nir_var_shader_in, glsl_vec4_type(), "a_position", VERT_ATTRIB_GENERIC0);
      nir_variable *in2 = var(nir_var_shader_in, glsl_vec4_type(), "a_b", VERT_ATTRIB_GENERIC1);
      nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(), "gl_Position", VARYING_SLOT_POS);
      nir_variable *vt = var(nir_var_shader_out, glsl_vec4_type(), "v_t", VARYING_SLOT_VAR0);
      nir_def *v = nir_load_var(&b, in), *u = nir_load_var(&b, in2);
      nir_def *x = fmad_steps(&b, nir_channel(&b, u, 0), nir_channel(&b, u, 1),
                              nir_channel(&b, u, 2), steps);

      nir_store_var(&b, vt, nir_replicate(&b, x, 4), 0xf);
      nir_store_var(&b, pos, mat4_times(&b, m, v), 0xf);
      ASSERT_TRUE(compile()) << out.log;
      expect_decodes();

      std::vector<std::string> w = words(disasm());
      std::vector<unsigned> runs = efo_starts(w);

      if (steps > 28) {
         EXPECT_TRUE(runs.empty()) << steps << "\n" << disasm();
      } else {
         ASSERT_EQ(runs.size(), 1u) << steps << "\n" << disasm();
         EXPECT_EQ(runs[0], steps + (steps % 16 == 8)) << disasm();
      }
      sgx_shader_free(&out);
      compiled = false;
      ralloc_free(b.shader);
      b.shader = NULL;
   }
}

/* Only the sums that start too late become fmads: the first one stays efos */
TEST_F(sgx_compile_test, vertex_efo_only_early_runs)
{
   start(MESA_SHADER_VERTEX);
   nir_variable *m = var(nir_var_uniform, glsl_matrix_type(GLSL_TYPE_FLOAT, 4, 4), "u_mvp", -1);
   nir_variable *in = var(nir_var_shader_in, glsl_vec4_type(), "a_position", VERT_ATTRIB_GENERIC0);
   nir_variable *in2 = var(nir_var_shader_in, glsl_vec4_type(), "a_b", VERT_ATTRIB_GENERIC1);
   nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(), "gl_Position", VARYING_SLOT_POS);
   nir_variable *v0 = var(nir_var_shader_out, glsl_vec4_type(), "v_0", VARYING_SLOT_VAR0);
   nir_variable *v1 = var(nir_var_shader_out, glsl_vec4_type(), "v_1", VARYING_SLOT_VAR1);
   nir_def *v = nir_load_var(&b, in), *u = nir_load_var(&b, in2);

   nir_store_var(&b, pos, mat4_times(&b, m, v), 0xf);
   nir_def *x = fmad_steps(&b, nir_channel(&b, u, 0), nir_channel(&b, u, 1),
                           nir_channel(&b, u, 2), 40);
   nir_store_var(&b, v0, nir_replicate(&b, x, 4), 0xf);
   nir_store_var(&b, v1, mat4_times(&b, m, u), 0xf);
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();

   std::vector<unsigned> runs = efo_starts(words(disasm()));

   ASSERT_EQ(runs.size(), 1u) << disasm();
   EXPECT_LE(runs[0], 28u) << disasm();
}

/* A run in a loop starts again at every turn, so many words later than where
 * it is placed: no efos there, however early the loop is */
TEST_F(sgx_compile_test, vertex_efo_not_in_loop)
{
   native = true;
   start(MESA_SHADER_VERTEX);
   nir_variable *m = var(nir_var_uniform, glsl_matrix_type(GLSL_TYPE_FLOAT, 4, 4), "u_mvp", -1);
   nir_variable *lim = var(nir_var_uniform, glsl_float_type(), "u_lim", -1);
   nir_variable *in = var(nir_var_shader_in, glsl_vec4_type(), "a_b", VERT_ATTRIB_GENERIC0);
   nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(), "gl_Position", VARYING_SLOT_POS);
   nir_variable *xv = nir_local_variable_create(b.impl, glsl_float_type(), "x");
   nir_variable *kv = nir_local_variable_create(b.impl, glsl_vec4_type(), "k");
   nir_def *u = nir_load_var(&b, in);
   nir_def *y = nir_channel(&b, u, 1), *z = nir_channel(&b, u, 2);

   nir_store_var(&b, xv, nir_channel(&b, u, 0), 0x1);
   nir_push_loop(&b);
   nir_def *x = nir_load_var(&b, xv);
   nir_def *r = mat4_times(&b, m, nir_vec4(&b, x, y, x, z));
   nir_store_var(&b, kv, r, 0xf);
   nir_push_if(&b, nir_flt(&b, nir_load_var(&b, lim), nir_channel(&b, r, 0)));
   nir_jump(&b, nir_jump_break);
   nir_pop_if(&b, NULL);
   nir_store_var(&b, xv, fmad_steps(&b, x, y, z, 26), 0x1);
   nir_pop_loop(&b, NULL);
   nir_store_var(&b, pos, nir_load_var(&b, kv), 0xf);
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_TRUE(efo_starts(words(disasm())).empty()) << disasm();
}

/* The driver's smp and wdf aren't in the words yet, but count: a run behind a
 * texture read starts two words later than the listing says */
TEST_F(sgx_compile_test, vertex_efo_run_start_after_sample)
{
   unsigned last = 0;

   native = true;
   for (unsigned steps = 0; steps < 40; steps++) {
      start(MESA_SHADER_VERTEX);
      nir_variable *m = var(nir_var_uniform, glsl_matrix_type(GLSL_TYPE_FLOAT, 4, 4), "u_mvp", -1);
      nir_variable *t = var(
         nir_var_uniform, glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);
      nir_variable *in = var(nir_var_shader_in, glsl_vec4_type(), "a_b", VERT_ATTRIB_GENERIC0);
      nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(), "gl_Position", VARYING_SLOT_POS);
      nir_def *u = nir_load_var(&b, in);
      struct nir_tex_builder tb = {};

      tb.coord = nir_channels(&b, u, 0x3);
      tb.texture_deref = tb.sampler_deref = nir_build_deref_var(&b, t);
      tb.dim = GLSL_SAMPLER_DIM_2D;
      tb.dest_type = nir_type_float32;
      nir_def *x = fmad_steps(&b, nir_channel(&b, nir_build_tex_struct(&b, nir_texop_tex, tb), 0),
                              nir_channel(&b, u, 1), nir_channel(&b, u, 2), steps);
      nir_def *v = nir_vec4(&b, x, nir_channel(&b, u, 1), x, nir_channel(&b, u, 2));
      nir_store_var(&b, pos, mat4_times(&b, m, v), 0xf);
      ASSERT_TRUE(compile()) << out.log;
      expect_decodes();
      ASSERT_EQ(out.n_samples, 1u);
      ASSERT_TRUE(out.samples[0].dependent);
      for (unsigned r : efo_starts(words(disasm()))) {
         EXPECT_NE((r + 2) % 16, 8u) << steps << "\n" << disasm();
         EXPECT_LE(r + 2, 28u) << steps << "\n" << disasm();
         last = MAX2(last, r + 2);
      }
      sgx_shader_free(&out);
      compiled = false;
      ralloc_free(b.shader);
      b.shader = NULL;
   }
   EXPECT_EQ(last, 28u);
}

/* f16_samples: a mediump texel returns F16 into two registers and is read
 * as their halves, with no unpack */
TEST_F(sgx_compile_test, fragment_f16_sample_not_unpacked)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *uv =
      var(nir_var_shader_in, glsl_vec_type(2), "uv", VARYING_SLOT_VAR0);
   nir_variable *c4 =
      var(nir_var_shader_in, glsl_vec4_type(), "c", VARYING_SLOT_VAR1);
   c4->data.precision = GLSL_PRECISION_MEDIUM;
   nir_variable *smp =
      var(nir_var_uniform,
          glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT),
          "t", -1);
   smp->data.precision = GLSL_PRECISION_MEDIUM;
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_deref_instr *sd = nir_build_deref_var(&b, smp);
   struct nir_tex_builder tb = {};
   tb.coord = nir_load_var(&b, uv);
   tb.texture_deref = sd;
   tb.sampler_deref = sd;
   tb.dim = GLSL_SAMPLER_DIM_2D;
   tb.dest_type = nir_type_float32;
   nir_def *t = nir_build_tex_struct(&b, nir_texop_tex, tb);
   nir_store_var(&b, col, nir_fmul(&b, t, nir_load_var(&b, c4)), 0xf);

   f16_samples = true;
   ASSERT_TRUE(compile(true)) << out.log;
   expect_decodes();
   ASSERT_EQ(out.n_samples, 1u);
   EXPECT_TRUE(out.samples[0].f16);
   std::string s = disasm();
   EXPECT_EQ(s.find("pck.f16.u8"), std::string::npos) << s;
   EXPECT_EQ(s.find("pck.f32.u8"), std::string::npos) << s;
}

/* ... and a projected sample (TXP: xy and w of one vec4 varying): the PDS
 * projects as it samples, so the varying isn't iterated either */
TEST_F(sgx_compile_test, fragment_proj_sample_only_varying_not_iterated)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *tc =
      var(nir_var_shader_in, glsl_vec4_type(), "tc", VARYING_SLOT_VAR0);
   nir_variable *c4 =
      var(nir_var_shader_in, glsl_vec4_type(), "c", VARYING_SLOT_VAR1);
   nir_variable *smp =
      var(nir_var_uniform,
          glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT),
          "t", -1);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_deref_instr *sd = nir_build_deref_var(&b, smp);
   nir_def *v = nir_load_var(&b, tc);
   nir_tex_instr *tx = nir_tex_instr_create(b.shader, 4);
   tx->op = nir_texop_tex;
   tx->sampler_dim = GLSL_SAMPLER_DIM_2D;
   tx->dest_type = nir_type_float32;
   tx->coord_components = 2;
   tx->src[0] =
      nir_tex_src_for_ssa(nir_tex_src_coord, nir_channels(&b, v, 0x3));
   tx->src[1] =
      nir_tex_src_for_ssa(nir_tex_src_projector, nir_channel(&b, v, 3));
   tx->src[2] = nir_tex_src_for_ssa(nir_tex_src_texture_deref, &sd->def);
   tx->src[3] = nir_tex_src_for_ssa(nir_tex_src_sampler_deref, &sd->def);
   nir_def_init(&tx->instr, &tx->def, 4, 32);
   nir_builder_instr_insert(&b, &tx->instr);
   nir_def *texel = &tx->def;
   nir_store_var(&b, col, nir_fmul(&b, texel, nir_load_var(&b, c4)), 0xf);

   pds_alone = true;
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   unsigned plain = 0, proj = 0;
   for (unsigned i = 0; i < out.n_iters; i++) {
      plain += !out.iters[i].sample;
      proj += out.iters[i].sample && out.iters[i].proj;
   }
   EXPECT_EQ(plain, 1u); /* c only */
   EXPECT_EQ(proj, 1u);
}

/* the SGX530's: no projected PDS sample (ht_finish_fs), so texture2DProj's
 * vec4 divides by w in the program and samples with an smp */
TEST_F(sgx_compile_test, sgx530_proj_sample_divides_in_program)
{
   sgx530 = true;
   start(MESA_SHADER_FRAGMENT);
   nir_variable *tc =
      var(nir_var_shader_in, glsl_vec4_type(), "tc", VARYING_SLOT_VAR0);
   nir_variable *smp =
      var(nir_var_uniform,
          glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT),
          "t", -1);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_deref_instr *sd = nir_build_deref_var(&b, smp);
   nir_def *v = nir_load_var(&b, tc);
   nir_tex_instr *tx = nir_tex_instr_create(b.shader, 4);
   tx->op = nir_texop_tex;
   tx->sampler_dim = GLSL_SAMPLER_DIM_2D;
   tx->dest_type = nir_type_float32;
   tx->coord_components = 2;
   tx->src[0] =
      nir_tex_src_for_ssa(nir_tex_src_coord, nir_channels(&b, v, 0x3));
   tx->src[1] =
      nir_tex_src_for_ssa(nir_tex_src_projector, nir_channel(&b, v, 3));
   tx->src[2] = nir_tex_src_for_ssa(nir_tex_src_texture_deref, &sd->def);
   tx->src[3] = nir_tex_src_for_ssa(nir_tex_src_sampler_deref, &sd->def);
   nir_def_init(&tx->instr, &tx->def, 4, 32);
   nir_builder_instr_insert(&b, &tx->instr);
   nir_store_var(&b, col, &tx->def, 0xf);

   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   for (unsigned i = 0; i < out.n_iters; i++)
      EXPECT_FALSE(out.iters[i].sample && out.iters[i].proj) << out.log;
   ASSERT_EQ(out.n_samples, 1u) << out.log;
   EXPECT_TRUE(out.samples[0].dependent) << out.log;
   EXPECT_TRUE(has("frcp")) << disasm();
}

/* a flat texture coordinate, plain and projected: the PDS would interpolate
 * it as it samples, so the set is iterated flat and the sample is dependent */
TEST_F(sgx_compile_test, fragment_flat_coordinate_sample_is_dependent)
{
   for (unsigned proj = 0; proj < 2; proj++) {
      start(MESA_SHADER_FRAGMENT);
      nir_variable *tc =
         var(nir_var_shader_in, glsl_vec4_type(), "tc", VARYING_SLOT_VAR0);
      nir_variable *smp = var(
         nir_var_uniform,
         glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT),
         "t", -1);
      nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(),
                              "gl_FragColor", FRAG_RESULT_COLOR);
      tc->data.interpolation = INTERP_MODE_FLAT;
      /* (mediump: a highp flat float is split) */
      tc->data.precision = GLSL_PRECISION_MEDIUM;
      nir_deref_instr *sd = nir_build_deref_var(&b, smp);
      nir_def *v = nir_load_var(&b, tc);
      nir_tex_instr *tx = nir_tex_instr_create(b.shader, proj ? 4 : 3);
      tx->op = nir_texop_tex;
      tx->sampler_dim = GLSL_SAMPLER_DIM_2D;
      tx->dest_type = nir_type_float32;
      tx->coord_components = 2;
      tx->src[0] =
         nir_tex_src_for_ssa(nir_tex_src_coord, nir_channels(&b, v, 0x3));
      tx->src[1] = nir_tex_src_for_ssa(nir_tex_src_texture_deref, &sd->def);
      tx->src[2] = nir_tex_src_for_ssa(nir_tex_src_sampler_deref, &sd->def);
      if (proj)
         tx->src[3] =
            nir_tex_src_for_ssa(nir_tex_src_projector, nir_channel(&b, v, 3));
      nir_def_init(&tx->instr, &tx->def, 4, 32);
      nir_builder_instr_insert(&b, &tx->instr);
      nir_store_var(&b, col, &tx->def, 0xf);

      pds_alone = true;
      ASSERT_TRUE(compile()) << out.log;
      expect_decodes();
      ASSERT_EQ(out.n_iters, 1u);
      EXPECT_FALSE(out.iters[0].sample);
      EXPECT_TRUE(out.iters[0].flat);
      ASSERT_EQ(out.n_samples, 1u);
      EXPECT_TRUE(out.samples[0].dependent);
      sgx_shader_free(&out);
      compiled = false;
      ralloc_free(b.shader);
      b.shader = NULL;
   }
}

/* tex_f32: a depth texture's texel is one F32 value, read as (d, 0, 0, 1)
 * and not unpacked as RGBA8, at highp and mediump */
TEST_F(sgx_compile_test, fragment_f32_texel_not_unpacked)
{
   for (unsigned f16 = 0; f16 < 2; f16++) {
      start(MESA_SHADER_FRAGMENT);
      nir_variable *uv =
         var(nir_var_shader_in, glsl_vec_type(2), "uv", VARYING_SLOT_VAR0);
      nir_variable *smp = var(
         nir_var_uniform,
         glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT),
         "t", -1);
      nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(),
                              "gl_FragColor", FRAG_RESULT_COLOR);
      nir_deref_instr *sd = nir_build_deref_var(&b, smp);
      struct nir_tex_builder tb = {};
      tb.coord = nir_load_var(&b, uv);
      tb.texture_deref = sd;
      tb.sampler_deref = sd;
      tb.dim = GLSL_SAMPLER_DIM_2D;
      tb.dest_type = nir_type_float32;
      nir_def *t = nir_build_tex_struct(&b, nir_texop_tex, tb);
      nir_def *h = f16 ? nir_f2fmp(&b, t) : NULL;
      nir_store_var(&b, col, f16 ? nir_f2f32(&b, nir_fadd(&b, h, h)) : t, 0xf);

      tex_f32 = 1;
      ASSERT_TRUE(compile(f16)) << out.log;
      expect_decodes();
      std::string s = disasm();
      EXPECT_EQ(s.find(".u8, pa"), std::string::npos) << s;
      sgx_shader_free(&out);
      compiled = false;
      ralloc_free(b.shader);
      b.shader = NULL;
   }
}

/* mediump mix of f32 values: nir_opt_algebraic_late drops the conversions
 * around the F16 flrp, leaving a flrp32 after nir_lower_flrp ran (dEQP's
 * precision.mix.mediump_fragment.scalar did not compile) */
TEST_F(sgx_compile_test, fragment_late_flrp32_lowered)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *in =
      var(nir_var_shader_in, glsl_vec_type(3), "v", VARYING_SLOT_VAR0);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(),
                           "gl_FragColor", FRAG_RESULT_COLOR);
   nir_def *v = nir_load_var(&b, in);
   nir_def *h = nir_f2fmp(&b, v);
   nir_def *m = nir_flrp(&b, nir_channel(&b, h, 0), nir_channel(&b, h, 1),
                         nir_channel(&b, h, 2));
   nir_store_var(&b, col, nir_vec4(&b, nir_f2f32(&b, m), nir_imm_float(&b, 0),
                                   nir_imm_float(&b, 0), nir_imm_float(&b, 1)),
                 0xf);
   ASSERT_TRUE(compile(true)) << out.log;
   expect_decodes();
}

/* dep_f16_samples: a dependent mediump texel whose four channels are read
 * returns F16 into two registers (the driver's T3), and isn't unpacked */
TEST_F(sgx_compile_test, fragment_dependent_f16_sample_not_unpacked)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *uv =
      var(nir_var_shader_in, glsl_vec_type(2), "uv", VARYING_SLOT_VAR0);
   nir_variable *c4 =
      var(nir_var_shader_in, glsl_vec4_type(), "c", VARYING_SLOT_VAR1);
   c4->data.precision = GLSL_PRECISION_MEDIUM;
   nir_variable *smp =
      var(nir_var_uniform,
          glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT),
          "t", -1);
   smp->data.precision = GLSL_PRECISION_MEDIUM;
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_deref_instr *sd = nir_build_deref_var(&b, smp);
   nir_def *c = nir_load_var(&b, uv);
   struct nir_tex_builder tb = {};
   tb.coord = nir_fadd_imm(&b, nir_fmul(&b, c, c), 0.1);
   tb.texture_deref = sd;
   tb.sampler_deref = sd;
   tb.dim = GLSL_SAMPLER_DIM_2D;
   tb.dest_type = nir_type_float32;
   nir_def *texel = nir_build_tex_struct(&b, nir_texop_tex, tb);
   nir_store_var(&b, col, nir_fmul(&b, texel, nir_load_var(&b, c4)), 0xf);

   f16_samples = dep_f16 = true;
   ASSERT_TRUE(compile(true)) << out.log;
   expect_decodes();
   ASSERT_EQ(out.n_samples, 1u);
   EXPECT_TRUE(out.samples[0].dependent);
   EXPECT_TRUE(out.samples[0].f16);
   EXPECT_EQ(disasm().find("pck.f16.u8"), std::string::npos) << disasm();
}

/* two plain varyings and two projected PDS-only samples: each sample comes
 * right after a plain iteration (the driver merges it into that DOUTI) */
TEST_F(sgx_compile_test, fragment_pds_samples_interleaved)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *a =
      var(nir_var_shader_in, glsl_vec4_type(), "a", VARYING_SLOT_VAR0);
   nir_variable *d =
      var(nir_var_shader_in, glsl_vec4_type(), "d", VARYING_SLOT_VAR1);
   nir_variable *tc[2] = {
      var(nir_var_shader_in, glsl_vec4_type(), "t0", VARYING_SLOT_VAR2),
      var(nir_var_shader_in, glsl_vec4_type(), "t1", VARYING_SLOT_VAR3)};
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_def *acc = nir_fmul(&b, nir_load_var(&b, a), nir_load_var(&b, d));
   for (unsigned k = 0; k < 2; k++) {
      nir_variable *smp = var(
         nir_var_uniform,
         glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT),
         k ? "s1" : "s0", -1);
      smp->data.binding = k;
      nir_deref_instr *sd = nir_build_deref_var(&b, smp);
      nir_def *v = nir_load_var(&b, tc[k]);
      nir_tex_instr *tx = nir_tex_instr_create(b.shader, 4);
      tx->op = nir_texop_tex;
      tx->sampler_dim = GLSL_SAMPLER_DIM_2D;
      tx->dest_type = nir_type_float32;
      tx->coord_components = 2;
      tx->texture_index = tx->sampler_index = k;
      tx->src[0] =
         nir_tex_src_for_ssa(nir_tex_src_coord, nir_channels(&b, v, 0x3));
      tx->src[1] =
         nir_tex_src_for_ssa(nir_tex_src_projector, nir_channel(&b, v, 3));
      tx->src[2] = nir_tex_src_for_ssa(nir_tex_src_texture_deref, &sd->def);
      tx->src[3] = nir_tex_src_for_ssa(nir_tex_src_sampler_deref, &sd->def);
      nir_def_init(&tx->instr, &tx->def, 4, 32);
      nir_builder_instr_insert(&b, &tx->instr);
      acc = nir_fmul(&b, acc, &tx->def);
   }
   nir_store_var(&b, col, acc, 0xf);

   pds_alone = true;
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   ASSERT_EQ(out.n_iters, 4u);
   for (unsigned i = 0; i < 4; i++)
      EXPECT_EQ((bool)out.iters[i].sample, (bool)(i & 1)) << "entry " << i;
   /* PA in list order */
   for (unsigned i = 1; i < 4; i++)
      EXPECT_EQ(out.iters[i].pa, out.iters[i - 1].pa + out.iters[i - 1].regs);
}

/* an if on a uniform stays a branch (glamor's repeat modes): only the side
 * taken runs, where selects compute both on every pixel */
TEST_F(sgx_compile_test, fragment_uniform_if_stays_a_branch)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *v =
      var(nir_var_shader_in, glsl_vec4_type(), "v", VARYING_SLOT_VAR0);
   nir_variable *u = var(nir_var_uniform, glsl_float_type(), "mode", -1);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_def *x = nir_load_var(&b, v);
   nir_push_if(&b, nir_flt_imm(&b, nir_load_var(&b, u), 0.5));
   nir_def *t = x;
   for (unsigned k = 0; k < 6; k++)
      t = nir_fadd(&b, nir_fmul(&b, t, t), nir_fsin(&b, t));
   nir_store_var(&b, col, t, 0xf);
   nir_push_else(&b, NULL);
   nir_store_var(&b, col, x, 0xf);
   nir_pop_if(&b, NULL);

   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_GT(out.n_flow, 0u) << disasm();
}

/* a flrp the driver adds after st lowered its own (flrp_lowered set), inside
 * an if that stays a branch: lowered, not left for the backend */
TEST_F(sgx_compile_test, fragment_flrp_after_flrp_lowered)
{
   start(MESA_SHADER_FRAGMENT);
   b.shader->info.flrp_lowered = true;
   nir_variable *v =
      var(nir_var_shader_in, glsl_vec4_type(), "v", VARYING_SLOT_VAR0);
   nir_variable *u = var(nir_var_uniform, glsl_float_type(), "mode", -1);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_def *x = nir_load_var(&b, v);
   nir_push_if(&b, nir_flt_imm(&b, nir_load_var(&b, u), 0.5));
   nir_def *t = x;
   for (unsigned k = 0; k < 3; k++)
      t = nir_flrp(&b, nir_fmul(&b, t, t), nir_fsin(&b, t),
                   nir_channel(&b, x, k));
   nir_store_var(&b, col, t, 0xf);
   nir_push_else(&b, NULL);
   nir_store_var(&b, col, x, 0xf);
   nir_pop_if(&b, NULL);

   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_GT(out.n_flow, 0u) << disasm();
}

/* a flat varying's set is iterated flat, a smooth one's isn't; a set with
 * both stays smooth */
TEST_F(sgx_compile_test, fragment_flat_varyings)
{
   for (unsigned mixed = 0; mixed < 2; mixed++) {
      start(MESA_SHADER_FRAGMENT);
      nir_variable *a =
         var(nir_var_shader_in, glsl_vec4_type(), "a", VARYING_SLOT_VAR0);
      nir_variable *bv =
         var(nir_var_shader_in, mixed ? glsl_vec2_type() : glsl_vec4_type(),
             "b", VARYING_SLOT_VAR1);
      nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(),
                              "gl_FragColor", FRAG_RESULT_COLOR);
      a->data.interpolation = INTERP_MODE_FLAT;
      /* (mediump: a highp flat float is split) */
      a->data.precision = GLSL_PRECISION_MEDIUM;
      if (mixed) {
         a->type = glsl_vec2_type();
         nir_store_var(&b, col,
                       nir_vec4(&b, nir_channel(&b, nir_load_var(&b, a), 0),
                                nir_channel(&b, nir_load_var(&b, a), 1),
                                nir_channel(&b, nir_load_var(&b, bv), 0),
                                nir_channel(&b, nir_load_var(&b, bv), 1)),
                       0xf);
      } else {
         nir_store_var(&b, col,
                       nir_fadd(&b, nir_load_var(&b, a), nir_load_var(&b, bv)),
                       0xf);
      }
      struct sgx_varyings vary = {};
      sgx_assign_varyings(b.shader, false, &vary);
      if (mixed) {
         /* both in set 0, as packing past ten sets would place them */
         ASSERT_EQ(vary.n, 2u);
         vary.v[1].set = vary.v[0].set;
         vary.v[1].comp = 2;
      }
      struct sgx_compile_options opts = {};
      opts.driver_consts = true;
      compiled = true;
      ASSERT_EQ(sgx_compile(b.shader, &opts, &vary, &out), 0) << out.log;
      expect_decodes();
      if (mixed) {
         ASSERT_EQ(out.n_iters, 1u);
         EXPECT_FALSE(out.iters[0].flat);
      } else {
         ASSERT_EQ(out.n_iters, 2u);
         EXPECT_TRUE(out.iters[0].flat);
         EXPECT_FALSE(out.iters[1].flat);
      }
      sgx_shader_free(&out);
      compiled = false;
      ralloc_free(b.shader);
      b.shader = NULL;
   }
}

/* integer division by a power of two as the GLSL front end lowers it,
 * isign(i) * (iabs(i) >> 2), and a shift left and an arithmetic shift right
 * by constants: all become float arithmetic (integers are floats here) */
TEST_F(sgx_compile_test, fragment_int_division_and_shifts)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *a =
      var(nir_var_shader_in, glsl_vec4_type(), "a", VARYING_SLOT_VAR0);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_def *v = nir_load_var(&b, a);
   nir_def *i = nir_f2i32(&b, nir_channel(&b, v, 0));
   nir_def *j = nir_f2i32(&b, nir_channel(&b, v, 1));
   nir_def *q =
      nir_imul(&b, nir_isign(&b, i), nir_ushr_imm(&b, nir_iabs(&b, i), 2));
   nir_def *l = nir_ishl_imm(&b, j, 3);
   nir_def *r = nir_ishr_imm(&b, j, 1);
   nir_store_var(&b, col,
                 nir_vec4(&b, nir_i2f32(&b, q), nir_i2f32(&b, l),
                          nir_i2f32(&b, r), nir_imm_float(&b, 1)),
                 0xf);
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
}

/* an integer op with no float form fails to compile, with an error */
TEST_F(sgx_compile_test, fragment_unsupported_int_op_fails)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *a =
      var(nir_var_shader_in, glsl_vec4_type(), "a", VARYING_SLOT_VAR0);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_def *i = nir_f2i32(&b, nir_channel(&b, nir_load_var(&b, a), 0));
   nir_def *c = nir_bit_count(&b, i);
   nir_store_var(&b, col,
                 nir_vec4(&b, nir_i2f32(&b, c), nir_imm_float(&b, 0),
                          nir_imm_float(&b, 0), nir_imm_float(&b, 1)),
                 0xf);
   EXPECT_FALSE(compile());
   EXPECT_NE(std::string(out.log ? out.log : "").find("unsupported integer op"),
             std::string::npos)
      << (out.log ? out.log : "");
}

/* split_phases: an alpha-tested texture program becomes phase 0 (the test
 * into p1, ending in the feedback nop) and phase 1 (the color); phase 0
 * writes no PA register (the inputs phase 1 reads) */
TEST_F(sgx_compile_test, fragment_alpha_test_split_in_two_phases)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *uv =
      var(nir_var_shader_in, glsl_vec_type(2), "uv", VARYING_SLOT_VAR0);
   nir_variable *c4 =
      var(nir_var_shader_in, glsl_vec4_type(), "c", VARYING_SLOT_VAR1);
   nir_variable *smp =
      var(nir_var_uniform,
          glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT),
          "t", -1);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_deref_instr *sd = nir_build_deref_var(&b, smp);
   struct nir_tex_builder tb = {};
   tb.coord = nir_load_var(&b, uv);
   tb.texture_deref = sd;
   tb.sampler_deref = sd;
   tb.dim = GLSL_SAMPLER_DIM_2D;
   tb.dest_type = nir_type_float32;
   nir_def *v = nir_fmul(&b, nir_build_tex_struct(&b, nir_texop_tex, tb),
                         nir_load_var(&b, c4));
   nir_discard_if(&b, nir_flt_imm(&b, nir_channel(&b, v, 3), 0.5));
   nir_store_var(&b, col, v, 0xf);

   split_phases = true;
   ASSERT_TRUE(compile()) << out.log;
   ASSERT_GT(out.n_code1, 0u);
   ASSERT_GT(out.n_code, 0u);
   EXPECT_EQ(out.code[out.n_code - 1], (uint64_t)0xf8000140u << 32);
   EXPECT_TRUE(out.discards);
   /* phase 0: no instruction writes PA */
   for (unsigned i = 0; i + 1 < out.n_code; i++) {
      char text[256];
      sgx_disasm_one(out.code[i], NULL, text, sizeof(text));
      std::string t(text);
      size_t sp = t.find(' ');
      EXPECT_NE(t.substr(sp + 1, 2), "pa") << t;
   }
}

/* mediump arithmetic with f16: a * b + c becomes fmad16 on F16 halves */
TEST_F(sgx_compile_test, fragment_mediump_fmad16)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *a =
      var(nir_var_shader_in, glsl_vec4_type(), "a", VARYING_SLOT_VAR0);
   nir_variable *u = var(nir_var_uniform, glsl_vec4_type(), "u", -1);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   a->data.precision = u->data.precision = col->data.precision =
      GLSL_PRECISION_MEDIUM;
   nir_def *x = nir_load_var(&b, a);
   nir_store_var(&b, col,
                 nir_ffma(&b, x, nir_load_var(&b, u), nir_fmul(&b, x, x)), 0xf);

   ASSERT_TRUE(compile(true)) << out.log;
   expect_decodes();
   EXPECT_NE(disasm().find("fmad16"), std::string::npos) << disasm();
}

/* normalize(v) of a mediump vector with f16: |v|^2 overflows F16 once |v|
 * passes 256 (ioquake3's ES renderer drew far surfaces white), so the dot
 * product and its rsq stay f32 (1 / |v| goes back to F16) */
TEST_F(sgx_compile_test, fragment_mediump_normalize_dot_f32)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *a =
      var(nir_var_shader_in, glsl_vec_type(3), "a", VARYING_SLOT_VAR0);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   a->data.precision = col->data.precision = GLSL_PRECISION_MEDIUM;
   nir_def *x = nir_load_var(&b, a);
   /* (GLSL's normalize, as the front end lowers it) */
   nir_def *n = nir_fmul(&b, x, nir_frsq(&b, nir_fdot3(&b, x, x)));
   nir_store_var(&b, col,
                 nir_vec4(&b, nir_channel(&b, n, 0), nir_channel(&b, n, 1),
                          nir_channel(&b, n, 2), nir_imm_float(&b, 1.0)),
                 0xf);

   ASSERT_TRUE(compile(true)) << out.log;
   expect_decodes();
   unsigned rsq = 0, dot = 0;
   nir_foreach_function_impl (impl, b.shader) {
      nir_foreach_block (blk, impl) {
         nir_foreach_instr (instr, blk) {
            if (instr->type != nir_instr_type_alu)
               continue;
            nir_alu_instr *alu = nir_instr_as_alu(instr);
            if (alu->op == nir_op_frsq) {
               rsq++;
               EXPECT_EQ(alu->def.bit_size, 32u);
            } else if (alu->op == nir_op_fdot3) {
               dot++;
               EXPECT_EQ(alu->def.bit_size, 32u);
            }
         }
      }
   }
   EXPECT_EQ(rsq, 1u);
   EXPECT_EQ(dot, 1u);
}

/* the same in the 16-bit NIR Mesa's front end hands over (fp16 cap):
 * rsq16(fdot3_16(v, v)) is rebuilt as the f32 root of an f32 dot product */
TEST_F(sgx_compile_test, fragment_16bit_normalize_dot_f32)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *a =
      var(nir_var_shader_in, glsl_vec_type(3), "a", VARYING_SLOT_VAR0);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   a->data.precision = col->data.precision = GLSL_PRECISION_MEDIUM;
   nir_def *x = nir_f2f16(&b, nir_load_var(&b, a));
   nir_def *n = nir_fmul(&b, x, nir_frsq(&b, nir_fdot3(&b, x, x)));
   nir_def *n32 = nir_f2f32(&b, n);
   nir_store_var(&b, col,
                 nir_vec4(&b, nir_channel(&b, n32, 0), nir_channel(&b, n32, 1),
                          nir_channel(&b, n32, 2), nir_imm_float(&b, 1.0)),
                 0xf);

   ASSERT_TRUE(compile(true)) << out.log;
   expect_decodes();
   unsigned rsq = 0;
   nir_foreach_function_impl (impl, b.shader) {
      nir_foreach_block (blk, impl) {
         nir_foreach_instr (instr, blk) {
            if (instr->type != nir_instr_type_alu)
               continue;
            nir_alu_instr *alu = nir_instr_as_alu(instr);
            if (alu->op != nir_op_frsq)
               continue;
            rsq++;
            EXPECT_EQ(alu->def.bit_size, 32u);
            nir_instr *src = nir_def_instr(alu->src[0].src.ssa);
            ASSERT_EQ(src->type, nir_instr_type_alu);
            EXPECT_EQ(nir_instr_as_alu(src)->def.bit_size, 32u);
         }
      }
   }
   EXPECT_EQ(rsq, 1u);
}

/* lowp: a color from lowp uniforms only is computed in C10 (the color
 * classes) */
TEST_F(sgx_compile_test, fragment_lowp_color_in_c10)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *u0 = var(nir_var_uniform, glsl_vec4_type(), "u0", -1);
   nir_variable *u1 = var(nir_var_uniform, glsl_vec4_type(), "u1", -1);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   u0->data.precision = u1->data.precision = col->data.precision =
      GLSL_PRECISION_LOW;
   nir_store_var(&b, col,
                 nir_fmul(&b, nir_load_var(&b, u0), nir_load_var(&b, u1)), 0xf);

   ASSERT_TRUE(compile(true)) << out.log;
   expect_decodes();
   std::string s = disasm();
   EXPECT_TRUE(s.find("sop") != std::string::npos ||
               s.find(".c10") != std::string::npos)
      << s;
}

/* a sample whose coordinate is computed is dependent: reported with its smp
 * (which decodes) for the driver to insert, and not iterated by the PDS */
TEST_F(sgx_compile_test, fragment_dependent_sample)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *uv =
      var(nir_var_shader_in, glsl_vec_type(2), "uv", VARYING_SLOT_VAR0);
   nir_variable *smp =
      var(nir_var_uniform,
          glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT),
          "t", -1);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_deref_instr *sd = nir_build_deref_var(&b, smp);
   nir_def *c = nir_load_var(&b, uv);
   struct nir_tex_builder tb = {};
   tb.coord = nir_fadd_imm(&b, nir_fmul(&b, c, c), 0.1);
   tb.texture_deref = sd;
   tb.sampler_deref = sd;
   tb.dim = GLSL_SAMPLER_DIM_2D;
   tb.dest_type = nir_type_float32;
   nir_store_var(&b, col, nir_build_tex_struct(&b, nir_texop_tex, tb), 0xf);

   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   ASSERT_EQ(out.n_samples, 1u);
   EXPECT_TRUE(out.samples[0].dependent);
   char text[256];
   ASSERT_TRUE(sgx_disasm_one(out.samples[0].smp, NULL, text, sizeof(text)));
   EXPECT_EQ(std::string(text).find("smp"), 0u) << text;
   /* no derivative: the smp still skips helper instances */
   EXPECT_NE(std::string(text).find("skipinv"), std::string::npos) << text;
   for (unsigned i = 0; i < out.n_iters; i++)
      EXPECT_FALSE(out.iters[i].sample) << "a PDS sample";
}

/* an else arm that starts with a dependent sample (its coordinate from
 * before the if, piglit texwrap's shape): the sample sits at the label, after
 * it, so the driver's branch to the label runs it (not pre_label) */
TEST_F(sgx_compile_test, fragment_dependent_sample_at_else_label)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *uv =
      var(nir_var_shader_in, glsl_vec_type(2), "uv", VARYING_SLOT_VAR0);
   nir_variable *u = var(nir_var_uniform, glsl_float_type(), "mode", -1);
   nir_variable *smp =
      var(nir_var_uniform,
          glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT),
          "t", -1);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_deref_instr *sd = nir_build_deref_var(&b, smp);
   nir_def *c = nir_load_var(&b, uv);
   nir_def *coord = nir_fadd_imm(&b, nir_fmul(&b, c, c), 0.1);
   struct nir_tex_builder tb = {};
   tb.texture_deref = sd;
   tb.sampler_deref = sd;
   tb.dim = GLSL_SAMPLER_DIM_2D;
   tb.dest_type = nir_type_float32;
   nir_push_if(&b, nir_flt_imm(&b, nir_load_var(&b, u), 0.5));
   tb.coord = nir_fmul_imm(&b, coord, 0.5);
   nir_store_var(&b, col, nir_build_tex_struct(&b, nir_texop_tex, tb), 0xf);
   nir_push_else(&b, NULL);
   tb.coord = coord;
   nir_store_var(&b, col, nir_build_tex_struct(&b, nir_texop_tex, tb), 0xf);
   nir_pop_if(&b, NULL);

   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   ASSERT_GT(out.n_flow, 0u) << disasm();
   ASSERT_EQ(out.n_samples, 2u);
   unsigned at_label = 0;
   for (unsigned k = 0; k < out.n_samples; k++) {
      EXPECT_TRUE(out.samples[k].dependent);
      for (unsigned i = 0; i < out.n_blocks; i++) {
         if (out.blocks[i].kind == SGX_BLOCK_LABEL &&
             out.blocks[i].at == out.samples[k].at) {
            at_label++;
            EXPECT_FALSE(out.samples[k].pre_label) << "sample " << k;
         }
      }
   }
   EXPECT_GT(at_label, 0u) << "no sample at a label: the test lost its shape";
}

/* vertex texture fetch (ISA.md "Vertex texture fetch"): a vertex program's
 * texture2D is a dependent smp at LOD c48 (0.0), no derivatives there, with
 * its own texture state block (the driver puts it in the vertex SA) */
TEST_F(sgx_compile_test, vertex_texture_fetch_lod0)
{
   native = true;
   start(MESA_SHADER_VERTEX);
   nir_variable *uv =
      var(nir_var_shader_in, glsl_vec_type(2), "uv", VERT_ATTRIB_GENERIC0);
   nir_variable *smp =
      var(nir_var_uniform,
          glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT),
          "t", -1);
   nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(), "gl_Position",
                           VARYING_SLOT_POS);
   nir_deref_instr *sd = nir_build_deref_var(&b, smp);
   struct nir_tex_builder tb = {};
   tb.coord = nir_load_var(&b, uv);
   tb.texture_deref = sd;
   tb.sampler_deref = sd;
   tb.dim = GLSL_SAMPLER_DIM_2D;
   tb.dest_type = nir_type_float32;
   nir_store_var(&b, pos, nir_build_tex_struct(&b, nir_texop_tex, tb), 0xf);

   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   ASSERT_EQ(out.n_samples, 1u);
   EXPECT_TRUE(out.samples[0].dependent);
   EXPECT_EQ(out.n_dep_states, 1u);
   EXPECT_EQ(out.samples[0].state, 0u);
   char text[256];
   ASSERT_TRUE(sgx_disasm_one(out.samples[0].smp, NULL, text, sizeof(text)));
   std::string t(text);
   EXPECT_EQ(t.find("smp"), 0u) << t;
   /* the LOD form (h8-9 = 2) with c48 as its LOD */
   EXPECT_EQ((out.samples[0].smp >> 40) & 3, 2u) << t;
   EXPECT_NE(t.find("c48"), std::string::npos) << t;
}

/* a post-processing pass's taps: 40 dependent samples (past the 16 a
 * program once had; a game's blur and effect passes take that many, issue
 * #5) of two textures, which share two texture state blocks, one a texture,
 * not one a sample (OpenArena's 16-tap downsample needed 16 blocks of SA) */
TEST_F(sgx_compile_test, fragment_many_dependent_samples_share_state)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *uv =
      var(nir_var_shader_in, glsl_vec_type(2), "uv", VARYING_SLOT_VAR0);
   const glsl_type *st =
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT);
   nir_variable *s0 = var(nir_var_uniform, st, "t0", -1);
   nir_variable *s1 = var(nir_var_uniform, st, "t1", -1);
   s0->data.binding = 0;
   s1->data.binding = 1;
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_def *c = nir_load_var(&b, uv);
   nir_def *sum = nir_imm_vec4(&b, 0, 0, 0, 0);
   for (unsigned i = 0; i < 40; i++) {
      nir_deref_instr *sd = nir_build_deref_var(&b, i % 5 == 4 ? s1 : s0);
      struct nir_tex_builder tb = {};
      tb.coord = nir_fadd_imm(&b, nir_fmul(&b, c, c), 0.01 * i);
      tb.texture_deref = sd;
      tb.sampler_deref = sd;
      tb.dim = GLSL_SAMPLER_DIM_2D;
      tb.dest_type = nir_type_float32;
      sum = nir_fadd(&b, sum, nir_build_tex_struct(&b, nir_texop_tex, tb));
   }
   nir_store_var(&b, col, nir_fmul_imm(&b, sum, 1.0 / 40), 0xf);

   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   ASSERT_EQ(out.n_samples, 40u);
   EXPECT_EQ(out.n_dep_states, 2u);
   int state_of[2] = {-1, -1};
   for (unsigned i = 0; i < out.n_samples; i++) {
      const struct sgx_sample_info *x = &out.samples[i];
      ASSERT_TRUE(x->dependent) << i;
      ASSERT_LT(x->sampler, 2u);
      ASSERT_LT(x->state, out.n_dep_states);
      if (state_of[x->sampler] < 0)
         state_of[x->sampler] = x->state;
      EXPECT_EQ((int)x->state, state_of[x->sampler])
         << "sample " << i << ": one block a texture";
   }
   EXPECT_NE(state_of[0], state_of[1]);
   /* SA: the constants, then 2 blocks of 4, inside sa0-sa127 */
   EXPECT_LE(out.sa_base + out.sa_slots + 4 * out.n_dep_states, 128u);
}

/* a discard without split_phases: one program, the test into the keep
 * predicate and the feedback nop, no phase 1 */
TEST_F(sgx_compile_test, fragment_discard_one_phase)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *in =
      var(nir_var_shader_in, glsl_vec4_type(), "v", VARYING_SLOT_VAR0);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_def *v = nir_load_var(&b, in);
   nir_discard_if(&b, nir_flt_imm(&b, nir_channel(&b, v, 0), 0.5));
   nir_store_var(&b, col, v, 0xf);

   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_TRUE(out.discards);
   EXPECT_EQ(out.n_code1, 0u);
   bool feedback = false;
   for (unsigned i = 0; i < out.n_blocks; i++)
      feedback |= out.blocks[i].kind == SGX_BLOCK_FEEDBACK;
   EXPECT_TRUE(feedback);
}

/* an alpha test a uniform gates, between the sample and the color math (an
 * alias-model shader's): phase 0 ends in the feedback nop */
TEST_F(sgx_compile_test, fragment_uniform_gated_discard_ends_in_feedback)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *uv =
      var(nir_var_shader_in, glsl_vec4_type(), "uv", VARYING_SLOT_VAR0);
   nir_variable *c4 =
      var(nir_var_shader_in, glsl_vec4_type(), "c", VARYING_SLOT_VAR1);
   nir_variable *on = var(nir_var_uniform, glsl_float_type(), "on", -1);
   nir_variable *smp =
      var(nir_var_uniform,
          glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT),
          "t", -1);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_deref_instr *sd = nir_build_deref_var(&b, smp);
   struct nir_tex_builder tb = {};
   tb.coord = nir_trim_vector(&b, nir_load_var(&b, uv), 2);
   tb.texture_deref = sd;
   tb.sampler_deref = sd;
   tb.dim = GLSL_SAMPLER_DIM_2D;
   tb.dest_type = nir_type_float32;
   nir_def *t = nir_build_tex_struct(&b, nir_texop_tex, tb);
   nir_def *keep =
      nir_fmul(&b, nir_sne(&b, nir_load_var(&b, on), nir_imm_float(&b, 0.0)),
               nir_slt(&b, nir_channel(&b, t, 3), nir_imm_float(&b, 0.666)));
   nir_discard_if(&b, nir_fneu_imm(&b, keep, 0.0));
   nir_def *v = nir_fmul(&b, t, nir_load_var(&b, c4));
   nir_store_var(&b, col, nir_fsat(&b, nir_fmul_imm(&b, v, 2.0)), 0xf);

   for (int split = 0; split < 2; split++) {
      split_phases = split;
      ASSERT_TRUE(compile()) << out.log;
      EXPECT_TRUE(out.discards);
      ASSERT_GT(out.n_code, 0u);
      EXPECT_EQ(out.code[out.n_code - 1], (uint64_t)0xf8000140u << 32)
         << disasm();
   }
}

/* a discard on a condition that folds to false (an RGB texture's alpha, 1,
 * tested < 0.666): no discard left, no feedback point, drawn as opaque */
TEST_F(sgx_compile_test, fragment_folded_discard_has_no_feedback)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *in =
      var(nir_var_shader_in, glsl_vec4_type(), "v", VARYING_SLOT_VAR0);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_def *v = nir_load_var(&b, in);
   nir_discard_if(&b, nir_flt_imm(&b, nir_imm_float(&b, 1.0), 0.666));
   nir_store_var(&b, col, v, 0xf);

   split_phases = true;
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_FALSE(out.discards);
   EXPECT_EQ(out.n_code1, 0u);
   for (unsigned i = 0; i < out.n_blocks; i++)
      EXPECT_NE(out.blocks[i].kind, SGX_BLOCK_FEEDBACK);
}

/* more constants than SA holds: the rest are loaded from memory (ld.a.d) */
TEST_F(sgx_compile_test, vertex_constants_in_memory)
{
   start(MESA_SHADER_VERTEX);
   nir_variable *arr =
      var(nir_var_uniform, glsl_array_type(glsl_vec4_type(), 48, 0), "u", -1);
   nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(), "gl_Position",
                           VARYING_SLOT_POS);
   nir_deref_instr *ad = nir_build_deref_var(&b, arr);
   nir_def *r = NULL;
   for (unsigned i = 0; i < 48; i++) {
      nir_def *e = nir_load_deref(&b, nir_build_deref_array_imm(&b, ad, i));
      r = r ? nir_fmul(&b, r, e) : e;
   }
   nir_store_var(&b, pos, r, 0xf);

   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_NE(disasm().find("ld.a.d"), std::string::npos) << disasm();
}

/* an array too large for SA indexed by an attribute straight into a
 * varying (D3D9-style vc[256]): fold_movs puts the output register in the
 * indexed mov, which a load can't write, so it loads into a temporary and
 * moves it after the wdf */
TEST_F(sgx_compile_test, vertex_indexed_memory_constants_to_varying)
{
   start(MESA_SHADER_VERTEX);
   nir_variable *arr =
      var(nir_var_uniform, glsl_array_type(glsl_vec4_type(), 200, 0), "vc", -1);
   nir_variable *in =
      var(nir_var_shader_in, glsl_float_type(), "i", VERT_ATTRIB_GENERIC0);
   nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(), "gl_Position",
                           VARYING_SLOT_POS);
   nir_variable *col =
      var(nir_var_shader_out, glsl_vec4_type(), "col", VARYING_SLOT_VAR0);
   nir_store_var(&b, pos, nir_imm_vec4(&b, 0, 0, 0, 1), 0xf);
   nir_def *ix = nir_f2i32(&b, nir_load_var(&b, in));
   nir_store_var(
      &b, col,
      nir_load_deref(&b, nir_build_deref_array(&b, nir_build_deref_var(&b, arr),
                                               ix)),
      0xf);

   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   std::string s = disasm();
   EXPECT_NE(s.find("ld.a.d"), std::string::npos) << s;
   size_t w = s.rfind("wdf");
   ASSERT_NE(w, std::string::npos) << s;
   /* the varying is written after the wait (a mov, repeated or not) */
   bool moved = false;
   for (size_t at = s.find('\n', w); at != std::string::npos && !moved;
        at = s.find('\n', at + 1)) {
      std::string line = s.substr(at + 1, s.find('\n', at + 1) - at - 1);
      moved = line.find("mov") != std::string::npos &&
              line.find(" o") != std::string::npos;
   }
   EXPECT_TRUE(moved) << s;
}

/* a vertex array as large as the driver's limit (384 + 9 vec4, 1572 dwords)
 * indexed by an attribute: past the 12 memory windows the compiler had, so
 * it needs 13 (librw's skinning is about 304 vec4) */
TEST_F(sgx_compile_test, vertex_indexed_array_past_twelve_windows)
{
   start(MESA_SHADER_VERTEX);
   nir_variable *arr =
      var(nir_var_uniform, glsl_array_type(glsl_vec4_type(), 393, 0), "vc", -1);
   nir_variable *in =
      var(nir_var_shader_in, glsl_float_type(), "i", VERT_ATTRIB_GENERIC0);
   nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(), "gl_Position",
                           VARYING_SLOT_POS);
   nir_def *ix = nir_f2i32(&b, nir_load_var(&b, in));
   nir_store_var(
      &b, pos,
      nir_load_deref(&b, nir_build_deref_array(&b, nir_build_deref_var(&b, arr),
                                               ix)),
      0xf);

   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_NE(disasm().find("ld.a.d"), std::string::npos) << disasm();
   EXPECT_GE(out.n_mem_bases, 13u);
   EXPECT_GE(out.mem_dwords, 393u * 4);
}

/* what feeds a derivative runs on helper instances too: skipinv clear */
TEST_F(sgx_compile_test, fragment_derivative_source_no_skipinv)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *in =
      var(nir_var_shader_in, glsl_vec4_type(), "v", VARYING_SLOT_VAR0);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_def *v = nir_load_var(&b, in);
   nir_store_var(&b, col, nir_ddx(&b, nir_fmul(&b, v, v)), 0xf);

   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   std::string s = disasm();
   size_t d = s.find("fdsx");
   ASSERT_NE(d, std::string::npos) << s;
   /* the multiply before it */
   size_t m = s.rfind("fmad", d);
   ASSERT_NE(m, std::string::npos) << s;
   std::string line = s.substr(m, s.find('\n', m) - m);
   EXPECT_EQ(line.find("skipinv"), std::string::npos) << s;
}

/* the texel of a sample that feeds a derivative must exist in the quad's
 * helper instances: the sample is dependent and its smp has skipinv clear
 * (a plain PDS sample leaves no instruction to mark) */
TEST_F(sgx_compile_test, fragment_derivative_of_texture_no_skipinv)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *uv =
      var(nir_var_shader_in, glsl_vec_type(2), "uv", VARYING_SLOT_VAR0);
   nir_variable *smp =
      var(nir_var_uniform,
          glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT),
          "t", -1);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_deref_instr *sd = nir_build_deref_var(&b, smp);
   struct nir_tex_builder tb = {};
   tb.coord = nir_load_var(&b, uv);
   tb.texture_deref = sd;
   tb.sampler_deref = sd;
   tb.dim = GLSL_SAMPLER_DIM_2D;
   tb.dest_type = nir_type_float32;
   nir_def *t = nir_build_tex_struct(&b, nir_texop_tex, tb);
   nir_store_var(&b, col, nir_ddx(&b, t), 0xf);

   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   ASSERT_EQ(out.n_samples, 1u) << out.log;
   EXPECT_TRUE(out.samples[0].dependent) << out.log;
   char text[256];
   ASSERT_TRUE(sgx_disasm_one(out.samples[0].smp, NULL, text, sizeof(text)));
   EXPECT_EQ(std::string(text).find("smp"), 0u) << text;
   /* the template is the only source of the smp's skipinv bit */
   EXPECT_EQ(std::string(text).find("skipinv"), std::string::npos) << text;
}

/* the walk from a derivative back to its texels visits a shared
 * subexpression once per depth, not once per path: 48 squarings of a texel
 * are 2^48 paths, which hung the compile before */
TEST_F(sgx_compile_test, fragment_derivative_walk_is_not_exponential)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *uv =
      var(nir_var_shader_in, glsl_vec_type(2), "uv", VARYING_SLOT_VAR0);
   nir_variable *smp =
      var(nir_var_uniform,
          glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT),
          "t", -1);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_deref_instr *sd = nir_build_deref_var(&b, smp);
   struct nir_tex_builder tb = {};
   tb.coord = nir_load_var(&b, uv);
   tb.texture_deref = sd;
   tb.sampler_deref = sd;
   tb.dim = GLSL_SAMPLER_DIM_2D;
   tb.dest_type = nir_type_float32;
   nir_def *v = nir_build_tex_struct(&b, nir_texop_tex, tb);
   for (unsigned k = 0; k < 48; k++)
      v = nir_fmul(&b, v, v);
   nir_store_var(&b, col, nir_ddx(&b, v), 0xf);

   ASSERT_TRUE(compile()) << out.log;
   ASSERT_EQ(out.n_samples, 1u) << out.log;
   EXPECT_TRUE(out.samples[0].dependent) << out.log;
}

/* the SGX530 keeps a derivative's texel on the PDS: helper instances there
 * are unmeasured */
TEST_F(sgx_compile_test, sgx530_derivative_of_texture_stays_pds)
{
   sgx530 = true;
   start(MESA_SHADER_FRAGMENT);
   nir_variable *uv =
      var(nir_var_shader_in, glsl_vec_type(2), "uv", VARYING_SLOT_VAR0);
   nir_variable *smp =
      var(nir_var_uniform,
          glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT),
          "t", -1);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_deref_instr *sd = nir_build_deref_var(&b, smp);
   struct nir_tex_builder tb = {};
   tb.coord = nir_load_var(&b, uv);
   tb.texture_deref = sd;
   tb.sampler_deref = sd;
   tb.dim = GLSL_SAMPLER_DIM_2D;
   tb.dest_type = nir_type_float32;
   nir_def *t = nir_build_tex_struct(&b, nir_texop_tex, tb);
   nir_store_var(&b, col, nir_ddx(&b, t), 0xf);

   ASSERT_TRUE(compile()) << out.log;
   ASSERT_EQ(out.n_samples, 1u) << out.log;
   EXPECT_FALSE(out.samples[0].dependent) << out.log;
}

/* without a derivative the fast PDS path stays: no smp at all */
TEST_F(sgx_compile_test, fragment_texture_without_derivative_stays_pds)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *uv =
      var(nir_var_shader_in, glsl_vec_type(2), "uv", VARYING_SLOT_VAR0);
   nir_variable *smp =
      var(nir_var_uniform,
          glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT),
          "t", -1);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_deref_instr *sd = nir_build_deref_var(&b, smp);
   struct nir_tex_builder tb = {};
   tb.coord = nir_load_var(&b, uv);
   tb.texture_deref = sd;
   tb.sampler_deref = sd;
   tb.dim = GLSL_SAMPLER_DIM_2D;
   tb.dest_type = nir_type_float32;
   nir_store_var(&b, col, nir_build_tex_struct(&b, nir_texop_tex, tb), 0xf);

   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   ASSERT_EQ(out.n_samples, 1u) << out.log;
   EXPECT_FALSE(out.samples[0].dependent) << out.log;
   EXPECT_EQ(disasm().find("smp"), std::string::npos) << disasm();
}

/* a derivative of a vector with a constant component: that component's is
 * 0, not an fdsx of the constant (an F16 one had no format select in fdsx:
 * "16-bit constant in a 32-bit instruction"; the cube LOD lowering builds
 * such a vector, a face's direction, in the fragment program) */
TEST_F(sgx_compile_test, fragment_derivative_of_a_constant_component)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *in =
      var(nir_var_shader_in, glsl_vec_type(2), "v", VARYING_SLOT_VAR0);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   in->data.precision = col->data.precision = GLSL_PRECISION_MEDIUM;
   nir_def *v = nir_f2f16(&b, nir_load_var(&b, in));
   nir_def *d = nir_vec3(&b, nir_imm_float16(&b, -1.0), nir_channel(&b, v, 0),
                         nir_channel(&b, v, 1));
   nir_def *dx = nir_ddx_coarse(&b, nir_f2f32(&b, d));
   nir_store_var(&b, col,
                 nir_vec4(&b, nir_channel(&b, dx, 0), nir_channel(&b, dx, 1),
                          nir_channel(&b, dx, 2), nir_imm_float(&b, 1.0)),
                 0xf);

   ASSERT_TRUE(compile(true)) << out.log;
   expect_decodes();
   std::string s = disasm();
   size_t n = 0;
   for (size_t at = s.find("fdsx"); at != std::string::npos;
        at = s.find("fdsx", at + 1))
      n++;
   EXPECT_EQ(n, 2u) << s;
}

/* gl_FragDepth: the instruction that writes pa<depth_pa> (the clamp) */
static std::string
depth_write(const std::string &s, unsigned pa)
{
   std::string want = "pa" + std::to_string(pa) + ",";
   size_t at = 0;
   while ((at = s.find(want, at)) != std::string::npos) {
      size_t b = s.rfind('\n', at);
      b = b == std::string::npos ? 0 : b + 1;
      std::string line = s.substr(b, s.find('\n', at) - b);
      if (line.find("fminmax") != std::string::npos)
         return line;
      at++;
   }
   return "";
}

class sgx_depth_test : public sgx_compile_test {
 protected:
   /* gl_FragColor = v; gl_FragDepth = the constant k, or v[ch] when k < 0 */
   void build(float k = -1.0f, bool discard = false, unsigned ch = 2)
   {
      start(MESA_SHADER_FRAGMENT);
      nir_variable *in =
         var(nir_var_shader_in, glsl_vec4_type(), "v", VARYING_SLOT_VAR0);
      nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(),
                              "gl_FragColor", FRAG_RESULT_COLOR);
      nir_variable *z = var(nir_var_shader_out, glsl_float_type(),
                            "gl_FragDepth", FRAG_RESULT_DEPTH);
      nir_def *v = nir_load_var(&b, in);
      if (discard)
         nir_discard_if(&b, nir_flt_imm(&b, nir_channel(&b, v, 0), 0.5));
      nir_store_var(&b, col, v, 0xf);
      nir_store_var(
         &b, z, k >= 0.0f ? nir_imm_float(&b, k) : nir_channel(&b, v, ch), 0x1);
   }

   /* the depth is clamped into its own PA register, after the inputs and
    * the color, and the program has a feedback point for the depthf */
   void expect_depth()
   {
      expect_decodes();
      EXPECT_TRUE(out.writes_depth);
      EXPECT_NE(out.depth_pa, out.color_pa);
      EXPECT_LT(out.depth_pa, out.n_pa);
      std::string s = disasm();
      std::string w = depth_write(s, out.depth_pa);
      ASSERT_NE(w, "") << s;
      /* clamped to [0, 1]: fminmax d, x, 0, 1 */
      EXPECT_NE(w.find("c48"), std::string::npos) << w;
      EXPECT_NE(w.find("c52"), std::string::npos) << w;
      bool feedback = false;
      for (unsigned i = 0; i < out.n_blocks; i++)
         feedback |= out.blocks[i].kind == SGX_BLOCK_FEEDBACK;
      EXPECT_TRUE(feedback);
      for (unsigned i = 0; i < out.n_iters; i++)
         EXPECT_LT(out.iters[i].pa, out.depth_pa);
   }
};

TEST_F(sgx_depth_test, fragment_depth_written)
{
   build();
   ASSERT_TRUE(compile()) << out.log;
   expect_depth();
   EXPECT_FALSE(out.discards);
}

TEST_F(sgx_depth_test, fragment_depth_and_discard)
{
   build(-1.0f, true);
   ASSERT_TRUE(compile()) << out.log;
   expect_depth();
   EXPECT_TRUE(out.discards);
}

/* gl_FragDepth = v.x: the color is packed over pa0, where v.x is, so the
 * depth is clamped out of it first */
TEST_F(sgx_depth_test, fragment_depth_read_before_color)
{
   build(-1.0f, false, 0);
   ASSERT_TRUE(compile()) << out.log;
   expect_depth();
   int clamp = -1, color = -1;
   std::string want = "pa" + std::to_string(out.color_pa) + ",";
   for (unsigned i = 0; i < out.n_code; i++) {
      char text[256];
      sgx_disasm_one(out.code[i], NULL, text, sizeof(text));
      std::string t(text);
      if (t.find("fminmax pa" + std::to_string(out.depth_pa) + ",") !=
          std::string::npos)
         clamp = (int)i;
      else if (color < 0 && t.find("pck.u8") != std::string::npos &&
               t.find(want) != std::string::npos)
         color = (int)i;
   }
   ASSERT_GE(clamp, 0) << disasm();
   ASSERT_GE(color, 0) << disasm();
   EXPECT_LT(clamp, color) << disasm();
}

/* a constant depth is a register write too (the clamp folds or reads a
 * constant), not dropped */
TEST_F(sgx_depth_test, fragment_depth_constant)
{
   build(0.25f);
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_TRUE(out.writes_depth);
   EXPECT_LT(out.depth_pa, out.n_pa);
}

/* PR200 Q1: the vertex path adds the draw's units constant to clip z as
 * u * w (z' = z + u*w), so window depth gets u/2; the fragment path adds u
 * straight to window depth.  Both are visible in the lowered NIR. */
TEST_F(sgx_compile_test, vertex_poly_offset_adds_units_times_w)
{
   start(MESA_SHADER_VERTEX);
   nir_variable *v = var(nir_var_shader_in, glsl_vec4_type(), "v",
                         VERT_ATTRIB_GENERIC0);
   nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(),
                           "gl_Position", VARYING_SLOT_POS);
   nir_store_var(&b, pos, nir_load_var(&b, v), 0xf);
   poly_offset = 2041 /* SGX_K_POLYOFF from sgx_context.h */;
   bool ok = false;
   std::string s = nir_dump(&ok);
   ASSERT_TRUE(ok) << out.log;
   size_t fmad = s.find("fmad");

   ASSERT_NE(fmad, std::string::npos) << s;
   std::string line = s.substr(fmad, s.find('\n', fmad) - fmad);
   /* fmad %unit, %2.w, %2.z = z + units * r * w */
   EXPECT_NE(line.find(".w"), std::string::npos) << line;
   EXPECT_NE(line.find(".z"), std::string::npos) << line;
   expect_decodes();
}

/* A line draw's window clamp (lower_line_clamp): the program reads the
 * four NDC bounds from k on, and the clamp (two strips, and the corner where
 * a vertex stays) costs it a few instructions over the same program without */
TEST_F(sgx_compile_test, vertex_line_clamp_reads_its_bounds)
{
   unsigned n[2];

   for (unsigned with = 0; with < 2; with++) {
      start(MESA_SHADER_VERTEX);
      nir_variable *v = var(nir_var_shader_in, glsl_vec4_type(), "v",
                            VERT_ATTRIB_GENERIC0);
      nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(),
                              "gl_Position", VARYING_SLOT_POS);
      nir_store_var(&b, pos, nir_load_var(&b, v), 0xf);
      line_clamp = with ? 2768 /* SGX_K_LINE from sgx_context.h */ : 0;
      ASSERT_TRUE(compile()) << out.log;
      expect_decodes();
      n[with] = out.n_code;
      unsigned seen = 0;
      for (unsigned i = 0; i < out.n_consts; i++)
         if (out.consts[i].k >= 2768 && out.consts[i].k < 2772)
            seen |= 1u << (out.consts[i].k - 2768);
      EXPECT_EQ(seen, with ? 0xfu : 0u);
   }
   EXPECT_GT(n[1], n[0]) << n[0] << " -> " << n[1];
   EXPECT_LE(n[1], n[0] + 24) << n[0] << " -> " << n[1];
}

/* split_phases: a program that writes depth stays one phase (the depth is
 * read at the feedback point, where phase 0 would end), with the depth
 * written before the feedback nop */
TEST_F(sgx_depth_test, fragment_depth_not_split)
{
   build(-1.0f, true);
   split_phases = true;
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(out.n_code1, 0u);
   EXPECT_TRUE(out.writes_depth);
   int fb = -1;
   for (unsigned i = 0; i < out.n_blocks; i++)
      if (out.blocks[i].kind == SGX_BLOCK_FEEDBACK)
         fb = (int)out.blocks[i].at;
   ASSERT_GE(fb, 0);
   EXPECT_EQ(out.code[fb], (uint64_t)0xf8000140u << 32);
   int wrote = -1;
   for (int i = 0; i < fb; i++) {
      char text[256];
      sgx_disasm_one(out.code[i], NULL, text, sizeof(text));
      std::string t(text);
      if (t.find("fminmax pa" + std::to_string(out.depth_pa) + ",") !=
          std::string::npos)
         wrote = i;
   }
   EXPECT_GE(wrote, 0) << disasm();
}

/* the derivative flag must not eat the r32 plane index: a float texture is
 * read as four F32 planes, and shifting their index makes every component
 * sample the next channel (dEQP's highp dFdx of texture sampled plane 1) */
TEST_F(sgx_compile_test, derivative_of_r32_plane_keeps_plane_index)
{
   native = true;
   tex_r32x4 = 1;
   start(MESA_SHADER_FRAGMENT);
   nir_variable *uv =
      var(nir_var_shader_in, glsl_vec_type(2), "uv", VARYING_SLOT_VAR0);
   nir_variable *smp =
      var(nir_var_uniform,
          glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT),
          "t", -1);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_deref_instr *sd = nir_build_deref_var(&b, smp);
   struct nir_tex_builder tb = {};
   tb.coord = nir_load_var(&b, uv);
   tb.texture_deref = sd;
   tb.sampler_deref = sd;
   tb.dim = GLSL_SAMPLER_DIM_2D;
   tb.dest_type = nir_type_float32;
   nir_def *t = nir_build_tex_struct(&b, nir_texop_tex, tb);
   nir_store_var(&b, col, nir_replicate(&b, nir_ddx(&b, nir_channel(&b, t, 0)), 4),
                 0xf);
   struct sgx_compile_options o = {};
   o.tex_r32x4 = tex_r32x4;
   ASSERT_TRUE(sgx_lower_tex(b.shader, &o));
   ASSERT_TRUE(compile()) << out.log;
   ASSERT_EQ(out.n_samples, 1u) << out.log;
   EXPECT_EQ(out.samples[0].plane, 0u) << out.log;
}

/* a derivative never writes a register it reads: the neighbors of a quad
 * don't all read before any writes */
TEST_F(sgx_compile_test, fragment_derivative_dest_not_source)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *in =
      var(nir_var_shader_in, glsl_vec4_type(), "v", VARYING_SLOT_VAR0);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_def *v = nir_load_var(&b, in);
   nir_def *a = nir_fabs(&b, nir_fmul(&b, v, v));
   nir_def *d = nir_fadd(&b, nir_ddy(&b, a), nir_ddx(&b, a));
   nir_def *fw =
      nir_fadd(&b, nir_fabs(&b, nir_ddx(&b, v)), nir_fabs(&b, nir_ddy(&b, v)));
   nir_store_var(&b, col, nir_fmul(&b, d, fw), 0xf);

   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   std::string s = disasm();
   unsigned n = 0;
   for (size_t at = 0; (at = s.find("fds", at)) != std::string::npos; at++) {
      std::string line = s.substr(at, s.find('\n', at) - at);
      /* fdsx d, x, x */
      char op[8], dst[16], src[16];
      ASSERT_EQ(sscanf(line.c_str(), "%7s %15[^,], %15[^,],", op, dst, src), 3)
         << line;
      EXPECT_STRNE(dst, src) << line;
      n++;
   }
   EXPECT_GE(n, 8u) << s;
}

/* derivatives of what isn't a varying: a uniform, a constant (both 0),
 * gl_FragCoord (1 a pixel), and the fine and coarse forms */
class sgx_deriv_test : public sgx_compile_test {
 protected:
   nir_variable *col = NULL;

   void begin()
   {
      start(MESA_SHADER_FRAGMENT);
      col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                FRAG_RESULT_COLOR);
   }

   /* compiles, decodes, and a constant source never reaches an fds */
   void check()
   {
      ASSERT_TRUE(compile(f16)) << out.log;
      expect_decodes();
      std::string s = disasm();
      for (size_t at = 0; (at = s.find("fds", at)) != std::string::npos; at++) {
         std::string line = s.substr(at, s.find('\n', at) - at);
         EXPECT_EQ(line.find(", c"), std::string::npos) << line;
         EXPECT_EQ(line.find("#"), std::string::npos) << line;
      }
   }

   bool f16 = false;
};

TEST_F(sgx_deriv_test, fragment_derivative_of_uniform)
{
   begin();
   nir_variable *u = var(nir_var_uniform, glsl_vec4_type(), "u", -1);
   nir_def *v = nir_load_var(&b, u);
   nir_store_var(&b, col, nir_fadd(&b, nir_ddx(&b, v), nir_ddy(&b, v)), 0xf);
   check();
   EXPECT_EQ(disasm().find("fds"), std::string::npos) << disasm();
}

TEST_F(sgx_deriv_test, fragment_derivative_of_constant)
{
   begin();
   nir_variable *in =
      var(nir_var_shader_in, glsl_vec4_type(), "v", VARYING_SLOT_VAR0);
   nir_def *k = nir_imm_vec4(&b, 0.25f, 0.5f, 0.75f, 1.0f);
   nir_store_var(&b, col, nir_fadd(&b, nir_load_var(&b, in), nir_ddy(&b, k)),
                 0xf);
   check();
}

TEST_F(sgx_deriv_test, fragment_derivative_of_fragcoord)
{
   begin();
   nir_variable *fc = var(nir_var_shader_in, glsl_vec4_type(), "gl_FragCoord",
                          VARYING_SLOT_POS);
   nir_def *p = nir_load_var(&b, fc);
   nir_def *d = nir_vec4(&b, nir_ddx(&b, nir_channel(&b, p, 0)),
                         nir_ddy(&b, nir_channel(&b, p, 1)),
                         nir_imm_float(&b, 0.0f), nir_imm_float(&b, 1.0f));
   nir_store_var(&b, col, d, 0xf);
   check();
   EXPECT_NE(disasm().find("fdsx"), std::string::npos) << disasm();
   EXPECT_NE(disasm().find("fdsy"), std::string::npos) << disasm();
}

TEST_F(sgx_deriv_test, fragment_derivative_fine_and_coarse)
{
   begin();
   nir_variable *in =
      var(nir_var_shader_in, glsl_vec4_type(), "v", VARYING_SLOT_VAR0);
   nir_def *v = nir_fmul(&b, nir_load_var(&b, in), nir_load_var(&b, in));
   nir_def *d =
      nir_fadd(&b, nir_fadd(&b, nir_ddx_fine(&b, v), nir_ddy_fine(&b, v)),
               nir_fadd(&b, nir_ddx_coarse(&b, v), nir_ddy_coarse(&b, v)));
   nir_store_var(&b, col, d, 0xf);
   check();
}

/* mediump in F16 mode: the source is format-selected, the result F16 */
TEST_F(sgx_deriv_test, fragment_derivative_mediump)
{
   begin();
   nir_variable *in =
      var(nir_var_shader_in, glsl_vec4_type(), "v", VARYING_SLOT_VAR0);
   in->data.precision = GLSL_PRECISION_MEDIUM;
   col->data.precision = GLSL_PRECISION_MEDIUM;
   nir_def *v = nir_f2f16(&b, nir_load_var(&b, in));
   nir_def *d = nir_fadd(&b, nir_ddx(&b, v), nir_ddy(&b, v));
   nir_store_var(&b, col, nir_f2f32(&b, d), 0xf);
   f16 = true;
   check();
}

/* user clip planes per pixel: the clip distances as varyings, one
 * discard on any negative enabled one. The driver moves the CLIP_DIST
 * slots to VAR slots as it does other built-ins; here they are moved by
 * hand */
static void
move_clipdist(nir_shader *s, nir_variable_mode mode)
{
   nir_foreach_variable_with_modes (v, s, mode)
      if (v->data.location == VARYING_SLOT_CLIP_DIST0 ||
          v->data.location == VARYING_SLOT_CLIP_DIST1)
         v->data.location = VARYING_SLOT_VAR0 + 8 +
                            (v->data.location - VARYING_SLOT_CLIP_DIST0);
}

TEST_F(sgx_compile_test, fragment_clip_planes_discard)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *in =
      var(nir_var_shader_in, glsl_vec4_type(), "v", VARYING_SLOT_VAR0);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_store_var(&b, col, nir_load_var(&b, in), 0xf);
   ASSERT_TRUE(sgx_lower_clip_fs(b.shader, 0x3));
   move_clipdist(b.shader, nir_var_shader_in);

   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_TRUE(out.discards);
   EXPECT_EQ(out.n_iters, 2u); /* v and clipdist_0 */
}

/* planes 0 and 5: both clip-distance vec4s */
TEST_F(sgx_compile_test, fragment_clip_planes_two_sets)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *in =
      var(nir_var_shader_in, glsl_vec4_type(), "v", VARYING_SLOT_VAR0);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_store_var(&b, col, nir_load_var(&b, in), 0xf);
   ASSERT_TRUE(sgx_lower_clip_fs(b.shader, 0x21));
   move_clipdist(b.shader, nir_var_shader_in);

   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_TRUE(out.discards);
   EXPECT_EQ(out.n_iters, 3u);
}

/* no planes: nothing changes */
TEST_F(sgx_compile_test, fragment_clip_planes_none)
{
   start(MESA_SHADER_FRAGMENT);
   EXPECT_FALSE(sgx_lower_clip_fs(b.shader, 0));
}

/* gl_ClipVertex through st's lowering (nir_lower_clip_vs): the vertex
 * shader writes the clip distances as an output set; the clip vertex
 * itself isn't an output */
TEST_F(sgx_compile_test, vertex_clip_vertex_to_clip_distances)
{
   start(MESA_SHADER_VERTEX);
   nir_variable *a =
      var(nir_var_shader_in, glsl_vec4_type(), "a", VERT_ATTRIB_GENERIC0);
   nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(), "gl_Position",
                           VARYING_SLOT_POS);
   nir_variable *cv = var(nir_var_shader_out, glsl_vec4_type(), "gl_ClipVertex",
                          VARYING_SLOT_CLIP_VERTEX);
   nir_def *p = nir_load_var(&b, a);
   nir_store_var(&b, pos, p, 0xf);
   nir_store_var(&b, cv, nir_fmul_imm(&b, p, 2.0), 0xf);
   b.shader->info.outputs_written =
      VARYING_BIT_POS | BITFIELD64_BIT(VARYING_SLOT_CLIP_VERTEX);

   /* (st's STATE_CLIPPLANE; only the uniforms' names matter here) */
   gl_state_index16 state[8][STATE_LENGTH] = {};
   for (unsigned i = 0; i < 8; i++) {
      state[i][0] = 1;
      state[i][1] = i;
   }
   ASSERT_TRUE(nir_lower_clip_vs(b.shader, 0x3, true, false, state));
   move_clipdist(b.shader, nir_var_shader_out);

   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   unsigned sets = 0;
   for (unsigned i = 0; i < SGX_MAX_SETS; i++)
      sets += out.set_comps[i] != 0;
   EXPECT_EQ(sets, 1u) << disasm(); /* clipdist_0 */
}

/* polygon stipple as nir_lower_pstipple_fs builds it (bool1): a sample of
 * the 32x32 stipple texture at gl_FragCoord / 32, by texture index with no
 * deref, and a discard on its alpha */
TEST_F(sgx_compile_test, fragment_polygon_stipple)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *in =
      var(nir_var_shader_in, glsl_vec4_type(), "v", VARYING_SLOT_VAR0);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_variable *fc = var(nir_var_shader_in, glsl_vec4_type(), "gl_FragCoord",
                          VARYING_SLOT_POS);
   nir_variable *st =
      var(nir_var_uniform,
          glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT),
          "stipple_tex", -1);
   st->data.binding = 1;
   st->data.explicit_binding = true;
   BITSET_SET(b.shader->info.textures_used, 1);
   BITSET_SET(b.shader->info.samplers_used, 1);

   nir_def *tc = nir_fmul(&b, nir_trim_vector(&b, nir_load_var(&b, fc), 2),
                          nir_imm_vec2(&b, 1.0 / 32.0, 1.0 / 32.0));
   nir_tex_instr *tex = nir_tex_instr_create(b.shader, 1);
   tex->op = nir_texop_tex;
   tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
   tex->coord_components = 2;
   tex->dest_type = nir_type_float32;
   tex->texture_index = 1;
   tex->sampler_index = 1;
   tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, tc);
   nir_def_init(&tex->instr, &tex->def, 4, 32);
   nir_builder_instr_insert(&b, &tex->instr);
   nir_discard_if(&b, nir_fneu_imm(&b, nir_channel(&b, &tex->def, 3), 0.0));
   b.shader->info.fs.uses_discard = true;
   nir_store_var(&b, col, nir_load_var(&b, in), 0xf);

   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_TRUE(out.discards);
   ASSERT_EQ(out.n_samples, 1u);
   EXPECT_EQ(out.samples[0].sampler, 1u);
}

/* texture() of a sampler of this dimension at coordinate c */
static nir_def *
sample_dim(nir_builder *b, nir_variable *smp, nir_def *c, bool shadow = false)
{
   nir_deref_instr *sd = nir_build_deref_var(b, smp);
   struct nir_tex_builder tb = {};
   tb.coord = c;
   tb.texture_deref = sd;
   tb.sampler_deref = sd;
   tb.dim = glsl_get_sampler_dim(smp->type);
   tb.dest_type = nir_type_float32;
   if (shadow) {
      tb.comparator = nir_channel(b, c, 2);
      tb.coord = nir_trim_vector(b, c, 2);
   }
   return nir_build_tex_struct(b, nir_texop_tex, tb);
}

/* a compare sample the driver didn't mark (no SGX_TEX_PCF) is refused: the
 * driver's lower_shadow marks the ones the sampler compares */
TEST_F(sgx_compile_test, fragment_shadow_sampler_unmarked_refused)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *in =
      var(nir_var_shader_in, glsl_vec_type(3), "v", VARYING_SLOT_VAR0);
   nir_variable *smp =
      var(nir_var_uniform,
          glsl_sampler_type(GLSL_SAMPLER_DIM_2D, true, false, GLSL_TYPE_FLOAT),
          "t", -1);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_def *r = sample_dim(&b, smp, nir_load_var(&b, in), true);
   nir_store_var(&b, col, nir_vec4(&b, r, r, r, r), 0xf);
   EXPECT_FALSE(compile());
   EXPECT_NE(std::string(out.log ? out.log : "").find("shadow"),
             std::string::npos);
}

/* a compare sample marked SGX_TEX_PCF is smp.2d.pcf: the reference is the
 * coordinate's last value and the compare itself is the sampler's (TEX.md
 * section 15: T3 b29-31 the function, the result in r0), so the program keeps
 * one sample and a shader that only reads it */
TEST_F(sgx_compile_test, fragment_shadow_sample_is_pcf)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *in =
      var(nir_var_shader_in, glsl_vec_type(3), "v", VARYING_SLOT_VAR0);
   nir_variable *smp =
      var(nir_var_uniform,
          glsl_sampler_type(GLSL_SAMPLER_DIM_2D, true, false, GLSL_TYPE_FLOAT),
          "t", -1);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_def *r = sample_dim(&b, smp, nir_load_var(&b, in), true);
   nir_instr_as_tex(nir_def_instr(r))->backend_flags |= SGX_TEX_PCF;
   /* (the driver samples a shadow unit as one F32 word a texel) */
   tex_f32 = 1u << 0;
   /* as GLSL's builtin expands it: vec4(sample, 0, 0, 1) with the three
    * constants of one vec3, which the backend must still materialize */
   nir_def *k = nir_imm_vec3(&b, 0.0f, 0.0f, 1.0f);
   nir_store_var(&b, col,
                 nir_vec4(&b, r, nir_channel(&b, k, 0),
                          nir_channel(&b, k, 1), nir_channel(&b, k, 2)), 0xf);

   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   ASSERT_EQ(out.n_samples, 1u);
   EXPECT_TRUE(out.samples[0].dependent);
   EXPECT_EQ(out.samples[0].dim, 2u);
   char text[256];
   sgx_disasm_one(out.samples[0].smp, NULL, text, sizeof(text));
   EXPECT_NE(std::string(text).find("smp.2d.pcf"), std::string::npos) << text;
}

/* A shadow sample as the driver hands it over (sgx_program.c
 * lower_shadow_sample after lower_tex_array): marked SGX_TEX_PCF, its
 * coordinate a whole varying the PDS could sample from, and its reference a
 * uniform clamped as a fixed-point depth's is (dEQP's u_ref).  The PDS has
 * no .pcf, so the varying's plain iteration has to stay for the program's
 * smp to read: dropping it as a sample-only set (drop_sample_only_iters,
 * pds_samples_alone as the driver sets it) left the coordinate with no
 * register ("use of a value with no register").  array: the 2D array form,
 * (s, t) of a vec3 varying and the layer's state in a texture_handle.
 * split: an alpha test on the compare, so the program is cut in two phases
 * and both read the sample. */
class sgx_shadow_test : public sgx_compile_test {
 protected:
   void run(bool array, bool split)
   {
      native = true;
      pds_alone = true;
      split_phases = split;
      tex_f32 = 1u << 0;
      start(MESA_SHADER_FRAGMENT);
      nir_variable *uv = var(nir_var_shader_in, glsl_vec_type(array ? 3 : 2),
                             "uv", VARYING_SLOT_VAR0);
      nir_variable *ref = var(nir_var_uniform, glsl_float_type(), "u_ref", -1);
      nir_variable *smp =
         var(nir_var_uniform,
             glsl_sampler_type(GLSL_SAMPLER_DIM_2D, true, false, GLSL_TYPE_FLOAT),
             "t", -1);
      nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(),
                              "gl_FragColor", FRAG_RESULT_COLOR);
      nir_deref_instr *sd = nir_build_deref_var(&b, smp);
      nir_def *c = nir_load_var(&b, uv);
      nir_def *state = NULL;
      if (array) {
         /* (the unit's words, T2 moved on to the layer: array_state; built
          * before the sample, as lower_tex_array does) */
         nir_variable *st =
            var(nir_var_uniform, glsl_ivec4_type(), "u_state", -1);
         nir_def *w = nir_load_var(&b, st);
         state = nir_vec4(&b, nir_channel(&b, w, 0), nir_channel(&b, w, 1),
                          nir_iadd_imm(&b, nir_channel(&b, w, 2), 4096),
                          nir_channel(&b, w, 3));
      }
      struct nir_tex_builder tb = {};
      tb.coord = array ? nir_trim_vector(&b, c, 2) : c;
      tb.comparator = nir_fsat(&b, nir_load_var(&b, ref));
      tb.texture_deref = sd;
      tb.sampler_deref = sd;
      tb.dim = GLSL_SAMPLER_DIM_2D;
      tb.dest_type = nir_type_float32;
      nir_def *r = nir_build_tex_struct(&b, nir_texop_tex, tb);
      nir_tex_instr *tex = nir_instr_as_tex(nir_def_instr(r));
      tex->backend_flags |= SGX_TEX_PCF;
      if (array)
         nir_tex_instr_add_src(tex, nir_tex_src_texture_handle, state);
      nir_def *x = nir_channel(&b, r, 0);
      if (split)
         nir_discard_if(&b, nir_flt_imm(&b, x, 0.5));
      nir_def *k = nir_imm_vec3(&b, 0.0f, 0.0f, 1.0f);
      nir_store_var(&b, col,
                    nir_vec4(&b, x, nir_channel(&b, k, 0),
                             nir_channel(&b, k, 1), nir_channel(&b, k, 2)),
                    0xf);

      ASSERT_TRUE(compile()) << out.log;
      expect_decodes();
      /* one sample, or one a phase */
      ASSERT_EQ(out.n_samples, split ? 2u : 1u) << out.log;
      if (split) {
         EXPECT_GT(out.n_code1, 0u);
      }
      for (unsigned i = 0; i < out.n_samples; i++) {
         EXPECT_TRUE(out.samples[i].dependent);
         EXPECT_EQ(out.samples[i].state_in_r, array);
         char text[256];
         ASSERT_TRUE(
            sgx_disasm_one(out.samples[i].smp, NULL, text, sizeof(text)));
         EXPECT_NE(std::string(text).find("smp.2d.pcf"), std::string::npos)
            << text;
      }
   }
};

TEST_F(sgx_shadow_test, fragment_shadow_2d_clamped_is_pcf) { run(false, false); }
TEST_F(sgx_shadow_test, fragment_shadow_2d_split_is_pcf) { run(false, true); }
TEST_F(sgx_shadow_test, fragment_shadow_2d_array_clamped_is_pcf) { run(true, false); }
TEST_F(sgx_shadow_test, fragment_shadow_2d_array_split_is_pcf) { run(true, true); }

/* a projected shadow sample (shadow2DProj) of a vec4 varying: the compare
 * is the program's, so find_projected leaves its coordinate's swizzles in
 * the program for it to read */
TEST_F(sgx_compile_test, fragment_shadow_projected_is_pcf)
{
   pds_alone = true;
   tex_f32 = 1u << 0;
   start(MESA_SHADER_FRAGMENT);
   nir_variable *in =
      var(nir_var_shader_in, glsl_vec4_type(), "v", VARYING_SLOT_VAR0);
   nir_variable *smp =
      var(nir_var_uniform,
          glsl_sampler_type(GLSL_SAMPLER_DIM_2D, true, false, GLSL_TYPE_FLOAT),
          "t", -1);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_def *v = nir_load_var(&b, in);
   nir_def *q = nir_channel(&b, v, 3);
   nir_deref_instr *sd = nir_build_deref_var(&b, smp);
   struct nir_tex_builder tb = {};
   tb.coord = nir_trim_vector(&b, v, 2);
   tb.comparator = nir_channel(&b, v, 2);
   tb.texture_deref = sd;
   tb.sampler_deref = sd;
   tb.dim = GLSL_SAMPLER_DIM_2D;
   tb.dest_type = nir_type_float32;
   nir_def *r = nir_build_tex_struct(&b, nir_texop_tex, tb);
   nir_tex_instr *tex = nir_instr_as_tex(nir_def_instr(r));
   tex->backend_flags |= SGX_TEX_PCF;
   nir_tex_instr_add_src(tex, nir_tex_src_projector, q);
   nir_store_var(&b, col, nir_replicate(&b, r, 4), 0xf);

   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   ASSERT_EQ(out.n_samples, 1u);
   EXPECT_TRUE(out.samples[0].dependent);
   char text[256];
   sgx_disasm_one(out.samples[0].smp, NULL, text, sizeof(text));
   EXPECT_NE(std::string(text).find("smp.2d.pcf"), std::string::npos) << text;
}

/* a shadow sample of the first two components of a vec4 varying, its
 * reference a uniform: with the reference counted in, the coordinate is
 * three of an iteration's four, which the PDS could take, but the PDS has
 * no .pcf, so the sample is the program's */
TEST_F(sgx_compile_test, fragment_shadow_vec4_varying_is_pcf)
{
   tex_f32 = 1u << 0;
   start(MESA_SHADER_FRAGMENT);
   nir_variable *in =
      var(nir_var_shader_in, glsl_vec4_type(), "v", VARYING_SLOT_VAR0);
   nir_variable *ref = var(nir_var_uniform, glsl_float_type(), "u_ref", -1);
   nir_variable *smp =
      var(nir_var_uniform,
          glsl_sampler_type(GLSL_SAMPLER_DIM_2D, true, false, GLSL_TYPE_FLOAT),
          "t", -1);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_deref_instr *sd = nir_build_deref_var(&b, smp);
   struct nir_tex_builder tb = {};
   tb.coord = nir_trim_vector(&b, nir_load_var(&b, in), 2);
   tb.comparator = nir_load_var(&b, ref);
   tb.texture_deref = sd;
   tb.sampler_deref = sd;
   tb.dim = GLSL_SAMPLER_DIM_2D;
   tb.dest_type = nir_type_float32;
   nir_def *r = nir_build_tex_struct(&b, nir_texop_tex, tb);
   nir_instr_as_tex(nir_def_instr(r))->backend_flags |= SGX_TEX_PCF;
   nir_store_var(&b, col, nir_replicate(&b, r, 4), 0xf);

   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   ASSERT_EQ(out.n_samples, 1u);
   EXPECT_TRUE(out.samples[0].dependent);
   char text[256];
   sgx_disasm_one(out.samples[0].smp, NULL, text, sizeof(text));
   EXPECT_NE(std::string(text).find("smp.2d.pcf"), std::string::npos) << text;
}

/* a volume sample is smp's 3D dimension, as a cube map's is: from the PDS
 * (a whole vec3 varying) and dependent */
TEST_F(sgx_compile_test, fragment_volume_sample_is_3d)
{
   for (unsigned dep = 0; dep < 2; dep++) {
      start(MESA_SHADER_FRAGMENT);
      nir_variable *in =
         var(nir_var_shader_in, glsl_vec_type(3), "v", VARYING_SLOT_VAR0);
      nir_variable *smp = var(
         nir_var_uniform,
         glsl_sampler_type(GLSL_SAMPLER_DIM_3D, false, false, GLSL_TYPE_FLOAT),
         "t", -1);
      nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(),
                              "gl_FragColor", FRAG_RESULT_COLOR);
      nir_def *c = nir_load_var(&b, in);
      if (dep)
         c = nir_fmul(&b, c, c);
      nir_store_var(&b, col, sample_dim(&b, smp, c), 0xf);
      ASSERT_TRUE(compile()) << out.log;
      expect_decodes();
      ASSERT_EQ(out.n_samples, 1u);
      EXPECT_EQ(out.samples[0].dim, 3u);
      EXPECT_EQ(out.samples[0].dependent, (bool)dep);
      if (dep) {
         char text[256];
         sgx_disasm_one(out.samples[0].smp, NULL, text, sizeof(text));
         EXPECT_NE(std::string(text).find("smp.3d"), std::string::npos) << text;
      }
      sgx_shader_free(&out);
      compiled = false;
      ralloc_free(b.shader);
      b.shader = NULL;
   }
}

/* textureGrad in a vertex shader becomes lower_gradient's explicit LOD
 * (sgx_txd_lowered): emit_tex has no gradient sample there */
TEST_F(sgx_compile_test, vertex_gradient_sample_is_a_lod)
{
   native = true;
   start(MESA_SHADER_VERTEX);
   nir_variable *uv =
      var(nir_var_shader_in, glsl_vec_type(2), "uv", VERT_ATTRIB_GENERIC0);
   nir_variable *smp =
      var(nir_var_uniform,
          glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT),
          "t", -1);
   nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(), "gl_Position",
                           VARYING_SLOT_POS);
   nir_deref_instr *sd = nir_build_deref_var(&b, smp);
   nir_tex_instr *tx = nir_tex_instr_create(b.shader, 5);
   tx->op = nir_texop_txd;
   tx->sampler_dim = GLSL_SAMPLER_DIM_2D;
   tx->dest_type = nir_type_float32;
   tx->coord_components = 2;
   tx->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_load_var(&b, uv));
   tx->src[1] =
      nir_tex_src_for_ssa(nir_tex_src_ddx, nir_imm_vec2(&b, 0.01f, 0.0f));
   tx->src[2] =
      nir_tex_src_for_ssa(nir_tex_src_ddy, nir_imm_vec2(&b, 0.0f, 0.01f));
   tx->src[3] = nir_tex_src_for_ssa(nir_tex_src_texture_deref, &sd->def);
   tx->src[4] = nir_tex_src_for_ssa(nir_tex_src_sampler_deref, &sd->def);
   nir_def_init(&tx->instr, &tx->def, 4, 32);
   nir_builder_instr_insert(&b, &tx->instr);
   nir_store_var(&b, pos, &tx->def, 0xf);

   struct sgx_compile_options o = {};
   o.native_integers = true;
   EXPECT_TRUE(sgx_lower_tex(b.shader, &o));
   EXPECT_EQ(tx->op, nir_texop_txl);
   EXPECT_NE(nir_tex_instr_src_index(tx, nir_tex_src_lod), -1);
   EXPECT_EQ(nir_tex_instr_src_index(tx, nir_tex_src_ddx), -1);
   EXPECT_EQ(nir_tex_instr_src_index(tx, nir_tex_src_ddy), -1);
}

/* user clip planes in the TA: gl_ClipVertex through st's lowering
 * (nir_lower_clip_vs, planes 0..n-1), each distance an fdpc into cp<p> and
 * o<clip_o + p>, after the sets and before the point size */
static void
clip_vs(nir_builder *b, unsigned enables, bool psize)
{
   nir_variable *a =
      nir_variable_create(b->shader, nir_var_shader_in, glsl_vec4_type(), "a");
   a->data.location = VERT_ATTRIB_GENERIC0;
   nir_variable *pos = nir_variable_create(b->shader, nir_var_shader_out,
                                           glsl_vec4_type(), "gl_Position");
   pos->data.location = VARYING_SLOT_POS;
   nir_variable *cv = nir_variable_create(b->shader, nir_var_shader_out,
                                          glsl_vec4_type(), "gl_ClipVertex");
   cv->data.location = VARYING_SLOT_CLIP_VERTEX;
   nir_def *p = nir_load_var(b, a);
   nir_store_var(b, pos, p, 0xf);
   nir_store_var(b, cv, nir_fmul_imm(b, p, 2.0), 0xf);
   b->shader->info.outputs_written =
      VARYING_BIT_POS | BITFIELD64_BIT(VARYING_SLOT_CLIP_VERTEX);
   if (psize) {
      nir_variable *ps = nir_variable_create(
         b->shader, nir_var_shader_out, glsl_float_type(), "gl_PointSize");
      ps->data.location = VARYING_SLOT_PSIZ;
      nir_store_var(b, ps, nir_imm_float(b, 3.0), 0x1);
      b->shader->info.outputs_written |= VARYING_BIT_PSIZ;
   }
   /* (st's STATE_CLIPPLANE; only the uniforms' names matter here) */
   gl_state_index16 state[8][STATE_LENGTH] = {};
   for (unsigned i = 0; i < 8; i++) {
      state[i][0] = 1;
      state[i][1] = i;
   }
   nir_lower_clip_vs(b->shader, enables, true, false, state);
}

TEST_F(sgx_compile_test, vertex_clip_planes_fdpc)
{
   for (unsigned enables : {0x1u, 0x3u, 0x21u, 0x3fu, 0x40u, 0x80u, 0xffu})
   for (bool psize : {false, true}) {
      start(MESA_SHADER_VERTEX);
      clip_vs(&b, enables, psize);
      ASSERT_TRUE(compile()) << out.log;
      expect_decodes();
      unsigned n = util_last_bit(enables);
      EXPECT_EQ(out.n_clip, n) << enables;
      /* the TA takes the last output as the point size */
      EXPECT_EQ(out.point_size, psize);
      EXPECT_EQ(out.clip_o + n + psize, out.n_out_regs) << enables;
      EXPECT_GE(out.clip_o, 4u);
      std::string s = disasm();
      /* (none of planes 0-3 enabled: no CLIP_DIST0 store here, the driver's
       * fill_clip_dist0 adds one) */
      for (unsigned p = enables & 0xf ? 0 : 4; p < n; p++) {
         /* fdp's operand names the register below its result (rpt=2) */
         std::string want = "fdpc o" + std::to_string(out.clip_o + p - 1) +
                            ", cp" + std::to_string(p) + ",";
         EXPECT_NE(s.find(want), std::string::npos) << want << "\n" << s;
      }
      EXPECT_EQ(s.find("cp" + std::to_string(n) + ","), std::string::npos) << s;
      /* a plane's dot product (rpt=4, named 3 below its result) stays
       * within the outputs when it is placed in one */
      for (size_t at = 0; (at = s.find("fdp o", at)) != std::string::npos;
           at++)
         EXPECT_LT(std::stoul(s.substr(at + 5)) + 3, out.n_out_regs) << s;
      sgx_shader_free(&out);
      compiled = false;
      ralloc_free(b.shader);
      b.shader = NULL;
   }
}

/* the fixed programs: every line assembles, every word decodes, and each
 * program's last instruction ends it */
TEST(sgx_fixed, programs_assemble)
{
   struct sgx_fixed_progs p;
   char err[256] = "";
   ASSERT_TRUE(sgx_fixed_progs_build(&p, err, sizeof(err))) << err;
   const struct sgx_fixed_prog *all[] = {
      &p.empty,  &p.clear_vs,       &p.vpgen_vs,   &p.copy_fs,  &p.vs_xy,
      &p.vs_xyz, &p.fs_uniform_sec, &p.fs_uniform, &p.pe_ptoff, &p.pe_emit,
   };
   std::vector<const struct sgx_fixed_prog *> v(all, all + ARRAY_SIZE(all));
   for (unsigned n = 1; n <= 32; n++)
      v.push_back(&p.state_emit[n]);
   for (const struct sgx_fixed_prog *x : v) {
      ASSERT_GT(x->n, 0u) << x->name;
      for (unsigned i = 0; i < x->n; i++) {
         char text[256];
         uint64_t w = x->w[2 * i] | (uint64_t)x->w[2 * i + 1] << 32;
         EXPECT_TRUE(sgx_disasm_one(w, NULL, text, sizeof(text))) << x->name;
         if (i == x->n - 1) {
            EXPECT_NE(std::string(text).find("end"), std::string::npos)
               << x->name << ": " << text;
         }
      }
   }
   /* phas.i @label: the target is the label's instruction, to relocate */
   ASSERT_EQ(p.vs_xy.nreloc, 2u);
   EXPECT_EQ(p.vs_xy.reloc[0], 0u);
   EXPECT_EQ(p.vs_xy.reloc[1], 7u);
}

/* the text assembles to sgx_fixed_words.h's words, the ones a context loads
 * (and the winsys's own before the text) */
TEST(sgx_fixed, programs_match_words)
{
   struct sgx_fixed_progs p;
   char err[256] = "";
   ASSERT_TRUE(sgx_fixed_progs_build(&p, err, sizeof(err))) << err;
   const struct {
      const char *name;
      const struct sgx_fixed_prog *prog;
   } named[] = {
      {"empty", &p.empty},
      {"clear_vs", &p.clear_vs},
      {"vpgen_vs", &p.vpgen_vs},
      {"copy_fs", &p.copy_fs},
      {"vs_xy", &p.vs_xy},
      {"vs_xyz", &p.vs_xyz},
      {"fs_uniform_sec", &p.fs_uniform_sec},
      {"fs_uniform", &p.fs_uniform},
      {"pe_ptoff", &p.pe_ptoff},
      {"pe_emit", &p.pe_emit},
   };
   unsigned checked = 0;
   for (const struct sgx_fixed_words &g : sgx_fixed_words) {
      const struct sgx_fixed_prog *x = NULL;
      unsigned k;
      if (sscanf(g.name, "state_emit_%u", &k) == 1 && k >= 1 && k <= 32)
         x = &p.state_emit[k];
      for (const auto &e : named) {
         if (!strcmp(e.name, g.name))
            x = e.prog;
      }
      ASSERT_NE(x, nullptr) << g.name;
      ASSERT_EQ(x->n, g.n) << g.name;
      for (unsigned i = 0; i < 2 * g.n; i++)
         EXPECT_EQ(x->w[i], g.w[i]) << g.name << " word " << i;
      ASSERT_EQ(x->nreloc, g.nreloc) << g.name;
      for (unsigned i = 0; i < g.nreloc; i++)
         EXPECT_EQ(x->reloc[i], g.reloc[i]) << g.name;
      checked++;
   }
   EXPECT_EQ(checked, 42u);
}

/* sgx_fixed_progs_load gives what assembling gives, program by program */
TEST(sgx_fixed, load_matches_build)
{
   struct sgx_fixed_progs a, l;
   char err[256] = "";
   ASSERT_TRUE(sgx_fixed_progs_build(&a, err, sizeof(err))) << err;
   sgx_fixed_progs_load(&l);
   const struct sgx_fixed_prog *pa = &a.empty, *pl = &l.empty;
   const unsigned n = sizeof(a) / sizeof(a.empty);
   for (unsigned i = 0; i < n; i++) {
      const struct sgx_fixed_prog &x = pa[i], &y = pl[i];
      EXPECT_EQ(x.n, y.n) << i;
      for (unsigned k = 0; k < 2 * x.n; k++)
         EXPECT_EQ(x.w[k], y.w[k]) << i << " word " << k;
      EXPECT_EQ(x.nreloc, y.nreloc) << i;
      for (unsigned k = 0; k < x.nreloc; k++)
         EXPECT_EQ(x.reloc[k], y.reloc[k]) << i;
      EXPECT_STREQ(x.name ? x.name : "", y.name ? y.name : "") << i;
   }
}

/* native integers: 32-bit add, multiply, shift and or in the integer units */
TEST_F(sgx_compile_test, vertex_int_alu)
{
   native = true;
   int_vertex([](nir_builder *b, nir_def *x, nir_def *y) {
      nir_def *t = nir_ixor(b, nir_imul(b, x, y), nir_ishl(b, x, y));
      return nir_ior(b, nir_ushr(b, t, y), nir_iand_imm(b, x, 0x0ff00000));
   });
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_TRUE(has("ima32")) << disasm();
   EXPECT_TRUE(has("shl")) << disasm();
   /* a register shift count is masked to 0-31 first */
   EXPECT_TRUE(has(", #31 ")) << disasm();
   /* 0x0ff00000 as a rotated 16-bit immediate */
   EXPECT_TRUE(has("rot=")) << disasm();
   /* (no precision: a desktop integer, two exact rows) */
   EXPECT_FALSE(has("fmad")) << disasm();
}

/* bitfield_reverse (GLSL's bitfieldReverse, or nir_opt_algebraic's match of
 * an open-coded one) is shifts and masks: there is no reverse instruction */
TEST_F(sgx_compile_test, vertex_bitfield_reverse_lowered)
{
   native = true;
   int_vertex([](nir_builder *b, nir_def *x, nir_def *y) {
      return nir_iadd(b, nir_bitfield_reverse(b, x), y);
   });
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_TRUE(has("shr")) << disasm();
   EXPECT_TRUE(has("and")) << disasm();
}

/* ima32's src2 negate subtracts, so a constant found negated is the two's
 * complement: x + 0x7fffffff isn't x - c56 (0xffffffff, so x + 1) */
TEST_F(sgx_compile_test, vertex_int_add_negated_constant)
{
   native = true;
   int_vertex([](nir_builder *b, nir_def *x, nir_def *y) {
      return nir_iadd(b, nir_iadd_imm(b, x, 0x7fffffff), y);
   });
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_TRUE(has("ima32")) << disasm();
   EXPECT_FALSE(has("-c56")) << disasm();
}

/* the same shader without native integers computes in floats */
TEST_F(sgx_compile_test, vertex_int_alu_as_floats)
{
   int_vertex([](nir_builder *b, nir_def *x, nir_def *y) {
      return nir_iadd(b, nir_imul(b, x, y), x);
   });
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_FALSE(has("ima32")) << disasm();
}

/* isinf, abs(x) == inf: an integer compare of the bits (a float compare
 * tests a - b, and inf - inf is NaN) */
TEST_F(sgx_compile_test, vertex_isinf_compares_bits)
{
   native = true;
   int_vertex([](nir_builder *b, nir_def *x, nir_def *y) {
      nir_def *inf = nir_imm_float(b, INFINITY);
      nir_def *i = nir_feq(b, nir_fabs(b, x), nir_vec4(b, inf, inf, inf, inf));
      nir_def *n = nir_fneu(b, y, nir_imm_vec4(b, -INFINITY, -INFINITY,
                                                -INFINITY, -INFINITY));
      /* isnan(x) is x != x (or'd: isinf && isnan folds to false) */
      nir_def *nan = nir_fneu(b, x, x);
      return nir_b2i32(b, nir_ior(b, nir_iand(b, i, n), nan));
   });
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_TRUE(has("testmask.xor.eq.dword")) << disasm();
   EXPECT_FALSE(has("testmask.fsub")) << disasm();
}

/* signed and unsigned compares as 0 / ~0 masks, selects on them */
TEST_F(sgx_compile_test, vertex_int_compare_select)
{
   native = true;
   int_vertex([](nir_builder *b, nir_def *x, nir_def *y) {
      nir_def *lt = nir_ilt(b, x, y), *ul = nir_ult(b, x, y);
      return nir_bcsel(b, nir_ior(b, lt, nir_ieq(b, x, nir_imm_int(b, 5))),
                       nir_imin(b, x, y), nir_bcsel(b, ul, x, y));
   });
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_TRUE(has("testmask.or.neg.dword")) << disasm();
   EXPECT_TRUE(has("testmask.xor.eq.dword")) << disasm();
   EXPECT_TRUE(has("movc.nz.i32")) << disasm();
   EXPECT_TRUE(has("movc.ltz.i32")) << disasm();
}

/* sign(int): lower_isign's clamp to [-1, 1] back to isign, two movc (not
 * the compare masks of imin and imax) */
TEST_F(sgx_compile_test, vertex_int_sign)
{
   native = true;
   int_vertex([](nir_builder *b, nir_def *x, nir_def *y) {
      return nir_iadd(b, nir_isign(b, x), y);
   });
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_TRUE(has("movc.z.i32")) << disasm();
   EXPECT_TRUE(has("movc.ltz.i32")) << disasm();
   EXPECT_FALSE(has("testmask")) << disasm();
}

/* division: nir_lower_idiv, the high word of a product as 16x16 partial
 * products (lower_mul_high), never through i1 */
TEST_F(sgx_compile_test, vertex_int_divide)
{
   native = true;
   int_vertex([](nir_builder *b, nir_def *x, nir_def *y) {
      return nir_iadd(b, nir_idiv(b, x, y), nir_umod(b, x, y));
   });
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_TRUE(has("frcp")) << disasm();
   /* the high word is no longer handed over in i1: an internal register
    * does not survive a deschedule */
   EXPECT_FALSE(has("hi=i1")) << disasm();
   EXPECT_FALSE(has(", i1 ")) << disasm();
   /* instead the 16x16 partial products: the halves of both operands masked
    * and shifted out, then multiplied */
   EXPECT_TRUE(has("ima32")) << disasm();
   EXPECT_TRUE(has(", #65535 ")) << disasm();
   EXPECT_TRUE(has(", #16 ")) << disasm();
}

/* native integers: power-of-two multiply and divide, and modulo by a
 * power of two, are shifts and a mask; find_lsb on the constant folds */
TEST_F(sgx_compile_test, vertex_int_power_of_two)
{
   native = true;
   int_vertex([](nir_builder *b, nir_def *x, nir_def *y) {
      return nir_iadd(b, nir_imul_imm(b, x, 2),
                      nir_iadd(b, nir_udiv(b, x, nir_imm_int(b, 4)),
                               nir_imod(b, x, nir_imm_int(b, 16))));
   });
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_TRUE(has("shl")) << disasm();
   EXPECT_TRUE(has("shr")) << disasm();
   EXPECT_TRUE(has(", #15 ")) << disasm();
}

/* a non-power-of-two constant divide takes nir_opt_idiv_const's multiply
 * high, not nir_lower_idiv's frcp */
TEST_F(sgx_compile_test, vertex_int_divide_constant)
{
   native = true;
   int_vertex([](nir_builder *b, nir_def *x, nir_def *y) {
      return nir_iadd(b, nir_idiv(b, x, nir_imm_int(b, 3)), y);
   });
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_FALSE(has("frcp")) << disasm();
   EXPECT_TRUE(has("ima32")) << disasm();
}

/* a modulo by 2^n - 1 (a hash's 0x7fffffff, issue #354): the n-bit digits
 * summed (mersenne_umod_instr), not umul_high's 16x16 partial products
 * (their halves shifted out by 16) */
TEST_F(sgx_compile_test, vertex_int_mersenne_modulo)
{
   native = true;
   int_vertex([](nir_builder *b, nir_def *x, nir_def *y) {
      return nir_iadd(b, nir_umod(b, x, nir_imm_int(b, 0x7fffffff)), y);
   });
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_FALSE(has("frcp")) << disasm();
   EXPECT_FALSE(has(", #16 ")) << disasm();
   EXPECT_TRUE(has(", #31 ")) << disasm();
}

/* int <-> float: 16-bit halves through pck */
TEST_F(sgx_compile_test, vertex_int_float_conversions)
{
   native = true;
   int_vertex([](nir_builder *b, nir_def *x, nir_def *y) {
      nir_def *f = nir_fadd(b, nir_i2f32(b, x), nir_u2f32(b, y));
      return nir_iadd(b, nir_f2i32(b, f), nir_f2u32(b, nir_fabs(b, f)));
   });
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_TRUE(has("pck.f32.s16")) << disasm();
   EXPECT_TRUE(has("pck.f32.u16")) << disasm();
   EXPECT_TRUE(has("pck.u16.f32")) << disasm();
   EXPECT_TRUE(has("rnd=zero")) << disasm();
}

/* an if on an integer equality tests it straight into p0 */
TEST_F(sgx_compile_test, fragment_if_int_compare)
{
   native = true;
   start(MESA_SHADER_FRAGMENT);
   nir_variable *u = var(nir_var_uniform, glsl_int_type(), "u_n", -1);
   nir_variable *in =
      var(nir_var_shader_in, glsl_vec4_type(), "v_c", VARYING_SLOT_VAR0);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "color",
                           FRAG_RESULT_COLOR);
   nir_variable *res = nir_local_variable_create(b.impl, glsl_vec4_type(), "t");
   nir_store_var(&b, res, nir_load_var(&b, in), 0xf);
   nir_push_if(&b, nir_ieq_imm(&b, nir_load_var(&b, u), 3));
   nir_store_var(&b, res, nir_fmul_imm(&b, nir_load_var(&b, in), 0.5), 0xf);
   nir_pop_if(&b, NULL);
   nir_store_var(&b, col, nir_load_var(&b, res), 0xf);
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_GT(out.n_flow, 0u) << disasm();
   EXPECT_TRUE(has("test.xor.ne p0")) << disasm();
}

/* an int -> mediump float conversion in a fragment program with the native
 * integers: i2f16 is f2f16 of the 32-bit conversion (the 16-bit ALU has no
 * i2f16: dEQP's shaders.operator*_int_fragment failed to compile) */
TEST_F(sgx_compile_test, fragment_int_to_mediump_float)
{
   native = true;
   start(MESA_SHADER_FRAGMENT);
   nir_variable *in =
      var(nir_var_shader_in, glsl_vec4_type(), "v_in0", VARYING_SLOT_VAR0);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "color",
                           FRAG_RESULT_COLOR);
   nir_def *i = nir_f2i32(&b, nir_channel(&b, nir_load_var(&b, in), 2));
   nir_def *f = nir_i2f16(&b, i);
   nir_store_var(&b, col,
                 nir_vec4(&b, nir_f2f32(&b, f), nir_imm_float(&b, 0),
                          nir_imm_float(&b, 0), nir_imm_float(&b, 1)),
                 0xf);
   ASSERT_TRUE(compile(true)) << out.log;
   expect_decodes();
   EXPECT_TRUE(has("pck.f32.s16")) << disasm();
   EXPECT_TRUE(has("fmad16")) << disasm();
}

/* int() of a varying iterated in F16 (dEQP's lowp/mediump ivec division):
 * the interpolator gives the F16 value, and the truncation to int of one a
 * pixel center away from an integer boundary is the neighboring integer,
 * so the quotient (24 / -3 = -8 against 24 / -2 = -12) is another one: the
 * loads that feed a conversion to an integer keep the varying in F32 */
TEST_F(sgx_compile_test, fragment_int_divide_of_varyings)
{
   native = true;
   start(MESA_SHADER_FRAGMENT);
   nir_variable *a =
      var(nir_var_shader_in, glsl_vec4_type(), "v_in0", VARYING_SLOT_VAR0);
   nir_variable *bv =
      var(nir_var_shader_in, glsl_vec4_type(), "v_in1", VARYING_SLOT_VAR1);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "color",
                           FRAG_RESULT_COLOR);
   a->data.precision = GLSL_PRECISION_MEDIUM;
   bv->data.precision = GLSL_PRECISION_MEDIUM;
   /* named arrays: C++ takes no address of a temporary array */
   static const unsigned yzwx[] = {1, 2, 3, 0}, wzyx[] = {3, 2, 1, 0};
   nir_def *na = nir_swizzle(&b, nir_load_var(&b, a), yzwx, 4);
   nir_def *nb = nir_swizzle(&b, nir_load_var(&b, bv), wzyx, 4);
   nir_def *q = nir_idiv(&b, nir_f2i32(&b, na), nir_f2i32(&b, nb));
   nir_store_var(&b, col, nir_f2f32(&b, nir_i2f16(&b, q)), 0xf);
   ASSERT_TRUE(compile(true)) << out.log;
   expect_decodes();
   ASSERT_GT(out.n_iters, 0u) << disasm();
   for (unsigned i = 0; i < out.n_iters; i++)
      EXPECT_EQ(out.iters[i].f16, 0u) << disasm();
   /* and the value is not narrowed on its way to the conversion either */
   EXPECT_EQ(disasm().find(".f16"), std::string::npos) << disasm();
}

/* ... while one only float math reads keeps the F16 iteration */
TEST_F(sgx_compile_test, fragment_mediump_varying_iterated_in_f16)
{
   native = true;
   start(MESA_SHADER_FRAGMENT);
   nir_variable *a =
      var(nir_var_shader_in, glsl_vec4_type(), "v_in0", VARYING_SLOT_VAR0);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "color",
                           FRAG_RESULT_COLOR);
   a->data.precision = GLSL_PRECISION_MEDIUM;
   nir_store_var(&b, col,
                 nir_fadd(&b, nir_load_var(&b, a), nir_imm_float(&b, 1.0)),
                 0xf);
   ASSERT_TRUE(compile(true)) << out.log;
   expect_decodes();
   ASSERT_EQ(out.n_iters, 1u) << disasm();
   EXPECT_EQ(out.iters[0].f16, 1u) << disasm();
}

/* bool -> mediump float: a native integer boolean is 0 / ~0, and the low
 * half of that word is 0xffff (a NaN), not 1.0 (dEQP's bvec -> vec cases) */
TEST_F(sgx_compile_test, fragment_bool_to_mediump_float)
{
   native = true;
   start(MESA_SHADER_FRAGMENT);
   nir_variable *in =
      var(nir_var_shader_in, glsl_vec4_type(), "v_in0", VARYING_SLOT_VAR0);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "color",
                           FRAG_RESULT_COLOR);
   nir_def *v = nir_f2f16(&b, nir_load_var(&b, in));
   nir_def *c = nir_fneu(&b, nir_channel(&b, v, 0), nir_imm_float16(&b, 0));
   nir_def *f = nir_b2f16(&b, c);
   nir_store_var(&b, col,
                 nir_vec4(&b, nir_f2f32(&b, f), nir_f2f32(&b, f),
                          nir_f2f32(&b, f), nir_imm_float(&b, 1)),
                 0xf);
   ASSERT_TRUE(compile(true)) << out.log;
   expect_decodes();
   /* 0x3c00 (1.0 in F16) out of the boolean's word, not its low half */
   EXPECT_TRUE(has("#15360")) << disasm();
}

/* a component of an integer op reading a register an earlier component
 * wrote (res = res.yzwx, a variable in a loop): the per-component integer
 * instructions can't see each other, so the result is computed into a
 * temporary */
TEST_F(sgx_compile_test, vertex_int_rotate_in_place)
{
   native = true;
   start(MESA_SHADER_VERTEX);
   nir_variable *a = var(nir_var_shader_in, glsl_vec4_type(), "a_coords",
                         VERT_ATTRIB_GENERIC0);
   nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(), "gl_Position",
                           VARYING_SLOT_POS);
   nir_variable *r = var(nir_var_shader_out, glsl_ivec4_type(), "r",
                         VARYING_SLOT_VAR0);
   r->data.interpolation = INTERP_MODE_FLAT;
   nir_variable *u = var(nir_var_uniform, glsl_int_type(), "u_n", -1);
   nir_variable *res =
      nir_local_variable_create(b.impl, glsl_ivec4_type(), "res");
   nir_def *x = nir_f2i32(&b, nir_load_var(&b, a));
   unsigned swz[4] = {1, 2, 3, 0};
   nir_store_var(&b, pos, nir_imm_vec4(&b, 0, 0, 0, 1), 0xf);
   nir_store_var(&b, res, x, 0xf);
   /* (a runtime bound keeps the loop: its phi is the register the selects
    * write in place) */
   nir_push_loop(&b);
   nir_push_if(&b, nir_ieq_imm(&b, nir_load_var(&b, u), 0));
   nir_jump(&b, nir_jump_break);
   nir_pop_if(&b, NULL);
   nir_def *v = nir_load_var(&b, res);
   nir_store_var(&b, res,
                 nir_bcsel(&b, nir_ieq_imm(&b, nir_load_var(&b, u), 1), v,
                           nir_swizzle(&b, v, swz, 4)),
                 0xf);
   nir_pop_loop(&b, NULL);
   nir_store_var(&b, r, nir_load_var(&b, res), 0xf);
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_TRUE(has("movc.nz.i32")) << disasm();
   /* no component's select reads a register an earlier one wrote */
   std::istringstream ls(disasm());
   std::string line;
   std::vector<std::string> written;
   bool clash = false;
   while (std::getline(ls, line)) {
      if (line.find("movc.nz") == std::string::npos) {
         written.clear();
         continue;
      }
      std::vector<std::string> regs;
      for (const char *p = line.c_str(); *p; p++) {
         if ((p[0] != 'r' && p[0] != 'o') || !isdigit((unsigned char)p[1]))
            continue;
         if (p > line.c_str() && (isalnum((unsigned char)p[-1]) || p[-1] == '.'))
            continue;
         char name[16];
         snprintf(name, sizeof name, "%c%lu", p[0], strtoul(p + 1, NULL, 10));
         regs.push_back(name);
         while (isdigit((unsigned char)p[1]))
            p++;
      }
      if (regs.size() < 3)
         continue;
      for (unsigned k = 1; k < 3; k++)
         for (const std::string &w : written)
            clash |= w == regs[k];
      written.push_back(regs[0]);
   }
   EXPECT_FALSE(clash) << disasm();
}

/* txs as the driver lowers it: a constant size */
static bool
const_txs(nir_builder *b, nir_tex_instr *tex, void *data)
{
   if (tex->op == nir_texop_query_levels) {
      b->cursor = nir_before_instr(&tex->instr);
      nir_def_replace(&tex->def, nir_imm_int(b, 7));
      return true;
   }
   if (tex->op != nir_texop_txs)
      return false;
   b->cursor = nir_before_instr(&tex->instr);
   nir_def *sz = nir_imm_ivec4(b, 64, 32, 1, 1);
   nir_def_replace(&tex->def,
                   nir_trim_vector(b, sz, tex->def.num_components));
   return true;
}

/* GLSL 1.30 texture functions: textureLod (smp's LOD replace), texelFetch
 * (sgx_lower_tex: an explicit-LOD read marked fetch), an integer texture's
 * bytes */
TEST_F(sgx_compile_test, fragment_tex_lod_fetch)
{
   native = true;
   start(MESA_SHADER_FRAGMENT);
   nir_variable *in =
      var(nir_var_shader_in, glsl_vec_type(2), "v", VARYING_SLOT_VAR0);
   nir_variable *smp = var(
      nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT),
      "t", -1);
   nir_variable *usmp = var(
      nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_UINT),
      "u", -1);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "color",
                           FRAG_RESULT_COLOR);
   nir_def *uv = nir_load_var(&b, in);
   nir_deref_instr *sd = nir_build_deref_var(&b, smp);
   nir_deref_instr *ud = nir_build_deref_var(&b, usmp);
   struct nir_tex_builder tb = {};
   tb.coord = uv;
   tb.texture_deref = sd;
   tb.sampler_deref = sd;
   tb.dim = GLSL_SAMPLER_DIM_2D;
   tb.dest_type = nir_type_float32;
   tb.lod = nir_imm_float(&b, 1.5);
   nir_def *a = nir_build_tex_struct(&b, nir_texop_txl, tb);
   tb.coord = nir_f2i32(&b, nir_fmul_imm(&b, uv, 64.0));
   tb.lod = nir_imm_int(&b, 1);
   tb.sampler_deref = NULL;
   nir_def *f = nir_build_tex_struct(&b, nir_texop_txf, tb);
   tb.coord = uv;
   tb.texture_deref = ud;
   tb.sampler_deref = ud;
   tb.lod = NULL;
   tb.dest_type = nir_type_uint32;
   nir_def *u = nir_build_tex_struct(&b, nir_texop_tex, tb);
   nir_def *r = nir_fadd(&b, nir_fadd(&b, a, f), nir_u2f32(&b, u));
   nir_store_var(&b, col, r, 0xf);
   EXPECT_TRUE(sgx_lower_tex(b.shader, NULL));
   nir_shader_tex_pass(b.shader, const_txs, nir_metadata_control_flow, NULL);
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   ASSERT_EQ(out.n_samples, 3u);
   unsigned lods = 0, fetches = 0;
   for (unsigned i = 0; i < out.n_samples; i++) {
      if (!out.samples[i].dependent)
         continue;
      char text[256];
      sgx_disasm_one(out.samples[i].smp, NULL, text, sizeof(text));
      lods += std::string(text).find(".lod") != std::string::npos;
      fetches += out.samples[i].fetch;
   }
   EXPECT_EQ(lods, 2u);
   EXPECT_EQ(fetches, 1u);
   /* the uint texel's bytes, not normalized */
   EXPECT_TRUE(has("#255")) << disasm();
}

/* textureProjOffset: the projector divides the coordinate before the
 * offset goes in (nir_lower_tex's lower_offset would add it to the
 * undivided coordinate, the offset then divided too) */
TEST_F(sgx_compile_test, projected_offset_divides_first)
{
   native = true;
   start(MESA_SHADER_FRAGMENT);
   nir_variable *in =
      var(nir_var_shader_in, glsl_vec_type(3), "v", VARYING_SLOT_VAR0);
   nir_variable *smp = var(
      nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT),
      "t", -1);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "color",
                           FRAG_RESULT_COLOR);
   nir_def *v = nir_load_var(&b, in);
   nir_deref_instr *sd = nir_build_deref_var(&b, smp);
   struct nir_tex_builder tb = {};
   tb.coord = nir_trim_vector(&b, v, 2);
   tb.texture_deref = sd;
   tb.sampler_deref = sd;
   tb.dim = GLSL_SAMPLER_DIM_2D;
   tb.dest_type = nir_type_float32;
   nir_def *proj = nir_channel(&b, v, 2);
   nir_def *off = nir_imm_ivec2(&b, -8, 7);
   nir_def *r = nir_build_tex_struct(&b, nir_texop_tex, tb);
   nir_tex_instr *tex = nir_instr_as_tex(nir_def_instr(r));
   nir_tex_instr_add_src(tex, nir_tex_src_projector, proj);
   nir_tex_instr_add_src(tex, nir_tex_src_offset, off);
   nir_store_var(&b, col, r, 0xf);
   EXPECT_TRUE(sgx_lower_tex(b.shader, NULL));
   EXPECT_LT(nir_tex_instr_src_index(tex, nir_tex_src_projector), 0);
   EXPECT_LT(nir_tex_instr_src_index(tex, nir_tex_src_offset), 0);
   /* the coordinate is the divided one plus the offset's share */
   nir_def *c = tex->src[nir_tex_instr_src_index(tex, nir_tex_src_coord)].src.ssa;
   nir_alu_instr *add = nir_def_as_alu(c);
   ASSERT_EQ(add->op, nir_op_fadd);
   /* (lower_offset: the coordinate is the add's first source) */
   nir_instr *p = nir_def_instr(add->src[0].src.ssa);
   ASSERT_EQ(p->type, nir_instr_type_alu);
   nir_alu_instr *mul = nir_instr_as_alu(p);
   ASSERT_EQ(mul->op, nir_op_fmul);
   nir_instr *q = nir_def_instr(mul->src[1].src.ssa);
   bool divided = q->type == nir_instr_type_alu &&
                  nir_instr_as_alu(q)->op == nir_op_frcp;
   EXPECT_TRUE(divided) << "the offset added to an undivided coordinate";
}

/* a loop that only runs once (a switch from GLSL) has no branches */
TEST_F(sgx_compile_test, vertex_loop_once_no_branches)
{
   native = true;
   int_vertex([](nir_builder *b, nir_def *x, nir_def *y) {
      nir_variable *t =
         nir_local_variable_create(b->impl, glsl_ivec4_type(), "t");
      nir_store_var(b, t, x, 0xf);
      nir_loop *l = nir_push_loop(b);
      nir_push_if(b, nir_ieq(b, nir_channel(b, x, 0), nir_channel(b, y, 0)));
      nir_store_var(b, t, y, 0xf);
      nir_pop_if(b, NULL);
      nir_jump(b, nir_jump_break);
      nir_pop_loop(b, l);
      return nir_load_var(b, t);
   });
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_FALSE(has("br")) << disasm();
}

/* a constant integer varying: its high half from the constant's top 16
 * bits, not the low half again (pck .l2 of a literal) */
TEST_F(sgx_compile_test, int_varying_constant_halves)
{
   native = true;
   int_vertex(
      [](nir_builder *b, nir_def *x, nir_def *y) {
         return nir_imm_int(b, (int)0x8080c0c0u);
      },
      glsl_uint_type());
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   bool lo = false, hi = false;
   for (unsigned i = 0; i < out.n_consts; i++) {
      if (out.consts[i].fmt != 0x11)
         continue;
      uint32_t v = out.consts[i].value & 0xffff;
      lo |= v == 0xc0c0;
      hi |= v == 0x8080;
   }
   EXPECT_TRUE(lo && hi) << disasm();
}

/* a lowp/mediump integer is now a single exact F32 dword, so a layout that
 * doesn't split integer varyings compiles instead of failing */
TEST_F(sgx_compile_test, int_varying_unsplit_is_f32)
{
   native = true;
   int_vertex([](nir_builder *b, nir_def *x, nir_def *y) {
      return nir_imul(b, x, y);
   });
   nir_find_variable_with_location(b.shader, nir_var_shader_out,
                                   VARYING_SLOT_VAR0)
      ->data.precision = GLSL_PRECISION_MEDIUM;
   struct sgx_varyings vv;
   sgx_assign_varyings(b.shader, true, &vv);
   ASSERT_EQ(vv.n, 1u);
   EXPECT_FALSE(vv.v[0].split);
   EXPECT_EQ(vv.v[0].rows, 1u);
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   /* the integer is converted to an exact float on the way out, narrowed to
    * the low half a mediump value defines (one pck, no halves to rejoin) */
   EXPECT_TRUE(has("pck.f32.s16")) << disasm();
   EXPECT_FALSE(has("pck.f32.u16")) << disasm();
}

/* desktop GLSL's integers have no precision: 32 bits, two exact rows, never
 * the narrowed dword; and a highp one likewise */
TEST_F(sgx_compile_test, int_varying_desktop_and_highp_keep_both_halves)
{
   for (unsigned p = 0; p < 2; p++) {
      native = true;
      int_vertex([](nir_builder *b, nir_def *x, nir_def *y) {
         return nir_imul(b, x, y);
      });
      nir_find_variable_with_location(b.shader, nir_var_shader_out,
                                      VARYING_SLOT_VAR0)
         ->data.precision = p ? GLSL_PRECISION_HIGH : GLSL_PRECISION_NONE;
      struct sgx_varyings vv;
      sgx_assign_varyings(b.shader, true, &vv);
      ASSERT_EQ(vv.n, 1u);
      EXPECT_TRUE(vv.v[0].split) << p;
      EXPECT_EQ(vv.v[0].rows, 2u) << p;
      ASSERT_TRUE(compile()) << out.log;
      expect_decodes();
      EXPECT_TRUE(has("pck.f32.u16 o")) << disasm();
      sgx_shader_free(&out);
      compiled = false;
      ralloc_free(b.shader);
      b.shader = NULL;
   }
}

/* the NaN guard is the narrowed dword's: a highp output carrying float bits
 * keeps them */
TEST_F(sgx_compile_test, highp_float_bits_output_is_not_guarded)
{
   start(MESA_SHADER_VERTEX);
   nir_variable *a = var(nir_var_shader_in, glsl_float_type(), "a",
                         VERT_ATTRIB_GENERIC0);
   nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(),
                           "gl_Position", VARYING_SLOT_POS);
   nir_variable *v = var(nir_var_shader_out, glsl_int_type(), "v",
                         VARYING_SLOT_VAR0);
   v->data.interpolation = INTERP_MODE_FLAT;
   v->data.precision = GLSL_PRECISION_HIGH;
   nir_store_var(&b, pos, nir_imm_vec4(&b, 0, 0, 0, 1), 0xf);
   nir_store_var(&b, v,
                 nir_fadd(&b, nir_load_var(&b, a), nir_load_var(&b, a)), 1);
   EXPECT_FALSE(sgx_nir_sanitize_nan_varyings(b.shader));
}

/* dEQP's builtin_functions.precision.*_vertex cases leave a float in a flat
 * mediump int varying (st lowers floatBitsToUint).  A float operation is not
 * integer ALU, so the value must keep both 16-bit halves in the one exact
 * F32 dword: narrowing it, or splitting the vector into two rows, changes
 * the bits the fragment shader reads back. */
TEST_F(sgx_compile_test, vertex_float_bits_vector_keeps_both_halves)
{
   native = true;
   start(MESA_SHADER_VERTEX);
   nir_variable *a = var(nir_var_shader_in, glsl_vector_type(GLSL_TYPE_FLOAT, 3), "a",
                         VERT_ATTRIB_GENERIC0);
   nir_variable *bv = var(nir_var_shader_in, glsl_vector_type(GLSL_TYPE_FLOAT, 3), "b",
                          VERT_ATTRIB_GENERIC1);
   nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(),
                           "gl_Position", VARYING_SLOT_POS);
   nir_variable *r = var(nir_var_shader_out, glsl_vector_type(GLSL_TYPE_INT, 3), "r",
                         VARYING_SLOT_VAR0);
   r->data.interpolation = INTERP_MODE_FLAT;
   r->data.precision = GLSL_PRECISION_MEDIUM;
   nir_store_var(&b, pos, nir_imm_vec4(&b, 0, 0, 0, 1), 0xf);
   nir_store_var(&b, r,
                 nir_fadd(&b, nir_load_var(&b, a), nir_load_var(&b, bv)),
                 0x7);
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_TRUE(has("pck.f32.s16")) << disasm();
   EXPECT_TRUE(has("pck.f32.u16")) << disasm();
   /* both packs feed the fmad that rebuilds one dword, not two TA rows */
   EXPECT_FALSE(has("pck.f32.s16 o")) << disasm();
   EXPECT_FALSE(has("pck.f32.u16 o")) << disasm();
}

/* st folds floatBitsToUint(v) into the VS's IO store: the store asks for
 * int32 while the value is still a float result.  That is the only kind of
 * flat int a NaN guard may touch.  An integer subtraction that happens to
 * produce 0xfffffffd is a number and must keep its bits. */
TEST_F(sgx_compile_test, flat_int_bitcast_carrier_zeroes_nan_bits)
{
   start(MESA_SHADER_VERTEX);
   nir_variable *a = var(nir_var_shader_in, glsl_float_type(), "a",
                         VERT_ATTRIB_GENERIC0);
   nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(),
                           "gl_Position", VARYING_SLOT_POS);
   nir_variable *v = var(nir_var_shader_out, glsl_int_type(), "v",
                         VARYING_SLOT_VAR0);
   v->data.interpolation = INTERP_MODE_FLAT;
   v->data.precision = GLSL_PRECISION_MEDIUM;
   nir_store_var(&b, pos, nir_imm_vec4(&b, 0, 0, 0, 1), 0xf);
   nir_store_var(&b, v,
                 nir_fadd(&b, nir_load_var(&b, a), nir_load_var(&b, a)), 1);

   EXPECT_TRUE(sgx_nir_sanitize_nan_varyings(b.shader));

   unsigned nsel = 0, nieq = 0, niand = 0;
   nir_foreach_block (block, nir_shader_get_entrypoint(b.shader)) {
      nir_foreach_instr (instr, block) {
         if (instr->type == nir_instr_type_alu) {
            nir_alu_instr *alu = nir_instr_as_alu(instr);
            if (alu->op == nir_op_bcsel)
               nsel++;
            if (alu->op == nir_op_ieq)
               nieq++;
            if (alu->op == nir_op_iand)
               niand++;
         }
      }
   }
   EXPECT_EQ(nsel, 1u);
   EXPECT_EQ(nieq, 1u);
   EXPECT_GE(niand, 2u);

   /* an integer number with a NaN-shaped value is not a carrier */
   start(MESA_SHADER_VERTEX);
   a = var(nir_var_shader_in, glsl_uint_type(), "a", VERT_ATTRIB_GENERIC0);
   pos = var(nir_var_shader_out, glsl_vec4_type(), "gl_Position",
             VARYING_SLOT_POS);
   v = var(nir_var_shader_out, glsl_int_type(), "v", VARYING_SLOT_VAR0);
   v->data.interpolation = INTERP_MODE_FLAT;
   nir_store_var(&b, pos, nir_imm_vec4(&b, 0, 0, 0, 1), 0xf);
   nir_store_var(&b, v,
                 nir_isub(&b, nir_load_var(&b, a), nir_imm_int(&b, 3)), 1);
   EXPECT_FALSE(sgx_nir_sanitize_nan_varyings(b.shader));
}

/* A mediump unsigned output wants the integer value, not the bits: wrapping
 * subtractions (uint.lowp_sub_vertex) produce 0xfffffffd, which matches the
 * float NaN pattern but is a perfectly good number.  Only the transport flag
 * follows the output's precision; the NaN guard is keyed to the VS's float
 * origin and is never applied here. */
TEST_F(sgx_compile_test, flat_int_value_carrier_keeps_its_bits)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *v = var(nir_var_shader_in, glsl_int_type(), "v",
                         VARYING_SLOT_VAR0);
   v->data.interpolation = INTERP_MODE_FLAT;
   v->data.precision = GLSL_PRECISION_HIGH;
   nir_variable *o = var(nir_var_shader_out, glsl_uint_type(), "o",
                         FRAG_RESULT_DATA0);
   o->data.precision = GLSL_PRECISION_MEDIUM;
   nir_store_var(&b, o, nir_load_var(&b, v), 1);

   EXPECT_FALSE(sgx_bitcast_carrier(b.shader, v));
   EXPECT_FALSE(sgx_nir_sanitize_nan_varyings(b.shader));
   struct sgx_varyings fv;
   sgx_assign_varyings(b.shader, false, &fv);
   ASSERT_EQ(fv.n, 1u);
   EXPECT_FALSE(fv.v[0].bits);
   EXPECT_FALSE(sgx_varying_bits(&fv, VARYING_SLOT_VAR0));

   /* the same carrier read into a highp uint is raw float bits */
   start(MESA_SHADER_FRAGMENT);
   v = var(nir_var_shader_in, glsl_int_type(), "v", VARYING_SLOT_VAR0);
   v->data.interpolation = INTERP_MODE_FLAT;
   v->data.precision = GLSL_PRECISION_MEDIUM;
   o = var(nir_var_shader_out, glsl_uint_type(), "o", FRAG_RESULT_DATA0);
   o->data.precision = GLSL_PRECISION_HIGH;
   nir_store_var(&b, o, nir_load_var(&b, v), 1);
   EXPECT_TRUE(sgx_bitcast_carrier(b.shader, v));
   sgx_assign_varyings(b.shader, false, &fv);
   ASSERT_EQ(fv.n, 1u);
   EXPECT_TRUE(fv.v[0].bits);
   EXPECT_TRUE(sgx_varying_bits(&fv, VARYING_SLOT_VAR0));
}

/* A negative highp int next to a float-bit carrier keeps its own bits: the
 * guard follows the origin of each varying, not the other one's presence. */
TEST_F(sgx_compile_test, highp_negative_int_next_to_carrier_is_not_guarded)
{
   start(MESA_SHADER_VERTEX);
   nir_variable *a = var(nir_var_shader_in, glsl_float_type(), "a",
                         VERT_ATTRIB_GENERIC0);
   nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(),
                           "gl_Position", VARYING_SLOT_POS);
   nir_variable *hi = var(nir_var_shader_out, glsl_int_type(), "hi",
                          VARYING_SLOT_VAR1);
   nir_variable *c = var(nir_var_shader_out, glsl_int_type(), "c",
                         VARYING_SLOT_VAR0);
   hi->data.interpolation = INTERP_MODE_FLAT;
   c->data.interpolation = INTERP_MODE_FLAT;
   c->data.precision = GLSL_PRECISION_MEDIUM;
   nir_store_var(&b, pos, nir_imm_vec4(&b, 0, 0, 0, 1), 0xf);
   nir_store_var(&b, hi, nir_imm_int(&b, -3), 1);
   nir_store_var(&b, c, nir_fadd(&b, nir_load_var(&b, a),
                                 nir_load_var(&b, a)), 1);

   EXPECT_TRUE(sgx_nir_sanitize_nan_varyings(b.shader));
   unsigned nsel = 0;
   nir_foreach_block (block, nir_shader_get_entrypoint(b.shader)) {
      nir_foreach_instr (instr, block) {
         if (instr->type == nir_instr_type_alu &&
             nir_instr_as_alu(instr)->op == nir_op_bcsel)
            nsel++;
      }
   }
   EXPECT_EQ(nsel, 1u); /* only the float carrier is guarded */
}

/* unpackHalf2x16's ivec carrier travels in one F32 dword with a 24-bit
 * rounding: exact for half bit patterns, not for arbitrary ints.  No NaN
 * guard is applied to a vector (its rows come from several vertices). */
TEST_F(sgx_compile_test, ivec_bitcast_carrier_is_not_guarded)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *v = var(nir_var_shader_in, glsl_ivec2_type(), "v",
                         VARYING_SLOT_VAR0);
   v->data.interpolation = INTERP_MODE_FLAT;
   v->data.precision = GLSL_PRECISION_MEDIUM;
   nir_variable *o = var(nir_var_shader_out, glsl_uvec2_type(), "o",
                         FRAG_RESULT_DATA0);
   o->data.precision = GLSL_PRECISION_HIGH;
   nir_store_var(&b, o, nir_load_var(&b, v), 0x3);
   EXPECT_FALSE(sgx_nir_sanitize_nan_varyings(b.shader));
   EXPECT_TRUE(sgx_bitcast_carrier(b.shader, v));
   struct sgx_varyings fv;
   sgx_assign_varyings(b.shader, false, &fv);
   ASSERT_EQ(fv.n, 1u);
   EXPECT_TRUE(fv.v[0].bits);

   start(MESA_SHADER_VERTEX);
   nir_variable *a = var(nir_var_shader_in, glsl_vec2_type(), "a",
                         VERT_ATTRIB_GENERIC0);
   nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(),
                           "gl_Position", VARYING_SLOT_POS);
   nir_variable *r = var(nir_var_shader_out, glsl_ivec2_type(), "r",
                         VARYING_SLOT_VAR0);
   r->data.interpolation = INTERP_MODE_FLAT;
   nir_store_var(&b, pos, nir_imm_vec4(&b, 0, 0, 0, 1), 0xf);
   nir_store_var(&b, r, nir_fadd(&b, nir_load_var(&b, a),
                                 nir_load_var(&b, a)), 0x3);
   EXPECT_FALSE(sgx_nir_sanitize_nan_varyings(b.shader));
}

/* quad_loops wraps a loop's computed value in bcsel/phi after the integer
 * ALU was made.  The narrow path must see through the wrapper: otherwise a
 * mediump product computed in a loop stops being narrowed. */
TEST_F(sgx_compile_test, mediump_int_varying_from_bcsel_and_phi_is_narrowed)
{
   start(MESA_SHADER_VERTEX);
   nir_variable *a = var(nir_var_shader_in, glsl_uint_type(), "a",
                         VERT_ATTRIB_GENERIC0);
   nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(),
                           "gl_Position", VARYING_SLOT_POS);
   nir_variable *r = var(nir_var_shader_out, glsl_int_type(), "r",
                         VARYING_SLOT_VAR0);
   r->data.interpolation = INTERP_MODE_FLAT;
   r->data.precision = GLSL_PRECISION_MEDIUM;
   nir_store_var(&b, pos, nir_imm_vec4(&b, 0, 0, 0, 1), 0xf);

   nir_def *x = nir_load_var(&b, a);
   nir_def *prod = nir_imul(&b, x, nir_imm_int(&b, 3));
   nir_def *sel = nir_bcsel(&b, nir_ige(&b, x, nir_imm_int(&b, 5)),
                            prod, nir_imm_int(&b, 7));
   nir_block *blk = nir_cursor_current_block(b.cursor);
   nir_phi_instr *phi = nir_phi_instr_create(b.shader);
   nir_def_init(&phi->instr, &phi->def, 1, 32);
   nir_instr_insert(nir_before_block(blk), &phi->instr);
   nir_phi_src *ps = nir_phi_instr_add_src(phi, blk, sel);
   list_addtail(&ps->src.use_link, &sel->uses);
   nir_store_var(&b, r, &phi->def, 1);

   bool sgn = false, narrow = false;
   ASSERT_TRUE(sgx_int_as_float_ex(b.shader, VARYING_SLOT_VAR0,
                                   &sgn, &narrow));
   EXPECT_TRUE(sgn);
   EXPECT_TRUE(narrow);

   /* nir_opt_algebraic folds a loop trip's ALU into constants; the wrapper
    * is all that is left of the computation, and must still narrow. */
   start(MESA_SHADER_VERTEX);
   a = var(nir_var_shader_in, glsl_uint_type(), "a", VERT_ATTRIB_GENERIC0);
   pos = var(nir_var_shader_out, glsl_vec4_type(), "gl_Position",
             VARYING_SLOT_POS);
   r = var(nir_var_shader_out, glsl_int_type(), "r", VARYING_SLOT_VAR0);
   r->data.interpolation = INTERP_MODE_FLAT;
   r->data.precision = GLSL_PRECISION_MEDIUM;
   nir_store_var(&b, pos, nir_imm_vec4(&b, 0, 0, 0, 1), 0xf);
   nir_def *folded = nir_bcsel(&b, nir_ige(&b, nir_load_var(&b, a),
                                           nir_imm_int(&b, 5)),
                               nir_imm_int(&b, 0x2d3c2d12),
                               nir_imm_int(&b, 0xf1e1e0f));
   blk = nir_cursor_current_block(b.cursor);
   phi = nir_phi_instr_create(b.shader);
   nir_def_init(&phi->instr, &phi->def, 1, 32);
   nir_instr_insert(nir_before_block(blk), &phi->instr);
   ps = nir_phi_instr_add_src(phi, blk, folded);
   list_addtail(&ps->src.use_link, &folded->uses);
   nir_store_var(&b, r, &phi->def, 1);
   sgn = narrow = false;
   ASSERT_TRUE(sgx_int_as_float_ex(b.shader, VARYING_SLOT_VAR0,
                                   &sgn, &narrow));
   EXPECT_TRUE(narrow);
}

/* a loop with a divergent break and no bound (the hailstone sequence of a
 * per-vertex input): with the instance slots, each trip stores the
 * instance's flag at its slot (from g17, g21, g22 and g25) and reads its
 * group's four, both only when the slot address isn't 0; with none, the
 * loop keeps its plain break */
TEST_F(sgx_compile_test, unbounded_divergent_loop_votes_through_the_slots)
{
   for (unsigned k : {0u, 2044u}) {
      start(MESA_SHADER_VERTEX);
      native = true;
      group_k = k;
      nir_variable *a = var(nir_var_shader_in, glsl_uint_type(), "a",
                            VERT_ATTRIB_GENERIC0);
      nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(),
                              "gl_Position", VARYING_SLOT_POS);
      nir_variable *r = var(nir_var_shader_out, glsl_uint_type(), "r",
                            VARYING_SLOT_VAR0);
      r->data.interpolation = INTERP_MODE_FLAT;
      nir_variable *x =
         nir_local_variable_create(b.impl, glsl_uint_type(), "x");
      nir_variable *n =
         nir_local_variable_create(b.impl, glsl_uint_type(), "n");
      nir_store_var(&b, pos, nir_imm_vec4(&b, 0, 0, 0, 1), 0xf);
      nir_store_var(&b, x, nir_load_var(&b, a), 1);
      nir_store_var(&b, n, nir_imm_int(&b, 0), 1);
      nir_push_loop(&b);
      nir_def *v = nir_load_var(&b, x);
      nir_push_if(&b, nir_ieq_imm(&b, v, 1));
      nir_jump(&b, nir_jump_break);
      nir_pop_if(&b, NULL);
      nir_store_var(&b, x,
                    nir_bcsel(&b, nir_i2b(&b, nir_iand_imm(&b, v, 1)),
                              nir_iadd_imm(&b, nir_imul_imm(&b, v, 3), 1),
                              nir_ushr_imm(&b, v, 1)),
                    1);
      nir_store_var(&b, n, nir_iadd_imm(&b, nir_load_var(&b, n), 1), 1);
      nir_pop_loop(&b, NULL);
      nir_store_var(&b, r, nir_load_var(&b, n), 1);
      ASSERT_TRUE(compile()) << out.log;
      expect_decodes();
      std::string s = disasm();
      EXPECT_GT(out.n_flow, 0u) << s;
      for (const char *g : {"g17", "g21", "g22", "g25"})
         EXPECT_EQ(s.find(g) != std::string::npos, k != 0) << g << s;
      EXPECT_EQ(s.find("st.a.d") != std::string::npos, k != 0) << s;
      EXPECT_EQ(s.find("ld.a.d") != std::string::npos, k != 0) << s;
      /* the memory operations' registers are r: they run on the invalid
       * instances too, whose o and pa registers may not be backed */
      std::istringstream lines(s);
      for (std::string l; std::getline(lines, l);) {
         if (l.find("st.a.d") != std::string::npos ||
             l.find("ld.a.d") != std::string::npos) {
            EXPECT_TRUE(l.find(" o") == std::string::npos &&
                        l.find("pa") == std::string::npos)
               << l;
         }
      }
      /* with no slots (the address 0) no store or load happens */
      EXPECT_EQ(s.find("st.a.d"), s.find("(!p0) st.a.d") + 6 * (k != 0)) << s;
      EXPECT_EQ(s.find("ld.a.d"), s.find("(!p0) ld.a.d") + 6 * (k != 0)) << s;
      sgx_shader_free(&out);
      compiled = false;
      ralloc_free(b.shader);
   }
   b = {};
}

/* the same in a fragment program (with a discard ahead of the loop): no
 * vote, since no fragment program has stored to memory without faulting
 * yet (#279); the loop keeps its plain break */
TEST_F(sgx_compile_test, unbounded_divergent_fragment_loop_keeps_its_break)
{
   start(MESA_SHADER_FRAGMENT);
   native = true;
   group_k = 2044;
   nir_variable *c = var(nir_var_shader_out, glsl_vec4_type(), "c",
                         FRAG_RESULT_DATA0);
   nir_variable *t = var(nir_var_shader_in, glsl_float_type(), "t",
                         VARYING_SLOT_VAR0);
   nir_variable *i = nir_local_variable_create(b.impl, glsl_int_type(), "i");
   nir_def *inc = nir_iand_imm(&b, nir_f2i32(&b, nir_load_var(&b, t)), 1);
   nir_terminate_if(&b, nir_ieq_imm(&b, inc, 0));
   nir_store_var(&b, i, nir_imm_int(&b, 0), 1);
   nir_push_loop(&b);
   nir_push_if(&b, nir_ige_imm(&b, nir_load_var(&b, i), 10));
   nir_jump(&b, nir_jump_break);
   nir_pop_if(&b, NULL);
   nir_store_var(&b, i, nir_iadd(&b, nir_load_var(&b, i), inc), 1);
   nir_pop_loop(&b, NULL);
   nir_store_var(&b, c, nir_vec4(&b, nir_i2f32(&b, nir_load_var(&b, i)),
                                 nir_imm_float(&b, 0), nir_imm_float(&b, 0),
                                 nir_imm_float(&b, 1)),
                 0xf);
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   std::string s = disasm();
   EXPECT_EQ(s.find("g17"), std::string::npos) << s;
   EXPECT_EQ(s.find("st.a.d"), std::string::npos) << s;
   EXPECT_EQ(s.find("ld.a.d"), std::string::npos) << s;
}

/* highp integers as two exact 16-bit halves: two sets per row, written
 * with pck.f32.u16, joined with pck.u16.f32 */
TEST_F(sgx_compile_test, int_varying_as_halves)
{
   native = true;
   int_vertex([](nir_builder *b, nir_def *x, nir_def *y) {
      return nir_imul(b, x, y);
   });
   nir_foreach_shader_out_variable (v, b.shader)
      if (v->data.location == VARYING_SLOT_VAR0)
         v->data.precision = GLSL_PRECISION_HIGH;
   struct sgx_varyings vv;
   sgx_assign_varyings(b.shader, true, &vv);
   ASSERT_EQ(vv.n, 1u);
   EXPECT_TRUE(vv.v[0].split);
   EXPECT_EQ(vv.v[0].rows, 2u);
   EXPECT_EQ(vv.v[0].comps, 4u);
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_TRUE(has("pck.f32.u16 o")) << disasm();
   EXPECT_EQ(out.set_comps[0], 4u);
   EXPECT_EQ(out.set_comps[1], 4u);
   sgx_shader_free(&out);
   compiled = false;
   ralloc_free(b.shader);

   start(MESA_SHADER_FRAGMENT);
   nir_variable *in =
      var(nir_var_shader_in, glsl_ivec4_type(), "r", VARYING_SLOT_VAR0);
   in->data.interpolation = INTERP_MODE_FLAT;
   in->data.precision = GLSL_PRECISION_HIGH;
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "color",
                           FRAG_RESULT_COLOR);
   nir_store_var(&b, col,
                 nir_i2f32(&b, nir_iadd_imm(&b, nir_load_var(&b, in), 1)),
                 0xf);
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_EQ(out.n_iters, 2u);
   EXPECT_TRUE(has("pck.u16.f32")) << disasm();
}

/* A highp flat float (and one with no precision) travels as two exact
 * 16-bit rows like an integer: one F32 row iterates three equal infinities
 * to NaN (piglit isinf-and-isnan vs_fbo).  A mediump one keeps its row. */
TEST_F(sgx_compile_test, flat_float_varying_desktop_as_halves)
{
   for (unsigned p = 0; p < 2; p++) {
      int_vertex(
         [](nir_builder *b, nir_def *x, nir_def *y) { return nir_fadd(b, x, y); },
         glsl_vec4_type());
      nir_find_variable_with_location(b.shader, nir_var_shader_out,
                                      VARYING_SLOT_VAR0)
         ->data.precision = p ? GLSL_PRECISION_MEDIUM : GLSL_PRECISION_HIGH;
      struct sgx_varyings vv;
      sgx_assign_varyings(b.shader, true, &vv);
      ASSERT_EQ(vv.n, 1u);
      EXPECT_EQ(vv.v[0].split, !p) << p;
      EXPECT_EQ(vv.v[0].rows, p ? 1u : 2u) << p;
      ASSERT_TRUE(compile()) << out.log;
      expect_decodes();
      EXPECT_EQ(has("pck.f32.u16 o"), !p) << disasm();
      sgx_shader_free(&out);
      compiled = false;
      ralloc_free(b.shader);
      b.shader = NULL;
   }

   start(MESA_SHADER_FRAGMENT);
   nir_variable *in =
      var(nir_var_shader_in, glsl_vec4_type(), "r", VARYING_SLOT_VAR0);
   in->data.interpolation = INTERP_MODE_FLAT;
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "color",
                           FRAG_RESULT_COLOR);
   nir_store_var(&b, col, nir_load_var(&b, in), 0xf);
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_EQ(out.n_iters, 2u);
   EXPECT_TRUE(has("pck.u16.f32")) << disasm();
}

/* A flat highp integer keeps its two exact 16-bit rows even when the rows
 * overflow the ten sets: the layout must refuse the program instead of
 * carrying one raw dword.  An F32 iteration only copies a flat word's bits
 * while a scalar read through integer ALU consumes it; sent to an integer
 * color output, NaN comes back as 0x7fffffff and denormals as 0. */
TEST_F(sgx_compile_test, flat_int_varying_overflow_keeps_two_exact_rows)
{
   native = true;
   start(MESA_SHADER_FRAGMENT);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "color",
                           FRAG_RESULT_COLOR);
   nir_def *sum = nir_imm_ivec4(&b, 0, 0, 0, 0);

   for (unsigned i = 0; i < 6; i++) {
      char name[16];
      snprintf(name, sizeof(name), "r%u", i);
      nir_variable *in = var(nir_var_shader_in, glsl_ivec4_type(), name,
                             VARYING_SLOT_VAR0 + i);

      in->data.interpolation = INTERP_MODE_FLAT;
      in->data.precision = GLSL_PRECISION_HIGH;
      sum = nir_iadd(&b, sum, nir_load_var(&b, in));
   }
   nir_store_var(&b, col, nir_i2f32(&b, sum), 0xf);
   struct sgx_varyings fv = {};

   sgx_assign_varyings(b.shader, false, &fv);
   ASSERT_EQ(fv.n, 6u);
   for (unsigned i = 0; i < fv.n; i++) {
      EXPECT_TRUE(fv.v[i].split) << i;
      EXPECT_EQ(fv.v[i].rows, 2u) << i;
   }
   /* six ivec4s take twelve rows: packing must fail, which is how the
    * driver refuses to link the program. */
   EXPECT_FALSE(sgx_pack_varyings(&fv, false));
}

/* A layout the first fit leaves no room in though its components fit: ten
 * vec2s take a set each, then a vec4 has none.  The search puts the vec4 in
 * a set of its own and the vec2s two to a set, and keeps flat varyings out
 * of the interpolated ones' sets. */
TEST_F(sgx_compile_test, varying_pack_searches_past_first_fit)
{
   struct sgx_varyings fv = {};

   for (unsigned i = 0; i < 10; i++) {
      struct sgx_varying *v = &fv.v[fv.n++];
      snprintf(v->name, sizeof(v->name), "v%u", i);
      v->set = i;
      v->rows = 1;
      v->comps = 2;
      v->flat = i & 1;
   }
   struct sgx_varying *w = &fv.v[fv.n++];
   snprintf(w->name, sizeof(w->name), "w");
   w->set = 10;
   w->rows = 1;
   w->comps = 4;
   ASSERT_TRUE(sgx_pack_varyings(&fv, false));
   uint8_t used[SGX_MAX_SETS] = {}, kind[SGX_MAX_SETS] = {};
   for (unsigned i = 0; i < fv.n; i++) {
      const struct sgx_varying *v = &fv.v[i];
      unsigned mask = ((1u << v->comps) - 1) << v->comp;

      ASSERT_LE(v->set + v->rows, (unsigned)SGX_MAX_SETS) << i;
      ASSERT_LE(v->comp + v->comps, 4u) << i;
      EXPECT_FALSE(used[v->set] & mask) << i;
      used[v->set] |= mask;
      EXPECT_TRUE(!kind[v->set] || kind[v->set] == 1u + v->flat) << i;
      kind[v->set] = 1 + v->flat;
      EXPECT_GE(fv.set_comps[v->set], v->comp + v->comps) << i;
   }
}

/* st packs small varyings into one ivecN, taking the precision of the first
 * contributor: a highp integer packed after a lowp one still needs both
 * exact halves, not one F32 dword. */
TEST_F(sgx_compile_test, int_varying_packed_keeps_high_half)
{
   native = true;
   int_vertex([](nir_builder *b, nir_def *x, nir_def *y) {
      return nir_imul(b, x, y);
   });
   nir_foreach_shader_out_variable (v, b.shader)
      if (v->data.location == VARYING_SLOT_VAR0) {
         nir_variable_set_name(b.shader, v, "packed:a,b");
         v->data.precision = GLSL_PRECISION_LOW;
      }
   struct sgx_varyings vv;
   sgx_assign_varyings(b.shader, true, &vv);
   /* the driver renames the packed variable after taking its layout */
   nir_foreach_shader_out_variable (v, b.shader)
      if (v->data.location == VARYING_SLOT_VAR0)
         nir_variable_set_name(b.shader, v, "sgx_v0");
   ASSERT_EQ(vv.n, 1u);
   EXPECT_TRUE(vv.v[0].split);
   EXPECT_EQ(vv.v[0].rows, 2u);
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_TRUE(has("pck.f32.u16 o")) << disasm();
}

/* Past ten sets the layout narrows what ES allows, and a packed slot goes by
 * its own precision, the widest of what it holds (mesa/patches/0014): a slot
 * of lowp/mediump integers narrows (dEQP's transform_feedback.array.
 * interleaved.*.lowp_ivec3, 21 components that st packs into six slots, and
 * the columns of precision.matrixcompmult.*_fragment.mat4x3's flat inputs),
 * one holding a highp or desktop integer keeps both halves.  At full width the
 * packed-name rule still keeps every packed slot at two rows. */
TEST_F(sgx_compile_test, int_varying_packed_narrows_by_its_precision)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *v = var(nir_var_shader_in, glsl_vector_type(GLSL_TYPE_INT, 4),
                         "packed:v_varA[0],v_varA[1]", VARYING_SLOT_VAR0);
   v->data.interpolation = INTERP_MODE_FLAT;
   const unsigned narrow[] = {GLSL_PRECISION_LOW, GLSL_PRECISION_MEDIUM};
   for (unsigned p : narrow) {
      v->data.precision = p;
      EXPECT_FALSE(sgx_split_integer_varying_narrowing(v)) << p;
      EXPECT_TRUE(sgx_split_integer_varying(v)) << p;
   }
   const unsigned wide[] = {GLSL_PRECISION_HIGH, GLSL_PRECISION_NONE};
   for (unsigned p : wide) {
      v->data.precision = p;
      EXPECT_TRUE(sgx_split_integer_varying_narrowing(v)) << p;
      EXPECT_TRUE(sgx_split_integer_varying(v)) << p;
   }
   /* a float is never split */
   nir_variable *f = var(nir_var_shader_in, glsl_vec4_type(), "f",
                         VARYING_SLOT_VAR1);
   f->data.precision = GLSL_PRECISION_HIGH;
   EXPECT_FALSE(sgx_split_integer_varying_narrowing(f));
}

/* A flat float packed into the ivec is a bit pattern, not a number.  The
 * narrow layout carries a lowp/mediump integer through i2f/f2i in one F32
 * dword, which rounds that payload away (a flat mediump float reads as zero,
 * a flat lowp vec2 loses Inf/NaN).  lower_packed_varyings puts "~f" in the
 * slot's name (0015, so it survives st's IO re-lowering); it must keep both
 * exact 16-bit rows like a highp integer, while a slot of real lowp/mediump
 * integers still narrows. */
TEST_F(sgx_compile_test, int_varying_packed_float_bits_keep_both_halves)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *v = var(nir_var_shader_in, glsl_vector_type(GLSL_TYPE_INT, 4),
                         "packed:a,b~f", VARYING_SLOT_VAR0);
   v->data.interpolation = INTERP_MODE_FLAT;
   v->data.precision = GLSL_PRECISION_MEDIUM;
   EXPECT_TRUE(sgx_split_integer_varying_narrowing(v));
   v->data.precision = GLSL_PRECISION_LOW;
   EXPECT_TRUE(sgx_split_integer_varying_narrowing(v));
   nir_variable_set_name(b.shader, v, "packed:a,b");
   EXPECT_FALSE(sgx_split_integer_varying_narrowing(v));
}

/* uniform blocks: ld.a.d from the block's address (constant ubo_base_k +
 * block), the immediate counting words from base + 4; word 0 and offsets in
 * a register through an address computed first */
TEST_F(sgx_compile_test, vertex_ubo_loads)
{
   native = true;
   ubo_base_k = 2104;
   int_vertex([](nir_builder *b, nir_def *x, nir_def *y) {
      nir_def *a = nir_load_ubo(b, 4, 32, nir_imm_int(b, 1), nir_imm_int(b, 16),
                                .align_mul = 16, .range = ~0u);
      nir_def *z = nir_load_ubo(b, 4, 32, nir_imm_int(b, 0), nir_imm_int(b, 0),
                                .align_mul = 16, .range = ~0u);
      nir_def *i = nir_load_ubo(b, 4, 32, nir_imm_int(b, 1),
                                nir_imul_imm(b, nir_channel(b, x, 0), 16),
                                .align_mul = 16, .range = ~0u);
      return nir_iadd(b, nir_iadd(b, a, z), nir_iadd(b, i, y));
   });
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_TRUE(has("ld.a.d")) << disasm();
   EXPECT_TRUE(has(", #3 ")) << disasm(); /* byte 16 = base + 4 * (3 + 1) */
   EXPECT_TRUE(has("wdf")) << disasm();
   bool k0 = false, k1 = false;
   for (unsigned n = 0; n < out.n_consts; n++) {
      k0 |= out.consts[n].k == 2104;
      k1 |= out.consts[n].k == 2105;
   }
   EXPECT_TRUE(k0 && k1);
}

/* a load from a 32-bit address (the driver's buffer textures: an address
 * from a constant plus the texel's offset): ld from the address less one
 * word, #0 onwards, then wdf */
TEST_F(sgx_compile_test, vertex_global_loads)
{
   native = true;
   int_vertex([](nir_builder *b, nir_def *x, nir_def *y) {
      nir_def *base = nir_load_uniform(b, 1, 32, nir_imm_int(b, 0),
                                       .base = 2368, .range = 1,
                                       .dest_type = nir_type_int32);
      nir_def *addr = nir_iadd(b, base, nir_imul_imm(b, nir_channel(b, x, 0), 16));
      nir_def *w = nir_load_global_constant(b, 4, 32, addr, .align_mul = 4);
      return nir_iadd(b, w, y);
   });
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_TRUE(has("ld.a.d")) << disasm();
   EXPECT_TRUE(has(", #3 ")) << disasm(); /* the fourth word */
   EXPECT_TRUE(has("wdf")) << disasm();
   bool k = false;
   for (unsigned n = 0; n < out.n_consts; n++)
      k |= out.consts[n].k == 2368;
   EXPECT_TRUE(k);
}

/* a store to a 32-bit address (the geometry pass's slots): st.a.d from the
 * address less one word, #0 onwards, only the written components */
TEST_F(sgx_compile_test, vertex_global_stores)
{
   native = true;
   int_vertex([](nir_builder *b, nir_def *x, nir_def *y) {
      nir_def *base = nir_load_uniform(b, 1, 32, nir_imm_int(b, 0),
                                       .base = 2368, .range = 1,
                                       .dest_type = nir_type_int32);
      nir_def *addr = nir_iadd(b, base, nir_imul_imm(b, nir_channel(b, x, 0), 16));
      nir_store_global(b, nir_iadd(b, x, y), addr, .write_mask = 0xb,
                       .align_mul = 4);
      return y;
   });
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   std::string s = disasm();
   unsigned n = 0;
   for (size_t at = s.find("st.a.d"); at != std::string::npos;
        at = s.find("st.a.d", at + 1))
      n++;
   EXPECT_EQ(n, 3u) << s;
   EXPECT_TRUE(has(", #3, ")) << s; /* w: base + 4 * (3 + 1) */
   EXPECT_FALSE(has(", #2, ")) << s;
}

/* the same under a branch on an input (a geometry shader's conditional
 * EmitVertex): it compiles and still stores */
TEST_F(sgx_compile_test, vertex_global_store_in_if)
{
   native = true;
   int_vertex([](nir_builder *b, nir_def *x, nir_def *y) {
      nir_def *base = nir_load_uniform(b, 1, 32, nir_imm_int(b, 0),
                                       .base = 2368, .range = 1,
                                       .dest_type = nir_type_int32);
      nir_push_if(b, nir_ilt(b, nir_channel(b, x, 1), nir_channel(b, y, 1)));
      nir_store_global(b, y, nir_iadd(b, base, nir_channel(b, x, 0)),
                       .write_mask = 0x1, .align_mul = 4);
      nir_pop_if(b, NULL);
      return x;
   });
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_TRUE(has("st.a.d")) << disasm();
}

/* gl_VertexID as attribute 0 (the driver's vertex_id_slot) */
static bool
vertex_id_input(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   if (in->intrinsic != nir_intrinsic_load_vertex_id)
      return false;
   b->cursor = nir_before_instr(&in->instr);
   nir_def_replace(&in->def,
                   nir_channel(b, nir_load_var(b, (nir_variable *)data), 0));
   return true;
}

/* the geometry pass (sgx_nir_gs.c): a vertex shader passing a position and
 * a varying, a geometry shader emitting its triangle again. The pass loads
 * three corners and stores one triangle of two vec4s a corner (24 words),
 * then fills the slots it left and the spare triangle; the copy program
 * draws them */
TEST_F(sgx_compile_test, geometry_pass)
{
   native = true;
   const nir_shader_compiler_options *o = sgx_nir_options();
   nir_builder vb = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, o, "vs");
   nir_variable *a =
      nir_variable_create(vb.shader, nir_var_shader_in, glsl_vec4_type(), "a");
   a->data.location = VERT_ATTRIB_GENERIC0;
   nir_variable *vpos = nir_variable_create(vb.shader, nir_var_shader_out,
                                            glsl_vec4_type(), "gl_Position");
   vpos->data.location = VARYING_SLOT_POS;
   nir_variable *vv =
      nir_variable_create(vb.shader, nir_var_shader_out, glsl_vec4_type(), "v");
   vv->data.location = VARYING_SLOT_VAR0;
   nir_def *av = nir_load_var(&vb, a);
   nir_store_var(&vb, vpos, av, 0xf);
   nir_store_var(&vb, vv, nir_fmul_imm(&vb, av, 2.0), 0xf);

   nir_builder gb =
      nir_builder_init_simple_shader(MESA_SHADER_GEOMETRY, o, "gs");
   gb.shader->info.gs.input_primitive = MESA_PRIM_TRIANGLES;
   gb.shader->info.gs.output_primitive = MESA_PRIM_TRIANGLE_STRIP;
   gb.shader->info.gs.vertices_out = 3;
   gb.shader->info.gs.invocations = 1;
   nir_variable *ipos = nir_variable_create(
      gb.shader, nir_var_shader_in, glsl_array_type(glsl_vec4_type(), 3, 0),
      "gl_in_Position");
   ipos->data.location = VARYING_SLOT_POS;
   nir_variable *iv =
      nir_variable_create(gb.shader, nir_var_shader_in,
                          glsl_array_type(glsl_vec4_type(), 3, 0), "v");
   iv->data.location = VARYING_SLOT_VAR0;
   nir_variable *opos = nir_variable_create(gb.shader, nir_var_shader_out,
                                            glsl_vec4_type(), "gl_Position");
   opos->data.location = VARYING_SLOT_POS;
   nir_variable *ov =
      nir_variable_create(gb.shader, nir_var_shader_out, glsl_vec4_type(), "w");
   ov->data.location = VARYING_SLOT_VAR0;
   for (unsigned i = 0; i < 3; i++) {
      nir_store_var(
         &gb, opos,
         nir_load_deref(&gb, nir_build_deref_array_imm(
                                &gb, nir_build_deref_var(&gb, ipos), i)),
         0xf);
      nir_store_var(
         &gb, ov,
         nir_load_deref(&gb, nir_build_deref_array_imm(
                                &gb, nir_build_deref_var(&gb, iv), i)),
         0xf);
      nir_emit_vertex(&gb, .stream_id = 0);
   }
   nir_end_primitive(&gb, .stream_id = 0);

   struct sgx_gs_pass_key key = {};
   struct sgx_gs_pass_info info;
   const char *why = NULL;
   key.k = 2772;
   key.record_vec4s = 1;
   nir_shader *pass = sgx_nir_gs_pass(vb.shader, gb.shader, &key, &info, &why);
   ASSERT_NE(pass, nullptr) << why;
   EXPECT_EQ(info.prim, (unsigned)MESA_PRIM_TRIANGLES);
   EXPECT_EQ(info.verts_in, 3u);
   EXPECT_EQ(info.slots, 6u); /* and the spare triangle */
   EXPECT_EQ(info.n_out, 2u);
   EXPECT_EQ(info.loc[info.pos], VARYING_SLOT_POS);
   EXPECT_EQ(info.count_vec4, 3u * 2u + info.pos); /* the spare's position */

   /* compiled as the driver compiles it: the vertex id an attribute */
   nir_variable *vid =
      nir_variable_create(pass, nir_var_shader_in, glsl_ivec4_type(), "vid");
   vid->data.location = VERT_ATTRIB_GENERIC0;
   nir_shader_intrinsics_pass(pass, vertex_id_input, nir_metadata_none, vid);
   ralloc_free(b.shader);
   b.shader = pass;
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   std::string s = disasm();
   unsigned st = 0, ld = 0;
   for (size_t at = s.find("st.a.d"); at != std::string::npos;
        at = s.find("st.a.d", at + 1))
      st++;
   for (size_t at = s.find("ld.a.d"); at != std::string::npos;
        at = s.find("ld.a.d", at + 1))
      ld++;
   EXPECT_GE(st, 24u) << s;
   EXPECT_GE(ld, 3u) << s;
   sgx_shader_free(&out);
   compiled = false;

   const struct sgx_gs_copy_opts all = {-1};
   nir_shader *copy = sgx_nir_gs_copy(gb.shader, &info, &all);
   ralloc_free(b.shader);
   b.shader = copy;
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   ralloc_free(vb.shader);
   ralloc_free(gb.shader);
}

/* whether any store_global sits in an if (the fill's loop is fine) */
static bool
store_in_if(nir_shader *s)
{
   nir_foreach_function_impl (impl, s)
      nir_foreach_block (block, impl)
         nir_foreach_instr (instr, block)
            if (instr->type == nir_instr_type_intrinsic &&
                nir_instr_as_intrinsic(instr)->intrinsic ==
                   nir_intrinsic_store_global &&
                block->cf_node.parent->type == nir_cf_node_if)
               return true;
   return false;
}

/* an EmitVertex under the shader's own branch on an input: one instance
 * decides each branch for its group of four, so the pass drops the if and
 * the emit holds off by itself */
TEST_F(sgx_compile_test, geometry_pass_divergent_emit)
{
   native = true;
   const nir_shader_compiler_options *o = sgx_nir_options();
   nir_builder vb = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, o, "vs");
   nir_variable *a =
      nir_variable_create(vb.shader, nir_var_shader_in, glsl_vec4_type(), "a");
   a->data.location = VERT_ATTRIB_GENERIC0;
   nir_variable *vpos = nir_variable_create(vb.shader, nir_var_shader_out,
                                            glsl_vec4_type(), "gl_Position");
   vpos->data.location = VARYING_SLOT_POS;
   nir_store_var(&vb, vpos, nir_load_var(&vb, a), 0xf);

   nir_builder gb =
      nir_builder_init_simple_shader(MESA_SHADER_GEOMETRY, o, "gs");
   gb.shader->info.gs.input_primitive = MESA_PRIM_TRIANGLES;
   gb.shader->info.gs.output_primitive = MESA_PRIM_POINTS;
   gb.shader->info.gs.vertices_out = 3;
   gb.shader->info.gs.invocations = 1;
   nir_variable *ipos = nir_variable_create(
      gb.shader, nir_var_shader_in, glsl_array_type(glsl_vec4_type(), 3, 0),
      "gl_in_Position");
   ipos->data.location = VARYING_SLOT_POS;
   nir_variable *opos = nir_variable_create(gb.shader, nir_var_shader_out,
                                            glsl_vec4_type(), "gl_Position");
   opos->data.location = VARYING_SLOT_POS;
   for (unsigned i = 0; i < 3; i++) {
      nir_def *p = nir_load_deref(
         &gb,
         nir_build_deref_array_imm(&gb, nir_build_deref_var(&gb, ipos), i));
      nir_store_var(&gb, opos, p, 0xf);
      nir_push_if(
         &gb, nir_flt(&gb, nir_channel(&gb, p, 0), nir_imm_float(&gb, 0.0f)));
      nir_emit_vertex(&gb, .stream_id = 0);
      nir_pop_if(&gb, NULL);
   }

   struct sgx_gs_pass_key key = {};
   struct sgx_gs_pass_info info;
   const char *why = NULL;
   key.k = 2772;
   key.record_vec4s = 1;
   nir_shader *pass = sgx_nir_gs_pass(vb.shader, gb.shader, &key, &info, &why);
   ASSERT_NE(pass, nullptr) << why;
   EXPECT_EQ(info.slots, 4u); /* and the spare point */
   EXPECT_FALSE(store_in_if(pass));

   nir_variable *vid =
      nir_variable_create(pass, nir_var_shader_in, glsl_ivec4_type(), "vid");
   vid->data.location = VERT_ATTRIB_GENERIC0;
   nir_shader_intrinsics_pass(pass, vertex_id_input, nir_metadata_none, vid);
   ralloc_free(b.shader);
   b.shader = pass;
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_TRUE(has("st.a.d")) << disasm();
   ralloc_free(vb.shader);
   ralloc_free(gb.shader);
}

/* samplers in both shaders of a pass: the geometry shader's units after
 * the vertex shader's (tex_base), both sampled as a vertex program's */
TEST_F(sgx_compile_test, geometry_pass_samplers)
{
   native = true;
   const nir_shader_compiler_options *o = sgx_nir_options();
   const struct glsl_type *t2d =
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT);
   nir_builder vb = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, o, "vs");
   nir_variable *a =
      nir_variable_create(vb.shader, nir_var_shader_in, glsl_vec4_type(), "a");
   a->data.location = VERT_ATTRIB_GENERIC0;
   nir_variable *vpos = nir_variable_create(vb.shader, nir_var_shader_out,
                                            glsl_vec4_type(), "gl_Position");
   vpos->data.location = VARYING_SLOT_POS;
   nir_variable *h = nir_variable_create(vb.shader, nir_var_uniform, t2d, "h");
   nir_def *av = nir_load_var(&vb, a);
   nir_store_var(
      &vb, vpos,
      nir_fadd(&vb, av, sample_dim(&vb, h, nir_trim_vector(&vb, av, 2))), 0xf);

   nir_builder gb =
      nir_builder_init_simple_shader(MESA_SHADER_GEOMETRY, o, "gs");
   gb.shader->info.gs.input_primitive = MESA_PRIM_TRIANGLES;
   gb.shader->info.gs.output_primitive = MESA_PRIM_TRIANGLE_STRIP;
   gb.shader->info.gs.vertices_out = 3;
   gb.shader->info.gs.invocations = 1;
   nir_variable *ipos = nir_variable_create(
      gb.shader, nir_var_shader_in, glsl_array_type(glsl_vec4_type(), 3, 0),
      "gl_in_Position");
   ipos->data.location = VARYING_SLOT_POS;
   nir_variable *opos = nir_variable_create(gb.shader, nir_var_shader_out,
                                            glsl_vec4_type(), "gl_Position");
   opos->data.location = VARYING_SLOT_POS;
   nir_variable *g = nir_variable_create(gb.shader, nir_var_uniform, t2d, "g");
   for (unsigned i = 0; i < 3; i++) {
      nir_def *p = nir_load_deref(
         &gb,
         nir_build_deref_array_imm(&gb, nir_build_deref_var(&gb, ipos), i));
      nir_store_var(
         &gb, opos,
         nir_fadd(&gb, p, sample_dim(&gb, g, nir_trim_vector(&gb, p, 2))), 0xf);
      nir_emit_vertex(&gb, .stream_id = 0);
   }
   nir_end_primitive(&gb, .stream_id = 0);

   /* (st's masks, from its sampler lowering) */
   BITSET_SET(vb.shader->info.textures_used, 0);
   BITSET_SET(vb.shader->info.samplers_used, 0);
   BITSET_SET(gb.shader->info.textures_used, 0);
   BITSET_SET(gb.shader->info.textures_used_by_txf, 0);
   BITSET_SET(gb.shader->info.samplers_used, 0);

   struct sgx_gs_pass_key key = {};
   struct sgx_gs_pass_info info;
   const char *why = NULL;
   key.k = 2772;
   key.record_vec4s = 1;
   key.tex_base = 1;
   nir_shader *pass = sgx_nir_gs_pass(vb.shader, gb.shader, &key, &info, &why);
   ASSERT_NE(pass, nullptr) << why;
   unsigned bindings = 0;
   nir_foreach_variable_with_modes (var, pass, nir_var_uniform)
      if (glsl_type_is_sampler(glsl_without_array(var->type)))
         bindings |= 1u << var->data.binding;
   EXPECT_EQ(bindings, 3u);
   /* the driver's variant key and units come from the masks */
   EXPECT_EQ(pass->info.textures_used[0], 3u);
   EXPECT_EQ(pass->info.textures_used_by_txf[0], 2u);
   EXPECT_EQ(pass->info.samplers_used[0], 3u);

   nir_variable *vid =
      nir_variable_create(pass, nir_var_shader_in, glsl_ivec4_type(), "vid");
   vid->data.location = VERT_ATTRIB_GENERIC0;
   nir_shader_intrinsics_pass(pass, vertex_id_input, nir_metadata_none, vid);
   ralloc_free(b.shader);
   b.shader = pass;
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_GE(out.n_samples, 2u);
   for (unsigned n = 0; n < out.n_samples; n++)
      EXPECT_TRUE(out.samples[n].dependent);
   ralloc_free(vb.shader);
   ralloc_free(gb.shader);
}

/* a geometry shader's uniform block in a pass: its block number after the
 * vertex shader's (ubo_base), and the pass counts both shaders' blocks */
TEST_F(sgx_compile_test, geometry_pass_ubo_base)
{
   const nir_shader_compiler_options *o = sgx_nir_options();
   nir_builder vb = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, o, "vs");
   nir_variable *a =
      nir_variable_create(vb.shader, nir_var_shader_in, glsl_vec4_type(), "a");
   a->data.location = VERT_ATTRIB_GENERIC0;
   nir_variable *vpos = nir_variable_create(vb.shader, nir_var_shader_out,
                                            glsl_vec4_type(), "gl_Position");
   vpos->data.location = VARYING_SLOT_POS;
   nir_store_var(&vb, vpos, nir_load_var(&vb, a), 0xf);
   vb.shader->info.num_ubos = 2;

   nir_builder gb =
      nir_builder_init_simple_shader(MESA_SHADER_GEOMETRY, o, "gs");
   gb.shader->info.gs.input_primitive = MESA_PRIM_POINTS;
   gb.shader->info.gs.output_primitive = MESA_PRIM_POINTS;
   gb.shader->info.gs.vertices_out = 1;
   gb.shader->info.gs.invocations = 1;
   gb.shader->info.num_ubos = 1;
   nir_variable *opos = nir_variable_create(gb.shader, nir_var_shader_out,
                                            glsl_vec4_type(), "gl_Position");
   opos->data.location = VARYING_SLOT_POS;
   nir_store_var(
      &gb, opos,
      nir_load_ubo(&gb, 4, 32, nir_imm_int(&gb, 0), nir_imm_int(&gb, 0),
                   .align_mul = 16, .range = ~0u),
      0xf);
   nir_emit_vertex(&gb, .stream_id = 0);

   struct sgx_gs_pass_key key = {};
   struct sgx_gs_pass_info info;
   const char *why = NULL;
   key.k = 2772;
   key.record_vec4s = 1;
   key.ubo_base = 2;
   nir_shader *pass = sgx_nir_gs_pass(vb.shader, gb.shader, &key, &info, &why);
   ASSERT_NE(pass, nullptr) << why;
   EXPECT_EQ(pass->info.num_ubos, 3u);
   unsigned blocks = 0;
   nir_foreach_function_impl (impl, pass)
      nir_foreach_block (block, impl)
         nir_foreach_instr (instr, block)
            if (instr->type == nir_instr_type_intrinsic &&
                nir_instr_as_intrinsic(instr)->intrinsic ==
                   nir_intrinsic_load_ubo) {
               nir_src *bs = &nir_instr_as_intrinsic(instr)->src[0];
               ASSERT_TRUE(nir_src_is_const(*bs));
               blocks |= 1u << nir_src_as_uint(*bs);
            }
   EXPECT_EQ(blocks, 4u);
   ralloc_free(pass);
   ralloc_free(vb.shader);
   ralloc_free(gb.shader);
}

/* vertex texture fetch: a dependent smp at LOD 0 (c48), as the vendor
 * compiler's vertex reads */
TEST_F(sgx_compile_test, vertex_texture_fetch)
{
   native = true;
   start(MESA_SHADER_VERTEX);
   nir_variable *in =
      var(nir_var_shader_in, glsl_vec4_type(), "p", VERT_ATTRIB_GENERIC0);
   nir_variable *smp = var(
      nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT),
      "h", -1);
   nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(),
                           "gl_Position", VARYING_SLOT_POS);
   nir_def *p = nir_load_var(&b, in);
   nir_store_var(&b, pos,
                 nir_fadd(&b, p, sample_dim(&b, smp, nir_trim_vector(&b, p, 2))),
                 0xf);
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   ASSERT_EQ(out.n_samples, 1u);
   EXPECT_TRUE(out.samples[0].dependent);
   char text[256];
   sgx_disasm_one(out.samples[0].smp, NULL, text, sizeof(text));
   EXPECT_NE(std::string(text).find(".lod"), std::string::npos) << text;
   EXPECT_NE(std::string(text).find("c48"), std::string::npos) << text;
}

/* a sample whose texture state is the program's (a texture_handle source:
 * the driver's 2D array layers): dependent though its coordinate is a whole
 * varying, the varying iterated, and the state's four words in consecutive
 * temporaries (sgx_sample_info.state_in_r / state_r) */
TEST_F(sgx_compile_test, fragment_sample_state_in_temporaries)
{
   native = true;
   start(MESA_SHADER_FRAGMENT);
   nir_variable *uv =
      var(nir_var_shader_in, glsl_vec_type(2), "uv", VARYING_SLOT_VAR0);
   nir_variable *smp = var(
      nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT),
      "t", -1);
   nir_variable *st = var(nir_var_uniform, glsl_ivec4_type(), "st", -1);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "color",
                           FRAG_RESULT_COLOR);
   nir_def *w = nir_load_var(&b, st);
   nir_def *state = nir_vec4(&b, nir_channel(&b, w, 0), nir_channel(&b, w, 1),
                             nir_iadd_imm(&b, nir_channel(&b, w, 2), 4096),
                             nir_channel(&b, w, 3));
   nir_deref_instr *sd = nir_build_deref_var(&b, smp);
   struct nir_tex_builder tb = {};
   tb.coord = nir_load_var(&b, uv);
   tb.texture_deref = sd;
   tb.sampler_deref = sd;
   tb.dim = GLSL_SAMPLER_DIM_2D;
   tb.dest_type = nir_type_float32;
   nir_def *t = nir_build_tex_struct(&b, nir_texop_tex, tb);
   /* (the builder takes one texture source: the handle added after, as
    * lower_tex_array adds it) */
   nir_tex_instr_add_src(nir_instr_as_tex(nir_def_instr(t)),
                         nir_tex_src_texture_handle, state);
   nir_store_var(&b, col, t, 0xf);
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   ASSERT_EQ(out.n_samples, 1u);
   EXPECT_TRUE(out.samples[0].dependent);
   EXPECT_TRUE(out.samples[0].state_in_r);
   EXPECT_FALSE(out.samples[0].f16);
}

/* samples of one unit with their states in temporaries (the driver's
 * planes of a planar unit past SA's room, sgx_program.c
 * lower_tex_state_room): the unit keeps one texture state block for all of
 * them, not one a plane */
TEST_F(sgx_compile_test, fragment_states_in_temporaries_share_a_block)
{
   native = true;
   start(MESA_SHADER_FRAGMENT);
   nir_variable *uv =
      var(nir_var_shader_in, glsl_vec_type(2), "uv", VARYING_SLOT_VAR0);
   nir_variable *smp = var(
      nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT),
      "t", -1);
   nir_variable *st = var(nir_var_uniform, glsl_ivec4_type(), "st", -1);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "color",
                           FRAG_RESULT_COLOR);
   nir_def *w = nir_load_var(&b, st);
   nir_deref_instr *sd = nir_build_deref_var(&b, smp);
   nir_def *c[4];
   for (unsigned k = 0; k < 4; k++) {
      nir_def *state =
         nir_vec4(&b, nir_channel(&b, w, 0), nir_channel(&b, w, 1),
                  nir_iadd_imm(&b, nir_channel(&b, w, 2), 4096 * k),
                  nir_channel(&b, w, 3));
      struct nir_tex_builder tb = {};
      tb.coord = nir_load_var(&b, uv);
      tb.texture_deref = sd;
      tb.sampler_deref = sd;
      tb.dim = GLSL_SAMPLER_DIM_2D;
      tb.dest_type = nir_type_float32;
      nir_def *t = nir_build_tex_struct(&b, nir_texop_tex, tb);
      nir_tex_instr *ti = nir_instr_as_tex(nir_def_instr(t));
      ti->backend_flags |= SGX_TEX_PLANAR | k << SGX_TEX_PLANE_SHIFT;
      nir_tex_instr_add_src(ti, nir_tex_src_texture_handle, state);
      c[k] = nir_channel(&b, t, 0);
   }
   nir_store_var(&b, col, nir_vec(&b, c, 4), 0xf);
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   ASSERT_EQ(out.n_samples, 4u);
   for (unsigned i = 0; i < out.n_samples; i++)
      EXPECT_TRUE(out.samples[i].state_in_r);
   EXPECT_EQ(out.n_dep_states, 1u);
}

/* a render target word the driver packs (rt_packed): moved to the color
 * register as it is, and the tile's word read from o0 */
TEST_F(sgx_compile_test, fragment_packed_render_target)
{
   native = true;
   rt_packed = 1;
   start(MESA_SHADER_FRAGMENT);
   nir_variable *u = var(nir_var_uniform, glsl_uint_type(), "u_v", -1);
   nir_variable *col = var(nir_var_shader_out, glsl_uint_type(), "color",
                           FRAG_RESULT_DATA0);
   nir_intrinsic_instr *lo =
      nir_intrinsic_instr_create(b.shader, nir_intrinsic_load_output);
   lo->num_components = 1;
   lo->src[0] = nir_src_for_ssa(nir_imm_int(&b, 0));
   nir_io_semantics sem = {};
   sem.location = FRAG_RESULT_DATA0;
   nir_intrinsic_set_io_semantics(lo, sem);
   nir_def_init(&lo->instr, &lo->def, 1, 32);
   nir_builder_instr_insert(&b, &lo->instr);
   nir_def *tile = &lo->def;
   nir_store_var(&b, col,
                 nir_ior(&b, nir_iand_imm(&b, tile, 0xff000000),
                         nir_load_var(&b, u)),
                 0x1);
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_EQ(out.color_pa, 0u);
   EXPECT_FALSE(has("pck.u8")) << disasm();
   EXPECT_TRUE(has(", o0, ")) << disasm();
}

/* rt_packed with a uvec4 output the driver didn't pack: an error, not .x */
TEST_F(sgx_compile_test, fragment_packed_render_target_wide_fails)
{
   native = true;
   rt_packed = 1;
   start(MESA_SHADER_FRAGMENT);
   nir_variable *col = var(nir_var_shader_out, glsl_uvec4_type(), "color",
                           FRAG_RESULT_DATA0);
   nir_store_var(&b, col, nir_imm_ivec4(&b, 1, 2, 3, 4), 0xf);
   ASSERT_FALSE(compile());
   EXPECT_NE(std::string(out.log ? out.log : "").find("not one word"),
             std::string::npos);
}

/* tex_f32 on an integer sampler (R32UI): the missing w is an integer 1 */
TEST_F(sgx_compile_test, fragment_r32ui_texel_integer_one)
{
   native = true;
   rt_packed = 1;
   tex_f32 = 1;
   start(MESA_SHADER_FRAGMENT);
   nir_variable *uv =
      var(nir_var_shader_in, glsl_vec_type(2), "uv", VARYING_SLOT_VAR0);
   nir_variable *smp = var(
      nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_UINT),
      "t", -1);
   nir_variable *col = var(nir_var_shader_out, glsl_uint_type(), "color",
                           FRAG_RESULT_DATA0);
   nir_deref_instr *sd = nir_build_deref_var(&b, smp);
   struct nir_tex_builder tb = {};
   tb.coord = nir_load_var(&b, uv);
   tb.texture_deref = sd;
   tb.sampler_deref = sd;
   tb.dim = GLSL_SAMPLER_DIM_2D;
   tb.dest_type = nir_type_uint32;
   nir_def *t = nir_build_tex_struct(&b, nir_texop_tex, tb);
   nir_store_var(&b, col, nir_ixor(&b, nir_channel(&b, t, 0), nir_channel(&b, t, 3)),
                 0x1);
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_FALSE(has("3f80")) << disasm();
   EXPECT_FALSE(has(".u8")) << disasm();
   EXPECT_TRUE(has(", #1 ")) << disasm();
}

/* tex_r32x4 / tex_r32x2: an RGBA32UI / RG32I texel as one dependent read
 * per plane, tagged with it, its word as it is (no RGBA8 unpack), the
 * missing channels (0, 1); a texture() of a varying too */
TEST_F(sgx_compile_test, r32_wide_texels_one_read_per_channel)
{
   for (unsigned st = 0; st < 2; st++) {
      native = true;
      tex_r32x4 = 1;
      tex_r32x2 = 2;
      mesa_shader_stage stage = st ? MESA_SHADER_VERTEX : MESA_SHADER_FRAGMENT;
      start(stage);
      nir_variable *in =
         st ? var(nir_var_shader_in, glsl_vec_type(2), "v", VERT_ATTRIB_GENERIC0)
            : var(nir_var_shader_in, glsl_vec_type(2), "v", VARYING_SLOT_VAR0);
      nir_variable *us = var(
         nir_var_uniform,
         glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_UINT),
         "u", -1);
      nir_variable *is = var(
         nir_var_uniform,
         glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_INT),
         "i", -1);
      is->data.binding = 1;
      nir_variable *out_v =
         st ? var(nir_var_shader_out, glsl_uvec4_type(), "r", VARYING_SLOT_VAR0)
            : var(nir_var_shader_out, glsl_uint_type(), "color",
                  FRAG_RESULT_DATA0);
      if (st) {
         out_v->data.interpolation = INTERP_MODE_FLAT;
         nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(),
                                 "gl_Position", VARYING_SLOT_POS);
         nir_store_var(&b, pos, nir_imm_vec4(&b, 0, 0, 0, 1), 0xf);
      }
      nir_def *uv = nir_load_var(&b, in);
      nir_deref_instr *ud = nir_build_deref_var(&b, us);
      nir_deref_instr *id = nir_build_deref_var(&b, is);
      struct nir_tex_builder tb = {};
      tb.coord = uv;
      tb.texture_deref = ud;
      tb.sampler_deref = ud;
      tb.dim = GLSL_SAMPLER_DIM_2D;
      tb.dest_type = nir_type_uint32;
      if (st)
         tb.lod = nir_imm_float(&b, 0.0);
      nir_def *a = nir_build_tex_struct(&b, st ? nir_texop_txl : nir_texop_tex, tb);
      tb.coord = nir_f2i32(&b, nir_fmul_imm(&b, uv, 16.0));
      tb.lod = nir_imm_int(&b, 0);
      tb.texture_deref = id;
      tb.sampler_deref = NULL;
      tb.dest_type = nir_type_int32;
      nir_def *f = nir_build_tex_struct(&b, nir_texop_txf, tb);
      /* unit 1, set after the build: the builder takes a deref or an index */
      nir_instr_as_tex(nir_def_instr(f))->texture_index = 1;
      nir_def *r = nir_iadd(&b, a, f);
      if (st)
         nir_store_var(&b, out_v, r, 0xf);
      else
         nir_store_var(&b, out_v,
                       nir_ixor(&b, nir_ixor(&b, nir_channel(&b, r, 0),
                                             nir_channel(&b, r, 1)),
                                nir_ixor(&b, nir_channel(&b, r, 2),
                                         nir_channel(&b, r, 3))),
                       0x1);
      struct sgx_compile_options o = {};
      o.tex_r32x4 = tex_r32x4;
      o.tex_r32x2 = tex_r32x2;
      EXPECT_TRUE(sgx_lower_tex(b.shader, &o));
      nir_shader_tex_pass(b.shader, const_txs, nir_metadata_control_flow, NULL);
      if (!st)
         rt_packed = 1;
      ASSERT_TRUE(compile()) << out.log;
      expect_decodes();
      ASSERT_EQ(out.n_samples, 6u);
      unsigned fetches = 0, planes[2] = {0, 0};
      for (unsigned k = 0; k < out.n_samples; k++) {
         EXPECT_TRUE(out.samples[k].dependent);
         fetches += out.samples[k].fetch;
         planes[out.samples[k].sampler & 1] |= 1u << out.samples[k].plane;
      }
      EXPECT_EQ(fetches, 2u);
      EXPECT_EQ(planes[0], 0xfu);
      EXPECT_EQ(planes[1], 0x3u);
      EXPECT_FALSE(has(".u8")) << disasm();
      EXPECT_FALSE(has("#255")) << disasm();
      sgx_shader_free(&out);
      compiled = false;
      ralloc_free(b.shader);
      b.shader = NULL;
      rt_packed = 0;
   }
}

/* r32 units: each plane's read keeps the coordinate and LOD (the hardware
 * wraps and picks the level), its plane in backend_flags */
TEST_F(sgx_compile_test, r32_plane_reads_keep_coordinates)
{
   start(MESA_SHADER_VERTEX);
   nir_variable *us = var(
      nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_UINT),
      "u", -1);
   nir_variable *r =
      var(nir_var_shader_out, glsl_uvec4_type(), "r", VARYING_SLOT_VAR0);
   nir_deref_instr *ud = nir_build_deref_var(&b, us);
   struct nir_tex_builder tb = {};
   tb.coord = nir_imm_vec2(&b, 1.3f, 0.25f);
   tb.texture_deref = ud;
   tb.sampler_deref = ud;
   tb.dim = GLSL_SAMPLER_DIM_2D;
   tb.dest_type = nir_type_uint32;
   tb.lod = nir_imm_float(&b, 1.2f);
   nir_store_var(&b, r, nir_build_tex_struct(&b, nir_texop_txl, tb), 0xf);
   struct sgx_compile_options o = {};
   o.tex_r32x4 = 1;
   EXPECT_TRUE(sgx_lower_tex(b.shader, &o));
   unsigned planes = 0, n = 0;
   nir_foreach_function_impl(impl, b.shader) {
      nir_foreach_block(blk, impl) {
         nir_foreach_instr(instr, blk) {
            if (instr->type != nir_instr_type_tex)
               continue;
            nir_tex_instr *t = nir_instr_as_tex(instr);
            ASSERT_EQ(t->op, nir_texop_txl);
            nir_src *c = &t->src[nir_tex_instr_src_index(t, nir_tex_src_coord)].src;
            nir_src *l = &t->src[nir_tex_instr_src_index(t, nir_tex_src_lod)].src;
            ASSERT_TRUE(nir_src_is_const(*c) && nir_src_is_const(*l));
            EXPECT_FLOAT_EQ(nir_src_comp_as_float(*c, 0), 1.3f);
            EXPECT_FLOAT_EQ(nir_src_comp_as_float(*c, 1), 0.25f);
            EXPECT_FLOAT_EQ(nir_src_as_float(*l), 1.2f);
            planes |= 1u << (t->backend_flags >> 2 & 3);
            n++;
         }
      }
   }
   EXPECT_EQ(n, 4u);
   EXPECT_EQ(planes, 0xfu);
   ralloc_free(b.shader);
   b.shader = NULL;
}

/* a cube map of r32 planes (an RGBA32F / RGBA16F cube): a textureCube of
 * a varying is one dependent 3D read per plane, the direction as it is (the
 * sampler picks the face) */
TEST_F(sgx_compile_test, r32_cube_one_3d_read_per_plane)
{
   native = true;
   tex_r32x4 = 1;
   start(MESA_SHADER_FRAGMENT);
   nir_variable *in =
      var(nir_var_shader_in, glsl_vec_type(3), "v", VARYING_SLOT_VAR0);
   nir_variable *cs = var(
      nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_CUBE, false, false, GLSL_TYPE_FLOAT),
      "c", -1);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "color",
                           FRAG_RESULT_DATA0);
   nir_deref_instr *cd = nir_build_deref_var(&b, cs);
   struct nir_tex_builder tb = {};
   tb.coord = nir_load_var(&b, in);
   tb.texture_deref = cd;
   tb.sampler_deref = cd;
   tb.dim = GLSL_SAMPLER_DIM_CUBE;
   tb.dest_type = nir_type_float32;
   nir_store_var(&b, col, nir_build_tex_struct(&b, nir_texop_tex, tb), 0xf);
   struct sgx_compile_options o = {};
   o.tex_r32x4 = tex_r32x4;
   EXPECT_TRUE(sgx_lower_tex(b.shader, &o));
   nir_foreach_function_impl(impl, b.shader) {
      nir_foreach_block(blk, impl) {
         nir_foreach_instr(instr, blk) {
            if (instr->type != nir_instr_type_tex)
               continue;
            nir_tex_instr *t = nir_instr_as_tex(instr);
            EXPECT_EQ(t->sampler_dim, GLSL_SAMPLER_DIM_CUBE);
            EXPECT_EQ(t->coord_components, 3u);
         }
      }
   }
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   ASSERT_EQ(out.n_samples, 4u);
   unsigned planes = 0;
   for (unsigned k = 0; k < out.n_samples; k++) {
      EXPECT_TRUE(out.samples[k].dependent);
      EXPECT_EQ(out.samples[k].dim, 3u);
      planes |= 1u << out.samples[k].plane;
   }
   EXPECT_EQ(planes, 0xfu);
}

/* noperspective: the vertex shader writes v * gl_Position.w and w itself
 * (SGX_NOPERSPECTIVE_W), the fragment shader divides by w */
TEST_F(sgx_compile_test, noperspective_through_w)
{
   start(MESA_SHADER_VERTEX);
   nir_variable *a = var(nir_var_shader_in, glsl_vec4_type(), "a",
                         VERT_ATTRIB_GENERIC0);
   nir_variable *bv = var(nir_var_shader_in, glsl_vec4_type(), "b",
                          VERT_ATTRIB_GENERIC1);
   nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(),
                           "gl_Position", VARYING_SLOT_POS);
   nir_variable *r = var(nir_var_shader_out, glsl_vec_type(2), "r",
                         VARYING_SLOT_VAR0);
   r->data.interpolation = INTERP_MODE_NOPERSPECTIVE;
   nir_store_var(&b, pos, nir_load_var(&b, a), 0xf);
   nir_store_var(&b, r, nir_trim_vector(&b, nir_load_var(&b, bv), 2), 0x3);
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   std::string vs = disasm();
   /* r * w into o4-o5, w into the next set's o6 */
   EXPECT_TRUE(has("fmad r0, r0, pa3, -c48")) << vs;
   EXPECT_TRUE(has("mov o6, pa3")) << vs;
   sgx_shader_free(&out);
   compiled = false;
   ralloc_free(b.shader);
   b.shader = NULL;

   start(MESA_SHADER_FRAGMENT);
   nir_variable *in = var(nir_var_shader_in, glsl_vec_type(2), "r",
                          VARYING_SLOT_VAR0);
   in->data.interpolation = INTERP_MODE_NOPERSPECTIVE;
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(),
                           "gl_FragColor", FRAG_RESULT_COLOR);
   nir_def *v = nir_load_var(&b, in);
   nir_store_var(&b, col, nir_vec4(&b, nir_channel(&b, v, 0),
                                   nir_channel(&b, v, 1),
                                   nir_imm_float(&b, 0), nir_imm_float(&b, 1)),
                 0xf);
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_TRUE(has("frcp")) << disasm();
}

/* The PBE's color word: red must land in byte 2, blue in byte 0, green in
 * byte 1 and alpha in byte 3 for every packed target, including PBE 3 (565).
 * A swapped red/blue here shows up as the 565 render target reading back
 * with R and B interchanged. */
TEST(sgx_pack_word, color_channels_land_in_the_DDK_byte_order)
{
   glsl_type_singleton_init_or_ref();
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
                                                  sgx_nir_options(), "pack");
   nir_def *channels = nir_vec4(&b, nir_imm_int(&b, 0x11),
                                nir_imm_int(&b, 0x22),
                                nir_imm_int(&b, 0x33),
                                nir_imm_int(&b, 0xff));
   nir_def *word = sgx_pack_word(&b, channels, 0xf, 1);
   nir_function_impl *impl = nir_shader_get_entrypoint(b.shader);
   nir_variable *tmp = nir_local_variable_create(impl, glsl_uint_type(), "word");
   nir_store_var(&b, tmp, word, 0x1);
   NIR_PASS(_, b.shader, nir_opt_constant_folding);
   nir_const_value *c = NULL;

   nir_foreach_block (block, impl) {
      nir_foreach_instr (instr, block) {
         if (instr->type == nir_instr_type_intrinsic) {
            nir_intrinsic_instr *st = nir_instr_as_intrinsic(instr);

            if (st->intrinsic == nir_intrinsic_store_deref &&
                nir_deref_instr_get_variable(nir_src_as_deref(st->src[0])) == tmp)
               c = nir_src_as_const_value(st->src[1]);
         }
      }
   }
   ASSERT_NE(c, nullptr);
   EXPECT_EQ(c->u32, 0xff112233u); /* A in byte 3, R 2, G 1, B 0 */
   ralloc_free(b.shader);
   glsl_type_singleton_decref();
}
} /* namespace */

/* The SGX530 option: a varying times itself plus a uniform-free constant,
 * fmin/fmax, sqrt and saturate (ISA.md "SGX530") */
TEST_F(sgx_compile_test, sgx530_float_rules)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *in =
      var(nir_var_shader_in, glsl_vec4_type(), "v", VARYING_SLOT_VAR0);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_def *v = nir_load_var(&b, in);
   nir_def *x = nir_ffma(&b, v, v, nir_fsqrt(&b, v));
   x = nir_fmin(&b, x, nir_fmax(&b, v, nir_imm_float(&b, 0.25)));
   nir_store_var(&b, col, nir_fsat(&b, x), 0xf);

   sgx530 = true;
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_TRUE(all_h21()) << disasm();
   EXPECT_FALSE(has("fsqrt")) << disasm();
   EXPECT_TRUE(has("frsq")) << disasm();
   EXPECT_TRUE(has("frcp")) << disasm();
}

/* the same program for the SGX545 keeps its own forms */
TEST_F(sgx_compile_test, sgx545_float_rules_unchanged)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *in =
      var(nir_var_shader_in, glsl_vec4_type(), "v", VARYING_SLOT_VAR0);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_def *v = nir_load_var(&b, in);
   nir_store_var(&b, col, nir_fsat(&b, nir_fsqrt(&b, v)), 0xf);

   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
   EXPECT_TRUE(has("fsqrt")) << disasm();
}

/* sin and cos: a polynomial on the SGX530, which has no fsin; fsin on the
 * SGX545 */
TEST_F(sgx_compile_test, sgx530_sin_cos)
{
   for (unsigned k = 0; k < 2; k++) {
      start(MESA_SHADER_FRAGMENT);
      nir_variable *in =
         var(nir_var_shader_in, glsl_vec4_type(), "v", VARYING_SLOT_VAR0);
      nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(),
                              "gl_FragColor", FRAG_RESULT_COLOR);
      nir_def *v = nir_load_var(&b, in);
      nir_store_var(&b, col, nir_fadd(&b, nir_fsin(&b, v), nir_fcos(&b, v)), 0xf);

      sgx530 = k == 1;
      ASSERT_TRUE(compile()) << out.log;
      expect_decodes();
      EXPECT_EQ(has("fsin"), !sgx530) << disasm();
      EXPECT_FALSE(has("fcos")) << disasm();
      sgx_shader_free(&out);
      compiled = false;
   }
}

/* Both operands of a repeated dot must advance on an all-stepping core. */
TEST_F(sgx_compile_test, sgx530_dot_splat)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *in = var(nir_var_shader_in, glsl_vec4_type(), "v", VARYING_SLOT_VAR0);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_def *v = nir_load_var(&b, in);
   nir_def *splat = nir_replicate(&b, nir_channel(&b, v, 0), 4);

   nir_store_var(&b, col, nir_replicate(&b, nir_fdot4(&b, v, splat), 4), 0xf);
   sgx530 = true;
   ASSERT_TRUE(compile()) << out.log;
   expect_decodes();
}

/* v * v.x + v: a repeat over v that doesn't step v.x. The SGX530 steps every
 * operand of a repeat, so its program has an instruction a lane there; the
 * SGX545 keeps one repeat */
TEST_F(sgx_compile_test, sgx530_partial_repeat_split)
{
   unsigned n[2];

   for (int k = 0; k < 2; k++) {
      start(MESA_SHADER_FRAGMENT);
      nir_variable *in =
         var(nir_var_shader_in, glsl_vec4_type(), "v", VARYING_SLOT_VAR0);
      nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(),
                              "gl_FragColor", FRAG_RESULT_COLOR);
      nir_def *v = nir_load_var(&b, in);
      nir_store_var(&b, col, nir_ffma(&b, v, nir_channel(&b, v, 0), v), 0xf);

      sgx530 = k == 1;
      ASSERT_TRUE(compile()) << out.log;
      expect_decodes();
      std::string d = disasm();
      n[k] = 0;
      for (size_t at = d.find("fmad"); at != std::string::npos; at = d.find("fmad", at + 1))
         n[k]++;
      if (sgx530) {
         EXPECT_TRUE(all_h21()) << d;
      }
      sgx_shader_free(&out);
      compiled = false;
      ralloc_free(b.shader);
      b.shader = NULL;
   }
   EXPECT_GE(n[1], 4u);
   EXPECT_LT(n[0], n[1]);
}

/* varying sums (sgx_vary_sum.c) */
#define VSUM_VEC3 glsl_vector_type(GLSL_TYPE_FLOAT, 3)

static unsigned
vsum_count_alu(nir_shader *s, nir_op op)
{
   unsigned n = 0;

   nir_foreach_function_impl (impl, s) {
      nir_foreach_block (block, impl) {
         nir_foreach_instr (instr, block)
            n += instr->type == nir_instr_type_alu && nir_instr_as_alu(instr)->op == op;
      }
   }
   return n;
}

static bool
vsum_has_input(nir_shader *s, int loc)
{
   nir_foreach_shader_in_variable (var, s)
      if (var->data.location == loc)
         return true;
   return false;
}


#define VSUM_VEC2 glsl_vector_type(GLSL_TYPE_FLOAT, 2)
/* jellyfish's caustics coordinate: vWorld.x / 24 and (vWorld.z - vWorld.y) / 48 */
#define VSUM_X_SCALE (1.0f / 24.0f)
#define VSUM_ZY_SCALE (1.0f / 48.0f)

static int
vsum_input_width(nir_shader *s, int loc)
{
   nir_foreach_shader_in_variable (var, s)
      if (var->data.location == loc)
         return glsl_get_vector_elements(var->type);
   return 0;
}

/* the term of a form for slot and component, or NULL */
static const struct sgx_vary_sum_term *
vsum_term(const struct sgx_vary_sum *f, unsigned slot, unsigned comp)
{
   for (unsigned j = 0; j < f->n_terms; j++)
      if (f->term[j].slot == slot && f->term[j].comp == comp)
         return &f->term[j];
   return NULL;
}

/* jellyfish's color: (ambient + diffuse) times what isn't a constant: the fragment program
 * reads the sum as one varying, in the lower of the two slots */
TEST_F(sgx_compile_test, varying_sum_folds_two_addends)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *amb = var(nir_var_shader_in, VSUM_VEC3, "vAmbient", VARYING_SLOT_VAR3);
   nir_variable *dif = var(nir_var_shader_in, VSUM_VEC3, "vDiffuse", VARYING_SLOT_VAR2);
   nir_variable *u = var(nir_var_uniform, glsl_float_type(), "u", 0);
   nir_variable *o = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor", FRAG_RESULT_COLOR);
   amb->data.precision = GLSL_PRECISION_MEDIUM;
   dif->data.precision = GLSL_PRECISION_HIGH;
   nir_def *s = nir_fmul(&b, nir_fadd(&b, nir_load_var(&b, amb), nir_load_var(&b, dif)),
                         nir_load_var(&b, u));
   nir_store_var(&b, o, nir_vec4(&b, nir_channel(&b, s, 0), nir_channel(&b, s, 1),
                                 nir_channel(&b, s, 2), nir_imm_float(&b, 1.0f)), 0xf);
   struct sgx_vary_sum sums[SGX_MAX_VARY_SUMS];

   ASSERT_EQ(sgx_nir_fold_varying_sums_ex(b.shader, sums, SGX_MAX_VARY_SUMS,
                                          SGX_VARY_SUM_LINEAR), 3u);
   for (unsigned c = 0; c < 3; c++) {
      EXPECT_EQ(sums[c].slot, VARYING_SLOT_VAR2);
      EXPECT_EQ(sums[c].comp, c);
      EXPECT_EQ(sums[c].n_terms, 2u);
      EXPECT_EQ(sums[c].k, 0.0f);
      ASSERT_NE(vsum_term(&sums[c], VARYING_SLOT_VAR2, c), nullptr);
      ASSERT_NE(vsum_term(&sums[c], VARYING_SLOT_VAR3, c), nullptr);
      EXPECT_EQ(vsum_term(&sums[c], VARYING_SLOT_VAR3, c)->coef, 1.0f);
   }
   EXPECT_EQ(vsum_input_width(b.shader, VARYING_SLOT_VAR2), 3);
   EXPECT_FALSE(vsum_has_input(b.shader, VARYING_SLOT_VAR3));
   EXPECT_EQ(vsum_count_alu(b.shader, nir_op_fadd), 0u);
   nir_validate_shader(b.shader, "varying sum");
   EXPECT_TRUE(compile()) << out.log;
}

/* the same in the pairs mode (novarylin): the sum of two whole varyings is one */
TEST_F(sgx_compile_test, varying_sum_pairs_mode_takes_a_pair)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *a = var(nir_var_shader_in, VSUM_VEC3, "a", VARYING_SLOT_VAR0);
   nir_variable *d = var(nir_var_shader_in, VSUM_VEC3, "d", VARYING_SLOT_VAR1);
   nir_variable *u = var(nir_var_uniform, glsl_float_type(), "u", 0);
   nir_variable *o = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor", FRAG_RESULT_COLOR);
   nir_def *s = nir_fmul(&b, nir_fadd(&b, nir_load_var(&b, a), nir_load_var(&b, d)),
                         nir_load_var(&b, u));
   nir_store_var(&b, o, nir_pad_vector_imm_int(&b, s, 0, 4), 0xf);
   struct sgx_vary_sum sums[SGX_MAX_VARY_SUMS];

   EXPECT_EQ(sgx_nir_fold_varying_sums_ex(b.shader, sums, SGX_MAX_VARY_SUMS, SGX_VARY_SUM_PAIRS),
             3u);
   EXPECT_FALSE(vsum_has_input(b.shader, VARYING_SLOT_VAR1));
}

TEST_F(sgx_compile_test, varying_sum_off_switch)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *a = var(nir_var_shader_in, VSUM_VEC3, "a", VARYING_SLOT_VAR0);
   nir_variable *d = var(nir_var_shader_in, VSUM_VEC3, "d", VARYING_SLOT_VAR1);
   nir_variable *o = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor", FRAG_RESULT_COLOR);
   nir_def *s = nir_fadd(&b, nir_load_var(&b, a), nir_load_var(&b, d));
   nir_store_var(&b, o, nir_pad_vector_imm_int(&b, s, 0, 4), 0xf);
   struct sgx_vary_sum sums[SGX_MAX_VARY_SUMS];

   EXPECT_EQ(sgx_nir_fold_varying_sums_ex(b.shader, sums, SGX_MAX_VARY_SUMS, SGX_VARY_SUM_OFF),
             0u);
   EXPECT_TRUE(vsum_has_input(b.shader, VARYING_SLOT_VAR1));
   EXPECT_EQ(vsum_count_alu(b.shader, nir_op_fadd), 1u);
}

/* jellyfish's caustics coordinate: x / 24 + t / 20 and (z - y) / 48 + t / 40, t a uniform: z - y
 * is the vertex program's, and the fragment program reads x and z - y as a two-component varying
 * in vWorld's slot; its fmas keep the scales (forms are kept with a first coefficient of 1), so
 * the uniform parts stay constants the driver computes */
TEST_F(sgx_compile_test, varying_sum_takes_the_coordinate_forms)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *w = var(nir_var_shader_in, glsl_vec4_type(), "vWorld", VARYING_SLOT_VAR1);
   nir_variable *t = var(nir_var_uniform, glsl_float_type(), "t", 0);
   nir_variable *o = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor", FRAG_RESULT_COLOR);
   nir_def *lw = nir_load_var(&b, w), *lt = nir_load_var(&b, t);
   nir_def *cx = nir_ffma(&b, nir_channel(&b, lw, 0), nir_imm_float(&b, VSUM_X_SCALE),
                          nir_fmul_imm(&b, lt, 0.05));
   nir_def *cy = nir_ffma(&b, nir_fsub(&b, nir_channel(&b, lw, 2), nir_channel(&b, lw, 1)),
                          nir_imm_float(&b, VSUM_ZY_SCALE), nir_fmul_imm(&b, lt, 0.025));
   nir_store_var(&b, o, nir_vec4(&b, cx, cy, nir_imm_float(&b, 0.0f), nir_imm_float(&b, 1.0f)),
                 0xf);
   struct sgx_vary_sum sums[SGX_MAX_VARY_SUMS];

   ASSERT_EQ(sgx_nir_fold_varying_sums_ex(b.shader, sums, SGX_MAX_VARY_SUMS,
                                          SGX_VARY_SUM_LINEAR), 2u);
   EXPECT_EQ(sums[0].slot, VARYING_SLOT_VAR1);
   EXPECT_EQ(sums[0].comp, 0u);
   ASSERT_EQ(sums[0].n_terms, 1u);
   EXPECT_FLOAT_EQ(vsum_term(&sums[0], VARYING_SLOT_VAR1, 0)->coef, 1.0f);
   EXPECT_EQ(sums[1].comp, 1u);
   ASSERT_EQ(sums[1].n_terms, 2u);
   EXPECT_FLOAT_EQ(vsum_term(&sums[1], VARYING_SLOT_VAR1, 2)->coef, 1.0f);
   EXPECT_FLOAT_EQ(vsum_term(&sums[1], VARYING_SLOT_VAR1, 1)->coef, -1.0f);
   EXPECT_EQ(vsum_input_width(b.shader, VARYING_SLOT_VAR1), 2);
   EXPECT_EQ(vsum_count_alu(b.shader, nir_op_ffma), 2u);
   EXPECT_EQ(vsum_count_alu(b.shader, nir_op_fsub), 0u);
   EXPECT_EQ(vsum_count_alu(b.shader, nir_op_fneg), 0u);
   nir_validate_shader(b.shader, "varying sum");
   EXPECT_TRUE(compile()) << out.log;
}

/* no fold: two varyings iterated apart, nothing but a varying read as it is, more components
 * than the varyings gave up, and a difference in the pairs mode */
TEST_F(sgx_compile_test, varying_sum_needs_a_gain)
{
   for (unsigned k = 0; k < 4; k++) {
      start(MESA_SHADER_FRAGMENT);
      nir_variable *a = var(nir_var_shader_in, glsl_float_type(), "a", VARYING_SLOT_VAR0);
      nir_variable *d = var(nir_var_shader_in, glsl_float_type(), "d", VARYING_SLOT_VAR1);
      nir_variable *o = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                            FRAG_RESULT_COLOR);
      nir_def *la = nir_load_var(&b, a), *ld = nir_load_var(&b, d), *s;
      enum sgx_vary_sum_mode mode = SGX_VARY_SUM_LINEAR;
      if (k == 0) { /* a noperspective */
         a->data.interpolation = INTERP_MODE_NOPERSPECTIVE;
         s = nir_vec4(&b, nir_fadd(&b, la, ld), la, la, la);
      } else if (k == 1) /* a * d */
         s = nir_vec4(&b, nir_fmul(&b, la, ld), la, ld, la);
      else if (k == 2) /* a + d, a - d, 2a + d: three for two */
         s = nir_vec4(&b, nir_fadd(&b, la, ld), nir_fsub(&b, la, ld),
                      nir_ffma(&b, la, nir_imm_float(&b, 2.0f), ld), la);
      else { /* a - d, pairs mode */
         s = nir_vec4(&b, nir_fsub(&b, la, ld), la, la, la);
         mode = SGX_VARY_SUM_PAIRS;
      }
      nir_store_var(&b, o, s, 0xf);
      struct sgx_vary_sum sums[SGX_MAX_VARY_SUMS];

      EXPECT_EQ(sgx_nir_fold_varying_sums_ex(b.shader, sums, SGX_MAX_VARY_SUMS, mode), 0u)
         << "case " << k;
      EXPECT_TRUE(vsum_has_input(b.shader, VARYING_SLOT_VAR1)) << "case " << k;
      ralloc_free(b.shader);
      b.shader = NULL;
   }
}

/* the vertex program writes the forms to their slots; the outputs they name are gone */
static nir_def *
vsum_stored(nir_shader *s, int loc)
{
   nir_def *v = NULL;

   nir_foreach_function_impl (impl, s) {
      nir_foreach_block (block, impl) {
         nir_foreach_instr (instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            if (in->intrinsic == nir_intrinsic_store_deref &&
                nir_deref_instr_get_variable(nir_src_as_deref(in->src[0]))->data.location == loc)
               v = in->src[1].ssa;
         }
      }
   }
   return v;
}

TEST_F(sgx_compile_test, varying_sum_vertex_writes_the_forms)
{
   start(MESA_SHADER_VERTEX);
   nir_variable *p = var(nir_var_shader_in, glsl_vec4_type(), "p", VERT_ATTRIB_GENERIC0);
   nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(), "gl_Position", VARYING_SLOT_POS);
   nir_variable *a = var(nir_var_shader_out, VSUM_VEC3, "a", VARYING_SLOT_VAR0);
   nir_variable *d = var(nir_var_shader_out, VSUM_VEC3, "d", VARYING_SLOT_VAR1);
   nir_def *lp = nir_load_var(&b, p);
   nir_store_var(&b, pos, lp, 0xf);
   nir_store_var(&b, a, nir_channels(&b, lp, 0x7), 0x7);
   nir_store_var(&b, d, nir_fmul_imm(&b, nir_channels(&b, lp, 0x7), 2.0), 0x7);
   struct sgx_varyings fv = {};
   fv.n_sum = 2;
   fv.sum[0].slot = VARYING_SLOT_VAR0;
   fv.sum[0].comp = 0;
   fv.sum[0].n_terms = 2;
   fv.sum[0].term[0] = (struct sgx_vary_sum_term){VARYING_SLOT_VAR0, 0, 1.0f};
   fv.sum[0].term[1] = (struct sgx_vary_sum_term){VARYING_SLOT_VAR1, 0, 1.0f};
   fv.sum[1].slot = VARYING_SLOT_VAR0;
   fv.sum[1].comp = 1;
   fv.sum[1].n_terms = 2;
   fv.sum[1].k = 0.5f;
   fv.sum[1].term[0] = (struct sgx_vary_sum_term){VARYING_SLOT_VAR0, 2, VSUM_ZY_SCALE};
   fv.sum[1].term[1] = (struct sgx_vary_sum_term){VARYING_SLOT_VAR1, 1, -VSUM_ZY_SCALE};

   ASSERT_TRUE(sgx_nir_apply_varying_sums(b.shader, &fv));
   nir_validate_shader(b.shader, "varying sum");
   nir_def *sa = vsum_stored(b.shader, VARYING_SLOT_VAR0);
   ASSERT_NE(sa, nullptr);
   EXPECT_EQ(sa->num_components, 2u);
   EXPECT_EQ(vsum_stored(b.shader, VARYING_SLOT_VAR1), nullptr);
   /* without forms in the layout: nothing */
   struct sgx_varyings none = {};
   EXPECT_FALSE(sgx_nir_apply_varying_sums(b.shader, &none));
   EXPECT_TRUE(compile()) << out.log;
}

/* dEQP refract: k = 1 - eta^2 (1 - dot(N, I)^2), and sqrt(k) is only used
 * where k >= 0. The SGX530 computes sqrt(k) as rcp(rsq(k)), NaN for k < 0;
 * its input is clamped to 0 first, so the sqrt of the untaken arm is 0 */
TEST_F(sgx_compile_test, refract_negative_k_sqrt_is_clamped)
{
   start(MESA_SHADER_FRAGMENT);
   nir_variable *vi = var(nir_var_shader_in, glsl_vec4_type(), "v_in0", VARYING_SLOT_VAR0);
   nir_variable *vn = var(nir_var_shader_in, glsl_vec4_type(), "v_in1", VARYING_SLOT_VAR1);
   nir_variable *ve = var(nir_var_shader_in, glsl_vec4_type(), "v_in2", VARYING_SLOT_VAR2);
   nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                           FRAG_RESULT_COLOR);
   nir_def *in = nir_load_var(&b, vi);
   nir_def *n = nir_load_var(&b, vn);
   nir_def *eta = nir_channel(&b, nir_load_var(&b, ve), 1);
   nir_def *ndi = nir_fdot4(&b, n, in);
   nir_def *k = nir_fsub_imm(&b, 1.0,
                             nir_fmul(&b, nir_fmul(&b, eta, eta),
                                      nir_fsub_imm(&b, 1.0, nir_fmul(&b, ndi, ndi))));
   nir_def *term = nir_fmul(&b, nir_fadd(&b, nir_fmul(&b, eta, ndi), nir_fsqrt(&b, k)), n);
   nir_def *r = nir_bcsel(&b, nir_flt_imm(&b, k, 0.0), nir_imm_vec4(&b, 0, 0, 0, 0),
                          nir_fsub(&b, nir_fmul(&b, eta, in), term));
   nir_store_var(&b, col, r, 0xf);

   sgx530 = true;
   bool ok = false;
   std::string nir = nir_dump(&ok);
   ASSERT_TRUE(ok) << out.log;
   expect_decodes();
   EXPECT_FALSE(has("fsqrt")) << disasm();
   /* the lowered program: frsq reads an fmax of k and 0 */
   size_t rsq = nir.find("frsq");
   ASSERT_NE(rsq, std::string::npos) << nir;
   size_t line = nir.rfind('\n', rsq);
   std::string rsq_line = nir.substr(line + 1, nir.find('\n', rsq) - line - 1);
   size_t pct = rsq_line.find('%', rsq_line.find("frsq"));
   ASSERT_NE(pct, std::string::npos) << rsq_line;
   std::string src = rsq_line.substr(pct, rsq_line.find_first_of(" .\n", pct) - pct);
   size_t def = nir.find(src + " = fmax");
   EXPECT_NE(def, std::string::npos) << "frsq source " << src << " is not an fmax\n" << nir;
}

/* length/normalize/distance take the sqrt of dot(v, v), never negative: the
 * SGX530's rcp(rsq(x)) needs no fmax of x and 0 for it, nor for x * x. The
 * sqrt of an input that may be negative keeps it (the refract test above) */
TEST_F(sgx_compile_test, sgx530_nonneg_sqrt_has_no_clamp)
{
   for (unsigned k = 0; k < 3; k++) {
      if (k) {
         sgx_shader_free(&out);
         compiled = false;
         ralloc_free(b.shader);
         b.shader = NULL;
      }
      start(MESA_SHADER_FRAGMENT);
      nir_variable *vi = var(nir_var_shader_in, glsl_vec4_type(), "v_in0", VARYING_SLOT_VAR0);
      nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                              FRAG_RESULT_COLOR);
      nir_def *v = nir_load_var(&b, vi);
      nir_def *a = nir_channel(&b, v, 0);
      nir_def *x = k == 0 ? nir_fdot4(&b, v, v)
                 : k == 1 ? nir_fmul(&b, a, a)
                          : nir_fsub_imm(&b, 1.0, a);	/* may be negative */
      nir_store_var(&b, col, nir_vec4(&b, nir_fsqrt(&b, x), a, a, a), 0xf);

      sgx530 = true;
      bool ok = false;
      std::string nir = nir_dump(&ok);
      ASSERT_TRUE(ok) << out.log;
      expect_decodes();
      EXPECT_FALSE(has("fsqrt")) << disasm();
      EXPECT_NE(nir.find("frsq"), std::string::npos) << nir;
      if (k < 2)
         EXPECT_EQ(nir.find(" = fmax"), std::string::npos) << "case " << k << " kept its clamp\n" << nir;
      else
         EXPECT_NE(nir.find(" = fmax"), std::string::npos) << "1 - a lost its clamp\n" << nir;
   }
}

/* exp2 flushes its mantissa for |x| below ~2^-20 on the SGX545, so exp,
 * pow, sinh and tanh all return 1.0 (or 0.0) near one.  With exact_exp2 the
 * compiler emits the 1 + x*ln2 branch for those arguments; by default (and
 * on the SGX530) the program is just the fexp2, with no movc. */
TEST_F(sgx_compile_test, fragment_exp2_near_one_has_linear_branch)
{
   for (unsigned k = 0; k < 3; k++) {
      if (k) {
         sgx_shader_free(&out);
         compiled = false;
         ralloc_free(b.shader);
         b.shader = NULL;
      }
      exact_exp2 = k != 0;
      sgx530 = k == 2;
      start(MESA_SHADER_FRAGMENT);
      nir_variable *a =
         var(nir_var_shader_in, glsl_vec4_type(), "a", VARYING_SLOT_VAR0);
      nir_variable *col = var(nir_var_shader_out, glsl_vec4_type(),
                              "gl_FragColor", FRAG_RESULT_COLOR);
      nir_store_var(&b, col, nir_fexp2(&b, nir_load_var(&b, a)), 0xf);

      ASSERT_TRUE(compile()) << out.log;
      std::string d = disasm();
      if (k == 1) {
         expect_decodes();
         EXPECT_NE(d.find("fexp2"), std::string::npos) << d;
         EXPECT_NE(d.find("movc"), std::string::npos) << d;
         EXPECT_NE(d.find("fmad"), std::string::npos) << d;
      } else {
         EXPECT_EQ(d.find("movc"), std::string::npos) << k << d;
      }
   }
}
