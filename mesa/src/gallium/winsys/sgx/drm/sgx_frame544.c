/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * SGX544 frames: the TA stage and the 3D stage (sgx_frame544.h), and the
 * pure builders of every word the 3D stage writes. Each builder makes the
 * words the reference client (drm/tests/powervr_sgx_blit.c) makes for the
 * 3D-only render that writes a 64x64 target on the tablet
 * (docs/porting/cores/sgx544-a31.md);
 * sgx_frame544_test.c holds them to it word for word.
 */
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "util/bitscan.h"
#include "util/log.h"
#include "util/simple_mtx.h"

#include "sgx_core.h"
#include "sgx_frame544.h"

/* ------------------------------------------------------------ addresses */

uint32_t
sgx544_req_base(uint32_t bg_block_va)
{
   return bg_block_va - bg_block_va % SGX544_REQ_BASE_ALIGN_BYTES;
}

uint32_t
sgx544_pds_state_word(uint32_t pds_va)
{
   return FIELD_PREP(SGX544_PDS_STATE_ADDR_MASK, pds_va / SGX544_PDS_STATE_ADDR_UNIT_BYTES);
}

uint32_t
sgx544_pds_primary_word(uint32_t pds_va)
{
   return sgx544_pds_state_word(pds_va) |
          FIELD_PREP(SGX544_PDS_STATE_ROWS_MASK, SGX544_PDS_STATE_ROWS_VAL_PRIMARY);
}

static uint32_t
f32_bits(float f)
{
   uint32_t u;

   memcpy(&u, &f, sizeof(u));
   return u;
}

/* -------------------------------------------------------- pixel control */

/*
 * The bits below the window field by window (SGX544_PCTL_B22_24_MASK and
 * SGX544_PCTL_B13_16_MASK), for a task with one DOUTI: the first row whose
 * regs reach the window. Rows at 24, 40, 56 and 72 are the stock's words; the
 * windows to 20 keep the word our renders ran with. The rest (provisional) take
 * the nearest captured window's bits, the larger one's on a tie, until a run or
 * a capture settles them.
 */
static const struct sgx544_pctl_window_row {
   uint8_t regs;
   uint8_t b22_24;
   uint8_t b13_16;
   bool provisional;
} sgx544_pctl_window_rows[] = {
   {20, SGX544_PCTL_B22_24_VAL_SMALL, SGX544_PCTL_B13_16_VAL_W24, false},
   {24, SGX544_PCTL_B22_24_VAL_W24, SGX544_PCTL_B13_16_VAL_W24, false},
   {28, SGX544_PCTL_B22_24_VAL_W24, SGX544_PCTL_B13_16_VAL_W24, true},  /* 24's */
   {36, SGX544_PCTL_B22_24_VAL_W40, SGX544_PCTL_B13_16_VAL_W40, true},  /* 40's (32 a tie) */
   {40, SGX544_PCTL_B22_24_VAL_W40, SGX544_PCTL_B13_16_VAL_W40, false},
   {44, SGX544_PCTL_B22_24_VAL_W40, SGX544_PCTL_B13_16_VAL_W40, true},  /* 40's */
   {52, SGX544_PCTL_B22_24_VAL_W56, SGX544_PCTL_B13_16_VAL_W56, true},  /* 56's (48 a tie) */
   {56, SGX544_PCTL_B22_24_VAL_W56, SGX544_PCTL_B13_16_VAL_W56, false},
   {68, SGX544_PCTL_B22_24_VAL_W56, SGX544_PCTL_B13_16_VAL_W56, true},  /* 56's or 72's, alike */
   {72, SGX544_PCTL_B22_24_VAL_W56, SGX544_PCTL_B13_16_VAL_W56, false},
   {SGX544_PCTL_WINDOW_UNITS_MAX * SGX544_PCTL_WINDOW_REGS_PER_UNIT,
    SGX544_PCTL_B22_24_VAL_W56, SGX544_PCTL_B13_16_VAL_W56, true},        /* 72's */
};

static const struct sgx544_pctl_window_row *
sgx544_pctl_window_row(unsigned units)
{
   unsigned regs = units * SGX544_PCTL_WINDOW_REGS_PER_UNIT;

   for (unsigned i = 0; i < ARRAY_SIZE(sgx544_pctl_window_rows); i++)
      if (regs <= sgx544_pctl_window_rows[i].regs)
         return &sgx544_pctl_window_rows[i];
   return NULL;
}

bool
sgx544_pctl_window_provisional(unsigned temps, unsigned pa_regs, unsigned n_iters)
{
   unsigned units = (temps + MAX2(pa_regs, SGX544_PIXEL_TASK_PA_REGS) +
                     SGX544_PCTL_WINDOW_REGS_PER_UNIT - 1) / SGX544_PCTL_WINDOW_REGS_PER_UNIT;
   const struct sgx544_pctl_window_row *row = sgx544_pctl_window_row(units);

   if (n_iters > 1)
      return units * SGX544_PCTL_WINDOW_REGS_PER_UNIT > SGX544_PCTL_TWO_ITERS_WINDOW_REGS;
   return row && row->provisional;
}

/* the word for a window of units fours with n_iters DOUTIs, or 0 past the field */
static uint32_t
sgx544_pctl_word(unsigned units, unsigned n_iters)
{
   const struct sgx544_pctl_window_row *row = sgx544_pctl_window_row(units);
   unsigned b22_24, b13_16;

   if (units > SGX544_PCTL_WINDOW_UNITS_MAX || !row)
      return 0;
   b22_24 = row->b22_24;
   b13_16 = row->b13_16;
   bool two_iters_small = n_iters > 1 &&
                          units * SGX544_PCTL_WINDOW_REGS_PER_UNIT <= SGX544_PCTL_TWO_ITERS_WINDOW_REGS;

   /* two DOUTIs to 28: the small windows' two-DOUTI word (b22 b24, the word that ran), with
    * b25 to the stock's window of 8 only (SGX544_PCTL_B25_WINDOW_REGS_MAX); past 28 the
    * window's own bits and no b25 (with it, two DOUTIs hung at 40-56) */
   if (two_iters_small) {
      b22_24 = SGX544_PCTL_B22_24_VAL_TWO_ITERS;
      b13_16 = SGX544_PCTL_B13_16_VAL_W24;
   }
   bool b25 = two_iters_small &&
              units * SGX544_PCTL_WINDOW_REGS_PER_UNIT <= SGX544_PCTL_B25_WINDOW_REGS_MAX;

   return FIELD_PREP(SGX544_PCTL_WINDOW_MASK, units) |
          FIELD_PREP(SGX544_PCTL_B22_24_MASK, b22_24) |
          FIELD_PREP(SGX544_PCTL_B13_16_MASK, b13_16) |
          (b25 ? SGX544_PCTL_B25_FLAG : 0);
}

bool
sgx544_pctl_window(uint32_t word1, unsigned temps, uint32_t *out)
{
   unsigned units = (temps + SGX544_PIXEL_TASK_PA_REGS + SGX544_PCTL_WINDOW_REGS_PER_UNIT - 1) /
                    SGX544_PCTL_WINDOW_REGS_PER_UNIT;

   if (units > SGX544_PCTL_WINDOW_UNITS_MAX)
      return false;
   *out = (word1 & ~SGX544_PCTL_WINDOW_MASK) | FIELD_PREP(SGX544_PCTL_WINDOW_MASK, units);
   return true;
}

bool
sgx544_pctl(unsigned temps, uint32_t *out)
{
   return sgx544_pctl_iterated(temps, 0, 1, out);
}

bool
sgx544_pctl_iterated(unsigned temps, unsigned pa_regs, unsigned n_iters, uint32_t *out)
{
   unsigned units = (temps + MAX2(pa_regs, SGX544_PIXEL_TASK_PA_REGS) +
                     SGX544_PCTL_WINDOW_REGS_PER_UNIT - 1) / SGX544_PCTL_WINDOW_REGS_PER_UNIT;
   uint32_t word = sgx544_pctl_word(units, n_iters);

   if (!word)
      return false;
   *out = word;
   return true;
}

/* ------------------------------------------------------------------ PDS */

static uint32_t
pds_movs(unsigned src1_row, unsigned src2_row, bool sel0, unsigned sel1, unsigned sel2,
         unsigned sel3, unsigned dest)
{
   return FIELD_PREP(SGX544_PDS_OP_MASK, SGX544_PDS_OP_VAL_MOVS) |
          FIELD_PREP(SGX544_PDS_CC_MASK, SGX544_PDS_CC_VAL_ALWAYS) |
          FIELD_PREP(SGX544_PDS_MOVS_SRC1_MASK, src1_row) |
          FIELD_PREP(SGX544_PDS_MOVS_SRC2_MASK, src2_row) |
          (sel0 ? SGX544_PDS_MOVS_SEL0_FLAG : 0) |
          FIELD_PREP(SGX544_PDS_MOVS_SEL1_MASK, sel1) |
          FIELD_PREP(SGX544_PDS_MOVS_SEL2_MASK, sel2) |
          FIELD_PREP(SGX544_PDS_MOVS_SEL3_MASK, sel3) |
          FIELD_PREP(SGX544_PDS_MOVS_DEST_MASK, dest);
}

static uint32_t
pds_alu(unsigned op, bool and_, unsigned src1, unsigned src2, unsigned dst)
{
   return FIELD_PREP(SGX544_PDS_OP_MASK, op) |
          FIELD_PREP(SGX544_PDS_CC_MASK, SGX544_PDS_CC_VAL_ALWAYS) |
          (and_ ? SGX544_PDS_LOGIC_AND_FLAG : 0) |
          FIELD_PREP(SGX544_PDS_ALU_SRC1_MASK, src1) |
          FIELD_PREP(SGX544_PDS_ALU_SRC2_MASK, src2) |
          FIELD_PREP(SGX544_PDS_ALU_DST_MASK, dst);
}

static uint32_t
pds_cmov(unsigned src1, unsigned src2, unsigned dst)
{
   return FIELD_PREP(SGX544_PDS_OP_MASK, SGX544_PDS_OP_VAL_CMOV) |
          FIELD_PREP(SGX544_PDS_ALU_SRC1_MASK, src1) |
          FIELD_PREP(SGX544_PDS_ALU_SRC2_MASK, src2) |
          FIELD_PREP(SGX544_PDS_ALU_DST_MASK, dst);
}

static uint32_t
pds_bra(unsigned cc, bool inv, unsigned target)
{
   return FIELD_PREP(SGX544_PDS_OP_MASK, SGX544_PDS_OP_VAL_BRA) |
          FIELD_PREP(SGX544_PDS_CC_MASK, cc) |
          (inv ? SGX544_PDS_BRA_INV_FLAG : 0) |
          FIELD_PREP(SGX544_PDS_BRA_TARGET_MASK, target);
}

uint32_t
sgx544_pds_doutu(unsigned row)
{
   return pds_movs(row, 0, false, 0, SGX544_PDS_DOUTU_SEL2_VAL,
                   SGX544_PDS_DOUTU_SEL3_VAL_PRIMARY, SGX544_PDS_MOVS_DEST_VAL_DOUTU);
}

uint32_t
sgx544_doutu_w0(const struct sgx544_code_heap *h, uint32_t use_va, unsigned temps)
{
   uint32_t off = use_va - h->base, window = 1u << h->window_log2;
   uint32_t in = off % window;

   return FIELD_PREP(SGX544_DOUTU_W0_TEMPS_MASK,
                     (temps + SGX544_DOUTU_TEMPS_PER_UNIT - 1) / SGX544_DOUTU_TEMPS_PER_UNIT) |
          FIELD_PREP(SGX544_DOUTU_W0_OFFSET_MASK, in / SGX544_DOUTU_OFFSET_UNIT_BYTES) |
          FIELD_PREP(SGX544_DOUTU_W0_BASE_MASK, off / window + h->base_index);
}

/* A DOUTU, then HALT, after rows data rows: words 0 and 1 the task. */
static unsigned
pds_doutu_program(uint32_t task_w0, uint32_t task_w1, unsigned rows, unsigned code_words,
                  uint32_t *out)
{
   unsigned data = rows * SGX544_PDS_ROW_WORDS;

   memset(out, 0, (data + code_words) * sizeof(*out));
   out[0] = task_w0;
   out[1] = task_w1;
   out[data] = sgx544_pds_doutu(0);
   out[data + 1] = SGX544_PDS_RAW_HALT;
   return data + code_words;
}

unsigned
sgx544_secondary(uint32_t nop_w0, uint32_t out[SGX544_SECONDARY_WORDS])
{
   return pds_doutu_program(nop_w0, SGX544_DOUTU_W1_RAW_PIXEL, SGX544_SECONDARY_DATA_ROWS, 2,
                            out);
}

unsigned
sgx544_primary_untextured(uint32_t task_w0, uint32_t out[SGX544_PRIMARY_WORDS])
{
   return pds_doutu_program(task_w0, SGX544_DOUTU_W1_RAW_PIXEL, SGX544_PRIMARY_DATA_ROWS,
                            SGX544_PRIMARY_CODE_WORDS, out);
}

uint32_t
sgx544_douti_word(unsigned set, unsigned comps, bool last)
{
   if (set >= SGX544_DOUTI_SETS_MAX || comps < 1 || comps > SGX544_DOUTI_COMPS_MAX)
      return 0;
   return FIELD_PREP(SGX544_DOUTI_SAMPLE_MASK, SGX544_DOUTI_SAMPLE_VAL_NONE) |
          FIELD_PREP(SGX544_DOUTI_SET_MASK, set) |
          FIELD_PREP(SGX544_DOUTI_COMPS_MASK, comps - 1) | SGX544_DOUTI_B24_FLAG |
          SGX544_DOUTI_B26_FLAG | SGX544_DOUTI_B27_FLAG | (last ? SGX544_DOUTI_LAST_FLAG : 0);
}

uint32_t
sgx544_douti_movs(unsigned word)
{
   const unsigned row = word / SGX544_PDS_ROW_WORDS, place = word % SGX544_PDS_ROW_WORDS;
   const unsigned next_row = place >= SGX544_PDS_ROW_DS0_WORDS ? row + 1 : row;

   return FIELD_PREP(SGX544_PDS_OP_MASK, SGX544_PDS_OP_VAL_MOVS) |
          FIELD_PREP(SGX544_PDS_CC_MASK, SGX544_PDS_CC_VAL_ALWAYS) |
          FIELD_PREP(SGX544_PDS_DOUTI_MOVS_SRC1_ROW_MASK, next_row) |
          FIELD_PREP(SGX544_PDS_DOUTI_MOVS_SRC2_ROW_MASK, row) |
          FIELD_PREP(SGX544_PDS_DOUTI_MOVS_WORD_SEL_MASK, place) |
          FIELD_PREP(SGX544_PDS_DOUTI_MOVS_NEXT_SEL_MASK, (place + 1) % SGX544_PDS_ROW_WORDS) |
          FIELD_PREP(SGX544_PDS_DOUTI_MOVS_DEST_MASK, SGX544_PDS_DOUTI_MOVS_DEST_VAL_DOUTI);
}

