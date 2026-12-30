/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * The USSE2 backend on the shapes dEQP-GLES2's operator tests make: small
 * shaders built with nir_builder, compiled for the SGX544, and the program
 * text up to its color pack compared with the one expected. Each word must
 * also disassemble and assemble back to itself.
 */

#include <stdio.h>
#include <string.h>
#include <string>
#include <gtest/gtest.h>

#include "compiler/glsl_types.h"
#include "nir.h"
#include "nir_builder.h"
#include "sgx2_isa.h"
#include "sgx_compiler.h"
#include "sgx_priv.h"

namespace {

/* sizes for a disassembled word's text and an assembler error */
constexpr size_t TEXT_SIZE = 192;
constexpr size_t ERR_SIZE = 128;

/* the program's first word, the same in every pixel program */
const char *const START = "fa440700\n";
/* where the color pack starts: what follows is the color's way out, which
 * these tests leave to sgx2_compile_test */
const char *const PACK = "pck ";

class sgx2_operator_test : public ::testing::Test {
 protected:
   sgx2_operator_test()
   {
      glsl_type_singleton_init_or_ref();
      b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, sgx_nir_options(), "test");
   }

   ~sgx2_operator_test()
   {
      if (compiled)
         sgx_shader_free(&out);
      ralloc_free(b.shader);
      glsl_type_singleton_decref();
   }

   nir_variable *var(nir_variable_mode mode, const glsl_type *type, const char *name,
                     int location)
   {
      nir_variable *v = nir_variable_create(b.shader, mode, type, name);
      v->data.location = location;
      return v;
   }

   nir_def *varying(const char *name, int location)
   {
      return nir_load_var(&b, var(nir_var_shader_in, glsl_vec4_type(), name, location));
   }

   void color(nir_def *v)
   {
      nir_variable *col =
         var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor", FRAG_RESULT_COLOR);
      nir_store_var(&b, col, v, 0xf);
   }

   /* options a test sets before compile() */
   struct sgx_compile_options extra_opts = {};

   bool compile()
   {
      struct sgx_compile_options opts = extra_opts;
      struct sgx_varyings vary = {};

      opts.usse2 = true;
      opts.driver_consts = true;
      sgx_assign_varyings(b.shader, false, &vary);
      compiled = true;
      return sgx_compile(b.shader, &opts, &vary, &out) == 0;
   }

   /* the program, one instruction a line, up to the color pack; every word
    * must disassemble and assemble back to itself */
   std::string text()
   {
      std::string s;
      for (unsigned i = 0; i < out.n_code; i++) {
         char t[TEXT_SIZE], err[ERR_SIZE] = "";
         EXPECT_TRUE(sgx2_disasm_one(out.code[i], SGX2_ISA_CORE_SGX544, t, sizeof(t)))
            << "word " << i;
         struct sgx2_isa_instr in = {};
         EXPECT_TRUE(sgx2_isa_asm_line(t, &in, err, sizeof(err))) << t << ": " << err;
         EXPECT_EQ(sgx2_isa_encode(&in, SGX2_ISA_CORE_SGX544), out.code[i]) << t;
         if (!strncmp(t, PACK, strlen(PACK)))
            break;
         s += t;
         s += '\n';
      }
      return s;
   }

   nir_builder b = {};
   struct sgx_shader out = {};
   bool compiled = false;
};

/*
 * float -> int -> float, what int(x) is in GLSL ES 1.00 (integers are floats
 * to the backend). The truncation is floor(|x|) times the sign of x as a
 * clamp, fmin(fmax(x * 2^64, -1), 1): the select that lower_ftrunc would
 * make of it has no known operands, and every dEQP int case failed to
 * compile on it.
 */
