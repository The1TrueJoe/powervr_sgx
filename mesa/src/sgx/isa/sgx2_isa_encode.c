/*
 * Copyright © 2026 Joseph Telaak
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * Glue for the encoder isaspec generates from sgx2.xml: the leaf selection
 * for each bitset hierarchy, and the helpers the XML's <map> expressions
 * use. Everything about bit positions lives in the XML.
 */

#include <stdlib.h>

#include "sgx2_isa.h"

#include "util/macros.h"

/* gen is what the XML's expressions read as ISA_GPU_ID() (sgx2_isa_gpu_id()). */
struct encode_state {
   uint32_t gen;
};

static inline enum sgx2_isa_opc
__instruction_case(struct encode_state *s, const struct sgx2_isa_instr *instr)
{
   return instr->opc;
}

static inline enum sgx2_isa_case_dst
__dst_case(struct encode_state *s, const struct sgx2_isa_src *o)
{
   switch (o->file) {
   case SGX2_ISA_FILE_R:
      return SGX2_DST_R;
   case SGX2_ISA_FILE_O:
      return SGX2_DST_O;
   case SGX2_ISA_FILE_PA:
      return SGX2_DST_PA;
   case SGX2_ISA_FILE_SA:
      return SGX2_DST_SA;
   case SGX2_ISA_FILE_IX:
      return SGX2_DST_IX;
   case SGX2_ISA_FILE_C:
   case SGX2_ISA_FILE_G:
      return SGX2_DST_G;
   case SGX2_ISA_FILE_IDX:
      return SGX2_DST_IDX;
   case SGX2_ISA_FILE_I:
      return SGX2_DST_I;
   default:
      return SGX2_DST__NONE;
   }
}

static inline enum sgx2_isa_case_src
__src_case(struct encode_state *s, const struct sgx2_isa_src *o)
{
   switch (o->file) {
   case SGX2_ISA_FILE_R:
      return SGX2_SRC_R;
   case SGX2_ISA_FILE_O:
      return SGX2_SRC_O;
   case SGX2_ISA_FILE_PA:
      return SGX2_SRC_PA;
   case SGX2_ISA_FILE_SA:
      return SGX2_SRC_SA;
   case SGX2_ISA_FILE_IX:
      return SGX2_SRC_IX;
   case SGX2_ISA_FILE_C:
   case SGX2_ISA_FILE_G:
      return SGX2_SRC_C;
   case SGX2_ISA_FILE_IMM:
      return SGX2_SRC_IMM;
   case SGX2_ISA_FILE_I:
      return SGX2_SRC_I;
   default:
      return SGX2_SRC__NONE;
   }
}

/* src0 slots have no internal bank: i<n> is r(124 + n). */
static inline enum sgx2_isa_case_src0
__src0_case(struct encode_state *s, const struct sgx2_isa_src *o)
{
   switch (o->file) {
   case SGX2_ISA_FILE_R:
   case SGX2_ISA_FILE_I:
      return SGX2_SRC0_R;
   case SGX2_ISA_FILE_O:
      return SGX2_SRC0_O;
   case SGX2_ISA_FILE_PA:
      return SGX2_SRC0_PA;
   case SGX2_ISA_FILE_SA:
      return SGX2_SRC0_SA;
   default:
      return SGX2_SRC0__NONE;
   }
}

static inline enum sgx2_isa_case_dst1
__dst1_case(struct encode_state *s, const struct sgx2_isa_src *o)
{
   switch (o->file) {
   case SGX2_ISA_FILE_R:
   case SGX2_ISA_FILE_I:
      return SGX2_DST1_R;
   case SGX2_ISA_FILE_PA:
      return SGX2_DST1_PA;
   default:
      return SGX2_DST1__NONE;
   }
}

/* Pair operands: r/o/pa and bank code 3; fma's srca has r and pa only. */
static inline enum sgx2_isa_case_pdst
__pdst_case(struct encode_state *s, const struct sgx2_isa_src *o)
{
   switch (o->file) {
   case SGX2_ISA_FILE_R:
      return SGX2_PDST_R;
   case SGX2_ISA_FILE_O:
      return SGX2_PDST_O;
   case SGX2_ISA_FILE_PA:
      return SGX2_PDST_PA;
   case SGX2_ISA_FILE_B3:
      return SGX2_PDST_B3;
   default:
      return SGX2_PDST__NONE;
   }
}