unsigned
sgx544_primary_iterated(uint32_t task_w0, const struct sgx544_iter *it, unsigned n,
                        uint32_t out[SGX544_PRIMARY_ITERATED_WORDS])
{
   unsigned c = SGX544_PRIMARY_CODE_WORD;

   STATIC_ASSERT(SGX544_PRIMARY_DOUTI_FIRST_WORD + SGX544_PRIMARY_ITER_DOUTIS_MAX <=
                 SGX544_PDS_ROW_WORDS * SGX544_PRIMARY_DATA_ROWS);
   if (!n || n > SGX544_PRIMARY_ITER_DOUTIS_MAX)
      return 0;
   memset(out, 0, SGX544_PRIMARY_ITERATED_WORDS * sizeof(*out));
   out[0] = task_w0;
   out[SGX544_PRIMARY_DOUTU_W1_WORD] = SGX544_DOUTU_W1_RAW_ITERATED;
   out[c++] = SGX544_PDS_RAW_DOUTU_ITERATED;
   for (unsigned k = 0; k < n; k++) {
      uint32_t douti = sgx544_douti_word(it[k].set, it[k].comps, k == n - 1);

      if (!douti)
         return 0;
      out[SGX544_PRIMARY_DOUTI_FIRST_WORD + k] = douti;
      /* each iteration's registers follow the last's in pa */
      out[c++] = sgx544_douti_movs(SGX544_PRIMARY_DOUTI_FIRST_WORD + k) |
                 FIELD_PREP(SGX544_PDS_DOUTI_REGS_MASK, it[k].comps - 1);
   }
   out[c++] = SGX544_PDS_RAW_HALT;
   return c;
}

uint32_t
sgx544_douti_sample_word_kind(unsigned set, unsigned kind, bool last)
{
   if (set >= SGX544_DOUTI_SETS_MAX)
      return 0;
   return FIELD_PREP(SGX544_DOUTS_COORD_SET_MASK, set) |
          FIELD_PREP(SGX544_DOUTS_KIND_MASK, kind) |
          FIELD_PREP(SGX544_DOUTS_ITER_MASK, SGX544_DOUTS_ITER_VAL_ALL) |
          SGX544_DOUTS_B26_FLAG | SGX544_DOUTS_B27_FLAG |
          (last ? SGX544_DOUTS_LAST_FLAG : 0);
}

uint32_t
sgx544_douti_sample_word(unsigned set, bool proj, bool last)
{
   return sgx544_douti_sample_word_kind(set, proj ? SGX544_DOUTS_KIND_VAL_PROJECTIVE
                                                  : SGX544_DOUTS_KIND_VAL_PLAIN, last);
}

uint32_t
sgx544_douti_iter_sample_word(unsigned iter_set, unsigned iter_comps, unsigned set)
{
   return sgx544_douti_iter_sample_word_prec(iter_set, iter_comps, set, true);
}

uint32_t
sgx544_douti_iter_sample_word_prec(unsigned iter_set, unsigned iter_comps, unsigned set, bool f16)
{
   if (iter_set >= SGX544_DOUTI_SETS_MAX || set >= SGX544_DOUTI_SETS_MAX || !iter_comps ||
       iter_comps > SGX544_DOUTI_COMPS_MAX)
      return 0;
   return FIELD_PREP(SGX544_DOUTS_COORD_SET_MASK, set) |
          FIELD_PREP(SGX544_DOUTS_KIND_MASK, SGX544_DOUTS_KIND_VAL_PLAIN) |
          SGX544_DOUTS_LAST_FLAG | FIELD_PREP(SGX544_DOUTS_ITER_MASK, iter_set) |
          FIELD_PREP(SGX544_DOUTS_ITER_COMPS_MASK, iter_comps - 1) | SGX544_DOUTS_B24_FLAG |
          SGX544_DOUTS_B25_FLAG | SGX544_DOUTS_B26_FLAG | SGX544_DOUTS_B27_FLAG |
          (f16 ? SGX544_DOUTS_ITER_F16_FLAG : 0);
}

uint32_t
sgx544_tex_t3_f16(uint32_t t3)
{
   return t3 | SGX544_T3_RETURN_F16_FLAG;
}

uint32_t
sgx544_pds_sized_word(uint32_t pds_va, unsigned data_words)
{
   return sgx544_pds_state_word(pds_va) |
          FIELD_PREP(SGX544_PDS_STATE_DATA_MASK, data_words / SGX544_PDS_STATE_DATA_UNIT_WORDS);
}

uint32_t
sgx544_pds_iterated_word(uint32_t pds_va, unsigned n_iters)
{
   if (n_iters <= SGX544_PRIMARY_ITERS_IN_ROWS_VAL)
      return sgx544_pds_primary_word(pds_va);
   return sgx544_pds_sized_word(pds_va, SGX544_PDS_ROW_WORDS * SGX544_PRIMARY_DATA_ROWS);
}

unsigned
sgx544_primary_sampled(uint32_t task_w0, const struct sgx544_sample *s, unsigned n,
                       uint32_t out[SGX544_PRIMARY_SAMPLED_WORDS_MAX], unsigned *data_words)
{
   static const struct {
      unsigned douti_word, tex_word;
      uint32_t douti_movs, doutt_movs;
   } place[SGX544_PDS_SAMPLES_MAX] = {
      {SGX544_SAMPLE_DOUTI_WORD_FIRST, SGX544_SAMPLE_TEX_WORD_FIRST,
       SGX544_PDS_RAW_DOUTI_SAMPLE_FIRST, SGX544_PDS_RAW_DOUTT_FIRST},
      {SGX544_SAMPLE_DOUTI_WORD_SECOND, SGX544_SAMPLE_TEX_WORD_SECOND,
       SGX544_PDS_RAW_DOUTI_SAMPLE_SECOND, SGX544_PDS_RAW_DOUTT_SECOND},
   };
   unsigned data = SGX544_SAMPLED_DATA_WORDS(n), c = data;

   if (!n || n > SGX544_PDS_SAMPLES_MAX)
      return 0;
   memset(out, 0, SGX544_PRIMARY_SAMPLED_WORDS_MAX * sizeof(*out));
   out[0] = task_w0;
   out[SGX544_PRIMARY_DOUTU_W1_WORD] = SGX544_DOUTU_W1_RAW_SAMPLED;
   out[c++] = SGX544_PDS_RAW_DOUTU_SAMPLED;
   for (unsigned k = 0; k < n; k++) {
      bool f32 = s[k].iterate && !s[k].iter_f16; /* a highp varying beside it: F32 back */
      /* two F32 samples beside one F32 varying (pds_two_samples): the first's DOUTI iterates it
       * and is not the last, the second samples alone */
      const bool two_f32 = n == SGX544_PDS_SAMPLES_MAX && s[0].iterate && !s[0].iter_f16 &&
                           s[0].f32 && s[1].f32 && !s[1].iterate;
      const bool second_f32 = two_f32 && k == 1;

      f32 = f32 || second_f32;
      bool f16 = s[k].f16 || (s[k].iterate && s[k].iter_f16);
      uint32_t douti = s[k].iterate
                          ? sgx544_douti_iter_sample_word_prec(s[k].iter_set, s[k].iter_comps,
                                                               s[k].set, s[k].iter_f16)
                          : sgx544_douti_sample_word_kind(
                               s[k].set,
                               s[k].cube ? SGX544_DOUTS_KIND_VAL_CUBE
                                         : s[k].proj ? SGX544_DOUTS_KIND_VAL_PROJECTIVE
                                                     : SGX544_DOUTS_KIND_VAL_PLAIN,
                               k == n - 1);
      uint32_t douti_movs = place[k].douti_movs, doutt_movs = place[k].doutt_movs;

      /* the F16 words are known for the first sample only, the F32 ones for the first and,
       * beside a varying, the second (two_f32) */
      if (!douti || ((f16 || f32) && (k || n > 1) && !two_f32) || (two_f32 && (f16 || s[k].proj || s[k].cube)))
         return 0;
      /* (the first not the last: LAST alone cleared, b25 kept; clearing b25 too reset the GPU,
       * in the jellyfish runs) */
      if (two_f32 && k == 0)
         douti &= ~SGX544_DOUTS_LAST_FLAG;
      if (f16) {
         douti_movs = SGX544_PDS_RAW_DOUTI_SAMPLE_FIRST_F16;
         doutt_movs = SGX544_PDS_RAW_DOUTT_FIRST_F16;
      } else if (f32) {
         /* the varying's registers in b4-5, as the merged DOUTI's (round 47's word has the four of
          * a vec4): a vec2 beside the sample takes two, its texel after them where the program
          * reads it (the sweep's two-texture dependent program read it two registers early) */
         douti_movs = (SGX544_PDS_RAW_DOUTI_SAMPLE_FIRST_F32 & ~SGX544_PDS_DOUTI_REGS_MASK) |
                      FIELD_PREP(SGX544_PDS_DOUTI_REGS_MASK, s[k].iter_comps - 1);
         doutt_movs = SGX544_PDS_RAW_DOUTT_FIRST_F32;
         if (second_f32) {
            /* a sample alone returning F32: both register fields the texel's four less one, as
             * a sample alone returning F16 has both at its two less one (round 47) */
            douti_movs = place[k].douti_movs |
                         FIELD_PREP(SGX544_PDS_DOUTI_REGS_MASK, SGX544_SAMPLE_F32_REGS - 1) |
                         FIELD_PREP(SGX544_PDS_DOUTI_TEXEL_REGS_MASK, SGX544_SAMPLE_F32_REGS - 1);
            doutt_movs = place[k].doutt_movs |
                         FIELD_PREP(SGX544_PDS_DOUTT_RETURN_MASK, SGX544_PDS_DOUTT_RETURN_VAL_F32);
         }
      }
      if (s[k].iterate)
         out[SGX544_PRIMARY_DOUTU_W1_WORD] = SGX544_DOUTU_W1_RAW_SAMPLED_ITERATED;
      out[place[k].douti_word] = douti;
      memcpy(out + place[k].tex_word, s[k].tex, sizeof(s[k].tex));
      if (f16 || f32)
         out[place[k].tex_word + SGX544_TEX_T3_INDEX] = sgx544_tex_t3_f16(s[k].tex[SGX544_TEX_T3_INDEX]);
      out[c++] = douti_movs;
      out[c++] = doutt_movs;
   }
   out[c++] = SGX544_PDS_RAW_HALT;
   *data_words = data;
   return c;
}

unsigned
sgx544_primary_merged(uint32_t task_w0, const struct sgx544_iter *it, unsigned n,
                      const struct sgx544_sample *s,
                      uint32_t out[SGX544_PRIMARY_MERGED_WORDS_MAX], unsigned *data_words)
{
   static const uint32_t movs[SGX544_PRIMARY_DOUTIS_MAX] = {
      SGX544_PDS_RAW_DOUTI_FIRST,
      SGX544_PDS_RAW_DOUTI_SECOND,
      SGX544_PDS_RAW_DOUTI_THIRD,
      SGX544_PDS_RAW_DOUTI_FOURTH,
   };
   unsigned c = SGX544_MERGED_DATA_WORDS;

   STATIC_ASSERT(SGX544_PRIMARY_MERGED_WORDS_MAX <= SGX544_PRIMARY_SAMPLED_WORDS_MAX);
   STATIC_ASSERT(SGX544_PRIMARY_DOUTI_FIRST_WORD + SGX544_PRIMARY_DOUTIS_MAX <=
                 SGX544_MERGED_TEX_WORD);
   if (!n || n > SGX544_MERGED_PLAIN_MAX || !s->iterate || s->iter_f16 || s->f16 || s->proj ||
       s->cube)
      return 0;
   memset(out, 0, SGX544_PRIMARY_MERGED_WORDS_MAX * sizeof(*out));
   out[0] = task_w0;
   out[SGX544_PRIMARY_DOUTU_W1_WORD] = SGX544_DOUTU_W1_RAW_SAMPLED_ITERATED;
   out[c++] = SGX544_PDS_RAW_DOUTU_SAMPLED;
   for (unsigned k = 0; k < n; k++) {
      uint32_t douti = sgx544_douti_word(it[k].set, it[k].comps, false);

      if (!douti)
         return 0;
      out[SGX544_PRIMARY_DOUTI_FIRST_WORD + k] = douti;
      out[c++] = movs[k] | FIELD_PREP(SGX544_PDS_DOUTI_REGS_MASK, it[k].comps - 1);
   }
   uint32_t merged = sgx544_douti_iter_sample_word_prec(s->iter_set, s->iter_comps, s->set, false);

   if (!merged)
      return 0;
   out[SGX544_PRIMARY_DOUTI_FIRST_WORD + n] = merged;
   out[c++] = movs[n] | FIELD_PREP(SGX544_PDS_DOUTI_REGS_MASK, s->iter_comps - 1) |
              FIELD_PREP(SGX544_PDS_DOUTI_TEXEL_REGS_MASK, SGX544_SAMPLE_F32_REGS - 1);
   memcpy(out + SGX544_MERGED_TEX_WORD, s->tex, sizeof(s->tex));
   out[SGX544_MERGED_TEX_WORD + SGX544_TEX_T3_INDEX] = sgx544_tex_t3_f16(s->tex[SGX544_TEX_T3_INDEX]);
   out[c++] = SGX544_PDS_RAW_DOUTT_ROW2 |
              FIELD_PREP(SGX544_PDS_DOUTT_RETURN_MASK, SGX544_PDS_DOUTT_RETURN_VAL_F32);
   out[c++] = SGX544_PDS_RAW_HALT;
   *data_words = SGX544_MERGED_DATA_WORDS;
   return c;
}
/*
 * The pixel-event program's operands (docs/PDS.md; sgx544-a31.md, "Sixth
 * round"): a src1 operand counts 16-bit halves, so 2 * w is DS0 word w; a
 * src2 operand counts DS1 words; 0x30 and 0x60 are temporaries; 0x40 + n,
 * read in halves 0x80 + 2n, the input registers.
 */
#define PE_S1_IN1_TEST     0x08u /* ds0[4]: data word 8 */
#define PE_S2_IN1          0x41u /* in1 */
#define PE_TMP_A           0x30u
#define PE_TMP_P           0x60u /* the test's source and the task word's temp */
#define PE_S1_IN0          0x80u /* in0 */
#define PE_S2_IN0_MASK     3u    /* ds1[3]: data word 7 */
#define PE_S2_IN0_OR       4u    /* ds1[4]: data word 10 */
#define PE_S2_W11          5u    /* ds1[5]: data word 11 */
#define PE_S1_TASK         0u    /* ds0[0]: data word 0 */
#define PE_ROW_TMP_A       24u   /* the temporaries' row: 0x30 and 0x31 */
#define PE_EOT_ROW         0u
#define PE_EOR_ROW         1u
#define PE_SKIP_EOT        3u    /* code word: the second test */
#define PE_TO_IN0_PATH     6u    /* code word: the in0 path */
#define PE_DOUTU_SEL1_IN0  1u
#define PE_DOUTU_SEL2_IN0  2u