TEST_F(sgx2_operator_test, int_of_float_is_floor_of_magnitude_times_sign)
{
   /* (the registers as written, before dead pa took values: SGX_COMPILER_DEBUG2=nopareuse) */
   extra_opts.debug2 |= SGX_DBG2_NO_PA_REUSE;
   nir_def *x = nir_channel(&b, varying("x", VARYING_SLOT_VAR0), 2);
   nir_def *t = nir_i2f32(&b, nir_f2i32(&b, x));
   color(nir_vec4(&b, t, nir_imm_float(&b, 0.0), nir_imm_float(&b, 0.0),
                   nir_imm_float(&b, 1.0)));
   ASSERT_TRUE(compile()) << out.log;
   /* (the color's own moves follow the last fmul, which writes its lane of the color's pair
    * itself: only the prefix is compared) */
   const std::string expected = std::string(START) +
      "or r0, pa2, #0 [skipinv]\n"
      "limm r2, #2147483647 [skipinv]\n"
      "and r4, r0, r2 [skipinv]\n"
      "ffrc r2, r4, r4 [h2=0 h9_11=7]\n"
      /* (fsub and the first fmul write the pair of an operand they read last: s2_inplace_ok; the
       * input's register is kept for the sign, sgx_compile_remat) */
      "fsub r2, r4, r2\n"
      /* (the floor's min with |x|, which keeps the floor of an infinity: 903ef70b9, after this
       * expectation was written) */
      "fmin r6, r2, r4\n"
      "limm r2, #1602224128 [skipinv]\n"
      "fmul r0, r0, r2.x\n"
      "limm r2, #3212836864 [skipinv]\n"
      "fmax r4, r0, r2.x\n"
      "limm r0, #1065353216 [skipinv]\n"
      "fmin r2, r4, r0.x\n"
      "fmul r0, r6, r2 [h7_8=1]\n";
   EXPECT_EQ(text().substr(0, expected.size()), expected);
}

/* int + int: the two truncations, then one fadd (dEQP binary_operator.add.*int) */
TEST_F(sgx2_operator_test, int_add)
{
   nir_def *x = nir_channel(&b, varying("x", VARYING_SLOT_VAR0), 2);
   nir_def *y = nir_channel(&b, varying("y", VARYING_SLOT_VAR1), 0);
   nir_def *s = nir_iadd(&b, nir_f2i32(&b, x), nir_f2i32(&b, y));
   color(nir_vec4(&b, nir_i2f32(&b, s), nir_imm_float(&b, 0.0), nir_imm_float(&b, 0.0),
                   nir_imm_float(&b, 1.0)));
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();
   EXPECT_EQ(t.find("fcsel"), std::string::npos);
   EXPECT_NE(t.find("fadd "), std::string::npos) << t;
   /* two truncations: two floors */
   size_t n = 0, at = 0;
   while ((at = t.find("ffrc ", at)) != std::string::npos)
      n++, at++;
   EXPECT_EQ(n, 2u) << t;
}

/*
 * A mediump varying is iterated as F32 on USSE2 even when the caller asks for
 * F16 arithmetic (opts.f16, fs_mediump): GLSL ES lets mediump run at higher
 * precision, and the backend has no F16 iteration ("only f32 varyings are
 * iterated so far" failed every mediump and lowp varying that reached it).
 */
TEST_F(sgx2_operator_test, mediump_varying_is_iterated_as_f32)
{
   extra_opts.f16 = true;
   extra_opts.fs_mediump = true;
   nir_variable *v = var(nir_var_shader_in, glsl_vec4_type(), "v", VARYING_SLOT_VAR0);
   v->data.precision = GLSL_PRECISION_MEDIUM;
   nir_def *x = nir_load_var(&b, v);
   color(nir_fadd(&b, x, x));
   ASSERT_TRUE(compile()) << out.log;
   ASSERT_EQ(out.n_iters, 1u);
   EXPECT_EQ(out.iters[0].f16, 0u);
   EXPECT_EQ(out.iters[0].regs, 4u);
}

/*
 * A float varying is a one-component set, which the SGX544 TA has no set size
 * for: the vertex program lays it out as a set of two (sgx_compile), the
 * output dword after it left unwritten.
 */