static inline enum sgx2_isa_case_psrc
__psrc_case(struct encode_state *s, const struct sgx2_isa_src *o)
{
   switch (o->file) {
   case SGX2_ISA_FILE_R:
      return SGX2_PSRC_R;
   case SGX2_ISA_FILE_O:
      return SGX2_PSRC_O;
   case SGX2_ISA_FILE_PA:
      return SGX2_PSRC_PA;
   case SGX2_ISA_FILE_B3:
      return SGX2_PSRC_B3;
   default:
      return SGX2_PSRC__NONE;
   }
}

static inline enum sgx2_isa_case_psrc0
__psrc0_case(struct encode_state *s, const struct sgx2_isa_src *o)
{
   switch (o->file) {
   case SGX2_ISA_FILE_R:
      return SGX2_PSRC0_R;
   case SGX2_ISA_FILE_PA:
      return SGX2_PSRC0_PA;
   default:
      return SGX2_PSRC0__NONE;
   }
}

/* class 0x08's single-register destination: r/o/pa and bank code 3 */
static inline enum sgx2_isa_case_sdst
__sdst_case(struct encode_state *s, const struct sgx2_isa_src *o)
{
   switch (o->file) {
   case SGX2_ISA_FILE_R:
      return SGX2_SDST_R;
   case SGX2_ISA_FILE_O:
      return SGX2_SDST_O;
   case SGX2_ISA_FILE_PA:
      return SGX2_SDST_PA;
   case SGX2_ISA_FILE_B3:
      return SGX2_SDST_B3;
   default:
      return SGX2_SDST__NONE;
   }
}

/* A pair operand's number field: the pair its first register is in. */
static inline uint32_t
sgx2_isa_pair_num(const struct sgx2_isa_src *o)
{
   return o->num / SGX2_ISA_REGS_PER_PAIR;
}

/* A pair source's lane-select bit and vec flag (enum sgx2_isa_lane). */
static inline bool
sgx2_isa_lane_sel(const struct sgx2_isa_src *o)
{
   return o->lane == SGX2_ISA_LANE_Y || o->lane == SGX2_ISA_LANE_VY;
}

static inline bool
sgx2_isa_lane_vec(const struct sgx2_isa_src *o)
{
   return o->lane == SGX2_ISA_LANE_XY || o->lane == SGX2_ISA_LANE_VY;
}