unsigned
sgx544_pixel_event_form(const struct sgx544_pe_tasks *t, unsigned form,
                        uint32_t out[SGX544_PE_WORDS])
{
   uint32_t *c = out + SGX544_PE_DATA_WORDS;
   unsigned n = 0;

   if (form > SGX544_PE_FORM_VAL_STORE2)
      return 0;
   memset(out, 0, SGX544_PE_WORDS * sizeof(*out));
   out[SGX544_PE_EOT_WORD] = t->eot_w0;
   out[SGX544_PE_EOR_WORD] = form >= SGX544_PE_FORM_VAL_STORE2 ? t->store2_w0 : t->eor_w0;
   out[SGX544_PE_EOT_AGAIN_WORD] = form >= SGX544_PE_FORM_VAL_END_TASK ? t->end_w0 : t->eot_w0;
   out[SGX544_PE_W6_WORD] = form >= SGX544_PE_FORM_VAL_ELSE_ROW1 ? SGX544_PE_W6_RAW_RENDER
                                                              : SGX544_PE_W6_RAW;
   out[SGX544_PE_IN0_MASK_WORD] = SGX544_PE_IN0_RAW_MASK;
   out[SGX544_PE_IN1_TEST_WORD] = SGX544_PE_IN1_RAW_TEST;
   out[SGX544_PE_W9_WORD] = SGX544_PE_W9_RAW;
   out[SGX544_PE_IN0_OR_WORD] = SGX544_PE_IN0_RAW_OR;

   /* not the first condition: to the second test */
   c[n++] = pds_bra(SGX544_PDS_BRA_CC_VAL_PE_A, true, PE_SKIP_EOT);
   /* the end-of-tile task, its third word from the input registers */
   c[n++] = pds_movs(PE_EOT_ROW, SGX544_PDS_MOVS_SRC2_VAL_INPUTS, false, 0,
                     SGX544_PDS_DOUTU_SEL2_VAL, 0, SGX544_PDS_MOVS_DEST_VAL_DOUTU);
   c[n++] = SGX544_PDS_RAW_HALT;
   /* the second condition: to the in0 path */
   c[n++] = pds_bra(SGX544_PDS_BRA_CC_VAL_PE_B, false, PE_TO_IN0_PATH);
   /* the third path: the task in word 4 (the transfer's form: the end-of-tile task again;
    * the render's: the end task), its third word from src2 row 0 (row 1 in the render's) */
   c[n++] = pds_movs(PE_EOR_ROW,
                     form >= SGX544_PE_FORM_VAL_ELSE_ROW1 ? SGX544_PDS_MOVS_SRC2_VAL_ROW1
                                                          : SGX544_PDS_MOVS_SRC2_VAL_ROW0,
                     false, 0, SGX544_PDS_DOUTU_SEL2_VAL, 0, SGX544_PDS_MOVS_DEST_VAL_DOUTU);
   c[n++] = SGX544_PDS_RAW_HALT;
   /* the in0 path: in1's b8 into p0; word 1 = (in0 & word 7) | word 10; if
    * p0 the task word to the temporaries; DOUTU from them */
   c[n++] = pds_alu(SGX544_PDS_OP_VAL_LOGIC, true, PE_S1_IN1_TEST, PE_S2_IN1, PE_TMP_A);
   c[n++] = pds_alu(SGX544_PDS_OP_VAL_TEST, false, PE_TMP_P, 0, 0);
   c[n++] = pds_alu(SGX544_PDS_OP_VAL_LOGIC, true, PE_S1_IN0, PE_S2_IN0_MASK, PE_TMP_A);
   c[n++] = pds_alu(SGX544_PDS_OP_VAL_LOGIC, false, PE_TMP_P, PE_S2_IN0_OR, PE_TMP_A);
   c[n++] = pds_cmov(PE_S1_TASK, PE_S2_W11, PE_TMP_P);
   c[n++] = pds_movs(PE_ROW_TMP_A, 0, true, PE_DOUTU_SEL1_IN0, PE_DOUTU_SEL2_IN0, 0,
                     SGX544_PDS_MOVS_DEST_VAL_DOUTU);
   c[n++] = SGX544_PDS_RAW_HALT;
   assert(n == SGX544_PE_CODE_WORDS);
   return SGX544_PE_WORDS;
}

unsigned
sgx544_pixel_event(uint32_t eot_w0, uint32_t eor_w0, uint32_t out[SGX544_PE_WORDS])
{
   const struct sgx544_pe_tasks t = {.eot_w0 = eot_w0, .eor_w0 = eor_w0};

   return sgx544_pixel_event_form(&t, SGX544_PE_FORM_VAL_TRANSFER, out);
}

/* ----------------------------------------------------------------- USSE2 */

/* One instruction of the text notation (sgx2.xml), its two words low
 * first; false if it doesn't assemble. */