TEST_F(sgx2_operator_test, float_varying_is_a_set_of_two)
{
   nir_builder vb =
      nir_builder_init_simple_shader(MESA_SHADER_VERTEX, sgx_nir_options(), "vs");
   nir_variable *pos = nir_variable_create(vb.shader, nir_var_shader_out, glsl_vec4_type(),
                                           "gl_Position");
   nir_variable *v = nir_variable_create(vb.shader, nir_var_shader_out, glsl_float_type(), "v");
   nir_variable *in = nir_variable_create(vb.shader, nir_var_shader_in, glsl_vec4_type(), "p");
   struct sgx_compile_options opts = {};
   struct sgx_varyings vary = {};
   struct sgx_shader vs = {};

   pos->data.location = VARYING_SLOT_POS;
   v->data.location = VARYING_SLOT_VAR0;
   in->data.location = VERT_ATTRIB_GENERIC0;
   nir_def *x = nir_load_var(&vb, in);
   nir_store_var(&vb, pos, x, 0xf);
   nir_store_var(&vb, v, nir_channel(&vb, x, 0), 0x1);
   opts.usse2 = true;
   opts.driver_consts = true;
   sgx_assign_varyings(vb.shader, true, &vary);
   ASSERT_EQ(vary.set_comps[0], 1u);
   ASSERT_EQ(sgx_compile(vb.shader, &opts, &vary, &vs), 0) << vs.log;
   EXPECT_EQ(vs.set_comps[0], 2u);
   EXPECT_EQ(vary.set_comps[0], 1u); /* the caller's layout as it was */
   sgx_shader_free(&vs);
   ralloc_free(vb.shader);
}

/*
 * A select (x < y ? x : y as bcsel, fcsel after the bool lowering) is
 * arithmetic on USSE2: the condition made 1.0 / 0.0 by a testmask, then
 * c * x + (1 - c) * y as a multiply and an fma. No select word is emitted.
 */
TEST_F(sgx2_operator_test, select_is_c_times_a_plus_one_minus_c_times_b)
{
   nir_def *x = nir_channel(&b, varying("x", VARYING_SLOT_VAR0), 0);
   nir_def *y = nir_channel(&b, varying("y", VARYING_SLOT_VAR1), 1);
   nir_def *m = nir_bcsel(&b, nir_flt(&b, x, y), x, y);
   color(nir_vec4(&b, m, m, m, m));
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();
   EXPECT_EQ(t.find("sel "), std::string::npos) << t;
   EXPECT_NE(t.find("testmask.fsub.lt"), std::string::npos) << t;
   EXPECT_EQ(t.find("testmask.fsub.ne"), std::string::npos) << t;
   EXPECT_NE(t.find("fma "), std::string::npos) << t;
}

/*
 * A vec3 varying then a vec2: the first set is iterated as four components,
 * so the second starts on a register pair (pa4). A DOUTI after one of three
 * registers lands a register early, on pa2 (sgx544-a31.md, "a fifth iterated
 * register").
 */
TEST_F(sgx2_operator_test, iterations_start_on_a_register_pair)
{
   nir_def *x = nir_load_var(&b, var(nir_var_shader_in, glsl_vec_type(3), "x", VARYING_SLOT_VAR0));
   nir_def *y = nir_load_var(&b, var(nir_var_shader_in, glsl_vec_type(2), "y", VARYING_SLOT_VAR1));
   color(nir_vec4(&b, nir_fmul(&b, nir_channel(&b, x, 0), nir_channel(&b, y, 0)),
                   nir_fmul(&b, nir_channel(&b, x, 1), nir_channel(&b, y, 1)),
                   nir_channel(&b, x, 2), nir_imm_float(&b, 1.0)));
   ASSERT_TRUE(compile()) << out.log;
   ASSERT_EQ(out.n_iters, 2u);
   EXPECT_EQ(out.iters[0].comps, 4u);
   EXPECT_EQ(out.iters[1].pa, 4u);
   EXPECT_EQ(out.iters[1].comps, 2u);
}

} /* namespace */
