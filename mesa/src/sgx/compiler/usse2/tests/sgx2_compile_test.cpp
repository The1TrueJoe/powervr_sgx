/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * The USSE2 backend (sgx2_compile.c): small shaders built with nir_builder,
 * compiled for the SGX544, and each word checked three ways:
 *  - it disassembles (sgx2_disasm_one);
 *  - its text assembles back to the same word (sgx2_isa_asm_line, then
 *    sgx2_isa_encode);
 *  - the program's text is the one expected.
 * A word is compared with a number only where usse2-isa.md quotes it from a
 * run on the hardware, with the quote beside it.
 */

#include <algorithm>
#include <sstream>
#include <map>
#include <regex>
#include <ctype.h>
#include <functional>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>
#include <gtest/gtest.h>

#include "compiler/glsl_types.h"
#include "nir.h"
#include "nir_builder.h"
#include "sgx2_isa.h"
#include "sgx_compiler.h"
extern "C" {
#include "sgx_priv.h"
}

namespace {

/* swizzles for nir_swizzle (C++ takes no address of a compound literal) */
const unsigned SWZ_WZYX[] = {3, 2, 1, 0};
const unsigned SWZ_YX[] = {1, 0};
const unsigned SWZ_YXZW[] = {1, 0, 2, 3};
const unsigned SWZ_YZWX[] = {1, 2, 3, 0};
const unsigned SWZ_ZWXY[] = {2, 3, 0, 1};
const unsigned SWZ_ZXW[] = {2, 0, 3};
const unsigned SWZ_ZXWY[] = {2, 0, 3, 1};

/* sizes for a disassembled word's text and an assembler error */
constexpr size_t TEXT_SIZE = 192;
constexpr size_t ERR_SIZE = 128;
/* the USSE2 temporary registers r0-r127 */
constexpr unsigned REGISTER_COUNT = 128;
/* the driver's group-vote constant buffer number (sgx_context.h's
 * SGX_K_GROUP) */
constexpr unsigned TEST_GROUP_K = 2044;

static std::vector<std::string> vertex_movi_hazards(const std::string &text);
static std::vector<std::string> ireg_deschedule_hazards(const std::string &text);

/* a test whose expected text names registers for another feature keeps the allocation it was
 * written for: no destination takes the pair of an operand its word reads last
 * (SGX_COMPILER_DEBUG2=noinplace; floor_fract and the tests before it show that rule), nor a dead
 * primary attribute (nopareuse) */
/* SGX2_TEST_CODE's .consts: a literal's record (sgx_const_map: k 0xffff, fmt 0x11) */
#define SIM_LITERAL_K 0xffffu
#define SIM_FMT_LITERAL 0x11u

#define PIN_REGISTERS() (extra_opts.debug2 |= SGX_DBG2_NO_INPLACE | SGX_DBG2_NO_PA_REUSE)
/* the same for a test written before dead primary attributes took values (s2_pa_reuse_scan) and
 * the late order (s2_schedule_late): SGX_COMPILER_DEBUG2=nopareuse */
#define NO_PA_REUSE() (extra_opts.debug2 |= SGX_DBG2_NO_PA_REUSE)
/* the color's tail as most tests pin it: the pack into pa0, then the move to o0. copyfold and packend
 * (default rules since superopt5) fold those two words into one; constant_color and
 * blend_disabled_unchanged pin the default form (TAIL_SO()) */
#define TEST_SO_TAIL_OFF (SGX_SO_PACK_END_FLAG | SGX_SO_COPY_FOLD_FLAG)
#define TAIL_SO() (extra_opts.so_off &= ~(uint64_t)TEST_SO_TAIL_OFF)
/* the form before the superoptimizer's rules (SGX_SO_DEFAULT_MASK), which the test pins */
#define NO_SO() (extra_opts.so_off = ~0ull)

#define INSTR_LINE_WORDS 8u
#define C01_H11_FIRST_DIGIT '4' /* h9_11's top bit is h11 */

/* whether a line of text() keeps the task from being descheduled after it: nosched, or h11 in
 * classes 0x01 (h9_11) and 0x03 */
static bool
line_is_held(const std::string &l)
{
   const size_t h = l.find("h9_11=");
   return l.find("nosched") != std::string::npos || l.find("h11=1") != std::string::npos ||
          (h != std::string::npos && l[h + strlen("h9_11=")] >= C01_H11_FIRST_DIGIT);
}

class sgx2_compile_test : public ::testing::Test {
 protected:
   /* options a test sets before compile() */
   struct sgx_compile_options extra_opts = {};
   /* a change to the layout sgx_assign_varyings made, before compile() compiles to it (the
    * driver's own layout: sgx_program.c assign_varyings_pass) */
   std::function<void(struct sgx_varyings *)> vary_edit;

   sgx2_compile_test()
   {
      extra_opts.so_off = TEST_SO_TAIL_OFF;
      glsl_type_singleton_init_or_ref();
      b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, sgx_nir_options(), "test");
   }

   ~sgx2_compile_test()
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

   nir_variable *varying(const char *name, unsigned comps, int location)
   {
      return var(nir_var_shader_in, glsl_vec_type(comps), name, location);
   }

   void color(nir_def *v)
   {
      nir_variable *col =
         var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor", FRAG_RESULT_COLOR);
      nir_store_var(&b, col, v, 0xf);
   }

   /* glmark2's ideas-logo-shadow.frag (the NIR the tablet log shows) */
   void ideas_logo_shadow();
   uint32_t ideas_xform_bits[4] = {};

   /* the program's internal-register writes (a movi's or a four-lane word's) that are the last
    * word of an instruction line, and those of them after a word that is not held, which the
    * tablet loses (s2_movi_gaps). A vertex program runs after the driver's phas.i */
   struct line_ends {
      unsigned writes, unheld;
   };

   struct line_ends line_ends()
   {
      struct line_ends n = {};
      const unsigned start = b.shader->info.stage == MESA_SHADER_VERTEX ? 1 : 0;
      std::string before;
      for (unsigned i = 0; i < out.n_code; i++) {
         char t[TEXT_SIZE];
         if (!sgx2_disasm_one(out.code[i], SGX2_ISA_CORE_SGX544, t, sizeof(t)))
            continue;
         const std::string l = t;
         const size_t sp = l.find(' ');
         if ((start + i) % INSTR_LINE_WORDS == INSTR_LINE_WORDS - 1 && sp != std::string::npos &&
             (l.find("movi i") != std::string::npos ||
              l.compare(sp, strlen(" r120,"), " r120,") == 0 ||
              l.compare(sp, strlen(" r122,"), " r122,") == 0 ||
              l.compare(sp, strlen(" r124,"), " r124,") == 0)) {
            n.writes++;
            n.unheld += !line_is_held(before);
         }
         before = l;
      }
      return n;
   }

   bool compile()
   {
      struct sgx_compile_options opts = extra_opts;
      struct sgx_varyings vary = {};

      opts.usse2 = true;
      opts.driver_consts = true;
      opts.verbose = getenv("SGX2_TEST_VERBOSE") != NULL;
      sgx_assign_varyings(b.shader, b.shader->info.stage == MESA_SHADER_VERTEX, &vary);
      if (vary_edit)
         vary_edit(&vary);
      compiled = true;
      const bool ok = sgx_compile(b.shader, &opts, &vary, &out) == 0;
      if (ok && !(opts.debug & SGX_DBG_NO_MOVI_GAP)) {
         EXPECT_EQ(line_ends().unheld, 0u) << text();
      }
      /* every pixel program keeps the internal values over words that are not descheduled after
       * (s2_ireg_nosched; SGX_COMPILER_DEBUG2=noiregnosched left as it was) */
      if (ok && b.shader->info.stage == MESA_SHADER_FRAGMENT &&
          !((opts.debug2 | sgx_debug2_env()) & SGX_DBG2_NO_IREG_NOSCHED)) {
         for (const std::string &h : ireg_deschedule_hazards(text()))
            ADD_FAILURE() << "DESCHEDULE " << h << "\n" << text();
      }
      /* SGX2_TEST_CODE=FILE: the words, "hi lo" a line, for tools/usc/usse_sim.py */
      if (ok && getenv("SGX2_TEST_CODE")) {
         FILE *f = fopen(getenv("SGX2_TEST_CODE"), "w");
         for (unsigned i = 0; f && i < out.n_code; i++)
            fprintf(f, "%08x %08x\n", (unsigned)(out.code[i] >> 32), (unsigned)out.code[i]);
         if (f)
            fclose(f);
         /* and FILE.consts, the constant map (absolute sa: base 0), the secondary's values as
          * literals */
         std::string cpath = std::string(getenv("SGX2_TEST_CODE")) + ".consts";
         f = fopen(cpath.c_str(), "w");
         if (f) {
            fprintf(f, "base 0\n");
            for (unsigned i = 0; i < out.n_consts; i++)
               if (out.consts[i].slot != SGX_SLOT_NONE)
                  fprintf(f, "%u %u %u %u\n", out.consts[i].k, out.sa_base + out.consts[i].slot,
                          out.consts[i].fmt, out.consts[i].value);
            for (unsigned i = 0; i < out.n_sec_sa; i++)
               fprintf(f, "%u %u %u %u\n", SIM_LITERAL_K, out.sec_sa_reg[i], SIM_FMT_LITERAL,
                       out.sec_sa[i]);
            fclose(f);
         }
      }
      return ok;
   }

   /* the program, one instruction a line; every word must disassemble and
    * assemble back to itself */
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
         s += t;
         s += '\n';
      }
      return s;
   }

   /* native-integer goldens: two vec4 attributes a and b (pa0-3 and pa4-7,
    * raw 32-bit words), the scalar op on their first components stored raw
    * to gl_Position.x (o0) with no conversion or pack */
   nir_variable *int_a, *int_b;

   void int_begin()
   {
      extra_opts.native_integers = true;
      start_vertex();
      int_a = var(nir_var_shader_in, glsl_vec4_type(), "a", VERT_ATTRIB_GENERIC0);
      int_b = var(nir_var_shader_in, glsl_vec4_type(), "b", VERT_ATTRIB_GENERIC1);
      (void)var(nir_var_shader_out, glsl_vec4_type(), "gl_Position",
                VARYING_SLOT_POS);
   }

   nir_def *int_x()
   {
      return nir_channel(&b, nir_load_var(&b, int_a), 0);
   }

   nir_def *int_y()
   {
      return nir_channel(&b, nir_load_var(&b, int_b), 0);
   }

   void int_store(nir_def *r)
   {
      nir_store_output(&b, r, nir_imm_int(&b, 0),
                       .base = 0, .range = 1, .write_mask = 0x1, .component = 0,
                       .src_type = nir_type_int32,
                       .io_semantics = {.location = VARYING_SLOT_POS, .num_slots = 1});
   }

   void expect_text(const char *expected)
   {
      PIN_REGISTERS();
      ASSERT_TRUE(compile()) << out.log;
      std::string t = text();
      EXPECT_EQ(t, std::string(expected));
      if (b.shader->info.stage == MESA_SHADER_VERTEX) {
         for (const std::string &h : vertex_movi_hazards(t))
            ADD_FAILURE() << h << "\n" << t;
      }
   }

   /* the options the gallium driver compiles a pixel program for the SGX544 with: literals and
    * uniform-only values in the draw's secondary, a solid color packed here */
   void driver_options()
   {
      extra_opts.uniform_immediates = true;
      extra_opts.cheap_color = true;
      extra_opts.pds_sample_merge = true;
      extra_opts.sec_sa = extra_opts.hoist_uniforms = true;
      extra_opts.spill = true;
   }

   void level_read(bool mip_linear, bool mag_half);
   void npot_wrap_reads(bool derivatives);
   nir_scalar npot_wrap_folded(const struct sgx_npot_wrap &nw, float s, float t, float lod, bool mip);
   nir_scalar npot_wrap_quad_folded(const struct sgx_npot_wrap &nw, float s, float t, float lod, bool mip,
                                    const float dx[2], const float dy[2], int taken, bool *decided);

   /* a new pixel program, the last one freed (a test that compiles several) */
   void start_fragment()
   {
      if (compiled)
         sgx_shader_free(&out);
      compiled = false;
      out = {};
      ralloc_free(b.shader);
      b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, sgx_nir_options(), "test");
   }

   void start_vertex()
   {
      ralloc_free(b.shader);
      b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, sgx_nir_options(), "test");
   }

   /* n f32 records, uniform components k0.. in slots slot0.. */
   void expect_consts(unsigned k0, unsigned slot0, unsigned n)
   {
      ASSERT_EQ(out.n_consts, n);
      for (unsigned i = 0; i < n; i++) {
         EXPECT_EQ(out.consts[i].k, k0 + i);
         EXPECT_EQ(out.consts[i].slot, slot0 + i);
         EXPECT_EQ(out.consts[i].shift, 0u);
         EXPECT_EQ(out.consts[i].fmt, 1u); /* f32 */
      }
      EXPECT_EQ(out.sa_slots, slot0 + n);
   }

   uint64_t word(uint32_t lo, uint32_t hi)
   {
      return (uint64_t)hi << 32 | lo;
   }

   nir_builder b = {};
   struct sgx_shader out = {};
   bool compiled = false;
};

/*
 * The color pack to o0 in the target's BGRA8888 byte order, lanes (z, y,
 * x, w). Its high word and the pa form are sgx544-a31.md "Sixteenth round"'s
 * pack, a01d0082 40800c3d, which stored the right color from pa0-pa3. The r
 * form clears the two source bank bits (l29, l31) as usse2-isa.md "0x08:
 * conversions and the color pack"'s run on hardware did: 001d8002 40800c3d
 * in lane order (x, y, z, w), o0 = 0x004080ff from r0-r3. The pack now goes
 * to pa0 (high word 40800c3e) and the move to o0 ends the program.
 */
constexpr uint32_t PCK_PA0_HI = 0x40800c3e;
/* the same pack into o0 with h18, which ends the program there (packend) */
constexpr uint32_t PCK_O0_END_HI = 0x40840c3d;
constexpr uint32_t PCK_R0_R2_BGRA_LO = 0x001d0082;

/* the program's first word; the body's last instruction (the move to o0, or
 * the blend epilogue's sop2) ends it */
const char *const START = "fa440700\n";

std::string
program(const std::string &body)
{
   return START + body;
}

/* A word's base op from a disassembled line, or empty for a blank or comment line. */
static std::string
op_of(const std::string &line)
{
   size_t i = line.find_first_not_of(" \t");
   if (i == std::string::npos || line[i] == '#')
      return "";
   if (line[i] == '(') {
      size_t j = line.find(')', i);
      if (j == std::string::npos)
         return "";
      i = line.find_first_not_of(" \t", j + 1);
      if (i == std::string::npos)
         return "";
   }
   size_t e = line.find_first_of(" \t", i);
   std::string op = line.substr(i, e == std::string::npos ? e : e - i);
   size_t dot = op.find('.');
   return dot == std::string::npos ? op : op.substr(0, dot);
}

/* whether the line is a class 0x08 movi into an internal register i<n> */
static bool
is_movi_line(const std::string &line, unsigned *ireg)
{
   if (op_of(line) != "movi")
      return false;
   size_t p = line.find("movi") + 4;
   while (p < line.size() && isspace((unsigned char)line[p]))
      p++;
   if (p >= line.size() || line[p] != 'i')
      return false;
   p++;
   if (p >= line.size() || !isdigit((unsigned char)line[p]))
      return false;
   unsigned n = 0;
   while (p < line.size() && isdigit((unsigned char)line[p]))
      n = n * 10 + (line[p++] - '0');
   *ireg = n;
   return true;
}

/* whether the line's source operands read internal register i<n> (as i<n>, or the
 * pair-numbered alias r(120 + 2n) of the four-lane and fmad4 forms) */
static bool
reads_internal(const std::string &line, unsigned n)
{
   std::string s = line;
   size_t bracket = s.find('[');
   if (bracket != std::string::npos)
      s = s.substr(0, bracket);
   size_t comma = s.find(',');
   if (comma == std::string::npos)
      return false;
   std::string sources = s.substr(comma + 1);
   char ibuf[16], rbuf[16];
   snprintf(ibuf, sizeof(ibuf), "i%u", n);
   snprintf(rbuf, sizeof(rbuf), "r%u", 120 + 2 * n);
   auto has_token = [&](const char *tok) {
      std::string t = tok;
      size_t p = 0;
      while ((p = sources.find(t, p)) != std::string::npos) {
         bool before = p == 0 || !(isalnum((unsigned char)sources[p - 1]) || sources[p - 1] == '_');
         size_t e = p + t.size();
         bool after = e >= sources.size() ||
                      !(isalnum((unsigned char)sources[e]) || sources[e] == '_');
         if (before && after)
            return true;
         p = e;
      }
      return false;
   };
   return has_token(ibuf) || has_token(rbuf);
}

/*
 * Static checker for the vertex movi hazard (usse2-isa.md "The dot products on hardware"):
 * a class 0x08 movi into an internal register that directly follows an ALU word is unreliable
 * on the tablet, and its reader must come right after it. A run of movis stages values for
 * one reader (fmad4's B and C), so the reader must follow the run and read each register the
 * run wrote. Returns one description per hazard; empty for a clean program.
 */
static std::vector<std::string>
vertex_movi_hazards(const std::string &text)
{
   std::vector<std::string> lines;
   for (size_t at = 0; at <= text.size();) {
      size_t nl = text.find('\n', at);
      lines.push_back(text.substr(at, nl == std::string::npos ? std::string::npos : nl - at));
      if (nl == std::string::npos)
         break;
      at = nl + 1;
   }
   std::vector<std::string> hazards;
   std::string prev_op;
   for (size_t k = 0; k < lines.size();) {
      std::string op = op_of(lines[k]);
      if (op.empty()) {
         k++;
         continue;
      }
      unsigned n = 0;
      if (!is_movi_line(lines[k], &n)) {
         prev_op = op;
         k++;
         continue;
      }
      std::vector<unsigned> regs = {n};
      if (!prev_op.empty() && prev_op != "nop" && prev_op != "movi" &&
          prev_op != "br" && prev_op != "ba" && prev_op != "lapc" &&
          prev_op != "fa440700") {
         hazards.push_back("word " + std::to_string(k) + ": movi i" + std::to_string(n) +
                           " directly follows " + prev_op);
      }
      size_t j = k + 1;
      while (j < lines.size()) {
         if (op_of(lines[j]).empty()) {
            j++;
            continue;
         }
         unsigned n2 = 0;
         if (!is_movi_line(lines[j], &n2))
            break;
         regs.push_back(n2);
         j++;
      }
      if (j >= lines.size()) {
         for (unsigned r : regs)
            hazards.push_back("word " + std::to_string(k) + ": movi i" + std::to_string(r) +
                              " has no reader after it");
      } else {
         for (unsigned r : regs) {
            if (!reads_internal(lines[j], r))
               hazards.push_back("word " + std::to_string(k) + ": movi i" + std::to_string(r) +
                                 "'s reader does not come right after it (" + lines[j] + ")");
         }
      }
      prev_op = "movi";
      k = j;
   }
   return hazards;
}

/*
 * The deschedule hazard (tools/usc/usse_sim.py ireg_deschedule_hazards): the internal registers
 * do not survive a deschedule, and the task may be descheduled after any word without a nosched
 * bit, so every word from one that writes an internal register up to the last word reading that
 * value (a movi's run excepted) must carry one: "nosched", h11 in class 0x03, h9_11's top bit in
 * class 0x01. Returns one description per word over a life without it.
 */
#define IREG_PAIR_FIRST_REG 120u
#define IREG_COUNT 4u
#define IREG_C01_H11_FLAG 4u

static bool
ireg_has_nosched(const std::string &line)
{
   const size_t br = line.find('[');
   const std::string f = br == std::string::npos ? "" : line.substr(br);
   if (f.find("nosched") != std::string::npos || f.find("h11=1") != std::string::npos)
      return true;
   const size_t at = f.find("h9_11=");
   return at != std::string::npos && (strtoul(f.c_str() + at + 6, NULL, 10) & IREG_C01_H11_FLAG);
}

/* the internal register a word writes (a movi's, a four-lane or class 0x03 word's r120 + 2n), or -1 */
static int
ireg_written(const std::string &line)
{
   unsigned n = 0;
   if (is_movi_line(line, &n))
      return (int)n;
   const std::string op = op_of(line);
   const size_t sp = line.find(' ');
   unsigned r = 0;
   if (sp == std::string::npos || sscanf(line.c_str() + sp, " r%u", &r) != 1 ||
       r < IREG_PAIR_FIRST_REG || (r - IREG_PAIR_FIRST_REG) / 2 >= IREG_COUNT)
      return -1;
   const bool four = (op == "fmul" || op == "fadd" || op == "fsub" || op == "fmax" || op == "fmin") &&
                     (line.find("h9_11=3") != std::string::npos ||
                      line.find("h9_11=7") != std::string::npos);
   if (four || op == "fmad4" || op == "fmul4" || op == "fadd4")
      return (int)((r - IREG_PAIR_FIRST_REG) / 2);
   return -1;
}

static std::vector<std::string>
ireg_deschedule_hazards(const std::string &text)
{
   std::vector<std::string> lines;
   for (size_t at = 0; at < text.size();) {
      size_t nl = text.find('\n', at);
      std::string l = text.substr(at, nl == std::string::npos ? std::string::npos : nl - at);
      if (!op_of(l).empty())
         lines.push_back(l);
      if (nl == std::string::npos)
         break;
      at = nl + 1;
   }
   std::vector<std::string> hazards;
   for (size_t a = 0; a < lines.size(); a++) {
      const int n = ireg_written(lines[a]);
      if (n < 0)
         continue;
      size_t last = a;
      for (size_t b = a + 1; b < lines.size(); b++) {
         if (reads_internal(lines[b], (unsigned)n))
            last = b;
         if (ireg_written(lines[b]) == n)
            break;
      }
      for (size_t c = a; c < last; c++) {
         const std::string op = op_of(lines[c]);
         if (op == "movi" || op == "fa440700" || ireg_has_nosched(lines[c]))
            continue;
         hazards.push_back("word " + std::to_string(c) + ": " + op + " without nosched while i" +
                           std::to_string(n) + " (word " + std::to_string(a) + ") is still to be read");
      }
   }
   return hazards;
}

/* the static checker itself: clean, after an ALU word, reader not next, and a staged pair */
TEST_F(sgx2_compile_test, vertex_movi_hazard_checker)
{
   EXPECT_TRUE(vertex_movi_hazards(
      "nop\nmovi i0, r0.xyzw, r2\nfdp4 r4.x, r0.xyzw, i0.xyzw\n").empty());
   EXPECT_FALSE(vertex_movi_hazards(
      "fma r0, r1, r2, r3\nmovi i0, r0.xyzw, r2\nfdp4 r4.x, r0.xyzw, i0.xyzw\n").empty());
   EXPECT_FALSE(vertex_movi_hazards(
      "nop\nmovi i0, r0.xyzw, r2\nnop\nfdp4 r4.x, r0.xyzw, i0.xyzw\n").empty());
   EXPECT_TRUE(vertex_movi_hazards(
      "movi i0, r0.xyzw, r2\nmovi i1, r0.xxxx, r0\n"
      "fmad4 r4, r0.p4, i0.p4, i1.p4\n").empty());
}

TEST_F(sgx2_compile_test, constant_color)
{
   TAIL_SO();
   color(nir_imm_vec4(&b, 1.0, 0.5, 0.25, 1.0));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), program(
      "limm r0, #1065353216 [skipinv]\n"
      "limm r1, #1056964608 [skipinv]\n"
      "limm r2, #1048576000 [skipinv]\n"
      "limm r3, #1065353216 [skipinv]\n"
      "pck o0, r0.zyxw, r2 [end]\n"
   ));
   EXPECT_EQ(out.code[out.n_code - 1], word(PCK_R0_R2_BGRA_LO, PCK_O0_END_HI));
   EXPECT_EQ(out.n_temps, 4u);
}

/* A target of 32-bit words (R32UI, a plane of RGBA32I, ...): output 0's x is the word the driver
 * packed (rt_packed), handed to o0 by one move where an 8888 color takes four values and a pack */
TEST_F(sgx2_compile_test, packed_word_color)
{
   extra_opts.rt_packed = 1;
   extra_opts.native_integers = true;
   nir_variable *col =
      var(nir_var_shader_out, glsl_uint_type(), "out0", FRAG_RESULT_DATA0);
   nir_store_var(&b, col, nir_imm_int(&b, 0x12345678), 0x1);
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), program(
      "limm pa0, #305419896 [skipinv]\n"
      "or o0, pa0, #0 [skipinv end_guess]\n"
   ));
}

static struct sgx2_blend
blend_opts(uint8_t rgb_func, uint8_t rgb_src, uint8_t rgb_dst,
           uint8_t alpha_func, uint8_t alpha_src, uint8_t alpha_dst,
           uint32_t color = 0)
{
   return (struct sgx2_blend){
      .enable = true,
      .rgb_func = rgb_func,
      .alpha_func = alpha_func,
      .rgb_src = rgb_src,
      .rgb_dst = rgb_dst,
      .alpha_src = alpha_src,
      .alpha_dst = alpha_dst,
      .color = color,
   };
}

/* the constant-color body's four limms and pack, with the pack into pa0
 * for a blended draw */
static std::string
blend_body(const std::string &tail)
{
   return std::string(START) +
      "limm r0, #1065353216 [skipinv]\n"
      "limm r1, #1056964608 [skipinv]\n"
      "limm r2, #1048576000 [skipinv]\n"
      "limm r3, #1065353216 [skipinv]\n"
      "pck pa0, r0.zyxw, r2\n" +
      tail;
}

/* blend disabled: the program ends on its output pack (packend) */
TEST_F(sgx2_compile_test, blend_disabled_unchanged)
{
   TAIL_SO();
   color(nir_imm_vec4(&b, 1.0, 0.5, 0.25, 1.0));
   extra_opts.blend.enable = false;
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), program(
      "limm r0, #1065353216 [skipinv]\n"
      "limm r1, #1056964608 [skipinv]\n"
      "limm r2, #1048576000 [skipinv]\n"
      "limm r3, #1065353216 [skipinv]\n"
      "pck o0, r0.zyxw, r2 [end]\n"
   ));
}

/* SRC_ALPHA / ONE_MINUS_SRC_ALPHA, ADD */
TEST_F(sgx2_compile_test, blend_src_alpha_one_minus_src_alpha)
{
   color(nir_imm_vec4(&b, 1.0, 0.5, 0.25, 1.0));
   extra_opts.blend = blend_opts(SGX2_BLEND_FUNC_ADD,
                                 SGX2_BLEND_FACTOR_SRC_ALPHA,
                                 SGX2_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                                 SGX2_BLEND_FUNC_ADD,
                                 SGX2_BLEND_FACTOR_SRC_ALPHA,
                                 SGX2_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA);
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), blend_body(
      "sop2 o0, pa0, o0 [skipinv end_guess c1=s1a c2=1-s1a a1=s1a a2=1-s1a]\n"));
}

/* ONE / ONE, ADD */
TEST_F(sgx2_compile_test, blend_one_one)
{
   color(nir_imm_vec4(&b, 1.0, 0.5, 0.25, 1.0));
   extra_opts.blend = blend_opts(SGX2_BLEND_FUNC_ADD,
                                 SGX2_BLEND_FACTOR_ONE, SGX2_BLEND_FACTOR_ONE,
                                 SGX2_BLEND_FUNC_ADD,
                                 SGX2_BLEND_FACTOR_ONE, SGX2_BLEND_FACTOR_ONE);
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), blend_body(
      "sop2 o0, pa0, o0 [skipinv end_guess c1=one c2=one a1=one a2=one]\n"));
}

/* ONE / ONE, FUNC_SUBTRACT */
TEST_F(sgx2_compile_test, blend_subtract)
{
   color(nir_imm_vec4(&b, 1.0, 0.5, 0.25, 1.0));
   extra_opts.blend = blend_opts(SGX2_BLEND_FUNC_SUBTRACT,
                                 SGX2_BLEND_FACTOR_ONE, SGX2_BLEND_FACTOR_ONE,
                                 SGX2_BLEND_FUNC_SUBTRACT,
                                 SGX2_BLEND_FACTOR_ONE, SGX2_BLEND_FACTOR_ONE);
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), blend_body(
      "sop2 o0, pa0, o0 [skipinv end_guess c1=one c2=one cop=sub a1=one a2=one aop=sub]\n"));
}

/* ONE / ONE, FUNC_REVERSE_SUBTRACT: the operands trade places */
TEST_F(sgx2_compile_test, blend_reverse_subtract)
{
   color(nir_imm_vec4(&b, 1.0, 0.5, 0.25, 1.0));
   extra_opts.blend = blend_opts(SGX2_BLEND_FUNC_REVERSE_SUBTRACT,
                                 SGX2_BLEND_FACTOR_ONE, SGX2_BLEND_FACTOR_ONE,
                                 SGX2_BLEND_FUNC_REVERSE_SUBTRACT,
                                 SGX2_BLEND_FACTOR_ONE, SGX2_BLEND_FACTOR_ONE);
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), blend_body(
      "sop2 o0, o0, pa0 [skipinv end_guess c1=one c2=one cop=sub a1=one a2=one aop=sub]\n"));
}

/* SRC_ALPHA / ONE_MINUS_SRC_ALPHA, FUNC_REVERSE_SUBTRACT: with the operands traded the
 * destination factor goes with the tile in s1 and the source factor with the color in s2
 * (o0 * (1 - pa0.a) - pa0 * pa0.a) */
TEST_F(sgx2_compile_test, blend_reverse_subtract_two_factors)
{
   color(nir_imm_vec4(&b, 1.0, 0.5, 0.25, 1.0));
   extra_opts.blend = blend_opts(SGX2_BLEND_FUNC_REVERSE_SUBTRACT,
                                 SGX2_BLEND_FACTOR_SRC_ALPHA,
                                 SGX2_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                                 SGX2_BLEND_FUNC_REVERSE_SUBTRACT,
                                 SGX2_BLEND_FACTOR_ZERO, SGX2_BLEND_FACTOR_DST_ALPHA);
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), blend_body(
      "sop2 o0, o0, pa0 [skipinv end_guess c1=1-s2a c2=s2a cop=sub a1=s1a a2=zero aop=sub]\n"));
}

/* separate RGB and alpha factors */
TEST_F(sgx2_compile_test, blend_separate_factors)
{
   color(nir_imm_vec4(&b, 1.0, 0.5, 0.25, 1.0));
   extra_opts.blend = blend_opts(SGX2_BLEND_FUNC_ADD,
                                 SGX2_BLEND_FACTOR_SRC_ALPHA,
                                 SGX2_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                                 SGX2_BLEND_FUNC_ADD,
                                 SGX2_BLEND_FACTOR_ONE, SGX2_BLEND_FACTOR_ZERO);
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), blend_body(
      "sop2 o0, pa0, o0 [skipinv end_guess c1=s1a c2=1-s1a a1=one a2=zero]\n"));
}

/* SRC_ALPHA_SATURATE's color selector is asat, its alpha factor is one */
TEST_F(sgx2_compile_test, blend_saturate)
{
   color(nir_imm_vec4(&b, 1.0, 0.5, 0.25, 1.0));
   extra_opts.blend = blend_opts(SGX2_BLEND_FUNC_ADD,
                                 SGX2_BLEND_FACTOR_SRC_ALPHA_SATURATE,
                                 SGX2_BLEND_FACTOR_ONE,
                                 SGX2_BLEND_FUNC_ADD,
                                 SGX2_BLEND_FACTOR_ONE, SGX2_BLEND_FACTOR_ZERO);
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), blend_body(
      "sop2 o0, pa0, o0 [skipinv end_guess c1=asat c2=one a1=one a2=zero]\n"));
}

/* CONSTANT_COLOR / ZERO: the blend color is an immediate in r2 and the
 * factors are multiplied out with sopwm before the final sop2 */
TEST_F(sgx2_compile_test, blend_constant_color_zero)
{
   color(nir_imm_vec4(&b, 1.0, 0.5, 0.25, 1.0));
   extra_opts.blend = blend_opts(SGX2_BLEND_FUNC_ADD,
                                 SGX2_BLEND_FACTOR_CONST_COLOR,
                                 SGX2_BLEND_FACTOR_ZERO,
                                 SGX2_BLEND_FUNC_ADD,
                                 SGX2_BLEND_FACTOR_ONE, SGX2_BLEND_FACTOR_ZERO,
                                 0xff4080bfu);
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), blend_body(
      "limm r2, #4282417343 [skipinv]\n"
      "sopwm r0, pa0, r2 [skipinv c1=s2 c2=zero]\n"
      "sopwm r1, pa0, o0 [skipinv c1=zero c2=zero]\n"
      "sopwm r0, pa0, pa0 [skipinv mask=8 c1=one c2=zero]\n"
      "sopwm r1, pa0, o0 [skipinv mask=8 c1=zero c2=zero]\n"
      "sop2 o0, r0, r1 [skipinv end_guess c1=one c2=one a1=one a2=one]\n"));
}

/* what a logic op's epilogue leaves in o0, its bitwise instructions run over registers that start as
 * pa0 = color and o0 = tile; ended says whether its last one, and no other, ends the program */
static uint32_t
run_logicop(const std::string &tail, uint32_t color, uint32_t tile, bool *ended)
{
   std::map<std::string, uint32_t> r = {{"pa0", color}, {"o0", tile}};
   std::istringstream lines(tail);
   std::string line;
   unsigned ends = 0;
   bool last_ends = false;

   while (std::getline(lines, line)) {
      std::string opc, d, a, b;
      std::istringstream w(line.substr(0, line.find('[')));

      w >> opc >> d >> a >> b;
      auto value = [&](std::string o) {
         if (!o.empty() && o.back() == ',')
            o.pop_back();
         if (!o.empty() && o[0] == '#')
            return (uint32_t)std::stoll(o.substr(1), nullptr, 0);
         EXPECT_TRUE(r.count(o)) << o << " read before it is written: " << line;
         return r[o];
      };
      d.pop_back();
      last_ends = line.find("end_guess") != std::string::npos;
      ends += last_ends;
      if (opc == "limm") {
         r[d] = value(a);
         continue;
      }
      const bool inv = opc.size() > 4 && opc.substr(opc.size() - 4) == ".inv";
      const uint32_t x = value(a), y = inv ? ~value(b) : value(b);

      opc = opc.substr(0, opc.find('.'));
      EXPECT_TRUE(opc == "and" || opc == "or" || opc == "xor") << line;
      r[d] = opc == "and" ? x & y : opc == "or" ? x | y : x ^ y;
   }
   *ended = last_ends && ends == 1;
   return r["o0"];
}

/* glLogicOp: each op's number is its truth table over the color's 1100 and the tile's 1010, and a
 * color mask keeps the tile's bytes */
TEST_F(sgx2_compile_test, logicop_truth_tables)
{
   const uint32_t src = 0xcccccccc, dst = 0xaaaaaaaa;
   static const struct {
      uint8_t keep;
      uint32_t kept;
   } masks[] = {
      {0, 0},
      {SGX2_BLEND_KEEP_A_FLAG, 0xff000000},
      {SGX2_BLEND_KEEP_B_FLAG | SGX2_BLEND_KEEP_R_FLAG, 0x00ff00ff},
   };
   color(nir_imm_vec4(&b, 1.0, 0.5, 0.25, 1.0));
   nir_shader *base = b.shader;

   for (unsigned op = 0; op < 16; op++) {
      for (const auto &m : masks) {
         b.shader = nir_shader_clone(NULL, base);
         extra_opts.blend = {};
         extra_opts.blend.enable = true;
         extra_opts.blend.logicop = op + SGX2_LOGICOP_BIAS;
         extra_opts.blend.keep = m.keep;
         ASSERT_TRUE(compile()) << out.log;
         const std::string t = text(), head = blend_body("");
         ASSERT_EQ(t.substr(0, head.size()), head);
         bool ended = false;
         const uint32_t got = run_logicop(t.substr(head.size()), src, dst, &ended);

         EXPECT_EQ(got, ((op * 0x11111111u) & ~m.kept) | (dst & m.kept))
            << "op " << op << " keep " << (unsigned)m.keep << "\n" << t;
         EXPECT_TRUE(ended) << t;
         ralloc_free(b.shader);
      }
   }
   b.shader = base;
}

/* the polygon stipple's bit of every pixel, past the pattern's size too: rows with no likeness, rows
 * of period 4, and one row everywhere */
TEST_F(sgx2_compile_test, stipple_bits)
{
   uint32_t rows[3][SGX_STIPPLE_SIZE];

   for (unsigned y = 0; y < SGX_STIPPLE_SIZE; y++) {
      rows[0][y] = (y + 1) * 0x9e3779b1u;
      rows[1][y] = (y % 4 + 1) * 0x9e3779b1u;
      rows[2][y] = 0xf0f0a5c3u;
   }
   b.constant_fold_alu = true;
   for (unsigned p = 0; p < 3; p++) {
      unsigned wrong = 0;

      for (unsigned i = 0; i < 2 * SGX_STIPPLE_SIZE; i++) {
         for (unsigned j = 0; j < 2 * SGX_STIPPLE_SIZE; j++) {
            /* the first pixels, then the last ones of a 4096 target */
            const unsigned y = i < SGX_STIPPLE_SIZE ? i : 4096 - 2 * SGX_STIPPLE_SIZE + i;
            const unsigned x = j < SGX_STIPPLE_SIZE ? j : 4096 - 2 * SGX_STIPPLE_SIZE + j;
            nir_def *bit = sgx_stipple_bit(&b, nir_imm_float(&b, x + 0.5f),
                                           nir_imm_float(&b, y + 0.5f), rows[p]);

            ASSERT_TRUE(nir_def_is_const(bit));
            wrong += nir_scalar_as_bool(nir_get_scalar(bit, 0)) !=
                     (bool)(rows[p][y % SGX_STIPPLE_SIZE] >> (31 - x % SGX_STIPPLE_SIZE) & 1);
         }
      }
      EXPECT_EQ(wrong, 0u) << "pattern " << p;
   }
   b.constant_fold_alu = false;
}

/* a wrapped texel position of c (in texels) as the GL's rules have it: the texel NEAREST reads */
static int
wrapped_texel(int i, int size, uint8_t wrap)
{
   const int period = 2 * size, m = ((i % period) + period) % period;

   if (wrap == SGX_SLICE_WRAP_REPEAT)
      return ((i % size) + size) % size;
   if (wrap == SGX_SLICE_WRAP_MIRROR)
      return m < size ? m : period - 1 - m;
   return std::min(std::max(i, 0), size - 1);
}

/* the slice atlas's coordinates: at each texel's center from one size below the texture to two past
 * it, for each wrap and filter, the tile and the texel in it are the ones GL's wrap names, and half
 * way between two slices each has half the weight */
TEST_F(sgx2_compile_test, slice_coordinates)
{
   static const uint16_t sizes[][5] = {{5, 3, 7, 3, 3}, {4, 8, 1, 1, 1}, {16, 2, 4, 2, 2}};
   unsigned wrong = 0;

   b.constant_fold_alu = true;
   for (const auto &z : sizes) {
      for (uint8_t wrap = SGX_SLICE_WRAP_CLAMP; wrap <= SGX_SLICE_WRAP_MIRROR; wrap++) {
         for (int axis = 0; axis < 3; axis++) {
            for (int i = -z[axis]; i < 3 * z[axis]; i++) {
               for (int mode = 0; mode < 3; mode++) {
                  /* NEAREST, LINEAR at the center, LINEAR half a slice on */
                  struct sgx_slices s = {};
                  float c[3];
                  int want[3];

                  for (int a = 0; a < 3; a++) {
                     const int t = a == axis ? i : 0;

                     s.size[a] = z[a];
                     s.wrap[a] = wrap;
                     c[a] = (t + 0.5f + (a == 2 && mode == 2 ? 0.5f : 0.0f)) / z[a];
                     want[a] = wrapped_texel(t, z[a], wrap);
                  }
                  s.cols = z[3];
                  s.rows = z[4];
                  s.linear = mode != 0;
                  nir_def *at[2] = {}, *weight = NULL;
                  const bool two =
                     sgx_slice_coords(&b, nir_imm_vec3(&b, c[0], c[1], c[2]), &s, NULL, NULL, at,
                                      &weight);

                  EXPECT_EQ(two, s.linear && z[2] > 1);
                  float total = 0.0f, mine = 0.0f, next = 0.0f;
                  const int after = wrapped_texel((axis == 2 ? i : 0) + 1, z[2], wrap);

                  for (int k = 0; k < (two ? 2 : 1); k++) {
                     ASSERT_TRUE(nir_def_is_const(at[k]));
                     const float w = !two ? 1.0f
                                          : k ? nir_scalar_as_float(nir_get_scalar(weight, 0))
                                              : 1.0f - nir_scalar_as_float(nir_get_scalar(weight, 0));
                     /* (the image's sides as the sampler words give them, padded to powers of two
                      * since 7efb364f2; this test predates it) */
                     const float x = nir_scalar_as_float(nir_get_scalar(at[k], 0)) * sgx_slices_image_w(&s);
                     const float y = nir_scalar_as_float(nir_get_scalar(at[k], 1)) * sgx_slices_image_h(&s);
                     const int col = (int)floorf(x / (z[0] + 2)), row = (int)floorf(y / (z[1] + 2));
                     const int slice = row * s.cols + col;

                     total += w;
                     if (slice == want[2])
                        mine += w;
                     if (slice == after)
                        next += w;
                     wrong += fabsf(x - col * (z[0] + 2) - 1.0f - (want[0] + 0.5f)) > 1e-2f ||
                              fabsf(y - row * (z[1] + 2) - 1.0f - (want[1] + 0.5f)) > 1e-2f ||
                              slice < 0 || slice >= z[2];
                  }
                  if (mode == 2 && want[2] != after && z[2] > 1)
                     wrong += fabsf(mine - 0.5f) > 1e-2f || fabsf(next - 0.5f) > 1e-2f;
                  else if (mode != 2)
                     wrong += fabsf(mine - 1.0f) > 1e-2f;
                  wrong += fabsf(total - 1.0f) > 1e-5f;
               }
            }
         }
      }
   }
   b.constant_fold_alu = false;
   EXPECT_EQ(wrong, 0u);
}

/* ... and on each level of a mipmap, its number known or picked by the program: the tile and texel of
 * that level's slice, and a texel's middle with snap */
TEST_F(sgx2_compile_test, slice_coordinates_of_levels)
{
   static const uint16_t sizes[][4] = {{16, 8, 4, 2}, {5, 12, 7, 3}, {1, 2, 8, 1}};
   unsigned wrong = 0, reads = 0;

   b.constant_fold_alu = true;
   for (const auto &z : sizes) {
      const unsigned levels = util_logbase2(std::max({z[0], z[1], z[2]})) + 1;

      for (unsigned l = 0; l < levels; l++) {
         const unsigned w = u_minify(z[0], l), h = u_minify(z[1], l), d = u_minify(z[2], l);

         for (unsigned form = 0; form < 4; form++) {
            const bool picked = form & 1, snap = form & 2;

            for (unsigned i = 0; i < w * h * d; i++) {
               const unsigned x = i % w, y = i / w % h, k = i / (w * h);
               const float off = snap ? 0.2f : 0.5f;
               struct sgx_slices s = {.size = {z[0], z[1], z[2]}, .cols = z[3]};

               s.levels = levels;
               s.first = picked ? 0 : l;
               s.sampled = picked ? levels : 1;
               s.linear = true;
               nir_def *at[2] = {}, *weight = NULL;
               nir_def *str = nir_imm_vec3(&b, (x + off) / w, (y + off) / h, (k + off) / d);

               const bool two = sgx_slice_coords(&b, str, &s, picked ? nir_imm_float(&b, l) : NULL,
                                                 snap ? nir_imm_true(&b) : NULL, at, &weight);
               const float part = two ? nir_scalar_as_float(nir_get_scalar(weight, 0)) : 0.0f;
               nir_def *r = part > 0.5f ? at[1] : at[0];
               /* (padded to powers of two, as slice_coordinates' image) */
               const float image_w = sgx_slices_image_w(&s), image_h = sgx_slices_image_h(&s);
               const float want_x = k % s.cols * (w + 2) + 1 + x + 0.5f;
               const float want_y = sgx_slices_level_y(&s, l) + k / s.cols * (h + 2) + 1 + y + 0.5f;

               reads++;
               wrong += fabsf(part > 0.5f ? part - 1.0f : part) > 1e-3f ||
                        fabsf(nir_scalar_as_float(nir_get_scalar(r, 0)) * image_w - want_x) > 1e-2f ||
                        fabsf(nir_scalar_as_float(nir_get_scalar(r, 1)) * image_h - want_y) > 1e-2f;
            }
         }
      }
   }
   b.constant_fold_alu = false;
   EXPECT_GT(reads, 1000u);
   EXPECT_EQ(wrong, 0u);
}

/* a mipmapped 3D read compiles with each filter: two slices of two levels are four reads, and the
 * level comes from the derivatives, or from the program's own */
TEST_F(sgx2_compile_test, slices_of_a_mipmap)
{
   for (unsigned form = 0; form < 5; form++) {
      const bool own = form == 4;
      struct sgx_slices s = {.size = {16, 16, 16}, .cols = 4, .rows = 4};

      start_fragment();
      driver_options();
      s.levels = s.sampled = 5;
      s.max_lod = SGX_SLICE_LEVELS_MAX;
      s.linear = form != 0;
      s.mip = form < 2 ? SGX_SLICE_MIP_NEAREST : SGX_SLICE_MIP_LINEAR;
      if (form == 3) {
         s.snap = SGX_SLICE_SNAP_MIN;
         s.mag_half = true;
      }
      nir_def *v = nir_load_var(&b, varying("v", 4, VARYING_SLOT_VAR0));
      nir_def *at = nir_trim_vector(&b, v, 3);

      nir_tex_instr *tex = nir_tex_instr_create(b.shader, own ? 2 : 1);

      tex->op = own ? nir_texop_txl : nir_texop_tex;
      tex->sampler_dim = GLSL_SAMPLER_DIM_3D;
      tex->coord_components = 3;
      tex->dest_type = nir_type_float32;
      tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, at);
      if (own)
         tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_channel(&b, v, 3));
      nir_def_init(&tex->instr, &tex->def, 4, 32);
      nir_builder_instr_insert(&b, &tex->instr);
      color(&tex->def);
      ASSERT_TRUE(sgx_lower_slices(b.shader, &s, 1));
      ASSERT_TRUE(compile()) << "form " << form << ": " << out.log;
      std::string t = text();
      unsigned reads = 0;

      for (size_t p = 0; (p = t.find("smp.2d", p)) != std::string::npos; p++)
         reads++;
      EXPECT_EQ(reads, form == 0 ? 1u : form == 1 ? 2u : 4u) << t;
      EXPECT_EQ(t.find("fdsx") == std::string::npos, own) << t;
   }
}

/* the reads of a volume that name a texel or move by one: textureLodOffset and texelFetch, in both
 * stages; none is left a 3D one, and none takes a derivative */
TEST_F(sgx2_compile_test, slices_offset_and_fetch)
{
   for (unsigned form = 0; form < 4; form++) {
      const bool fetch = form & 1, vertex = form & 2;
      struct sgx_slices s = {.size = {16, 8, 4}, .cols = 2, .rows = 2};

      if (vertex)
         start_vertex();
      else
         start_fragment();
      driver_options();
      s.levels = s.sampled = s.fetched = 3;
      s.max_lod = SGX_SLICE_LEVELS_MAX;
      s.mip = SGX_SLICE_MIP_NEAREST;
      nir_tex_instr *tex = nir_tex_instr_create(b.shader, fetch ? 2 : 3);

      tex->op = fetch ? nir_texop_txf : nir_texop_txl;
      tex->sampler_dim = GLSL_SAMPLER_DIM_3D;
      tex->coord_components = 3;
      tex->dest_type = nir_type_float32;
      tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, fetch ? nir_imm_ivec3(&b, 3, 2, 1)
                                                                 : nir_imm_vec3(&b, 0.3f, 0.4f, 0.6f));
      tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, fetch ? nir_imm_int(&b, 1) : nir_imm_float(&b, 1.0f));
      if (!fetch)
         tex->src[2] = nir_tex_src_for_ssa(nir_tex_src_offset, nir_imm_ivec3(&b, 1, -1, 1));
      nir_def_init(&tex->instr, &tex->def, 4, 32);
      nir_builder_instr_insert(&b, &tex->instr);
      ASSERT_TRUE(sgx_lower_slices(b.shader, &s, 1)) << "form " << form;
      nir_foreach_block (block, nir_shader_get_entrypoint(b.shader)) {
         nir_foreach_instr (instr, block) {
            if (instr->type == nir_instr_type_tex) {
               nir_tex_instr *t = nir_instr_as_tex(instr);

               EXPECT_EQ(t->sampler_dim, GLSL_SAMPLER_DIM_2D) << "form " << form;
               EXPECT_LT(nir_tex_instr_src_index(t, nir_tex_src_offset), 0) << "form " << form;
            } else if (instr->type == nir_instr_type_intrinsic) {
               const nir_intrinsic_op op = nir_instr_as_intrinsic(instr)->intrinsic;

               EXPECT_NE(op, nir_intrinsic_ddx_coarse) << "form " << form;
               EXPECT_NE(op, nir_intrinsic_ddy_coarse) << "form " << form;
            }
         }
      }
   }
}

/* A read of one level of a mipmap (sgx_lower_level_reads, SGX_TEX_LEVEL_STATE), by its LOD in the
 * varying's z. tools/usc/tests/levels/check.sh runs the words in the simulator and compares the state
 * each smp gets with this table, so it holds the patterns a select made of float arithmetic breaks:
 * denormals and NaNs */
static const uint32_t level_words[1][SGX_DEP_TEX_WORDS] = {{0x07f80400, 0x0c03e038, 0x10000, 0x2000}};
static const struct sgx_level_reads level_table = {
   .levels = 6,
   .t0_mag = 0xffc00001,
   .t0_min = 0x07fe1400,
   .t1 = {0x0c03e038, 0x0c01e01b, 0x0c00e00d, 0x0c006006, 0x7f900001, 0x00000001},
   .at = {0, 0x4000, 0x5000, 0x5400, 0x7fc00040, 0x5550},
};

void
sgx2_compile_test::level_read(bool mip_linear, bool mag_half)
{
   static struct sgx_level_reads r;
   const unsigned want = mip_linear ? 2 : 1;

   driver_options();
   r = level_table;
   r.mip_linear = mip_linear;
   r.mag_half = mag_half;
   extra_opts.dep_tex_mask = 1;
   extra_opts.dep_tex_words = level_words;
   extra_opts.level_reads = &r;
   nir_def *v = nir_load_var(&b, varying("v", 3, VARYING_SLOT_VAR0));
   nir_tex_instr *tex = nir_tex_instr_create(b.shader, 2);

   tex->op = nir_texop_txl;
   tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
   tex->coord_components = 2;
   tex->dest_type = nir_type_float32;
   tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_trim_vector(&b, v, 2));
   tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_channel(&b, v, 2));
   nir_def_init(&tex->instr, &tex->def, 4, 32);
   nir_builder_instr_insert(&b, &tex->instr);
   color(&tex->def);
   /* (a sample without the mark is left) */
   ASSERT_FALSE(sgx_lower_level_reads(b.shader, &r, 1));
   tex->backend_flags = SGX_TEX_LEVEL_READ;
   ASSERT_TRUE(sgx_lower_level_reads(b.shader, &r, 1));
   ASSERT_TRUE(compile()) << out.log;
   const std::string t = text();
   unsigned reads = 0, bases = 0;

   for (size_t p = 0; (p = t.find("smp.2d", p)) != std::string::npos; p++)
      reads++;
   for (size_t p = 0; (p = t.find("#65536\n", p)) != std::string::npos; p++)
      bases++;
   EXPECT_EQ(reads, want) << t;
   /* each read has the unit's address in a limm the driver can write again, and nowhere else */
   EXPECT_EQ(out.dep_tex_read, 1u);
   EXPECT_EQ(out.tex_own_units, 0u);
   EXPECT_EQ(out.tex_base_units, 1u);
   EXPECT_EQ(out.n_tex_base, want);
   EXPECT_EQ(bases, want) << t;
}

TEST_F(sgx2_compile_test, level_read_nearest)
{
   level_read(false, false);
}

TEST_F(sgx2_compile_test, level_read_nearest_half)
{
   level_read(false, true);
}

TEST_F(sgx2_compile_test, level_read_linear)
{
   level_read(true, false);
}

TEST_F(sgx2_compile_test, level_read_linear_half)
{
   level_read(true, true);
}

/* ---- a repeated or mirrored NPOT axis's LINEAR filter in the program (sgx_lower_npot_wrap) ----
 *
 * A model of the sampler (sgx544-a31.md "NPOT linear filtering is a fixed-point lerp"): the position
 * is u * n a hair under or over (NW_HAIR), its taps floor(position - 0.5) and the next, the weight the top
 * 6 fraction bits. The program's reads must each land on one texel's center in the first period with
 * a weight of 0 for the next, and the mix of them must be GL's filter. */
/* the position's error, in texels: the hardware fit allowed a relative 2e-5 of a 17-texel axis, 3.4e-4;
 * a quarter of the nudge is far more, and a float's 24 bits at 4096 texels far less */
#define NW_HAIR          (1.0 / 512.0)
#define NW_WEIGHT_STEPS  64.0
#define NW_TOLERANCE     1e-4f
#define NW_STEPS         211u  /* coordinates a size (an odd count: no step on a texel edge) */
#define NW_SPAN          7.0f  /* periods a sweep crosses, from NW_FROM */
#define NW_FROM          -3.1f
#define NW_MIN_LOD       -1000.0f
#define NW_MAX_LOD       1000.0f
/* t where the program filters t too: inside every level (the model wraps along s alone) */
#define NW_T_MID         0.5f

/* GL's texel of index i (any integer) of an axis of n, REPEAT or MIRRORED_REPEAT */
static int
nw_gl_wrap(int i, int n, bool mirror)
{
   if (!mirror)
      return ((i % n) + n) % n;
   const int m = ((i % (2 * n)) + 2 * n) % (2 * n);

   return m < n ? m : 2 * n - 1 - m;
}

/* the texel the model sampler reads at c along an axis of n, when its weight for the next is 0 at the
 * position a hair under and a hair over; -1 otherwise (or outside the first period) */
static int
nw_sampler_texel(float c, unsigned n)
{
   int k = -1;

   if (!(c >= 0.0f && c < 1.0f))
      return -1;
   for (int side = -1; side <= 1; side += 2) {
      const double p = (double)c * n + side * NW_HAIR - 0.5;
      const int i = (int)floor(p);

      if (floor((p - i) * NW_WEIGHT_STEPS) != 0.0 || (k >= 0 && i != k))
         return -1;
      k = i;
   }
   return k;
}

TEST_F(sgx2_compile_test, npot_wrap_axis)
{
   static const unsigned sizes[] = {3, 5, 13, 17, 57, 63, 75, 100, 1000, 4095};
   unsigned wrong = 0, reads = 0;

   b.constant_fold_alu = true;
   for (unsigned n : sizes)
      for (int mirror = 0; mirror <= 1; mirror++)
         for (unsigned k = 0; k < NW_STEPS; k++) {
            const float x = NW_FROM + NW_SPAN * (k + 0.5f) / NW_STEPS;
            nir_def *c[2];
            nir_def *f = sgx_npot_wrap_axis(&b, nir_imm_float(&b, x), nir_imm_float(&b, n),
                                            nir_imm_float(&b, 1.0f / n), mirror, c);
            const double p = (double)x * n - 0.5;
            const int i = (int)floor(p);

            reads++;
            for (unsigned t = 0; t < 2; t++)
               wrong += nw_sampler_texel(nir_scalar_as_float(nir_get_scalar(c[t], 0)), n) !=
                        nw_gl_wrap(i + (int)t, (int)n, mirror);
            wrong += fabs(nir_scalar_as_float(nir_get_scalar(f, 0)) - (p - i)) > NW_TOLERANCE * n;
         }
   b.constant_fold_alu = false;
   EXPECT_GT(reads, 4000u);
   EXPECT_EQ(wrong, 0u);
}

/* the model texture: texel (x, y) of level l of a w0 x h0 mipmap */
static float
nw_texel(unsigned l, int x, int y)
{
   return (float)((x * 37 + y * 11 + l * 53) % 97) / 97.0f;
}

/* GL's LINEAR read of level l at (s, t): s wrapped as mirror_s says, t clamped */
static float
nw_gl_read(unsigned w0, unsigned h0, unsigned l, bool mirror_s, float s, float t)
{
   const int w = std::max(1u, w0 >> l), h = std::max(1u, h0 >> l);
   const double ps = (double)s * w - 0.5, pt = (double)t * h - 0.5;
   const int i = (int)floor(ps), j = (int)floor(pt);
   const double fs = ps - i, ft = pt - j;
   float v = 0.0f;

   for (unsigned k = 0; k < 4; k++) {
      const int x = nw_gl_wrap(i + (int)(k & 1), w, mirror_s);
      const int y = std::min(std::max(j + (int)(k >> 1), 0), h - 1);

      v += (float)((k & 1 ? fs : 1.0 - fs) * (k >> 1 ? ft : 1.0 - ft)) * nw_texel(l, x, y);
   }
   return v;
}

/* the model sampler's read of what the program asks for: s at a texel's center (nw_sampler_texel), t
 * filtered as GL does (a CLAMP axis the sampler reads right), at level lod */
static float
nw_sampler_read(unsigned w0, unsigned h0, float s, float t, float lod, bool *ok)
{
   const unsigned l = (unsigned)lod;
   const int w = std::max(1u, w0 >> l), h = std::max(1u, h0 >> l);
   const int x = nw_sampler_texel(s, w);
   const double pt = (double)t * h - 0.5;
   const int j = (int)floor(pt);
   const double ft = pt - j;

   *ok &= x >= 0 && lod == (float)l;
   if (x < 0)
      return 0.0f;
   return (float)((1.0 - ft) * nw_texel(l, x, std::min(std::max(j, 0), h - 1)) +
                  ft * nw_texel(l, x, std::min(std::max(j + 1, 0), h - 1)));
}

/* the value of a lowered program's color: its texture reads through the model sampler, its mixes */
static float
nw_eval(nir_scalar s, unsigned w0, unsigned h0, bool *ok)
{
   s = nir_scalar_chase_movs(s);
   if (nir_scalar_is_const(s))
      return nir_scalar_as_float(s);
   if (nir_scalar_is_alu(s)) {
      const nir_op op = nir_scalar_alu_op(s);

      if (op == nir_op_flrp) {
         const float a = nw_eval(nir_scalar_chase_alu_src(s, 0), w0, h0, ok);
         const float b = nw_eval(nir_scalar_chase_alu_src(s, 1), w0, h0, ok);
         const float c = nw_eval(nir_scalar_chase_alu_src(s, 2), w0, h0, ok);

         return a + (b - a) * c;
      }
      if (nir_op_is_vec_or_mov(op) || op == nir_op_f2f32)
         return nw_eval(nir_scalar_chase_alu_src(s, op == nir_op_f2f32 ? 0 : s.comp), w0, h0, ok);
      *ok = false;
      return 0.0f;
   }
   if (nir_def_instr(s.def)->type != nir_instr_type_tex) {
      *ok = false;
      return 0.0f;
   }
   nir_tex_instr *tex = nir_instr_as_tex(nir_def_instr(s.def));
   const int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   const int li = nir_tex_instr_src_index(tex, nir_tex_src_lod);
   nir_scalar cs = nir_scalar_chase_movs(nir_get_scalar(tex->src[ci].src.ssa, 0));
   nir_scalar ct = nir_scalar_chase_movs(nir_get_scalar(tex->src[ci].src.ssa, 1));
   nir_scalar lv = li >= 0 ? nir_scalar_chase_movs(nir_get_scalar(tex->src[li].src.ssa, 0))
                           : nir_get_scalar(tex->src[ci].src.ssa, 0);

   if (!nir_scalar_is_const(cs) || !nir_scalar_is_const(ct) || (li >= 0 && !nir_scalar_is_const(lv))) {
      *ok = false;
      return 0.0f;
   }
   return nw_sampler_read(w0, h0, nir_scalar_as_float(cs), nir_scalar_as_float(ct),
                          li >= 0 ? nir_scalar_as_float(lv) : 0.0f, ok);
}

/* the whole lowering by value: a read at a known coordinate (and a known LOD), folded to its reads'
 * coordinates and weights, against GL's filter; along s, REPEAT and MIRRORED_REPEAT, one level and a
 * LINEAR mip filter between two */
TEST_F(sgx2_compile_test, npot_wrap_filter)
{
   static const uint16_t sizes[][2] = {{17, 13}, {63, 57}, {100, 75}, {5, 3}};
   static const float lods[] = {0.0f, 0.25f, 1.6f, 2.0f};
   unsigned wrong = 0, reads = 0;

   for (const auto &z : sizes)
      for (int mirror = 0; mirror <= 1; mirror++)
         for (int mip = 0; mip <= 1; mip++)
            for (unsigned k = 0; k < NW_STEPS; k++) {
               const float s = NW_FROM + NW_SPAN * (k + 0.5f) / NW_STEPS;
               const float t = (k % 7 + 0.3f) / 7.0f, lod = mip ? lods[k % ARRAY_SIZE(lods)] : 0.0f;
               struct sgx_npot_wrap nw = {};

               start_fragment();
               nw.axes = SGX_NPOT_WRAP_S_FLAG;
               nw.form = SGX_NPOT_WRAP_FORM_FULL;
               nw.mirror = mirror ? SGX_NPOT_WRAP_S_FLAG : 0;
               nw.mip = mip ? SGX_NPOT_WRAP_MIP_LINEAR : SGX_NPOT_WRAP_MIP_NONE;
               nw.mag_linear = nw.min_linear = true;
               nw.top = mip ? util_logbase2(std::max(z[0], z[1])) : 0;
               nw.size[0] = z[0];
               nw.size[1] = z[1];
               nw.lod[2] = mip ? nw.top : 0.0f;
               nir_tex_instr *tex = nir_tex_instr_create(b.shader, mip ? 2 : 1);

               tex->op = mip ? nir_texop_txl : nir_texop_tex;
               tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
               tex->coord_components = 2;
               tex->dest_type = nir_type_float32;
               tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_imm_vec2(&b, s, t));
               if (mip)
                  tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_float(&b, lod));
               nir_def_init(&tex->instr, &tex->def, 4, 32);
               nir_builder_instr_insert(&b, &tex->instr);
               color(&tex->def);
               nir_divergence_analysis(b.shader);
               ASSERT_TRUE(sgx_lower_npot_wrap(b.shader, &nw, 1));
               bool progress;
               do {
                  progress = false;
                  NIR_PASS(progress, b.shader, nir_opt_constant_folding);
                  NIR_PASS(progress, b.shader, nir_opt_copy_prop);
                  NIR_PASS(progress, b.shader, nir_opt_dce);
               } while (progress);
               nir_intrinsic_instr *store = NULL;

               nir_foreach_block (blk, nir_shader_get_entrypoint(b.shader))
                  nir_foreach_instr (in, blk)
                     if (in->type == nir_instr_type_intrinsic &&
                         nir_instr_as_intrinsic(in)->intrinsic == nir_intrinsic_store_deref)
                        store = nir_instr_as_intrinsic(in);
               ASSERT_NE(store, nullptr);
               bool ok = true;
               const float got = nw_eval(nir_get_scalar(store->src[1].ssa, 0), z[0], z[1], &ok);
               /* GL: the LOD's level, or two levels mixed */
               const float lp = std::max(lod, 0.0f);
               const unsigned l0 = std::min((unsigned)lp, (unsigned)nw.top), l1 = std::min(l0 + 1, (unsigned)nw.top);
               const float g0 = nw_gl_read(z[0], z[1], l0, mirror, s, t);
               const float want = g0 + (nw_gl_read(z[0], z[1], l1, mirror, s, t) - g0) * (lp - floorf(lp));

               reads++;
               wrong += !ok || fabsf(got - want) > NW_TOLERANCE;
               if (!ok || fabsf(got - want) > NW_TOLERANCE)
                  ADD_FAILURE() << z[0] << "x" << z[1] << " mirror " << mirror << " mip " << mip << " s " << s
                                << " t " << t << " lod " << lod << ": " << got << " for " << want
                                << (ok ? "" : " (not folded to reads)");
               if (wrong > 8)
                  return;
            }
   EXPECT_GT(reads, 3000u);
   EXPECT_EQ(wrong, 0u);
}

/* ---- BAND and FLAT: the sampler's own read off the band, the program's filter on it ----
 *
 * The model sampler's LINEAR read along s at any coordinate (nw_hw_read): the position s * n a hair off
 * either way, folded into the first period (MIRRORED_REPEAT: the second half mirrored), the taps
 * floor(position - 0.5) and the next, the weight in 64ths floored; with the fault, REPEAT's tap past the
 * last texel is the last texel again (the half texel before the edge). A read at a fractional explicit LOD
 * mixes its two levels (the last one alone past it). Each pixel of a lowered program must be GL's filter,
 * or what a sampler without the fault gives there (its 64ths), for both hairs. */
struct nw_hw {
   unsigned w0, h0, top;
   bool mirror;
   int side;   /* the hair's side, -1 or 1 */
   bool fault; /* the sampler's REPEAT fault */
   bool t_steps; /* its weight along t in 64ths, as along s (a read the program filters along t: its
                  * texel centers nudged) */
};

static double
nw_hw_level(const nw_hw &m, unsigned l, double s, double t)
{
   const int w = std::max(1u, m.w0 >> l), h = std::max(1u, m.h0 >> l);
   const double period = m.mirror ? 2.0 * w : w;
   double p = s * w + m.side * NW_HAIR;

   p -= floor(p / period) * period;
   if (m.mirror && p >= w)
      p = period - p;
   const int i = (int)floor(p - 0.5);
   const double wt = floor((p - 0.5 - i) * NW_WEIGHT_STEPS) / NW_WEIGHT_STEPS;
   int a = i, b = i + 1;

   if (m.mirror) {
      a = std::max(a, 0);
      b = std::min(b, w - 1);
   } else {
      a = a < 0 ? w - 1 : a;
      b = b >= w ? (m.fault ? w - 1 : 0) : b;
   }
   const double pt = t * h - 0.5;
   const int j = (int)floor(pt);
   /* (with t_steps the sampler's 6-bit weight along t too) */
   const double ft = m.t_steps ? floor((pt - j) * NW_WEIGHT_STEPS) / NW_WEIGHT_STEPS : pt - j;
   const int j0 = std::min(std::max(j, 0), h - 1), j1 = std::min(std::max(j + 1, 0), h - 1);
   const double ra = (1.0 - ft) * nw_texel(l, a, j0) + ft * nw_texel(l, a, j1);
   const double rb = (1.0 - ft) * nw_texel(l, b, j0) + ft * nw_texel(l, b, j1);

   return (1.0 - wt) * ra + wt * rb;
}

static double
nw_hw_read(const nw_hw &m, double s, double t, double lod)
{
   if (lod <= 0.0)
      return nw_hw_level(m, 0, s, t);
   const unsigned l0 = std::min((unsigned)lod, m.top), l1 = std::min(l0 + 1, m.top);
   const double f = lod >= m.top ? 0.0 : lod - floor(lod);

   return nw_hw_level(m, l0, s, t) * (1.0 - f) + nw_hw_level(m, l1, s, t) * f;
}

/* the value of a lowered program's color with every read through the model sampler m */
static double
nw_eval_hw(nir_scalar s, const nw_hw &m, bool *ok)
{
   s = nir_scalar_chase_movs(s);
   if (nir_scalar_is_const(s))
      return nir_scalar_as_float(s);
   if (nir_scalar_is_alu(s)) {
      const nir_op op = nir_scalar_alu_op(s);

      if (op == nir_op_flrp) {
         const double a = nw_eval_hw(nir_scalar_chase_alu_src(s, 0), m, ok);
         const double b = nw_eval_hw(nir_scalar_chase_alu_src(s, 1), m, ok);
         const double c = nw_eval_hw(nir_scalar_chase_alu_src(s, 2), m, ok);

         return a + (b - a) * c;
      }
      if (op == nir_op_bcsel) {
         nir_scalar k = nir_scalar_chase_alu_src(s, 0);

         if (!nir_scalar_is_const(k)) {
            *ok = false;
            return 0.0;
         }
         return nw_eval_hw(nir_scalar_chase_alu_src(s, nir_scalar_as_bool(k) ? 1 : 2), m, ok);
      }
      if (nir_op_is_vec_or_mov(op) || op == nir_op_f2f32)
         return nw_eval_hw(nir_scalar_chase_alu_src(s, op == nir_op_f2f32 ? 0 : s.comp), m, ok);
      *ok = false;
      return 0.0;
   }
   if (nir_def_instr(s.def)->type != nir_instr_type_tex) {
      *ok = false;
      return 0.0;
   }
   nir_tex_instr *tex = nir_instr_as_tex(nir_def_instr(s.def));
   const int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   const int li = nir_tex_instr_src_index(tex, nir_tex_src_lod);
   nir_scalar cs = nir_scalar_chase_movs(nir_get_scalar(tex->src[ci].src.ssa, 0));
   nir_scalar ct = nir_scalar_chase_movs(nir_get_scalar(tex->src[ci].src.ssa, 1));
   nir_scalar lv = li >= 0 ? nir_scalar_chase_movs(nir_get_scalar(tex->src[li].src.ssa, 0))
                           : nir_get_scalar(tex->src[ci].src.ssa, 0);

   if (!nir_scalar_is_const(cs) || !nir_scalar_is_const(ct) || (li >= 0 && !nir_scalar_is_const(lv))) {
      *ok = false;
      return 0.0;
   }
   return nw_hw_read(m, nir_scalar_as_float(cs), nir_scalar_as_float(ct), li >= 0 ? nir_scalar_as_float(lv) : 0.0);
}

/* GL's filter of the model texture at a LOD (the levels mixed), along s at its 64ths (exact) or the
 * sampler's own without the fault */
static double
nw_band_want(const nw_hw &m, float s, float t, float lod, bool exact)
{
   const float lp = std::max(lod, 0.0f);
   const unsigned l0 = std::min((unsigned)lp, m.top), l1 = std::min(l0 + 1, m.top);
   const double f = lp - floorf(lp);
   nw_hw ideal = m;

   ideal.fault = false;
   const double g0 = exact ? nw_gl_read(m.w0, m.h0, l0, m.mirror, s, t) : nw_hw_level(ideal, l0, s, t);
   const double g1 = exact ? nw_gl_read(m.w0, m.h0, l1, m.mirror, s, t) : nw_hw_level(ideal, l1, s, t);

   return g0 + (g1 - g0) * (l1 == l0 ? 0.0 : f);
}

/* the folded color of a read at (s, t) and lod (with mip) lowered in form */
nir_scalar
sgx2_compile_test::npot_wrap_folded(const struct sgx_npot_wrap &nw, float s, float t, float lod, bool mip)
{
   start_fragment();
   nir_tex_instr *tex = nir_tex_instr_create(b.shader, mip ? 2 : 1);

   tex->op = mip ? nir_texop_txl : nir_texop_tex;
   tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
   tex->coord_components = 2;
   tex->dest_type = nir_type_float32;
   tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_imm_vec2(&b, s, t));
   if (mip)
      tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_float(&b, lod));
   nir_def_init(&tex->instr, &tex->def, 4, 32);
   nir_builder_instr_insert(&b, &tex->instr);
   color(&tex->def);
   nir_divergence_analysis(b.shader);
   if (!sgx_lower_npot_wrap(b.shader, &nw, 1))
      return nir_get_scalar(nir_imm_float(&b, -1.0f), 0);
   bool progress;
   do {
      progress = false;
      NIR_PASS(progress, b.shader, nir_opt_constant_folding);
      NIR_PASS(progress, b.shader, nir_opt_dead_cf);
      NIR_PASS(progress, b.shader, nir_opt_copy_prop);
      NIR_PASS(progress, b.shader, nir_opt_remove_phis);
      NIR_PASS(progress, b.shader, nir_opt_dce);
   } while (progress);
   nir_intrinsic_instr *store = NULL;

   nir_foreach_block (blk, nir_shader_get_entrypoint(b.shader))
      nir_foreach_instr (in, blk)
         if (in->type == nir_instr_type_intrinsic && nir_instr_as_intrinsic(in)->intrinsic == nir_intrinsic_store_deref)
            store = nir_instr_as_intrinsic(in);
   return nir_get_scalar(store->src[1].ssa, 0);
}

/* BAND and FLAT by value, REPEAT and MIRRORED_REPEAT along s, one level and a LINEAR mip filter (at an
 * explicit LOD: the fast read takes it as it is), both hairs; and that the fault itself would show in
 * the fast read alone */
TEST_F(sgx2_compile_test, npot_wrap_band)
{
   static const uint16_t sizes[][2] = {{17, 13}, {63, 57}, {100, 75}, {5, 3}};
   static const float lods[] = {-1.0f, 0.0f, 0.25f, 1.6f, 2.0f, 3.5f};
   static const uint8_t forms[] = {SGX_NPOT_WRAP_FORM_BAND, SGX_NPOT_WRAP_FORM_FLAT};
   unsigned wrong = 0, reads = 0, slow = 0, one_level = 0;

   /* (BAND plain and lean, SGX_NPOT_LEAN; one axis and two, t away from its edges) */
   static const uint8_t axes[] = {SGX_NPOT_WRAP_S_FLAG, SGX_NPOT_WRAP_S_FLAG | SGX_NPOT_WRAP_T_FLAG};

   for (unsigned lean = 0; lean <= 1; lean++)
   for (uint8_t ax : axes)
   for (uint8_t form : forms)
      for (const auto &z : sizes)
         for (int mirror = 0; mirror <= 1; mirror++)
            for (int mip = 0; mip <= 1; mip++)
               for (unsigned k = 0; k < NW_STEPS; k++) {
                  const float s = NW_FROM + NW_SPAN * (k + 0.5f) / NW_STEPS;
                  const float t = ax & SGX_NPOT_WRAP_T_FLAG ? NW_T_MID : (k % 7 + 0.3f) / 7.0f;
                  const float lod = mip ? lods[k % ARRAY_SIZE(lods)] : 0.0f;
                  struct sgx_npot_wrap nw = {};

                  nw.axes = ax;
                  nw.lean = lean;
                  nw.form = form;
                  nw.lod_fix = mip;
                  nw.mirror = mirror ? SGX_NPOT_WRAP_S_FLAG : 0;
                  nw.mip = mip ? SGX_NPOT_WRAP_MIP_LINEAR : SGX_NPOT_WRAP_MIP_NONE;
                  nw.mag_linear = nw.min_linear = true;
                  nw.top = mip ? util_logbase2(std::max(z[0], z[1])) : 0;
                  nw.size[0] = z[0];
                  nw.size[1] = z[1];
                  nw.lod[1] = NW_MIN_LOD;
                  nw.lod[2] = NW_MAX_LOD;
                  const nir_scalar c = npot_wrap_folded(nw, s, t, lod, mip);
                  unsigned n_tex = 0;

                  nir_foreach_block (blk, nir_shader_get_entrypoint(b.shader))
                     nir_foreach_instr (in, blk)
                        n_tex += in->type == nir_instr_type_tex;
                  /* (BAND, one level of 17 texels or more: the band a few pixels of the sweep) */
                  if (form == SGX_NPOT_WRAP_FORM_BAND && !mip && z[0] >= 17) {
                     one_level++;
                     slow += n_tex > 1;
                  }
                  for (int side = -1; side <= 1; side += 2) {
                     const nw_hw m = {z[0], z[1], nw.top, (bool)mirror, side, true, (ax & SGX_NPOT_WRAP_T_FLAG) != 0};
                     bool ok = true;
                     const double got = nw_eval_hw(c, m, &ok);
                     const bool right = ok && (fabs(got - nw_band_want(m, s, t, lod, true)) < NW_TOLERANCE ||
                                               fabs(got - nw_band_want(m, s, t, lod, false)) < NW_TOLERANCE);

                     reads++;
                     wrong += !right;
                     if (!right)
                        ADD_FAILURE() << "form " << (unsigned)form << " " << z[0] << "x" << z[1] << " mirror "
                                      << mirror << " mip " << mip << " s " << s << " t " << t << " lod " << lod
                                      << " hair " << side << ": " << got << " for "
                                      << nw_band_want(m, s, t, lod, true) << " or "
                                      << nw_band_want(m, s, t, lod, false) << (ok ? "" : " (not folded to reads)");
                     if (wrong > 8)
                        return;
                  }
               }
   EXPECT_GT(reads, 12000u);
   EXPECT_EQ(wrong, 0u);
   /* the band is a few pixels of each sweep, not most */
   EXPECT_GT(slow, 0u);
   EXPECT_LT(slow, one_level / 10);
}

/* the control: the sampler's fault, read alone, is wrong on the half texel before each REPEAT edge */
TEST_F(sgx2_compile_test, npot_wrap_band_control)
{
   const nw_hw m = {63, 57, 0, false, 1, true};
   unsigned wrong = 0;

   for (unsigned k = 0; k < NW_STEPS; k++) {
      const float s = NW_FROM + NW_SPAN * (k + 0.5f) / NW_STEPS, t = 0.4f;

      wrong += fabs(nw_hw_read(m, s, t, 0.0) - nw_band_want(m, s, t, 0.0f, true)) > NW_TOLERANCE &&
               fabs(nw_hw_read(m, s, t, 0.0) - nw_band_want(m, s, t, 0.0f, false)) > NW_TOLERANCE;
   }
   EXPECT_GT(wrong, 0u);
}

/* ---- BAND's branch, taken or not by one pixel of a 2 x 2 for all four (ISA.md "A divergent branch") ----
 *
 * The probe on the tablet (2026-12-21, sgx_seam544 with SGX_NPOT_WRAP=2) read the sampler's own value
 * half a texel before REPEAT's edge wherever the pixels were further apart than the band was wide (a
 * minified read: "min", "l1", "l2"), the branch not taken for a pixel in the band because the pixel that
 * decides for its 2 x 2 was not. The model: a 2 x 2's pixels dsdx and dsdy apart (each way round), the
 * derivatives the program reads those, the branch taken as the deciding pixel's test says, every pixel
 * through the model sampler (nw_eval_hw) */
#define NW_QUAD_ROW_SHARE 0.3f /* dsdy, of dsdx */
#define NW_QUAD_STEPS     37u  /* 2 x 2s a sweep */
#define NW_QUAD_PIXELS    4u

/* the folded color of a read at (s, t) and lod with the program's derivatives dx and dy; the branch
 * taken (taken 1), not (0), or as the program's own test says (-1). *decided: what the test said */
nir_scalar
sgx2_compile_test::npot_wrap_quad_folded(const struct sgx_npot_wrap &nw, float s, float t, float lod, bool mip,
                                         const float dx[2], const float dy[2], int taken, bool *decided)
{
   start_fragment();
   nir_tex_instr *tex = nir_tex_instr_create(b.shader, mip ? 2 : 1);

   tex->op = mip ? nir_texop_txl : nir_texop_tex;
   tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
   tex->coord_components = 2;
   tex->dest_type = nir_type_float32;
   tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_imm_vec2(&b, s, t));
   if (mip)
      tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_float(&b, lod));
   nir_def_init(&tex->instr, &tex->def, 4, 32);
   nir_builder_instr_insert(&b, &tex->instr);
   color(&tex->def);
   nir_divergence_analysis(b.shader);
   *decided = false;
   if (!sgx_lower_npot_wrap(b.shader, &nw, 1))
      return nir_get_scalar(nir_imm_float(&b, -1.0f), 0);
   nir_function_impl *impl = nir_shader_get_entrypoint(b.shader);
   nir_if *nif = NULL;

   nir_foreach_block_safe (blk, impl) {
      nir_cf_node *after = nir_cf_node_next(&blk->cf_node);

      if (after && after->type == nir_cf_node_if)
         nif = nir_cf_node_as_if(after);
      nir_foreach_instr_safe (in, blk) {
         if (in->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *ii = nir_instr_as_intrinsic(in);
         const float *d = ii->intrinsic == nir_intrinsic_ddx_coarse   ? dx
                          : ii->intrinsic == nir_intrinsic_ddy_coarse ? dy
                                                                      : NULL;
         if (!d)
            continue;
         b.cursor = nir_before_instr(in);
         nir_def_replace(&ii->def, nir_imm_vec2(&b, d[0], d[1]));
      }
   }
   bool progress;
   do {
      progress = false;
      NIR_PASS(progress, b.shader, nir_opt_constant_folding);
      NIR_PASS(progress, b.shader, nir_opt_copy_prop);
   } while (progress);
   if (nif) {
      nir_scalar c = nir_scalar_chase_movs(nir_get_scalar(nif->condition.ssa, 0));

      if (nir_scalar_is_const(c))
         *decided = nir_scalar_as_bool(c);
      if (taken >= 0) {
         b.cursor = nir_before_cf_node(&nif->cf_node);
         nir_src_rewrite(&nif->condition, nir_imm_bool(&b, taken != 0));
      }
   }
   do {
      progress = false;
      NIR_PASS(progress, b.shader, nir_opt_constant_folding);
      NIR_PASS(progress, b.shader, nir_opt_dead_cf);
      NIR_PASS(progress, b.shader, nir_opt_copy_prop);
      NIR_PASS(progress, b.shader, nir_opt_remove_phis);
      NIR_PASS(progress, b.shader, nir_opt_dce);
   } while (progress);
   nir_intrinsic_instr *store = NULL;

   nir_foreach_block (blk, nir_shader_get_entrypoint(b.shader))
      nir_foreach_instr (in, blk)
         if (in->type == nir_instr_type_intrinsic && nir_instr_as_intrinsic(in)->intrinsic == nir_intrinsic_store_deref)
            store = nir_instr_as_intrinsic(in);
   return nir_get_scalar(store->src[1].ssa, 0);
}

TEST_F(sgx2_compile_test, npot_wrap_band_quad)
{
   static const uint16_t sizes[][2] = {{17, 13}, {63, 57}, {100, 75}};
   static const float steps[] = {0.05f, 0.4f, 1.68f, 3.0f}; /* level-0 texels between two pixels */
   static const float lods[] = {-1.0f, 0.75f, 1.75f};
   unsigned wrong[2] = {}, pixels = 0;

   for (int reach = 0; reach <= 1; reach++)
      for (const auto &z : sizes)
         for (int mirror = 0; mirror <= 1; mirror++)
            for (int mip = 0; mip <= 1; mip++)
               for (float step : steps)
                  for (unsigned k = 0; k < NW_QUAD_STEPS; k++) {
                     const float dsdx = step / z[0], dsdy = dsdx * NW_QUAD_ROW_SHARE;
                     const float s0 = NW_FROM + NW_SPAN * (k + 0.5f) / NW_QUAD_STEPS;
                     const float t = (k % 7 + 0.3f) / 7.0f, lod = mip ? lods[k % ARRAY_SIZE(lods)] : 0.0f;
                     /* the 2 x 2 each way round: the deciding pixel at a corner */
                     const float sx = k & 1 ? -1.0f : 1.0f, sy = k & 2 ? -1.0f : 1.0f;
                     struct sgx_npot_wrap nw = {};

                     nw.axes = SGX_NPOT_WRAP_S_FLAG;
                     nw.form = SGX_NPOT_WRAP_FORM_BAND;
                     nw.lod_fix = mip;
                     nw.mirror = mirror ? SGX_NPOT_WRAP_S_FLAG : 0;
                     nw.mip = mip ? SGX_NPOT_WRAP_MIP_LINEAR : SGX_NPOT_WRAP_MIP_NONE;
                     nw.mag_linear = nw.min_linear = true;
                     nw.top = mip ? util_logbase2(std::max(z[0], z[1])) : 0;
                     nw.size[0] = z[0];
                     nw.size[1] = z[1];
                     nw.lod[1] = NW_MIN_LOD;
                     nw.lod[2] = NW_MAX_LOD;
                     const float dx[2] = {reach ? sx * dsdx : 0.0f, 0.0f}, dy[2] = {reach ? sy * dsdy : 0.0f, 0.0f};
                     bool taken;

                     (void)npot_wrap_quad_folded(nw, s0, t, lod, mip, dx, dy, -1, &taken);
                     for (unsigned p = 0; p < NW_QUAD_PIXELS; p++) {
                        const float s = s0 + sx * dsdx * (p & 1) + sy * dsdy * (p >> 1);
                        bool unused;
                        const nir_scalar c = npot_wrap_quad_folded(nw, s, t, lod, mip, dx, dy, taken, &unused);

                        pixels += reach;
                        for (int side = -1; side <= 1; side += 2) {
                           const nw_hw m = {z[0], z[1], nw.top, (bool)mirror, side, true};
                           bool ok = true;
                           const double got = nw_eval_hw(c, m, &ok);
                           const bool right = ok && (fabs(got - nw_band_want(m, s, t, lod, true)) < NW_TOLERANCE ||
                                                     fabs(got - nw_band_want(m, s, t, lod, false)) < NW_TOLERANCE);

                           wrong[reach] += !right;
                           if (!right && reach && wrong[reach] <= 8)
                              ADD_FAILURE() << z[0] << "x" << z[1] << " mirror " << mirror << " mip " << mip
                                            << " step " << step << " s " << s << " (decided at " << s0 << ", "
                                            << (taken ? "taken" : "not taken") << ") lod " << lod << " hair "
                                            << side << ": " << got << " for " << nw_band_want(m, s, t, lod, true)
                                            << (ok ? "" : " (not folded to reads)");
                        }
                     }
                  }
   printf("npot_wrap_band_quad: %u of %u reads (two hairs a pixel) wrong with each pixel's own band, %u with "
          "the 2 x 2's\n", wrong[0], 2 * pixels, wrong[1]);
   EXPECT_GT(pixels, 3000u);
   /* the control: each pixel's band alone, as on the tablet, misses pixels in it */
   EXPECT_GT(wrong[0], 0u);
   EXPECT_EQ(wrong[1], 0u);
}

/* ---- the one-sided band (SGX_NPOT_BAND), for each pixel of the 2 x 2 that may decide ----
 *
 * The derivatives the program reads are the same at all four pixels; which corner decides fixes where
 * the other three lie: at +-dx along the row, +-dy along the column, and their sum (the corner,
 * SGX_NPOT_BAND_CORNER_* bits: NEG_X the next column at -dx). Each 2 x 2 is laid out for each deciding
 * corner, the branch decided by its corner's test with each band (two-sided, one-sided at each corner),
 * plain and lean (SGX_NPOT_LEAN), one axis and two; every pixel then through the model sampler with the
 * branch as decided. A band is right for a corner when no read is wrong */
#define NW_CORNER_STEPS 13u /* 2 x 2s a sweep */
/* every other pair of 2 x 2s steeper along the column than the row (dsdy of dsdx), so a band one-sided
 * the wrong way along either is seen to miss */
#define NW_CORNER_ROW_SHARE_TALL 2.5f
#define NW_CORNER_TALL_BIT       1u
/* each 2 x 2 with the coordinate's slope each way round */
#define NW_CORNER_SLOPES         4u
#define NW_CORNER_SLOPE_NEG_X_BIT 1u
#define NW_CORNER_SLOPE_NEG_Y_BIT 2u
/* the 2 x 2s' edges (whole s, from NW_FROM's), how far from them in level-0 texels besides the reach (the band
 * at level 2 and some), and the golden ratio that scatters them */
#define NW_CORNER_EDGES          7u
#define NW_CORNER_EDGE_TEXELS    6.0f
#define NW_CORNER_SCATTER        0.618034f
#define NW_CORNER_LEANS 2u
#define NW_CORNER_BANDS (SGX_NPOT_BAND_ONE_SIDED + SGX_NPOT_BAND_CORNERS)

TEST_F(sgx2_compile_test, npot_wrap_band_corners)
{
   static const uint16_t sizes[][2] = {{17, 13}, {63, 57}, {100, 75}};
   static const float steps[] = {0.05f, 0.4f, 1.68f, 3.0f}; /* level-0 texels between two pixels */
   static const float lods[] = {-1.0f, 0.75f, 1.75f};
   static const uint8_t axes[] = {SGX_NPOT_WRAP_S_FLAG, SGX_NPOT_WRAP_S_FLAG | SGX_NPOT_WRAP_T_FLAG};
   /* wrong reads by axes, lean, band and deciding corner; 2 x 2s whose test lean and plain decide apart */
   unsigned wrong[ARRAY_SIZE(axes)][NW_CORNER_LEANS][NW_CORNER_BANDS][SGX_NPOT_BAND_CORNERS] = {}, reads = 0;
   unsigned apart = 0, quads = 0, taken_n[NW_CORNER_BANDS] = {};

   for (const auto &z : sizes)
         for (int mirror = 0; mirror <= 1; mirror++)
            for (int mip = 0; mip <= 1; mip++)
               for (float step : steps)
                  for (unsigned i = 0; i < NW_CORNER_STEPS * NW_CORNER_SLOPES; i++) {
                     /* the 2 x 2 k of the sweep, its slope g */
                     const unsigned k = i / NW_CORNER_SLOPES, g = i % NW_CORNER_SLOPES;
                     const float dsdx = step / z[0], dsdy = dsdx * (k & NW_CORNER_TALL_BIT ? NW_CORNER_ROW_SHARE_TALL : NW_QUAD_ROW_SHARE);
                     /* near a period's edge, within the 2 x 2's reach and the band's width at the coarsest
                      * level read, scattered */
                     const float near = (step * (1.0f + NW_CORNER_ROW_SHARE_TALL) + NW_CORNER_EDGE_TEXELS) / z[0];
                     const float u = k * NW_CORNER_SCATTER - floorf(k * NW_CORNER_SCATTER);
                     const float s0 = floorf(NW_FROM) + k % NW_CORNER_EDGES + near * (2.0f * u - 1.0f);
                     /* (t inside every level: the sampler's own read, off the band, the same with t filtered by the
                      * program or not) */
                     const float t = NW_T_MID, lod = mip ? lods[k % ARRAY_SIZE(lods)] : 0.0f;
                     /* the coordinate's slope each way round, as the program's derivatives give it */
                     const float gx = g & NW_CORNER_SLOPE_NEG_X_BIT ? -1.0f : 1.0f;
                     const float gy = g & NW_CORNER_SLOPE_NEG_Y_BIT ? -1.0f : 1.0f;
                     const float dx[2] = {gx * dsdx, 0.0f}, dy[2] = {gy * dsdy, 0.0f};
                     struct sgx_npot_wrap nw = {};

                     nw.axes = SGX_NPOT_WRAP_S_FLAG;
                     nw.form = SGX_NPOT_WRAP_FORM_BAND;
                     nw.lod_fix = mip;
                     nw.mirror = mirror ? SGX_NPOT_WRAP_S_FLAG : 0;
                     nw.mip = mip ? SGX_NPOT_WRAP_MIP_LINEAR : SGX_NPOT_WRAP_MIP_NONE;
                     nw.mag_linear = nw.min_linear = true;
                     nw.top = mip ? util_logbase2(std::max(z[0], z[1])) : 0;
                     nw.size[0] = z[0];
                     nw.size[1] = z[1];
                     nw.lod[1] = NW_MIN_LOD;
                     nw.lod[2] = NW_MAX_LOD;
                     bool taken[ARRAY_SIZE(axes)][NW_CORNER_LEANS][NW_CORNER_BANDS];

                     for (unsigned a = 0; a < ARRAY_SIZE(axes); a++) {
                        for (unsigned lean = 0; lean < NW_CORNER_LEANS; lean++)
                           for (unsigned band = 0; band < NW_CORNER_BANDS; band++) {
                              struct sgx_npot_wrap d = nw;

                              d.axes = axes[a];
                              d.lean = lean;
                              d.band = band;
                              (void)npot_wrap_quad_folded(d, s0, t, lod, mip, dx, dy, -1, &taken[a][lean][band]);
                           }
                        for (unsigned band = 0; band < NW_CORNER_BANDS; band++)
                           apart += taken[a][0][band] != taken[a][1][band];
                     }
                     quads++;
                     for (unsigned band = 0; band < NW_CORNER_BANDS; band++)
                        taken_n[band] += taken[0][1][band];
                     for (unsigned c = 0; c < SGX_NPOT_BAND_CORNERS; c++) {
                        const float cx = c & SGX_NPOT_BAND_CORNER_NEG_X_FLAG ? -1.0f : 1.0f;
                        const float cy = c & SGX_NPOT_BAND_CORNER_NEG_Y_FLAG ? -1.0f : 1.0f;

                        for (unsigned p = 0; p < NW_QUAD_PIXELS; p++) {
                           const float s = s0 + cx * dx[0] * (p & 1) + cy * dy[0] * (p >> 1);
                           /* the pixel's value with the branch not taken; taken, the program's filter is right
                            * (npot_wrap_band_quad) */
                           bool right[2] = {true, true}, unused;

                           for (int tk = 0; tk <= 0; tk++) {
                              const nir_scalar v = npot_wrap_quad_folded(nw, s, t, lod, mip, dx, dy, tk, &unused);

                              for (int side = -1; side <= 1; side += 2) {
                                 const nw_hw m = {z[0], z[1], nw.top, (bool)mirror, side, true, true};
                                 bool ok = true;
                                 const double got = nw_eval_hw(v, m, &ok);

                                 right[tk] &= ok && (fabs(got - nw_band_want(m, s, t, lod, true)) < NW_TOLERANCE ||
                                                     fabs(got - nw_band_want(m, s, t, lod, false)) < NW_TOLERANCE);
                              }
                           }
                           reads++;
                           for (unsigned a = 0; a < ARRAY_SIZE(axes); a++)
                              for (unsigned lean = 0; lean < NW_CORNER_LEANS; lean++)
                                 for (unsigned band = 0; band < NW_CORNER_BANDS; band++)
                                    wrong[a][lean][band][c] += !right[taken[a][lean][band]];
                        }
                     }
                  }
   for (unsigned a = 0; a < ARRAY_SIZE(axes); a++)
   for (unsigned lean = 0; lean < NW_CORNER_LEANS; lean++)
      for (unsigned band = 0; band < NW_CORNER_BANDS; band++) {
         printf("npot_wrap_band_corners: %s lean %u band %u (%s", axes[a] & SGX_NPOT_WRAP_T_FLAG ? "s+t" : "s", lean, band,
                band == SGX_NPOT_BAND_TWO_SIDED ? "two-sided" : "one-sided, corner ");
         if (band != SGX_NPOT_BAND_TWO_SIDED)
            printf("%u", band - SGX_NPOT_BAND_ONE_SIDED);
         printf("): wrong pixels of %u, deciding corner 0 1 2 3:", reads / SGX_NPOT_BAND_CORNERS);
         for (unsigned c = 0; c < SGX_NPOT_BAND_CORNERS; c++)
            printf(" %u", wrong[a][lean][band][c]);
         printf("\n");
         for (unsigned c = 0; c < SGX_NPOT_BAND_CORNERS; c++) {
            /* two-sided right for every corner; one-sided for its own alone, and the others miss */
            if (band == SGX_NPOT_BAND_TWO_SIDED || band - SGX_NPOT_BAND_ONE_SIDED == c)
               EXPECT_EQ(wrong[a][lean][band][c], 0u) << "axes " << (unsigned)axes[a] << " lean " << lean << " band " << band << " corner " << c;
            else
               EXPECT_GT(wrong[a][lean][band][c], 0u) << "axes " << (unsigned)axes[a] << " lean " << lean << " band " << band << " corner " << c;
         }
      }
   printf("npot_wrap_band_corners: %u 2 x 2 tests decided apart by lean and plain\n", apart);
   printf("npot_wrap_band_corners: the branch taken (s, lean) in");
   for (unsigned band = 0; band < NW_CORNER_BANDS; band++)
      printf(" %u", taken_n[band]);
   printf(" of %u 2 x 2s near an edge, by band 0 1 2 3 4\n", quads);
   EXPECT_GT(reads, 10000u);
}

/* the reads a lowered program makes, compiled: two along one axis, four along two, twice that for a
 * LINEAR mip filter, and the sampler's own read beside them where a NEAREST filter may be picked */
TEST_F(sgx2_compile_test, npot_wrap_reads)
{
   npot_wrap_reads(false);
}

/* (the forms whose LOD comes from the derivatives, which the simulator has not) */
TEST_F(sgx2_compile_test, npot_wrap_reads_derivatives)
{
   npot_wrap_reads(true);
}

void
sgx2_compile_test::npot_wrap_reads(bool derivatives)
{
   static const struct {
      uint8_t axes, mirror, mip;
      bool mag, min, half, lod;
      unsigned reads;
      bool derivatives;
      uint8_t form; /* 0: FULL */
   } forms[] = {
      {SGX_NPOT_WRAP_S_FLAG, 0, SGX_NPOT_WRAP_MIP_NONE, true, true, false, false, 2, false},
      {SGX_NPOT_WRAP_S_FLAG | SGX_NPOT_WRAP_T_FLAG, SGX_NPOT_WRAP_T_FLAG, SGX_NPOT_WRAP_MIP_NONE, true, true, false, false, 4, false},
      {SGX_NPOT_WRAP_T_FLAG, 0, SGX_NPOT_WRAP_MIP_NEAREST, true, true, false, false, 2, true},
      {SGX_NPOT_WRAP_S_FLAG | SGX_NPOT_WRAP_T_FLAG, 0, SGX_NPOT_WRAP_MIP_LINEAR, true, true, false, false, 8, true},
      {SGX_NPOT_WRAP_S_FLAG, 0, SGX_NPOT_WRAP_MIP_NEAREST, true, false, true, false, 3, true},
      {SGX_NPOT_WRAP_S_FLAG, SGX_NPOT_WRAP_S_FLAG, SGX_NPOT_WRAP_MIP_LINEAR, true, true, false, true, 4, false},
      {SGX_NPOT_WRAP_T_FLAG, 0, SGX_NPOT_WRAP_MIP_NONE, false, true, false, false, 3, true},
      /* BAND: the fast read and the program's filter (with the derivatives: the band is the 2 x 2's), FLAT
       * the same without them; a NEAREST mipmap its LOD alone */
      {SGX_NPOT_WRAP_S_FLAG, 0, SGX_NPOT_WRAP_MIP_NONE, true, true, false, false, 3, true, SGX_NPOT_WRAP_FORM_BAND},
      {SGX_NPOT_WRAP_S_FLAG | SGX_NPOT_WRAP_T_FLAG, SGX_NPOT_WRAP_T_FLAG, SGX_NPOT_WRAP_MIP_NONE, true, true, false, false, 5, true, SGX_NPOT_WRAP_FORM_BAND},
      {SGX_NPOT_WRAP_S_FLAG | SGX_NPOT_WRAP_T_FLAG, 0, SGX_NPOT_WRAP_MIP_LINEAR, true, true, false, true, 9, true, SGX_NPOT_WRAP_FORM_BAND},
      {SGX_NPOT_WRAP_S_FLAG | SGX_NPOT_WRAP_T_FLAG, 0, SGX_NPOT_WRAP_MIP_LINEAR, true, true, false, false, 9, true, SGX_NPOT_WRAP_FORM_BAND},
      {SGX_NPOT_WRAP_S_FLAG, SGX_NPOT_WRAP_S_FLAG, SGX_NPOT_WRAP_MIP_LINEAR, true, true, false, true, 5, false, SGX_NPOT_WRAP_FORM_FLAT},
      {SGX_NPOT_WRAP_S_FLAG, 0, SGX_NPOT_WRAP_MIP_LINEAR, true, false, true, false, 3, true, SGX_NPOT_WRAP_FORM_BAND},
      {0, 0, SGX_NPOT_WRAP_MIP_LINEAR, false, false, false, false, 1, true, SGX_NPOT_WRAP_FORM_BAND},
   };

   for (unsigned i = 0; i < ARRAY_SIZE(forms); i++) {
      const auto &f = forms[i];

      if (f.derivatives != derivatives)
         continue;
      static struct sgx_npot_wrap nw;

      start_fragment();
      driver_options();
      nw = {};
      nw.axes = f.axes;
      nw.form = f.form ? f.form : SGX_NPOT_WRAP_FORM_FULL;
      nw.lod_fix = f.form && f.mip != SGX_NPOT_WRAP_MIP_NONE;
      nw.mirror = f.mirror;
      nw.mip = f.mip;
      nw.mag_linear = f.mag;
      nw.min_linear = f.min;
      nw.mag_half = f.half;
      nw.top = f.mip != SGX_NPOT_WRAP_MIP_NONE ? 5 : 0;
      nw.size[0] = 63;
      nw.size[1] = 57;
      /* (GL's default clamps) */
      nw.lod[1] = NW_MIN_LOD;
      nw.lod[2] = NW_MAX_LOD;
      nir_def *v = nir_load_var(&b, varying("v", 3, VARYING_SLOT_VAR0));
      nir_tex_instr *tex = nir_tex_instr_create(b.shader, f.lod ? 2 : 1);

      tex->op = f.lod ? nir_texop_txl : nir_texop_tex;
      tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
      tex->coord_components = 2;
      tex->dest_type = nir_type_float32;
      tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_trim_vector(&b, v, 2));
      if (f.lod)
         tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_channel(&b, v, 2));
      nir_def_init(&tex->instr, &tex->def, 4, 32);
      nir_builder_instr_insert(&b, &tex->instr);
      color(&tex->def);
      nir_divergence_analysis(b.shader);
      /* (a unit without an axis is left as it is) */
      struct sgx_npot_wrap none = {};
      ASSERT_FALSE(sgx_lower_npot_wrap(b.shader, &none, 1));
      ASSERT_TRUE(sgx_lower_npot_wrap(b.shader, &nw, 1));
      ASSERT_TRUE(compile()) << "form " << i << ": " << out.log;
      const std::string t = text();
      unsigned reads = 0;

      for (size_t p = 0; (p = t.find("smp.2d", p)) != std::string::npos; p++)
         reads++;
      EXPECT_EQ(reads, f.reads) << "form " << i << "\n" << t;
      EXPECT_EQ(t.find("fdsx") != std::string::npos, f.derivatives) << "form " << i << "\n" << t;
   }
}

/* a color mask keeping green and alpha, no blending: the products are the color and
 * nothing, then the kept bytes the tile and nothing */
TEST_F(sgx2_compile_test, color_mask_keeps_green_alpha)
{
   color(nir_imm_vec4(&b, 1.0, 0.5, 0.25, 1.0));
   extra_opts.blend = blend_opts(SGX2_BLEND_FUNC_ADD,
                                 SGX2_BLEND_FACTOR_ONE, SGX2_BLEND_FACTOR_ZERO,
                                 SGX2_BLEND_FUNC_ADD,
                                 SGX2_BLEND_FACTOR_ONE, SGX2_BLEND_FACTOR_ZERO);
   extra_opts.blend.keep = SGX2_BLEND_KEEP_G_FLAG | SGX2_BLEND_KEEP_A_FLAG;
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), blend_body(
      "sopwm r0, pa0, pa0 [skipinv c1=one c2=zero]\n"
      "sopwm r1, pa0, o0 [skipinv c1=zero c2=zero]\n"
      "sopwm r0, pa0, pa0 [skipinv mask=8 c1=one c2=zero]\n"
      "sopwm r1, pa0, o0 [skipinv mask=8 c1=zero c2=zero]\n"
      "sopwm r0, o0, o0 [skipinv mask=10 c1=one c2=zero]\n"
      "sopwm r1, o0, o0 [skipinv mask=10 c1=zero c2=zero]\n"
      "sop2 o0, r0, r1 [skipinv end_guess c1=one c2=one a1=one a2=one]\n"));
}

/* a color mask keeping blue with MAX: both operands' kept byte is the tile */
TEST_F(sgx2_compile_test, color_mask_keeps_blue_max)
{
   color(nir_imm_vec4(&b, 1.0, 0.5, 0.25, 1.0));
   extra_opts.blend = blend_opts(SGX2_BLEND_FUNC_MAX,
                                 SGX2_BLEND_FACTOR_ONE, SGX2_BLEND_FACTOR_ONE,
                                 SGX2_BLEND_FUNC_ADD,
                                 SGX2_BLEND_FACTOR_ONE, SGX2_BLEND_FACTOR_ONE);
   extra_opts.blend.keep = SGX2_BLEND_KEEP_B_FLAG;
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();
   EXPECT_NE(t.find("sopwm r0, o0, o0 [skipinv mask=1 c1=one c2=zero]\n"
                    "sopwm r1, o0, o0 [skipinv mask=1 c1=one c2=zero]\n"
                    "sop2 o0, r0, r1 [skipinv end_guess"),
             std::string::npos) << t;
}

/* RGB SUBTRACT with alpha REVERSE_SUBTRACT: the products trade the alpha
 * byte between r0 and r1 (atrade) so one final sop2 subtracts both ways */
TEST_F(sgx2_compile_test, blend_mixed_subtract_reverse)
{
   color(nir_imm_vec4(&b, 1.0, 0.5, 0.25, 1.0));
   extra_opts.blend = blend_opts(SGX2_BLEND_FUNC_SUBTRACT,
                                 SGX2_BLEND_FACTOR_ONE, SGX2_BLEND_FACTOR_ONE,
                                 SGX2_BLEND_FUNC_REVERSE_SUBTRACT,
                                 SGX2_BLEND_FACTOR_ONE, SGX2_BLEND_FACTOR_ONE);
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), blend_body(
      "sopwm r0, pa0, pa0 [skipinv c1=one c2=zero]\n"
      "sopwm r1, pa0, o0 [skipinv c1=zero c2=one]\n"
      "sopwm r1, pa0, pa0 [skipinv mask=8 c1=one c2=zero]\n"
      "sopwm r0, pa0, o0 [skipinv mask=8 c1=zero c2=one]\n"
      "sop2 o0, r0, r1 [skipinv end_guess c1=one c2=one cop=sub a1=one a2=one aop=sub]\n"));
}

/* a reverse subtract with SRC_ALPHA_SATURATE: asat cannot be traded by
 * swapping the sop2 operands, so the products form it first */
TEST_F(sgx2_compile_test, blend_reverse_saturate)
{
   color(nir_imm_vec4(&b, 1.0, 0.5, 0.25, 1.0));
   extra_opts.blend = blend_opts(SGX2_BLEND_FUNC_REVERSE_SUBTRACT,
                                 SGX2_BLEND_FACTOR_SRC_ALPHA_SATURATE,
                                 SGX2_BLEND_FACTOR_ONE,
                                 SGX2_BLEND_FUNC_ADD,
                                 SGX2_BLEND_FACTOR_ONE, SGX2_BLEND_FACTOR_ZERO);
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), blend_body(
      "sopwm r0, pa0, o0 [skipinv c1=asat c2=zero]\n"
      "sopwm r1, pa0, o0 [skipinv c1=zero c2=one]\n"
      "sopwm r0, pa0, pa0 [skipinv mask=8 c1=one c2=zero]\n"
      "sopwm r1, pa0, o0 [skipinv mask=8 c1=zero c2=zero]\n"
      "sop2 o0, r1, r0 [skipinv end_guess c1=one c2=one cop=sub a1=one a2=one]\n"));
}

/* CONSTANT_ALPHA / ONE_MINUS_CONSTANT_ALPHA: the alpha selector forms */
TEST_F(sgx2_compile_test, blend_constant_alpha)
{
   color(nir_imm_vec4(&b, 1.0, 0.5, 0.25, 1.0));
   extra_opts.blend = blend_opts(SGX2_BLEND_FUNC_ADD,
                                 SGX2_BLEND_FACTOR_CONST_ALPHA,
                                 SGX2_BLEND_FACTOR_ONE_MINUS_CONST_ALPHA,
                                 SGX2_BLEND_FUNC_ADD,
                                 SGX2_BLEND_FACTOR_CONST_ALPHA,
                                 SGX2_BLEND_FACTOR_ONE_MINUS_CONST_ALPHA,
                                 0x604080bfu);
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), blend_body(
      "limm r2, #1614839999 [skipinv]\n"
      "sopwm r0, pa0, r2 [skipinv c1=s2a c2=zero]\n"
      "sopwm r1, r2, o0 [skipinv c1=zero c2=1-s1a]\n"
      "sopwm r0, pa0, r2 [skipinv mask=8 c1=s2a c2=zero]\n"
      "sopwm r1, r2, o0 [skipinv mask=8 c1=zero c2=1-s1a]\n"
      "sop2 o0, r0, r1 [skipinv end_guess c1=one c2=one a1=one a2=one]\n"));
}

/* packpa (probes3: every pack from pa works): the pack reads the varying where it is */
TEST_F(sgx2_compile_test, varying_passthrough_pack_pa)
{
   nir_variable *v = varying("v", 4, VARYING_SLOT_VAR0);
   color(nir_load_var(&b, v));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), program(
      "pck pa0, pa0.zyxw, pa2\n"
      "or o0, pa0, #0 [skipinv end_guess]\n"
   ));
   EXPECT_EQ(out.n_temps, 0u);
   EXPECT_EQ(out.n_pa, 4u);
}

TEST_F(sgx2_compile_test, varying_passthrough)
{
   NO_SO();
   nir_variable *v = varying("v", 4, VARYING_SLOT_VAR0);
   color(nir_load_var(&b, v));
   ASSERT_TRUE(compile()) << out.log;
   /* without packpa: copied out of pa first, as round 33's pack from temporaries ran */
   EXPECT_EQ(text(), program(
      "or r0, pa0, #0 [skipinv]\n"
      "or r1, pa1, #0 [skipinv]\n"
      "or r2, pa2, #0 [skipinv]\n"
      "or r3, pa3, #0 [skipinv]\n"
      "pck pa0, r0.zyxw, r2\n"
      "or o0, pa0, #0 [skipinv end_guess]\n"
   ));
   EXPECT_EQ(out.code[out.n_code - 2], word(PCK_R0_R2_BGRA_LO, PCK_PA0_HI));
   EXPECT_EQ(out.n_temps, 4u);
   EXPECT_EQ(out.n_pa, 4u);
   EXPECT_EQ(out.n_iters, 1u);
}

TEST_F(sgx2_compile_test, mad)
{
   nir_variable *x = varying("x", 4, VARYING_SLOT_VAR0);
   nir_variable *y = varying("y", 4, VARYING_SLOT_VAR1);
   nir_variable *z = varying("z", 4, VARYING_SLOT_VAR2);
   color(nir_fadd(&b, nir_fmul(&b, nir_load_var(&b, x), nir_load_var(&b, y)),
                   nir_load_var(&b, z)));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), program(
      "fma r0, pa0, pa4, pa8\n"
      "fma r2, pa2, pa6, pa10\n"
      "pck pa0, r0.zyxw, r2\n"
      "or o0, pa0, #0 [skipinv end_guess]\n"
   ));
   EXPECT_EQ(out.code[out.n_code - 2], word(PCK_R0_R2_BGRA_LO, PCK_PA0_HI));
}

/* a scalar constant used by a vector op: one register, read by each pair op as a broadcast of
 * its X lane (the class's vector-or-X form), and the one copy serves both pairs */
TEST_F(sgx2_compile_test, scalar_constant_is_one_broadcast_register)
{
   nir_variable *x = varying("x", 4, VARYING_SLOT_VAR0);
   color(nir_fmul_imm(&b, nir_load_var(&b, x), 0.5));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), program(
      "limm r0, #1056964608 [skipinv]\n"
      "fmul r2, pa0, r0.x\n"
      /* (not in r0: lane 1 would read r0.x, which lane 0 writes; s2_inplace_lane_clash) */
      "fmul r4, pa2, r0.x\n"
      "pck pa0, r2.zyxw, r4\n"
      "or o0, pa0, #0 [skipinv end_guess]\n"
   ));
}

/* a swizzled pair read by fma (which has no lane selects) is copied into a pair
 * of its own once, and a second read of the same lanes reuses the copy */
TEST_F(sgx2_compile_test, swizzled_source_copy_is_reused)
{
   NO_PA_REUSE();
   nir_variable *x = varying("x", 2, VARYING_SLOT_VAR0);
   nir_variable *y = varying("y", 2, VARYING_SLOT_VAR1);
   nir_variable *z = varying("z", 2, VARYING_SLOT_VAR2);
   nir_def *s = nir_swizzle(&b, nir_load_var(&b, x), SWZ_YX, 2);
   nir_def *vy = nir_load_var(&b, y), *vz = nir_load_var(&b, z);
   /* (each operand built first, in this order, whatever the C++ compiler's argument order) */
   nir_def *m0 = nir_ffma(&b, s, vy, vz);
   nir_def *m1 = nir_ffma(&b, s, vz, vy);
   nir_def *m = nir_fmul(&b, m0, m1);
   color(nir_vec4(&b, nir_channel(&b, m, 0), nir_channel(&b, m, 1), nir_imm_float(&b, 0.0f),
                   nir_imm_float(&b, 1.0f)));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), program(
      "or r0, pa1, #0 [skipinv]\n"
      "or r1, pa0, #0 [skipinv]\n"
      "fma r2, r0, pa2, pa4\n"
      "fma r0, r0, pa4, pa2\n"
      "fmul r0, r2, r0\n"
      /* the color's x, y are read where they are; only its constants take a pair */
      "limm r2, #0 [skipinv]\n"
      "limm r3, #1065353216 [skipinv]\n"
      "pck pa0, r0.zyxw, r2\n"
      "or o0, pa0, #0 [skipinv end_guess]\n"
   ));
}

/* a swizzled ffma of three lanes: the second pair's word writes its lane 0 alone (the mask).
 * (fma's lane select makes the fma form as short, four words, and it is taken then: nofmavy keeps
 * this form; swizzled_ffma_of_three_lanes_reads_through_the_select) */
TEST_F(sgx2_compile_test, swizzled_ffma_of_three_lanes_masks_its_last_pair)
{
   extra_opts.debug2 = SGX_DBG2_NO_FMA_VY;
   nir_variable *x = varying("x", 4, VARYING_SLOT_VAR0);
   nir_variable *y = varying("y", 4, VARYING_SLOT_VAR1);
   nir_variable *z = varying("z", 4, VARYING_SLOT_VAR2);
   nir_def *s = nir_swizzle(&b, nir_load_var(&b, x), SWZ_ZXW, 3);
   nir_def *vy = nir_trim_vector(&b, nir_load_var(&b, y), 3);
   nir_def *vz = nir_trim_vector(&b, nir_load_var(&b, z), 3);
   nir_def *m = nir_ffma(&b, s, vy, vz);
   color(nir_vec4(&b, nir_channel(&b, m, 0), nir_channel(&b, m, 1), nir_channel(&b, m, 2),
                   nir_imm_float(&b, 1.0f)));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), program(
      "movi i0, pa2.xzyx, pa0\n"
      "movi i1, pa8.xyzx, pa10\n"
      "fmad4 r0, pa4.p4, i0.p4, i1.p4 [h11=1]\n"
      "fmad4 r2.x, pa4.p2, i0.p11, i1.p11 [h11=1]\n"
      /* an opaque color: alpha packs from any lane and the move on sets its byte */
      "pck pa0, r0.zyxx, r2\n"
      "limm r0, #4278190080 [skipinv]\n"
      "or o0, pa0, r0 [skipinv end_guess]\n"
   ));
}

static unsigned
vy_count(const std::string &t, const char *what)
{
   unsigned n = 0;

   for (size_t at = t.find(what); at != std::string::npos; at = t.find(what, at + 1))
      n++;
   return n;
}

/* the same by default: the second pair's lane 0 reads x.w (pa3, the pair's second register)
 * through fma's lane select (.vy), with no copy; four words, as the staged form, and no internal
 * register */
TEST_F(sgx2_compile_test, swizzled_ffma_of_three_lanes_reads_through_the_select)
{
   nir_variable *x = varying("x", 4, VARYING_SLOT_VAR0);
   nir_variable *y = varying("y", 4, VARYING_SLOT_VAR1);
   nir_variable *z = varying("z", 4, VARYING_SLOT_VAR2);
   nir_def *s = nir_swizzle(&b, nir_load_var(&b, x), SWZ_ZXW, 3);
   nir_def *vy = nir_trim_vector(&b, nir_load_var(&b, y), 3);
   nir_def *vz = nir_trim_vector(&b, nir_load_var(&b, z), 3);
   nir_def *m = nir_ffma(&b, s, vy, vz);
   color(nir_vec4(&b, nir_channel(&b, m, 0), nir_channel(&b, m, 1), nir_channel(&b, m, 2),
                   nir_imm_float(&b, 1.0f)));
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();

   EXPECT_EQ(vy_count(t, "pa2.vy"), 1u) << t;
   EXPECT_EQ(vy_count(t, "movi"), 0u) << t;
   EXPECT_EQ(vy_count(t, "or r2, pa3"), 0u) << t;
   EXPECT_EQ(out.n_code, 8u) << t;
}

/* a scalar multiply-add of a vec4 varying's odd components (x.y * x.w + x.x): both factors are
 * pairs' second registers, read by lane 0 through the selects (.vy) with no copy */
#define VY_SCALAR_WORDS 8u /* (the splatted color takes four copies for the pack) */
TEST_F(sgx2_compile_test, scalar_ffma_of_odd_components_reads_through_the_select)
{
   nir_variable *x = varying("x", 4, VARYING_SLOT_VAR0);
   nir_def *v = nir_load_var(&b, x);
   nir_def *m = nir_ffma(&b, nir_channel(&b, v, 1), nir_channel(&b, v, 3), nir_channel(&b, v, 0));
   color(nir_vec4(&b, m, m, m, m));
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();

   EXPECT_EQ(vy_count(t, "pa0.vy"), 1u) << t;
   EXPECT_EQ(vy_count(t, "pa2.vy"), 1u) << t;
   EXPECT_EQ(vy_count(t, ", pa1, #0"), 0u) << t;
   EXPECT_EQ(vy_count(t, ", pa3, #0"), 0u) << t;
   EXPECT_LE(out.n_code, VY_SCALAR_WORDS) << t;
}

/* SGX_COMPILER_DEBUG2=nofmavy: the odd factors copied into pairs first, as before */
TEST_F(sgx2_compile_test, scalar_ffma_of_odd_components_nofmavy_copies)
{
   extra_opts.debug2 = SGX_DBG2_NO_FMA_VY;
   nir_variable *x = varying("x", 4, VARYING_SLOT_VAR0);
   nir_def *v = nir_load_var(&b, x);
   nir_def *m = nir_ffma(&b, nir_channel(&b, v, 1), nir_channel(&b, v, 3), nir_channel(&b, v, 0));
   color(nir_vec4(&b, m, m, m, m));
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();

   EXPECT_EQ(vy_count(t, ".vy"), 0u) << t;
   EXPECT_GT(out.n_code, VY_SCALAR_WORDS) << t;
}

#define VS_VY_B_WORDS 11u

/* a vertex program's multiply-add of a computed value's odd component (a.x * t.y + a.z, t = a * c):
 * t.y is its pair's second register, read by lane 0 through srcb's lane select (r.vy) with no copy.
 * srca's select is not used on the input pair (wrong on the tablet: s2_fma); novsvyb: no select,
 * a copy as before */

TEST_F(sgx2_compile_test, vertex_ffma_reads_a_temporary_odd_register_through_srcb_select)
{
   for (unsigned off = 0; off < 2; off++) {
      SCOPED_TRACE(off ? "novsvyb" : "default");
      start_vertex();
      extra_opts.debug2 = off ? SGX_DBG2_NO_VS_VY_B : 0;
      nir_variable *ia = var(nir_var_shader_in, glsl_vec4_type(), "a", VERT_ATTRIB_GENERIC0);
      nir_variable *ic = var(nir_var_shader_in, glsl_vec4_type(), "c", VERT_ATTRIB_GENERIC1);
      nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(), "gl_Position",
                              VARYING_SLOT_POS);
      nir_def *a = nir_load_var(&b, ia);
      nir_def *tv = nir_fmul(&b, a, nir_load_var(&b, ic));
      nir_def *m = nir_ffma(&b, nir_channel(&b, a, 0), nir_channel(&b, tv, 1), nir_channel(&b, a, 2));
      nir_store_var(&b, pos, nir_vec4(&b, m, nir_channel(&b, tv, 3), nir_channel(&b, tv, 0), m), 0xf);
      ASSERT_TRUE(compile()) << out.log;
      std::string s = text();

      EXPECT_EQ(vy_count(s, "pa0.vy") + vy_count(s, "pa2.vy") + vy_count(s, "pa4.vy") +
                vy_count(s, "pa6.vy"), 0u) << s;
      EXPECT_EQ(vy_count(s, ".vy"), off ? 0u : 1u) << s;
      EXPECT_EQ(out.n_code, VS_VY_B_WORDS + off) << s; /* (the copy) */
   }
}

/* a swizzled ffma of four lanes: two movi stage the swizzled factor and the addend, two
 * class 0x03 multiply-adds; the second ffma's factor is still in i0 */
TEST_F(sgx2_compile_test, swizzled_ffma_is_a_staged_multiply_add)
{
   PIN_REGISTERS();
   nir_variable *x = varying("x", 4, VARYING_SLOT_VAR0);
   nir_variable *y = varying("y", 4, VARYING_SLOT_VAR1);
   nir_variable *z = varying("z", 4, VARYING_SLOT_VAR2);
   nir_def *s = nir_swizzle(&b, nir_load_var(&b, x), SWZ_ZXWY, 4);
   nir_def *vy = nir_load_var(&b, y), *vz = nir_load_var(&b, z);
   nir_def *m0 = nir_ffma(&b, s, vy, vz);
   nir_def *m1 = nir_ffma(&b, s, vz, vy);
   color(nir_fmul(&b, m0, m1));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), program(
      "movi i0, pa2.xzyw, pa0\n"
      "movi i1, pa8.xyzw, pa10\n"
      "fmad4 r0, pa4.p4, i0.p4, i1.p4 [h11=1]\n"
      "fmad4 r2, pa4.p11, i0.p11, i1.p11 [h11=1]\n"
      "movi i1, pa4.xyzw, pa6\n"
      "fmad4 r4, pa8.p4, i0.p4, i1.p4 [h11=1]\n"
      "fmad4 r6, pa8.p11, i0.p11, i1.p11 [h11=1]\n"
      "fmul r8, r0, r4\n"
      "fmul r0, r2, r6\n"
      "pck pa0, r8.zyxw, r0\n"
      "or o0, pa0, #0 [skipinv end_guess]\n"
   ));
}

/* pairsa: a literal is an sa slot the driver fills, read straight from bank 3 by fma's srcb and
 * addend (srca has no bank 3); two different literals of a pair take two slots in a row */
TEST_F(sgx2_compile_test, pair_sa_reads_literals_from_bank_3)
{
   extra_opts.pair_sa = true;
   nir_variable *x = varying("x", 4, VARYING_SLOT_VAR0);
   color(nir_ffma(&b, nir_load_var(&b, x), nir_imm_vec4(&b, 0.4f, 0.4f, 0.4f, 0.4f),
                   nir_imm_vec4(&b, 0.05f, 0.05f, 0.25f, 0.5f)));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), program(
      "fma r0, pa0, b3_10.x, b3_12.x\n"
      "fma r2, pa2, b3_10.x, b3_14\n"
      "pck pa0, r0.zyxw, r2\n"
      "or o0, pa0, #0 [skipinv end_guess]\n"
   ));
   unsigned lits = 0;
   for (unsigned i = 0; i < out.n_consts; i++)
      lits += out.consts[i].fmt == 0x11;
   EXPECT_EQ(lits, 4u);
}

/* iregs: a vec4 chain stays in the internal registers, one four-lane word an op; the last op
 * writes its pairs */
TEST_F(sgx2_compile_test, iregs_chain_is_four_lane_words)
{
   extra_opts.pair_sa = true;
   extra_opts.iregs = true;
   nir_variable *x = varying("x", 4, VARYING_SLOT_VAR0);
   nir_def *v = nir_load_var(&b, x);
   nir_def *t = nir_fmul(&b, v, nir_imm_vec4(&b, 0.5f, 0.5f, 0.5f, 0.5f));
   t = nir_ffma(&b, nir_swizzle(&b, t, SWZ_ZWXY, 4),
                nir_imm_vec4(&b, 0.25f, 0.25f, 0.25f, 0.25f), t);
   t = nir_fadd(&b, nir_swizzle(&b, t, SWZ_YZWX, 4), v);
   color(nir_fmul(&b, t, t));
   ASSERT_TRUE(compile()) << out.log;
   /* the multiply-add reads t.zwxy by B's code 17; t.yzwx (no code) goes in the add's srcb,
    * whose selects take any lanes, and v to the addend through 1.0 * v; t * t has both
    * sources internal, so it is four lanes and then 1.0 times them into its pairs; every word
    * before the last read of i0 carries h11, nosched (s2_ireg_nosched) */
   EXPECT_EQ(text(), program(
      "fmul r120, b3_10, pa0 [h9_11=7 h14=0]\n"
      "fmad4 r122, b3_12.p0, i0.p17, i0.p4 [h9_10=3 h11=1]\n"
      "fmul r120, b3_14, pa0 [h9_11=7 h14=0]\n"
      "fadd r124, r120, r122.x [l15_17=1 l19_21=5 h9_11=7 h18=0 h21=0]\n"
      "fmul r120, r124, r124 [h9_11=7]\n"
      "fmul r0, b3_14, r120 [h9_11=4 h14=0]\n"
      "fmul r2, b3_14, r120 [l15_17=2 l19_21=1 h14=0]\n"
      "pck pa0, r0.zyxw, r2\n"
      "or o0, pa0, #0 [skipinv end_guess]\n"
   ));
}

/* class 0x01 reads a swizzle that crosses pairs through srcb's lane selects: no copy */
TEST_F(sgx2_compile_test, swizzled_source_is_read_through_lane_selects)
{
   PIN_REGISTERS();
   nir_variable *x = varying("x", 4, VARYING_SLOT_VAR0);
   nir_variable *y = varying("y", 4, VARYING_SLOT_VAR1);
   nir_variable *z = varying("z", 4, VARYING_SLOT_VAR2);
   nir_def *s = nir_swizzle(&b, nir_load_var(&b, x), SWZ_ZXWY, 4);
   nir_def *sy = nir_fadd(&b, s, nir_load_var(&b, y));
   nir_def *sz = nir_fadd(&b, s, nir_load_var(&b, z));
   color(nir_fmul(&b, sy, sz));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), program(
      "fadd r0, pa4, pa0.x [l15_17=2]\n"
      "fadd r2, pa6, pa0 [l15_17=3]\n"
      "fadd r4, pa8, pa0.x [l15_17=2]\n"
      "fmul r6, r0, r4\n"
      "fadd r0, pa10, pa0 [l15_17=3]\n"
      "fmul r4, r2, r0\n"
      "pck pa0, r6.zyxw, r4\n"
      "or o0, pa0, #0 [skipinv end_guess]\n"
   ));
}

/* a value read only in another order is written in that order (s2_plan_layouts): max(t1.yxwz, z)
 * read as .yxwz is held swapped, so it reads t1 as it is and only the attribute z is copied */
TEST_F(sgx2_compile_test, swizzled_value_is_written_in_its_readers_order)
{
   NO_PA_REUSE();
   nir_variable *x = varying("x", 4, VARYING_SLOT_VAR0);
   nir_variable *y = varying("y", 4, VARYING_SLOT_VAR1);
   nir_variable *z = varying("z", 4, VARYING_SLOT_VAR2);
   static const unsigned swap[4] = {1, 0, 3, 2};
   nir_def *t1 = nir_fmul(&b, nir_load_var(&b, x), nir_load_var(&b, y));
   nir_def *t2 = nir_fmax(&b, nir_swizzle(&b, t1, swap, 4), nir_load_var(&b, z));
   color(nir_fmin(&b, nir_swizzle(&b, t2, swap, 4), nir_load_var(&b, z)));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), program(
      "fmul r0, pa0, pa4\n"
      "fmul r2, pa2, pa6\n"
      "fmax r4, r2, pa10.x [l15_17=1]\n"
      "fmax r2, r0, pa8.x [l15_17=1]\n"
      "fmin r0, r2, pa8\n"
      "fmin r2, r4, pa10\n"
      "pck pa0, r0.zyxw, r2\n"
      "or o0, pa0, #0 [skipinv end_guess]\n"
   ));
}

TEST_F(sgx2_compile_test, dot)
{
   nir_variable *x = varying("x", 4, VARYING_SLOT_VAR0);
   nir_variable *y = varying("y", 4, VARYING_SLOT_VAR1);
   nir_def *d = nir_fdot4(&b, nir_load_var(&b, x), nir_load_var(&b, y));
   color(nir_vec4(&b, d, d, d, d));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), program(
      "movi i0, pa4.xyzw, pa6\n"
      "fdp4 r0.x, pa0.xyzw, i0.xyzw\n"
      "or r2, r0, #0 [skipinv]\n"
      "or r3, r0, #0 [skipinv]\n"
      "or r4, r0, #0 [skipinv]\n"
      "or r5, r0, #0 [skipinv]\n"
      "pck pa0, r2.zyxw, r4\n"
      "or o0, pa0, #0 [skipinv end_guess]\n"
   ));
}

TEST_F(sgx2_compile_test, rcp)
{
   nir_variable *x = varying("x", 4, VARYING_SLOT_VAR0);
   color(nir_frcp(&b, nir_load_var(&b, x)));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), program(
      "frcp r0.x, pa0.x\n"
      "frcp r0.y, pa0.y\n"
      "frcp r2.x, pa2.x\n"
      "frcp r2.y, pa2.y\n"
      "pck pa0, r0.zyxw, r2\n"
      "or o0, pa0, #0 [skipinv end_guess]\n"
   ));
   EXPECT_EQ(out.code[out.n_code - 2], word(PCK_R0_R2_BGRA_LO, PCK_PA0_HI));
}

/* floor_fract's temporaries: 8 with SGX_COMPILER_DEBUG2=noinplace, 6 with nopareuse */
#define FLOOR_FRACT_TEMPS 4u

TEST_F(sgx2_compile_test, floor_fract)
{
   nir_variable *x = varying("x", 4, VARYING_SLOT_VAR0);
   nir_def *v = nir_load_var(&b, x);
   color(nir_fadd(&b, nir_ffloor(&b, v), nir_ffract(&b, v)));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), program(
      /* each floor is x - fract(x), then min(x - fract(x), x) so that the floor of an infinity is
       * the infinity (903ef70b9; this expectation predates it). Each fsub and fadd writes the pair
       * of the fraction it reads last (s2_inplace_ok) */
      "ffrc r0, pa0, pa0 [h2=0 h9_11=7]\n"
      "fsub r0, pa0, r0\n"
      "fmin r2, r0, pa0\n"
      "ffrc r0, pa0, pa0 [h2=0 h9_11=7]\n"
      "fadd r0, r2, r0\n"
      "ffrc r2, pa2, pa2 [h2=0 h9_11=7]\n"
      "fsub r2, pa2, r2\n"
      /* (the second floor in pa0, dead once its fraction is taken: s2_pa_reuse_scan) */
      "fmin pa0, r2, pa2\n"
      "ffrc r2, pa2, pa2 [h2=0 h9_11=7]\n"
      "fadd r2, pa0, r2\n"
      "pck pa0, r0.zyxw, r2\n"
      "or o0, pa0, #0 [skipinv end_guess]\n"
   ));
   EXPECT_EQ(out.n_temps, FLOOR_FRACT_TEMPS);
}

TEST_F(sgx2_compile_test, compare_value)
{
   nir_variable *x = varying("x", 4, VARYING_SLOT_VAR0);
   nir_variable *y = varying("y", 4, VARYING_SLOT_VAR1);
   nir_def *c = nir_b2f32(&b, nir_flt(&b, nir_load_var(&b, x), nir_load_var(&b, y)));
   color(c);
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), program(
      "or r0, pa0, #0 [skipinv]\n"
      "or r2, pa4, #0 [skipinv]\n"
      "testmask.fsub.lt.dword r4, r0, r2 [skipinv nosched h12_15=8]\n"
      "or r0, r4, #0 [skipinv]\n"
      "or r2, pa1, #0 [skipinv]\n"
      "or r4, pa5, #0 [skipinv]\n"
      "testmask.fsub.lt.dword r6, r2, r4 [skipinv nosched h12_15=8]\n"
      "or r1, r6, #0 [skipinv]\n"
      "or r2, pa2, #0 [skipinv]\n"
      "or r4, pa6, #0 [skipinv]\n"
      "testmask.fsub.lt.dword r6, r2, r4 [skipinv nosched h12_15=8]\n"
      "or r2, r6, #0 [skipinv]\n"
      "or r4, pa3, #0 [skipinv]\n"
      "or r6, pa7, #0 [skipinv]\n"
      "testmask.fsub.lt.dword r8, r4, r6 [skipinv nosched h12_15=8]\n"
      "or r3, r8, #0 [skipinv]\n"
      "pck pa0, r0.zyxw, r2\n"
      "or o0, pa0, #0 [skipinv end_guess]\n"
   ));
   EXPECT_EQ(out.code[out.n_code - 2], word(PCK_R0_R2_BGRA_LO, PCK_PA0_HI));
}

/* a short if becomes a select (nir_opt_peephole_select), which compiles as
 * arithmetic (sgx_nir.c usse2_fcsel_instr): the condition made 1.0 / 0.0 by a
 * testmask, then c * x + (1 - c) * y, no select word */
TEST_F(sgx2_compile_test, select_is_arithmetic)
{
   nir_variable *x = varying("x", 4, VARYING_SLOT_VAR0);
   nir_variable *y = varying("y", 4, VARYING_SLOT_VAR1);
   nir_variable *col =
      var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor", FRAG_RESULT_COLOR);
   nir_def *vx = nir_load_var(&b, x), *vy = nir_load_var(&b, y);
   nir_push_if(&b, nir_flt(&b, nir_channel(&b, vx, 0), nir_channel(&b, vy, 0)));
   nir_store_var(&b, col, vx, 0xf);
   nir_push_else(&b, NULL);
   nir_store_var(&b, col, vy, 0xf);
   nir_pop_if(&b, NULL);
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();
   EXPECT_EQ(t.find("sel "), std::string::npos) << t;
   EXPECT_NE(t.find("testmask.fsub.lt"), std::string::npos) << t;
   EXPECT_EQ(t.find("testmask.fsub.ne"), std::string::npos) << t;
   /* the blend: fma words, or an fmad4 chain in the internal registers (iregs) */
   EXPECT_TRUE(t.find("fma ") != std::string::npos || t.find("fmad4 ") != std::string::npos) << t;
}

static unsigned
testmasks(const std::string &t)
{
   unsigned n = 0;
   for (size_t at = t.find("testmask"); at != std::string::npos; at = t.find("testmask", at + 1))
      n++;
   return n;
}

/* two selects by one test of a uniform and a constant (an indexed array's select chain) */
static void
two_selects_shader(nir_builder *b, nir_variable *x, nir_variable *y, nir_variable *col)
{
   nir_def *vx = nir_load_var(b, x), *vy = nir_load_var(b, y);
   nir_def *u = nir_load_uniform(b, 1, 32, nir_imm_int(b, 0), .base = 0,
                                 .range = 1, .dest_type = nir_type_float32);
   nir_def *c = nir_flt(b, u, nir_imm_float(b, 2.0f));
   nir_def *s0 = nir_bcsel(b, c, nir_channel(b, vx, 0), nir_channel(b, vy, 0));
   nir_def *s1 = nir_bcsel(b, c, nir_channel(b, vx, 1), nir_channel(b, vy, 1));
   nir_store_var(b, col, nir_vec4(b, s0, s1, s0, s1), 0xf);
}

/* where the registers do not run short the test is computed once for each of its forms (c and
 * 1 - c) and kept (sgx_compile_remat) */
TEST_F(sgx2_compile_test, uniform_test_kept_while_registers_last)
{
   constexpr unsigned TEST_FORMS = 2;

   two_selects_shader(&b, varying("x", 4, VARYING_SLOT_VAR0), varying("y", 4, VARYING_SLOT_VAR1),
                      var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor", FRAG_RESULT_COLOR));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(out.remat, SGX_REMAT_NONE);
   EXPECT_LE(testmasks(text()), TEST_FORMS) << text();
}

/* tests each read by a select at the program's start and by one at its end, in the other order */
static void
long_lived_tests_shader(nir_builder *b, unsigned tests, nir_variable *x, nir_variable *y,
                        nir_variable *col)
{
   constexpr unsigned COMPS = 4;
   nir_def *vx = nir_load_var(b, x), *vy = nir_load_var(b, y);
   std::vector<nir_def *> c(tests);
   nir_def *sum = nir_channel(b, vx, 0);

   for (unsigned k = 0; k < tests; k++) {
      nir_def *u = nir_load_uniform(b, 1, 32, nir_imm_int(b, 0), .base = (int)k, .range = 1,
                                    .dest_type = nir_type_float32);
      c[k] = nir_flt(b, u, nir_channel(b, vy, k % COMPS));
   }
   for (unsigned k = 0; k < 2 * tests; k++) {
      nir_def *test = c[k < tests ? k : 2 * tests - 1 - k];

      sum = nir_fmul(b, sum, nir_bcsel(b, test, nir_channel(b, vx, k % COMPS), sum));
   }
   nir_store_var(b, col, nir_vec4(b, sum, sum, sum, sum), 0xf);
}

/* 24 kept do not compile; 10 kept take more registers than the fast window has, but computed again
 * more than twice the words */
constexpr unsigned TESTS_PAST_THE_REGISTERS = 24, TESTS_PAST_THE_WINDOW = 10;

TEST_F(sgx2_compile_test, uniform_tests_recomputed_when_keeping_them_fails)
{
   long_lived_tests_shader(&b, TESTS_PAST_THE_REGISTERS, varying("x", 4, VARYING_SLOT_VAR0),
                           varying("y", 4, VARYING_SLOT_VAR1),
                           var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                               FRAG_RESULT_COLOR));
   /* (also when an earlier compile chose to keep them) */
   extra_opts.remat = SGX_REMAT_KEEPS;
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(out.remat, SGX_REMAT_USES);
}

/* both programs made and the cheaper kept, then each as an earlier compile chose it */
class sgx2_remat_choice_test : public sgx2_compile_test,
                               public ::testing::WithParamInterface<enum sgx_remat> {};

TEST_P(sgx2_remat_choice_test, past_the_fast_window)
{
   constexpr unsigned KEPT_TEMPS_MIN = 2 * TESTS_PAST_THE_WINDOW;
   const enum sgx_remat given = GetParam();
   long_lived_tests_shader(&b, TESTS_PAST_THE_WINDOW, varying("x", 4, VARYING_SLOT_VAR0),
                           varying("y", 4, VARYING_SLOT_VAR1),
                           var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                               FRAG_RESULT_COLOR));
   extra_opts.remat = given;
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(out.remat, given == SGX_REMAT_NONE ? SGX_REMAT_KEEPS : given) << out.n_temps;
   if (given != SGX_REMAT_USES)
      EXPECT_GE(out.n_temps, KEPT_TEMPS_MIN) << out.n_code;
   else
      EXPECT_LT(out.n_temps, KEPT_TEMPS_MIN) << out.n_code;
}

INSTANTIATE_TEST_SUITE_P(given, sgx2_remat_choice_test,
                         ::testing::Values(SGX_REMAT_NONE, SGX_REMAT_KEEPS, SGX_REMAT_USES));

/* SGX_COMPILER_DEBUG2=rematalways: the test is computed again at each use, not held in a register
 * pair from the first use to the last, as before */
TEST_F(sgx2_compile_test, uniform_test_recomputed_at_each_use)
{
   two_selects_shader(&b, varying("x", 4, VARYING_SLOT_VAR0), varying("y", 4, VARYING_SLOT_VAR1),
                      var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor", FRAG_RESULT_COLOR));
   extra_opts.debug2 = SGX_DBG2_REMAT_ALWAYS;
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();
   unsigned n = testmasks(t);
   /* the test is computed where each select reads it (twice a select: c * x and 1 - c), 4 reads
    * of the 1.0 / 0.0 for the two selects; the color's vec reads each select twice, one
    * instruction, so the selects are not computed again for it. Held, it would be 2 */
   constexpr unsigned TESTS_PER_READ = 1, READS = 4;
   EXPECT_EQ(n, TESTS_PER_READ * READS) << t;
}

/* u[i] of a uniform vec4 array at an index known only at run time (st's load_uniform after
 * sgx_program.c rescale_uniform: offset, base and range in components): one read of each element
 * and a chain of selects (uniform_ladder_instr). SGX_COMPILER_DEBUG2=nouladder leaves it to the
 * backend, which refuses it */
constexpr unsigned LADDER_ELEMS = 4, LADDER_COMPS = 4, LADDER_INDEX_K = 16;

static void
uniform_ladder_shader(nir_builder *b, nir_variable *col)
{
   nir_def *i = nir_load_uniform(b, 1, 32, nir_imm_int(b, 0), .base = LADDER_INDEX_K,
                                 .range = 1, .dest_type = nir_type_int32);
   nir_def *u = nir_load_uniform(b, LADDER_COMPS, 32, nir_imul_imm(b, i, LADDER_COMPS),
                                 .base = 0, .range = LADDER_ELEMS * LADDER_COMPS,
                                 .dest_type = nir_type_float32);
   nir_store_var(b, col, u, 0xf);
}

TEST_F(sgx2_compile_test, uniform_array_dynamic_index_ladder)
{
   uniform_ladder_shader(&b, var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                                 FRAG_RESULT_COLOR));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(out.log ? strstr(out.log, "indexed uniform") : nullptr, nullptr) << out.log;
}

TEST_F(sgx2_compile_test, uniform_array_dynamic_index_refused_without_ladder)
{
   extra_opts.debug2 |= SGX_DBG2_NO_UNIFORM_LADDER;
   uniform_ladder_shader(&b, var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor",
                                 FRAG_RESULT_COLOR));
   EXPECT_FALSE(compile());
   EXPECT_NE(strstr(out.log, "indexed uniform array"), nullptr) << out.log;
}

/* An int uniform (a loop bound, dEQP's ui_four) is not hoisted into the draw's secondary: the
 * hoisted values are worked out from the constant buffer's words as they are (sgx_hoist_eval),
 * where an int is its integer bits, and the program reads it as a float. A float uniform the
 * same program reads is hoisted as before */
constexpr unsigned HOIST_INT_K = 0, HOIST_FLOAT_K = 4;

TEST_F(sgx2_compile_test, int_uniform_not_hoisted)
{
   nir_variable *x = varying("x", 4, VARYING_SLOT_VAR0);
   nir_def *vx = nir_load_var(&b, x);
   nir_def *n = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = HOIST_INT_K, .range = 1,
                                 .dest_type = nir_type_int32);
   nir_def *f = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = HOIST_FLOAT_K,
                                 .range = 1, .dest_type = nir_type_float32);
   nir_def *a = nir_fmul(&b, nir_channel(&b, vx, 0), nir_i2f32(&b, n));
   nir_def *m = nir_fmul(&b, nir_channel(&b, vx, 1), f);
   color(nir_vec4(&b, a, m, a, m));
   const uint32_t values[] = {4u, 0, 0, 0, 0x40400000u /* 3.0 */};
   extra_opts.sec_sa = true;
   extra_opts.hoist_uniforms = true;
   extra_opts.uniform_immediates = true;
   extra_opts.uniform_values = values;
   extra_opts.uniform_dwords = ARRAY_SIZE(values);
   ASSERT_TRUE(compile()) << out.log;
   bool float_hoisted = false;
   for (unsigned k = 0; k < out.n_hoist; k++)
      for (unsigned i = 0; i < out.hoist[k].n_src; i++) {
         if (out.hoist[k].src[i].kind != SGX_HOIST_SRC_UNIFORM)
            continue;
         EXPECT_NE(out.hoist[k].src[i].index, HOIST_INT_K) << "node " << k;
         float_hoisted |= out.hoist[k].src[i].index == HOIST_FLOAT_K;
      }
   EXPECT_TRUE(float_hoisted) << text();
}

/* a then-side too long to flatten (more than peephole_select's limit of 200
 * instructions) stays a branch: test into p0, (!p0) br over it */
constexpr unsigned LONG_BRANCH_MULS = 210;

TEST_F(sgx2_compile_test, if_else_branches)
{
   nir_variable *x = varying("x", 4, VARYING_SLOT_VAR0);
   nir_variable *y = varying("y", 4, VARYING_SLOT_VAR1);
   nir_variable *col =
      var(nir_var_shader_out, glsl_vec4_type(), "gl_FragColor", FRAG_RESULT_COLOR);
   nir_def *vx = nir_load_var(&b, x), *vy = nir_load_var(&b, y);
   nir_push_if(&b, nir_flt(&b, nir_channel(&b, vx, 0), nir_channel(&b, vy, 0)));
   nir_def *v = nir_channel(&b, vx, 1);
   for (unsigned i = 0; i < LONG_BRANCH_MULS; i++)
      v = nir_fmul(&b, v, nir_channel(&b, vy, 1));
   nir_store_var(&b, col, nir_vec4(&b, v, v, v, v), 0xf);
   nir_push_else(&b, NULL);
   nir_store_var(&b, col, vy, 0xf);
   nir_pop_if(&b, NULL);
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();
   EXPECT_EQ(t.substr(0, t.find("fmul")),
             START + std::string("or r0, pa4, #0 [skipinv]\n"
                                 "or r1, pa5, #0 [skipinv]\n"
                                 "or r2, pa6, #0 [skipinv]\n"
                                 "or r3, pa7, #0 [skipinv]\n"
                                 "or r4, pa0, #0 [skipinv]\n"
                                 "test.fsub.lt p0, r4, r0 [skipinv h12_15=8]\n"
                                 "(!p0) br #215\n"));
   /* the branch lands on the pack, past the then-side's last write */
   const unsigned br_at = 7, br_target = 215;
   EXPECT_EQ(out.n_code, br_at + br_target + 2);
   EXPECT_EQ(out.code[br_at + br_target], word(PCK_R0_R2_BGRA_LO, PCK_PA0_HI));
   EXPECT_EQ(out.n_flow, 1u);
}


/*
 * A loop NIR could not unroll (its exit depends on the varying): the body is
 * a test of the exit condition, `(!p0) br` over the break, the break's
 * branch to the exit, the body's work, and a branch back to the head. The
 * targets count instructions from the branch (usse2-isa.md "Branches").
 */
TEST_F(sgx2_compile_test, loop_with_break_branches_back_to_its_head)
{
   nir_variable *x = varying("x", 4, VARYING_SLOT_VAR0);
   nir_variable *y = varying("y", 4, VARYING_SLOT_VAR1);
   nir_variable *acc = nir_local_variable_create(b.impl, glsl_float_type(), "acc");
   nir_def *vx = nir_load_var(&b, x), *vy = nir_load_var(&b, y);
   nir_store_var(&b, acc, nir_channel(&b, vx, 0), 1);
   nir_push_loop(&b);
   nir_def *a = nir_load_var(&b, acc);
   nir_push_if(&b, nir_flt(&b, nir_channel(&b, vy, 0), a));
   nir_jump(&b, nir_jump_break);
   nir_pop_if(&b, NULL);
   nir_store_var(&b, acc, nir_fmul(&b, a, nir_channel(&b, vy, 1)), 1);
   nir_pop_loop(&b, NULL);
   nir_def *r = nir_load_var(&b, acc);
   color(nir_vec4(&b, r, r, r, r));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(out.n_flow, 2u); /* the break (one predicated br), the way back */
   /* the head is the first word of the loop (index 2, the copy the test
    * reads); the way back at index 7 is -5 to it, and the break, one (p0) br
    * at 4, is +4 to the first word past the way back (8) */
   EXPECT_EQ(text(), program("or r0, pa0, #0 [skipinv]\n"
                             "or r2, pa4, #0 [skipinv]\n"
                             "test.fsub.lt p0, r2, r0 [skipinv h12_15=8]\n"
                             "(p0) br #3\n"
                             "fmul r0, r0, pa4 [l15_17=1]\n"
                             "br #-4\n"
                             "or r2, r0, #0 [skipinv]\n"
                             "or r3, r0, #0 [skipinv]\n"
                             "or r4, r0, #0 [skipinv]\n"
                             "or r5, r0, #0 [skipinv]\n"
                             "pck pa0, r2.zyxw, r4\n"
                             "or o0, pa0, #0 [skipinv end_guess]\n"));
}

/*
 * c = c.yzwx * k in a loop NIR could not unroll (dEQP's vector_subscript dynamic-loop writes):
 * the multiply writes the register the loop carries c in and reads it on another channel. Its
 * pair words run one after another, so the product goes to a temporary and is copied into the
 * register after the last word (s2_alu_dst, s2_dst_alias_flush); written in place, the second
 * pair's w read the new x (dEQP's coords.x * 0.5 for coords.w, on the tablet). The check: in the
 * loop body, no word reads r0 (c.x) once a word has written it
 */
TEST_F(sgx2_compile_test, loop_register_rotated_by_its_own_product)
{
   nir_variable *x = varying("x", 4, VARYING_SLOT_VAR0);
   nir_variable *y = varying("y", 4, VARYING_SLOT_VAR1);
   nir_variable *c = nir_local_variable_create(b.impl, glsl_vec4_type(), "c");
   nir_def *vx = nir_load_var(&b, x), *vy = nir_load_var(&b, y);
   nir_store_var(&b, c, vx, 0xf);
   nir_push_loop(&b);
   nir_def *cv = nir_load_var(&b, c);
   nir_push_if(&b, nir_flt(&b, nir_channel(&b, vy, 0), nir_channel(&b, cv, 0)));
   nir_jump(&b, nir_jump_break);
   nir_pop_if(&b, NULL);
   static const unsigned ROTATE[] = {1, 2, 3, 0};
   nir_store_var(&b, c, nir_fmul(&b, nir_swizzle(&b, cv, ROTATE, 4), nir_channel(&b, vy, 1)),
                 0xf);
   nir_pop_loop(&b, NULL);
   color(nir_load_var(&b, c));
   ASSERT_TRUE(compile()) << out.log;
   const std::string t = text();
   /* the body: past the break's (p0) br, up to the branch back */
   size_t at = t.find("(p0) br"), end = t.find("br #-");
   ASSERT_NE(at, std::string::npos) << t;
   ASSERT_NE(end, std::string::npos) << t;
   bool written = false;
   for (at = t.find('\n', at) + 1; at < end; at = t.find('\n', at) + 1) {
      const std::string line = t.substr(at, t.find('\n', at) - at);
      const size_t sp = line.find(' ');
      const size_t comma = line.find(',');
      ASSERT_NE(comma, std::string::npos) << line;
      const std::string dst = line.substr(sp + 1, comma - sp - 1);
      const std::string srcs = line.substr(comma + 1) + ",";
      EXPECT_FALSE(written && (srcs.find(" r0,") != std::string::npos ||
                               srcs.find(" r0 ") != std::string::npos))
         << "r0 read after the body wrote it: " << line << "\n" << t;
      if (dst == "r0")
         written = true;
   }
}

/*
 * A vector the loop writes one channel of, with no value before the loop (dEQP's vector_subscript
 * dynamic-loop writes: vec4 res; for (...) res[i] = ...): the channels not yet written are
 * undefined on the first trip. They start as 0.0 (sgx_nir.c, nir_lower_undef_to_zero), so the
 * selects that pick the written channel never meet an earlier task's NaN in the register. The
 * check: before the loop's head, a limm loads 0 (i starts at 1.0, so only the zeroed channels
 * load 0)
 */
TEST_F(sgx2_compile_test, loop_carried_undefined_starts_as_zero)
{
   nir_variable *x = varying("x", 4, VARYING_SLOT_VAR0);
   nir_variable *y = varying("y", 4, VARYING_SLOT_VAR1);
   nir_variable *c = nir_local_variable_create(b.impl, glsl_vec4_type(), "c");
   nir_variable *i = nir_local_variable_create(b.impl, glsl_float_type(), "i");
   nir_def *vx = nir_load_var(&b, x), *vy = nir_load_var(&b, y);
   nir_store_var(&b, i, nir_imm_float(&b, 1.0f), 1);
   nir_push_loop(&b);
   nir_def *iv = nir_load_var(&b, i);
   nir_push_if(&b, nir_fge(&b, iv, nir_channel(&b, vy, 0)));
   nir_jump(&b, nir_jump_break);
   nir_pop_if(&b, NULL);
   nir_def *cv = nir_load_var(&b, c);
   nir_def *at0 = nir_feq_imm(&b, iv, 1.0);
   nir_store_var(&b, c,
                 nir_vec4(&b, nir_bcsel(&b, at0, nir_channel(&b, vx, 0), nir_channel(&b, cv, 0)),
                          nir_bcsel(&b, at0, nir_channel(&b, cv, 1), nir_channel(&b, vx, 1)),
                          nir_channel(&b, cv, 2), nir_channel(&b, cv, 3)),
                 0xf);
   nir_store_var(&b, i, nir_fadd_imm(&b, iv, 1.0), 1);
   nir_pop_loop(&b, NULL);
   color(nir_load_var(&b, c));
   ASSERT_TRUE(compile()) << out.log;
   const std::string t = text();
   const size_t head = t.find("test.");
   ASSERT_NE(head, std::string::npos) << t;
   bool zeroed = false;
   for (size_t at = 0; at < head; at = t.find('\n', at) + 1) {
      const std::string line = t.substr(at, t.find('\n', at) - at);
      if (line.rfind("limm ", 0) == 0 && line.find(", #0 ") != std::string::npos)
         zeroed = true;
   }
   EXPECT_TRUE(zeroed) << t;
}

/*
 * A loop inside a loop: the inner break leaves only the inner loop and a
 * value the outer loop carries through the inner one stays in its register
 * to the outer back branch.
 */
TEST_F(sgx2_compile_test, nested_loops)
{
   PIN_REGISTERS();
   nir_variable *x = varying("x", 4, VARYING_SLOT_VAR0);
   nir_variable *y = varying("y", 4, VARYING_SLOT_VAR1);
   nir_variable *acc = nir_local_variable_create(b.impl, glsl_float_type(), "acc");
   nir_variable *inner = nir_local_variable_create(b.impl, glsl_float_type(), "inner");
   nir_def *vx = nir_load_var(&b, x), *vy = nir_load_var(&b, y);
   nir_store_var(&b, acc, nir_channel(&b, vx, 0), 1);
   nir_loop *outer = nir_push_loop(&b);
   nir_push_if(&b, nir_flt(&b, nir_channel(&b, vy, 0), nir_load_var(&b, acc)));
   nir_jump(&b, nir_jump_break);
   nir_pop_if(&b, NULL);
   nir_store_var(&b, inner, nir_channel(&b, vx, 1), 1);
   nir_push_loop(&b);
   nir_def *n = nir_load_var(&b, inner);
   nir_push_if(&b, nir_flt(&b, nir_channel(&b, vy, 1), n));
   nir_jump(&b, nir_jump_break);
   nir_pop_if(&b, NULL);
   nir_store_var(&b, inner, nir_fmul(&b, n, nir_channel(&b, vy, 2)), 1);
   nir_push_if(&b, nir_flt(&b, nir_channel(&b, vy, 3), n));
   nir_store_var(&b, acc, nir_fadd(&b, nir_load_var(&b, acc), n), 1);
   nir_pop_if(&b, NULL);
   nir_pop_loop(&b, NULL);
   nir_pop_loop(&b, outer);
   nir_def *r = nir_load_var(&b, acc);
   color(nir_vec4(&b, r, r, r, r));
   ASSERT_TRUE(compile()) << out.log;
   /* indices from the START word at 0: the outer head is 2 (-17 from the way
    * back at 19, the outer break at 4 is +16 to 20); the inner head is 6
    * (-12 from 18, its break at 8 is +11 to 19, just before the outer way
    * back); the outer's value (r0) is read inside the inner loop, so it is
    * held to the outer back branch */
   EXPECT_EQ(text(), program("or r0, pa0, #0 [skipinv]\n"
                             "or r2, pa4, #0 [skipinv]\n"
                             "test.fsub.lt p0, r2, r0 [skipinv h12_15=8]\n"
                             "(p0) br #16\n"
                             "or r2, pa1, #0 [skipinv]\n"
                             "or r4, pa5, #0 [skipinv]\n"
                             "test.fsub.lt p0, r4, r2 [skipinv h12_15=8]\n"
                             "(p0) br #11\n"
                             "fmul r4, r2, pa6\n"
                             "or r6, pa7, #0 [skipinv]\n"
                             "testmask.fsub.lt.dword r8, r6, r2 [skipinv nosched h12_15=8]\n"
                             "fadd r6, r0, r2\n"
                             "or r2, r4, #0 [skipinv]\n"
                             "limm r4, #1065353216 [skipinv]\n"
                             "fsub r10, r4, r8 [h14=0]\n"
                             "fmul r4, r10, r0\n"
                             "fma r0.x, r8, r6, r4\n"
                             "br #-12\n"
                             "br #-17\n"
                             "or r2, r0, #0 [skipinv]\n"
                             "or r3, r0, #0 [skipinv]\n"
                             "or r4, r0, #0 [skipinv]\n"
                             "or r5, r0, #0 [skipinv]\n"
                             "pck pa0, r2.zyxw, r4\n"
                             "or o0, pa0, #0 [skipinv end_guess]\n"));
}

/*
 * res = res.yzwx with a counted exit, as dEQP's loops write it: the rotate
 * is made in the loop-carried register itself, one copy after another, so
 * the copy that reads x reads it aside before the first copy overwrites it
 */
TEST_F(sgx2_compile_test, loop_carried_rotate_copies_the_overwritten_lane_aside)
{
   nir_variable *x = varying("x", 4, VARYING_SLOT_VAR0);
   nir_variable *u = var(nir_var_uniform, glsl_float_type(), "u", -1);
   nir_variable *res = nir_local_variable_create(b.impl, glsl_vec4_type(), "res");
   nir_variable *i = nir_local_variable_create(b.impl, glsl_float_type(), "i");
   nir_store_var(&b, res, nir_load_var(&b, x), 0xf);
   nir_store_var(&b, i, nir_imm_float(&b, 0.0f), 1);
   nir_push_loop(&b);
   nir_def *n = nir_load_var(&b, i);
   nir_push_if(&b, nir_fge(&b, n, nir_load_var(&b, u)));
   nir_jump(&b, nir_jump_break);
   nir_pop_if(&b, NULL);
   nir_def *a = nir_load_var(&b, res);
   /* a named array: C++ takes no address of a temporary array */
   static const unsigned yzwx[] = {1, 2, 3, 0};
   nir_store_var(&b, res, nir_swizzle(&b, a, yzwx, 4), 0xf);
   nir_store_var(&b, i, nir_fadd_imm(&b, n, 1.0f), 1);
   nir_pop_loop(&b, NULL);
   color(nir_load_var(&b, res));
   ASSERT_TRUE(compile()) << out.log;
   /* the exit test reads the counter (r4, which the fadd writes) and the bound
    * (r6, loaded at the head). r0..r3 is res; x is parked in r6 before r0
    * takes y, and r3 takes it from there */
   EXPECT_EQ(text(), program("or r0, pa0, #0 [skipinv]\n"
                             "or r1, pa1, #0 [skipinv]\n"
                             "or r2, pa2, #0 [skipinv]\n"
                             "or r3, pa3, #0 [skipinv]\n"
                             "limm r4, #0 [skipinv]\n"
                             "or r6, sa10, #0 [skipinv]\n"
                             "test.fsub.ge p0, r4, r6 [skipinv h12_15=8]\n"
                             "(p0) br #9\n"
                             "or r6, r0, #0 [skipinv]\n"
                             "or r0, r1, #0 [skipinv]\n"
                             "or r1, r2, #0 [skipinv]\n"
                             "or r2, r3, #0 [skipinv]\n"
                             "or r3, r6, #0 [skipinv]\n"
                             "limm r6, #1065353216 [skipinv]\n"
                             "fadd r4, r4, r6.x\n"
                             "br #-10\n"
                             "pck pa0, r0.zyxw, r2\n"
                             "or o0, pa0, #0 [skipinv end_guess]\n"));
}

/*
 * The same rotate with the overwritten lane negated: the copy aside applies
 * the negation once (a second flip on the way to the register would undo it)
 */
TEST_F(sgx2_compile_test, loop_carried_rotate_negated_lane_is_flipped_once)
{
   nir_variable *x = varying("x", 4, VARYING_SLOT_VAR0);
   nir_variable *u = var(nir_var_uniform, glsl_float_type(), "u", -1);
   nir_variable *res = nir_local_variable_create(b.impl, glsl_vec4_type(), "res");
   nir_variable *i = nir_local_variable_create(b.impl, glsl_float_type(), "i");
   nir_store_var(&b, res, nir_load_var(&b, x), 0xf);
   nir_store_var(&b, i, nir_imm_float(&b, 0.0f), 1);
   nir_push_loop(&b);
   nir_def *n = nir_load_var(&b, i);
   nir_push_if(&b, nir_fge(&b, n, nir_load_var(&b, u)));
   nir_jump(&b, nir_jump_break);
   nir_pop_if(&b, NULL);
   nir_def *a = nir_load_var(&b, res);
   nir_store_var(&b, res,
                 nir_vec4(&b, nir_channel(&b, a, 1), nir_channel(&b, a, 2),
                          nir_channel(&b, a, 3), nir_fneg(&b, nir_channel(&b, a, 0))),
                 0xf);
   nir_store_var(&b, i, nir_fadd_imm(&b, n, 1.0f), 1);
   nir_pop_loop(&b, NULL);
   color(nir_load_var(&b, res));
   ASSERT_TRUE(compile()) << out.log;
   /* the exit test reads the counter (r4, which the fadd writes) and the
    * bound (r6); the negation is one xor and the rotate is in place, the
    * overwritten lane copied aside into r8 */
   EXPECT_EQ(text(), program("or r0, pa0, #0 [skipinv]\n"
                             "or r1, pa1, #0 [skipinv]\n"
                             "or r2, pa2, #0 [skipinv]\n"
                             "or r3, pa3, #0 [skipinv]\n"
                             "limm r4, #0 [skipinv]\n"
                             "or r6, sa10, #0 [skipinv]\n"
                             "test.fsub.ge p0, r4, r6 [skipinv h12_15=8]\n"
                             "(p0) br #10\n"
                             "limm r6, #2147483648 [skipinv]\n"
                             "xor r8, r0, r6 [skipinv]\n"
                             "or r0, r1, #0 [skipinv]\n"
                             "or r1, r2, #0 [skipinv]\n"
                             "or r2, r3, #0 [skipinv]\n"
                             "or r3, r8, #0 [skipinv]\n"
                             "limm r6, #1065353216 [skipinv]\n"
                             "fadd r4, r4, r6.x\n"
                             "br #-11\n"
                             "pck pa0, r0.zyxw, r2\n"
                             "or o0, pa0, #0 [skipinv end_guess]\n"));
}

/*
 * The test that feeds a branch compares lane 0 of each source pair alone:
 * h12-15 = 8 and chan (h4-6) = 0, the `a_pred` probe's word, hardware:
 * `(p0) br` taken 4096/4096. With 12 and chan = 1 it compares both lanes,
 * and a lane nothing wrote made p0 differ per instance.
 */
TEST_F(sgx2_compile_test, branch_test_compares_lane_zero_only)
{
   nir_variable *x = varying("x", 4, VARYING_SLOT_VAR0);
   nir_variable *y = varying("y", 4, VARYING_SLOT_VAR1);
   nir_def *vx = nir_load_var(&b, x), *vy = nir_load_var(&b, y);
   nir_variable *res = nir_local_variable_create(b.impl, glsl_float_type(), "res");
   nir_store_var(&b, res, nir_imm_float(&b, 0.0f), 1);
   nir_push_loop(&b);
   nir_push_if(&b, nir_flt(&b, nir_channel(&b, vy, 0), nir_load_var(&b, res)));
   nir_jump(&b, nir_jump_break);
   nir_pop_if(&b, NULL);
   nir_store_var(&b, res, nir_fadd(&b, nir_load_var(&b, res), nir_channel(&b, vx, 0)), 1);
   nir_pop_loop(&b, NULL);
   nir_def *r = nir_load_var(&b, res);
   color(nir_vec4(&b, r, r, r, r));
   ASSERT_TRUE(compile()) << out.log;
   unsigned tests = 0;
   for (unsigned i = 0; i < out.n_code; i++) {
      uint32_t hi = out.code[i] >> 32;
      if ((hi >> 27) != 9) /* class 0x09: test */
         continue;
      tests++;
      EXPECT_EQ((hi >> 12) & 0xf, 8u) << "h12-15 of word " << i;
      EXPECT_EQ((hi >> 4) & 0x7, 0u) << "chan of word " << i;
   }
   EXPECT_EQ(tests, 1u);
}

TEST_F(sgx2_compile_test, uniform_color)
{
   nir_variable *u = var(nir_var_uniform, glsl_vec4_type(), "u", -1);
   color(nir_load_var(&b, u));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), program(
      "or r0, sa10, #0 [skipinv]\n"
      "or r1, sa11, #0 [skipinv]\n"
      "or r2, sa12, #0 [skipinv]\n"
      "or r3, sa13, #0 [skipinv]\n"
      "pck pa0, r0.zyxw, r2\n"
      "or o0, pa0, #0 [skipinv end_guess]\n"
   ));
   /* sgx544-a31.md "The constant SA base is relative": base 9, the first
    * uniform component in slot 1 = sa10, one record per component */
   EXPECT_EQ(out.sa_base, 9u);
   expect_consts(0, 1, 4);
}

TEST_F(sgx2_compile_test, uniform_times_varying)
{
   PIN_REGISTERS();
   nir_variable *u = var(nir_var_uniform, glsl_vec4_type(), "u", -1);
   nir_variable *x = varying("x", 4, VARYING_SLOT_VAR0);
   color(nir_fmul(&b, nir_load_var(&b, u), nir_load_var(&b, x)));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), program(
      "or r0, sa10, #0 [skipinv]\n"
      "or r1, sa11, #0 [skipinv]\n"
      "fmul r2, pa0, r0\n"
      "or r0, sa12, #0 [skipinv]\n"
      "or r1, sa13, #0 [skipinv]\n"
      "fmul r4, pa2, r0\n"
      "pck pa0, r2.zyxw, r4\n"
      "or o0, pa0, #0 [skipinv end_guess]\n"
   ));
   expect_consts(0, 1, 4);
}

TEST_F(sgx2_compile_test, vertex_position)
{
   start_vertex();
   nir_variable *in = var(nir_var_shader_in, glsl_vec4_type(), "a", VERT_ATTRIB_GENERIC0);
   nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(), "gl_Position",
                           VARYING_SLOT_POS);
   nir_store_var(&b, pos, nir_load_var(&b, in), 0xf);
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), std::string(
      "or o0, pa0, #0 [skipinv]\n"
      "or o1, pa1, #0 [skipinv]\n"
      "or o2, pa2, #0 [skipinv]\n"
      "or o3, pa3, #0 [skipinv]\n"
   ));
   /* usse2-isa.md "How the attributes arrive": a vec4 is mask 0xf, PA
    * count 4 */
   EXPECT_EQ(out.in_mask[0], 0xfu);
   EXPECT_EQ(out.n_pa, 4u);
   EXPECT_EQ(out.n_out_regs, 4u);
   EXPECT_EQ(out.n_consts, 0u);
}

/* gl_Position = vec4(a.xyz, 1.0), sgx_tri544's w1: the blit's working
 * vertex task (sgx544-a31.md round 14, j1) moves x, y, z and sets w = 1.0
 * with a limm */
TEST_F(sgx2_compile_test, vertex_position_w1)
{
   start_vertex();
   nir_variable *in = var(nir_var_shader_in, glsl_vec4_type(), "a", VERT_ATTRIB_GENERIC0);
   nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(), "gl_Position",
                           VARYING_SLOT_POS);
   nir_def *a = nir_load_var(&b, in);
   nir_store_var(&b, pos,
                 nir_vec4(&b, nir_channel(&b, a, 0), nir_channel(&b, a, 1),
                          nir_channel(&b, a, 2), nir_imm_float(&b, 1.0)),
                 0xf);
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), std::string(
      "or r0, pa0, #0 [skipinv]\n"
      "or r1, pa1, #0 [skipinv]\n"
      "or r2, pa2, #0 [skipinv]\n"
      "limm r3, #1065353216 [skipinv]\n"
      "or o0, r0, #0 [skipinv]\n"
      "or o1, r1, #0 [skipinv]\n"
      "or o2, r2, #0 [skipinv]\n"
      "or o3, r3, #0 [skipinv]\n"
   ));
   EXPECT_EQ(out.n_out_regs, 4u);
}

TEST_F(sgx2_compile_test, vertex_varying_and_vec2)
{
   start_vertex();
   nir_variable *a = var(nir_var_shader_in, glsl_vec4_type(), "a", VERT_ATTRIB_GENERIC0);
   nir_variable *t = var(nir_var_shader_in, glsl_vec_type(2), "t", VERT_ATTRIB_GENERIC1);
   nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(), "gl_Position",
                           VARYING_SLOT_POS);
   nir_variable *v = var(nir_var_shader_out, glsl_vec_type(2), "v", VARYING_SLOT_VAR0);
   nir_store_var(&b, pos, nir_load_var(&b, a), 0xf);
   nir_store_var(&b, v, nir_fadd_imm(&b, nir_load_var(&b, t), 1.0), 0x3);
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), std::string(
      "limm r0, #1065353216 [skipinv]\n"
      "fma o4, pa4, r0.x, r0.x\n"
      "or o0, pa0, #0 [skipinv]\n"
      "or o1, pa1, #0 [skipinv]\n"
      "or o2, pa2, #0 [skipinv]\n"
      "or o3, pa3, #0 [skipinv]\n"
   ));
   /* the second attribute in slot 1 (pa4); the count is the last live
    * register plus one */
   EXPECT_EQ(out.in_mask[0], 0x3fu);
   EXPECT_EQ(out.n_pa, 6u);
   EXPECT_EQ(out.set_comps[0], 2u);
   EXPECT_EQ(out.n_out_regs, 6u);
}

TEST_F(sgx2_compile_test, vertex_mvp)
{
   PIN_REGISTERS();
   start_vertex();
   nir_variable *a = var(nir_var_shader_in, glsl_vec4_type(), "a", VERT_ATTRIB_GENERIC0);
   nir_variable *m = var(nir_var_uniform, glsl_matrix_type(GLSL_TYPE_FLOAT, 4, 4), "u_mvp", -1);
   nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(), "gl_Position",
                           VARYING_SLOT_POS);
   nir_def *va = nir_load_var(&b, a);
   nir_deref_instr *md = nir_build_deref_var(&b, m);
   nir_def *r = nir_fmul(&b, nir_load_deref(&b, nir_build_deref_array_imm(&b, md, 0)),
                         nir_channel(&b, va, 0));
   for (unsigned c = 1; c < 4; c++)
      r = nir_ffma(&b, nir_load_deref(&b, nir_build_deref_array_imm(&b, md, c)),
                   nir_channel(&b, va, c), r);
   nir_store_var(&b, pos, r, 0xf);
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), std::string(
      "or r0, sa10, #0 [skipinv]\n"
      "or r1, sa11, #0 [skipinv]\n"
      "fmul r2, r0, pa0.x\n"
      "or r0, sa12, #0 [skipinv]\n"
      "or r1, sa13, #0 [skipinv]\n"
      "fmul r4, r0, pa0.x\n"
      "or r0, sa14, #0 [skipinv]\n"
      "or r1, sa15, #0 [skipinv]\n"
      "or r6, pa1, #0 [skipinv]\n"
      "fma r8, r0, r6.x, r2\n"
      "or r0, sa16, #0 [skipinv]\n"
      "or r1, sa17, #0 [skipinv]\n"
      "fma r2, r0, r6.x, r4\n"
      "or r0, sa18, #0 [skipinv]\n"
      "or r1, sa19, #0 [skipinv]\n"
      "fma r4, r0, pa2.x, r8\n"
      "or r0, sa20, #0 [skipinv]\n"
      "or r1, sa21, #0 [skipinv]\n"
      "fma r6, r0, pa2.x, r2\n"
      "or r0, sa22, #0 [skipinv]\n"
      "or r1, sa23, #0 [skipinv]\n"
      "or r2, pa3, #0 [skipinv]\n"
      "fma o0, r0, r2.x, r4\n"
      "or r0, sa24, #0 [skipinv]\n"
      "or r1, sa25, #0 [skipinv]\n"
      "fma o2, r0, r2.x, r6\n"
   ));
   /* usse2-isa.md "What the USP says": the matrix's 16 components in
    * sa10-sa25 over a base of 10, one record each */
   EXPECT_EQ(out.sa_base, 10u);
   expect_consts(0, 0, 16);
   EXPECT_EQ(out.in_mask[0], 0xfu);
}

/* The varying trim (sgx_program.c assign_varyings_pass): a fragment input laid out only to its
 * last read component. jellyfish reads vWorld.xyz and vFresnel.r */
#define TRIM_WORLD_COMPS 3u
#define TRIM_FRESNEL_COMPS 1u

/* set the layout's width of the varying called name to comps, then pack as the driver does */
static void
trim_varying(struct sgx_varyings *vary, const char *name, unsigned comps)
{
   for (unsigned i = 0; i < vary->n; i++)
      if (!strcmp(vary->v[i].name, name))
         vary->v[i].comps = comps;
}

/* the read mask: a whole load read through .xyz, a load read through .x, a varying nothing reads */
TEST_F(sgx2_compile_test, frag_input_comps_read)
{
   nir_variable *w = varying("w", 4, VARYING_SLOT_VAR0);
   nir_variable *f = varying("f", 3, VARYING_SLOT_VAR1);
   nir_variable *u = varying("u", 2, VARYING_SLOT_VAR2);
   nir_def *wv = nir_load_var(&b, w), *fv = nir_load_var(&b, f);

   color(nir_vec4(&b, nir_channel(&b, wv, 0), nir_channel(&b, wv, 1), nir_channel(&b, wv, 2),
                   nir_channel(&b, fv, 0)));
   EXPECT_EQ(sgx_frag_input_comps_read(b.shader, w), 0x7u);
   EXPECT_EQ(sgx_frag_input_comps_read(b.shader, f), 0x1u);
   EXPECT_EQ(sgx_frag_input_comps_read(b.shader, u), 0x0u);
}

/* a vec4 read as .xyz and a vec3 read as .x, trimmed to 3 and 1 components: packed into one set
 * of four, iterated by one DOUTI (two sets of four without the trim), each component where the
 * program reads it */
TEST_F(sgx2_compile_test, trimmed_varyings_share_a_set)
{
   nir_variable *w = varying("w", 4, VARYING_SLOT_VAR0);
   nir_variable *f = varying("f", 3, VARYING_SLOT_VAR1);
   nir_def *wv = nir_load_var(&b, w), *fv = nir_load_var(&b, f);

   color(nir_vec4(&b, nir_channel(&b, wv, 0), nir_channel(&b, wv, 1), nir_channel(&b, wv, 2),
                   nir_channel(&b, fv, 0)));
   vary_edit = [](struct sgx_varyings *vary) {
      trim_varying(vary, "w", TRIM_WORLD_COMPS);
      trim_varying(vary, "f", TRIM_FRESNEL_COMPS);
      ASSERT_TRUE(sgx_pack_varyings(vary, true));
   };
   ASSERT_TRUE(compile()) << out.log;
   std::string s = text();

   ASSERT_EQ(out.n_iters, 1u) << s;
   EXPECT_EQ(out.iters[0].comps, 4u) << s;
   EXPECT_EQ(out.n_pa, 4u) << s;
   EXPECT_NE(s.find("pa2"), std::string::npos) << s;
}

/* a vec4 whose last component nothing reads, read whole: compiles with no register for w */
TEST_F(sgx2_compile_test, trimmed_varying_read_whole)
{
   nir_variable *w = varying("w", 4, VARYING_SLOT_VAR0);
   nir_def *wv = nir_load_var(&b, w);

   color(nir_vec4(&b, nir_channel(&b, wv, 0), nir_channel(&b, wv, 1), nir_channel(&b, wv, 2),
                   nir_imm_float(&b, 1.0f)));
   vary_edit = [](struct sgx_varyings *vary) { trim_varying(vary, "w", TRIM_WORLD_COMPS); };
   ASSERT_TRUE(compile()) << out.log;
   ASSERT_EQ(out.n_iters, 1u);
   /* a set of three is iterated as two pairs (sgx544-a31.md "a DOUTI after an odd register
    * count") */
   EXPECT_EQ(out.iters[0].comps, 4u);
}

/* the vertex side of a trimmed vec4 in a set of its own (three components, laid out as four):
 * the matrix product's two pairs still write o4-o7 directly, w into the set's padding dword */
TEST_F(sgx2_compile_test, vertex_trimmed_varying_written_direct)
{
   start_vertex();
   nir_variable *a = var(nir_var_shader_in, glsl_vec4_type(), "a", VERT_ATTRIB_GENERIC0);
   nir_variable *m = var(nir_var_uniform, glsl_matrix_type(GLSL_TYPE_FLOAT, 4, 4), "u_world", -1);
   nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(), "gl_Position",
                           VARYING_SLOT_POS);
   nir_variable *w = var(nir_var_shader_out, glsl_vec4_type(), "w", VARYING_SLOT_VAR0);
   nir_def *va = nir_load_var(&b, a);
   nir_deref_instr *md = nir_build_deref_var(&b, m);
   nir_def *r = nir_fmul(&b, nir_load_deref(&b, nir_build_deref_array_imm(&b, md, 0)),
                         nir_channel(&b, va, 0));
   for (unsigned c = 1; c < 4; c++)
      r = nir_ffma(&b, nir_load_deref(&b, nir_build_deref_array_imm(&b, md, c)),
                   nir_channel(&b, va, c), r);
   nir_store_var(&b, pos, va, 0xf);
   nir_store_var(&b, w, r, 0xf);
   vary_edit = [](struct sgx_varyings *vary) {
      trim_varying(vary, "w", TRIM_WORLD_COMPS);
      vary->set_comps[0] = TRIM_WORLD_COMPS;
   };
   ASSERT_TRUE(compile()) << out.log;
   std::string s = text();

   EXPECT_EQ(out.n_out_regs, 8u) << s;
   EXPECT_NE(s.find("fma o4,"), std::string::npos) << s;
   EXPECT_NE(s.find("fma o6,"), std::string::npos) << s;
   EXPECT_EQ(s.find("or o4,"), std::string::npos) << s;
   EXPECT_EQ(s.find("or o6,"), std::string::npos) << s;
}

/* a trimmed component whose dword belongs to another output is not written: the pair falls back
 * to moves (w trimmed to 3 shares its set with f at component 3) */
TEST_F(sgx2_compile_test, vertex_trimmed_varying_beside_another)
{
   start_vertex();
   nir_variable *a = var(nir_var_shader_in, glsl_vec4_type(), "a", VERT_ATTRIB_GENERIC0);
   nir_variable *m = var(nir_var_uniform, glsl_matrix_type(GLSL_TYPE_FLOAT, 4, 4), "u_world", -1);
   nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(), "gl_Position",
                           VARYING_SLOT_POS);
   nir_variable *w = var(nir_var_shader_out, glsl_vec4_type(), "w", VARYING_SLOT_VAR0);
   nir_variable *f = var(nir_var_shader_out, glsl_vec_type(3), "f", VARYING_SLOT_VAR1);
   nir_def *va = nir_load_var(&b, a);
   nir_deref_instr *md = nir_build_deref_var(&b, m);
   nir_def *r = nir_fmul(&b, nir_load_deref(&b, nir_build_deref_array_imm(&b, md, 0)),
                         nir_channel(&b, va, 0));
   for (unsigned c = 1; c < 4; c++)
      r = nir_ffma(&b, nir_load_deref(&b, nir_build_deref_array_imm(&b, md, c)),
                   nir_channel(&b, va, c), r);
   nir_store_var(&b, pos, va, 0xf);
   nir_store_var(&b, w, r, 0xf);
   nir_store_var(&b, f, nir_trim_vector(&b, va, 3), 0x7);
   vary_edit = [](struct sgx_varyings *vary) {
      trim_varying(vary, "w", TRIM_WORLD_COMPS);
      trim_varying(vary, "f", TRIM_FRESNEL_COMPS);
      ASSERT_TRUE(sgx_pack_varyings(vary, true));
   };
   ASSERT_TRUE(compile()) << out.log;
   std::string s = text();

   EXPECT_EQ(out.n_out_regs, 8u) << s;
   /* f.x (a's x) is moved to o7; w's z is moved to o6, the pair not written there */
   EXPECT_NE(s.find("or o7,"), std::string::npos) << s;
   EXPECT_EQ(s.find("fma o6,"), std::string::npos) << s;
}

TEST_F(sgx2_compile_test, vertex_point_size)
{
   start_vertex();
   nir_variable *a = var(nir_var_shader_in, glsl_vec4_type(), "a", VERT_ATTRIB_GENERIC0);
   nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(), "gl_Position",
                           VARYING_SLOT_POS);
   nir_variable *ps = var(nir_var_shader_out, glsl_float_type(), "gl_PointSize",
                          VARYING_SLOT_PSIZ);
   nir_def *va = nir_load_var(&b, a);
   nir_store_var(&b, pos, va, 0xf);
   nir_store_var(&b, ps, nir_channel(&b, va, 2), 0x1);
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), std::string(
      "or o0, pa0, #0 [skipinv]\n"
      "or o1, pa1, #0 [skipinv]\n"
      "or o2, pa2, #0 [skipinv]\n"
      "or o3, pa3, #0 [skipinv]\n"
      "or r0, pa2, #0 [skipinv]\n"
      "limm r2, #1140817920 [skipinv]\n"
      "fmin r4, r0, r2.x\n"
      "or o6, r4, #0 [skipinv]\n"
   ));
   /* usse2-isa.md "Where the outputs go": with no varying the point size
    * is o6 (set 0 reserved, o4-o5) */
   EXPECT_TRUE(out.point_size);
   EXPECT_EQ(out.n_out_regs, 7u);
}

/* Uniform values as immediates (uniform_immediates), the stand-in for the SA
 * load the SGX544's draws do not have: no constant table, no SA register, the
 * program made for the values. */
TEST_F(sgx2_compile_test, uniform_color_immediates)
{
   static const float values[4] = {1.0f, 0.5f, 0.25f, 0.0f};
   uint32_t bits[4];

   memcpy(bits, values, sizeof(bits));
   extra_opts.uniform_immediates = true;
   extra_opts.uniform_values = bits;
   extra_opts.uniform_dwords = 4;
   nir_variable *u = var(nir_var_uniform, glsl_vec4_type(), "u", -1);
   color(nir_load_var(&b, u));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), program(
      "limm r0, #1065353216 [skipinv]\n"
      "limm r1, #1056964608 [skipinv]\n"
      "limm r2, #1048576000 [skipinv]\n"
      "limm r3, #0 [skipinv]\n"
      "pck pa0, r0.zyxw, r2\n"
      "or o0, pa0, #0 [skipinv end_guess]\n"
   ));
   EXPECT_EQ(out.n_consts, 0u);
   EXPECT_EQ(out.sa_slots, 0u);
   EXPECT_EQ(out.uniform_dwords_read, 4u);
}

/* a component past the values fails the compile: the bound is the driver's
 * error, and a silent 0 would draw wrong */
TEST_F(sgx2_compile_test, uniform_immediates_past_the_values)
{
   uint32_t bits[1] = {0x3f800000u};

   extra_opts.uniform_immediates = true;
   extra_opts.uniform_values = bits;
   extra_opts.uniform_dwords = 1;
   extra_opts.cheap_color = true;
   nir_variable *u = var(nir_var_uniform, glsl_vec4_type(), "u", -1);
   nir_def *v = nir_load_var(&b, u);
   color(nir_vec4(&b, nir_channel(&b, v, 3), nir_channel(&b, v, 0), nir_channel(&b, v, 1),
                   nir_channel(&b, v, 0)));
   EXPECT_FALSE(compile());
   ASSERT_NE(out.log, nullptr);
   EXPECT_NE(strstr(out.log, "component 3 is past the 1"), nullptr) << out.log;
}

/* the vertex matrix times a position with the values of the identity: the
 * multiplies are by immediates */
TEST_F(sgx2_compile_test, vertex_mvp_immediates)
{
   PIN_REGISTERS();
   static const float ident[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
   uint32_t bits[16];

   memcpy(bits, ident, sizeof(bits));
   extra_opts.uniform_immediates = true;
   extra_opts.uniform_values = bits;
   extra_opts.uniform_dwords = 16;
   start_vertex();
   nir_variable *a = var(nir_var_shader_in, glsl_vec4_type(), "a", VERT_ATTRIB_GENERIC0);
   nir_variable *m = var(nir_var_uniform, glsl_matrix_type(GLSL_TYPE_FLOAT, 4, 4), "u_mvp", -1);
   nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(), "gl_Position",
                           VARYING_SLOT_POS);
   nir_def *va = nir_load_var(&b, a);
   nir_deref_instr *md = nir_build_deref_var(&b, m);
   nir_def *r = nir_fmul(&b, nir_load_deref(&b, nir_build_deref_array_imm(&b, md, 0)),
                         nir_channel(&b, va, 0));
   for (unsigned c = 1; c < 4; c++)
      r = nir_ffma(&b, nir_load_deref(&b, nir_build_deref_array_imm(&b, md, c)),
                   nir_channel(&b, va, c), r);
   nir_store_var(&b, pos, r, 0xf);
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), std::string(
      "limm r0, #1065353216 [skipinv]\n"
      "limm r1, #0 [skipinv]\n"
      "fmul r2, r0, pa0.x\n"
      "limm r4, #0 [skipinv]\n"
      "fmul r6, r4, pa0.x [h14=0]\n"
      "limm r4, #0 [skipinv]\n"
      "limm r5, #1065353216 [skipinv]\n"
      "or r8, pa1, #0 [skipinv]\n"
      "fma r10, r4, r8.x, r2\n"
      "fma r2, r4.x, r8.x, r6\n"
      "fma r6, r4.x, pa2.x, r10\n"
      "fma r8, r0, pa2.x, r2\n"
      "or r0, pa3, #0 [skipinv]\n"
      "fma o0, r4.x, r0.x, r6\n"
      "fma o2, r4, r0.x, r8\n"
   ));
   EXPECT_EQ(out.n_consts, 0u);
   EXPECT_EQ(out.uniform_dwords_read, 16u);
}


/*
 * A plain texture2D(s, varying) as the color (sgx544-a31.md round 45): the PDS
 * samples, the texel arrives packed U8 in pa0, and the program is the one move
 * to o0. The varying has no iteration of its own, the sample is the set's.
 */
nir_def *
tex_of(nir_builder &b, nir_variable *smp, nir_def *coord, nir_def *lod = nullptr)
{
   nir_deref_instr *sd = nir_build_deref_var(&b, smp);
   struct nir_tex_builder tb = {};

   tb.coord = coord;
   tb.texture_deref = sd;
   tb.sampler_deref = sd;
   tb.dim = GLSL_SAMPLER_DIM_2D;
   tb.lod = lod;
   tb.dest_type = nir_type_float32;
   return nir_build_tex_struct(&b, lod ? nir_texop_txl : nir_texop_tex, tb);
}

/*
 * glmark2's ideas scene, ideas-logo-shadow.frag:
 *   vec2 curPos = gl_FragCoord.xy / 32.0;
 *   vec4 color = texture2D(tex, curPos);
 *   if (color.w < 0.5) discard;
 *   gl_FragColor = color;
 * The NIR is the one the tablet log shows (a tablet run, 2026-12-18):
 * gl_FragCoord through the y-flip uniform, a computed coordinate (a dependent read), a
 * terminate_if on the texel's alpha, and the texel as the color.
 */
void
sgx2_compile_test::ideas_logo_shadow()
{
   static const uint32_t words[SGX_DEP_TEX_UNITS][SGX_DEP_TEX_WORDS] = {
      {0x000e0e00, 0xcc03f03f, 0x3e007000, 0x3e000000},
   };
   static const float xform[4] = {1.0f, 0.0f, 0.0f, 0.0f};

   memcpy(ideas_xform_bits, xform, sizeof(ideas_xform_bits));
   extra_opts.uniform_immediates = true;
   extra_opts.uniform_values = ideas_xform_bits;
   extra_opts.uniform_dwords = 4;
   extra_opts.tex_bgra = 1;
   extra_opts.dep_tex_mask = 1;
   extra_opts.dep_tex_words = words;

   nir_variable *u = var(nir_var_uniform, glsl_vec4_type(), "gl_FbWposYTransform", 0);
   nir_variable *fc =
      var(nir_var_shader_in, glsl_vec4_type(), "gl_FragCoord", VARYING_SLOT_POS);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "tex", -1);
   nir_def *x = nir_load_var(&b, u);
   nir_def *pos = nir_load_var(&b, fc);
   nir_def *y = nir_fadd(&b, nir_fmul(&b, nir_channel(&b, pos, 1), nir_channel(&b, x, 0)),
                         nir_channel(&b, x, 1));
   nir_def *p = nir_vec4(&b, nir_channel(&b, pos, 0), y, nir_channel(&b, pos, 2),
                         nir_channel(&b, pos, 3));
   nir_def *coord =
      nir_fmul(&b, nir_trim_vector(&b, p, 2), nir_imm_vec2(&b, 0.03125f, 0.03125f));
   nir_def *c = tex_of(b, smp, coord);
   nir_discard_if(&b, nir_flt(&b, nir_channel(&b, c, 3), nir_imm_float(&b, 0.5f)));
   color(c);
}

TEST_F(sgx2_compile_test, texture_sample_is_color_move)
{
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);

   extra_opts.tex_bgra = 1; /* a unit that returns blue first: its bytes are the color's order */
   color(tex_of(b, smp, nir_load_var(&b, uv)));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), program("or o0, pa0, #0 [skipinv end_guess]\n"));
   ASSERT_EQ(out.n_iters, 1u);
   EXPECT_EQ(out.iters[0].sample, 1u);
   EXPECT_EQ(out.iters[0].comps, 2u);
   EXPECT_EQ(out.iters[0].pa, 0u);
   EXPECT_EQ(out.iters[0].regs, 1u);
   EXPECT_EQ(out.iters[0].sampler, 0u);
   EXPECT_EQ(out.n_pa, 1u);
}

/* vec4(t.rgb, 1.0) of that texel (a compositor's RGBX surface): the texel with its alpha byte
 * ORed in, not four channels unpacked and packed again; the texel stays packed U8 in pa0 */
TEST_F(sgx2_compile_test, texture_rgb_alpha_one_is_an_or_of_the_alpha_byte)
{
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);

   extra_opts.cheap_color = true;
   extra_opts.tex_bgra = 1;
   nir_def *t = tex_of(b, smp, nir_load_var(&b, uv));
   color(nir_vec4(&b, nir_channel(&b, t, 0), nir_channel(&b, t, 1), nir_channel(&b, t, 2),
                   nir_imm_float(&b, 1.0f)));
   ASSERT_TRUE(compile()) << out.log;
   std::string s = text();
   EXPECT_NE(s.find("limm r0, #4278190080 [skipinv]\n"), std::string::npos) << s;
   EXPECT_NE(s.find("or pa0, pa0, r0 [skipinv]\n"), std::string::npos) << s;
   EXPECT_NE(s.find("or o0, pa0, #0 [skipinv end_guess]\n"), std::string::npos) << s;
   EXPECT_EQ(s.find("pck"), std::string::npos) << s;
   ASSERT_EQ(out.n_iters, 1u);
   EXPECT_EQ(out.iters[0].sample, 1u);
   EXPECT_EQ(out.iters[0].regs, 1u);
   EXPECT_EQ(out.n_pa, 1u);
}

/* the same as the driver compiles it, the mask a literal the draw's secondary writes to sa
 * (sec_sa): the or reads it there with no limm, and the texel is still the color as it is
 * (glmark2's desktop background, an RGBX view, was refused for want of the limm) */
TEST_F(sgx2_compile_test, texture_rgb_alpha_one_with_sa_mask_is_one_or)
{
   constexpr uint32_t ALPHA_MASK = 0xff000000u;
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);

   extra_opts.cheap_color = true;
   extra_opts.tex_bgra = 1;
   extra_opts.sec_sa = extra_opts.uniform_immediates = true;
   nir_def *t = tex_of(b, smp, nir_load_var(&b, uv));
   color(nir_vec4(&b, nir_channel(&b, t, 0), nir_channel(&b, t, 1), nir_channel(&b, t, 2),
                   nir_imm_float(&b, 1.0f)));
   ASSERT_TRUE(compile()) << out.log;
   std::string s = text();
   EXPECT_EQ(s.find("limm"), std::string::npos) << s;
   EXPECT_EQ(s.find("pck"), std::string::npos) << s;
   EXPECT_NE(s.find("or pa0, sa"), std::string::npos) << s;
   EXPECT_NE(s.find("or o0, pa0, #0 [skipinv end_guess]\n"), std::string::npos) << s;
   ASSERT_EQ(out.n_sec_sa, 1u);
   EXPECT_EQ(out.sec_sa[0], ALPHA_MASK);
   ASSERT_EQ(out.n_iters, 1u);
   EXPECT_EQ(out.iters[0].sample, 1u);
   EXPECT_EQ(out.iters[0].regs, 1u);
   EXPECT_EQ(out.n_pa, 1u);
}

/* the same times the view's alpha, a uniform whose immediate is 1.0 (a compositor's opaque
 * view): the multiply is no instruction, and the alpha byte is still ORed in */
TEST_F(sgx2_compile_test, texture_rgb_alpha_one_times_uniform_one_is_the_same_or)
{
   static const uint32_t vals[] = {0x3f800000u};
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);
   nir_variable *a = var(nir_var_uniform, glsl_float_type(), "view_alpha", 0);

   extra_opts.cheap_color = true;
   extra_opts.uniform_immediates = true;
   extra_opts.uniform_values = vals;
   extra_opts.uniform_dwords = ARRAY_SIZE(vals);
   extra_opts.tex_bgra = 1;
   nir_def *t = tex_of(b, smp, nir_load_var(&b, uv));
   nir_def *rgbx = nir_vec4(&b, nir_channel(&b, t, 0), nir_channel(&b, t, 1),
                            nir_channel(&b, t, 2), nir_imm_float(&b, 1.0f));
   color(nir_fmul(&b, rgbx, nir_load_var(&b, a)));
   ASSERT_TRUE(compile()) << out.log;
   std::string s = text();
   EXPECT_NE(s.find("or pa0, pa0, r0 [skipinv]\n"), std::string::npos) << s;
   EXPECT_EQ(s.find("pck"), std::string::npos) << s;
   EXPECT_EQ(s.find("fmul"), std::string::npos) << s;
   /* the 1.0 is in the program's key */
   EXPECT_EQ(out.uniform_dwords_read, 1u);
}

/* a varying plus a uniform 0.0 (sgx2_so_identity's fold, in the NIR): the add and the uniform's read
 * are gone, and both components' values are in the program's key, so a draw with another offset
 * makes its own program (sgx_uniform_change: the second draw was read with the first's 0, 2026-12-28) */
TEST_F(sgx2_compile_test, varying_plus_uniform_zero_folded_keeps_the_uniform_in_the_key)
{
   static const uint32_t vals[] = {0x00000000u, 0x00000000u};
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *off = var(nir_var_uniform, glsl_vec_type(2), "offset", 0);

   extra_opts.cheap_color = true;
   extra_opts.uniform_immediates = true;
   extra_opts.uniform_values = vals;
   extra_opts.uniform_dwords = ARRAY_SIZE(vals);
   nir_def *p = nir_fadd(&b, nir_load_var(&b, uv), nir_load_var(&b, off));
   color(nir_vec4(&b, nir_channel(&b, p, 0), nir_channel(&b, p, 1), nir_imm_float(&b, 0.0f),
                   nir_imm_float(&b, 1.0f)));
   ASSERT_TRUE(compile()) << out.log;
   std::string s = text();
   EXPECT_EQ(s.find("fadd"), std::string::npos) << s;
   EXPECT_TRUE(out.uniform_folded);
   EXPECT_EQ(out.uniform_dwords_read, 2u);
}

/* a texel times a uniform 1.0 (an RGBA view at full alpha) is the texel's plain move */
TEST_F(sgx2_compile_test, texture_times_uniform_one_is_color_move)
{
   static const uint32_t vals[] = {0x3f800000u};
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);
   nir_variable *a = var(nir_var_uniform, glsl_float_type(), "view_alpha", 0);

   extra_opts.cheap_color = true;
   extra_opts.uniform_immediates = true;
   extra_opts.uniform_values = vals;
   extra_opts.uniform_dwords = ARRAY_SIZE(vals);
   extra_opts.tex_bgra = 1;
   color(nir_fmul(&b, tex_of(b, smp, nir_load_var(&b, uv)), nir_load_var(&b, a)));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), program("or o0, pa0, #0 [skipinv end_guess]\n"));
}

/* a constant color from the draw's uniforms (a solid fill times its alpha): computed and
 * packed at compile time, one limm of the color word into pa0 */
TEST_F(sgx2_compile_test, constant_color_from_uniform_immediates_is_one_limm)
{
   /* unicolor (1, 0.5, 0, 1), then view_alpha 0.5 */
   static const uint32_t vals[] = {0x3f800000u, 0x3f000000u, 0u, 0x3f800000u, 0x3f000000u};
   constexpr unsigned ALPHA_DWORD = 4;
   nir_variable *u = var(nir_var_uniform, glsl_vec4_type(), "unicolor", 0);
   nir_variable *a = var(nir_var_uniform, glsl_float_type(), "view_alpha", ALPHA_DWORD);

   extra_opts.cheap_color = true;
   extra_opts.uniform_immediates = true;
   extra_opts.uniform_values = vals;
   extra_opts.uniform_dwords = ARRAY_SIZE(vals);
   color(nir_fmul(&b, nir_load_var(&b, u), nir_load_var(&b, a)));
   ASSERT_TRUE(compile()) << out.log;
   /* 0xAARRGGBB: a 0.5 -> 0x80, r 0.5 -> 0x80, g 0.25 -> 0x40, b 0 */
   EXPECT_EQ(text(), program("limm pa0, #2155888640 [skipinv]\n"
                             "or o0, pa0, #0 [skipinv end_guess]\n"));
}

/* the coordinate is the first two components of a four-component varying (in_0.xy): the PDS
 * iterates the set's leading components, so it is still the plain sample, with no copy */
TEST_F(sgx2_compile_test, texture_coordinate_is_leading_components_of_a_larger_varying)
{
   nir_variable *uv = varying("uv", 4, VARYING_SLOT_VAR0);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);

   extra_opts.tex_bgra = 1;
   color(tex_of(b, smp, nir_trim_vector(&b, nir_load_var(&b, uv), 2)));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), program("or o0, pa0, #0 [skipinv end_guess]\n"));
   ASSERT_EQ(out.n_iters, 1u);
   EXPECT_EQ(out.iters[0].sample, 1u);
   EXPECT_EQ(out.iters[0].comps, 2u);
}

/* a highp varying times a sample (round 47): the PDS iterates the color into pa0-3 as F32 and
 * the texel comes back as F32 in pa4-7, so each channel is read as it is (no conversion) and the
 * coordinate's own set is not iterated */
TEST_F(sgx2_compile_test, texture_times_highp_varying_reads_f32_texel)
{
   nir_variable *col = varying("c", 4, VARYING_SLOT_VAR0);
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR1);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);

   extra_opts.tex_bgra = 1;
   color(nir_fmul(&b, nir_load_var(&b, col), tex_of(b, smp, nir_load_var(&b, uv))));
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();
   ASSERT_EQ(out.n_iters, 2u);
   EXPECT_EQ(out.iters[0].sample, 0u);
   EXPECT_EQ(out.iters[0].pa, 0u);
   EXPECT_EQ(out.iters[0].regs, 4u);
   EXPECT_EQ(out.iters[0].f16, 0u);
   EXPECT_EQ(out.iters[1].sample, 1u);
   EXPECT_EQ(out.iters[1].pa, 4u);
   EXPECT_EQ(out.iters[1].regs, 4u);
   EXPECT_EQ(out.n_pa, 8u);
   EXPECT_EQ(t.find("pck r"), std::string::npos) << t; /* no F16 conversion */
   EXPECT_NE(t.find("pa4"), std::string::npos) << t;   /* the texel after the color's four */
   EXPECT_NE(t.find("pa0"), std::string::npos) << t;
   EXPECT_EQ(t.find("pa8"), std::string::npos) << t;
}

/* a color declared mediump is still iterated as F32 by this compiler (no F16 iteration is
 * assigned), so it takes the highp form: the F16 forms of the PDS (round 47's 0x2fc00901) are
 * for a shader lowered to F16 arithmetic, which the backend does not run yet */
TEST_F(sgx2_compile_test, texture_times_mediump_declared_varying_takes_the_highp_form)
{
   nir_variable *col = varying("c", 4, VARYING_SLOT_VAR0);
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR1);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);

   col->data.precision = GLSL_PRECISION_MEDIUM;
   extra_opts.tex_bgra = 1;
   color(nir_fmul(&b, nir_load_var(&b, col), tex_of(b, smp, nir_load_var(&b, uv))));
   ASSERT_TRUE(compile()) << out.log;
   ASSERT_EQ(out.n_iters, 2u);
   EXPECT_EQ(out.iters[0].f16, 0u);
   EXPECT_EQ(out.iters[0].regs, 4u);
   EXPECT_EQ(out.iters[1].regs, 4u);
   EXPECT_EQ(out.n_pa, 8u);
}

/* a plain read of a unit in the other order (tex_bgra clear) is not the color as its bytes
 * are: each channel is converted from F16 and the color packed, so the red and blue land
 * in the right bytes. The F16 route (two registers per sample) carries it */
TEST_F(sgx2_compile_test, texture_plain_read_in_other_order_converts_and_packs)
{
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);

   NO_SO(); /* the form before packf16 */
   extra_opts.tex_bgra = 0;
   color(tex_of(b, smp, nir_load_var(&b, uv)));
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();
   ASSERT_EQ(out.n_iters, 1u);
   EXPECT_EQ(out.iters[0].regs, 2u);
   EXPECT_NE(t.find("pck r"), std::string::npos) << t;
   EXPECT_NE(t.find("pck pa0"), std::string::npos) << t; /* the color's pack */
   EXPECT_NE(t.find("or o0, pa0, #0 [skipinv end_guess]"), std::string::npos) << t; /* the end move */
}

/* SGX_SO_PACK_F16_FLAG: the same read is one pack from the F16 texel's halves (h9-11 = 5), red
 * from channel 0 into byte 2: lane 0 (blue) reads the second register's low half through the
 * second operand's pair number */
TEST_F(sgx2_compile_test, texture_plain_read_in_other_order_packs_f16)
{
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);

   extra_opts.tex_bgra = 0;
   color(tex_of(b, smp, nir_load_var(&b, uv)));
   ASSERT_TRUE(compile()) << out.log;
   ASSERT_EQ(out.n_iters, 1u);
   EXPECT_EQ(out.iters[0].regs, 2u); /* F16 pairs */
   EXPECT_EQ(text(), std::string(START) + "pck pa0, pa0.zyxw, pa2 [h9_11=5]\n"
                                          "or o0, pa0, #0 [skipinv end_guess]\n");
}

/* a plain read as the color under blending: the texel the PDS put in pa0 is what the blend
 * epilogue reads, so the main program is empty and the blend ends the task */
TEST_F(sgx2_compile_test, texture_plain_read_as_color_with_blending)
{
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);

   extra_opts.tex_bgra = 1;
   extra_opts.blend = blend_opts(SGX2_BLEND_FUNC_ADD,
                                 SGX2_BLEND_FACTOR_SRC_ALPHA,
                                 SGX2_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                                 SGX2_BLEND_FUNC_ADD,
                                 SGX2_BLEND_FACTOR_SRC_ALPHA,
                                 SGX2_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA);
   color(tex_of(b, smp, nir_load_var(&b, uv)));
   ASSERT_TRUE(compile()) << out.log;
   ASSERT_EQ(out.n_iters, 1u);
   EXPECT_EQ(out.iters[0].sample, 1u);
   EXPECT_EQ(out.iters[0].pa, 0u);
   EXPECT_EQ(out.iters[0].regs, 1u); /* packed U8 */
   EXPECT_EQ(text(), std::string(START) +
      "sop2 o0, pa0, o0 [skipinv end_guess c1=s1a c2=1-s1a a1=s1a a2=1-s1a]\n");
}

/* part of a texel as the color (a single channel splat) converts too, in either order */
TEST_F(sgx2_compile_test, texture_single_channel_as_color_converts)
{
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);

   extra_opts.tex_bgra = 1;
   nir_def *t0 = tex_of(b, smp, nir_load_var(&b, uv));
   color(nir_vec4(&b, nir_channel(&b, t0, 0), nir_channel(&b, t0, 0), nir_channel(&b, t0, 0),
                   nir_imm_float(&b, 1.0)));
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();
   EXPECT_EQ(out.iters[0].regs, 2u);
   EXPECT_NE(t.find("pck pa0"), std::string::npos) << t;
}

/* textureCube(s, v) with a vec3 varying: the PDS samples the whole coordinate (round 47), the
 * program is the same single move, and the iteration is marked as a cube's */
/* a cube map read at a varying is a dependent read, its mip level from the quad's coordinates */
TEST_F(sgx2_compile_test, texture_cube_at_a_varying_is_a_dependent_read)
{
   nir_variable *v = varying("dir", 3, VARYING_SLOT_VAR0);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_CUBE, false, false, GLSL_TYPE_FLOAT), "t", -1);

   extra_opts.tex_bgra = 1;
   color(tex_of(b, smp, nir_load_var(&b, v)));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_NE(text().find("smp.3d"), std::string::npos) << text();
   EXPECT_EQ(out.dep_tex_read, 1u);
   EXPECT_EQ(out.n_samples, 0u);
}

TEST_F(sgx2_compile_test, texture_cube_sample_is_color_move)
{
   extra_opts.debug2 |= SGX_DBG2_CUBE_PDS;
   nir_variable *dir = varying("dir", 3, VARYING_SLOT_VAR0);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_CUBE, false, false, GLSL_TYPE_FLOAT), "t", -1);
   nir_deref_instr *sd = nir_build_deref_var(&b, smp);
   struct nir_tex_builder tb = {};

   tb.coord = nir_load_var(&b, dir);
   tb.texture_deref = sd;
   tb.sampler_deref = sd;
   tb.dim = GLSL_SAMPLER_DIM_CUBE;
   tb.dest_type = nir_type_float32;
   extra_opts.tex_bgra = 1;
   color(nir_build_tex_struct(&b, nir_texop_tex, tb));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), program("or o0, pa0, #0 [skipinv end_guess]\n"));
   ASSERT_EQ(out.n_iters, 1u);
   EXPECT_EQ(out.iters[0].sample, 1u);
   EXPECT_EQ(out.iters[0].cube, 1u);
   EXPECT_EQ(out.iters[0].comps, 3u);
}

/* a computed coordinate is a dependent read (usse2-isa.md "smp"): the coordinate in a pair of pa
 * past the iterated one, the four texture words loaded into a register quad, smp.2d and the wait;
 * the texel is the color as it is for a unit that returns blue first */
TEST_F(sgx2_compile_test, texture_computed_coordinate_is_a_dependent_read)
{
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);
   static const uint32_t words[SGX_DEP_TEX_UNITS][SGX_DEP_TEX_WORDS] = {
      {0x000e0e00, 0xcc03f03f, 0x3e007000, 0x3e000000},
   };

   extra_opts.debug2 = SGX_DBG2_NO_DEP_HW_WRAP; /* (the wrap in the shader, as this form was written) */
   extra_opts.tex_bgra = 1;
   extra_opts.dep_tex_mask = 1;
   extra_opts.dep_tex_words = words;
   nir_def *c = nir_fadd_imm(&b, nir_fmul_imm(&b, nir_load_var(&b, uv), 2.0), -0.5);
   color(tex_of(b, smp, c));
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();

   /* the coordinate (uv * 2 - 0.5), the sampler's wrap on it (these words repeat: the fraction),
    * the unit's four texture words, then the read and its wait */
   EXPECT_NE(t.find("fma r4, pa0, r0.x, r2.x"), std::string::npos) << t;
   EXPECT_NE(t.find("ffrc"), std::string::npos) << t;
   /* (each component copied once into the read's pair: s2_coord_vec) */
   EXPECT_NE(t.find("or pa2, r0, #0\nor pa3, r4, #0\n"), std::string::npos) << t;
   EXPECT_NE(t.find("limm r0, #921088\n"), std::string::npos) << t;
   EXPECT_NE(t.find("smp.2d pa2, pa2, r0\nwdf\nor pa0, pa2, #0 [skipinv]\nor o0, pa0, #0 [skipinv end_guess]"), std::string::npos) << t;
   EXPECT_EQ(out.dep_tex_read, 1u);
   EXPECT_EQ(out.n_samples, 0u);
   EXPECT_EQ(out.n_iters, 1u);
   EXPECT_EQ(out.iters[0].sample, 0u);
   /* the varying's two registers, then the read's pair */
   EXPECT_EQ(out.n_pa, 4u);
}

/*
 * vec4(t.rgb, 0.6) of a dependent read (sm_jelly's fs_dep; sgx544-observed.md 3): the texel
 * stays packed U8 in the read's pair, and the color is it with the alpha byte masked in (0.6 is
 * byte 153): an and of the other bytes and an or of the constant, no temporaries for the texel.
 * SGX_COMPILER_DEBUG2=nou8const reads it as F32 and packs it again, as before.
 */
TEST_F(sgx2_compile_test, texture_dependent_read_color_with_constant_alpha_stays_u8)
{
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);
   static const uint32_t words[SGX_DEP_TEX_UNITS][SGX_DEP_TEX_WORDS] = {
      {0x000e0e00, 0xcc03f03f, 0x3e007000, 0x3e000000},
   };
   static const float ALPHA = 0.6f;
   static const uint32_t ALPHA_BYTE_KEEP = 0x00ffffffu, ALPHA_0_6_WORD = 0x99000000u;

   extra_opts.tex_bgra = 1;
   extra_opts.cheap_color = true;
   extra_opts.dep_tex_mask = 1;
   extra_opts.dep_tex_words = words;
   nir_def *c = nir_fadd_imm(&b, nir_fmul_imm(&b, nir_load_var(&b, uv), 2.0), -0.5);
   nir_def *t = tex_of(b, smp, c);
   color(nir_vec4(&b, nir_channel(&b, t, 0), nir_channel(&b, t, 1), nir_channel(&b, t, 2),
                   nir_imm_float(&b, ALPHA)));
   ASSERT_TRUE(compile()) << out.log;
   std::string u8 = text();
   char want[64];

   EXPECT_EQ(out.dep_tex_read, 1u);
   EXPECT_NE(u8.find("smp.2d pa2, pa2, "), std::string::npos) << u8;
   snprintf(want, sizeof(want), "#%u", ALPHA_BYTE_KEEP);
   EXPECT_NE(u8.find(want), std::string::npos) << u8;
   snprintf(want, sizeof(want), "#%u", ALPHA_0_6_WORD);
   EXPECT_NE(u8.find(want), std::string::npos) << u8;
   EXPECT_NE(u8.find("and pa0, pa2, "), std::string::npos) << u8;
   EXPECT_NE(u8.find("or o0, pa0, #0"), std::string::npos) << u8;
   /* no F32 return and no pack of the color */
   EXPECT_EQ(u8.find("pck"), std::string::npos) << u8;
   EXPECT_EQ(out.n_pa, 4u);
}

TEST_F(sgx2_compile_test, texture_dependent_read_color_with_constant_alpha_nou8const_f32)
{
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);
   static const uint32_t words[SGX_DEP_TEX_UNITS][SGX_DEP_TEX_WORDS] = {
      {0x000e0e00, 0xcc03f03f, 0x3e007000, 0x3e000000},
   };
   static const float ALPHA = 0.6f;

   extra_opts.debug2 = SGX_DBG2_NO_U8_CONST;
   extra_opts.tex_bgra = 1;
   extra_opts.cheap_color = true;
   extra_opts.dep_tex_mask = 1;
   extra_opts.dep_tex_words = words;
   nir_def *c = nir_fadd_imm(&b, nir_fmul_imm(&b, nir_load_var(&b, uv), 2.0), -0.5);
   nir_def *t = tex_of(b, smp, c);
   color(nir_vec4(&b, nir_channel(&b, t, 0), nir_channel(&b, t, 1), nir_channel(&b, t, 2),
                   nir_imm_float(&b, ALPHA)));
   ASSERT_TRUE(compile()) << out.log;
   std::string f32 = text();

   /* the four F32 registers, packed again */
   EXPECT_NE(f32.find("pck"), std::string::npos) << f32;
   EXPECT_EQ(f32.find("and pa0, pa2, "), std::string::npos) << f32;
}

/*
 * fs_dep's coordinate (sm_jelly's caustics read alone, after the varying forms): each component a
 * multiply-add of its own register of the varying pair, one masked fma a lane. Each fma reads only
 * the register its written lane reads (s2_pa_reuse_extent), so the coordinate takes the varying's
 * dead pa pair in place and the smp reads it there: no copy into the read's pair.
 * SGX_COMPILER_DEBUG2=nofmalanes counts each fma as reading the whole pair: x goes past the pair
 * and is copied back under y, a word more.
 */
#define FS_DEP_SCALE_X   (1.0f / 24.0f)
#define FS_DEP_SCALE_Y   (1.0f / 48.0f)
#define FS_DEP_OFFSET_X  0.3f
#define FS_DEP_OFFSET_Y  0.7f
#define FS_DEP_ALPHA     0.6f
#define FS_DEP_WORDS     8u /* the phase word, the two fmas, smp, wdf, the alpha's and and or, o0 */

class sgx2_fs_dep_test : public sgx2_compile_test {
 protected:
   std::string build(uint64_t debug2)
   {
      static const uint32_t words[SGX_DEP_TEX_UNITS][SGX_DEP_TEX_WORDS] = {
         {0x000e0e00, 0xcc03f03f, 0x3e007000, 0x3e000000},
      };
      nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
      nir_variable *smp = var(nir_var_uniform,
         glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);

      extra_opts.debug2 = debug2;
      extra_opts.tex_bgra = 1;
      extra_opts.cheap_color = true;
      extra_opts.sec_sa = true;
      extra_opts.hoist_uniforms = true;
      extra_opts.dep_state_sa = true;
      extra_opts.dep_pa0 = true;
      extra_opts.uniform_immediates = true;
      extra_opts.dep_tex_mask = 1;
      extra_opts.dep_tex_words = words;
      nir_def *v = nir_load_var(&b, uv);
      nir_def *cx = nir_ffma(&b, nir_channel(&b, v, 0), nir_imm_float(&b, FS_DEP_SCALE_X),
                             nir_imm_float(&b, FS_DEP_OFFSET_X));
      nir_def *cy = nir_ffma(&b, nir_channel(&b, v, 1), nir_imm_float(&b, FS_DEP_SCALE_Y),
                             nir_imm_float(&b, FS_DEP_OFFSET_Y));
      nir_def *t = tex_of(b, smp, nir_vec2(&b, cx, cy));
      color(nir_vec4(&b, nir_channel(&b, t, 0), nir_channel(&b, t, 1), nir_channel(&b, t, 2),
                      nir_imm_float(&b, FS_DEP_ALPHA)));
      EXPECT_TRUE(compile()) << out.log;
      return text();
   }
};

TEST_F(sgx2_fs_dep_test, coordinate_over_its_varying_pair)
{
   std::string s = build(0);

   EXPECT_NE(s.find("smp.2d pa0, pa0, "), std::string::npos) << s;
   EXPECT_EQ(s.find("or pa0, pa2"), std::string::npos) << s;
   EXPECT_EQ(out.n_code, FS_DEP_WORDS) << s;
}

/*
 * A read whose texel is the color, at a coordinate that keeps a varying's component where it was
 * iterated: "or pa0, pa0" is that component's last read and pa0's first write, and pa0 is not free
 * before it. Taken for free, the other component's arithmetic went there and the read got its value
 * for s. tools/usc/tests/pareuse/check.sh runs these programs by value against
 * SGX_COMPILER_DEBUG2=nopareuse; here only the register is looked at.
 */
#define KEPT_OFFSET 0.25f
#define KEPT_SCALE  3.0f

enum kept_arith { KEPT_FLIP, KEPT_SINE, KEPT_ROOT, KEPT_BOTH };

class sgx2_kept_coord_test : public sgx2_fs_dep_test {
 protected:
   void check(enum kept_arith form, unsigned kept)
   {
      static const uint32_t words[SGX_DEP_TEX_UNITS][SGX_DEP_TEX_WORDS] = {
         {0x000e0e00, 0xcc03f03f, 0x3e007000, 0x3e000000},
      };
      nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
      nir_variable *smp = var(nir_var_uniform,
         glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);

      extra_opts.tex_bgra = 1;
      extra_opts.cheap_color = true;
      extra_opts.sec_sa = true;
      extra_opts.hoist_uniforms = true;
      extra_opts.dep_state_sa = true;
      extra_opts.dep_pa0 = true;
      extra_opts.uniform_immediates = true;
      extra_opts.dep_tex_mask = 1;
      extra_opts.dep_tex_words = words;
      nir_def *v = nir_load_var(&b, uv);
      nir_def *k = nir_channel(&b, v, kept), *a = nir_channel(&b, v, !kept);

      switch (form) {
      case KEPT_FLIP:
         a = nir_fsub_imm(&b, 1.0, a);
         break;
      case KEPT_SINE:
         a = nir_fadd_imm(&b, nir_fmul_imm(&b, nir_fsin(&b, nir_fmul_imm(&b, a, KEPT_SCALE)), KEPT_OFFSET),
                          KEPT_OFFSET);
         break;
      case KEPT_ROOT:
         a = nir_fsqrt(&b, nir_fadd_imm(&b, nir_fmul(&b, a, a), KEPT_OFFSET));
         break;
      default: /* of both components: the kept one is read before, too */
         a = nir_fsqrt(&b, nir_fadd_imm(&b, nir_fmul(&b, a, k), KEPT_OFFSET));
         break;
      }
      color(tex_of(b, smp, kept ? nir_vec2(&b, a, k) : nir_vec2(&b, k, a)));
      ASSERT_TRUE(compile()) << out.log;

      /* nothing writes the kept register before the word that moves it onto itself, or the smp */
      /* (a pair word names pa0 and its lanes: .x, .y or both) */
      const std::string s = text(), reg = kept ? "pa1" : "pa0", lane = kept ? "pa0.y" : "pa0.x";

      for (size_t at = 0, nl; at < s.size(); at = nl + 1) {
         nl = s.find('\n', at);
         if (nl == std::string::npos)
            nl = s.size();
         const std::string l = s.substr(at, nl - at), op = op_of(l);

         if (op == "smp.2d" || op == "smp" || l.find("or " + reg + ", " + reg + ",") != std::string::npos)
            break;
         const size_t sp = l.find(' ');

         if (sp == std::string::npos)
            continue;
         const std::string dst = l.substr(sp + 1, l.find(',') - sp - 1);

         EXPECT_TRUE(dst != reg && dst != lane && dst.compare(0, 6, "pa0.xy") != 0) << s;
      }
   }
};

TEST_F(sgx2_kept_coord_test, s_kept_t_flipped) { check(KEPT_FLIP, 0); }
TEST_F(sgx2_kept_coord_test, t_kept_s_flipped) { check(KEPT_FLIP, 1); }
TEST_F(sgx2_kept_coord_test, s_kept_beside_a_sine) { check(KEPT_SINE, 0); }
TEST_F(sgx2_kept_coord_test, t_kept_beside_a_sine) { check(KEPT_SINE, 1); }
TEST_F(sgx2_kept_coord_test, s_kept_beside_a_root) { check(KEPT_ROOT, 0); }
TEST_F(sgx2_kept_coord_test, t_kept_beside_a_root) { check(KEPT_ROOT, 1); }
TEST_F(sgx2_kept_coord_test, s_kept_beside_a_product) { check(KEPT_BOTH, 0); }
TEST_F(sgx2_kept_coord_test, t_kept_beside_a_product) { check(KEPT_BOTH, 1); }

/* atan's select between x and 1 / x is arithmetic: the reciprocal of 0.0 is clamped to the
 * largest float, or 0 times it is NaN (hardware 2026-12-19, dEQP random.trigonometric) */
TEST_F(sgx2_compile_test, select_of_a_reciprocal_is_finite)
{
   nir_def *x = nir_load_var(&b, varying("x", 4, VARYING_SLOT_VAR0));

   color(nir_bcsel(&b, nir_flt(&b, nir_imm_vec4(&b, 1, 1, 1, 1), nir_fabs(&b, x)),
                    nir_frcp(&b, x), x));
   ASSERT_TRUE(compile()) << out.log;
   std::string s = text();
   EXPECT_NE(s.find("fmin"), std::string::npos) << s;
   EXPECT_NE(s.find("fmax"), std::string::npos) << s;
}

/* an arm no reciprocal feeds is not clamped */
TEST_F(sgx2_compile_test, select_of_finite_arms_is_not_clamped)
{
   nir_def *x = nir_load_var(&b, varying("x", 4, VARYING_SLOT_VAR0));

   color(nir_bcsel(&b, nir_flt(&b, nir_imm_vec4(&b, 1, 1, 1, 1), nir_fabs(&b, x)),
                    nir_fmul_imm(&b, x, 0.25), x));
   ASSERT_TRUE(compile()) << out.log;
   std::string s = text();
   EXPECT_EQ(s.find("fmin"), std::string::npos) << s;
}

/* float(int(b)) of a boolean: the truncation's fabs on the boolean's fneg */
TEST_F(sgx2_compile_test, abs_of_a_negated_boolean)
{
   nir_def *x = nir_load_var(&b, varying("x", 4, VARYING_SLOT_VAR0));
   nir_def *n = nir_ineg(&b, nir_b2i32(&b, nir_flt(&b, x, nir_imm_vec4(&b, 1, 2, 3, 4))));

   color(nir_i2f32(&b, nir_f2i32(&b, nir_i2f32(&b, n))));
   ASSERT_TRUE(compile()) << out.log;
}

/* the lines from the program's first up to its dependent read that have skipinv and write pa0 */
static unsigned
skipped_coordinate_writes(const std::string &s)
{
   std::istringstream in(s.substr(0, s.find("smp.2d")));
   std::string line;
   unsigned n = 0;

   while (std::getline(in, line))
      n += line.find(" pa0, ") != std::string::npos && line.find("skipinv") != std::string::npos;
   return n;
}

/* the read's mip level comes from its 2 x 2 pixels' coordinates: those outside the triangle
 * compute theirs too (s2_mark_helpers) */
TEST_F(sgx2_fs_dep_test, uncovered_pixels_compute_the_coordinate)
{
   std::string s = build(SGX_DBG2_NO_FMA_LANES);

   ASSERT_NE(s.find("smp.2d"), std::string::npos) << s;
   EXPECT_EQ(skipped_coordinate_writes(s), 0u) << s;
}

/* vec2(1.0, b) with b in pa0, the coordinate over pa0 and pa1: b is read before 1.0 takes its
 * register (hardware 2026-12-19, dEQP random.texture.fragment.12: one flat color) */
TEST_F(sgx2_compile_test, coordinate_over_the_varying_it_reads)
{
   static const uint32_t words[SGX_DEP_TEX_UNITS][SGX_DEP_TEX_WORDS] = {
      {0x000e0e00, 0xcc03f03f, 0x3e007000, 0x3e000000},
   };
   nir_variable *v = varying("b", 1, VARYING_SLOT_VAR0);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);

   extra_opts.tex_bgra = 1;
   extra_opts.dep_state_sa = true;
   extra_opts.dep_pa0 = true;
   extra_opts.uniform_immediates = true;
   extra_opts.dep_tex_mask = 1;
   extra_opts.dep_tex_words = words;
   color(tex_of(b, smp, nir_vec2(&b, nir_imm_float(&b, 1.0f), nir_load_var(&b, v))));
   ASSERT_TRUE(compile()) << out.log;
   std::string s = text();
   ASSERT_NE(s.find("smp.2d pa0, pa0, "), std::string::npos) << s;
   ASSERT_NE(s.find("limm pa0, #1065353216"), std::string::npos) << s;
   /* pa0 is read once, before the limm that writes it */
   EXPECT_NE(s.find(", pa0, #0"), std::string::npos) << s;
   EXPECT_LT(s.find(", pa0, #0"), s.find("limm pa0, #1065353216")) << s;
}

/* and where a float word makes it: the class's unnamed h23 is the same flag */
TEST_F(sgx2_fs_dep_test, uncovered_pixels_run_the_coordinates_float_words)
{
   std::string s = build(0);

   EXPECT_NE(s.substr(0, s.find("smp.2d")).find("h23=0"), std::string::npos) << s;
   EXPECT_EQ(s.substr(s.find("smp.2d")).find("h23=0"), std::string::npos) << s;
}

TEST_F(sgx2_fs_dep_test, nohelpers_skips_uncovered_pixels)
{
   std::string s = build(SGX_DBG2_NO_FMA_LANES | SGX_DBG2_NO_HELPERS);

   EXPECT_GT(skipped_coordinate_writes(s), 0u) << s;
}

TEST_F(sgx2_fs_dep_test, nofmalanes_copies_the_coordinate)
{
   std::string s = build(SGX_DBG2_NO_FMA_LANES);

   EXPECT_NE(s.find("or pa0, pa2"), std::string::npos) << s;
   EXPECT_EQ(out.n_code, FS_DEP_WORDS + 1) << s;
}

/*
 * A discarding program's two phases (sgx2_compile.c, above s2_finish; the stock driver's
 * layout on the SGX544): phas.i naming phase 1 with the temporaries and wait 1, phase 0
 * up to the keep test into p1, (p1) atst8 pa0, pa0 [end] on two sa words, the feedback
 * nop, phase 1 with no end, and the closing phas.i [end wait=7]. Returns the lines.
 */
static std::vector<std::string>
expect_two_phases(const struct sgx_shader &out, const std::string &t, unsigned kill_sa)
{
   std::vector<std::string> l;
   for (size_t p = 0, q; (q = t.find('\n', p)) != std::string::npos; p = q + 1)
      l.push_back(t.substr(p, q - p));
   EXPECT_TRUE(out.discards);
   EXPECT_EQ(out.kill_sa, kill_sa);
   EXPECT_EQ(l.size(), out.n_code) << t;
   EXPECT_GE(out.phase1, 3u) << t;
   if (l.size() != out.n_code || out.phase1 < 3u || out.phase1 >= out.n_code)
      return l;
   char want[96];
   snprintf(want, sizeof(want), "phas.i #%u, #%u [wait=1]", out.phase1,
            (out.n_temps + SGX2_ISA_PHAS_TEMPS_PER_UNIT - 1) / SGX2_ISA_PHAS_TEMPS_PER_UNIT);
   EXPECT_EQ(l[0], want) << t;
   snprintf(want, sizeof(want), "(p1) atst8 pa0, pa0, sa%u, sa%u [end]", kill_sa, kill_sa + 1);
   EXPECT_EQ(l[out.phase1 - 2], want) << t;
   EXPECT_EQ(l[out.phase1 - 1], "nop") << t;
   EXPECT_EQ(l.back(), "phas.i #0, #0 [end wait=7]") << t;
   /* the keep test into p1 is in phase 0; nothing but the kill and the closing word ends */
   bool test = false;
   for (unsigned i = 1; i < out.phase1 - 2; i++)
      test |= l[i].find("test.fsub.") == 0 && l[i].find(" p1, ") != std::string::npos;
   EXPECT_TRUE(test) << t;
   for (unsigned i = 0; i + 1 < l.size(); i++)
      if (i != out.phase1 - 2) {
         EXPECT_EQ(l[i].find("end"), std::string::npos) << i << ": " << t;
      }
   /* phase 1 writes the color to o0 */
   bool color = false;
   for (unsigned i = out.phase1; i + 1 < l.size(); i++)
      color |= l[i].find(" o0, ") != std::string::npos;
   EXPECT_TRUE(color) << t;
   return l;
}

/*
 * glmark2's ideas scene, ideas-logo-shadow.frag: gl_FragCoord.xy / 32 samples an RGBA
 * texture and discards alpha < 0.5. The NIR is the one the tablet log shows
 * (a tablet run, 2026-12-18): a computed coordinate (a
 * dependent read) and a terminate_if on the texel's alpha. With
 * SGX_COMPILER_DEBUG=nodiscard (no_discard) the backend refuses the discard.
 */
TEST_F(sgx2_compile_test, ideas_logo_shadow_discard_refused_with_nodiscard)
{
   extra_opts.no_discard = true;
   ideas_logo_shadow();
   EXPECT_FALSE(compile());
   ASSERT_NE(out.log, nullptr);
   EXPECT_NE(strstr(out.log, "USSE2: discard (refused: nodiscard"), nullptr)
      << out.log;
}

/* by default the discard is the stock form: the keep condition (alpha >= 0.5, the inverse
 * of alpha < 0.5) tested into p1, the kill, and two phases. With the driver's dep_state_sa the
 * dependent read's state words are sa0-sa3, so the kill's two words go after them, in sa4 and
 * sa5; the texel is in pa, which phase 1 packs */
TEST_F(sgx2_compile_test, ideas_logo_shadow_discard_two_phases)
{
   extra_opts.dep_state_sa = true;
   ideas_logo_shadow();
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(out.n_code1, 0u);
   EXPECT_EQ(out.dep_sa_base, 0u);
   EXPECT_EQ(out.n_dep_sa, 4u);
   bool feedback = false;
   for (unsigned i = 0; i < out.n_blocks; i++)
      feedback |= out.blocks[i].kind == SGX_BLOCK_FEEDBACK && out.blocks[i].at == out.phase1 - 1;
   EXPECT_TRUE(feedback);
   std::string t = text();
   EXPECT_NE(t.find("test.fsub.ge p1, "), std::string::npos) << t;
   expect_two_phases(out, t, 4u);
}

/* a varying test: the comparison only the discard reads is tested into p1 itself, its keep
 * condition inverted (v.x < 0.5 discards, so keep is v.x >= 0.5); no 1.0 / 0.0 comparison
 * value is made. The kill reads sa3 and sa4, as stock's */
TEST_F(sgx2_compile_test, discard_varying_test_two_phases)
{
   nir_variable *v = varying("v", 4, VARYING_SLOT_VAR0);
   nir_def *x = nir_load_var(&b, v);
   nir_discard_if(&b, nir_flt_imm(&b, nir_channel(&b, x, 0), 0.5f));
   color(x);
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();
   EXPECT_NE(t.find("test.fsub.ge p1, "), std::string::npos) << t;
   EXPECT_EQ(t.find("testmask"), std::string::npos) << t;
   expect_two_phases(out, t, 3u);
}

/* a uniform test (stock's discard_const: tint.a < 0.5), the uniform an immediate */
TEST_F(sgx2_compile_test, discard_uniform_test_two_phases)
{
   static const float values[4] = {1.0f, 1.0f, 1.0f, 1.0f};
   uint32_t bits[4];

   memcpy(bits, values, sizeof(bits));
   extra_opts.uniform_immediates = true;
   extra_opts.uniform_values = bits;
   extra_opts.uniform_dwords = 4;
   nir_variable *u = var(nir_var_uniform, glsl_vec4_type(), "tint", -1);
   nir_variable *v = varying("v", 4, VARYING_SLOT_VAR0);
   nir_def *tint = nir_load_var(&b, u);
   nir_discard_if(&b, nir_flt_imm(&b, nir_channel(&b, tint, 3), 0.5f));
   color(nir_fmul(&b, nir_load_var(&b, v), tint));
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();
   EXPECT_NE(t.find("test.fsub.ge p1, "), std::string::npos) << t;
   expect_two_phases(out, t, 3u);
}

/* a comparison with another reader: the discard's own comparison is tested
 * straight into p1 (the color's copy of the expression is a separate NIR def,
 * made as a testmask 1.0 / 0.0 value) */
TEST_F(sgx2_compile_test, discard_comparison_also_used_by_color)
{
   nir_variable *v = varying("v", 4, VARYING_SLOT_VAR0);
   nir_def *x = nir_load_var(&b, v);
   nir_def *cmp = nir_flt_imm(&b, nir_channel(&b, x, 0), 0.5f);
   nir_discard_if(&b, cmp);
   color(nir_vec4(&b, nir_b2f32(&b, cmp), nir_channel(&b, x, 1), nir_channel(&b, x, 2),
                   nir_channel(&b, x, 3)));
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();
   EXPECT_NE(t.find("test.fsub.ge p1, "), std::string::npos) << t;
   EXPECT_NE(t.find("testmask"), std::string::npos) << t;
   expect_two_phases(out, t, 3u);
}

/* an unconditional discard sets the keep predicate false */
TEST_F(sgx2_compile_test, discard_unconditional_is_always_false_keep)
{
   nir_variable *v = varying("v", 4, VARYING_SLOT_VAR0);
   nir_def *x = nir_load_var(&b, v);
   nir_discard(&b);
   color(x);
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();
   EXPECT_NE(t.find("test.fsub.ne p1, "), std::string::npos) << t;
   expect_two_phases(out, t, 3u);
}

/* a value computed before the discard into a temporary and read after it would have to
 * survive the phase split, which is not known: refused without the kill after the color */
TEST_F(sgx2_compile_test, discard_temporary_across_the_split_is_refused_with_nolatekill)
{
   extra_opts.debug2 = SGX_DBG2_NO_LATE_KILL;
   nir_variable *v = varying("v", 4, VARYING_SLOT_VAR0);
   nir_def *x = nir_load_var(&b, v);
   nir_def *y = nir_fmul(&b, x, x);
   nir_discard_if(&b, nir_flt_imm(&b, nir_channel(&b, y, 0), 0.25f));
   color(y);
   EXPECT_FALSE(compile());
   ASSERT_NE(out.log, nullptr);
   EXPECT_NE(strstr(out.log, "not split into two phases: a temporary phase 0 writes is read in phase 1"),
             nullptr)
      << out.log;
}

/* the kill after the color: phase 0 keeps the color in a pa of its own, past the task's others,
 * and phase 1 moves it to o0 and reads nothing else phase 0 made */
static void
expect_late_kill(const struct sgx_shader &out, const std::string &t)
{
   std::vector<std::string> l = expect_two_phases(out, t, 3u);
   char keep[32], move[32];

   ASSERT_EQ(l.size(), out.n_code) << t;
   snprintf(keep, sizeof(keep), "or pa%u, pa0, #0", out.n_pa - 1);
   snprintf(move, sizeof(move), "or o0, pa%u, ", out.n_pa - 1);
   EXPECT_EQ(l[out.phase1 - 3].rfind(keep, 0), 0u) << t;
   EXPECT_NE(t.find(move), std::string::npos) << t;
   for (unsigned i = out.phase1; i < l.size(); i++)
      EXPECT_EQ(l[i].find(" pa0"), std::string::npos) << t;
}

TEST_F(sgx2_compile_test, discard_temporary_across_the_split_kills_after_the_color)
{
   nir_variable *v = varying("v", 4, VARYING_SLOT_VAR0);
   nir_def *x = nir_load_var(&b, v);
   nir_def *y = nir_fmul(&b, x, x);
   nir_discard_if(&b, nir_flt_imm(&b, nir_channel(&b, y, 0), 0.25f));
   color(y);
   ASSERT_TRUE(compile()) << out.log;
   expect_late_kill(out, text());
   EXPECT_EQ(out.n_pa, 5u);
}

/* two discards are one kill */
TEST_F(sgx2_compile_test, two_discards_are_one_kill)
{
   nir_variable *v = varying("v", 4, VARYING_SLOT_VAR0);
   nir_def *x = nir_load_var(&b, v);
   nir_discard_if(&b, nir_flt_imm(&b, nir_channel(&b, x, 0), 0.25f));
   nir_discard_if(&b, nir_flt_imm(&b, nir_channel(&b, x, 1), 0.75f));
   color(x);
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();
   EXPECT_EQ(t.find("atst8"), t.rfind("atst8")) << t;
   expect_two_phases(out, t, 3u);
}

/* dEQP's dynamic_loop_dynamic: a discard in a loop bounded by a uniform leaves the loop, and the
 * kill is past it */
TEST_F(sgx2_compile_test, discard_in_a_loop_is_killed_past_it)
{
   nir_variable *n = var(nir_var_uniform, glsl_float_type(), "n", -1);
   nir_variable *v = varying("v", 4, VARYING_SLOT_VAR0);
   nir_variable *i = nir_local_variable_create(b.impl, glsl_float_type(), "i");
   nir_def *x = nir_load_var(&b, v);

   nir_store_var(&b, i, nir_imm_float(&b, 0.0f), 1);
   nir_loop *loop = nir_push_loop(&b);
   nir_def *k = nir_load_var(&b, i);
   nir_break_if(&b, nir_fge(&b, k, nir_load_var(&b, n)));
   nir_discard_if(&b, nir_iand(&b, nir_flt_imm(&b, nir_fneg(&b, k), 0.0f),
                               nir_flt_imm(&b, nir_channel(&b, x, 0), 0.5f)));
   nir_store_var(&b, i, nir_fadd_imm(&b, k, 1.0f), 1);
   nir_pop_loop(&b, loop);
   color(x);
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();
   size_t kill = t.find("atst8"), branch = t.rfind("br");
   ASSERT_NE(branch, std::string::npos) << t;
   EXPECT_LT(branch, kill) << t;
   EXPECT_EQ(kill, t.rfind("atst8")) << t;
   expect_two_phases(out, t, 3u);
}

/* a discard in a branch on a uniform */
TEST_F(sgx2_compile_test, discard_in_a_branch_is_killed_past_it)
{
   nir_variable *n = var(nir_var_uniform, glsl_float_type(), "n", -1);
   nir_variable *v = varying("v", 4, VARYING_SLOT_VAR0);
   nir_def *x = nir_load_var(&b, v);

   nir_push_if(&b, nir_flt_imm(&b, nir_load_var(&b, n), 0.5f));
   nir_discard_if(&b, nir_flt_imm(&b, nir_channel(&b, x, 0), 0.5f));
   nir_pop_if(&b, NULL);
   color(nir_fmul(&b, x, x));
   ASSERT_TRUE(compile()) << out.log;
   expect_two_phases(out, text(), 3u);
}

/* dFdx and dFdy of a computed value: the two words, and what feeds them runs on the uncovered pixels */
TEST_F(sgx2_compile_test, derivatives)
{
   for (unsigned n = 1; n <= 4; n++) {
      start_fragment();
      nir_def *x = nir_load_var(&b, varying("v", 4, VARYING_SLOT_VAR0));
      nir_def *c = nir_fmul_imm(&b, nir_trim_vector(&b, nir_fmul(&b, x, x), n), 3.0);
      nir_def *sum = nir_fadd(&b, nir_fabs(&b, nir_ddx(&b, c)), nir_fabs(&b, nir_ddy(&b, c)));

      color(nir_pad_vector_imm_int(&b, sum, 0, 4));
      ASSERT_TRUE(compile()) << out.log;
      std::string t = text();
      size_t words[2] = {0, 0};

      for (unsigned y = 0; y < 2; y++)
         for (size_t at = 0; (at = t.find(y ? "fdsy " : "fdsx ", at)) != std::string::npos; at++)
            words[y]++;
      EXPECT_EQ(words[0], (n + 1) / 2) << t;
      EXPECT_EQ(words[1], (n + 1) / 2) << t;
   }
}

/* with blending and no depth or stencil written (discard_keeps_tile): no kill. The blended color is
 * in a pa, and o0 is written once, by the last word, from it or from the tile under the mask */
#define TEST_LOGICOP_XOR 6 /* enum pipe_logicop's */
TEST_F(sgx2_compile_test, discard_with_blending_keeps_the_tile)
{
   for (unsigned form = 0; form < 4; form++) {
      const bool always = form == 1;

      start_fragment();
      extra_opts.blend = {};
      extra_opts.blend.enable = true;
      extra_opts.discard_keeps_tile = true;
      extra_opts.blend.rgb_src = extra_opts.blend.alpha_src = SGX2_BLEND_FACTOR_ONE;
      extra_opts.blend.rgb_dst = extra_opts.blend.alpha_dst = SGX2_BLEND_FACTOR_ONE;
      if (form == 2) /* the product form */
         extra_opts.blend.keep = SGX2_BLEND_KEEP_A_FLAG;
      if (form == 3)
         extra_opts.blend.logicop = TEST_LOGICOP_XOR + SGX2_LOGICOP_BIAS;
      nir_variable *v = varying("v", 4, VARYING_SLOT_VAR0);
      nir_def *x = nir_load_var(&b, v);
      if (always)
         nir_discard(&b);
      else
         nir_discard_if(&b, nir_flt_imm(&b, nir_channel(&b, x, 0), 0.5f));
      color(x);
      ASSERT_TRUE(compile()) << out.log;
      EXPECT_FALSE(out.discards);
      EXPECT_EQ(out.phase1, 0u);
      EXPECT_EQ(out.n_pa, 6u); /* the varying's four, the mask, the blended color */
      std::string t = text();

      EXPECT_EQ(t.find("atst8"), std::string::npos) << t;
      size_t o0 = t.find("or o0, "), end = t.find("end");
      ASSERT_NE(o0, std::string::npos) << t;
      EXPECT_GT(end, o0) << t;
      EXPECT_EQ(t.find(" o0, ", o0 + 5), std::string::npos) << t;
      EXPECT_NE(t.find("and r1, o0, pa4"), std::string::npos) << t;
   }
}

/* with blending the draw would not be punch-through; its form is not known on the SGX544 */
TEST_F(sgx2_compile_test, discard_with_blending_is_refused)
{
   extra_opts.blend.enable = true;
   nir_variable *v = varying("v", 4, VARYING_SLOT_VAR0);
   nir_def *x = nir_load_var(&b, v);
   nir_discard_if(&b, nir_flt_imm(&b, nir_channel(&b, x, 0), 0.5f));
   color(x);
   EXPECT_FALSE(compile());
   ASSERT_NE(out.log, nullptr);
   EXPECT_NE(strstr(out.log, "discard with blending"), nullptr) << out.log;
}

/* A vertex program's texture2D (usse2-isa.md "0x1c, texture reads in a vertex program"): the
 * explicit-lod smp at level 0, its coordinate, lod, state and texel in temporaries, as pa holds
 * the attributes */
TEST_F(sgx2_compile_test, texture_vertex_read_is_an_explicit_lod_read)
{
   static const uint32_t words[SGX_DEP_TEX_UNITS][SGX_DEP_TEX_WORDS] = {
      {0x000e0e00, 0xcc03f03f, 0x3e007000, 0x3e000000},
   };

   start_vertex();
   nir_variable *in = var(nir_var_shader_in, glsl_vec4_type(), "a", VERT_ATTRIB_GENERIC0);
   nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(), "gl_Position", VARYING_SLOT_POS);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);
   nir_def *a = nir_load_var(&b, in);

   extra_opts.dep_tex_mask = 1;
   extra_opts.dep_tex_words = words;
   nir_store_var(&b, pos, nir_fadd(&b, a, tex_of(b, smp, nir_trim_vector(&b, a, 2))), 0xf);
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();
   size_t at = t.find("smp.2d");

   ASSERT_NE(at, std::string::npos) << t;
   std::string line = t.substr(at, t.find('\n', at) - at);
   EXPECT_EQ(line.find("pa"), std::string::npos) << t;
   EXPECT_EQ(line.find("sa"), std::string::npos) << t;
   EXPECT_NE(line.find("lod"), std::string::npos) << t;
   EXPECT_NE(t.find("wdf", at), std::string::npos) << t;
   EXPECT_EQ(out.dep_tex_read, 1u);
}

/* ... with a LINEAR magnifying and a nearest minifying filter of mipmaps, or any other: the program
 * reads the level of detail it is given. GLES 2.0's magnification of a level of detail up to 0.5 is
 * the driver's, in an ES 2.0 context only (sgx_program.c lower_es2_mag, since 2825d727f: an ES 3.0
 * context magnifies only up to 0); this test once expected the compiler's switch (an asr) for the
 * first two */
TEST_F(sgx2_compile_test, texture_vertex_read_leaves_level_half_to_the_driver)
{
   static const struct {
      uint32_t t0;
      bool lod;
   } cases[] = {
      {0x07f81000, true},  /* mag LINEAR, min nearest, mipmaps */
      {0x07f81200, true},  /* ... and LINEAR between levels */
      {0x07f81400, true},  /* min LINEAR too */
      {0x07f80000, true},  /* neither */
      {0x07fe1000, true},  /* no mipmaps */
      {0x07f81000, false}, /* texture2D: level 0 */
   };

   for (const auto &k : cases) {
      uint32_t words[SGX_DEP_TEX_UNITS][SGX_DEP_TEX_WORDS] = {
         {k.t0, 0xcc03f03f, 0x3e007000, 0x3e000000},
      };

      start_fragment(); /* (frees the last) */
      start_vertex();
      nir_variable *in = var(nir_var_shader_in, glsl_vec4_type(), "a", VERT_ATTRIB_GENERIC0);
      nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(), "gl_Position", VARYING_SLOT_POS);
      nir_variable *smp = var(nir_var_uniform,
         glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);
      nir_def *a = nir_load_var(&b, in);
      nir_def *texel = tex_of(b, smp, nir_trim_vector(&b, a, 2),
                              k.lod ? nir_channel(&b, a, 3) : nullptr);

      extra_opts.dep_tex_mask = 1;
      extra_opts.dep_tex_words = words;
      nir_store_var(&b, pos, nir_fadd(&b, a, texel), 0xf);
      ASSERT_TRUE(compile()) << out.log;
      std::string t = text();

      EXPECT_EQ(t.find("asr "), std::string::npos) << std::hex << k.t0 << "\n" << t;
   }
}

/* ... and its textureCube: the coordinate's three registers in a row, whatever made them (dEQP
 * texture.vertex.cube on the tablet: wrong faces when the third was elsewhere) */
TEST_F(sgx2_compile_test, texture_vertex_cube_coordinate_is_one_run)
{
   static const uint32_t words[SGX_DEP_TEX_UNITS][SGX_DEP_TEX_WORDS] = {
      {0x000e0e00, 0xcc03f03f, 0x3e007000, 0x3e000000},
   };

   start_vertex();
   nir_variable *in = var(nir_var_shader_in, glsl_vec4_type(), "a", VERT_ATTRIB_GENERIC0);
   nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(), "gl_Position", VARYING_SLOT_POS);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_CUBE, false, false, GLSL_TYPE_FLOAT), "t", -1);
   nir_def *a = nir_load_var(&b, in);

   extra_opts.dep_tex_mask = 1;
   extra_opts.dep_tex_words = words;
   nir_store_var(&b, pos, nir_fadd(&b, a, tex_of(b, smp, nir_trim_vector(&b, a, 3))), 0xf);
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();
   size_t at = t.find("smp.3d"), r;

   ASSERT_NE(at, std::string::npos) << t;
   std::string line = t.substr(at, t.find('\n', at) - at), before = t.substr(0, at);
   EXPECT_NE(line.find("lod"), std::string::npos) << t;
   /* the second operand, the first source: its register and the two after it are each written */
   r = line.find(", r");
   ASSERT_NE(r, std::string::npos) << t;
   unsigned first = (unsigned)atoi(line.c_str() + r + 3);
   for (unsigned k = 0; k < 3; k++)
      EXPECT_NE(before.find(" r" + std::to_string(first + k) + ","), std::string::npos) << t;
   EXPECT_EQ(out.dep_tex_read, 1u);
}

/* gl_FrontFacing (usse2-isa.md "gl_FrontFacing: special register g16, bit 0"): the bit spread to
 * a boolean, and inverted when the draw's front faces are the clockwise ones */
TEST_F(sgx2_compile_test, front_facing_reads_g16_and_follows_the_front_winding)
{
   std::string t[2];

   for (unsigned invert = 0; invert < 2; invert++) {
      ralloc_free(b.shader);
      b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, sgx_nir_options(), "test");
      extra_opts.front_sa = 5; /* (the driver's: the face is read, not taken as true) */
      extra_opts.front_face_invert = invert;
      color(nir_bcsel(&b, nir_load_front_face(&b, 1), nir_imm_vec4(&b, 0, 1, 0, 1),
                       nir_imm_vec4(&b, 1, 0, 0, 1)));
      ASSERT_TRUE(compile()) << out.log;
      t[invert] = text();
      EXPECT_NE(t[invert].find("g16"), std::string::npos) << t[invert];
   }
   EXPECT_EQ(t[0].find("xor"), std::string::npos) << t[0];
   EXPECT_NE(t[1].find("xor"), std::string::npos) << t[1];
}

/* with no words given the program is a trial (the driver compiles at creation, before any texture
 * is bound), and made again for the draw's */
TEST_F(sgx2_compile_test, texture_dependent_read_trial_has_zero_words)
{
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);

   extra_opts.tex_bgra = 1;
   color(tex_of(b, smp, nir_fmul_imm(&b, nir_load_var(&b, uv), 2.0)));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(out.dep_tex_read, 1u);
}

/* The driver's order: the shader is compiled at creation (no words, a trial), a texture is bound
 * and the draw compiles it again with the unit's words. The trial must not refuse, and the second
 * program carries the words the first had as zeroes. */
TEST_F(sgx2_compile_test, texture_dependent_read_trial_then_draw_with_words)
{
   static const uint32_t words[SGX_DEP_TEX_UNITS][SGX_DEP_TEX_WORDS] = {
      {0x000e0e00, 0xcc03f03f, 0x3e007000, 0x3e000000},
   };
   std::string trial, draw;

   for (unsigned pass = 0; pass < 2; pass++) {
      ralloc_free(b.shader);
      b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, sgx_nir_options(), "test");
      nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
      nir_variable *smp = var(nir_var_uniform,
         glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);

      extra_opts.tex_bgra = 1;
      extra_opts.dep_tex_mask = pass ? 1 : 0;
      extra_opts.dep_tex_words = pass ? words : NULL;
      color(tex_of(b, smp, nir_fmul_imm(&b, nir_load_var(&b, uv), 2.0)));
      ASSERT_TRUE(compile()) << out.log;
      (pass ? draw : trial) = text();
   }
   EXPECT_NE(trial, draw);
   EXPECT_NE(trial.find("limm r0, #0\nlimm r1, #0"), std::string::npos) << trial;
   EXPECT_NE(draw.find("limm r0, #921088\n"), std::string::npos) << draw;
}

/* The words of the program that ran on the hardware (usse2/lab/smp vr.s: T0 to T3 of a 64 x 64
 * texture into r0-r3 by limm, the coordinate (0.5, 0.5) into pa0 and pa1 by limm, `smp.2d pa0,
 * pa0, r0`, `wdf`): a constant coordinate compiles to the same words, so each of them must be in
 * the program, including the smp, whose state operand is the pair r0 and whose coordinate and
 * destination are the pair pa0. */
TEST_F(sgx2_compile_test, texture_dependent_read_matches_the_hardware_probe_words)
{
   /* (the probe's nop before the sample: SGX_COMPILER_DEBUG2=smpnop; its limms had skipinv) */
   extra_opts.debug2 |= SGX_DBG2_SMP_NOP | SGX_DBG2_NO_HELPERS;
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);
   static const uint32_t words[SGX_DEP_TEX_UNITS][SGX_DEP_TEX_WORDS] = {
      {0x000e0e00, 0xcc03f03f, 0x3e007000, 0x3e000000},
   };
   static const uint64_t probe[] = {
      0xfca00000000e0e00ull, /* limm r0, T0 */
      0xfca330000023f03full, /* limm r1, T1 */
      0xfca0f10000407000ull, /* limm r2, T2 */
      0xfca0f10000600000ull, /* limm r3, T3 */
      0xfca0f18200000000ull, /* limm pa0, 0.5 */
      0xfca0f18200200000ull, /* limm pa1, 0.5 */
      0xf800094000000000ull, /* nop [nosched] */
      0xe001048420000000ull, /* smp.2d pa0, pa0, r0 */
      0xf920000000000000ull, /* wdf */
   };

   extra_opts.tex_bgra = 1;
   extra_opts.dep_tex_mask = 1;
   extra_opts.dep_tex_words = words;
   color(tex_of(b, smp, nir_imm_vec2(&b, 0.5f, 0.5f)));
   ASSERT_TRUE(compile()) << out.log;
   for (unsigned k = 0; k < ARRAY_SIZE(probe); k++) {
      bool found = false;

      for (unsigned i = 0; i < out.n_code; i++)
         found |= out.code[i] == probe[k];
      EXPECT_TRUE(found) << "probe word " << k << " is not in the program:\n" << text();
   }
}

/* the probe of the smp word: dep_pa0 puts the first read's pair at pa0 as in the program that
 * ran (20000000 e0010484) */
TEST_F(sgx2_compile_test, texture_dependent_read_pa0_probe)
{
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);
   static const uint32_t words[SGX_DEP_TEX_UNITS][SGX_DEP_TEX_WORDS] = {
      {0x000e0e00, 0xcc03f03f, 0x3e007000, 0x3e000000},
   };
   static const uint64_t smp_pa0 = 0xe001048420000000ull;

   extra_opts.tex_bgra = 1;
   extra_opts.dep_tex_mask = 1;
   extra_opts.dep_tex_words = words;
   extra_opts.dep_pa0 = true;
   color(tex_of(b, smp, nir_fmul_imm(&b, nir_load_var(&b, uv), 2.0)));
   ASSERT_TRUE(compile()) << out.log;
   bool found = false;
   for (unsigned i = 0; i < out.n_code; i++)
      found |= out.code[i] == smp_pa0;
   EXPECT_TRUE(found) << text();
   EXPECT_NE(text().find("smp.2d pa0, pa0, r0"), std::string::npos) << text();
}

/* a dependent read in the pa0 form whose coordinate has its varying in y, or both swapped: the
 * coordinate is written over pa0-pa1, which still hold the varying (dEQP random.texture.fragment.12:
 * vec2(1.0, v) wrote pa0 = 1.0 and then copied it to pa1, so both coordinates were 1.0) */
class sgx2_dep_coord_order_test : public sgx2_compile_test {
 protected:
   uint32_t words[SGX_DEP_TEX_UNITS][SGX_DEP_TEX_WORDS] = {
      {0x000e0e00, 0xcc03f03f, 0x3e007000, 0x3e000000},
   };

   /* the program's words before its smp, for a coordinate made from a vec<comps> varying */
   std::string coordinate_words(unsigned comps, const std::function<nir_def *(nir_def *)> &make)
   {
      driver_options();
      /* (the copies into pa0-pa1 the test looks at: coordprop would read their source instead) */
      extra_opts.so_off |= SGX_SO_COORD_PROP_FLAG;
      extra_opts.dep_state_sa = true;
      extra_opts.dep_pa0 = true;
      extra_opts.tex_bgra = 1;
      extra_opts.dep_tex_mask = 1;
      extra_opts.dep_tex_words = words;
      nir_def *v = nir_load_var(&b, varying("v", comps, VARYING_SLOT_VAR0));
      nir_variable *samp =
         var(nir_var_uniform, glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT),
             "t", 0);
      color(tex_of(b, samp, make(v)));
      EXPECT_TRUE(compile()) << out.log;
      const std::string s = text();
      return s.substr(0, s.find("smp"));
   }
};

TEST_F(sgx2_dep_coord_order_test, the_varying_in_y_is_read_before_x_is_written)
{
   const std::string s = coordinate_words(
      1, [this](nir_def *v) { return nir_vec2(&b, nir_imm_float(&b, 1.0f), v); });
   const size_t y = s.find("or pa1, pa0, #0"), x = s.find("limm pa0, #1065353216");

   ASSERT_NE(y, std::string::npos) << s;
   ASSERT_NE(x, std::string::npos) << s;
   EXPECT_LT(y, x) << s;
}

TEST_F(sgx2_dep_coord_order_test, a_swapped_varying_goes_through_temporaries)
{
   const std::string s = coordinate_words(
      2, [this](nir_def *v) { return nir_vec2(&b, nir_channel(&b, v, 1), nir_channel(&b, v, 0)); });
   const size_t write = std::min(s.find("or pa0,"), s.find("or pa1,"));

   ASSERT_NE(write, std::string::npos) << s;
   /* nothing reads the varying once either register of the coordinate is written */
   EXPECT_EQ(s.find(", pa0", write), std::string::npos) << s;
   EXPECT_EQ(s.find(", pa1", write), std::string::npos) << s;
}

/* the variants of the order and spacing around the smp: the state first puts its four limms
 * before the coordinate's arithmetic and keeps the quad off that arithmetic's registers */
TEST_F(sgx2_compile_test, texture_dependent_read_state_first_variant)
{
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);
   static const uint32_t words[SGX_DEP_TEX_UNITS][SGX_DEP_TEX_WORDS] = {
      {0x000e0e00, 0xcc03f03f, 0x3e007000, 0x3e000000},
   };

   extra_opts.tex_bgra = 1;
   extra_opts.dep_tex_mask = 1;
   extra_opts.dep_tex_words = words;
   extra_opts.dep_variant = SGX_DEP_VARIANT_STATE_FIRST | SGX_DEP_VARIANT_PAD | SGX_DEP_VARIANT_NOSCHED;
   color(tex_of(b, smp, nir_fmul_imm(&b, nir_load_var(&b, uv), 2.0)));
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();
   size_t state = t.find("limm r"), fma = t.find("fma");

   /* the first limm is a state word (T3 of the reversed order), before any arithmetic, and
    * the quad is not the arithmetic's registers */
   EXPECT_NE(t.find("#1040187392"), std::string::npos) << t;
   EXPECT_LT(t.find("#1040187392"), fma) << t;
   EXPECT_LT(t.find("#921088"), fma) << t;
   EXPECT_NE(state, std::string::npos);
   EXPECT_NE(t.find("[nosched"), std::string::npos) << t;
}

/* where the smp reads its state: temporaries from a given register, or a pa quad */
TEST_F(sgx2_compile_test, texture_dependent_read_state_register_probes)
{
   static const uint32_t words[SGX_DEP_TEX_UNITS][SGX_DEP_TEX_WORDS] = {
      {0x000e0e00, 0xcc03f03f, 0x3e007000, 0x3e000000},
   };

   for (unsigned pass = 0; pass < 2; pass++) {
      ralloc_free(b.shader);
      b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, sgx_nir_options(), "test");
      nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
      nir_variable *smp = var(nir_var_uniform,
         glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);

      extra_opts.tex_bgra = 1;
      extra_opts.dep_tex_mask = 1;
      extra_opts.dep_tex_words = words;
      extra_opts.dep_state_reg = pass ? 0 : 8;
      extra_opts.dep_state_in_pa = pass;
      extra_opts.dep_state_pa = 8;
      color(tex_of(b, smp, nir_fmul_imm(&b, nir_load_var(&b, uv), 2.0)));
      ASSERT_TRUE(compile()) << out.log;
      std::string t = text();

      if (!pass) {
         EXPECT_NE(t.find("smp.2d pa2, pa2, r8"), std::string::npos) << t;
         EXPECT_NE(t.find("limm r11, #1040187392"), std::string::npos) << t;
      } else {
         EXPECT_NE(t.find("smp.2d pa2, pa2, pa8"), std::string::npos) << t;
         EXPECT_NE(t.find("limm pa11, #1040187392"), std::string::npos) << t;
         EXPECT_EQ(out.n_pa, 12u);
      }
   }
}

/* the temporaries a pixel program declares cover every register an instruction names, the
 * state quad a limm alone writes included, wherever it is put */
TEST_F(sgx2_compile_test, texture_dependent_read_declared_temps_cover_every_register)
{
   static const uint32_t words[SGX_DEP_TEX_UNITS][SGX_DEP_TEX_WORDS] = {
      {0x000e0e00, 0xcc03f03f, 0x3e007000, 0x3e000000},
   };
   static const unsigned state_regs[] = {0, 8, 16};

   for (unsigned k = 0; k < ARRAY_SIZE(state_regs); k++) {
      ralloc_free(b.shader);
      b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, sgx_nir_options(), "test");
      nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
      nir_variable *smp = var(nir_var_uniform,
         glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);

      extra_opts.tex_bgra = 1;
      extra_opts.dep_tex_mask = 1;
      extra_opts.dep_tex_words = words;
      extra_opts.dep_state_reg = state_regs[k];
      color(tex_of(b, smp, nir_fmul_imm(&b, nir_load_var(&b, uv), 2.0)));
      ASSERT_TRUE(compile()) << out.log;
      /* the state quad is r<reg>..r<reg>+3 */
      EXPECT_GE(out.n_temps_used, state_regs[k] + 4u) << text();
      EXPECT_GE(out.n_temps, out.n_temps_used) << text();
      EXPECT_EQ(out.n_temps % 2u, 0u);
   }
}

/* the state in sa: the smp reads saK, no limm writes the words, and the compile hands the words
 * to the driver for the draw's secondary program */
TEST_F(sgx2_compile_test, texture_dependent_read_state_in_sa)
{
   static const uint32_t words[SGX_DEP_TEX_UNITS][SGX_DEP_TEX_WORDS] = {
      {0x000e0e00, 0xcc03f03f, 0x3e007000, 0x3e000000},
   };
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);

   extra_opts.tex_bgra = 1;
   extra_opts.dep_tex_mask = 1;
   extra_opts.dep_tex_words = words;
   extra_opts.dep_state_sa = true;
   extra_opts.uniform_immediates = true;
   extra_opts.dep_state_sa_base = 2;
   color(tex_of(b, smp, nir_fmul_imm(&b, nir_load_var(&b, uv), 2.0)));
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();

   EXPECT_NE(t.find("smp.2d pa2, pa2, sa2"), std::string::npos) << t;
   EXPECT_EQ(t.find("#1040187392"), std::string::npos) << t; /* T3: no limm of a state word */
   EXPECT_EQ(out.n_dep_sa, 4u);
   EXPECT_EQ(out.dep_sa_base, 2u);
   for (unsigned k = 0; k < SGX_DEP_TEX_WORDS; k++)
      EXPECT_EQ(out.dep_sa[k], words[0][k]) << k;
}

/* a unit with no words (no texture bound, say) cannot be read this way */
TEST_F(sgx2_compile_test, texture_computed_coordinate_of_a_unit_without_words_refused)
{
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);
   static const uint32_t words[SGX_DEP_TEX_UNITS][SGX_DEP_TEX_WORDS] = {};

   extra_opts.tex_bgra = 1;
   extra_opts.dep_tex_mask = 0;
   extra_opts.dep_tex_words = words;
   color(tex_of(b, smp, nir_fmul_imm(&b, nir_load_var(&b, uv), 2.0)));
   EXPECT_FALSE(compile());
   EXPECT_NE(std::string(out.log).find("texture words"), std::string::npos) << out.log;
}

/* smp h12-15 4: a value the hardware returns packed U8 for, as 0 (hardware 2026-12-18) */
#define DEP_TEST_SMP_RETURN_U8_ALT 0x4u

/* arithmetic on a dependent read's texel: the read returns it as four F32 registers (smp h12-15
 * 0xc, hardware 2026-12-18), one a stored byte, and nothing is unpacked. With T3 b31 on its state
 * the values are 0-1 (hardware 2026-12-19: sgx_tri544 op=mul under SGX_DEP_FORCE, 0 of 4096
 * pixels off), so nothing scales them; SGX_COMPILER_DEBUG2=depscale leaves b31 clear (0-255) and
 * scales each channel by 1/255 (two channels of a pair in one word) */
#define DEP_TEST_U8_UNORM_SCALE_IMM ", #998277249 " /* 1/255, a word's immediate */
#define DEP_TEST_T3_WORD            3u
#define DEP_TEST_T3_UNORM_FLAG      0x80000000u
#define DEP_TEST_T3_UNORM_LIMM      "#3187671040" /* 0x3e000000 with DEP_TEST_T3_UNORM_FLAG */

class sgx2_dep_arith_test : public sgx2_compile_test {
 protected:
   std::string compile_arith(uint64_t debug2, bool state_sa)
   {
      static const uint32_t words[SGX_DEP_TEX_UNITS][SGX_DEP_TEX_WORDS] = {
         {0x000e0e00, 0xcc03f03f, 0x3e007000, 0x3e000000},
      };
      nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
      nir_variable *smp = var(nir_var_uniform,
         glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);

      extra_opts.tex_bgra = 1;
      color(nir_fmul_imm(&b, tex_of(b, smp, nir_fmul_imm(&b, nir_load_var(&b, uv), 2.0)), 0.5));
      extra_opts.dep_tex_mask = 1;
      extra_opts.dep_tex_words = words;
      extra_opts.debug2 = debug2;
      if (state_sa) {
         extra_opts.dep_state_sa = true;
         extra_opts.uniform_immediates = true;
      }
      EXPECT_TRUE(compile()) << out.log;
      std::string t = text();

      EXPECT_NE(t.find("smp.2d"), std::string::npos) << t;
      EXPECT_NE(t.find("[h12_15=12]"), std::string::npos) << t;
      EXPECT_EQ(t.find("shr r"), std::string::npos) << t;
      EXPECT_EQ(t.find(", #1258291200 "), std::string::npos) << t;
      /* the texel's four registers are pa: the window covers them */
      EXPECT_GE(out.n_pa, 4u) << t;
      return t;
   }
};

TEST_F(sgx2_dep_arith_test, texture_dependent_read_arithmetic_returns_f32)
{
   std::string t = compile_arith(0, false);

   EXPECT_EQ(t.find(DEP_TEST_U8_UNORM_SCALE_IMM), std::string::npos) << t;
   EXPECT_NE(t.find(DEP_TEST_T3_UNORM_LIMM), std::string::npos) << t;
}

TEST_F(sgx2_dep_arith_test, texture_dependent_read_state_in_sa_normalized)
{
   std::string t = compile_arith(0, true);

   EXPECT_EQ(t.find(DEP_TEST_U8_UNORM_SCALE_IMM), std::string::npos) << t;
   ASSERT_EQ(out.n_dep_sa, 4u);
   EXPECT_EQ(out.dep_sa[DEP_TEST_T3_WORD], 0x3e000000u | DEP_TEST_T3_UNORM_FLAG);
}

TEST_F(sgx2_dep_arith_test, depscale_scales_by_1_255)
{
   std::string t = compile_arith(SGX_DBG2_DEP_F32_SCALE, true);

   EXPECT_NE(t.find(DEP_TEST_U8_UNORM_SCALE_IMM), std::string::npos) << t;
   ASSERT_EQ(out.n_dep_sa, 4u);
   EXPECT_EQ(out.dep_sa[DEP_TEST_T3_WORD], 0x3e000000u);
}

/* with the U8 return asked for (h12-15 4, which returns packed U8 like 0 on the hardware) its bytes
 * are unpacked one at a time from the one register */
TEST_F(sgx2_compile_test, texture_dependent_read_arithmetic_unpacks_u8)
{
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);

   extra_opts.tex_bgra = 1;
   extra_opts.dep_smp_mask = DEP_TEST_SMP_RETURN_U8_ALT;
   color(nir_fmul_imm(&b, tex_of(b, smp, nir_fmul_imm(&b, nir_load_var(&b, uv), 2.0)), 0.5));
   static const uint32_t words[SGX_DEP_TEX_UNITS][SGX_DEP_TEX_WORDS] = {
      {0x000e0e00, 0xcc03f03f, 0x3e007000, 0x3e000000},
   };

   extra_opts.dep_tex_mask = 1;
   extra_opts.dep_tex_words = words;
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();

   /* the result register's bytes, one at a time: shr by 8, 16, 24 (the first byte needs none), and with
    * 255, or under the exponent of 2^23 (0x4b000000), minus 2^23 (0xcb000000), times 1/255 */
   EXPECT_NE(t.find("shr r"), std::string::npos) << t;
   EXPECT_NE(t.find(", #1258291200 "), std::string::npos) << t;
   EXPECT_NE(t.find(", #3405774848 "), std::string::npos) << t;
   EXPECT_NE(t.find(", #998277249 "), std::string::npos) << t;
   EXPECT_NE(t.find("smp.2d"), std::string::npos) << t;
}
/*
 * Arithmetic on a PDS-sampled texel: it returns F16 pairs (sgx544-a31.md round 46, pa0 = R, G,
 * pa1 = B, A) and each channel read is converted to F32 by the class-0x08 move the stock
 * compiler uses for a highp read (a0040000 40810186; usse2-isa.md "F16 to F32", probable).
 */
TEST_F(sgx2_compile_test, texture_sample_times_const)
{
   NO_SO(); /* the conversions' form before cvtsecond and cvtlane */
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);

   color(nir_fmul(&b, tex_of(b, smp, nir_load_var(&b, uv)),
                   nir_imm_vec4(&b, 0.5, 1.0, 0.25, 1.0)));
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();
   ASSERT_EQ(out.n_iters, 1u);
   EXPECT_EQ(out.iters[0].regs, 2u);
   EXPECT_EQ(out.iters[0].pa, 0u);
   EXPECT_EQ(out.n_pa, 2u);
   EXPECT_NE(t.find("pck r"), std::string::npos) << t;
   EXPECT_EQ(t.find("wdf"), std::string::npos) << t;
   /* the first channel's move, the doc's word with a temporary for a destination */
   EXPECT_NE(t.find(".xxxx, pa0 [h7_8=3 h9_11=5 h16=1]"), std::string::npos) << t;
   EXPECT_NE(t.find(".yyyy, pa0 [h7_8=3 h9_11=5 h16=1]"), std::string::npos) << t;
   /* B and A: the texel's second register copied to a pair of its own, then read by x and y */
   EXPECT_NE(t.find("or r"), std::string::npos) << t;
   EXPECT_NE(t.find(", pa1, #0"), std::string::npos) << t;
   EXPECT_EQ(t.find(".zzzz"), std::string::npos) << t;
   EXPECT_EQ(t.find(".wwww"), std::string::npos) << t;
}

/* an F16 source is the first field's pair and the second field's lowest bit: a texel's second
 * register, copied to a temporary other than r0, is read with r0 in the second field */
TEST_F(sgx2_compile_test, texture_f16_unpack_source_number)
{
   NO_SO(); /* the conversions' form before cvtsecond and cvtlane */
   PIN_REGISTERS();
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);
   nir_def *t = tex_of(b, smp, nir_load_var(&b, uv));
   nir_def *zero = nir_imm_float(&b, 0.0f);

   /* red stays live past alpha's unpack, so alpha's copy isn't in red's r0 */
   color(nir_vec4(&b, nir_fmul(&b, nir_channel(&b, t, 0), nir_channel(&b, t, 3)), zero, zero,
                   nir_imm_float(&b, 1.0f)));
   ASSERT_TRUE(compile()) << out.log;
   const std::string s = text();
   unsigned copy = 0, source = 0, second = ~0u;
   const size_t at = s.find(", pa1, #0"), sel = s.find(".yyyy, r");

   ASSERT_NE(at, std::string::npos) << s;
   ASSERT_NE(sel, std::string::npos) << s;
   ASSERT_EQ(sscanf(s.c_str() + s.rfind("or r", at), "or r%u", &copy), 1) << s;
   ASSERT_EQ(sscanf(s.c_str() + s.rfind(", r", sel), ", r%u.yyyy, r%u", &source, &second), 2) << s;
   EXPECT_NE(copy, 0u) << s; /* r0 proves nothing */
   EXPECT_EQ(source, copy) << s;
   EXPECT_EQ(second, 0u) << s;
}

/* an sRGB sample: the lowering (nir_lower_tex's lower_srgb, as the driver asks
 * for an sRGB view) decodes the RGB channels with the standard curve; the
 * alpha is left as it is */
TEST_F(sgx2_compile_test, texture_srgb_decode)
{
   NO_SO(); /* the conversions' form before cvtsecond and cvtlane */
   PIN_REGISTERS();
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);

   extra_opts.tex_bgra = 1;
   nir_def *t = tex_of(b, smp, nir_load_var(&b, uv));
   color(t);
   nir_lower_tex_options to = {.lower_srgb = 1u};
   ASSERT_TRUE(nir_lower_tex(b.shader, &to));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), program(
      "or r0, pa1, #0 [skipinv]\n"
      "pck r2.x, r0.xxxx, r0 [h7_8=3 h9_11=5 h16=1]\n"
      "pck r4.x, pa0.yyyy, pa0 [h7_8=3 h9_11=5 h16=1]\n"
      "or r6, r2, #0 [skipinv]\n"
      "or r7, r4, #0 [skipinv]\n"
      "limm r8, #1033798545 [skipinv]\n"
      "fmul r10, r6, r8.x\n"
      "pck r6.x, pa0.xxxx, pa0 [h7_8=3 h9_11=5 h16=1]\n"
      "fmul r12, r6, r8.x\n"
      "or r8, r2, #0 [skipinv]\n"
      "or r9, r4, #0 [skipinv]\n"
      "limm r14, #1029785518 [skipinv]\n"
      "fadd r16, r8, r14.x\n"
      "fadd r8, r6, r14.x\n"
      "limm r14, #1064478575 [skipinv]\n"
      "fmul r18, r16, r14.x\n"
      "fmul r16, r8, r14.x\n"
      "flog2 r8.x, r18.x\n"
      "flog2 r8.y, r18.y\n"
      "flog2 r14.x, r16.x\n"
      "limm r16, #1075419546 [skipinv]\n"
      "fmul r18, r8, r16.x\n"
      "fmul r8, r14, r16.x\n"
      "fexp2 r14.x, r18.x\n"
      "fexp2 r14.y, r18.y\n"
      "fexp2 r16.x, r8.x\n"
      "limm r8, #1025879782 [skipinv]\n"
      "testmask.fsub.ge.dword r18, r8, r2 [skipinv nosched h12_15=8]\n"
      "or r2, r18, #0 [skipinv]\n"
      "testmask.fsub.ge.dword r18, r8, r4 [skipinv nosched h12_15=8]\n"
      "or r3, r18, #0 [skipinv]\n"
      "testmask.fsub.ge.dword r4, r8, r6 [skipinv nosched h12_15=8]\n"
      "limm r6, #1065353216 [skipinv]\n"
      "fsub r8, r6, r2 [h14=0]\n"
      "fsub r18, r6, r4 [h14=0]\n"
      "fmul r20, r8, r14\n"
      "fmul r8, r18, r16\n"
      "fma r14, r2, r10, r20\n"
      "fma r2.x, r4, r12, r8\n"
      "limm r4, #0 [skipinv]\n"
      "fmax r8, r14, r4.x\n"
      "fmax r10, r2, r4.x\n"
      "fmin r2, r8, r6.x\n"
      "fmin r4, r10, r6.x [h7_8=1]\n"
      "pck r6.x, r0.yyyy, r0 [h7_8=3 h9_11=5 h16=1]\n"
      "or r5, r6, #0 [skipinv]\n"
      "pck pa0, r2.zyxw, r4\n"
      "or o0, pa0, #0 [skipinv end_guess]\n"
   ));
}

/* only the units the key marks sRGB are decoded: unit 0 stays linear, unit 1
 * is decoded, and both texels are dependent reads that return F32 (two samples in arithmetic) */
TEST_F(sgx2_compile_test, texture_srgb_decode_unit_one_only)
{
   extra_opts.debug2 |= SGX_DBG2_NO_HELPERS; /* (the words below have skipinv throughout) */
   PIN_REGISTERS();
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *uw = varying("uw", 2, VARYING_SLOT_VAR1);
   nir_variable *s0 = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);
   nir_variable *s1 = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t2", -1);

   s1->data.binding = 1;
   s1->data.explicit_binding = true;
   nir_def *t0 = tex_of(b, s0, nir_load_var(&b, uv));
   nir_def *t1 = tex_of(b, s1, nir_load_var(&b, uw));
   color(nir_fadd(&b, t0, t1));
   nir_lower_tex_options to = {.lower_srgb = 1u << 1};
   ASSERT_TRUE(nir_lower_tex(b.shader, &to));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text(), program(
      "limm r2, #0 [skipinv]\n"
      "limm r3, #2147483648 [skipinv]\n"
      "or r4, pa0, #0 [skipinv]\n"
      "or r5, pa1, #0 [skipinv]\n"
      "limm r0, #0 [skipinv]\n"
      "limm r1, #0 [skipinv]\n"
      "smp.2d r4, r4, r0 [h12_15=12]\n"
      "wdf\n"
      "limm r2, #0 [skipinv]\n"
      "limm r3, #2147483648 [skipinv]\n"
      "or r8, pa2, #0 [skipinv]\n"
      "or r9, pa3, #0 [skipinv]\n"
      "limm r0, #0 [skipinv]\n"
      "limm r1, #0 [skipinv]\n"
      "smp.2d r8, r8, r0 [h12_15=12]\n"
      "wdf\n"
      "limm r0, #1029785518 [skipinv]\n"
      "fadd r2, r8, r0.x\n"
      "limm r12, #1064478575 [skipinv]\n"
      "fmul r14, r2, r12.x\n"
      "flog2 r2.x, r14.x\n"
      "flog2 r2.y, r14.y\n"
      "fadd r14, r10, r0.x\n"
      "fmul r0, r14, r12.x\n"
      "flog2 r12.x, r0.x\n"
      "limm r0, #1075419546 [skipinv]\n"
      "fmul r14, r2, r0.x\n"
      "fmul r2, r12, r0.x\n"
      "fexp2 r0.x, r2.x\n"
      "fexp2 r2.x, r14.x\n"
      "fexp2 r2.y, r14.y\n"
      "limm r12, #1025879782 [skipinv]\n"
      "testmask.fsub.ge.dword r14, r12, r8 [skipinv nosched h12_15=8]\n"
      "or r16, r14, #0 [skipinv]\n"
      "or r14, r9, #0 [skipinv]\n"
      "testmask.fsub.ge.dword r18, r12, r14 [skipinv nosched h12_15=8]\n"
      "or r17, r18, #0 [skipinv]\n"
      "limm r14, #1065353216 [skipinv]\n"
      "fsub r18, r14, r16 [h14=0]\n"
      "fmul r20, r18, r2\n"
      "limm r2, #1033798545 [skipinv]\n"
      "fmul r18, r8, r2.x\n"
      "fma r22, r16, r18, r20\n"
      "testmask.fsub.ge.dword r16, r12, r10 [skipinv nosched h12_15=8]\n"
      "fsub r12, r14, r16 [h14=0]\n"
      "fmul r18, r12, r0\n"
      "fmul r0, r10, r2.x\n"
      "fma r2.x, r16, r0, r18\n"
      "limm r0, #0 [skipinv]\n"
      "fmax r12, r22, r0.x\n"
      "fmax r16, r2, r0.x\n"
      "fmin r0, r16, r14.x [h7_8=1]\n"
      "or r1, r11, #0 [skipinv]\n"
      "fmin r2, r12, r14.x\n"
      "fadd r8, r4, r2\n"
      "fadd r2, r6, r0\n"
      /* (the color packed past pa1 in a program with dependent reads: s2_dep_color_pa) */
      "pck pa2, r8.zyxw, r2\n"
      "or o0, pa2, #0 [skipinv end_guess]\n"
   ));
}

/* a unit that returns blue first (tex_bgra): the shader's red is channel 2, so its first move
 * reads the texel's second register (copied first) and its blue the first */
TEST_F(sgx2_compile_test, texture_sample_blue_first_trades_red_and_blue)
{
   NO_SO(); /* the conversions' form before cvtsecond and cvtlane */
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);

   extra_opts.tex_bgra = 1;
   color(nir_fmul(&b, tex_of(b, smp, nir_load_var(&b, uv)),
                   nir_imm_vec4(&b, 0.5, 1.0, 0.25, 1.0)));
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();
   size_t copy = t.find("or r"), first_pck = t.find("pck r");

   ASSERT_NE(copy, std::string::npos) << t;
   EXPECT_LT(copy, first_pck) << t; /* the second register is copied before the first move */
   EXPECT_NE(t.find(".xxxx, r0 [h7_8=3"), std::string::npos) << t; /* red from the copy, low half */
   EXPECT_NE(t.find(".xxxx, pa0 [h7_8=3"), std::string::npos) << t; /* blue from pa0, low half */
}

/* two samples in arithmetic left to the PDS (nodeptwo; wrong on the hardware): both stay packed
 * U8, pa0 and pa1 (round 47), and each channel is unpacked from its byte with the U8 source format move */
TEST_F(sgx2_compile_test, texture_two_samples_in_arithmetic_unpack_u8)
{
   extra_opts.debug2 = SGX_DBG2_NO_DEP_TWO;
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *uw = varying("uw", 2, VARYING_SLOT_VAR1);
   nir_variable *s0 = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);
   nir_variable *s1 = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t2", -1);

   color(nir_fmul(&b, tex_of(b, s0, nir_load_var(&b, uv)), tex_of(b, s1, nir_load_var(&b, uw))));
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();

   ASSERT_EQ(out.n_iters, 2u);
   EXPECT_EQ(out.iters[0].regs, 1u); /* packed U8, one register each */
   EXPECT_EQ(out.iters[1].pa, 1u);
   EXPECT_EQ(out.n_pa, 2u);
   EXPECT_NE(t.find("pck r"), std::string::npos) << t;
   EXPECT_NE(t.find("[h7_8=3 h9_11=0 h16=1]"), std::string::npos) << t; /* the U8 source */
   EXPECT_EQ(t.find("h9_11=5"), std::string::npos) << t;                /* no F16 unpack */
   EXPECT_NE(t.find("or r"), std::string::npos) << t;                   /* pa1 copied to a pair */
}

/* the fbo mix shader as dEQP writes it (fbo.render.color.mix_*): both units read with the one
 * coordinate, and half of each texel summed. Both are dependent reads that return F32, and no byte
 * of a packed texel is unpacked */
TEST_F(sgx2_compile_test, texture_two_samples_of_one_coordinate_half_each)
{
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *s0 = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);
   nir_variable *s1 = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t2", -1);
   nir_def *c = nir_load_var(&b, uv);

   s1->data.binding = s1->data.driver_location = 1;
   color(nir_fadd(&b, nir_fmul_imm(&b, tex_of(b, s0, c), 0.5),
                   nir_fmul_imm(&b, tex_of(b, s1, c), 0.5)));
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();

   size_t first = t.find("smp.2d");

   ASSERT_NE(first, std::string::npos) << t;
   EXPECT_NE(t.find("smp.2d", first + 1), std::string::npos) << t;
   EXPECT_EQ(t.find("[h7_8=3 h9_11=0 h16=1]"), std::string::npos) << t; /* no U8 source */
   EXPECT_EQ(out.dep_tex_read, 3u);
   ASSERT_EQ(out.n_iters, 1u);
   EXPECT_FALSE(out.iters[0].sample);
   if (getenv("SGX2_TEST_VERBOSE"))
      printf("%s\n", t.c_str());
}

/* the doc's F16 to F32 move, assembled from the text our compiler prints for it:
 * usse2-isa.md "F16 to F32", a0040000 40810186 */
TEST(sgx2_texel_convert, doc_word)
{
   struct sgx2_isa_instr in = {};
   char err[ERR_SIZE] = "";

   ASSERT_TRUE(sgx2_isa_asm_line("pck pa0.x, pa0.xxxx, pa0 [h7_8=3 h9_11=0 h16=1]", &in, err,
                                 sizeof(err))) << err;
   EXPECT_EQ(sgx2_isa_encode(&in, SGX2_ISA_CORE_SGX544), (uint64_t)0x40810186a0040000ull);
}

/* the same move reading F16 (h9-11 = 5, hardware): the stock word's shape with the F16 code */
TEST(sgx2_texel_convert, f16_word)
{
   struct sgx2_isa_instr in = {};
   char err[ERR_SIZE] = "";

   ASSERT_TRUE(sgx2_isa_asm_line("pck pa0.x, pa0.yyyy, pa0 [h7_8=3 h9_11=5 h16=1]", &in, err,
                                 sizeof(err))) << err;
   uint64_t w = sgx2_isa_encode(&in, SGX2_ISA_CORE_SGX544);
   EXPECT_EQ((w >> 41) & 7u, 5u); /* h9-11 */
}

/* A vector comparison over a varying held to the end of a polynomial chain:
 * the scheduler moves its computation past the chain so the two do not
 * overlap, and the program stays within the window's temporaries for its
 * eight iterated registers (28 - 8 = 20). */
TEST_F(sgx2_compile_test, scheduler_moves_long_lived_comparison_past_a_chain)
{
   nir_variable *vx = varying("x", 4, VARYING_SLOT_VAR0);
   nir_variable *vy = varying("y", 4, VARYING_SLOT_VAR1);
   nir_def *x = nir_load_var(&b, vx);
   nir_def *y = nir_load_var(&b, vy);
   nir_def *cmp = nir_flt(&b, nir_fmin(&b, x, nir_frcp(&b, nir_fabs(&b, y))),
                          nir_imm_vec4(&b, 0.0f, 0.0f, 0.0f, 0.0f));
   nir_def *x2 = nir_fmul(&b, x, x);
   nir_def *h = nir_ffma(&b, nir_imm_vec4(&b, -0.012132f, -0.012132f, -0.012132f, -0.012132f),
                         x2, nir_imm_vec4(&b, 0.053681f, 0.053681f, 0.053681f, 0.053681f));
   h = nir_ffma(&b, h, x2, nir_imm_vec4(&b, -0.117350f, -0.117350f, -0.117350f, -0.117350f));
   h = nir_ffma(&b, h, x2, nir_imm_vec4(&b, 0.193892f, 0.193892f, 0.193892f, 0.193892f));
   h = nir_ffma(&b, h, x2, nir_imm_vec4(&b, -0.332676f, -0.332676f, -0.332676f, -0.332676f));
   h = nir_ffma(&b, h, x2, nir_imm_vec4(&b, 0.999979f, 0.999979f, 0.999979f, 0.999979f));
   color(nir_fadd(&b, h, nir_b2f32(&b, cmp)));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(out.n_pa, 8u);
   EXPECT_LE(out.n_temps, 20u) << text();
   std::string t = text();
   size_t last_fma = t.rfind("fma ");
   size_t first_test = t.find("testmask");
   ASSERT_NE(last_fma, std::string::npos) << t;
   ASSERT_NE(first_test, std::string::npos) << t;
   /* With the NIR schedule_blocks pass removed, the original NIR order
    * already keeps the comparison before the chain and fits the window
    * (14 temporaries), so the backend scheduler keeps that order on the tie. */
   EXPECT_LT(first_test, last_fma) << t;
}

/* the program's text, one instruction a line */
static std::vector<std::string>
text_lines(const std::string &t)
{
   std::vector<std::string> lines;
   size_t start = 0;
   while (start < t.size()) {
      size_t end = t.find('\n', start);
      if (end == std::string::npos)
         break;
      lines.push_back(t.substr(start, end - start));
      start = end + 1;
   }
   return lines;
}

/* dEQP refract: the guarded sqrt of k is in the select's else arm, which the
 * arithmetic select computes for every pixel. With k < 0 the sqrt input must
 * be clamped to 0 so the untaken arm is not NaN (0 * NaN leaks through the
 * select's multiply). */
TEST_F(sgx2_compile_test, refract_negative_k_sqrt_is_clamped)
{
   NO_PA_REUSE();
   nir_variable *vx = varying("v_in0", 4, VARYING_SLOT_VAR0);
   nir_variable *vy = varying("v_in1", 4, VARYING_SLOT_VAR1);
   nir_variable *vz = varying("v_in2", 4, VARYING_SLOT_VAR2);
   nir_variable *res = nir_local_variable_create(b.impl, glsl_vec4_type(), "res");
   nir_def *in0 = nir_load_var(&b, vx);
   nir_def *in1 = nir_load_var(&b, vy);
   nir_def *in2 = nir_load_var(&b, vz);
   nir_def *eta = nir_channel(&b, in2, 1);
   nir_def *ndi = nir_fdot4(&b, in1, in0);
   nir_def *k = nir_fsub(&b, nir_imm_float(&b, 1.0f),
                         nir_fmul(&b, eta,
                                  nir_fmul(&b, eta,
                                           nir_fsub(&b, nir_imm_float(&b, 1.0f),
                                                    nir_fmul(&b, ndi, ndi)))));
   nir_push_if(&b, nir_flt(&b, k, nir_imm_float(&b, 0.0f)));
   nir_store_var(&b, res, nir_imm_vec4(&b, 0.0f, 0.0f, 0.0f, 0.0f), 0xf);
   nir_push_else(&b, NULL);
   nir_def *term = nir_fmul(&b, nir_fadd(&b, nir_fmul(&b, eta, ndi), nir_fsqrt(&b, k)), in1);
   nir_store_var(&b, res, nir_fsub(&b, nir_fmul(&b, eta, in0), term), 0xf);
   nir_pop_if(&b, NULL);
   color(nir_load_var(&b, res));
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();
   bool zero_reg[REGISTER_COUNT] = {0};
   bool have_fmax = false, zero_clamp = false, frsq_clamped = false;
   unsigned fmax_dst = 0;
   for (const std::string &line : text_lines(t)) {
      unsigned r, a, b, bits;
      if (sscanf(line.c_str(), "limm r%u, #%u", &r, &bits) == 2 && bits == 0 &&
          r < REGISTER_COUNT)
         zero_reg[r] = true;
      if (sscanf(line.c_str(), "fmax r%u, r%u, r%u", &r, &a, &b) == 3) {
         have_fmax = true;
         fmax_dst = r;
         zero_clamp = (a < REGISTER_COUNT && zero_reg[a]) ||
                      (b < REGISTER_COUNT && zero_reg[b]);
      }
      if (sscanf(line.c_str(), "frsq r%u.%*c, r%u", &r, &a) == 2)
         frsq_clamped = have_fmax && a == fmax_dst && zero_clamp;
   }
   EXPECT_TRUE(have_fmax) << t;
   EXPECT_TRUE(zero_clamp) << t;
   EXPECT_TRUE(frsq_clamped) << t;
}

/* refract with an infinite eta: k is -inf, the select picks the constant 0, and the arm not
 * picked is inf - inf, NaN. The arithmetic select's (1 - c) * arm keeps the NaN (S4 and
 * emulator, dEQP-GLES3 precision.refract); with native integers the select on a guarded square
 * root stays the integer mask select (asr of the test's sign, and.inv), exact for any arm */
TEST_F(sgx2_compile_test, refract_guarded_select_is_integer)
{
   extra_opts.native_integers = true;
   NO_PA_REUSE();
   nir_variable *vx = varying("v_in0", 4, VARYING_SLOT_VAR0);
   nir_variable *vz = varying("v_in2", 4, VARYING_SLOT_VAR2);
   nir_def *in0 = nir_channel(&b, nir_load_var(&b, vx), 0);
   nir_def *eta = nir_channel(&b, nir_load_var(&b, vz), 1);
   nir_def *k = nir_fsub(&b, nir_imm_float(&b, 1.0f),
                         nir_fmul(&b, eta, nir_fmul(&b, eta, nir_fsub(&b, nir_imm_float(&b, 1.0f),
                                                                     nir_fmul(&b, in0, in0)))));
   nir_def *arm = nir_fsub(&b, nir_fmul(&b, eta, in0),
                           nir_fmul(&b, nir_fadd(&b, nir_fmul(&b, eta, in0), nir_fsqrt(&b, k)), in0));
   nir_def *r = nir_bcsel(&b, nir_flt(&b, k, nir_imm_float(&b, 0.0f)), nir_imm_float(&b, 0.0f), arm);
   color(nir_vec4(&b, r, r, r, r));
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();
   EXPECT_NE(t.find("asr "), std::string::npos) << t;
   EXPECT_NE(t.find("and.inv "), std::string::npos) << t;
}

} /* namespace */

/*
 * A dependent read's wrap is the texture unit's: clamp to edge, repeat and mirror alike (see
 * clamp_is_the_units, repeat_is_the_units and mirror_is_the_units). With
 * SGX_COMPILER_DEBUG2=nodephwwrap repeat and mirror are done in the shader as before: the texture
 * words' modes (T0 b6-8 s, b3-5 t: 0 repeat, 1 mirror, 2 clamp) pick the arithmetic put on the
 * coordinate before the read.
 */
#define DEP_WRAP_T0_REPEAT 0x000e0e00u
#define DEP_WRAP_T0_CLAMP  0x000e0e90u /* both axes clamp to edge */
#define DEP_WRAP_T0_MIRROR 0x000e0e48u /* both axes mirror */

class sgx2_dep_wrap_test : public sgx2_compile_test {
 protected:
   uint32_t words[SGX_DEP_TEX_UNITS][SGX_DEP_TEX_WORDS] = {
      {0, 0xcc03f03f, 0x3e007000, 0x3e000000}, /* 64 x 64 */
   };

   bool compile_wrap(uint32_t t0)
   {
      nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
      nir_variable *smp = var(nir_var_uniform,
         glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);

      words[0][0] = t0;
      extra_opts.tex_bgra = 1;
      extra_opts.dep_tex_mask = 1;
      extra_opts.dep_tex_words = words;
      color(tex_of(b, smp, nir_fadd_imm(&b, nir_load_var(&b, uv), 0.25)));
      return compile();
   }
};

/* repeat is the texture unit's: no fraction before the read (usse2-isa.md "0x1c on hardware: the
 * texture's wrap", c5; glmark2 jellyfish's caustics, 2026-12-18) */
TEST_F(sgx2_dep_wrap_test, repeat_is_the_units)
{
   ASSERT_TRUE(compile_wrap(DEP_WRAP_T0_REPEAT)) << out.log;
   std::string t = text();

   EXPECT_EQ(t.find("ffrc"), std::string::npos) << t;
   EXPECT_EQ(t.find("fmin"), std::string::npos) << t;
   EXPECT_NE(t.find("smp.2d"), std::string::npos) << t;
   EXPECT_EQ(out.dep_hw_clamp, 1u);
}

/* mirror is the texture unit's too (the same runs, c6) */
TEST_F(sgx2_dep_wrap_test, mirror_is_the_units)
{
   ASSERT_TRUE(compile_wrap(DEP_WRAP_T0_MIRROR)) << out.log;
   std::string t = text();

   EXPECT_EQ(t.find("ffrc"), std::string::npos) << t;
   EXPECT_EQ(t.find("fmin"), std::string::npos) << t;
   EXPECT_EQ(out.dep_hw_clamp, 1u);
}

/* with SGX_COMPILER_DEBUG2=nodephwwrap the program takes the fraction, as before */
TEST_F(sgx2_dep_wrap_test, repeat_takes_the_fraction)
{
   extra_opts.debug2 = SGX_DBG2_NO_DEP_HW_WRAP;
   ASSERT_TRUE(compile_wrap(DEP_WRAP_T0_REPEAT)) << out.log;
   std::string t = text();

   EXPECT_NE(t.find("ffrc"), std::string::npos) << t;
   EXPECT_EQ(t.find("fmin"), std::string::npos) << t;
}

/* clamp to edge is the texture unit's on a dependent read too (usse2-isa.md "0x1c on hardware:
 * the texture's wrap"): the coordinate goes to the read as it is */
TEST_F(sgx2_dep_wrap_test, clamp_is_the_units)
{
   ASSERT_TRUE(compile_wrap(DEP_WRAP_T0_CLAMP)) << out.log;
   std::string t = text();

   EXPECT_EQ(t.find("ffrc"), std::string::npos) << t;
   EXPECT_EQ(t.find("fmin"), std::string::npos) << t;
   EXPECT_EQ(t.find("fmax"), std::string::npos) << t;
   EXPECT_EQ(out.dep_hw_clamp, 1u);
}

/* with SGX_COMPILER_DEBUG=nodephwclamp the program clamps, as before */
TEST_F(sgx2_dep_wrap_test, clamp_holds_the_coordinate_between_the_edge_texel_centers)
{
   extra_opts.debug = SGX_DBG_NO_DEP_HW_CLAMP;
   ASSERT_TRUE(compile_wrap(DEP_WRAP_T0_CLAMP)) << out.log;
   std::string t = text();

   EXPECT_EQ(t.find("ffrc"), std::string::npos) << t;
   /* 0.5 / 64 = 0x3c000000 and 1 - 0.5 / 64 = 0x3f7e0000 (0.9921875) */
   EXPECT_NE(t.find("#1006632960"), std::string::npos) << t;
   EXPECT_NE(t.find("#1065222144"), std::string::npos) << t;
}

/* with SGX_COMPILER_DEBUG2=nodephwwrap the program folds the coordinate, as before */
TEST_F(sgx2_dep_wrap_test, mirror_folds_the_coordinate)
{
   extra_opts.debug2 = SGX_DBG2_NO_DEP_HW_WRAP;
   ASSERT_TRUE(compile_wrap(DEP_WRAP_T0_MIRROR)) << out.log;
   std::string t = text();

   /* the half-period fraction, the fold about 1, and the top held under 1 */
   EXPECT_NE(t.find("ffrc"), std::string::npos) << t;
   EXPECT_NE(t.find("smp.2d"), std::string::npos) << t;
}

/* a partial varying (the .zw of a vec4) is a dependent read too, wrapped the same way */
TEST_F(sgx2_dep_wrap_test, partial_varying_is_a_dependent_read)
{
   nir_variable *uv = varying("uv", 4, VARYING_SLOT_VAR0);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);

   words[0][0] = DEP_WRAP_T0_REPEAT;
   extra_opts.debug2 = SGX_DBG2_NO_DEP_HW_WRAP; /* (the fraction shows the read is dependent) */
   extra_opts.tex_bgra = 1;
   extra_opts.dep_tex_mask = 1;
   extra_opts.dep_tex_words = words;
   nir_def *v = nir_load_var(&b, uv);
   color(tex_of(b, smp, nir_vec2(&b, nir_channel(&b, v, 2), nir_channel(&b, v, 3))));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(out.dep_tex_read, 1u);
   EXPECT_NE(text().find("ffrc"), std::string::npos) << text();
}

/* two units read dependently: each takes its own quad in sa */
TEST_F(sgx2_dep_wrap_test, two_units_take_two_sa_quads)
{
   static uint32_t two[SGX_DEP_TEX_UNITS][SGX_DEP_TEX_WORDS] = {
      {DEP_WRAP_T0_REPEAT, 0xcc03f03f, 0x3e007000, 0x3e000000},
      {DEP_WRAP_T0_REPEAT, 0xcc03f03f, 0x3e007000, 0x3e000000},
   };
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *s0 = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t0", -1);
   nir_variable *s1 = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t1", -1);

   extra_opts.tex_bgra = 3;
   extra_opts.dep_state_sa = true;
   extra_opts.uniform_immediates = true;
   s1->data.binding = 1;
   extra_opts.dep_tex_mask = 3;
   extra_opts.dep_tex_words = two;
   nir_def *c = nir_fadd_imm(&b, nir_load_var(&b, uv), 0.25);
   nir_def *a = tex_of(b, s0, c), *d = tex_of(b, s1, c);
   color(nir_fadd(&b, a, d));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(out.n_dep_sa, 8u) << text();
}

/* a plain sample and a computed one in a program: both are dependent reads (the PDS's samples and
 * smp do not mix), each with its own quad in sa */
TEST_F(sgx2_dep_wrap_test, plain_sample_beside_a_computed_one_is_dependent_too)
{
   static uint32_t two[SGX_DEP_TEX_UNITS][SGX_DEP_TEX_WORDS] = {
      {DEP_WRAP_T0_REPEAT, 0xcc03f03f, 0x3e007000, 0x3e000000},
      {DEP_WRAP_T0_REPEAT, 0xcc03f03f, 0x3e007000, 0x3e000000},
   };
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *s0 = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t0", -1);
   nir_variable *s1 = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t1", -1);

   extra_opts.tex_bgra = 3;
   extra_opts.dep_state_sa = true;
   extra_opts.uniform_immediates = true;
   s1->data.binding = 1;
   extra_opts.debug2 = SGX_DBG2_NO_DEP_HW_WRAP; /* (the fraction counts the wrapped reads) */
   extra_opts.dep_tex_mask = 3;
   extra_opts.dep_tex_words = two;
   nir_def *c = nir_load_var(&b, uv);
   nir_def *a = tex_of(b, s0, c), *d = tex_of(b, s1, nir_fadd_imm(&b, c, 0.25));
   color(nir_fadd(&b, a, d));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(out.n_dep_sa, 8u) << text();
   /* both reads are wrapped, the plain one too: two axes of repeat each */
   size_t frc = 0;
   for (size_t at = text().find("ffrc"); at != std::string::npos; at = text().find("ffrc", at + 1))
      frc++;
   EXPECT_EQ(frc, 4u) << text();
}

static unsigned
count_of(const std::string &t, const char *what)
{
   unsigned n = 0;

   for (size_t at = t.find(what); at != std::string::npos; at = t.find(what, at + 1))
      n++;
   return n;
}

/* A uniform array in the driver's copy (sgx_umem.h; opts.ubo_base_k): its address is a constant, an index
 * is bounded and added to it, and the elements are loaded. Two rows of one element share the address, a
 * component nothing reads is not loaded (its register could be another load's before the wait), and
 * a read at a constant index needs no arithmetic */
constexpr unsigned UMEM_K = 4, UMEM_SLOTS = 65, UMEM_SLOT_BYTES = 16;
constexpr uint32_t UMEM_VALUES[] = {0, 0, 0, 0, 0x40100000u};

static nir_def *
umem_read(nir_builder *b, nir_def *at)
{
   return nir_load_ubo(b, 4, 32, nir_imm_int(b, 0), at, .align_mul = UMEM_SLOT_BYTES, .range_base = 0,
                       .range = UMEM_SLOTS * UMEM_SLOT_BYTES);
}

TEST_F(sgx2_compile_test, uniform_array_in_memory)
{
   nir_def *x = nir_load_var(&b, varying("x", 1, VARYING_SLOT_VAR0));
   nir_def *at = nir_imul_imm(&b, nir_imul_imm(&b, nir_f2i32(&b, x), 3), UMEM_SLOT_BYTES);
   nir_def *row0 = umem_read(&b, at), *row1 = umem_read(&b, nir_iadd_imm(&b, at, UMEM_SLOT_BYTES));
   nir_def *last = umem_read(&b, nir_imm_int(&b, 5 * UMEM_SLOT_BYTES));

   color(nir_vec4(&b, nir_channel(&b, row0, 0), nir_channel(&b, row0, 2), nir_channel(&b, row1, 3),
                   nir_channel(&b, last, 1)));
   extra_opts.ubo_base_k = UMEM_K;
   extra_opts.uniform_immediates = true;
   extra_opts.uniform_values = UMEM_VALUES;
   extra_opts.uniform_dwords = ARRAY_SIZE(UMEM_VALUES);
   ASSERT_TRUE(compile()) << out.log;
   const std::string t = text();

   EXPECT_EQ(count_of(t, "ld.a.d"), 4u) << t;
   EXPECT_EQ(count_of(t, "ima32"), 1u) << t; /* one address for both rows */
   EXPECT_NE(t.find(", #0 "), std::string::npos) << t;
   EXPECT_NE(t.find(", #2 "), std::string::npos) << t;
   EXPECT_NE(t.find(", #7 "), std::string::npos) << t;
   EXPECT_NE(t.find(", #21 "), std::string::npos) << t;
}

/* a whole element is two loads of two dwords, their offsets in bytes; a pair with one component read
 * is a load of one */
TEST_F(sgx2_compile_test, uniform_array_in_memory_by_pairs)
{
   nir_def *x = nir_load_var(&b, varying("x", 1, VARYING_SLOT_VAR0));
   nir_def *at = nir_imul_imm(&b, nir_f2i32(&b, x), UMEM_SLOT_BYTES);
   nir_def *row0 = umem_read(&b, at), *row1 = umem_read(&b, nir_iadd_imm(&b, at, UMEM_SLOT_BYTES));

   color(nir_fadd(&b, row0, nir_vec4(&b, nir_channel(&b, row1, 1), nir_channel(&b, row1, 2),
                                      nir_channel(&b, row1, 3), nir_channel(&b, row1, 2))));
   extra_opts.ubo_base_k = UMEM_K;
   extra_opts.uniform_immediates = true;
   extra_opts.uniform_values = UMEM_VALUES;
   extra_opts.uniform_dwords = ARRAY_SIZE(UMEM_VALUES);
   ASSERT_TRUE(compile()) << out.log;
   const std::string t = text();

   EXPECT_EQ(count_of(t, "ld.a.q"), 3u) << t;
   EXPECT_EQ(count_of(t, "ld.a.d"), 1u) << t;
   EXPECT_EQ(count_of(t, ", #8 "), 2u) << t; /* each row's z and w, in bytes */
   EXPECT_EQ(count_of(t, ", #1 [skipinv moe]"), 1u) << t; /* the second row's y alone, in dwords */
}

/* without a copy of the driver's the ladder is what there is, and it stops at 64 vec4s */
TEST_F(sgx2_compile_test, uniform_array_past_the_ladder_refused)
{
   nir_def *x = nir_load_var(&b, varying("x", 1, VARYING_SLOT_VAR0));

   color(nir_load_uniform(&b, 4, 32, nir_imul_imm(&b, nir_f2i32(&b, x), LADDER_COMPS), .base = 0,
                           .range = UMEM_SLOTS * LADDER_COMPS, .dest_type = nir_type_float32));
   EXPECT_FALSE(compile());
   EXPECT_NE(strstr(out.log, "indexed uniform array"), nullptr) << out.log;
}

/* a blur's taps: more reads than the pa window. Every read of the unit names the one state quad,
 * each texel is unpacked after its wait, and the reads take the window's pairs again in turn */
TEST_F(sgx2_dep_wrap_test, many_reads_of_one_unit_share_a_quad_and_take_pairs_again)
{
   static const unsigned taps = 9;
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);

   words[0][0] = DEP_WRAP_T0_REPEAT;
   extra_opts.tex_bgra = 1;
   extra_opts.dep_tex_mask = 1;
   extra_opts.dep_tex_words = words;
   extra_opts.dep_state_sa = true;
   extra_opts.uniform_immediates = true;
   /* (the pa window's pairs taken again, the form before coordprop and eagertemps) */
   extra_opts.so_off |= SGX_SO_COORD_PROP_FLAG | SGX_SO_EAGER_TEMPS_FLAG;
   nir_def *sum = NULL;
   for (unsigned k = 0; k < taps; k++) {
      nir_def *c = nir_fadd(&b, nir_load_var(&b, uv),
                            nir_imm_vec2(&b, 0.01f * ((float)k - taps / 2), 0.0f));
      nir_def *t = nir_fmul_imm(&b, tex_of(b, smp, c), 1.0f / taps);

      sum = sum ? nir_fadd(&b, sum, t) : t;
   }
   color(sum);
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();

   EXPECT_EQ(count_of(t, "smp.2d"), taps) << t;
   EXPECT_EQ(count_of(t, ", sa0 [h12_15=12]\n"), taps) << t; /* the one quad, each read F32 */
   EXPECT_EQ(out.n_dep_sa, 4u);
   EXPECT_EQ(out.dep_read_unit[0], 0u);
   /* the varying's pair and the window's eight registers: two F32 texels of four */
   EXPECT_EQ(out.n_pa, 10u) << t;
   EXPECT_EQ(t.find("pa10"), std::string::npos) << t;
   EXPECT_EQ(count_of(t, "smp.2d pa2, pa2"), 5u) << t;
   /* each texel's bytes come out before the next read writes a coordinate */
   EXPECT_EQ(t.find("smp.2d pa2, pa2, sa0 [h12_15=12]\nwdf\nor pa"), std::string::npos) << t;
}

/* one unit more than the state quads the secondary writes */
#define DEP_TEST_UNITS_PAST_QUADS (SGX_DEP_SA_NARROW / SGX_DEP_TEX_WORDS + 1) /* (depquad5 off) */
#define DEP_TEST_LAST_BASE        0x3e123000u

/* reads of more units than the secondary has state quads for: the last one's words are written
 * to temporaries by the program */
TEST_F(sgx2_dep_wrap_test, reads_of_five_units_last_state_in_temporaries)
{
   static const unsigned units = DEP_TEST_UNITS_PAST_QUADS;
   uint32_t five[SGX_DEP_TEX_UNITS][SGX_DEP_TEX_WORDS] = {};
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_def *sum = NULL;

   for (unsigned k = 0; k < units; k++) {
      nir_variable *s = var(nir_var_uniform,
         glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);
      nir_def *t;

      s->data.binding = k;
      five[k][1] = words[0][1];
      t = tex_of(b, s, nir_fadd_imm(&b, nir_load_var(&b, uv), 0.25f));
      sum = sum ? nir_fadd(&b, sum, t) : t;
   }
   extra_opts.tex_bgra = BITFIELD_MASK(units);
   extra_opts.dep_tex_mask = BITFIELD_MASK(units);
   extra_opts.dep_tex_words = five;
   extra_opts.dep_state_sa = true;
   extra_opts.uniform_immediates = true;
   /* a T2 (the base) of its own tells the last unit's words from the others' */
   five[units - 1][2] = DEP_TEST_LAST_BASE;
   color(sum);
   ASSERT_TRUE(compile()) << out.log;
   std::string s = text();
   unsigned smp = 0, smp_sa = 0;

   for (size_t at = s.find("smp.2d"); at != std::string::npos; at = s.find("smp.2d", at + 1)) {
      smp++;
      smp_sa += s.substr(at, s.find('\n', at) - at).find(", sa") != std::string::npos;
   }
   EXPECT_EQ(smp, units) << s;
   EXPECT_EQ(smp_sa, units - 1) << s;
   EXPECT_EQ(out.n_dep_sa, (units - 1) * SGX_DEP_TEX_WORDS);
   EXPECT_NE(s.find("#" + std::to_string(DEP_TEST_LAST_BASE) + "\n"), std::string::npos) << s;
}

/* a dependent read writes its texel over its coordinate's first register: it does not take pa0
 * when the varying there is read after it: its F32 texel goes to four temporaries
 * (s2_dep_temps_ok), or with SGX_COMPILER_DEBUG=nodeptemps to the pair past the iterations */
TEST_F(sgx2_dep_wrap_test, pa0_kept_for_a_varying_read_after_the_read)
{
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);

   extra_opts.tex_bgra = 1;
   extra_opts.dep_tex_mask = 1;
   extra_opts.dep_tex_words = words;
   extra_opts.dep_pa0 = true;
   nir_def *tx = tex_of(b, smp, nir_fmul_imm(&b, nir_load_var(&b, uv), 2.0));
   color(nir_fmul(&b, tx, nir_channel(&b, nir_load_var(&b, uv), 0)));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_NE(text().find("smp.2d r"), std::string::npos) << text();
   EXPECT_EQ(text().find("smp.2d pa"), std::string::npos) << text();
   const unsigned pa_temps = out.n_pa;

   sgx_shader_free(&out);
   compiled = false;
   ralloc_free(b.shader);
   b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, sgx_nir_options(), "test");
   extra_opts.debug = SGX_DBG_NO_DEP_TEMPS;
   uv = varying("uv", 2, VARYING_SLOT_VAR0);
   smp = var(nir_var_uniform,
             glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);
   tx = tex_of(b, smp, nir_fmul_imm(&b, nir_load_var(&b, uv), 2.0));
   color(nir_fmul(&b, tx, nir_channel(&b, nir_load_var(&b, uv), 0)));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_NE(text().find("smp.2d pa2, pa2"), std::string::npos) << text();
   EXPECT_EQ(text().find("smp.2d pa0"), std::string::npos) << text();
   EXPECT_GT(out.n_pa, pa_temps) << text();
}

/*
 * A cube read at a computed coordinate, and a bias or an lod: smp.3d for a cube, with the lod mode
 * and a second source for the value (usse2-isa.md "The mode field"; probable, no run yet). The
 * cube's coordinate is three registers with the texel over the first; the value goes in the pair
 * after them.
 */
class sgx2_dep_lod_test : public sgx2_dep_wrap_test {
 protected:
   nir_def *tex_with(nir_variable *smp, nir_def *coord, nir_texop op, nir_def *value, bool cube)
   {
      nir_deref_instr *sd = nir_build_deref_var(&b, smp);
      struct nir_tex_builder tb = {};

      tb.coord = coord;
      tb.texture_deref = sd;
      tb.sampler_deref = sd;
      tb.dim = cube ? GLSL_SAMPLER_DIM_CUBE : GLSL_SAMPLER_DIM_2D;
      tb.dest_type = nir_type_float32;
      if (op != nir_texop_tex)
         tb.lod = value; /* (the builder has no bias: made as an lod, then turned into one) */
      nir_def *d = nir_build_tex_struct(&b, op == nir_texop_tex ? op : nir_texop_txl, tb);

      if (op == nir_texop_txb) {
         nir_tex_instr *t = nir_instr_as_tex(nir_def_instr(d));

         t->op = nir_texop_txb;
         for (unsigned k = 0; k < t->num_srcs; k++)
            if (t->src[k].src_type == nir_tex_src_lod)
               t->src[k].src_type = nir_tex_src_bias;
      }
      return d;
   }

   std::string compile_read(bool cube, nir_texop op)
   {
      unsigned comps = cube ? 3 : 2;
      nir_variable *uv = varying("uv", 4, VARYING_SLOT_VAR0);
      nir_variable *smp = var(nir_var_uniform,
         glsl_sampler_type(cube ? GLSL_SAMPLER_DIM_CUBE : GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT),
         "t", -1);

      words[0][0] = DEP_WRAP_T0_REPEAT;
      extra_opts.tex_bgra = 1;
      extra_opts.dep_tex_mask = 1;
      extra_opts.dep_tex_words = words;
      extra_opts.dep_state_sa = true;
      extra_opts.uniform_immediates = true;
      nir_def *v = nir_load_var(&b, uv);
      nir_def *coord = nir_fadd_imm(&b, nir_trim_vector(&b, v, comps), 0.25);
      nir_def *value = op == nir_texop_tex ? NULL : nir_channel(&b, v, 3);

      color(tex_with(smp, coord, op, value, cube));
      return compile() ? text() : std::string("FAILED: ") + out.log;
   }
};

TEST_F(sgx2_dep_lod_test, cube_read_at_a_computed_coordinate_is_smp_3d)
{
   std::string t = compile_read(true, nir_texop_tex);

   EXPECT_NE(t.find("smp.3d pa"), std::string::npos) << t;
   EXPECT_EQ(t.find("FAILED"), std::string::npos) << t;
   EXPECT_EQ(out.dep_tex_read, 1u);
   EXPECT_EQ(out.n_dep_sa, 4u);
}

TEST_F(sgx2_dep_lod_test, bias_is_smp_2d_bias_with_its_value_in_the_pair_after_the_coordinate)
{
   std::string t = compile_read(false, nir_texop_txb);

   EXPECT_EQ(t.find("FAILED"), std::string::npos) << t;
   EXPECT_NE(t.find("smp.2d.bias pa"), std::string::npos) << t;
   EXPECT_EQ(t.find("skipinv]\nwdf"), std::string::npos) << t;
}

TEST_F(sgx2_dep_lod_test, explicit_lod_is_smp_2d_lod)
{
   std::string t = compile_read(false, nir_texop_txl);

   EXPECT_EQ(t.find("FAILED"), std::string::npos) << t;
   EXPECT_NE(t.find("smp.2d.lod pa"), std::string::npos) << t;
}

TEST_F(sgx2_dep_lod_test, cube_bias_is_smp_3d_bias)
{
   std::string t = compile_read(true, nir_texop_txb);

   EXPECT_EQ(t.find("FAILED"), std::string::npos) << t;
   EXPECT_NE(t.find("smp.3d.bias pa"), std::string::npos) << t;
}

/* the texture as the color and a discard by a varying of fewer than four components (a clip
 * distance): neither of the PDS's sample forms, so the read is dependent */
TEST_F(sgx2_dep_lod_test, a_sample_as_the_color_beside_a_clip_distance_is_dependent)
{
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *clip = varying("clip", 2, VARYING_SLOT_VAR1);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);

   extra_opts.tex_bgra = 1;
   extra_opts.dep_tex_mask = 1;
   extra_opts.dep_tex_words = words;
   extra_opts.dep_state_sa = true;
   extra_opts.uniform_immediates = true;
   nir_discard_if(&b, nir_flt_imm(&b, nir_channel(&b, nir_load_var(&b, clip), 0), 0.0f));
   color(tex_with(smp, nir_load_var(&b, uv), nir_texop_tex, NULL, false));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_TRUE(out.discards);
   EXPECT_EQ(out.dep_tex_read, 1u);
   EXPECT_NE(text().find("smp.2d"), std::string::npos) << text();
}

/* state quads in temporaries at the program's start, one a read, and more reads than the window
 * has room for: made again with each quad beside its smp (s2_compile_tries) */
TEST_F(sgx2_dep_lod_test, many_reads_with_their_state_in_temporaries_fit)
{
   static const unsigned units = SGX_DEP_TEX_UNITS, reads = 2 * units;
   static uint32_t many[SGX_DEP_TEX_UNITS][SGX_DEP_TEX_WORDS];
   nir_variable *smp[units];
   nir_variable *uv = varying("uv", 4, VARYING_SLOT_VAR0);
   nir_def *v = nir_load_var(&b, uv), *sum = NULL;

   extra_opts.dep_tex_mask = BITFIELD_MASK(units);
   extra_opts.dep_tex_words = many;
   extra_opts.dep_variant = SGX_DEP_VARIANT_STATE_FIRST;
   extra_opts.uniform_immediates = true;
   for (unsigned k = 0; k < units; k++) {
      char name[8];

      snprintf(name, sizeof(name), "t%u", k);
      smp[k] = var(nir_var_uniform,
         glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), name, -1);
      smp[k]->data.binding = k;
      for (unsigned w = 0; w < SGX_DEP_TEX_WORDS; w++)
         many[k][w] = 0x1000u * (k + 1) + w;
   }
   for (unsigned k = 0; k < reads; k++) {
      nir_def *d = nir_fmul_imm(&b, tex_with(smp[k % units], nir_fmul_imm(&b, nir_trim_vector(&b, v, 2), k + 2.0),
                                             nir_texop_tex, NULL, false), 0.0625);

      sum = sum ? nir_fadd(&b, sum, d) : d;
   }
   color(sum);
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_LT(out.n_temps_used, reads * SGX_DEP_TEX_WORDS) << text();
}

/* SGX_DEP_RAW: the register k past the read's base goes to o0 as it is, with no unpack or pack (and
 * SGX_DEP_RAW_WDF is ORed into the wait's word: not in a golden, the disassembler cannot read it back) */
TEST_F(sgx2_dep_lod_test, raw_probe_moves_the_result_register_to_o0)
{
   extra_opts.dep_raw_on = true;
   extra_opts.dep_raw_k = 1;
   std::string t = compile_read(false, nir_texop_tex);

   EXPECT_EQ(t.find("FAILED"), std::string::npos) << t;
   EXPECT_NE(t.find("wdf\nor pa0, pa5, #0 [skipinv]\nor o0, pa0, #0 [skipinv end_guess]"), std::string::npos) << t;
   EXPECT_EQ(t.find("pck"), std::string::npos) << t;
}



/* ---- native integers (native_integers): one golden per op ---- */
TEST_F(sgx2_compile_test, int_iadd)
{
   int_begin();
   nir_def *x = int_x(), *y = int_y();
   int_store(nir_iadd(&b, x, y));
   expect_text(
      "limm r0, #1 [skipinv]\n"
      "ima32 r2, pa0, r0, pa4 [skipinv]\n"
      "or o0, r2, #0 [skipinv]\n"
   );
}
TEST_F(sgx2_compile_test, int_isub)
{
   int_begin();
   nir_def *x = int_x(), *y = int_y();
   int_store(nir_isub(&b, x, y));
   expect_text(
      "limm r0, #0 [skipinv]\n"
      "limm r2, #1 [skipinv]\n"
      "ima32 r4, r0, r2, -pa4 [skipinv]\n"
      "limm r0, #1 [skipinv]\n"
      "ima32 r2, pa0, r0, r4 [skipinv]\n"
      "or o0, r2, #0 [skipinv]\n"
   );
}
TEST_F(sgx2_compile_test, int_imul)
{
   int_begin();
   nir_def *x = int_x(), *y = int_y();
   int_store(nir_imul(&b, x, y));
   expect_text(
      "limm r0, #0 [skipinv]\n"
      "limm r2, #65535 [skipinv]\n"
      "and r4, pa4, r2 [skipinv]\n"
      "limm r2, #16 [skipinv]\n"
      "shr r6, pa4, r2 [skipinv]\n"
      "ima32 r2, pa0, r6, r0 [skipinv]\n"
      "limm r0, #16 [skipinv]\n"
      "shl r2, r2, r0 [skipinv]\n"
      "ima32 r0, pa0, r4, r2 [skipinv]\n"
      "or o0, r0, #0 [skipinv]\n"
   );
}
/* a constant multiplier below 2^16 is ima32's own src1: one word, and with an addend (imad) that is its
 * src2; a larger one's halves are constants */
TEST_F(sgx2_compile_test, int_imul_by_constant)
{
   int_begin();
   nir_def *x = int_x();
   int_store(nir_imul_imm(&b, x, 255));
   expect_text(
      "limm r0, #255 [skipinv]\n"
      "limm r2, #0 [skipinv]\n"
      "ima32 r4, pa0, r0, r2 [skipinv]\n"
      "or o0, r4, #0 [skipinv]\n"
   );
}
TEST_F(sgx2_compile_test, int_imad)
{
   for (const uint32_t k : {0x100u, 0x12345u}) {
      int_begin();
      nir_def *x = int_x(), *y = int_y();
      int_store(nir_imad(&b, x, nir_imm_int(&b, k), y));
      ASSERT_TRUE(compile()) << out.log;
      const std::string t = text();

      EXPECT_EQ(count_of(t, "ima32"), k > UINT16_MAX ? 3u : 1u) << t;
      EXPECT_EQ(count_of(t, "shr "), 0u) << t;
   }
}
TEST_F(sgx2_compile_test, int_imin)
{
   int_begin();
   nir_def *x = int_x(), *y = int_y();
   int_store(nir_imin(&b, x, y));
   expect_text(
      "limm r0, #1 [skipinv]\n"
      "xor r2, pa0, pa4 [skipinv]\n"
      "ima32 r4, pa0, r0, -pa4 [skipinv]\n"
      "and.inv r0, r4, r2 [skipinv]\n"
      "and r4, r2, pa0 [skipinv]\n"
      "or r2, r0, r4 [skipinv]\n"
      "limm r0, #31 [skipinv]\n"
      "asr r4, r2, r0 [skipinv]\n"
      "and r0, pa0, r4 [skipinv]\n"
      "and.inv r2, pa4, r4 [skipinv]\n"
      "or r4, r0, r2 [skipinv]\n"
      "or o0, r4, #0 [skipinv]\n"
   );
}
TEST_F(sgx2_compile_test, int_imax)
{
   int_begin();
   nir_def *x = int_x(), *y = int_y();
   int_store(nir_imax(&b, x, y));
   expect_text(
      "limm r0, #1 [skipinv]\n"
      "xor r2, pa0, pa4 [skipinv]\n"
      "ima32 r4, pa0, r0, -pa4 [skipinv]\n"
      "and.inv r0, r4, r2 [skipinv]\n"
      "and r4, r2, pa0 [skipinv]\n"
      "or r2, r0, r4 [skipinv]\n"
      "limm r0, #31 [skipinv]\n"
      "asr r4, r2, r0 [skipinv]\n"
      "and r0, pa4, r4 [skipinv]\n"
      "and.inv r2, pa0, r4 [skipinv]\n"
      "or r4, r0, r2 [skipinv]\n"
      "or o0, r4, #0 [skipinv]\n"
   );
}
TEST_F(sgx2_compile_test, int_umin)
{
   int_begin();
   nir_def *x = int_x(), *y = int_y();
   int_store(nir_umin(&b, x, y));
   expect_text(
      "limm r0, #1 [skipinv]\n"
      "xor r2, pa0, pa4 [skipinv]\n"
      "ima32 r4, pa0, r0, -pa4 [skipinv]\n"
      "and.inv r0, r4, r2 [skipinv]\n"
      "and r4, r2, pa4 [skipinv]\n"
      "or r2, r0, r4 [skipinv]\n"
      "limm r0, #31 [skipinv]\n"
      "asr r4, r2, r0 [skipinv]\n"
      "and r0, pa0, r4 [skipinv]\n"
      "and.inv r2, pa4, r4 [skipinv]\n"
      "or r4, r0, r2 [skipinv]\n"
      "or o0, r4, #0 [skipinv]\n"
   );
}
TEST_F(sgx2_compile_test, int_umax)
{
   int_begin();
   nir_def *x = int_x(), *y = int_y();
   int_store(nir_umax(&b, x, y));
   expect_text(
      "limm r0, #1 [skipinv]\n"
      "xor r2, pa0, pa4 [skipinv]\n"
      "ima32 r4, pa0, r0, -pa4 [skipinv]\n"
      "and.inv r0, r4, r2 [skipinv]\n"
      "and r4, r2, pa4 [skipinv]\n"
      "or r2, r0, r4 [skipinv]\n"
      "limm r0, #31 [skipinv]\n"
      "asr r4, r2, r0 [skipinv]\n"
      "and r0, pa4, r4 [skipinv]\n"
      "and.inv r2, pa0, r4 [skipinv]\n"
      "or r4, r0, r2 [skipinv]\n"
      "or o0, r4, #0 [skipinv]\n"
   );
}
TEST_F(sgx2_compile_test, int_iand)
{
   int_begin();
   nir_def *x = int_x(), *y = int_y();
   int_store(nir_iand(&b, x, y));
   expect_text(
      "and r0, pa0, pa4 [skipinv]\n"
      "or o0, r0, #0 [skipinv]\n"
   );
}
TEST_F(sgx2_compile_test, int_ior)
{
   int_begin();
   nir_def *x = int_x(), *y = int_y();
   int_store(nir_ior(&b, x, y));
   expect_text(
      "or r0, pa0, pa4 [skipinv]\n"
      "or o0, r0, #0 [skipinv]\n"
   );
}
TEST_F(sgx2_compile_test, int_ixor)
{
   int_begin();
   nir_def *x = int_x(), *y = int_y();
   int_store(nir_ixor(&b, x, y));
   expect_text(
      "xor r0, pa0, pa4 [skipinv]\n"
      "or o0, r0, #0 [skipinv]\n"
   );
}
TEST_F(sgx2_compile_test, int_ishl)
{
   int_begin();
   nir_def *x = int_x(), *y = int_y();
   int_store(nir_ishl(&b, x, y));
   expect_text(
      "limm r0, #31 [skipinv]\n"
      "and r2, pa4, r0 [skipinv]\n"
      "shl r0, pa0, r2 [skipinv]\n"
      "or o0, r0, #0 [skipinv]\n"
   );
}
TEST_F(sgx2_compile_test, int_ishr)
{
   int_begin();
   nir_def *x = int_x(), *y = int_y();
   int_store(nir_ishr(&b, x, y));
   expect_text(
      "limm r0, #31 [skipinv]\n"
      "and r2, pa4, r0 [skipinv]\n"
      "asr r0, pa0, r2 [skipinv]\n"
      "or o0, r0, #0 [skipinv]\n"
   );
}
TEST_F(sgx2_compile_test, int_ushr)
{
   int_begin();
   nir_def *x = int_x(), *y = int_y();
   int_store(nir_ushr(&b, x, y));
   expect_text(
      "limm r0, #31 [skipinv]\n"
      "and r2, pa4, r0 [skipinv]\n"
      "shr r0, pa0, r2 [skipinv]\n"
      "or o0, r0, #0 [skipinv]\n"
   );
}
TEST_F(sgx2_compile_test, int_ieq32)
{
   int_begin();
   nir_def *x = int_x(), *y = int_y();
   int_store(nir_ieq32(&b, x, y));
   expect_text(
      "limm r0, #0 [skipinv]\n"
      "limm r2, #1 [skipinv]\n"
      "xor r4, pa0, pa4 [skipinv]\n"
      "ima32 r6, r0, r2, -r4 [skipinv]\n"
      "or r0, r4, r6 [skipinv]\n"
      "limm r2, #31 [skipinv]\n"
      "asr r4, r0, r2 [skipinv]\n"
      "xor.inv r4, r4, #0 [skipinv]\n"
      "or o0, r4, #0 [skipinv]\n"
   );
}
TEST_F(sgx2_compile_test, int_ine32)
{
   int_begin();
   nir_def *x = int_x(), *y = int_y();
   int_store(nir_ine32(&b, x, y));
   expect_text(
      "limm r0, #0 [skipinv]\n"
      "limm r2, #1 [skipinv]\n"
      "xor r4, pa0, pa4 [skipinv]\n"
      "ima32 r6, r0, r2, -r4 [skipinv]\n"
      "or r0, r4, r6 [skipinv]\n"
      "limm r2, #31 [skipinv]\n"
      "asr r4, r0, r2 [skipinv]\n"
      "or o0, r4, #0 [skipinv]\n"
   );
}
TEST_F(sgx2_compile_test, int_ilt32)
{
   int_begin();
   nir_def *x = int_x(), *y = int_y();
   int_store(nir_ilt32(&b, x, y));
   expect_text(
      "limm r0, #1 [skipinv]\n"
      "xor r2, pa0, pa4 [skipinv]\n"
      "ima32 r4, pa0, r0, -pa4 [skipinv]\n"
      "and.inv r0, r4, r2 [skipinv]\n"
      "and r4, r2, pa0 [skipinv]\n"
      "or r2, r0, r4 [skipinv]\n"
      "limm r0, #31 [skipinv]\n"
      "asr r4, r2, r0 [skipinv]\n"
      "or o0, r4, #0 [skipinv]\n"
   );
}
TEST_F(sgx2_compile_test, int_ige32)
{
   int_begin();
   nir_def *x = int_x(), *y = int_y();
   int_store(nir_ige32(&b, x, y));
   expect_text(
      "limm r0, #1 [skipinv]\n"
      "xor r2, pa0, pa4 [skipinv]\n"
      "ima32 r4, pa0, r0, -pa4 [skipinv]\n"
      "and.inv r0, r4, r2 [skipinv]\n"
      "and r4, r2, pa0 [skipinv]\n"
      "or r2, r0, r4 [skipinv]\n"
      "limm r0, #31 [skipinv]\n"
      "asr r4, r2, r0 [skipinv]\n"
      "xor.inv r0, r4, #0 [skipinv]\n"
      "or o0, r0, #0 [skipinv]\n"
   );
}
TEST_F(sgx2_compile_test, int_ult32)
{
   int_begin();
   nir_def *x = int_x(), *y = int_y();
   int_store(nir_ult32(&b, x, y));
   expect_text(
      "limm r0, #1 [skipinv]\n"
      "xor r2, pa0, pa4 [skipinv]\n"
      "ima32 r4, pa0, r0, -pa4 [skipinv]\n"
      "and.inv r0, r4, r2 [skipinv]\n"
      "and r4, r2, pa4 [skipinv]\n"
      "or r2, r0, r4 [skipinv]\n"
      "limm r0, #31 [skipinv]\n"
      "asr r4, r2, r0 [skipinv]\n"
      "or o0, r4, #0 [skipinv]\n"
   );
}
TEST_F(sgx2_compile_test, int_uge32)
{
   int_begin();
   nir_def *x = int_x(), *y = int_y();
   int_store(nir_uge32(&b, x, y));
   expect_text(
      "limm r0, #1 [skipinv]\n"
      "xor r2, pa0, pa4 [skipinv]\n"
      "ima32 r4, pa0, r0, -pa4 [skipinv]\n"
      "and.inv r0, r4, r2 [skipinv]\n"
      "and r4, r2, pa4 [skipinv]\n"
      "or r2, r0, r4 [skipinv]\n"
      "limm r0, #31 [skipinv]\n"
      "asr r4, r2, r0 [skipinv]\n"
      "xor.inv r0, r4, #0 [skipinv]\n"
      "or o0, r0, #0 [skipinv]\n"
   );
}
TEST_F(sgx2_compile_test, int_flt32)
{
   int_begin();
   nir_def *x = int_x(), *y = int_y();
   int_store(nir_flt32(&b, x, y));
   expect_text(
      "or r0, pa0, #0 [skipinv]\n"
      "or r2, pa4, #0 [skipinv]\n"
      "testmask.fsub.lt.dword r4, r0, r2 [skipinv nosched h12_15=8]\n"
      "limm r0, #1056964608 [skipinv]\n"
      "fsub r2, r0, r4\n"
      "limm r0, #31 [skipinv]\n"
      "asr r4, r2, r0 [skipinv]\n"
      "or o0, r4, #0 [skipinv]\n"
   );
}
TEST_F(sgx2_compile_test, int_fge32)
{
   int_begin();
   nir_def *x = int_x(), *y = int_y();
   int_store(nir_fge32(&b, x, y));
   expect_text(
      "or r0, pa0, #0 [skipinv]\n"
      "or r2, pa4, #0 [skipinv]\n"
      "testmask.fsub.ge.dword r4, r0, r2 [skipinv nosched h12_15=8]\n"
      "limm r0, #1056964608 [skipinv]\n"
      "fsub r2, r0, r4\n"
      "limm r0, #31 [skipinv]\n"
      "asr r4, r2, r0 [skipinv]\n"
      "or o0, r4, #0 [skipinv]\n"
   );
}
TEST_F(sgx2_compile_test, int_feq32)
{
   int_begin();
   nir_def *x = int_x(), *y = int_y();
   int_store(nir_feq32(&b, x, y));
   expect_text(
      "or r0, pa0, #0 [skipinv]\n"
      "or r2, pa4, #0 [skipinv]\n"
      "testmask.fsub.eq.dword r4, r0, r2 [skipinv nosched h12_15=8]\n"
      "limm r0, #1056964608 [skipinv]\n"
      "fsub r2, r0, r4\n"
      "limm r0, #31 [skipinv]\n"
      "asr r4, r2, r0 [skipinv]\n"
      "or o0, r4, #0 [skipinv]\n"
   );
}
TEST_F(sgx2_compile_test, int_fneu32)
{
   int_begin();
   nir_def *x = int_x(), *y = int_y();
   int_store(nir_fneu32(&b, x, y));
   expect_text(
      "or r0, pa0, #0 [skipinv]\n"
      "or r2, pa4, #0 [skipinv]\n"
      "testmask.fsub.ne.dword r4, r0, r2 [skipinv nosched h12_15=8]\n"
      "limm r0, #1056964608 [skipinv]\n"
      "fsub r2, r0, r4\n"
      "limm r0, #31 [skipinv]\n"
      "asr r4, r2, r0 [skipinv]\n"
      "or o0, r4, #0 [skipinv]\n"
   );
}
TEST_F(sgx2_compile_test, int_ineg)
{
   int_begin();
   int_store(nir_ineg(&b, int_x()));
   expect_text(
      "limm r0, #0 [skipinv]\n"
      "limm r2, #1 [skipinv]\n"
      "ima32 r4, r0, r2, -pa0 [skipinv]\n"
      "or o0, r4, #0 [skipinv]\n"
   );
}
TEST_F(sgx2_compile_test, int_iabs)
{
   int_begin();
   int_store(nir_iabs(&b, int_x()));
   expect_text(
      "limm r0, #31 [skipinv]\n"
      "asr r2, pa0, r0 [skipinv]\n"
      "xor r0, pa0, r2 [skipinv]\n"
      "limm r4, #1 [skipinv]\n"
      "ima32 r6, r0, r4, -r2 [skipinv]\n"
      "or o0, r6, #0 [skipinv]\n"
   );
}
TEST_F(sgx2_compile_test, int_inot)
{
   int_begin();
   int_store(nir_inot(&b, int_x()));
   expect_text(
      "xor.inv r0, pa0, #0 [skipinv]\n"
      "or o0, r0, #0 [skipinv]\n"
   );
}
TEST_F(sgx2_compile_test, int_b2f32)
{
   int_begin();
   int_store(nir_b2f32(&b, int_x()));
   expect_text(
      "limm r0, #1065353216 [skipinv]\n"
      "and r2, pa0, r0 [skipinv]\n"
      "or o0, r2, #0 [skipinv]\n"
   );
}
TEST_F(sgx2_compile_test, int_b2i32)
{
   int_begin();
   int_store(nir_b2i32(&b, int_x()));
   expect_text(
      "limm r0, #1 [skipinv]\n"
      "and r2, pa0, r0 [skipinv]\n"
      "or o0, r2, #0 [skipinv]\n"
   );
}
TEST_F(sgx2_compile_test, int_i2f32)
{
   int_begin();
   int_store(nir_i2f32(&b, int_x()));
   expect_text(
      "limm r0, #16 [skipinv]\n"
      "shr r2, pa0, r0 [skipinv]\n"
      "limm r0, #1258291200 [skipinv]\n"
      "or r2, r2, r0 [skipinv]\n"
      "fsub r2, r2, r0\n"
      "limm r4, #31 [skipinv]\n"
      "asr r6, pa0, r4 [skipinv]\n"
      "limm r4, #1065353216 [skipinv]\n"
      "and r6, r6, r4 [skipinv]\n"
      "limm r4, #3347054592 [skipinv]\n"
      "fma r2.x, r6, r4, r2\n"
      "limm r4, #65535 [skipinv]\n"
      "and r6, pa0, r4 [skipinv]\n"
      "or r6, r6, r0 [skipinv]\n"
      "fsub r6, r6, r0\n"
      "limm r0, #1199570944 [skipinv]\n"
      "fma r2.x, r2, r0, r6\n"
      "or r0, r2, #0 [skipinv]\n"
      "or o0, r0, #0 [skipinv]\n"
   );
}
TEST_F(sgx2_compile_test, int_u2f32)
{
   int_begin();
   int_store(nir_u2f32(&b, int_x()));
   expect_text(
      "limm r0, #1258291200 [skipinv]\n"
      "limm r2, #16 [skipinv]\n"
      "shr r4, pa0, r2 [skipinv]\n"
      "or r4, r4, r0 [skipinv]\n"
      "fsub r4, r4, r0\n"
      "limm r2, #65535 [skipinv]\n"
      "and r6, pa0, r2 [skipinv]\n"
      "or r6, r6, r0 [skipinv]\n"
      "fsub r6, r6, r0\n"
      "limm r0, #1199570944 [skipinv]\n"
      "fma r4.x, r4, r0, r6\n"
      "or r0, r4, #0 [skipinv]\n"
      "or o0, r0, #0 [skipinv]\n"
   );
}
TEST_F(sgx2_compile_test, int_f2i32)
{
   int_begin();
   int_store(nir_f2i32(&b, int_x()));
   expect_text(
      "limm r0, #2147483647 [skipinv]\n"
      "and r2, pa0, r0 [skipinv]\n"
      "ffrc r0, r2, r2 [h2=0 h9_11=7]\n"
      "fsub r4, r2, r0\n"
      "limm r0, #931135488 [skipinv]\n"
      "fmul r2, r4, r0\n"
      "ffrc r0, r2, r2 [h2=0 h9_11=7]\n"
      "fsub r6, r2, r0\n"
      "limm r0, #1258291200 [skipinv]\n"
      "limm r2, #3347054592 [skipinv]\n"
      "fma r8.x, r6, r2, r4\n"
      "fadd r2, r8, r0\n"
      "fadd r4, r6, r0\n"
      "limm r0, #65535 [skipinv]\n"
      "and r6, r2, r0 [skipinv]\n"
      "limm r0, #16 [skipinv]\n"
      "shl r2, r4, r0 [skipinv]\n"
      "or r0, r2, r6 [skipinv]\n"
      "limm r2, #31 [skipinv]\n"
      "asr r4, pa0, r2 [skipinv]\n"
      "xor r2, r0, r4 [skipinv]\n"
      "limm r0, #1 [skipinv]\n"
      "ima32 r6, r2, r0, -r4 [skipinv]\n"
      "or o0, r6, #0 [skipinv]\n"
   );
}
TEST_F(sgx2_compile_test, int_f2u32)
{
   int_begin();
   int_store(nir_f2u32(&b, int_x()));
   expect_text(
      "limm r0, #2147483647 [skipinv]\n"
      "and r2, pa0, r0 [skipinv]\n"
      "ffrc r0, r2, r2 [h2=0 h9_11=7]\n"
      "fsub r4, r2, r0\n"
      "limm r0, #931135488 [skipinv]\n"
      "fmul r2, r4, r0\n"
      "ffrc r0, r2, r2 [h2=0 h9_11=7]\n"
      "fsub r6, r2, r0\n"
      "limm r0, #1258291200 [skipinv]\n"
      "limm r2, #3347054592 [skipinv]\n"
      "fma r8.x, r6, r2, r4\n"
      "fadd r2, r8, r0\n"
      "fadd r4, r6, r0\n"
      "limm r0, #65535 [skipinv]\n"
      "and r6, r2, r0 [skipinv]\n"
      "limm r0, #16 [skipinv]\n"
      "shl r2, r4, r0 [skipinv]\n"
      "or r0, r2, r6 [skipinv]\n"
      "limm r2, #31 [skipinv]\n"
      "asr r4, pa0, r2 [skipinv]\n"
      "xor r2, r0, r4 [skipinv]\n"
      "limm r0, #1 [skipinv]\n"
      "ima32 r6, r2, r0, -r4 [skipinv]\n"
      "or o0, r6, #0 [skipinv]\n"
   );
}
/* bcsel on a 0 / ~0 boolean: cond a, then b, else ~b */
TEST_F(sgx2_compile_test, int_b32csel)
{
   int_begin();
   nir_def *x = int_x(), *y = int_y();
   int_store(nir_b32csel(&b, x, y, nir_inot(&b, y)));
   expect_text(
      "xor.inv r0, pa4, #0 [skipinv]\n"
      "and r2, pa4, pa0 [skipinv]\n"
      "and.inv r4, r0, pa0 [skipinv]\n"
      "or r0, r2, r4 [skipinv]\n"
      "or o0, r0, #0 [skipinv]\n"
   );
}
/* an if on an integer comparison, if-converted to a select on the 0 / ~0
 * mask (no branch, so no predicate test) */
TEST_F(sgx2_compile_test, int_if_condition)
{
   int_begin();
   nir_def *x = int_x(), *y = int_y();
   nir_if *nif = nir_push_if(&b, nir_ilt(&b, x, y));
   nir_def *then_v = nir_iadd_imm(&b, x, 0);

   nir_pop_if(&b, nif);
   nir_def *else_v = nir_iadd_imm(&b, y, 0);

   int_store(nir_if_phi(&b, then_v, else_v));
   expect_text(
      "limm r0, #1 [skipinv]\n"
      "xor r2, pa4, pa0 [skipinv]\n"
      "ima32 r4, pa4, r0, -pa0 [skipinv]\n"
      "and.inv r0, r4, r2 [skipinv]\n"
      "and r4, r2, pa4 [skipinv]\n"
      "or r2, r0, r4 [skipinv]\n"
      "limm r0, #31 [skipinv]\n"
      "asr r4, r2, r0 [skipinv]\n"
      "and r0, pa4, r4 [skipinv]\n"
      "and.inv r2, pa0, r4 [skipinv]\n"
      "or r4, r0, r2 [skipinv]\n"
      "or o0, r4, #0 [skipinv]\n"
   );
}
/* native integers: power-of-two multiply is a shift; find_lsb on the
 * constant folds away in nir_opt_constant_folding */
TEST_F(sgx2_compile_test, int_mul2_is_shl)
{
   int_begin();
   int_store(nir_imul_imm(&b, int_x(), 2));
   expect_text(
      "limm r0, #1 [skipinv]\n"
      "shl r2, pa0, r0 [skipinv]\n"
      "or o0, r2, #0 [skipinv]\n"
   );
}
TEST_F(sgx2_compile_test, int_mul8_is_shl)
{
   int_begin();
   int_store(nir_imul_imm(&b, int_x(), 8));
   expect_text(
      "limm r0, #3 [skipinv]\n"
      "shl r2, pa0, r0 [skipinv]\n"
      "or o0, r2, #0 [skipinv]\n"
   );
}
/* a negative power of two: ishl then ineg (find_lsb(iabs(-8)) folds to 3) */
TEST_F(sgx2_compile_test, int_mulneg8_is_shl_ineg)
{
   int_begin();
   int_store(nir_imul_imm(&b, int_x(), -8));
   expect_text(
      "limm r0, #3 [skipinv]\n"
      "shl r2, pa0, r0 [skipinv]\n"
      "limm r0, #0 [skipinv]\n"
      "limm r4, #1 [skipinv]\n"
      "ima32 r6, r0, r4, -r2 [skipinv]\n"
      "or o0, r6, #0 [skipinv]\n"
   );
}
/* unsigned divide by a power of two: one shift */
TEST_F(sgx2_compile_test, int_udiv4_is_shr)
{
   int_begin();
   int_store(nir_udiv(&b, int_x(), nir_imm_int(&b, 4)));
   expect_text(
      "limm r0, #2 [skipinv]\n"
      "shr r2, pa0, r0 [skipinv]\n"
      "or o0, r2, #0 [skipinv]\n"
   );
}
/* signed and unsigned modulo by a power of two: a mask */
TEST_F(sgx2_compile_test, int_imod16_is_mask)
{
   int_begin();
   int_store(nir_imod(&b, int_x(), nir_imm_int(&b, 16)));
   expect_text(
      "limm r0, #15 [skipinv]\n"
      "and r2, pa0, r0 [skipinv]\n"
      "or o0, r2, #0 [skipinv]\n"
   );
}
TEST_F(sgx2_compile_test, int_umod16_is_mask)
{
   int_begin();
   int_store(nir_umod(&b, int_x(), nir_imm_int(&b, 16)));
   expect_text(
      "limm r0, #15 [skipinv]\n"
      "and r2, pa0, r0 [skipinv]\n"
      "or o0, r2, #0 [skipinv]\n"
   );
}
/* signed remainder (C's %, NIR irem) by a power of two keeps its sign:
 * x - ((x < 0 ? x + 15 : x) & -16) */
TEST_F(sgx2_compile_test, int_irem16_sign_adjust)
{
   int_begin();
   int_store(nir_irem(&b, int_x(), nir_imm_int(&b, 16)));
   expect_text(
      "limm r0, #0 [skipinv]\n"
      "limm r2, #1 [skipinv]\n"
      "xor r4, pa0, r0 [skipinv]\n"
      "ima32 r6, pa0, r2, -r0 [skipinv]\n"
      "and.inv r0, r6, r4 [skipinv]\n"
      "and r2, r4, pa0 [skipinv]\n"
      "or r4, r0, r2 [skipinv]\n"
      "limm r0, #31 [skipinv]\n"
      "asr r2, r4, r0 [skipinv]\n"
      "limm r0, #1 [skipinv]\n"
      "limm r4, #15 [skipinv]\n"
      "ima32 r6, pa0, r0, r4 [skipinv]\n"
      "and r0, r6, r2 [skipinv]\n"
      "and.inv r4, pa0, r2 [skipinv]\n"
      "or r2, r0, r4 [skipinv]\n"
      "limm r0, #4294967280 [skipinv]\n"
      "and r4, r2, r0 [skipinv]\n"
      "limm r0, #0 [skipinv]\n"
      "limm r2, #1 [skipinv]\n"
      "ima32 r6, r0, r2, -r4 [skipinv]\n"
      "limm r0, #1 [skipinv]\n"
      "ima32 r2, pa0, r0, r6 [skipinv]\n"
      "or o0, r2, #0 [skipinv]\n"
   );
}
/* signed divide by a power of two: isign, iabs, shift and multiply */
TEST_F(sgx2_compile_test, int_idiv4)
{
   int_begin();
   int_store(nir_idiv(&b, int_x(), nir_imm_int(&b, 4)));
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();
   EXPECT_NE(t.find("asr"), std::string::npos) << t;
   EXPECT_NE(t.find("shr"), std::string::npos) << t;
   EXPECT_EQ(t.find("frcp"), std::string::npos) << t;
   EXPECT_LE(out.n_temps, 10u) << t;
}
/* sign(int) on USSE2: (x >> 31) | ((x | -x) >> 31), no select */
TEST_F(sgx2_compile_test, int_isign)
{
   int_begin();
   int_store(nir_isign(&b, int_x()));
   expect_text(
      "limm r0, #0 [skipinv]\n"
      "limm r2, #1 [skipinv]\n"
      "ima32 r4, r0, r2, -pa0 [skipinv]\n"
      "or r0, pa0, r4 [skipinv]\n"
      "limm r2, #31 [skipinv]\n"
      "shr r4, r0, r2 [skipinv]\n"
      "limm r0, #31 [skipinv]\n"
      "asr r2, pa0, r0 [skipinv]\n"
      "or r0, r2, r4 [skipinv]\n"
      "or o0, r0, #0 [skipinv]\n"
   );
}
/* division by a non-power-of-two constant: nir_opt_idiv_const's
 * multiply-high sequence, not the reciprocal of nir_lower_idiv */
TEST_F(sgx2_compile_test, int_idiv3_constant)
{
   int_begin();
   int_store(nir_idiv(&b, int_x(), nir_imm_int(&b, 3)));
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();
   EXPECT_EQ(t.find("frcp"), std::string::npos) << t;
   EXPECT_NE(t.find("ima32"), std::string::npos) << t;
   EXPECT_LE(out.n_temps, 16u) << t;
}
TEST_F(sgx2_compile_test, int_udiv3_constant)
{
   int_begin();
   int_store(nir_udiv(&b, int_x(), nir_imm_int(&b, 3)));
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();
   EXPECT_EQ(t.find("frcp"), std::string::npos) << t;
   EXPECT_NE(t.find("ima32"), std::string::npos) << t;
   EXPECT_LE(out.n_temps, 16u) << t;
}
/* a variable divisor still takes nir_lower_idiv's reciprocal */
TEST_F(sgx2_compile_test, int_divide_variable)
{
   int_begin();
   int_store(nir_idiv(&b, int_x(), int_y()));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_NE(text().find("frcp"), std::string::npos) << text();
}
/* the driver's group-vote option reaches sgx_lower for a vertex loop; a
 * USSE2 vertex task has no group slots and must keep the plain break, not
 * ask for quad_vote_any (which the USSE2 backend cannot emit) */
TEST_F(sgx2_compile_test, native_int_vertex_loop_ignores_group_vote)
{
   int_begin();
   extra_opts.group_k = TEST_GROUP_K;
   nir_def *x = int_x();
   nir_variable *res = nir_local_variable_create(b.impl, glsl_ivec4_type(), "res");
   nir_variable *i = nir_local_variable_create(b.impl, glsl_int_type(), "i");

   nir_store_var(&b, res, nir_vec4(&b, x, x, x, x), 0xf);
   nir_store_var(&b, i, nir_imm_int(&b, 0), 1);
   nir_push_loop(&b);
   nir_def *iv = nir_load_var(&b, i);
   nir_push_if(&b, nir_ige(&b, iv, x));
   nir_jump(&b, nir_jump_break);
   nir_pop_if(&b, NULL);
   nir_def *r = nir_load_var(&b, res);
   /* a named array: C++ takes no address of a temporary array */
   static const unsigned yzwx[] = {1, 2, 3, 0};
   nir_store_var(&b, res, nir_swizzle(&b, r, yzwx, 4), 0xf);
   nir_store_var(&b, i, nir_iadd_imm(&b, iv, 1), 1);
   nir_pop_loop(&b, NULL);
   int_store(nir_channel(&b, nir_load_var(&b, res), 0));
   ASSERT_TRUE(compile()) << out.log;
}

/* a loop whose break tests an integer comparison: the 0 / ~0 mask goes
 * through b2f32 and test.fsub.ne writes p0 (test.and.ne is corpus only and
 * not known to write a predicate on USSE2) */
TEST_F(sgx2_compile_test, native_int_loop_break_tests_the_mask)
{
   int_begin();
   nir_def *x = int_x(), *y = int_y();
   nir_variable *acc = nir_local_variable_create(b.impl, glsl_int_type(), "acc");

   nir_store_var(&b, acc, x, 1);
   nir_push_loop(&b);
   nir_def *a = nir_load_var(&b, acc);

   nir_push_if(&b, nir_ige(&b, a, y));
   nir_jump(&b, nir_jump_break);
   nir_pop_if(&b, NULL);
   nir_store_var(&b, acc, nir_iadd_imm(&b, a, 1), 1);
   nir_pop_loop(&b, NULL);
   int_store(nir_load_var(&b, acc));
   expect_text(
      "or r0, pa0, #0 [skipinv]\n"
      "limm r2, #1 [skipinv]\n"
      "xor r4, r0, pa4 [skipinv]\n"
      "ima32 r6, r0, r2, -pa4 [skipinv]\n"
      "and.inv r2, r6, r4 [skipinv]\n"
      "and r6, r4, r0 [skipinv]\n"
      "or r4, r2, r6 [skipinv]\n"
      "limm r2, #31 [skipinv]\n"
      "asr r6, r4, r2 [skipinv]\n"
      "xor.inv r2, r6, #0 [skipinv]\n"
      "limm r4, #1065353216 [skipinv]\n"
      "and r6, r2, r4 [skipinv]\n"
      "limm r2, #0 [skipinv]\n"
      "test.fsub.ne p0, r6, r2 [skipinv h12_15=8]\n"
      "(p0) br #5\n"
      "limm r2, #1 [skipinv]\n"
      "limm r4, #1 [skipinv]\n"
      "ima32 r0, r0, r2, r4 [skipinv]\n"
      "br #-17\n"
      "or o0, r0, #0 [skipinv]\n"
   );
}
/* a conditional vector assignment in a loop: b32csel with res.yzwx as an
 * arm reads the register it writes, so the lanes must go to a temporary
 * before the register is overwritten */
TEST_F(sgx2_compile_test, native_int_loop_conditional_rotate_in_place)
{
   int_begin();
   nir_def *x = int_x(), *y = int_y();
   nir_variable *res = nir_local_variable_create(b.impl, glsl_ivec4_type(), "res");
   nir_variable *i = nir_local_variable_create(b.impl, glsl_int_type(), "i");

   nir_store_var(&b, res, nir_vec4(&b, x, y, x, y), 0xf);
   nir_store_var(&b, i, nir_imm_int(&b, 0), 1);
   nir_push_loop(&b);
   nir_def *iv = nir_load_var(&b, i);

   nir_push_if(&b, nir_ige(&b, iv, nir_imm_int(&b, 2)));
   nir_jump(&b, nir_jump_break);
   nir_pop_if(&b, NULL);
   nir_def *r = nir_load_var(&b, res);
   nir_push_if(&b, nir_ilt(&b, x, y));
   /* a named array: C++ takes no address of a temporary array */
   static const unsigned yzwx[] = {1, 2, 3, 0};
   nir_store_var(&b, res, nir_swizzle(&b, r, yzwx, 4), 0xf);
   nir_pop_if(&b, NULL);
   nir_store_var(&b, i, nir_iadd_imm(&b, iv, 1), 1);
   nir_pop_loop(&b, NULL);
   int_store(nir_channel(&b, nir_load_var(&b, res), 0));
   expect_text(
      "or r0, pa0, #0 [skipinv]\n"
      "or r1, pa4, #0 [skipinv]\n"
      "or r2, pa0, #0 [skipinv]\n"
      "or r3, pa4, #0 [skipinv]\n"
      "limm r4, #0 [skipinv]\n"
      "limm r6, #2 [skipinv]\n"
      "limm r8, #1 [skipinv]\n"
      "xor r10, r4, r6 [skipinv]\n"
      "ima32 r12, r4, r8, -r6 [skipinv]\n"
      "and.inv r6, r12, r10 [skipinv]\n"
      "and r8, r10, r4 [skipinv]\n"
      "or r10, r6, r8 [skipinv]\n"
      "limm r6, #31 [skipinv]\n"
      "asr r8, r10, r6 [skipinv]\n"
      "xor.inv r6, r8, #0 [skipinv]\n"
      "limm r8, #1065353216 [skipinv]\n"
      "and r10, r6, r8 [skipinv]\n"
      "limm r6, #0 [skipinv]\n"
      "test.fsub.ne p0, r10, r6 [skipinv h12_15=8]\n"
      "(p0) br #29\n"
      "limm r6, #1 [skipinv]\n"
      "xor r8, pa0, pa4 [skipinv]\n"
      "ima32 r10, pa0, r6, -pa4 [skipinv]\n"
      "and.inv r6, r10, r8 [skipinv]\n"
      "and r10, r8, pa0 [skipinv]\n"
      "or r8, r6, r10 [skipinv]\n"
      "limm r6, #31 [skipinv]\n"
      "asr r10, r8, r6 [skipinv]\n"
      "and r6, r1, r10 [skipinv]\n"
      "and.inv r8, r0, r10 [skipinv]\n"
      "or r12, r6, r8 [skipinv]\n"
      "and r6, r2, r10 [skipinv]\n"
      "and.inv r8, r1, r10 [skipinv]\n"
      "or r13, r6, r8 [skipinv]\n"
      "and r6, r3, r10 [skipinv]\n"
      "and.inv r8, r2, r10 [skipinv]\n"
      "or r14, r6, r8 [skipinv]\n"
      "and r6, r0, r10 [skipinv]\n"
      "and.inv r8, r3, r10 [skipinv]\n"
      "or r15, r6, r8 [skipinv]\n"
      "or r0, r12, #0 [skipinv]\n"
      "or r1, r13, #0 [skipinv]\n"
      "or r2, r14, #0 [skipinv]\n"
      "or r3, r15, #0 [skipinv]\n"
      "limm r6, #1 [skipinv]\n"
      "limm r8, #1 [skipinv]\n"
      "ima32 r4, r4, r6, r8 [skipinv]\n"
      "br #-42\n"
      "or r2, r0, #0 [skipinv]\n"
      "or o0, r2, #0 [skipinv]\n"
   );
}

/* ---- split varyings (sgx_nir.c int_varying_halves): a highp integer, or a highp flat float,
 * crosses as two 16-bit halves, each an exact float ---- */

/* a flat varying of type t at VAR0 with precision p */
static nir_variable *
flat_varying(nir_shader *s, nir_variable_mode mode, const glsl_type *t, const char *name,
             unsigned precision)
{
   nir_variable *v = nir_variable_create(s, mode, t, name);

   v->data.location = VARYING_SLOT_VAR0;
   v->data.interpolation = INTERP_MODE_FLAT;
   v->data.precision = precision;
   return v;
}

/* the vertex side: the low half (x & 0xffff) and the high one (x >> 16), each ORed under 2^23
 * and 2^23 taken off, into the varying's two rows' registers */
TEST_F(sgx2_compile_test, split_int_varying_vertex_halves)
{
   int_begin();
   nir_variable *v = flat_varying(b.shader, nir_var_shader_out, glsl_int_type(), "v",
                                  GLSL_PRECISION_HIGH);
   nir_store_var(&b, v, int_x(), 0x1);
   int_store(int_y());
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();
   EXPECT_NE(t.find("shr "), std::string::npos) << t;
   EXPECT_NE(t.find("and "), std::string::npos) << t;
   /* gl_Position's x is o0 (the store above); the rows are sets of their own, a pair each */
   EXPECT_NE(t.find("or o4,"), std::string::npos) << t;
   EXPECT_NE(t.find("or o6,"), std::string::npos) << t;
}

/* the pixel side: each iterated half plus 2^23 (rounded by the add), its low 16 bits, the high
 * one shifted up and ORed in; both rows' registers are read */
TEST_F(sgx2_compile_test, split_int_varying_fragment_joined)
{
   extra_opts.native_integers = true;
   nir_variable *v = flat_varying(b.shader, nir_var_shader_in, glsl_uint_type(), "v",
                                  GLSL_PRECISION_HIGH);
   nir_def *x = nir_load_var(&b, v);
   color(nir_vec4(&b, x, x, x, x));
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();
   EXPECT_NE(t.find("shl "), std::string::npos) << t;
   EXPECT_NE(t.find("fadd r2, pa0,"), std::string::npos) << t;
   EXPECT_NE(t.find(", pa2,"), std::string::npos) << t;
}

/* a lowp/mediump integer keeps one row: converted to a float in the vertex program, rounded and
 * converted back in the pixel program */
TEST_F(sgx2_compile_test, narrow_int_varying_one_row)
{
   extra_opts.native_integers = true;
   nir_variable *v = flat_varying(b.shader, nir_var_shader_in, glsl_int_type(), "v",
                                  GLSL_PRECISION_MEDIUM);
   nir_def *x = nir_load_var(&b, v);
   color(nir_vec4(&b, x, x, x, x));
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();
   EXPECT_NE(t.find("ffrc "), std::string::npos) << t;
   EXPECT_EQ(t.find("pa2"), std::string::npos) << t;
}

/* a highp flat float splits too (its NaN payloads and denormals come through): its bits are
 * made and joined as an integer's */
TEST_F(sgx2_compile_test, split_flat_float_varying)
{
   extra_opts.native_integers = true;
   nir_variable *v = flat_varying(b.shader, nir_var_shader_in, glsl_float_type(), "v",
                                  GLSL_PRECISION_HIGH);
   nir_def *x = nir_load_var(&b, v);
   color(nir_vec4(&b, x, x, x, x));
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();
   EXPECT_NE(t.find("shl "), std::string::npos) << t;
   EXPECT_NE(t.find(", pa2,"), std::string::npos) << t;
}

/* without the native integers (ES 2.0's float path) a split varying has no halves: refused,
 * never read as one row */
TEST_F(sgx2_compile_test, split_varying_needs_native_integers)
{
   nir_variable *v = flat_varying(b.shader, nir_var_shader_in, glsl_float_type(), "v",
                                  GLSL_PRECISION_HIGH);
   nir_def *x = nir_load_var(&b, v);
   color(nir_vec4(&b, x, x, x, x));
   EXPECT_FALSE(compile()) << text();
}

/* ------------------------------------------------------------------------
 * spilling (docs/porting/sgx2-spilling.md) */

extern "C" unsigned sgx2_liveness_selftest(char *msg, size_t n);

/* the backend's liveness on hand-built programs: last use, next use, a
 * one-lane and a predicated write, a loop's carried value, internal-register
 * groups */
TEST(sgx2_liveness, selftest)
{
   char msg[TEXT_SIZE];
   EXPECT_EQ(sgx2_liveness_selftest(msg, sizeof(msg)), 0u) << msg;
}

/* a pixel task's whole window: the field's 96 by default, 28 (the window before b30-31,
 * sgx544-a31.md "The pixel window past 16") through pixel_window_regs, as the spill tests
 * set it */
constexpr unsigned PIXEL_WINDOW_REGS = 28;
constexpr unsigned PIXEL_WINDOW_DEFAULT_REGS = 96;
constexpr unsigned SPILL_SLOT_MIN_BYTES = 16; /* the `l` form's S, a multiple of 16 */
constexpr unsigned SPILL_PAIR_REGS = 2;      /* the spill base and offset, the window's top temporaries */
constexpr unsigned PRESSURE_VARYING_PA_REGS = 4; /* the pressure shader's one vec4 varying */
constexpr unsigned SPILL_PAD_SET_REGS = 2;     /* the second iteration after one set */
constexpr unsigned PADDED_ITERATIONS = 2;      /* the one set and its dummy */
constexpr unsigned PIXEL_PA_MIN_REGS = 2;
/* the values of a pressure shader: each vec4 takes two pairs */
constexpr unsigned SPILL_REGS_PER_VALUE = 4;

class sgx2_spill_test : public sgx2_compile_test {
 protected:
   bool late_order = false;

   /*
    * n vec4 values fract(x * k + c), all live at once: the color is the sum
    * of every product of two of them, so each value is read until its last
    * product. That needs about n * 4 temporaries.
    */
   void pressure(unsigned n)
   {
      /* (the spill words: without the late order and dead pa, which fit thirty and the 120 of
       * past_the_default_window_it_spills unspilled, the_late_order_fits_thirty_unspilled) */
      if (!late_order)
         extra_opts.debug2 |= SGX_DBG2_NO_PA_REUSE;
      nir_def *x = nir_load_var(&b, varying("x", 4, VARYING_SLOT_VAR0));
      std::vector<nir_def *> v;
      for (unsigned i = 0; i < n; i++)
         v.push_back(nir_ffract(&b, nir_ffma(&b, x, nir_imm_vec4(&b, 1.5f + i, 2.25f + i, 0.75f * i, 3.0f),
                                             nir_imm_vec4(&b, 0.125f * i, 0.5f, 0.25f, 0.0625f * i))));
      nir_def *sum = nir_imm_vec4(&b, 0, 0, 0, 0);
      for (unsigned i = 0; i < n; i++)
         for (unsigned j = i + 1; j < n; j++)
            sum = nir_fadd(&b, sum, nir_fmul(&b, v[i], v[j]));
      color(sum);
   }

   /* the temporaries the shader needs with no spilling, or 0 if over the pixel limit */
   unsigned need_without_spill(unsigned n)
   {
      pressure(n);
      bool ok = compile();
      return ok ? out.n_temps : 0;
   }

   /*
    * Every ld's destination is waited on (wdf on its channel) before any
    * word reads or writes it, and no load is pending at the end. The text
    * is the program, one word a line.
    */
   std::string fence_errors(const std::string &t)
   {
      std::vector<int> pending(REGISTER_COUNT, -1);
      std::string err;
      size_t at = 0;
      for (unsigned line = 0; at < t.size(); line++) {
         size_t nl = t.find('\n', at);
         std::string w = t.substr(at, nl - at);
         at = nl + 1;
         unsigned drc = w.find("drc=1") != std::string::npos ? 1 : 0;
         if (w.rfind("wdf", 0) == 0) {
            for (int &p : pending)
               if (p == (int)drc)
                  p = -1;
            continue;
         }
         /* every rN the word names */
         for (size_t k = 0; (k = w.find('r', k)) != std::string::npos; k++) {
            if (k && isalnum((unsigned char)w[k - 1]))
               continue;
            unsigned r;
            if (sscanf(w.c_str() + k, "r%u", &r) == 1 && r < REGISTER_COUNT && pending[r] >= 0)
               err += "line " + std::to_string(line) + ": r" + std::to_string(r) +
                      " before its wdf: " + w + "\n";
         }
         unsigned d, rpt = 1;
         if (sscanf(w.c_str(), "ld.l.d r%u", &d) == 1) {
            size_t p = w.find("rpt=");
            if (p != std::string::npos)
               rpt = atoi(w.c_str() + p + 4);
            for (unsigned k = 0; k < rpt && d + k < REGISTER_COUNT; k++)
               pending[d + k] = drc;
         }
      }
      for (unsigned r = 0; r < REGISTER_COUNT; r++)
         if (pending[r] >= 0)
            err += "r" + std::to_string(r) + " pending at the end\n";
      return err;
   }

   /* n values spilled to fit a window of `window` registers (28 unless given) */
   void expect_spilled_within_window(unsigned n, unsigned window = PIXEL_WINDOW_REGS)
   {
      extra_opts.spill = true;
      extra_opts.pixel_window_regs = window;
      pressure(n);
      ASSERT_TRUE(compile()) << out.log;
      std::string t = text();
      EXPECT_GT(out.spill_dwords, 0u);
      EXPECT_NE(out.spill_sa, 0u);
      EXPECT_LE(out.n_temps + std::max(out.n_pa, PIXEL_PA_MIN_REGS), window) << t;
      /* the `l` form: from the prologue's base, through a packed offset register, the two
       * the window's top temporaries (not pa past the inputs: sgx2-spilling.md, "Eighth
       * round") */
      std::string base = "r" + std::to_string(out.n_temps - SPILL_PAIR_REGS);
      std::string offset = "r" + std::to_string(out.n_temps - SPILL_PAIR_REGS + 1);
      EXPECT_NE(t.find("st.l.d " + base + ", " + offset + ", "), std::string::npos) << t;
      EXPECT_NE(t.find("ld.l.d r"), std::string::npos) << t;
      EXPECT_NE(t.find("shl " + base + ", g"), std::string::npos) << t;
      EXPECT_GE(out.spill_slot_bytes, SPILL_SLOT_MIN_BYTES);
      EXPECT_EQ(out.spill_slot_bytes & (out.spill_slot_bytes - 1), 0u);
      EXPECT_EQ(fence_errors(t), "") << t;
   }
};

/* a vertex program's pressure: n vec4 values of its one attribute, every product of two of them summed
 * into the position (the pixel pressure shader's form) */
constexpr unsigned VERTEX_WINDOW_REGS = 64;   /* SGX544_VDM_DRAW_WINDOW_REGS_MAX */
constexpr unsigned VERTEX_TEMPS_UNIT = 4;     /* the DOUTU's temporaries, in fours */
constexpr uint32_t VERTEX_SPILL_BASE = 0x00840000u; /* a scratch address, aligned to its 256 KiB */
constexpr unsigned VERTEX_PRESSURE_VALUES = 24;    /* about 96 temporaries unspilled */
constexpr unsigned VERTEX_FETCHED_DWORDS = 24;     /* six fetched slots, past the one read */

class sgx2_vertex_spill_test : public sgx2_compile_test {
 protected:
   void pressure(unsigned n)
   {
      start_vertex();
      nir_variable *in = var(nir_var_shader_in, glsl_vec4_type(), "a", VERT_ATTRIB_GENERIC0);
      nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(), "gl_Position", VARYING_SLOT_POS);
      nir_def *x = nir_load_var(&b, in);
      std::vector<nir_def *> v;
      for (unsigned i = 0; i < n; i++)
         v.push_back(nir_ffract(&b, nir_ffma(&b, x, nir_imm_vec4(&b, 1.5f + i, 2.25f + i, 0.75f * i, 3.0f),
                                             nir_imm_vec4(&b, 0.125f * i, 0.5f, 0.25f, 0.0625f * i))));
      nir_def *sum = nir_imm_vec4(&b, 0, 0, 0, 0);
      for (unsigned i = 0; i < n; i++)
         for (unsigned j = i + 1; j < n; j++)
            sum = nir_fadd(&b, sum, nir_fmul(&b, v[i], v[j]));
      nir_store_var(&b, pos, sum, 0xf);
   }
};

/* without spilling a vertex program past its window fails, as before */
TEST_F(sgx2_vertex_spill_test, without_spilling_it_fails)
{
   pressure(VERTEX_PRESSURE_VALUES);
   EXPECT_FALSE(compile());
}

/* with one it spills in the `l` form: the prologue's base from g45 and g17 ORed with the address (a
 * limm into the offset temporary), within the window the draw's fetched attributes leave */
TEST_F(sgx2_vertex_spill_test, with_a_base_it_spills_within_the_window)
{
   extra_opts.spill = true;
   extra_opts.vertex_spill_base = VERTEX_SPILL_BASE;
   extra_opts.vertex_attr_dwords = VERTEX_FETCHED_DWORDS;
   pressure(VERTEX_PRESSURE_VALUES);
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();
   EXPECT_GT(out.spill_dwords, 0u);
   EXPECT_EQ(out.spill_sa, 0u);
   EXPECT_LE(ALIGN_POT(out.n_temps, VERTEX_TEMPS_UNIT) + VERTEX_FETCHED_DWORDS, VERTEX_WINDOW_REGS) << t;
   std::string base = "r" + std::to_string(out.n_temps - SPILL_PAIR_REGS);
   std::string offset = "r" + std::to_string(out.n_temps - SPILL_PAIR_REGS + 1);
   EXPECT_NE(t.find("shl " + base + ", g"), std::string::npos) << t;
   char limm[64];
   snprintf(limm, sizeof(limm), "limm %s, #%u\n", offset.c_str(), VERTEX_SPILL_BASE);
   EXPECT_NE(t.find(limm), std::string::npos) << t;
   EXPECT_NE(t.find("st.l.d " + base + ", " + offset + ", "), std::string::npos) << t;
   EXPECT_NE(t.find("ld.l.d r"), std::string::npos) << t;
   EXPECT_GE(out.spill_slot_bytes, SPILL_SLOT_MIN_BYTES);
   EXPECT_LE(out.spill_slot_bytes, SGX_VERTEX_SPILL_SLOT_BYTES_MAX);
}

/* the late order (s2_schedule_late) and dead pa: thirty values' pressure fits the window with
 * nothing spilled, in fewer words (125 against 215 spilled) */
TEST_F(sgx2_spill_test, the_late_order_fits_thirty_unspilled)
{
   late_order = true;
   extra_opts.spill = true;
   extra_opts.pixel_window_regs = PIXEL_WINDOW_REGS;
   pressure(30 / SPILL_REGS_PER_VALUE);
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(out.spill_dwords, 0u);
   EXPECT_LE(out.n_temps + std::max(out.n_pa, PIXEL_PA_MIN_REGS), PIXEL_WINDOW_REGS);
}

/* 30, 40 and 60 temporaries of pressure fit the window once pairs are spilled */
TEST_F(sgx2_spill_test, thirty_temporaries)
{
   expect_spilled_within_window(30 / SPILL_REGS_PER_VALUE);
}

TEST_F(sgx2_spill_test, forty_temporaries)
{
   expect_spilled_within_window(40 / SPILL_REGS_PER_VALUE);
}

TEST_F(sgx2_spill_test, sixty_temporaries)
{
   expect_spilled_within_window(60 / SPILL_REGS_PER_VALUE);
}

/*
 * One vec4 varying: one DOUTI, its four pa. The spill pair is not pa4-pa5 past them (a
 * task like that hung the GPU on its first job): the pa stay the inputs', and the pair
 * is the window's top two temporaries.
 */
TEST_F(sgx2_spill_test, one_douti_keeps_the_pair_out_of_pa)
{
   expect_spilled_within_window(40 / SPILL_REGS_PER_VALUE);
   std::string t = text();
   EXPECT_EQ(out.n_pa, PRESSURE_VARYING_PA_REGS) << t;
   for (unsigned k = PRESSURE_VARYING_PA_REGS; k < PRESSURE_VARYING_PA_REGS + SPILL_PAIR_REGS; k++) {
      std::string pa = "pa" + std::to_string(k);
      for (size_t at = 0; (at = t.find(pa, at)) != std::string::npos; at += pa.size())
         EXPECT_TRUE(at + pa.size() < t.size() && isdigit((unsigned char)t[at + pa.size()])) << pa << " named:\n" << t;
   }
}

/*
 * spill_pad_one_set (the driver's SGX_SPILL_PAD_ONE_SET, off by default now that the window's
 * pixel control bits ran it with one DOUTI): one iterated set gets a second iteration, a pair
 * the program never reads. The window's registers stay within 28.
 */
TEST_F(sgx2_spill_test, one_set_gets_a_second_iteration)
{
   extra_opts.spill_pad_one_set = true;
   expect_spilled_within_window(40 / SPILL_REGS_PER_VALUE);
   std::string t = text();
   ASSERT_EQ(out.n_iters, PADDED_ITERATIONS) << t;
   EXPECT_EQ(out.n_pa, PRESSURE_VARYING_PA_REGS + SPILL_PAD_SET_REGS) << t;
   EXPECT_EQ(out.iters[1].set, out.iters[0].set);
   EXPECT_EQ(out.iters[1].pa, PRESSURE_VARYING_PA_REGS);
   EXPECT_EQ(out.iters[1].regs, SPILL_PAD_SET_REGS);
}

/* without the option, the same shader is over a window of 28: spilling is what makes it fit */
TEST_F(sgx2_spill_test, without_spilling_it_does_not_fit)
{
   extra_opts.pixel_window_regs = PIXEL_WINDOW_REGS;
   unsigned need = need_without_spill(40 / SPILL_REGS_PER_VALUE);
   if (need) {
      EXPECT_GT(need + std::max(out.n_pa, PIXEL_PA_MIN_REGS), PIXEL_WINDOW_REGS);
   }
}

/* at the default window (96) 40 and 60 temporaries of pressure fit unspilled, past 28 */
TEST_F(sgx2_spill_test, the_default_window_takes_sixty_unspilled)
{
   extra_opts.spill = true;
   pressure(60 / SPILL_REGS_PER_VALUE);
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(out.spill_dwords, 0u) << text();
   EXPECT_GT(out.n_temps + std::max(out.n_pa, PIXEL_PA_MIN_REGS), PIXEL_WINDOW_REGS);
   EXPECT_LE(out.n_temps + std::max(out.n_pa, PIXEL_PA_MIN_REGS), PIXEL_WINDOW_DEFAULT_REGS);
}

/* spilling starts only past the default window: 120 temporaries of pressure spill into 96 */
TEST_F(sgx2_spill_test, past_the_default_window_it_spills)
{
   expect_spilled_within_window(120 / SPILL_REGS_PER_VALUE, PIXEL_WINDOW_DEFAULT_REGS);
}

/*
 * The scratch's region key follows the core's USSE pipes (sgx_core.usse_pipes):
 * g45 x pipes + g17. The SGX544's entry compiles the words the tests' default
 * core does (four pipes, eight regions).
 */
TEST_F(sgx2_spill_test, the_region_key_follows_the_cores_pipes)
{
   expect_spilled_within_window(30 / SPILL_REGS_PER_VALUE);
   const std::string plain = text(), plain_form = out.spill_form;
   EXPECT_NE(plain_form.find("regions 8x64*S (4*g45+g17)"), std::string::npos)
      << plain_form;

   start_fragment();
   extra_opts.core = sgx_core_by_name("sgx544");
   ASSERT_NE(extra_opts.core, nullptr);
   expect_spilled_within_window(30 / SPILL_REGS_PER_VALUE);
   EXPECT_EQ(text(), plain);
   EXPECT_EQ(std::string(out.spill_form), plain_form);

}

/* spilling off, a program past the default window is refused */
TEST_F(sgx2_spill_test, past_the_default_window_unspilled_is_refused)
{
   EXPECT_EQ(need_without_spill(120 / SPILL_REGS_PER_VALUE), 0u);
}

/* a program that fits is not changed by the option: the same words */
TEST_F(sgx2_spill_test, a_fitting_program_keeps_its_words)
{
   pressure(2);
   ASSERT_TRUE(compile()) << out.log;
   std::vector<uint64_t> before(out.code, out.code + out.n_code);
   sgx_shader_free(&out);
   compiled = false;
   ralloc_free(b.shader);
   b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, sgx_nir_options(), "test");
   extra_opts.spill = true;
   pressure(2);
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(std::vector<uint64_t>(out.code, out.code + out.n_code), before);
   EXPECT_EQ(out.spill_dwords, 0u);
}

/*
 * dEQP-GLES2's shaders.invariance.*.subexpression_precision_* pair: two vertex programs compute
 * the same invariant gl_Position from a, through dots, a square root and fract; the first also
 * writes that value to a varying, the second writes 0.0 there. The words that compute the
 * position must be the same in both, and each movi must come straight after a nop or another movi
 * (or start the program) and straight before the word that reads it (s2_movi_gaps: a vertex
 * movi after another word gave run-to-run differences on the tablet).
 */
class sgx2_invariance_test : public sgx2_compile_test {
 protected:
   static constexpr float USED0_ADD[4] = {0.1f, 0.2f, 0.3f, 0.4f};
   static constexpr float MULTIPLIER[4] = {10.0f, 500.0f, 200.0f, 1.0f};
   static constexpr float FRACT_SCALE = 0.01f;
   static constexpr float POSITION_SCALE = 0.02f;

   /* compile the pair's program; unrelated: the varying gets the position's value */
   void program(bool unrelated)
   {
      if (compiled) {
         sgx_shader_free(&out);
         compiled = false;
      }
      start_vertex();
      nir_variable *in = var(nir_var_shader_in, glsl_vec4_type(), "a_input", VERT_ATTRIB_GENERIC0);
      nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(), "gl_Position",
                              VARYING_SLOT_POS);
      nir_variable *v = var(nir_var_shader_out, glsl_vec4_type(), "v_unrelated", VARYING_SLOT_VAR0);
      nir_def *a = nir_load_var(&b, in);
      nir_def *used0 = nir_fadd(&b, a, nir_imm_vec4(&b, USED0_ADD[0], USED0_ADD[1], USED0_ADD[2],
                                                    USED0_ADD[3]));
      static const unsigned xywz[4] = {0, 1, 3, 2};
      nir_def *used1 = nir_ffma(&b, nir_imm_vec4(&b, MULTIPLIER[0], MULTIPLIER[1], MULTIPLIER[2],
                                                 MULTIPLIER[3]),
                                nir_swizzle(&b, used0, xywz, 4), used0);
      nir_def *diff = nir_fsub(&b, used0, used1);
      nir_def *dist = nir_fsqrt(&b, nir_fdot4(&b, diff, diff));
      nir_def *d = nir_fmul(&b, nir_fdot4(&b, used0, used1), dist);
      nir_def *f = nir_ffract(&b, nir_fmul_imm(&b, nir_fmul(&b, used1, d), FRACT_SCALE));
      nir_def *n = nir_vec4(&b, nir_channel(&b, f, 0), nir_channel(&b, f, 1),
                            nir_channel(&b, f, 2), nir_imm_float(&b, 0.0f));
      nir_def *p = nir_ffma(&b, nir_imm_vec4(&b, POSITION_SCALE, POSITION_SCALE, POSITION_SCALE,
                                             POSITION_SCALE),
                            n, a);
      nir_store_var(&b, pos, p, 0xf);
      nir_store_var(&b, v, unrelated ? p : nir_imm_vec4(&b, 0.0f, 0.0f, 0.0f, 0.0f), 0xf);
      ASSERT_TRUE(compile()) << out.log;
   }

   /* the program's computing words, each without its destination: the moves and limm into
    * outputs left out (the varying's copy or its 0.0; the position's last fma writes its output
    * pair directly when nothing else reads the value) */
   std::string computing_words()
   {
      std::string t = text(), s;
      for (size_t at = 0, nl; at < t.size(); at = nl + 1) {
         nl = t.find('\n', at);
         std::string line = t.substr(at, nl - at);
         size_t sp = line.find(' '), comma = line.find(", ");
         if (sp == std::string::npos || comma == std::string::npos) {
            s += line + '\n';
            continue;
         }
         std::string op = line.substr(0, sp);
         bool to_out = line[sp + 1] == 'o' && isdigit((unsigned char)line[sp + 2]);
         if (to_out && (op == "or" || op == "limm"))
            continue;
         s += op + " _" + line.substr(comma) + '\n';
      }
      return s;
   }

   /* every movi starts the program or follows a nop or a movi, and its reader follows it */
   void expect_movi_gaps()
   {
      std::string t = text();
      for (const std::string &h : vertex_movi_hazards(t))
         ADD_FAILURE() << h << "\n" << t;
      unsigned movis = 0;
      for (size_t at = 0, nl; at < t.size(); at = nl + 1) {
         nl = t.find('\n', at);
         std::string line = t.substr(at, nl - at);
         if (line.rfind("movi ", 0) == 0)
            movis++;
      }
      EXPECT_GT(movis, 0u) << t;
   }
};

TEST_F(sgx2_invariance_test, shared_position_words_are_the_same)
{
   program(true);
   std::string with_unrelated = computing_words();
   expect_movi_gaps();
   program(false);
   EXPECT_EQ(computing_words(), with_unrelated);
   expect_movi_gaps();
}

/*
 * A dot's movi at every place of an instruction line, by the number of adds ahead of it: on the
 * tablet the one that ends a line loses its value unless the word before it is held, a plain nop
 * not being enough (a tablet run, 2026-12-19: the vertex invariance cases 0 of 7 there and
 * 7 of 7 anywhere else; pixel dots without the chains wrong there too). compile() checks every
 * program; here the unfixed form must have some to find.
 */
#define LINE_SWEEP_COMPS 4u
#define LINE_SWEEP_ADDS 16u
#define LINE_SWEEP_DOTS 3u

class sgx2_line_end_test : public sgx2_compile_test {
 protected:
   struct line_ends sweep(mesa_shader_stage stage, uint64_t debug)
   {
      const bool vertex = stage == MESA_SHADER_VERTEX;
      struct line_ends n = {};
      for (unsigned adds = 0; adds < LINE_SWEEP_ADDS; adds++) {
         if (compiled)
            sgx_shader_free(&out);
         compiled = false;
         if (vertex)
            start_vertex();
         else
            start_fragment();
         extra_opts.debug = debug;
         nir_def *v = nir_load_var(&b, vertex ? var(nir_var_shader_in, glsl_vec4_type(), "a",
                                                    VERT_ATTRIB_GENERIC0)
                                              : varying("a", LINE_SWEEP_COMPS, VARYING_SLOT_VAR0));
         nir_def *x = nir_channel(&b, v, 0);
         for (unsigned k = 0; k < adds; k++)
            x = nir_fadd(&b, nir_fmul(&b, x, x), nir_channel(&b, v, k % LINE_SWEEP_COMPS));
         nir_def *p = nir_vec4(&b, x, nir_channel(&b, v, 1), nir_channel(&b, v, 2), x);
         for (unsigned k = 0; k < LINE_SWEEP_DOTS; k++) {
            nir_def *d = nir_fdot4(&b, p, v);
            p = nir_vec4(&b, d, nir_frcp(&b, d), x, nir_channel(&b, p, 0));
         }
         if (vertex)
            nir_store_var(&b, var(nir_var_shader_out, glsl_vec4_type(), "gl_Position",
                                  VARYING_SLOT_POS), p, 0xf);
         else
            color(p);
         EXPECT_TRUE(compile()) << out.log;
         const struct line_ends one = line_ends();
         n.writes += one.writes;
         n.unheld += one.unheld;
      }
      return n;
   }
};

TEST_F(sgx2_line_end_test, vertex_movi)
{
   EXPECT_GT(sweep(MESA_SHADER_VERTEX, SGX_DBG_NO_MOVI_GAP).unheld, 0u);
   EXPECT_EQ(sweep(MESA_SHADER_VERTEX, 0).unheld, 0u);
}

TEST_F(sgx2_line_end_test, pixel_movi_without_the_chains)
{
   EXPECT_GT(sweep(MESA_SHADER_FRAGMENT, SGX_DBG_NO_IREGS | SGX_DBG_NO_MOVI_GAP).unheld, 0u);
   EXPECT_EQ(sweep(MESA_SHADER_FRAGMENT, SGX_DBG_NO_IREGS).unheld, 0u);
}

/* sm_jelly's jellyfish.frag (highp), the draw form the tablet runs: the caustics read is computed
 * from vWorld and uCurrentTime (a dependent read), colorMap from vTextureCoord (dependent too,
 * since the PDS's samples and smp do not mix), both clamped in the program. Each texel returns
 * as four F32 registers. The bounds hold the program at its size on 2026-12-18: 67 words and 10
 * temporaries, where the U8 unpack (nodepf32) took 118 and 14 */
#define JELLY_FS_WORDS_MAX 67u
#define JELLY_FS_TEMPS_MAX 10u
/* ... and with each read's coordinate and texel in four temporaries (s2_dep_temps_ok): two more
 * temporaries for four fewer pa (22, not 26), the same window of 36 */
#define JELLY_FS_DEP_TEMPS_MAX 12u
#define JELLY_FS_DEP_PA 22u
#define JELLY_FS_WINDOW_MAX 36u
#define JELLY_DRV_WINDOW_ALIGN_REGS 4u /* the driver asks for the window in fours */
#define JELLY_TIME 1.733f
/* the units' state words as sm_jelly's draws have them (the textures' sizes and addresses aside) */
#define JELLY_T0 0x07fe0090u
#define JELLY_T1 0x4c03f03fu
#define JELLY_T2_CAUSTICS 0x00100000u
#define JELLY_T2_MAP 0x00200000u
#define JELLY_T3 0x00002000u

class sgx2_jelly_test : public sgx2_compile_test {
 protected:
   uint32_t two[SGX_DEP_TEX_UNITS][SGX_DEP_TEX_WORDS] = {
      {JELLY_T0, JELLY_T1, JELLY_T2_CAUSTICS, JELLY_T3},
      {JELLY_T0, JELLY_T1, JELLY_T2_MAP, JELLY_T3},
   };
   uint32_t time_bits = 0;
   bool vary_sum = false; /* the varyings read through linear forms (sgx_vary_sum.c) */
   enum sgx_vary_sum_mode vary_sum_mode = SGX_VARY_SUM_LINEAR;
   unsigned n_vary_sums = 0;

   /* jellyfish.frag: caustics (unit 1) at a coordinate computed from vWorld and the time,
    * colorMap (unit 0) at vTextureCoord */
   bool compile_jellyfish(bool merge)
   {
      const glsl_type *s2d = glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT);
      nir_variable *tc = varying("vTextureCoord", 2, VARYING_SLOT_VAR0);
      nir_variable *world = varying("vWorld", 4, VARYING_SLOT_VAR1);
      nir_variable *diffuse = varying("vDiffuse", 3, VARYING_SLOT_VAR2);
      nir_variable *ambient = varying("vAmbient", 3, VARYING_SLOT_VAR3);
      nir_variable *fresnel = varying("vFresnel", 3, VARYING_SLOT_VAR4);
      nir_variable *time = var(nir_var_uniform, glsl_float_type(), "uCurrentTime", -1);
      nir_variable *s0 = var(nir_var_uniform, s2d, "uSampler", -1);
      nir_variable *s1 = var(nir_var_uniform, s2d, "uSampler1", -1);
      static const float time_value = JELLY_TIME;

      memcpy(&time_bits, &time_value, sizeof(time_bits));
      s1->data.binding = 1;
      extra_opts.tex_bgra = 3;
      extra_opts.dep_state_sa = true;
      extra_opts.uniform_immediates = true;
      extra_opts.uniform_values = &time_bits;
      extra_opts.uniform_dwords = 1;
      extra_opts.dep_tex_mask = 3;
      extra_opts.dep_tex_words = two;
      extra_opts.pds_sample_merge = merge;
      nir_def *w = nir_load_var(&b, world), *t = nir_load_var(&b, time);
      nir_def *cx = nir_fadd(&b, nir_fdiv(&b, nir_channel(&b, w, 0), nir_imm_float(&b, 24.0f)),
                             nir_fdiv(&b, t, nir_imm_float(&b, 20.0f)));
      nir_def *cy = nir_fadd(&b, nir_fdiv(&b, nir_fsub(&b, nir_channel(&b, w, 2), nir_channel(&b, w, 1)),
                                          nir_imm_float(&b, 48.0f)),
                             nir_fdiv(&b, t, nir_imm_float(&b, 40.0f)));
      nir_def *caustics = tex_of(b, s1, nir_vec2(&b, cx, cy));
      nir_def *map = tex_of(b, s0, nir_load_var(&b, tc));
      nir_def *fr = nir_channel(&b, nir_load_var(&b, fresnel), 0);
      nir_def *alpha = nir_fadd_imm(&b, nir_fadd(&b, nir_channel(&b, map, 3),
                                                 nir_fpow(&b, fr, nir_imm_float(&b, 2.0f))), -0.3f);
      nir_def *light = nir_fadd(&b, nir_fadd(&b, nir_load_var(&b, ambient), nir_load_var(&b, diffuse)),
                                nir_trim_vector(&b, caustics, 3));
      nir_def *rgb = nir_fmul(&b, light, nir_trim_vector(&b, map, 3));
      color(nir_vec4(&b, nir_channel(&b, rgb, 0), nir_channel(&b, rgb, 1), nir_channel(&b, rgb, 2),
                      alpha));
      if (vary_sum) {
         struct sgx_vary_sum sums[SGX_MAX_VARY_SUMS];

         n_vary_sums = sgx_nir_fold_varying_sums_ex(b.shader, sums, SGX_MAX_VARY_SUMS, vary_sum_mode);
      }
      return compile();
   }
};

/* (the read's texels in temporaries as this form was written, before dead pa took values:
 * SGX_COMPILER_DEBUG2=nopareuse; jellyfish_fragment_size_dead_pa) */
TEST_F(sgx2_jelly_test, jellyfish_fragment_size)
{
   NO_PA_REUSE();
   ASSERT_TRUE(compile_jellyfish(false)) << out.log;
   std::string s = text();

   EXPECT_EQ(count_of(s, "smp.2d"), 2u) << s;
   EXPECT_EQ(count_of(s, "[h12_15=12]"), 2u) << s;
   EXPECT_EQ(s.find("shr r"), std::string::npos) << s;
   EXPECT_LE(out.n_code, JELLY_FS_WORDS_MAX) << s;
   EXPECT_LE(out.n_temps, JELLY_FS_DEP_TEMPS_MAX) << s;
   EXPECT_EQ(out.n_pa, JELLY_FS_DEP_PA) << s;
   EXPECT_EQ(count_of(s, "smp.2d r"), 2u) << s;
   EXPECT_LE(ALIGN_POT(out.n_temps + out.n_pa, JELLY_DRV_WINDOW_ALIGN_REGS), JELLY_FS_WINDOW_MAX) << s;
}

/* the same with dead primary attributes taking values (s2_pa_reuse_scan): the two reads' texels
 * go where vWorld's iterations were, the window no wider */
TEST_F(sgx2_jelly_test, jellyfish_fragment_size_dead_pa)
{
   ASSERT_TRUE(compile_jellyfish(false)) << out.log;
   std::string s = text();

   EXPECT_EQ(count_of(s, "smp.2d"), 2u) << s;
   EXPECT_EQ(count_of(s, "[h12_15=12]"), 2u) << s;
   EXPECT_LE(out.n_code, JELLY_FS_WORDS_MAX) << s;
   EXPECT_EQ(out.n_pa, JELLY_FS_DEP_PA) << s;
   EXPECT_LE(ALIGN_POT(out.n_temps + out.n_pa, JELLY_DRV_WINDOW_ALIGN_REGS), JELLY_FS_WINDOW_MAX) << s;
}

/* SGX_COMPILER_DEBUG=nodeptemps: the program as it was, its texels in pa */
TEST_F(sgx2_jelly_test, jellyfish_fragment_size_nodeptemps)
{
   extra_opts.debug = SGX_DBG_NO_DEP_TEMPS;
   ASSERT_TRUE(compile_jellyfish(false)) << out.log;
   std::string s = text();

   EXPECT_EQ(count_of(s, "smp.2d r"), 0u) << s;
   EXPECT_LE(out.n_code, JELLY_FS_WORDS_MAX) << s;
   EXPECT_LE(out.n_temps, JELLY_FS_TEMPS_MAX) << s;
}

/* the same with pds_sample_merge: colorMap is the PDS's sample, merged into the last of the
 * other iterations' DOUTIs, its texel F32 in the four pa registers after them; only the caustics
 * read is an smp, its pairs past the texel */
TEST_F(sgx2_jelly_test, jellyfish_fragment_pds_sample)
{
   ASSERT_TRUE(compile_jellyfish(true)) << out.log;
   std::string s = text();
   unsigned regs = 0;

   EXPECT_EQ(count_of(s, "smp.2d"), 1u) << s;
   ASSERT_GE(out.n_iters, 2u);
   ASSERT_LE(out.n_iters, SGX2_PDS_MERGE_ITERS_MAX + 1u);
   for (unsigned k = 0; k + 1 < out.n_iters; k++) {
      EXPECT_FALSE(out.iters[k].sample) << k;
      EXPECT_EQ(out.iters[k].pa, regs) << k;
      EXPECT_EQ(out.iters[k].regs, out.iters[k].comps) << k;
      regs += out.iters[k].regs;
   }
   const struct sgx_iter_info *smp = &out.iters[out.n_iters - 1];

   EXPECT_TRUE(smp->sample);
   EXPECT_EQ(smp->sampler, 0u);
   EXPECT_EQ(smp->pa, regs);
   EXPECT_EQ(smp->regs, SGX_TEXEL_F32_REGS);
   EXPECT_EQ(out.dep_tex_read, 1u << 1) << "the caustics unit's read alone is dependent";
   EXPECT_GE(out.n_pa, regs + SGX_TEXEL_F32_REGS);
   EXPECT_LT(out.n_code, JELLY_FS_WORDS_MAX) << s;
   if (getenv("SGX2_TEST_VERBOSE")) {
      for (unsigned k = 0; k < out.n_iters; k++)
         fprintf(stderr, "iter %u: set %u comps %u pa %u regs %u sample %u\n", k, out.iters[k].set,
                 out.iters[k].comps, out.iters[k].pa, out.iters[k].regs, out.iters[k].sample);
      fprintf(stderr, "%u words, %u temps, %u pa\n%s", out.n_code, out.n_temps, out.n_pa, s.c_str());
   }
}


/* the four plain reads of a benchmark's pixel program (the sum of four texture2D reads at four
 * vec2 varyings): the PDS samples the first, whose coordinate is the first iteration, pa0-1, where
 * the color is written too. The color's pa0 and its later reads keep their names in the merged
 * layout (s2_sample_layout); before, the program failed ("names its coordinate's registers") */
#define FOUR_READS 4u
#define FOUR_READS_SMP (FOUR_READS - 1u)

class sgx2_four_reads_test : public sgx2_jelly_test {
 protected:
   bool compile_four_reads()
   {
      const glsl_type *s2d = glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT);
      static const char *const names[FOUR_READS] = {"v0", "v1", "v2", "v3"};
      static const char *const samplers[FOUR_READS] = {"s0", "s1", "s2", "s3"};
      nir_def *sum = NULL;

      for (unsigned k = 0; k < FOUR_READS; k++) {
         memcpy(four[k], two[1], sizeof(four[k]));
         nir_variable *v = varying(names[k], 2, VARYING_SLOT_VAR0 + k);
         nir_variable *smp = var(nir_var_uniform, s2d, samplers[k], -1);

         smp->data.binding = k;
         nir_def *t = tex_of(b, smp, nir_load_var(&b, v));
         sum = sum ? nir_fadd(&b, sum, t) : t;
      }
      color(sum);
      driver_options();
      extra_opts.tex_bgra = BITFIELD_MASK(FOUR_READS);
      extra_opts.dep_state_sa = true;
      extra_opts.dep_tex_mask = BITFIELD_MASK(FOUR_READS);
      extra_opts.dep_tex_words = four;
      return compile();
   }

   uint32_t four[SGX_DEP_TEX_UNITS][SGX_DEP_TEX_WORDS] = {};
};

TEST_F(sgx2_four_reads_test, merged_first_coordinate)
{
   extra_opts.debug2 = SGX_DBG2_NO_FALLBACK;
   ASSERT_TRUE(compile_four_reads()) << out.log;
   std::string s = text();

   EXPECT_EQ(out.fallback, SGX_FALLBACK_NONE);
   EXPECT_EQ(count_of(s, "smp.2d"), FOUR_READS_SMP) << s;
   ASSERT_GE(out.n_iters, 1u);
   EXPECT_TRUE(out.iters[out.n_iters - 1].sample) << s;
}

/* a program whose merged layout fails (SGX_COMPILER_DEBUG2=failmerged) is made again without the
 * merge: four smp reads, no PDS sample (sgx_compile) */
TEST_F(sgx2_four_reads_test, merge_fallback)
{
   extra_opts.debug2 = SGX_DBG2_FAIL_MERGED;
   ASSERT_TRUE(compile_four_reads()) << out.log;
   std::string s = text();

   EXPECT_EQ(out.fallback, SGX_FALLBACK_NO_MERGE);
   EXPECT_EQ(count_of(s, "smp.2d"), FOUR_READS) << s;
   for (unsigned k = 0; k < out.n_iters; k++)
      EXPECT_FALSE(out.iters[k].sample) << k;
}

/* with SGX_COMPILER_DEBUG2=nofallback the failure stands, as before */
TEST_F(sgx2_four_reads_test, merge_fallback_off)
{
   extra_opts.debug2 = SGX_DBG2_FAIL_MERGED | SGX_DBG2_NO_FALLBACK;
   EXPECT_FALSE(compile_four_reads());
   EXPECT_NE(std::string(out.log ? out.log : "").find("failmerged"), std::string::npos);
}

/* nine vec2 coordinates, each a set of its own (sgx_varying.coord), would take nine sets, past
 * the eight a pixel task iterates: they are packed again two to a set (sgx_pack_varyings) */
#define NINE_COORDS 9u
#define NINE_COORDS_SETS 5u

TEST(sgx2_pack_test, coordinate_sets_past_the_pixel_task)
{
   struct sgx_varyings *vary = (struct sgx_varyings *)calloc(1, sizeof(*vary));

   ASSERT_NE(vary, nullptr);
   vary->n = NINE_COORDS;
   for (unsigned k = 0; k < NINE_COORDS; k++) {
      snprintf(vary->v[k].name, sizeof(vary->v[k].name), "v%u", k);
      vary->v[k].rows = 1;
      vary->v[k].comps = 2;
      vary->v[k].coord = true;
   }
   ASSERT_TRUE(sgx_pack_varyings(vary, true));
   unsigned sets = 0;

   for (unsigned k = 0; k < SGX_MAX_SETS; k++)
      sets += vary->set_comps[k] != 0;
   EXPECT_EQ(sets, NINE_COORDS_SETS);
   EXPECT_LE(sets, SGX2_PIXEL_SETS_MAX);
   free(vary);
}

/* the values the jellyfish program takes from the draw's secondary (sec_sa): the caustics
 * coordinate's two time terms hoisted (time / 20 and time / 40), and the literals the pair
 * classes read from bank 3 */
#define JELLY_HOISTED_VALUES 2u
#define JELLY_TIME_SCALE_X 0.05f
#define JELLY_TIME_SCALE_Y 0.025f
/* 42 words and 10 temps with every literal a limm (2026-12-18); 29 and 8 with the
 * literals and the time terms in sa and the caustics coordinate copied once (s2_coord_vec); 20
 * and 8 with the coordinate written into its pa pair by its own words (nocopypa: 22), the pack's
 * pairs by theirs (nocopylanes: 23) and the clamp left to the texture unit (nodephwclamp: 24) */
#define JELLY_FS_SEC_WORDS_MAX 20u
#define JELLY_FS_SEC_TEMPS_MAX 8u
#define JELLY_FS_SEC_NOCOPYPA_WORDS 22u
#define JELLY_FS_SEC_NOCOPYLANES_WORDS 23u
#define JELLY_FS_SEC_NODEPHWCLAMP_WORDS 24u
#define JELLY_CAUSTICS_UNIT 1u

TEST_F(sgx2_jelly_test, jellyfish_fragment_hoisted)
{
   extra_opts.sec_sa = true;
   extra_opts.hoist_uniforms = true;
   ASSERT_TRUE(compile_jellyfish(true)) << out.log;
   std::string s = text();
   unsigned hoisted = 0, lits = 0;
   float want[JELLY_HOISTED_VALUES] = {JELLY_TIME * JELLY_TIME_SCALE_X,
                                       JELLY_TIME * JELLY_TIME_SCALE_Y};

   ASSERT_LE(out.n_sec_sa + out.n_dep_sa, SGX_SEC_SA_MAX);
   for (unsigned k = 0; k < out.n_sec_sa; k++) {
      /* (no value of the draw's own falls in the dependent read's quad) */
      EXPECT_TRUE(out.sec_sa_reg[k] < out.dep_sa_base ||
                  out.sec_sa_reg[k] >= out.dep_sa_base + out.n_dep_sa) << k;
      if (out.sec_sa_node[k] < 0) {
         lits++;
         continue;
      }
      ASSERT_LT(hoisted, JELLY_HOISTED_VALUES);
      ASSERT_LT((unsigned)out.sec_sa_node[k], out.n_hoist);
      float v;
      memcpy(&v, &out.sec_sa[k], sizeof(v));
      EXPECT_FLOAT_EQ(v, want[hoisted]) << k;
      hoisted++;
   }
   EXPECT_EQ(hoisted, JELLY_HOISTED_VALUES);
   EXPECT_GT(lits, 0u);
   /* the time is no longer read in the program: its value is not in the words */
   EXPECT_EQ(out.uniform_dwords_read, 0u) << s;
   EXPECT_FALSE(out.uniform_folded);
   EXPECT_LE(out.n_code, JELLY_FS_SEC_WORDS_MAX) << s;
   EXPECT_LE(out.n_temps, JELLY_FS_SEC_TEMPS_MAX) << s;
   EXPECT_EQ(count_of(s, "smp.2d"), 1u) << s;
   /* the caustics coordinate is made in its pa pair, and the unit clamps it */
   EXPECT_EQ(s.find("or pa2"), std::string::npos) << s;
   EXPECT_EQ(out.dep_hw_clamp, 1u << JELLY_CAUSTICS_UNIT);

   /* the driver's own evaluation gives the same values for another time */
   static const float other_time = 7.25f;
   uint32_t cb, vals[SGX_HOIST_NODES_MAX];
   memcpy(&cb, &other_time, sizeof(cb));
   ASSERT_TRUE(sgx_hoist_eval(out.hoist, out.n_hoist, &cb, 1, vals));
   hoisted = 0;
   for (unsigned k = 0; k < out.n_sec_sa; k++) {
      if (out.sec_sa_node[k] < 0)
         continue;
      float v;
      memcpy(&v, &vals[out.sec_sa_node[k]], sizeof(v));
      EXPECT_FLOAT_EQ(v, other_time * (hoisted ? JELLY_TIME_SCALE_Y : JELLY_TIME_SCALE_X)) << k;
      hoisted++;
   }
   if (getenv("SGX2_TEST_VERBOSE"))
      fprintf(stderr, "%u words, %u temps, %u pa, %u sec values\n%s", out.n_code, out.n_temps,
              out.n_pa, out.n_sec_sa, s.c_str());
}

/* each of the three changes that took the hoisted program from 29 words to 20, turned off on its
 * own (SGX_COMPILER_DEBUG=nocopypa, nocopylanes, nodephwclamp), gives back its words */
class sgx2_jelly_switch_test : public sgx2_jelly_test {
 protected:
   /* (the pa form, nodeptemps, whose coordinate copies and clamps these switches undo) */
   std::string compile_off(uint64_t debug)
   {
      extra_opts.sec_sa = true;
      extra_opts.hoist_uniforms = true;
      extra_opts.debug = debug | SGX_DBG_NO_DEP_TEMPS;
      /* (the word counts as these switches were measured, before dead pa, the internal
       * registers' vec3 sums and the sample without its nop: nopareuse,nov3iregs,smpnop) */
      extra_opts.debug2 = SGX_DBG2_NO_PA_REUSE | SGX_DBG2_NO_VEC3_IREGS | SGX_DBG2_SMP_NOP |
                          SGX_DBG2_DEP_F32_SCALE;
      EXPECT_TRUE(compile_jellyfish(true)) << out.log;
      std::string s = text();

      EXPECT_LE(out.n_temps, JELLY_FS_SEC_TEMPS_MAX) << s;
      return s;
   }
};

TEST_F(sgx2_jelly_switch_test, nocopypa_copies_the_coordinate)
{
   std::string s = compile_off(SGX_DBG_NO_COPY_PA);

   EXPECT_EQ(out.n_code, JELLY_FS_SEC_NOCOPYPA_WORDS) << s;
   EXPECT_NE(s.find("or pa2"), std::string::npos) << s;
}

TEST_F(sgx2_jelly_switch_test, nocopylanes_copies_the_pack_pairs)
{
   std::string s = compile_off(SGX_DBG_NO_COPY_LANES);

   EXPECT_EQ(out.n_code, JELLY_FS_SEC_NOCOPYLANES_WORDS) << s;
   EXPECT_EQ(s.find("or pa2"), std::string::npos) << s;
}

TEST_F(sgx2_jelly_switch_test, nodephwclamp_clamps_in_the_program)
{
   std::string s = compile_off(SGX_DBG_NO_DEP_HW_CLAMP);

   EXPECT_EQ(out.n_code, JELLY_FS_SEC_NODEPHWCLAMP_WORDS) << s;
   EXPECT_EQ(out.dep_hw_clamp, 0u);
   EXPECT_NE(s.find("fmin"), std::string::npos) << s;
}

/* the same without hoisting (hoist_uniforms off, as SGX_COMPILER_DEBUG=nohoist): the time terms
 * stay in the program (a limm of the time, a multiply), its literals still in sa */
/* the driver's layout for jellyfish (the trim): vWorld.xyz and vFresnel.r share set 0, vDiffuse and
 * vAmbient a set each, vTextureCoord the sample's; three plain DOUTIs of four (16 before), and
 * vFresnel.r, at the odd pa3, read in place by both of its pow's operands (fma's lane select; with
 * SGX_COMPILER_DEBUG2=nofmavy copied into a pair once) */
TEST_F(sgx2_jelly_test, jellyfish_fragment_trimmed)
{
   vary_edit = [](struct sgx_varyings *vary) {
      trim_varying(vary, "vWorld", TRIM_WORLD_COMPS);
      trim_varying(vary, "vFresnel", TRIM_FRESNEL_COMPS);
      ASSERT_TRUE(sgx_pack_varyings(vary, true));
   };
   ASSERT_TRUE(compile_jellyfish(true)) << out.log;
   std::string s = text();
   unsigned plain = 0, regs = 0;

   for (unsigned k = 0; k < out.n_iters; k++)
      if (!out.iters[k].sample) {
         plain++;
         regs += out.iters[k].regs;
      }
   EXPECT_EQ(plain, 3u) << s;
   EXPECT_EQ(regs, 12u) << s;
   EXPECT_EQ(count_of(s, ", pa3, #0"), 0u) << s;
   EXPECT_EQ(count_of(s, "pa2.vy") + count_of(s, "fma r0.y, pa2, pa2,"), 1u) << s;
}

/* SGX_COMPILER_DEBUG2=nofmavy: the copy of pa3, as before */
TEST_F(sgx2_jelly_test, jellyfish_fragment_trimmed_nofmavy)
{
   vary_edit = [](struct sgx_varyings *vary) {
      trim_varying(vary, "vWorld", TRIM_WORLD_COMPS);
      trim_varying(vary, "vFresnel", TRIM_FRESNEL_COMPS);
      ASSERT_TRUE(sgx_pack_varyings(vary, true));
   };
   extra_opts.debug2 = SGX_DBG2_NO_FMA_VY;
   ASSERT_TRUE(compile_jellyfish(true)) << out.log;
   std::string s = text();

   EXPECT_EQ(count_of(s, ", pa3, #0"), 1u) << s;
   EXPECT_EQ(count_of(s, ".vy"), 0u) << s;
}

/* wdfsink: the words that need nothing of the caustics read go between its smp and its wdf; the
 * program keeps its words, and nothing between them reads or writes the read's pa run (the
 * pa form, nodeptemps: a read into temporaries is not sunk) */
TEST_F(sgx2_jelly_test, jellyfish_fragment_wdf_sink)
{
   extra_opts.debug = SGX_DBG_NO_DEP_TEMPS;
   ASSERT_TRUE(compile_jellyfish(true)) << out.log;
   const unsigned words = out.n_code;
   std::string plain = text();
   size_t plain_gap = plain.find("wdf") - plain.find("smp.2d");

   sgx_shader_free(&out);
   compiled = false;
   ralloc_free(b.shader);
   b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, sgx_nir_options(), "test");
   extra_opts = {};
   extra_opts.so_off = TEST_SO_TAIL_OFF;
   extra_opts.debug = SGX_DBG_NO_DEP_TEMPS;
   extra_opts.debug2 = SGX_DBG2_WDF_SINK;
   ASSERT_TRUE(compile_jellyfish(true)) << out.log;
   std::string s = text();
   size_t smp = s.find("smp.2d"), wdf = s.find("wdf");

   EXPECT_EQ(out.n_code, words) << s;
   ASSERT_NE(smp, std::string::npos);
   ASSERT_NE(wdf, std::string::npos);
   EXPECT_GT(wdf - smp, plain_gap) << s;
   /* the read's destination run (its smp's first operand) is not named between them */
   std::string dst = s.substr(smp + strlen("smp.2d "), s.find(',', smp) - smp - strlen("smp.2d "));
   std::string between = s.substr(s.find('\n', smp) + 1, wdf - s.find('\n', smp) - 1);
   unsigned base = (unsigned)atoi(dst.c_str() + strlen("pa"));

   for (unsigned k = 0; k < SGX_TEXEL_F32_REGS; k++)
      EXPECT_EQ(between.find("pa" + std::to_string(base + k) + ","), std::string::npos) << s;
}

TEST_F(sgx2_jelly_test, jellyfish_fragment_nohoist)
{
   extra_opts.sec_sa = true;
   ASSERT_TRUE(compile_jellyfish(true)) << out.log;

   for (unsigned k = 0; k < out.n_sec_sa; k++)
      EXPECT_LT(out.sec_sa_node[k], 0) << k;
   EXPECT_EQ(out.n_hoist, 0u);
   EXPECT_EQ(out.uniform_dwords_read, 1u);
}

/* the jellyfish program as the driver compiles it (sm_jelly's draws, 2026-12-18): the trimmed
 * layout, colorMap the PDS's merged sample, the time terms and literals in the secondary's sa,
 * and the pa0 form allowed (SGX_DEP_PA0's default). The caustics read takes its coordinate and
 * texel in four temporaries (nodeptemps: four pa past the texel), the scale of each byte is
 * written in place, words write the pair of an operand they read for the last time
 * (noinplace), and vFresnel.r is copied once for its square (nopacopycache: once for each
 * operand). Before the word combining it was 22 words, 10 temporaries and 20 pa, a window of 32 */
/* the driver's form with the dependent-read placement (2026-12-19, sgx544-observed.md 3):
 * the texel's sums in dead pa, no nop before the sample; 19 words,
 * 4 temporaries. The internal registers' form (18 words, its five sums four-lane) took longer on
 * the tablet, and s2_cost counts a four-lane word as two (nofourcost: 18 words) */
#define JELLY_DRV_WORDS_MAX 19u
#define JELLY_DRV_IREGS_WORDS 18u
#define JELLY_DRV_TEMPS_MAX 4u
#define JELLY_DRV_PA 16u
#define JELLY_DRV_WINDOW_MAX 20u /* the stock's is about 20; past 24 a dependent read slows */
/* the form before it (SGX_COMPILER_DEBUG2=nopareuse,nov3iregs,smpnop): 20 words, 8 temporaries */
#define JELLY_DRV_BASE_OFF (SGX_DBG2_NO_PA_REUSE | SGX_DBG2_NO_VEC3_IREGS | SGX_DBG2_SMP_NOP | \
                            JELLY_DRV_SCALED)
#define JELLY_DRV_BASE_WORDS_MAX 20u
#define JELLY_DRV_BASE_TEMPS_MAX 8u
#define JELLY_DRV_BASE_WINDOW_MAX 24u
/* nov3iregs,smpnop (dead pa alone): the sums in pa and temporaries, 4 of them, 20 words */
#define JELLY_DRV_PA_REUSE_WORDS 20u
/* nov3iregs (dead pa, no nop): 19 words */
#define JELLY_DRV_NO_NOP_WORDS 19u
#define JELLY_DRV_WDF_NOSCHED "wdf [nosched]"
#define JELLY_DRV_SMP_NOP "nop [nosched]"
/* the caustics read: its coordinate in r0-r1 under its F32 texel, in the texel's bank (slower on the
 * tablet over vWorld's dead pa, s2_emit_dep_tex); with depcoordpa over that pa pair, written by the
 * two masked fmas that read it (each reads one register of the pair, s2_pa_reuse_extent) */
#define JELLY_DRV_SMP "smp.2d r0, r0"
#define JELLY_DRV_SMP_DEP_COORD_PA "smp.2d r0, pa0"
#define JELLY_DRV_NODEPTEMPS_PA 20u
#define JELLY_DRV_FRESNEL_PA ", pa3, #0"
#define JELLY_DRV_FRESNEL_FMA "fma r0.y"
#define JELLY_DRV_FRESNEL_OR_NOSCHED "or pa0, pa3, #0 [skipinv nosched]"
/* the counts above were taken with the caustics' F32 texel scaled by 1/255 in the program; with
 * T3 b31 (normalized, the default since jg2, 2026-12-19) its two scale words go: 17 words in all
 * (16 and the phase word), the stock's 15 and its phase word */
#define JELLY_DRV_SCALED SGX_DBG2_DEP_F32_SCALE
#define JELLY_DRV_UNORM_WORDS 17u
#define JELLY_DRV_SCALE_BITS 0x3b808081u /* 1/255, a literal the secondary writes to sa */
/* the counts above were taken with vFresnel.r (pa3, a pair's second register) copied into a pair
 * for its square; the fma now reads it through its lane select (SGX_COMPILER_DEBUG2=nofmavy
 * gives the copy back): 16 words. The fixture keeps the copy unless a test asks for the select */
#define JELLY_DRV_COPY SGX_DBG2_NO_FMA_VY
#define JELLY_DRV_VY_WORDS 16u
/* with the sum of two varyings alone (novarylin): two adds fewer, vAmbient's four pa gone; the
 * color sums then go before alpha (s2_late_again) and the products take the texel's registers:
 * four temporaries, the window 16. Without the second late order (nolateagain), the products
 * take a pair past the texel's and the window stays 20 */
#define JELLY_DRV_PAIR_SUMS 3u
#define JELLY_DRV_SUM_WORDS 14u
#define JELLY_DRV_SUM_PA 12u
#define JELLY_DRV_SUM_TEMPS 4u
#define JELLY_DRV_SUM_WINDOW 16u
#define JELLY_DRV_SUM_NOLATE_WINDOW 20u
/* with the linear forms: the sums, and the coordinate's x and z - y as one two-component
 * varying (the fsub gone, vWorld's pa four to two): 13 words, 10 pa */
#define JELLY_DRV_LIN_SUMS 5u
#define JELLY_DRV_LIN_WORDS 13u
#define JELLY_DRV_LIN_PA 10u
#define JELLY_DRV_LIN_TEMPS 4u
#define JELLY_DRV_LIN_WINDOW 16u
#define JELLY_DRV_FRESNEL_VY "fma r0.y, pa2, pa2, "

class sgx2_jelly_driver_test : public sgx2_jelly_test {
 protected:
   bool vy = false; /* the fma's lane select, not the copy (JELLY_DRV_COPY) */
   std::string compile_driver_form(uint64_t debug, uint64_t debug2)
   {
      vary_edit = [](struct sgx_varyings *vary) {
         trim_varying(vary, "vWorld", TRIM_WORLD_COMPS);
         trim_varying(vary, "vFresnel", TRIM_FRESNEL_COMPS);
         ASSERT_TRUE(sgx_pack_varyings(vary, true));
      };
      extra_opts.sec_sa = true;
      extra_opts.hoist_uniforms = true;
      extra_opts.dep_pa0 = true;
      extra_opts.debug = debug;
      extra_opts.debug2 = debug2 | (vy ? 0 : JELLY_DRV_COPY);
      EXPECT_TRUE(compile_jellyfish(true)) << out.log;
      std::string s = text();

      if (getenv("SGX2_TEST_VERBOSE"))
         fprintf(stderr, "%u words, %u temps, %u pa\n%s", out.n_code, out.n_temps, out.n_pa,
                 s.c_str());
      return s;
   }
   unsigned window() const
   {
      return ALIGN_POT(out.n_temps + out.n_pa, JELLY_DRV_WINDOW_ALIGN_REGS);
   }
   /* whether 1/255 is among the program's literals in sa */
   bool has_scale_literal() const
   {
      for (unsigned k = 0; k < out.n_sec_sa; k++)
         if (out.sec_sa_node[k] < 0 && out.sec_sa[k] == JELLY_DRV_SCALE_BITS)
            return true;
      return false;
   }
};

TEST_F(sgx2_jelly_driver_test, window_is_20)
{
   std::string s = compile_driver_form(0, 0);

   EXPECT_EQ(count_of(s, JELLY_DRV_SMP), 1u) << s;
   EXPECT_EQ(count_of(s, JELLY_DRV_SMP_NOP), 0u) << s;
   EXPECT_EQ(count_of(s, "r120"), 0u) << s;
   EXPECT_EQ(out.n_pa, JELLY_DRV_PA) << s;
   EXPECT_LE(out.n_temps, JELLY_DRV_TEMPS_MAX) << s;
   EXPECT_LE(out.n_code, JELLY_DRV_WORDS_MAX) << s;
   EXPECT_LE(window(), JELLY_DRV_WINDOW_MAX) << s;
   EXPECT_EQ(count_of(s, JELLY_DRV_FRESNEL_PA), 1u) << s;
   /* the texel normalized by its state (T3 b31): no scale */
   EXPECT_EQ(out.n_code, JELLY_DRV_UNORM_WORDS) << s;
   EXPECT_FALSE(has_scale_literal()) << s;
}

/* depcoordpa: the coordinate words read one register each of vWorld's pa pair, so the coordinate
 * may go over it; the same window and words (slower on the tablet). With nofmalanes as well, each
 * reads the whole pair and the coordinate stays under the texel */
TEST_F(sgx2_jelly_driver_test, depcoordpa_coordinate_over_vworld)
{
   std::string s = compile_driver_form(0, SGX_DBG2_DEP_COORD_PA);

   EXPECT_EQ(count_of(s, JELLY_DRV_SMP_DEP_COORD_PA), 1u) << s;
   EXPECT_EQ(count_of(s, JELLY_DRV_SMP), 0u) << s;
   EXPECT_EQ(out.n_pa, JELLY_DRV_PA) << s;
   EXPECT_EQ(out.n_code, JELLY_DRV_UNORM_WORDS) << s;
   EXPECT_LE(window(), JELLY_DRV_WINDOW_MAX) << s;
}

TEST_F(sgx2_jelly_driver_test, depcoordpa_nofmalanes_coordinate_under_the_texel)
{
   std::string s = compile_driver_form(0, SGX_DBG2_DEP_COORD_PA | SGX_DBG2_NO_FMA_LANES);

   EXPECT_EQ(count_of(s, JELLY_DRV_SMP), 1u) << s;
   EXPECT_EQ(out.n_pa, JELLY_DRV_PA) << s;
   EXPECT_EQ(out.n_code, JELLY_DRV_UNORM_WORDS) << s;
   EXPECT_LE(window(), JELLY_DRV_WINDOW_MAX) << s;
}

/* the default: vFresnel.r's square reads pa3 through the fma's lane select (lane 0's .vy) and the
 * copy goes; the word then moves to the pack's lane 1 (s2_coal_to_lane1), where the vector form
 * reads pa3 itself. One word fewer, the same window */
TEST_F(sgx2_jelly_driver_test, fresnel_square_reads_its_odd_register)
{
   vy = true;
   std::string s = compile_driver_form(0, 0);

   EXPECT_EQ(count_of(s, JELLY_DRV_FRESNEL_PA), 0u) << s;
   EXPECT_EQ(count_of(s, JELLY_DRV_FRESNEL_VY), 1u) << s;
   EXPECT_EQ(out.n_code, JELLY_DRV_VY_WORDS) << s;
   EXPECT_EQ(out.n_pa, JELLY_DRV_PA) << s;
   EXPECT_LE(out.n_temps, JELLY_DRV_TEMPS_MAX) << s;
   EXPECT_LE(window(), JELLY_DRV_WINDOW_MAX) << s;
}

/* vAmbient and vDiffuse are read only as their sum: the vertex program writes it to vDiffuse's
 * slot and the fragment program reads that one varying: two adds and four pa fewer */
TEST_F(sgx2_jelly_driver_test, ambient_and_diffuse_read_as_one_varying)
{
   vy = true;
   vary_sum = true;
   vary_sum_mode = SGX_VARY_SUM_PAIRS;
   std::string s = compile_driver_form(0, 0);

   EXPECT_EQ(n_vary_sums, JELLY_DRV_PAIR_SUMS);
   EXPECT_EQ(out.n_code, JELLY_DRV_SUM_WORDS) << s;
   EXPECT_EQ(out.n_pa, JELLY_DRV_SUM_PA) << s;
   EXPECT_EQ(out.n_temps, JELLY_DRV_SUM_TEMPS) << s;
   EXPECT_LE(window(), JELLY_DRV_SUM_WINDOW) << s;
}

TEST_F(sgx2_jelly_driver_test, ambient_and_diffuse_nolateagain_keeps_window_20)
{
   vy = true;
   vary_sum = true;
   vary_sum_mode = SGX_VARY_SUM_PAIRS;
   std::string s = compile_driver_form(0, SGX_DBG2_NO_LATE_AGAIN);

   EXPECT_EQ(out.n_code, JELLY_DRV_SUM_WORDS) << s;
   EXPECT_EQ(window(), JELLY_DRV_SUM_NOLATE_WINDOW) << s;
}

/* the default: every linear form, the coordinate's too */
TEST_F(sgx2_jelly_driver_test, linear_forms_take_the_coordinate)
{
   vy = true;
   vary_sum = true;
   std::string s = compile_driver_form(0, 0);

   EXPECT_EQ(n_vary_sums, JELLY_DRV_LIN_SUMS);
   EXPECT_EQ(count_of(s, "fsub"), 0u) << s;
   EXPECT_EQ(out.n_code, JELLY_DRV_LIN_WORDS) << s;
   EXPECT_EQ(out.n_pa, JELLY_DRV_LIN_PA) << s;
   EXPECT_EQ(out.n_temps, JELLY_DRV_LIN_TEMPS) << s;
   EXPECT_LE(window(), JELLY_DRV_LIN_WINDOW) << s;
}

/* SGX_COMPILER_DEBUG2=depscale: the texel 0-255 and scaled, the counts as measured before */
TEST_F(sgx2_jelly_driver_test, depscale_scales_the_texel)
{
   std::string s = compile_driver_form(0, JELLY_DRV_SCALED);

   EXPECT_TRUE(has_scale_literal()) << s;
   EXPECT_EQ(out.n_code, JELLY_DRV_WORDS_MAX) << s;
}

/* SGX_COMPILER_DEBUG2=nofourcost: the internal registers' form wins on words: the coordinate in
 * pa0-1 (vWorld's, dead by then), the texel into r0-r3, the sums four-lane in i0-i2 and the
 * wait's h11 (no reschedule) set as the word after it writes an internal register
 * (depcoordpa: the coordinate over vWorld's pa, as this form was written) */
TEST_F(sgx2_jelly_driver_test, nofourcost_takes_the_internal_registers)
{
   std::string s = compile_driver_form(0, SGX_DBG2_NO_FOUR_COST | JELLY_DRV_SCALED | SGX_DBG2_DEP_COORD_PA);

   EXPECT_EQ(count_of(s, "smp.2d r0, pa0"), 1u) << s;
   EXPECT_EQ(count_of(s, JELLY_DRV_SMP_NOP), 0u) << s;
   EXPECT_EQ(count_of(s, JELLY_DRV_WDF_NOSCHED), 1u) << s;
   EXPECT_NE(count_of(s, "r120"), 0u) << s;
   EXPECT_EQ(out.n_code, JELLY_DRV_IREGS_WORDS) << s;
   /* the words over the internal values' lives carry nosched (s2_ireg_nosched): the fma, which
    * has no such bit, moved past the last read of i0 */
   EXPECT_GT(s.find(JELLY_DRV_FRESNEL_FMA), s.rfind("r120")) << s;
   EXPECT_EQ(count_of(s, JELLY_DRV_FRESNEL_OR_NOSCHED), 1u) << s;
   EXPECT_LE(out.n_temps, JELLY_DRV_TEMPS_MAX) << s;
   EXPECT_LE(window(), JELLY_DRV_WINDOW_MAX) << s;
}

/* nofourcost,c03four: the two sums (a run plus an internal register) as class 0x03 words of
 * width 2 and the multiply by the color map (pa12's run times the sum in i0) as one of
 * width 6, all over xyz: no class 0x01 four-lane word left, the same words */
#define JELLY_DRV_C03_MUL "fmul4 r122, pa12."
#define JELLY_DRV_C03_ADD "fadd4 r12"
#define JELLY_DRV_C03_ADDS 2u
#define JELLY_DRV_C03_LANES_XYZ "[h9_10=1 h11=1]"
/* the one class 0x01 four-lane word left: the constant times a run, no internal source */
#define JELLY_DRV_C01_FOUR "h9_11=7"
#define JELLY_DRV_C01_FOURS 1u
TEST_F(sgx2_jelly_driver_test, c03four_sums_and_multiplies_in_class_03_words)
{
   std::string s = compile_driver_form(0, SGX_DBG2_NO_FOUR_COST | SGX_DBG2_C03_FOUR);

   EXPECT_EQ(count_of(s, JELLY_DRV_C03_MUL), 1u) << s;
   EXPECT_EQ(count_of(s, JELLY_DRV_C03_ADD), JELLY_DRV_C03_ADDS) << s;
   EXPECT_EQ(count_of(s, JELLY_DRV_C03_LANES_XYZ), JELLY_DRV_C03_ADDS + 1u) << s;
   EXPECT_EQ(count_of(s, JELLY_DRV_C01_FOUR), JELLY_DRV_C01_FOURS) << s;
   EXPECT_EQ(out.n_code, JELLY_DRV_UNORM_WORDS) << s;
   EXPECT_LE(window(), JELLY_DRV_WINDOW_MAX) << s;
}

/* all three off: the form before, 20 words, 8 temporaries, a window of 24 */
TEST_F(sgx2_jelly_driver_test, base_window_is_24)
{
   std::string s = compile_driver_form(0, JELLY_DRV_BASE_OFF);

   EXPECT_EQ(count_of(s, "smp.2d r"), 1u) << s;
   EXPECT_EQ(count_of(s, JELLY_DRV_SMP_NOP), 1u) << s;
   EXPECT_EQ(count_of(s, JELLY_DRV_WDF_NOSCHED), 0u) << s;
   EXPECT_EQ(out.n_pa, JELLY_DRV_PA) << s;
   EXPECT_LE(out.n_temps, JELLY_DRV_BASE_TEMPS_MAX) << s;
   EXPECT_GT(out.n_temps, JELLY_DRV_TEMPS_MAX) << s;
   EXPECT_LE(out.n_code, JELLY_DRV_BASE_WORDS_MAX) << s;
   EXPECT_LE(window(), JELLY_DRV_BASE_WINDOW_MAX) << s;
}

/* SGX_COMPILER_DEBUG2=nov3iregs,smpnop: dead pa alone, the sums in vWorld's and vDiffuse's pa,
 * 4 temporaries (the window 20) in the same words */
TEST_F(sgx2_jelly_driver_test, nov3iregs_smpnop_is_dead_pa_alone)
{
   std::string s = compile_driver_form(0, SGX_DBG2_NO_VEC3_IREGS | SGX_DBG2_SMP_NOP | JELLY_DRV_SCALED);

   EXPECT_EQ(count_of(s, JELLY_DRV_SMP_NOP), 1u) << s;
   EXPECT_EQ(count_of(s, "r120"), 0u) << s;
   EXPECT_LE(out.n_temps, JELLY_DRV_TEMPS_MAX) << s;
   EXPECT_EQ(out.n_code, JELLY_DRV_PA_REUSE_WORDS) << s;
   EXPECT_LE(window(), JELLY_DRV_WINDOW_MAX) << s;
}

/* SGX_COMPILER_DEBUG2=nov3iregs: the nop before the sample goes, a word fewer */
TEST_F(sgx2_jelly_driver_test, nov3iregs_drops_only_the_nop)
{
   std::string s = compile_driver_form(0, SGX_DBG2_NO_VEC3_IREGS | JELLY_DRV_SCALED);

   EXPECT_EQ(count_of(s, JELLY_DRV_SMP_NOP), 0u) << s;
   EXPECT_EQ(count_of(s, JELLY_DRV_WDF_NOSCHED), 0u) << s;
   EXPECT_EQ(out.n_code, JELLY_DRV_NO_NOP_WORDS) << s;
}

/* SGX_COMPILER_DEBUG=nodeptemps: the read's coordinate and texel in four pa past the texel */
TEST_F(sgx2_jelly_driver_test, nodeptemps_reads_into_pa)
{
   std::string s = compile_driver_form(SGX_DBG_NO_DEP_TEMPS, JELLY_DRV_BASE_OFF);

   EXPECT_EQ(count_of(s, "smp.2d r"), 0u) << s;
   EXPECT_EQ(count_of(s, "smp.2d pa16, pa16"), 1u) << s;
   EXPECT_EQ(out.n_pa, JELLY_DRV_NODEPTEMPS_PA) << s;
   EXPECT_GT(window(), JELLY_DRV_BASE_WINDOW_MAX) << s;
}

/* SGX_COMPILER_DEBUG2=noinplace: no word writes the pair of an operand it reads last, so the
 * program takes more temporaries for the same words */
TEST_F(sgx2_jelly_driver_test, noinplace_takes_more_temporaries)
{
   std::string s = compile_driver_form(0, SGX_DBG2_NO_INPLACE | JELLY_DRV_BASE_OFF);

   EXPECT_GT(out.n_temps, JELLY_DRV_BASE_TEMPS_MAX) << s;
   EXPECT_LE(out.n_code, JELLY_DRV_BASE_WORDS_MAX) << s;
   EXPECT_GT(window(), JELLY_DRV_BASE_WINDOW_MAX) << s;
}

/* SGX_COMPILER_DEBUG2=notexbudget: the scheduler aims for a window of 28 less the iterated pa
 * (16 temporaries here), so it keeps an order whose alpha pair lives across the texel's words */
TEST_F(sgx2_jelly_driver_test, notexbudget_keeps_a_wider_order)
{
   std::string s = compile_driver_form(0, SGX_DBG2_NO_TEX_BUDGET | JELLY_DRV_BASE_OFF);

   EXPECT_GT(out.n_temps, JELLY_DRV_BASE_TEMPS_MAX) << s;
   EXPECT_EQ(out.n_pa, JELLY_DRV_PA) << s;
   EXPECT_GT(window(), JELLY_DRV_BASE_WINDOW_MAX) << s;
}

/* SGX_COMPILER_DEBUG=nopacopycache: vFresnel.r copied for each of its square's operands */
TEST_F(sgx2_jelly_driver_test, nopacopycache_copies_twice)
{
   std::string s = compile_driver_form(SGX_DBG_NO_PA_COPY_CACHE, JELLY_DRV_BASE_OFF);

   EXPECT_EQ(count_of(s, JELLY_DRV_FRESNEL_PA), 2u) << s;
   EXPECT_GT(out.n_code, JELLY_DRV_BASE_WORDS_MAX) << s;
}

/* sm_jelly's gradient.frag (mediump), the background every pixel runs:
 *   gl_FragColor = vec4(mix(color1, color2, uv.x * uv.y), 1.0);
 * the color's red and green are read where the mix leaves them and the alpha byte is set by the
 * move to o0. On 2026-12-18 it was 16 words with the color copied into a vector first (and
 * the constant alpha a lane of the pack), 13 after */
#define GRADIENT_FS_WORDS_MAX 13u
#define GRADIENT_FS_TEMPS_MAX 10u

TEST_F(sgx2_compile_test, gradient_fragment_size)
{
   static const float values[8] = {0.360784314f, 0.584313725f, 1.0f, 0.0f,
                                   0.074509804f, 0.156862745f, 0.619607843f, 0.0f};
   uint32_t bits[8];
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *c1 = var(nir_var_uniform, glsl_vec_type(3), "color1", -1);
   nir_variable *c2 = var(nir_var_uniform, glsl_vec_type(3), "color2", -1);

   memcpy(bits, values, sizeof(bits));
   c2->data.driver_location = 4;
   extra_opts.uniform_immediates = true;
   extra_opts.uniform_values = bits;
   extra_opts.uniform_dwords = 8;
   extra_opts.cheap_color = true;
   nir_def *u = nir_load_var(&b, uv);
   nir_def *f = nir_fmul(&b, nir_channel(&b, u, 0), nir_channel(&b, u, 1));
   nir_def *m = nir_flrp(&b, nir_load_var(&b, c1), nir_load_var(&b, c2), f);
   color(nir_vec4(&b, nir_channel(&b, m, 0), nir_channel(&b, m, 1), nir_channel(&b, m, 2),
                   nir_imm_float(&b, 1.0f)));
   ASSERT_TRUE(compile()) << out.log;
   std::string s = text();

   EXPECT_NE(s.find("or o0, pa0, r"), std::string::npos) << s;
   EXPECT_LE(out.n_code, GRADIENT_FS_WORDS_MAX) << s;
   EXPECT_LE(out.n_temps, GRADIENT_FS_TEMPS_MAX) << s;
}

/* the same with the uniforms in the draw's secondary (sec_sa, hoist_uniforms): the colors are sa
 * values (their difference, color2 - color1, worked out once a draw), no limm loads them.
 * 13 words before (2026-12-18) */
#define GRADIENT_FS_SEC_WORDS_MAX 7u

TEST_F(sgx2_compile_test, gradient_fragment_sec)
{
   static const float values[8] = {0.360784314f, 0.584313725f, 1.0f, 0.0f,
                                   0.074509804f, 0.156862745f, 0.619607843f, 0.0f};
   uint32_t bits[8];
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *c1 = var(nir_var_uniform, glsl_vec_type(3), "color1", -1);
   nir_variable *c2 = var(nir_var_uniform, glsl_vec_type(3), "color2", -1);

   memcpy(bits, values, sizeof(bits));
   c2->data.driver_location = 4;
   extra_opts.uniform_immediates = true;
   extra_opts.uniform_values = bits;
   extra_opts.uniform_dwords = 8;
   extra_opts.cheap_color = true;
   extra_opts.sec_sa = true;
   extra_opts.hoist_uniforms = true;
   nir_def *u = nir_load_var(&b, uv);
   nir_def *f = nir_fmul(&b, nir_channel(&b, u, 0), nir_channel(&b, u, 1));
   nir_def *m = nir_flrp(&b, nir_load_var(&b, c1), nir_load_var(&b, c2), f);
   color(nir_vec4(&b, nir_channel(&b, m, 0), nir_channel(&b, m, 1), nir_channel(&b, m, 2),
                   nir_imm_float(&b, 1.0f)));
   ASSERT_TRUE(compile()) << out.log;
   std::string s = text();

   /* (nor the alpha byte's mask: the or reads it from sa) */
   EXPECT_EQ(s.find("limm"), std::string::npos) << s;
   EXPECT_EQ(out.uniform_dwords_read, 0u) << s;
   EXPECT_GT(out.n_sec_sa, 0u);
   EXPECT_LE(out.n_code, GRADIENT_FS_SEC_WORDS_MAX) << s;
   if (getenv("SGX2_TEST_VERBOSE"))
      fprintf(stderr, "%u words, %u temps, %u pa, %u sec values\n%s", out.n_code, out.n_temps,
              out.n_pa, out.n_sec_sa, s.c_str());
}

#define SQUARE_CHAIN_STEPS 3u
#define SQUARE_CHAIN_ADDEND 0.11f

/* a squaring chain t = t * t + c: one fma a step. A value whose uses are all one instruction's
 * operands is not computed again for each (that doubled at each step: 7 fma for 3 here) */
TEST_F(sgx2_compile_test, square_chain_is_one_fma_a_step)
{
   extra_opts.pair_sa = true;
   nir_variable *x = varying("x", 4, VARYING_SLOT_VAR0);
   nir_def *t = nir_channel(&b, nir_load_var(&b, x), 0);
   for (unsigned k = 0; k < SQUARE_CHAIN_STEPS; k++)
      t = nir_ffma(&b, t, t, nir_imm_float(&b, SQUARE_CHAIN_ADDEND));
   color(nir_vec4(&b, t, nir_imm_float(&b, 0.3f), nir_imm_float(&b, 0.2f),
                   nir_imm_float(&b, 0.6f)));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(count_of(text(), "fma "), SQUARE_CHAIN_STEPS) << text();
}

/*
 * The internal registers' vec4 ops and the register order of their results (s2_plan_layouts).
 * A vec4 whose operands cross pairs is held out of order, and its readers take each component
 * from where the order puts it; the pair words the internal path ends in wrote x, y, z, w in a
 * row whatever the order, so a color's bytes came out shuffled (2026-12-19). Each test follows
 * a color byte back: the pack's select to a register, the srcb lane the word that wrote it
 * reads, the internal register's component.
 */
#define COLOR_COMPS 4u
/* byte k of the BGRA8888 word holds this component */
static const uint8_t COLOR_BYTE_COMP[COLOR_COMPS] = {2, 1, 0, 3};
#define PAIR_REGS 2u
#define SEL_LOW_MASK 1u
#define SEL_HIGH_SHIFT 1u
#define L19_21_LANE2_SHIFT 2u

/* a factor: four values, the lanes in vary_mask read from the varying instead */
struct chain_factor {
   float k[COLOR_COMPS];
   unsigned vary_mask;
};

/* the component of its internal register that lane (0, 1) of a class 0x01 pair word reads */
static unsigned
srcb_component(const struct sgx2_isa_instr *in, unsigned lane)
{
   if (lane == 0)
      return in->unnamed[SGX2_ISA_UNNAMED_C01_L15_17] ^ SGX2_ISA_C01_L15_17_VAL_USUAL;
   const unsigned l19_21 =
      in->unnamed[SGX2_ISA_UNNAMED_C01_L19_21] ^ SGX2_ISA_C01_L19_21_VAL_USUAL;
   return (in->src[1].lane == SGX2_ISA_LANE_XY ? SEL_LOW_MASK : 0) |
          (l19_21 & SEL_LOW_MASK) << SEL_HIGH_SHIFT;
}


/* the internal-register writes of text(), each of which must follow a held word (or start the
 * program). A movi has no such bit: one may come before, unless the write ends a line */
static unsigned
internal_writes_held(const std::string &s)
{
   std::string before;
   unsigned writes = 0, word = 0;
   for (size_t at = 0; at < s.size();) {
      const size_t end = s.find('\n', at);
      const std::string l = s.substr(at, end - at);
      const size_t sp = l.find(' ');
      at = end + 1;
      if (sp != std::string::npos && (l.compare(sp, strlen(" r120"), " r120") == 0 ||
                                      l.compare(sp, strlen(" r122"), " r122") == 0 ||
                                      l.compare(sp, strlen(" r124"), " r124") == 0)) {
         const bool ends_line = word % INSTR_LINE_WORDS == INSTR_LINE_WORDS - 1;
         writes++;
         EXPECT_TRUE(before.empty() || before.find("fa440700") == 0 || line_is_held(before) ||
                     (before.find("movi") == 0 && !ends_line))
            << before << "\n" << l << "\nin\n" << s;
      }
      before = l;
      word++;
   }
   return writes;
}

class sgx2_iregs_order_test : public sgx2_compile_test {
 protected:
   nir_def *factor(const struct chain_factor *f, nir_def *v)
   {
      nir_def *c[COLOR_COMPS];
      for (unsigned k = 0; k < COLOR_COMPS; k++)
         c[k] = f->vary_mask & BITFIELD_BIT(k) ? v : nir_imm_float(&b, f->k[k]);
      return nir_vec(&b, c, COLOR_COMPS);
   }

   /* the product of the factors, left to right, as the color, with the internal registers
    * kept whatever they cost; whether its last pair words read an internal register */
   void product(const std::vector<struct chain_factor> &f)
   {
      extra_opts.debug2 |= SGX_DBG2_IREGS_KEEP;
      nir_def *v = nir_load_var(&b, varying("b", 1, VARYING_SLOT_VAR0));
      nir_def *p = factor(&f[0], v);
      for (unsigned i = 1; i < f.size(); i++)
         p = nir_fmul(&b, p, factor(&f[i], v));
      color(p);
      ASSERT_TRUE(compile()) << out.log;
   }

   /* every color byte comes from its own component; internal: the pack's pairs are written
    * from an internal register (else the program has none to check) */
   void expect_order(bool internal = true)
   {
      const std::string s = text();
      struct sgx2_isa_instr pair[REGISTER_COUNT / PAIR_REGS] = {};
      bool from_i[REGISTER_COUNT / PAIR_REGS] = {};
      unsigned packs = 0;
      size_t at = 0;

      while (at < s.size()) {
         const size_t end = s.find('\n', at);
         const std::string line = s.substr(at, end - at);
         char err[ERR_SIZE] = "";
         struct sgx2_isa_instr in = {};
         at = end + 1;
         ASSERT_TRUE(sgx2_isa_asm_line(line.c_str(), &in, err, sizeof(err))) << line;
         if (in.opc == SGX2_ISA_OPC_PCK) {
            packs++;
            for (unsigned byte = 0; byte < COLOR_COMPS; byte++) {
               const struct sgx2_isa_src *src = &in.src[1 + in.sel[byte] / PAIR_REGS];
               ASSERT_EQ(src->file, SGX2_ISA_FILE_R) << s;
               const unsigned p = src->num / PAIR_REGS;
               EXPECT_EQ(from_i[p], internal) << s;
               if (from_i[p]) {
                  EXPECT_EQ(srcb_component(&pair[p], in.sel[byte] % PAIR_REGS),
                            COLOR_BYTE_COMP[byte])
                     << "byte " << byte << "\n" << s;
               }
            }
         } else if (in.dst.file == SGX2_ISA_FILE_R) {
            const unsigned p = in.dst.num / PAIR_REGS;
            pair[p] = in;
            from_i[p] = (in.opc == SGX2_ISA_OPC_FMUL || in.opc == SGX2_ISA_OPC_FADD) &&
                        line.find(", r12") != std::string::npos;
         }
      }
      EXPECT_EQ(packs, 1u) << s;
   }
};

#define VARY_Z BITFIELD_BIT(2)
#define VARY_W BITFIELD_BIT(3)
#define VARY_ALL BITFIELD_MASK(COLOR_COMPS)
#define ORDER_BASE {{0.1f, 0.2f, 0.4f, 0.8f}, 0}

TEST_F(sgx2_iregs_order_test, three_factors_four_values)
{
   product({ORDER_BASE, {{0.5f, 0.6f, 0.7f}, VARY_W}, {{1.0f, 1.0f, 0, 1.0f}, VARY_Z}});
   expect_order();
}

TEST_F(sgx2_iregs_order_test, three_factors_repeated_value)
{
   product({ORDER_BASE, {{0.5f, 0.6f, 0.6f}, VARY_W}, {{1.0f, 1.0f, 0, 1.0f}, VARY_Z}});
   expect_order();
}

TEST_F(sgx2_iregs_order_test, broadcast_last_factor)
{
   product({ORDER_BASE, {{0.5f, 0.6f, 0.6f}, VARY_W}, {{0}, VARY_ALL}});
   expect_order();
}

TEST_F(sgx2_iregs_order_test, outer_lanes_vary)
{
   product({ORDER_BASE, {{0.5f, 0.6f, 0.7f}, VARY_W}, {{0, 1.0f, 1.0f}, VARY_W | BITFIELD_BIT(0)}});
   expect_order();
}

/* two factors: one op, nothing internal */
TEST_F(sgx2_iregs_order_test, two_factors_repeated_value)
{
   product({ORDER_BASE, {{0.5f, 0.6f, 0.6f}, VARY_W}});
   expect_order(false);
}

TEST_F(sgx2_iregs_order_test, two_factors_four_values)
{
   product({ORDER_BASE, {{0.5f, 0.6f, 0.7f}, VARY_W}});
   expect_order(false);
}

TEST_F(sgx2_iregs_order_test, zeros_first)
{
   product({ORDER_BASE, {{0}, VARY_Z}, {{0.5f, 0.6f, 0.6f}, VARY_W}});
   expect_order();
}

TEST_F(sgx2_iregs_order_test, zeros_last)
{
   product({ORDER_BASE, {{0.5f, 0.6f, 0.6f}, VARY_W}, {{0}, VARY_Z}});
   expect_order();
}

/* four and five factors, the varying in a different lane of each */
TEST_F(sgx2_iregs_order_test, four_factors_differing_lanes)
{
   product({ORDER_BASE, {{0.5f, 0.6f, 0.7f}, VARY_W}, {{0.9f, 1.0f, 0, 1.0f}, VARY_Z},
            {{1.0f, 0, 0.8f, 1.0f}, BITFIELD_BIT(1)}});
   expect_order();
}

TEST_F(sgx2_iregs_order_test, five_factors_differing_lanes)
{
   product({ORDER_BASE, {{0.5f, 0.6f, 0.7f}, VARY_W}, {{0.9f, 1.0f, 0, 1.0f}, VARY_Z},
            {{1.0f, 0, 0.8f, 1.0f}, BITFIELD_BIT(1)},
            {{0, 0.3f, 1.0f, 0.9f}, BITFIELD_BIT(0)}});
   expect_order();
}

/* every mask of varying lanes in the last factor */
TEST_F(sgx2_iregs_order_test, last_factor_any_lanes)
{
   for (unsigned mask = 1; mask <= VARY_ALL; mask++) {
      SCOPED_TRACE(mask);
      start_fragment();
      product({ORDER_BASE, {{0.5f, 0.6f, 0.7f}, VARY_W}, {{1.0f, 0.9f, 0.8f, 1.0f}, mask}});
      expect_order();
   }
}

/*
 * Chains of vec4 ops picked by a seed: fmul, fadd, fsub and ffma over the chain's last value, two
 * varyings and constants, through any swizzle. They only have to compile here; their values are
 * compared, the internal registers kept against none, by tools/usc/tests/iregs/compare.sh.
 */
#define CHAIN_SEEDS 160u
#define CHAIN_OPS_MIN 2u
#define CHAIN_OPS_SPREAD 4u
#define CHAIN_OP_KINDS 4u
/* and the chain's value times the reciprocal of one lane (sgx2_iregs_rcp_chain_test): a scalar word
 * with no nosched bit among the internal values' lives */
#define CHAIN_OP_KINDS_RCP 5u
#define CHAIN_RCP_OPS_MIN 6u
#define CHAIN_RCP_OPS_SPREAD 10u
#define CHAIN_LEAF_KINDS 4u
#define CHAIN_SWIZZLE_KINDS 3u
/* a linear congruential step (the C standard's example rand) */
#define LCG_MUL 1103515245u
#define LCG_ADD 12345u
#define LCG_OUT_SHIFT 16u
#define LCG_OUT_MASK 0x7fffu

class sgx2_iregs_chain_test : public sgx2_compile_test,
                              public ::testing::WithParamInterface<unsigned> {
 protected:
   unsigned state = 0;
   unsigned op_kinds = CHAIN_OP_KINDS;
   unsigned ops_min = CHAIN_OPS_MIN, ops_spread = CHAIN_OPS_SPREAD;

   void chain();

   unsigned pick(unsigned n)
   {
      state = state * LCG_MUL + LCG_ADD;
      return (state >> LCG_OUT_SHIFT & LCG_OUT_MASK) % n;
   }

   /* v as it is (one time in three), or through any swizzle */
   nir_def *swizzled(nir_def *v)
   {
      unsigned swz[COLOR_COMPS];
      if (pick(CHAIN_SWIZZLE_KINDS) == 0)
         return v;
      for (unsigned k = 0; k < COLOR_COMPS; k++)
         swz[k] = pick(COLOR_COMPS);
      return nir_swizzle(&b, v, swz, COLOR_COMPS);
   }

   nir_def *leaf(nir_def *const v[2])
   {
      static const float values[] = {0.0f, 0.25f, 0.5f, 0.75f, 1.0f, -0.5f, 2.0f};
      nir_def *c[COLOR_COMPS];
      const unsigned kind = pick(CHAIN_LEAF_KINDS);
      if (kind < 2)
         return swizzled(v[kind]);
      /* constants, or constants with one lane a varying's */
      for (unsigned k = 0; k < COLOR_COMPS; k++)
         c[k] = nir_imm_float(&b, values[pick(ARRAY_SIZE(values))]);
      if (kind == 2)
         c[pick(COLOR_COMPS)] = nir_channel(&b, v[0], pick(COLOR_COMPS));
      return nir_vec(&b, c, COLOR_COMPS);
   }
};

void sgx2_iregs_chain_test::chain()
{
   state = GetParam();
   extra_opts.debug2 |= SGX_DBG2_IREGS_KEEP;
   nir_def *v[2] = {nir_load_var(&b, varying("a", COLOR_COMPS, VARYING_SLOT_VAR0)),
                    nir_load_var(&b, varying("c", COLOR_COMPS, VARYING_SLOT_VAR1))};
   nir_def *p = v[0];
   const unsigned ops = ops_min + pick(ops_spread);
   for (unsigned i = 0; i < ops; i++) {
      nir_def *x = swizzled(p), *y = leaf(v);
      switch (pick(op_kinds)) {
      case 0: p = nir_fmul(&b, x, y); break;
      case 1: p = nir_fadd(&b, x, y); break;
      case 2: p = nir_fsub(&b, y, x); break;
      case 3: p = pick(2) ? nir_ffma(&b, x, y, leaf(v)) : nir_ffma(&b, y, leaf(v), x); break;
      default: p = nir_fmul(&b, x, nir_frcp(&b, nir_channel(&b, y, pick(COLOR_COMPS)))); break;
      }
   }
   color(p);
   ASSERT_TRUE(compile()) << out.log;
   internal_writes_held(text());
}

TEST_P(sgx2_iregs_chain_test, compiles)
{
   chain();
}

TEST_P(sgx2_iregs_chain_test, compiles_as_the_driver_does)
{
   driver_options();
   chain();
}

INSTANTIATE_TEST_SUITE_P(seeds, sgx2_iregs_chain_test, ::testing::Range(0u, CHAIN_SEEDS));

/* the chains with reciprocals among them, as the driver compiles them: every word over an internal
 * value's life is held (compile()'s deschedule check). A word with no nosched bit that a run of
 * lives meets is moved out of the whole run (s2_ireg_chain) */
class sgx2_iregs_rcp_chain_test : public sgx2_iregs_chain_test {};

TEST_P(sgx2_iregs_rcp_chain_test, held_as_the_driver_compiles_it)
{
   op_kinds = CHAIN_OP_KINDS_RCP;
   ops_min = CHAIN_RCP_OPS_MIN;
   ops_spread = CHAIN_RCP_OPS_SPREAD;
   driver_options();
   chain();
}

INSTANTIATE_TEST_SUITE_P(seeds, sgx2_iregs_rcp_chain_test, ::testing::Range(0u, CHAIN_SEEDS));
/* chains that end in class 0x03 pair words which can write the value in its planned order (of
 * the seeds above, those that end in them keep the value in its own) */
INSTANTIATE_TEST_SUITE_P(fmad_order, sgx2_iregs_chain_test,
                         ::testing::Values(360u, 653u, 693u, 801u, 1359u));

/* vec4(-1.0, 5.25, 1.0, 0.5) * vec4(-1.0, -0.25, -0.25, b) * vec4(0.0, 0.0, b, 0.0), dEQP-GLES2's
 * shaders.random.scalar_conversion.fragment.96, with the driver's options. (By cost
 * the compiler keeps the pair words here: the internal form is forced, as in the tests above.) */
TEST_F(sgx2_iregs_order_test, scalar_conversion_as_the_driver_compiles_it)
{
   const std::vector<struct chain_factor> f = {
      {{-1.0f, 5.25f, 1.0f, 0.5f}, 0}, {{-1.0f, -0.25f, -0.25f}, VARY_W}, {{0}, VARY_Z}};
   driver_options();
   product(f);
   expect_order();
}

/* dEQP-GLES2 shaders.functions.misc.multi_arg_int_fragment as the driver compiles it: the
 * uniform it compares with is specialized, an immediate. Its first internal write followed a
 * pair word without nosched and was the last of an eight-word line: wrong on the tablet */
#define MULTI_ARG_SCALE 1.0025f
#define MULTI_ARG_REF -3
TEST_F(sgx2_iregs_order_test, the_word_before_an_internal_write_is_held)
{
   /* (the absolute values computed at each use: that program has the write at a line's end) */
   extra_opts.debug2 |= SGX_DBG2_IREGS_KEEP | SGX_DBG2_REMAT_ALWAYS;
   driver_options();
   nir_def *v = nir_load_var(&b, varying("v", COLOR_COMPS, VARYING_SLOT_VAR0));
   nir_def *i = nir_f2i32(&b, nir_fmul_imm(&b, v, MULTI_ARG_SCALE));
   nir_def *two = nir_iadd(&b, nir_swizzle(&b, i, SWZ_YXZW, COLOR_COMPS),
                           nir_swizzle(&b, i, SWZ_WZYX, COLOR_COMPS));
   nir_def *sums[2];
   for (unsigned k = 0; k < ARRAY_SIZE(sums); k++) {
      nir_def *x = k ? i : two;
      sums[k] = nir_iadd(&b, nir_iadd(&b, nir_channel(&b, x, 0), nir_channel(&b, x, 1)),
                         nir_iadd(&b, nir_channel(&b, x, 2), nir_channel(&b, x, 3)));
   }
   nir_def *same = nir_b2f32(&b, nir_ieq_imm(&b, nir_isub(&b, sums[1], sums[0]), MULTI_ARG_REF));
   color(nir_vec4(&b, same, same, same, nir_imm_float(&b, 1.0f)));
   ASSERT_TRUE(compile()) << out.log;
   const std::string s = text();
   EXPECT_GT(internal_writes_held(s), 0u) << s;
}

/* does the line read register reg in its source operands (after the first
 * comma; a pair operand names its base register)? */
static bool
line_reads_reg(const std::string &line, unsigned reg)
{
   size_t at = line.find(',');
   if (at == std::string::npos)
      return false;
   for (at++; at < line.size(); at++) {
      if (line[at] != 'r' || at + 1 >= line.size() ||
          !isdigit((unsigned char)line[at + 1]))
         continue;
      char *end;
      unsigned long n = strtoul(line.c_str() + at + 1, &end, 10);
      if (n == reg)
         return true;
      at = (size_t)(end - line.c_str()) - 1;
   }
   return false;
}

/* dEQP dynamic loop subscript write: tmp[i] = coords.x in a loop with a
 * uniform bound, coords rotating each trip. A loop-carried value read before
 * it is written must live across the back branch, so no constant inside the
 * loop may overwrite its register; and the in-place swizzled multiply must
 * copy the source component it overwrites aside before writing that pair. */
TEST_F(sgx2_compile_test, dynamic_loop_vector_write)
{
   nir_variable *vc = varying("v_coords", 4, VARYING_SLOT_VAR0);
   nir_variable *ui_four = var(nir_var_uniform, glsl_int_type(), "ui_four", -1);
   nir_variable *coords = nir_local_variable_create(b.impl, glsl_vec4_type(), "coords");
   nir_variable *tmp = nir_local_variable_create(b.impl, glsl_vec4_type(), "tmp");
   nir_variable *i = nir_local_variable_create(b.impl, glsl_int_type(), "i");
   nir_variable *res = nir_local_variable_create(b.impl, glsl_float_type(), "res");
   nir_store_var(&b, coords, nir_load_var(&b, vc), 0xf);
   nir_store_var(&b, i, nir_imm_int(&b, 0), 1);
   nir_push_loop(&b);
   nir_def *n = nir_load_var(&b, i);
   nir_push_if(&b, nir_ige(&b, n, nir_load_var(&b, ui_four)));
   nir_jump(&b, nir_jump_break);
   nir_pop_if(&b, NULL);
   nir_def *c = nir_load_var(&b, coords);
   nir_def *ins = nir_vector_insert(&b, nir_load_var(&b, tmp), nir_channel(&b, c, 0), n);
   nir_store_var(&b, tmp, ins, 0xf);
   nir_store_var(&b, coords, nir_fmul(&b, nir_swizzle(&b, c, SWZ_YZWX, 4),
                                      nir_imm_float(&b, 0.5f)), 0xf);
   nir_store_var(&b, i, nir_iadd_imm(&b, n, 1), 1);
   nir_pop_loop(&b, NULL);
   nir_def *t = nir_load_var(&b, tmp);
   nir_def *r = nir_imm_float(&b, 0.0f);
   for (unsigned k = 0; k < 4; k++)
      r = nir_fadd(&b, r, nir_channel(&b, t, k));
   nir_store_var(&b, res, r, 1);
   nir_def *rr = nir_load_var(&b, res);
   color(nir_vec4(&b, rr, rr, rr, nir_imm_float(&b, 1.0f)));
   ASSERT_TRUE(compile()) << out.log;

   std::string txt = text();
   std::vector<std::string> lines = text_lines(txt);
   int br = -1, off = 0;
   for (unsigned k = 0; k < lines.size(); k++)
      if (sscanf(lines[k].c_str(), "br #%d", &off) == 1 && off < 0) {
         br = (int)k;
         break;
      }
   ASSERT_GE(br, 0) << txt;
   int head = br + 1 + off;
   ASSERT_GE(head, 0) << txt;
   ASSERT_LT(head, br) << txt;

   /* no constant inside the loop overwrites the loop-carried tmp register
    * pair that the select chain's fma writes */
   bool tmp_reg[REGISTER_COUNT] = {0}, limm_reg[REGISTER_COUNT] = {0};
   for (int k = head; k <= br; k++) {
      unsigned d;
      if (sscanf(lines[k].c_str(), "fma r%u", &d) == 1 && d < REGISTER_COUNT) {
         tmp_reg[d] = true;
         if (d + 1 < REGISTER_COUNT)
            tmp_reg[d + 1] = true;
      }
      if (sscanf(lines[k].c_str(), "limm r%u", &d) == 1 && d < REGISTER_COUNT)
         limm_reg[d] = true;
   }
   bool overlap = false;
   for (unsigned k = 0; k < REGISTER_COUNT; k++)
      overlap |= tmp_reg[k] && limm_reg[k];
   EXPECT_FALSE(overlap) << txt;

   /* the coords registers are the pa copies before the loop; the first
    * multiply writing one of them in the loop is the rotate, and no later
    * instruction in the loop body may read the pair it has just written */
   bool coords_reg[REGISTER_COUNT] = {0};
   bool any_coords = false;
   for (int k = 0; k < head; k++) {
      unsigned d, p;
      if (sscanf(lines[k].c_str(), "or r%u, pa%u, #0", &d, &p) == 2 &&
          d < REGISTER_COUNT) {
         coords_reg[d] = true;
         any_coords = true;
      }
   }
   ASSERT_TRUE(any_coords) << txt;
   unsigned rot = 0;
   int rot_at = -1;
   for (int k = head; k <= br; k++) {
      unsigned d;
      if (sscanf(lines[k].c_str(), "fmul r%u,", &d) == 1 && d < REGISTER_COUNT &&
          coords_reg[d]) {
         rot = d;
         rot_at = k;
         break;
      }
   }
   ASSERT_GE(rot_at, 0) << txt;
   bool hazard = false;
   for (int k = rot_at + 1; k <= br; k++)
      hazard |= line_reads_reg(lines[k], rot) || line_reads_reg(lines[k], rot + 1);
   EXPECT_FALSE(hazard) << txt;
}

/* in the body of a program's one loop (past its break, up to the branch back) no word reads r0, the
 * x of the vector the loop carries, once a word has written it */
static void
expect_x_not_read_after_write(const std::string &t)
{
   size_t at = t.find("(p0) br"), end = t.find("br #-");
   ASSERT_NE(at, std::string::npos) << t;
   ASSERT_NE(end, std::string::npos) << t;
   bool written = false;
   for (at = t.find('\n', at) + 1; at < end; at = t.find('\n', at) + 1) {
      const std::string line = t.substr(at, t.find('\n', at) - at);
      const size_t sp = line.find(' '), comma = line.find(',');
      if (sp == std::string::npos || comma == std::string::npos)
         continue;
      const std::string srcs = line.substr(comma + 1) + " ";
      for (size_t r = srcs.find(" r0"); r != std::string::npos; r = srcs.find(" r0", r + 1))
         EXPECT_FALSE(written && !isdigit((unsigned char)srcs[r + 3]))
            << "r0 read after the body wrote it: " << line << "\n" << t;
      if (line.substr(sp + 1, 2) == "r0" && !isdigit((unsigned char)line[sp + 3]))
         written = true;
   }
   EXPECT_TRUE(written) << "c is not in r0\n" << t;
}

/*
 * c = op(c.yzwx) in a loop NIR could not unroll, for each kind of word the selection makes a vector
 * of: the pair arithmetic, the multiply-add, the one-channel functions and floor. c stays in the
 * register the loop carries, so the channel a word wrote must not be read by a later one
 * (s2_alu_reads_own_reg). The check: in the loop's body no word reads r0 (c.x) once a word has
 * written it. (The counter runs to y.x trips, so usse_sim.py can run one or more of them.)
 */
#define ROTATE_LOOP_TEST(NAME, SWIZZLE, VALUE)                                                     \
   TEST_F(sgx2_compile_test, loop_register_rotated_by_##NAME)                                      \
   {                                                                                               \
      nir_variable *x = varying("x", 4, VARYING_SLOT_VAR0);                                        \
      nir_variable *y = varying("y", 4, VARYING_SLOT_VAR1);                                        \
      nir_variable *cv = nir_local_variable_create(b.impl, glsl_vec4_type(), "c");                 \
      nir_variable *iv = nir_local_variable_create(b.impl, glsl_float_type(), "i");                \
      nir_def *vx = nir_load_var(&b, x), *vy = nir_load_var(&b, y);                                \
      nir_store_var(&b, cv, vx, 0xf);                                                              \
      nir_store_var(&b, iv, nir_imm_float(&b, 0.0f), 1);                                           \
      nir_push_loop(&b);                                                                           \
      nir_def *i = nir_load_var(&b, iv);                                                           \
      nir_push_if(&b, nir_fge(&b, i, nir_channel(&b, vy, 0)));                                     \
      nir_jump(&b, nir_jump_break);                                                                \
      nir_pop_if(&b, NULL);                                                                        \
      static const unsigned rotate[] = SWIZZLE;                                                    \
      nir_def *c = nir_load_var(&b, cv);                                                           \
      nir_def *r = nir_swizzle(&b, c, rotate, 4);                                                  \
      nir_def *k = nir_channel(&b, vy, 1), *m = nir_channel(&b, vy, 2);                            \
      (void)k, (void)m, (void)c;                                                                   \
      nir_store_var(&b, cv, VALUE, 0xf);                                                           \
      nir_store_var(&b, iv, nir_fadd_imm(&b, i, 1.0), 1);                                          \
      nir_pop_loop(&b, NULL);                                                                      \
      color(nir_load_var(&b, cv));                                                                \
      ASSERT_TRUE(compile()) << out.log;                                                           \
      expect_x_not_read_after_write(text());                                                       \
   }

#define YZWX {1, 2, 3, 0}
#define WXYZ {3, 0, 1, 2}
#define YXWZ {1, 0, 3, 2}
ROTATE_LOOP_TEST(add, YZWX, nir_fadd(&b, r, k))
ROTATE_LOOP_TEST(sub, YZWX, nir_fsub(&b, k, r))
ROTATE_LOOP_TEST(min, YZWX, nir_fmin(&b, r, k))
ROTATE_LOOP_TEST(max, YZWX, nir_fmax(&b, r, k))
ROTATE_LOOP_TEST(multiply_add, YZWX, nir_ffma(&b, r, nir_replicate(&b, k, 4), nir_replicate(&b, m, 4)))
ROTATE_LOOP_TEST(addend, YZWX, nir_ffma(&b, nir_replicate(&b, k, 4), nir_replicate(&b, m, 4), r))
ROTATE_LOOP_TEST(reciprocal, YZWX, nir_frcp(&b, r))
ROTATE_LOOP_TEST(reciprocal_in_pair, YXWZ, nir_frcp(&b, r))
ROTATE_LOOP_TEST(exponent, WXYZ, nir_fexp2(&b, nir_fneg(&b, r)))
ROTATE_LOOP_TEST(floor, YZWX, nir_ffloor(&b, r))
ROTATE_LOOP_TEST(fraction, YZWX, nir_ffract(&b, r))
ROTATE_LOOP_TEST(itself_and_itself, YZWX, nir_fmul(&b, r, c))
#undef ROTATE_LOOP_TEST
#undef YZWX
#undef WXYZ
#undef YXWZ

/*
 * c = k - c.yzwx in a loop: the second pair's word reads c.w in lane 0 and c.x in lane 1. Folded
 * with the copies that put its value in c, it would write c.w in lane 1 while lane 0 reads it, a
 * form not measured (s2_coal_lane_clash): the copies into r2 and r3 stay. coalcrosslane folds it
 */
static nir_def *
rotated_difference(nir_builder *b, nir_def *vx, nir_def *vy)
{
   nir_variable *cv = nir_local_variable_create(b->impl, glsl_vec4_type(), "c");
   nir_variable *iv = nir_local_variable_create(b->impl, glsl_float_type(), "i");
   static const unsigned yzwx[] = {1, 2, 3, 0};
   nir_store_var(b, cv, vx, 0xf);
   nir_store_var(b, iv, nir_imm_float(b, 0.0f), 1);
   nir_push_loop(b);
   nir_def *i = nir_load_var(b, iv);
   nir_push_if(b, nir_fge(b, i, nir_channel(b, vy, 0)));
   nir_jump(b, nir_jump_break);
   nir_pop_if(b, NULL);
   nir_store_var(b, cv, nir_fsub(b, nir_channel(b, vy, 1), nir_swizzle(b, nir_load_var(b, cv), yzwx, 4)),
                 0xf);
   nir_store_var(b, iv, nir_fadd_imm(b, i, 1.0), 1);
   nir_pop_loop(b, NULL);
   return nir_load_var(b, cv);
}

TEST_F(sgx2_compile_test, fold_keeps_a_lane_from_the_register_the_other_writes)
{
   nir_variable *x = varying("x", 4, VARYING_SLOT_VAR0);
   nir_variable *y = varying("y", 4, VARYING_SLOT_VAR1);
   color(rotated_difference(&b, nir_load_var(&b, x), nir_load_var(&b, y)));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_EQ(text().find("fsub r2, "), std::string::npos) << text();
}

TEST_F(sgx2_compile_test, fold_across_lanes_when_asked)
{
   extra_opts.debug2 |= SGX_DBG2_COAL_CROSS_LANE;
   nir_variable *x = varying("x", 4, VARYING_SLOT_VAR0);
   nir_variable *y = varying("y", 4, VARYING_SLOT_VAR1);
   color(rotated_difference(&b, nir_load_var(&b, x), nir_load_var(&b, y)));
   ASSERT_TRUE(compile()) << out.log;
   EXPECT_NE(text().find("fsub r2, "), std::string::npos) << text();
}
#define NW_ARRAY_COORDS     3u
#define NW_ARRAY_LAYER      2u
#define NW_ARRAY_FULL_READS 2u

TEST_F(sgx2_compile_test, npot_wrap_array_keeps_layer)
{
   start_fragment();
   driver_options();
   struct sgx_npot_wrap nw = {};
   nw.axes = SGX_NPOT_WRAP_S_FLAG;
   nw.form = SGX_NPOT_WRAP_FORM_FULL;
   nw.mip = SGX_NPOT_WRAP_MIP_NONE;
   nw.mag_linear = true;
   nw.min_linear = true;
   nw.size[0] = 63;
   nw.size[1] = 57;
   nw.lod[1] = NW_MIN_LOD;
   nw.lod[2] = NW_MAX_LOD;
   nir_def *v = nir_load_var(&b, varying("v", NW_ARRAY_COORDS, VARYING_SLOT_VAR0));
   nir_tex_instr *tex = nir_tex_instr_create(b.shader, 1);

   tex->op = nir_texop_tex;
   tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
   tex->is_array = true;
   tex->coord_components = NW_ARRAY_COORDS;
   tex->dest_type = nir_type_float32;
   tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, v);
   nir_def_init(&tex->instr, &tex->def, 4, 32);
   nir_builder_instr_insert(&b, &tex->instr);
   color(&tex->def);
   nir_divergence_analysis(b.shader);
   ASSERT_TRUE(sgx_lower_npot_wrap(b.shader, &nw, 1));

   const nir_scalar layer = nir_scalar_chase_movs(nir_get_scalar(v, NW_ARRAY_LAYER));
   unsigned reads = 0;

   nir_foreach_block (block, nir_shader_get_entrypoint(b.shader)) {
      nir_foreach_instr (instr, block) {
         if (instr->type != nir_instr_type_tex)
            continue;
         nir_tex_instr *t = nir_instr_as_tex(instr);
         const int ci = nir_tex_instr_src_index(t, nir_tex_src_coord);

         ASSERT_GE(ci, 0);
         EXPECT_TRUE(t->is_array);
         EXPECT_EQ(t->coord_components, NW_ARRAY_COORDS);
         nir_def *c = t->src[ci].src.ssa;
         ASSERT_EQ(c->num_components, NW_ARRAY_COORDS);
         const nir_scalar got = nir_scalar_chase_movs(nir_get_scalar(c, NW_ARRAY_LAYER));
         EXPECT_TRUE(got.def == layer.def && got.comp == layer.comp) << "read " << reads;
         reads++;
      }
   }
   EXPECT_EQ(reads, NW_ARRAY_FULL_READS);
}

/* ... and a read marked SGX_TEX_NO_MIP_LINEAR: its unit's own words, with T0's LINEAR mip filter
 * cleared, in temporaries (the level its LOD rounds to alone: the driver's seamless cube levels) */
TEST_F(sgx2_compile_test, texture_dependent_read_without_linear_mip_clears_its_t0_bit)
{
   nir_variable *uv = varying("uv", 2, VARYING_SLOT_VAR0);
   nir_variable *smp = var(nir_var_uniform,
      glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);
   static const uint32_t words[SGX_DEP_TEX_UNITS][SGX_DEP_TEX_WORDS] = {
      {0x000e0e00, 0xcc03f03f, 0x3e007000, 0x3e000000},
   };
   const uint32_t t0 = words[0][0] & ~SGX_T0_MIP_LINEAR_FLAG;

   extra_opts.debug2 = SGX_DBG2_NO_DEP_HW_WRAP;
   extra_opts.dep_tex_mask = 1;
   extra_opts.dep_tex_words = words;
   nir_def *c = nir_fadd_imm(&b, nir_fmul_imm(&b, nir_load_var(&b, uv), 2.0), -0.5);
   nir_def *texel = tex_of(b, smp, c);
   nir_instr_as_tex(nir_def_instr(texel))->backend_flags |= SGX_TEX_NO_MIP_LINEAR;
   color(texel);
   ASSERT_TRUE(compile()) << out.log;
   std::string t = text();

   ASSERT_NE(words[0][0], t0);
   EXPECT_EQ(t.find(", #" + std::to_string(words[0][0]) + "\n"), std::string::npos) << t;
   EXPECT_TRUE(std::regex_search(t, std::regex("limm r[0-9]+, #" + std::to_string(t0) + "\n"))) << t;
   EXPECT_EQ(out.dep_tex_read, 1u);
}

/* ... its level of detail as the program gives it, whatever the filters: OpenGL ES 2.0's
 * magnification up to 0.5 is the driver's, in an ES 2.0 context only (sgx_program.c
 * lower_es2_mag), so the compiler adds no cut of its own */
TEST_F(sgx2_compile_test, texture_vertex_read_level_is_the_programs)
{
   static const struct {
      uint32_t t0;
      bool lod, switches;
   } cases[] = {
      {0x07f81000, true, false},  /* mag LINEAR, min nearest, mipmaps */
      {0x07f81200, true, false},  /* ... and LINEAR between levels */
      {0x07f81400, true, false},  /* min LINEAR too */
      {0x07f80000, true, false},  /* neither */
      {0x07fe1000, true, false},  /* no mipmaps */
      {0x07f81000, false, false}, /* texture2D: level 0 */
   };

   for (const auto &k : cases) {
      uint32_t words[SGX_DEP_TEX_UNITS][SGX_DEP_TEX_WORDS] = {
         {k.t0, 0xcc03f03f, 0x3e007000, 0x3e000000},
      };

      start_fragment(); /* (frees the last) */
      start_vertex();
      nir_variable *in = var(nir_var_shader_in, glsl_vec4_type(), "a", VERT_ATTRIB_GENERIC0);
      nir_variable *pos = var(nir_var_shader_out, glsl_vec4_type(), "gl_Position", VARYING_SLOT_POS);
      nir_variable *smp = var(nir_var_uniform,
         glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), "t", -1);
      nir_def *a = nir_load_var(&b, in);
      nir_def *texel = tex_of(b, smp, nir_trim_vector(&b, a, 2),
                              k.lod ? nir_channel(&b, a, 3) : nullptr);

      extra_opts.dep_tex_mask = 1;
      extra_opts.dep_tex_words = words;
      nir_store_var(&b, pos, nir_fadd(&b, a, texel), 0xf);
      ASSERT_TRUE(compile()) << out.log;
      std::string t = text();

      EXPECT_EQ(t.find("asr ") != std::string::npos, k.switches) << std::hex << k.t0 << "\n" << t;
   }
}


