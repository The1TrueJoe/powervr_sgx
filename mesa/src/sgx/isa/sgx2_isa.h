/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * USSE2 (SGX544) instructions of the classes sgx2.xml describes: the
 * encoder and disassembler generated from it, and a text assembler. The
 * text notation is sgx.xml's (README.md), with the differences sgx2.xml's
 * header lists.
 *
 * Operands are given by slot: dst, src[0] (src0, or ld/st's base), src[1]
 * (src1), src[2] (src2). Fields a form doesn't have are ignored. The dot
 * products take A in src[0] and B (i0 or i1) in src[1]; the class 0x08
 * moves their x,y pair in src[1] and their z,w pair in src[2].
 */

#ifndef SGX2_ISA_H
#define SGX2_ISA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "sgx2-isa-enums.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Bit helpers, as Linux's, where the platform has none. */
#ifndef BIT
#define BIT(n) (1u << (n))
#endif
#ifndef GENMASK
#define GENMASK(h, l) ((~0u >> (31 - (h))) & (~0u << (l)))
#endif
#ifndef BIT_ULL
#define BIT_ULL(n) (1ull << (n))
#endif
#ifndef GENMASK_ULL
#define GENMASK_ULL(h, l) ((~0ull >> (63 - (h))) & (~0ull << (l)))
#endif
#ifndef FIELD_PREP
#define FIELD_PREP(m, v) (((v) << __builtin_ctzll(m)) & (m))
#endif
#ifndef FIELD_GET
#define FIELD_GET(m, v) (((v) & (m)) >> __builtin_ctzll(m))
#endif

/* The class, h27-31 of an instruction (bits 59-63, low word first). */
#define SGX2_ISA_CLASS_MASK      GENMASK_ULL(63, 59)
#define SGX2_ISA_CLASS_VAL_FMA   0x00
#define SGX2_ISA_CLASS_VAL_FALU  0x01 /* fmul fadd fsub ffrc fdsx fdsy fmin fmax fdp2 */
#define SGX2_ISA_CLASS_VAL_F16   0x02 /* fmul16 fadd16 fsubfl16 fsub16b fsub16 fmin16 fmax16 fdp4_16 */
#define SGX2_ISA_CLASS_VAL_FDP   0x03 /* fdp3 fdp4, and c03 */
#define SGX2_ISA_CLASS_VAL_FDUAL 0x04 /* fdual (h22 clear) */
#define SGX2_ISA_CLASS_VAL_SEL   0x05 /* sel */
#define SGX2_ISA_CLASS_VAL_FSCALAR 0x06 /* frcp frsq flog2 fexp2 */
#define SGX2_ISA_CLASS_VAL_MOVE07 0x07 /* move (h22 clear), movp (h22 set) */
#define SGX2_ISA_CLASS_VAL_MOVE  0x08 /* pck vmov movi */
#define SGX2_ISA_CLASS_VAL_SMP   0x1c /* smp */

/* Class 0x01's sub-op (l12-14), and fsub's negate of b (h5). */
#define SGX2_ISA_FALU_OP_MASK        GENMASK_ULL(14, 12)
#define SGX2_ISA_FALU_OP_VAL_MUL     0
#define SGX2_ISA_FALU_OP_VAL_ADD     1
#define SGX2_ISA_FALU_OP_VAL_FRC     2
#define SGX2_ISA_FALU_OP_VAL_DSX     3
#define SGX2_ISA_FALU_OP_VAL_DSY     4
#define SGX2_ISA_FALU_OP_VAL_MIN     5
#define SGX2_ISA_FALU_OP_VAL_MAX     6
#define SGX2_ISA_FALU_OP_VAL_OP7     7
#define SGX2_ISA_FALU_NEGB_SHIFT     37
#define SGX2_ISA_FALU_NEGB_FLAG      BIT_ULL(SGX2_ISA_FALU_NEGB_SHIFT)

/*
 * Class 0x02 (fmul16 fadd16 fsubfl16 fsub16b fsub16 fmin16 fmax16 fdp4_16, the
 * four-lane F16 ops; hardware, A31, superopt4 probe r5, superopt5 probe r6 and
 * superopt6 probe r7, 2026-12-28): the op is l12-14 (SGX2_ISA_F16_OP_VAL_*),
 * B's select per lane (sel[k]), its x y z w halves or a constant, and A's
 * swizzle code (f16.asw). sgx2.xml's #f16 has the fields.
 */
#define SGX2_ISA_F16_OP_MASK         GENMASK_ULL(14, 12)
#define SGX2_ISA_F16_OP_VAL_MUL      0 /* A * B */
#define SGX2_ISA_F16_OP_VAL_ADD      1 /* A + B */
#define SGX2_ISA_F16_OP_VAL_SUBFLOOR 2 /* B - floor(A) */
#define SGX2_ISA_F16_OP_VAL_SUB_B    3 /* B - A, the same values as op 4 */
#define SGX2_ISA_F16_OP_VAL_SUB      4 /* B - A */
#define SGX2_ISA_F16_OP_VAL_MIN      5 /* min(A, B) */
#define SGX2_ISA_F16_OP_VAL_MAX      6 /* max(A, B) */
#define SGX2_ISA_F16_OP_VAL_DOT4     7 /* A.B in every lane the mask enables */
#define SGX2_ISA_F16_LANES           4
#define SGX2_ISA_F16_BSEL_VAL_X      0
#define SGX2_ISA_F16_BSEL_VAL_Y      1
#define SGX2_ISA_F16_BSEL_VAL_Z      2
#define SGX2_ISA_F16_BSEL_VAL_W      3
#define SGX2_ISA_F16_BSEL_VAL_ZERO   4 /* 0.0 */
#define SGX2_ISA_F16_BSEL_VAL_ONE    5 /* 1.0 */
#define SGX2_ISA_F16_BSEL_VAL_TWO    6 /* 2.0 (probable) */
#define SGX2_ISA_F16_BSEL_VAL_HALF   7 /* 0.5 */
#define SGX2_ISA_F16_BSEL_MAX        7
#define SGX2_ISA_F16_BSEL_LO_MASK    BIT(0)        /* lanes 2 and 3: l21, h18 */
#define SGX2_ISA_F16_BSEL_HI_MASK    GENMASK(2, 1) /* h2-3, h21-22 */
#define SGX2_ISA_F16_ASW_VAL_XXXX    0
#define SGX2_ISA_F16_ASW_VAL_XYZW    4
#define SGX2_ISA_F16_ASW_VAL_YZWW    5
#define SGX2_ISA_F16_ASW_VAL_YZXZ    12
#define SGX2_ISA_F16_ASW_MAX         31
#define SGX2_ISA_F16_WMASK_VAL_XYZW  0xf
#define SGX2_ISA_F16_PAIR_MAX        63 /* the six-bit pair numbers */

/* Class 0x06's op (h9-10). */
#define SGX2_ISA_FSCALAR_OP_MASK     GENMASK_ULL(42, 41)
#define SGX2_ISA_FSCALAR_OP_VAL_RCP  0
#define SGX2_ISA_FSCALAR_OP_VAL_RSQ  1
#define SGX2_ISA_FSCALAR_OP_VAL_LOG2 2
#define SGX2_ISA_FSCALAR_OP_VAL_EXP2 3

/*
 * Class 0x03: the width h20-22 (struct sgx2_isa_instr's width; the other
 * codes are the class's other ops, c03), A's lane selects (sel[]), B's
 * order l18-21 (border) and B, i0 or i1 (l28).
 */
#define SGX2_ISA_FDP_WIDTH_MASK      GENMASK_ULL(54, 52)
#define SGX2_ISA_FDP_WIDTH_VAL_DP3   0
#define SGX2_ISA_FDP_WIDTH_VAL_DP4   1
#define SGX2_ISA_FDP_WIDTH_VAL_MAX   7

/*
 * Class 0x04, fdual (usse2-isa.md "Class 0x04: fdual"): the primary op
 * (l18-19 | h11 << 2), the secondary op (h12-14), and the field limits.
 */
#define SGX2_ISA_FDUAL_POP_VAL_OP0   0 /* wrote 0 (open) */
#define SGX2_ISA_FDUAL_POP_VAL_DP3   1 /* A.xyz . B.xyz */
#define SGX2_ISA_FDUAL_POP_VAL_SSQ   2 /* A.xyz . A.xyz */
#define SGX2_ISA_FDUAL_POP_VAL_MUL   3 /* A * B per lane, into a pair */
#define SGX2_ISA_FDUAL_POP_VAL_MAD   4 /* A0 * B0 + i2.x */
#define SGX2_ISA_FDUAL_POP_VAL_ADD   5 /* A0 + B0 */
#define SGX2_ISA_FDUAL_POP_VAL_MUL1  6 /* A0 * B0 */
#define SGX2_ISA_FDUAL_POP_VAL_SUB   7 /* A0 - B0 */
#define SGX2_ISA_FDUAL_SOP_VAL_MAD   0 /* S * B0 + i0.x */
#define SGX2_ISA_FDUAL_SOP_VAL_DP3   1
#define SGX2_ISA_FDUAL_SOP_VAL_SSQ   2
#define SGX2_ISA_FDUAL_SOP_VAL_MUL   3 /* S * B0 */
#define SGX2_ISA_FDUAL_SOP_VAL_ADD   4 /* S + B0 */
#define SGX2_ISA_FDUAL_SOP_VAL_MOV   5
#define SGX2_ISA_FDUAL_SOP_VAL_RSQ   6
#define SGX2_ISA_FDUAL_SOP_VAL_RCP   7
#define SGX2_ISA_FDUAL_REG_MAX       127 /* S and a one-register destination: 7 bits */
#define SGX2_ISA_FDUAL_PAIR_MAX      127 /* op 3's destination: l21-27 count pairs */
#define SGX2_ISA_FDUAL_IREG_MAX      3   /* ai, bi, sd: i0-i3 */
#define SGX2_ISA_FDUAL_ASW_MAX       7   /* h6-8 */
#define SGX2_ISA_FDUAL_BSW_MAX       15  /* h2-5 */
#define SGX2_ISA_FDUAL_SMASK_MAX     7   /* l7-9: x y z */
#define SGX2_ISA_FDUAL_ROUTE_MAX     3   /* l16-17 */
/* class 0x04's form bit: h22 set is the raw unknown.c04 */
#define SGX2_ISA_C04_FORM_RAW_FLAG   GENMASK_ULL(54, 54)
/*
 * Class 0x07 (usse2-isa.md "0x07 on hardware"): the field limits, the
 * banks and the internal registers' destination numbers.
 */
#define SGX2_ISA_LMOV_MASK_MAX       15 /* l24-27: x y z w */
#define SGX2_ISA_LMOV_D_MAX          63 /* l18-23 */
#define SGX2_ISA_LMOV_D_VAL_I0       60 /* 60-63 are i0-i3 */
#define SGX2_ISA_LMOV_BANK_MAX       3
#define SGX2_ISA_LMOV_BANK_VAL_R     0
#define SGX2_ISA_LMOV_BANK_VAL_O     1
#define SGX2_ISA_LMOV_BANK_VAL_PA    2
#define SGX2_ISA_LMOV_BANK_VAL_SA    3 /* source: the constant bank; destination: nothing seen */
#define SGX2_ISA_LMOV_SV_MAX         31 /* move: l7-11, fours */
#define SGX2_ISA_LMOV_SP_MAX         63 /* movp: l0-5, pairs */
#define SGX2_ISA_LMOV_C_MAX          3  /* move: l6 * 2 + h3 */
#define SGX2_ISA_LMOV_RPT_MAX        3  /* h12-13: count - 1 */
#define SGX2_ISA_FDP_SEL_VAL_X       0
#define SGX2_ISA_FDP_SEL_VAL_W       3
#define SGX2_ISA_FDP_SEL_VAL_ZERO    4 /* the product reads 0 */
#define SGX2_ISA_FDP_SEL_VAL_MAX     7
#define SGX2_ISA_FDP_BORDER_VAL_XYZW 4
#define SGX2_ISA_FDP_BORDERS         16
#define SGX2_ISA_FDP_B_VAL_MAX       1 /* i0, i1 */
#define SGX2_ISA_FDP_LANES           4

/*
 * Class 0x08: h22 splits pck (clear) from vmov (set); vmov into r124-r127
 * is movi i0-i3. Output lane 0's select is l0 (low bit) and l7 (high bit):
 * sel[0]'s two bits. The write mask h2-5 has a bit per lane (wmask).
 */
#define SGX2_ISA_MOVE_FLOAT_SHIFT    54
#define SGX2_ISA_MOVE_FLOAT_FLAG     BIT_ULL(SGX2_ISA_MOVE_FLOAT_SHIFT)
#define SGX2_ISA_MOVE_SEL0_LO_MASK   GENMASK(0, 0)
#define SGX2_ISA_MOVE_SEL0_HI_MASK   GENMASK(1, 1)
#define SGX2_ISA_MOVE_SEL_VAL_W      3
#define SGX2_ISA_MOVE_WMASK_VAL_XYZW 0xf
#define SGX2_ISA_MOVE_LANES          4
#define SGX2_ISA_MOVI_DST_VAL_I0     124 /* r124 is i0, r127 i3 */
#define SGX2_ISA_I_REGS              4
/* i<n> in a slot without the i bank is r(124 + n); under format select r(60 + n) */
#define SGX2_ISA_I0_REG_NUM          124
#define SGX2_ISA_I0_REG_NUM_FMT      60

/*
 * Operand number fields (NUM | BANK << 7 | EXT << 9): the largest number a
 * field holds, plainly, under format select and as an F16 register half; g<n>
 * is n + 64 in the c/g bank; a negative immediate is its two's complement in
 * the field's 7 bits, down to -64; a bitwise class's src2 takes 16 bits.
 */
#define SGX2_ISA_OPND_NUM_MAX        127
#define SGX2_ISA_OPND_NUM_FMT_MAX    63
#define SGX2_ISA_OPND_NUM_F16_MAX    31
#define SGX2_ISA_OPND_G_BASE_NUM     64
#define SGX2_ISA_OPND_G_NUM_MAX      63
#define SGX2_ISA_OPND_IMM_NEG_MASK   GENMASK(6, 0)
#define SGX2_ISA_OPND_IMM_NEG_MIN    (-64)
#define SGX2_ISA_OPND_IMM_NEG_BITS   7
#define SGX2_ISA_OPND_IMM_WIDE_BITS  16
#define SGX2_ISA_OPND_IMM_WIDE_MAX   GENMASK(15, 0)
/* an indexed operand: offset, index bank and index register (idx1, idx2) */
#define SGX2_ISA_OPND_IX_BANK_MAX    3
#define SGX2_ISA_OPND_IX_REG_MIN     1
#define SGX2_ISA_OPND_IX_REG_MAX     2

/* test without a destination: its dst field holds nodst, by default this */
#define SGX2_ISA_TEST_NODST_VAL_DEFAULT 0x280
#define SGX2_ISA_TEST_NODST_MAX      GENMASK(9, 0)

/* ISA_GPU_ID() is the core's number * 100 (54400 for the SGX544) */
#define SGX2_ISA_GPU_ID_PER_CORE     100

/* br's target is signed, ba's unsigned, both 20 bits */
#define SGX2_ISA_BRANCH_TARGET_BITS  20
/* ldr's and str's index, and emit's immediate, are 14 bits */
#define SGX2_ISA_IMM14_MAX           GENMASK(13, 0)
#define SGX2_ISA_EMIT_N_MAX          GENMASK(2, 0)
/* rpt=n, up to 16; the integer and lowp classes' field is 3 bits */
#define SGX2_ISA_RPT_MAX             16
#define SGX2_ISA_RPT_INT_MAX         8

/* the other fields' widths, as the assembler checks them */
#define SGX2_ISA_DRC_MAX             1
#define SGX2_ISA_CHAN_MAX            GENMASK(2, 0)
#define SGX2_ISA_H12_15_MAX          GENMASK(3, 0)
#define SGX2_ISA_ROT_MAX             GENMASK(4, 0)
#define SGX2_ISA_HI_MAX              GENMASK(2, 0)
#define SGX2_ISA_CI_MAX              1
#define SGX2_ISA_F2_15_MAX           GENMASK(2, 0)
#define SGX2_ISA_F2_15_IMA16_MAX     GENMASK(1, 0)
#define SGX2_ISA_MOVE07_SLOT_MAX     GENMASK(2, 0)
#define SGX2_ISA_MOVE07_OSEL_MAX     GENMASK(1, 0)
#define SGX2_ISA_SEL_REG_MAX         127
#define SGX2_ISA_LIM_MAX             GENMASK(3, 0)

/* smlsi's operands: bit 8 set, a swizzle of 2-bit lanes; else a signed 8-bit step */
#define SGX2_ISA_SMLSI_SWIZZLE_SHIFT 8
#define SGX2_ISA_SMLSI_SWIZZLE_FLAG  BIT(SGX2_ISA_SMLSI_SWIZZLE_SHIFT)
#define SGX2_ISA_SMLSI_STEP_MASK     GENMASK(7, 0)
#define SGX2_ISA_SMLSI_LANE_BITS     2
#define SGX2_ISA_SMLSI_LANE_MASK     GENMASK(1, 0)
#define SGX2_ISA_SMLSI_LANES         4
#define SGX2_ISA_SMLSI_STEP_MIN      (-128)
#define SGX2_ISA_SMLSI_STEP_MAX      255

/*
 * Single-register destination (class 0x08): NUM | BANK << 7, the bank
 * codes as the pair operands' (#sdst).
 */
#define SGX2_ISA_SDST_NUM_MASK       GENMASK(6, 0)
#define SGX2_ISA_SDST_BANK_MASK      GENMASK(8, 7)
#define SGX2_ISA_CLASSES         32

/*
 * Register-pair operands (the float classes): a number field names pair
 * n, the registers 2n and 2n+1, and struct sgx2_isa_src's num is the
 * pair's first register. The operand hierarchies of sgx2.xml take
 * NUM | BANK << 6 (#pdst, #psrc) or NUM | BANK << 6 with a 1-bit bank
 * (#psrc0).
 */
#define SGX2_ISA_REGS_PER_PAIR       2
#define SGX2_ISA_PDST_NUM_MASK       GENMASK(5, 0)
#define SGX2_ISA_PDST_BANK_MASK      GENMASK(7, 6)
#define SGX2_ISA_PSRC_NUM_MASK       GENMASK(5, 0)
#define SGX2_ISA_PSRC_BANK_MASK      GENMASK(7, 6)
#define SGX2_ISA_PSRC0_NUM_MASK      GENMASK(5, 0)
#define SGX2_ISA_PSRC0_BANK_MASK     GENMASK(6, 6)

/* A pair destination's write mask (struct sgx2_isa_instr's wmask). */
#define SGX2_ISA_WMASK_LANE0_SHIFT   0
#define SGX2_ISA_WMASK_LANE0_FLAG    BIT(SGX2_ISA_WMASK_LANE0_SHIFT)
#define SGX2_ISA_WMASK_LANE1_SHIFT   1
#define SGX2_ISA_WMASK_LANE1_FLAG    BIT(SGX2_ISA_WMASK_LANE1_SHIFT)
#define SGX2_ISA_WMASK_VAL_NONE      0
#define SGX2_ISA_WMASK_VAL_XY        3

/* emit's h7 (sa, sgx2.xml), which the immediate's packing once held as its
 * bit 10: the assembler still takes imm with that bit as sa */
#define SGX2_ISA_EMIT_IMM_SA_SHIFT   10
#define SGX2_ISA_EMIT_IMM_SA_FLAG    BIT(SGX2_ISA_EMIT_IMM_SA_SHIFT)
/* emit's target t2, the PDS start: its bank r fields count register pairs */
#define SGX2_ISA_EMIT_TGT_VAL_T2     2

/* an indexed operand's offset: 0-31 without a format select (hardware, usse2-isa.md
 * "Round 4"), 0-7 under one (the SGX545's form) */
#define SGX2_ISA_IX_OFF_MAX          31u
#define SGX2_ISA_IX_FMT_OFF_MAX      7u

enum sgx2_isa_file {
   SGX2_ISA_FILE_NONE = 0,
   SGX2_ISA_FILE_R,   /* temporaries */
   SGX2_ISA_FILE_O,   /* outputs */
   SGX2_ISA_FILE_PA,  /* primary attributes */
   SGX2_ISA_FILE_SA,  /* secondary attributes */
   SGX2_ISA_FILE_IX,  /* ixbank[idx<ixreg> + num] */
   SGX2_ISA_FILE_C,   /* hardware constants c0-c63 */
   SGX2_ISA_FILE_G,   /* special registers */
   SGX2_ISA_FILE_IMM, /* #num */
   SGX2_ISA_FILE_I,   /* internal registers */
   SGX2_ISA_FILE_IDX, /* index registers (destination only) */
   SGX2_ISA_FILE_B3,  /* a pair operand's bank code 3, meaning unknown: b3_<n> */
};

/*
 * What a pair operand's lanes do. A source: a vector (both lanes, no
 * suffix), a broadcast of the pair's first (.x) or second (.y) register,
 * or .vy, a vector with its lane-select bit set. A destination: both
 * lanes, or .x / .y / ._ (struct sgx2_isa_instr's wmask holds the mask).
 */
enum sgx2_isa_lane {
   SGX2_ISA_LANE_XY = 0,
   SGX2_ISA_LANE_X,
   SGX2_ISA_LANE_Y,
   SGX2_ISA_LANE_VY,
   SGX2_ISA_LANE_NONE, /* destination only: ._ */
};

/*
 * Bits with no known meaning, per class: each is a field printed as
 * "<bits>=n" (h9_11=n) when it differs from its usual value, the value
 * every word usse2-isa.md quotes for the class has.
 */
enum sgx2_isa_unnamed {
   SGX2_ISA_UNNAMED_C00_L19_20,
   SGX2_ISA_UNNAMED_C00_H9_11,
   SGX2_ISA_UNNAMED_C00_H14,
   SGX2_ISA_UNNAMED_C00_H16_17,
   SGX2_ISA_UNNAMED_C00_H19_20,
   SGX2_ISA_UNNAMED_C00_H22,
   SGX2_ISA_UNNAMED_C00_H23,
   SGX2_ISA_UNNAMED_C00_H24_26,
   SGX2_ISA_UNNAMED_C01_L15_17,
   SGX2_ISA_UNNAMED_C01_L19_21,
   SGX2_ISA_UNNAMED_C01_H2,
   SGX2_ISA_UNNAMED_C01_H3,
   SGX2_ISA_UNNAMED_C01_H4,
   SGX2_ISA_UNNAMED_C01_H6,
   SGX2_ISA_UNNAMED_C01_H7_8,
   SGX2_ISA_UNNAMED_C01_H9_11,
   SGX2_ISA_UNNAMED_C01_H12,
   SGX2_ISA_UNNAMED_C01_H13,
   SGX2_ISA_UNNAMED_C01_H14,
   SGX2_ISA_UNNAMED_C01_H15,
   SGX2_ISA_UNNAMED_C01_H16_17,
   SGX2_ISA_UNNAMED_C01_H18,
   SGX2_ISA_UNNAMED_C01_H19_20,
   SGX2_ISA_UNNAMED_C01_H21,
   SGX2_ISA_UNNAMED_C01_H22,
   SGX2_ISA_UNNAMED_C01_H23,
   SGX2_ISA_UNNAMED_C01_H24_26,
   SGX2_ISA_UNNAMED_C06_L2_6,
   SGX2_ISA_UNNAMED_C06_L13_20,
   SGX2_ISA_UNNAMED_C06_L27_29,
   SGX2_ISA_UNNAMED_C06_H2,
   SGX2_ISA_UNNAMED_C06_H4_8,
   SGX2_ISA_UNNAMED_C06_H11_22,
   SGX2_ISA_UNNAMED_C06_H23,
   SGX2_ISA_UNNAMED_C06_H24_26,
   SGX2_ISA_UNNAMED_C03_L29,
   SGX2_ISA_UNNAMED_C03_H2_4,
   SGX2_ISA_UNNAMED_C03_H9_10,
   SGX2_ISA_UNNAMED_C03_H11,
   SGX2_ISA_UNNAMED_C03_H12_13,
   SGX2_ISA_UNNAMED_C03_H15,
   SGX2_ISA_UNNAMED_C03_H16,
   SGX2_ISA_UNNAMED_C03_H17_19,
   SGX2_ISA_UNNAMED_C03_H23,
   SGX2_ISA_UNNAMED_C03_H24_26,
   /* class 0x08: C08P_ is pck's only, C08V_ vmov's (and movi's) only */
   SGX2_ISA_UNNAMED_C08_H6,
   SGX2_ISA_UNNAMED_C08_H9_11,
   SGX2_ISA_UNNAMED_C08_H12_15,
   SGX2_ISA_UNNAMED_C08_H16,
   SGX2_ISA_UNNAMED_C08_H17,
   SGX2_ISA_UNNAMED_C08_H19_21,
   SGX2_ISA_UNNAMED_C08_H23,
   SGX2_ISA_UNNAMED_C08_H24_26,
   SGX2_ISA_UNNAMED_C08P_L18,
   SGX2_ISA_UNNAMED_C08P_H7_8,
   SGX2_ISA_UNNAMED_C08V_L18,
   SGX2_ISA_UNNAMED_C08V_H7_8,
   /* smp (0x1c): never set in any quoted word, so usual 0 */
   SGX2_ISA_UNNAMED_C1C_H1,
   SGX2_ISA_UNNAMED_C1C_H5_6,
   SGX2_ISA_UNNAMED_C1C_H19_22,
   /* the vector move (0x07): the bits no varied value explains */
   /* class 0x07: C07M_ is move's (h22 clear) only, C07P_ movp's (h22 set) only */
   SGX2_ISA_UNNAMED_C07M_L0_5,
   SGX2_ISA_UNNAMED_C07M_L12_17,
   SGX2_ISA_UNNAMED_C07M_L28_29,
   SGX2_ISA_UNNAMED_C07M_H2,
   SGX2_ISA_UNNAMED_C07M_H4,
   SGX2_ISA_UNNAMED_C07M_H5,
   SGX2_ISA_UNNAMED_C07M_H6,
   SGX2_ISA_UNNAMED_C07M_H7,
   SGX2_ISA_UNNAMED_C07M_H10,
   SGX2_ISA_UNNAMED_C07M_H11,
   SGX2_ISA_UNNAMED_C07M_H14_16,
   SGX2_ISA_UNNAMED_C07M_H17,
   SGX2_ISA_UNNAMED_C07M_H19,
   SGX2_ISA_UNNAMED_C07M_H21,
   SGX2_ISA_UNNAMED_C07M_H23,
   SGX2_ISA_UNNAMED_C07M_H24,
   SGX2_ISA_UNNAMED_C07M_H25_26,
   SGX2_ISA_UNNAMED_C07P_L6_13,
   SGX2_ISA_UNNAMED_C07P_L14_17,
   SGX2_ISA_UNNAMED_C07P_L30_31,
   SGX2_ISA_UNNAMED_C07P_H2,
   SGX2_ISA_UNNAMED_C07P_H3,
   SGX2_ISA_UNNAMED_C07P_H4,
   SGX2_ISA_UNNAMED_C07P_H5,
   SGX2_ISA_UNNAMED_C07P_H6,
   SGX2_ISA_UNNAMED_C07P_H7,
   SGX2_ISA_UNNAMED_C07P_H9,
   SGX2_ISA_UNNAMED_C07P_H10,
   SGX2_ISA_UNNAMED_C07P_H11,
   SGX2_ISA_UNNAMED_C07P_H14,
   SGX2_ISA_UNNAMED_C07P_H15_16,
   SGX2_ISA_UNNAMED_C07P_H17,
   SGX2_ISA_UNNAMED_C07P_H19,
   SGX2_ISA_UNNAMED_C07P_H21,
   SGX2_ISA_UNNAMED_C07P_H23,
   SGX2_ISA_UNNAMED_C07P_H24,
   SGX2_ISA_UNNAMED_C07P_H25_26,
   /* the select (0x05): the bits no varied value explains */
   SGX2_ISA_UNNAMED_C05_L0_20,
   SGX2_ISA_UNNAMED_C05_L28_31,
   SGX2_ISA_UNNAMED_C05_H0_3,
   SGX2_ISA_UNNAMED_C05_H4,
   SGX2_ISA_UNNAMED_C05_H5_7,
   SGX2_ISA_UNNAMED_C05_H8,
   SGX2_ISA_UNNAMED_C05_H9_11,
   SGX2_ISA_UNNAMED_C05_H12_15,
   SGX2_ISA_UNNAMED_C05_H16_17,
   SGX2_ISA_UNNAMED_C05_H18,
   SGX2_ISA_UNNAMED_C05_H19_26,
   /* the four-lane F16 ops (0x02): the bits no probe explained */
   SGX2_ISA_UNNAMED_C02_H11,
   SGX2_ISA_UNNAMED_C02_H17,
   SGX2_ISA_UNNAMED_C02_H19_20,
   SGX2_ISA_UNNAMED_C02_H23_26,
   /* fdual (0x04): the bits no probe explained */
   SGX2_ISA_UNNAMED_C04_L14_15,
   SGX2_ISA_UNNAMED_C04_L20,
   SGX2_ISA_UNNAMED_C04_L30_31,
   SGX2_ISA_UNNAMED_C04_H0_1,
   SGX2_ISA_UNNAMED_C04_H9,
   SGX2_ISA_UNNAMED_C04_H10,
   SGX2_ISA_UNNAMED_C04_H16_19,
   SGX2_ISA_UNNAMED_C04_H20,
   SGX2_ISA_UNNAMED_C04_H21,
   SGX2_ISA_UNNAMED_C04_H23,
   SGX2_ISA_UNNAMED_C04_H24_25,
   SGX2_ISA_UNNAMED_COUNT,
};

#define SGX2_ISA_C00_L19_20_VAL_USUAL  0
#define SGX2_ISA_C00_H9_11_VAL_USUAL   0
#define SGX2_ISA_C00_H14_VAL_USUAL     0
#define SGX2_ISA_C00_H16_17_VAL_USUAL  0
#define SGX2_ISA_C00_H19_20_VAL_USUAL  0
#define SGX2_ISA_C00_H22_VAL_USUAL     0
#define SGX2_ISA_C00_H23_VAL_USUAL     1
#define SGX2_ISA_C00_H24_26_VAL_USUAL  0

/* class 0x01: where the quoted words differ, the probes' base 08a44185 */
#define SGX2_ISA_C01_L15_17_VAL_USUAL    0
#define SGX2_ISA_C01_L19_21_VAL_USUAL    0
#define SGX2_ISA_C01_H2_VAL_USUAL        1
#define SGX2_ISA_C01_H3_VAL_USUAL        0
#define SGX2_ISA_C01_H4_VAL_USUAL        0
#define SGX2_ISA_C01_H6_VAL_USUAL        0
#define SGX2_ISA_C01_H7_8_VAL_USUAL      3
#define SGX2_ISA_C01_H9_11_VAL_USUAL     0
#define SGX2_ISA_C01_H12_VAL_USUAL       0
#define SGX2_ISA_C01_H13_VAL_USUAL       0
#define SGX2_ISA_C01_H14_VAL_USUAL       1
#define SGX2_ISA_C01_H15_VAL_USUAL       0
#define SGX2_ISA_C01_H16_17_VAL_USUAL    0
#define SGX2_ISA_C01_H18_VAL_USUAL       1
#define SGX2_ISA_C01_H19_20_VAL_USUAL    0
#define SGX2_ISA_C01_H21_VAL_USUAL       1
#define SGX2_ISA_C01_H22_VAL_USUAL       0
#define SGX2_ISA_C01_H23_VAL_USUAL       1
#define SGX2_ISA_C01_H24_26_VAL_USUAL    0

#define SGX2_ISA_C06_L2_6_VAL_USUAL      0
#define SGX2_ISA_C06_L13_20_VAL_USUAL    0
#define SGX2_ISA_C06_L27_29_VAL_USUAL    0
#define SGX2_ISA_C06_H2_VAL_USUAL        0
#define SGX2_ISA_C06_H4_8_VAL_USUAL      0
#define SGX2_ISA_C06_H11_22_VAL_USUAL    0
#define SGX2_ISA_C06_H23_VAL_USUAL       1
#define SGX2_ISA_C06_H24_26_VAL_USUAL    0

/* class 0x03: the hardware probe's dot word 0011a200 18918081 */
#define SGX2_ISA_C03_L29_VAL_USUAL       0
#define SGX2_ISA_C03_H2_4_VAL_USUAL      0
#define SGX2_ISA_C03_H9_10_VAL_USUAL     0
#define SGX2_ISA_C03_H11_VAL_USUAL       0
#define SGX2_ISA_C03_H12_13_VAL_USUAL    0
#define SGX2_ISA_C03_H15_VAL_USUAL       1
#define SGX2_ISA_C03_H16_VAL_USUAL       1
#define SGX2_ISA_C03_H17_19_VAL_USUAL    0
#define SGX2_ISA_C03_H23_VAL_USUAL       1
#define SGX2_ISA_C03_H24_26_VAL_USUAL    0

/* class 0x08: the pack 001d8002 40800c3d and the move 0f998002 40c00dbc */
#define SGX2_ISA_C08_H6_VAL_USUAL        0
#define SGX2_ISA_C08_H9_11_VAL_USUAL     6
#define SGX2_ISA_C08_H12_15_VAL_USUAL    0
#define SGX2_ISA_C08_H16_VAL_USUAL       0
#define SGX2_ISA_C08_H17_VAL_USUAL       0
#define SGX2_ISA_C08_H19_21_VAL_USUAL    0
#define SGX2_ISA_C08_H23_VAL_USUAL       1
#define SGX2_ISA_C08_H24_26_VAL_USUAL    0
#define SGX2_ISA_C08P_L18_VAL_USUAL      1
#define SGX2_ISA_C08P_H7_8_VAL_USUAL     0
#define SGX2_ISA_C08V_L18_VAL_USUAL      0
#define SGX2_ISA_C08V_H7_8_VAL_USUAL     3

/* smp: every quoted word has these clear */
#define SGX2_ISA_C1C_H1_VAL_USUAL        0
#define SGX2_ISA_C1C_H5_6_VAL_USUAL      0
#define SGX2_ISA_C1C_H19_22_VAL_USUAL    0

/*
 * The vector move: the smallest vertex program's word, 83000000
 * 38801521 (gl_Position = a), where the quoted words differ; the page
 * states h8, h10 and h23 are 1 and h6, h7, h21 and h22 are 0 in every
 * word.
 */
/*
 * class 0x07 (c07probe): move's usual word is 38800d00 08f00000 (r0 into
 * i0.w), movp's the compilers' coefficient load 38c04da0 f3f7c2cc.
 */
#define SGX2_ISA_C07M_L0_5_VAL_USUAL 0
#define SGX2_ISA_C07M_L12_17_VAL_USUAL 0
#define SGX2_ISA_C07M_L28_29_VAL_USUAL 0
#define SGX2_ISA_C07M_H2_VAL_USUAL 0
#define SGX2_ISA_C07M_H4_VAL_USUAL 0
#define SGX2_ISA_C07M_H5_VAL_USUAL 0
#define SGX2_ISA_C07M_H6_VAL_USUAL 0
#define SGX2_ISA_C07M_H7_VAL_USUAL 0
#define SGX2_ISA_C07M_H10_VAL_USUAL 1
#define SGX2_ISA_C07M_H11_VAL_USUAL 1
#define SGX2_ISA_C07M_H14_16_VAL_USUAL 0
#define SGX2_ISA_C07M_H17_VAL_USUAL 0
#define SGX2_ISA_C07M_H19_VAL_USUAL 0
#define SGX2_ISA_C07M_H21_VAL_USUAL 0
#define SGX2_ISA_C07M_H23_VAL_USUAL 1
#define SGX2_ISA_C07M_H24_VAL_USUAL 0
#define SGX2_ISA_C07M_H25_26_VAL_USUAL 0
#define SGX2_ISA_C07P_L6_13_VAL_USUAL 0xb
#define SGX2_ISA_C07P_L14_17_VAL_USUAL 0xf
#define SGX2_ISA_C07P_L30_31_VAL_USUAL 3
#define SGX2_ISA_C07P_H2_VAL_USUAL 0
#define SGX2_ISA_C07P_H3_VAL_USUAL 0
#define SGX2_ISA_C07P_H4_VAL_USUAL 0
#define SGX2_ISA_C07P_H5_VAL_USUAL 1
#define SGX2_ISA_C07P_H6_VAL_USUAL 0
#define SGX2_ISA_C07P_H7_VAL_USUAL 1
#define SGX2_ISA_C07P_H9_VAL_USUAL 0
#define SGX2_ISA_C07P_H10_VAL_USUAL 1
#define SGX2_ISA_C07P_H11_VAL_USUAL 1
#define SGX2_ISA_C07P_H14_VAL_USUAL 1
#define SGX2_ISA_C07P_H15_16_VAL_USUAL 0
#define SGX2_ISA_C07P_H17_VAL_USUAL 0
#define SGX2_ISA_C07P_H19_VAL_USUAL 0
#define SGX2_ISA_C07P_H21_VAL_USUAL 0
#define SGX2_ISA_C07P_H23_VAL_USUAL 1
#define SGX2_ISA_C07P_H24_VAL_USUAL 0
#define SGX2_ISA_C07P_H25_26_VAL_USUAL 0

/*
 * The select: the compiler's fif select, dfd41b85 28c40010 (fif and
 * fif_not share it; usse2-isa.md "0x05: select"). h4 and h8 are set in
 * most words and h18 tracks whether the destination is a temporary or
 * an output; none of it varied.
 */
#define SGX2_ISA_C05_L0_20_VAL_USUAL     0x141b85
#define SGX2_ISA_C05_L28_31_VAL_USUAL    0xd
#define SGX2_ISA_C05_H0_3_VAL_USUAL      0
#define SGX2_ISA_C05_H4_VAL_USUAL        1
#define SGX2_ISA_C05_H5_7_VAL_USUAL      0
#define SGX2_ISA_C05_H8_VAL_USUAL        0
#define SGX2_ISA_C05_H9_11_VAL_USUAL     0
#define SGX2_ISA_C05_H12_15_VAL_USUAL    0
#define SGX2_ISA_C05_H16_17_VAL_USUAL    0
#define SGX2_ISA_C05_H18_VAL_USUAL       1
#define SGX2_ISA_C05_H19_26_VAL_USUAL    0x18

/* class 0x02: the base word 00c40081 10a44784 (mul, r pair 3 = r pair 1 * r pair 2) */
#define SGX2_ISA_C02_H11_VAL_USUAL       0
#define SGX2_ISA_C02_H17_VAL_USUAL       0
#define SGX2_ISA_C02_H19_20_VAL_USUAL    0
#define SGX2_ISA_C02_H23_26_VAL_USUAL    1

/*
 * fdual: the census word 100c0080 20807148 (usse2-isa.md "Class 0x04").
 * l14-15, h16-19 and h23 changed nothing seen; l20 put the secondary's
 * result in the destination's first register; l30-31 is S's bank (0 r;
 * 1 read a zero, 2 a large value); h0-1 the destination's bank (only r
 * probed); h9 made A read 0.5; h10 swapped the two results' places;
 * h20 made B read lane x (a fifth bsw bit?); h21 wrote garbage; h24
 * skipped the word (a predicate?).
 */
#define SGX2_ISA_C04_L14_15_VAL_USUAL    0
#define SGX2_ISA_C04_L20_VAL_USUAL       0
#define SGX2_ISA_C04_L30_31_VAL_USUAL    0
#define SGX2_ISA_C04_H0_1_VAL_USUAL      0
#define SGX2_ISA_C04_H9_VAL_USUAL        0
#define SGX2_ISA_C04_H10_VAL_USUAL       0
#define SGX2_ISA_C04_H16_19_VAL_USUAL    0
#define SGX2_ISA_C04_H20_VAL_USUAL       0
#define SGX2_ISA_C04_H21_VAL_USUAL       0
#define SGX2_ISA_C04_H23_VAL_USUAL       1
#define SGX2_ISA_C04_H24_25_VAL_USUAL    0

struct sgx2_isa_unnamed_field {
   const char *field; /* sgx2.xml's field: C<class>[<form>]_<bits> */
   const char *text;  /* the text's name: the bits, h9_11 */
   /* sel's l0_20 usual (0x141b85) needs more than 16 bits */
   uint32_t usual;
   /* the one form that has it (SGX2_ISA_OPC_NONE: every form of the class) */
   enum sgx2_isa_opc opc;
};

extern const struct sgx2_isa_unnamed_field
   sgx2_isa_unnamed_fields[SGX2_ISA_UNNAMED_COUNT];

/* The class an unnamed field belongs to, and the largest value it holds. */
unsigned sgx2_isa_unnamed_class(enum sgx2_isa_unnamed u);
unsigned sgx2_isa_unnamed_max(enum sgx2_isa_unnamed u);

/* The class of a float form's words; SGX2_ISA_CLASSES for the others. */
unsigned sgx2_isa_opc_class(enum sgx2_isa_opc opc);

enum sgx2_isa_fmt {
   SGX2_ISA_FMT_NONE = 0,
   SGX2_ISA_FMT_F16,
   SGX2_ISA_FMT_C10,
};

/* phas.i's fields (sgx2.xml): the pc l0-17, the temporaries in fours h0-7, the wait h8-9
 * (h8-10 in phas.i [end]) */
#define SGX2_ISA_PHAS_PC_MAX        GENMASK(17, 0)
#define SGX2_ISA_PHAS_TEMPS4_MAX    GENMASK(7, 0)
#define SGX2_ISA_PHAS_WAIT_MAX      GENMASK(1, 0)
#define SGX2_ISA_PHAS_END_WAIT_MAX  GENMASK(2, 0)
#define SGX2_ISA_PHAS_TEMPS_PER_UNIT 4u

/* ldr and str (sgx2.xml): an immediate index is 14 bits (l0-6, l14-20), str's immediate data
 * the 7 bits of l7-13 (sgx544-a31.md "The core register store's forms") */
#define SGX2_ISA_CREG_INDEX_MAX     GENMASK(13, 0)
/* lock #n / release #n: eight locks, n in l4-6 (usse2-isa.md "lock and release") */
#define SGX2_ISA_LOCKS              8u
/* the MOE values of smoa (signed 10 bits), smr, smbo (12 bits) and imo (signed 12 bits) */
#define SGX2_ISA_MOE_VALUE_MIN      (-2048)
#define SGX2_ISA_MOE_VALUE_MAX      4095
/* class 0x16's form, h20-21 (b52-53): 0 adif / adifsum, 1 and 2-3 the two raw unknown forms */
#define SGX2_ISA_C16_FORM_MASK      GENMASK_ULL(53, 52)
#define SGX2_ISA_C16_FORM_ADIF      0u
#define SGX2_ISA_C16_FORM_UNKNOWN_B 1u
#define SGX2_ISA_CREG_DATA_IMM_MAX  GENMASK(6, 0)

struct sgx2_isa_src {
   uint8_t file;   /* enum sgx2_isa_file */
   uint8_t fmt;    /* enum sgx2_isa_fmt: number bit 6 under test's fmt */
   uint8_t half;   /* F16 half (0 lo, 1 hi) */
   uint8_t ixbank; /* IX: 0 r, 1 o, 2 pa, 3 sa */
   uint8_t ixreg;  /* IX: 1 or 2 */
   bool neg;       /* ima16 / ima32 src2; fma srca (the product) and addend */
   bool abs;       /* fma */
   uint8_t lane;   /* enum sgx2_isa_lane: pair operands */
   uint32_t num;   /* register, constant, immediate, or IX offset */
   /* the text's suffix when it isn't a lane (.xyzw): the assembler's, for
    * the forms that read it into sel[], border or wmask */
   char sfx[SGX2_ISA_FDP_LANES + 1];
};

struct sgx2_isa_instr {
   enum sgx2_isa_opc opc;

   /* Common */
   uint8_t pred; /* the class's predicate field (enum sgx2_isa_pred3/pred2) */
   bool skipinv, nosched, syncs, fmt, moe;
   bool end_guess; /* h18: ends the program in nop and pck; unconfirmed in the others */
   uint8_t rpt;    /* repeat count; 0 and 1 both mean once */
   uint8_t drc;

   struct sgx2_isa_src dst, src[3];

   /* test / testmask */
   uint8_t alu;   /* enum sgx2_isa_test_alu */
   uint8_t tcond; /* enum sgx2_isa_test_cond */
   uint8_t pdst, chan, ttype;
   uint8_t h12_15;   /* meaning unknown on USSE2 */
   bool has_nodst;   /* without a destination, the dst field holds nodst */
   uint16_t nodst;   /* (default 0x280 when has_nodst is false) */
   bool f2_0;

   /* smp */
   uint8_t dim, lod, cfmt; /* the dimension, the lod mode, the
                              coordinate format */

   /* the lane move (0x07, move and movp): the lane mask, the destination
    * and its bank, the source's bank, its vector (move: fours; movp: the
    * pair) and component (move), the repeat count - 1, and the flags */
   struct {
      uint8_t mask, d, db, sb, sv, c, rpt;
      bool f16, x1, end, stop;
   } lmov;

   /* the select (0x05): the mask register, the condition and the
    * destination, a plain register number (r124-r127 are i0-i3) */
   uint8_t selreg;

   /*
    * The lowp classes (sop2, sopwm, the sop3 family, dot, fpma):
    * each select is a value and a complement flag ("1-x").
    */
   uint8_t c0, c1, c2, a0, a1, a2, asel;
   bool c0c, c1c, c2c, a0c, a1c, a2c, aselc;
   uint8_t cop, aop;
   bool cs1c, as1c, aneg, arev, cneg;
   uint8_t l1, l2, lcs, p; /* lrp1, sop3x */
   bool l1c, l2c;
   bool f4, f6, s1c, s2c, s1ac; /* dot */
   uint8_t dcs, das;            /* dot color / alpha scale */
   uint8_t mask;                /* sopwm write mask */

   /* bitwise */
   bool inv, partial;
   uint8_t rot;

   /* ld / st */
   uint8_t am, size;
   bool range, preinc, postinc, f2_2, f2_3, f2_9, f3_13;

   /* special */
   int32_t target;
   bool link, f1_22, syncend, xsyncend, f2_26, f3_5;
   int16_t v[4];   /* smlsi values */
   bool swzf[4];   /* smlsi: the value is a swizzle */
   uint8_t lim[3]; /* smlsi */
   uint8_t am4[4]; /* smoa: the four 2-bit modes (h14-15, h12-13, h10-11, h8-9) */
   bool s0f13;     /* adifsum: h15 (the SGX545's, not run on the hardware) */
   uint32_t imm;   /* limm, emit, ldr's and str's immediate index */
   uint8_t path;   /* idf: h14 */
   /* phas.i: target is the next phase's pc; its temporaries in fours and the wait */
   uint8_t temps4, wait;
   /* emit */
   uint8_t tgt; /* the target, enum sgx2_emit_tgt (h14-15) */
   bool f10, f12, f13, f3_20;
   bool emit_sa; /* h7: the emitted program's DOUTD loads the core's secondaries */
   /* wdf: h19, the control a stock program was seen to carry on a wait (usse2-isa.md
    * "A sampled texel as a float"); no wait was found in the texel-arithmetic
    * programs (sgx544-a31.md), so the compiler does not set it */
   bool tex_f32;
   uint8_t n;   /* h0-1 plus h9 */

   /* ima16 / imae / ima32 */
   bool sat, sgn, dflag1, s0hi, s1hi, s2hi, cout, cin, negp;
   uint8_t f2_15, f1, f2, t2, hi, cin3, ci;

   /* float classes */
   /* SGX2_ISA_WMASK_LANE0_FLAG | ..._LANE1_FLAG; classes 0x02 and 0x08:
    * bit k writes lane k */
   uint8_t wmask;
   bool h13;      /* fma: moves a product source's lane 1 */
   bool h21;      /* the bitwise classes' h21: no effect seen (usse2-isa.md "Round 5") */
   uint8_t width;  /* class 0x03's h20-22: SGX2_ISA_FDP_WIDTH_VAL_* */
   /* class 0x03: A's lane select per product (SGX2_ISA_FDP_SEL_VAL_*);
    * class 0x08: the input lane per output lane, x y z w = 0-3;
    * class 0x02: B's select per lane (SGX2_ISA_F16_BSEL_VAL_*) */
   uint8_t sel[SGX2_ISA_FDP_LANES];
   uint8_t border; /* class 0x03: B's order, l18-21 */
   /* class 0x02 (fmul16/fadd16): A's swizzle code (SGX2_ISA_F16_ASW_VAL_*;
    * XYZW, not 0, is the identity) */
   struct {
      uint8_t asw;
   } f16;
   /* class 0x04 (fdual): the ops (SGX2_ISA_FDUAL_*_VAL_*), the primary's
    * internal sources and their orders, the secondary's internal
    * destination and lanes, the routing, and the primary's negate */
   struct {
      uint8_t pop, sop, ai, asw, bi, bsw, sd, smask, route;
      bool neg;
   } fdual;
   /* the unnamed fields, each as its value XOR its usual value, so a
    * zeroed struct holds the usual word */
   uint32_t unnamed[SGX2_ISA_UNNAMED_COUNT];

   /* unknown: the raw words, low word in bits 0-31 */
   uint64_t raw;
};

/*
 * Class 0x03 with h20-21 = 3, the staged multiply-add (fmad4; usse2-isa.md,
 * "Class 0x03 with h20-21 = 3"; hardware, the o0 probes 2026-12-17): dst =
 * A * B + C into a pair, A a four-register run from a pair, B and C internal
 * registers. Each source has a five-bit code (0-3 one lane for both, 4 x y,
 * 11 z w, ...) in the dot's fields: A's in sel[0] and sel[1]'s low two bits,
 * C's register in sel[2]'s low two bits and its code in sel[2]'s bit 2,
 * sel[3] and the width's bit 2 (h22), B's in border and h2 (B's register is
 * src[1], its bit 1 l29). C's abs and negate are h3 and h4. h11 as every probe had
 * it (SGX2_ISA_FMAD_H11_VAL_PROBED) is the caller's. The mask h7-8 is fma's (wmask):
 * the probes wrote lane 0 alone with 1, lane 1 alone with 2.
 */
#define SGX2_ISA_FDP_WIDTH_VAL_FMAD     3
#define SGX2_ISA_FMAD_WIDTH_FORM_MASK   3 /* the width's bits that make the form */
#define SGX2_ISA_FMAD_WIDTH_C4_SHIFT    2
#define SGX2_ISA_FMAD_CODE_BIT4_SHIFT   4
#define SGX2_ISA_FMAD_CODE_SEL_BITS     3
#define SGX2_ISA_FMAD_CODE_SEL_MASK     7
#define SGX2_ISA_FMAD_CODE_BORDER_MASK  15
#define SGX2_ISA_FMAD_C_REG_MASK        3
#define SGX2_ISA_FMAD_C_CODE_SHIFT      2
#define SGX2_ISA_FMAD_H2_4_B4_FLAG      1 /* h2 */
#define SGX2_ISA_FMAD_H2_4_C_ABS_FLAG   2 /* h3 */
#define SGX2_ISA_FMAD_H2_4_C_NEG_FLAG   4 /* h4 */
#define SGX2_ISA_FMAD_H11_VAL_PROBED    1 /* every probe had it (read later: probable) */
#define SGX2_ISA_FMAD_CODES             32
#define SGX2_ISA_FMAD_A_CODES           64 /* A's field has a sixth bit, l11 (open) */
#define SGX2_ISA_FMAD_B_REG_HIGH_SHIFT  1 /* B's register bit 1 is l29 */
/*
 * Class 0x03 with h20-22 = 6, the two-source multiply (usse2-isa.md, "Class 0x03 width 6";
 * oracle, nothing run): dst = A * B, A a run (its pair, bank and five-bit code as fmad's),
 * B an internal register (l28-29, its code in border and h2), no C: l14-17 hold 6, C's
 * register 0 and code 6 as fmad's fields. The mask is h7-10, x to w (wmask, then h9-10);
 * h11 read later.
 */
#define SGX2_ISA_FDP_WIDTH_VAL_MUL      6
#define SGX2_ISA_C03_MUL_C_CODE_VAL     6 /* C's register 0 and code 6: l12-17 as the form holds them */
#define SGX2_ISA_C03_MASK_XY_BITS       2 /* the mask's x, y in wmask (h7-8), z, w in h9-10 */
/* width 2, dst = A + C (usse2-isa.md "Class 0x03 width 2"; oracle): B's fields fixed, its code
 * 7 in border and h2 set (23), C's code four bits (l14-17; h22 is the width's) */
#define SGX2_ISA_FDP_WIDTH_VAL_ADD      2
#define SGX2_ISA_C03_ADD_B_CODE_VAL     23
#define SGX2_ISA_C03_ADD_C_CODES        16

/* whether B is an internal register by l28-29: the multiply-add and the two-source multiply */
static inline bool
sgx2_isa_c03_b_internal(const struct sgx2_isa_instr *I)
{
   return I->opc == SGX2_ISA_OPC_FDP &&
          ((I->width & SGX2_ISA_FMAD_WIDTH_FORM_MASK) == SGX2_ISA_FDP_WIDTH_VAL_FMAD ||
           I->width == SGX2_ISA_FDP_WIDTH_VAL_MUL);
}

static inline bool
sgx2_isa_is_fmad(const struct sgx2_isa_instr *I)
{
   return I->opc == SGX2_ISA_OPC_FDP &&
          (I->width & SGX2_ISA_FMAD_WIDTH_FORM_MASK) == SGX2_ISA_FDP_WIDTH_VAL_FMAD;
}

/* the multiply-add's codes, C's register and C's modifiers into *I (A, B and the
 * destination are its operands) */
static inline void
sgx2_isa_fmad_pack(struct sgx2_isa_instr *I, unsigned acode, unsigned bcode,
                   unsigned creg, unsigned ccode, bool cabs, bool cneg)
{
   I->opc = SGX2_ISA_OPC_FDP;
   I->width = SGX2_ISA_FDP_WIDTH_VAL_FMAD |
              (ccode >> SGX2_ISA_FMAD_CODE_BIT4_SHIFT) << SGX2_ISA_FMAD_WIDTH_C4_SHIFT;
   I->sel[0] = acode & SGX2_ISA_FMAD_CODE_SEL_MASK;
   I->sel[1] = acode >> SGX2_ISA_FMAD_CODE_SEL_BITS;
   I->sel[2] = (creg & SGX2_ISA_FMAD_C_REG_MASK) | (ccode & 1) << SGX2_ISA_FMAD_C_CODE_SHIFT;
   I->sel[3] = (ccode >> 1) & SGX2_ISA_FMAD_CODE_SEL_MASK;
   I->border = bcode & SGX2_ISA_FMAD_CODE_BORDER_MASK;
   I->unnamed[SGX2_ISA_UNNAMED_C03_H2_4] =
      (((bcode >> SGX2_ISA_FMAD_CODE_BIT4_SHIFT) ? SGX2_ISA_FMAD_H2_4_B4_FLAG : 0) |
       (cabs ? SGX2_ISA_FMAD_H2_4_C_ABS_FLAG : 0) | (cneg ? SGX2_ISA_FMAD_H2_4_C_NEG_FLAG : 0)) ^
      SGX2_ISA_C03_H2_4_VAL_USUAL;
}

/* Cores sgx2.xml describes; the value is the core's number. */
enum sgx2_isa_core {
   SGX2_ISA_CORE_SGX544 = 544,
};

/* Whether sgx2.xml describes the core (0 counts as SGX544). */
bool sgx2_isa_core_supported(unsigned core);

/* What sgx2.xml's expressions read as ISA_GPU_ID(): core * 100. */
uint32_t sgx2_isa_gpu_id(unsigned core);

/* The unknown.c<nn> form for a class sgx2.xml doesn't describe, else 0. */
enum sgx2_isa_opc sgx2_isa_unknown_opc(unsigned cls);

/* Encode one instruction for a core (0: SGX544). */
uint64_t sgx2_isa_encode(const struct sgx2_isa_instr *instr, unsigned core);

/* Disassemble n instructions (low word first) to out, one per line. */
void sgx2_disasm(const uint32_t *words, unsigned n, FILE *out, unsigned core);

/*
 * One instruction to a string (no newline); false if no form matched (the
 * string then holds the decoder's message).
 */
bool sgx2_disasm_one(uint64_t word, unsigned core, char *buf, size_t size);

/*
 * Parse one line of the text notation into *instr. Returns false with a
 * message in err on a parse error, for a flag the form has no field for, or
 * for a number its field can't hold. A ';' starts a comment.
 */
bool sgx2_isa_asm_line(const char *line, struct sgx2_isa_instr *instr,
                       char *err, size_t errsize);

#ifdef __cplusplus
}
#endif

#endif