static bool
usse2(uint32_t *w, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static bool
usse2(uint32_t *w, const char *fmt, ...)
{
   struct sgx2_isa_instr in;
   char line[96], err[128];
   va_list ap;
   uint64_t word;

   va_start(ap, fmt);
   vsnprintf(line, sizeof(line), fmt, ap);
   va_end(ap);
   if (!sgx2_isa_asm_line(line, &in, err, sizeof(err))) {
      mesa_loge("sgx: SGX544 \"%s\": %s", line, err);
      return false;
   }
   word = sgx2_isa_encode(&in, SGXWS_544_ISA_CORE);
   w[0] = (uint32_t)word;
   w[1] = (uint32_t)(word >> 32);
   return true;
}

/*
 * The text assembler checks each instruction by disassembling it again, about
 * 130,000 host instructions a line: a millisecond on the tablet's CPU for a
 * draw's state task of a dozen lines. So a line
 * with no conversion in it is assembled once a process, and a limm once a
 * form and register, its immediate then set in the parsed instruction.
 */
#define USSE2_MEMO_LINES_MAX 16u /* constant lines remembered */
#define USSE2_MEMO_LIMMS_MAX 64u /* limm forms and registers remembered */

struct usse2_memo_line {
   const char *fmt;
   uint32_t w[2];
};

struct usse2_memo_limm {
   const char *fmt;
   unsigned reg;
   struct sgx2_isa_instr in;
   uint64_t base; /* its word with the immediate 0 */
   bool fast;     /* its immediate spread from the tables (checked: usse2_imm_spread_init) */
};

/*
 * A limm's immediate is bits of the word of their own: the word of imm is the word of 0 with the
 * words of imm's bits XORed in (checked on the first form for every bit and a few values: else the
 * encoder is asked each time). So the immediate's bits are spread a byte at a time from a table, a
 * few loads a word, where the encoder takes thousands of instructions (a draw's state task is a limm
 * a word of its block, sgx544_ta_state_task).
 */
#define USSE2_IMM_BYTES      4u
#define USSE2_IMM_BYTE_BITS  8u
#define USSE2_IMM_BYTE_VALUES 256u
/* the values the spread is checked with beside each bit: patterns that mix the bytes */
static const uint32_t usse2_imm_checks[] = {0xffffffffu, 0x80000001u, 0x12345678u, 0xdeadbeefu,
                                            0x00ff00ffu, 0x7f800000u};
static uint64_t usse2_imm_spread[USSE2_IMM_BYTES][USSE2_IMM_BYTE_VALUES];
static int usse2_imm_spread_ok; /* 0 not tried, 1 good, -1 not linear: the encoder each time */

static uint64_t
usse2_limm_word(struct sgx2_isa_instr in, uint32_t imm)
{
   in.imm = imm;
   return sgx2_isa_encode(&in, SGXWS_544_ISA_CORE);
}

static uint64_t
usse2_imm_spread_word(uint32_t imm)
{
   uint64_t w = 0;

   for (unsigned b = 0; b < USSE2_IMM_BYTES; b++)
      w ^= usse2_imm_spread[b][(imm >> (b * USSE2_IMM_BYTE_BITS)) & (USSE2_IMM_BYTE_VALUES - 1)];
   return w;
}

/* the spread tables from a parsed limm (under usse2_memo_lock) */
static void
usse2_imm_spread_init(const struct sgx2_isa_instr *in)
{
   const uint64_t zero = usse2_limm_word(*in, 0);
   uint64_t bit[USSE2_IMM_BYTES * USSE2_IMM_BYTE_BITS];

   for (unsigned i = 0; i < ARRAY_SIZE(bit); i++)
      bit[i] = usse2_limm_word(*in, 1u << i) ^ zero;
   for (unsigned b = 0; b < USSE2_IMM_BYTES; b++) {
      for (unsigned v = 0; v < USSE2_IMM_BYTE_VALUES; v++) {
         uint64_t w = 0;

         for (unsigned i = 0; i < USSE2_IMM_BYTE_BITS; i++)
            if (v >> i & 1)
               w ^= bit[b * USSE2_IMM_BYTE_BITS + i];
         usse2_imm_spread[b][v] = w;
      }
   }
   usse2_imm_spread_ok = 1;
   for (unsigned i = 0; i < ARRAY_SIZE(usse2_imm_checks); i++)
      if ((zero ^ usse2_imm_spread_word(usse2_imm_checks[i])) != usse2_limm_word(*in, usse2_imm_checks[i]))
         usse2_imm_spread_ok = -1;
}

static simple_mtx_t usse2_memo_lock = SIMPLE_MTX_INITIALIZER;
static struct usse2_memo_line usse2_memo_lines[USSE2_MEMO_LINES_MAX];
static unsigned usse2_n_memo_lines;
static struct usse2_memo_limm usse2_memo_limms[USSE2_MEMO_LIMMS_MAX];
static unsigned usse2_n_memo_limms;

/* a constant line (no conversion in fmt), assembled once a process */
static bool
usse2_const(uint32_t *w, const char *fmt)
{
   bool ok = true;
   unsigned i;
   /* (a line remembered: no lock, as usse2_limm's) */
   const unsigned known = __atomic_load_n(&usse2_n_memo_lines, __ATOMIC_ACQUIRE);

   for (i = 0; i < known; i++) {
      if (usse2_memo_lines[i].fmt == fmt) {
         memcpy(w, usse2_memo_lines[i].w, sizeof(usse2_memo_lines[i].w));
         return true;
      }
   }
   simple_mtx_lock(&usse2_memo_lock);
   for (i = 0; i < usse2_n_memo_lines && usse2_memo_lines[i].fmt != fmt; i++)
      ;
   if (i < usse2_n_memo_lines) {
      memcpy(w, usse2_memo_lines[i].w, sizeof(usse2_memo_lines[i].w));
   } else {
      ok = usse2(w, "%s", fmt);
      if (ok && usse2_n_memo_lines < USSE2_MEMO_LINES_MAX) {
         usse2_memo_lines[usse2_n_memo_lines].fmt = fmt;
         memcpy(usse2_memo_lines[usse2_n_memo_lines].w, w, sizeof(usse2_memo_lines[0].w));
         __atomic_store_n(&usse2_n_memo_lines, usse2_n_memo_lines + 1, __ATOMIC_RELEASE);
      }
   }
   simple_mtx_unlock(&usse2_memo_lock);
   return ok;
}

/* "limm <reg>, #imm": fmt is the line with %u for the register and #0 for the
 * immediate, parsed once a form and register; imm then set and encoded */
static bool
usse2_limm(uint32_t *w, const char *fmt, unsigned reg, uint32_t imm)
{
   struct sgx2_isa_instr in;
   bool ok = true;
   unsigned i;
   /* (a form remembered with its tables: no lock, nothing copied. An entry is whole before the count
    * that covers it is published) */
   const unsigned known = __atomic_load_n(&usse2_n_memo_limms, __ATOMIC_ACQUIRE);

   for (i = 0; i < known; i++) {
      const struct usse2_memo_limm *m = &usse2_memo_limms[i];

      if (m->reg == reg && m->fmt == fmt && m->fast) {
         const uint64_t word = m->base ^ usse2_imm_spread_word(imm);

         w[0] = (uint32_t)word;
         w[1] = (uint32_t)(word >> 32);
         return true;
      }
   }
   simple_mtx_lock(&usse2_memo_lock);
   for (i = 0; i < usse2_n_memo_limms &&
               (usse2_memo_limms[i].fmt != fmt || usse2_memo_limms[i].reg != reg);
        i++)
      ;
   uint64_t word = 0;
   bool fast = false;

   if (i < usse2_n_memo_limms) {
      in = usse2_memo_limms[i].in;
      word = usse2_memo_limms[i].base;
      fast = usse2_memo_limms[i].fast;
   } else {
      char line[96], err[128];

      snprintf(line, sizeof(line), fmt, reg);
      ok = sgx2_isa_asm_line(line, &in, err, sizeof(err)) && in.opc == SGX2_ISA_OPC_LIMM;
      if (!ok) {
         mesa_loge("sgx: SGX544 \"%s\": %s", line, err);
      } else {
         const uint64_t base = usse2_limm_word(in, 0);
         bool good;

         if (!usse2_imm_spread_ok)
            usse2_imm_spread_init(&in);
         good = usse2_imm_spread_ok > 0;
         /* (each form its own check: the tables are the first's) */
         for (unsigned c = 0; good && c < ARRAY_SIZE(usse2_imm_checks); c++)
            good = (base ^ usse2_imm_spread_word(usse2_imm_checks[c])) == usse2_limm_word(in, usse2_imm_checks[c]);
         if (usse2_n_memo_limms < USSE2_MEMO_LIMMS_MAX) {
            usse2_memo_limms[usse2_n_memo_limms] = (struct usse2_memo_limm){fmt, reg, in, base, good};
            __atomic_store_n(&usse2_n_memo_limms, usse2_n_memo_limms + 1, __ATOMIC_RELEASE);
         }
      }
   }
   simple_mtx_unlock(&usse2_memo_lock);
   if (ok) {
      word = fast ? word ^ usse2_imm_spread_word(imm) : usse2_limm_word(in, imm);
      w[0] = (uint32_t)word;
      w[1] = (uint32_t)(word >> 32);
   }
   return ok;
}

/* The word every SGX544 task so far starts with (fa440700) */
#define USSE2_TASK_START "fa440700"
/* the other lines the tasks repeat, and the limm forms (usse2_limm) */
#define USSE2_NOP             "nop"
#define USSE2_NOP_END         "nop [end]"
/* the stock render's task that only ends (its pixel-event word 4, every stock draw's
 * secondary) */
#define USSE2_PHAS_END        "phas.i #0, #0 [end wait=7]"
#define USSE2_LIMM_O          "limm o%u, #0"
#define USSE2_LIMM_R_SKIPINV  "limm r%u, #0 [skipinv]"

unsigned
sgx544_nop_task(uint32_t out[SGX544_NOP_TASK_WORDS])
{
   if (!usse2_const(out, USSE2_TASK_START) || !usse2_const(out + 2, USSE2_NOP_END))
      return 0;
   return SGX544_NOP_TASK_WORDS;
}

unsigned
sgx544_end_task(uint32_t out[SGX544_END_TASK_WORDS])
{
   return usse2_const(out, USSE2_PHAS_END) ? SGX544_END_TASK_WORDS : 0;
}

uint32_t
sgx544_o0_word(uint32_t argb, unsigned chan)
{
   switch (chan) {
   case SGX544_EOT_R0_CHAN_VAL_ROTL8:
      /* stored rotated left: rotate it right first */
      return argb >> SGX544_EOT_CHAN_ROTL8_BITS |
             argb << (32 - SGX544_EOT_CHAN_ROTL8_BITS);
   case SGX544_EOT_R0_CHAN_VAL_DIRECT:
   default: /* (no other order has been run) */
      return argb;
   }
}

/* SGX544_CLEAR_NOPS=K (at most SGX544_CLEAR_NOPS_MAX): K nops run before the clear's output, taken
 * from the tail after its end so the program keeps its size. A probe: the time a clear gains a nop
 * says whether a clear's 3D is bound by its pixel program (every pixel runs it) or by the store */
#define SGX544_CLEAR_NOPS_ENV "SGX544_CLEAR_NOPS"
#define SGX544_CLEAR_NOPS_MAX 8u

static unsigned
clear_nops(void)
{
   const char *v = getenv(SGX544_CLEAR_NOPS_ENV);
   const unsigned k = v ? (unsigned)atoi(v) : 0;

   static_assert(SGX544_CLEAR_NOPS_MAX < SGX544_CLEAR_PROGRAM_TAIL_NOPS,
                 "the probe's nops leave some of the tail");
   return k < SGX544_CLEAR_NOPS_MAX ? k : SGX544_CLEAR_NOPS_MAX;
}

unsigned
sgx544_clear_program(uint32_t argb, uint32_t out[SGX544_CLEAR_PROGRAM_WORDS])
{
   const unsigned nops = clear_nops();
   unsigned n = 0;

   if (!usse2_const(out + n, USSE2_TASK_START))
      return 0;
   n += 2;
   for (unsigned i = 0; i < nops; i++, n += 2)
      if (!usse2_const(out + n, USSE2_NOP))
         return 0;
   /* the output instruction ends the task, with skipinv: a separate nop [end]
    * after it loses partially covered 8x4 blocks of the next draw */
   if (!usse2_limm(out + n, USSE2_LIMM_R_SKIPINV, 0,
                   sgx544_o0_word(argb, SGX544_EOT_R0_CHAN_VAL_TARGET)) ||
       !usse2_const(out + n + 2, "or o0, r0, #0 [skipinv end_guess]"))
      return 0;
   n += 4;
   for (unsigned i = 0; i < SGX544_CLEAR_PROGRAM_TAIL_NOPS - nops; i++, n += 2)
      if (!usse2_const(out + n, USSE2_NOP))
         return 0;
   return n;
}

unsigned
sgx544_tail_nops(uint32_t out[2u * SGX544_CLEAR_PROGRAM_TAIL_NOPS])
{
   unsigned n = 0;

   for (unsigned i = 0; i < SGX544_CLEAR_PROGRAM_TAIL_NOPS; i++, n += 2)
      if (!usse2_const(out + n, USSE2_NOP))
         return 0;
   return n;
}

unsigned
sgx544_load_program(unsigned w, unsigned h, uint32_t out[SGX544_LOAD_PROGRAM_WORDS])
{
   const uint32_t r[SGX544_LOAD_TEMPS] = {f32_bits(1.0f / w), f32_bits(1.0f / h), 0, 0};
   unsigned n = 0;

   const char *form = getenv("SGX544_LOAD_FORM");
   /* SGX544_LOAD_FORM=fmul: the scale as an fmul, the zero pair and its two limms gone;
    * =fmul-nonop drops the nop before the sample too (an fma's result has been read straight
    * after it on the hardware, usse2-isa.md). Unset: the form that ran */
   bool fmul = form && !strncmp(form, SGX544_LOAD_FORM_FMUL, strlen(SGX544_LOAD_FORM_FMUL));
   bool nop = !form || strcmp(form, SGX544_LOAD_FORM_FMUL_NONOP);
   const unsigned temps = fmul ? SGX544_LOAD_SCALE_TEMPS : SGX544_LOAD_TEMPS;

   if (!w || !h || !usse2_const(out + n, USSE2_TASK_START))
      return 0;
   n += 2;
   for (unsigned i = 0; i < temps; i++, n += 2)
      if (!usse2_limm(out + n, USSE2_LIMM_R_SKIPINV, i, r[i]))
         return 0;
   if (!usse2_const(out + n, fmul ? "fmul pa0, pa0, r0" : "fma pa0, pa0, r0, r2"))
      return 0;
   n += 2;
   if (nop) {
      if (!usse2_const(out + n, "nop [nosched]"))
         return 0;
      n += 2;
   }
   if (!usse2_const(out + n, "smp.2d pa0, pa0, sa0") || !usse2_const(out + n + 2, "wdf") ||
       !usse2_const(out + n + 4, "or o0, pa0, #0 [skipinv end_guess]"))
      return 0;
   n += 6;
   /* the clear's tail, and nops for any instruction a shorter form left out: the same size */
   while (n < SGX544_LOAD_PROGRAM_WORDS) {
      if (!usse2_const(out + n, USSE2_NOP))
         return 0;
      n += 2;
   }
   return n;
}

/* fa440700, limm r0..r<n-1> [skipinv], then the emit's two words */
static unsigned
emit_task(const uint32_t *r, unsigned nr, uint32_t lo, uint32_t hi, uint32_t *out)
{
   unsigned n = 0;

   if (!usse2_const(out, USSE2_TASK_START))
      return 0;
   n += 2;
   for (unsigned i = 0; i < nr; i++, n += 2)
      if (!usse2_limm(out + n, USSE2_LIMM_R_SKIPINV, i, r[i]))
         return 0;
   out[n++] = lo;
   out[n++] = hi;
   return n;
}

/* SGX_EOT_R0_XOR (hex): bits of the end-of-tile task's r0 flipped, to look for the field that picks
 * the pixel's output: the SGX545's sideband has it in b6-11, itself a guess. A probe */
#define SGX_EOT_R0_XOR_ENV "SGX_EOT_R0_XOR"

static uint32_t
eot_r0_xor(void)
{
   const char *v = getenv(SGX_EOT_R0_XOR_ENV);

   return v ? (uint32_t)strtoul(v, NULL, 16) : 0;
}

/* SGX_EOT_R4 (hex): the end-of-tile task's r4 (0 unless set), to look for what picks the output
 * registers the store reads: the stock render's second store task differs from its end-of-tile
 * task in r4 = 1 and r5 = 0 (SGX544_STORE2_*). A probe */
#define SGX_EOT_R4_ENV "SGX_EOT_R4"

static uint32_t
eot_r4(void)
{
   const char *v = getenv(SGX_EOT_R4_ENV);

   return v ? (uint32_t)strtoul(v, NULL, 16) : 0;
}

/* the end-of-tile task, or with store2 the second store task (r4 = 1, r5 = 0) */
static unsigned
store_task(uint32_t dst_va, unsigned w, unsigned h, unsigned pitch, bool store2, bool resolve,
           uint32_t out[SGX544_EOT_TASK_WORDS])
{
   const uint32_t r[SGX544_EOT_REGS] = {
      (SGX544_EOT_R0_RAW_RENDER_LAYOUT |
         FIELD_PREP(SGX544_EOT_R0_CHAN_MASK, SGX544_EOT_R0_CHAN_VAL_TARGET)) ^
         (store2 ? 0 : eot_r0_xor()),
      dst_va,
      FIELD_PREP(SGX544_EOT_R2_HALF_PITCH_MASK, pitch / 2 - 1), /* in 8-byte units less one */
      0,
      store2 ? SGX544_STORE2_R4_RAW : eot_r4(),
      store2 ? SGX544_STORE2_R5_RAW
             : FIELD_PREP(SGX544_EOT_R5_WIDTH_MASK, w - 1) |
                  FIELD_PREP(SGX544_EOT_R5_HEIGHT_MASK, h - 1),
   };
   uint32_t lo = (SGX544_EMIT_LO_RAW_EVENT & ~(SGX544_EMIT_LO_L_MASK | SGX544_EMIT_LO_RPT_MASK)) |
                 FIELD_PREP(SGX544_EMIT_LO_L_MASK, SGX544_EMIT_LO_L_VAL_PBE) |
                 (resolve ? SGX544_EMIT_LO_RESOLVE_FLAG : 0);
   return emit_task(r, SGX544_EOT_REGS, lo, SGX544_EMIT_HI_RAW_PBE, out);
}

unsigned
sgx544_eot_task(uint32_t dst_va, unsigned w, unsigned h, unsigned pitch, unsigned samples,
                uint32_t out[SGX544_EOT_TASK_WORDS])
{
   return store_task(dst_va, w, h, pitch, false, samples > 1, out);
}

unsigned
sgx544_eot_task_targets(const struct sgx544_eot_target *t, unsigned n, unsigned w, unsigned h,
                        uint32_t out[SGX544_EOT_TARGETS_TASK_WORDS])
{
   const bool pad = n % 2 == 0;
   const unsigned emits = n + pad;
   const uint32_t lo = (SGX544_EMIT_LO_RAW_EVENT & ~(SGX544_EMIT_LO_L_MASK | SGX544_EMIT_LO_RPT_MASK)) |
                       FIELD_PREP(SGX544_EMIT_LO_L_MASK, SGX544_EMIT_LO_L_VAL_PBE);
   unsigned words = 0;

   if (!n || emits > SGX544_EOT_EMITS_MAX || !usse2_const(out, USSE2_TASK_START))
      return 0;
   words += 2;
   for (unsigned e = 0; e < emits; e++) {
      const struct sgx544_eot_target *d = &t[e < n ? e : 0];
      const bool last = e + 1 == emits;
      /* (the pad: the second store task's r4 and r5, the store of nothing) */
      const uint32_t r[SGX544_EOT_REGS] = {
         SGX544_EOT_R0_RAW_RENDER_LAYOUT | FIELD_PREP(SGX544_EOT_R0_CHAN_MASK, SGX544_EOT_R0_CHAN_VAL_TARGET),
         d->va,
         FIELD_PREP(SGX544_EOT_R2_HALF_PITCH_MASK, d->pitch / 2 - 1),
         0,
         e < n ? 0 : SGX544_STORE2_R4_RAW,
         e < n ? FIELD_PREP(SGX544_EOT_R5_WIDTH_MASK, w - 1) | FIELD_PREP(SGX544_EOT_R5_HEIGHT_MASK, h - 1) |
                    (last ? 0 : SGX544_EOT_R5_MORE_FLAG)
               : SGX544_STORE2_R5_RAW,
      };

      for (unsigned i = 0; i < SGX544_EOT_REGS; i++, words += 2)
         if (!usse2_limm(out + words, USSE2_LIMM_R_SKIPINV, i, r[i]))
            return 0;
      out[words++] = lo;
      out[words++] = last ? SGX544_EMIT_HI_RAW_PBE : SGX544_EMIT_HI_RAW_PBE & ~SGX544_EMIT_HI_END_FLAG;
   }
   return words;
}

unsigned
sgx544_store2_task(uint32_t dst_va, unsigned w, unsigned h, unsigned pitch,
                   uint32_t out[SGX544_EOT_TASK_WORDS])
{
   return store_task(dst_va, w, h, pitch, true, false, out);
}

unsigned
sgx544_eor_task(uint32_t out[SGX544_EOR_TASK_WORDS])
{
   static const uint32_t r[SGX544_EOR_REGS] = {0, 0};

   return emit_task(r, SGX544_EOR_REGS, SGX544_EOR_EMIT_LO_RAW, SGX544_EOR_EMIT_HI_RAW, out);
}

/* ---- probe tasks from a file (sgx544_probe_task) ---- */

#define PROBE_LINE_CHARS  256u
#define PROBE_NAME_RT     "RT"
#define PROBE_NAME_EXT    "EXT"
#define PROBE_NAME_HPITCH "HPITCH"

/* a VALUE term: a hex number or one of the names */
static bool
probe_term(const char *t, size_t len, const struct sgx544_probe_names *v, uint32_t *out)
{
   char *end;

   /* RT2 to RT5 */
   if (len == strlen(PROBE_NAME_RT) + 1 && !strncmp(t, PROBE_NAME_RT, strlen(PROBE_NAME_RT)) &&
       t[len - 1] >= '2' && t[len - 1] < '2' + (int)SGX544_PROBE_PREV_TARGETS) {
      *out = v->prev[t[len - 1] - '2'];
      /* (no render before it: an emit there would store to 0) */
      if (!*out)
         mesa_loge("sgx: SGX544 probe: %.*s names no render", (int)len, t);
      return *out != 0;
   } else if (len == strlen(PROBE_NAME_RT) && !strncmp(t, PROBE_NAME_RT, len))
      *out = v->rt;
   else if (len == strlen(PROBE_NAME_EXT) && !strncmp(t, PROBE_NAME_EXT, len))
      *out = v->ext;
   else if (len == strlen(PROBE_NAME_HPITCH) && !strncmp(t, PROBE_NAME_HPITCH, len))
      *out = v->hpitch;
   else {
      *out = (uint32_t)strtoul(t, &end, 16);
      return end == t + len && len;
   }
   return true;
}

/* VALUE: terms joined by '|' (or) and '+' (add), left to right */
static bool
probe_value(const char *s, const struct sgx544_probe_names *v, uint32_t *out)
{
   uint32_t acc = 0, term;
   char op = '|';

   for (;;) {
      size_t len = strcspn(s, "|+");

      if (!probe_term(s, len, v, &term))
         return false;
      acc = op == '+' ? acc + term : acc | term;
      if (!s[len])
         break;
      op = s[len];
      s += len + 1;
   }
   *out = acc;
   return true;
}

/* one line's instruction into w[0..1]: 1 a word pair, 0 a blank line, -1 wrong */
static int
probe_line(char *line, const struct sgx544_probe_names *v, uint32_t w[2])
{
   struct sgx2_isa_instr in;
   char text[PROBE_LINE_CHARS + 32], err[128], reg[16], value[96], flags[96];
   unsigned lo, hi;
   uint32_t imm;
   char *p;

   /* a comment: '#' and a blank or the end ("#0" is an immediate) */
   for (p = line; (p = strchr(p, '#')); p++)
      if (p[1] == ' ' || p[1] == '\t' || p[1] == '\n' || p[1] == '\r' || !p[1]) {
         *p = 0;
         break;
      }
   for (p = line; *p == ' ' || *p == '\t'; p++)
      ;
   p[strcspn(p, "\r\n")] = 0;
   if (!*p)
      return 0;
   if (!strncmp(p, "asm ", 4)) {
      if (!sgx2_isa_asm_line(p + 4, &in, err, sizeof(err))) {
         mesa_loge("sgx: SGX544 probe \"%s\": %s", p + 4, err);
         return -1;
      }
   } else if (!strncmp(p, "limm ", 5)) {
      flags[0] = 0;
      if (sscanf(p + 5, "%15s %95s %95[^\n]", reg, value, flags) < 2 ||
          !probe_value(value, v, &imm)) {
         mesa_loge("sgx: SGX544 probe: \"%s\" is not limm REG VALUE [FLAGS]", p);
         return -1;
      }
      snprintf(text, sizeof(text), "limm %s, #0 %s", reg, flags);
      if (!sgx2_isa_asm_line(text, &in, err, sizeof(err)) || in.opc != SGX2_ISA_OPC_LIMM) {
         mesa_loge("sgx: SGX544 probe \"%s\": %s", text, err);
         return -1;
      }
      in.imm = imm;
   } else if (sscanf(p, "%x %x", &lo, &hi) == 2) {
      w[0] = lo;
      w[1] = hi;
      return 1;
   } else {
      mesa_loge("sgx: SGX544 probe: \"%s\" is not LO HI, limm or asm", p);
      return -1;
   }
   const uint64_t word = sgx2_isa_encode(&in, SGXWS_544_ISA_CORE);

   w[0] = (uint32_t)word;
   w[1] = (uint32_t)(word >> 32);
   return 1;
}

unsigned
sgx544_probe_task(const char *path, const struct sgx544_probe_names *v, uint32_t *out,
                  unsigned max)
{
   char line[PROBE_LINE_CHARS];
   unsigned n = 0;
   FILE *f = fopen(path, "r");

   if (!f) {
      mesa_loge("sgx: SGX544 probe: %s does not open", path);
      return 0;
   }
   while (fgets(line, sizeof(line), f)) {
      uint32_t w[2];
      const int r = probe_line(line, v, w);

      if (r < 0 || (r && n + 2 > max)) {
         n = 0;
         break;
      }
      if (r) {
         out[n++] = w[0];
         out[n++] = w[1];
      }
   }
   fclose(f);
   if (!n)
      mesa_loge("sgx: SGX544 probe: %s gave no task", path);
   return n;
}

/* ------------------------------------------------------------ the TA stage */

uint32_t
sgx544_vtx_doutu_w0(const struct sgx544_code_heap *h, uint32_t use_va, unsigned temps)
{
   uint32_t off = use_va - h->base, window = 1u << h->window_log2;

   return FIELD_PREP(SGX544_DOUTU_W0_TEMPS_MASK,
                     (temps + SGX544_DOUTU_TEMPS_PER_UNIT - 1) / SGX544_DOUTU_TEMPS_PER_UNIT) |
          FIELD_PREP(SGX544_VTX_DOUTU_W0_OFFSET_MASK,
                     off % window / SGX544_VTX_DOUTU_OFFSET_UNIT_BYTES) |
          FIELD_PREP(SGX544_DOUTU_W0_BASE_MASK, off / window + h->base_index);
}

void
sgx544_ta_block(const uint32_t pds[SGX544_OBJ_PDS_WORDS],
                const float viewport[SGX544_TA_BLOCK_VIEWPORT_WORDS], unsigned cull,
                uint32_t out[SGX544_TA_BLOCK_WORDS])
{
   memset(out, 0, SGX544_TA_BLOCK_WORDS * sizeof(*out));
   out[SGX544_TA_BLOCK_HDR_WORD] = SGX544_TA_BLOCK_RAW_HDR;
   out[SGX544_TA_BLOCK_ISPA_WORD] = SGX544_OBJ_ISP_RAW_A_CLEAR;
   out[SGX544_TA_BLOCK_ISPB_WORD] = SGX544_OBJ_ISP_RAW_B_CLEAR;
   memcpy(out + SGX544_TA_BLOCK_PDS_WORD, pds, SGX544_OBJ_PDS_WORDS * sizeof(*out));
   for (unsigned k = 0; k < SGX544_TA_BLOCK_VIEWPORT_WORDS; k++)
      out[SGX544_TA_BLOCK_VIEWPORT_WORD + k] = f32_bits(viewport[k]);
   out[SGX544_TA_BLOCK_OUTSEL_WORD] = SGX544_TA_BLOCK_OUTSEL_RAW_POS_COLOR;
   out[SGX544_TA_BLOCK_WCLAMP_WORD] = SGX544_TA_BLOCK_WCLAMP_RAW;
   out[SGX544_TA_BLOCK_MTE_WORD] =
      SGX544_TA_BLOCK_MTE_RAW | FIELD_PREP(SGX544_TA_BLOCK_MTE_CULL_MASK, cull);
}

void
sgx544_ta_viewport(const float scale[3], const float translate[3],
                   float out[SGX544_TA_BLOCK_VIEWPORT_WORDS])
{
   for (unsigned k = 0; k < 3; k++) {
      out[2 * k] = translate[k];
      out[2 * k + 1] = scale[k];
   }
}
bool
sgx544_ta_sets(const uint8_t *comps, unsigned n, uint32_t *tsp)
{
   static const uint8_t code[SGX544_DOUTI_COMPS_MAX + 1] = {
      [2] = SGX544_TA_BLOCK_TSP_VAL_2,
      [3] = SGX544_TA_BLOCK_TSP_VAL_3,
      [4] = SGX544_TA_BLOCK_TSP_VAL_4,
   };

   *tsp = 0;
   for (unsigned k = 0; k < n; k++) {
      /* (a one-component set: no code run yet) */
      if (comps[k] < 2 || comps[k] > SGX544_DOUTI_COMPS_MAX ||
          (k + 1) * SGX544_TA_BLOCK_TSP_SET_BITS > 32)
         return false;
      *tsp |= (uint32_t)code[comps[k]] << (k * SGX544_TA_BLOCK_TSP_SET_BITS);
   }
   return true;
}

/* The TA tasks' ending emits (sgx2.xml's emit form) */
#define USSE2_STATE_EMIT  "emit.t1 o0, #0, #0 [end f3_20]"
#define USSE2_VERTEX_EMIT "emit.t1 r0, #0, #0 [end f12 f3_20]"

unsigned
sgx544_ta_block_pds_word(uint32_t hdr)
{
   /* the header word, then a word for each ISP group named */
   return 1u + util_bitcount(hdr & SGX544_TA_BLOCK_HDR_ISP_MASK);
}

unsigned
sgx544_ta_block_isp(const uint32_t block[SGX544_TA_BLOCK_WORDS], const struct sgx544_isp *isp,
                    uint32_t out[SGX544_TA_BLOCK_WORDS_MAX])
{
   uint32_t hdr = block[SGX544_TA_BLOCK_HDR_WORD];
   uint32_t ispa = isp->ispa & ~(SGX544_ISPA_SREF_MASK | SGX544_ISPA_ISPC_FLAG |
                                 SGX544_ISPA_TWO_SIDED_FLAG);
   unsigned n = 0;

   if (!isp->stencil) {
      memcpy(out, block, SGX544_TA_BLOCK_WORDS * sizeof(*out));
      out[SGX544_TA_BLOCK_ISPA_WORD] = ispa;
      out[SGX544_TA_BLOCK_ISPB_WORD] = isp->ispb;
      return SGX544_TA_BLOCK_WORDS;
   }
   ispa |= SGX544_ISPA_ISPC_FLAG | (isp->two_sided ? SGX544_ISPA_TWO_SIDED_FLAG : 0);
   hdr |= SGX544_TA_BLOCK_HDR_ISPC_FLAG;
   if (isp->two_sided)
      hdr |= SGX544_TA_BLOCK_HDR_ISPA2_FLAG | SGX544_TA_BLOCK_HDR_ISPB2_FLAG |
             SGX544_TA_BLOCK_HDR_ISPC2_FLAG;
   /* the groups in the header's bit order: A, B, C, then the second face's A, B, C */
   out[n++] = hdr;
   for (unsigned f = 0; f < (isp->two_sided ? 2u : 1u); f++) {
      out[n++] = ispa | FIELD_PREP(SGX544_ISPA_SREF_MASK, isp->ref[f]);
      out[n++] = isp->ispb;
      out[n++] = isp->ispc[f];
   }
   assert(n == sgx544_ta_block_pds_word(hdr));
   memcpy(out + n, block + SGX544_TA_BLOCK_PDS_WORD,
          (SGX544_TA_BLOCK_WORDS - SGX544_TA_BLOCK_PDS_WORD) * sizeof(*out));
   return n + SGX544_TA_BLOCK_WORDS - SGX544_TA_BLOCK_PDS_WORD;
}

void
sgx544_ta_short_block(const uint32_t *block, uint32_t out[SGX544_TA_SHORT_BLOCK_WORDS])
{
   out[SGX544_TA_BLOCK_HDR_WORD] = SGX544_TA_BLOCK_HDR_PDS_FLAG;
   memcpy(out + 1, block + sgx544_ta_block_pds_word(block[SGX544_TA_BLOCK_HDR_WORD]),
          SGX544_OBJ_PDS_WORDS * sizeof(*out));
}

bool
sgx544_ta_block_same_state(const uint32_t *a, unsigned a_words, const uint32_t *b,
                           unsigned b_words)
{
   unsigned pds;

   if (a_words != b_words || a[SGX544_TA_BLOCK_HDR_WORD] != b[SGX544_TA_BLOCK_HDR_WORD])
      return false;
   pds = sgx544_ta_block_pds_word(a[SGX544_TA_BLOCK_HDR_WORD]);
   for (unsigned i = 0; i < a_words; i++)
      if (a[i] != b[i] && (i < pds || i >= pds + SGX544_OBJ_PDS_WORDS))
         return false;
   return true;
}

unsigned
sgx544_ta_state_task(const uint32_t *block, unsigned words,
                     uint32_t out[SGX544_TA_STATE_TASK_WORDS])
{
   unsigned n = 0;

   if (words > SGX544_TA_BLOCK_WORDS_MAX || !usse2_const(out, USSE2_TASK_START))
      return 0;
   n += 2;
   for (unsigned i = 0; i < words; i++, n += 2)
      if (!usse2_limm(out + n, USSE2_LIMM_O, i, block[i]))
         return 0;
   if (!usse2_const(out + n, USSE2_STATE_EMIT))
      return 0;
   return n + 2;
}

unsigned
sgx544_ta_terminate_task(uint32_t out[SGX544_TA_TERM_TASK_WORDS])
{
   if (!usse2_const(out, USSE2_TASK_START) || !usse2_const(out + 4, USSE2_STATE_EMIT))
      return 0;
   out[2] = SGX544_TA_TERM_MOVE_LO_RAW;
   out[3] = SGX544_TA_TERM_MOVE_HI_RAW;
   return SGX544_TA_TERM_TASK_WORDS;
}

unsigned
sgx544_ta_empty_task(uint32_t out[SGX544_TA_EMPTY_TASK_WORDS])
{
   if (!usse2_const(out, USSE2_TASK_START) || !usse2_const(out + 2, USSE2_NOP_END))
      return 0;
   out[1] |= SGX544_PHAS_HI_END_FLAG;
   return SGX544_TA_EMPTY_TASK_WORDS;
}

unsigned
sgx544_vertex_task(const uint64_t *body, unsigned n, unsigned n_out, uint32_t *out,
                   unsigned max)
{
   unsigned pad = n_out < SGX544_TA_VERTEX_OUT_REGS ? SGX544_TA_VERTEX_OUT_REGS - n_out : 0;
   unsigned words = 2 * (n + pad + 2);

   if (words > max || !usse2_const(out, USSE2_TASK_START))
      return 0;
   for (unsigned i = 0; i < n; i++) {
      out[2 + 2 * i] = (uint32_t)body[i];
      out[3 + 2 * i] = (uint32_t)(body[i] >> 32);
   }
   /* the outputs the program leaves: 0, not the last vertex's words (the
    * output select reads all of them as the color set) */
   for (unsigned k = 0; k < pad; k++)
      if (!usse2_limm(out + 2 * (1 + n + k), USSE2_LIMM_O, n_out + k, 0))
         return 0;
   if (!usse2_const(out + words - 2, USSE2_VERTEX_EMIT))
      return 0;
   return words;
}

unsigned
sgx544_visible_vertex_task(uint32_t out[SGX544_VISIBLE_VTASK_WORDS])
{
   uint64_t body[SGX544_VISIBLE_POS_DWORDS];

   for (unsigned k = 0; k < SGX544_VISIBLE_POS_DWORDS; k++) {
      uint32_t w[2];

      if (!usse2(w, "or o%u, pa%u, #0", k, k))
         return 0;
      body[k] = w[0] | (uint64_t)w[1] << 32;
   }
   return sgx544_vertex_task(body, SGX544_VISIBLE_POS_DWORDS, SGX544_VISIBLE_POS_DWORDS, out,
                             SGX544_VISIBLE_VTASK_WORDS);
}

/* A MOVS of the TA programs: selects (0, 0, 3, 1) */
static uint32_t
ta_movs(unsigned src1_row, unsigned src2_row, unsigned dest)
{
   return pds_movs(src1_row, src2_row, false, 0, SGX544_PDS_DOUTU_SEL2_VAL,
                   SGX544_PDS_DOUTU_SEL3_VAL_PRIMARY, dest);
}

unsigned
sgx544_ta_wk_pds(uint32_t douta0, uint32_t douta1, uint32_t task_w0,
                 uint32_t out[SGX544_TA_WK_PDS_WORDS])
{
   uint32_t *c = out + SGX544_PDS_ROW_WORDS * SGX544_TA_WK_PDS_DATA_ROWS;

   memset(out, 0, SGX544_TA_WK_PDS_WORDS * sizeof(*out));
   out[SGX544_PDS_ROW_WORDS * SGX544_TA_WK_DOUTA0_ROW] = douta0;
   out[SGX544_PDS_ROW_WORDS * SGX544_TA_WK_DOUTA1_ROW] = douta1;
   out[SGX544_PDS_ROW_WORDS * SGX544_TA_WK_DOUTA1_ROW + 1] = SGX544_TA_DOUTA_RAW_CTL;
   out[SGX544_PDS_ROW_WORDS * SGX544_TA_WK_TASK_ROW] = task_w0;
   c[0] = ta_movs(SGX544_TA_WK_DOUTA0_ROW, SGX544_PDS_MOVS_SRC2_VAL_DOUTA,
                  SGX544_PDS_MOVS_DEST_VAL_DOUTA);
   c[1] = ta_movs(SGX544_TA_WK_DOUTA1_ROW, SGX544_PDS_MOVS_SRC2_VAL_DOUTA,
                  SGX544_PDS_MOVS_DEST_VAL_DOUTA);
   c[2] = ta_movs(SGX544_TA_WK_TASK_ROW, 0, SGX544_PDS_MOVS_DEST_VAL_DOUTU);
   c[3] = SGX544_PDS_RAW_HALT;
   return SGX544_TA_WK_PDS_WORDS;
}

unsigned
sgx544_pixel_secondary(const uint32_t *vals, unsigned first_reg, unsigned n, uint32_t nop_w0,
                       uint32_t *out)
{
   uint8_t regs[SGX544_SECONDARY_SA_MAX];

   if (!n || n > SGX544_SECONDARY_SA_MAX)
      return 0;
   for (unsigned k = 0; k < n; k++)
      regs[k] = first_reg + k;
   return sgx544_pixel_secondary_regs(vals, regs, n, nop_w0, out);
}

/* probes of the secondary's size (superopt5 step 2): SGX_SEC_PAD_ROWS=k puts k data rows that no MOVS
 * reads between the DOUTA rows and the DOUTU row (to at most SGX544_SECONDARY_SA_MAX rows of both);
 * SGX_SEC_REG_ADD=a adds a to every DOUTA's sa register number;
 * SGX_SEC_DOUTA_SRC2=r gives the DOUTAs' MOVS src2 row r in place of SGX544_PDS_MOVS_SRC2_VAL_DOUTA */
static int
sec_probe_env(const char *name, int *cache, int unset)
{
   if (*cache == INT32_MIN) {
      const char *e = getenv(name);

      *cache = e ? atoi(e) : unset;
   }
   return *cache;
}

static unsigned
sec_pad_rows(unsigned n)
{
   static int pad = INT32_MIN;
   int k = sec_probe_env("SGX_SEC_PAD_ROWS", &pad, 0);

   return k > 0 && n + (unsigned)k <= SGX544_SECONDARY_SA_MAX ? (unsigned)k : 0;
}

uint32_t
sgx544_pixel_secondary_word(uint32_t pds_va, unsigned n)
{
   static int unsized = -1;

   if (unsized < 0) {
      const char *e = getenv("SGX_PDS_SEC_UNSIZED");

      unsized = e && atoi(e) != 0;
   }
   return unsized ? sgx544_pds_state_word(pds_va)
                  : sgx544_pds_sized_word(pds_va, SGX544_PIXEL_SECONDARY_DATA_WORDS(n + sec_pad_rows(n)));
}

unsigned
sgx544_pixel_secondary_regs(const uint32_t *vals, const uint8_t *regs, unsigned n, uint32_t nop_w0,
                            uint32_t *out)
{
   static int src2 = INT32_MIN, reg_add = INT32_MIN;
   const unsigned douta_reg_add = (unsigned)sec_probe_env("SGX_SEC_REG_ADD", &reg_add, 0);
   const unsigned douta_src2 =
      (unsigned)sec_probe_env("SGX_SEC_DOUTA_SRC2", &src2, SGX544_PDS_MOVS_SRC2_VAL_DOUTA);
   unsigned code, rows;

   if (!n || n > SGX544_SECONDARY_SA_MAX)
      return 0;
   rows = n + sec_pad_rows(n); /* the DOUTU's row */
   code = SGX544_PDS_ROW_WORDS * (rows + 1);
   memset(out, 0, SGX544_PIXEL_SECONDARY_WORDS(rows) * sizeof(*out));
   for (unsigned k = 0; k < n; k++) {
      out[SGX544_PDS_ROW_WORDS * k] = vals[k];
      out[SGX544_PDS_ROW_WORDS * k + 1] = (uint32_t)(regs[k] + douta_reg_add) << SGX544_DOUTA_CTL_REG_SHIFT;
      out[code + k] = ta_movs(k, douta_src2, SGX544_PDS_MOVS_DEST_VAL_DOUTA);
   }
   out[SGX544_PDS_ROW_WORDS * rows] = nop_w0;
   out[SGX544_PDS_ROW_WORDS * rows + 1] = SGX544_DOUTU_W1_RAW_PIXEL;
   out[code + n] = ta_movs(rows, 0, SGX544_PDS_MOVS_DEST_VAL_DOUTU);
   out[code + n + 1] = SGX544_PDS_RAW_HALT;
   return SGX544_PIXEL_SECONDARY_WORDS(rows) - (rows - n);
}

unsigned
sgx544_ta_doutu_pds(uint32_t task_w0, uint32_t out[SGX544_TA_DOUTU_PDS_WORDS])
{
   return pds_doutu_program(task_w0, 0, SGX544_TA_DOUTU_PDS_DATA_ROWS, 2, out);
}

/* DS1 word k's place in memory: rows of DS0 DS0 DS1 DS1 */
static unsigned
ds1_word(unsigned k)
{
   return SGX544_PDS_ROW_WORDS * (k / SGX544_PDS_SRC_ROW_DWORDS) + SGX544_PDS_SRC_ROW_DWORDS +
          k % SGX544_PDS_SRC_ROW_DWORDS;
}

unsigned
sgx544_vertex_pds(const struct sgx544_vertex_stream *s, unsigned n, uint32_t task_w0,
                  uint32_t out[SGX544_VERTEX_PDS_WORDS_MAX], unsigned *rows)
{
   unsigned data, c, n_masks = 0;
   uint32_t masks[SGX544_VERTEX_PDS_MASKS_MAX];
   unsigned mask_word[SGX544_TA_STREAMS_MAX];

   if (!n || n > SGX544_TA_STREAMS_MAX)
      return 0;
   /* each distinct mask a DS1 word after the strides' (within the n + 1 rows) */
   for (unsigned k = 0; k < n; k++) {
      unsigned j = 0;

      if (!s[k].index_mask)
         continue;
      while (j < n_masks && masks[j] != s[k].index_mask)
         j++;
      if (j == n_masks) {
         if (n_masks == SGX544_VERTEX_PDS_MASKS_MAX)
            return 0;
         masks[n_masks++] = s[k].index_mask;
      }
      mask_word[k] = n + j;
   }
   /* DS0 rows 0 to n (the streams, then the DOUTU); DS1 words 0 to n - 1 */
   *rows = n + 1;
   data = *rows * SGX544_PDS_ROW_WORDS;
   memset(out, 0, SGX544_VERTEX_PDS_WORDS_MAX * sizeof(*out));
   for (unsigned k = 0; k < n; k++) {
      if (!s[k].dwords || s[k].dwords > SGX544_PDS_DOUTD_DWORDS_MAX)
         return 0;
      out[SGX544_PDS_ROW_WORDS * k] = s[k].va;
      out[SGX544_PDS_ROW_WORDS * k + 1] =
         FIELD_PREP(SGX544_PDS_DOUTD_CTL_DWORDS_MASK, s[k].dwords - 1) |
         FIELD_PREP(SGX544_PDS_DOUTD_CTL_REG_MASK, s[k].reg);
      out[ds1_word(k)] = s[k].stride;
   }
   for (unsigned j = 0; j < n_masks; j++)
      out[ds1_word(n + j)] = masks[j];
   out[SGX544_PDS_ROW_WORDS * n] = task_w0;
   c = data;
   for (unsigned k = 0; k < n; k++) {
      unsigned tmp = SGX544_PDS_VTX_DS1_TMP_FIRST +
                     SGX544_PDS_VTX_DS1_TMP_STRIDE * (k % SGX544_PDS_VTX_DS1_TMPS);

      unsigned index = SGX544_PDS_ALU_SRC1_VAL_IN0_LO;

      /* a masked stream's index: in0 & its mask */
      if (s[k].index_mask) {
         out[c++] = pds_alu(SGX544_PDS_OP_VAL_LOGIC, true, SGX544_PDS_ALU_SRC1_VAL_IN0_LO,
                            mask_word[k], SGX544_PDS_VTX_INDEX_TMP_DST);
         index = SGX544_PDS_VTX_INDEX_TMP_S1;
      }
      /* the index times the stride, into DS1 */
      out[c++] = pds_alu(SGX544_PDS_OP_VAL_MUL16, false, index, k,
                         SGX544_PDS_ALU_DST_VAL_DS1 + tmp);
      /* DOUTD .x2: the stream's row, plus that product */
      out[c++] = (ta_movs(k, tmp / SGX544_PDS_SRC_ROW_DWORDS, SGX544_PDS_MOVS_DEST_VAL_DOUTD) &
                  ~SGX544_PDS_MOVS_OPCC_MASK) |
                 SGX544_PDS_MOVS_RAW_X2;
   }
   out[c++] = (pds_movs(n, 0, false, 0, SGX544_PDS_DOUTU_SEL2_VAL,
                        SGX544_PDS_DOUTU_SEL3_VAL_VERTEX, SGX544_PDS_MOVS_DEST_VAL_DOUTU) &
               ~SGX544_PDS_CC_MASK) |
              FIELD_PREP(SGX544_PDS_CC_MASK, SGX544_PDS_DOUTU_CC_VAL_VERTEX) |
              SGX544_PDS_MOVS_DEST_B4_FLAG;
   out[c++] = SGX544_PDS_RAW_HALT;
   return c;
}

static uint32_t
vdm_pds_addr(uint32_t pds_va)
{
   return FIELD_PREP(SGX544_VDM_PDS_ADDR_MASK, pds_va / SGX544_VDM_PDS_ADDR_UNIT_BYTES);
}

void
sgx544_vdm_state(unsigned type, uint32_t pds_va, unsigned data_dwords, uint32_t raw,
                 unsigned index, unsigned size, uint32_t out[SGX544_VDM_ENTRY_WORDS])
{
   out[0] = FIELD_PREP(SGX544_VDM_TYPE_MASK, type) | vdm_pds_addr(pds_va);
   out[1] = FIELD_PREP(SGX544_VDM_STATE_ROWS_MASK, data_dwords / SGX544_VDM_STATE_ROW_DWORDS) |
            raw | FIELD_PREP(SGX544_VDM_STATE_INDEX_MASK, index) |
            FIELD_PREP(SGX544_VDM_STATE_SIZE_MASK, size);
}

void
sgx544_vdm_draw(unsigned n_idx, uint32_t idx_va, uint32_t vpds_va, unsigned rows,
                unsigned in_dwords, unsigned out_dwords, uint32_t out[SGX544_VDM_DRAW_WORDS])
{
   sgx544_vdm_draw_prim(SGX544_VDM_DRAW_PRIM_VAL_TRIANGLES, n_idx, idx_va, vpds_va, rows,
                        in_dwords, out_dwords, out);
}

void
sgx544_vdm_draw_prim(unsigned prim, unsigned n_idx, uint32_t idx_va, uint32_t vpds_va,
                     unsigned rows, unsigned in_dwords, unsigned out_dwords,
                     uint32_t out[SGX544_VDM_DRAW_WORDS])
{
   unsigned units = DIV_ROUND_UP(out_dwords, SGX544_VDM_DRAW_INFO_OUT_DWORDS_PER_UNIT);
   unsigned vpt = SGX544_VDM_DRAW_VERTICES_PER_TASK, out_field;

   if (out_dwords) {
      out_field = SGX544_VDM_DRAW_INFO_OUT_UNITS_SCALE * units + SGX544_VDM_DRAW_INFO_OUT_UNITS_BIAS;
      vpt = MIN2(SGX544_VDM_DRAW_VPT_MAX,
                 SGX544_VDM_DRAW_VPT_DWORDS_BUDGET /
                    (units * SGX544_VDM_DRAW_INFO_OUT_DWORDS_PER_UNIT));
   } else {
      out_field = SGX544_VDM_DRAW_INFO_OUT_VAL_POS_COLOR;
   }
   out[0] = SGX544_VDM_DRAW_W0_RAW_TRIANGLES | FIELD_PREP(SGX544_VDM_DRAW_W0_PRIM_MASK, prim) |
            FIELD_PREP(SGX544_VDM_DRAW_W0_COUNT_MASK, n_idx);
   out[1] = idx_va;
   out[2] = FIELD_PREP(SGX544_VDM_DRAW_W2_BATCH_MASK, SGX544_VDM_DRAW_BATCH_VERTICES - 1);
   out[3] = SGX544_VDM_DRAW_W3_RAW_MAX_INDEX;
   out[4] = FIELD_PREP(SGX544_VDM_DRAW_W4_VPT_MASK, vpt - 1) | vdm_pds_addr(vpds_va);
   out[5] = FIELD_PREP(SGX544_VDM_DRAW_INFO_ROWS_MASK, rows) |
            FIELD_PREP(SGX544_VDM_DRAW_INFO_IN_MASK, in_dwords) |
            FIELD_PREP(SGX544_VDM_DRAW_INFO_B22_MASK, SGX544_VDM_DRAW_INFO_B22_VAL) |
            FIELD_PREP(SGX544_VDM_DRAW_INFO_OUT_MASK, out_field);
}

void
sgx544_ta_terminate_frame(uint32_t empty_va, uint32_t update_va, uint32_t terminate_va,
                          uint32_t out[SGX544_TA_TERM_FRAME_WORDS])
{
   const unsigned wk_dwords = SGX544_PDS_ROW_WORDS * SGX544_TA_WK_PDS_DATA_ROWS;
   unsigned n = 0;

   sgx544_vdm_state(SGX544_VDM_TYPE_VAL_STATE, empty_va,
                    SGX544_PDS_ROW_WORDS * SGX544_TA_DOUTU_PDS_DATA_ROWS,
                    SGX544_VDM_STATE_RAW_EMPTY, SGX544_VDM_STATE_INDEX_VAL_EMPTY, 0, out + n);
   n += SGX544_VDM_ENTRY_WORDS;
   for (unsigned i = SGX544_VDM_UPDATE_INDEX_FIRST; i <= SGX544_VDM_UPDATE_INDEX_LAST; i++) {
      sgx544_vdm_state(SGX544_VDM_TYPE_VAL_STATE, update_va, wk_dwords,
                       SGX544_VDM_STATE_RAW_TA_BLOCK, i, SGX544_VDM_WK_SIZE_VAL, out + n);
      n += SGX544_VDM_ENTRY_WORDS;
   }
   sgx544_vdm_state(SGX544_VDM_TYPE_VAL_TERMINATE, terminate_va, wk_dwords,
                    SGX544_VDM_STATE_RAW_TA_BLOCK, SGX544_VDM_STATE_INDEX_VAL_BLOCK,
                    SGX544_VDM_WK_SIZE_VAL, out + n);
   n += SGX544_VDM_ENTRY_WORDS;
   out[n++] = SGX544_VDM_RAW_END;
   assert(n == SGX544_TA_TERM_FRAME_WORDS);
}

/* ------------------------------------------------- background and tiles */

void
sgx544_bg_block(uint32_t secondary_va, uint32_t pctl, uint32_t primary_va, unsigned w,
                unsigned h, uint32_t out[SGX544_BG_WORDS])
{
   memset(out, 0, SGX544_BG_WORDS * sizeof(*out));
   out[SGX544_BG_SECONDARY_WORD] = sgx544_pds_state_word(secondary_va);
   out[SGX544_BG_PCTL_WORD] = pctl;
   out[SGX544_BG_PRIMARY_WORD] = sgx544_pds_primary_word(primary_va);
   out[SGX544_BG_ONE_A_WORD] = SGX544_F32_RAW_ONE;
   out[SGX544_BG_ONE_B_WORD] = SGX544_F32_RAW_ONE;
   out[SGX544_BG_W10_WORD] = SGX544_BG_W10_RAW;
   out[SGX544_BG_W15_WORD] = SGX544_BG_W15_RAW;
   out[SGX544_BG_W16_WORD] = SGX544_BG_W16_RAW;
   out[SGX544_BG_WIDTH_WORD] = FIELD_PREP(SGX544_BG_WIDTH_MASK, w + SGX544_BG_SIZE_BIAS_PX) |
                               SGX544_BG_WIDTH_B4_FLAG;
   out[SGX544_BG_HEIGHT_WORD] = FIELD_PREP(SGX544_BG_HEIGHT_MASK, h + SGX544_BG_SIZE_BIAS_PX);
   out[SGX544_BG_W21_WORD] = SGX544_BG_W21_RAW;
}

/* a macrotile's side in tiles, for a side of tiles in a grid of that many */
static unsigned
mt_side(unsigned tiles, unsigned grid)
{
   unsigned m = (tiles + grid - 1) / grid;

   return (m + SGX544_MT_SIDE_ALIGN - 1) / SGX544_MT_SIDE_ALIGN * SGX544_MT_SIDE_ALIGN;
}

bool
sgx544_tiling(unsigned w, unsigned h, unsigned samples, struct sgx544_tiling *t)
{
   const unsigned px_max = samples > 1 ? SGX544_TARGET_PX_MAX_4X : SGX544_TARGET_PX_MAX;

   if (!w || !h || w > px_max || h > px_max)
      return false;
   t->split = samples > 1 ? SGX544_MS_TILE_SPLIT : 1;
   t->tiles_x = (w + SGX544_TILE_PX - 1) / SGX544_TILE_PX;
   t->tiles_y = (h + SGX544_TILE_PX - 1) / SGX544_TILE_PX;
   t->grid = t->tiles_x * t->tiles_y >= SGX544_MT_GRID_LARGE_MIN_TILES ? SGX544_MT_GRID_LARGE
                                                                      : SGX544_MT_GRID_SMALL;
   t->tiles_x *= t->split;
   t->tiles_y *= t->split;
   t->mt_x = mt_side(t->tiles_x, t->grid);
   t->mt_y = mt_side(t->tiles_y, t->grid);
   t->pad_x = t->grid * t->mt_x;
   t->pad_y = t->grid * t->mt_y;
   t->entries = t->pad_x * t->pad_y;
   assert(t->entries <= SGX544_RGN_ENTRIES_MAX);
   return true;
}

unsigned
sgx544_mt_number(unsigned grid, unsigned gx, unsigned gy)
{
   /* column by column, each column top to bottom (rounds 15, 25 and 32) */
   return gx * grid + gy;
}

void
sgx544_region_array(const struct sgx544_tiling *t, uint32_t stream_base, uint32_t request_base,
                    uint32_t *out)
{
   const unsigned coord = SGX544_TILE_PX / t->split / SGX544_RGN_COORD_PX;
   const unsigned mt_entries = t->mt_x * t->mt_y;
   const unsigned mt_blocks_x = t->mt_x / SGX544_MT_BLOCK_TILES;
   const unsigned mt_block_entries = SGX544_MT_BLOCK_TILES * SGX544_MT_BLOCK_TILES;
   uint32_t soff = stream_base - request_base;
   int last = -1;
   unsigned gx = 0, gy = 0;

   memset(out, 0, t->entries * SGX544_RGN_ENTRY_WORDS * sizeof(*out));
   for (unsigned i = 0; i < t->entries; i++) {
      unsigned m = i / mt_entries, j = i % mt_entries;
      uint32_t *e = out + SGX544_RGN_ENTRY_WORDS * i;

      /* the grid cell with that number, looked for at a macrotile's first entry */
      if (!j)
         for (unsigned c = 0; c < t->grid * t->grid; c++)
            if (sgx544_mt_number(t->grid, c % t->grid, c / t->grid) == m)
               gx = c % t->grid, gy = c / t->grid;
      /* within it, blocks of SGX544_MT_BLOCK_TILES a side in rows, each block in rows */
      unsigned block = j / mt_block_entries, k = j % mt_block_entries;
      unsigned x = gx * t->mt_x + block % mt_blocks_x * SGX544_MT_BLOCK_TILES +
                   k % SGX544_MT_BLOCK_TILES;
      unsigned y = gy * t->mt_y + block / mt_blocks_x * SGX544_MT_BLOCK_TILES +
                   k / SGX544_MT_BLOCK_TILES;

      e[0] = FIELD_PREP(SGX544_RGN_W0_X_MASK, x * coord) |
             FIELD_PREP(SGX544_RGN_W0_Y_MASK, y * coord) | FIELD_PREP(SGX544_RGN_W0_MT_MASK, m);
      if (x >= t->tiles_x || y >= t->tiles_y) {
         e[0] |= SGX544_RGN_W0_OUTSIDE_FLAG;
      } else {
         e[SGX544_RGN_W1_WORD] = soff;
         soff += SGX544_STREAM_STRIDE_BYTES;
         last = i;
      }
   }
   /* a 3D-only render's marks; a TA pass rewrites them itself */
   out[0] |= SGX544_RGN_W0_FIRST_FLAG;
   out[SGX544_RGN_ENTRY_WORDS * last] |= SGX544_RGN_W0_B31_FLAG | SGX544_RGN_W0_B28_FLAG;
}

/* bit tx, ty of a keep mask (sgx544_region_keep) */
static bool
keep_tile(const uint32_t *keep, unsigned row_tiles, unsigned tx, unsigned ty)
{
   const unsigned word_bits = 32;
   unsigned b = ty * row_tiles + tx;

   return tx < row_tiles && (keep[b / word_bits] >> (b % word_bits)) & 1u;
}

unsigned
sgx544_region_keep(const struct sgx544_tiling *t, const uint32_t *keep, unsigned keep_row_tiles,
                   uint32_t *rgn)
{
   const unsigned coord = SGX544_TILE_PX / t->split / SGX544_RGN_COORD_PX;
   const unsigned mt_entries = t->mt_x * t->mt_y;
   unsigned walked = 0;

   for (unsigned m = 0; m * mt_entries < t->entries; m++) {
      uint32_t *mt = rgn + SGX544_RGN_ENTRY_WORDS * m * mt_entries;
      int first = -1, last = -1;

      /* the macrotile's first and last entries inside the target: the TA's marks */
      for (unsigned j = 0; j < mt_entries; j++)
         if (!(mt[SGX544_RGN_ENTRY_WORDS * j] & SGX544_RGN_W0_OUTSIDE_FLAG)) {
            if (first < 0)
               first = j;
            last = j;
         }
      for (unsigned j = 0; j < mt_entries; j++) {
         uint32_t *e = mt + SGX544_RGN_ENTRY_WORDS * j;
         unsigned tx = FIELD_GET(SGX544_RGN_W0_X_MASK, e[0]) / coord,
                  ty = FIELD_GET(SGX544_RGN_W0_Y_MASK, e[0]) / coord;

         if (e[0] & SGX544_RGN_W0_OUTSIDE_FLAG)
            continue;
         if (!keep || (int)j == first || (int)j == last ||
             keep_tile(keep, keep_row_tiles, tx, ty)) {
            walked++;
            continue;
         }
         e[0] |= SGX544_RGN_W0_OUTSIDE_FLAG;
         e[SGX544_RGN_W1_WORD] = 0;
      }
   }
   return walked;
}

/* SGX544_CORES's value for one core (sgx544_region_cores) */
#define SGX544_CORES_ALONE 1

unsigned
sgx544_dev_cores(unsigned num_cores)
{
   return num_cores && num_cores <= SGX544_TA_CORES_MAX ? num_cores : SGX544_TA_CORES_DEFAULT;
}

unsigned
sgx544_region_cores(unsigned num_cores, bool ta)
{
   const char *env = getenv("SGX544_CORES");
   unsigned cores = sgx544_dev_cores(num_cores);
   int want = env ? atoi(env) : 0;

   /* SGX544_CORES=1: one array, the TA on core 0 alone and core 1's 3D walking an empty one
    * (the kernel's one-array form), to time a core against both. Read each frame */
   if (want == SGX544_CORES_ALONE)
      return SGX544_CORES_ALONE;
   if (want > SGX544_CORES_ALONE && (unsigned)want <= cores)
      cores = want;
   return ta ? cores : 1;
}

uint32_t
sgx544_region_core_bytes(const struct sgx544_tiling *t)
{
   uint32_t bytes = t->entries * SGX544_RGN_ENTRY_WORDS * sizeof(uint32_t);

   return (bytes + SGX544_RGN_CORE_ALIGN - 1) / SGX544_RGN_CORE_ALIGN * SGX544_RGN_CORE_ALIGN;
}

uint32_t
sgx544_region_core_stride(const struct sgx544_tiling *t, unsigned cores)
{
   static_assert(SGX544_RGN_ENTRIES_MAX * SGX544_RGN_ENTRY_WORDS * 4u <= SGX544_RGN_CORE_STRIDE_MAX,
                 "the largest array within the stride's limit");
   return cores > 1 ? sgx544_region_core_bytes(t) : 0;
}

void
sgx544_stream(uint32_t isp_va, uint32_t request_base, uint32_t out[SGX544_STREAM_WORDS])
{
   out[0] = SGX544_STREAM_RAW_HEAD;
   out[1] = SGX544_STREAM_RAW_OBJ_ENTRY;
   out[2] = SGX544_STREAM_PTR_B26_FLAG |
            FIELD_PREP(SGX544_STREAM_PTR_DWORDS_MASK, (isp_va - request_base) / sizeof(uint32_t));
   out[3] = SGX544_STREAM_RAW_TERMINATE;
}

static uint32_t
vtx_coord(float px)
{
   return SGX544_OBJ_VTX_BIAS + (uint32_t)(px * SGX544_OBJ_VTX_SUBPIXELS);
}

uint32_t
sgx544_ispa(unsigned dcmp, bool depth_write)
{
   return (SGX544_OBJ_ISP_RAW_A_CLEAR & ~(SGX544_ISPA_DCMP_MASK | SGX544_ISPA_DWRITE_OFF_FLAG)) |
          FIELD_PREP(SGX544_ISPA_DCMP_MASK, dcmp) |
          (depth_write ? 0 : SGX544_ISPA_DWRITE_OFF_FLAG);
}

uint32_t
sgx544_ispb(int factor, int units)
{
   factor = CLAMP(factor, SGX544_ISPB_OFFSET_VAL_MIN, SGX544_ISPB_OFFSET_VAL_MAX);
   units = CLAMP(units, SGX544_ISPB_OFFSET_VAL_MIN, SGX544_ISPB_OFFSET_VAL_MAX);
   return SGX544_OBJ_ISP_RAW_B_CLEAR |
          FIELD_PREP(SGX544_ISPB_FACTOR_MASK, (uint32_t)factor & SGX544_ISPB_OFFSET_VAL_MASK) |
          FIELD_PREP(SGX544_ISPB_UNITS_MASK, (uint32_t)units & SGX544_ISPB_OFFSET_VAL_MASK);
}

void
sgx544_isp_vis(struct sgx544_isp *isp, unsigned vis)
{
   if (!vis)
      return;
   isp->ispa |= SGX544_ISPA_VIS_TEST_FLAG | SGX544_ISPA_VIS_SET_FLAG;
   /* (wider than the known field for a probe's index alone: the driver's own are below 8) */
   isp->ispb = (isp->ispb & ~SGX544_ISPB_VIS_INDEX_MASK) |
               FIELD_PREP(SGX544_ISPB_VIS_INDEX_MASK, vis - 1);
}

uint32_t
sgx544_ispa_pass(unsigned dcmp, bool depth_write, unsigned pass_type)
{
   return (sgx544_ispa(dcmp, depth_write) & ~SGX544_ISPA_PASS_TYPE_MASK) |
          FIELD_PREP(SGX544_ISPA_PASS_TYPE_MASK, pass_type);
}

bool
sgx544_object(const uint32_t pds_words[SGX544_OBJ_PDS_WORDS], unsigned temps, uint32_t color,
              const struct sgx544_vertex v[SGX544_OBJ_VERTICES], uint32_t out[SGX544_OBJ_WORDS])
{
   unsigned n = 0;

   memcpy(out, pds_words, SGX544_OBJ_PDS_WORDS * sizeof(*out));
   /* the object's task takes its window from its own word 1 */
   if (!sgx544_pctl_window(pds_words[SGX544_OBJ_PCTL_WORD], temps, &out[SGX544_OBJ_PCTL_WORD]))
      return false;
   n = SGX544_OBJ_PDS_WORDS;
   for (unsigned i = 0; i < SGX544_OBJ_VERTICES; i++) {
      out[n++] = SGX544_F32_RAW_ONE; /* 1/w: a host-written vertex has w 1 */
      out[n++] = color;
   }
   out[n++] = SGX544_OBJ_ISP_RAW_A_CLEAR;
   out[n++] = SGX544_OBJ_ISP_RAW_B_CLEAR;
   out[n++] = SGX544_OBJ_ISP_RAW_C_CLEAR;
   out[n++] = SGX544_OBJ_FMT_RHW_FLAG |
              FIELD_PREP(SGX544_OBJ_FMT_WORDS_MASK, SGX544_OBJ_TSP_WORDS);
   out[n++] = SGX544_OBJ_SETS_COLOR_FLAG;
   for (unsigned i = 0; i < SGX544_OBJ_VERTICES; i++) {
      out[n++] = FIELD_PREP(SGX544_OBJ_VTX_X_MASK, vtx_coord(v[i].x)) |
                 FIELD_PREP(SGX544_OBJ_VTX_Y_MASK, vtx_coord(v[i].y));
      out[n++] = f32_bits(v[i].z);
   }
   assert(n == SGX544_OBJ_WORDS);
   return true;
}

/* -------------------------------------------------------------- a frame */

/* SGX_DEBUG=hosttime: CLOCK_MONOTONIC in ns (sgx544_frame.time_region) */
static uint64_t
frame_now_ns(void)
{
   const uint64_t ns_per_s = 1000000000ull;
   struct timespec ts;

   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * ns_per_s + ts.tv_nsec;
}

int
sgx544_frame_ta(struct sgx544_frame *f)
{
   struct sgx544_tiling t;
   unsigned tx, ty;
   uint32_t term_w0, bound;

   f->n_kicks = 0;
   if (!f->n_draws && !f->ta_pass)
      return 0;
   /* the stream goes in the caller's room, which holds every draw's */
   if (!f->vdm || f->vdm_words_max < SGX544_TA_STREAM_WORDS(f->n_draws) ||
       (f->n_draws && !f->draws))
      return -E2BIG;
   if (!sgx544_tiling(f->width, f->height, f->samples, &t))
      return -E2BIG;
   /* (32-pixel units at 4x too, as the TA's last-tile register: a guess for this one) */
   tx = t.tiles_x / t.split, ty = t.tiles_y / t.split;

   /* the terminate frame's programs: the terminate (pa1 the region bound),
    * the state update, both running the terminate task, and the empty
    * update */
   term_w0 = sgx544_vtx_doutu_w0(&f->vcode, f->va.use_ta_terminate, 0);
   bound = FIELD_PREP(SGX544_TA_BOUND_X_MASK, tx - 1) | FIELD_PREP(SGX544_TA_BOUND_Y_MASK, ty - 1);
   sgx544_ta_wk_pds(SGX544_TA_TERM_RAW_PA0, bound, term_w0, f->ta_terminate);
   sgx544_ta_wk_pds(SGX544_TA_UPDATE_RAW_PA0, 0, term_w0, f->ta_update);
   sgx544_ta_doutu_pds(sgx544_vtx_doutu_w0(&f->vcode, f->va.use_ta_empty, 0), f->ta_empty);

   /* one stream: per draw its state update and the draw, then the
    * terminate frame, which the closing kick runs alone (round 34) */
   f->n_vdm = 0;
   for (unsigned i = 0; i < f->n_draws; i++) {
      struct sgx544_ta_draw *d = &f->draws[i];
      unsigned rows, in = 0;

      if (!d->n_idx || d->n_idx > SGX544_VDM_DRAW_W0_COUNT_MASK)
         return -EINVAL;
      /* the first draw sends the whole block */
      if (!d->block_words || d->block_words > SGX544_TA_BLOCK_WORDS_MAX ||
          (!i && d->block_words < SGX544_TA_BLOCK_WORDS))
         return -EINVAL;
      sgx544_ta_doutu_pds(sgx544_vtx_doutu_w0(&f->vcode, d->use_state, 0), d->state_pds);
      d->n_vertex_pds =
         sgx544_vertex_pds(d->streams, d->n_streams,
                           sgx544_vtx_doutu_w0(&f->vcode, d->use_vertex, d->vs_temps),
                           d->vertex_pds, &rows);
      if (!d->n_vertex_pds)
         return -E2BIG;
      /* the attributes' registers, to the last one a DMA writes, in vec4s: an attribute of
       * fewer dwords still takes 4 (sgx544-a31.md, stock vertex fetch) */
      for (unsigned k = 0; k < d->n_streams; k++)
         in = MAX2(in, d->streams[k].reg + d->streams[k].dwords);
      in = DIV_ROUND_UP(in, SGX544_VTX_ATTR_REGS) * SGX544_VTX_ATTR_REGS;
      /* the window holds the attributes and the program's temporaries as
       * the DOUTU allocates them, in fours: with 8 attribute dwords and 10
       * temporaries a window of 18 left attribute dwords 6-7 stale, 20 read
       * them (sgx544-a31.md round 33) */
      unsigned temps = (d->vs_temps + SGX544_DOUTU_TEMPS_PER_UNIT - 1) /
                       SGX544_DOUTU_TEMPS_PER_UNIT * SGX544_DOUTU_TEMPS_PER_UNIT;

      in += temps;
      if (in > SGX544_VDM_DRAW_WINDOW_REGS_MAX) {
         mesa_loge("sgx: SGX544: the vertex task window is %u registers (%u attribute dwords + "
                   "%u temporaries); more than %u is refused",
                   in, in - temps, temps, SGX544_VDM_DRAW_WINDOW_REGS_MAX);
         return -E2BIG;
      }

      /* the state update (the block's size in 4-dword units), the draw */
      sgx544_vdm_state(SGX544_VDM_TYPE_VAL_STATE, d->pds_state,
                       SGX544_PDS_ROW_WORDS * SGX544_TA_DOUTU_PDS_DATA_ROWS,
                       SGX544_VDM_STATE_RAW_TA_BLOCK, SGX544_VDM_STATE_INDEX_VAL_BLOCK,
                       DIV_ROUND_UP(d->block_words, SGX544_VDM_STATE_SIZE_UNIT_DWORDS),
                       f->vdm + f->n_vdm);
      f->n_vdm += SGX544_VDM_ENTRY_WORDS;
      sgx544_vdm_draw_prim(d->prim, d->n_idx, d->idx_va, d->pds_vertex, rows, in, d->vs_out,
                           f->vdm + f->n_vdm);
      f->n_vdm += SGX544_VDM_DRAW_WORDS;
   }
   f->kicks[f->n_kicks++] = f->va.stream;
   f->kicks[f->n_kicks++] = f->va.stream + f->n_vdm * sizeof(uint32_t);
   sgx544_ta_terminate_frame(f->va.pds_ta_empty, f->va.pds_ta_update, f->va.pds_ta_terminate,
                             f->vdm + f->n_vdm);
   f->n_vdm += SGX544_TA_TERM_FRAME_WORDS;
   f->vdm[f->n_vdm++] = SGX544_VDM_RAW_END;
   assert(f->n_vdm == SGX544_TA_STREAM_WORDS(f->n_draws));
   return 0;
}

int
sgx544_frame_3d(struct sgx544_frame *f)
{
   struct sgx544_tiling *t = &f->tiling;
   uint32_t pctl, sec_w0;
   struct sgx544_pe_tasks pe;

   if (!sgx544_tiling(f->width, f->height, f->samples, t))
      return -E2BIG;
   /* the forms that name the end task or the second store task need them placed */
   if ((f->sec_end || f->pe_form >= SGX544_PE_FORM_VAL_END_TASK) && !f->va.use_end)
      return -EINVAL;
   if (f->pe_form >= SGX544_PE_FORM_VAL_STORE2 && !f->va.use_store2)
      return -EINVAL;
   sec_w0 = sgx544_doutu_w0(&f->code, f->sec_end ? f->va.use_end : f->va.use_nop, 0);
   /* the background: the secondary runs fa440700; nop [end], the primary
    * the clear's pixel task, which uses no temporaries, or the load's */
   if (!sgx544_nop_task(f->nop) ||
       !(f->load ? sgx544_load_program(f->width, f->height, f->pixel)
                 : sgx544_clear_program(f->clear_argb, f->pixel)) ||
       !(f->no_color ? sgx544_store2_task(f->va.target, f->width, f->height, f->width, f->eot)
                      : sgx544_eot_task(f->va.target, f->width, f->height, f->width, f->samples,
                                        f->eot)) ||
       !sgx544_eor_task(f->eor))
      return -EINVAL;
   static_assert(SGX544_PRIMARY_ITERATED_WORDS >= SGX544_PRIMARY_WORDS,
                 "the frame's primary holds either program");
   static_assert(SGX544_PRIMARY_CODE_WORD + 3u <= SGX544_PRIMARY_WORDS,
                 "the load's primary (DOUTU, one DOUTI, HALT) is in the words written");
   if (f->load) {
      /* the position into pa0-pa1, the target's words into sa0-sa3 */
      const struct sgx544_iter pos = {SGX544_LOAD_POS_SET, SGX544_LOAD_POS_COMPS};

      f->n_secondary = sgx544_pixel_secondary(f->load_tex, SGX544_LOAD_SA_BASE,
                                              SGX544_TEX_WORDS_PER_SAMPLE,
                                              sec_w0, f->secondary);
      if (!f->n_secondary ||
          !sgx544_primary_iterated(sgx544_doutu_w0(&f->code, f->va.use_pixel, SGX544_LOAD_TEMPS),
                                   &pos, 1, f->primary) ||
          !sgx544_pctl_iterated(SGX544_LOAD_TEMPS, pos.comps, 1, &pctl))
         return -E2BIG;
      pctl |= SGX544_PCTL_SECONDARY_FLAG;
   } else {
      f->n_secondary = sgx544_secondary(sec_w0, f->secondary);
      sgx544_primary_untextured(sgx544_doutu_w0(&f->code, f->va.use_pixel, 0), f->primary);
      if (!sgx544_pctl(0, &pctl))
         return -E2BIG;
   }
   pctl = (pctl & ~f->probe_pctl_clear) | f->probe_pctl_or;
   sgx544_bg_block(f->va.pds_secondary, pctl, f->va.pds_primary, f->width, f->height, f->bg);
   if (f->load) /* the load's secondary is SGX544_TEX_WORDS_PER_SAMPLE DOUTA rows and the DOUTU's */
      f->bg[SGX544_BG_SECONDARY_WORD] =
         sgx544_pixel_secondary_word(f->va.pds_secondary, SGX544_TEX_WORDS_PER_SAMPLE);
   pe = (struct sgx544_pe_tasks){
      .eot_w0 = sgx544_doutu_w0(&f->code, f->va.use_eot,
                                f->probe_eot_temps ? f->probe_eot_temps : SGX544_EOT_TEMPS),
      .eor_w0 = sgx544_doutu_w0(&f->code, f->va.use_eor, SGX544_EOR_REGS),
      .end_w0 = f->va.use_end ? sgx544_doutu_w0(&f->code, f->va.use_end, 0) : 0,
      .store2_w0 = f->va.use_store2
                      ? sgx544_doutu_w0(&f->code, f->va.use_store2, SGX544_STORE2_TEMPS)
                      : 0,
   };
   if (!sgx544_pixel_event_form(&pe, f->pe_form, f->pixel_event))
      return -EINVAL;
   uint64_t t0 = f->time_region ? frame_now_ns() : 0;
   const struct sgx544_rgn_key key = {
      .valid = true,
      .split = t->split,
      .tiles_x = t->tiles_x,
      .tiles_y = t->tiles_y,
      .stream_off = f->va.streams - sgx544_req_base(f->va.bg_block),
      .ta = f->n_kicks != 0,
   };
   struct sgx544_rgn_key *kept = &f->rgn_kept;

   /* the last frame's array when its inputs were these and it walked every tile; with its
    * streams elsewhere (another ring slot's layout), their offsets moved by as much */
   if (f->reuse_region && !f->keep && kept->valid && kept->split == key.split &&
       kept->tiles_x == key.tiles_x &&
       kept->tiles_y == key.tiles_y && kept->ta == key.ta) {
      const uint32_t moved = key.stream_off - kept->stream_off;

      if (moved)
         for (unsigned i = 0; i < t->entries; i++) {
            uint32_t *e = f->rgn + SGX544_RGN_ENTRY_WORDS * i;

            if (!(e[0] & SGX544_RGN_W0_OUTSIDE_FLAG))
               e[SGX544_RGN_W1_WORD] += moved;
         }
      kept->stream_off = key.stream_off;
      f->walked_tiles = kept->walked_tiles;
   } else {
      sgx544_region_array(t, f->va.streams, sgx544_req_base(f->va.bg_block), f->rgn);
      /* with a TA stage the TA writes the first and last marks (the blit's
       * arr=1 under a draw) */
      if (f->n_kicks)
         for (unsigned i = 0; i < t->entries; i++)
            f->rgn[SGX544_RGN_ENTRY_WORDS * i] &=
               ~(SGX544_RGN_W0_FIRST_FLAG | SGX544_RGN_W0_B28_FLAG | SGX544_RGN_W0_B31_FLAG);
      f->walked_tiles = sgx544_region_keep(t, f->keep, f->keep_row_tiles, f->rgn);
      /* a partial render's array is its own */
      *kept = key;
      kept->valid = !f->keep;
      kept->walked_tiles = f->walked_tiles;
   }
   if (f->time_region)
      f->ns_region += frame_now_ns() - t0;
   /* every core's array starts as these words (the blit's rcs=) */
   f->region_cores = sgx544_region_cores(f->dev_cores, f->n_kicks);
   f->job = (struct sgxws_sgx544_job){
      .bg_block = f->va.bg_block,
      .pds_secondary = f->va.pds_secondary,
      .pds_primary = f->va.pds_primary,
      .pixel_event = f->va.pds_event,
      .pixel_event_rows = SGX544_PE_ROWS,
      .region_headers = f->va.region_headers,
      .region_core_stride = sgx544_region_core_stride(t, f->region_cores),
      .last_tile_x = t->tiles_x / t->split - 1,
      .last_tile_y = t->tiles_y / t->split - 1,
      /* a depth clear is the render's background depth (round 35) */
      .bg_depth = f->clear_depth_write ? f->clear_depth : SGX544_BG_DEPTH,
      .n_kicks = f->n_kicks,
      .width = f->width,
      .height = f->height,
   };
   memcpy(f->job.kicks, f->kicks, f->n_kicks * sizeof(f->kicks[0]));
   return 0;
}

int
sgx544_frame_clear_objects(struct sgx544_frame *f)
{
   const struct sgx544_vertex tri[SGX544_OBJ_VERTICES] = {
      {0, 0, SGX544_BG_DEPTH},
      {SGX544_OBJ_CLEAR_TRI_PX, 0, SGX544_BG_DEPTH},
      {0, SGX544_OBJ_CLEAR_TRI_PX, SGX544_BG_DEPTH},
   };
   uint32_t base = sgx544_req_base(f->va.bg_block);
   uint32_t isp = f->va.object + SGX544_OBJ_ISP_FIRST_WORD * sizeof(uint32_t);

   /* the object runs the background's programs: its PDS words are the
    * block's, its window sized for the clear's task */
   if (!sgx544_object(f->bg, 0, f->clear_argb, tri, f->object))
      return -E2BIG;
   if (!sgx544_tiling(f->width, f->height, f->samples, &f->tiling))
      return -E2BIG;
   f->n_streams = f->tiling.tiles_x * f->tiling.tiles_y;
   /* the last frame's streams when there were as many: the same, or (the object elsewhere)
    * each one's words written again over the zeros it keeps */
   if (f->reuse_streams && f->streams_kept.valid && f->streams_kept.n_streams == f->n_streams) {
      if (f->streams_kept.isp_off != isp - base)
         for (unsigned k = 0; k < f->n_streams; k++)
            sgx544_stream(isp, base, f->streams + k * SGX544_STREAM_STRIDE_WORDS);
      f->streams_kept.isp_off = isp - base;
      return 0;
   }
   /* (the tiles' streams only: the array has room for the largest target, 256 KiB) */
   memset(f->streams, 0, f->n_streams * SGX544_STREAM_STRIDE_WORDS * sizeof(*f->streams));
   for (unsigned k = 0; k < f->n_streams; k++)
      sgx544_stream(isp, base, f->streams + k * SGX544_STREAM_STRIDE_WORDS);
   f->streams_kept = (struct sgx544_streams_key){
      .valid = true,
      .n_streams = f->n_streams,
      .isp_off = isp - base,
   };
   return 0;
}