const struct sgx2_isa_unnamed_field
   sgx2_isa_unnamed_fields[SGX2_ISA_UNNAMED_COUNT] = {
#define U(cls, bits, text)                                                     \
   [SGX2_ISA_UNNAMED_##cls##_##bits] = {#cls "_" #bits, text,                  \
                                        SGX2_ISA_##cls##_##bits##_VAL_USUAL}
      U(C00, L19_20, "l19_20"), U(C00, H9_11, "h9_11"),
      U(C00, H14, "h14"),       U(C00, H16_17, "h16_17"),
      U(C00, H19_20, "h19_20"), U(C00, H22, "h22"),
      U(C00, H23, "h23"),       U(C00, H24_26, "h24_26"),
      U(C01, L15_17, "l15_17"),
      U(C01, L19_21, "l19_21"),
      U(C01, H2, "h2"),
      U(C01, H3, "h3"),
      U(C01, H4, "h4"),
      U(C01, H6, "h6"),
      U(C01, H7_8, "h7_8"),
      U(C01, H9_11, "h9_11"),
      U(C01, H12, "h12"),
      U(C01, H13, "h13"),
      U(C01, H14, "h14"),
      U(C01, H15, "h15"),
      U(C01, H16_17, "h16_17"),
      U(C01, H18, "h18"),
      U(C01, H19_20, "h19_20"),
      U(C01, H21, "h21"),
      U(C01, H22, "h22"),
      U(C01, H23, "h23"),
      U(C01, H24_26, "h24_26"),
      U(C06, L2_6, "l2_6"),
      U(C06, L13_20, "l13_20"),
      U(C06, L27_29, "l27_29"),
      U(C06, H2, "h2"),
      U(C06, H4_8, "h4_8"),
      U(C06, H11_22, "h11_22"),
      U(C06, H23, "h23"),
      U(C06, H24_26, "h24_26"),
      U(C03, L29, "l29"),
      U(C03, H2_4, "h2_4"),
      U(C03, H9_10, "h9_10"),
      U(C03, H11, "h11"),
      U(C03, H12_13, "h12_13"),
      U(C03, H15, "h15"),
      U(C03, H16, "h16"),
      U(C03, H17_19, "h17_19"),
      U(C03, H23, "h23"),
      U(C03, H24_26, "h24_26"),
      U(C08, H6, "h6"),
      U(C08, H9_11, "h9_11"),
      U(C08, H12_15, "h12_15"),
      U(C08, H16, "h16"),
      U(C08, H17, "h17"),
      U(C08, H19_21, "h19_21"),
      U(C08, H23, "h23"),
      U(C08, H24_26, "h24_26"),
      U(C1C, H1, "h1"),
      U(C1C, H5_6, "h5_6"),
      U(C1C, H19_22, "h19_22"),
      U(C05, L0_20, "l0_20"),
      U(C05, L28_31, "l28_31"),
      U(C05, H0_3, "h0_3"),
      U(C05, H4, "h4"),
      U(C05, H5_7, "h5_7"),
      U(C05, H8, "h8"),
      U(C05, H9_11, "h9_11"),
      U(C05, H12_15, "h12_15"),
      U(C05, H16_17, "h16_17"),
      U(C05, H18, "h18"),
      U(C05, H19_26, "h19_26"),
      U(C02, H11, "h11"),
      U(C02, H17, "h17"),
      U(C02, H19_20, "h19_20"),
      U(C02, H23_26, "h23_26"),
      U(C04, L14_15, "l14_15"),
      U(C04, L20, "l20"),
      U(C04, L30_31, "l30_31"),
      U(C04, H0_1, "h0_1"),
      U(C04, H9, "h9"),
      U(C04, H10, "h10"),
      U(C04, H16_19, "h16_19"),
      U(C04, H20, "h20"),
      U(C04, H21, "h21"),
      U(C04, H23, "h23"),
      U(C04, H24_25, "h24_25"),
#define UF(cls, bits, text, form)                                              \
   [SGX2_ISA_UNNAMED_##cls##_##bits] = {#cls "_" #bits, text,                  \
                                        SGX2_ISA_##cls##_##bits##_VAL_USUAL,   \
                                        SGX2_ISA_OPC_##form}
      UF(C07M, L0_5, "l0_5", MOVE),
      UF(C07M, L12_17, "l12_17", MOVE),
      UF(C07M, L28_29, "l28_29", MOVE),
      UF(C07M, H2, "h2", MOVE),
      UF(C07M, H4, "h4", MOVE),
      UF(C07M, H5, "h5", MOVE),
      UF(C07M, H6, "h6", MOVE),
      UF(C07M, H7, "h7", MOVE),
      UF(C07M, H10, "h10", MOVE),
      UF(C07M, H11, "h11", MOVE),
      UF(C07M, H14_16, "h14_16", MOVE),
      UF(C07M, H17, "h17", MOVE),
      UF(C07M, H19, "h19", MOVE),
      UF(C07M, H21, "h21", MOVE),
      UF(C07M, H23, "h23", MOVE),
      UF(C07M, H24, "h24", MOVE),
      UF(C07M, H25_26, "h25_26", MOVE),
      UF(C07P, L6_13, "l6_13", MOVP),
      UF(C07P, L14_17, "l14_17", MOVP),
      UF(C07P, L30_31, "l30_31", MOVP),
      UF(C07P, H2, "h2", MOVP),
      UF(C07P, H3, "h3", MOVP),
      UF(C07P, H4, "h4", MOVP),
      UF(C07P, H5, "h5", MOVP),
      UF(C07P, H6, "h6", MOVP),
      UF(C07P, H7, "h7", MOVP),
      UF(C07P, H9, "h9", MOVP),
      UF(C07P, H10, "h10", MOVP),
      UF(C07P, H11, "h11", MOVP),
      UF(C07P, H14, "h14", MOVP),
      UF(C07P, H15_16, "h15_16", MOVP),
      UF(C07P, H17, "h17", MOVP),
      UF(C07P, H19, "h19", MOVP),
      UF(C07P, H21, "h21", MOVP),
      UF(C07P, H23, "h23", MOVP),
      UF(C07P, H24, "h24", MOVP),
      UF(C07P, H25_26, "h25_26", MOVP),
      UF(C08P, L18, "l18", PCK),
      UF(C08P, H7_8, "h7_8", PCK),
      UF(C08V, L18, "l18", VMOV),
      UF(C08V, H7_8, "h7_8", VMOV),
#undef UF
#undef U
};

/* An unnamed field's value in the word: the struct holds it XOR usual. */
#define SGX2_UNNAMED(f)                                                        \
   (src->unnamed[SGX2_ISA_UNNAMED_##f] ^                                       \
    sgx2_isa_unnamed_fields[SGX2_ISA_UNNAMED_##f].usual)

/*
 * The number field: g<n> is n + 64 on the c/g bank, a negative immediate
 * its 7-bit two's complement (the signed immediates of ima16, imae, ...).
 */
static inline uint32_t
sgx2_isa_opnd_num(const struct sgx2_isa_src *o)
{
   switch (o->file) {
   case SGX2_ISA_FILE_G:
      return o->num + SGX2_ISA_OPND_G_BASE_NUM;
   case SGX2_ISA_FILE_IMM:
      return (int32_t)o->num < 0 ? o->num & SGX2_ISA_OPND_IMM_NEG_MASK : o->num;
   default:
      return o->num;
   }
}

static inline uint32_t
sgx2_isa_reg_num(const struct sgx2_isa_src *o)
{
   return o->file == SGX2_ISA_FILE_I ? SGX2_ISA_I0_REG_NUM + o->num : o->num;
}

static inline unsigned
sgx2_isa_rpt(const struct sgx2_isa_instr *instr)
{
   return instr->rpt ? instr->rpt - 1 : 0;
}

/*
 * Operand helpers for the <map>s: encode an operand through its slot's
 * hierarchy and return NUM | BANK << 7 | EXT << 9 (src0: EXT << 8).
 */
#define SGX2_OPND(root, m, o)                                                  \
   ((uint32_t)bitmask_to_uint64_t(                                             \
      encode_##root(s, &(struct bitset_params){.MODE = (m)}, (o))))
#define SGX2_DST(m)    SGX2_OPND(_dst, m, &src->dst)
#define SGX2_SRC(n, m) SGX2_OPND(_src, m, &src->src[n])
#define SGX2_SRC0()    SGX2_OPND(_src0, 0, &src->src[0])
/* smp: the coord and the lod source count pairs in every bank (MODE 4) */
#define SGX2_SRC0P()   SGX2_OPND(_src0, 4, &src->src[0])
/* sgx2.xml's operand MODE 3 (#m-pair): bank r's field counts register pairs */
#define SGX2_MODE_VAL_PAIR_R 3
/* emit.t2: bank r counts register pairs in its three slots */
#define SGX2_EMIT_MODE()                                                       \
   (src->tgt == SGX2_ISA_EMIT_TGT_VAL_T2 ? SGX2_MODE_VAL_PAIR_R : 0)
#define SGX2_ESRC0()   SGX2_OPND(_src0, SGX2_EMIT_MODE(), &src->src[0])
#define SGX2_ESRC(n)   SGX2_SRC(n, SGX2_EMIT_MODE())
/* Pair operands: NUM | BANK << 6 */
#define SGX2_PDST()    SGX2_OPND(_pdst, 0, &src->dst)
#define SGX2_PSRC(n)   SGX2_OPND(_psrc, 0, &src->src[n])
#define SGX2_PSRC0()   SGX2_OPND(_psrc0, 0, &src->src[0])
/* Single-register destination: NUM | BANK << 7 */
#define SGX2_SDST()    SGX2_OPND(_sdst, 0, &src->dst)
#define SGX2_DST1()    SGX2_OPND(_dst1, 0, &src->dst)
#define SGX2_IS_IMM(n) (src->src[n].file == SGX2_ISA_FILE_IMM)
/* Without a destination, test's dst field holds nodst (by default 0x280). */
#define SGX2_TDST(m)                                                           \
   (src->dst.file != SGX2_ISA_FILE_NONE                                        \
       ? SGX2_DST(m)                                                           \
       : (src->has_nodst ? src->nodst : SGX2_ISA_TEST_NODST_VAL_DEFAULT))
/* A named <expr> of the #instruction hierarchy: SGX2_EXPR(__test_mode). */
#define SGX2_EXPR(n) __instruction_expr_##n(s, p, src)
/*
 * test's destination numbers plainly; testmask's as the two classes' sources
 * do (sgx2.xml's #test-mode and #test-dmode).
 */
#define SGX2_TEST_DMODE()                                                      \
   (src->opc == SGX2_ISA_OPC_TEST ? SGX2_EXPR(__test_dmode)                    \
                                  : SGX2_EXPR(__test_mode))

#include "sgx2-isa-encode.h"

uint64_t
sgx2_isa_encode(const struct sgx2_isa_instr *instr, unsigned core)
{
   struct encode_state s = {
      .gen = sgx2_isa_gpu_id(core),
   };

   return bitmask_to_uint64_t(
      encode__instruction(&s, NULL, (struct sgx2_isa_instr *)instr));
}

bool
sgx2_isa_core_supported(unsigned core)
{
   return core == 0 || core == SGX2_ISA_CORE_SGX544;
}

uint32_t
sgx2_isa_gpu_id(unsigned core)
{
   return (core ? core : SGX2_ISA_CORE_SGX544) * SGX2_ISA_GPU_ID_PER_CORE;
}

enum sgx2_isa_opc
sgx2_isa_unknown_opc(unsigned cls)
{
   static const enum sgx2_isa_opc opc[SGX2_ISA_CLASSES] = {
      [0x04] = SGX2_ISA_OPC_UNKNOWN_C04,
      [0x16] = SGX2_ISA_OPC_UNKNOWN_C16,
      [0x17] = SGX2_ISA_OPC_UNKNOWN_C17, [0x1b] = SGX2_ISA_OPC_UNKNOWN_C1B,
   };

   return cls < SGX2_ISA_CLASSES ? opc[cls] : SGX2_ISA_OPC_NONE;
}

/* The field's name is C<class in hex>_<bits>. */
unsigned
sgx2_isa_unnamed_class(enum sgx2_isa_unnamed u)
{
   return strtoul(sgx2_isa_unnamed_fields[u].field + 1, NULL, 16);
}

/* The text's name is l<lo>[_<hi>] or h<lo>[_<hi>]. */
unsigned
sgx2_isa_unnamed_max(enum sgx2_isa_unnamed u)
{
   char *end;
   unsigned lo = strtoul(sgx2_isa_unnamed_fields[u].text + 1, &end, 10);
   unsigned hi = *end == '_' ? strtoul(end + 1, NULL, 10) : lo;

   return GENMASK(hi - lo, 0);
}

unsigned
sgx2_isa_opc_class(enum sgx2_isa_opc opc)
{
   switch (opc) {
   case SGX2_ISA_OPC_FMA:
      return SGX2_ISA_CLASS_VAL_FMA;
   case SGX2_ISA_OPC_FMUL:
   case SGX2_ISA_OPC_FADD:
   case SGX2_ISA_OPC_FSUB:
   case SGX2_ISA_OPC_FFRC:
   case SGX2_ISA_OPC_FDSX:
   case SGX2_ISA_OPC_FDSY:
   case SGX2_ISA_OPC_FMIN:
   case SGX2_ISA_OPC_FMAX:
   case SGX2_ISA_OPC_FDP2:
      return SGX2_ISA_CLASS_VAL_FALU;
   case SGX2_ISA_OPC_FMUL16:
   case SGX2_ISA_OPC_FADD16:
   case SGX2_ISA_OPC_FSUBFL16:
   case SGX2_ISA_OPC_FSUB16B:
   case SGX2_ISA_OPC_FSUB16:
   case SGX2_ISA_OPC_FMIN16:
   case SGX2_ISA_OPC_FMAX16:
   case SGX2_ISA_OPC_FDP4_16:
      return SGX2_ISA_CLASS_VAL_F16;
   case SGX2_ISA_OPC_FRCP:
   case SGX2_ISA_OPC_FRSQ:
   case SGX2_ISA_OPC_FLOG2:
   case SGX2_ISA_OPC_FEXP2:
      return SGX2_ISA_CLASS_VAL_FSCALAR;
   case SGX2_ISA_OPC_FDP:
      return SGX2_ISA_CLASS_VAL_FDP;
   case SGX2_ISA_OPC_FDUAL:
      return SGX2_ISA_CLASS_VAL_FDUAL;
   case SGX2_ISA_OPC_PCK:
   case SGX2_ISA_OPC_VMOV:
      return SGX2_ISA_CLASS_VAL_MOVE;
   case SGX2_ISA_OPC_MOVE:
   case SGX2_ISA_OPC_MOVP:
      return SGX2_ISA_CLASS_VAL_MOVE07;
   case SGX2_ISA_OPC_SEL:
      return SGX2_ISA_CLASS_VAL_SEL;
   case SGX2_ISA_OPC_SMP:
      return SGX2_ISA_CLASS_VAL_SMP;
   default:
      return SGX2_ISA_CLASSES;
   }
}
