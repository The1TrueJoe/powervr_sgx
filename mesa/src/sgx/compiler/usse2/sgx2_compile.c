/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * The USSE2 backend (SGX543/544/554): lowered NIR in, USSE2 words out,
 * encoded through sgx2.xml (sgx2_isa_encode()).
 *
 * It takes the NIR sgx_lower() leaves (out of SSA, vectors in registers,
 * booleans as 1.0 / 0.0 floats) and has four steps:
 *
 *  1. selection: one s2_ins per USSE2 instruction over virtual registers
 *     (vregs). A vreg is a run of consecutive 32-bit registers that starts on
 *     an even register, so component c is lane c & 1 of the vreg's pair c / 2.
 *  2. liveness: one interval per vreg over the linear order. The control
 *     flow the selection takes is acyclic (forward branches only), so the
 *     interval from first to last touch covers every path.
 *  3. allocation: linear scan over register pairs. Every vreg takes whole
 *     pairs, so a pair-numbered class can name any vreg and a class that
 *     writes both lanes of a pair never lands on another value.
 *  4. encoding: operands to registers, labels to branch offsets, the task's
 *     start word before the program; a pixel program ends on its output
 *     instruction (the move to o0, or the blend epilogue's sop2).
 *
 * The facts each step relies on are in docs/porting/cores/usse2-isa.md
 * ("the page" below) and sgx544-a31.md. Register numbering (the page's
 * "Register numbering by class"):
 *  - pairs (field n is r(2n)): fma (0x00), the two-source ops (0x01), the dot
 *    products (0x03), the scalar functions (0x06), the pack's and the move's
 *    sources (0x08), test's sources and all of testmask's operands in bank r;
 *  - single: or, limm, the bitwise classes, the pack's and the move's
 *    destination;
 *  - fields 124-127 are i0-i3 in every class.
 * There is no read-after-write hazard (the page, "Ops on hardware"), so the
 * words follow one another with no nops between a write and a read.
 *
 * What is not known fails the compile with the reason in the log: the select
 * (class 0x05), indexed uniforms, textures, loops, more than one discard (or one
 * outside straight-line code) and clip distances. There is no fallback.
 */

#include <inttypes.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include "util/list.h"
#include "util/macros.h"
#include "util/mesa-blake3.h"
#include "util/os_time.h"
#include "util/ralloc.h"
#include "util/u_cpu_detect.h"
#include "util/u_debug.h"
#include "util/u_dynarray.h"
#include "util/u_math.h"
#include "nir.h"
#include "nir_builder.h"
#include "nir_legacy.h"

#include "sgx2_isa.h"
#include "sgx_priv.h"

/*
 * The pixel task's register window (sgx544-a31.md, "The pixel task's
 * register window"): the temporaries count up from r0 and pa0 sits at the
 * window's top less a fixed pair. The window field (b27-31) reaches 96
 * registers, the stock's limit (the regwin round 2 ran 72), so a program has at
 * most 96 - 2 temporaries; sgx_compile_options.pixel_window_regs sets a smaller
 * window (SGX_FS_WINDOW_MAX, e.g. 28 as before). The winsys checks the exact
 * sum with its iterated registers.
 *
 * A vertex task's window holds its attribute dwords and its temporaries
 * (the VDM draw's IN field, sgx544-a31.md rounds 30 and 33), at most
 * S2_VERTEX_WINDOW_MAX_REGS (sgx544-a31.md round 37). The winsys checks the exact sum
 * per draw; here a program is refused only if its temporaries leave no
 * room for one vec4 attribute.
 */
#define S2_WINDOW_MAX_REGS 96 /* SGX544_PCTL_WINDOW_UNITS_MAX fours */
/* the window the scheduler's search still aims for: 28, the window every program ran
 * in before b30-31 (and a small window leaves room for more tasks); past it a program
 * takes a larger window rather than spilling */
#define S2_SCHED_WINDOW_REGS 28
/* ... and for a program with dependent reads, the window past which such a program slows sharply
 * (sgx544-a31.md "What iterating costs": +4 temporaries past it cost a caustics-only program
 * 2.8 ms, +16 27 ms); the old cost notes' S2_COST_OLD_TEX_FAST_WINDOW_REGS. The 2026-12-26
 * sweeps found reads hidden to a window of 48 (sgx544-timing.md), so this aim is kept only as
 * the search's own target; s2_cost no longer steps here */
#define S2_SCHED_TEX_WINDOW_REGS 24
#define S2_WINDOW_PA_PAIR_REGS 2
/* SGX544_VDM_DRAW_WINDOW_REGS_MAX's value: 36 to 64 confirmed on hardware */
#define S2_VERTEX_WINDOW_MAX_REGS 64
#define S2_VERTEX_ATTR_DWORDS_MIN 4
#define S2_VERTEX_MAX_TEMPS (S2_VERTEX_WINDOW_MAX_REGS - S2_VERTEX_ATTR_DWORDS_MIN)
/* the vertex DOUTU allocates temporaries in fours (SGX544_DOUTU_TEMPS_PER_UNIT) */
#define S2_VERTEX_TEMPS_PER_UNIT 4u

/* IEEE single precision bits, for constants and the bitwise modifiers */
#define S2_F32_SIGN_SHIFT 31
#define S2_F32_SIGN_FLAG BIT(S2_F32_SIGN_SHIFT)
#define S2_F32_MAGNITUDE_MASK GENMASK(30, 0)
#define S2_F32_ZERO_BITS 0x00000000u
#define S2_F32_ONE_BITS  0x3f800000u

/* more IEEE single precision bits, for the integer conversions and the
 * testmask's 1.0 / 0.0 to 0 / ~0 */
#define S2_F32_HALF_BITS     0x3f000000u /* 0.5 */
#define S2_F32_2P16_BITS     0x47800000u /* 65536.0, 2^16 */
#define S2_F32_NEG_2P16_BITS 0xc7800000u /* -65536.0 */
#define S2_F32_2M16_BITS     0x37800000u /* 2^-16 */
/* integer constants of the native-integer selection */
#define S2_INT_ZERO       0u
#define S2_INT_ONE        1u
#define S2_INT_SHIFT_MAX  31u /* a shift count's mask, NIR's mod 32 */
#define S2_INT_HALF_BITS  16u /* the bits in each half of an int32 */
#define S2_INT_LOW16      0xffffu

/*
 * test's and testmask's h12-15 and test's chan: their meaning is not known
 * on USSE2 (the page, "test and testmask"). The values are the compiler's
 * own words': test.fsub.<cond> p0 `a0038006 4888c691` (h12_15=12 chan=1)
 * and testmask.fsub.<cond>.dword `a0138002 78c086a2` (h12_15=8).
 */
/*
 * On hardware (a counted loop's probes): a test with h12_15 = 12 and chan = 1
 * compares BOTH lanes of each source pair and combines them into p0, so
 * lane 1 of a pair nothing wrote made p0 differ per instance (a branch taken
 * in 692 of 4096). h12_15 = 8 with chan = 0 compares lane 0 alone: p0 was
 * uniform, `(p0) br` taken 4096/4096. Every test that feeds a branch uses
 * the one-lane form.
 */
#define S2_TEST_H12_15_VAL_LANE0 8
#define S2_TEST_CHAN_VAL_LANE0 0
/* the test's pdst field (#pn): p0 for branches, p1 for a discard's keep predicate */
#define S2_TEST_PDST_VAL_P0 0u
#define S2_TEST_PDST_VAL_P1 1u
#define S2_TEST_H12_15_VAL_TWO_LANES 12
#define S2_TEST_CHAN_VAL_TWO_LANES 1
#define S2_TESTMASK_H12_15_VAL_CORPUS 8

/*
 * The fract word that ran (the page, "The rounding family"): `00042000
 * 08a44f81`, ffrc o0, r0, r0 with h2 = 0 and h9-11 = 7, gave 0.75 for
 * 2.75. Its two unnamed fields as that word has them.
 */
#define S2_FFRC_C01_H2_VAL_HW 0
#define S2_FFRC_C01_H9_11_VAL_HW 7

/* the one output a pixel program writes: o0 */
#define S2_COLOR_O_REG 0
/*
 * The byte o0's color component k is packed into: the target is BGRA8888
 * (B in byte 0, the word 0xAARRGGBB), stored as o0 holds it with the
 * end-of-tile channel order 0, so the pack's lanes read (z, y, x, w):
 * sgx544-a31.md "Sixteenth round", whose pack a01d0082 40800c3d stored the
 * right color. Lane k packs into byte k (usse2-isa.md "0x08").
 */
static const uint8_t s2_color_byte[4] = {2, 1, 0, 3};
#define S2_COLOR_BYTE_BITS 8u
#define S2_COLOR_ALPHA_COMP 3u /* w */
#define S2_COLOR_WORD_WMASK 0x1u /* a packed target word (rt_packed): output 0's x alone */
/* the color word's alpha byte (component w's, s2_color_byte) */
#define S2_COLOR_ALPHA_MASK GENMASK(31, 24)
/* the vectors only the color reads that a program keeps as their components (S2_VAL_REFS) */
#define S2_COLOR_VECS_MAX 4u
/* a uniform's offset at or past this is a float's bits (nir_lower_int_to_float) */
#define S2_UNIFORM_FLOAT_OFFSET_MIN 0x10000u
/* the most sources an operation folded on constants has (ffma) */
#define S2_FOLD_SRCS_MAX 3u

/*
 * The SGX544's blend epilogue (sgx544-a31.md "Blending and color kept
 * across renders under the stock driver", usse2-isa.md "The lowp classes").
 * A blended draw runs in a translucent pass: o0 starts as the tile's
 * color. The program's color is packed into pa0 instead of o0, and the
 * epilogue's sop2 combines pa0 with o0 into o0. A constant factor or a
 * mixed subtract/reverse-subtract equation is built with sopwm products
 * into r0 and r1, then combined by a final sop2; the blend color is
 * loaded into r2 as an immediate. A color mask keeping some channels
 * (sgx2_blend keep, blending or not) takes the product form too, the
 * products' kept bytes rewritten from the tile by masked sopwms.
 */
enum s2_blend_reg {
   S2_BLEND_COLOR_PA = 0,
   S2_BLEND_SRC_PRODUCT_REG = 0,
   S2_BLEND_DST_PRODUCT_REG = 1,
   S2_BLEND_CONST_REG = 2,
};
#define S2_BLEND_PRODUCT_TEMPS 2u
#define S2_BLEND_CONST_TEMPS 3u

/* sop2 selectors (sgx2.xml #sop2-c1, #sop2-c2, #sop2-a1, #sop2-a2) */
enum s2_sop2_csel {
   S2_SOP2_C_ZERO = 0,
   S2_SOP2_C_S1 = 1,
   S2_SOP2_C_S2 = 2,
   S2_SOP2_C_S1A = 3,
   S2_SOP2_C_S2A = 4,
   S2_SOP2_C_ASAT = 5,
};
enum s2_sop2_asel {
   S2_SOP2_A_ZERO = 0,
   S2_SOP2_A_S1A = 1,
   S2_SOP2_A_S2A = 2,
};
/* sopwm selectors (sgx2.xml #sopwm-c1, #sopwm-c2) */
enum s2_sopwm_sel {
   S2_SOPWM_ZERO = 0,
   S2_SOPWM_ASAT = 1,
   S2_SOPWM_S1 = 2,
   S2_SOPWM_S1A = 3,
   S2_SOPWM_S2 = 6,
   S2_SOPWM_S2A = 7,
};
/* the cop/aop values (#cop4, #aop4) */
enum s2_sop_op {
   S2_SOP_OP_ADD = 0,
   S2_SOP_OP_SUB = 1,
   S2_SOP_OP_MIN = 2,
   S2_SOP_OP_MAX = 3,
};
/* sopwm's byte write mask: all four bytes, the color's three, or the alpha byte alone (bit n
 * is byte n of the packed BGRA8 color, as SGX2_BLEND_KEEP_*_FLAG) */
enum s2_sopwm_wmask {
   S2_SOPWM_WMASK_RGB = 7,
   S2_SOPWM_WMASK_ALPHA = 8,
   S2_SOPWM_WMASK_ALL = 15,
};

/*
 * Uniform components, one SA register each, from sa10 in both stages: the
 * compiler's first uniform is sa10 over a base of 9 in a pixel program (its
 * table's slot 1) and its vertex matrix sa10-sa25 over a base of 10
 * (sgx544-a31.md "Constants and the secondary program", usse2-isa.md
 * "Vertex programs from the compiler"). The or class's sa field counts
 * single registers and ends at sa127.
 */
#define S2_SA_FIRST_UNIFORM_REG 10
#define S2_SA_LAST_REG 127
/* a constant-table record for one f32 component (sgx_const_map.fmt) */
#define S2_CONST_FMT_VAL_F32 1
/* a literal's record: the driver writes its value into the slot (sgx_const_map fmt 0x11, k unused) */
#define S2_CONST_FMT_VAL_LITERAL 0x11u
#define S2_CONST_K_VAL_LITERAL   0xffffu
/* the literals a program keeps in sa (pairsa) */
#define S2_LITS_MAX 64u
/* iregs: the internal registers a chain takes, i0-i2 (the reference compiler leaves i3 alone) */
#define S2_IREGS_POOL 3u

/* gl_PointSize is clamped with fmin (usse2-isa.md, "Where the outputs go");
 * the limit is the one the USSE1 path uses, 511.0: the SGX544's own is not
 * known */
#define S2_POINT_SIZE_MAX_BITS 0x43ff8000u

/* the input mask's words (sgx_shader.in_mask): pa0-pa127 */
#define S2_PA_MASK_WORDS 4
#define S2_PA_MASK_WORD_BITS 32

/* a pair source's forms (enum sgx2_isa_lane), as a mask */
#define S2_FORM_VEC_FLAG BIT(SGX2_ISA_LANE_XY)
#define S2_FORM_X_FLAG BIT(SGX2_ISA_LANE_X)
#define S2_FORM_Y_FLAG BIT(SGX2_ISA_LANE_Y)
/* .vy for a word writing lane 0 alone: the vector form with the source's lane select set, so
 * lane 0 reads the pair's second register (fma's sela l18 and selb l21, hardware: usse2-isa.md
 * "fma on hardware" F24-F29; what lane 1 then reads differs by slot, so no word writing lane 1
 * takes it) */
#define S2_FORM_VY_LANE0_FLAG BIT(SGX2_ISA_LANE_VY)
/* the slot reads bank 3 as sa too (the class 0x00 srcb and addend, the class 0x01 operands and the
 * class 0x03 A: usse2-isa.md "Banks for sa, constants and immediates", from the reference
 * compiler's words, not yet on hardware; SGX_COMPILER_DEBUG=pairsa) */
#define S2_FORM_SA_FLAG BITFIELD_BIT(7)

#define S2_LANES 2 /* registers per pair */
#define S2_PAIR_LANES_MASK 0x3u /* a pair's two registers */
#define S2_VEC4 4

enum s2_file {
   S2_NONE = 0,
   S2_V,   /* vreg n, component comp */
   S2_PA,  /* primary attribute n (an iterated input) */
   S2_O,   /* output n */
   S2_I,   /* internal register n */
   S2_SA,  /* secondary attribute n (a uniform component) */
   S2_K,   /* a 32-bit constant, n its bits: no register until legalized */
   S2_IMM, /* an immediate field, n */
   S2_G,   /* special register g<n> */
   S2_SPILL, /* the spill pair: n S2_SPILL_BASE_REG or S2_SPILL_OFFSET_REG, two temporaries
              * placed past the allocator's (s2_allocate) */
};

struct s2_ref {
   uint8_t file;
   bool neg, abs;
   unsigned n;
   unsigned comp;
   /* S2_K: 1 + the uniform component whose value it is, when that value is the component's own
    * (sgx_compile_options.uniform_distinct); 0 for a literal and a shared value */
   uint16_t own;
   /* S2_K: a uniform's immediate (uniform_immediates), which specpatch may patch in the words: never
    * one of the secondary's literals (sec_sa) */
   bool uni;
   /* S2_PA: named as the register will be in the program, never moved by a merged sample's
    * layout (s2_sample_layout): the color's pa0 (s2_color_pa) */
   bool final_pa;
};

enum s2_ins_kind {
   S2_INS_ALU,
   S2_INS_LABEL,
   S2_INS_BR,
};

struct s2_ins {
   struct list_head link;
   uint8_t kind;
   unsigned label;
   /* the word's fields; operand files and numbers come from dst/src */
   struct sgx2_isa_instr in;
   struct s2_ref dst, src[3];
   unsigned ip;
   bool spill_packed; /* an `l` spill's offset limm: the slot bytes go in its high half */
   bool feedback; /* a discard's feedback nop (SGX_BLOCK_FEEDBACK) */
   bool dep_coord; /* a copy of a dependent read's coordinate into its pa (s2_coalesce_copies) */
   bool helper;    /* runs on a quad's uncovered pixels too (s2_mark_helpers) */
   uint8_t tex_base; /* a limm of a texture's address: its unit + 1 (sgx_shader.tex_base) */
   bool lit_mask;    /* a limm of s2_copy's sign or magnitude mask: a literal, never a uniform's */
   bool even_word;   /* a cube form's read (coordpropcube): at an even word (s2_place_even) */
};

struct s2_vreg {
   unsigned size; /* registers */
   int *pairs;    /* the pair holding each two registers, -1 unplaced */
   int *pfirst, *plast; /* live range of each pair, -1 unused */
   bool contig;   /* its pairs must be in a row (a four-register run) */
   unsigned min_reg; /* not placed below this register (the dependent read's state probe) */
   bool spill_tmp; /* made by the spiller (a reload or a stored definition): never spilled */
   /* not placed in dead pa (s2_pa_reuse_scan): a dependent read's coordinate whose texel comes back
    * in temporaries (s2_emit_dep_tex) */
   bool no_pa_reuse;
   bool ssa;       /* an SSA value's: written by its one ALU instruction, then only read */
   /* a value held out of order (s2_plan_layouts): component c in register perm[c] of the
    * vreg, else component c in register c */
   bool permuted;
   uint8_t perm[S2_VEC4];
};

/*
 * Pair copies a block has made (s2_pair_src): the lanes of a source no form
 * reads as they are (a swizzle across pairs, a constant, a uniform) copied
 * into a pair of their own. A later operand with the same lanes reads that
 * pair again. Only sources nothing writes afterwards are kept: constants,
 * uniforms, SSA values, and pa while no dependent read writes it. The list
 * is emptied at every label, branch and block.
 */
#define S2_COPY_CACHE_MAX 32u
/* a copy is read again only this many instructions after its last read: past that, copying
 * again costs less than the pair it holds all the while */
#define S2_COPY_REUSE_WINDOW_INS 16u
/* a constant's copy, one register read as a broadcast, holds less for longer */
#define S2_COPY_REUSE_WINDOW_K_INS 32u

/*
 * A pixel program whose window costs more than full speed (s2_slow_window: past
 * S2_COST_FULL_SPEED_WINDOW_REGS, or 96) is selected again holding
 * fewer registers (sgx2_compile_lowered, which keeps the cheaper by s2_cost): copies read
 * again over a quarter of the distance, or not at all (each operand copied where it is
 * read), and no srcb run across two of a value's pairs (which keeps them in a row).
 */
#define S2_LEAN_NO_REUSE_FLAG    BITFIELD_BIT(0)
#define S2_LEAN_NO_SPAN_FLAG     BITFIELD_BIT(1)
#define S2_LEAN_SHORT_REUSE_FLAG BITFIELD_BIT(2)
#define S2_LEAN_NO_IREGS_FLAG    BITFIELD_BIT(3) /* iregs asked for, but not this time */
#define S2_LEAN_REUSE_WINDOW_DIV 4u

struct s2_copy_cache {
   struct s2_ref r[2]; /* the source of each lane, file S2_NONE where none */
   unsigned vreg;
   bool bcast; /* one register, read as a broadcast of the pair's lane 0 */
   unsigned used; /* s2_ctx.n_ins when an operand last read it */
};

/*
 * The register order of an SSA vector (s2_plan_layouts). A pair operand
 * reads two components as they are only when they sit in one pair, the
 * first in its even register; a swizzle that crosses pairs is copied. A
 * value whose readers all take it in one other order is written in that
 * order instead: the writer's pairs compute those components, and the
 * readers' swizzles become plain pairs.
 */
struct s2_layout {
   /* want[a][b]: pair operands that read components a and b as one pair's two lanes */
   uint16_t want[S2_VEC4][S2_VEC4];
   uint8_t perm[S2_VEC4]; /* the register of each component */
   bool set;
};

/*
 * A texel the PDS returns as F16 pairs (sgx544-a31.md round 46: pa0 = R in the low half, G
 * in the high; pa1 = B, A) is made F32 one channel at a time by the class-0x08 move the
 * stock compiler uses for a highp read of a texel (usse2-isa.md "F16 to F32":
 * a0040000 40810186, a pck of one lane reading one of the four halves of the texel's pair through the source
 * select: x = the register's low half, y = its high; hardware, with h9-11 = 5).
 * Every bit of it is PROBABLE: nothing has run on the hardware. The probe is in the
 * report (an F16 pair loaded into a register, the move, o0 read back as F32).
 */
#define S2_TEXEL_CVT_C08P_H7_8_VAL       3u /* with the move's format code */
/* the move's source format, h9-11 (hardware: o0 sweep, 4096 of 4096 pixels): */
#define S2_C08_SRC_FMT_VAL_U8            0u /* U8 normalized */
#define S2_C08_SRC_FMT_VAL_S8            1u /* S8 normalized */
#define S2_C08_SRC_FMT_VAL_U16           3u /* U16 normalized (2 unclear) */
#define S2_C08_SRC_FMT_VAL_S16           4u /* S16 normalized */
#define S2_C08_SRC_FMT_VAL_F16           5u /* F16: sel x the register's low half, y its high */
#define S2_C08_SRC_FMT_VAL_F32           6u /* an F32 copy */
#define S2_C08_SRC_FMT_VAL_C10           7u /* probably C10 */
#define S2_C08_U8_SELECTS                2u /* the bytes of a U8 source the selects x and y name */
#define S2_TEXEL_CVT_C08_H9_11_VAL       S2_C08_SRC_FMT_VAL_F16
#define S2_TEXEL_CHANNELS_PER_REG        2u /* an F16 register holds two channels */
#define S2_TEXEL_CVT_C08_H16_VAL         1u /* the broadcast select flag the stock word carries */

/* the textures a pixel task samples (SGX544_PDS_SAMPLES_MAX) */
#define S2_SAMPLES_MAX 2u
#define S2_ITERS_MAX 16u /* sgx_ctx.iters, the iteration list */

/*
 * A dependent read (a sample at a computed coordinate), the form that ran on the hardware
 * (usse2-isa.md "smp"): the four texture words in r0-r3 by limm, the coordinate pair in pa, then
 * `smp.2d pa, pa, r` and `wdf`. The texel comes back in one register, in the source's byte order
 * as the PDS's U8 return does, over the coordinate pair's first register. An sa state block, a
 * bias and two reads sharing one wait did not work then, so each read takes its own pair, state
 * registers and wait. A temporary as the coordinate or the destination failed then too, when the
 * destination was written as a pair number; with an F32 return both now go in four temporaries
 * (s2_dep_temps_ok, hardware 2026-12-18: usse2-isa.md "0x1c on hardware: the coordinate and
 * texel in temporaries")
 */
#define S2_DEP_TEX_STATE_REGS 4u /* T0 to T3 */
#define S2_DEP_COORD_REGS     2u /* the coordinate pair, and the texel over its first register */
#define S2_SMP_DIM_2D         1u /* smp's dimension field (the assembler's "2d") */
#define S2_SMP_DIM_3D         2u /* the cube's dimension (the assembler's "3d") */
#define S2_SMP_LOD_NONE       0u /* smp's lod mode field: none (the implicit level) */
#define S2_SMP_LOD_BIAS       1u /* smp's lod mode field: bias */
#define S2_SMP_LOD_EXPLICIT   2u /* ... explicit lod (3 is gradients) */
#define S2_DEP_CUBE_COORD_REGS 4u /* a cube's three coordinates, padded to a pair */
#define S2_DEP_LOD_REGS       2u /* the bias or lod value's pair */
/* a vertex read's lod when the shader gives none (texture2D in a vertex program is the explicit
 * form at level 0: usse2-isa.md "0x1c, texture reads in a vertex program") */
#define S2_VTX_TEX_LOD_ZERO_BITS 0x00000000u
/* gl_FrontFacing (s2_emit_front_face): g16 bit 0, moved to the sign bit and spread */
#define S2_G_FACING             16u
#define S2_FACING_TO_SIGN_SHIFT 31u
#define S2_FACING_ALL_BITS      0xffffffffu
/* a program's dependent reads: each is its own smp and wdf. Up to S2_DEP_PA_WINDOW_READS of them
 * each keep a pair of their own (the form that ran); a program with more unpacks every texel right
 * after its wait and takes the pairs of that window again in turn */
#define S2_DEP_READS_MAX      128u
#define S2_DEP_PA_WINDOW_READS 4u
#define S2_DEP_PA_WINDOW_REGS (S2_DEP_PA_WINDOW_READS * S2_DEP_COORD_REGS)
/* the state quads in sa: one per texture unit the reads name, reads of one unit sharing it (the
 * stock form names one quad for every read, usse2-isa.md "0x1c, dependent reads") */
#define S2_DEP_STATE_QUADS_MAX (SGX_DEP_SA_MAX / S2_DEP_TEX_STATE_REGS)
#define S2_DEP_STATE_QUADS_NARROW (SGX_DEP_SA_NARROW / S2_DEP_TEX_STATE_REGS)

/* the state quads a program's reads may take in sa: four, five with depquad5 (sa16-19 for the
 * fifth, the secondary 20 values and more: SGX544_SECONDARY_SA_MAX is 23) */
static inline unsigned
s2_dep_quads_max(const struct sgx_ctx *c)
{
   return sgx_so(c, SGX_SO_DEP_QUAD5_FLAG) ? S2_DEP_STATE_QUADS_MAX : S2_DEP_STATE_QUADS_NARROW;
}
#define S2_DEP_PAD_NOPS       2u /* the SGX_DEP_VARIANT_PAD probe */
/* smp's h12-15, the texel's return format (hardware 2026-12-18, usse2-isa.md "0x1c on hardware:
 * the return format"): 0 one register of packed U8, 0x8 two registers of F16 pairs, 0xc four
 * F32 registers. The float forms hold each stored byte as its value 0-255, byte k in register
 * k (F16: half k), so a channel is that register times 1/255 */
#define S2_SMP_RETURN_U8      0x0u
#define S2_SMP_RETURN_F16     0x8u
#define S2_SMP_RETURN_F32     0xcu
#define S2_DEP_F32_REGS       4u /* a texel returned as F32: one register a stored byte */
/* a dependent read's packed U8 texel as the color with at most this many channels constant
 * (s2_dep_color_k): the stock compiler's form has one (alpha); every channel but one may be */
#define S2_DEP_U8_CONST_CHANNELS_MAX (S2_VEC4 - 1u)
/* a color byte's mask before it is shifted to its place */
#define S2_COLOR_BYTE_MASK   0xffu
/* T3 b31 on an F32 read's state: the floats come back normalized, 0-1, not 0-255, so the program
 * does not scale them (the stock driver's dependent and PDS F32 reads, sgx544-observed.md 2;
 * the PDS's F32 samples already set it, sgx544_tex_t3_f16). SGX_COMPILER_DEBUG2=depscale: clear,
 * scaled by 1/255 as before */
#define S2_DEP_T3_WORD        3u
#define S2_DEP_T3_UNORM_SHIFT 31
#define S2_DEP_T3_UNORM_FLAG  BITFIELD_BIT(S2_DEP_T3_UNORM_SHIFT)
/* T0's filters (sgx_tex544.h SGX544_T0_*): LINEAR minified and magnified, and b17-26 of a texture
 * with mipmaps */
#define S2_DEP_T0_WORD            0u
#define S2_DEP_T1_WORD            1u /* its size and format */
#define S2_DEP_T2_WORD            2u /* the texture's address */
#define S2_DEP_T0_MIN_LINEAR_FLAG BITFIELD_BIT(10)
#define S2_DEP_T0_MAG_LINEAR_FLAG BITFIELD_BIT(12)

enum s2_val_kind {
   S2_VAL_NONE = 0,
   S2_VAL_V,  /* vreg n from component comp */
   S2_VAL_PA, /* pa n on */
   S2_VAL_K,  /* constant bits k[] */
   S2_VAL_U,  /* uniform components from n */
   S2_VAL_TEXEL, /* a texel the PDS samples: packed U8 in pa n */
   /* a whole texel in some channel order (k[] the texel channel of each component) that only the
    * color reads: sample n, packed by one F16 pack (SGX_SO_PACK_F16_FLAG, s2_texel_f16_color) */
   S2_VAL_TEXEL_F16,
   S2_VAL_F16,   /* an F16 iteration's half n (half 2p + k is channel k of the run at pa p) */
   S2_VAL_DEPTEXEL, /* a dependent read's texel: packed U8 in pa n */
   S2_VAL_I,        /* iregs: four lanes in internal register n */
   /* a whole texel with its alpha forced to one (vec4(t.xyz, 1.0)) that only the color
    * reads: sample n, packed U8 (s2_texel_alpha_one) */
   S2_VAL_TEXEL_OPAQUE,
   /* a vector that only the color reads, kept as its components' values (s2_color_vec):
    * entry n of color_vec */
   S2_VAL_REFS,
};

struct s2_val {
   uint8_t kind;
   bool uniform_derived; /* constant folded from uniform values (s2_fold_k_alu) */
   unsigned n, comp;
   uint32_t k[NIR_MAX_VEC_COMPONENTS];
};

/* loops: how deep the one being emitted may nest, and how many a program has */
#define S2_LOOP_DEPTH_MAX 8u
#define S2_LOOPS_MAX      64u

/*
 * A loop closes with a backward branch to its head, and a break or continue
 * is a branch to its exit or head. The corpus's backward branches are all
 * predicated on p0, each after a test (usse2-isa.md "Branches"); an
 * unconditional backward br (predicate none) is the same word with the
 * predicate field 0, as the forward unconditional br of a zero-trip exit
 * is, but it has not run on the hardware. With this false the closing
 * branch (and a continue) is `test ne p0, 1.0, 0.0` plus `(p0) br`, the
 * form the corpus has.
 */
#define S2_LOOP_BACK_UNCONDITIONAL true

/* a break or continue that is the whole of an if is one predicated br, as
 * the stock compiler's loops have it; false: a branch over an unconditional
 * br, as any other if */
#define S2_LOOP_DIRECT_EXIT true

struct s2_loop {
   unsigned head, exit; /* labels: before the first instruction; past the back branch */
};

struct s2_ctx {
   struct sgx_ctx *c;
   unsigned lean; /* S2_LEAN_*_FLAG: a selection that holds fewer registers */
   unsigned lean_matters; /* the S2_LEAN_*_FLAGs that would have changed this selection */
   /* the last movi into each internal register (s2_movi_held) */
   const struct s2_ins *movi_last[SGX2_ISA_I_REGS];
   struct s2_val *vals;
   /* an ALU instruction that reads the register it writes on another channel (coords =
    * coords.yzwx * 0.5, carried by a loop) writes a temporary instead, copied into the register
    * after it (s2_alu_dst, s2_dst_alias_flush): the pair words of one instruction run one after
    * another */
   struct {
      bool on;
      unsigned reg, base, mask, tmp;
   } dst_alias;
   struct util_dynarray vregs; /* struct s2_vreg */
   struct list_head ins;
   nir_block *cur_block; /* the block being emitted, for deferred if tests */
   unsigned n_labels;
   unsigned loop_depth;
   struct s2_loop loop_stack[S2_LOOP_DEPTH_MAX];
   unsigned n_loops;
   struct s2_loop loops[S2_LOOPS_MAX];
   /* the fragment color, by channel */
   struct s2_ref color[S2_VEC4];
   unsigned color_mask;
   /* the pixel program's output instruction (the move to o0): its h18 ends
    * the task, as the clear program's does */
   struct s2_ins *color_out;
   /* the vectors only the color reads, their components where they are (S2_VAL_REFS) */
   struct s2_ref color_vec[S2_COLOR_VECS_MAX][S2_VEC4];
   unsigned n_color_vec;
   unsigned n_temps;
   unsigned r_used; /* one past the highest temporary any encoded operand names */
   /* the SA register of each uniform component read, plus 1 (0 none) */
   uint16_t *sa_of_k;
   unsigned n_uniforms;
   /* uniform_immediates: 1 + the highest component read */
   unsigned uniform_dwords_read;
   /* uniform_immediates: a constant folded from uniform values (s2_fold_k_alu) */
   bool uniform_folded;
   /* the pa registers read (vertex: the input mask) */
   uint32_t pa_read[S2_PA_MASK_WORDS];
   /* the PDS's samples (sgx544-a31.md round 45): a plain texture2D(s, varying) is
    * one DOUTI and DOUTT; its texel lands in pa k, packed U8 */
   unsigned n_samples;
   struct {
      uint8_t set, unit;
      bool cube;
      uint8_t mode; /* S2_SMP_*: how its texel comes back */
   } samples[S2_SAMPLES_MAX];
   /* a varying iterated beside the one sample (round 47): the color's registers come first and
    * the texel's after them, whatever order the iteration list has them in */
   unsigned n_tex_instrs;
   bool mixed;
   int mixed_iter; /* its index in the iteration list */
   /* that varying iterated as F16 (mediump), each channel made F32 once like a texel's: its
    * vreg, and the one holding its second register */
   int f16_conv[S2_VEC4];
   int f16_hi;
   unsigned color_regs; /* the mixed program's iterated registers, before the texel's */
   /* the color is the first sample's texel as it is: its pa register, else -1 */
   int texel_color;
   /* and its alpha byte is forced to one: an or of the alpha mask instead of a pack */
   bool texel_alpha_one;
   /* SGX_SO_PACK_F16_FLAG: the color is this sample's F16 texel, packed from its halves (-1 none),
    * component k from texel channel texel_f16_ch[k] */
   int texel_f16_color;
   unsigned texel_f16_ch[S2_VEC4];
   /* SGX_SO_F16_MUL_FLAG: the color's texel is multiplied in its own pair by the hoisted F16
    * uniform before the pack (s2_texel_f16_mul) */
   bool texel_f16_mul;
   /* the dependent texel that is the color has constant channels (s2_dep_color_k): the vec4
    * that is them (its SSA index, -1 none), whether the color store reads it, and its
    * constant bytes, in place in the color word, and their mask */
   int dep_color_k_def;
   bool dep_color_k_on;
   uint32_t dep_color_kword, dep_color_kmask;
   /* the instructions the program had before its color (s2_emit_color): a texel that is the
    * color as it is needs none (nothing else reads it) */
   unsigned ins_before_color;
   /* a texel is read arithmetically: it returns F16 pairs (SGX_TEXEL_F16_REGS registers) and each
    * channel read is converted once, to the vreg held here (-1: not yet) */
   bool texel_f16;
   bool texel_u8; /* a texel of several samples read as numbers, unpacked from U8 */
   bool all_dep; /* some read has a computed coordinate: every read of the program is dependent */
   /* pds_sample_merge (s2_plan_pds_merge): the plain read the PDS samples beside the other
    * iterations and the dependent reads (every other read stays one), NULL none; its
    * coordinate's iteration; each other iteration's pa in the PDS's layout (in list order,
    * the coordinate's set left out), and their registers, after which the texel comes */
   nir_tex_instr *pds_tex;
   int pds_coord_iter;
   /* pds_two_samples: the second read the PDS samples (its texel after the first's), NULL none,
    * and its coordinate's iteration */
   nir_tex_instr *pds_tex2;
   int pds_coord_iter2;
   uint8_t pds_iter_pa[S2_ITERS_MAX];
   unsigned pds_others_regs;
   int texel_conv[S2_SAMPLES_MAX][S2_VEC4];
   int texel_hi[S2_SAMPLES_MAX]; /* the vreg holding a texel's second register (B, A), -1: not copied */
   int texel_run[S2_SAMPLES_MAX]; /* SGX_SO_CVT_LANE_FLAG: the run its channels go to, -1: none yet */
   int dep_conv[S2_DEP_READS_MAX][S2_VEC4]; /* a dependent read's byte as F32, per read */
   /* a dependent read returns F32 (S2_SMP_RETURN_F32): its bytes are registers, and dep_conv
    * holds the vreg of each byte's scaled value, lane dep_lane (a pair multiply converts two) */
   bool dep_f32[S2_DEP_READS_MAX];
   /* the run of four temporaries a dependent read's coordinate and F32 texel are in (-1: pa) */
   int dep_tex_vreg[S2_DEP_READS_MAX];
   uint8_t dep_f32_bytes[S2_DEP_READS_MAX]; /* the bytes the shader reads, a mask */
   bool dep_raw_words[S2_DEP_READS_MAX];    /* its unit is in sgx_compile_options.tex_raw_words */
   uint8_t dep_lane[S2_DEP_READS_MAX][S2_VEC4];
   int dep_copy[S2_DEP_READS_MAX];
   /* SGX_SO_COORD_REUSE_FLAG: the last dependent read's coordinate pair (its vreg, -1: none), the
    * values copied into it and the block it was made in, for a later read of the same coordinate */
   int so_coord_vreg;
   unsigned so_coord_n;
   struct s2_ref so_coord_from[S2_VEC4];
   const nir_block *so_coord_block;
   /* dependent reads: how many, the units they took, and the pa register of the first texel
    * the color is as it is (-1: none) */
   unsigned n_dep;
   uint32_t dep_units;
   struct sgx_late_pa late_pa; /* s2_late_pa_stat */
   uint32_t dep_own_units; /* those with a T2 of the program's (sgx_shader.tex_own_units) */
   int dep_color_pa;
   int dep_raw_pa; /* the register a raw-bits probe writes to o0 (SGX_DEP_RAW), -1 none */
   /* output 0 is the target's word already packed (rt_packed), in color[0]: moved as it is */
   bool color_word;
   unsigned pa_extra; /* pa registers past the iterations and the coordinate pairs the program uses */
   int kill_pa; /* late_kill: the pa the color crosses the kill in, -1 none */
   unsigned dep_pa_next; /* the first pa register past the dependent reads' coordinates, texels and lod values */
   unsigned dep_sa_base, n_dep_sa; /* the sa words a dependent read's state is (dep_state_sa) */
   uint32_t dep_sa[SGX_DEP_SA_MAX];
   uint8_t dep_read_unit[S2_DEP_STATE_QUADS_MAX]; /* the sampler unit of each state quad in sa */
   unsigned n_dep_quads; /* the state quads in sa (dep_state_sa) */
   bool dep_eager; /* more reads than the pa window: each texel is unpacked after its wait */
   bool dep_pa0_ok; /* no varying is read after the program's one read: it may write over pa0 */
   unsigned dep_pa_top; /* one past the highest pa register a dependent read uses */
   /* pair scheduling: one key per vreg pair, its first in vreg_key_base */
   unsigned *vreg_key_base;
   unsigned n_keys;
   /* internal registers' keys past the vregs' (sched_iregs: s2_sched_ireg_word) */
   unsigned ireg_key_base;
   bool sched_iregs;
   /* spilling: the sa register holding the scratch base (0 none), slots used */
   unsigned spill_sa;
   unsigned n_spill_slots;
   bool helpers; /* the program has a read that uncovered pixels take part in (s2_mark_helpers) */
   /* with a slot key: the pa register holding this instance's base (and the next, a
    * temporary of the prologue), 0 none; the slot bytes */
   bool spill_keyed;
   bool spill_local; /* SGX_SPILL_MODE=l: `l` words, packed offset registers */
   unsigned spill_r; /* the spill pair's first temporary (s2_allocate) */
   unsigned spill_slot_bytes;
   /* the block's pair copies (struct s2_copy_cache), oldest first */
   struct s2_copy_cache copies[S2_COPY_CACHE_MAX];
   unsigned n_copies;
   /* the last derivative's source copy (s2_emit_derivative), good while nothing follows it: its
    * vreg, and the instruction count just past the derivative (0 none) */
   struct s2_copy_cache deriv_copy;
   unsigned deriv_copy_end;
   unsigned n_ins; /* instructions selected so far */
   /* s2_plan_layouts: the register each SSA value's components go to, by def index */
   struct s2_layout *layouts;
   /* pairsa: sa read straight from the pair classes, and the literals kept there (their bits
    * and registers, in allocation order) */
   bool pair_sa;
   unsigned n_lits;
   uint32_t lit_bits[S2_LITS_MAX];
   uint8_t lit_reg[S2_LITS_MAX];
   /* iregs (s2_plan_iregs): vec4 chains in the internal registers. Per SSA def: whether it is
    * held in one, and the index of the instruction that reads it last; the def each of i0-i2
    * holds (-1 free) */
   bool iregs, iregs_cross;
   uint8_t *iv_internal;
   unsigned *iv_last;
   int ireg_owner[S2_IREGS_POOL];
   /* the lanes the four-lane op being emitted writes (s2_v4_emit): a vec3's xyz, else all */
   unsigned v4_lanes;
   /* discard: compiled (not SGX_COMPILER_DEBUG=nodiscard), the program has a
    * discard, how many the shader has, and whether its body is one block */
   bool discard_on, discards, straight;
   /* the kill after the color (sgx_ctx.late_kill): the discard, kept until the color is made */
   nir_intrinsic_instr *late_discard;
   /* a discard that keeps the tile's color (discard_keeps_tile): the word that writes its mask, all
    * ones where the pixel is discarded, to a pa */
   struct s2_ins *tile_mask;
   unsigned n_discards;
   /* gl_FragDepth / FragDepth (usse2-isa.md "Writing pixel depth"): the program stores the depth
    * output; its value, clamped to [0, 1] (sgx_nir.c clamp_depth_instr), is copied to pa<depth_pa>
    * by depth_ins before the feedback nop, where s2_finish puts depthf in atst8's place: (p1) when
    * the program discards too (depth_kills), unpredicated otherwise. The pa is settled in
    * s2_finish, past every other one */
   bool writes_depth, depth_kills;
   struct s2_ref depth;
   struct s2_ins *depth_ins;
   int depth_pa;
};

/* the core's sgx2.xml description to encode with, and its pipes (sgx_core.h) */
#define S2_ISA(s)   sgx_core_isa_core((s)->c->core)
#define S2_PIPES(s) sgx_core_usse_pipes((s)->c->core)

/* ------------------------------------------------------------------------
 * refs, vregs and instructions */

static struct s2_ref
s2_ref(unsigned file, unsigned n)
{
   return (struct s2_ref){.file = file, .n = n};
}

static struct s2_ref
s2_vref(unsigned v, unsigned comp)
{
   return (struct s2_ref){.file = S2_V, .n = v, .comp = comp};
}

static struct s2_vreg *
s2_vreg(struct s2_ctx *s, unsigned v)
{
   return util_dynarray_element(&s->vregs, struct s2_vreg, v);
}

static unsigned
s2_new_vreg(struct s2_ctx *s, unsigned size)
{
   unsigned np = MAX2(DIV_ROUND_UP(size, S2_LANES), 1);
   struct s2_vreg v = {.size = size, .pairs = NULL, .pfirst = NULL,
                       .plast = NULL};

   v.pairs = ralloc_array(s->c, int, np);
   v.pfirst = ralloc_array(s->c, int, np);
   v.plast = ralloc_array(s->c, int, np);
   for (unsigned j = 0; j < np; j++) {
      v.pairs[j] = -1;
      v.pfirst[j] = -1;
      v.plast[j] = -1;
   }
   util_dynarray_append_typed(&s->vregs, struct s2_vreg, v);
   return util_dynarray_num_elements(&s->vregs, struct s2_vreg) - 1;
}

static struct s2_ins *
s2_add(struct s2_ctx *s, enum sgx2_isa_opc opc)
{
   struct s2_ins *i = rzalloc(s->c, struct s2_ins);
   i->kind = S2_INS_ALU;
   s->n_ins++;
   i->in.opc = opc;
   list_addtail(&i->link, &s->ins);
   return i;
}

/* whether values stay out of dead pa: SGX_COMPILER_DEBUG2=nopareuse, or depnopareuse in a pixel
 * program with dependent reads. In such a program a late write to a pa register can come out
 * wrong in other pixels on the SGX544 (S4, the gl8g run of 2026-12-29: sgx_palate's dEQP shadow lookup,
 * about one pixel a frame with dead-pa reuse, none in 300 frames without); not the default, as
 * the window grows (glmark2 terrain 48 -> 60) */
static bool
s2_no_pa_reuse(const struct s2_ctx *s)
{
   return sgx_debug2(s->c, SGX_DBG2_NO_PA_REUSE) ||
          (s->c->stage == MESA_SHADER_FRAGMENT && s->n_dep && sgx_debug2(s->c, SGX_DBG2_DEP_NO_PA_REUSE));
}

/* a register file that has a bank in the pair-numbered classes */
static bool
s2_pair_file(unsigned file)
{
   return file == S2_V || file == S2_PA || file == S2_O || file == S2_SPILL;
}

/* ... or sa, in a slot that reads bank 3 (forms: S2_FORM_*_FLAG) */
static bool
s2_pair_file_in(unsigned file, unsigned forms)
{
   return s2_pair_file(file) || (file == S2_SA && (forms & S2_FORM_SA_FLAG));
}

/* the register a ref names, within its vreg or bank */
static unsigned
s2_pos(const struct s2_ref *r)
{
   return r->file == S2_V ? r->comp : r->n;
}

static bool
s2_same_unit(const struct s2_ref *a, const struct s2_ref *b)
{
   return a->file == b->file && (a->file != S2_V || a->n == b->n);
}

/* the ref of the pair's first register */
static struct s2_ref
s2_pair_base(struct s2_ref r)
{
   if (r.file == S2_V)
      r.comp &= ~1u;
   else
      r.n &= ~1u;
   r.neg = r.abs = false;
   return r;
}

/* a constant's bits with a source's modifiers applied */
static uint32_t
s2_k_bits(const struct s2_ref *r)
{
   uint32_t b = r->n;
   if (r->abs)
      b &= S2_F32_MAGNITUDE_MASK;
   if (r->neg)
      b ^= S2_F32_SIGN_FLAG;
   return b;
}

/* ------------------------------------------------------------------------
 * moves: the single-numbered forms (or, limm, the bitwise ops) */

static void
s2_limm(struct s2_ctx *s, struct s2_ref d, uint32_t bits)
{
   struct s2_ins *i = s2_add(s, SGX2_ISA_OPC_LIMM);
   i->in.skipinv = true;
   i->in.imm = bits;
   i->dst = d;
}

/*
 * d = r, one register, with r's modifiers applied: a constant is a limm of
 * its bits; a register is `or d, r, #0`, the compiler's own move (the page,
 * "Bitwise"); a negate or absolute value is the sign bit flipped, cleared
 * or set with a mask in a register (xor, and, or).
 */
static void
s2_copy(struct s2_ctx *s, struct s2_ref d, struct s2_ref r)
{
   if (r.file == S2_K) {
      s2_limm(s, d, s2_k_bits(&r));
      return;
   }
   enum sgx2_isa_opc opc = SGX2_ISA_OPC_OR;
   struct s2_ref m = s2_ref(S2_IMM, 0);
   if (r.neg || r.abs) {
      uint32_t mask;
      if (r.abs && !r.neg) {
         opc = SGX2_ISA_OPC_AND;
         mask = S2_F32_MAGNITUDE_MASK;
      } else {
         opc = r.abs ? SGX2_ISA_OPC_OR : SGX2_ISA_OPC_XOR;
         mask = S2_F32_SIGN_FLAG;
      }
      m = s2_vref(s2_new_vreg(s, 1), 0);
      s2_limm(s, m, mask);
      list_last_entry(&s->ins, struct s2_ins, link)->lit_mask = true;
   }
   struct s2_ins *i = s2_add(s, opc);
   i->in.skipinv = true;
   i->dst = d;
   i->src[1] = r;
   i->src[1].neg = i->src[1].abs = false;
   i->src[2] = m;
}

/* ------------------------------------------------------------------------
 * pair operands */

struct s2_slot {
   unsigned forms; /* S2_FORM_*_FLAG */
   bool neg, abs;  /* the modifiers the slot has a bit for */
};

/* r[l] for each lane l in need, as one pair source in a form the slot has */
static bool
s2_pair_form(const struct s2_ref r[S2_LANES], unsigned need, unsigned forms,
             uint8_t *lane)
{
   const struct s2_ref *f = NULL;
   bool vec = true, same = true;

   for (unsigned l = 0; l < S2_LANES; l++) {
      if (!(need & BIT(l)))
         continue;
      if (!s2_pair_file_in(r[l].file, forms))
         return false;
      if (!f) {
         f = &r[l];
         continue;
      }
      if (!s2_same_unit(f, &r[l]) || f->neg != r[l].neg || f->abs != r[l].abs)
         return false;
      same &= s2_pos(f) == s2_pos(&r[l]);
   }
   if (!f)
      return false;
   for (unsigned l = 0; l < S2_LANES; l++) {
      if ((need & BIT(l)) &&
          (s2_pos(&r[l]) % S2_LANES != l || s2_pos(&r[l]) / S2_LANES != s2_pos(f) / S2_LANES))
         vec = false;
   }
   if (vec && (forms & S2_FORM_VEC_FLAG)) {
      *lane = SGX2_ISA_LANE_XY;
      return true;
   }
   if (same) {
      unsigned form = s2_pos(f) % S2_LANES ? SGX2_ISA_LANE_Y : SGX2_ISA_LANE_X;
      if (forms & BIT(form)) {
         *lane = form;
         return true;
      }
      if (form == SGX2_ISA_LANE_Y && need == BIT(0) && (forms & S2_FORM_VY_LANE0_FLAG)) {
         *lane = SGX2_ISA_LANE_VY;
         return true;
      }
   }
   return false;
}

static bool
s2_fits(const struct s2_ref r[S2_LANES], unsigned need, struct s2_slot slot)
{
   uint8_t lane;
   for (unsigned l = 0; l < S2_LANES; l++)
      if ((need & BIT(l)) &&
          ((r[l].neg && !slot.neg) || (r[l].abs && !slot.abs)))
         return false;
   return s2_pair_form(r, need, slot.forms, &lane);
}

static bool
s2_ref_equal(const struct s2_ref *a, const struct s2_ref *b)
{
   return a->file == b->file && a->n == b->n && a->comp == b->comp && a->neg == b->neg &&
          a->abs == b->abs && a->own == b->own;
}

/* whether a dependent read may take the pa0 form (s2_emit_dep_tex): its texel written over the
 * first iterated pair. Only then does a read write an iterated pa register */
static bool
s2_dep_pa0_possible(const struct s2_ctx *s)
{
   return s->c->opts->dep_pa0 && s->dep_pa0_ok && !s->pds_tex &&
          s->c->n_pa_inputs <= S2_DEP_COORD_REGS;
}

/* a source nothing writes after it is read: a copy of it stays good */
static bool
s2_copy_cacheable(struct s2_ctx *s, const struct s2_ref *r)
{
   switch (r->file) {
   case S2_NONE:
   case S2_K:
   case S2_SA:
      return true;
   case S2_PA:
      /* (a dependent read writes its coordinate and texel pairs in pa, past the iterated
       * registers but for the pa0 form; the iterated ones stay as the PDS wrote them) */
      return (!s->all_dep && !s->pds_tex) ||
             (r->n < s->c->n_pa_inputs && !s2_dep_pa0_possible(s) &&
              !sgx_debug(s->c, SGX_DBG_NO_PA_COPY_CACHE));
   case S2_V:
      return s2_vreg(s, r->n)->ssa;
   default:
      return false;
   }
}

static void
s2_copy_flush(struct s2_ctx *s)
{
   s->n_copies = 0;
   s->deriv_copy_end = 0;
}

/*
 * A copy that holds the lanes x[] names (S2_NONE: a lane not read). A
 * broadcast reads lane 0 of any copy that holds the value there; a vector
 * read needs each lane it reads in place.
 */
static struct s2_copy_cache *
s2_copy_find(struct s2_ctx *s, const struct s2_ref x[S2_LANES], bool bcast, bool touch)
{
   if (sgx_debug(s->c, SGX_DBG_NO_PAIR_REUSE) || (s->lean & S2_LEAN_NO_REUSE_FLAG))
      return NULL;
   for (int k = s->n_copies - 1; k >= 0; k--) {
      struct s2_copy_cache *e = &s->copies[k];
      bool k = e->bcast && e->r[0].file == S2_K;
      unsigned window = k ? S2_COPY_REUSE_WINDOW_K_INS : S2_COPY_REUSE_WINDOW_INS;
      if (s->lean & S2_LEAN_SHORT_REUSE_FLAG)
         window /= S2_LEAN_REUSE_WINDOW_DIV;
      bool hit = s->n_ins - e->used <= window;

      if (bcast)
         hit &= s2_ref_equal(&e->r[0], &x[0]);
      else
         for (unsigned l = 0; l < S2_LANES; l++)
            hit &= x[l].file == S2_NONE || (!e->bcast && s2_ref_equal(&e->r[l], &x[l]));
      if (hit) {
         s->lean_matters |= S2_LEAN_NO_REUSE_FLAG;
         if (s->n_ins - e->used > window / S2_LEAN_REUSE_WINDOW_DIV)
            s->lean_matters |= S2_LEAN_SHORT_REUSE_FLAG;
         if (touch)
            e->used = s->n_ins;
         return e;
      }
   }
   return NULL;
}

static void
s2_copy_add(struct s2_ctx *s, const struct s2_ref x[S2_LANES], bool bcast, unsigned vreg)
{
   for (unsigned l = 0; l < S2_LANES; l++)
      if (!s2_copy_cacheable(s, &x[l]))
         return;
   if (s->n_copies == S2_COPY_CACHE_MAX) {
      /* the oldest goes */
      memmove(&s->copies[0], &s->copies[1], (S2_COPY_CACHE_MAX - 1) * sizeof(s->copies[0]));
      s->n_copies--;
   }
   s->copies[s->n_copies++] = (struct s2_copy_cache){.r = {x[0], x[1]}, .vreg = vreg,
                                                      .bcast = bcast, .used = s->n_ins};
}

/* the lanes a copy of r[] (the lanes in need) holds for a slot (the modifiers the slot has
 * stay on the operand: *neg, *abs), and whether it is one register read as a broadcast */
static bool
s2_copy_lanes(struct s2_ctx *s, const struct s2_ref r[S2_LANES], unsigned need,
              struct s2_slot slot, struct s2_ref x[S2_LANES], bool *neg_out, bool *abs_out)
{
   bool keep_neg = slot.neg, keep_abs = slot.abs;
   bool neg = false, abs = false;
   for (unsigned l = 0; l < S2_LANES; l++) {
      x[l] = (struct s2_ref){0};
      if (!(need & BIT(l)))
         continue;
      x[l] = r[l];
      if (x[l].file != S2_K) {
         /* a modifier the slot has stays on the operand (one per operand:
          * NIR gives one per source) */
         if (keep_neg && x[l].neg)
            neg = true, x[l].neg = false;
         /* (not an abs under a negate the copy keeps: -|x| is not |-x|, so atan's -|r| in fmax's srca,
          * which has an abs and no negate, came out |r|) */
         if (keep_abs && x[l].abs && !x[l].neg)
            abs = true, x[l].abs = false;
      }
   }
   /* every lane the same value: one register, read as a broadcast of the
    * pair's lane 0 where the slot has that form */
   bool bcast = (slot.forms & S2_FORM_X_FLAG) && !sgx_debug(s->c, SGX_DBG_NO_PAIR_BCAST);
   int first = -1;
   for (unsigned l = 0; l < S2_LANES && bcast; l++) {
      if (!(need & BIT(l)))
         continue;
      if (first < 0)
         first = l;
      else
         bcast = s2_ref_equal(&x[first], &x[l]);
   }
   bcast &= first >= 0;
   if (bcast) {
      x[0] = x[first];
      x[1] = (struct s2_ref){0};
   }
   *neg_out = neg;
   *abs_out = abs;
   return bcast;
}

/*
 * The pair source for r[] (the lanes in need), in a form the slot takes:
 * the register pair as it is, or a broadcast of one of its registers, or
 * else a new pair the lanes are copied into. Modifiers the slot has a bit
 * for stay on the operand (*neg, *abs); the others are applied in the copy.
 */
/*
 * n literal words in sa registers in a row from an even one (pairsa): the driver writes each
 * (S2_CONST_FMT_VAL_LITERAL). The same words already there are read again. S2_NONE when sa is
 * full.
 */
#define S2_LIT_SIGN_MASK 0x7fffffffu /* a literal's bits less the sign: what s2_lit_reads counts by */

DEBUG_GET_ONCE_NUM_OPTION(sgx_salit_reads, SGX_SA_LIT_READS_ENV, SGX_SA_LIT_READS_MAX)

/* SGX_SO_SA_LIT_READS_FLAG: c->lit_reads, the times the NIR's ALU sources read each 32-bit constant
 * component (a vec4 of one value is four reads; the pair words read it twice) */
static void
s2_lit_reads_count(struct sgx_ctx *c)
{
   c->lit_reads_done = true;
   c->lit_reads_n = 0;
   nir_foreach_block (blk, nir_shader_get_entrypoint(c->nir)) {
      nir_foreach_instr (instr, blk) {
         if (instr->type != nir_instr_type_alu)
            continue;
         nir_alu_instr *alu = nir_instr_as_alu(instr);

         for (unsigned i = 0; i < nir_op_infos[alu->op].num_inputs; i++) {
            if (!nir_src_is_const(alu->src[i].src) || nir_src_bit_size(alu->src[i].src) != 32)
               continue;
            for (unsigned ch = 0; ch < nir_ssa_alu_instr_src_components(alu, i); ch++) {
               const uint32_t bits =
                  (uint32_t)nir_src_comp_as_uint(alu->src[i].src, alu->src[i].swizzle[ch]) &
                  S2_LIT_SIGN_MASK;
               unsigned k = 0;

               while (k < c->lit_reads_n && c->lit_reads_bits[k] != bits)
                  k++;
               if (k == c->lit_reads_n) {
                  if (k == SGX_LIT_READS_MAX)
                     continue;
                  c->lit_reads_bits[k] = bits;
                  c->lit_reads[k] = 0;
                  c->lit_reads_n++;
               }
               if (c->lit_reads[k] < UINT16_MAX)
                  c->lit_reads[k]++;
            }
         }
      }
   }
}

/* SGX_SO_SA_LIT_READS_FLAG: whether the literal words w[0..n) are read too often to take sa
 * registers of their own past SGX_SEC_SA_MAX values (any of them past the most reads: a limm is
 * one word once; the narrow ones stay as measured in superopt5) */
static bool
s2_lit_too_read(struct sgx_ctx *c, const uint32_t *w, unsigned n)
{
   if (!sgx_so(c, SGX_SO_SA_LIT_READS_FLAG))
      return false;
   if (!c->lit_reads_done)
      s2_lit_reads_count(c);
   const unsigned max = debug_get_option_sgx_salit_reads();

   for (unsigned j = 0; j < n; j++)
      for (unsigned k = 0; k < c->lit_reads_n; k++)
         if (c->lit_reads_bits[k] == (w[j] & S2_LIT_SIGN_MASK) && c->lit_reads[k] > max)
            return true;
   return false;
}

static struct s2_ref
s2_lit(struct s2_ctx *s, const uint32_t *w, unsigned n)
{
   for (unsigned j = 0; j + n <= s->n_lits; j++) {
      unsigned k = 0;
      if (s->lit_reg[j] % S2_LANES)
         continue;
      while (k < n && s->lit_bits[j + k] == w[k] && s->lit_reg[j + k] == s->lit_reg[j] + k)
         k++;
      if (k == n)
         return s2_ref(S2_SA, s->lit_reg[j]);
   }
   if (s->c->sec_sa) {
      /* the draw's secondary writes them, after the hoisted values, as many as it has room for;
       * from an even register, as a pair's lane x reads the first of a pair */
      unsigned at = s->n_lits ? s->lit_reg[s->n_lits - 1] + 1 : s->c->sec_lit_base;

      if (at % S2_LANES)
         at++;
      if (s->n_lits + n > s->c->sec_lit_max || at + n - 1 > SGX_SEC_SA_LAST_REG ||
          (s->n_lits + n > s->c->sec_lit_narrow && s2_lit_too_read(s->c, w, n)))
         return s2_ref(S2_NONE, 0);
      for (unsigned k = 0; k < n; k++) {
         s->lit_bits[s->n_lits] = w[k];
         s->lit_reg[s->n_lits++] = at + k;
      }
      return s2_ref(S2_SA, at);
   }
   unsigned reg = S2_SA_FIRST_UNIFORM_REG + s->n_uniforms;
   if (reg % S2_LANES)
      reg++;
   if (reg + n - 1 > S2_SA_LAST_REG || s->n_lits + n > S2_LITS_MAX)
      return s2_ref(S2_NONE, 0);
   s->n_uniforms = reg + n - S2_SA_FIRST_UNIFORM_REG;
   for (unsigned k = 0; k < n; k++) {
      s->lit_bits[s->n_lits] = w[k];
      s->lit_reg[s->n_lits++] = reg + k;
   }
   return s2_ref(S2_SA, reg);
}

/* the constant lanes of r[] (the lanes in need) as literals in sa a slot reading bank 3 takes:
 * one register read as a broadcast, or a pair; S2_NONE when a lane is not a constant */
static struct s2_ref
s2_pair_lit(struct s2_ctx *s, const struct s2_ref r[S2_LANES], unsigned need,
            struct s2_slot slot, uint8_t *lane)
{
   uint32_t w[S2_LANES] = {0};
   int first = -1;
   bool same = true;

   if (!s->pair_sa || !(slot.forms & S2_FORM_SA_FLAG))
      return s2_ref(S2_NONE, 0);
   for (unsigned l = 0; l < S2_LANES; l++) {
      if (!(need & BIT(l)))
         continue;
      /* (a uniform's immediate stays in the words, where specpatch patches it) */
      if (r[l].file != S2_K || (r[l].uni && s->c->sec_sa))
         return s2_ref(S2_NONE, 0);
      w[l] = r[l].n;
      if (first < 0)
         first = l;
      same &= w[l] == w[first];
   }
   if (first < 0)
      return s2_ref(S2_NONE, 0);
   if (same && (slot.forms & S2_FORM_X_FLAG)) {
      *lane = SGX2_ISA_LANE_X;
      return s2_lit(s, &w[first], 1);
   }
   if (!(slot.forms & S2_FORM_VEC_FLAG))
      return s2_ref(S2_NONE, 0);
   *lane = SGX2_ISA_LANE_XY;
   return s2_lit(s, w, S2_LANES);
}

static struct s2_ref
s2_pair_src(struct s2_ctx *s, const struct s2_ref r[S2_LANES], unsigned need,
            struct s2_slot slot, uint8_t *lane)
{
   struct s2_ref lit = s2_pair_lit(s, r, need, slot, lane);
   if (lit.file != S2_NONE)
      return lit;
   if (s2_fits(r, need, slot)) {
      unsigned l = need & 1 ? 0 : 1;
      struct s2_ref b = s2_pair_base(r[l]);
      s2_pair_form(r, need, slot.forms, lane);
      b.neg = r[l].neg;
      b.abs = r[l].abs;
      return b;
   }
   /* copy into a pair of its own, lane for lane */
   bool neg, abs;
   struct s2_ref x[S2_LANES];
   bool bcast = s2_copy_lanes(s, r, need, slot, x, &neg, &abs);

   struct s2_ref b;
   struct s2_copy_cache *hit = s2_copy_find(s, x, bcast, true);
   if (hit) {
      b = s2_vref(hit->vreg, 0);
   } else {
      unsigned t = s2_new_vreg(s, S2_LANES);
      for (unsigned l = 0; l < S2_LANES; l++)
         if (x[l].file != S2_NONE)
            s2_copy(s, s2_vref(t, l), x[l]);
      s2_copy_add(s, x, bcast, t);
      b = s2_vref(t, 0);
   }
   *lane = bcast ? SGX2_ISA_LANE_X : SGX2_ISA_LANE_XY;
   b.neg = neg;
   b.abs = abs;
   return b;
}

/* one value in lane 0 of a pair in bank r, with no modifier: what test and
 * testmask can read (bank r counts pairs and the test reads lane 0, the
 * page's "Register numbering by class"; how they number pa is not known) */
static struct s2_ref
s2_lane0_r(struct s2_ctx *s, struct s2_ref r)
{
   if (r.file == S2_V && r.comp % S2_LANES == 0 && !r.neg && !r.abs)
      return r;
   /* a copy the block already made of it (a comparison's constant, a pa value tested again)
    * is read again, as the pair operands' copies are (SGX_COMPILER_DEBUG=nopairreuse or
    * SGX_COMPILER_DEBUG2=nolane0reuse: not) */
   const struct s2_ref x[S2_LANES] = {r, s2_ref(S2_NONE, 0)};
   const bool plain = !r.neg && !r.abs && !sgx_debug2(s->c, SGX_DBG2_NO_LANE0_REUSE);
   const struct s2_copy_cache *hit = plain ? s2_copy_find(s, x, true, true) : NULL;

   if (hit)
      return s2_vref(hit->vreg, 0);
   unsigned t = s2_new_vreg(s, S2_LANES);
   s2_copy(s, s2_vref(t, 0), r);
   if (plain)
      s2_copy_add(s, x, true, t);
   return s2_vref(t, 0);
}

/* ------------------------------------------------------------------------
 * NIR values */

/*
 * Uniform component k: an SA register of its own, which the driver loads
 * from the constant table (one record per component read, sgx544-a31.md
 * "The constant/uniform table"). Read only through the single-numbered
 * classes: how fma and the other pair-numbered classes number sa is not
 * known, so their operands copy it into r first (s2_pair_src).
 */
static struct s2_ref
s2_uniform(struct s2_ctx *s, unsigned k)
{
   /* a hoisted value (sgx2_hoist_uniforms): the sa the draw's secondary writes it to */
   if (k >= SGX_HOIST_K_BASE && k < SGX_HOIST_K_BASE + s->c->n_hoist_sa)
      return s2_ref(S2_SA, s->c->hoist_reg[k - SGX_HOIST_K_BASE]);
   if (k >= SGX_MAX_CONST_K) {
      sgx_fail(s->c, "USSE2: uniform component %u (the table holds %u)", k,
               SGX_MAX_CONST_K);
      return s2_ref(S2_K, 0);
   }
   if (s->c->opts->uniform_immediates) {
      const struct sgx_compile_options *o = s->c->opts;

      s->uniform_dwords_read = MAX2(s->uniform_dwords_read, k + 1);
      /* a value past the constant buffer is a bound the driver got wrong, not
       * a zero: the program would run with it silently (the first compile,
       * with no values yet, is the only one that may read none) */
      if (o->uniform_values && k >= o->uniform_dwords) {
         sgx_fail(s->c, "USSE2: uniform component %u is past the %u the constant buffer holds", k,
                  o->uniform_dwords);
         return s2_ref(S2_K, S2_F32_ZERO_BITS);
      }
      struct s2_ref r = s2_ref(S2_K, o->uniform_values && k < o->uniform_dwords
                                        ? o->uniform_values[k]
                                        : S2_F32_ZERO_BITS);

      /* (a value of its own is never taken for another component's or a literal's equal bits) */
      if (o->uniform_distinct && k < o->uniform_dwords && o->uniform_distinct[k])
         r.own = (uint16_t)(k + 1);
      r.uni = true;
      return r;
   }
   if (!s->sa_of_k[k]) {
      unsigned reg = S2_SA_FIRST_UNIFORM_REG + s->n_uniforms++;
      if (reg > S2_SA_LAST_REG) {
         /* (constants in memory, ld, are not in the backend yet) */
         sgx_fail(s->c, "USSE2: more uniform components than SA registers "
                        "sa%u-sa%u", S2_SA_FIRST_UNIFORM_REG, S2_SA_LAST_REG);
         return s2_ref(S2_K, 0);
      }
      s->sa_of_k[k] = reg + 1;
   }
   return s2_ref(S2_SA, s->sa_of_k[k] - 1);
}

static struct s2_ref
s2_pa(struct s2_ctx *s, unsigned n)
{
   if (n / S2_PA_MASK_WORD_BITS < S2_PA_MASK_WORDS)
      s->pa_read[n / S2_PA_MASK_WORD_BITS] |= BIT(n % S2_PA_MASK_WORD_BITS);
   return s2_ref(S2_PA, n);
}

/* the channel a blue-first unit holds each of the shader's: red and blue trade places */
static const uint8_t s2_bgr_channel[S2_VEC4] = {2, 1, 0, 3};

/* How a sample's texel comes back (sgx544-a31.md rounds 45 to 47) */
#define S2_SMP_U8  0u /* packed U8, one register */
#define S2_SMP_F16 1u /* F16 pairs, two registers (arithmetic; a mediump varying beside it) */
#define S2_SMP_F32 2u /* F32, four registers (a highp varying beside it, probable) */
/* the texel's registers are named with this added until the pa layout is settled (s2_finish) */
#define S2_TEXEL_PA_TAG 0x400u

/* channel ch (0-3) of an F16 run of registers starting at reg, as F32: the run's pair taken
 * through the move, once (conv: the channel's vreg, hi: the vreg holding the run's second
 * register) */
static struct s2_ref
s2_f16_channel(struct s2_ctx *s, unsigned reg, unsigned ch, int *conv, int *hi)
{
   if (*conv < 0) {
      unsigned t = s2_new_vreg(s, S2_LANES);
      struct s2_ref pair = s2_pa(s, reg);

      /* The move's source field names a pair, and an F16 read takes the low or high half of
       * the pair's first register only (z and w reread it): the second register (B, A) is
       * copied to a pair-aligned temporary of its own first */
      if (ch / S2_TEXEL_CHANNELS_PER_REG && sgx_so(s->c, SGX_SO_CVT_SECOND_FLAG)) {
         /* the second register in place: s2_encode puts its number's low bit in the second
          * source field (hardware, the o0 probes of 2026-12-20) */
         pair = s2_pa(s, reg + 1);
      } else if (ch / S2_TEXEL_CHANNELS_PER_REG) {
         if (*hi < 0) {
            *hi = s2_new_vreg(s, S2_LANES);
            s2_copy(s, s2_vref(*hi, 0), s2_pa(s, reg + 1));
         }
         pair = s2_vref(*hi, 0);
      }
      struct s2_ins *i = s2_add(s, SGX2_ISA_OPC_PCK);

      i->in.wmask = SGX2_ISA_WMASK_LANE0_FLAG;
      for (unsigned k = 0; k < S2_VEC4; k++)
         i->in.sel[k] = ch % S2_TEXEL_CHANNELS_PER_REG; /* x low half, y high; z and w are not used */
      i->in.unnamed[SGX2_ISA_UNNAMED_C08P_H7_8] =
         S2_TEXEL_CVT_C08P_H7_8_VAL ^ SGX2_ISA_C08P_H7_8_VAL_USUAL;
      i->in.unnamed[SGX2_ISA_UNNAMED_C08_H9_11] =
         S2_TEXEL_CVT_C08_H9_11_VAL ^ SGX2_ISA_C08_H9_11_VAL_USUAL;
      i->in.unnamed[SGX2_ISA_UNNAMED_C08_H16] =
         S2_TEXEL_CVT_C08_H16_VAL ^ SGX2_ISA_C08_H16_VAL_USUAL;
      i->dst = s2_vref(t, 0);
      i->src[1] = i->src[2] = pair;
      *conv = t;
   }
   return s2_vref(*conv, 0);
}

/*
 * SGX_SO_CVT_LANE_FLAG (a superoptimizer prototype, the superopt run of 2026-12-27): channel ch of an F16
 * texel converted into lane comp of the sample's four-register run (*run), comp being the shader's
 * channel, so that a pair word over channels (0, 1) or (2, 3) reads them where they are. The move
 * writes lane comp % 2 of the run's pair comp / 2 (its write mask; lane k writes the pair's
 * register k, probes3). The texel's second register is read in place (as cvtsecond).
 */
#define S2_CVT_RUN_REGS 4u
#define S2_CVT_LANE1 1u              /* the move's lane 1 */
#define S2_CVT_LANE1_SECOND_SHIFT 1u /* lane 1's select: bit 1 names the texel's second register */

static struct s2_ref
s2_f16_channel_lane(struct s2_ctx *s, unsigned reg, unsigned ch, unsigned comp, int *conv, int *run)
{
   if (*conv < 0) {
      if (*run < 0)
         *run = s2_new_vreg(s, S2_CVT_RUN_REGS);
      struct s2_ins *i = s2_add(s, SGX2_ISA_OPC_PCK);
      const struct s2_ref src = s2_pa(s, reg + ch / S2_TEXEL_CHANNELS_PER_REG);

      i->in.wmask = comp % S2_LANES ? SGX2_ISA_WMASK_LANE1_FLAG : SGX2_ISA_WMASK_LANE0_FLAG;
      /* lane 0 takes the half from its select and the register from the pair field's low bit;
       * lane 1 ignores that bit and takes both from its own select: the half in bit 0, the
       * texel's second register in bit 1 (probes3, cv1-cv11, on the A31, the S4 and the Fire) */
      for (unsigned k = 0; k < S2_VEC4; k++)
         i->in.sel[k] = ch % S2_TEXEL_CHANNELS_PER_REG;
      i->in.sel[S2_CVT_LANE1] = ch % S2_TEXEL_CHANNELS_PER_REG |
                                (ch / S2_TEXEL_CHANNELS_PER_REG) << S2_CVT_LANE1_SECOND_SHIFT;
      i->in.unnamed[SGX2_ISA_UNNAMED_C08P_H7_8] =
         S2_TEXEL_CVT_C08P_H7_8_VAL ^ SGX2_ISA_C08P_H7_8_VAL_USUAL;
      i->in.unnamed[SGX2_ISA_UNNAMED_C08_H9_11] =
         S2_TEXEL_CVT_C08_H9_11_VAL ^ SGX2_ISA_C08_H9_11_VAL_USUAL;
      i->in.unnamed[SGX2_ISA_UNNAMED_C08_H16] =
         S2_TEXEL_CVT_C08_H16_VAL ^ SGX2_ISA_C08_H16_VAL_USUAL;
      i->dst = s2_vref(*run, ROUND_DOWN_TO(comp, S2_LANES));
      i->src[1] = i->src[2] = src;
      *conv = (int)comp;
   }
   return s2_vref(*run, comp);
}

/* Byte ch of a packed-U8 texel (sample n, pa n), as F32: the class-0x08 move with the U8
 * source format (h9-11 = 0, o0 sweep: 4096 of 4096), its source select taking the byte. The
 * move's source names a pair, so the texel's register is copied to a pair-aligned temporary
 * first. Two samples in arithmetic come this way (round 47: both stay packed U8, pa0 and
 * pa1); s2_encode names the byte (hardware, the o0 probes of 2026-12-20). */
static struct s2_ref
s2_u8_channel(struct s2_ctx *s, unsigned pa, unsigned ch, int *conv, int *copy)
{
   if (*conv < 0) {
      unsigned t = s2_new_vreg(s, S2_LANES);
      struct s2_ins *i;

      if (*copy < 0) {
         *copy = s2_new_vreg(s, S2_LANES);
         s2_copy(s, s2_vref(*copy, 0), s2_pa(s, pa));
      }
      i = s2_add(s, SGX2_ISA_OPC_PCK);
      i->in.wmask = SGX2_ISA_WMASK_LANE0_FLAG;
      for (unsigned k = 0; k < S2_VEC4; k++)
         i->in.sel[k] = ch;
      i->in.unnamed[SGX2_ISA_UNNAMED_C08P_H7_8] =
         S2_TEXEL_CVT_C08P_H7_8_VAL ^ SGX2_ISA_C08P_H7_8_VAL_USUAL;
      i->in.unnamed[SGX2_ISA_UNNAMED_C08_H9_11] =
         S2_C08_SRC_FMT_VAL_U8 ^ SGX2_ISA_C08_H9_11_VAL_USUAL;
      i->in.unnamed[SGX2_ISA_UNNAMED_C08_H16] =
         S2_TEXEL_CVT_C08_H16_VAL ^ SGX2_ISA_C08_H16_VAL_USUAL;
      i->dst = s2_vref(t, 0);
      i->src[1] = i->src[2] = s2_vref(*copy, 0);
      *conv = t;
   }
   return s2_vref(*conv, 0);
}

/* channel comp of texel n as F32 */
static struct s2_ref
s2_texel_channel(struct s2_ctx *s, unsigned n, unsigned comp)
{
   /* a unit that returns blue first (the variant's tex_bgra bit, sgx544_tex_bgr_order): the
    * shader's red is the texel's channel 2 and its blue channel 0 */
   unsigned src = s->c->opts->tex_bgra >> s->samples[n].unit & 1 ? s2_bgr_channel[comp] : comp;

   if (s->samples[n].mode == S2_SMP_U8 && s->n_tex_instrs > 1) {
      /* more than one sample: each stays packed U8 (the F16 words of a second sample are not
       * known), and its bytes are made F32 here */
      s->texel_u8 = true;
      return s2_u8_channel(s, S2_TEXEL_PA_TAG + n, src, &s->texel_conv[n][comp], &s->texel_hi[n]);
   }
   if (s->samples[n].mode == S2_SMP_F32) {
      /* the four channels are F32 registers already */
      s->texel_f16 = true;
      return s2_pa(s, S2_TEXEL_PA_TAG + SGX_TEXEL_F32_REGS * n + src);
   }
   s->texel_f16 = true;
   if (sgx_so(s->c, SGX_SO_CVT_LANE_FLAG))
      return s2_f16_channel_lane(s, S2_TEXEL_PA_TAG + SGX_TEXEL_F16_REGS * n, src, comp,
                                 &s->texel_conv[n][comp], &s->texel_run[n]);
   return s2_f16_channel(s, S2_TEXEL_PA_TAG + SGX_TEXEL_F16_REGS * n, src, &s->texel_conv[n][comp],
                         &s->texel_hi[n]);
}

/* channel k of the F16 iteration that holds half h */
static struct s2_ref
s2_f16_varying(struct s2_ctx *s, unsigned h)
{
   for (unsigned k = 0; k < s->c->n_iters; k++) {
      const struct sgx_iter *it = &s->c->iters[k];
      unsigned regs = (it->comps + 1) / S2_TEXEL_CHANNELS_PER_REG;

      if (!it->sample && it->f16 && h >= S2_TEXEL_CHANNELS_PER_REG * it->pa &&
          h < S2_TEXEL_CHANNELS_PER_REG * (it->pa + regs)) {
         unsigned ch = h - S2_TEXEL_CHANNELS_PER_REG * it->pa;

         return s2_f16_channel(s, it->pa, ch, &s->f16_conv[ch], &s->f16_hi);
      }
   }
   sgx_fail(s->c, "USSE2: an F16 varying that is not a four-channel iteration");
   return s2_ref(S2_K, 0);
}

static struct s2_ref s2_dep_u8_channel(struct s2_ctx *s, unsigned pa, unsigned byte, int *conv);
static struct s2_ref s2_dep_f32_channel(struct s2_ctx *s, unsigned read, unsigned pa,
                                        unsigned byte);

/* the stored byte that holds channel comp of a dependent read of unit: storage order (hardware,
 * SGX_DEP_RAW); a unit that returns blue first holds the shader's red in byte 2 */
static unsigned
s2_dep_byte_of(const struct s2_ctx *s, unsigned unit, unsigned comp)
{
   return s->c->opts->dep_u8_map[0] ? (unsigned)(s->c->opts->dep_u8_map[comp] - '0') % S2_VEC4
          : s->c->opts->tex_bgra >> unit & 1 ? s2_bgr_channel[comp] : comp;
}

/* channel comp of a dependent read's texel (an S2_VAL_DEPTEXEL value) as F32, unpacked once */
static struct s2_ref
s2_dep_texel_channel(struct s2_ctx *s, const struct s2_val *v, unsigned comp)
{
   unsigned byte = s2_dep_byte_of(s, v->comp, comp);

   if (s->dep_f32[v->k[0]])
      return s2_dep_f32_channel(s, v->k[0], v->n, byte);
   /* the texel is one register of packed bytes */
   return s2_dep_u8_channel(s, v->n, byte, &s->dep_conv[v->k[0]][comp]);
}

static struct s2_ref
s2_src_comp(struct s2_ctx *s, const nir_legacy_src *ls, unsigned comp)
{
   if (!ls->is_ssa) {
      if (ls->reg.indirect) {
         sgx_fail(s->c, "USSE2: an indirect register access (no index form is known)");
         return s2_ref(S2_K, 0);
      }
      struct s2_val *v = &s->vals[ls->reg.handle->index];
      return s2_vref(v->n, comp + ls->reg.base_offset * S2_VEC4);
   }
   struct s2_val *v = &s->vals[ls->ssa->index];
   switch (v->kind) {
   case S2_VAL_V: {
      const struct s2_vreg *vr = s2_vreg(s, v->n);
      unsigned c = v->comp + comp;
      return s2_vref(v->n, vr->permuted && c < S2_VEC4 ? vr->perm[c] : c);
   }
   case S2_VAL_PA:
      return s2_pa(s, v->n + comp);
   case S2_VAL_K:
      return s2_ref(S2_K, v->k[comp]);
   case S2_VAL_U:
      return s2_uniform(s, v->n + comp);
   case S2_VAL_TEXEL:
      return s2_texel_channel(s, v->n, comp);
   case S2_VAL_TEXEL_OPAQUE:
      /* (a store of part of it: its channels after all) */
      return comp == S2_COLOR_ALPHA_COMP ? s2_ref(S2_K, S2_F32_ONE_BITS)
                                          : s2_texel_channel(s, v->n, comp);
   case S2_VAL_REFS:
      return s->color_vec[v->n][comp];
   case S2_VAL_F16:
      return s2_f16_varying(s, v->n + comp);
   case S2_VAL_DEPTEXEL:
      /* the texel is one register of packed bytes in storage order (hardware, SGX_DEP_RAW); a unit
       * that returns blue first holds the shader's red in byte 2 */
      return s2_dep_texel_channel(s, v, comp);
   default:
      sgx_fail(s->c, "USSE2: use of a value with no register (ssa %u)", ls->ssa->index);
      return s2_ref(S2_K, 0);
   }
}

static struct s2_ref
s2_alu_src(struct s2_ctx *s, nir_alu_instr *alu, unsigned i, unsigned comp)
{
   nir_legacy_alu_src ls = nir_legacy_chase_alu_src(&alu->src[i], true);
   struct s2_ref r = s2_src_comp(s, &ls.src, ls.swizzle[comp]);
   if (ls.fabs)
      r.abs = true, r.neg = false;
   r.neg ^= ls.fneg;
   if (r.file == S2_K) {
      r.n = s2_k_bits(&r);
      r.neg = r.abs = false;
   }
   return r;
}

/* where an ALU instruction writes: its vreg, the first component, the
 * components written */
struct s2_dst {
   unsigned vreg, base, mask;
};

/*
 * Whether an ALU instruction that writes register ld reads it on a channel other than the one it
 * writes (or as a whole, a dot product's). Its pair words write the first pair before the second
 * reads, so such a read would see the new value. A move or vector copies aside on its own
 * (s2_emit_alu).
 */
static bool
s2_alu_reads_own_reg(nir_alu_instr *alu, const nir_legacy_alu_dest *ld)
{
   if (alu->op == nir_op_mov || nir_op_is_vec(alu->op))
      return false;
   const nir_op_info *info = &nir_op_infos[alu->op];
   for (unsigned i = 0; i < info->num_inputs; i++) {
      nir_legacy_alu_src ls = nir_legacy_chase_alu_src(&alu->src[i], true);
      if (ls.src.is_ssa || ls.src.reg.handle != ld->dest.reg.handle ||
          ls.src.reg.base_offset != ld->dest.reg.base_offset)
         continue;
      if (info->input_sizes[i])
         return true;
      for (unsigned ch = 0; ch < S2_VEC4; ch++)
         if ((ld->write_mask & BIT(ch)) && ls.swizzle[ch] != ch)
            return true;
   }
   return false;
}

static bool
s2_alu_dst(struct s2_ctx *s, nir_alu_instr *alu, struct s2_dst *d)
{
   nir_legacy_alu_dest ld = nir_legacy_chase_alu_dest(&alu->def);
   if (ld.fsat) {
      /* (sgx_lower turns fsat into min/max for USSE2) */
      sgx_fail(s->c, "USSE2: a saturate modifier (no clamp form is known)");
      return false;
   }
   d->mask = ld.write_mask;
   if (!ld.dest.is_ssa) {
      if (ld.dest.reg.indirect) {
         sgx_fail(s->c, "USSE2: an indirect register write (no index form is known)");
         return false;
      }
      d->vreg = s->vals[ld.dest.reg.handle->index].n;
      d->base = ld.dest.reg.base_offset * S2_VEC4;
      if (s2_alu_reads_own_reg(alu, &ld)) {
         /* into a temporary, the register written from it after the instruction */
         s->dst_alias.on = true;
         s->dst_alias.reg = d->vreg;
         s->dst_alias.base = d->base;
         s->dst_alias.mask = d->mask;
         s->dst_alias.tmp = s2_new_vreg(s, S2_VEC4);
         d->vreg = s->dst_alias.tmp;
         d->base = 0;
      }
      return true;
   }
   struct s2_val *v = &s->vals[alu->def.index];
   v->kind = S2_VAL_V;
   v->n = s2_new_vreg(s, alu->def.num_components);
   struct s2_vreg *vr = s2_vreg(s, v->n);
   vr->ssa = true;
   if (s->layouts && s->layouts[alu->def.index].set) {
      vr->permuted = true;
      memcpy(vr->perm, s->layouts[alu->def.index].perm, sizeof(vr->perm));
   }
   v->comp = 0;
   d->vreg = v->n;
   d->base = 0;
   return true;
}

/*
 * The destination of an instruction that writes both lanes of a pair
 * whatever it is asked (class 0x01, whose mask is not known; testmask,
 * whose lane 1 is not known): the pair itself when the lanes it doesn't
 * write hold nothing (past the vreg's end), else a new pair whose lanes are
 * copied over after it (s2_put_lanes).
 */
static bool
s2_whole_pair_direct(struct s2_ctx *s, const struct s2_dst *d, unsigned pair_comp,
                     unsigned lanes)
{
   unsigned size = s2_vreg(s, d->vreg)->size;
   for (unsigned l = 0; l < S2_LANES; l++)
      if (!(lanes & BIT(l)) && pair_comp + l < size)
         return false;
   return true;
}

static void
s2_put_lanes(struct s2_ctx *s, const struct s2_dst *d, unsigned pair_comp,
             unsigned lanes, unsigned t)
{
   for (unsigned l = 0; l < S2_LANES; l++)
      if (lanes & BIT(l))
         s2_copy(s, s2_vref(d->vreg, pair_comp + l), s2_vref(t, l));
}

/* the lanes of pair g (channels 2g, 2g + 1) a write mask names */
static unsigned
s2_group_lanes(unsigned mask, unsigned g)
{
   return (mask >> (S2_LANES * g)) & GENMASK(S2_LANES - 1, 0);
}

/* ------------------------------------------------------------------------
 * float selection */

/*
 * Class 0x01's operands (usse2-isa.md "The vector form of class 0x01"). srcb
 * (l6-11) names the first pair of a four-register run: each lane reads any
 * register of the run, lane 0's select in l15-16, lane 1's low bit in l18
 * (the "vector" bit) and its high bit in l19. The addend slot (l0-5) reads
 * per lane, or with h14 clear the one register h12 picks. h4 and h6 are the
 * addend's and srcb's abs, h5 srcb's negate, h7-8 the write mask.
 */
#define S2_FALU_RUN_REGS          4u
#define S2_FALU_SEL1_LOW_FLAG     1u /* lane 1's select bit in l18 */
#define S2_FALU_SEL1_HIGH_SHIFT   1u /* lane 1's select bit in l19 */
#define S2_FALU_ADDEND_RUN_VAL    1u /* h14: the addend read per lane */
#define S2_FALU_ADDEND_SCALAR_VAL 0u /* h14: the addend one register, h12 its lane */

/*
 * r[] (the lanes in need) as a srcb run: the run's first pair in *base, the
 * pair after it in *next when a lane reads that far (S2_NONE otherwise), and
 * each lane's select. A vreg read across two of its pairs keeps them in a
 * row (contig). A lane not in need reads what a lane in need reads.
 */
static bool
s2_falu_run(struct s2_ctx *s, const struct s2_ref r[S2_LANES], unsigned need,
            struct s2_slot slot, struct s2_ref *base, struct s2_ref *next,
            uint8_t sel[S2_LANES])
{
   const struct s2_ref *f = NULL;
   unsigned lo = ~0u;

   if (sgx_debug(s->c, SGX_DBG_NO_FALU_SEL))
      return false;
   for (unsigned l = 0; l < S2_LANES; l++) {
      if (!(need & BIT(l)))
         continue;
      if (!s2_pair_file_in(r[l].file, slot.forms))
         return false;
      if (f && (!s2_same_unit(f, &r[l]) || f->neg != r[l].neg || f->abs != r[l].abs))
         return false;
      if (!f)
         f = &r[l];
      lo = MIN2(lo, s2_pos(&r[l]));
   }
   if (!f || (f->neg && !slot.neg) || (f->abs && !slot.abs))
      return false;
   unsigned e = lo & ~1u;
   bool span = false;
   int any = -1;
   for (unsigned l = 0; l < S2_LANES; l++) {
      if (!(need & BIT(l)))
         continue;
      unsigned p = s2_pos(&r[l]);
      if (p >= e + S2_FALU_RUN_REGS)
         return false;
      sel[l] = p - e;
      span |= sel[l] >= S2_LANES;
      any = l;
   }
   for (unsigned l = 0; l < S2_LANES; l++)
      if (!(need & BIT(l)))
         sel[l] = sel[any];
   *base = s2_pair_base(*f);
   base->neg = f->neg;
   base->abs = f->abs;
   if (f->file == S2_V)
      base->comp = e;
   else
      base->n = e;
   *next = (struct s2_ref){0};
   if (span) {
      if (f->file == S2_V) {
         if (sgx_debug(s->c, SGX_DBG_NO_FALU_SPAN) || (s->lean & S2_LEAN_NO_SPAN_FLAG))
            return false;
         s->lean_matters |= S2_LEAN_NO_SPAN_FLAG;
         s2_vreg(s, f->n)->contig = true;
      }
      *next = *base;
      next->neg = next->abs = false;
      if (f->file == S2_V)
         next->comp += S2_LANES;
      else
         next->n += S2_LANES;
   }
   return true;
}

/* class 0x01: d = a op b, over each pair the write mask names */
static void
s2_falu_pair(struct s2_ctx *s, enum sgx2_isa_opc opc, const struct s2_dst *d,
             unsigned pair_comp, unsigned lanes, struct s2_ref a[S2_LANES],
             struct s2_ref b[S2_LANES], bool commutative)
{
   const unsigned sa = s->pair_sa ? S2_FORM_SA_FLAG : 0;
   bool sel_ok = !sgx_debug(s->c, SGX_DBG_NO_FALU_SEL);
   const struct s2_slot slot_a = {
      .forms = S2_FORM_VEC_FLAG | (sel_ok ? S2_FORM_X_FLAG | S2_FORM_Y_FLAG : 0) | sa,
      .abs = sel_ok,
   };
   const struct s2_slot slot_b = {.forms = S2_FORM_VEC_FLAG | S2_FORM_X_FLAG | sa,
                                  .neg = opc != SGX2_ISA_OPC_FFRC, .abs = sel_ok};
   uint8_t sel[S2_LANES];
   struct s2_ref rb, rn;

   /* a vector in the addend slot and the swizzle or broadcast in srcb, whose forms are wider */
   const struct s2_slot slot_vec = {.forms = S2_FORM_VEC_FLAG};
   if (commutative && !s2_fits(a, lanes, slot_vec) && s2_fits(b, lanes, slot_vec)) {
      struct s2_ref t[S2_LANES];
      memcpy(t, a, sizeof(t));
      memcpy(a, b, sizeof(t));
      memcpy(b, t, sizeof(t));
   }
   uint8_t la, lb = SGX2_ISA_LANE_XY;
   struct s2_ref pa = s2_pair_src(s, a, lanes, slot_a, &la);
   struct s2_ref pb, pn = {0};
   bool run = !s2_fits(b, lanes, slot_b) && s2_falu_run(s, b, lanes, slot_b, &rb, &rn, sel);
   if (run) {
      pb = rb;
      pn = rn;
   } else {
      pb = s2_pair_src(s, b, lanes, slot_b, &lb);
   }
   enum sgx2_isa_opc op = opc;
   /* fsub is fadd with b negated (h5) */
   if ((opc == SGX2_ISA_OPC_FADD || opc == SGX2_ISA_OPC_FSUB) && pb.neg) {
      op = opc == SGX2_ISA_OPC_FADD ? SGX2_ISA_OPC_FSUB : SGX2_ISA_OPC_FADD;
      pb.neg = false;
   }

   bool direct = s2_whole_pair_direct(s, d, pair_comp, lanes);
   bool masked = !direct && sel_ok && !sgx_debug(s->c, SGX_DBG_NO_FALU_MASK);
   unsigned t = direct || masked ? 0 : s2_new_vreg(s, S2_LANES);
   struct s2_ins *i = s2_add(s, op);
   i->in.wmask = masked ? lanes : SGX2_ISA_WMASK_VAL_XY;
   i->in.unnamed[SGX2_ISA_UNNAMED_C01_H7_8] = i->in.wmask ^ SGX2_ISA_C01_H7_8_VAL_USUAL;
   i->dst = direct || masked ? s2_vref(d->vreg, pair_comp) : s2_vref(t, 0);
   i->src[2] = pa;
   i->in.src[2].lane = SGX2_ISA_LANE_XY;
   if (la != SGX2_ISA_LANE_XY) {
      i->in.unnamed[SGX2_ISA_UNNAMED_C01_H14] =
         S2_FALU_ADDEND_SCALAR_VAL ^ SGX2_ISA_C01_H14_VAL_USUAL;
      i->in.unnamed[SGX2_ISA_UNNAMED_C01_H12] =
         (la == SGX2_ISA_LANE_Y) ^ SGX2_ISA_C01_H12_VAL_USUAL;
   }
   i->in.unnamed[SGX2_ISA_UNNAMED_C01_H4] = pa.abs ^ SGX2_ISA_C01_H4_VAL_USUAL;
   i->src[1] = pb;
   i->in.src[1].neg = pb.neg;
   i->in.unnamed[SGX2_ISA_UNNAMED_C01_H6] = pb.abs ^ SGX2_ISA_C01_H6_VAL_USUAL;
   if (run) {
      i->in.src[1].lane = sel[1] & S2_FALU_SEL1_LOW_FLAG ? SGX2_ISA_LANE_XY : SGX2_ISA_LANE_X;
      i->in.unnamed[SGX2_ISA_UNNAMED_C01_L15_17] = sel[0] ^ SGX2_ISA_C01_L15_17_VAL_USUAL;
      i->in.unnamed[SGX2_ISA_UNNAMED_C01_L19_21] =
         (sel[1] >> S2_FALU_SEL1_HIGH_SHIFT) ^ SGX2_ISA_C01_L19_21_VAL_USUAL;
      /* the run's second pair: not an operand of the word, but read by it */
      i->src[0] = pn;
   } else {
      i->in.src[1].lane = lb;
   }
   if (!direct && !masked)
      s2_put_lanes(s, d, pair_comp, lanes, t);
}


/*
 * Byte `byte` of a dependent read's result register (pa n), as an F32 in 0..1.
 *
 * Hardware (SGX_DEP_RAW, 2026-12-16): a 2D dependent smp writes exactly one 32-bit register, its
 * destination: four 8-bit lanes in storage order, byte 0 blue, 1 green, 2 red, 3 alpha. Nothing
 * else of the destination's neighbors is a result. So the channel is taken out with the bit
 * operations the ISA has (shr, and, or) and made a float with the exponent trick: the byte
 * ORed under the exponent of 2^23 is the float 2^23 + v, from which 2^23 is subtracted (exact)
 * and the rest scaled by 1/255.
 */
#define S2_U8_BITS_PER_BYTE   8u
#define S2_U8_BYTE_MASK       0xffu
#define S2_U8_LAST_BYTE       3u
#define S2_F32_2P23_BITS      0x4b000000u /* 2^23 as an F32: the byte ORed under it is 2^23 + v */
#define S2_F32_2P23_NEG       (-8388608.0f)
#define S2_U8_UNORM_SCALE     (1.0f / 255.0f)

/* whether a dependent read's F32 texel comes back normalized (S2_DEP_T3_UNORM_FLAG on its state) */
static bool
s2_dep_unorm(const struct s2_ctx *s)
{
   return !sgx_debug2(s->c, SGX_DBG2_DEP_F32_SCALE);
}

static struct s2_ref
s2_bitop(struct s2_ctx *s, enum sgx2_isa_opc opc, struct s2_ref a, uint32_t k)
{
   struct s2_ref m = s2_vref(s2_new_vreg(s, 1), 0), d = s2_vref(s2_new_vreg(s, 1), 0);

   s2_limm(s, m, k);
   struct s2_ins *i = s2_add(s, opc);

   i->in.skipinv = true;
   i->dst = d;
   i->src[1] = a;
   i->src[2] = m;
   return d;
}

static struct s2_ref
s2_f32_scalar(struct s2_ctx *s, enum sgx2_isa_opc opc, struct s2_ref a, float k)
{
   unsigned t = s2_new_vreg(s, S2_LANES);
   struct s2_dst d = {.vreg = t, .base = 0, .mask = 1};
   struct s2_ref ar[S2_LANES] = {a}, br[S2_LANES] = {s2_ref(S2_K, fui(k))};

   s2_falu_pair(s, opc, &d, 0, 1, ar, br, true);
   return s2_vref(t, 0);
}

/* byte `byte` of the packed word in w as a unorm F32 (0-1): shifted down, masked, made 2^23 + v
 * and taken back by 2^23, then scaled (s2_dep_u8_channel's sequence) */
static struct s2_ref
s2_tile_u8_channel(struct s2_ctx *s, struct s2_ref w, unsigned byte)
{
   struct s2_ref v = w;

   if (byte)
      v = s2_bitop(s, SGX2_ISA_OPC_SHR, v, byte * S2_U8_BITS_PER_BYTE);
   if (byte != S2_U8_LAST_BYTE)
      v = s2_bitop(s, SGX2_ISA_OPC_AND, v, S2_U8_BYTE_MASK);
   v = s2_bitop(s, SGX2_ISA_OPC_OR, v, S2_F32_2P23_BITS);
   v = s2_f32_scalar(s, SGX2_ISA_OPC_FADD, v, S2_F32_2P23_NEG);
   return s2_f32_scalar(s, SGX2_ISA_OPC_FMUL, v, S2_U8_UNORM_SCALE);
}

static struct s2_ref
s2_dep_u8_channel(struct s2_ctx *s, unsigned pa, unsigned byte, int *conv)
{
   if (*conv < 0) {
      struct s2_ref v = s2_pa(s, pa);

      if (byte)
         v = s2_bitop(s, SGX2_ISA_OPC_SHR, v, byte * S2_U8_BITS_PER_BYTE);
      if (byte != S2_U8_LAST_BYTE)
         v = s2_bitop(s, SGX2_ISA_OPC_AND, v, S2_U8_BYTE_MASK);
      v = s2_bitop(s, SGX2_ISA_OPC_OR, v, S2_F32_2P23_BITS);
      v = s2_f32_scalar(s, SGX2_ISA_OPC_FADD, v, S2_F32_2P23_NEG);
      v = s2_f32_scalar(s, SGX2_ISA_OPC_FMUL, v, S2_U8_UNORM_SCALE);
      *conv = (int)v.n;
   }
   return s2_vref((unsigned)*conv, 0);
}

/* byte `byte` of dependent read `read`, returned as F32 from pa on (one register a byte, its value
 * 0-255), scaled to 0-1 once: the bytes of its register pair that the shader reads in one multiply */
static struct s2_ref
s2_dep_f32_channel(struct s2_ctx *s, unsigned read, unsigned pa, unsigned byte)
{
   int *conv = s->dep_conv[read];
   /* normalized by the texture unit (S2_DEP_T3_UNORM_FLAG): the register as the read left it */
   const bool unorm = s2_dep_unorm(s);
   const int tv = s->dep_tex_vreg[read];

   /* but in a program with more reads than the pa window, where a later read takes this pa again
    * (s2_emit_dep_tex): its pair is copied to temporaries by the unpack after the wait, by the
    * multiply below by 1. Read from pa, the texel was the next read's on the tablet (the NPOT wrap's
    * BAND form at a dependent coordinate, 2026-12-21) */
   if (unorm && (tv >= 0 || !s->dep_eager))
      return tv >= 0 ? s2_vref((unsigned)tv, byte) : s2_pa(s, pa + byte);

   if (conv[byte] < 0) {
      unsigned first = byte & ~(S2_LANES - 1);
      unsigned lanes = (s->dep_f32_bytes[read] >> first) & BITFIELD_MASK(S2_LANES);
      /* a texel in temporaries (s2_dep_temps_ok) is scaled where it is: its pair written over
       * by the multiply, no other pair taken */
      unsigned t = tv >= 0 ? (unsigned)tv : s2_new_vreg(s, S2_LANES);
      unsigned base = tv >= 0 ? first : 0;
      struct s2_ref a[S2_LANES], b[S2_LANES];

      lanes |= BIT(byte - first);
      for (unsigned l = 0; l < S2_LANES; l++) {
         a[l] = tv >= 0 ? s2_vref(t, first + l) : s2_pa(s, pa + first + l);
         b[l] = s2_ref(S2_K, unorm ? S2_F32_ONE_BITS : fui(S2_U8_UNORM_SCALE));
      }
      struct s2_dst d = {.vreg = t, .base = 0, .mask = lanes << base};

      if (unorm && s->dep_raw_words[read]) {
         /* an integer's word is no float to multiply: its registers one at a time, every bit */
         for (unsigned l = 0; l < S2_LANES; l++)
            if (lanes & BIT(l))
               s2_copy(s, s2_vref(t, base + l), a[l]);
      } else {
         s2_falu_pair(s, SGX2_ISA_OPC_FMUL, &d, base, lanes, a, b, true);
      }
      for (unsigned l = 0; l < S2_LANES; l++) {
         if (lanes & BIT(l)) {
            conv[first + l] = (int)t;
            s->dep_lane[read][first + l] = base + l;
         }
      }
   }
   return s2_vref((unsigned)conv[byte], s->dep_lane[read][byte]);
}
/*
 * The registers a write fills (a mask over registers from d->base) and the
 * component each register gets: the same, unless the vreg holds its value
 * out of order (s2_plan_layouts)
 */
static unsigned
s2_dst_regs(struct s2_ctx *s, const struct s2_dst *d, uint8_t comp_of[S2_VEC4])
{
   const struct s2_vreg *vr = s2_vreg(s, d->vreg);
   unsigned regs = 0;

   for (unsigned c = 0; c < S2_VEC4; c++)
      comp_of[c] = c;
   if (!vr->permuted || d->base)
      return d->mask;
   for (unsigned c = 0; c < S2_VEC4; c++) {
      if (!(d->mask & BIT(c)))
         continue;
      regs |= BIT(vr->perm[c]);
      comp_of[vr->perm[c]] = c;
   }
   return regs;
}

/*
 * SGX_SO_IDENTITY_FLAG (a superoptimizer prototype, the superopt run of 2026-12-27): in a program made for
 * its uniform values (uniform_immediates without no_uniform_fold), a multiply whose operand is in
 * every lane a uniform of value 1.0, or an add of one of value 0.0, is the other operand: its
 * lanes are copied (fold_movs takes most copies into the word that wrote the value), and the
 * program is folded, so the driver makes it again or keeps the arithmetic when the value changes.
 * x * 1.0 and x + 0.0 are exact (but x + 0.0 of -0.0, which GLSL ES does not tell apart).
 */
#define S2_F32_ONE_BITS 0x3f800000u

static bool
s2_lanes_all_uniform(const struct s2_ref r[S2_LANES], unsigned lanes, uint32_t bits)
{
   for (unsigned l = 0; l < S2_LANES; l++)
      if ((lanes & BIT(l)) && (r[l].file != S2_K || !r[l].uni || r[l].neg || r[l].abs ||
                               s2_k_bits(&r[l]) != bits))
         return false;
   return true;
}

static bool
s2_falu_identity(struct s2_ctx *s, enum sgx2_isa_opc opc, const struct s2_dst *d, unsigned pair_comp,
                 unsigned lanes, const struct s2_ref a[S2_LANES], const struct s2_ref b[S2_LANES])
{
   const struct sgx_compile_options *o = s->c->opts;
   uint32_t bits;

   if (!sgx_so(s->c, SGX_SO_IDENTITY_FLAG) || !o->uniform_immediates || o->no_uniform_fold)
      return false;
   if (opc == SGX2_ISA_OPC_FMUL)
      bits = S2_F32_ONE_BITS;
   else if (opc == SGX2_ISA_OPC_FADD)
      bits = S2_F32_ZERO_BITS;
   else
      return false;
   const struct s2_ref *x;
   if (s2_lanes_all_uniform(b, lanes, bits))
      x = a;
   else if (s2_lanes_all_uniform(a, lanes, bits))
      x = b;
   else
      return false;
   for (unsigned l = 0; l < S2_LANES; l++)
      if (lanes & BIT(l))
         s2_copy(s, s2_vref(d->vreg, pair_comp + l), x[l]);
   s->uniform_folded = true;
   return true;
}

static void
s2_falu(struct s2_ctx *s, enum sgx2_isa_opc opc, const struct s2_dst *d,
        nir_alu_instr *alu, unsigned ia, unsigned ib, bool commutative)
{
   uint8_t comp_of[S2_VEC4];
   unsigned regs = s2_dst_regs(s, d, comp_of);

   for (unsigned g = 0; g < S2_VEC4 / S2_LANES; g++) {
      unsigned lanes = s2_group_lanes(regs, g);
      if (!lanes)
         continue;
      struct s2_ref a[S2_LANES] = {0}, b[S2_LANES] = {0};
      for (unsigned l = 0; l < S2_LANES; l++) {
         if (!(lanes & BIT(l)))
            continue;
         a[l] = s2_alu_src(s, alu, ia, comp_of[S2_LANES * g + l]);
         b[l] = s2_alu_src(s, alu, ib, comp_of[S2_LANES * g + l]);
      }
      if (s2_falu_identity(s, opc, d, d->base + S2_LANES * g, lanes, a, b))
         continue;
      s2_falu_pair(s, opc, d, d->base + S2_LANES * g, lanes, a, b, commutative);
   }
}

/* fma (class 0x00): d = a * b + c, with a write mask (h7-8). The product's
 * negate (h5) is written on srca; srca and srcb have an abs (h18, h6), the
 * addend a negate and an abs (h3, h4) and no lane select (the page, "fma on
 * hardware") */
#define S2_F32_NEG_ZERO_BITS 0x80000000u /* -0.0: x * y + -0.0 is x * y, its sign too */

/* source k (0 the product's a, 1 its b, 2 the addend) of the fma that computes alu: an add or
 * subtract is a * 1.0 + b, a multiply a * b + -0.0 */
static struct s2_ref
s2_fma_src(struct s2_ctx *s, nir_alu_instr *alu, unsigned k, unsigned ch)
{
   switch (alu->op) {
   case nir_op_fadd:
   case nir_op_fsub:
      if (k == 1)
         return s2_ref(S2_K, S2_F32_ONE_BITS);
      if (k == 2) {
         struct s2_ref r = s2_alu_src(s, alu, 1, ch);
         if (alu->op == nir_op_fsub && r.file == S2_K)
            r.n ^= S2_F32_NEG_ZERO_BITS;
         else if (alu->op == nir_op_fsub)
            r.neg = !r.neg;
         return r;
      }
      return s2_alu_src(s, alu, 0, ch);
   case nir_op_fmul:
      if (k == 2)
         return s2_ref(S2_K, S2_F32_NEG_ZERO_BITS);
      return s2_alu_src(s, alu, k, ch);
   default:
      return s2_alu_src(s, alu, k, ch);
   }
}

/*
 * Class 0x03's staged multiply-add (the page, "Class 0x03 with h20-21 = 3"; hardware, the o0
 * probes 2026-12-17): dst = A * B + C into a pair, A a four-register run from a pair (as the
 * dot's A, bank r or pa), B and C internal registers a movi fills first. Each source has a
 * five-bit code that picks the two of its four lanes the pair's lanes read, so a swizzled fma
 * of four lanes is two movi and two of these words where fma (no lane select) needs copies.
 * The fields are the dot's: A's code in its selects (l6-10), C's register and code in the
 * next selects (l12-17) and the width's high bit (h22), B's code in the order (l18-21) and h2,
 * C's abs and negate h3 and h4; A's abs h5, the product's negate h6, B's abs h14.
 */
#define S2_FMAD_I_B               0u /* the internal registers B and C are staged in */
#define S2_FMAD_I_C               1u
#define S2_FMAD_CODE_VAL_PAIR_LO  4u /* lanes x, y of the four: the pair 0 */
#define S2_FMAD_CODE_VAL_PAIR_HI  11u /* lanes z, w: the pair 1 */
#define S2_FMAD_CODE_VAL_NONE     0xffu

/* the code that reads lanes l0, l1 of the four into a pair's lanes (the page's table; 0-4, 11,
 * 14, 17, 20 and 21 on hardware) */
static unsigned
s2_fmad_code(unsigned l0, unsigned l1)
{
   static const struct {
      uint8_t l0, l1, code;
   } codes[] = {
      {0, 0, 0}, {1, 1, 1}, {2, 2, 2}, {3, 3, 3}, {0, 1, 4}, {1, 2, 5}, {2, 3, 11},
      {0, 2, 14}, {3, 1, 20}, {3, 2, 21}, {0, 3, 24}, {2, 1, 29},
   };
   for (unsigned k = 0; k < ARRAY_SIZE(codes); k++)
      if (codes[k].l0 == l0 && codes[k].l1 == l1)
         return codes[k].code;
   return S2_FMAD_CODE_VAL_NONE;
}

/* A's run for the lanes in regs: its first register and each pair's code; false when they
 * are not one run of four from an even register in bank r or pa (or sa, in forms) with one abs */
static bool
s2_fmad_run(const struct s2_ref a[S2_VEC4], unsigned regs, unsigned forms, unsigned *e,
            uint8_t code[S2_LANES])
{
   const struct s2_ref *f = NULL;
   unsigned lo = UINT_MAX, hi = 0;

   for (unsigned k = 0; k < S2_VEC4; k++) {
      if (!(regs & BIT(k)))
         continue;
      if (a[k].file == S2_K || a[k].file == S2_O || !s2_pair_file_in(a[k].file, forms))
         return false;
      if (f && (!s2_same_unit(f, &a[k]) || f->abs != a[k].abs))
         return false;
      f = f ? f : &a[k];
      lo = MIN2(lo, s2_pos(&a[k]));
      hi = MAX2(hi, s2_pos(&a[k]));
   }
   if (!f)
      return false;
   *e = lo & ~1u;
   if (hi >= *e + S2_VEC4)
      return false;
   for (unsigned g = 0; g < S2_VEC4 / S2_LANES; g++) {
      unsigned lanes = s2_group_lanes(regs, g);
      if (!lanes)
         continue;
      /* one lane written: a broadcast of the lane it reads */
      unsigned l0 = lanes & 1 ? 0 : 1, l1 = lanes & 2 ? 1 : 0;
      code[g] = s2_fmad_code(s2_pos(&a[S2_LANES * g + l0]) - *e,
                             s2_pos(&a[S2_LANES * g + l1]) - *e);
      if (code[g] == S2_FMAD_CODE_VAL_NONE)
         return false;
   }
   return true;
}

/* the lanes in regs, as one movi reads them: from at most two pairs, with one abs and one
 * negate (not constants) */
static bool
s2_movi_fits(const struct s2_ref v[S2_VEC4], unsigned regs, bool sa_ok)
{
   struct s2_ref pairs[S2_LANES];
   unsigned np = 0;
   const struct s2_ref *f = NULL;

   for (unsigned k = 0; k < S2_VEC4; k++) {
      if (!(regs & BIT(k)))
         continue;
      if (v[k].file == S2_K || !s2_pair_file_in(v[k].file, sa_ok ? S2_FORM_SA_FLAG : 0))
         return false;
      if (f && (f->neg != v[k].neg || f->abs != v[k].abs))
         return false;
      f = f ? f : &v[k];
      struct s2_ref p = s2_pair_base(v[k]);
      unsigned j;
      for (j = 0; j < np; j++)
         if (s2_same_unit(&pairs[j], &p) && s2_pos(&pairs[j]) == s2_pos(&p))
            break;
      if (j == np) {
         if (np == S2_LANES)
            return false;
         pairs[np++] = p;
      }
   }
   return f != NULL;
}

/* the movi that reads v[] (the lanes in regs, which s2_movi_fits takes): its two pairs and
 * the select of each lane */
static void
s2_movi_plan(const struct s2_ref v[S2_VEC4], unsigned regs, struct s2_ref pairs[S2_LANES],
             uint8_t msel[S2_VEC4])
{
   unsigned np = 0;
   memset(msel, 0, S2_VEC4);
   for (unsigned k = 0; k < S2_VEC4; k++) {
      if (!(regs & BIT(k)))
         continue;
      struct s2_ref p = s2_pair_base(v[k]);
      p.neg = p.abs = false;
      unsigned j;
      for (j = 0; j < np; j++)
         if (s2_same_unit(&pairs[j], &p) && s2_pos(&pairs[j]) == s2_pos(&p))
            break;
      if (j == np)
         pairs[np++] = p;
      msel[k] = S2_LANES * j + s2_pos(&v[k]) % S2_LANES;
   }
   if (np == 1)
      pairs[1] = pairs[0];
}

/*
 * SGX_SO_SA_LIT_FLAG: lanes of a movi that are all literals (no uniform's value, which stays a limm
 * for specpatch) are read from sa, where the draw's secondary writes them, in place of a limm a lane
 * and the copy: the class 0x08 move reads bank 3 as sa (hardware, superopt4 probe r5: s2mvsa, s4mvsaz).
 * v[] is rewritten to the sa registers; nothing happens when sa has no room.
 */
static void
s2_movi_sa_lits(struct s2_ctx *s, struct s2_ref v[S2_VEC4], unsigned regs)
{
   uint32_t w[S2_VEC4];
   unsigned last = 0;
   int first = -1;

   if (!sgx_so(s->c, SGX_SO_SA_LIT_FLAG) || !s->c->sec_sa || !regs)
      return;
   for (unsigned k = 0; k < S2_VEC4; k++) {
      if (!(regs & BIT(k)))
         continue;
      if (v[k].file != S2_K || v[k].uni)
         return;
      w[k] = s2_k_bits(&v[k]);
      first = first < 0 ? (int)k : first;
      last = k;
   }
   for (unsigned k = 0; k <= last; k++)
      if (!(regs & BIT(k)))
         w[k] = w[first];
   struct s2_ref l = s2_lit(s, w, last + 1);
   if (l.file != S2_SA)
      return;
   for (unsigned k = 0; k <= last; k++)
      if (regs & BIT(k))
         v[k] = s2_ref(S2_SA, l.n + k);
}

/*
 * Whether i<n> still holds what the movi of pairs and msel would write: the last movi into
 * it wrote that, and every word since is a multiply-add that writes none of its pairs or a
 * movi into another internal register.
 */
static bool
s2_movi_held(struct s2_ctx *s, unsigned n, const struct s2_ref pairs[S2_LANES],
             const uint8_t msel[S2_VEC4])
{
   const struct s2_ins *mv = s->movi_last[n];
   if (!mv || sgx_debug(s->c, SGX_DBG_NO_FMAD4_REUSE) ||
       memcmp(mv->in.sel, msel, S2_VEC4))
      return false;
   for (unsigned j = 0; j < S2_LANES; j++)
      if (!s2_ref_equal(&mv->src[1 + j], &pairs[j]))
         return false;
   list_for_each_entry_rev(struct s2_ins, i, &s->ins, link) {
      if (i == mv)
         return true;
      if (i->kind != S2_INS_ALU)
         return false;
      if (i->in.opc == SGX2_ISA_OPC_VMOV && i->dst.file == S2_I && i->dst.n != n &&
          s->movi_last[i->dst.n] == i)
         continue;
      if (!sgx2_isa_is_fmad(&i->in) || i->dst.file != S2_V)
         return false;
      for (unsigned j = 0; j < S2_LANES; j++)
         if (pairs[j].file == S2_V && pairs[j].n == i->dst.n)
            return false;
   }
   return false;
}

/* the words staging v[] (the lanes in regs) in i<n> costs: copies, and the movi unless the
 * register holds it already */
static unsigned
s2_movi_words(struct s2_ctx *s, unsigned n, const struct s2_ref v[S2_VEC4], unsigned regs)
{
   if (!s2_movi_fits(v, regs, false))
      return util_bitcount(regs) + 1;
   struct s2_ref pairs[S2_LANES];
   uint8_t msel[S2_VEC4];
   s2_movi_plan(v, regs, pairs, msel);
   return s2_movi_held(s, n, pairs, msel) ? 0 : 1;
}

/* movi i<n>: lane k of the internal register is v[k] for k in regs, copied into a vector of
 * its own first when one movi cannot read them, and no word when i<n> holds them already; the
 * modifiers stay with the caller (*neg, *abs) */
static void
s2_movi(struct s2_ctx *s, unsigned n, const struct s2_ref v_in[S2_VEC4], unsigned regs,
        bool *neg, bool *abs)
{
   struct s2_ref v[S2_VEC4];
   memcpy(v, v_in, sizeof(v));
   *neg = *abs = false;
   /* (SGX_SO_SA_LIT_FLAG: sa values read in place, bank 3) */
   const bool sa_ok = sgx_so(s->c, SGX_SO_SA_LIT_FLAG) && s->c->sec_sa;
   if (!s2_movi_fits(v, regs, sa_ok))
      s2_movi_sa_lits(s, v, regs);
   if (!s2_movi_fits(v, regs, sa_ok)) {
      unsigned t = s2_new_vreg(s, S2_VEC4);
      for (unsigned k = 0; k < S2_VEC4; k++)
         if (regs & BIT(k))
            s2_copy(s, s2_vref(t, k), v[k]);
      for (unsigned k = 0; k < S2_VEC4; k++)
         v[k] = s2_vref(t, k);
   } else {
      for (unsigned k = 0; k < S2_VEC4; k++) {
         if (regs & BIT(k)) {
            *neg = v[k].neg;
            *abs = v[k].abs;
         }
      }
   }
   struct s2_ref pairs[S2_LANES];
   uint8_t msel[S2_VEC4];
   s2_movi_plan(v, regs, pairs, msel);
   if (s2_movi_held(s, n, pairs, msel))
      return;
   struct s2_ins *mv = s2_add(s, SGX2_ISA_OPC_VMOV);
   mv->in.wmask = SGX2_ISA_MOVE_WMASK_VAL_XYZW;
   mv->dst = s2_ref(S2_I, n);
   mv->src[1] = pairs[0];
   mv->src[2] = pairs[1];
   memcpy(mv->in.sel, msel, sizeof(msel));
   s->movi_last[n] = mv;
}

/* the words a lane-pair source of fma costs in copies: s2_pair_src's, none when a copy that
 * holds it is still at hand */
static unsigned
s2_fma_copy_words(struct s2_ctx *s, const struct s2_ref r[S2_LANES], unsigned need,
                  struct s2_slot slot)
{
   if (s2_fits(r, need, slot))
      return 0;
   bool neg, abs;
   struct s2_ref x[S2_LANES];
   bool bcast = s2_copy_lanes(s, r, need, slot, x, &neg, &abs);
   if (s2_copy_find(s, x, bcast, false))
      return 0;
   return bcast ? 1 : util_bitcount(need);
}

/*
 * Whether a source of the ffma reads a pair's lanes in an order fma cannot (a swizzle
 * within or across pairs, or a broadcast of a lane 1): looked up in the NIR alone, as
 * reading a source can emit code (a conversion made on first use)
 */
static bool
s2_fmad4_may_pay(nir_alu_instr *alu, unsigned regs, const uint8_t comp_of[S2_VEC4])
{
   for (unsigned m = 0; m < nir_op_infos[alu->op].num_inputs; m++) {
      nir_legacy_alu_src ls = nir_legacy_chase_alu_src(&alu->src[m], true);
      if (ls.src.is_ssa && nir_def_instr(ls.src.ssa)->type == nir_instr_type_load_const)
         continue;
      for (unsigned g = 0; g < S2_VEC4 / S2_LANES; g++) {
         unsigned lanes = s2_group_lanes(regs, g);
         unsigned c0 = ls.swizzle[comp_of[S2_LANES * g]];
         unsigned c1 = ls.swizzle[comp_of[S2_LANES * g + 1]];
         /* lane 1 alone reads any register of a pair (as itself or as a lane-0 broadcast) */
         if (lanes == BIT(0) && c0 % S2_LANES != 0)
            return true;
         if (lanes == BITFIELD_MASK(S2_LANES) &&
             (c0 == c1 ? c0 % S2_LANES != 0 : (c0 % S2_LANES != 0 || c1 != c0 + 1)))
            return true;
      }
   }
   return false;
}

/*
 * ffma through class 0x03 when fma's copies would cost more words than the two movi: A
 * (either factor) one run, one negate for the product; a pair written in part takes the
 * mask (h7-8, the o0 probes).
 */
static bool
s2_fmad4(struct s2_ctx *s, const struct s2_dst *d, nir_alu_instr *alu,
         struct s2_slot slot_ab, struct s2_slot slot_c)
{
   if (sgx_debug(s->c, SGX_DBG_NO_FMAD4) ||
       (alu->op != nir_op_ffma && alu->op != nir_op_fmad))
      return false;

   uint8_t comp_of[S2_VEC4];
   unsigned regs = s2_dst_regs(s, d, comp_of);
   if (!s2_fmad4_may_pay(alu, regs, comp_of))
      return false;
   struct s2_ref f[3][S2_VEC4] = {0};
   unsigned groups = 0, fma_words = 0;
   bool pneg = false, first = true;
   for (unsigned g = 0; g < S2_VEC4 / S2_LANES; g++) {
      unsigned lanes = s2_group_lanes(regs, g);
      if (!lanes)
         continue;
      groups++;
      for (unsigned l = 0; l < S2_LANES; l++) {
         unsigned k = S2_LANES * g + l;
         if (!(lanes & BIT(l)))
            continue;
         for (unsigned m = 0; m < 3; m++)
            f[m][k] = s2_alu_src(s, alu, m, comp_of[k]);
         bool n = f[0][k].neg ^ f[1][k].neg;
         if (!first && n != pneg)
            return false;
         pneg = n, first = false;
         f[0][k].neg = f[1][k].neg = false;
      }
      fma_words += 1 + s2_fma_copy_words(s, &f[0][S2_LANES * g], lanes, slot_ab) +
                   s2_fma_copy_words(s, &f[1][S2_LANES * g], lanes, slot_ab) +
                   s2_fma_copy_words(s, &f[2][S2_LANES * g], lanes, slot_c);
   }

   /* A: the factor that is one run; the other goes through the movi */
   unsigned ia = 0, e = 0;
   uint8_t acode[S2_LANES] = {0};
   if (!s2_fmad_run(f[0], regs, slot_ab.forms, &e, acode)) {
      ia = 1;
      if (!s2_fmad_run(f[1], regs, slot_ab.forms, &e, acode))
         return false;
   }
   unsigned ib = 1 - ia;
   if (s2_movi_words(s, S2_FMAD_I_B, f[ib], regs) + s2_movi_words(s, S2_FMAD_I_C, f[2], regs) +
          groups >=
       fma_words)
      return false;

   bool bneg, babs, cneg, cabs;
   s2_movi(s, S2_FMAD_I_B, f[ib], regs, &bneg, &babs);
   s2_movi(s, S2_FMAD_I_C, f[2], regs, &cneg, &cabs);
   assert(!bneg);

   struct s2_ref pa = s2_pair_base(f[ia][ffs(regs) - 1]);
   bool a_abs = pa.abs;
   pa.neg = pa.abs = false;
   if (pa.file == S2_V) {
      pa.comp = e;
      s2_vreg(s, pa.n)->contig = true;
   } else {
      pa.n = e;
   }
   for (unsigned g = 0; g < S2_VEC4 / S2_LANES; g++) {
      if (!s2_group_lanes(regs, g))
         continue;
      unsigned bc = g ? S2_FMAD_CODE_VAL_PAIR_HI : S2_FMAD_CODE_VAL_PAIR_LO;
      unsigned cc = bc;
      struct s2_ins *i = s2_add(s, SGX2_ISA_OPC_FDP);
      sgx2_isa_fmad_pack(&i->in, acode[g], bc, S2_FMAD_I_C, cc, cabs, cneg);
      i->in.unnamed[SGX2_ISA_UNNAMED_C03_H11] =
         SGX2_ISA_FMAD_H11_VAL_PROBED ^ SGX2_ISA_C03_H11_VAL_USUAL;
      i->in.wmask = s2_group_lanes(regs, g);
      i->dst = s2_vref(d->vreg, d->base + S2_LANES * g);
      i->src[0] = pa;
      i->in.src[0].neg = pneg;
      i->in.src[0].abs = a_abs;
      i->src[1] = s2_ref(S2_I, S2_FMAD_I_B);
      i->in.src[1].abs = babs;
      /* C's register is in the selects; named here as a read of it */
      i->src[2] = s2_ref(S2_I, S2_FMAD_I_C);
   }
   return true;
}

static void
s2_fma(struct s2_ctx *s, const struct s2_dst *d, nir_alu_instr *alu)
{
   /* srca has no bank 3 (one bank bit, h2): sa goes in srcb, the addend or class 0x03's A */
   const unsigned sa = s->pair_sa ? S2_FORM_SA_FLAG : 0;
   /* (a product operand's second register read by lane 0 through its select: no copy. In a
    * vertex program srcb's select only: jellyfish's vertex program drew right with srcb's
    * select on a temporary pair (r14.vy), and the wrong color with srca's on its first input
    * pair (pa0.vy for pa1, in place of a copy of pa1), though the simulator has the two the same
    * (a tablet A/B, 2026-12-19; sgx544-a31.md "A dependent read's coordinate
    * bank, and the fma lane select in vertex programs"). vsvya: srca's too, a probe; novsvyb: srcb's not either) */
   const bool vy_on = !sgx_debug2(s->c, SGX_DBG2_NO_FMA_VY);
   const bool frag = s->c->stage == MESA_SHADER_FRAGMENT;
   const unsigned vy_a =
      vy_on && (frag || sgx_debug2(s->c, SGX_DBG2_VS_VY_A)) ? S2_FORM_VY_LANE0_FLAG : 0;
   const unsigned vy_b =
      vy_on && (frag || !sgx_debug2(s->c, SGX_DBG2_NO_VS_VY_B)) ? S2_FORM_VY_LANE0_FLAG : 0;
   const struct s2_slot slot_ab = {.forms = S2_FORM_VEC_FLAG | S2_FORM_X_FLAG | vy_a, .abs = true};
   const struct s2_slot slot_b = {.forms = S2_FORM_VEC_FLAG | S2_FORM_X_FLAG | sa | vy_b,
                                  .abs = true};
   const struct s2_slot slot_c = {.forms = S2_FORM_VEC_FLAG | S2_FORM_X_FLAG | sa,
                                  .neg = true, .abs = true};
   if (s2_fmad4(s, d, alu, slot_b, slot_c))
      return;

   uint8_t comp_of[S2_VEC4];
   unsigned regs = s2_dst_regs(s, d, comp_of);

   for (unsigned g = 0; g < S2_VEC4 / S2_LANES; g++) {
      unsigned lanes = s2_group_lanes(regs, g);
      if (!lanes)
         continue;
      struct s2_ref a[S2_LANES] = {0}, b[S2_LANES] = {0}, c[S2_LANES] = {0};
      bool pneg = false;
      for (unsigned l = 0; l < S2_LANES; l++) {
         if (!(lanes & BIT(l)))
            continue;
         unsigned ch = comp_of[S2_LANES * g + l];
         a[l] = s2_fma_src(s, alu, 0, ch);
         b[l] = s2_fma_src(s, alu, 1, ch);
         c[l] = s2_fma_src(s, alu, 2, ch);
         /* one negate for the product: (-a) * b = a * (-b) = -(a * b) */
         pneg = a[l].neg ^ b[l].neg;
         a[l].neg = b[l].neg = false;
      }
      uint8_t la, lb, lc;
      /* the product commutes: a factor srca cannot take without a copy goes in srcb; with
       * SGX_SO_FMA_SWAP_FLAG also where the swap needs fewer copy words in all (a uniform
       * column in sa and an odd component's broadcast: the column fits srcb, the broadcast
       * costs one copy either way; glmark2 bump_normals' matrix columns) */
      const bool fewer = sgx_so(s->c, SGX_SO_FMA_SWAP_FLAG) &&
                         s2_fma_copy_words(s, a, lanes, slot_ab) + s2_fma_copy_words(s, b, lanes, slot_b) >
                            s2_fma_copy_words(s, b, lanes, slot_ab) + s2_fma_copy_words(s, a, lanes, slot_b);
      if (fewer || (s->pair_sa && !s2_fits(a, lanes, slot_ab) && s2_fits(b, lanes, slot_ab))) {
         struct s2_ref t[S2_LANES];
         memcpy(t, a, sizeof(t));
         memcpy(a, b, sizeof(t));
         memcpy(b, t, sizeof(t));
      }
      struct s2_ref pa = s2_pair_src(s, a, lanes, slot_ab, &la);
      struct s2_ref pb = s2_pair_src(s, b, lanes, slot_b, &lb);
      struct s2_ref pc = s2_pair_src(s, c, lanes, slot_c, &lc);
      struct s2_ins *i = s2_add(s, SGX2_ISA_OPC_FMA);
      i->in.wmask = lanes;
      i->dst = s2_vref(d->vreg, d->base + S2_LANES * g);
      i->src[0] = pa;
      i->in.src[0].lane = la;
      i->in.src[0].neg = pneg;
      i->in.src[0].abs = pa.abs;
      i->src[1] = pb;
      i->in.src[1].lane = lb;
      i->in.src[1].abs = pb.abs;
      i->src[2] = pc;
      i->in.src[2].lane = lc;
      i->in.src[2].neg = pc.neg;
      i->in.src[2].abs = pc.abs;
   }
}

/* ------------------------------------------------------------------------
 * iregs: vec4 chains in the internal registers
 *
 * The reference compiler does a vec4 multiply, add or multiply-add as one four-lane word into
 * an internal register and keeps a chain's values there (usse2-isa.md "Internal registers
 * i0-i3"): class 0x01 with h9-10 = 3 writes the four lanes of i<n>, its srcb a four-lane run
 * with a two-bit select a lane (any register run, or an internal register), its addend one
 * register broadcast or an internal register through the pattern code h12-15; class 0x03's
 * multiply-add with h9-10 = 3 writes i<n> too, A a run with its five-bit code, B and C
 * internal registers with theirs. A pair-numbered field names i<n> as pair 60 + n, bank 0.
 *
 * s2_plan_iregs picks the vec4 fmul, fadd and ffma results that stay internal: every use is
 * another such op in the same block, no sample, branch, intrinsic or word of the pair paths
 * that stage through i0/i1 (ffma, the dots) comes between, and i0-i2 hold the chain's live
 * values, the result and the scratch an op stages through. An op whose result goes on to
 * anything else writes its pairs from the internal values. Nothing here has run on the
 * hardware yet (the o0 probes of 2026-12-17), so it is a debug knob.
 */
#define S2_IREG_PAIR_FIRST        60u /* i<n> in a pair-numbered field: pair 60 + n, bank 0 */
#define S2_C01_H9_11_VAL_I4_READ  7u  /* h9-10 = 3: four lanes into an internal register; h11: read later */
#define S2_C03_H9_10_VAL_I4       3u  /* class 0x03's internal four-lane destination */
#define S2_V4_CODE_NONE           0xffu
#define S2_V4_CODE_IDENT          4u
#define S2_V4_CODE_H12_FLAG       1u /* the addend code's bits: h12, h13, h14, h15 */
#define S2_V4_CODE_H13_FLAG       2u
#define S2_V4_CODE_H14_FLAG       4u
#define S2_V4_CODE_H15_FLAG       8u
#define S2_V4_SEL_LOW_FLAG        1u /* a two-bit lane select's low bit */
#define S2_V4_SEL_HIGH_SHIFT      1u
#define S2_V4_L19_21_L21_SHIFT    2u /* lane 2's low select bit is l21, the field's third */
#define S2_V4_NONE                0xffu

/* the four-lane pattern code of a swizzle (0-3 a broadcast, 4 identity, the permutations the
 * reference compiler emits); the addend's class 0x01 field has 0-4, 9 and 10 */
static unsigned
s2_v4_code(const uint8_t swz[S2_VEC4], bool addend)
{
   static const struct {
      uint8_t l[S2_VEC4], code;
   } codes[] = {
      {{0, 1, 2, 3}, S2_V4_CODE_IDENT}, {{0, 1, 3, 2}, 9}, {{2, 0, 1, 3}, 10},
      {{1, 2, 0, 3}, 16}, {{2, 3, 0, 1}, 17}, {{0, 2, 3, 1}, 18}, {{0, 2, 1, 3}, 27},
      {{2, 1, 0, 3}, 29},
   };
   if (swz[0] == swz[1] && swz[0] == swz[2] && swz[0] == swz[3])
      return swz[0];
   for (unsigned k = 0; k < ARRAY_SIZE(codes); k++) {
      if (addend && codes[k].code != S2_V4_CODE_IDENT && codes[k].code != 9 &&
          codes[k].code != 10)
         continue;
      if (!memcmp(codes[k].l, swz, S2_VEC4))
         return codes[k].code;
   }
   return S2_V4_CODE_NONE;
}

/* whether a pair word's code reads the swizzle's lanes for both pairs */
static bool
s2_v4_pair_codes(const uint8_t swz[S2_VEC4])
{
   return s2_fmad_code(swz[0], swz[1]) != S2_FMAD_CODE_VAL_NONE &&
          s2_fmad_code(swz[2], swz[3]) != S2_FMAD_CODE_VAL_NONE;
}

/* an op the internal registers take: a vec4 fmul, fadd, fsub or ffma of F32, a source not a
 * constant, writing an SSA value whole. A vec3 one too, as the stock compiler does jellyfish's
 * color sums (sgx544-observed.md 3): its words make a fourth lane as a copy of the third
 * (s2_v4_lane). Not a vec3 held out of order (s2_plan_layouts), nor with
 * SGX_COMPILER_DEBUG2=nov3iregs */
#define S2_V4_VEC3_COMPS 3u
/* a vec3 op's lanes: its last computed lane, and the fourth, computed for nothing */
#define S2_V4_VEC3_LAST_LANE (S2_V4_VEC3_COMPS - 1u)
#define S2_V4_SPARE_LANE S2_V4_VEC3_COMPS
/* s2_v4_code's passes over a spare lane: the addend codes first, then any */
#define S2_V4_CODE_PASSES 2u

static bool
s2_v4_op(const struct s2_ctx *s, nir_alu_instr *alu)
{
   if (alu->op != nir_op_fmul && alu->op != nir_op_fadd && alu->op != nir_op_fsub &&
       alu->op != nir_op_ffma && alu->op != nir_op_fmad)
      return false;
   const unsigned comps = alu->def.num_components;
   if ((comps != S2_VEC4 && comps != S2_V4_VEC3_COMPS) || alu->def.bit_size != 32)
      return false;
   if (comps == S2_V4_VEC3_COMPS &&
       (sgx_debug2(s->c, SGX_DBG2_NO_VEC3_IREGS) || (s->layouts && s->layouts[alu->def.index].set)))
      return false;
   nir_legacy_alu_dest ld = nir_legacy_chase_alu_dest(&alu->def);
   if (!ld.dest.is_ssa || ld.fsat || ld.write_mask != BITFIELD_MASK(comps))
      return false;
   for (unsigned m = 0; m < nir_op_infos[alu->op].num_inputs; m++) {
      nir_legacy_alu_src ls = nir_legacy_chase_alu_src(&alu->src[m], true);
      if (!ls.src.is_ssa || nir_def_instr(ls.src.ssa)->type != nir_instr_type_load_const)
         return true;
   }
   return false;
}

/* what an op's source m is: an internal value or not, its lanes and modifiers, one register */
struct s2_v4_info {
   bool internal, scalar, neg, abs;
   /* a dependent read's F32 texel (0-255 as read): staged into an internal register by a
    * four-lane multiply by 1/255 (s2_v4_fix_k), not scaled pair by pair (s2_dep_f32_channel) */
   bool scaled;
   unsigned def;
   uint8_t swz[S2_VEC4];
};

static bool s2_dep_texel_is_color(const struct s2_ctx *s, nir_tex_instr *tex);
static bool s2_dep_color_k_vec(const struct s2_ctx *s, const nir_alu_instr *alu,
                                const nir_def *tdef, uint32_t *kword, uint32_t *kmask);

/* whether instr is a dependent read whose texel comes back as F32 (s2_emit_dep_tex's f32), its
 * scale left to the internal path (not with SGX_COMPILER_DEBUG2=nov3iregs) */
static bool
s2_v4_dep_f32(const struct s2_ctx *s, nir_instr *instr)
{
   const struct sgx_compile_options *o = s->c->opts;

   /* (normalized by the texture unit, it needs no scale: an F32 value like any other) */
   if (instr->type != nir_instr_type_tex || sgx_debug2(s->c, SGX_DBG2_NO_VEC3_IREGS) ||
       s2_dep_unorm(s))
      return false;
   nir_tex_instr *tex = nir_instr_as_tex(instr);

   return s->all_dep && tex != s->pds_tex && !s->dep_eager && !(tex->backend_flags & SGX_TEX_WORD) &&
          tex->sampler_dim != GLSL_SAMPLER_DIM_CUBE && !sgx_debug(s->c, SGX_DBG_NO_DEP_F32) &&
          !o->dep_raw_on && !o->dep_texf32 && !o->dep_smp_mask && !s2_dep_texel_is_color(s, tex);
}

/* the component lane k of a v4 op reads: a vec3 op's fourth lane is its third again */
static unsigned
s2_v4_lane(const nir_alu_instr *alu, unsigned k)
{
   return MIN2(k, alu->def.num_components - 1);
}

static void
s2_v4_info(const struct s2_ctx *s, nir_alu_instr *alu, unsigned m, struct s2_v4_info *o)
{
   nir_legacy_alu_src ls = nir_legacy_chase_alu_src(&alu->src[m], true);
   memset(o, 0, sizeof(*o));
   for (unsigned k = 0; k < S2_VEC4; k++)
      o->swz[k] = ls.swizzle[s2_v4_lane(alu, k)];
   o->abs = ls.fabs;
   o->neg = ls.fneg ^ (alu->op == nir_op_fsub && m == 1);
   o->scalar = o->swz[0] == o->swz[1] && o->swz[0] == o->swz[2] && o->swz[0] == o->swz[3];
   if (!ls.src.is_ssa)
      return;
   o->def = ls.src.ssa->index;
   o->internal = s->iv_internal && s->iv_internal[o->def];
   nir_instr *p = nir_def_instr(ls.src.ssa);
   o->scaled = s2_v4_dep_f32(s, p);
   if (alu->def.num_components == S2_V4_VEC3_COMPS && !o->scalar) {
      /* a vec3 op's fourth lane is computed for nothing: read whatever lane gives the swizzle
       * a code (an internal source's own fourth lane is such a lane too) */
      if (o->swz[0] == o->swz[1] && o->swz[0] == o->swz[S2_V4_VEC3_LAST_LANE]) {
         o->swz[S2_V4_SPARE_LANE] = o->swz[0];
         o->scalar = true;
      } else if (o->internal) {
         const uint8_t last = o->swz[S2_V4_VEC3_LAST_LANE];
         bool found = false;
         for (unsigned pass = 0; pass < S2_V4_CODE_PASSES && !found; pass++) {
            for (unsigned l = 0; l < S2_VEC4 && !found; l++) {
               o->swz[S2_V4_SPARE_LANE] = l;
               found = s2_v4_code(o->swz, pass == 0) != S2_V4_CODE_NONE;
            }
         }
         if (!found)
            o->swz[S2_V4_SPARE_LANE] = last;
      }
   }
   if (p->type == nir_instr_type_load_const) {
      nir_load_const_instr *lc = nir_instr_as_load_const(p);
      o->scalar = true;
      for (unsigned k = 1; k < S2_VEC4; k++)
         o->scalar &= lc->value[o->swz[k]].u32 == lc->value[o->swz[0]].u32;
   }
}

/* how an op goes: which word, which source goes where, what it stages first */
enum s2_v4_kind {
   S2_V4_C01,   /* class 0x01: fmul, fadd */
   S2_V4_C03,   /* class 0x03's multiply-add */
   S2_V4_SPLIT, /* ffma as a class 0x01 multiply, then an add */
};

struct s2_v4_plan {
   uint8_t kind;
   bool four;      /* the result is internal; else pair words into its vreg */
   bool exported;  /* class 0x01 to pairs with both sources internal: four lanes, then pairs */
   uint8_t add, b; /* class 0x01 (and SPLIT's multiply): the addend's and srcb's source */
   bool stage_add;
   uint8_t a, bb;  /* class 0x03: A's and B's source (C is 2) */
   bool stage_b, stage_c, fix_a;
   unsigned freed; /* SPLIT: internal factors read last by the multiply, free for the add */
   unsigned words, peak; /* the words; the registers it takes past the live values */
};

/* class 0x01's roles for sources x0, x1 (fmul or fadd): the addend one register or an internal
 * register by a pattern code, srcb anything; for a pair result one internal source goes in srcb */
static void
s2_v4_plan_c01(bool mul, const struct s2_v4_info *x0, const struct s2_v4_info *x1, bool four,
               struct s2_v4_plan *p)
{
   const struct s2_v4_info *x[2] = {x0, x1};
   bool ok[2];
   p->kind = S2_V4_C01;
   for (unsigned m = 0; m < 2; m++)
      ok[m] = (x[m]->internal ? s2_v4_code(x[m]->swz, true) != S2_V4_CODE_NONE : x[m]->scalar) &&
              (mul || !x[m]->neg);
   if (!four && x0->internal != x1->internal) {
      p->b = x0->internal ? 0 : 1;
      p->add = 1 - p->b;
      p->words = S2_VEC4 / S2_LANES;
      p->peak = 0;
      return;
   }
   p->add = ok[1] && !ok[0] ? 1 : 0;
   if (!ok[0] && !ok[1] && x0->internal && !x1->internal)
      p->add = 1; /* the internal one keeps its swizzle in srcb */
   /* a dependent read's F32 texel is staged with its 1/255 scale in the same word (s2_v4_fix_k):
    * the addend's place, where staging is, whatever the other source is (srcb reads anything) */
   if (x[1 - p->add]->scaled && !x[p->add]->scaled && (mul || !x[p->add]->neg))
      p->add = 1 - p->add;
   p->b = 1 - p->add;
   p->stage_add = !ok[p->add];
   p->words = 1 + p->stage_add;
   p->peak = p->stage_add + 1;
   if (!four) {
      p->exported = true;
      p->words += S2_VEC4 / S2_LANES;
   }
}

/* class 0x03's roles: C the addend, B the factor in an internal register, A the other */
static void
s2_v4_plan_c03(const struct s2_v4_info x[3], bool four, struct s2_v4_plan *p)
{
   bool ok[3];
   for (unsigned m = 0; m < 3; m++)
      ok[m] = x[m].internal &&
              (four ? s2_v4_code(x[m].swz, false) != S2_V4_CODE_NONE : s2_v4_pair_codes(x[m].swz));
   p->kind = S2_V4_C03;
   p->stage_c = !ok[2];
   unsigned best = UINT_MAX;
   for (unsigned a = 0; a < 2; a++) {
      unsigned bb = 1 - a;
      bool stage_b = !ok[bb], fix_a = x[a].internal && !ok[a];
      if (stage_b + fix_a < best) {
         best = stage_b + fix_a;
         p->a = a, p->bb = bb, p->stage_b = stage_b, p->fix_a = fix_a;
      }
   }
   unsigned staged = p->stage_b + p->stage_c + p->fix_a;
   p->words = (four ? 1 : S2_VEC4 / S2_LANES) + staged;
   p->peak = staged + four;
}

/* the plan for op alu (s2_v4_op), its result internal or not */
static void
s2_v4_plan_of(const struct s2_ctx *s, nir_alu_instr *alu, unsigned index, struct s2_v4_plan *p)
{
   struct s2_v4_info x[3];
   unsigned n = nir_op_infos[alu->op].num_inputs;
   memset(p, 0, sizeof(*p));
   for (unsigned m = 0; m < n; m++)
      s2_v4_info(s, alu, m, &x[m]);
   p->four = s->iv_internal[alu->def.index];
   if (alu->op != nir_op_ffma && alu->op != nir_op_fmad) {
      s2_v4_plan_c01(alu->op == nir_op_fmul, &x[0], &x[1], p->four, p);
      return;
   }
   s2_v4_plan_c03(x, p->four, p);
   /* or the multiply into a scratch register, then the add (its addend that register) */
   struct s2_v4_plan q = {0};
   s2_v4_plan_c01(true, &x[0], &x[1], true, &q);
   if (!p->four && x[2].internal)
      return;
   for (unsigned m = 0; m < 2; m++) {
      if (!x[m].internal || s->iv_last[x[m].def] != index ||
          (x[2].internal && x[2].def == x[m].def) || (m == 1 && x[0].def == x[1].def))
         continue;
      q.freed++;
   }
   q.kind = S2_V4_SPLIT;
   q.four = p->four;
   q.words = 1 + q.stage_add + (p->four ? 1 : S2_VEC4 / S2_LANES);
   q.peak = MAX2(q.stage_add + 1, p->four ? 2 - MIN2(q.freed, 1u) : 1);
   if (q.words < p->words || (q.words == p->words && q.peak < p->peak))
      *p = q;
}

/* whether the op takes the internal path: its result internal, or a source */
static bool
s2_v4_emitted(const struct s2_ctx *s, nir_alu_instr *alu)
{
   if (!s->iv_internal || !s2_v4_op(s, alu))
      return false;
   if (s->iv_internal[alu->def.index])
      return true;
   for (unsigned m = 0; m < nir_op_infos[alu->op].num_inputs; m++) {
      struct s2_v4_info x;
      s2_v4_info(s, alu, m, &x);
      if (x.internal)
         return true;
   }
   return false;
}

/* an instruction an internal value may not live across: a sample, a branch, an intrinsic that
 * is more than a register or input read, or a word that stages through i0/i1 itself */
static bool
s2_v4_barrier(const struct s2_ctx *s, nir_instr *instr)
{
   switch (instr->type) {
   case nir_instr_type_tex:
      return !s->iregs_cross;
   case nir_instr_type_jump:
   case nir_instr_type_call:
      return true;
   case nir_instr_type_intrinsic:
      switch (nir_instr_as_intrinsic(instr)->intrinsic) {
      case nir_intrinsic_load_input:
      case nir_intrinsic_load_interpolated_input:
      case nir_intrinsic_load_barycentric_pixel:
      case nir_intrinsic_load_barycentric_centroid:
      case nir_intrinsic_load_uniform:
      case nir_intrinsic_load_reg:
      case nir_intrinsic_decl_reg:
         return false;
      default:
         return true;
      }
   case nir_instr_type_alu: {
      nir_alu_instr *alu = nir_instr_as_alu(instr);
      if (s2_v4_emitted(s, alu))
         return false;
      return alu->op == nir_op_ffma || alu->op == nir_op_fmad || alu->op == nir_op_fdot2 ||
             alu->op == nir_op_fdot3 ||
             alu->op == nir_op_fdot4 || alu->op == nir_op_fdph;
   }
   default:
      return false;
   }
}

/* whether every use of def is an op the internal registers take, in block b; the last one's
 * index in *last (a folded fneg or fabs passes its uses on) */
static bool
s2_v4_uses(const struct s2_ctx *s, nir_def *def, nir_block *b, unsigned *last)
{
   nir_foreach_use_including_if (src, def) {
      if (nir_src_is_if(src))
         return false;
      nir_instr *u = nir_src_use_instr(src);
      if (u->block != b || u->type != nir_instr_type_alu)
         return false;
      nir_alu_instr *ua = nir_instr_as_alu(u);
      if ((ua->op == nir_op_fneg || ua->op == nir_op_fabs) && nir_legacy_float_mod_folds(ua)) {
         if (!s2_v4_uses(s, &ua->def, b, last))
            return false;
         continue;
      }
      if (!s2_v4_op(s, ua))
         return false;
      *last = MAX2(*last, u->index);
   }
   return true;
}

/* one pass over a block: the internal values live at each op fit i0-i2 with what the op takes
 * besides; else one leaves the registers (false: nothing changed) */
static bool
s2_plan_iregs_block(struct s2_ctx *s, nir_block *b)
{
   unsigned live[S2_IREGS_POOL + 1], n_live = 0;

   nir_foreach_instr (instr, b) {
      if (s2_v4_barrier(s, instr) && n_live) {
         for (unsigned k = 0; k < n_live; k++)
            s->iv_internal[live[k]] = 0;
         return true;
      }
      if (instr->type != nir_instr_type_alu)
         continue;
      nir_alu_instr *alu = nir_instr_as_alu(instr);
      if (s2_v4_emitted(s, alu)) {
         struct s2_v4_plan p;
         s2_v4_plan_of(s, alu, instr->index, &p);
         if (n_live + p.peak > S2_IREGS_POOL) {
            if (s->iv_internal[alu->def.index]) {
               s->iv_internal[alu->def.index] = 0;
            } else if (n_live) {
               unsigned far = 0;
               for (unsigned k = 1; k < n_live; k++)
                  if (s->iv_last[live[k]] > s->iv_last[live[far]])
                     far = k;
               s->iv_internal[live[far]] = 0;
            }
            return true;
         }
      }
      for (unsigned k = 0; k < n_live;) {
         if (s->iv_last[live[k]] <= instr->index)
            live[k] = live[--n_live];
         else
            k++;
      }
      if (s->iv_internal[alu->def.index])
         live[n_live++] = alu->def.index;
   }
   /* (a value read in no later block: s2_v4_uses) */
   return false;
}

static void
s2_plan_iregs(struct s2_ctx *s, nir_function_impl *impl)
{
   if (!s->iregs || s->c->stage != MESA_SHADER_FRAGMENT)
      return;
   if (!s->c->instrs_indexed)
      nir_index_instrs(impl);
   s->iv_internal = rzalloc_array(s->c, uint8_t, impl->ssa_alloc + 1);
   s->iv_last = rzalloc_array(s->c, unsigned, impl->ssa_alloc + 1);
   memset(s->ireg_owner, -1, sizeof(s->ireg_owner));
   nir_foreach_block (b, impl) {
      nir_foreach_instr (instr, b) {
         if (instr->type != nir_instr_type_alu)
            continue;
         nir_alu_instr *alu = nir_instr_as_alu(instr);
         unsigned last = 0;
         if (s2_v4_op(s, alu) && s2_v4_uses(s, &alu->def, b, &last) && last > instr->index) {
            s->iv_internal[alu->def.index] = 1;
            s->iv_last[alu->def.index] = last;
         }
      }
   }
   bool changed = true;
   while (changed) {
      changed = false;
      nir_foreach_block (b, impl)
         changed |= s2_plan_iregs_block(s, b);
   }
}

/* a source as the words read it: an internal register or a run (its first register, the pair
 * after it, which the selects may reach), each lane's select, the modifiers */
struct s2_v4_src {
   struct s2_ref r, next;
   uint8_t sel[S2_VEC4];
   bool neg, abs, scalar;
};

/* an internal register free of the live values and the registers in busy */
static unsigned
s2_v4_take(struct s2_ctx *s, unsigned *busy)
{
   for (unsigned n = 0; n < S2_IREGS_POOL; n++) {
      if (s->ireg_owner[n] >= 0 || (*busy & BIT(n)))
         continue;
      *busy |= BIT(n);
      return n;
   }
   sgx_fail(s->c, "USSE2: iregs ran out of internal registers (s2_plan_iregs)");
   return 0;
}

/* the lanes of source m, fsub's second negated */
static void
s2_v4_refs(struct s2_ctx *s, nir_alu_instr *alu, unsigned m, struct s2_ref r[S2_VEC4])
{
   for (unsigned k = 0; k < S2_VEC4; k++) {
      r[k] = s2_alu_src(s, alu, m, s2_v4_lane(alu, k));
      if (alu->op == nir_op_fsub && m == 1) {
         if (r[k].file == S2_K)
            r[k].n ^= S2_F32_NEG_ZERO_BITS;
         else
            r[k].neg = !r[k].neg;
      }
   }
}

/* a source that is not internal as a run (or one register) of the forms in bank r, pa or (with
 * pairsa) sa: copied, or a literal, when it is not one. mods_ok: the word reads the run as srcb,
 * which takes a negate (class 0x01's h-field, or fsub for an add) and an absolute value (h6), so
 * runneg may keep them on the run */
static void
s2_v4_run_mods(struct s2_ctx *s, const struct s2_ref r_in[S2_VEC4], struct s2_v4_src *o,
               bool mods_ok)
{
   const unsigned forms = S2_FORM_VEC_FLAG | (s->pair_sa ? S2_FORM_SA_FLAG : 0);
   struct s2_ref r[S2_VEC4];
   memcpy(r, r_in, sizeof(r));
   memset(o, 0, sizeof(*o));

   bool same = true, consts = true;
   for (unsigned k = 0; k < S2_VEC4; k++) {
      same &= s2_ref_equal(&r[k], &r[0]) && r[k].neg == r[0].neg && r[k].abs == r[0].abs;
      consts &= r[k].file == S2_K;
   }
   if (consts) {
      uint32_t w[S2_VEC4];
      for (unsigned k = 0; k < S2_VEC4; k++)
         w[k] = r[k].n;
      struct s2_ref l = s->pair_sa ? s2_lit(s, w, same ? 1 : S2_VEC4) : s2_ref(S2_NONE, 0);
      if (l.file == S2_NONE) {
         unsigned t = s2_new_vreg(s, same ? 1 : S2_VEC4);
         s2_vreg(s, t)->contig = !same;
         for (unsigned k = 0; k < (same ? 1 : S2_VEC4); k++)
            s2_limm(s, s2_vref(t, k), w[k]);
         l = s2_vref(t, 0);
      }
      for (unsigned k = 0; k < S2_VEC4; k++) {
         r[k] = l;
         if (!same) {
            if (l.file == S2_V)
               r[k].comp += k;
            else
               r[k].n += k;
         }
      }
   }

   const struct s2_ref *f = &r[0];
   bool fits = true;
   unsigned lo = UINT_MAX, hi = 0;
   for (unsigned k = 0; k < S2_VEC4; k++) {
      fits &= s2_pair_file_in(r[k].file, forms) && s2_same_unit(&r[k], f) &&
              r[k].neg == f->neg && r[k].abs == f->abs;
      lo = MIN2(lo, s2_pos(&r[k]));
      hi = MAX2(hi, s2_pos(&r[k]));
   }
   unsigned e = lo & ~1u;
   if (!fits || hi >= e + S2_VEC4) {
      unsigned t = s2_new_vreg(s, S2_VEC4);
      /* runneg: one negate and absolute value on every lane stay on the run's operand, the lanes
       * copied plain (a constant's bits folded as they were: a limm either way) */
      bool keep = mods_ok && sgx_so(s->c, SGX_SO_RUN_NEG_FLAG) && (f->neg || f->abs);
      for (unsigned k = 0; k < S2_VEC4; k++)
         keep &= r[k].file != S2_K && r[k].neg == f->neg && r[k].abs == f->abs;
      const bool neg = f->neg, abs = f->abs;

      s2_vreg(s, t)->contig = true;
      for (unsigned k = 0; k < S2_VEC4; k++) {
         struct s2_ref x = r[k];

         if (keep)
            x.neg = x.abs = false;
         s2_copy(s, s2_vref(t, k), x);
      }
      for (unsigned k = 0; k < S2_VEC4; k++) {
         r[k] = s2_vref(t, k);
         r[k].neg = keep && neg;
         r[k].abs = keep && abs;
      }
      e = 0;
      hi = S2_VEC4 - 1;
   }
   o->neg = r[0].neg;
   o->abs = r[0].abs;
   o->r = s2_pair_base(r[0]);
   if (o->r.file == S2_V)
      o->r.comp = e;
   else
      o->r.n = e;
   for (unsigned k = 0; k < S2_VEC4; k++)
      o->sel[k] = s2_pos(&r[k]) - e;
   o->scalar = o->sel[0] == o->sel[1] && o->sel[0] == o->sel[2] && o->sel[0] == o->sel[3];
   if (hi >= e + S2_LANES) {
      if (o->r.file == S2_V)
         s2_vreg(s, o->r.n)->contig = true;
      o->next = o->r;
      if (o->r.file == S2_V)
         o->next.comp += S2_LANES;
      else
         o->next.n += S2_LANES;
   }
}

static void
s2_v4_run(struct s2_ctx *s, const struct s2_ref r_in[S2_VEC4], struct s2_v4_src *o)
{
   s2_v4_run_mods(s, r_in, o, false);
}

/* source m as the words read it: an internal value's register, else s2_v4_run's (mods_ok: as
 * s2_v4_run_mods) */
static void
s2_v4_src_mods(struct s2_ctx *s, nir_alu_instr *alu, unsigned m, struct s2_v4_src *o, bool mods_ok)
{
   struct s2_v4_info x;
   s2_v4_info(s, alu, m, &x);
   if (x.internal) {
      memset(o, 0, sizeof(*o));
      o->r = s2_ref(S2_I, s->vals[x.def].n);
      memcpy(o->sel, x.swz, sizeof(o->sel));
      o->neg = x.neg;
      o->abs = x.abs;
      o->scalar = x.scalar;
      return;
   }
   struct s2_ref r[S2_VEC4];
   s2_v4_refs(s, alu, m, r);
   s2_v4_run_mods(s, r, o, mods_ok);
}

static void
s2_v4_src(struct s2_ctx *s, nir_alu_instr *alu, unsigned m, struct s2_v4_src *o)
{
   s2_v4_src_mods(s, alu, m, o, false);
}

/* srcb's four lane selects (two bits each: l15-16, l18-19, l21 and h2, h18 and h21) */
static void
s2_v4_srcb_sel(struct s2_ins *i, const uint8_t sel[S2_VEC4])
{
   i->in.unnamed[SGX2_ISA_UNNAMED_C01_L15_17] = sel[0] ^ SGX2_ISA_C01_L15_17_VAL_USUAL;
   i->in.src[1].lane = sel[1] & S2_V4_SEL_LOW_FLAG ? SGX2_ISA_LANE_XY : SGX2_ISA_LANE_X;
   i->in.unnamed[SGX2_ISA_UNNAMED_C01_L19_21] =
      ((sel[1] >> S2_V4_SEL_HIGH_SHIFT) | (sel[2] & S2_V4_SEL_LOW_FLAG) << S2_V4_L19_21_L21_SHIFT) ^
      SGX2_ISA_C01_L19_21_VAL_USUAL;
   i->in.unnamed[SGX2_ISA_UNNAMED_C01_H2] = (sel[2] >> S2_V4_SEL_HIGH_SHIFT) ^
                                            SGX2_ISA_C01_H2_VAL_USUAL;
   i->in.unnamed[SGX2_ISA_UNNAMED_C01_H18] = (sel[3] & S2_V4_SEL_LOW_FLAG) ^
                                             SGX2_ISA_C01_H18_VAL_USUAL;
   i->in.unnamed[SGX2_ISA_UNNAMED_C01_H21] = (sel[3] >> S2_V4_SEL_HIGH_SHIFT) ^
                                             SGX2_ISA_C01_H21_VAL_USUAL;
}

/* the addend's pattern code (h12-15) */
static void
s2_v4_addend_code(struct s2_ins *i, unsigned code)
{
   i->in.unnamed[SGX2_ISA_UNNAMED_C01_H12] =
      !!(code & S2_V4_CODE_H12_FLAG) ^ SGX2_ISA_C01_H12_VAL_USUAL;
   i->in.unnamed[SGX2_ISA_UNNAMED_C01_H13] =
      !!(code & S2_V4_CODE_H13_FLAG) ^ SGX2_ISA_C01_H13_VAL_USUAL;
   i->in.unnamed[SGX2_ISA_UNNAMED_C01_H14] =
      !!(code & S2_V4_CODE_H14_FLAG) ^ SGX2_ISA_C01_H14_VAL_USUAL;
   i->in.unnamed[SGX2_ISA_UNNAMED_C01_H15] =
      !!(code & S2_V4_CODE_H15_FLAG) ^ SGX2_ISA_C01_H15_VAL_USUAL;
}

/* the five-bit code of a swizzle whose lane w is not written (a vec3's): the first code any w
 * gives */
static unsigned
s2_v4_code_xyz(const uint8_t swz[S2_VEC4])
{
   uint8_t t[S2_VEC4];

   memcpy(t, swz, sizeof(t));
   for (unsigned w = 0; w < S2_VEC4; w++) {
      t[S2_V4_SPARE_LANE] = w;
      unsigned code = s2_v4_code(t, false);
      if (code != S2_V4_CODE_NONE)
         return code;
   }
   return S2_V4_CODE_NONE;
}

/* SGX_COMPILER_DEBUG2=c03four: i<dreg> = a * b as one class 0x03 word of width 6 (usse2-isa.md
 * "Class 0x03 width 6", oracle), a a run of r, pa or sa and b an internal register, each by
 * its five-bit code, over the lanes the op writes (s->v4_lanes). Only xyz has been seen in the
 * reference compiler's words (h10, lane w, is open), so a four-lane op keeps class 0x01's form.
 * False when the form cannot read them */
static bool
s2_v4_c03_mul(struct s2_ctx *s, unsigned dreg, struct s2_v4_src a, struct s2_v4_src b)
{
   if (!sgx_debug2(s->c, SGX_DBG2_C03_FOUR) || s->v4_lanes != BITFIELD_MASK(S2_V4_VEC3_COMPS))
      return false;
   if (a.r.file == S2_I) {
      struct s2_v4_src t = a;
      a = b;
      b = t;
   }
   if (a.r.file == S2_I || b.r.file != S2_I || a.r.file == S2_K)
      return false;
   const unsigned ac = s2_v4_code_xyz(a.sel), bc = s2_v4_code_xyz(b.sel);
   if (ac == S2_V4_CODE_NONE || bc == S2_V4_CODE_NONE)
      return false;
   if (a.r.file == S2_V)
      s2_vreg(s, a.r.n)->contig = true;
   struct s2_ins *i = s2_add(s, SGX2_ISA_OPC_FDP);
   sgx2_isa_fmad_pack(&i->in, ac, bc, 0, SGX2_ISA_C03_MUL_C_CODE_VAL, false, false);
   i->in.width = SGX2_ISA_FDP_WIDTH_VAL_MUL;
   i->in.unnamed[SGX2_ISA_UNNAMED_C03_H11] =
      SGX2_ISA_FMAD_H11_VAL_PROBED ^ SGX2_ISA_C03_H11_VAL_USUAL;
   i->in.wmask = s->v4_lanes & BITFIELD_MASK(SGX2_ISA_C03_MASK_XY_BITS);
   i->in.unnamed[SGX2_ISA_UNNAMED_C03_H9_10] =
      (s->v4_lanes >> SGX2_ISA_C03_MASK_XY_BITS) ^ SGX2_ISA_C03_H9_10_VAL_USUAL;
   i->dst = s2_ref(S2_I, dreg);
   i->src[0] = a.r;
   i->in.src[0].neg = a.neg ^ b.neg;
   i->in.src[0].abs = a.abs;
   i->src[1] = b.r;
   i->in.src[1].abs = b.abs;
   return true;
}

/* SGX_COMPILER_DEBUG2=c03four: i<dreg> = a + b (b negated for fsub) as one class 0x03 word of
 * width 2 (usse2-isa.md "Class 0x03 width 2", oracle), one a run and the other an internal
 * register (C), over xyz as s2_v4_c03_mul. False when the form cannot read them */
static bool
s2_v4_c03_add(struct s2_ctx *s, enum sgx2_isa_opc opc, unsigned dreg, struct s2_v4_src a,
              struct s2_v4_src b)
{
   if (!sgx_debug2(s->c, SGX_DBG2_C03_FOUR) || s->v4_lanes != BITFIELD_MASK(S2_V4_VEC3_COMPS))
      return false;
   if (opc == SGX2_ISA_OPC_FSUB)
      b.neg = !b.neg;
   if (a.r.file == S2_I) {
      struct s2_v4_src t = a;
      a = b;
      b = t;
   }
   if (a.r.file == S2_I || b.r.file != S2_I || a.r.file == S2_K)
      return false;
   const unsigned ac = s2_v4_code_xyz(a.sel), cc = s2_v4_code_xyz(b.sel);
   if (ac == S2_V4_CODE_NONE || cc >= SGX2_ISA_C03_ADD_C_CODES)
      return false;
   if (a.r.file == S2_V)
      s2_vreg(s, a.r.n)->contig = true;
   struct s2_ins *i = s2_add(s, SGX2_ISA_OPC_FDP);
   sgx2_isa_fmad_pack(&i->in, ac, SGX2_ISA_C03_ADD_B_CODE_VAL, b.r.n, cc,
                      b.abs, b.neg);
   i->in.width = SGX2_ISA_FDP_WIDTH_VAL_ADD;
   i->in.unnamed[SGX2_ISA_UNNAMED_C03_H11] =
      SGX2_ISA_FMAD_H11_VAL_PROBED ^ SGX2_ISA_C03_H11_VAL_USUAL;
   i->in.wmask = s->v4_lanes & BITFIELD_MASK(SGX2_ISA_C03_MASK_XY_BITS);
   i->in.unnamed[SGX2_ISA_UNNAMED_C03_H9_10] =
      (s->v4_lanes >> SGX2_ISA_C03_MASK_XY_BITS) ^ SGX2_ISA_C03_H9_10_VAL_USUAL;
   i->dst = s2_ref(S2_I, dreg);
   i->src[0] = a.r;
   i->in.src[0].neg = a.neg;
   i->in.src[0].abs = a.abs;
   /* B's fields hold 0 (border 7 with h2); C's register is in the selects, named here as a
    * read of it */
   i->src[2] = b.r;
   return true;
}

/* class 0x01, four lanes into i<dreg>: add op b, the addend one register (its lane the code)
 * or an internal register by its code */
static void
s2_v4_c01_four(struct s2_ctx *s, enum sgx2_isa_opc opc, unsigned dreg, struct s2_v4_src add,
               struct s2_v4_src b)
{
   if (opc == SGX2_ISA_OPC_FMUL && s2_v4_c03_mul(s, dreg, add, b))
      return;
   if ((opc == SGX2_ISA_OPC_FADD || opc == SGX2_ISA_OPC_FSUB) &&
       s2_v4_c03_add(s, opc, dreg, add, b))
      return;
   if (opc == SGX2_ISA_OPC_FMUL) {
      b.neg ^= add.neg;
      add.neg = false;
   } else if (b.neg) {
      opc = SGX2_ISA_OPC_FSUB;
      b.neg = false;
   }
   assert(!add.neg);
   struct s2_ins *i = s2_add(s, opc);
   i->in.wmask = SGX2_ISA_WMASK_VAL_XY;
   i->in.unnamed[SGX2_ISA_UNNAMED_C01_H7_8] = i->in.wmask ^ SGX2_ISA_C01_H7_8_VAL_USUAL;
   i->in.unnamed[SGX2_ISA_UNNAMED_C01_H9_11] =
      S2_C01_H9_11_VAL_I4_READ ^ SGX2_ISA_C01_H9_11_VAL_USUAL;
   i->dst = s2_ref(S2_I, dreg);
   i->src[2] = add.r;
   i->in.src[2].lane = SGX2_ISA_LANE_XY;
   s2_v4_addend_code(i, add.r.file == S2_I ? s2_v4_code(add.sel, true) : add.sel[0]);
   i->in.unnamed[SGX2_ISA_UNNAMED_C01_H4] = add.abs ^ SGX2_ISA_C01_H4_VAL_USUAL;
   i->src[1] = b.r;
   i->in.src[1].neg = b.neg;
   i->in.unnamed[SGX2_ISA_UNNAMED_C01_H6] = b.abs ^ SGX2_ISA_C01_H6_VAL_USUAL;
   s2_v4_srcb_sel(i, b.sel);
   /* the run's second pair: read by the word, not an operand of it */
   i->src[0] = b.next;
}

/* the scalar 1.0 as an addend: a literal in sa, else a limm */
static struct s2_v4_src
s2_v4_one(struct s2_ctx *s)
{
   struct s2_ref r[S2_VEC4];
   for (unsigned k = 0; k < S2_VEC4; k++)
      r[k] = s2_ref(S2_K, S2_F32_ONE_BITS);
   struct s2_v4_src o;
   s2_v4_run(s, r, &o);
   return o;
}

/* x into a scratch register as it reads, modifiers applied: 1.0 times x */
static struct s2_v4_src
s2_v4_fix(struct s2_ctx *s, const struct s2_v4_src *x, unsigned *busy)
{
   unsigned n = s2_v4_take(s, busy);
   s2_v4_c01_four(s, SGX2_ISA_OPC_FMUL, n, s2_v4_one(s), *x);
   struct s2_v4_src o = {.r = s2_ref(S2_I, n), .sel = {0, 1, 2, 3}};
   return o;
}

/* source m of alu, a dependent read's F32 texel (s2_v4_info's scaled), as the run its read
 * returned, unscaled: false when it is not one, or when a pair word has scaled a channel it
 * reads in place already (s2_dep_f32_channel) */
static bool
s2_v4_raw_src(struct s2_ctx *s, nir_alu_instr *alu, unsigned m, struct s2_v4_src *o)
{
   struct s2_v4_info x;
   s2_v4_info(s, alu, m, &x);
   if (!x.scaled || x.internal)
      return false;
   const struct s2_val *v = &s->vals[x.def];
   if (v->kind != S2_VAL_DEPTEXEL || !s->dep_f32[v->k[0]])
      return false;
   nir_legacy_alu_src ls = nir_legacy_chase_alu_src(&alu->src[m], true);
   const unsigned read = v->k[0];
   const int tv = s->dep_tex_vreg[read];
   struct s2_ref r[S2_VEC4];
   for (unsigned k = 0; k < S2_VEC4; k++) {
      const unsigned byte = s2_dep_byte_of(s, v->comp, ls.swizzle[s2_v4_lane(alu, k)]);
      if (s->dep_conv[read][byte] >= 0)
         return false;
      r[k] = tv >= 0 ? s2_vref((unsigned)tv, byte) : s2_pa(s, v->n + byte);
      r[k].neg = x.neg;
      r[k].abs = x.abs;
   }
   s2_v4_run(s, r, o);
   return true;
}

/* x into a scratch register as it reads, modifiers applied, times the scalar k */
static struct s2_v4_src
s2_v4_fix_k(struct s2_ctx *s, const struct s2_v4_src *x, unsigned *busy, float k)
{
   struct s2_ref r[S2_VEC4];
   for (unsigned l = 0; l < S2_VEC4; l++)
      r[l] = s2_ref(S2_K, fui(k));
   struct s2_v4_src ks;
   s2_v4_run(s, r, &ks);
   unsigned n = s2_v4_take(s, busy);
   s2_v4_c01_four(s, SGX2_ISA_OPC_FMUL, n, ks, *x);
   struct s2_v4_src o = {.r = s2_ref(S2_I, n), .sel = {0, 1, 2, 3}};
   return o;
}

/* source m of alu into a scratch register for class 0x03's B or C: a movi from r or pa (the
 * modifiers left to the word), else s2_v4_fix */
static struct s2_v4_src
s2_v4_stage(struct s2_ctx *s, nir_alu_instr *alu, unsigned m, unsigned *busy)
{
   struct s2_v4_info x;
   s2_v4_info(s, alu, m, &x);
   if (!x.internal) {
      struct s2_ref r[S2_VEC4];
      s2_v4_refs(s, alu, m, r);
      bool movi = true;
      for (unsigned k = 0; k < S2_VEC4; k++)
         movi &= s2_pair_file(r[k].file);
      if (movi) {
         unsigned n = s2_v4_take(s, busy);
         struct s2_v4_src o = {.r = s2_ref(S2_I, n), .sel = {0, 1, 2, 3}};
         s2_movi(s, n, r, BITFIELD_MASK(S2_VEC4), &o.neg, &o.abs);
         return o;
      }
   }
   struct s2_v4_src v;
   s2_v4_src(s, alu, m, &v);
   return s2_v4_fix(s, &v, busy);
}

/* class 0x01 into pairs of d from internal source b (srcb, its selects) and pair source x, both
 * by component: each register gets the component d's vreg holds there (s2_dst_regs) */
static void
s2_v4_c01_pairs(struct s2_ctx *s, enum sgx2_isa_opc opc, const struct s2_dst *d,
                const struct s2_ref x[S2_VEC4], struct s2_v4_src b)
{
   const struct s2_slot slot_a = {
      .forms = S2_FORM_VEC_FLAG | S2_FORM_X_FLAG | S2_FORM_Y_FLAG |
               (s->pair_sa ? S2_FORM_SA_FLAG : 0),
      .abs = true,
   };
   enum sgx2_isa_opc op = opc;
   if (opc != SGX2_ISA_OPC_FMUL && b.neg) {
      op = SGX2_ISA_OPC_FSUB;
      b.neg = false;
   }
   uint8_t comp_of[S2_VEC4];
   s2_dst_regs(s, d, comp_of);
   for (unsigned g = 0; g < S2_VEC4 / S2_LANES; g++) {
      const uint8_t *comp = &comp_of[S2_LANES * g];
      const struct s2_ref xg[S2_LANES] = {x[comp[0]], x[comp[1]]};
      uint8_t la;
      struct s2_ref pa = s2_pair_src(s, xg, BITFIELD_MASK(S2_LANES), slot_a, &la);
      struct s2_ins *i = s2_add(s, op);
      i->in.wmask = SGX2_ISA_WMASK_VAL_XY;
      i->dst = s2_vref(d->vreg, d->base + S2_LANES * g);
      i->src[2] = pa;
      i->in.src[2].lane = SGX2_ISA_LANE_XY;
      if (la != SGX2_ISA_LANE_XY) {
         i->in.unnamed[SGX2_ISA_UNNAMED_C01_H14] =
            S2_FALU_ADDEND_SCALAR_VAL ^ SGX2_ISA_C01_H14_VAL_USUAL;
         i->in.unnamed[SGX2_ISA_UNNAMED_C01_H12] =
            (la == SGX2_ISA_LANE_Y) ^ SGX2_ISA_C01_H12_VAL_USUAL;
      }
      i->in.unnamed[SGX2_ISA_UNNAMED_C01_H4] = pa.abs ^ SGX2_ISA_C01_H4_VAL_USUAL;
      i->src[1] = b.r;
      i->in.src[1].neg = b.neg;
      i->in.unnamed[SGX2_ISA_UNNAMED_C01_H6] = b.abs ^ SGX2_ISA_C01_H6_VAL_USUAL;
      uint8_t sel[S2_VEC4] = {b.sel[comp[0]], b.sel[comp[1]], 2, 3};
      s2_v4_srcb_sel(i, sel);
   }
}

/* an internal register's four lanes into the pairs of d: 1.0 times it, a pair a word */
static void
s2_v4_export(struct s2_ctx *s, const struct s2_dst *d, struct s2_v4_src v)
{
   struct s2_ref one[S2_VEC4];
   for (unsigned k = 0; k < S2_VEC4; k++)
      one[k] = s2_ref(S2_K, S2_F32_ONE_BITS);
   s2_v4_c01_pairs(s, SGX2_ISA_OPC_FMUL, d, one, v);
}

/* class 0x03: A * B + C into i<dreg> (four) or the pairs of d */
static void
s2_v4_c03(struct s2_ctx *s, bool four, unsigned dreg, const struct s2_dst *d, struct s2_v4_src a,
          const struct s2_v4_src *b, const struct s2_v4_src *c)
{
   bool pneg = a.neg ^ b->neg;
   unsigned acode = 0;
   if (a.r.file == S2_I)
      acode = four ? s2_v4_code(a.sel, false) : 0;
   else if (four)
      acode = s2_v4_code(a.sel, false);
   bool a_ok = four ? acode != S2_V4_CODE_NONE : s2_v4_pair_codes(a.sel);
   if (!a_ok) {
      /* (an internal A was fixed by the plan): a run the codes cannot read is copied */
      assert(a.r.file != S2_I);
      unsigned t = s2_new_vreg(s, S2_VEC4);
      s2_vreg(s, t)->contig = true;
      for (unsigned k = 0; k < S2_VEC4; k++) {
         struct s2_ref r = a.r;
         if (r.file == S2_V)
            r.comp += a.sel[k];
         else
            r.n += a.sel[k];
         r.abs = a.abs;
         s2_copy(s, s2_vref(t, k), r);
      }
      a = (struct s2_v4_src){.r = s2_vref(t, 0), .sel = {0, 1, 2, 3}};
      acode = S2_V4_CODE_IDENT;
   }
   struct s2_v4_src bo = *b, co = *c;
   if (!four && s2_vreg(s, d->vreg)->permuted) {
      /* d is held out of order (s2_plan_layouts): each register's component, where the pair
       * codes read those lanes; else the value keeps its own order (nothing has read it yet) */
      uint8_t comp_of[S2_VEC4], as[S2_VEC4];
      s2_dst_regs(s, d, comp_of);
      for (unsigned k = 0; k < S2_VEC4; k++) {
         as[k] = a.sel[comp_of[k]];
         bo.sel[k] = b->sel[comp_of[k]];
         co.sel[k] = c->sel[comp_of[k]];
      }
      if (s2_v4_pair_codes(as) && s2_v4_pair_codes(bo.sel) && s2_v4_pair_codes(co.sel)) {
         memcpy(a.sel, as, sizeof(a.sel));
         b = &bo;
         c = &co;
      } else {
         s2_vreg(s, d->vreg)->permuted = false;
      }
   }
   if (a.r.file == S2_V)
      s2_vreg(s, a.r.n)->contig = true;
   for (unsigned g = 0; g < (four ? 1 : S2_VEC4 / S2_LANES); g++) {
      unsigned ac = acode, bc, cc;
      if (four) {
         bc = s2_v4_code(b->sel, false);
         cc = s2_v4_code(c->sel, false);
      } else {
         ac = s2_fmad_code(a.sel[S2_LANES * g], a.sel[S2_LANES * g + 1]);
         bc = s2_fmad_code(b->sel[S2_LANES * g], b->sel[S2_LANES * g + 1]);
         cc = s2_fmad_code(c->sel[S2_LANES * g], c->sel[S2_LANES * g + 1]);
      }
      struct s2_ins *i = s2_add(s, SGX2_ISA_OPC_FDP);
      sgx2_isa_fmad_pack(&i->in, ac, bc, c->r.n, cc, c->abs, c->neg);
      i->in.unnamed[SGX2_ISA_UNNAMED_C03_H11] =
         SGX2_ISA_FMAD_H11_VAL_PROBED ^ SGX2_ISA_C03_H11_VAL_USUAL;
      i->in.wmask = SGX2_ISA_WMASK_VAL_XY;
      if (four) {
         i->in.unnamed[SGX2_ISA_UNNAMED_C03_H9_10] =
            S2_C03_H9_10_VAL_I4 ^ SGX2_ISA_C03_H9_10_VAL_USUAL;
         i->dst = s2_ref(S2_I, dreg);
      } else {
         i->dst = s2_vref(d->vreg, d->base + S2_LANES * g);
      }
      i->src[0] = a.r;
      i->in.src[0].neg = pneg;
      i->in.src[0].abs = a.abs;
      i->src[1] = b->r;
      i->in.src[1].abs = b->abs;
      i->src[2] = c->r;
   }
}

/* whether the four lanes x read as d's two pair addends with no copy (s2_v4_c01_pairs's slot) */
static bool
s2_v4_pairs_fit(struct s2_ctx *s, const struct s2_dst *d, const struct s2_ref x[S2_VEC4])
{
   const struct s2_slot slot_a = {
      .forms = S2_FORM_VEC_FLAG | S2_FORM_X_FLAG | S2_FORM_Y_FLAG |
               (s->pair_sa ? S2_FORM_SA_FLAG : 0),
      .abs = true,
   };
   uint8_t comp_of[S2_VEC4];
   s2_dst_regs(s, d, comp_of);
   for (unsigned g = 0; g < S2_VEC4 / S2_LANES; g++) {
      const struct s2_ref xg[S2_LANES] = {x[comp_of[S2_LANES * g]],
                                          x[comp_of[S2_LANES * g + 1]]};
      if (!s2_fits(xg, BITFIELD_MASK(S2_LANES), slot_a))
         return false;
   }
   return true;
}

/* whether an internal register is free of the live values and the registers in busy */
static bool
s2_v4_free(const struct s2_ctx *s, unsigned busy)
{
   for (unsigned n = 0; n < S2_IREGS_POOL; n++)
      if (s->ireg_owner[n] < 0 && !(busy & BIT(n)))
         return true;
   return false;
}

/* a vec4 op on the internal path (s2_v4_emitted): its words, its result internal or in a vreg */
static void
s2_v4_emit(struct s2_ctx *s, nir_alu_instr *alu)
{
   unsigned index = alu->instr.index;
   s->v4_lanes = BITFIELD_MASK(alu->def.num_components == S2_V4_VEC3_COMPS ? S2_V4_VEC3_COMPS : S2_VEC4);
   struct s2_v4_plan p;
   s2_v4_plan_of(s, alu, index, &p);
   unsigned busy = 0, dreg = 0;
   struct s2_dst d = {0};
   if (!p.four && !s2_alu_dst(s, alu, &d))
      return;

   if (p.kind == S2_V4_C01 || p.kind == S2_V4_SPLIT) {
      bool mul = alu->op == nir_op_fmul || p.kind == S2_V4_SPLIT;
      enum sgx2_isa_opc opc = mul ? SGX2_ISA_OPC_FMUL : SGX2_ISA_OPC_FADD;
      if (!p.four && !p.exported && p.kind == S2_V4_C01) {
         struct s2_v4_src b;
         struct s2_ref x[S2_VEC4];
         s2_v4_src_mods(s, alu, p.b, &b, true);
         s2_v4_refs(s, alu, p.add, x);
         /* an addend whose lanes no pair form reads (a swizzle across pairs, as a blue-first
          * texel's rgb) would be copied pair by pair: the four lanes into a scratch register
          * with it as srcb's run instead, then the pairs (one word fewer for the two copies) */
         if (!sgx_debug2(s->c, SGX_DBG2_NO_VEC3_IREGS) && !s2_v4_pairs_fit(s, &d, x) &&
             s2_v4_code(b.sel, true) != S2_V4_CODE_NONE && (opc == SGX2_ISA_OPC_FMUL || !b.neg) &&
             s2_v4_free(s, busy)) {
            struct s2_v4_src run;
            s2_v4_run_mods(s, x, &run, true);
            unsigned t = s2_v4_take(s, &busy);
            s2_v4_c01_four(s, opc, t, b, run);
            struct s2_v4_src v = {.r = s2_ref(S2_I, t), .sel = {0, 1, 2, 3}};
            s2_v4_export(s, &d, v);
            return;
         }
         s2_v4_c01_pairs(s, opc, &d, x, b);
         return;
      }
      struct s2_v4_src add, b;
      const bool add_raw = p.stage_add && s2_v4_raw_src(s, alu, p.add, &add);
      /* (srcb takes the modifiers; a staged addend is srcb of its staging multiply) */
      if (!add_raw)
         s2_v4_src_mods(s, alu, p.add, &add, p.stage_add);
      s2_v4_src_mods(s, alu, p.b, &b, true);
      if (p.stage_add)
         add = add_raw ? s2_v4_fix_k(s, &add, &busy, S2_U8_UNORM_SCALE) : s2_v4_fix(s, &add, &busy);
      if (p.kind == S2_V4_SPLIT) {
         unsigned t = s2_v4_take(s, &busy);
         s2_v4_c01_four(s, SGX2_ISA_OPC_FMUL, t, add, b);
         /* factors read last here leave their registers to the add */
         for (unsigned m = 0; m < 2; m++) {
            struct s2_v4_info x, xc;
            s2_v4_info(s, alu, m, &x);
            s2_v4_info(s, alu, 2, &xc);
            if (x.internal && s->iv_last[x.def] == index &&
                !(xc.internal && xc.def == x.def))
               s->ireg_owner[s->vals[x.def].n] = -1;
         }
         struct s2_v4_src prod = {.r = s2_ref(S2_I, t), .sel = {0, 1, 2, 3}};
         struct s2_v4_src c;
         s2_v4_src_mods(s, alu, 2, &c, true);
         if (p.four) {
            dreg = s2_v4_take(s, &busy);
            s2_v4_c01_four(s, SGX2_ISA_OPC_FADD, dreg, prod, c);
         } else {
            struct s2_ref x[S2_VEC4];
            s2_v4_refs(s, alu, 2, x);
            s2_v4_c01_pairs(s, SGX2_ISA_OPC_FADD, &d, x, prod);
         }
      } else if (p.four) {
         dreg = s2_v4_take(s, &busy);
         s2_v4_c01_four(s, opc, dreg, add, b);
      } else {
         unsigned t = s2_v4_take(s, &busy);
         s2_v4_c01_four(s, opc, t, add, b);
         struct s2_v4_src v = {.r = s2_ref(S2_I, t), .sel = {0, 1, 2, 3}};
         s2_v4_export(s, &d, v);
      }
   } else {
      /* (class 0x03 takes a negate and an absolute value on A, B and C: s2_v4_c03) */
      struct s2_v4_src a, b, c;
      s2_v4_src_mods(s, alu, p.a, &a, true);
      if (p.fix_a)
         a = s2_v4_fix(s, &a, &busy);
      if (p.stage_b)
         b = s2_v4_stage(s, alu, p.bb, &busy);
      else
         s2_v4_src_mods(s, alu, p.bb, &b, true);
      if (p.stage_c)
         c = s2_v4_stage(s, alu, 2, &busy);
      else
         s2_v4_src_mods(s, alu, 2, &c, true);
      if (p.four)
         dreg = s2_v4_take(s, &busy);
      s2_v4_c03(s, p.four, dreg, &d, a, &b, &c);
   }
   if (p.four) {
      struct s2_val *v = &s->vals[alu->def.index];
      v->kind = S2_VAL_I;
      v->n = dreg;
      s->ireg_owner[dreg] = alu->def.index;
   }
}

/* after instruction index: the internal registers whose values nothing reads again */
static void
s2_v4_retire(struct s2_ctx *s, unsigned index)
{
   for (unsigned n = 0; n < S2_IREGS_POOL; n++)
      if (s->ireg_owner[n] >= 0 && s->iv_last[s->ireg_owner[n]] <= index)
         s->ireg_owner[n] = -1;
}

/* class 0x06: one scalar (a register of a pair, h3 the lane) to the lanes its
 * mask (l0-1) names, no modifiers (the page, "Ops on hardware") */
static void
s2_scalar(struct s2_ctx *s, enum sgx2_isa_opc opc, const struct s2_dst *d,
          nir_alu_instr *alu)
{
   const struct s2_slot slot = {.forms = S2_FORM_X_FLAG | S2_FORM_Y_FLAG};

   for (unsigned ch = 0; ch < S2_VEC4; ch++) {
      if (!(d->mask & BIT(ch)))
         continue;
      struct s2_ref x = s2_alu_src(s, alu, 0, ch);
      struct s2_ref r[S2_LANES] = {x, x};
      uint8_t lane;
      struct s2_ref p = s2_pair_src(s, r, GENMASK(S2_LANES - 1, 0), slot, &lane);
      unsigned comp = d->base + ch;
      struct s2_ins *i = s2_add(s, opc);
      i->in.wmask = BIT(comp % S2_LANES);
      i->dst = s2_vref(d->vreg, comp & ~1u);
      i->src[1] = p;
      i->in.src[1].lane = lane;
   }
}

/* the fract word that ran (S2_FFRC_*): d = fract(x), a = b = x */
static void
s2_ffrc_word(struct s2_ctx *s, struct s2_ref d, struct s2_ref x)
{
   struct s2_ins *i = s2_add(s, SGX2_ISA_OPC_FFRC);
   i->in.wmask = SGX2_ISA_WMASK_VAL_XY;
   i->in.unnamed[SGX2_ISA_UNNAMED_C01_H2] =
      S2_FFRC_C01_H2_VAL_HW ^ SGX2_ISA_C01_H2_VAL_USUAL;
   i->in.unnamed[SGX2_ISA_UNNAMED_C01_H9_11] =
      S2_FFRC_C01_H9_11_VAL_HW ^ SGX2_ISA_C01_H9_11_VAL_USUAL;
   i->dst = d;
   i->src[2] = x;
   i->src[1] = x;
   i->in.src[1].lane = i->in.src[2].lane = SGX2_ISA_LANE_XY;
}

/*
 * ffract is class 0x01's sub-op 2 (the fract word that ran); ffloor is
 * x - fract(x), as the compiler builds it (the page, "The rounding family":
 * floor and ceil come from fract; NIR's lower_fceil gives -floor(-x))
 */
static void
s2_round(struct s2_ctx *s, bool floor, const struct s2_dst *d, nir_alu_instr *alu)
{
   const struct s2_slot slot_a = {.forms = S2_FORM_VEC_FLAG};

   for (unsigned g = 0; g < S2_VEC4 / S2_LANES; g++) {
      unsigned lanes = s2_group_lanes(d->mask, g);
      if (!lanes)
         continue;
      struct s2_ref x[S2_LANES] = {0};
      for (unsigned l = 0; l < S2_LANES; l++)
         if (lanes & BIT(l))
            x[l] = s2_alu_src(s, alu, 0, S2_LANES * g + l);
      uint8_t lane;
      struct s2_ref px = s2_pair_src(s, x, lanes, slot_a, &lane);
      unsigned pair_comp = d->base + S2_LANES * g;
      bool direct = s2_whole_pair_direct(s, d, pair_comp, lanes);
      unsigned t = direct && !floor ? 0 : s2_new_vreg(s, S2_LANES);
      struct s2_ref out = direct ? s2_vref(d->vreg, pair_comp) : s2_vref(t, 0);
      if (!floor) {
         s2_ffrc_word(s, out, px);
      } else {
         /* fract of an infinity is NaN (job-es3p, 2026-12-24), and so x - fract(x); min(x, NaN)
          * is x when the NaN is in src2 (the volume wrap's max(NaN, 0.5) gave 0.5 there), and
          * x - fract(x) is never above x, so the min gives floor(+-inf) = +-inf for one more
          * word */
         s2_ffrc_word(s, s2_vref(t, 0), px);
         struct s2_ins *i = s2_add(s, SGX2_ISA_OPC_FSUB);
         i->in.wmask = SGX2_ISA_WMASK_VAL_XY;
         i->dst = s2_vref(t, 0);
         i->src[2] = px;
         i->src[1] = s2_vref(t, 0);
         i->in.src[1].lane = i->in.src[2].lane = SGX2_ISA_LANE_XY;
         i = s2_add(s, SGX2_ISA_OPC_FMIN);
         i->in.wmask = SGX2_ISA_WMASK_VAL_XY;
         i->dst = out;
         i->src[2] = s2_vref(t, 0);
         i->src[1] = px;
         i->in.src[1].lane = i->in.src[2].lane = SGX2_ISA_LANE_XY;
      }
      if (!direct)
         s2_put_lanes(s, d, pair_comp, lanes, t);
   }
}

/*
 * The dot products (the page, "The dot products on hardware"): a movi fills
 * i0 with B from two register pairs (x,y and z,w, each lane picked by its
 * select), then fdp3 / fdp4 sums A[sel k] * B[k], A being a pair and the
 * next one. The two-lane dot is the three-lane one with sel2 = zero.
 */
/*
 * The two-lane dot product in one word (usse2-isa.md "fdp2", hardware on the A31, S4 and Fire): class
 * 0x01's sub-op 7, dst = a.x * b.x + a.y * b.y into every lane its mask enables, a in the addend slot and b
 * in srcb, each a pair read x, y (l18 set). h5 negates b and h6 takes |b| as in the class; a's modifiers,
 * the broadcast forms and the selects of a run are not settled for it, so a is a plain pair and any other
 * operand is copied into one (s2_pair_src).
 */
static void
s2_fdp2(struct s2_ctx *s, const struct s2_dst *d, nir_alu_instr *alu)
{
   const unsigned sa = s->pair_sa ? S2_FORM_SA_FLAG : 0;
   const struct s2_slot slot_a = {.forms = S2_FORM_VEC_FLAG | sa};
   const struct s2_slot slot_b = {.forms = S2_FORM_VEC_FLAG | sa, .neg = true, .abs = true};
   struct s2_ref a[S2_LANES], b[S2_LANES];
   uint8_t la, lb;

   for (unsigned k = 0; k < S2_LANES; k++) {
      a[k] = s2_alu_src(s, alu, 0, k);
      b[k] = s2_alu_src(s, alu, 1, k);
   }
   /* a's negate moves to b (a.x * -b.x = -a.x * b.x lane by lane), and a's abs, which the addend slot
    * has no settled bit for, swaps the operands where b has none */
   if ((a[0].abs || a[1].abs) && !b[0].abs && !b[1].abs) {
      for (unsigned k = 0; k < S2_LANES; k++) {
         const struct s2_ref t = a[k];
         a[k] = b[k];
         b[k] = t;
      }
   }
   for (unsigned k = 0; k < S2_LANES; k++) {
      b[k].neg ^= a[k].neg;
      a[k].neg = false;
   }
   /* the sum is the same with both operands' lanes swapped: the order in which more of them are
    * pairs as they are (v0.yx . v1.yx is v0.xy . v1.xy) */
   const unsigned fit = s2_fits(a, S2_PAIR_LANES_MASK, slot_a) + s2_fits(b, S2_PAIR_LANES_MASK, slot_b);
   struct s2_ref sa_[S2_LANES] = {a[1], a[0]}, sb_[S2_LANES] = {b[1], b[0]};

   if (s2_fits(sa_, S2_PAIR_LANES_MASK, slot_a) + s2_fits(sb_, S2_PAIR_LANES_MASK, slot_b) > fit) {
      memcpy(a, sa_, sizeof(sa_));
      memcpy(b, sb_, sizeof(sb_));
   }
   const struct s2_ref pa = s2_pair_src(s, a, S2_PAIR_LANES_MASK, slot_a, &la);
   const struct s2_ref pb = s2_pair_src(s, b, S2_PAIR_LANES_MASK, slot_b, &lb);

   /* (one word for each destination pair the mask writes) */
   unsigned pairs = 0;

   for (unsigned ch = 0; ch < S2_VEC4; ch++)
      if (d->mask & BIT(ch))
         pairs |= BIT(d->base + ch);
   for (unsigned comp = 0; comp < S2_VEC4 * S2_VEC4; comp += S2_LANES) {
      const unsigned lanes = (pairs >> comp) & S2_PAIR_LANES_MASK;

      if (!lanes)
         continue;
      struct s2_ins *i = s2_add(s, SGX2_ISA_OPC_FDP2);

      i->in.wmask = lanes;
      i->in.unnamed[SGX2_ISA_UNNAMED_C01_H7_8] = i->in.wmask ^ SGX2_ISA_C01_H7_8_VAL_USUAL;
      i->dst = s2_vref(d->vreg, comp);
      i->src[2] = pa;
      i->in.src[2].lane = SGX2_ISA_LANE_XY;
      i->in.unnamed[SGX2_ISA_UNNAMED_C01_H4] = SGX2_ISA_C01_H4_VAL_USUAL;
      i->src[1] = pb;
      i->in.src[1].lane = lb;
      i->in.src[1].neg = pb.neg;
      i->in.unnamed[SGX2_ISA_UNNAMED_C01_H6] = pb.abs ^ SGX2_ISA_C01_H6_VAL_USUAL;
   }
}

static void
s2_dot(struct s2_ctx *s, unsigned n, const struct s2_dst *d, nir_alu_instr *alu)
{
   if (n == S2_LANES && !sgx_debug2(s->c, SGX_DBG2_NO_FDP2)) {
      s2_fdp2(s, d, alu);
      return;
   }
   struct s2_ref a[S2_VEC4], b[S2_VEC4];
   bool neg = false, a_abs = false, b_abs = false;

   for (unsigned k = 0; k < n; k++) {
      a[k] = s2_alu_src(s, alu, 0, k);
      b[k] = s2_alu_src(s, alu, 1, k);
   }
   /* A: one run of four registers from an even one, with A's abs (h5) and
    * the sum's negate (h6); per operand, as NIR gives one per source */
   bool run = a[0].file != S2_K && s2_pair_file(a[0].file);
   unsigned lo = s2_pos(&a[0]), hi = lo;
   for (unsigned k = 0; k < n; k++) {
      run &= s2_same_unit(&a[0], &a[k]) && a[k].neg == a[0].neg &&
             a[k].abs == a[0].abs;
      lo = MIN2(lo, s2_pos(&a[k]));
      hi = MAX2(hi, s2_pos(&a[k]));
   }
   unsigned e = lo & ~1u;
   run &= hi < e + S2_VEC4;
   struct s2_ref pa;
   uint8_t sel[S2_VEC4];
   if (run) {
      pa = s2_pair_base(a[0]);
      if (pa.file == S2_V) {
         pa.comp = e;
         s2_vreg(s, pa.n)->contig = true;
      } else {
         pa.n = e;
      }
      neg ^= a[0].neg;
      a_abs = a[0].abs;
      for (unsigned k = 0; k < n; k++)
         sel[k] = s2_pos(&a[k]) - e;
   } else {
      unsigned t = s2_new_vreg(s, S2_VEC4);
      s2_vreg(s, t)->contig = true;
      for (unsigned k = 0; k < n; k++) {
         s2_copy(s, s2_vref(t, k), a[k]);
         sel[k] = k;
      }
      pa = s2_vref(t, 0);
   }
   for (unsigned k = n; k < S2_VEC4; k++)
      sel[k] = SGX2_ISA_FDP_SEL_VAL_ZERO;

   /* B: the movi's two source pairs; its abs is the dot's h14, a negate
    * folds into the sum's */
   struct s2_ref pairs[S2_LANES];
   unsigned np = 0;
   bool fits = true;
   /* (SGX_SO_SA_LIT_FLAG: literal lanes from sa, and sa values read in place, bank 3) */
   const bool sa_ok = sgx_so(s->c, SGX_SO_SA_LIT_FLAG) && s->c->sec_sa;
   if (sa_ok)
      s2_movi_sa_lits(s, b, BITFIELD_MASK(n));
   for (unsigned k = 0; k < n; k++) {
      fits &= b[k].file != S2_K && s2_pair_file_in(b[k].file, sa_ok ? S2_FORM_SA_FLAG : 0) &&
              b[k].neg == b[0].neg && b[k].abs == b[0].abs;
      if (!fits)
         break;
      struct s2_ref p = s2_pair_base(b[k]);
      unsigned j;
      for (j = 0; j < np; j++)
         if (s2_same_unit(&pairs[j], &p) && s2_pos(&pairs[j]) == s2_pos(&p))
            break;
      if (j == np) {
         if (np == S2_LANES) {
            fits = false;
            break;
         }
         pairs[np++] = p;
      }
   }
   uint8_t msel[S2_VEC4] = {0};
   if (fits) {
      neg ^= b[0].neg;
      b_abs = b[0].abs;
      if (np == 1)
         pairs[1] = pairs[0];
      for (unsigned k = 0; k < n; k++) {
         struct s2_ref p = s2_pair_base(b[k]);
         unsigned j = s2_same_unit(&pairs[0], &p) && s2_pos(&pairs[0]) == s2_pos(&p) ? 0 : 1;
         msel[k] = S2_LANES * j + s2_pos(&b[k]) % S2_LANES;
      }
   } else {
      unsigned t = s2_new_vreg(s, S2_VEC4);
      for (unsigned k = 0; k < n; k++) {
         s2_copy(s, s2_vref(t, k), b[k]);
         msel[k] = k;
      }
      pairs[0] = s2_vref(t, 0);
      pairs[1] = s2_vref(t, S2_LANES);
   }

   struct s2_ins *mv = s2_add(s, SGX2_ISA_OPC_VMOV);
   mv->in.wmask = SGX2_ISA_MOVE_WMASK_VAL_XYZW;
   mv->dst = s2_ref(S2_I, 0);
   mv->src[1] = pairs[0];
   mv->src[2] = pairs[1];
   memcpy(mv->in.sel, msel, sizeof(msel));

   for (unsigned ch = 0; ch < S2_VEC4; ch++) {
      if (!(d->mask & BIT(ch)))
         continue;
      unsigned comp = d->base + ch;
      struct s2_ins *i = s2_add(s, SGX2_ISA_OPC_FDP);
      i->in.width = n == S2_VEC4 ? SGX2_ISA_FDP_WIDTH_VAL_DP4 : SGX2_ISA_FDP_WIDTH_VAL_DP3;
      i->in.border = SGX2_ISA_FDP_BORDER_VAL_XYZW;
      memcpy(i->in.sel, sel, sizeof(sel));
      i->in.wmask = BIT(comp % S2_LANES);
      i->dst = s2_vref(d->vreg, comp & ~1u);
      i->src[0] = pa;
      i->in.src[0].neg = neg;
      i->in.src[0].abs = a_abs;
      i->src[1] = s2_ref(S2_I, 0);
      i->in.src[1].abs = b_abs;
   }
}

/* a comparison as a value, 1.0 or 0.0: testmask (the page, "Register
 * numbering by class": its true value is 1.0 with the dword type) */
static void
s2_cmp_value(struct s2_ctx *s, enum sgx2_isa_test_cond cond, const struct s2_dst *d,
             nir_alu_instr *alu)
{
   for (unsigned ch = 0; ch < S2_VEC4; ch++) {
      if (!(d->mask & BIT(ch)))
         continue;
      struct s2_ref a = s2_lane0_r(s, s2_alu_src(s, alu, 0, ch));
      struct s2_ref b = s2_lane0_r(s, s2_alu_src(s, alu, 1, ch));
      unsigned comp = d->base + ch;
      bool direct = comp % S2_LANES == 0 &&
                    s2_whole_pair_direct(s, d, comp, BIT(0));
      unsigned t = direct ? 0 : s2_new_vreg(s, S2_LANES);
      struct s2_ins *i = s2_add(s, SGX2_ISA_OPC_TESTMASK);
      i->in.alu = SGX2_ISA_TEST_ALU_FSUB;
      i->in.tcond = cond;
      i->in.ttype = SGX2_ISA_TESTMASK_TYPE_DWORD;
      i->in.skipinv = i->in.nosched = true;
      i->in.h12_15 = S2_TESTMASK_H12_15_VAL_CORPUS;
      i->dst = direct ? s2_vref(d->vreg, comp) : s2_vref(t, 0);
      i->src[1] = a;
      i->src[2] = b;
      if (!direct)
         s2_copy(s, s2_vref(d->vreg, comp), s2_vref(t, 0));
   }
}

/* the condition a float comparison tests (a - b against zero, test's fsub) */
static bool
s2_cmp_cond(nir_op op, enum sgx2_isa_test_cond *cond)
{
   switch (op) {
   case nir_op_slt:
      *cond = SGX2_ISA_TEST_COND_LT;
      return true;
   case nir_op_sge:
      *cond = SGX2_ISA_TEST_COND_GE;
      return true;
   case nir_op_seq:
      *cond = SGX2_ISA_TEST_COND_EQ;
      return true;
   case nir_op_sne:
      *cond = SGX2_ISA_TEST_COND_NE;
      return true;
   default:
      return false;
   }
}

/* a deferred comparison reads a load_reg source at the if's position: reject
 * it when the if is not at the end of the comparison's block, or a store to
 * the register lies between the comparison and that end (a loop counter's
 * i++ before its test). */
static bool
s2_cmp_reg_safe_to_defer(struct s2_ctx *s, nir_alu_instr *alu,
                         const nir_reg_src *reg, bool at_alu)
{
   nir_block *blk = s->cur_block;

   if (!blk)
      return false;
   if (!at_alu) {
      bool found = false;

      nir_foreach_instr (in, blk)
         if (in == &alu->instr) {
            found = true;
            break;
         }
      if (!found)
         return false;
   }
   nir_foreach_use_including_if (u, &alu->def) {
      if (!nir_src_is_if(u))
         return false;
      nir_cf_node *prev = nir_cf_node_prev(&nir_src_use_if(u)->cf_node);

      if (!prev || prev->type != nir_cf_node_block ||
          nir_cf_node_as_block(prev) != blk)
         return false;
   }
   for (nir_instr *in = nir_instr_next(&alu->instr); in;
        in = nir_instr_next(in)) {
      if (in->type == nir_instr_type_intrinsic) {
         nir_intrinsic_instr *st = nir_instr_as_intrinsic(in);

         if (nir_is_store_reg(st) && st->src[1].ssa == reg->handle)
            return false;
      } else if (in->type == nir_instr_type_alu) {
         nir_legacy_alu_dest ld =
            nir_legacy_chase_alu_dest(&nir_instr_as_alu(in)->def);

         if (!ld.dest.is_ssa && ld.dest.reg.handle == reg->handle)
            return false;
      }
   }
   return true;
}

/* a comparison whose every use is an if's condition: the if tests it into
 * p0 itself, and the value is never made. A register variable's load_reg is
 * read when the if is emitted, so it is deferred only while no store can
 * intervene between the comparison and the if (a loop counter's i++ before
 * its test). */
static bool
s2_cmp_only_for_ifs(struct s2_ctx *s, nir_alu_instr *alu, bool at_alu)
{
   enum sgx2_isa_test_cond cond;
   if (!s2_cmp_cond(alu->op, &cond) || alu->def.num_components != 1)
      return false;
   if (nir_legacy_chase_alu_dest(&alu->def).dest.is_ssa == false)
      return false;
   for (unsigned k = 0; k < 2; k++) {
      nir_legacy_alu_src cs = nir_legacy_chase_alu_src(&alu->src[k], true);

      if (!cs.src.is_ssa &&
          !s2_cmp_reg_safe_to_defer(s, alu, &cs.src.reg, at_alu))
         return false;
   }
   nir_foreach_use_including_if (u, &alu->def)
      if (!nir_src_is_if(u))
         return false;
   return !list_is_empty(&alu->def.uses);
}

/* a blended draw's discard that puts the tile's color back, instead of a kill */
static bool
s2_discard_keeps_tile(const struct s2_ctx *s)
{
   return s->c->opts->blend.enable && s->c->opts->discard_keeps_tile;
}

/* a comparison whose every use is a discard's condition: the discard tests its
 * inverse straight into p1 (the stock compiler's discard form), and the value
 * is never made. Only SSA sources are deferred: a register variable's value
 * would have to be read at the discard's point, after any store between. */
static bool
s2_cmp_only_for_discard(struct s2_ctx *s, nir_alu_instr *alu)
{
   enum sgx2_isa_test_cond cond;
   if (!s->discard_on || s2_discard_keeps_tile(s) || !s2_cmp_cond(alu->op, &cond) || alu->def.num_components != 1)
      return false;
   nir_legacy_alu_dest ld = nir_legacy_chase_alu_dest(&alu->def);
   if (!ld.dest.is_ssa || ld.fsat)
      return false;
   for (unsigned k = 0; k < 2; k++) {
      nir_legacy_alu_src cs = nir_legacy_chase_alu_src(&alu->src[k], true);

      if (!cs.src.is_ssa)
         return false;
   }
   bool any = false;
   nir_foreach_use_including_if (u, &alu->def) {
      if (nir_src_is_if(u))
         return false;
      nir_instr *ui = nir_src_use_instr(u);

      if (ui->type != nir_instr_type_intrinsic)
         return false;
      nir_intrinsic_op op = nir_instr_as_intrinsic(ui)->intrinsic;
      if (op != nir_intrinsic_terminate_if && op != nir_intrinsic_demote_if)
         return false;
      any = true;
   }
   return any;
}

/* how many moves and vectors deep a sample's coordinate may be built */
#define S2_ALIAS_DEPTH_MAX 3u

/* every use of def is a texture read, or a move or vector whose result is such a use too */
static bool
s2_sample_coord_only(nir_def *def, unsigned depth)
{
   nir_foreach_use (use, def) {
      if (nir_src_is_if(use))
         return false;
      nir_instr *p = nir_src_use_instr(use);

      if (p->type == nir_instr_type_tex)
         continue;
      if (p->type != nir_instr_type_alu || !depth)
         return false;
      nir_alu_instr *a = nir_instr_as_alu(p);

      if ((a->op != nir_op_mov && a->op != nir_op_vec2 && a->op != nir_op_vec3 &&
           a->op != nir_op_vec4) || !s2_sample_coord_only(&a->def, depth - 1))
         return false;
   }
   return true;
}

/*
 * A move or a vector of consecutive iterated components (in_0.xy of a larger set, a vec2
 * built from a vec4's first two) that only a sample reads is that run of pa registers itself: nothing is copied, and a
 * sample whose coordinate is the first components of a set (the PDS iterates a set's leading
 * components) finds the iteration it reads.
 */
static bool
s2_alias_pa(struct s2_ctx *s, nir_alu_instr *alu)
{
   bool vec = alu->op == nir_op_vec2 || alu->op == nir_op_vec3 || alu->op == nir_op_vec4;
   unsigned n = alu->def.num_components;
   struct s2_ref first = {0};

   if (alu->op != nir_op_mov && !vec)
      return false;
   /* only a value a sample reads (through moves and vectors of it too: scalar moves under a
    * vec2 coordinate): other readers keep their copy into a temporary */
   if (s->c->stage != MESA_SHADER_FRAGMENT || !s2_sample_coord_only(&alu->def, S2_ALIAS_DEPTH_MAX))
      return false;
   if (!nir_legacy_chase_alu_dest(&alu->def).dest.is_ssa || nir_legacy_chase_alu_dest(&alu->def).fsat)
      return false;
   for (unsigned ch = 0; ch < n; ch++) {
      nir_legacy_alu_src ls = nir_legacy_chase_alu_src(&alu->src[vec ? ch : 0], true);

      if (!ls.src.is_ssa || ls.fabs || ls.fneg || s->vals[ls.src.ssa->index].kind != S2_VAL_PA)
         return false;
      struct s2_val *v = &s->vals[ls.src.ssa->index];
      unsigned pa = v->n + ls.swizzle[vec ? 0 : ch];

      if (ch == 0)
         first.n = pa;
      else if (pa != first.n + ch)
         return false;
   }
   s->vals[alu->def.index].kind = S2_VAL_PA;
   s->vals[alu->def.index].n = first.n;
   return true;
}

/*
 * A move or vector construction of constants: the value is the constants
 * themselves, no register (a broadcast scalar in a vector op otherwise
 * takes a whole vector vreg with one limm per component).
 */
static bool
s2_fold_const_vec(struct s2_ctx *s, nir_alu_instr *alu)
{
   bool vec = alu->op == nir_op_vec2 || alu->op == nir_op_vec3 ||
              alu->op == nir_op_vec4;
   if (alu->op != nir_op_mov && !vec)
      return false;
   nir_legacy_alu_dest ld = nir_legacy_chase_alu_dest(&alu->def);
   if (!ld.dest.is_ssa || ld.fsat || alu->def.num_components > S2_VEC4)
      return false;
   for (unsigned k = 0; k < (vec ? alu->def.num_components : 1); k++)
      if (!nir_src_is_const(alu->src[k].src))
         return false;
   uint32_t k[S2_VEC4] = {0};
   for (unsigned ch = 0; ch < alu->def.num_components; ch++) {
      struct s2_ref r = vec ? s2_alu_src(s, alu, ch, 0)
                            : s2_alu_src(s, alu, 0, ch);
      if (r.file != S2_K)
         return false;
      k[ch] = r.n;
   }
   struct s2_val *v = &s->vals[alu->def.index];
   v->kind = S2_VAL_K;
   memcpy(v->k, k, sizeof(k));
   return true;
}

/*
 * Arithmetic on constants only: the draw's uniforms are immediates (uniform_immediates), so a
 * solid fill's color times its alpha is known here though NIR saw two uniforms. The result is
 * the value, no instruction (a color of constants then packs at compile time, s2_emit_color).
 * Only the exact operations: add, multiply, fused multiply-add, min, max (and a saturate on the
 * destination). Only with cheap_color.
 */
static bool
s2_fold_k_alu(struct s2_ctx *s, nir_alu_instr *alu)
{
   const unsigned n_src = nir_op_infos[alu->op].num_inputs;

   if (alu->op != nir_op_fadd && alu->op != nir_op_fmul && alu->op != nir_op_fmin &&
       alu->op != nir_op_fmax && alu->op != nir_op_ffma)
      return false;
   if (!s->c->opts->uniform_immediates || !s->c->opts->cheap_color)
      return false;
   nir_legacy_alu_dest ld = nir_legacy_chase_alu_dest(&alu->def);

   if (!ld.dest.is_ssa || alu->def.num_components > S2_VEC4)
      return false;
   /* (only values that are constants already: reading another source could emit its unpack) */
   for (unsigned i = 0; i < n_src; i++) {
      nir_legacy_alu_src ls = nir_legacy_chase_alu_src(&alu->src[i], true);

      if (!ls.src.is_ssa || (s->vals[ls.src.ssa->index].kind != S2_VAL_K &&
                             s->vals[ls.src.ssa->index].kind != S2_VAL_U))
         return false;
   }
   uint32_t k[S2_VEC4] = {0};
   bool derived = false;

   for (unsigned i = 0; i < n_src; i++) {
      struct s2_val *sv = &s->vals[nir_legacy_chase_alu_src(&alu->src[i], true).src.ssa->index];

      derived |= sv->kind == S2_VAL_U || (sv->kind == S2_VAL_K && sv->uniform_derived);
   }
   /* (no_uniform_fold: the program computes it, each uniform value a literal of its own) */
   if (derived && s->c->opts->no_uniform_fold)
      return false;

   for (unsigned ch = 0; ch < alu->def.num_components; ch++) {
      float x[S2_FOLD_SRCS_MAX];

      for (unsigned i = 0; i < n_src; i++) {
         struct s2_ref r = s2_alu_src(s, alu, i, ch);

         if (r.file != S2_K)
            return false;
         x[i] = uif(r.n);
      }
      float v = alu->op == nir_op_fadd ? x[0] + x[1]
                : alu->op == nir_op_fmul ? x[0] * x[1]
                : alu->op == nir_op_fmin ? fminf(x[0], x[1])
                : alu->op == nir_op_fmax ? fmaxf(x[0], x[1])
                                         : fmaf(x[0], x[1], x[2]);
      if (ld.fsat)
         v = SATURATE(v);
      k[ch] = fui(v);
   }
   struct s2_val *v = &s->vals[alu->def.index];

   v->kind = S2_VAL_K;
   v->uniform_derived = derived;
   s->uniform_folded |= derived;
   memcpy(v->k, k, sizeof(k));
   return true;
}

/* user is the only instruction that reads def */
static bool
s2_def_only_used_by(nir_def *def, nir_instr *user)
{
   nir_foreach_use_including_if (src, def) {
      if (nir_src_is_if(src) || nir_src_use_instr(src) != user)
         return false;
   }
   return true;
}

/* every channel source j of alu reads is 1.0: a constant, or a uniform whose immediate is 1.0
 * (uniform_immediates; reading it puts it in the program's key) */
static bool
s2_src_is_one(struct s2_ctx *s, nir_alu_instr *alu, unsigned j)
{
   nir_legacy_alu_src ls = nir_legacy_chase_alu_src(&alu->src[j], true);

   if (!ls.src.is_ssa || ls.fabs || ls.fneg)
      return false;
   nir_instr *p = nir_def_instr(ls.src.ssa);

   for (unsigned ch = 0; ch < alu->def.num_components; ch++) {
      unsigned c = ls.swizzle[ch];
      uint32_t bits;

      if (p->type == nir_instr_type_load_const) {
         bits = nir_instr_as_load_const(p)->value[c].u32;
      } else if (p->type == nir_instr_type_intrinsic && s->c->opts->uniform_immediates &&
                 s->c->opts->uniform_values) {
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(p);

         if (in->intrinsic != nir_intrinsic_load_uniform || in->def.bit_size != 32 ||
             !nir_src_is_const(in->src[0]))
            return false;
         /* (as the uniform's own selection: the offset may be a float) */
         uint32_t off = nir_src_as_uint(in->src[0]);
         if (off >= S2_UNIFORM_FLOAT_OFFSET_MIN)
            off = (uint32_t)uif(off);
         unsigned k = nir_intrinsic_base(in) + off + c;

         if (k >= s->c->opts->uniform_dwords)
            return false;
         bits = s2_uniform(s, k).n;
      } else {
         return false;
      }
      if (bits != S2_F32_ONE_BITS)
         return false;
   }
   return true;
}

/* a multiply by 1.0 (s2_src_is_one) of a value read whole, as it is: the other source's
 * index, else -1 */
static int
s2_mul_one_other(struct s2_ctx *s, nir_alu_instr *alu)
{
   if (alu->op != nir_op_fmul || !s->c->opts->cheap_color)
      return -1;
   nir_legacy_alu_dest ld = nir_legacy_chase_alu_dest(&alu->def);

   if (!ld.dest.is_ssa || ld.fsat)
      return -1;
   for (unsigned j = 0; j < nir_op_infos[alu->op].num_inputs; j++) {
      nir_legacy_alu_src ls = nir_legacy_chase_alu_src(&alu->src[!j], true);
      bool whole = ls.src.is_ssa && !ls.fabs && !ls.fneg &&
                   ls.src.ssa->num_components == alu->def.num_components;

      for (unsigned ch = 0; whole && ch < alu->def.num_components; ch++)
         whole = ls.swizzle[ch] == ch;
      if (whole && s2_src_is_one(s, alu, j))
         return !j;
   }
   return -1;
}

/*
 * A multiply by 1.0 is the other source's value itself, no instruction: a compositor's
 * color times its view's alpha, the draw's immediates (cheap_color)
 */
static bool
s2_fold_mul_one(struct s2_ctx *s, nir_alu_instr *alu)
{
   int o = s2_mul_one_other(s, alu);

   if (o < 0)
      return false;
   nir_def *src = nir_legacy_chase_alu_src(&alu->src[o], true).src.ssa;

   if (s->vals[src->index].kind == S2_VAL_NONE)
      return false;
   s->vals[alu->def.index] = s->vals[src->index];
   return true;
}

/* nothing but color stores reads def, directly or through multiplies by 1.0 */
static bool
s2_def_only_color(struct s2_ctx *s, nir_def *def)
{
   nir_foreach_use_including_if (src, def) {
      if (nir_src_is_if(src))
         return false;
      nir_instr *u = nir_src_use_instr(src);

      if (u->type == nir_instr_type_alu) {
         nir_alu_instr *alu = nir_instr_as_alu(u);
         int o = s2_mul_one_other(s, alu);

         if (o < 0 || alu->src[o].src.ssa != def || !s2_def_only_color(s, &alu->def))
            return false;
         continue;
      }
      if (u->type != nir_instr_type_intrinsic ||
          nir_instr_as_intrinsic(u)->intrinsic != nir_intrinsic_store_output)
         return false;
   }
   return true;
}

/*
 * vec4(t.x, t.y, t.z, 1.0) of the one PDS sample's packed-U8 texel, a unit that returns blue
 * first, read by nothing but the color store (a compositor's RGBX surface, an X format's
 * swizzle): the texel's bytes are the color's order already, so the color is the texel with
 * its alpha byte set, an `or` of the alpha mask, where unpacking each channel and packing them
 * again takes eight instructions more. Only with cheap_color.
 */
/*
 * The vec4 the color is made of (vec4(color, 1.0)) is not copied into a vector of its own: its
 * components stay where they are and the color pack reads them there (s2_emit_color copies
 * only those it cannot read). Only a vector of SSA values that only the color reads.
 */
static bool
s2_color_vec(struct s2_ctx *s, nir_alu_instr *alu)
{
   /* SGX_SO_IDENTITY_FLAG: also a mov of a whole vec4 (a swizzle, texture2D(t).bgra once
    * sgx2_so_identity has taken its multiply by 1.0 away), its components read where they are */
   const bool mov = alu->op == nir_op_mov && alu->def.num_components == S2_VEC4 &&
                    sgx_so(s->c, SGX_SO_IDENTITY_FLAG);

   if ((alu->op != nir_op_vec4 && !mov) || s->c->stage != MESA_SHADER_FRAGMENT ||
       s->n_color_vec == S2_COLOR_VECS_MAX || sgx_debug(s->c, SGX_DBG_NO_COLOR_VEC))
      return false;
   nir_legacy_alu_dest ld = nir_legacy_chase_alu_dest(&alu->def);

   if (!ld.dest.is_ssa || ld.fsat || !s2_def_only_color(s, &alu->def))
      return false;
   for (unsigned ch = 0; ch < (mov ? 1 : S2_VEC4); ch++)
      if (!nir_legacy_chase_alu_src(&alu->src[ch], true).src.is_ssa)
         return false;
   unsigned e = s->n_color_vec++;

   for (unsigned ch = 0; ch < S2_VEC4; ch++) {
      struct s2_ref x = mov ? s2_alu_src(s, alu, 0, ch) : s2_alu_src(s, alu, ch, 0);

      if (x.file == S2_K)
         x.n = s2_k_bits(&x), x.neg = x.abs = false;
      s->color_vec[e][ch] = x;
   }
   s->vals[alu->def.index].kind = S2_VAL_REFS;
   s->vals[alu->def.index].n = e;
   return true;
}

/* whether every use of def is an output store (no read of its value as numbers; unlike
 * s2_def_only_color, no uniform is looked at) */
static bool
s2_def_only_stores(nir_def *def)
{
   nir_foreach_use_including_if (src, def) {
      if (nir_src_is_if(src))
         return false;
      nir_instr *u = nir_src_use_instr(src);

      if (u->type != nir_instr_type_intrinsic ||
          nir_instr_as_intrinsic(u)->intrinsic != nir_intrinsic_store_output)
         return false;
   }
   return true;
}

/*
 * SGX_SO_PACK_F16_FLAG: a mov or vec4 of the one PDS sample's four channels in any order, no
 * modifier, that only the color store reads (texture2D(t).bgra, a swizzled surface): the texel is
 * returned as F16 pairs and the color is one pack from its halves (s2_color_f16_pack), where
 * converting each channel and packing the four takes four words more. Not for a sample whose
 * texel comes back as F32 or packed U8 (a second sample).
 */
static bool
s2_texel_f16_color(struct s2_ctx *s, nir_alu_instr *alu)
{
   if (!sgx_so(s->c, SGX_SO_PACK_F16_FLAG) || s->c->stage != MESA_SHADER_FRAGMENT ||
       alu->def.num_components != S2_VEC4 || (alu->op != nir_op_mov && alu->op != nir_op_vec4) ||
       s->n_tex_instrs != 1)
      return false;
   nir_legacy_alu_dest ld = nir_legacy_chase_alu_dest(&alu->def);

   if (!ld.dest.is_ssa || ld.fsat || !s2_def_only_color(s, &alu->def))
      return false;
   int n = -1;
   unsigned ch[S2_VEC4];

   for (unsigned k = 0; k < S2_VEC4; k++) {
      const unsigned i = alu->op == nir_op_mov ? 0 : k;
      nir_legacy_alu_src ls = nir_legacy_chase_alu_src(&alu->src[i], true);

      if (!ls.src.is_ssa || ls.fabs || ls.fneg)
         return false;
      const struct s2_val *v = &s->vals[ls.src.ssa->index];

      if (v->kind != S2_VAL_TEXEL || (n >= 0 && (int)v->n != n) ||
          s->samples[v->n].mode == S2_SMP_F32)
         return false;
      n = (int)v->n;
      ch[k] = ls.swizzle[alu->op == nir_op_mov ? k : 0];
   }
   struct s2_val *d = &s->vals[alu->def.index];

   d->kind = S2_VAL_TEXEL_F16;
   d->n = (unsigned)n;
   for (unsigned k = 0; k < S2_VEC4; k++)
      d->k[k] = ch[k];
   return true;
}

/*
 * SGX_SO_F16_MUL_FLAG: the multiply the hoist found (sgx2_hoist.c f16_mul_find) of the one sample's
 * texel, F16 pairs, by a uniform whose F16 halves it put in sa: the color is the texel's pair
 * times those halves, one four-lane fmul16 over the pair, then the F16 pack (s2_color_f16_mul).
 * The uniform operand is not read. Not where the backend sees the texel otherwise (F32, packed U8
 * beside a second sample) or the product read by more than the color store.
 */
static bool
s2_texel_f16_mul(struct s2_ctx *s, nir_alu_instr *alu)
{
   if (alu != s->c->f16_mul || s->n_tex_instrs != 1)
      return false;
   nir_legacy_alu_dest ld = nir_legacy_chase_alu_dest(&alu->def);

   if (!ld.dest.is_ssa || ld.fsat || !s2_def_only_color(s, &alu->def))
      return false;
   for (unsigned i = 0; i < 2; i++) {
      nir_legacy_alu_src ls = nir_legacy_chase_alu_src(&alu->src[i], true);
      const struct s2_val *v = ls.src.is_ssa ? &s->vals[ls.src.ssa->index] : NULL;

      if (!v || v->kind != S2_VAL_TEXEL)
         continue;
      if (ls.fabs || ls.fneg || s->samples[v->n].mode == S2_SMP_F32)
         return false;
      struct s2_val *d = &s->vals[alu->def.index];

      d->kind = S2_VAL_TEXEL_F16;
      d->n = v->n;
      for (unsigned k = 0; k < S2_VEC4; k++)
         d->k[k] = k;
      s->texel_f16_mul = true;
      return true;
   }
   return false;
}

/* the four-lane F16 multiply of sample n's pair by the hoisted F16 uniform, in place (sgx2.xml
 * fmul16: A swizzle code 4 is xyzw, B's lane selects, mask h7-10 every lane) */
#define S2_F16_MUL_ASW_XYZW 4u
#define S2_F16_MUL_WMASK_ALL 0xfu

static void
s2_color_f16_mul(struct s2_ctx *s, unsigned n)
{
   const unsigned base = S2_TEXEL_PA_TAG + SGX_TEXEL_F16_REGS * n;
   struct s2_ins *i = s2_add(s, SGX2_ISA_OPC_FMUL16);

   i->in.f16.asw = S2_F16_MUL_ASW_XYZW;
   i->in.wmask = S2_F16_MUL_WMASK_ALL;
   for (unsigned k = 0; k < SGX_F16_MUL_LANES; k++)
      i->in.sel[k] = s->c->f16_mul_sel[k];
   i->dst = s2_pa(s, base);
   i->src[0] = s2_pa(s, base);
   i->src[1] = s2_ref(S2_SA, s->c->f16_mul_reg);
}

/*
 * A vector only texture reads take as their coordinate (a dependent read's, built from
 * components computed apart): its components where they are (S2_VAL_REFS), each copied once
 * into the read's pa (s2_emit_dep_tex), not first into a vector of temporaries.
 */
static bool
s2_coord_vec(struct s2_ctx *s, nir_alu_instr *alu)
{
   if ((alu->op != nir_op_vec2 && alu->op != nir_op_vec3 && alu->op != nir_op_vec4) ||
       s->c->stage != MESA_SHADER_FRAGMENT || s->n_color_vec == S2_COLOR_VECS_MAX ||
       sgx_debug(s->c, SGX_DBG_NO_COORD_VEC))
      return false;
   nir_legacy_alu_dest ld = nir_legacy_chase_alu_dest(&alu->def);

   if (!ld.dest.is_ssa || ld.fsat)
      return false;
   nir_foreach_use_including_if (use, &alu->def) {
      if (nir_src_is_if(use) || nir_src_use_instr(use)->type != nir_instr_type_tex)
         return false;
      nir_tex_instr *tex = nir_instr_as_tex(nir_src_use_instr(use));
      int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);

      if (ci < 0 || &tex->src[ci].src != use)
         return false;
   }
   unsigned n = alu->def.num_components;

   for (unsigned ch = 0; ch < n; ch++) {
      nir_legacy_alu_src ls = nir_legacy_chase_alu_src(&alu->src[ch], true);

      /* (a modifier is the copy's to apply: not on a move) */
      if (!ls.src.is_ssa || ls.fabs || ls.fneg)
         return false;
   }
   unsigned e = s->n_color_vec++;

   for (unsigned ch = 0; ch < S2_VEC4; ch++) {
      struct s2_ref x = ch < n ? s2_alu_src(s, alu, ch, 0) : s2_ref(S2_K, 0);

      if (x.file == S2_K)
         x.n = s2_k_bits(&x), x.neg = x.abs = false;
      s->color_vec[e][ch] = x;
   }
   s->vals[alu->def.index].kind = S2_VAL_REFS;
   s->vals[alu->def.index].n = e;
   return true;
}

static bool
s2_texel_alpha_one(struct s2_ctx *s, nir_alu_instr *alu)
{
   int texel = -1;

   if (alu->op != nir_op_vec4 || s->c->stage != MESA_SHADER_FRAGMENT ||
       !s->c->opts->cheap_color || s->n_tex_instrs != 1)
      return false;
   nir_legacy_alu_dest ld = nir_legacy_chase_alu_dest(&alu->def);

   if (!ld.dest.is_ssa || ld.fsat || !s2_def_only_color(s, &alu->def))
      return false;
   for (unsigned ch = 0; ch < S2_COLOR_ALPHA_COMP; ch++) {
      nir_legacy_alu_src ls = nir_legacy_chase_alu_src(&alu->src[ch], true);

      if (!ls.src.is_ssa || ls.fabs || ls.fneg || ls.swizzle[0] != ch ||
          s->vals[ls.src.ssa->index].kind != S2_VAL_TEXEL)
         return false;
      if (texel >= 0 && (int)ls.src.ssa->index != texel)
         return false;
      texel = (int)ls.src.ssa->index;
   }
   if (!nir_src_is_const(alu->src[S2_COLOR_ALPHA_COMP].src))
      return false;
   struct s2_ref a = s2_alu_src(s, alu, S2_COLOR_ALPHA_COMP, 0);

   if (a.file != S2_K || a.n != S2_F32_ONE_BITS)
      return false;
   nir_def *tdef = nir_legacy_chase_alu_src(&alu->src[0], true).src.ssa;
   unsigned n = s->vals[texel].n;

   if (!s2_def_only_used_by(tdef, &alu->instr) || s->samples[n].mode != S2_SMP_U8 ||
       !(s->c->opts->tex_bgra >> s->samples[n].unit & 1))
      return false;
   s->vals[alu->def.index].kind = S2_VAL_TEXEL_OPAQUE;
   s->vals[alu->def.index].n = n;
   return true;
}

/*
 * vec4 of a dependent read's texel channels in their own lanes and constants (vec4(t.rgb, 0.6)),
 * read by nothing but the color store, of a unit whose packed bytes are the color's order:
 * the texel stays packed U8 (one register, no temporaries) and the color is it with the
 * constant bytes masked in, an and and an or (the stock compiler's fs_dep form,
 * sgx544-observed.md 3), not four F32 registers packed again. Not with
 * SGX_COMPILER_DEBUG2=nou8const.
 * kword: the constants' bytes in place; kmask: their bytes' mask.
 */
static bool
s2_dep_color_k_vec(const struct s2_ctx *s, const nir_alu_instr *alu, const nir_def *tdef,
                    uint32_t *kword, uint32_t *kmask)
{
   unsigned n_k = 0, n_t = 0;

   *kword = *kmask = 0;
   if (alu->op != nir_op_vec4 || s->c->stage != MESA_SHADER_FRAGMENT ||
       !s->c->opts->cheap_color || sgx_debug2(s->c, SGX_DBG2_NO_U8_CONST) ||
       alu->def.bit_size != 32)
      return false;
   nir_foreach_use_including_if (src, &alu->def) {
      if (nir_src_is_if(src))
         return false;
      nir_instr *u = nir_src_use_instr(src);

      if (u->type != nir_instr_type_intrinsic)
         return false;
      nir_intrinsic_instr *in = nir_instr_as_intrinsic(u);

      if (in->intrinsic != nir_intrinsic_store_output || nir_intrinsic_component(in) ||
          nir_intrinsic_write_mask(in) != SGX2_ISA_MOVE_WMASK_VAL_XYZW)
         return false;
   }
   for (unsigned ch = 0; ch < S2_VEC4; ch++) {
      const nir_alu_src *as = &alu->src[ch];

      if (as->src.ssa == tdef) {
         if (as->swizzle[0] != ch)
            return false;
         n_t++;
         continue;
      }
      if (!nir_src_is_const(as->src) || as->src.ssa->bit_size != 32)
         return false;
      const uint32_t byte_mask = S2_COLOR_BYTE_MASK << (S2_COLOR_BYTE_BITS * s2_color_byte[ch]);

      *kmask |= byte_mask;
      *kword |= (uint32_t)float_to_ubyte(nir_src_comp_as_float(as->src, as->swizzle[0]))
                << (S2_COLOR_BYTE_BITS * s2_color_byte[ch]);
      n_k++;
   }
   return n_t > 0 && n_k > 0 && n_k <= S2_DEP_U8_CONST_CHANNELS_MAX;
}

/* the vec4 of s2_dep_color_k_vec, once its texel is a packed U8 dependent read: its value is
 * the texel's (no code), its constants kept for s2_emit_color */
static bool
s2_dep_color_k(struct s2_ctx *s, nir_alu_instr *alu)
{
   uint32_t kword, kmask;

   if (alu->op != nir_op_vec4 || s->dep_color_k_def >= 0)
      return false;
   for (unsigned ch = 0; ch < S2_VEC4; ch++) {
      nir_def *t = alu->src[ch].src.ssa;
      const struct s2_val *v = &s->vals[t->index];

      if (nir_src_is_const(alu->src[ch].src))
         continue;
      if (v->kind != S2_VAL_DEPTEXEL || s->dep_eager || s->dep_f32[v->k[0]] ||
          !(s->c->opts->tex_bgra >> v->comp & 1) ||
          !s2_dep_color_k_vec(s, alu, t, &kword, &kmask))
         return false;
      s->vals[alu->def.index] = *v;
      s->dep_color_k_def = (int)alu->def.index;
      s->dep_color_kword = kword;
      s->dep_color_kmask = kmask;
      return true;
   }
   return false;
}

/* ------------------------------------------------------------------------
 * 32-bit integers (native_integers): single registers, booleans 0 / ~0
 *
 * The single-register classes (limm, the bitwise classes, ima32, test and
 * testmask) count registers one by one, as on the SGX545 (the page,
 * "Register numbering by class": confirmed on the hardware for ima32, or
 * and limm; the integer and bitwise fields are usse1-fit, and the SGX545's
 * hardware runs of the same forms are docs/ISA.md's hwt_p7 and hwt_int).
 * testmask's true value on USSE2 is 1.0, not ~0 (hardware, the page), so a
 * comparison's 0 / ~0 comes from 0.5 - mask and an arithmetic shift right
 * of 31.
 */

/* a constant in a register (limm) */
static struct s2_ref
s2_limm_reg(struct s2_ctx *s, uint32_t bits)
{
   unsigned t = s2_new_vreg(s, 1);
   struct s2_ref r = s2_vref(t, 0);

   s2_limm(s, r, bits);
   return r;
}

/* an integer operand in a register: a constant becomes a limm */
static struct s2_ref
s2_int_src(struct s2_ctx *s, struct s2_ref r)
{
   if (r.file == S2_K) {
      r.n = s2_k_bits(&r);
      r.neg = r.abs = false;
      return s2_limm_reg(s, r.n);
   }
   r.neg = r.abs = false;
   return r;
}

/* ima32 d, a, b, [-e]: d = a * b + e (the low word: the SGX545's add,
 * subtract and multiply, docs/ISA.md hwt_int) */
static void
s2_ima32(struct s2_ctx *s, struct s2_ref d, struct s2_ref a, struct s2_ref b,
         struct s2_ref e, bool neg_e)
{
   a = s2_int_src(s, a);
   b = s2_int_src(s, b);
   e = s2_int_src(s, e);
   struct s2_ins *i = s2_add(s, SGX2_ISA_OPC_IMA32);

   i->in.skipinv = true;
   i->dst = d;
   i->src[0] = a;
   i->src[1] = b;
   i->src[2] = e;
   i->in.src[2].neg = neg_e;
}

/* and / or / xor / shl / shr / asr with a register second operand; inv_b
 * inverts it (h11: docs/ISA.md hwt_int) */
static void
s2_bitwise(struct s2_ctx *s, enum sgx2_isa_opc opc, struct s2_ref d,
           struct s2_ref a, struct s2_ref b, bool inv_b)
{
   a = s2_int_src(s, a);
   b = s2_int_src(s, b);
   struct s2_ins *i = s2_add(s, opc);

   i->in.skipinv = true;
   i->in.inv = inv_b;
   i->dst = d;
   i->src[1] = a;
   i->src[2] = b;
}

/* d = a OP k for a constant k in a register */
static void
s2_bitop_into(struct s2_ctx *s, enum sgx2_isa_opc opc, struct s2_ref d,
              struct s2_ref a, uint32_t k)
{
   /* sec_sa: an and, or or xor reads the constant from sa as src1, where the bitwise classes take
    * bank 3 (usse2-isa.md "Bitwise": `and o0, sa10, pa0`), its value written by the draw's
    * secondary: no limm */
   if (s->c->sec_sa && (opc == SGX2_ISA_OPC_AND || opc == SGX2_ISA_OPC_OR ||
                        opc == SGX2_ISA_OPC_XOR) &&
       a.file != S2_K && a.file != S2_SA && !sgx_debug(s->c, SGX_DBG_NO_SEC_SA)) {
      struct s2_ref l = s2_lit(s, &k, 1);

      if (l.file == S2_SA) {
         s2_bitwise(s, opc, d, l, a, false);
         return;
      }
   }
   s2_bitwise(s, opc, d, a, s2_limm_reg(s, k), false);
}

/* not: xor.inv d, a, #0 (the corpus's not; hardware on the SGX545) */
static void
s2_invert(struct s2_ctx *s, struct s2_ref d, struct s2_ref a)
{
   a = s2_int_src(s, a);
   struct s2_ins *i = s2_add(s, SGX2_ISA_OPC_XOR);

   i->in.skipinv = true;
   i->in.inv = true;
   i->dst = d;
   i->src[1] = a;
   i->src[2] = s2_ref(S2_IMM, 0);
}

/* NIR's shift count is mod 32; the hardware's register count is not
 * (a shift by 33 gives 0: docs/ISA.md hwt_p7), so mask it */
static void
s2_shift(struct s2_ctx *s, enum sgx2_isa_opc opc, struct s2_ref d,
         struct s2_ref a, struct s2_ref b)
{
   a = s2_int_src(s, a);
   if (b.file == S2_K) {
      uint32_t n = b.n & S2_INT_SHIFT_MAX;

      if (!n) {
         s2_copy(s, d, a);
         return;
      }
      s2_bitop_into(s, opc, d, a, n);
      return;
   }
   struct s2_ref c = s2_vref(s2_new_vreg(s, 1), 0);

   s2_bitwise(s, SGX2_ISA_OPC_AND, c, b, s2_limm_reg(s, S2_INT_SHIFT_MAX), false);
   s2_bitwise(s, opc, d, a, c, false);
}

/* a single-lane float op on registers, into d: d = a OP b (FSUB is a - b) */
static void
s2_fop_into(struct s2_ctx *s, enum sgx2_isa_opc opc, struct s2_ref d,
            struct s2_ref a, struct s2_ref b)
{
   struct s2_ref pa = s2_lane0_r(s, a), pb = s2_lane0_r(s, b);
   struct s2_dst dd = {.vreg = d.n, .base = 0, .mask = BIT(0)};
   struct s2_ref ar[S2_LANES] = {pa}, br[S2_LANES] = {pb};

   s2_falu_pair(s, opc, &dd, 0, BIT(0), ar, br, false);
}

static struct s2_ref
s2_fop_ref(struct s2_ctx *s, enum sgx2_isa_opc opc, struct s2_ref a,
           struct s2_ref b)
{
   unsigned t = s2_new_vreg(s, 1);

   s2_fop_into(s, opc, s2_vref(t, 0), a, b);
   return s2_vref(t, 0);
}

/* d = a * b + c, one lane (fma, class 0x00: hardware on USSE2). Its uses
 * here have an exact product, so whether it fuses does not matter. */
static void
s2_fma_into(struct s2_ctx *s, struct s2_ref d, struct s2_ref a, struct s2_ref b,
            struct s2_ref c)
{
   struct s2_ref pa = s2_lane0_r(s, a), pb = s2_lane0_r(s, b),
                 pc = s2_lane0_r(s, c);
   struct s2_ins *i = s2_add(s, SGX2_ISA_OPC_FMA);

   i->in.wmask = BIT(0);
   i->dst = d;
   i->src[0] = pa;
   i->in.src[0].lane = SGX2_ISA_LANE_XY;
   i->src[1] = pb;
   i->in.src[1].lane = SGX2_ISA_LANE_XY;
   i->src[2] = pc;
   i->in.src[2].lane = SGX2_ISA_LANE_XY;
}

static struct s2_ref
s2_fma_ref(struct s2_ctx *s, struct s2_ref a, struct s2_ref b, struct s2_ref c)
{
   unsigned t = s2_new_vreg(s, 1);

   s2_fma_into(s, s2_vref(t, 0), a, b, c);
   return s2_vref(t, 0);
}

/* floor of a float, one lane: x - fract(x) (the backend's ffloor) */
static struct s2_ref
s2_floor_ref(struct s2_ctx *s, struct s2_ref x)
{
   struct s2_ref px = s2_lane0_r(s, x);
   unsigned ft = s2_new_vreg(s, 1);
   unsigned t = s2_new_vreg(s, 1);
   struct s2_dst d = {.vreg = t, .base = 0, .mask = BIT(0)};
   struct s2_ref ar[S2_LANES] = {px}, br[S2_LANES] = {s2_vref(ft, 0)};

   s2_ffrc_word(s, s2_vref(ft, 0), px);
   s2_falu_pair(s, SGX2_ISA_OPC_FSUB, &d, 0, BIT(0), ar, br, false);
   return s2_vref(t, 0);
}

/* 0 / ~0 from a float boolean 1.0 / 0.0: 0.5 - x is negative for 1.0,
 * and asr 31 spreads its sign */
static void
s2_mask_from_fbool(struct s2_ctx *s, struct s2_ref d, struct s2_ref x)
{
   struct s2_ref half = s2_limm_reg(s, S2_F32_HALF_BITS);
   struct s2_ref f = s2_fop_ref(s, SGX2_ISA_OPC_FSUB, half, x);

   s2_bitop_into(s, SGX2_ISA_OPC_ASR, d, f, S2_INT_SHIFT_MAX);
}

/* testmask.<alu>.<cond>.dword (the page, "test and testmask") */
static void
s2_testmask(struct s2_ctx *s, uint8_t alu, enum sgx2_isa_test_cond cond,
            struct s2_ref d, struct s2_ref a, struct s2_ref b)
{
   struct s2_ins *i = s2_add(s, SGX2_ISA_OPC_TESTMASK);

   i->in.alu = alu;
   i->in.tcond = cond;
   i->in.ttype = SGX2_ISA_TESTMASK_TYPE_DWORD;
   i->in.skipinv = i->in.nosched = true;
   i->in.h12_15 = S2_TESTMASK_H12_15_VAL_CORPUS;
   i->dst = d;
   i->src[1] = a;
   i->src[2] = b;
}

/* a float comparison as 0 / ~0: testmask gives 1.0 / 0.0 on USSE2
 * (hardware), then 0.5 - x and asr 31 */
static void
s2_fcmp_mask(struct s2_ctx *s, enum sgx2_isa_test_cond cond, struct s2_ref d,
             nir_alu_instr *alu, unsigned ch)
{
   struct s2_ref a = s2_lane0_r(s, s2_alu_src(s, alu, 0, ch));
   struct s2_ref b = s2_lane0_r(s, s2_alu_src(s, alu, 1, ch));
   unsigned t = s2_new_vreg(s, 1);

   s2_testmask(s, SGX2_ISA_TEST_ALU_FSUB, cond, s2_vref(t, 0), a, b);
   s2_mask_from_fbool(s, d, s2_vref(t, 0));
}

/* a == b (eq) or a != b (!eq) as 0 / ~0.  testmask writes nothing for an
 * integer ALU on USSE2 (hardware), so the mask is x = a ^ b; (x | -x) has
 * its sign set iff x != 0; asr 31 spreads it; xor.inv inverts it */
static void
s2_icmp_eq(struct s2_ctx *s, bool eq, struct s2_ref d, nir_alu_instr *alu,
           unsigned ch)
{
   struct s2_ref a = s2_int_src(s, s2_alu_src(s, alu, 0, ch));
   struct s2_ref b = s2_int_src(s, s2_alu_src(s, alu, 1, ch));
   struct s2_ref x = s2_vref(s2_new_vreg(s, 1), 0);
   struct s2_ref neg = s2_vref(s2_new_vreg(s, 1), 0);
   struct s2_ref o = s2_vref(s2_new_vreg(s, 1), 0);
   struct s2_ref zero = s2_limm_reg(s, S2_INT_ZERO);
   struct s2_ref one = s2_limm_reg(s, S2_INT_ONE);

   s2_bitwise(s, SGX2_ISA_OPC_XOR, x, a, b, false);
   s2_ima32(s, neg, zero, one, x, true); /* -x = 0 * 1 + (-x) */
   s2_bitwise(s, SGX2_ISA_OPC_OR, o, x, neg, false);
   s2_bitop_into(s, SGX2_ISA_OPC_ASR, d, o, S2_INT_SHIFT_MAX);
   if (eq)
      s2_invert(s, d, d);
}

/* a < b (signed or unsigned) as 0 / ~0: the SGX545 compiler's lt_parts,
 * whose result's sign bit is a < b without overflow, then asr 31 */
static void
s2_lt_mask(struct s2_ctx *s, struct s2_ref d, struct s2_ref a, struct s2_ref b,
           bool sgn)
{
   a = s2_int_src(s, a);
   b = s2_int_src(s, b);
   struct s2_ref ab = s2_vref(s2_new_vreg(s, 1), 0);
   struct s2_ref df = s2_vref(s2_new_vreg(s, 1), 0);
   struct s2_ref x = s2_vref(s2_new_vreg(s, 1), 0);
   struct s2_ref y = s2_vref(s2_new_vreg(s, 1), 0);
   struct s2_ref r = s2_vref(s2_new_vreg(s, 1), 0);
   struct s2_ref one = s2_limm_reg(s, S2_INT_ONE);

   s2_bitwise(s, SGX2_ISA_OPC_XOR, ab, a, b, false);
   s2_ima32(s, df, a, one, b, true); /* a - b */
   s2_bitwise(s, SGX2_ISA_OPC_AND, x, df, ab, true); /* (a - b) & ~(a ^ b) */
   s2_bitwise(s, SGX2_ISA_OPC_AND, y, ab, sgn ? a : b, false);
   s2_bitwise(s, SGX2_ISA_OPC_OR, r, x, y, false);
   s2_bitop_into(s, SGX2_ISA_OPC_ASR, d, r, S2_INT_SHIFT_MAX);
}

/* mask ? x : y, for a mask of 0 / ~0: (x & mask) | (y & ~mask) */
static void
s2_select_mask(struct s2_ctx *s, struct s2_ref d, struct s2_ref x,
               struct s2_ref y, struct s2_ref mask)
{
   x = s2_int_src(s, x);
   y = s2_int_src(s, y);
   mask = s2_int_src(s, mask);
   struct s2_ref t1 = s2_vref(s2_new_vreg(s, 1), 0);
   struct s2_ref t2 = s2_vref(s2_new_vreg(s, 1), 0);

   s2_bitwise(s, SGX2_ISA_OPC_AND, t1, x, mask, false);
   s2_bitwise(s, SGX2_ISA_OPC_AND, t2, y, mask, true);
   s2_bitwise(s, SGX2_ISA_OPC_OR, d, t1, t2, false);
}

/* float -> int, truncating toward zero: floor(|x|) with x's sign, then
 * the two 16-bit halves out of 2^23 + v (exact) as bits */
static void
s2_f2i(struct s2_ctx *s, struct s2_ref d, nir_alu_instr *alu, unsigned ch)
{
   struct s2_ref x = s2_alu_src(s, alu, 0, ch);
   struct s2_ref ax = x;
   struct s2_ref a = s2_vref(s2_new_vreg(s, 1), 0);
   struct s2_ref sm = s2_vref(s2_new_vreg(s, 1), 0);

   ax.abs = true;
   ax.neg = false;
   s2_copy(s, a, ax);
   struct s2_ref m = s2_floor_ref(s, a);
   s2_bitop_into(s, SGX2_ISA_OPC_ASR, sm, x, S2_INT_SHIFT_MAX);
   struct s2_ref c_2m16 = s2_limm_reg(s, S2_F32_2M16_BITS);
   struct s2_ref hf = s2_fop_ref(s, SGX2_ISA_OPC_FMUL, m, c_2m16);
   struct s2_ref hi = s2_floor_ref(s, hf);
   struct s2_ref c_neg = s2_limm_reg(s, S2_F32_NEG_2P16_BITS);
   struct s2_ref lo = s2_fma_ref(s, hi, c_neg, m);
   struct s2_ref c2p23 = s2_limm_reg(s, S2_F32_2P23_BITS);
   struct s2_ref hb_f = s2_fop_ref(s, SGX2_ISA_OPC_FADD, hi, c2p23);
   struct s2_ref hb = s2_vref(s2_new_vreg(s, 1), 0);
   struct s2_ref lb_f = s2_fop_ref(s, SGX2_ISA_OPC_FADD, lo, c2p23);
   struct s2_ref lb = s2_vref(s2_new_vreg(s, 1), 0);
   struct s2_ref u = s2_vref(s2_new_vreg(s, 1), 0);
   struct s2_ref t = s2_vref(s2_new_vreg(s, 1), 0);
   struct s2_ref one = s2_limm_reg(s, S2_INT_ONE);

   s2_bitop_into(s, SGX2_ISA_OPC_SHL, hb, hb_f, S2_INT_HALF_BITS);
   s2_bitop_into(s, SGX2_ISA_OPC_AND, lb, lb_f, S2_INT_LOW16);
   s2_bitwise(s, SGX2_ISA_OPC_OR, u, hb, lb, false);
   s2_bitwise(s, SGX2_ISA_OPC_XOR, t, u, sm, false);
   s2_ima32(s, d, t, one, sm, true); /* (u ^ s) - s */
}

/* int -> float: the high 16 bits (signed or not) * 65536 + the low 16
 * bits, each exact; the high half comes out of 2^23 + v. Each chain works
 * in place, so a component needs two temporaries (plus the constants). */
static void
s2_i2f(struct s2_ctx *s, struct s2_ref d, nir_alu_instr *alu, unsigned ch,
       bool sgn)
{
   struct s2_ref a = s2_int_src(s, s2_alu_src(s, alu, 0, ch));
   struct s2_ref c2p23 = s2_limm_reg(s, S2_F32_2P23_BITS);
   struct s2_ref hi = s2_vref(s2_new_vreg(s, 1), 0);
   struct s2_ref lo = s2_vref(s2_new_vreg(s, 1), 0);

   s2_bitop_into(s, SGX2_ISA_OPC_SHR, hi, a, S2_INT_HALF_BITS);
   s2_bitwise(s, SGX2_ISA_OPC_OR, hi, hi, c2p23, false);
   s2_fop_into(s, SGX2_ISA_OPC_FSUB, hi, hi, c2p23);
   /* the sign adjust before the low half, so its temporaries die first */
   if (sgn) {
      struct s2_ref sm = s2_vref(s2_new_vreg(s, 1), 0);
      struct s2_ref one_f = s2_limm_reg(s, S2_F32_ONE_BITS);
      struct s2_ref c_neg = s2_limm_reg(s, S2_F32_NEG_2P16_BITS);

      s2_bitop_into(s, SGX2_ISA_OPC_ASR, sm, a, S2_INT_SHIFT_MAX);
      s2_bitwise(s, SGX2_ISA_OPC_AND, sm, sm, one_f, false);
      s2_fma_into(s, hi, sm, c_neg, hi);
   }
   s2_bitop_into(s, SGX2_ISA_OPC_AND, lo, a, S2_INT_LOW16);
   s2_bitwise(s, SGX2_ISA_OPC_OR, lo, lo, c2p23, false);
   s2_fop_into(s, SGX2_ISA_OPC_FSUB, lo, lo, c2p23);
   struct s2_ref c_2p16 = s2_limm_reg(s, S2_F32_2P16_BITS);

   s2_fma_into(s, hi, hi, c_2p16, lo);
   s2_copy(s, d, hi);
}

/* whether an integer op's sources read a destination component other than
 * their own: a vector op writing in place (res = b32csel(cond, res, res.yzwx))
 * would otherwise read a lane an earlier component already overwrote */
static bool
s2_int_op_aliases(struct s2_ctx *s, nir_alu_instr *alu, const struct s2_dst *d)
{
   unsigned nsrc = nir_op_infos[alu->op].num_inputs;

   for (unsigned i = 0; i < nsrc; i++)
      for (unsigned ch = 0; ch < S2_VEC4; ch++) {
         if (!(d->mask & BIT(ch)))
            continue;
         struct s2_ref r = s2_alu_src(s, alu, i, ch);
         if (r.file == S2_V && r.n == d->vreg && r.comp != d->base + ch)
            return true;
      }
   return false;
}

/*
 * d = x * y + c. ima32's src1 is its low 16 bits, zero-extended (hardware), so a multiplier not known
 * to fit them is split: t = x * (y >> 16), t <<= 16, then t + x * (y & 0xffff), and c after. One that
 * is a constant below 2^16 (either operand: k_x, k_y point at a constant operand's value) is one word,
 * c in its src2; a larger one has its halves taken here. c: S2_NONE for none.
 */
static void
s2_imad(struct s2_ctx *s, struct s2_ref d, struct s2_ref x, struct s2_ref y, struct s2_ref c,
        const uint32_t *k_x, const uint32_t *k_y)
{
   const bool add = c.file != S2_NONE;

   if (k_x && (!k_y || (*k_x <= S2_INT_LOW16 && *k_y > S2_INT_LOW16))) {
      SWAP(x, y);
      SWAP(k_x, k_y);
   }
   if (k_y && *k_y <= S2_INT_LOW16) {
      /* (the factor's limm, then the zero's: not left to the C compiler's argument order) */
      const struct s2_ref ky = s2_limm_reg(s, *k_y);
      const struct s2_ref c0 = add ? c : s2_limm_reg(s, S2_INT_ZERO);

      s2_ima32(s, d, x, ky, c0, false);
      return;
   }
   struct s2_ref lo = s2_vref(s2_new_vreg(s, 1), 0);
   struct s2_ref hi = s2_vref(s2_new_vreg(s, 1), 0);
   struct s2_ref t = s2_vref(s2_new_vreg(s, 1), 0);

   x = s2_int_src(s, x);
   if (!k_y)
      y = s2_int_src(s, y);
   struct s2_ref zero = s2_limm_reg(s, S2_INT_ZERO);

   if (k_y) {
      s2_limm(s, lo, *k_y & S2_INT_LOW16);
      s2_limm(s, hi, *k_y >> S2_INT_HALF_BITS);
   } else {
      s2_bitop_into(s, SGX2_ISA_OPC_AND, lo, y, S2_INT_LOW16);
      s2_bitop_into(s, SGX2_ISA_OPC_SHR, hi, y, S2_INT_HALF_BITS);
   }
   s2_ima32(s, t, x, hi, zero, false);
   s2_bitop_into(s, SGX2_ISA_OPC_SHL, t, t, S2_INT_HALF_BITS);
   if (!add) {
      s2_ima32(s, d, x, lo, t, false);
      return;
   }
   struct s2_ref p = s2_vref(s2_new_vreg(s, 1), 0);

   s2_ima32(s, p, x, lo, t, false);
   s2_ima32(s, d, p, s2_limm_reg(s, S2_INT_ONE), c, false);
}

/* one component of an integer or boolean ALU op */
static void
s2_emit_int_op_into(struct s2_ctx *s, nir_alu_instr *alu, const struct s2_dst *d)
{
   unsigned nsrc = nir_op_infos[alu->op].num_inputs;

   for (unsigned ch = 0; ch < S2_VEC4; ch++) {
      if (!(d->mask & BIT(ch)))
         continue;
      struct s2_ref dst = s2_vref(d->vreg, d->base + ch);
      struct s2_ref a = s2_alu_src(s, alu, 0, ch);
      struct s2_ref b = s2_ref(S2_K, 0), c = s2_ref(S2_K, 0);

      if (nsrc > 1)
         b = s2_alu_src(s, alu, 1, ch);
      if (nsrc > 2)
         c = s2_alu_src(s, alu, 2, ch);
      switch (alu->op) {
      case nir_op_iadd:
         s2_ima32(s, dst, a, s2_limm_reg(s, S2_INT_ONE), b, false);
         break;
      case nir_op_isub:
         s2_ima32(s, dst, a, s2_limm_reg(s, S2_INT_ONE), b, true);
         break;
      case nir_op_imul:
      case nir_op_imad: {
         uint32_t k[2];
         const uint32_t *kp[2] = {NULL, NULL};

         for (unsigned i = 0; i < ARRAY_SIZE(k); i++)
            if (nir_src_is_const(alu->src[i].src)) {
               k[i] = nir_src_comp_as_uint(alu->src[i].src, alu->src[i].swizzle[ch]);
               kp[i] = &k[i];
            }
         s2_imad(s, dst, a, b, alu->op == nir_op_imad ? c : s2_ref(S2_NONE, 0), kp[0], kp[1]);
         break;
      }
      case nir_op_ineg: {
         /* 0 * 1 + (-a): src1 is 1, not -1 (ima32's src1 is 16 bits) */
         struct s2_ref zero = s2_limm_reg(s, S2_INT_ZERO);
         struct s2_ref one = s2_limm_reg(s, S2_INT_ONE);

         s2_ima32(s, dst, zero, one, a, true);
         break;
      }
      case nir_op_iabs: {
         struct s2_ref sm = s2_vref(s2_new_vreg(s, 1), 0);
         struct s2_ref t = s2_vref(s2_new_vreg(s, 1), 0);

         s2_bitop_into(s, SGX2_ISA_OPC_ASR, sm, a, S2_INT_SHIFT_MAX);
         s2_bitwise(s, SGX2_ISA_OPC_XOR, t, a, sm, false);
         s2_ima32(s, dst, t, s2_limm_reg(s, S2_INT_ONE), sm, true);
         break;
      }
      case nir_op_isign: {
         /* sign(x) = (x >> 31) | ((x | -x) >> 31): -1, 0 or 1.  The
          * second shift is logical: -x is negative exactly when x > 0. */
         struct s2_ref neg = s2_vref(s2_new_vreg(s, 1), 0);
         struct s2_ref nz = s2_vref(s2_new_vreg(s, 1), 0);
         struct s2_ref sp = s2_vref(s2_new_vreg(s, 1), 0);
         struct s2_ref sn = s2_vref(s2_new_vreg(s, 1), 0);
         struct s2_ref zero = s2_limm_reg(s, S2_INT_ZERO);
         struct s2_ref one = s2_limm_reg(s, S2_INT_ONE);

         s2_ima32(s, neg, zero, one, a, true);
         s2_bitop_into(s, SGX2_ISA_OPC_ASR, sp, a, S2_INT_SHIFT_MAX);
         s2_bitwise(s, SGX2_ISA_OPC_OR, nz, a, neg, false);
         s2_bitop_into(s, SGX2_ISA_OPC_SHR, sn, nz, S2_INT_SHIFT_MAX);
         s2_bitwise(s, SGX2_ISA_OPC_OR, dst, sp, sn, false);
         break;
      }
      case nir_op_imin:
      case nir_op_imax:
      case nir_op_umin:
      case nir_op_umax: {
         bool sgn = alu->op == nir_op_imin || alu->op == nir_op_imax;
         bool mn = alu->op == nir_op_imin || alu->op == nir_op_umin;
         struct s2_ref mask = s2_vref(s2_new_vreg(s, 1), 0);
         struct s2_ref x = s2_int_src(s, a), y = s2_int_src(s, b);

         s2_lt_mask(s, mask, x, y, sgn);
         s2_select_mask(s, dst, mn ? x : y, mn ? y : x, mask);
         break;
      }
      case nir_op_iand:
         s2_bitwise(s, SGX2_ISA_OPC_AND, dst, a, b, false);
         break;
      case nir_op_ior:
         s2_bitwise(s, SGX2_ISA_OPC_OR, dst, a, b, false);
         break;
      case nir_op_ixor:
         s2_bitwise(s, SGX2_ISA_OPC_XOR, dst, a, b, false);
         break;
      case nir_op_inot:
         s2_invert(s, dst, a);
         break;
      case nir_op_ishl:
         s2_shift(s, SGX2_ISA_OPC_SHL, dst, a, b);
         break;
      case nir_op_ishr:
         s2_shift(s, SGX2_ISA_OPC_ASR, dst, a, b);
         break;
      case nir_op_ushr:
         s2_shift(s, SGX2_ISA_OPC_SHR, dst, a, b);
         break;
      case nir_op_ieq32:
      case nir_op_ine32:
         s2_icmp_eq(s, alu->op == nir_op_ieq32, dst, alu, ch);
         break;
      case nir_op_ilt32:
      case nir_op_ige32:
      case nir_op_ult32:
      case nir_op_uge32: {
         bool sgn = alu->op == nir_op_ilt32 || alu->op == nir_op_ige32;
         bool lt = alu->op == nir_op_ilt32 || alu->op == nir_op_ult32;
         struct s2_ref mask = lt ? dst : s2_vref(s2_new_vreg(s, 1), 0);

         s2_lt_mask(s, mask, a, b, sgn);
         if (!lt)
            s2_invert(s, dst, mask);
         break;
      }
      case nir_op_flt32:
      case nir_op_fge32:
      case nir_op_feq32:
      case nir_op_fneu32: {
         enum sgx2_isa_test_cond cond =
            alu->op == nir_op_flt32  ? SGX2_ISA_TEST_COND_LT
            : alu->op == nir_op_fge32 ? SGX2_ISA_TEST_COND_GE
            : alu->op == nir_op_feq32 ? SGX2_ISA_TEST_COND_EQ
                                      : SGX2_ISA_TEST_COND_NE;

         s2_fcmp_mask(s, cond, dst, alu, ch);
         break;
      }
      case nir_op_b32csel:
         s2_select_mask(s, dst, b, c, a);
         break;
      case nir_op_b2f32:
         s2_bitwise(s, SGX2_ISA_OPC_AND, dst, a,
                    s2_limm_reg(s, S2_F32_ONE_BITS), false);
         break;
      case nir_op_b2i32:
         s2_bitwise(s, SGX2_ISA_OPC_AND, dst, a,
                    s2_limm_reg(s, S2_INT_ONE), false);
         break;
      case nir_op_i2f32:
         s2_i2f(s, dst, alu, ch, true);
         break;
      case nir_op_u2f32:
         s2_i2f(s, dst, alu, ch, false);
         break;
      case nir_op_f2i32:
      case nir_op_f2u32:
         s2_f2i(s, dst, alu, ch);
         break;
      default:
         UNREACHABLE("not an integer op");
      }
   }
}

static void
s2_emit_int_op(struct s2_ctx *s, nir_alu_instr *alu, const struct s2_dst *d)
{
   if (!s2_int_op_aliases(s, alu, d)) {
      s2_emit_int_op_into(s, alu, d);
      return;
   }
   unsigned size = MAX2(s2_vreg(s, d->vreg)->size, d->base + S2_VEC4);
   unsigned t = s2_new_vreg(s, size);
   struct s2_dst td = {.vreg = t, .base = d->base, .mask = d->mask};

   s2_emit_int_op_into(s, alu, &td);
   for (unsigned ch = 0; ch < S2_VEC4; ch++)
      if (d->mask & BIT(ch))
         s2_copy(s, s2_vref(d->vreg, d->base + ch),
                 s2_vref(t, d->base + ch));
}

/* a vertex program's value whose one reader is an output store: an add or multiply of it
 * becomes an fma, which can write the output registers itself (s2_vertex_output_direct) */
static bool
s2_output_only(struct s2_ctx *s, nir_alu_instr *alu)
{
   if (s->c->stage != MESA_SHADER_VERTEX || sgx_debug(s->c, SGX_DBG_NO_OUT_DIRECT) ||
       !list_is_singular(&alu->def.uses))
      return false;
   nir_src *use = list_first_entry(&alu->def.uses, nir_src, use_link);
   if (nir_src_is_if(use))
      return false;
   nir_instr *p = nir_src_use_instr(use);
   return p->type == nir_instr_type_intrinsic &&
          nir_instr_as_intrinsic(p)->intrinsic == nir_intrinsic_store_output;
}

static bool s2_narrow_for_stores(const nir_alu_instr *alu);
static bool s2_narrow_for_stores_def(const nir_def *d);

static void
s2_emit_alu(struct s2_ctx *s, nir_alu_instr *alu)
{
   /* source modifiers the users take */
   if ((alu->op == nir_op_fneg || alu->op == nir_op_fabs) &&
       nir_legacy_float_mod_folds(alu))
      return;
   /* (a narrow store's value: the store reads the 32 bits, s2_emit_store_global) */
   if (s2_narrow_for_stores(alu))
      return;
   if (alu->def.bit_size != 32) {
      sgx_fail(s->c, "USSE2: %u-bit %s (sgx2.xml has no F16 or C10 forms yet)",
               alu->def.bit_size, nir_op_infos[alu->op].name);
      return;
   }
   if (s2_dep_color_k(s, alu))
      return;
   if (s2_v4_emitted(s, alu)) {
      s2_v4_emit(s, alu);
      return;
   }
   if (s2_cmp_only_for_ifs(s, alu, true))
      return;
   if (s2_cmp_only_for_discard(s, alu))
      return;

   if (s2_alias_pa(s, alu))
      return;
   if (s2_fold_const_vec(s, alu))
      return;
   if (s2_texel_alpha_one(s, alu))
      return;
   if (s2_texel_f16_mul(s, alu))
      return;
   if (s2_texel_f16_color(s, alu))
      return;
   if (s2_color_vec(s, alu))
      return;
   if (s2_coord_vec(s, alu))
      return;
   if (s2_fold_k_alu(s, alu))
      return;
   if (s2_fold_mul_one(s, alu))
      return;

   struct s2_dst d;
   if (!s2_alu_dst(s, alu, &d))
      return;
   enum sgx2_isa_test_cond cond;

   switch (alu->op) {
   case nir_op_mov:
   case nir_op_vec2:
   case nir_op_vec3:
   case nir_op_vec4:
   case nir_op_fneg:
   case nir_op_fabs: {
      /* the copies run one after another: a source that is a component an
       * earlier copy has already written (res = res.yzwx, in the register a
       * loop carries) is first copied aside */
      struct s2_ref xs[S2_VEC4];
      bool vec = alu->op == nir_op_vec2 || alu->op == nir_op_vec3 ||
                 alu->op == nir_op_vec4;
      for (unsigned ch = 0; ch < S2_VEC4; ch++) {
         if (!(d.mask & BIT(ch)))
            continue;
         xs[ch] = s2_alu_src(s, alu, vec ? ch : 0, vec ? 0 : ch);
      }
      for (unsigned ch = 0; ch < S2_VEC4; ch++) {
         if (!(d.mask & BIT(ch)) || xs[ch].file != S2_V || xs[ch].n != d.vreg)
            continue;
         for (unsigned e = 0; e < ch; e++) {
            if ((d.mask & BIT(e)) && xs[ch].comp == d.base + e) {
               unsigned t = s2_new_vreg(s, S2_LANES);
               s2_copy(s, s2_vref(t, 0), xs[ch]);
               xs[ch].n = t;
               xs[ch].comp = 0;
               /* (the copy applied the source's modifiers) */
               xs[ch].neg = xs[ch].abs = false;
               break;
            }
         }
      }
      for (unsigned ch = 0; ch < S2_VEC4; ch++) {
         if (!(d.mask & BIT(ch)))
            continue;
         struct s2_ref x = xs[ch];
         if (alu->op == nir_op_fneg)
            x.neg = !x.neg;
         if (alu->op == nir_op_fabs)
            x.abs = true, x.neg = false;
         if (x.file == S2_K)
            x.n = s2_k_bits(&x), x.neg = x.abs = false;
         s2_copy(s, s2_vref(d.vreg, d.base + ch), x);
      }
      return;
   }
   case nir_op_fadd:
      if (s2_output_only(s, alu)) {
         s2_fma(s, &d, alu);
         return;
      }
      s2_falu(s, SGX2_ISA_OPC_FADD, &d, alu, 0, 1, true);
      return;
   case nir_op_fsub:
      if (s2_output_only(s, alu)) {
         s2_fma(s, &d, alu);
         return;
      }
      s2_falu(s, SGX2_ISA_OPC_FSUB, &d, alu, 0, 1, false);
      return;
   case nir_op_fmul:
      if (s2_output_only(s, alu)) {
         s2_fma(s, &d, alu);
         return;
      }
      s2_falu(s, SGX2_ISA_OPC_FMUL, &d, alu, 0, 1, true);
      return;
   case nir_op_fmin:
      s2_falu(s, SGX2_ISA_OPC_FMIN, &d, alu, 0, 1, true);
      return;
   case nir_op_fmax:
      s2_falu(s, SGX2_ISA_OPC_FMAX, &d, alu, 0, 1, true);
      return;
   case nir_op_ffma:
   case nir_op_fmad:
      s2_fma(s, &d, alu);
      return;
   case nir_op_frcp:
      s2_scalar(s, SGX2_ISA_OPC_FRCP, &d, alu);
      return;
   case nir_op_frsq:
      s2_scalar(s, SGX2_ISA_OPC_FRSQ, &d, alu);
      return;
   case nir_op_flog2:
      s2_scalar(s, SGX2_ISA_OPC_FLOG2, &d, alu);
      return;
   case nir_op_fexp2:
      s2_scalar(s, SGX2_ISA_OPC_FEXP2, &d, alu);
      return;
   case nir_op_ffract:
      s2_round(s, false, &d, alu);
      return;
   case nir_op_ffloor:
      s2_round(s, true, &d, alu);
      return;
   case nir_op_fdot2:
      s2_dot(s, 2, &d, alu);
      return;
   case nir_op_fdot3:
      s2_dot(s, 3, &d, alu);
      return;
   case nir_op_fdot4:
      s2_dot(s, 4, &d, alu);
      return;
   case nir_op_slt:
   case nir_op_sge:
   case nir_op_seq:
   case nir_op_sne:
      s2_cmp_cond(alu->op, &cond);
      s2_cmp_value(s, cond, &d, alu);
      return;
   case nir_op_iadd:
   case nir_op_isub:
   case nir_op_imul:
   case nir_op_imad:
   case nir_op_ineg:
   case nir_op_iabs:
   case nir_op_isign:
   case nir_op_imin:
   case nir_op_imax:
   case nir_op_umin:
   case nir_op_umax:
   case nir_op_iand:
   case nir_op_ior:
   case nir_op_ixor:
   case nir_op_inot:
   case nir_op_ishl:
   case nir_op_ishr:
   case nir_op_ushr:
   case nir_op_ieq32:
   case nir_op_ine32:
   case nir_op_ilt32:
   case nir_op_ige32:
   case nir_op_ult32:
   case nir_op_uge32:
   case nir_op_flt32:
   case nir_op_fge32:
   case nir_op_feq32:
   case nir_op_fneu32:
   case nir_op_b32csel:
   case nir_op_b2f32:
   case nir_op_b2i32:
   case nir_op_i2f32:
   case nir_op_u2f32:
   case nir_op_f2i32:
   case nir_op_f2u32:
      s2_emit_int_op(s, alu, &d);
      return;
   case nir_op_fcsel:
   case nir_op_bcsel:
      /* the stock compiler if-converts with a testmask, then a class 0x05
       * select whose value operands are not decoded */
      sgx_fail(s->c, "USSE2: %s needs the select (class 0x05), whose value "
                     "operands are not known (usse2-isa.md \"0x05: select\")",
               nir_op_infos[alu->op].name);
      return;
   default:
      sgx_fail(s->c, "USSE2: no selection for %s yet", nir_op_infos[alu->op].name);
      return;
   }
}

/* ------------------------------------------------------------------------
 * intrinsics */

/*
 * A vertex output only an fma writes: the fma words write the output
 * registers themselves (class 0x00's destination bank 1 is o, usse2-isa.md
 * "fma on hardware"), with no move after. Each word's pair must land on an
 * even output register and the next, the value must have no other reader,
 * and no other word may write it. Class 0x01's o bank was never probed, so
 * its words keep the move.
 */
/* output register r is inside the vertex's outputs and no output component is laid out there (a
 * set's padding dword) */
static bool
s2_out_reg_unowned(const struct sgx_ctx *c, int r)
{
   if (r < 0 || r >= (int)c->n_out_regs)
      return false;
   for (unsigned at = 0; at < ARRAY_SIZE(c->out_reg); at++)
      if (c->out_reg[at] == r || c->out_hi[at] == r)
         return false;
   return true;
}

static bool
s2_vertex_output_direct(struct s2_ctx *s, nir_intrinsic_instr *in, const nir_legacy_src *ls,
                        unsigned slot, unsigned comp0, unsigned wm)
{
   struct sgx_ctx *c = s->c;

   if (sgx_debug(c, SGX_DBG_NO_OUT_DIRECT) || !ls->is_ssa || !list_is_singular(&ls->ssa->uses))
      return false;
   const struct s2_val *v = &s->vals[ls->ssa->index];
   if (v->kind != S2_VAL_V || v->comp != 0 || ls->ssa->num_components + comp0 > S2_VEC4)
      return false;
   const struct s2_vreg *vr = s2_vreg(s, v->n);
   if (!vr->ssa)
      return false;

   /* the output register of each of the vreg's registers */
   int out[S2_VEC4];
   for (unsigned r = 0; r < S2_VEC4; r++)
      out[r] = -1;
   for (unsigned k = 0; k < ls->ssa->num_components; k++) {
      unsigned at = slot * S2_VEC4 + comp0 + k;
      int o = at < ARRAY_SIZE(c->out_reg) ? c->out_reg[at] : -1;

      /* a component the layout trimmed (no reader): the dword after the one before it, when no
       * output owns it (a set's padding), takes the pair's second lane */
      if (o < 0 && k && out[vr->permuted ? vr->perm[k - 1] : k - 1] >= 0 &&
          s2_out_reg_unowned(c, out[vr->permuted ? vr->perm[k - 1] : k - 1] + 1))
         o = out[vr->permuted ? vr->perm[k - 1] : k - 1] + 1;
      if (!(wm & BIT(comp0 + k)) || o < 0 || c->out_hi[at] >= 0)
         return false;
      out[vr->permuted ? vr->perm[k] : k] = o;
   }

   unsigned words = 0;
   list_for_each_entry (struct s2_ins, i, &s->ins, link) {
      for (unsigned k = 0; k < ARRAY_SIZE(i->src); k++)
         if (i->src[k].file == S2_V && i->src[k].n == v->n)
            return false;
      if (i->dst.file != S2_V || i->dst.n != v->n)
         continue;
      if (i->kind != S2_INS_ALU || i->in.opc != SGX2_ISA_OPC_FMA || i->dst.comp % S2_LANES)
         return false;
      unsigned p = i->dst.comp;
      if (out[p] < 0 || out[p] % S2_LANES || ((i->in.wmask & BIT(1)) && out[p + 1] != out[p] + 1))
         return false;
      words++;
   }
   if (!words)
      return false;
   list_for_each_entry (struct s2_ins, i, &s->ins, link)
      if (i->dst.file == S2_V && i->dst.n == v->n)
         i->dst = s2_ref(S2_O, out[i->dst.comp]);
   return true;
}

/*
 * A vertex output, written where the store is: gl_Position in o0-o3, the
 * varyings' sets after it and the point size last (sgx_lower()'s
 * c->out_reg, the layout usse2-isa.md "Vertex programs from the compiler"
 * finds: o0-o3, then each varying in order; point size o6 with no varying,
 * o10 after one vec4). Each component goes over with `or o<n>, x, #0`, the
 * move the hardware's vertex task runs (sgx544-a31.md "TA bring-up").
 */
static void
s2_vertex_output(struct s2_ctx *s, nir_intrinsic_instr *in)
{
   struct sgx_ctx *c = s->c;
   unsigned slot = nir_intrinsic_io_semantics(in).location;
   unsigned comp0 = nir_intrinsic_component(in);
   unsigned wm = nir_intrinsic_write_mask(in) << comp0;
   nir_legacy_src ls = nir_legacy_chase_src(&in->src[0]);

   if (in->src[0].ssa->bit_size != 32) {
      sgx_fail(c, "USSE2: a %u-bit vertex output", in->src[0].ssa->bit_size);
      return;
   }
   if (slot == VARYING_SLOT_CLIP_DIST0 || slot == VARYING_SLOT_CLIP_DIST1) {
      sgx_fail(c, "USSE2: user clip distances (no clip-plane form is known)");
      return;
   }
   if (slot == VARYING_SLOT_PSIZ) {
      int r = c->out_reg[VARYING_SLOT_PSIZ * S2_VEC4];
      if (r < 0)
         return;
      struct s2_ref x = s2_src_comp(s, &ls, 0);
      if (x.file == S2_K) {
         s2_limm(s, s2_ref(S2_O, r),
                 uif(x.n) > uif(S2_POINT_SIZE_MAX_BITS) ? S2_POINT_SIZE_MAX_BITS : x.n);
         return;
      }
      struct s2_dst d = {.vreg = s2_new_vreg(s, 1), .base = 0, .mask = BIT(0)};
      struct s2_ref a[S2_LANES] = {x}, b[S2_LANES] = {s2_ref(S2_K, S2_POINT_SIZE_MAX_BITS)};
      s2_falu_pair(s, SGX2_ISA_OPC_FMIN, &d, 0, BIT(0), a, b, true);
      s2_copy(s, s2_ref(S2_O, r), s2_vref(d.vreg, 0));
      return;
   }
   if (s2_vertex_output_direct(s, in, &ls, slot, comp0, wm))
      return;
   for (unsigned k = 0; k < S2_VEC4; k++) {
      unsigned at = slot * S2_VEC4 + k;
      if (!(wm & BIT(k)) || at >= ARRAY_SIZE(c->out_reg) || c->out_reg[at] < 0)
         continue;
      /* a split varying's halves, each a float (sgx_nir.c int_varying_halves, with the native
       * integers): the high one goes to the second row's register */
      const bool high = nir_intrinsic_io_semantics(in).high_16bits;
      if (c->out_hi[at] >= 0 && !c->opts->native_integers) {
         sgx_fail(c, "USSE2: a split varying (two 16-bit halves) needs the native integers");
         return;
      }
      s2_copy(s, s2_ref(S2_O, high ? c->out_hi[at] : c->out_reg[at]),
              s2_src_comp(s, &ls, k - comp0));
   }
}

static void s2_test_p(struct s2_ctx *s, unsigned pdst, enum sgx2_isa_test_cond cond,
                      struct s2_ref a, struct s2_ref b);

/*
 * discard_keeps_tile: the condition (1.0 or ~0, else 0) as a mask over the whole word, written to a pa
 * after the color (s2_late_discard) and read by the blend epilogue (s2_emit_blend). The pa is
 * settled in s2_finish; until then it is one no other word names.
 */
#define S2_TILE_MASK_TRUE_SHIFT 2u /* 1.0's highest set bit, 29, and ~0's to the sign */
#define S2_TILE_MASK_SIGN_SHIFT 31u
static unsigned s2_pixel_pa_regs(struct s2_ctx *s);

static void
s2_emit_tile_mask(struct s2_ctx *s, nir_intrinsic_instr *in, bool cond)
{
   const struct s2_ref d = s2_ref(S2_PA, s2_pixel_pa_regs(s));

   if (cond) {
      nir_legacy_src ls = nir_legacy_chase_src(&in->src[0]);
      struct s2_ref top = s2_vref(s2_new_vreg(s, 1), 0);
      struct s2_ins *i;

      s2_bitwise(s, SGX2_ISA_OPC_SHL, top, s2_src_comp(s, &ls, 0),
                 s2_ref(S2_K, S2_TILE_MASK_TRUE_SHIFT), false);
      i = s2_add(s, SGX2_ISA_OPC_ASR);
      i->dst = d;
      i->src[1] = top;
      i->src[2] = s2_ref(S2_IMM, S2_TILE_MASK_SIGN_SHIFT);
   } else {
      s2_limm(s, d, ~0u);
   }
   s->tile_mask = list_last_entry(&s->ins, struct s2_ins, link);
}

/*
 * A discard: the stock compiler's form, a test writing the keep predicate p1 (the
 * inverted condition) and a nop at the feedback point (usse2-isa.md "discard").
 * s2_finish puts the kill, (p1) atst8 pa0, pa0 [end], before that nop and splits the
 * program into two phases there, as the stock driver does on the SGX544: the atst8's end
 * ends phase 0, a false p1 kills the pixel, and phase 1 (after the nop, which never runs)
 * is the rest. One discard, in the program's last block (merge_discards makes it so);
 * SGX_COMPILER_DEBUG=nodiscard refuses every discard.
 */
static void
s2_emit_discard(struct s2_ctx *s, nir_intrinsic_instr *in)
{
   struct sgx_ctx *c = s->c;
   bool cond = in->intrinsic == nir_intrinsic_terminate_if ||
               in->intrinsic == nir_intrinsic_demote_if;

   if (!s->discard_on) {
      sgx_fail(c, "USSE2: discard (refused: nodiscard, the option or SGX_COMPILER_DEBUG)");
      return;
   }
   /* (sgx_nir.c, merge_discards: one, after every branch and loop) */
   if (in->instr.block != nir_impl_last_block(nir_shader_get_entrypoint(c->nir)) ||
       s->n_discards != 1 || c->stage != MESA_SHADER_FRAGMENT) {
      sgx_fail(c, "USSE2: discard: only one discard, past the branches and loops of a "
                  "fragment program, is supported");
      return;
   }
   if (s2_discard_keeps_tile(s)) {
      s2_emit_tile_mask(s, in, cond);
      return;
   }
   /* LOUD STUB: with the blend epilogue the draw is not punch-through (the SGX545 takes pass
    * type 2 there); the SGX544's form was not observed */
   if (c->opts->blend.enable) {
      sgx_fail(c, "USSE2: discard with blending: its pass type is not known on the SGX544");
      return;
   }
   if (cond) {
      nir_legacy_src ls = nir_legacy_chase_src(&in->src[0]);
      nir_alu_instr *cmp = ls.is_ssa ? nir_def_as_alu_or_null(ls.ssa) : NULL;
      enum sgx2_isa_test_cond keep;

      if (cmp && s2_cmp_only_for_discard(s, cmp)) {
         /* the keep predicate is the comparison's inverse */
         switch (cmp->op) {
         case nir_op_slt:
            keep = SGX2_ISA_TEST_COND_GE;
            break;
         case nir_op_sge:
            keep = SGX2_ISA_TEST_COND_LT;
            break;
         case nir_op_seq:
            keep = SGX2_ISA_TEST_COND_NE;
            break;
         case nir_op_sne:
            keep = SGX2_ISA_TEST_COND_EQ;
            break;
         default:
            UNREACHABLE("not a comparison s2_cmp_cond takes");
         }
         s2_test_p(s, S2_TEST_PDST_VAL_P1, keep, s2_alu_src(s, cmp, 0, 0),
                   s2_alu_src(s, cmp, 1, 0));
      } else {
         /* a 1.0 / 0.0 (or 0 / ~0) condition: keep when it is zero */
         s2_test_p(s, S2_TEST_PDST_VAL_P1, SGX2_ISA_TEST_COND_EQ,
                   s2_src_comp(s, &ls, 0), s2_ref(S2_K, S2_F32_ZERO_BITS));
      }
   } else {
      /* always discard: keep is false (1.0 - 1.0 is zero, not nonzero) */
      s2_test_p(s, S2_TEST_PDST_VAL_P1, SGX2_ISA_TEST_COND_NE,
                s2_ref(S2_K, S2_F32_ONE_BITS), s2_ref(S2_K, S2_F32_ONE_BITS));
   }
   s->discards = true;
   /* (a depth write's keep test comes before the color, its feedback nop after: s2_emit_depth) */
   if (s->depth_ins)
      return;
   struct s2_ins *nop = s2_add(s, SGX2_ISA_OPC_NOP);
   nop->feedback = true;
   /* phase 1 runs after the kill: a dependent read's channel conversion cached in a
    * temporary before it must be recomputed from pa (which survives the phase change),
    * not read from a temporary phase 0 wrote; the same for a copied constant or input */
   memset(s->dep_conv, -1, sizeof(s->dep_conv));
   s2_copy_flush(s);
}

/*
 * gl_FrontFacing: bit 0 of special register g16 (usse2-isa.md "gl_FrontFacing: special register
 * g16, bit 0"; the stock compiler tests it with test.and.ne). Here the bit becomes the program's
 * boolean: shifted to the sign and spread over the word (0 or ~0), and on the float path anded
 * with 1.0. The bit is the triangle's winding, so the draw's front winding decides its sense
 * (sgx_compile_options.front_face_invert).
 */
static void
s2_emit_front_face(struct s2_ctx *s, struct s2_val *v)
{
   struct s2_ref t = s2_vref(s2_new_vreg(s, 1), 0), m = s2_vref(s2_new_vreg(s, 1), 0);
   struct s2_ins *i = s2_add(s, SGX2_ISA_OPC_SHL);

   i->dst = t;
   i->src[1] = s2_ref(S2_G, S2_G_FACING);
   i->src[2] = s2_ref(S2_IMM, S2_FACING_TO_SIGN_SHIFT);
   i = s2_add(s, SGX2_ISA_OPC_ASR);
   i->dst = m;
   i->src[1] = t;
   i->src[2] = s2_ref(S2_IMM, S2_FACING_TO_SIGN_SHIFT);
   if (s->c->opts->front_face_invert) {
      struct s2_ref f = s2_vref(s2_new_vreg(s, 1), 0);

      s2_bitwise(s, SGX2_ISA_OPC_XOR, f, m, s2_limm_reg(s, S2_FACING_ALL_BITS), false);
      m = f;
   }
   if (!s->c->opts->native_integers) {
      struct s2_ref f = s2_vref(s2_new_vreg(s, 1), 0);

      s2_bitwise(s, SGX2_ISA_OPC_AND, f, m, s2_limm_reg(s, S2_F32_ONE_BITS), false);
      m = f;
   }
   v->kind = S2_VAL_V;
   v->n = m.n;
   v->comp = m.comp;
}

/* whether the last derivative's source copy (s->deriv_copy) holds x's lanes and nothing was selected
 * since it (no instruction, label or branch: s2_copy_flush clears it), so its source is unchanged */
static bool
s2_deriv_copy_follows(struct s2_ctx *s, const struct s2_ref x[S2_LANES])
{
   if (sgx_debug(s->c, SGX_DBG_NO_PAIR_REUSE) || (s->lean & S2_LEAN_NO_REUSE_FLAG) || !s->deriv_copy_end ||
       s->deriv_copy_end != s->n_ins)
      return false;
   for (unsigned l = 0; l < S2_LANES; l++)
      if (x[l].file != S2_NONE &&
          (s->deriv_copy.r[l].file == S2_NONE || !s2_ref_equal(&s->deriv_copy.r[l], &x[l])))
         return false;
   s->lean_matters |= S2_LEAN_NO_REUSE_FLAG;
   return true;
}

/*
 * dFdx and dFdy: class 0x01's sub-ops 3 and 4 with the value in both sources (sgx544-a31.md: exact on
 * a gradient, positive rightwards and downwards). What makes the value runs on the uncovered pixels of
 * the 2 x 2 too (s2_mark_helpers)
 */
static void
s2_emit_derivative(struct s2_ctx *s, nir_intrinsic_instr *in, struct s2_val *v, bool y)
{
   const unsigned n = in->def.num_components;
   nir_legacy_src ls = nir_legacy_chase_src(&in->src[0]);

   if (in->def.bit_size != 32) {
      sgx_fail(s->c, "USSE2: a %u-bit derivative (no F16 forms yet)", in->def.bit_size);
      return;
   }
   const struct s2_dst d = {
      .vreg = s2_new_vreg(s, ALIGN_POT(n, S2_LANES)),
      .mask = BITFIELD_MASK(n),
   };

   for (unsigned g = 0; g < DIV_ROUND_UP(n, S2_LANES); g++) {
      const unsigned lanes = s2_group_lanes(d.mask, g);
      struct s2_ref a[S2_LANES], b[S2_LANES], x[S2_LANES];

      /* the source's copy, or one an earlier read of the same lanes made (a dFdx beside its dFdy,
       * an LOD's pair: SGX_COMPILER_DEBUG=nopairreuse copies each time). Whichever instruction
       * wrote it runs on the helper pixels too (s2_mark_helpers) */
      for (unsigned l = 0; l < S2_LANES; l++)
         x[l] = lanes & BIT(l) ? s2_src_comp(s, &ls, S2_LANES * g + l) : (struct s2_ref){0};
      const struct s2_copy_cache *e = s2_copy_find(s, x, false, true);

      /* or the derivative just before's, nothing between, when the cache keeps no copy of the
       * source (an iterated register a dependent read may write later): a dFdx and its dFdy of a
       * varying */
      if (!e && s2_deriv_copy_follows(s, x))
         e = &s->deriv_copy;
      const unsigned t = e ? e->vreg : s2_new_vreg(s, S2_LANES);

      for (unsigned l = 0; l < S2_LANES; l++) {
         a[l] = b[l] = s2_vref(t, lanes & BIT(l) ? l : 0);
         if (!e && (lanes & BIT(l)))
            s2_copy(s, a[l], x[l]);
      }
      if (!e)
         s2_copy_add(s, x, false, t);
      s2_falu_pair(s, y ? SGX2_ISA_OPC_FDSY : SGX2_ISA_OPC_FDSX, &d, S2_LANES * g, lanes, a, b, false);
      s->deriv_copy = (struct s2_copy_cache){.r = {x[0], x[1]}, .vreg = t};
      s->deriv_copy_end = s->n_ins;
   }
   v->kind = S2_VAL_V;
   v->n = d.vreg;
   v->comp = 0;
}

/* ld/st's mode and size fields (usse2-isa.md "Loads, stores and fences") */
#define S2_LDST_AM_VAL_ABSOLUTE  0u       /* a: the address as given */
#define S2_LDST_AM_VAL_LOCAL     1u       /* l: per-instance scratch on the SGX545; on the SGX544 the
                                             same address for every instance (A2g) */
#define S2_LDST_SIZE_VAL_DWORD   0u
#define S2_LDST_SIZE_VAL_HALF    1u       /* a halfword: a store writes only its two bytes (ISA.md, the
                                             ld/st h4-5 size; [moe]: the offset in halfwords) */
#define S2_LDST_SIZE_VAL_BYTE    2u       /* a byte, the same way */
#define S2_NARROW_HALF_BITS      16u
#define S2_NARROW_BYTE_BITS      8u
#define S2_LDST_SIZE_VAL_QWORD   3u       /* a load of two dwords into a pair, its offset in bytes
                                             (usse2-isa.md "A load of two dwords") */
#define S2_SPILL_DRC             0u       /* phase 2: every reload on DRC 0, waited on at once */
#define S2_SPILL_RPT             1u       /* one dword a word: a repeat steps the base too */
#define S2_SPILL_OFFSET_MAX      127u     /* ld/st's 7-bit immediate offset, in dwords */
#define S2_SPILL_DWORD_BYTES     4u
/* the lock of the GPU's eight (SGX2_ISA_LOCKS) that the compiler's critical sections take */
#define S2_ATOMIC_LOCK           0u

/* a source's component in a register of its own, as a memory word's base and value take it */
static struct s2_ref
s2_mem_reg(struct s2_ctx *s, const nir_src *src, unsigned comp)
{
   const nir_legacy_src ls = nir_legacy_chase_src((nir_src *)src);
   const struct s2_ref r = s2_vref(s2_new_vreg(s, 1), 0);

   s2_copy(s, r, s2_src_comp(s, &ls, comp));
   return r;
}

/* a load or store of one dword at base + 4 x offset (with moe: usse2-isa.md "Loads and stores from
 * a pixel task"), the form a vertex task ran with too (SGX_VS_PROBE, 2026-12-20). Not in an
 * invalid instance: vertices run four at a time, and in the places a draw's last group leaves empty the
 * address is whatever the registers held; a capture of 369 vertices stopped the TA there */
static struct s2_ins *
s2_mem_word(struct s2_ctx *s, enum sgx2_isa_opc opc, struct s2_ref base, unsigned offset)
{
   struct s2_ins *i = s2_add(s, opc);

   i->in.am = S2_LDST_AM_VAL_ABSOLUTE;
   i->in.size = S2_LDST_SIZE_VAL_DWORD;
   i->in.rpt = S2_SPILL_RPT;
   i->in.moe = true;
   i->in.skipinv = true;
   i->src[0] = base;
   i->src[1] = s2_ref(S2_IMM, offset);
   return i;
}

/* whether v is a narrow store's constant: 8 or 16 bits, one */
static bool
s2_narrow_const(const nir_def *v)
{
   return (v->bit_size == S2_NARROW_HALF_BITS || v->bit_size == S2_NARROW_BYTE_BITS) && v->num_components == 1 &&
          nir_def_instr((nir_def *)v)->type == nir_instr_type_load_const;
}

/* a store's 8 or 16 bits: the u2u8 / u2u16 of a 32-bit value, which is the store's register (the
 * Vulkan driver's narrow storage, sgxv_narrow.c); NULL for another value */
static nir_alu_instr *
s2_narrow_value(const nir_def *v)
{
   nir_instr *p = nir_def_instr((nir_def *)v);

   if ((v->bit_size != S2_NARROW_HALF_BITS && v->bit_size != S2_NARROW_BYTE_BITS) || v->num_components != 1 ||
       p->type != nir_instr_type_alu)
      return NULL;
   nir_alu_instr *a = nir_instr_as_alu(p);

   return (a->op == nir_op_u2u16 || a->op == nir_op_u2u8 || a->op == nir_op_i2i16 || a->op == nir_op_i2i8) &&
                nir_src_bit_size(a->src[0].src) == 32
             ? a
             : NULL;
}

/* whether every use of a narrowing to 8 or 16 bits is a narrow store's value: then it is no
 * instruction of its own */
static bool
s2_narrow_for_stores_def(const nir_def *d)
{
   if (!s2_narrow_value(d) && !s2_narrow_const(d))
      return false;
   nir_foreach_use_including_if (use, d) {
      if (nir_src_is_if(use))
         return false;
      nir_instr *u = nir_src_use_instr(use);

      if (u->type != nir_instr_type_intrinsic || nir_instr_as_intrinsic(u)->intrinsic != nir_intrinsic_store_global ||
          use != &nir_instr_as_intrinsic(u)->src[0])
         return false;
   }
   return true;
}

static bool
s2_narrow_for_stores(const nir_alu_instr *alu)
{
   return s2_narrow_for_stores_def(&alu->def);
}

/* global memory, 32-bit words. In a pixel program too (usse2-isa.md "Loads and stores from a pixel task"):
 * an uncovered pixel of a quad is an invalid instance, which the words skip (s2_mem_word) */
static bool
s2_mem_ok(struct s2_ctx *s, const nir_intrinsic_instr *in, unsigned bits, unsigned comps)
{
   if (bits == 32 && comps <= S2_VEC4)
      return true;
   if (in->intrinsic == nir_intrinsic_store_global &&
       (s2_narrow_value(in->src[0].ssa) || s2_narrow_const(in->src[0].ssa)))
      return true;
   sgx_fail(s->c, "USSE2: %s of %u x %u bits in this stage", nir_intrinsic_infos[in->intrinsic].name,
            comps, bits);
   return false;
}

static void
s2_emit_load_global(struct s2_ctx *s, nir_intrinsic_instr *in, struct s2_val *v)
{
   const unsigned n = in->def.num_components;
   const bool uniform_mem = sgx_is_uniform_mem(&in->instr);
   /* (a varying's record, sgx_nir_usse2.c mem_varying_access, whose address is good at an uncovered pixel
    * of a quad too: where a derivative needs the value there, s2_mark_helpers lets the loads run) */
   const bool any_pixel = uniform_mem && (nir_intrinsic_access(in) & ACCESS_CAN_SPECULATE);
   unsigned first = 0; /* dwords past the address */

   if (uniform_mem ? in->def.bit_size != 32 || n > S2_VEC4 : !s2_mem_ok(s, in, in->def.bit_size, n)) {
      if (uniform_mem)
         sgx_fail(s->c, "USSE2: a uniform array of %u-bit values in memory", in->def.bit_size);
      return;
   }
   if (uniform_mem)
      first = nir_src_as_uint(in->src[1]) / S2_SPILL_DWORD_BYTES;
   if (first + n - 1 > S2_SPILL_OFFSET_MAX) {
      sgx_fail(s->c, "USSE2: a load %u dwords past its address", first);
      return;
   }
   const nir_legacy_src from = nir_legacy_chase_src(&in->src[0]);
   struct s2_ref base = s2_src_comp(s, &from, 0);

   /* (an address several loads share is not copied for each) */
   if (!uniform_mem || base.file != S2_V || base.neg || base.abs)
      base = s2_mem_reg(s, &in->src[0], 0);

   v->kind = S2_VAL_V;
   v->n = s2_new_vreg(s, n);
   v->comp = 0;
   /* (a component nothing reads has no register of its own until the wait: another of these loads
    * could have it) */
   const nir_component_mask_t read = nir_def_components_read(&in->def);

   for (unsigned k = 0; k < n; k++) {
      /* two dwords a word where both are read and lie on eight bytes, as what is in memory for the
       * compiler's own loads does from the address on */
      const bool pair = uniform_mem && !sgx_debug2(s->c, SGX_DBG2_DWORD_LOADS) && !(k % S2_LANES) &&
                        !((first + k) % S2_LANES) && (read >> k & S2_PAIR_LANES_MASK) == S2_PAIR_LANES_MASK &&
                        (first + k) * S2_SPILL_DWORD_BYTES <= S2_SPILL_OFFSET_MAX;

      if (!(read & BIT(k)))
         continue;
      struct s2_ins *ld = s2_mem_word(s, SGX2_ISA_OPC_LD, base,
                                      pair ? (first + k) * S2_SPILL_DWORD_BYTES : first + k);

      if (pair)
         ld->in.size = S2_LDST_SIZE_VAL_QWORD;
      ld->in.drc = S2_SPILL_DRC;
      ld->src[2] = s2_ref(S2_IMM, 0); /* no range: the assembler's unused source */
      /* (memory another task writes under a lock: the load skips the nearer cache, h1, or it may see
       * what was there before the last store; usse2-isa.md "lock and release") */
      ld->in.f2_2 = !uniform_mem && (nir_intrinsic_access(in) & ACCESS_COHERENT);
      ld->dst = s2_vref(v->n, k);
      k += pair;
   }
   /* (membatch, and a varying's three records: one wait for a run of them) */
   if (uniform_mem && (any_pixel || sgx_debug2(s->c, SGX_DBG2_MEM_BATCH)) &&
       sgx_is_uniform_mem(nir_instr_next(&in->instr)))
      return;
   /* (the wait orders what reads the registers after the loads: s2_sched's fences) */
   struct s2_ins *w = s2_add(s, SGX2_ISA_OPC_WDF);

   w->in.drc = S2_SPILL_DRC;
   w->in.skipinv = !any_pixel;
}

static void
s2_emit_store_global(struct s2_ctx *s, nir_intrinsic_instr *in)
{
   const unsigned n = in->src[0].ssa->num_components;

   if (!s2_mem_ok(s, in, in->src[0].ssa->bit_size, n))
      return;
   const unsigned first = in->intrinsic == nir_intrinsic_store_global_offset
                             ? nir_intrinsic_base(in) / S2_SPILL_DWORD_BYTES
                             : 0;
   if (first + n - 1 > S2_SPILL_OFFSET_MAX) {
      sgx_fail(s->c, "USSE2: a store %u dwords past its address", first);
      return;
   }
   const nir_legacy_src to = nir_legacy_chase_src(&in->src[1]);
   struct s2_ref base = s2_src_comp(s, &to, 0);

   /* (an address several stores share is not copied for each) */
   if (in->intrinsic != nir_intrinsic_store_global_offset || base.file != S2_V || base.neg || base.abs)
      base = s2_mem_reg(s, &in->src[1], 0);

   const bool coherent = nir_intrinsic_access(in) & ACCESS_COHERENT;
   const nir_alu_instr *narrow = s2_narrow_value(in->src[0].ssa);

   if (narrow || s2_narrow_const(in->src[0].ssa)) {
      /* a byte or a halfword at the address itself ([moe] #0), from the 32-bit register's low bits */
      const struct s2_ref value = s2_vref(s2_new_vreg(s, 1), 0);

      if (narrow) {
         const nir_legacy_src from = nir_legacy_chase_src(&narrow->src[0].src);

         s2_copy(s, value, s2_src_comp(s, &from, narrow->src[0].swizzle[0]));
      } else {
         s2_limm(s, value, (uint32_t)nir_src_as_uint(in->src[0]));
      }
      struct s2_ins *st = s2_mem_word(s, SGX2_ISA_OPC_ST, base, 0);

      st->in.size = in->src[0].ssa->bit_size == S2_NARROW_HALF_BITS ? S2_LDST_SIZE_VAL_HALF : S2_LDST_SIZE_VAL_BYTE;
      st->src[2] = value;
      st->in.f2_2 = coherent;
      if (first || coherent)
         sgx_fail(s->c, "USSE2: a narrow store with an offset or coherent");
      return;
   }
   for (unsigned k = 0; k < n; k++) {
      if (!(nir_intrinsic_write_mask(in) & BIT(k)))
         continue;
      const struct s2_ref value = s2_mem_reg(s, &in->src[0], k);
      struct s2_ins *st = s2_mem_word(s, SGX2_ISA_OPC_ST, base, first + k);

      st->src[2] = value;
      st->in.f2_2 = coherent;
   }
   /* a coherent store (a locked atomic's, sgxv_compute.c) is done before what follows it, the release:
    * the wait is for loads, so the word is read back (h1) after the store and waited for; with the wait
    * alone about one increment in 65536 was lost on the A31 (newops run) */
   if (coherent) {
      struct s2_ins *ld = s2_mem_word(s, SGX2_ISA_OPC_LD, base, first);

      ld->in.drc = S2_SPILL_DRC;
      ld->in.f2_2 = true;
      ld->src[2] = s2_ref(S2_IMM, 0);
      ld->dst = s2_vref(s2_new_vreg(s, 1), 0);
      struct s2_ins *w = s2_add(s, SGX2_ISA_OPC_WDF);

      w->in.drc = S2_SPILL_DRC;
   }
}

static void
s2_emit_intrinsic(struct s2_ctx *s, nir_intrinsic_instr *in)
{
   struct sgx_ctx *c = s->c;
   struct s2_val *v = nir_intrinsic_infos[in->intrinsic].has_dest
                         ? &s->vals[in->def.index]
                         : NULL;

   switch (in->intrinsic) {
   case nir_intrinsic_decl_reg: {
      if (nir_intrinsic_bit_size(in) != 32) {
         sgx_fail(c, "USSE2: a %u-bit register (no F16 forms yet)",
                  nir_intrinsic_bit_size(in));
         return;
      }
      unsigned n = nir_intrinsic_num_components(in) *
                   MAX2(nir_intrinsic_num_array_elems(in), 1);
      if (nir_intrinsic_num_array_elems(in))
         n = nir_intrinsic_num_array_elems(in) * S2_VEC4;
      v->kind = S2_VAL_V;
      v->n = s2_new_vreg(s, n);
      v->comp = 0;
      return;
   }
   case nir_intrinsic_load_reg:
      return; /* chased by its users */
   case nir_intrinsic_store_reg: {
      nir_def *val = in->src[0].ssa;
      nir_instr *p = nir_def_instr(val);
      /* an ALU instruction wrote the register itself */
      if (p->type == nir_instr_type_alu &&
          !nir_legacy_chase_alu_dest(val).dest.is_ssa)
         return;
      struct s2_val *r = &s->vals[in->src[1].ssa->index];
      nir_legacy_src ls = nir_legacy_chase_src(&in->src[0]);
      unsigned wm = nir_intrinsic_write_mask(in);
      unsigned base = nir_intrinsic_base(in) * S2_VEC4;
      for (unsigned k = 0; k < S2_VEC4; k++)
         if (wm & BIT(k))
            s2_copy(s, s2_vref(r->n, base + k), s2_src_comp(s, &ls, k));
      return;
   }
   case nir_intrinsic_load_barycentric_pixel:
   case nir_intrinsic_load_barycentric_centroid:
      /* the PDS iterates: nothing for the program to read */
      v->kind = S2_VAL_K;
      return;
   case nir_intrinsic_load_input:
   case nir_intrinsic_load_interpolated_input: {
      nir_src *off = &in->src[in->intrinsic == nir_intrinsic_load_input ? 0 : 1];
      if (!nir_src_is_const(*off)) {
         sgx_fail(c, "USSE2: an indirect input load");
         return;
      }
      uint32_t o = nir_src_as_uint(*off);
      unsigned slot = nir_intrinsic_io_semantics(in).location +
                      (o >= 0x10000 ? (uint32_t)uif(o) : o);
      unsigned at = slot * S2_VEC4 + nir_intrinsic_component(in);
      /* a split varying's halves (sgx_nir.c int_varying_halves, with the native integers): the
       * high one is in the second row's registers */
      const int *regs = nir_intrinsic_io_semantics(in).high_16bits ? c->in_hi : c->in_reg;
      const bool halves = c->opts->native_integers;
      int r = at < ARRAY_SIZE(c->in_reg) ? regs[at] : -1;
      /* (a component nothing reads may have no register: the layout trims a varying to its last
       * read component, sgx_program.c assign_varyings_pass) */
      const nir_component_mask_t read = nir_def_components_read(&in->def);
      for (unsigned j = 1; j < in->def.num_components; j++)
         if (r >= 0 && (read & BITFIELD_BIT(j)) && (at + j >= ARRAY_SIZE(c->in_reg) ||
                        regs[at + j] != r + (int)j))
            r = -1;
      if (r >= 0 && (r & SGX_IN_HALF) && !(r & SGX_IN_U8) && c->in_hi[at] < 0) {
         /* an F16 iteration (mediump), read channel by channel as F32; run only beside a sample
          * (s2_finish says otherwise) */
         v->kind = S2_VAL_F16;
         v->n = r & ~SGX_IN_HALF;
         return;
      }
      if (r < 0 || (r & (SGX_IN_HALF | SGX_IN_U8)) || (c->in_hi[at] >= 0 && !halves)) {
         sgx_fail(c, "USSE2: input %u.%u: only f32 varyings are iterated so far",
                  slot, nir_intrinsic_component(in));
         return;
      }
      /* iterated by the PDS into pa, in the iteration list's order */
      v->kind = S2_VAL_PA;
      v->n = r;
      return;
   }
   case nir_intrinsic_store_output: {
      if (c->stage == MESA_SHADER_VERTEX) {
         s2_vertex_output(s, in);
         return;
      }
      nir_io_semantics sem = nir_intrinsic_io_semantics(in);
      if (sem.location == FRAG_RESULT_DEPTH) {
         /* the depth: moved to its pa before the feedback point (s2_emit_depth) */
         nir_legacy_src ls = nir_legacy_chase_src(&in->src[0]);

         s->depth = s2_src_comp(s, &ls, 0);
         return;
      }
      if (sem.location != FRAG_RESULT_COLOR && sem.location != FRAG_RESULT_DATA0) {
         sgx_fail(c, "USSE2: fragment output %u (only the color, o0)", sem.location);
         return;
      }
      if (s->dep_raw_pa >= 0) {
         /* the raw-bits probe: the result register, as it is, is the color */
         s->dep_color_pa = s->dep_raw_pa;
         s->color_mask = SGX2_ISA_MOVE_WMASK_VAL_XYZW;
         return;
      }
      unsigned wm = nir_intrinsic_write_mask(in) << nir_intrinsic_component(in);
      nir_legacy_src ls = nir_legacy_chase_src(&in->src[0]);
      if (s->c->opts->rt_packed & 1) {
         /* the driver packed the word for its target (pack_int_outputs): it is the color */
         if ((wm & S2_COLOR_WORD_WMASK) && !nir_intrinsic_component(in)) {
            s->color[0] = s2_src_comp(s, &ls, 0);
            s->color_mask = S2_COLOR_WORD_WMASK;
            s->color_word = true;
         }
         return;
      }
      if (ls.is_ssa && s->vals[ls.ssa->index].kind == S2_VAL_DEPTEXEL &&
          !s->dep_eager && !s->dep_f32[s->vals[ls.ssa->index].k[0]] &&
          wm == SGX2_ISA_MOVE_WMASK_VAL_XYZW && !nir_intrinsic_component(in) &&
          s->c->opts->tex_bgra >> s->vals[ls.ssa->index].comp & 1) {
         /* as a PDS texel: the packed bytes are the color's order, so they are moved to o0 */
         s->dep_color_pa = (int)s->vals[ls.ssa->index].n;
         s->dep_color_k_on = (int)ls.ssa->index == s->dep_color_k_def;
         s->color_mask = wm;
         return;
      }
      if (ls.is_ssa && s->vals[ls.ssa->index].kind == S2_VAL_TEXEL &&
          wm == SGX2_ISA_MOVE_WMASK_VAL_XYZW && !nir_intrinsic_component(in) &&
          s->samples[s->vals[ls.ssa->index].n].mode == S2_SMP_U8 &&
          s->c->opts->tex_bgra >> s->samples[s->vals[ls.ssa->index].n].unit & 1 &&
          s2_def_only_stores(ls.ssa)) {
         /* the whole texel of a unit that returns blue first as the color: its packed bytes
          * are already the color's order, so they are moved to o0 as they are. Any other
          * read (a unit in the other order, part of a texel) converts each channel to F32
          * and packs it like arithmetic does. Not when the program also reads the texel as
          * numbers: it then comes back as F16 pairs (texel_f16), even when that read is made
          * after the color (a late discard's test of its alpha moved the F16 pair as the
          * color: superopt3, c3-dc_tex) */
         s->texel_color = s->vals[ls.ssa->index].n;
         s->color_mask = wm;
         return;
      }
      if (ls.is_ssa && s->vals[ls.ssa->index].kind == S2_VAL_TEXEL_F16 &&
          wm == SGX2_ISA_MOVE_WMASK_VAL_XYZW && !nir_intrinsic_component(in)) {
         /* (s2_texel_f16_color) */
         const struct s2_val *v = &s->vals[ls.ssa->index];

         s->texel_f16_color = (int)v->n;
         for (unsigned k = 0; k < S2_VEC4; k++)
            s->texel_f16_ch[k] = v->k[k];
         s->texel_f16 = true;
         s->color_mask = wm;
         return;
      }
      if (ls.is_ssa && s->vals[ls.ssa->index].kind == S2_VAL_TEXEL && sgx_so(c, SGX_SO_PACK_F16_FLAG) &&
          wm == SGX2_ISA_MOVE_WMASK_VAL_XYZW && !nir_intrinsic_component(in) &&
          s->n_tex_instrs == 1 && s->samples[s->vals[ls.ssa->index].n].mode != S2_SMP_F32) {
         /* the texel of a unit in the other order (or beside a mediump varying) as the color: F16
          * pairs, one pack from its halves, not a conversion per channel */
         s->texel_f16_color = (int)s->vals[ls.ssa->index].n;
         for (unsigned k = 0; k < S2_VEC4; k++)
            s->texel_f16_ch[k] = k;
         s->texel_f16 = true;
         s->color_mask = wm;
         return;
      }
      if (ls.is_ssa && s->vals[ls.ssa->index].kind == S2_VAL_TEXEL_OPAQUE &&
          wm == SGX2_ISA_MOVE_WMASK_VAL_XYZW && !nir_intrinsic_component(in)) {
         /* the texel with its alpha byte set (s2_texel_alpha_one) */
         s->texel_color = s->vals[ls.ssa->index].n;
         s->texel_alpha_one = true;
         s->color_mask = wm;
         return;
      }
      for (unsigned k = 0; k < S2_VEC4; k++)
         if (wm & BIT(k))
            s->color[k] = s2_src_comp(s, &ls, k - nir_intrinsic_component(in));
      s->color_mask |= wm & SGX2_ISA_MOVE_WMASK_VAL_XYZW;
      return;
   }
   case nir_intrinsic_load_output: {
      /* the tile's color (sgx_program.c lower_srgb_blend544): in a blended draw's translucent
       * pass o0 holds the tile's B, G, R, A word until the epilogue, the program's color going
       * to pa0 meanwhile (s2_blend_reg). Its bytes as unorm floats, R, G, B, A, read once; or, of a
       * target whose word the program packs (rt_packed), the word as it is (lower_packed_output544) */
      nir_io_semantics sem = nir_intrinsic_io_semantics(in);

      if (c->stage == MESA_SHADER_FRAGMENT && c->opts->rt_packed & 1 && !c->opts->blend.enable &&
          (sem.location == FRAG_RESULT_COLOR || sem.location == FRAG_RESULT_DATA0) &&
          in->def.bit_size == 32 && in->def.num_components == 1) {
         /* the packed target's word as it is (the driver's own blend, whose draw is translucent):
          * o0 holds it until the program's word replaces it at the end */
         const unsigned n = s2_new_vreg(s, S2_LANES);

         s2_copy(s, s2_vref(n, 0), s2_ref(S2_O, S2_COLOR_O_REG));
         v->kind = S2_VAL_V;
         v->n = n;
         v->comp = 0;
         return;
      }
      if (c->stage != MESA_SHADER_FRAGMENT || !c->opts->blend.enable ||
          (sem.location != FRAG_RESULT_COLOR && sem.location != FRAG_RESULT_DATA0) ||
          in->def.bit_size != 32 || in->def.num_components != (c->opts->rt_packed & 1 ? 1 : S2_VEC4)) {
         sgx_fail(c, "USSE2: a load of an output other than the tile's color in a blended draw");
         return;
      }
      const unsigned word = s2_new_vreg(s, S2_LANES), n = s2_new_vreg(s, S2_VEC4);

      s2_copy(s, s2_vref(word, 0), s2_ref(S2_O, S2_COLOR_O_REG));
      if (c->opts->rt_packed & 1) {
         v->kind = S2_VAL_V;
         v->n = word;
         v->comp = 0;
         return;
      }
      for (unsigned k = 0; k < S2_VEC4; k++)
         s2_copy(s, s2_vref(n, k), s2_tile_u8_channel(s, s2_vref(word, 0), s2_bgr_channel[k]));
      v->kind = S2_VAL_V;
      v->n = n;
      v->comp = 0;
      return;
   }
   case nir_intrinsic_load_uniform: {
      if (in->def.bit_size != 32) {
         sgx_fail(c, "USSE2: a %u-bit uniform (no F16 forms yet)", in->def.bit_size);
         return;
      }
      if (!nir_src_is_const(in->src[0])) {
         /* an index register's form for sa is not known */
         sgx_fail(c, "USSE2: an indexed uniform array (no indexed SA read is "
                     "known yet)");
         return;
      }
      /* (nir_lower_int_to_float may have made the offset a float) */
      uint32_t off = nir_src_as_uint(in->src[0]);
      if (off >= S2_UNIFORM_FLOAT_OFFSET_MIN)
         off = (uint32_t)uif(off);
      v->kind = S2_VAL_U;
      v->n = nir_intrinsic_base(in) + off;
      return;
   }
   case nir_intrinsic_load_ubo:
      sgx_fail(c, "USSE2: a uniform block (no memory load in the backend yet)");
      return;
   case nir_intrinsic_load_global:
   case nir_intrinsic_load_global_constant:
   case nir_intrinsic_load_global_constant_offset:
      s2_emit_load_global(s, in, v);
      return;
   case nir_intrinsic_store_global:
   case nir_intrinsic_store_global_offset:
      s2_emit_store_global(s, in);
      return;
   case nir_intrinsic_begin_invocation_interlock:
   case nir_intrinsic_end_invocation_interlock: {
      /* a critical section over memory (the Vulkan driver's atomics, sgxv_compute.c): lock and release
       * #S2_ATOMIC_LOCK, held by the task, so by its four instances at once (usse2-isa.md "lock and
       * release") */
      struct s2_ins *i = s2_add(s, in->intrinsic == nir_intrinsic_begin_invocation_interlock ? SGX2_ISA_OPC_LOCK
                                                                                              : SGX2_ISA_OPC_RELEASE);

      i->in.n = S2_ATOMIC_LOCK;
      return;
   }
   case nir_intrinsic_load_front_face:
      s2_emit_front_face(s, v);
      return;
   case nir_intrinsic_ddx:
   case nir_intrinsic_ddx_fine:
   case nir_intrinsic_ddx_coarse:
      s2_emit_derivative(s, in, v, false);
      return;
   case nir_intrinsic_ddy:
   case nir_intrinsic_ddy_fine:
   case nir_intrinsic_ddy_coarse:
      s2_emit_derivative(s, in, v, true);
      return;
   case nir_intrinsic_terminate:
   case nir_intrinsic_terminate_if:
   case nir_intrinsic_demote:
   case nir_intrinsic_demote_if:
      /* (a program that writes depth tests its keep predicate beside the depth, after the
       * color: s2_emit_depth) */
      if ((s->c->late_kill || s2_discard_keeps_tile(s) || s->writes_depth) && s->discard_on &&
          !s->late_discard)
         s->late_discard = in;
      else
         s2_emit_discard(s, in);
      return;
   default:
      sgx_fail(c, "USSE2: no selection for intrinsic %s yet",
               nir_intrinsic_infos[in->intrinsic].name);
      return;
   }
}

/* ------------------------------------------------------------------------
 * control flow */

static unsigned
s2_new_label(struct s2_ctx *s)
{
   return s->n_labels++;
}

static void
s2_label(struct s2_ctx *s, unsigned l)
{
   s2_copy_flush(s);
   struct s2_ins *i = rzalloc(s->c, struct s2_ins);
   i->kind = S2_INS_LABEL;
   i->label = l;
   list_addtail(&i->link, &s->ins);
}

static void
s2_br(struct s2_ctx *s, unsigned l, enum sgx2_isa_pred3 pred)
{
   s2_copy_flush(s);
   struct s2_ins *i = rzalloc(s->c, struct s2_ins);
   i->kind = S2_INS_BR;
   i->label = l;
   i->in.opc = SGX2_ISA_OPC_BR;
   i->in.pred = pred;
   list_addtail(&i->link, &s->ins);
}

/* test.fsub.<cond> p<pdst>, a, b (the page, "Control flow on hardware": a test
 * writes its predicate and a predicate must be written before it is read) */
static void
s2_test_p(struct s2_ctx *s, unsigned pdst, enum sgx2_isa_test_cond cond,
          struct s2_ref a, struct s2_ref b)
{
   /* (the copies into r go before the test) */
   struct s2_ref ra = s2_lane0_r(s, a);
   struct s2_ref rb = s2_lane0_r(s, b);
   struct s2_ins *i = s2_add(s, SGX2_ISA_OPC_TEST);
   i->in.alu = SGX2_ISA_TEST_ALU_FSUB;
   i->in.tcond = cond;
   i->in.pdst = pdst;
   i->in.skipinv = true;
   i->in.h12_15 = S2_TEST_H12_15_VAL_LANE0;
   i->in.chan = S2_TEST_CHAN_VAL_LANE0;
   i->src[1] = ra;
   i->src[2] = rb;
}

static void
s2_test_p0(struct s2_ctx *s, enum sgx2_isa_test_cond cond, struct s2_ref a,
           struct s2_ref b)
{
   s2_test_p(s, S2_TEST_PDST_VAL_P0, cond, a, b);
}

/* an integer condition (0 / ~0) tested into p0: 1.0 / 0.0 through the
 * b2f32 mask, then test.fsub.ne against 0.0 (hardware-confirmed test
 * form; test.and.ne is corpus only and not known to write p0 on USSE2) */
static void
s2_test_p0_int(struct s2_ctx *s, struct s2_ref m)
{
   struct s2_ref f = s2_vref(s2_new_vreg(s, 1), 0);

   s2_bitwise(s, SGX2_ISA_OPC_AND, f, s2_int_src(s, m),
              s2_limm_reg(s, S2_F32_ONE_BITS), false);
   s2_test_p0(s, SGX2_ISA_TEST_COND_NE, f, s2_ref(S2_K, S2_F32_ZERO_BITS));
}

static void s2_emit_cf_list(struct s2_ctx *s, struct exec_list *list);

/* a cf list with nothing in it (NIR keeps one empty block) */
static bool
s2_list_empty(struct exec_list *list)
{
   if (exec_list_is_empty(list))
      return true;
   if (!exec_list_is_singular(list))
      return false;
   nir_cf_node *n = exec_node_data(nir_cf_node, exec_list_get_head(list), node);
   return n->type == nir_cf_node_block &&
          exec_list_is_empty(&nir_cf_node_as_block(n)->instr_list);
}

/* a list that is one block holding only a break or continue: which one, else
 * nir_jump_return (not one) */
static bool
s2_lone_jump(struct exec_list *list, nir_jump_type *type)
{
   if (exec_list_is_empty(list) || !exec_list_is_singular(list))
      return false;
   nir_cf_node *n = exec_node_data(nir_cf_node, exec_list_get_head(list), node);
   if (n->type != nir_cf_node_block)
      return false;
   nir_block *b = nir_cf_node_as_block(n);
   if (exec_list_is_empty(&b->instr_list) || !exec_list_is_singular(&b->instr_list))
      return false;
   nir_instr *i = nir_block_first_instr(b);
   if (i->type != nir_instr_type_jump)
      return false;
   *type = nir_instr_as_jump(i)->type;
   return *type == nir_jump_break || *type == nir_jump_continue;
}

/*
 * if: the condition tested into p0, then `(!p0) br` past the then-list
 * (and an unconditional br past the else-list after it). Branch targets
 * count instructions from the branch (the page, "Control flow on hardware").
 */
static void
s2_emit_if(struct s2_ctx *s, nir_if *nif)
{
   nir_legacy_src ls = nir_legacy_chase_src(&nif->condition);
   nir_alu_instr *cmp = ls.is_ssa ? nir_def_as_alu_or_null(ls.ssa) : NULL;
   enum sgx2_isa_test_cond cond;

   if (cmp && s2_cmp_only_for_ifs(s, cmp, false)) {
      s2_cmp_cond(cmp->op, &cond);
      s2_test_p0(s, cond, s2_alu_src(s, cmp, 0, 0), s2_alu_src(s, cmp, 1, 0));
   } else if (s->c->opts->native_integers) {
      /* an integer boolean: 0 / ~0, true when not zero */
      s2_test_p0_int(s, s2_src_comp(s, &ls, 0));
   } else {
      /* a 1.0 / 0.0 float: true when not zero */
      s2_test_p0(s, SGX2_ISA_TEST_COND_NE, s2_src_comp(s, &ls, 0),
                 s2_ref(S2_K, S2_F32_ZERO_BITS));
   }
   /*
    * `if (c) break;` and `if (c) continue;` (or the same on the else side)
    * are the compiler's own loop form: the test, then one predicated br to
    * the loop's exit or head (usse2-isa.md "Control flow from the compiler",
    * fbrk), not a branch over a second, unconditional one
    */
   nir_jump_type jt;
   if (s->loop_depth && S2_LOOP_DIRECT_EXIT) {
      bool then_jump = s2_lone_jump(&nif->then_list, &jt) &&
                       s2_list_empty(&nif->else_list);
      bool else_jump = !then_jump && s2_lone_jump(&nif->else_list, &jt) &&
                       s2_list_empty(&nif->then_list);
      if (then_jump || else_jump) {
         struct s2_loop *l = &s->loop_stack[s->loop_depth - 1];
         s2_br(s, jt == nir_jump_break ? l->exit : l->head,
               then_jump ? SGX2_ISA_PRED3_P0 : SGX2_ISA_PRED3_NP0);
         return;
      }
   }
   unsigned l_else = s2_new_label(s), l_end = s2_new_label(s);
   bool has_else = !exec_list_is_empty(&nif->else_list) &&
                   !(exec_list_is_singular(&nif->else_list) &&
                     exec_list_is_empty(&nir_if_first_else_block(nif)->instr_list));
   s2_br(s, l_else, SGX2_ISA_PRED3_NP0);
   s2_emit_cf_list(s, &nif->then_list);
   if (has_else)
      s2_br(s, l_end, SGX2_ISA_PRED3_NONE);
   s2_label(s, l_else);
   if (has_else) {
      s2_emit_cf_list(s, &nif->else_list);
      s2_label(s, l_end);
   }
}

/*
 * A texture read. Only the plain one the PDS performs is here: texture2D(s, v)
 * with a 2D sampler and a varying v as it is (sgx544-a31.md round 45: DOUTI,
 * DOUTT, and the texel packed U8 in the next pa register). Every other read
 * (a computed coordinate, a bias, a projection, a vertex read) is a dependent
 * one whose smp word is not confirmed (usse2-isa.md "0x1c: texture reads":
 * the mask field is raw, the state operand and the unit are the driver's),
 * so it fails here with that said.
 */
/*
 * A sample at a computed coordinate: a dependent read (S2_DEP_*). The coordinate is copied into a
 * pair of pa registers past the iterated ones, the unit's four texture words are loaded as
 * immediates into a register quad, and `smp.2d` reads from them, its texel coming back over the
 * coordinate's first register after the `wdf`. The words are the driver's, for the textures bound
 * to this draw (sgx_compile_options.dep_tex_words), so the program is made for them.
 */
/* whether a dependent read's texel is only the color, whole, of a unit whose packed bytes are
 * the color's order: its register is then moved to o0 as it is (the store_output case below),
 * so it stays packed U8 */
static bool
s2_dep_texel_is_color(const struct s2_ctx *s, nir_tex_instr *tex)
{
   if (s->dep_eager || !(s->c->opts->tex_bgra >> tex->texture_index & 1))
      return false;
   nir_foreach_use_including_if (src, &tex->def) {
      if (nir_src_is_if(src))
         return false;
      nir_instr *u = nir_src_use_instr(src);

      uint32_t kword, kmask;

      if (u->type == nir_instr_type_alu &&
          s2_dep_color_k_vec(s, nir_instr_as_alu(u), &tex->def, &kword, &kmask))
         continue;
      if (u->type != nir_instr_type_intrinsic)
         return false;
      nir_intrinsic_instr *in = nir_instr_as_intrinsic(u);

      if (in->intrinsic != nir_intrinsic_store_output || nir_intrinsic_component(in) ||
          nir_intrinsic_write_mask(in) != SGX2_ISA_MOVE_WMASK_VAL_XYZW)
         return false;
   }
   return true;
}

static unsigned s2_pds_merge_pa(const struct s2_ctx *s);

/* whether a dependent read takes a run of four temporaries for its coordinate (the run's first
 * pair) and its F32 texel (all four), as the stock compiler's reads do (usse2-isa.md "0x1c on
 * hardware: the coordinate and texel in temporaries"). Not for a cube, a bias or an lod (their
 * other operands are pa pairs past the coordinate), nor with a discard (its second phase reads
 * the texel again from where the read left it, and temporaries do not survive the kill), nor
 * under the probes that name the read's registers in pa */
static bool
s2_dep_temps_ok(const struct s2_ctx *s, bool f32, bool cube, unsigned lod_regs)
{
   const struct sgx_compile_options *o = s->c->opts;

   return f32 && !cube && !lod_regs && !s->n_discards &&
          (!s->dep_eager || sgx_so(s->c, SGX_SO_EAGER_TEMPS_FLAG)) &&
          s->c->stage == MESA_SHADER_FRAGMENT && !sgx_debug(s->c, SGX_DBG_NO_DEP_TEMPS) &&
          !o->dep_raw_on && !o->dep_texf32 && !o->dep_state_in_pa;
}

/* a < b (or a <= b, with le) of two floats, as 0 / ~0 */
static struct s2_ref
s2_flt_mask(struct s2_ctx *s, struct s2_ref a, struct s2_ref b, bool le)
{
   const struct s2_ref t = s2_vref(s2_new_vreg(s, 1), 0), d = s2_vref(s2_new_vreg(s, 1), 0);

   s2_testmask(s, SGX2_ISA_TEST_ALU_FSUB, le ? SGX2_ISA_TEST_COND_GE : SGX2_ISA_TEST_COND_LT, t,
               s2_lane0_r(s, le ? b : a), s2_lane0_r(s, le ? a : b));
   s2_mask_from_fbool(s, d, t);
   return d;
}

/* the state of the level a SGX_TEX_LEVEL_STATE read picks: T0, T1 and the address from the unit's */
static void
s2_level_state(struct s2_ctx *s, const nir_tex_instr *tex, struct s2_ref st[S2_DEP_T2_WORD + 1])
{
   const struct sgx_level_reads *r = &s->c->opts->level_reads[tex->texture_index];
   const bool reached = tex->backend_flags & SGX_TEX_LEVEL_FLOOR;
   const float from = !reached ? -0.5f : tex->backend_flags & SGX_TEX_LEVEL_NEXT ? -1.0f : 0.0f;
   nir_legacy_src ls =
      nir_legacy_chase_src(&tex->src[nir_tex_instr_src_index(tex, nir_tex_src_min_lod)].src);
   struct s2_ref lod = s2_vref(s2_new_vreg(s, S2_LANES), 0);

   s2_copy(s, lod, s2_src_comp(s, &ls, 0));
   st[S2_DEP_T0_WORD] = s2_limm_reg(s, r->t0_min);
   if (r->t0_mag != r->t0_min) {
      const struct s2_ref d = s2_vref(s2_new_vreg(s, 1), 0);
      const struct s2_ref limit = s2_limm_reg(s, fui(r->mag_half ? SGX_LEVEL_MAG_HALF : 0.0f));

      s2_select_mask(s, d, st[S2_DEP_T0_WORD], s2_limm_reg(s, r->t0_mag), s2_flt_mask(s, limit, lod, false));
      st[S2_DEP_T0_WORD] = d;
   }
   st[S2_DEP_T1_WORD] = s2_limm_reg(s, r->t1[0]);
   st[S2_DEP_T2_WORD] = s2_limm_reg(s, r->at[0]);
   /* level l from the LOD l + from on (past it, for the nearest) */
   for (unsigned l = 1; l < r->levels; l++) {
      const struct s2_ref mask = s2_flt_mask(s, s2_limm_reg(s, fui(l + from)), lod, reached);
      const struct s2_ref t1 = s2_vref(s2_new_vreg(s, 1), 0), at = s2_vref(s2_new_vreg(s, 1), 0);

      if (r->t1[l] != r->t1[l - 1]) {
         s2_select_mask(s, t1, s2_limm_reg(s, r->t1[l]), st[S2_DEP_T1_WORD], mask);
         st[S2_DEP_T1_WORD] = t1;
      }
      s2_select_mask(s, at, s2_limm_reg(s, r->at[l]), st[S2_DEP_T2_WORD], mask);
      st[S2_DEP_T2_WORD] = at;
   }
}

static void
s2_emit_dep_tex(struct s2_ctx *s, nir_tex_instr *tex, int ci)
{
   struct sgx_ctx *c = s->c;
   unsigned unit = tex->texture_index;

   if (s->n_samples && !s->pds_tex) {
      sgx_fail(c, "USSE2: a dependent read after a plain sample (a program's reads are all made "
                  "dependent when one is, and this one was not seen as one beforehand)");
      return;
   }
   if (s->n_dep == S2_DEP_READS_MAX) {
      sgx_fail(c, "USSE2: more than %u dependent reads", S2_DEP_READS_MAX);
      return;
   }
   /* with no words given at all the program is a trial, made again for the draw's textures
    * (the driver compiles at creation, before any texture is bound) */
   static const uint32_t no_words[SGX_DEP_TEX_WORDS];
   bool trial = !c->opts->dep_tex_words;

   if (unit >= SGX_DEP_TEX_UNITS || (!trial && !(c->opts->dep_tex_mask >> unit & 1))) {
      sgx_fail(c, "USSE2: a dependent read of texture unit %u, which has no texture words "
                  "(no texture or sampler is bound, or its format or size has none)", unit);
      return;
   }
   const uint32_t *words = trial ? no_words : c->opts->dep_tex_words[unit];
   /* a vertex program's read (usse2-isa.md "0x1c, texture reads in a vertex program"): always
    * the explicit-lod form, its coordinate, texel, lod and state in temporaries (the vertex pa
    * registers are the attributes the VDM fetches), the texel F32 */
   const bool vtx = c->stage == MESA_SHADER_VERTEX;
   /* the coordinate and the texel in pa0-pa1 when the varying that made it is all the pa there is
    * (hardware: the pa2 form is wrong on every pixel; sgx544-a31.md "dependent reads") */
   const bool cube = tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE;
   /* a cube's coordinate is three registers (and the texel over the first), the lod value a pair
    * after it: smp's second source (usse2-isa.md "The mode field"; probable, nothing has run) */
   const unsigned coord_regs = cube ? S2_DEP_CUBE_COORD_REGS : S2_DEP_COORD_REGS;
   const int lod_i = tex->op == nir_texop_txb ? nir_tex_instr_src_index(tex, nir_tex_src_bias)
                                              : tex->op == nir_texop_txl
                                                   ? nir_tex_instr_src_index(tex, nir_tex_src_lod) : -1;
   const unsigned lod_regs = lod_i >= 0 && !vtx ? S2_DEP_LOD_REGS : 0;
   /* a texel the program does arithmetic on comes back as F32, four registers from the
    * destination; a whole texel that is the color stays packed U8 (its bytes are moved to o0).
    * In a pixel program a cube of bytes stays packed; one of half floats has no packed return */
   const bool word = tex->backend_flags & SGX_TEX_WORD;

   if (word && (vtx || cube)) {
      sgx_fail(c, "USSE2: a texel read as its word in a vertex program or of a cube map");
      return;
   }
   const bool f32 = vtx || (c->opts->tex_float >> unit & 1) ||
                    (!cube && !word && !sgx_debug(c, SGX_DBG_NO_DEP_F32) && !c->opts->dep_raw_on &&
                            !c->opts->dep_texf32 && !c->opts->dep_smp_mask &&
                            !s2_dep_texel_is_color(s, tex));
   /* its state with T3's normalize bit: the floats 0-1 (s2_dep_unorm) */
   const bool unorm = f32 && s2_dep_unorm(s);
   const unsigned regs = MAX2(coord_regs + lod_regs, f32 ? S2_DEP_F32_REGS : 0);
   /* (the smp writes its texel over pa0, so only when no varying is read after it) */
   /* (a merged PDS sample: past its iterations and texel, s2_pds_merge_pa) */
   const unsigned pa_base = ALIGN_POT(s->pds_tex ? s2_pds_merge_pa(s) : c->n_pa_inputs, S2_DEP_COORD_REGS);
   const bool pa0 = c->opts->dep_pa0 && s->dep_pa0_ok && !s->n_dep && !cube && !lod_regs &&
                    !s->pds_tex && c->n_pa_inputs <= S2_DEP_COORD_REGS;
   /* an F32 read past the iterations: its coordinate and texel in a run of four temporaries
    * (s2_dep_temps_ok), not in pa, which would widen every task's window by four */
   const int tv = vtx || (!pa0 && s2_dep_temps_ok(s, f32, cube, lod_regs))
                     ? (int)s2_new_vreg(s, S2_DEP_F32_REGS)
                     : -1;
   /* a vertex read's lod: a pair of temporaries, the value in its first */
   const int lv = vtx ? (int)s2_new_vreg(s, S2_DEP_LOD_REGS) : -1;
   unsigned pa = pa0 ? 0 : MAX2(pa_base, s->dep_pa_next);
   /* past the window, a program whose texels are unpacked after their waits takes its pairs again
    * from the window's start: every earlier texel is in temporaries by now (s2_dep_f32_channel). depwrap:
    * a window of none, every read at its start */
   const unsigned window =
      c->stage == MESA_SHADER_FRAGMENT && sgx_debug2(c, SGX_DBG2_DEP_WRAP) ? 0 : S2_DEP_PA_WINDOW_REGS;

   if (s->dep_eager && pa && pa + regs > pa_base + window)
      pa = pa_base;
   if (tv >= 0) {
      s2_vreg(s, tv)->contig = true;
      s2_vreg(s, tv)->min_reg = c->opts->dep_temps_reg;
   } else {
      s->dep_pa_next = pa + regs;
      s->dep_pa_top = MAX2(s->dep_pa_top, s->dep_pa_next);
      s->pa_extra = MAX2(s->pa_extra, s->dep_pa_next);
   }
   /* where the coordinate goes and the texel comes back: the temporaries' run, or pa */
   const struct s2_ref run = tv >= 0 ? s2_vref((unsigned)tv, 0) : s2_ref(S2_PA, pa);
   /* the coordinate a pair of its own, which may go to dead pa (s2_place) as the stock compiler
    * writes it over the varying it is made from; the texel's run may then start over it at the
    * smp (s2_smp_over_coord). nopareuse: the run's first pair, as before */
   const int cv = tv >= 0 && !s2_no_pa_reuse(s) && (vtx || !sgx_debug2(c, SGX_DBG2_DEP_NO_PA_REUSE))
                     ? (int)s2_new_vreg(s, coord_regs)
                     : -1;
   /* its coordinate in the texel's bank: on the tablet jellyfish's caustics read took 1.85 ms
    * more a frame (3D, 2048x1536) with its coordinate over vWorld's dead pa and its texel in r0-r3
    * than with both in r, the words otherwise the same (a tablet A/B, 2026-12-19);
    * fs_dep's, both in pa, is the fastest form of its read. SGX_COMPILER_DEBUG2=depcoordpa: the
    * coordinate may go to dead pa all the same */
   if (cv >= 0 && !sgx_debug2(c, SGX_DBG2_DEP_COORD_PA))
      s2_vreg(s, cv)->no_pa_reuse = true;
   const struct s2_ref coord = cv >= 0 ? s2_vref((unsigned)cv, 0) : run;
   if (cv >= 0 && cube)
      s2_vreg(s, cv)->contig = true; /* the smp reads three registers in a row */
   nir_legacy_src ls = nir_legacy_chase_src(&tex->src[ci].src);

   unsigned var = c->opts->dep_variant;

   /* the pa0 form writes the coordinate over the varying it may come from: each register after
    * the last read of it (vec2(1.0, v) is written y first), a swap from temporaries */
   struct s2_ref from[S2_VEC4];
   bool up_clobbers = false, down_clobbers = false;
   for (unsigned k = 0; k < tex->coord_components && !c->opts->dep_coord_const; k++) {
      from[k] = s2_src_comp(s, &ls, k);
      if (coord.file == S2_PA && from[k].file == S2_PA && from[k].n >= pa &&
          from[k].n < pa + tex->coord_components) {
         up_clobbers |= from[k].n < pa + k;
         down_clobbers |= from[k].n > pa + k;
      }
   }
   if (up_clobbers && down_clobbers) {
      const unsigned t = s2_new_vreg(s, S2_VEC4);
      for (unsigned k = 0; k < tex->coord_components; k++) {
         s2_copy(s, s2_vref(t, k), from[k]);
         from[k] = s2_vref(t, k);
      }
      up_clobbers = false;
   }
   /* SGX_SO_COORD_REUSE_FLAG: the coordinate of the last read in this block made from the same
    * values (Weston's y_uv: the second plane's read at the first's coordinate) is still in that
    * read's pair: the read takes that pair, with no copy (the allocator keeps it to here) */
   bool so_reuse = false;
   struct s2_ref coord_at = coord;
   if (sgx_so(c, SGX_SO_COORD_REUSE_FLAG) && cv >= 0 && !vtx && !cube && !lod_regs &&
       !c->opts->dep_coord_const && !(var & SGX_DEP_VARIANT_NOSCHED) && s->so_coord_vreg >= 0 &&
       s->so_coord_block == tex->instr.block && s->so_coord_n == tex->coord_components &&
       !up_clobbers && !down_clobbers) {
      so_reuse = true;
      for (unsigned k = 0; k < tex->coord_components; k++)
         so_reuse &= s2_ref_equal(&from[k], &s->so_coord_from[k]) &&
                     (from[k].file != S2_V || s2_vreg(s, from[k].n)->ssa);
   }
   if (so_reuse) {
      coord_at = s2_vref((unsigned)s->so_coord_vreg, 0);
   } else if (cv >= 0 && !vtx && !cube && !lod_regs && !c->opts->dep_coord_const) {
      s->so_coord_vreg = cv;
      s->so_coord_n = tex->coord_components;
      s->so_coord_block = tex->instr.block;
      memcpy(s->so_coord_from, from, sizeof(from));
   }
   for (unsigned j = 0; j < tex->coord_components && !so_reuse; j++) {
      const unsigned k = up_clobbers ? tex->coord_components - 1 - j : j;
      struct s2_ref at = cv >= 0   ? s2_vref((unsigned)cv, k)
                         : tv >= 0 ? s2_vref((unsigned)tv, k)
                                   : s2_ref(S2_PA, pa + k);

      if (c->opts->dep_coord_const) {
         s2_limm(s, at, fui(c->opts->dep_coord_const_val[k]));
      } else {
         s2_copy(s, at, from[k]);
         list_last_entry(&s->ins, struct s2_ins, link)->dep_coord = true;
      }
      if (var & SGX_DEP_VARIANT_NOSCHED)
         list_last_entry(&s->ins, struct s2_ins, link)->in.nosched = true;
   }
   if (vtx) {
      s2_vreg(s, lv)->contig = true;
      if (lod_i >= 0) {
         nir_legacy_src lsrc = nir_legacy_chase_src(&tex->src[lod_i].src);

         /* (GLES 2.0's magnification up to 0.5 is the driver's, in an ES 2.0 context only:
          * sgx_program.c lower_es2_mag) */
         s2_copy(s, s2_vref((unsigned)lv, 0), s2_src_comp(s, &lsrc, 0));
      } else {
         s2_limm(s, s2_vref((unsigned)lv, 0), S2_VTX_TEX_LOD_ZERO_BITS);
      }
   } else if (lod_i >= 0) {
      /* the bias or lod value, in the pair after the coordinate: smp's second source */
      nir_legacy_src lsrc = nir_legacy_chase_src(&tex->src[lod_i].src);

      s2_copy(s, s2_ref(S2_PA, pa + coord_regs), s2_src_comp(s, &lsrc, 0));
   }
   if (var & SGX_DEP_VARIANT_PAD)
      for (unsigned k = 0; k < S2_DEP_PAD_NOPS; k++)
         s2_add(s, SGX2_ISA_OPC_NOP)->in.nosched = true;
   /* the state quad: temporaries (not below dep_state_reg), or a pa quad (a probe: the smp may
    * address a temporary absolutely, where a shared register is the stock form's) */
   /* a vertex read: temporaries (the sa form is the pixel secondary's, the pa form a probe) */
   /* a read whose state the program makes (an array's layer, a mipmap's level: T0 to T2 of it; T3
    * is the unit's) has it in temporaries, too */
   const int base_i = nir_tex_instr_src_index(tex, nir_tex_src_texture_handle);
   const bool by_level = tex->backend_flags & SGX_TEX_LEVEL_STATE;
   struct s2_ref level[S2_DEP_T2_WORD + 1];

   if (by_level && (!c->opts->level_reads || !c->opts->level_reads[unit].levels)) {
      sgx_fail(c, "USSE2: a read of one level of texture unit %u, whose levels are not known", unit);
      return;
   }
   if (by_level)
      s2_level_state(s, tex, level);
   const bool no_mip = tex->backend_flags & SGX_TEX_NO_MIP_LINEAR;
   bool state_sa = c->opts->dep_state_sa && !vtx && base_i < 0 && !by_level && !no_mip;
   const bool state_pa = c->opts->dep_state_in_pa && !vtx && base_i < 0 && !by_level && !no_mip;
   unsigned t = 0;
   struct s2_ref state;

   if (state_sa) {
      /* the state words are the draw's secondary program's, in sa: the smp reads them there
       * and no limm writes them (the confirmed stock form: smp.2d paN, paN, saK) */
      /* (sa also holds uniforms when they are not immediates: the quads would clash with them) */
      if (!c->opts->uniform_immediates) {
         sgx_fail(c, "USSE2: dependent-read state in sa needs uniforms as immediates (sa holds them otherwise)");
         return;
      }
      /* one quad per unit: a later read of the unit names the quad the first one took */
      unsigned q = 0;

      while (q < s->n_dep_quads && s->dep_read_unit[q] != unit)
         q++;
      if (q == s2_dep_quads_max(c)) {
         /* the secondary has no room for more: this unit's words are limms into temporaries, as a
          * vertex read's are */
         state_sa = false;
      } else if (q == s->n_dep_quads) {
         for (unsigned k = 0; k < S2_DEP_TEX_STATE_REGS; k++)
            s->dep_sa[S2_DEP_TEX_STATE_REGS * q + k] = words[k];
         s->dep_read_unit[q] = unit;
         s->n_dep_quads++;
         s->n_dep_sa = S2_DEP_TEX_STATE_REGS * s->n_dep_quads;
      }
      /* an F32 read's floats normalized (a packed read of the unit is unchanged by it) */
      if (unorm && state_sa)
         s->dep_sa[S2_DEP_TEX_STATE_REGS * q + S2_DEP_T3_WORD] |= S2_DEP_T3_UNORM_FLAG;
      state = s2_ref(S2_SA, c->opts->dep_state_sa_base + S2_DEP_TEX_STATE_REGS * q);
      s->dep_sa_base = c->opts->dep_state_sa_base;
   }
   if (state_sa) {
      /* placed above */
   } else if (state_pa) {
      state = s2_ref(S2_PA, c->opts->dep_state_pa);
      s->pa_extra = MAX2(s->pa_extra, c->opts->dep_state_pa + S2_DEP_TEX_STATE_REGS);
   } else {
      t = s2_new_vreg(s, S2_DEP_TEX_STATE_REGS);
      s2_vreg(s, t)->min_reg = c->opts->dep_state_reg;
      s2_vreg(s, t)->contig = true;
      state = s2_vref(t, 0);
   }
   for (unsigned k = 0; k < S2_DEP_TEX_STATE_REGS && !state_sa; k++) {
      if (by_level && k < S2_DEP_T2_WORD) {
         s2_copy(s, s2_vref(t, k), level[k]);
         continue;
      }
      if (by_level && k == S2_DEP_T2_WORD) {
         struct s2_ref base = s2_vref(t, k);

         if (base_i >= 0) {
            nir_legacy_src bs = nir_legacy_chase_src(&tex->src[base_i].src);

            base = s2_src_comp(s, &bs, k);
            s->dep_own_units |= BIT(unit);
         } else {
            /* (in the state's own register: no other value may stand for the address) */
            s2_limm(s, base, words[k]);
            list_last_entry(&s->ins, struct s2_ins, link)->tex_base = unit + 1;
         }
         s2_ima32(s, s2_vref(t, k), level[k], s2_limm_reg(s, S2_INT_ONE), base, false);
         continue;
      }
      if (base_i >= 0 && k <= S2_DEP_T2_WORD) {
         nir_legacy_src bs = nir_legacy_chase_src(&tex->src[base_i].src);

         s2_copy(s, s2_vref(t, k), s2_src_comp(s, &bs, k));
         if (k == S2_DEP_T2_WORD)
            s->dep_own_units |= BIT(unit);
         continue;
      }
      s2_limm(s, state_pa ? s2_ref(S2_PA, c->opts->dep_state_pa + k) : s2_vref(t, k),
              (words[k] & (no_mip && k == S2_DEP_T0_WORD ? ~SGX_T0_MIP_LINEAR_FLAG : ~0u)) |
                 (unorm && k == S2_DEP_T3_WORD ? S2_DEP_T3_UNORM_FLAG : 0));
      struct s2_ins *l = list_last_entry(&s->ins, struct s2_ins, link);

      l->in.nosched |= !!(var & SGX_DEP_VARIANT_NOSCHED);
      if (k == S2_DEP_T2_WORD)
         l->tex_base = unit + 1;
      if ((var & SGX_DEP_VARIANT_STATE_FIRST) && !c->state_late && base_i < 0) {
         c->state_first = true;
         /* the program's start: no temporary of the coordinate's arithmetic shares the quad */
         list_del(&l->link);
         list_add(&l->link, &s->ins);
      }
   }
   if (var & SGX_DEP_VARIANT_PAD)
      for (unsigned k = 0; k < S2_DEP_PAD_NOPS; k++)
         s2_add(s, SGX2_ISA_OPC_NOP)->in.nosched = true;
   /* the stock compiler's reads have no nop before the smp (sgx544-observed.md 3); smpnop: as
    * before */
   if (sgx_debug2(c, SGX_DBG2_SMP_NOP))
      s2_add(s, SGX2_ISA_OPC_NOP)->in.nosched = true;
   struct s2_ins *i = s2_add(s, SGX2_ISA_OPC_SMP);
   i->in.dim = cube ? S2_SMP_DIM_3D : S2_SMP_DIM_2D;
   i->dst = run;
   i->src[0] = coord_at;
   i->src[1] = state;
   i->src[2] = s2_ref(S2_IMM, 0); /* no lod or bias source */
   i->in.h12_15 = f32 ? S2_SMP_RETURN_F32 : c->opts->dep_smp_mask;
   if (vtx) {
      i->in.lod = S2_SMP_LOD_EXPLICIT;
      i->in.skipinv = true;
      i->src[2] = s2_vref((unsigned)lv, 0);
   } else if (lod_i >= 0) {
      i->in.lod = tex->op == nir_texop_txb ? S2_SMP_LOD_BIAS : S2_SMP_LOD_EXPLICIT;
      i->in.skipinv = tex->op == nir_texop_txl; /* h23: set for an explicit lod, clear for a bias */
      i->src[2] = s2_ref(S2_PA, pa + coord_regs);
   }
   struct s2_ins *w = s2_add(s, SGX2_ISA_OPC_WDF);
   if (c->opts->dep_raw_on)
      s->dep_raw_pa = (int)(pa + c->opts->dep_raw_k);
   if (c->opts->dep_raw_on)
      s->pa_extra = MAX2(s->pa_extra, pa + c->opts->dep_raw_k + 1);

   w->in.tex_f32 = c->opts->dep_texf32; /* a probe: the sample writes floats (usse2-isa.md "A sampled texel as a float") */
   if (c->opts->dep_texf32)
      s->pa_extra = MAX2(s->pa_extra, pa + S2_VEC4);
   /* (a probe: with the float write the four channels are the registers from pa, in the unit's order) */
   s->vals[tex->def.index].kind = c->opts->dep_texf32 ? S2_VAL_PA : S2_VAL_DEPTEXEL;
   s->vals[tex->def.index].n = pa;
   s->vals[tex->def.index].comp = unit;
   s->vals[tex->def.index].k[0] = s->n_dep;
   s->dep_f32[s->n_dep] = f32;
   s->dep_tex_vreg[s->n_dep] = tv;
   s->dep_f32_bytes[s->n_dep] = 0;
   s->dep_raw_words[s->n_dep] = c->opts->tex_raw_words >> unit & 1;
   if (f32) {
      nir_component_mask_t used = nir_def_components_read(&tex->def);

      for (unsigned k = 0; k < S2_VEC4; k++)
         if (used & BIT(k))
            s->dep_f32_bytes[s->n_dep] |= BIT(s2_dep_byte_of(s, unit, k));
   }
   s->dep_units |= BIT(unit);
   s->n_dep++;
   if (word) {
      /* the packed texel's register is the word. Its pair may be taken again in a program with more
       * reads than the window, which then keeps a copy */
      s->vals[tex->def.index].kind = S2_VAL_PA;
      if (s->dep_eager) {
         const unsigned v = s2_new_vreg(s, 1);

         s2_copy(s, s2_vref(v, 0), s2_pa(s, pa));
         s->vals[tex->def.index].kind = S2_VAL_V;
         s->vals[tex->def.index].n = v;
         s->vals[tex->def.index].comp = 0;
      }
      return;
   }
   /* a program with more reads than the window: the channels the shader reads are unpacked
    * here, in the read's own block, so a later read may take its pair again */
   if (s->dep_eager && s->vals[tex->def.index].kind == S2_VAL_DEPTEXEL) {
      nir_component_mask_t used = nir_def_components_read(&tex->def);

      for (unsigned k = 0; k < S2_VEC4; k++)
         if (used & BIT(k))
            s2_dep_texel_channel(s, &s->vals[tex->def.index], k);
   }
}

/* a 2D read's coordinate that is not a varying's first components, whole (a computed or partial one):
 * that read is dependent, and then every read is, since the PDS's samples and smp do not mix */
/* Two reads of which one is computed with, not only moved to the color: the PDS's second texel
 * comes back packed U8 (its F32 return is not known), and the move that would take its bytes is
 * wrong on the hardware (dEQP fbo.render.color.mix_*: garbage in blocks of 4 x 4). The smp returns
 * F32, so both are dependent reads. SGX_COMPILER_DEBUG2=nodeptwo leaves them to the PDS. */
/*
 * Whether a pixel program reads a cube map at a varying as it is. The PDS can sample one, but it
 * takes a wrong mip level in the 2 x 2 pixels a triangle's edge crosses (hardware 2026-12-20,
 * dEQP basic_texsubimage2d.*_cube); the smp, whose uncovered pixels have their coordinates
 * (s2_mark_helpers), is right, so such a read is made dependent, and the others beside it.
 */
bool
sgx2_reads_a_cube(const struct sgx_ctx *c, nir_function_impl *impl)
{
   if (c->stage != MESA_SHADER_FRAGMENT || sgx_debug2(c, SGX_DBG2_CUBE_PDS))
      return false;
   nir_foreach_block (blk, impl)
      nir_foreach_instr (instr, blk)
         if (instr->type == nir_instr_type_tex &&
             nir_instr_as_tex(instr)->sampler_dim == GLSL_SAMPLER_DIM_CUBE)
            return true;
   return false;
}

/* Whether a program gives a read its own texture state (nir_tex_src_texture_handle, a 2D array's
 * layer, or
 * SGX_TEX_LEVEL_STATE, a mipmap's level): smp's state operand takes it, and the PDS's samples, whose words are the draw's, do not */
bool
sgx2_reads_by_state(nir_function_impl *impl)
{
   nir_foreach_block (blk, impl)
      nir_foreach_instr (instr, blk)
         if (instr->type == nir_instr_type_tex &&
             sgx_tex_own_state(nir_instr_as_tex(instr)))
            return true;
   return false;
}

bool
sgx2_two_reads_in_arithmetic(const struct sgx_ctx *c, nir_function_impl *impl)
{
   unsigned n = 0;
   bool arith = false;

   if (c->stage != MESA_SHADER_FRAGMENT || sgx_debug2(c, SGX_DBG2_NO_DEP_TWO))
      return false;
   nir_foreach_block (blk, impl) {
      nir_foreach_instr (instr, blk) {
         if (instr->type != nir_instr_type_tex)
            continue;
         n++;
         nir_foreach_use_including_if (src, &nir_instr_as_tex(instr)->def) {
            nir_instr *use = nir_src_is_if(src) ? NULL : nir_src_use_instr(src);

            arith |= !use || use->type == nir_instr_type_alu;
         }
      }
   }
   return n > 1 && arith;
}

static bool
s2_any_computed_coord(nir_function_impl *impl)
{
   nir_foreach_block (blk, impl) {
      nir_foreach_instr (instr, blk) {
         if (instr->type != nir_instr_type_tex)
            continue;
         nir_tex_instr *tex = nir_instr_as_tex(instr);
         int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);

         if (ci >= 0 && (tex->op == nir_texop_txb || tex->op == nir_texop_txl))
            return true; /* a bias and an lod are smp reads */
         if (ci < 0 || tex->op != nir_texop_tex ||
             (tex->sampler_dim != GLSL_SAMPLER_DIM_2D && tex->sampler_dim != GLSL_SAMPLER_DIM_CUBE))
            continue;
         nir_instr *def = nir_def_instr(tex->src[ci].src.ssa);

         if (def->type != nir_instr_type_intrinsic ||
             (nir_instr_as_intrinsic(def)->intrinsic != nir_intrinsic_load_input &&
              nir_instr_as_intrinsic(def)->intrinsic != nir_intrinsic_load_interpolated_input) ||
             nir_intrinsic_component(nir_instr_as_intrinsic(def)))
            return true;
      }
   }
   return false;
}

/* the first pa register an input load reads (all its components consecutive, F32), or -1 */
static int
s2_input_pa(const struct sgx_ctx *c, const nir_intrinsic_instr *in)
{
   const nir_src *off = &in->src[in->intrinsic == nir_intrinsic_load_input ? 0 : 1];

   if (!nir_src_is_const(*off))
      return -1;
   uint32_t o = nir_src_as_uint(*off);
   unsigned slot = nir_intrinsic_io_semantics(in).location +
                   (o >= 0x10000 ? (uint32_t)uif(o) : o);
   unsigned at = slot * S2_VEC4 + nir_intrinsic_component(in);

   if (at + in->def.num_components > ARRAY_SIZE(c->in_reg))
      return -1;
   int r = c->in_reg[at];

   for (unsigned j = 0; j < in->def.num_components; j++)
      if (c->in_reg[at + j] != r + (int)j || c->in_hi[at + j] >= 0)
         return -1;
   return r < 0 || (r & (SGX_IN_HALF | SGX_IN_U8)) ? -1 : r;
}

static bool
s2_is_input_load(const nir_instr *instr)
{
   if (instr->type != nir_instr_type_intrinsic)
      return false;
   nir_intrinsic_op op = nir_instr_as_intrinsic(instr)->intrinsic;

   return op == nir_intrinsic_load_input || op == nir_intrinsic_load_interpolated_input;
}

/*
 * pds_sample_merge: pick the read the PDS samples in a program whose other reads are dependent
 * (or that iterates several other varyings): a texture2D(sampler2D, v) whose v is a vec2 set of
 * its own, loaded once and read by that sample alone, beside 1 to SGX2_PDS_MERGE_ITERS_MAX other
 * plain F32 iterations, in a program with no discard. The other iterations keep their list order
 * in pa without the coordinate's registers, and the texel (F32, four registers) follows them
 * (s2_sample_layout). lower_dep_wrap (sgx_nir.c) leaves the read it picks unclamped, the backend
 * picks it again (the same read: nothing between them changes what is tested here).
 */
/* the iteration a plain read's coordinate is, when the read is one the PDS can sample (a
 * texture2D(sampler2D, v) whose v is a plain F32 vec2 set loaded once and read by that sample
 * alone), else -1 */
static int
s2_pds_pick_coord(const struct sgx_ctx *c, nir_tex_instr *tex)
{
   int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   int coord = -1;

   if (tex->op != nir_texop_tex || tex->sampler_dim != GLSL_SAMPLER_DIM_2D ||
       tex->is_array || tex->is_shadow || ci < 0 || tex->num_srcs != 1 ||
       tex->coord_components != 2 || tex->def.num_components != S2_VEC4 ||
       tex->def.bit_size != 32)
      return -1;
   nir_instr *def = nir_def_instr(tex->src[ci].src.ssa);

   if (!s2_is_input_load(def) || !list_is_singular(&tex->src[ci].src.ssa->uses))
      return -1;
   int pa = s2_input_pa(c, nir_instr_as_intrinsic(def));

   for (unsigned k = 0; pa >= 0 && k < c->n_iters; k++) {
      const struct sgx_iter *it = &c->iters[k];

      if ((int)it->pa == pa && it->comps == 2 && !it->f16 && !it->flat &&
          !it->pointcoord && !it->color && !it->sample && !it->proj)
         coord = (int)k;
   }
   return coord;
}

/* whether some input load other than the reads' coordinates reads iteration k's registers */
static bool
s2_pds_coord_read_else(const struct sgx_ctx *c, nir_function_impl *impl, unsigned k,
                       nir_tex_instr *const *picks, unsigned n_picks)
{
   const struct sgx_iter *ci = &c->iters[k];

   nir_foreach_block (blk, impl) {
      nir_foreach_instr (instr, blk) {
         bool coord = false;

         if (!s2_is_input_load(instr))
            continue;
         for (unsigned p = 0; p < n_picks; p++)
            coord |= instr == nir_def_instr(
                                 picks[p]->src[nir_tex_instr_src_index(picks[p], nir_tex_src_coord)].src.ssa);
         if (coord)
            continue;
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
         int pa = s2_input_pa(c, in);

         if (pa < 0 || (pa < (int)(ci->pa + ci->comps) &&
                        pa + (int)in->def.num_components > (int)ci->pa))
            return true;
      }
   }
   return false;
}

/*
 * pds_sample_merge: pick the read the PDS samples in a program whose other reads are dependent
 * (or that iterates several other varyings): a texture2D(sampler2D, v) whose v is a vec2 set of
 * its own, loaded once and read by that sample alone, beside 1 to SGX2_PDS_MERGE_ITERS_MAX other
 * plain F32 iterations, in a program with no discard. The other iterations keep their list order
 * in pa without the coordinate's registers, and the texel (F32, four registers) follows them
 * (s2_sample_layout). lower_dep_wrap (sgx_nir.c) leaves the read it picks unclamped, the backend
 * picks it again (the same read: nothing between them changes what is tested here).
 * pds_two_samples: a second such read as well (m->tex2), when exactly one other iteration is left
 * (the first sample's DOUTI iterates it); its texel follows the first's.
 */
nir_tex_instr *
sgx2_pds_merge_pick(const struct sgx_ctx *c, nir_function_impl *impl, struct sgx2_pds_merge *m)
{
   nir_tex_instr *picks[2] = {NULL, NULL};
   int coords[2] = {-1, -1};
   unsigned n_picks = 0;
   const unsigned want = c->opts->pds_two_samples ? 2 : 1;

   m->tex2 = NULL;
   m->coord_iter2 = -1;
   if (!c->opts->pds_sample_merge || c->stage != MESA_SHADER_FRAGMENT || c->opts->dep_force ||
       c->opts->tex_float ||
       c->n_iters < 2 || c->n_iters > S2_ITERS_MAX)
      return NULL;
   nir_foreach_block (blk, impl) {
      nir_foreach_instr (instr, blk) {
         if (instr->type == nir_instr_type_intrinsic) {
            nir_intrinsic_op op = nir_instr_as_intrinsic(instr)->intrinsic;

            if (op == nir_intrinsic_terminate || op == nir_intrinsic_terminate_if ||
                op == nir_intrinsic_demote || op == nir_intrinsic_demote_if)
               return NULL; /* (a discard's two phases share the list: not with this) */
         }
         if (instr->type != nir_instr_type_tex || n_picks == want)
            continue;
         nir_tex_instr *tex = nir_instr_as_tex(instr);
         int coord = s2_pds_pick_coord(c, tex);

         if (coord < 0 || (n_picks && coord == coords[0]))
            continue;
         picks[n_picks] = tex;
         coords[n_picks++] = coord;
      }
   }
   if (!n_picks)
      return NULL;
   /* a second pick wants one other iteration and both coordinates read by their reads alone,
    * else the first is picked alone, as before */
   if (n_picks == 2 && (c->n_iters != 3 || s2_pds_coord_read_else(c, impl, coords[0], picks, 2) ||
                        s2_pds_coord_read_else(c, impl, coords[1], picks, 2)))
      n_picks = 1;
   /* nothing else reads the coordinate's registers */
   if (n_picks == 1 && s2_pds_coord_read_else(c, impl, coords[0], picks, 1))
      return NULL;
   /* the other iterations: plain F32 sets, one DOUTI each */
   unsigned others = 0, regs = 0;

   for (unsigned k = 0; k < c->n_iters; k++) {
      const struct sgx_iter *it = &c->iters[k];

      if ((int)k == coords[0] || (n_picks == 2 && (int)k == coords[1]))
         continue;
      if (it->f16 || it->flat || it->pointcoord || it->color || it->sample || it->proj ||
          !it->comps || it->comps > S2_VEC4)
         return NULL;
      m->iter_pa[k] = (uint8_t)regs;
      regs += it->comps;
      others++;
   }
   if (!others || others > SGX2_PDS_MERGE_ITERS_MAX)
      return NULL;
   /* the existing forms cover a lone sample and one varying beside it without dependent reads */
   if (n_picks == 1 && !s2_any_computed_coord(impl) && others < 2)
      return NULL;
   m->coord_iter = coords[0];
   m->others_regs = regs;
   if (n_picks == 2) {
      m->tex2 = picks[1];
      m->coord_iter2 = coords[1];
   }
   return picks[0];
}

/*
 * Whether a pixel program samples at a varying as it is beside varyings neither of the PDS's forms
 * takes: not the one four-component set read as numbers (s2_sample_layout), nor the merged sample's
 * (sgx2_pds_merge_pick, which a discarding program does not have): texture2D(t, uv) as the color
 * and a discard by a clip distance. Its reads are then all dependent.
 */
bool
sgx2_sample_beside_varyings(const struct sgx_ctx *c, nir_function_impl *impl)
{
   struct sgx2_pds_merge m = {0};
   unsigned samples = 0, coords = 0, others = 0;
   bool color = false;

   if (c->stage != MESA_SHADER_FRAGMENT || c->n_iters < 2 || c->n_iters > S2_ITERS_MAX ||
       sgx2_pds_merge_pick(c, impl, &m))
      return false;
   nir_foreach_block (blk, impl) {
      nir_foreach_instr (instr, blk) {
         if (instr->type != nir_instr_type_tex)
            continue;
         nir_tex_instr *tex = nir_instr_as_tex(instr);
         int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
         nir_instr *def = ci < 0 ? NULL : nir_def_instr(tex->src[ci].src.ssa);

         if (tex->op != nir_texop_tex || !def || !s2_is_input_load(def))
            return false; /* (a computed coordinate: dependent already) */
         const int pa = s2_input_pa(c, nir_instr_as_intrinsic(def));

         samples++;
         for (unsigned k = 0; k < c->n_iters; k++)
            if (pa >= c->iters[k].pa && pa < c->iters[k].pa + c->iters[k].comps)
               coords |= BITFIELD_BIT(k);
         nir_foreach_use (src, &tex->def) {
            nir_instr *use = nir_src_use_instr(src);

            color |= use->type == nir_instr_type_intrinsic &&
                      nir_instr_as_intrinsic(use)->intrinsic == nir_intrinsic_store_output;
         }
      }
   }
   if (!samples)
      return false;
   for (unsigned k = 0; k < c->n_iters; k++) {
      const struct sgx_iter *it = &c->iters[k];

      if (coords & BITFIELD_BIT(k))
         continue;
      others++;
      color |= it->comps != S2_VEC4 || it->flat || it->pointcoord || it->color || it->proj;
   }
   return others > 1 || (others && (samples > 1 || color));
}

static void
s2_plan_pds_merge(struct s2_ctx *s, nir_function_impl *impl)
{
   struct sgx2_pds_merge m = {0};

   s->pds_tex = sgx2_pds_merge_pick(s->c, impl, &m);
   s->c->pds_merged |= s->pds_tex != NULL;
   s->pds_coord_iter = s->pds_tex ? m.coord_iter : -1;
   s->pds_tex2 = s->pds_tex ? m.tex2 : NULL;
   s->pds_coord_iter2 = s->pds_tex2 ? m.coord_iter2 : -1;
   s->pds_others_regs = m.others_regs;
   memcpy(s->pds_iter_pa, m.iter_pa, sizeof(s->pds_iter_pa));
   /* the read lower_dep_wrap left unclamped is this one (or none was, with no texture words) */
   if (s->c->pds_merge_unit && (!s->pds_tex || s->pds_tex->texture_index + 1 != s->c->pds_merge_unit))
      sgx_fail(s->c, "USSE2: the merged PDS sample is not the read the wrap lowering left to the PDS");
   if (s->c->pds_merge_unit2 != (s->pds_tex2 ? s->pds_tex2->texture_index + 1 : 0))
      sgx_fail(s->c, "USSE2: the second PDS sample is not the read the wrap lowering left to the PDS");
}

/* the texels the PDS's merged samples fill: one, or two with pds_two_samples */
static unsigned
s2_pds_texels(const struct s2_ctx *s)
{
   return s->pds_tex2 ? 2u : 1u;
}

/* whether iteration k is a merged sample's coordinate (it takes no pa) */
static bool
s2_pds_coord(const struct s2_ctx *s, unsigned k)
{
   return (int)k == s->pds_coord_iter || (s->pds_tex2 && (int)k == s->pds_coord_iter2);
}


/* the pa registers a merged sample's program fills before its dependent reads' pairs: the other
 * iterations and the texel, or what the compiler's list took if more */
static unsigned
s2_pds_merge_pa(const struct s2_ctx *s)
{
   return MAX2(s->pds_others_regs + SGX_TEXEL_F32_REGS * s2_pds_texels(s), s->c->n_pa_inputs);
}

static bool
s2_src_is_input(nir_src *src, void *data)
{
   nir_intrinsic_instr *in = nir_src_as_intrinsic(*src);

   (void)data;
   return !(in && (in->intrinsic == nir_intrinsic_load_input ||
                   in->intrinsic == nir_intrinsic_load_interpolated_input));
}

/* whether no varying is read after the program's first texture read: a dependent read writes its
 * texel over its coordinate's first register, so it may take pa0 only then (the varying is read
 * from pa where the PDS put it, and pa0 is the first varying's) */
static bool
s2_no_input_after_tex(nir_function_impl *impl)
{
   bool seen = false;

   nir_foreach_block (blk, impl) {
      nir_foreach_instr (instr, blk) {
         if (seen && !nir_foreach_src(instr, s2_src_is_input, NULL))
            return false;
         if (instr->type != nir_instr_type_tex)
            continue;
         /* (a read in a loop comes before the loop body's next iteration) */
         for (nir_cf_node *n = &blk->cf_node; n; n = n->parent)
            if (n->type == nir_cf_node_loop)
               return false;
         seen = true;
      }
      nir_if *nif = nir_block_get_following_if(blk);

      if (seen && nif && !s2_src_is_input(&nif->condition, NULL))
         return false;
   }
   return true;
}

static void
s2_emit_tex(struct s2_ctx *s, nir_tex_instr *tex)
{
   struct sgx_ctx *c = s->c;
   int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);

   bool cube = tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE;
   /* (a state of its own, a 2D array's layer, is one source more) */
   const unsigned state_srcs = (nir_tex_instr_src_index(tex, nir_tex_src_texture_handle) >= 0) +
                               !!(tex->backend_flags & SGX_TEX_LEVEL_STATE);

   /* a vertex program's read: texture2D, textureCube or their Lod forms, the explicit-lod smp
    * (usse2-isa.md "0x1c, texture reads in a vertex program"); no shadow compare has run */
   if (c->stage == MESA_SHADER_VERTEX) {
      const bool lod = tex->op == nir_texop_txl;
      const bool vcube = tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE;

      if ((tex->op != nir_texop_tex && !lod) ||
          (tex->sampler_dim != GLSL_SAMPLER_DIM_2D && !vcube) ||
          tex->is_array || tex->is_shadow || ci < 0 || tex->num_srcs != (lod ? 2u : 1u) + state_srcs ||
          tex->coord_components != (vcube ? 3u : 2u) || tex->def.num_components != S2_VEC4 ||
          tex->def.bit_size != 32) {
         sgx_fail(c, "USSE2: a vertex program samples only 2D and cube samplers, with or "
                     "without an lod (this read: op %u, dim %u, %u sources%s%s)",
                  (unsigned)tex->op, (unsigned)tex->sampler_dim, tex->num_srcs,
                  tex->is_array ? ", array" : "", tex->is_shadow ? ", shadow" : "");
         return;
      }
      s2_emit_dep_tex(s, tex, ci);
      return;
   }
   if (c->stage == MESA_SHADER_FRAGMENT && ci >= 0 &&
       tex->op == nir_texop_txd) {
      sgx_fail(c, "USSE2: a texture read with gradients (textureGrad): lowered to an explicit lod first, so this one "
                  "is a gradient the lowering left");
      return;
   }
   /* texture2D(sampler2D, vec2) and textureCube(samplerCube, vec3): the PDS takes the whole
    * coordinate (DOUTI kind 2D or cube, sgx544-a31.md round 47) */
   const bool lodded = tex->op == nir_texop_txb || tex->op == nir_texop_txl;

   if (c->stage != MESA_SHADER_FRAGMENT || (tex->op != nir_texop_tex && !lodded) ||
       (tex->sampler_dim != GLSL_SAMPLER_DIM_2D && !cube) || tex->is_array || tex->is_shadow ||
       ci < 0 || tex->num_srcs != (lodded ? 2u : 1u) + state_srcs || tex->coord_components != (cube ? 3u : 2u) ||
       tex->def.num_components != S2_VEC4 || tex->def.bit_size != 32) {
      sgx_fail(c, "USSE2: only texture2D(sampler2D, varying) and textureCube(samplerCube, varying) "
                  "are sampled; a computed coordinate is a dependent read. Bias, lod, other "
                  "targets and vertex reads have no confirmed smp encoding (this read: stage %u, op %u, dim %u, "
                  "%u sources, coordinate of %u components, result of %u x %u bits%s%s)",
               (unsigned)c->stage, (unsigned)tex->op, (unsigned)tex->sampler_dim, tex->num_srcs,
               tex->coord_components, tex->def.num_components, tex->def.bit_size,
               tex->is_array ? ", array" : "", tex->is_shadow ? ", shadow" : "");
      return;
   }
   if (s->n_samples == S2_SAMPLES_MAX) {
      sgx_fail(c, "USSE2: more than %u samples", S2_SAMPLES_MAX);
      return;
   }
   struct s2_val *cv = &s->vals[tex->src[ci].src.ssa->index];
   const struct sgx_iter *it = NULL;
   if (cv->kind == S2_VAL_PA) {
      for (unsigned k = 0; k < c->n_iters; k++) {
         const struct sgx_iter *i = &c->iters[k];
         if (i->pa == cv->n && !i->f16 && !i->flat && !i->pointcoord && !i->color &&
             !i->sample && i->comps >= tex->coord_components)
            it = i;
      }
   }
   /* a read with a bias or an lod, or at a computed coordinate, or beside one: smp (a cube's is the 3d form);
    * a merged PDS sample (s2_plan_pds_merge) stays the PDS's, every other read is smp */
   if (tex == s->pds_tex || (s->pds_tex2 && tex == s->pds_tex2)) {
      if (s->n_samples != (tex == s->pds_tex ? 0u : 1u)) {
         sgx_fail(c, "USSE2: the PDS's two samples are read out of their order");
         return;
      }
      s->samples[s->n_samples].set =
         c->iters[tex == s->pds_tex ? s->pds_coord_iter : s->pds_coord_iter2].set;
      s->samples[s->n_samples].unit = tex->texture_index;
      s->samples[s->n_samples].cube = false;
      s->samples[s->n_samples].mode = S2_SMP_F32; /* beside F32 iterations (round 47) */
      s->mixed = true;
      s->vals[tex->def.index].kind = S2_VAL_TEXEL;
      s->vals[tex->def.index].n = s->n_samples++;
      return;
   }
   if (lodded || !it || s->all_dep || s->pds_tex) {
      s2_emit_dep_tex(s, tex, ci);
      return;
   }
   if (s->n_dep) {
      sgx_fail(c, "USSE2: a plain sample beside a dependent read (the PDS samples and smp do not mix yet)");
      return;
   }
   s->samples[s->n_samples].set = it->set;
   s->samples[s->n_samples].unit = tex->texture_index;
   s->samples[s->n_samples].cube = cube;
   /* a varying iterated beside the one sample: the texel is F16 or F32 with it (the color's
    * precision), not packed U8 (round 47) */
   s->samples[s->n_samples].mode = S2_SMP_U8;
   if (s->n_tex_instrs == 1 && c->n_iters > 1) {
      unsigned others = 0;

      for (unsigned k = 0; k < c->n_iters; k++) {
         if (&c->iters[k] != it && !c->iters[k].sample) {
            s->mixed_iter = (int)k;
            others++;
         }
      }
      /* (more than one other is refused when the program is finished) */
      if (others) {
         s->mixed = true;
         s->samples[s->n_samples].mode =
            others == 1 && c->iters[s->mixed_iter].f16 ? S2_SMP_F16 : S2_SMP_F32;
      }
   }
   s->vals[tex->def.index].kind = S2_VAL_TEXEL;
   s->vals[tex->def.index].n = s->n_samples++;
}

/* a branch to label l, always taken; backward when l is a loop head */
static void
s2_br_always(struct s2_ctx *s, unsigned l)
{
   if (S2_LOOP_BACK_UNCONDITIONAL) {
      s2_br(s, l, SGX2_ISA_PRED3_NONE);
      return;
   }
   /* 1.0 != 0.0: p0 is true */
   s2_test_p0(s, SGX2_ISA_TEST_COND_NE, s2_ref(S2_K, S2_F32_ONE_BITS),
              s2_ref(S2_K, S2_F32_ZERO_BITS));
   s2_br(s, l, SGX2_ISA_PRED3_P0);
}

/* break and continue: a branch to the innermost loop's exit and head */
static void
s2_emit_jump(struct s2_ctx *s, nir_jump_instr *j)
{
   if ((j->type != nir_jump_break && j->type != nir_jump_continue) || !s->loop_depth) {
      sgx_fail(s->c, "USSE2: a jump of type %u (only break and continue in a loop)",
               j->type);
      return;
   }
   struct s2_loop *l = &s->loop_stack[s->loop_depth - 1];
   s2_br_always(s, j->type == nir_jump_break ? l->exit : l->head);
}

/*
 * loop: head label, the body, a branch back to the head, exit label. The
 * loop has no test of its own: NIR puts each exit in the body as an if with
 * a break, which is a test, `(!p0) br` over the break and the break's
 * branch to the exit. Registers the loop carries are the registers
 * convert_from_ssa made of its phis; the allocator keeps those a loop reads
 * alive to its back branch (s2_allocate).
 */
static void
s2_emit_loop(struct s2_ctx *s, nir_loop *loop)
{
   if (nir_loop_has_continue_construct(loop)) {
      sgx_fail(s->c, "USSE2: a loop with a continue construct");
      return;
   }
   if (s->loop_depth == S2_LOOP_DEPTH_MAX || s->n_loops == S2_LOOPS_MAX) {
      sgx_fail(s->c, "USSE2: loops nested more than %u deep, or more than %u loops",
               S2_LOOP_DEPTH_MAX, S2_LOOPS_MAX);
      return;
   }
   struct s2_loop l = {.head = s2_new_label(s), .exit = s2_new_label(s)};
   s->loops[s->n_loops++] = l;
   s->loop_stack[s->loop_depth++] = l;
   s2_label(s, l.head);
   s2_emit_cf_list(s, &loop->body);
   s->loop_depth--;
   s2_br_always(s, l.head);
   s2_label(s, l.exit);
}

/* the register an ALU instruction read on another channel, written from its temporary
 * (s2_alu_dst) */
static void
s2_dst_alias_flush(struct s2_ctx *s)
{
   if (!s->dst_alias.on)
      return;
   s->dst_alias.on = false;
   for (unsigned ch = 0; ch < S2_VEC4; ch++)
      if (s->dst_alias.mask & BIT(ch))
         s2_copy(s, s2_vref(s->dst_alias.reg, s->dst_alias.base + ch),
                 s2_vref(s->dst_alias.tmp, ch));
}

static void
s2_emit_block(struct s2_ctx *s, nir_block *b)
{
   s->cur_block = b;
   s2_copy_flush(s);
   nir_foreach_instr (instr, b) {
      if (s->c->failed)
         return;
      if (s->iv_internal)
         s2_v4_retire(s, instr->index - 1);
      switch (instr->type) {
      case nir_instr_type_alu:
         s2_emit_alu(s, nir_instr_as_alu(instr));
         s2_dst_alias_flush(s);
         break;
      case nir_instr_type_intrinsic:
         s2_emit_intrinsic(s, nir_instr_as_intrinsic(instr));
         break;
      case nir_instr_type_load_const: {
         nir_load_const_instr *lc = nir_instr_as_load_const(instr);
         /* (a narrow store's constant: the store makes it, s2_emit_store_global) */
         if (s2_narrow_for_stores_def(&lc->def))
            break;
         if (lc->def.bit_size != 32) {
            sgx_fail(s->c, "USSE2: a %u-bit constant", lc->def.bit_size);
            return;
         }
         struct s2_val *v = &s->vals[lc->def.index];
         v->kind = S2_VAL_K;
         for (unsigned k = 0; k < lc->def.num_components; k++)
            v->k[k] = lc->value[k].u32;
         break;
      }
      case nir_instr_type_undef:
         s->vals[nir_instr_as_undef(instr)->def.index].kind = S2_VAL_K;
         break;
      case nir_instr_type_tex:
         s2_emit_tex(s, nir_instr_as_tex(instr));
         if (s->c->failed)
            return;
         break;
      case nir_instr_type_jump:
         s2_emit_jump(s, nir_instr_as_jump(instr));
         if (s->c->failed)
            return;
         break;
      default:
         sgx_fail(s->c, "USSE2: NIR instruction type %u", instr->type);
         return;
      }
   }
}

static void
s2_emit_cf_list(struct s2_ctx *s, struct exec_list *list)
{
   foreach_list_typed (nir_cf_node, node, node, list) {
      if (s->c->failed)
         return;
      switch (node->type) {
      case nir_cf_node_block:
         s2_emit_block(s, nir_cf_node_as_block(node));
         break;
      case nir_cf_node_if:
         s2_emit_if(s, nir_cf_node_as_if(node));
         break;
      case nir_cf_node_loop:
         s2_emit_loop(s, nir_cf_node_as_loop(node));
         break;
      default:
         sgx_fail(s->c, "USSE2: control flow node %u", node->type);
         return;
      }
   }
}

/* ------------------------------------------------------------------------
 * value layouts (struct s2_layout) */

#define S2_LAYOUT_ORDERS_MAX 256u /* S2_VEC4^S2_VEC4 candidates, the orders among them */
/* a reader's pair outweighs the writer's own operand: a copy of an operand that keeps its
 * order (an attribute, a uniform) can serve other readers too (s2_copy_find), a copy of
 * the value cannot */
#define S2_LAYOUT_READER_WEIGHT 2u

/* the ops whose writer computes its pairs in any register order (s2_falu, s2_fma) */
static bool
s2_layout_op(nir_op op)
{
   switch (op) {
   case nir_op_fadd:
   case nir_op_fsub:
   case nir_op_fmul:
   case nir_op_fmin:
   case nir_op_fmax:
   case nir_op_ffma:
   case nir_op_fmad:
      return true;
   default:
      return false;
   }
}

/* the SSA vector an ALU op writes in an order of its own choosing, or NULL */
static nir_def *
s2_layout_def(nir_alu_instr *alu)
{
   if (!s2_layout_op(alu->op) || alu->def.bit_size != 32 || alu->def.num_components < S2_LANES ||
       alu->def.num_components > S2_VEC4)
      return NULL;
   nir_legacy_alu_dest ld = nir_legacy_chase_alu_dest(&alu->def);
   return ld.dest.is_ssa && !ld.fsat ? &alu->def : NULL;
}

static bool
s2_layout_flexible(nir_def *def)
{
   nir_instr *p = nir_def_instr(def);
   return p->type == nir_instr_type_alu && s2_layout_def(nir_instr_as_alu(p));
}

/* the pairs of an ALU op written in order perm: for each of its sources,
 * the components each pair reads; add (want) or score them */
static unsigned
s2_layout_reads(struct s2_ctx *s, nir_alu_instr *alu, const uint8_t perm[S2_VEC4], bool want)
{
   unsigned n = alu->def.num_components, score = 0;
   uint8_t comp_of[S2_VEC4];

   for (unsigned c = 0; c < n; c++)
      comp_of[perm[c]] = c;
   for (unsigned i = 0; i < nir_op_infos[alu->op].num_inputs; i++) {
      nir_legacy_alu_src ls = nir_legacy_chase_alu_src(&alu->src[i], true);
      if (!ls.src.is_ssa)
         continue;
      nir_def *def = ls.src.ssa;
      bool flexible = s2_layout_flexible(def);
      bool constant = nir_def_instr(def)->type == nir_instr_type_load_const;
      for (unsigned g = 0; S2_LANES * g + 1 < n; g++) {
         unsigned a = ls.swizzle[comp_of[S2_LANES * g]];
         unsigned b = ls.swizzle[comp_of[S2_LANES * g + 1]];
         if (want && flexible && a != b)
            s->layouts[def->index].want[a][b]++;
         /* a value that keeps its order reads as it is: one register for both lanes, or
          * the two of an even-numbered pair */
         if (!want && !flexible && !constant && (a == b || (a % S2_LANES == 0 && b == a + 1)))
            score++;
      }
   }
   return score;
}

/* the order for one value: the most pair reads that need no copy, its
 * readers' and its own operands' (the first found of the best, the
 * components' own order first) */
static void
s2_layout_choose(struct s2_ctx *s, nir_alu_instr *alu)
{
   struct s2_layout *L = &s->layouts[alu->def.index];
   unsigned n = alu->def.num_components;
   unsigned best = 0;
   bool have = false;

   /* code -1 is the components' own order, the rest every order of n in base S2_VEC4 */
   for (int code = -1; code < (int)S2_LAYOUT_ORDERS_MAX; code++) {
      uint8_t perm[S2_VEC4];
      unsigned used = 0, k = code;
      bool order = true;
      for (unsigned c = 0; c < S2_VEC4; c++, k /= S2_VEC4) {
         perm[c] = code < 0 || c >= n ? c : k % S2_VEC4;
         if (code >= 0 && c >= n)
            order &= k % S2_VEC4 == 0;
         else
            order &= perm[c] < MAX2(n, c + 1) && !(used & BIT(perm[c]));
         used |= BIT(perm[c]);
      }
      if (!order)
         continue;
      unsigned score = s2_layout_reads(s, alu, perm, false);
      for (unsigned a = 0; a < n; a++)
         for (unsigned b = 0; b < n; b++)
            if (perm[a] % S2_LANES == 0 && perm[b] == perm[a] + 1)
               score += S2_LAYOUT_READER_WEIGHT * L->want[a][b];
      if (!have || score > best) {
         memcpy(L->perm, perm, sizeof(perm));
         best = score;
         have = true;
      }
   }
   bool identity = true;
   for (unsigned c = 0; c < S2_VEC4; c++)
      identity &= L->perm[c] == c;
   L->set = !identity;
}

/*
 * Each SSA vector a pair op writes gets the register order its readers
 * read it in. Readers come after the writer, so the walk goes backwards:
 * a value's order is chosen once all its readers' are, from the pairs
 * they read together, and its own operands' wants are counted under it.
 */
static void
s2_plan_layouts(struct s2_ctx *s, nir_function_impl *impl)
{
   if (sgx_debug(s->c, SGX_DBG_NO_PAIR_LAYOUT))
      return;
   s->layouts = rzalloc_array(s->c, struct s2_layout, impl->ssa_alloc + 1);
   nir_foreach_block_reverse (blk, impl) {
      nir_foreach_instr_reverse (instr, blk) {
         if (instr->type != nir_instr_type_alu)
            continue;
         nir_alu_instr *alu = nir_instr_as_alu(instr);
         if (!s2_layout_def(alu))
            continue;
         s2_layout_choose(s, alu);
         struct s2_layout *L = &s->layouts[alu->def.index];
         uint8_t perm[S2_VEC4] = {0, 1, 2, 3};
         s2_layout_reads(s, alu, L->set ? L->perm : perm, true);
      }
   }
}

/* Where a pixel program's color goes: pa0. The blend epilogue combines it
 * with the tile in o0; without blending the move from pa0 to o0 is the
 * output instruction and ends the task. */
/* the color's pa0, named as it will be (s2_ref.final_pa) */
static struct s2_ref
s2_color_pa(void)
{
   struct s2_ref r = s2_ref(S2_PA, S2_BLEND_COLOR_PA);

   r.final_pa = true;
   return r;
}

static struct s2_ref
s2_color_dst(const struct s2_ctx *s)
{
   (void)s;
   return s2_color_pa();
}

static void
s2_color_move(struct s2_ctx *s, struct s2_ref r)
{
   struct s2_ref d = s2_color_dst(s);

   if (d.file == r.file && d.n == r.n)
      return;
   s2_copy(s, d, r);
}

/*
 * A program that writes its depth (usse2-isa.md "Writing pixel depth", settled on the A31): the
 * whole program and its color are phase 0, as late_kill's, and end on depthf in the kill's
 * place, its src0 the pa the depth is copied to here, its src1/src2 the kill's two sa words (the
 * draw loads them as a discard's), the draw in ISP pass type 5. With a discard too, its keep
 * test into p1 comes here as well, and depthf is predicated on p1: a false predicate kills the
 * pixel as atst8's does (the SGX545's, ISA.md; on the A31 sgx_fragdepth's discard case). Phase 1
 * moves the color, which crosses in pa0 (depthf names no destination), to o0.
 */
static void
s2_emit_depth(struct s2_ctx *s)
{
   struct sgx_ctx *c = s->c;

   if (!s->discard_on) {
      sgx_fail(c, "USSE2: a depth output (its depthf is the kill's: refused with nodiscard)");
      return;
   }
   if (c->opts->blend.enable) {
      /* LOUD STUB: a blended depth write's pass type (o0 the tile's color and depthf) was not
       * tried on the SGX544 */
      sgx_fail(c, "USSE2: a depth output with blending: its pass type is not known on the SGX544");
      return;
   }
   if (s->depth.file == S2_NONE) {
      sgx_fail(c, "USSE2: a depth output that is never stored");
      return;
   }
   /* before the color: it is packed to pa0, over an input the depth or the test may read */
   s2_copy(s, s2_ref(S2_PA, s2_pixel_pa_regs(s)), s->depth);
   s->depth_ins = list_last_entry(&s->ins, struct s2_ins, link);
   s->depth_ins->dst.final_pa = true;
   if (s->late_discard) {
      /* its keep test into p1 (no color word writes a predicate) */
      s->depth_kills = true;
      s2_emit_discard(s, s->late_discard);
   }
}

/* the depth write's feedback point, after the color (s2_emit_depth) */
static void
s2_depth_feedback(struct s2_ctx *s)
{
   if (!s->depth_ins)
      return;
   struct s2_ins *nop = s2_add(s, SGX2_ISA_OPC_NOP);

   nop->feedback = true;
   s->discards = true;
   memset(s->dep_conv, -1, sizeof(s->dep_conv));
   s2_copy_flush(s);
}

/* Without blending, the move from pa0 to o0 is the output write and ends the
 * task: the clear program's bug (a separate nop [end] after the output loses
 * partially covered blocks) does not apply to the shaders either. */
/* late_kill: the color is in pa0, and the discard comes here, before the move to o0 */
static void
s2_late_discard(struct s2_ctx *s)
{
   if (s->writes_depth)
      s2_depth_feedback(s);
   else if (s->late_discard)
      s2_emit_discard(s, s->late_discard);
}

static void
s2_color_finish(struct s2_ctx *s);

/*
 * SGX_SO_PACK_F16_FLAG: the color as one pack from sample n's F16 texel (two registers of F16
 * pairs, R G then B A), component k from texel channel ch[k] (before the unit's blue-first order).
 * The pack reads F16 halves with h9-11 = 5 (hardware, usse2-isa.md "h24-26 on hardware", rounds
 * 3 and 4): lane j > 0 takes half (select & 1) of register n + (select >> 1); lane 0 the half its
 * select's low bit names of register n + the second operand's pair-number low bit, which
 * s2_encode sets from the first operand's register (as for the conversion moves).
 */
static void
s2_color_f16_pack(struct s2_ctx *s, unsigned n, const unsigned *ch)
{
   const unsigned base = S2_TEXEL_PA_TAG + SGX_TEXEL_F16_REGS * n;
   const bool bgr = s->c->opts->tex_bgra >> s->samples[n].unit & 1;
   struct s2_ins *i = s2_add(s, SGX2_ISA_OPC_PCK);
   unsigned lane0 = 0;

   i->in.wmask = 0;
   for (unsigned k = 0; k < S2_VEC4; k++) {
      const unsigned src = bgr ? s2_bgr_channel[ch[k]] : ch[k];

      i->in.sel[s2_color_byte[k]] = src;
      i->in.wmask |= BIT(s2_color_byte[k]);
      if (s2_color_byte[k] == 0)
         lane0 = src;
   }
   i->in.unnamed[SGX2_ISA_UNNAMED_C08_H9_11] = S2_C08_SRC_FMT_VAL_F16 ^ SGX2_ISA_C08_H9_11_VAL_USUAL;
   i->dst = s2_color_dst(s);
   i->src[1] = i->src[2] = s2_pa(s, base + lane0 / S2_TEXEL_CHANNELS_PER_REG);
}

static void
s2_color_finish(struct s2_ctx *s)
{
   s2_late_discard(s);
   if (s->c->opts->blend.enable)
      return;
   s2_copy(s, s2_ref(S2_O, S2_COLOR_O_REG), s2_color_pa());
   s->color_out = list_last_entry(&s->ins, struct s2_ins, link);
}

/* a value the color pack reads as it is: a register of a pair (not a constant), no modifier; an
 * iterated input in pa only with SGX_SO_PACK_PA_FLAG (probes3, pk1-pk7: every pack from pa works,
 * into r, pa and o0, pa0 read and written by one word; round 33's lost lane was something else) */
static bool
s2_color_pack_src(const struct s2_ctx *s, const struct s2_ref *r)
{
   return r->file != S2_K && (r->file != S2_PA || sgx_so(s->c, SGX_SO_PACK_PA_FLAG)) &&
          s2_pair_file(r->file) && !r->neg && !r->abs;
}

/* whether the color's red, green and blue are values the pack reads as they are, in at most
 * two pairs */
static bool
s2_color_rgb_in_two_pairs(const struct s2_ctx *s)
{
   struct s2_ref pairs[S2_LANES];
   unsigned np = 0;

   for (unsigned k = 0; k < S2_COLOR_ALPHA_COMP; k++) {
      const struct s2_ref *r = &s->color[k];

      if (!s2_color_pack_src(s, r))
         return false;
      struct s2_ref p = s2_pair_base(*r);
      unsigned j;

      for (j = 0; j < np; j++)
         if (s2_same_unit(&pairs[j], &p) && s2_pos(&pairs[j]) == s2_pos(&p))
            break;
      if (j < np)
         continue;
      if (np == S2_LANES)
         return false;
      pairs[np++] = p;
   }
   return true;
}

/* a color whose components do not all come from two pairs: when one pair of its own gives all
 * but at most two of them, only those (a constant, an iterated input, one past the pairs) are
 * copied, into a pair of their own, and the pack reads that pair and the other. Fills pairs and
 * sel as s2_emit_color does; false if no pair gives enough */
static bool
s2_color_one_pair(struct s2_ctx *s, struct s2_ref *pairs, uint8_t *sel)
{
   for (unsigned c = 0; c < S2_VEC4; c++) {
      const struct s2_ref *rc = &s->color[c];

      if (!(s->color_mask & BIT(c)) || !s2_color_pack_src(s, rc))
         continue;
      struct s2_ref p = s2_pair_base(*rc);
      unsigned rest = 0;

      for (unsigned k = 0; k < S2_VEC4; k++) {
         const struct s2_ref *r = &s->color[k];
         struct s2_ref q;

         if (!(s->color_mask & BIT(k)))
            continue;
         if (s2_color_pack_src(s, r)) {
            q = s2_pair_base(*r);
            if (s2_same_unit(&q, &p) && s2_pos(&q) == s2_pos(&p))
               continue;
         }
         rest++;
      }
      if (rest > S2_LANES)
         continue;
      unsigned t = s2_new_vreg(s, S2_LANES);
      unsigned lane = 0;

      for (unsigned k = 0; k < S2_VEC4; k++) {
         const struct s2_ref *r = &s->color[k];
         struct s2_ref q;

         if (!(s->color_mask & BIT(k)))
            continue;
         if (s2_color_pack_src(s, r)) {
            q = s2_pair_base(*r);
            if (s2_same_unit(&q, &p) && s2_pos(&q) == s2_pos(&p)) {
               sel[k] = s2_pos(r) % S2_LANES;
               continue;
            }
         }
         s2_copy(s, s2_vref(t, lane), *r);
         sel[k] = S2_LANES + lane++;
      }
      pairs[0] = p;
      pairs[1] = s2_vref(t, 0);
      return true;
   }
   return false;
}

/*
 * The color: pck pa0, packing four floats to 8-bit unorm, lane k into byte k.
 * Its x,y come from one pair and z,w from another, each output lane picking
 * one of those four by its select (the page, "0x08: conversions and the
 * color pack"); lane s2_color_byte[k] takes component k, so the word is
 * the target's BGRA8888. The pack to o0 ran on the hardware (001d8002
 * 40800c3d) and o0 reaches the PBE. In the lane
 * order (x, y, z, w) red packs to 0xff0000ff, the clear's word for blue,
 * which fits sgx_tri544's red triangle showing in the blue clear's color
 * (sgx544-a31.md "Twenty-first round"). The stock compiler packs into pa
 * and moves it to o0 with the end flag; the pack here goes to pa0 too, and
 * s2_color_finish moves it to o0 with h18 on that move. A swizzle naming
 * one lane four times takes another path in the compiler's words (h16) that
 * is not understood, so such a color is copied first.
 */
static void
s2_emit_color(struct s2_ctx *s)
{
   struct s2_ref pairs[S2_LANES];
   unsigned np = 0;
   bool fits = true;
   uint8_t sel[S2_VEC4] = {0};

   /* (the depth's words come before the color's, and count as words before it) */
   if (s->writes_depth)
      s2_emit_depth(s);
   s->ins_before_color = list_length(&s->ins);
   if (!s->color_mask) {
      s2_late_discard(s);
      return;
   }
   if (s->dep_color_pa >= 0) {
      if (s->dep_color_k_on) {
         /* its constant channels' bytes masked in: an or alone when they are all 0xff, an
          * and alone when all 0, else both */
         struct s2_ref t = s2_ref(S2_PA, s->dep_color_pa);

         if (s->dep_color_kword != s->dep_color_kmask) {
            s2_bitop_into(s, SGX2_ISA_OPC_AND, s2_color_dst(s), t, ~s->dep_color_kmask);
            t = s2_color_dst(s);
         }
         if (s->dep_color_kword)
            s2_bitop_into(s, SGX2_ISA_OPC_OR, s2_color_dst(s), t, s->dep_color_kword);
         s2_color_finish(s);
         return;
      }
      s2_color_move(s, s2_ref(S2_PA, s->dep_color_pa));
      s2_color_finish(s);
      return;
   }
   if (s->color_word) {
      /* a target of words (R32I, a plane of RGBA32UI, ...): the word to o0 as it is, a move where
       * a color takes a pack */
      s2_color_move(s, s->color[0]);
      s2_color_finish(s);
      return;
   }
   if (s->texel_f16_color >= 0 ||
       (s->texel_color >= 0 && s->texel_f16 && !s->texel_alpha_one &&
        sgx_so(s->c, SGX_SO_PACK_F16_FLAG) && s->samples[s->texel_color].mode != S2_SMP_F32)) {
      /* SGX_SO_PACK_F16_FLAG: the texel is F16 pairs, packed straight from its halves */
      if (s->texel_f16_color < 0) {
         s->texel_f16_color = s->texel_color;
         for (unsigned k = 0; k < S2_VEC4; k++)
            s->texel_f16_ch[k] = k;
      }
      if (s->texel_f16_mul)
         s2_color_f16_mul(s, (unsigned)s->texel_f16_color);
      s2_color_f16_pack(s, (unsigned)s->texel_f16_color, s->texel_f16_ch);
      s2_color_finish(s);
      return;
   }
   if (s->texel_color >= 0 && s->texel_f16) {
      /* the texel also read arithmetically: it is F16 pairs, so the color is its channels as F32 */
      for (unsigned k = 0; k < S2_VEC4; k++)
         s->color[k] = s2_texel_channel(s, s->texel_color, k);
      s->color_mask = SGX2_ISA_MOVE_WMASK_VAL_XYZW;
   } else if (s->texel_color >= 0) {
      /* the texel the PDS sampled, packed U8 in pa, moved to pa0 (its alpha byte set on the
       * way, s2_texel_alpha_one) and then to o0 with the end flag on that move */
      if (s->texel_alpha_one)
         s2_bitop_into(s, SGX2_ISA_OPC_OR, s2_color_dst(s), s2_pa(s, s->texel_color),
                       S2_COLOR_ALPHA_MASK);
      else
         s2_color_move(s, s2_pa(s, s->texel_color));
      s2_color_finish(s);
      return;
   }
   /* a color of fewer than four components (out float, vec2, vec3): the rest are undefined in
    * GL, and a pack that writes only some bytes of the word leaves the others as the register
    * had them, so they are the defaults a texel's missing channels take, 0 and alpha 1, and the
    * pack writes the whole word */
   if (s->color_mask != SGX2_ISA_MOVE_WMASK_VAL_XYZW) {
      for (unsigned k = 0; k < S2_VEC4; k++)
         if (!(s->color_mask & BIT(k)))
            s->color[k] = s2_ref(S2_K, k == S2_COLOR_ALPHA_COMP ? S2_F32_ONE_BITS
                                                                  : S2_F32_ZERO_BITS);
      s->color_mask = SGX2_ISA_MOVE_WMASK_VAL_XYZW;
   }
   /* (no_uniform_fold: a color of uniform values is packed by the program, below) */
   if (s->color_mask == SGX2_ISA_MOVE_WMASK_VAL_XYZW && s->c->opts->cheap_color &&
       !(s->c->opts->no_uniform_fold && s->uniform_dwords_read > 0)) {
      /* a constant color (a solid fill, its uniforms the draw's immediates): packed here, one
       * limm of the word instead of four and a pack (cheap_color) */
      uint32_t word = 0;
      bool all_k = true;

      for (unsigned k = 0; k < S2_VEC4 && all_k; k++) {
         struct s2_ref r = s->color[k];

         all_k = r.file == S2_K;
         if (all_k)
            word |= (uint32_t)float_to_ubyte(uif(s2_k_bits(&r)))
                    << (S2_COLOR_BYTE_BITS * s2_color_byte[k]);
      }
      if (all_k) {
         /* (a packed word is not the uniforms' literals: specpatch cannot patch it) */
         s->uniform_folded |= s->uniform_dwords_read > 0;
         s2_limm(s, s2_color_dst(s), word);
         s2_color_finish(s);
         return;
      }
   }
   /* an opaque color (alpha the constant 1.0, vec4(color, 1.0)) whose red, green and blue the
    * pack reads where they are: the pack takes alpha from any lane and the alpha byte is set by
    * the or that moves the word on (one limm of the mask more), so the constant does not need a
    * lane of one of the pack's two pairs (a copy of it and of one other component) */
   bool alpha_one = s->color_mask == SGX2_ISA_MOVE_WMASK_VAL_XYZW &&
                    s->color[S2_COLOR_ALPHA_COMP].file == S2_K &&
                    s2_k_bits(&s->color[S2_COLOR_ALPHA_COMP]) == fui(1.0f) &&
                    s2_color_rgb_in_two_pairs(s) && !sgx_debug(s->c, SGX_DBG_NO_ALPHA_OR);
   if (alpha_one) {
      /* (a uniform's own value in the mask: specpatch cannot patch it) */
      if (s->color[S2_COLOR_ALPHA_COMP].own)
         s->uniform_folded = true;
      s->color[S2_COLOR_ALPHA_COMP] = s->color[0];
   }
   for (unsigned k = 0; k < S2_VEC4 && fits; k++) {
      if (!(s->color_mask & BIT(k)))
         continue;
      struct s2_ref *r = &s->color[k];
      /* an iterated input is copied first, as a pack from temporaries ran (round 33's pack
       * from pa lost a lane), unless SGX_SO_PACK_PA_FLAG (s2_color_pack_src) */
      fits &= s2_color_pack_src(s, r);
      if (!fits)
         break;
      struct s2_ref p = s2_pair_base(*r);
      unsigned j;
      for (j = 0; j < np; j++)
         if (s2_same_unit(&pairs[j], &p) && s2_pos(&pairs[j]) == s2_pos(&p))
            break;
      if (j == np) {
         if (np == S2_LANES) {
            fits = false;
            break;
         }
         pairs[np++] = p;
      }
      sel[k] = S2_LANES * j + s2_pos(r) % S2_LANES;
   }
   bool broadcast = true;
   for (unsigned k = 1; k < S2_VEC4; k++)
      broadcast &= sel[k] == sel[0];
   if (!fits && !broadcast && s2_color_one_pair(s, pairs, sel)) {
      np = S2_LANES;
   } else    if (!fits || broadcast) {
      unsigned t = s2_new_vreg(s, S2_VEC4);
      for (unsigned k = 0; k < S2_VEC4; k++) {
         if (s->color_mask & BIT(k))
            s2_copy(s, s2_vref(t, k), s->color[k]);
         sel[k] = k;
      }
      pairs[0] = s2_vref(t, 0);
      pairs[1] = s2_vref(t, S2_LANES);
      np = S2_LANES;
   }
   if (np == 1)
      pairs[1] = pairs[0];
   struct s2_ins *i = s2_add(s, SGX2_ISA_OPC_PCK);
   i->in.wmask = 0;
   for (unsigned k = 0; k < S2_VEC4; k++) {
      i->in.sel[s2_color_byte[k]] = sel[k];
      if (s->color_mask & BIT(k))
         i->in.wmask |= BIT(s2_color_byte[k]);
   }
   i->dst = s2_color_dst(s);
   i->src[1] = pairs[0];
   i->src[2] = pairs[1];
   if (!alpha_one) {
      s2_color_finish(s);
      return;
   }
   if (s->c->opts->blend.enable) {
      s2_bitop_into(s, SGX2_ISA_OPC_OR, s2_color_dst(s), s2_color_dst(s), S2_COLOR_ALPHA_MASK);
      s2_late_discard(s);
      return;
   }
   s2_late_discard(s);
   s2_bitop_into(s, SGX2_ISA_OPC_OR, s2_ref(S2_O, S2_COLOR_O_REG), s2_color_dst(s),
                 S2_COLOR_ALPHA_MASK);
   s->color_out = list_last_entry(&s->ins, struct s2_ins, link);
}

/* ------------------------------------------------------------------------
 * pair scheduling */

/*
 * The selection emits a vector instruction as one word per register pair,
 * pair 0 then pair 1. Keeping the pair groups adjacent keeps both halves of
 * a chain live at once. Between the words that have implicit effects (labels,
 * branches, tests, samples, the color output, internal registers, anything
 * flagged nosched) the scheduler reorders the pure register-to-register
 * words of a straight-line run: dependencies are tracked per (vreg, pair),
 * and a ready word is chosen by how many live pairs it adds or frees, then
 * by whether it continues the chain just scheduled (so one pair finishes its
 * chain before the other pair starts). Testmask is a plain value producer and
 * may move too. Several variants are measured with the allocator's own pass
 * and the fewest temporaries wins; a program still past its register budget
 * is improved by a bounded relocation search.
 */
#define S2_SCHED_KEY_MAX 5u /* three source operands, a dot's run, and a write */
#define S2_SCHED_IREG_KEYS 4u /* i0-i3 */
#define S2_SCHED_VISIT_SHIFT 1u /* visit word = (stamp << shift) | result */
#define S2_SCHED_SEARCH_DIRS 2u /* later and earlier relocation */
#define S2_SCHED_PAIR_OFF_SELF 0u /* the operand's own pair */
#define S2_SCHED_PAIR_OFF_NEXT 1u /* the next pair of a dot's four-register run */
#define S2_SCHED_MODE_PRESSURE 1u
#define S2_SCHED_MODE_DEPTH 2u
/* placement search limits when a program is still past its register budget */
#define S2_SCHED_SEARCH_MOVES_MAX 64u
#define S2_SCHED_SEARCH_EVALS_MAX 20000u
/*
 * and the words placed over all the evaluations at most (each costs about one placement of
 * the program): a program of a thousand words or more otherwise spent nearly all of its
 * compile here, in dEQP's 2D array filtering over 95%, about 4.5 s a program on the tablet,
 * and lowered no program's temporaries. In 677 searches of dEQP's shader, texture and
 * cube cases every search that lowered its temporaries did so within 6.7 million words.
 */
#define S2_SCHED_SEARCH_WORDS_MAX 8000000u
/* SGX_SCHED_SEARCH_WORDS=N: that bound instead, to measure what the search's work buys on the GPU
 * (0: no search) */
DEBUG_GET_ONCE_NUM_OPTION(sgx_sched_search_words, "SGX_SCHED_SEARCH_WORDS", S2_SCHED_SEARCH_WORDS_MAX)
#define S2_SCHED_SEARCH_BLOCK_MAX 4u /* words moved together (a def and its uses) */
#define S2_NO_PLACEMENT UINT_MAX

struct s2_sched_edge {
   unsigned to;
   int next;
};

struct s2_sched_node {
   struct s2_ins *ins;
   unsigned orig;
   unsigned nread;
   uint32_t read[S2_SCHED_KEY_MAX];
   uint32_t write;
   bool has_write;
   bool leaf; /* reads no temporary: a constant, an input copy, or a conversion */
   bool barrier; /* an implicit effect or a control-flow marker */
   bool hot;  /* continues the chain just scheduled */
   unsigned depth;
   unsigned kills;
   unsigned indeg;
   bool done;
};

struct s2_unit {
   struct s2_vreg *v;
   unsigned j;   /* first pair of the vreg the unit places */
   unsigned np;  /* pairs it places (1 unless the vreg must be contiguous) */
   int first, last;
   unsigned minp;
};

static int
s2_cmp_unit_first(const void *a, const void *b)
{
   const struct s2_unit *x = a, *y = b;
   return x->first - y->first;
}

/* a class 0x01 word that reads or writes an internal register (the internal path's four-lane
 * words, their stages and exports): scheduled like any other word, its internal registers keys
 * of their own (s2_sched_keys), when sched_iregs is on (a pixel program, not
 * SGX_COMPILER_DEBUG2=nov3iregs). Before, every such word was a barrier, so a word of other
 * work (jellyfish's alpha) stayed where the internal chain began, holding its pair across the
 * texel's. The two-source class 0x03 words into one (c03four: widths 2 and 6) are scheduled the
 * same way. A movi, a dot and the other class 0x03 forms stay barriers (their placement rules
 * are hardware's) */
static bool
s2_sched_ireg_word(const struct s2_ctx *s, const struct s2_ins *i)
{
   if (!s->sched_iregs || i->in.pred || i->in.rpt > 1)
      return false;
   if (i->in.opc == SGX2_ISA_OPC_FDP && i->dst.file == S2_I &&
       (i->in.width == SGX2_ISA_FDP_WIDTH_VAL_ADD || i->in.width == SGX2_ISA_FDP_WIDTH_VAL_MUL))
      return true;
   if (i->in.opc != SGX2_ISA_OPC_FADD && i->in.opc != SGX2_ISA_OPC_FSUB &&
       i->in.opc != SGX2_ISA_OPC_FMUL)
      return false;
   for (unsigned k = 0; k < ARRAY_SIZE(i->src); k++)
      if (i->src[k].file == S2_O)
         return false;
   return i->dst.file == S2_I || i->dst.file == S2_V;
}

/* a word with an implicit effect, or a control-flow marker: a barrier */
static bool
s2_sched_barrier(const struct s2_ctx *s, const struct s2_ins *i, bool sched_testmask)
{
   /* testmask is a plain value producer: its nosched bit is for the
    * hardware scheduler, not a software ordering constraint */
   if (i->kind != S2_INS_ALU ||
       (i->in.nosched &&
        !(sched_testmask && i->in.opc == SGX2_ISA_OPC_TESTMASK)))
      return true;
   if (i->kind == S2_INS_ALU && !i->in.nosched && s2_sched_ireg_word(s, i))
      return false;
   if (i->dst.file == S2_NONE || i->dst.file == S2_O || i->dst.file == S2_PA ||
       i->dst.file == S2_I)
      return true;
   if (i->in.opc == SGX2_ISA_OPC_TEST || i->in.opc == SGX2_ISA_OPC_SMP ||
       i->in.opc == SGX2_ISA_OPC_WDF || i->in.opc == SGX2_ISA_OPC_NOP)
      return true;
   for (unsigned k = 0; k < ARRAY_SIZE(i->src); k++)
      if (i->src[k].file == S2_I || i->src[k].file == S2_O)
         return true;
   return false;
}

/* one key per vreg pair: the first key of each vreg, then its pairs in order */
static void
s2_sched_key_layout(struct s2_ctx *s)
{
   unsigned nv = util_dynarray_num_elements(&s->vregs, struct s2_vreg);
   unsigned total = 0;

   s->vreg_key_base = ralloc_array(s->c, unsigned, MAX2(nv, 1));
   for (unsigned v = 0; v < nv; v++) {
      s->vreg_key_base[v] = total;
      total += DIV_ROUND_UP(s2_vreg(s, v)->size, S2_LANES);
   }
   s->ireg_key_base = total;
   if (s->sched_iregs)
      total += S2_SCHED_IREG_KEYS;
   s->n_keys = MAX2(total, 1);
}

static uint32_t
s2_sched_key(struct s2_ctx *s, const struct s2_ref *r, unsigned pair_off)
{
   struct s2_vreg *v = s2_vreg(s, r->n);
   unsigned np = DIV_ROUND_UP(v->size, S2_LANES);
   unsigned pair = r->comp / S2_LANES;

   if (pair >= np)
      pair = np - 1;
   pair = MIN2(pair + pair_off, np - 1);
   return s->vreg_key_base[r->n] + pair;
}

static void
s2_sched_add_key(uint32_t *keys, unsigned *n, uint32_t key)
{
   for (unsigned k = 0; k < *n; k++)
      if (keys[k] == key)
         return;
   if (*n < S2_SCHED_KEY_MAX)
      keys[(*n)++] = key;
}

/* the read keys and the write key of a scheduled word */
static void
s2_sched_keys(struct s2_ctx *s, struct s2_sched_node *n)
{
   struct s2_ins *i = n->ins;

   for (unsigned k = 0; k < ARRAY_SIZE(i->src); k++) {
      if (i->src[k].file != S2_V)
         continue;
      s2_sched_add_key(n->read, &n->nread,
                       s2_sched_key(s, &i->src[k], S2_SCHED_PAIR_OFF_SELF));
      /* a dot's A operand is a four-register run from one even register */
      if (i->in.opc == SGX2_ISA_OPC_FDP && k == 0)
         s2_sched_add_key(n->read, &n->nread,
                          s2_sched_key(s, &i->src[k], S2_SCHED_PAIR_OFF_NEXT));
   }
   /* (an internal register: a key of its own, s2_sched_ireg_word) */
   if (s->sched_iregs) {
      for (unsigned k = 0; k < ARRAY_SIZE(i->src); k++)
         if (i->src[k].file == S2_I && i->src[k].n < S2_SCHED_IREG_KEYS)
            s2_sched_add_key(n->read, &n->nread, s->ireg_key_base + i->src[k].n);
      if (i->dst.file == S2_I && i->dst.n < S2_SCHED_IREG_KEYS) {
         n->has_write = true;
         n->write = s->ireg_key_base + i->dst.n;
         return;
      }
   }
   n->has_write = i->dst.file == S2_V;
   if (n->has_write)
      n->write = s2_sched_key(s, &i->dst, S2_SCHED_PAIR_OFF_SELF);
}

struct s2_sched_reader {
   unsigned node;
   int next;
};

static void
s2_sched_add_edge(struct util_dynarray *edges, int *head, unsigned from, unsigned to)
{
   struct s2_sched_edge e = {
      .to = to,
      .next = head[from],
   };

   head[from] = util_dynarray_num_elements(edges, struct s2_sched_edge);
   util_dynarray_append_typed(edges, struct s2_sched_edge, e);
}

/* the distinct temporary pairs a word touches (reads or writes) */
static unsigned
s2_sched_touched(const struct s2_sched_node *n, uint32_t *keys)
{
   unsigned nt = 0;

   for (unsigned j = 0; j < n->nread; j++)
      s2_sched_add_key(keys, &nt, n->read[j]);
   if (n->has_write)
      s2_sched_add_key(keys, &nt, n->write);
   return nt;
}

/*
 * How many live pairs issuing node n adds (negative: frees pairs). A pair
 * occupies a register from its first touch to its last touch, as in
 * s2_allocate, so a value is live at entry if it was touched before the
 * region and stays live past it if it is touched after.
 */
static int
s2_sched_delta(const struct s2_sched_node *n, const int *remaining,
               const bool *live_out, const bool *key_live)
{
   int d = 0;
   uint32_t keys[S2_SCHED_KEY_MAX];
   unsigned nt = s2_sched_touched(n, keys);

   for (unsigned j = 0; j < nt; j++) {
      uint32_t key = keys[j];
      bool was = key_live[key];
      bool will = remaining[key] > 1 || live_out[key];
      d += (will ? 1 : 0) - (was ? 1 : 0);
   }
   return d;
}

/*
 * A word is eager when it continues the chain just scheduled. A leaf (which
 * has no temporary predecessors) is eager only when a consumer it feeds has
 * all its non-leaf predecessors scheduled: a leaf is pulled in just before
 * the consumer that needs it, not hoisted for a chain step still far away.
 */
static bool
s2_sched_eager(const struct s2_sched_node *nodes, const int *head,
               struct util_dynarray *edges, const int *rem_nonleaf,
               unsigned *visit, unsigned stamp, unsigned k)
{
   if (!nodes[k].leaf)
      return nodes[k].hot;
   if ((visit[k] >> S2_SCHED_VISIT_SHIFT) == stamp)
      return visit[k] & 1;
   visit[k] = stamp << S2_SCHED_VISIT_SHIFT;
   bool res = false;
   for (int e = head[k]; e >= 0 && !res;
        e = util_dynarray_element(edges, struct s2_sched_edge, e)->next) {
      unsigned to = util_dynarray_element(edges, struct s2_sched_edge, e)->to;
      if (nodes[to].done)
         continue;
      if (!nodes[to].leaf) {
         res = rem_nonleaf[to] == 0;
      } else {
         res = s2_sched_eager(nodes, head, edges, rem_nonleaf, visit, stamp, to);
      }
   }
   visit[k] = (stamp << S2_SCHED_VISIT_SHIFT) | (res ? 1u : 0u);
   return res;
}

static bool
s2_sched_better(const struct s2_sched_node *nodes, const int *head,
                struct util_dynarray *edges, const int *rem_nonleaf,
                unsigned *visit, unsigned stamp,
                const int *remaining, const bool *live_out, const bool *key_live,
                unsigned k, unsigned best, unsigned mode)
{
   int dk = s2_sched_delta(&nodes[k], remaining, live_out, key_live);
   int db = s2_sched_delta(&nodes[best], remaining, live_out, key_live);
   bool ek = s2_sched_eager(nodes, head, edges, rem_nonleaf, visit, stamp, k);
   bool eb = s2_sched_eager(nodes, head, edges, rem_nonleaf, visit, stamp, best);

   if (mode == S2_SCHED_MODE_DEPTH) {
      if (ek != eb)
         return ek;
      if (dk != db)
         return dk < db;
   } else {
      if (dk != db)
         return dk < db;
      if (ek != eb)
         return ek;
   }
   if (nodes[k].depth != nodes[best].depth)
      return nodes[k].depth > nodes[best].depth;
   if (nodes[k].kills != nodes[best].kills)
      return nodes[k].kills > nodes[best].kills;
   return nodes[k].orig < nodes[best].orig;
}

/* What s2_schedule_region keeps of each key, made once for all the regions of an order: a program of many
 * reads has a region between each two, and thousands of words and keys. */
struct s2_sched_scratch {
   /* the first and the last position that touches it (n and 0 for none): ordering a region moves no word
    * across its ends, so they hold for the regions after it too */
   unsigned *first_touch, *last_touch;
   /* a region's own, set for the keys it touches */
   int *last_write, *read_head, *rem_read, *remaining;
   bool *live_out, *key_live;
};

static void
s2_sched_scratch_init(struct s2_ctx *s, struct s2_sched_scratch *x, struct s2_ins *const *arr, unsigned n)
{
   const unsigned nk = s->n_keys;

   x->first_touch = ralloc_array(s->c, unsigned, nk);
   x->last_touch = rzalloc_array(s->c, unsigned, nk);
   x->last_write = ralloc_array(s->c, int, nk);
   x->read_head = ralloc_array(s->c, int, nk);
   x->rem_read = ralloc_array(s->c, int, nk);
   x->remaining = ralloc_array(s->c, int, nk);
   x->live_out = ralloc_array(s->c, bool, nk);
   x->key_live = ralloc_array(s->c, bool, nk);
   for (unsigned k = 0; k < nk; k++)
      x->first_touch[k] = n;
   for (unsigned pos = 0; pos < n; pos++) {
      struct s2_sched_node w = {.ins = arr[pos]};
      uint32_t keys[S2_SCHED_KEY_MAX];

      s2_sched_keys(s, &w);
      const unsigned nt = s2_sched_touched(&w, keys);

      for (unsigned j = 0; j < nt; j++) {
         x->first_touch[keys[j]] = MIN2(x->first_touch[keys[j]], pos);
         x->last_touch[keys[j]] = pos;
      }
   }
}

static void
s2_sched_scratch_free(struct s2_sched_scratch *x)
{
   ralloc_free(x->first_touch);
   ralloc_free(x->last_touch);
   ralloc_free(x->last_write);
   ralloc_free(x->read_head);
   ralloc_free(x->rem_read);
   ralloc_free(x->remaining);
   ralloc_free(x->live_out);
   ralloc_free(x->key_live);
}

/*
 * Order one straight-line run of words (arr[first .. first + count)). Every
 * conflict on a (vreg, pair) keeps its original order; independent words may
 * move. Each word is scored by how many live pairs it adds (a pair is live
 * from its first touch to its last); ties go to the chain just scheduled
 * (hot), so one register pair finishes its chain before the other pair
 * starts, and a leaf word (a constant or input copy with no temporary
 * source) is pulled along with the consumer it feeds. arr is rewritten in
 * place.
 */
static void
s2_schedule_region(struct s2_ctx *s, struct s2_ins **arr, struct s2_sched_scratch *x,
                   unsigned first, unsigned count, unsigned mode)
{
   if (count < 2)
      return;

   struct s2_sched_node *nodes = ralloc_array(s->c, struct s2_sched_node, count);
   memset(nodes, 0, sizeof(*nodes) * count);
   for (unsigned k = 0; k < count; k++) {
      nodes[k].ins = arr[first + k];
      nodes[k].orig = k;
      s2_sched_keys(s, &nodes[k]);
      nodes[k].leaf = nodes[k].nread == 0;
   }

   int *last_write = x->last_write, *read_head = x->read_head;
   int *rem_read = x->rem_read, *remaining = x->remaining;
   bool *live_out = x->live_out, *key_live = x->key_live;

   /* the state of the keys the region touches: no other is looked at */
   for (unsigned k = 0; k < count; k++) {
      uint32_t keys[S2_SCHED_KEY_MAX];
      unsigned nt = s2_sched_touched(&nodes[k], keys);

      for (unsigned j = 0; j < nt; j++) {
         const uint32_t key = keys[j];

         last_write[key] = -1;
         read_head[key] = -1;
         rem_read[key] = 0;
         remaining[key] = 0;
         /* a pair touched before the region is live at entry, one touched after it past it */
         key_live[key] = x->first_touch[key] < first;
         live_out[key] = x->last_touch[key] >= first + count;
      }
   }
   for (unsigned k = 0; k < count; k++) {
      uint32_t keys[S2_SCHED_KEY_MAX];
      unsigned nt = s2_sched_touched(&nodes[k], keys);

      for (unsigned j = 0; j < nt; j++)
         remaining[keys[j]]++;
      for (unsigned j = 0; j < nodes[k].nread; j++)
         rem_read[nodes[k].read[j]]++;
   }
   for (unsigned k = 0; k < count; k++) {
      for (unsigned j = 0; j < nodes[k].nread; j++)
         if (rem_read[nodes[k].read[j]] == 1)
            nodes[k].kills++;
   }

   struct s2_sched_reader *readers =
      ralloc_array(s->c, struct s2_sched_reader, MAX2(count * S2_SCHED_KEY_MAX, 1));
   unsigned n_readers = 0;
   int *head = ralloc_array(s->c, int, count);
   for (unsigned k = 0; k < count; k++)
      head[k] = -1;
   struct util_dynarray edges;
   util_dynarray_init(&edges, s->c);

   for (unsigned k = 0; k < count; k++) {
      for (unsigned j = 0; j < nodes[k].nread; j++) {
         uint32_t key = nodes[k].read[j];

         if (last_write[key] >= 0)
            s2_sched_add_edge(&edges, head, (unsigned)last_write[key], k);
         readers[n_readers] = (struct s2_sched_reader){.node = k, .next = read_head[key]};
         read_head[key] = (int)n_readers++;
      }
      if (!nodes[k].has_write)
         continue;
      uint32_t key = nodes[k].write;

      if (last_write[key] >= 0)
         s2_sched_add_edge(&edges, head, (unsigned)last_write[key], k);
      for (int r = read_head[key]; r >= 0; r = readers[r].next)
         if (readers[r].node != k)
            s2_sched_add_edge(&edges, head, readers[r].node, k);
      read_head[key] = -1;
      last_write[key] = (int)k;
   }

   int *rem_nonleaf = ralloc_array(s->c, int, count);
   for (unsigned k = 0; k < count; k++)
      rem_nonleaf[k] = 0;
   for (unsigned k = 0; k < count; k++) {
      int e = head[k];
      for (; e >= 0; e = util_dynarray_element(&edges, struct s2_sched_edge, e)->next) {
         unsigned to = util_dynarray_element(&edges, struct s2_sched_edge, e)->to;
         nodes[to].indeg++;
         if (!nodes[k].leaf)
            rem_nonleaf[to]++;
      }
   }
   /* a word with no predecessor starts its chain */
   for (unsigned k = 0; k < count; k++)
      if (nodes[k].indeg == 0)
         nodes[k].hot = true;
   /* chain depth: leaves do not add a step (they are pulled in by eagerness) */
   for (unsigned k = 0; k < count; k++) {
      if (nodes[k].leaf)
         continue;
      int e = head[k];
      for (; e >= 0; e = util_dynarray_element(&edges, struct s2_sched_edge, e)->next) {
         unsigned to = util_dynarray_element(&edges, struct s2_sched_edge, e)->to;
         if (!nodes[to].leaf)
            nodes[to].depth = MAX2(nodes[to].depth, nodes[k].depth + 1);
      }
   }
   /* a leaf goes along with the deepest consumer waiting for it (reverse
    * order: edges point forward, so a leaf's successor leaves are set first) */
   for (int k = (int)count - 1; k >= 0; k--) {
      if (!nodes[k].leaf)
         continue;
      int e = head[k];
      for (; e >= 0; e = util_dynarray_element(&edges, struct s2_sched_edge, e)->next) {
         unsigned to = util_dynarray_element(&edges, struct s2_sched_edge, e)->to;
         nodes[k].depth = MAX2(nodes[k].depth, nodes[to].depth);
      }
   }

   struct s2_ins **out = ralloc_array(s->c, struct s2_ins *, count);
   unsigned *eager_visit = ralloc_array(s->c, unsigned, count);
   memset(eager_visit, 0, sizeof(*eager_visit) * count);
   /* the words no word left depends on (s2_sched_better is a total order: which of them is
    * looked at first doesn't matter) */
   unsigned *ready = ralloc_array(s->c, unsigned, count), n_ready = 0;
   for (unsigned k = 0; k < count; k++)
      if (!nodes[k].indeg)
         ready[n_ready++] = k;
   for (unsigned step = 0; step < count; step++) {
      int best = -1;
      unsigned stamp = step + 1, best_at = 0;

      for (unsigned r = 0; r < n_ready; r++) {
         const unsigned k = ready[r];

         if (best < 0 ||
             s2_sched_better(nodes, head, &edges, rem_nonleaf, eager_visit, stamp,
                             remaining, live_out, key_live, k, (unsigned)best, mode))
            best = (int)k, best_at = r;
      }
      if (best < 0) {
         /* a cycle (should not happen): keep the original order */
         for (unsigned k = 0; k < count; k++)
            out[k] = nodes[k].ins;
         break;
      }
      nodes[best].done = true;
      ready[best_at] = ready[--n_ready];
      out[step] = nodes[best].ins;
      uint32_t keys[S2_SCHED_KEY_MAX];
      unsigned nt = s2_sched_touched(&nodes[best], keys);
      for (unsigned j = 0; j < nt; j++) {
         uint32_t key = keys[j];

         remaining[key]--;
         key_live[key] = remaining[key] > 0 || live_out[key];
      }

      for (int e = head[best]; e >= 0;
           e = util_dynarray_element(&edges, struct s2_sched_edge, e)->next) {
         unsigned to = util_dynarray_element(&edges, struct s2_sched_edge, e)->to;
         if (!--nodes[to].indeg)
            ready[n_ready++] = to;
         nodes[to].hot = true;
         if (!nodes[best].leaf)
            rem_nonleaf[to]--;
      }
   }
   for (unsigned k = 0; k < count; k++)
      arr[first + k] = out[k];
}

static void
s2_schedule_order(struct s2_ctx *s, struct s2_ins **arr, unsigned n,
                  unsigned mode, bool sched_testmask)
{
   struct s2_sched_scratch x;
   unsigned start = 0;

   s2_sched_scratch_init(s, &x, arr, n);
   for (unsigned at = 0; at <= n; at++) {
      bool barrier = at == n || s2_sched_barrier(s, arr[at], sched_testmask);

      if (barrier && at > start) {
         s2_schedule_region(s, arr, &x, start, at - start, mode);
         start = at + 1;
      } else if (barrier) {
         start = at + 1;
      }
   }
   s2_sched_scratch_free(&x);
}

struct s2_sched_variant {
   unsigned mode;
   bool sched_testmask;
};

struct s2_sched_ptr {
   struct s2_ins *ins;
   unsigned idx;
};

static int
s2_cmp_sched_ptr(const void *a, const void *b)
{
   const struct s2_sched_ptr *x = a, *y = b;

   if ((uintptr_t)x->ins < (uintptr_t)y->ins)
      return -1;
   if ((uintptr_t)x->ins > (uintptr_t)y->ins)
      return 1;
   return 0;
}

static unsigned
s2_sched_ptr_index(const struct s2_sched_ptr *map, unsigned n, const struct s2_ins *ins)
{
   unsigned lo = 0, hi = n;

   while (lo < hi) {
      unsigned mid = lo + (hi - lo) / 2;
      if ((uintptr_t)map[mid].ins < (uintptr_t)ins)
         lo = mid + 1;
      else
         hi = mid;
   }
   return map[lo].idx;
}

/* the scheduler's shortcuts, which change its time and not its result; off with
 * SGX_COMPILER_DEBUG2=slowsched */
static bool
s2_fast_sched(const struct s2_ctx *s)
{
   return !sgx_debug2(s->c, SGX_DBG2_SLOW_SCHED);
}

/* the evaluator: the allocator's liveness and placement over a given order */
struct s2_eval {
   struct s2_ctx *s;
   struct s2_sched_node *nodes;
   unsigned n, nv, nk, max_units;
   int *first, *last;
   int *label_at;
   struct s2_unit *units;
   /* the relocation search's (s2_search_start), NULL without it */
   struct s2_search *search;
};

/* what each pair of temporaries holds: whether a unit still needs it, the unit that had it last
 * and which of its pairs that was */
struct s2_search_state {
   uint64_t held;
   int16_t unit[SGX2_ISA_PSRC_NUM_MASK + 1];
   uint8_t pair[SGX2_ISA_PSRC_NUM_MASK + 1];
};
static_assert(SGX2_ISA_PSRC_NUM_MASK + 1 == 64, "a bit of s2_search_state.held a pair");
#define S2_SEARCH_UNITS_MAX INT16_MAX
#define S2_SEARCH_SIG_BITS  64u

/*
 * What the relocation search keeps of the order it has, so that a move costs only what it
 * changes. A move takes a block past words of its own straight run, so only the ranges of the
 * pairs those words touch change, and only within the positions it spans: the sum of the ranges
 * follows from them alone, and the pairs live across the gap between two words outside the span
 * stay. Those gaps bound the temporaries from below, and most moves are refused by the bound.
 */
struct s2_search {
   int *base_last;     /* per key: the last touch, a loop's extension left out */
   int *span_first;    /* per key: its first and last position in the move's span */
   int *span_last;
   unsigned *stamp;    /* per key: the move that last touched it */
   unsigned n_moves;   /* the stamps given */
   uint32_t *keys;     /* the keys in the move's span */
   int *save_first, *save_last; /* their ranges before it */
   unsigned *gap_before; /* per position: the most pairs live across a gap before it */
   unsigned *gap_after;  /* ... and across the gap after it or a later one */
   /* the units, in the vregs' order (s2_eval.units) */
   unsigned n_units;
   int *unit_of_key;   /* per key: the unit that holds it, -1 an internal register's */
   unsigned *unit_key; /* per unit: its first key */
   int *unit_at;       /* per position: the first unit that starts there, -1 none */
   int *unit_next;
   /* the placement, per position (one past the last word too) */
   struct s2_search_state *state; /* what the pairs hold before it */
   unsigned *top_before; /* the temporaries the units before it took */
   unsigned *top_after;  /* those the units from it on took */
   uint64_t *ends; /* per position: the pairs held that a unit needs last there (0 between placements) */
   /* per word: a bit of each key it touches, and of the one it writes (two words that share no
    * bit share no key) */
   uint64_t *touch_sig, *write_sig;
};

static bool s2_inplace_ok(const struct s2_ctx *s, const struct s2_ins *i, const struct s2_vreg *v,
                          unsigned pair, const struct s2_vreg *holder, unsigned hpair);

static void
s2_eval_init(struct s2_eval *e, struct s2_ctx *s, struct s2_ins **arr, unsigned n)
{
   e->s = s;
   e->n = n;
   e->search = NULL;
   e->nv = util_dynarray_num_elements(&s->vregs, struct s2_vreg);
   e->nk = s->n_keys;
   e->nodes = ralloc_array(s->c, struct s2_sched_node, n);
   memset(e->nodes, 0, sizeof(*e->nodes) * n);
   for (unsigned k = 0; k < n; k++) {
      e->nodes[k].ins = arr[k];
      e->nodes[k].orig = k;
      s2_sched_keys(s, &e->nodes[k]);
      e->nodes[k].leaf = e->nodes[k].nread == 0;
      e->nodes[k].barrier = s2_sched_barrier(s, arr[k], true);
   }
   e->first = ralloc_array(s->c, int, e->nk);
   e->last = ralloc_array(s->c, int, e->nk);
   e->label_at = ralloc_array(s->c, int, MAX2(s->n_labels, 1));
   for (unsigned k = 0; k < n; k++)
      if (arr[k]->kind == S2_INS_LABEL)
         e->label_at[arr[k]->label] = (int)k;
   e->max_units = 0;
   for (unsigned v = 0; v < e->nv; v++)
      e->max_units += DIV_ROUND_UP(s2_vreg(s, v)->size, S2_LANES);
   e->units = ralloc_array(s->c, struct s2_unit, MAX2(e->max_units, 1));
}

/* the temporaries the allocator would need for this instruction order;
 * *area_out (if not NULL) gets the sum of the pair live ranges */
static unsigned
s2_eval_top(struct s2_eval *e, const unsigned *order, unsigned *area_out)
{
   struct s2_ctx *s = e->s;
   unsigned n = e->n, nk = e->nk, nv = e->nv;

   for (unsigned k = 0; k < nk; k++) {
      e->first[k] = -1;
      e->last[k] = -1;
   }
   for (unsigned pos = 0; pos < n; pos++) {
      struct s2_sched_node *nd = &e->nodes[order[pos]];

      for (unsigned j = 0; j < nd->nread; j++) {
         uint32_t key = nd->read[j];
         if (e->first[key] < 0)
            e->first[key] = (int)pos;
         e->last[key] = (int)pos;
      }
      if (nd->has_write) {
         uint32_t key = nd->write;
         if (e->first[key] < 0)
            e->first[key] = (int)pos;
         e->last[key] = (int)pos;
      }
   }
   for (bool moved = s->n_loops > 0; moved;) {
      moved = false;
      for (unsigned k = 0; k < s->n_loops; k++) {
         int head = e->label_at[s->loops[k].head], exit = e->label_at[s->loops[k].exit];
         for (unsigned key = 0; key < nk; key++)
            if (e->first[key] >= 0 && e->first[key] < head &&
                e->last[key] >= head && e->last[key] < exit) {
               e->last[key] = exit;
               moved = true;
            }
      }
   }

   if (area_out) {
      unsigned area = 0;
      for (unsigned key = 0; key < nk; key++)
         if (e->first[key] >= 0)
            area += (unsigned)(e->last[key] - e->first[key] + 1);
      *area_out = area;
   }

   unsigned m = 0;
   for (unsigned v = 0; v < nv; v++) {
      struct s2_vreg *r = s2_vreg(s, v);
      unsigned np = DIV_ROUND_UP(r->size, S2_LANES);
      unsigned minp = r->min_reg / S2_LANES;

      if (r->contig) {
         int first = -1, last = -1;
         for (unsigned j = 0; j < np; j++) {
            uint32_t key = s->vreg_key_base[v] + j;
            if (e->first[key] >= 0) {
               if (first < 0 || e->first[key] < first)
                  first = e->first[key];
               if (last < 0 || e->last[key] > last)
                  last = e->last[key];
            }
         }
         if (first >= 0)
            e->units[m++] = (struct s2_unit){.v = r, .j = 0, .np = np,
                                             .first = first, .last = last,
                                             .minp = minp};
      } else {
         for (unsigned j = 0; j < np; j++) {
            uint32_t key = s->vreg_key_base[v] + j;
            if (e->first[key] >= 0)
               e->units[m++] = (struct s2_unit){.v = r, .j = j, .np = 1,
                                                .first = e->first[key],
                                                .last = e->last[key],
                                                .minp = minp};
         }
      }
   }
   qsort(e->units, m, sizeof(*e->units), s2_cmp_unit_first);

   int busy[SGX2_ISA_PSRC_NUM_MASK + 1];
   for (unsigned p = 0; p < ARRAY_SIZE(busy); p++)
      busy[p] = -1;
   /* the vreg pair each pair holds (s2_inplace_ok) */
   const struct s2_vreg *hold_v[ARRAY_SIZE(busy)] = {0};
   unsigned hold_j[ARRAY_SIZE(busy)] = {0};
   unsigned top = 0;
   for (unsigned k = 0; k < m; k++) {
      struct s2_unit *u = &e->units[k];
      unsigned np = u->np, p;

      for (p = u->minp; p + np <= ARRAY_SIZE(busy); p++) {
         bool free = true;
         for (unsigned j = 0; j < np; j++)
            free &= busy[p + j] < u->first ||
                    (busy[p + j] == u->first && np == 1 && (unsigned)u->first < n &&
                     s2_inplace_ok(s, e->nodes[order[u->first]].ins, u->v, u->j,
                                   hold_v[p + j], hold_j[p + j]));
         if (free)
            break;
      }
      if (p + np > ARRAY_SIZE(busy))
         return S2_NO_PLACEMENT;
      for (unsigned j = 0; j < np; j++) {
         busy[p + j] = u->last;
         hold_v[p + j] = u->v;
         hold_j[p + j] = u->j + j;
         top = MAX2(top, (p + j + 1) * S2_LANES);
      }
   }
   return top;
}

/* the keys s2_eval_top counts a word as touching (its reads, then its write, perhaps twice) */
static unsigned
s2_search_keys(const struct s2_sched_node *n, uint32_t keys[S2_SCHED_KEY_MAX + 1])
{
   memcpy(keys, n->read, sizeof(*keys) * n->nread);
   if (n->has_write)
      keys[n->nread] = n->write;
   return n->nread + n->has_write;
}

/* whether two words conflict on a temporary pair (one of them writes it) */
static bool
s2_sched_conflict(const struct s2_sched_node *a, const struct s2_sched_node *b)
{
   uint32_t ka[S2_SCHED_KEY_MAX], kb[S2_SCHED_KEY_MAX];
   unsigned na = s2_sched_touched(a, ka), nb = s2_sched_touched(b, kb);

   if (a->has_write)
      for (unsigned j = 0; j < nb; j++)
         if (kb[j] == a->write)
            return true;
   if (b->has_write)
      for (unsigned j = 0; j < na; j++)
         if (ka[j] == b->write)
            return true;
   return false;
}

static bool
s2_sched_score_better(unsigned top, unsigned area, unsigned best_top, unsigned best_area)
{
   return top < best_top || (top == best_top && area < best_area);
}

/* move the len words at order[pos .. pos+len) so they start at target */
static void
s2_sched_move_block(unsigned *order, unsigned pos, unsigned len, unsigned target)
{
   unsigned block[S2_SCHED_SEARCH_BLOCK_MAX];

   for (unsigned k = 0; k < len; k++)
      block[k] = order[pos + k];
   if (target > pos) {
      for (unsigned j = pos; j < target; j++)
         order[j] = order[j + len];
   } else if (target < pos) {
      for (unsigned j = pos; j-- > target;)
         order[j + len] = order[j];
   }
   for (unsigned k = 0; k < len; k++)
      order[target + k] = block[k];
}

static bool
s2_sched_block_conflict(const struct s2_eval *e, const unsigned *order,
                        unsigned pos, unsigned len, unsigned j)
{
   const struct s2_search *q = e->search;

   if (q) {
      uint64_t touch = 0, write = 0;

      for (unsigned k = 0; k < len; k++) {
         touch |= q->touch_sig[order[pos + k]];
         write |= q->write_sig[order[pos + k]];
      }
      if (!(touch & q->write_sig[order[j]]) && !(write & q->touch_sig[order[j]]))
         return false;
   }
   for (unsigned k = 0; k < len; k++)
      if (s2_sched_conflict(&e->nodes[order[pos + k]], &e->nodes[order[j]]))
         return true;
   return false;
}

/* a key's last touch with the loops' extension (s2_eval_top's, for one key) */
static int
s2_search_loop_last(const struct s2_eval *e, int first, int last)
{
   const struct s2_ctx *s = e->s;

   for (bool moved = s->n_loops > 0; moved;) {
      moved = false;
      for (unsigned k = 0; k < s->n_loops; k++) {
         const int head = e->label_at[s->loops[k].head], exit = e->label_at[s->loops[k].exit];

         if (first >= 0 && first < head && last >= head && last < exit) {
            last = exit;
            moved = true;
         }
      }
   }
   return last;
}

/* unit k's range from its keys' ranges */
static void
s2_search_unit_range(struct s2_eval *e, unsigned k)
{
   struct s2_unit *u = &e->units[k];
   const unsigned base = e->search->unit_key[k];

   u->first = u->last = -1;
   for (unsigned j = 0; j < u->np; j++) {
      const int first = e->first[base + j], last = e->last[base + j];

      if (first < 0)
         continue;
      u->first = u->first < 0 ? first : MIN2(u->first, first);
      u->last = MAX2(u->last, last);
   }
}

/* unit k among those that start at one position: in the vregs' order (as s2_eval_top's stable
 * sort leaves them) */
static void
s2_search_link(struct s2_search *q, unsigned k, int first)
{
   int *at = &q->unit_at[first];

   while (*at >= 0 && *at < (int)k)
      at = &q->unit_next[*at];
   q->unit_next[k] = *at;
   *at = (int)k;
}

/* whether the pairs held before pos are those of the order recorded, by the same units */
static bool
s2_search_same_state(const struct s2_search_state *a, const struct s2_search_state *b)
{
   if (a->held != b->held)
      return false;
   u_foreach_bit64 (p, a->held)
      if (a->unit[p] != b->unit[p] || a->pair[p] != b->pair[p])
         return false;
   return true;
}

/* s2_eval_top's placement of the units that start at lo or later, from the state before lo:
 * the temporaries the program needs, or S2_NO_PLACEMENT as soon as they are more than limit.
 * With record, each position's state is kept; else the placement ends where the pairs, past hi,
 * hold what they did in the order recorded (the ranges past hi are the same) */
static unsigned
s2_search_place(struct s2_eval *e, const unsigned *order, unsigned lo, unsigned hi,
                unsigned limit, bool record)
{
   struct s2_search *q = e->search;
   struct s2_search_state st = q->state[lo];
   unsigned top = q->top_before[lo], pos;

   u_foreach_bit64 (p, st.held)
      q->ends[e->units[st.unit[p]].last] |= BITFIELD64_BIT(p);
   for (pos = lo; pos < e->n; pos++) {
      unsigned here = 0;

      if (record) {
         q->state[pos] = st;
         q->top_before[pos] = top;
      } else if (pos > hi && s2_search_same_state(&st, &q->state[pos])) {
         top = MAX2(top, q->top_after[pos]);
         if (top > limit)
            top = S2_NO_PLACEMENT;
         break;
      }
      for (int k = q->unit_at[pos]; k >= 0; k = q->unit_next[k]) {
         const struct s2_unit *u = &e->units[k];
         const unsigned np = u->np;
         uint64_t free = ~st.held;

         for (unsigned j = 1; j < np; j++)
            free &= ~st.held >> j;
         if (np == 1)
            u_foreach_bit64 (p, q->ends[pos] & ~BITFIELD64_MASK(u->minp)) {
               if (free & BITFIELD64_MASK(p) & ~BITFIELD64_MASK(u->minp))
                  break;
               if (s2_inplace_ok(e->s, e->nodes[order[pos]].ins, u->v, u->j,
                                 e->units[st.unit[p]].v, st.pair[p])) {
                  free |= BITFIELD64_BIT(p);
                  break;
               }
            }
         free &= ~BITFIELD64_MASK(u->minp);
         const unsigned p = free ? (unsigned)ffsll(free) - 1 : 0;

         if (!free || (p + np) * S2_LANES > limit) {
            top = S2_NO_PLACEMENT;
            goto done;
         }
         const uint64_t pairs = BITFIELD64_MASK(np) << p;

         for (unsigned j = 0; j < np; j++) {
            st.unit[p + j] = (int16_t)k;
            st.pair[p + j] = (uint8_t)(u->j + j);
         }
         st.held |= pairs;
         q->ends[pos] &= ~pairs;
         q->ends[u->last] |= pairs;
         here = MAX2(here, (p + np) * S2_LANES);
      }
      top = MAX2(top, here);
      if (record)
         q->top_after[pos] = here;
      st.held &= ~q->ends[pos];
      q->ends[pos] = 0;
   }
done:
   /* (what is still held ends later) */
   u_foreach_bit64 (p, st.held)
      q->ends[e->units[st.unit[p]].last] = 0;
   if (record) {
      q->top_after[e->n] = 0;
      for (pos = e->n; pos-- > 0;)
         q->top_after[pos] = MAX2(q->top_after[pos], q->top_after[pos + 1]);
   }
   return top;
}

/* the search's record of the order it goes on from */
static void
s2_search_refresh(struct s2_eval *e, const unsigned *order)
{
   struct s2_search *q = e->search;

   for (unsigned key = 0; key < e->nk; key++)
      e->first[key] = q->base_last[key] = -1;
   for (unsigned pos = 0; pos < e->n; pos++) {
      uint32_t keys[S2_SCHED_KEY_MAX + 1];
      const unsigned nt = s2_search_keys(&e->nodes[order[pos]], keys);

      for (unsigned j = 0; j < nt; j++) {
         if (e->first[keys[j]] < 0)
            e->first[keys[j]] = (int)pos;
         q->base_last[keys[j]] = (int)pos;
      }
   }
   for (unsigned key = 0; key < e->nk; key++)
      e->last[key] = s2_search_loop_last(e, e->first[key], q->base_last[key]);

   /* the units by where they start, and the pairs live across each gap (a unit's first word to
    * its last) from their changes */
   int *change = q->span_first; /* (scratch here: s2_search_start's size is enough) */
   int live = 0;
   unsigned most = 0;

   memset(change, 0, sizeof(*change) * e->n);
   memset(q->unit_at, -1, sizeof(*q->unit_at) * e->n);
   for (unsigned k = q->n_units; k-- > 0;) {
      const struct s2_unit *u = &e->units[k];

      s2_search_unit_range(e, k);
      if (u->first < 0)
         continue;
      s2_search_link(q, k, u->first);
      change[u->first] += (int)u->np;
      change[u->last] -= (int)u->np;
   }
   for (unsigned pos = 0; pos < e->n; pos++) {
      q->gap_before[pos] = most;
      live += change[pos];
      q->gap_after[pos] = (unsigned)live;
      most = MAX2(most, (unsigned)live);
   }
   for (unsigned pos = e->n - 1; pos-- > 0;)
      q->gap_after[pos] = MAX2(q->gap_after[pos], q->gap_after[pos + 1]);
   s2_search_place(e, order, 0, 0, S2_NO_PLACEMENT, true);
}

static void
s2_search_start(struct s2_eval *e, const unsigned *order)
{
   const unsigned n = e->n, nk = e->nk, n_span = MAX2(n, nk);

   if (!n || e->max_units > S2_SEARCH_UNITS_MAX)
      return;
   struct s2_search *q = rzalloc(e->s->c, struct s2_search);

   q->base_last = ralloc_array(q, int, nk);
   q->span_first = ralloc_array(q, int, n_span);
   q->span_last = ralloc_array(q, int, nk);
   q->stamp = rzalloc_array(q, unsigned, nk);
   q->keys = ralloc_array(q, uint32_t, nk);
   q->save_first = ralloc_array(q, int, nk);
   q->save_last = ralloc_array(q, int, nk);
   q->gap_before = ralloc_array(q, unsigned, n);
   q->gap_after = ralloc_array(q, unsigned, n);
   q->unit_of_key = ralloc_array(q, int, nk);
   q->unit_key = ralloc_array(q, unsigned, MAX2(e->max_units, 1));
   q->unit_at = ralloc_array(q, int, n);
   q->unit_next = ralloc_array(q, int, MAX2(e->max_units, 1));
   q->state = ralloc_array(q, struct s2_search_state, n + 1);
   q->top_before = ralloc_array(q, unsigned, n + 1);
   q->top_after = ralloc_array(q, unsigned, n + 1);
   q->ends = rzalloc_array(q, uint64_t, n);
   q->touch_sig = rzalloc_array(q, uint64_t, n);
   q->write_sig = rzalloc_array(q, uint64_t, n);
   memset(&q->state[0], 0, sizeof(q->state[0]));
   q->top_before[0] = 0;
   memset(q->unit_of_key, -1, sizeof(*q->unit_of_key) * nk);
   for (unsigned v = 0; v < e->nv; v++) {
      struct s2_vreg *r = s2_vreg(e->s, v);
      const unsigned pairs = DIV_ROUND_UP(r->size, S2_LANES), np = r->contig ? pairs : 1;

      for (unsigned j = 0; j < pairs; j += np) {
         for (unsigned i = 0; i < np; i++)
            q->unit_of_key[e->s->vreg_key_base[v] + j + i] = (int)q->n_units;
         q->unit_key[q->n_units] = e->s->vreg_key_base[v] + j;
         e->units[q->n_units++] =
            (struct s2_unit){.v = r, .j = j, .np = np, .minp = r->min_reg / S2_LANES};
      }
   }
   for (unsigned k = 0; k < n; k++) {
      uint32_t keys[S2_SCHED_KEY_MAX + 1];
      const unsigned nt = s2_search_keys(&e->nodes[k], keys);

      for (unsigned j = 0; j < nt; j++)
         q->touch_sig[k] |= BITFIELD64_BIT(keys[j] % S2_SEARCH_SIG_BITS);
      if (e->nodes[k].has_write)
         q->write_sig[k] = BITFIELD64_BIT(e->nodes[k].write % S2_SEARCH_SIG_BITS);
   }
   e->search = q;
   s2_search_refresh(e, order);
}

/* the units of the move's keys where e->first and e->last now put them: every unit that starts
 * in the span [lo, hi] is one of theirs */
static void
s2_search_relink(struct s2_eval *e, unsigned lo, unsigned hi, unsigned nt)
{
   struct s2_search *q = e->search;

   memset(&q->unit_at[lo], -1, sizeof(*q->unit_at) * (hi - lo + 1));
   for (unsigned j = 0; j < nt; j++) {
      const int k = q->unit_of_key[q->keys[j]];

      if (k < 0)
         continue;
      const struct s2_unit *u = &e->units[k];

      s2_search_unit_range(e, (unsigned)k);
      if (u->first < (int)lo)
         continue;
      /* (a unit of several keys is linked once) */
      bool linked = false;
      for (int i = q->unit_at[u->first]; i >= 0 && !linked; i = q->unit_next[i])
         linked = i == k;
      if (!linked)
         s2_search_link(q, (unsigned)k, u->first);
   }
}

/* the move of the len words at pos to target, taken (true, *top and *area its own) when
 * s2_sched_score_better says so of what s2_eval_top would give; else the order is as it was */
static bool
s2_search_move(struct s2_eval *e, unsigned *order, unsigned pos, unsigned len, unsigned target,
               unsigned *top, unsigned *area)
{
   struct s2_search *q = e->search;
   const unsigned lo = MIN2(pos, target), hi = MAX2(pos, target) + len - 1;
   const int block_by = (int)target - (int)pos, other_by = target > pos ? -(int)len : (int)len;
   const unsigned stamp = ++q->n_moves;
   unsigned nt = 0, a = *area;

   for (unsigned at = lo; at <= hi; at++) {
      const int to = (int)at + (at >= pos && at < pos + len ? block_by : other_by);
      uint32_t keys[S2_SCHED_KEY_MAX + 1];
      const unsigned nk = s2_search_keys(&e->nodes[order[at]], keys);

      for (unsigned j = 0; j < nk; j++) {
         const uint32_t key = keys[j];

         if (q->stamp[key] != stamp) {
            q->stamp[key] = stamp;
            q->keys[nt++] = key;
            q->span_first[key] = q->span_last[key] = to;
            continue;
         }
         q->span_first[key] = MIN2(q->span_first[key], to);
         q->span_last[key] = MAX2(q->span_last[key], to);
      }
   }
   for (unsigned j = 0; j < nt; j++) {
      const uint32_t key = q->keys[j];
      const int first = e->first[key] < (int)lo ? e->first[key] : q->span_first[key];
      const int base = q->base_last[key] > (int)hi ? q->base_last[key] : q->span_last[key];

      q->span_first[key] = first;
      q->span_last[key] = s2_search_loop_last(e, first, base);
      a += (unsigned)((q->span_last[key] - first) - (e->last[key] - e->first[key]));
   }

   /* better: fewer temporaries, or as many and shorter ranges */
   const unsigned limit = a < *area ? *top : *top - 1;

   if (MAX2(q->gap_before[lo], q->gap_after[hi]) * S2_LANES > limit || q->top_before[lo] > limit)
      return false;
   for (unsigned j = 0; j < nt; j++) {
      const uint32_t key = q->keys[j];

      q->save_first[j] = e->first[key];
      q->save_last[j] = e->last[key];
      e->first[key] = q->span_first[key];
      e->last[key] = q->span_last[key];
   }
   s2_sched_move_block(order, pos, len, target);
   s2_search_relink(e, lo, hi, nt);
   const unsigned t = s2_search_place(e, order, lo, hi, limit, false);

   if (t == S2_NO_PLACEMENT) {
      s2_sched_move_block(order, target, len, pos);
      for (unsigned j = 0; j < nt; j++) {
         e->first[q->keys[j]] = q->save_first[j];
         e->last[q->keys[j]] = q->save_last[j];
      }
      s2_search_relink(e, lo, hi, nt);
      return false;
   }
   *top = t;
   *area = a;
   s2_search_refresh(e, order);
   return true;
}

/*
 * A bounded descent over relocations of pure words, used when the greedy
 * orders still leave the program past its register budget. A block of one to
 * a few words may move to the latest or earliest place that keeps every
 * conflict's order and does not cross a barrier, so control flow and
 * implicit effects keep their places. A move is taken when the allocator
 * would need fewer temporaries, or the same temporaries with shorter total
 * live ranges (which walks a plateau until a long-lived definition passes the
 * peak).
 */
static void
s2_sched_local_search(struct s2_eval *e, unsigned *order, unsigned *top_io, unsigned budget)
{
   unsigned n = e->n, top = *top_io, evals = 0, area = 0;
   const unsigned words_evals = (unsigned)(debug_get_option_sgx_sched_search_words() / MAX2(n, 1u));
   const unsigned evals_max = MIN2(S2_SCHED_SEARCH_EVALS_MAX, words_evals);

   s2_eval_top(e, order, &area);
   if (s2_fast_sched(e->s))
      s2_search_start(e, order);
   for (unsigned move = 0; move < S2_SCHED_SEARCH_MOVES_MAX && top > budget &&
                            evals < evals_max; move++) {
      bool improved = false;

      for (unsigned len = 1; len <= S2_SCHED_SEARCH_BLOCK_MAX && !improved; len++) {
         for (unsigned pos = 0; pos + len <= n && !improved && evals < words_evals; pos++) {
            bool ok = true;
            for (unsigned k = 0; k < len; k++)
               ok &= !e->nodes[order[pos + k]].barrier;
            if (!ok)
               continue;

            for (unsigned dir = 0; dir < S2_SCHED_SEARCH_DIRS && !improved; dir++) {
               unsigned crossed = 0;

               if (dir == 0) {
                  for (unsigned j = pos + len; j < n; j++) {
                     if (e->nodes[order[j]].barrier ||
                         s2_sched_block_conflict(e, order, pos, len, j))
                        break;
                     crossed++;
                  }
               } else {
                  for (unsigned j = pos; j-- > 0;) {
                     if (e->nodes[order[j]].barrier ||
                         s2_sched_block_conflict(e, order, pos, len, j))
                        break;
                     crossed++;
                  }
               }
               if (!crossed)
                  continue;
               unsigned target = dir == 0 ? pos + crossed : pos - crossed;
               if (e->search) {
                  evals++;
                  improved = s2_search_move(e, order, pos, len, target, &top, &area);
                  continue;
               }
               s2_sched_move_block(order, pos, len, target);
               unsigned t, a;
               t = s2_eval_top(e, order, &a);
               evals++;
               if (s2_sched_score_better(t, a, top, area)) {
                  top = t;
                  area = a;
                  improved = true;
                  break;
               }
               s2_sched_move_block(order, target, len, pos);
            }
         }
      }
      if (!improved)
         break;
   }
   *top_io = top;
}
/* the pixel task's window: sgx_compile_options.pixel_window_regs, else the field's 96 */
static unsigned
s2_pixel_window_regs(const struct s2_ctx *s)
{
   unsigned w = s->c->opts->pixel_window_regs;

   return w ? MIN2(w, S2_WINDOW_MAX_REGS) : S2_WINDOW_MAX_REGS;
}

/* the temporaries a program may use before its task's window is full */
static unsigned
s2_sched_budget(struct s2_ctx *s)
{
   struct sgx_ctx *c = s->c;

   if (c->stage == MESA_SHADER_VERTEX)
      return S2_VERTEX_MAX_TEMPS;
   const bool tex = s->n_dep && !sgx_debug2(c, SGX_DBG2_NO_TEX_BUDGET);
   unsigned window = MIN2(s2_pixel_window_regs(s), tex ? S2_SCHED_TEX_WINDOW_REGS : S2_SCHED_WINDOW_REGS);
   unsigned pa = MAX2(c->n_pa_inputs, S2_WINDOW_PA_PAIR_REGS);

   /* (with dependent reads, every pa the task holds: a merged sample's texel, the reads' pairs) */
   if (tex)
      pa = MAX2(MAX2(pa, s->pds_tex ? s2_pds_merge_pa(s) : 0), s->dep_pa_top);
   return pa >= window ? 0 : window - pa;
}

/*
 * The late order (with dead-pa reuse, not SGX_COMPILER_DEBUG2=nopareuse): each straight run
 * between barriers with its words as late as the words that read them allow. From the run's
 * end, of the words no word left in the run depends on, the earliest in the order given goes
 * last. Work that needs nothing of a long chain (jellyfish's alpha beside its color sums)
 * then runs after the chain, when the texel's registers are free again and the iterated
 * values it reads are dead. The schedule keeps it when the allocator itself, dead pa counted,
 * places it in fewer temporaries (s2_schedule): s2_eval_top counts r alone.
 */
static void s2_liveness(struct s2_ctx *s);
static unsigned s2_place(struct s2_ctx *s, bool apply);

/* a run of fewer words has no order to choose */
#define S2_SCHED_LATE_MIN_INS 2u
/* the orders s2_late_again tries: the late order, the texel-first order */
#define S2_LATE_AGAIN_LATE 0u
#define S2_LATE_AGAIN_TEXEL_FIRST 1u
#define S2_LATE_AGAIN_ORDERS 2u

static void
s2_schedule_late(struct s2_ctx *s, struct s2_ins **arr, unsigned n)
{
   int *key_touch = ralloc_array(s->c, int, s->n_keys); /* a key's last word in the region so far */
   unsigned start = 0;

   for (unsigned at = 0; at <= n; at++) {
      if (at < n && !s2_sched_barrier(s, arr[at], true))
         continue;
      const unsigned count = at - start;

      if (count >= S2_SCHED_LATE_MIN_INS) {
         struct s2_sched_node *nd = rzalloc_array(s->c, struct s2_sched_node, count);
         unsigned *nsucc = rzalloc_array(s->c, unsigned, count);
         struct s2_ins **out = ralloc_array(s->c, struct s2_ins *, count);

         for (unsigned k = 0; k < count; k++) {
            nd[k].ins = arr[start + k];
            s2_sched_keys(s, &nd[k]);
         }
         /* the words before each it conflicts with (s2_sched_conflict: a key both touch and one
          * writes), found through the keys' words, not by trying each two words */
         struct util_dynarray edges;
         int *pred = ralloc_array(s->c, int, count);
         unsigned *seen = rzalloc_array(s->c, unsigned, count); /* by the word b: b + 1 */
         BITSET_WORD *ready = rzalloc_array(s->c, BITSET_WORD, BITSET_WORDS(count));
         struct s2_sched_reader *touch =
            ralloc_array(s->c, struct s2_sched_reader, count * S2_SCHED_KEY_MAX);
         unsigned n_touch = 0;

         util_dynarray_init(&edges, s->c);
         for (unsigned b = 0; b < count; b++) {
            uint32_t keys[S2_SCHED_KEY_MAX];
            const unsigned nt = s2_sched_touched(&nd[b], keys);

            for (unsigned j = 0; j < nt; j++)
               key_touch[keys[j]] = -1;
         }
         for (unsigned b = 0; b < count; b++) {
            uint32_t keys[S2_SCHED_KEY_MAX];
            const unsigned nt = s2_sched_touched(&nd[b], keys);

            pred[b] = -1;
            for (unsigned j = 0; j < nt; j++) {
               const bool writes = nd[b].has_write && nd[b].write == keys[j];

               for (int t = key_touch[keys[j]]; t >= 0; t = touch[t].next) {
                  const unsigned a = touch[t].node;

                  if (seen[a] == b + 1 || !(writes || (nd[a].has_write && nd[a].write == keys[j])))
                     continue;
                  seen[a] = b + 1;
                  s2_sched_add_edge(&edges, pred, b, a);
                  nsucc[a]++;
               }
               touch[n_touch] = (struct s2_sched_reader){.node = b, .next = key_touch[keys[j]]};
               key_touch[keys[j]] = (int)n_touch++;
            }
         }
         for (unsigned a = 0; a < count; a++)
            if (!nsucc[a])
               BITSET_SET(ready, a);
         for (unsigned pos = count; pos-- > 0;) {
            /* the first word nothing left waits for */
            const unsigned pick = __bitset_ffs(ready, BITSET_WORDS(count)) - 1;

            BITSET_CLEAR(ready, pick);
            out[pos] = nd[pick].ins;
            for (int e = pred[pick]; e >= 0;
                 e = util_dynarray_element(&edges, struct s2_sched_edge, e)->next) {
               const unsigned a = util_dynarray_element(&edges, struct s2_sched_edge, e)->to;

               if (!--nsucc[a])
                  BITSET_SET(ready, a);
            }
         }
         util_dynarray_fini(&edges);
         ralloc_free(pred);
         ralloc_free(seen);
         ralloc_free(ready);
         ralloc_free(touch);
         memcpy(&arr[start], out, sizeof(*out) * count);
         ralloc_free(nd);
         ralloc_free(nsucc);
         ralloc_free(out);
      }
      start = at + 1;
   }
   ralloc_free(key_touch);
}

/* texel first: after each read, the words that read its texel move up to just after the words
 * they depend on (not past a barrier), so the texel's registers are free for what follows
 * (jellyfish with its varying sum: the color sums go before alpha, and the products then take
 * the texel's registers) */
static void
s2_late_texel_first(struct s2_ctx *s, struct s2_ins **arr, unsigned n)
{
   for (unsigned k = 0; k < n; k++) {
      if (arr[k]->kind != S2_INS_ALU || arr[k]->in.opc != SGX2_ISA_OPC_SMP ||
          arr[k]->dst.file != S2_V)
         continue;
      const unsigned texel = arr[k]->dst.n;

      for (unsigned j = k + 1; j < n; j++) {
         struct s2_ins *w = arr[j];
         bool reads = false;

         if (s2_sched_barrier(s, w, true))
            continue;
         for (unsigned q = 0; q < ARRAY_SIZE(w->src); q++)
            reads |= w->src[q].file == S2_V && w->src[q].n == texel;
         if (!reads)
            continue;
         struct s2_sched_node b = {.ins = w};
         s2_sched_keys(s, &b);
         unsigned p = j;
         while (p > k + 1 && !s2_sched_barrier(s, arr[p - 1], true)) {
            struct s2_sched_node a = {.ins = arr[p - 1]};

            s2_sched_keys(s, &a);
            if (s2_sched_conflict(&a, &b))
               break;
            p--;
         }
         memmove(&arr[p + 1], &arr[p], sizeof(*arr) * (j - p));
         arr[p] = w;
      }
   }
}

/* the temporaries the allocator gives the words in this order, dead pa counted (s->ins is left
 * in it) */
static unsigned
s2_order_top(struct s2_ctx *s, struct s2_ins **arr, unsigned n)
{
   list_inithead(&s->ins);
   for (unsigned k = 0; k < n; k++)
      list_addtail(&arr[k]->link, &s->ins);
   s2_liveness(s);
   return s2_place(s, false);
}

/*
 * Reorder every straight-line run of pure words. Several variants are tried
 * (testmask as a barrier or not, pressure or chain first); the one the
 * allocator places in the fewest temporaries is kept, so scheduling never
 * makes a program need more registers than its original order did. A
 * program still past its register budget is then improved by a bounded
 * search over relocations of pure words (and small blocks of them).
 */
/*
 * The orders s2_schedule chose for its last few large programs, by a hash of all it reads: the
 * words and their operands but a limm's value, the vregs, and the context the budget and the
 * late order come from. A program made again with the same words before scheduling (for another
 * texture's words, which are limms, or a uniform value its words do not hold) takes its order at
 * once: dEQP's 2D array filtering draws two textures with each program, which made it three
 * times a case, and each compile was nearly all scheduling (about 3.5 s on the tablet for a
 * program of a thousand words). SGX_COMPILER_DEBUG2=noschedmemo:
 * every program scheduled; schedcheck: scheduled anyway, and a remembered order that differs
 * from the one made is printed.
 */
/* (each list a program's selections schedule takes an entry, 8 for a pixel program of 300 words: a
 * program and selfold's folded form of it take 16, and with 8 the fold evicted the program's own orders,
 * so the program's next compile for other values scheduled everything again: CTS
 * texture.mipmap.3d.basic.linear_nearest_clamp 1.6 -> 30 s on the PC) */
#define S2_SCHED_MEMO_ENTRIES   32u
#define S2_SCHED_MEMO_MIN_WORDS 256u /* below this the schedule costs less than the hash */

struct s2_sched_memo {
   blake3_hash key;
   unsigned n;
   unsigned *order; /* malloc'd: the words' places in the list as given, in the order chosen */
};

static struct {
   pthread_mutex_t lock; /* a pthread mutex (not a simple_mtx), which a thread checker sees */
   unsigned next; /* the entry replaced next */
   struct s2_sched_memo e[S2_SCHED_MEMO_ENTRIES];
} s2_sched_memos = {.lock = PTHREAD_MUTEX_INITIALIZER};

static void
s2_memo_ref(blake3_hasher *h, const struct s2_ref *r)
{
   const uint32_t f[] = {r->file, r->neg, r->abs, r->n, r->comp, r->own, r->uni, r->final_pa};

   _mesa_blake3_update(h, f, sizeof(f));
}

/* the hash of what s2_schedule reads (arr: the words in the list's order) */
static void
s2_sched_memo_key(struct s2_ctx *s, struct s2_ins **arr, unsigned n, unsigned budget,
                  blake3_hash key)
{
   struct sgx_ctx *c = s->c;
   blake3_hasher h;
   unsigned color_out = UINT_MAX;

   _mesa_blake3_init(&h);
   for (unsigned k = 0; k < n; k++) {
      const struct s2_ins *i = arr[k];
      const uint32_t f[] = {i->kind, i->label, i->ip, i->spill_packed, i->feedback, i->dep_coord,
                            i->helper, i->tex_base};

      if (i == s->color_out)
         color_out = k;
      _mesa_blake3_update(&h, f, sizeof(f));
      /* (a limm's value left out: no pass to the allocator's reads it, and a texture's words
       * are limms the draw changes) */
      struct sgx2_isa_instr in = i->in;

      in.imm = 0;
      _mesa_blake3_update(&h, &in, sizeof(in));
      s2_memo_ref(&h, &i->dst);
      for (unsigned j = 0; j < ARRAY_SIZE(i->src); j++)
         s2_memo_ref(&h, &i->src[j]);
   }
   const unsigned nv = util_dynarray_num_elements(&s->vregs, struct s2_vreg);
   for (unsigned v = 0; v < nv; v++) {
      const struct s2_vreg *r = util_dynarray_element(&s->vregs, struct s2_vreg, v);
      const uint32_t f[] = {r->size, r->contig, r->min_reg, r->spill_tmp, r->no_pa_reuse, r->ssa,
                            r->permuted, r->perm[0], r->perm[1], r->perm[2], r->perm[3]};

      _mesa_blake3_update(&h, f, sizeof(f));
   }
   const uint64_t g[] = {n, nv, budget, color_out, c->stage, c->debug, c->debug2, c->n_pa_inputs,
                         s->lean, s->n_labels, s->n_loops, s->sched_iregs, s->discards,
                         s->pds_tex != NULL, s->n_dep, s->dep_pa_top, s->c->opts->pixel_window_regs};

   _mesa_blake3_update(&h, g, sizeof(g));
   _mesa_blake3_update(&h, s->loops, sizeof(s->loops[0]) * s->n_loops);
   _mesa_blake3_final(&h, key);
}

/* the remembered order of key into order (true), else false */
static bool
s2_sched_memo_get(const blake3_hash key, unsigned n, unsigned *order)
{
   bool found = false;

   pthread_mutex_lock(&s2_sched_memos.lock);
   for (unsigned k = 0; k < S2_SCHED_MEMO_ENTRIES && !found; k++) {
      const struct s2_sched_memo *m = &s2_sched_memos.e[k];

      if (m->order && m->n == n && !memcmp(m->key, key, sizeof(blake3_hash))) {
         memcpy(order, m->order, sizeof(*order) * n);
         found = true;
      }
   }
   pthread_mutex_unlock(&s2_sched_memos.lock);
   return found;
}

static void
s2_sched_memo_put(const blake3_hash key, unsigned n, const unsigned *order)
{
   unsigned *copy = malloc(sizeof(*copy) * n);

   if (!copy)
      return;
   memcpy(copy, order, sizeof(*copy) * n);
   pthread_mutex_lock(&s2_sched_memos.lock);
   struct s2_sched_memo *m = &s2_sched_memos.e[s2_sched_memos.next];

   s2_sched_memos.next = (s2_sched_memos.next + 1) % S2_SCHED_MEMO_ENTRIES;
   free(m->order);
   memcpy(m->key, key, sizeof(blake3_hash));
   m->n = n;
   m->order = copy;
   pthread_mutex_unlock(&s2_sched_memos.lock);
}

static void
s2_schedule(struct s2_ctx *s)
{
   static const struct s2_sched_variant variants[] = {
      {S2_SCHED_MODE_PRESSURE, false},
      {S2_SCHED_MODE_PRESSURE, true},
      {S2_SCHED_MODE_DEPTH, false},
      {S2_SCHED_MODE_DEPTH, true},
   };
   unsigned n = 0;
   list_for_each_entry (struct s2_ins, i, &s->ins, link)
      n++;
   if (!n)
      return;
   s2_sched_key_layout(s);
   struct s2_ins **arr = ralloc_array(s->c, struct s2_ins *, n);
   struct s2_ins **warr = ralloc_array(s->c, struct s2_ins *, n);
   struct s2_sched_ptr *map = ralloc_array(s->c, struct s2_sched_ptr, n);
   unsigned k = 0;
   list_for_each_entry (struct s2_ins, i, &s->ins, link)
      arr[k++] = i;
   for (k = 0; k < n; k++)
      map[k] = (struct s2_sched_ptr){.ins = arr[k], .idx = k};
   qsort(map, n, sizeof(*map), s2_cmp_sched_ptr);

   const bool memo = n >= S2_SCHED_MEMO_MIN_WORDS && !sgx_debug2(s->c, SGX_DBG2_NO_SCHED_MEMO);
   const bool memo_check = memo && sgx_debug2(s->c, SGX_DBG2_SCHED_CHECK);
   blake3_hash memo_key;
   unsigned *memo_order = NULL;
   bool memo_hit = false;

   if (memo) {
      s2_sched_memo_key(s, arr, n, s2_sched_budget(s), memo_key);
      memo_order = ralloc_array(s->c, unsigned, n);
      memo_hit = s2_sched_memo_get(memo_key, n, memo_order);
      if (memo_hit && !memo_check) {
         list_inithead(&s->ins);
         for (k = 0; k < n; k++)
            list_addtail(&arr[memo_order[k]]->link, &s->ins);
         return;
      }
   }

   struct s2_eval e;
   s2_eval_init(&e, s, arr, n);
   unsigned *work = ralloc_array(s->c, unsigned, n);
   unsigned *best = ralloc_array(s->c, unsigned, n);
   for (k = 0; k < n; k++)
      best[k] = k;
   unsigned best_top = s2_eval_top(&e, best, NULL);

   /* (with no testmask in the program its two ways of treating one give the same order) */
   bool testmasks = !s2_fast_sched(s);
   for (k = 0; k < n && !testmasks; k++)
      testmasks = s2_sched_barrier(s, arr[k], false) != s2_sched_barrier(s, arr[k], true);

   for (unsigned v = 0; v < ARRAY_SIZE(variants); v++) {
      if (variants[v].sched_testmask && !testmasks)
         continue;
      memcpy(warr, arr, sizeof(*arr) * n);
      s2_schedule_order(s, warr, n, variants[v].mode,
                        variants[v].sched_testmask);
      for (k = 0; k < n; k++)
         work[k] = s2_sched_ptr_index(map, n, warr[k]);
      unsigned top = s2_eval_top(&e, work, NULL);
      if (top < best_top) {
         best_top = top;
         memcpy(best, work, sizeof(*best) * n);
      }
   }

   unsigned budget = s2_sched_budget(s);
   if (best_top > budget && best_top != S2_NO_PLACEMENT)
      s2_sched_local_search(&e, best, &best_top, budget);

   for (k = 0; k < n; k++)
      warr[k] = e.nodes[best[k]].ins;
   if (s->c->stage == MESA_SHADER_FRAGMENT && !s2_no_pa_reuse(s) && !s->n_loops &&
       !s->discards) {
      struct s2_ins **late = ralloc_array(s->c, struct s2_ins *, n);

      memcpy(late, warr, sizeof(*late) * n);
      s2_schedule_late(s, late, n);
      const unsigned top_late = s2_order_top(s, late, n);
      if (top_late < s2_order_top(s, warr, n))
         memcpy(warr, late, sizeof(*late) * n);
   }
   if (memo) {
      for (k = 0; k < n; k++)
         work[k] = s2_sched_ptr_index(map, n, warr[k]);
      if (memo_hit) {
         if (memcmp(work, memo_order, sizeof(*work) * n))
            fprintf(stderr, "sgx: schedcheck: a remembered order of %u words is not the one made\n", n);
      } else {
         s2_sched_memo_put(memo_key, n, work);
      }
   }
   list_inithead(&s->ins);
   for (k = 0; k < n; k++)
      list_addtail(&warr[k]->link, &s->ins);
}

/*
 * The late order again once the copies are coalesced (a copy into a pack's pair is then the
 * word that computes the value, writing the pair itself): the order as it is, its late order
 * and its texel-first order (s2_late_texel_first), the one the allocator places in the fewest
 * temporaries, dead pa counted, kept. SGX_COMPILER_DEBUG2=nolateagain: not.
 */
static void
s2_late_again(struct s2_ctx *s)
{
   if (s->c->stage != MESA_SHADER_FRAGMENT || s2_no_pa_reuse(s) ||
       sgx_debug2(s->c, SGX_DBG2_NO_LATE_AGAIN) || s->n_loops || s->discards)
      return;
   const unsigned n = list_length(&s->ins);
   if (n < S2_SCHED_LATE_MIN_INS)
      return;
   struct s2_ins **cur = ralloc_array(s->c, struct s2_ins *, n);
   struct s2_ins **try = ralloc_array(s->c, struct s2_ins *, n);
   unsigned k = 0;

   s2_sched_key_layout(s);
   list_for_each_entry (struct s2_ins, i, &s->ins, link)
      cur[k++] = i;
   unsigned top = s2_order_top(s, cur, n);
   for (unsigned v = 0; v < S2_LATE_AGAIN_ORDERS; v++) {
      memcpy(try, cur, sizeof(*try) * n);
      if (v == S2_LATE_AGAIN_TEXEL_FIRST)
         s2_late_texel_first(s, try, n);
      else
         s2_schedule_late(s, try, n);
      const unsigned t = s2_order_top(s, try, n);
      if (t < top) {
         top = t;
         memcpy(cur, try, sizeof(*cur) * n);
      }
   }
   /* (s2_order_top leaves s->ins in the order it last placed) */
   list_inithead(&s->ins);
   for (k = 0; k < n; k++)
      list_addtail(&cur[k]->link, &s->ins);
   ralloc_free(cur);
   ralloc_free(try);
}

/* ------------------------------------------------------------------------
 * A dependent read's wait, later: the words after a `wdf` that read and write nothing of the
 * read's (its pa run, the internal registers it overwrites) and nothing a word left after the
 * wait writes, go before it, so the read's latency runs under them (SGX_COMPILER_DEBUG=wdfsink,
 * sgx544-a31.md "The dependent read's wait"). */

/* the most words a wait is moved past (a scan's bound) */
#define S2_WDF_SINK_SCAN_INS 64u

/* two operands may name the same register: the same vreg, the same internal file, or physical
 * registers within a four-register run of each other (a word may read a pair or a run) */
static bool
s2_ref_may_alias(const struct s2_ref *a, const struct s2_ref *b)
{
   if (a->file != b->file)
      return false;
   switch (a->file) {
   case S2_V:
      return a->n == b->n;
   case S2_I:
   case S2_SPILL:
      return true;
   case S2_PA:
   case S2_O:
   case S2_SA:
   case S2_G:
      return a->n + S2_VEC4 > b->n && b->n + S2_VEC4 > a->n;
   default:
      return false;
   }
}

static bool
s2_ins_reads(const struct s2_ins *i, const struct s2_ref *r)
{
   for (unsigned k = 0; k < ARRAY_SIZE(i->src); k++)
      if (s2_ref_may_alias(&i->src[k], r))
         return true;
   return false;
}

/* word i may run before the wait of a read whose texel is in pa run [pa, pa + regs) */
static bool
s2_wdf_sink_movable(const struct s2_ins *i, unsigned pa, unsigned regs)
{
   if (i->kind != S2_INS_ALU || i->in.nosched || i->in.pred || i->in.end_guess ||
       i->in.opc == SGX2_ISA_OPC_SMP || i->in.opc == SGX2_ISA_OPC_WDF ||
       i->in.opc == SGX2_ISA_OPC_NOP || i->in.opc == SGX2_ISA_OPC_TEST ||
       i->in.opc == SGX2_ISA_OPC_TESTMASK || i->dst.file == S2_O || i->dst.file == S2_I ||
       i->dst.file == S2_SPILL)
      return false;
   for (unsigned k = 0; k <= ARRAY_SIZE(i->src); k++) {
      const struct s2_ref *r = k < ARRAY_SIZE(i->src) ? &i->src[k] : &i->dst;

      if (r->file == S2_I || r->file == S2_SPILL || r->file == S2_O)
         return false;
      if (r->file == S2_PA && r->n + S2_VEC4 > pa && r->n < pa + regs)
         return false;
   }
   return true;
}

static void
s2_sink_wdf(struct s2_ctx *s)
{
   const bool dbg = sgx_debug2(s->c, SGX_DBG2_WDF_SINK);

   if ((!dbg && !s->c->wdf_sink) || s->c->stage != MESA_SHADER_FRAGMENT)
      return;
   unsigned pa = 0;
   bool have_smp = false;

   list_for_each_entry (struct s2_ins, w, &s->ins, link) {
      if (w->kind != S2_INS_ALU)
         continue;
      if (w->in.opc == SGX2_ISA_OPC_SMP) {
         pa = w->dst.n;
         have_smp = w->dst.file == S2_PA;
         /* SGX_SO_WDF_SINK_FLAG: not past a read of a temporary (when the smp reads its sources
          * is not known; a word moved under the read could be given that register) */
         for (unsigned k = 0; !dbg && k < ARRAY_SIZE(w->src); k++)
            have_smp &= w->src[k].file != S2_V && w->src[k].file != S2_SPILL;
         continue;
      }
      if (w->in.opc != SGX2_ISA_OPC_WDF || !have_smp)
         continue;
      /* the words left after the wait, in order */
      struct s2_ins *kept[S2_WDF_SINK_SCAN_INS];
      unsigned n_kept = 0, scanned = 0;
      struct s2_ins *i = list_entry(w->link.next, struct s2_ins, link);

      while (&i->link != &s->ins && scanned++ < S2_WDF_SINK_SCAN_INS && n_kept < ARRAY_SIZE(kept)) {
         struct s2_ins *next = list_entry(i->link.next, struct s2_ins, link);

         if (i->kind != S2_INS_ALU || i->in.opc == SGX2_ISA_OPC_SMP ||
             i->in.opc == SGX2_ISA_OPC_WDF)
            break;
         bool ok = s2_wdf_sink_movable(i, pa, S2_DEP_F32_REGS);

         /* wdfsinkpa off: no word that reads or writes pa goes under the read, and the words
          * that do keep their values out of pa (s2_pa_reuse_scan): superopt8, terrain's fifth read
          * with fifteen words under it, reading and writing pa, ran 10% slower */
         const bool pa_ok = sgx_so(s->c, SGX_SO_WDF_SINK_PA_FLAG);

         for (unsigned k = 0; ok && !pa_ok && k <= ARRAY_SIZE(i->src); k++)
            ok = (k < ARRAY_SIZE(i->src) ? &i->src[k] : &i->dst)->file != S2_PA;

         for (unsigned k = 0; ok && k < n_kept; k++) {
            const struct s2_ins *x = kept[k];

            /* (x writes what i reads or writes, or reads what i writes; a predicate x writes) */
            ok = !(x->dst.file != S2_NONE && (s2_ins_reads(i, &x->dst) ||
                                              s2_ref_may_alias(&i->dst, &x->dst))) &&
                 !s2_ins_reads(x, &i->dst) && x->in.opc != SGX2_ISA_OPC_TEST &&
                 x->in.opc != SGX2_ISA_OPC_TESTMASK;
         }
         if (ok) {
            if (!pa_ok && i->dst.file == S2_V)
               s2_vreg(s, i->dst.n)->no_pa_reuse = true;
            list_del(&i->link);
            list_addtail(&i->link, &w->link);
         } else {
            kept[n_kept++] = i;
         }
         i = next;
      }
      have_smp = false;
   }
}

/*
 * SGX_SO_WAIT_GROUP_FLAG (superopt2, step 3): reads issued back to back share one wait. A wait whose
 * next word is another read that neither reads nor overwrites a texel still in flight (the reads
 * since the last wait kept) is dropped, so the reads are in flight together and the wait after the
 * last covers them all: usse2-isa.md "The wait, wdf": two reads with independent coordinates share
 * one wdf with drc 0, and a single wdf covers both (Weston's y_uv, y_u_v: one read per plane at one
 * coordinate). The allocator sees each texel written at its read, so nothing else is placed over a
 * texel still on its way.
 */
#define S2_SO_WAIT_GROUP_READS_MAX 8u

static void
s2_so_wait_group(struct s2_ctx *s)
{
   if (!sgx_so(s->c, SGX_SO_WAIT_GROUP_FLAG) || s->c->stage != MESA_SHADER_FRAGMENT)
      return;
   const struct s2_ins *pending[S2_SO_WAIT_GROUP_READS_MAX];
   unsigned n_pending = 0;

   list_for_each_entry_safe (struct s2_ins, w, &s->ins, link) {
      if (w->kind != S2_INS_ALU) {
         n_pending = 0;
         continue;
      }
      if (w->in.opc == SGX2_ISA_OPC_SMP) {
         if (n_pending < ARRAY_SIZE(pending))
            pending[n_pending++] = w;
         else
            n_pending = ARRAY_SIZE(pending) + 1; /* too many to track: keep the next wait */
         continue;
      }
      if (w->in.opc != SGX2_ISA_OPC_WDF)
         continue;
      struct s2_ins *nx = list_entry(w->link.next, struct s2_ins, link);
      bool drop = n_pending && n_pending <= ARRAY_SIZE(pending) && &nx->link != &s->ins &&
                  nx->kind == S2_INS_ALU && nx->in.opc == SGX2_ISA_OPC_SMP && !nx->in.pred &&
                  !w->in.pred && w->in.drc == nx->in.drc;

      for (unsigned k = 0; drop && k < n_pending; k++) {
         const struct s2_ins *r = pending[k];

         drop = !r->in.pred && !s2_ins_reads(nx, &r->dst) && !s2_ref_may_alias(&nx->dst, &r->dst) &&
                r->in.drc == w->in.drc;
      }
      if (drop) {
         list_del(&w->link);
         continue;
      }
      n_pending = 0;
   }
}

/* The wait's h11 (nosched in sgx2.xml) follows the word after it, not the texel: the stock
 * compiler sets it when that word writes an internal register and leaves it clear when it
 * writes pa (usse2-isa.md "0x1c in a program", wdf-nosched-ireg; probable). The internal
 * registers do not survive a deschedule, so none is kept across a wait (s2_v4_barrier) and
 * none may be lost between the wait and the word that fills one. Off with
 * SGX_COMPILER_DEBUG2=nov3iregs, as before (h11 clear), or alone with nowdfh11 */
static void
s2_wdf_h11(struct s2_ctx *s)
{
   if (sgx_debug2(s->c, SGX_DBG2_NO_VEC3_IREGS) || sgx_debug2(s->c, SGX_DBG2_NO_WDF_H11))
      return;
   list_for_each_entry (struct s2_ins, w, &s->ins, link) {
      if (w->kind != S2_INS_ALU || w->in.opc != SGX2_ISA_OPC_WDF)
         continue;
      struct s2_ins *i = list_entry(w->link.next, struct s2_ins, link);

      if (&i->link != &s->ins && i->kind == S2_INS_ALU && i->dst.file == S2_I)
         w->in.nosched = true;
   }
}

/* The internal registers are lost when the task is descheduled, and that is not only at a wait:
 * on the tablet (2026-12-19) the 11 dynamic-indexing programs whose
 * values lived in i0-i2 over runs of other words (limm, testmask, pair words) read wrong values,
 * and all 11 passed once every word over those lives carried nosched. The reference compiler's
 * h11 on a four-lane word whose result a later word reads ("read later", usse2-isa.md) and on
 * some dots is that bit. So every word from one that writes an internal register up to the last
 * word reading that value is marked not to be descheduled after: h11 in class 0x01 (h9-11's top
 * bit) and class 0x03, the nosched field of the classes that have one. A word with no such bit
 * over a value's life (fma, the scalar ops, pck, sel) fails a chain program, whose form without
 * the internal registers is then kept (sgx2_compile_lowered); a movi run staging a dot or fmad4
 * is the reference compiler's own form and stays. SGX_COMPILER_DEBUG2=noiregnosched: as before,
 * only the four-lane writes and the fmad4 words carry h11 */
#define S2_C01_H11_FLAG 4u /* h11, the top bit of class 0x01's h9-11 */

/* whether a word has a bit that keeps the task from being descheduled after it */
static bool
s2_has_nosched_bit(enum sgx2_isa_opc opc)
{
   switch (sgx2_isa_opc_class(opc)) {
   case SGX2_ISA_CLASS_VAL_FALU:
   case SGX2_ISA_CLASS_VAL_FDP:
      return true;
   default:
      break;
   }
   switch (opc) {
   case SGX2_ISA_OPC_TEST:
   case SGX2_ISA_OPC_TESTMASK:
   case SGX2_ISA_OPC_AND:
   case SGX2_ISA_OPC_OR:
   case SGX2_ISA_OPC_XOR:
   case SGX2_ISA_OPC_SHL:
   case SGX2_ISA_OPC_ROL:
   case SGX2_ISA_OPC_SHR:
   case SGX2_ISA_OPC_ASR:
   case SGX2_ISA_OPC_IMA16:
   case SGX2_ISA_OPC_IMAE:
   case SGX2_ISA_OPC_IMA32:
   case SGX2_ISA_OPC_SOP2:
   case SGX2_ISA_OPC_SOPWM:
   case SGX2_ISA_OPC_LIMM:
   case SGX2_ISA_OPC_ST:
   case SGX2_ISA_OPC_NOP:
   case SGX2_ISA_OPC_WDF:
      return true;
   default:
      return false;
   }
}

/* whether two operands may name the same register: one vreg (any of its pairs), or one file
 * other than vregs and literals (a run there may reach past its first register) */
static bool
s2_refs_meet(const struct s2_ref *a, const struct s2_ref *b)
{
   if (a->file == S2_NONE || a->file != b->file || a->file == S2_K || a->file == S2_IMM)
      return false;
   return a->file != S2_V || a->n == b->n;
}

/* whether two words may not change places: one writes what the other reads or writes, or both
 * touch the predicates */
static bool
s2_words_meet(const struct s2_ins *a, const struct s2_ins *b)
{
   if (a->kind != S2_INS_ALU || b->kind != S2_INS_ALU)
      return true;
   const bool pa = a->in.pred || a->in.opc == SGX2_ISA_OPC_TEST;
   const bool pb = b->in.pred || b->in.opc == SGX2_ISA_OPC_TEST;
   if (pa && pb)
      return true;
   if (s2_refs_meet(&a->dst, &b->dst))
      return true;
   for (unsigned k = 0; k < ARRAY_SIZE(a->src); k++)
      if (s2_refs_meet(&a->dst, &b->src[k]) || s2_refs_meet(&b->dst, &a->src[k]))
         return true;
   return false;
}

/* the last word in arr[first..n) that reads the value arr[first] writes to an internal register,
 * before the next write of it (first when none) */
static unsigned
s2_ireg_last_read(struct s2_ins **arr, unsigned n, unsigned first)
{
   const struct s2_ins *w = arr[first];
   unsigned last = first;
   for (unsigned k = first + 1; k < n; k++) {
      const struct s2_ins *j = arr[k];
      if (j->kind != S2_INS_ALU)
         break;
      for (unsigned m = 0; m < ARRAY_SIZE(j->src); m++)
         if (j->src[m].file == S2_I && j->src[m].n == w->dst.n)
            last = k;
      if (j->dst.file == S2_I && j->dst.n == w->dst.n)
         break;
   }
   return last;
}

/* a word with no nosched bit at x, inside the life [w, r] of an internal value: moved before w
 * or after r when nothing between needs it where it is (true), else left (false) */
static bool
s2_ireg_move_out(struct s2_ins **arr, unsigned w, unsigned x, unsigned r)
{
   struct s2_ins *i = arr[x];
   /* (a sample, an end, or a word held to the next one stays: its place is the hardware's) */
   if (i->in.opc == SGX2_ISA_OPC_SMP || i->in.nosched || i->in.end_guess)
      return false;
   bool up = true, down = true;
   for (unsigned k = w; k < x && up; k++)
      up = !s2_words_meet(i, arr[k]);
   for (unsigned k = x + 1; k <= r && down; k++)
      down = !s2_words_meet(i, arr[k]);
   if (!up && !down)
      return false;
   list_del(&i->link);
   if (up)
      list_addtail(&i->link, &arr[w]->link);
   else
      list_add(&i->link, &arr[r]->link);
   return true;
}

/* the run of internal values' lives that meet [*w, *r]: a word put just before *w or just after *r
 * that would still be inside another value's life (a write before it whose last read is after it)
 * widens the run to that life, until none does. A GTK blend program's i0, i2 and i1 lives in a
 * row (s2_ireg_nosched) sent its frcp from one to the next and back */
static void
s2_ireg_chain(struct s2_ins **arr, unsigned n, unsigned *w, unsigned *r)
{
   for (bool grew = true; grew;) {
      grew = false;
      for (unsigned k = 0; k < n; k++) {
         if (arr[k]->kind != S2_INS_ALU || arr[k]->dst.file != S2_I)
            continue;
         const unsigned last = s2_ireg_last_read(arr, n, k);
         if (k < *w && last >= *w) {
            *w = k;
            grew = true;
         }
         if (k <= *r && last > *r) {
            *r = last;
            grew = true;
         }
      }
   }
}

/* the word is not to be descheduled after (s2_has_nosched_bit) */
static void
s2_hold(struct s2_ins *i)
{
   switch (sgx2_isa_opc_class(i->in.opc)) {
   case SGX2_ISA_CLASS_VAL_FALU:
      i->in.unnamed[SGX2_ISA_UNNAMED_C01_H9_11] |= S2_C01_H11_FLAG;
      break;
   case SGX2_ISA_CLASS_VAL_FDP:
      i->in.unnamed[SGX2_ISA_UNNAMED_C03_H11] =
         SGX2_ISA_FMAD_H11_VAL_PROBED ^ SGX2_ISA_C03_H11_VAL_USUAL;
      break;
   default:
      i->in.nosched = true;
      break;
   }
}

static void
s2_ireg_nosched(struct s2_ctx *s)
{
   if (sgx_debug2(s->c, SGX_DBG2_NO_IREG_NOSCHED))
      return;
   const bool chains = s->iregs && s->c->stage == MESA_SHADER_FRAGMENT;
   unsigned n = list_length(&s->ins), ip;
   struct s2_ins **arr = ralloc_array(s->c, struct s2_ins *, MAX2(n, 1));
   bool *hold = ralloc_array(s->c, bool, MAX2(n, 1));
   /* a chain program: the words with no bit taken out of the lives first, out of the whole run of
    * lives that meets the one a word is in (s2_ireg_chain), so that each move puts one word
    * outside every life for good: past n moves something is wrong, and the program fails (its
    * form without the internal registers is kept) rather than keep a word over a life */
   const bool one_life = sgx_debug2(s->c, SGX_DBG2_IREG_ONE_LIFE);
   for (unsigned moves = 0; chains;) {
      if (one_life ? moves > n * n : moves > n) {
         if (!one_life) {
            sgx_fail(s->c, "USSE2: iregs: the words with no nosched bit did not leave the "
                     "internal registers' lives (s2_ireg_nosched)");
            return;
         }
         break;
      }
      ip = 0;
      list_for_each_entry (struct s2_ins, i, &s->ins, link)
         arr[ip++] = i;
      bool moved = false;
      for (unsigned w = 0; w < n && !moved; w++) {
         if (arr[w]->kind != S2_INS_ALU || arr[w]->dst.file != S2_I)
            continue;
         const unsigned r = s2_ireg_last_read(arr, n, w);
         for (unsigned x = w + 1; x < r && !moved; x++) {
            const struct s2_ins *i = arr[x];
            if (i->kind != S2_INS_ALU || s2_has_nosched_bit(i->in.opc) ||
                i->in.opc == SGX2_ISA_OPC_VMOV)
               continue;
            unsigned cw = w, cr = r;
            if (!one_life)
               s2_ireg_chain(arr, n, &cw, &cr);
            if (!s2_ireg_move_out(arr, cw, x, cr)) {
               sgx_fail(s->c, "USSE2: iregs: a word with no nosched bit stays over an internal "
                        "register's value (s2_ireg_nosched)");
               return;
            }
            moved = true;
            moves++;
         }
      }
      if (!moved)
         break;
   }
   ip = 0;
   list_for_each_entry (struct s2_ins, i, &s->ins, link)
      arr[ip++] = i;
   memset(hold, 0, sizeof(*hold) * n);
   for (ip = 0; ip < n; ip++) {
      if (arr[ip]->kind != S2_INS_ALU || arr[ip]->dst.file != S2_I)
         continue;
      const unsigned last = s2_ireg_last_read(arr, n, ip);
      for (unsigned k = ip; k < last; k++)
         hold[k] = true;
   }
   /* and the word in front of a write. The tablet (2026-12-19) lost the
    * value of a write that was the last word of an eight-word line (64 bytes) though the write
    * itself carried h11, when the word before it had no nosched; the same words one place on,
    * or with h11 on the word before, were right. The bit costs nothing, so it is set wherever
    * the write lands; a word with no such bit gets a nop that has it */
   for (ip = 1; chains && ip < n; ip++) {
      if (arr[ip]->kind != S2_INS_ALU || arr[ip]->dst.file != S2_I || hold[ip - 1])
         continue;
      if (arr[ip - 1]->kind == S2_INS_ALU && s2_has_nosched_bit(arr[ip - 1]->in.opc)) {
         hold[ip - 1] = true;
         continue;
      }
      struct s2_ins *nop = s2_add(s, SGX2_ISA_OPC_NOP);
      nop->in.nosched = true;
      list_del(&nop->link);
      list_addtail(&nop->link, &arr[ip]->link);
   }
   for (ip = 0; ip < n; ip++) {
      struct s2_ins *i = arr[ip];
      if (!hold[ip] || i->kind != S2_INS_ALU || !s2_has_nosched_bit(i->in.opc))
         continue;
      s2_hold(i);
   }
}

/* ------------------------------------------------------------------------
 * register allocation */

/* a touch of r at ip; first_read (per pair, from the vreg's entry in pair_at, or NULL) holds the
 * ip of a pair's first touch when that touch reads it (-1 otherwise): read before anything wrote
 * it, as a loop-carried value with no value before its loop is on the first trip */
static void
s2_touch(struct s2_ctx *s, const struct s2_ref *r, unsigned ip, int *first_read,
         const unsigned *pair_at)
{
   if (r->file != S2_V)
      return;
   struct s2_vreg *v = s2_vreg(s, r->n);
   unsigned np = DIV_ROUND_UP(v->size, S2_LANES);
   unsigned pair = r->comp / S2_LANES;

   if (pair >= np)
      pair = np - 1;
   if (v->pfirst[pair] < 0) {
      v->pfirst[pair] = ip;
      if (first_read)
         first_read[pair_at[r->n] + pair] = (int)ip;
   }
   v->plast[pair] = ip;
}

/*
 * Liveness over the current instruction order: each vreg pair's first and
 * last touch, with a loop-carried pair extended to its loop's exit. Every
 * allocation or placement measurement starts from these intervals.
 */
static void
s2_liveness(struct s2_ctx *s)
{
   unsigned nv = util_dynarray_num_elements(&s->vregs, struct s2_vreg);
   for (unsigned v = 0; v < nv; v++) {
      struct s2_vreg *r = s2_vreg(s, v);
      unsigned np = DIV_ROUND_UP(r->size, S2_LANES);
      for (unsigned j = 0; j < np; j++) {
         r->pfirst[j] = -1;
         r->plast[j] = -1;
      }
   }
   unsigned *pair_at = ralloc_array(s->c, unsigned, MAX2(nv, 1));
   unsigned n_pairs = 0;
   for (unsigned v = 0; v < nv; v++) {
      pair_at[v] = n_pairs;
      n_pairs += DIV_ROUND_UP(s2_vreg(s, v)->size, S2_LANES);
   }
   int *first_read = ralloc_array(s->c, int, MAX2(n_pairs, 1));
   for (unsigned p = 0; p < n_pairs; p++)
      first_read[p] = -1;
   unsigned ip = 0;
   list_for_each_entry (struct s2_ins, i, &s->ins, link) {
      i->ip = ip++;
      /* (the operands first: a word that reads and writes a pair, x = x + y, reads it first) */
      for (unsigned k = 0; k < ARRAY_SIZE(i->src); k++)
         s2_touch(s, &i->src[k], i->ip, first_read, pair_at);
      s2_touch(s, &i->dst, i->ip, NULL, pair_at);
   }

   /* a vreg a loop's body reads that was written before the loop is read
    * again on each trip: it lives to the loop's back branch (the exit
    * label follows it). Loops nest, so repeat until nothing moves. */
   int *label_ip = ralloc_array(s->c, int, MAX2(s->n_labels, 1));
   list_for_each_entry (struct s2_ins, i, &s->ins, link)
      if (i->kind == S2_INS_LABEL)
         label_ip[i->label] = i->ip;
   for (bool moved = s->n_loops > 0; moved;) {
      moved = false;
      for (unsigned k = 0; k < s->n_loops; k++) {
         int head = label_ip[s->loops[k].head], exit = label_ip[s->loops[k].exit];
         for (unsigned v = 0; v < nv; v++) {
            struct s2_vreg *r = s2_vreg(s, v);
            unsigned np = DIV_ROUND_UP(r->size, S2_LANES);

            for (unsigned j = 0; j < np; j++) {
               /* a pair the body reads before anything wrote it (a loop-carried value with no
                * value before the loop: tmp[i] = x of a vector GLSL left undefined) holds the
                * last trip's value on the next one: it lives over the whole loop, not from the
                * read */
               const int fr = first_read[pair_at[v] + j];
               if (fr >= head && fr < exit &&
                   (r->pfirst[j] > head || r->plast[j] < exit)) {
                  r->pfirst[j] = MIN2(r->pfirst[j], head);
                  r->plast[j] = MAX2(r->plast[j], exit);
                  moved = true;
               }
               if (r->pfirst[j] >= 0 && r->pfirst[j] < head &&
                   r->plast[j] >= head && r->plast[j] < exit) {
                  r->plast[j] = exit;
                  moved = true;
               }
            }
         }
      }
   }
}

/*
 * Linear scan over register pairs: a vreg's pairs are placed one at a time
 * (each with its own live range, so a vec3's second pair can go while its
 * first is still read), except a run a four-register instruction reads as a
 * row. A pair is free again once the last instruction that touches it is
 * past (not at it: an instruction never writes a pair another of its
 * operands still holds). The exception (s2_inplace_ok): a one-pair float word of
 * class 0x01 reads its operands before it writes, so its destination may take the pair of an
 * operand it reads for the last time. Returns the temporaries the program needs, or
 * S2_NO_PLACEMENT when more than the 64 pairs exist at once. With apply
 * false it only measures, leaving vreg->pairs alone.
 */

/* the words whose destination may take a pair an operand of theirs reads for the last time: the
 * class 0x01 float words of one pair (the pair ALU reads both lanes' operands, then writes; the
 * compiler's own in-place forms, a loop's x = x + y and the texel's scale, are such words),
 * unrepeated, unpredicated, writing the unit being placed. A word one of whose lanes would read
 * the register another lane of it writes is not one: what that lane reads is not measured, and
 * usse_sim refuses it (s2_inplace_lane_clash) */
#define S2_LANE_UNKNOWN (-1)

/* the register, from operand k's own (0 or 1, 2 or 3 in a class 0x01 run's next pair), that
 * lane l of a float word reads; S2_LANE_UNKNOWN for a lane form not read here */
static int
s2_float_lane_reads(const struct s2_ins *i, unsigned k, unsigned l)
{
   const uint8_t lf = i->in.src[k].lane;

   if (i->in.opc != SGX2_ISA_OPC_FMA && k == 2) {
      /* the addend: per lane, or with h14 clear the one register h12 picks */
      if ((i->in.unnamed[SGX2_ISA_UNNAMED_C01_H14] ^ SGX2_ISA_C01_H14_VAL_USUAL) ==
          S2_FALU_ADDEND_SCALAR_VAL)
         return i->in.unnamed[SGX2_ISA_UNNAMED_C01_H12] ^ SGX2_ISA_C01_H12_VAL_USUAL;
      return (int)l;
   }
   if (i->in.opc != SGX2_ISA_OPC_FMA && k == 1) {
      /* srcb: a run's selects (lane 0's in l15-17, lane 1's low bit the lane field's, its high
       * bit l19), or the lane field alone */
      const unsigned sel0 = i->in.unnamed[SGX2_ISA_UNNAMED_C01_L15_17] ^ SGX2_ISA_C01_L15_17_VAL_USUAL;
      const unsigned sel1h = i->in.unnamed[SGX2_ISA_UNNAMED_C01_L19_21] ^ SGX2_ISA_C01_L19_21_VAL_USUAL;

      if (sel0 || sel1h) {
         if (sel0 >= S2_FALU_RUN_REGS || sel1h > S2_FALU_SEL1_LOW_FLAG ||
             (lf != SGX2_ISA_LANE_XY && lf != SGX2_ISA_LANE_X))
            return S2_LANE_UNKNOWN;
         return l == 0 ? (int)sel0
                       : (int)((lf == SGX2_ISA_LANE_XY ? S2_FALU_SEL1_LOW_FLAG : 0) |
                               sel1h << S2_FALU_SEL1_HIGH_SHIFT);
      }
   }
   switch (lf) {
   case SGX2_ISA_LANE_XY:
      return (int)l;
   case SGX2_ISA_LANE_X:
      return 0;
   case SGX2_ISA_LANE_Y:
      return 1;
   case SGX2_ISA_LANE_VY:
      /* (fma's sela and selb: lane 0 reads the second register; lane 1 not modeled here) */
      return i->in.opc == SGX2_ISA_OPC_FMA && l == 0 ? 1 : S2_LANE_UNKNOWN;
   default:
      return S2_LANE_UNKNOWN;
   }
}

/* whether, with the destination in the pair the holder's pair hpair held, a lane of i would read
 * the register another lane of i writes */
static bool
s2_inplace_lane_clash(const struct s2_ctx *s, const struct s2_ins *i, const struct s2_vreg *holder,
                      unsigned hpair)
{
   const unsigned written = i->in.wmask & BITFIELD_MASK(S2_LANES);
   const bool c01 = i->in.opc != SGX2_ISA_OPC_FMA;

   for (unsigned l = 0; l < S2_LANES; l++) {
      if (!(written & BIT(l)))
         continue;
      for (unsigned k = c01 ? 1 : 0; k < ARRAY_SIZE(i->src); k++) {
         int off = s2_float_lane_reads(i, k, l);
         const struct s2_ref *r = &i->src[k];

         if (off == S2_LANE_UNKNOWN)
            return true;
         /* (a class 0x01 run's third and fourth registers are its next pair, src[0]) */
         if (c01 && k == 1 && off >= (int)S2_LANES) {
            r = &i->src[0];
            off -= S2_LANES;
         }
         if (r->file != S2_V || s2_vreg((struct s2_ctx *)s, r->n) != holder)
            continue;
         const unsigned c = r->comp + (unsigned)off;
         if (c / S2_LANES == hpair && c % S2_LANES != l && (written & BIT(c % S2_LANES)))
            return true;
      }
   }
   return false;
}

static bool
s2_inplace_ok(const struct s2_ctx *s, const struct s2_ins *i, const struct s2_vreg *v, unsigned pair,
              const struct s2_vreg *holder, unsigned hpair)
{
   if (!i || i->kind != S2_INS_ALU || sgx_debug2(s->c, SGX_DBG2_NO_INPLACE))
      return false;
   if (i->in.opc == SGX2_ISA_OPC_FDP && i->dst.file == S2_I &&
       (i->in.width == SGX2_ISA_FDP_WIDTH_VAL_ADD || i->in.width == SGX2_ISA_FDP_WIDTH_VAL_MUL))
      return true;
   if (i->in.opc != SGX2_ISA_OPC_FADD && i->in.opc != SGX2_ISA_OPC_FSUB &&
       i->in.opc != SGX2_ISA_OPC_FMUL && i->in.opc != SGX2_ISA_OPC_FMA)
      return false;
   return i->in.rpt <= 1 && !i->in.pred && i->dst.file == S2_V &&
          s2_vreg((struct s2_ctx *)s, i->dst.n) == v &&
          MIN2(i->dst.comp / S2_LANES, DIV_ROUND_UP(v->size, S2_LANES) - 1) == pair &&
          !s2_inplace_lane_clash(s, i, holder, hpair);
}

/*
 * Dead-pa reuse (SGX_COMPILER_DEBUG2=nopareuse turns it off): a pixel task's pa registers are in
 * its window whatever the program does with them, and once the program has read an iterated
 * value for the last time its register holds nothing. The stock compiler writes values there
 * (a dependent read's coordinate over the varying it is made from, an F32 texel over four dead
 * pa: sgx544-observed.md 3, usse2-isa.md "0x1c in a program").
 * s2_place puts a vreg pair in such a pa pair when every word that names the vreg has a pa bank
 * in that operand: the pair float words, fma, the smp's coordinate and destination, and the
 * single-register copy. A pa register is free for a vreg register from the word that reads its
 * iterated value last on (that word itself only when it writes that one lane alone, so it
 * reads before it writes, as the coordinate's own words do), until the program first writes
 * the register itself (the color pack's pa0, a read's pa run).
 */
/* vreg->pairs[j]: a pa pair, its number in the bits below */
#define S2_PAIR_PA_SHIFT 16
#define S2_PAIR_PA_FLAG  BIT(S2_PAIR_PA_SHIFT)
#define S2_PA_REUSE_REGS (S2_PA_MASK_WORDS * S2_PA_MASK_WORD_BITS)
#define S2_PA_NEVER      INT_MAX /* a pa register the program never writes */

static unsigned s2_pixel_pa_regs(struct s2_ctx *s);

struct s2_pa_live {
   unsigned npa;                      /* the pa registers in the task's window */
   int last_read[S2_PA_REUSE_REGS];   /* the last read of the iterated value, -1 none */
   int first_write[S2_PA_REUSE_REGS]; /* the program's first write, S2_PA_NEVER none */
   bool *ok;                          /* per vreg: every word naming it may name pa instead */
   int *first_touch;                  /* per vreg register (from reg_base), -1 untouched */
   unsigned *reg_base;
};

/* whether a word may name pa where it names a vreg: dst true for its destination */
static bool
s2_pa_reuse_slot(const struct s2_ins *i, bool dst, unsigned k)
{
   if (i->kind != S2_INS_ALU || i->in.rpt > 1)
      return false;
   switch (i->in.opc) {
   case SGX2_ISA_OPC_FADD:
   case SGX2_ISA_OPC_FSUB:
   case SGX2_ISA_OPC_FMUL:
   case SGX2_ISA_OPC_FMIN:
   case SGX2_ISA_OPC_FMAX:
   case SGX2_ISA_OPC_FMA:
      /* (a four-lane word's run may be pa; its destination is an internal register) */
      return true;
   case SGX2_ISA_OPC_SMP:
      return dst || k == 0;
   case SGX2_ISA_OPC_OR:
      return !i->in.pred;
   default:
      return false;
   }
}

/* the registers [*lo, *lo + *n) of pa or of a vreg that source k (k < 0: the destination) of i
 * touches; a generous count where the word's extent is not modeled */
static void
s2_pa_reuse_extent(const struct s2_ins *i, int k, unsigned pos, unsigned *lo, unsigned *n,
                   uint64_t debug2)
{
   const unsigned pair = ROUND_DOWN_TO(pos, S2_LANES);

   *lo = pair;
   *n = S2_FALU_RUN_REGS;
   if (i->kind != S2_INS_ALU || i->in.rpt > 1)
      return;
   switch (i->in.opc) {
   case SGX2_ISA_OPC_FADD:
   case SGX2_ISA_OPC_FSUB:
   case SGX2_ISA_OPC_FMUL:
   case SGX2_ISA_OPC_FMIN:
   case SGX2_ISA_OPC_FMAX:
      /* srcb with lane selects reads within a run of four: in a pair word the registers its
       * written lanes select (s2_float_lane_reads), in a four-lane word any of the four */
      if (k == 1 && ((i->in.unnamed[SGX2_ISA_UNNAMED_C01_L15_17] ^ SGX2_ISA_C01_L15_17_VAL_USUAL) ||
                     (i->in.unnamed[SGX2_ISA_UNNAMED_C01_L19_21] ^ SGX2_ISA_C01_L19_21_VAL_USUAL))) {
         const unsigned lanes = i->in.wmask ? i->in.wmask : SGX2_ISA_WMASK_VAL_XY;
         unsigned lo_off = S2_FALU_RUN_REGS, hi_off = 0;

         if (i->dst.file == S2_I)
            return;
         for (unsigned l = 0; l < S2_LANES; l++) {
            if (!(lanes & BIT(l)))
               continue;
            const int off = s2_float_lane_reads(i, 1, l);
            if (off < 0)
               return;
            lo_off = MIN2(lo_off, (unsigned)off);
            hi_off = MAX2(hi_off, (unsigned)off + 1);
         }
         if (hi_off > lo_off) {
            *lo = pair + lo_off;
            *n = hi_off - lo_off;
         }
         return;
      }
      FALLTHROUGH;
   case SGX2_ISA_OPC_FMA:
      if (k < 0 && i->dst.file != S2_I) {
         const unsigned lanes = i->in.wmask ? i->in.wmask : SGX2_ISA_WMASK_VAL_XY;
         *lo = pair + (lanes == BIT(1));
         *n = util_bitcount(lanes);
         return;
      }
      /* an fma's source: the registers its written lanes read (a lane it doesn't write reads
       * nothing the program needs; fs_dep's coordinate words each read one register of the
       * varying's pair, so the coordinate can take that pair); SGX_COMPILER_DEBUG2=nofmalanes:
       * the pair */
      if (i->in.opc == SGX2_ISA_OPC_FMA && k >= 0 && i->dst.file != S2_I &&
          !(i->in.wmask & ~BITFIELD_MASK(S2_LANES)) && !(debug2 & SGX_DBG2_NO_FMA_LANES)) {
         const unsigned lanes = i->in.wmask ? i->in.wmask : SGX2_ISA_WMASK_VAL_XY;
         unsigned lo_off = S2_LANES, hi_off = 0;

         for (unsigned l = 0; l < S2_LANES; l++) {
            if (!(lanes & BIT(l)))
               continue;
            const int off = s2_float_lane_reads(i, (unsigned)k, l);

            if (off < 0 || off >= (int)S2_LANES) {
               lo_off = S2_LANES;
               break;
            }
            lo_off = MIN2(lo_off, (unsigned)off);
            hi_off = MAX2(hi_off, (unsigned)off + 1);
         }
         if (hi_off > lo_off) {
            *lo = pair + lo_off;
            *n = hi_off - lo_off;
            return;
         }
      }
      *n = S2_LANES;
      return;
   case SGX2_ISA_OPC_OR:
      *lo = pos;
      *n = 1;
      return;
   case SGX2_ISA_OPC_SMP:
      /* the coordinate pair (a cube's three), the texel's run */
      *lo = pos;
      *n = k < 0                                   ? S2_DEP_F32_REGS
           : k == 0 && i->in.dim == S2_SMP_DIM_2D ? S2_DEP_COORD_REGS
                                                  : S2_DEP_F32_REGS - 1;
      return;
   default:
      return;
   }
}

/* the vreg register a ref's comp names (s2_touch's clamp to the vreg's last pair) */
static unsigned
s2_pa_reuse_vreg_reg(const struct s2_vreg *v, unsigned comp)
{
   const unsigned np = DIV_ROUND_UP(v->size, S2_LANES);

   return MIN2(comp, np * S2_LANES - 1);
}

/* the pa register a ref's number is once s2_sample_layout has settled the pa (a merged sample's
 * texel and the iterations moved down over its coordinate's set); -1 when it is not known */
static int
s2_pa_reuse_final(const struct s2_ctx *s, unsigned n)
{
   const struct sgx_ctx *c = s->c;

   if (!s->pds_tex)
      return n >= S2_TEXEL_PA_TAG ? -1 : (int)n;
   if (n >= S2_TEXEL_PA_TAG)
      return (int)(s->pds_others_regs + n - S2_TEXEL_PA_TAG);
   if (n >= c->n_pa_inputs)
      return (int)n;
   for (unsigned k = 0; k < c->n_iters; k++)
      if (n >= c->iters[k].pa && n < c->iters[k].pa + c->iters[k].comps)
         return s2_pds_coord(s, k) ? -1 : (int)(s->pds_iter_pa[k] + n - c->iters[k].pa);
   return -1;
}

/* the iterated pa's last reads, the program's own pa writes, and which vregs may go to pa (NULL:
 * no reuse in this program). Its pa numbers are the final ones (s2_pa_reuse_final) */
static struct s2_pa_live *
s2_pa_reuse_scan(struct s2_ctx *s, const struct s2_ins **by_ip, unsigned n_ins)
{
   struct sgx_ctx *c = s->c;

   if (s2_no_pa_reuse(s) || c->stage != MESA_SHADER_FRAGMENT || s->n_loops ||
       s->discards || s->spill_keyed || s->n_spill_slots || (s->n_samples && !s->pds_tex))
      return NULL;
   unsigned nv = util_dynarray_num_elements(&s->vregs, struct s2_vreg);
   struct s2_pa_live *L = rzalloc(c, struct s2_pa_live);

   L->npa = MIN2(s2_pixel_pa_regs(s), S2_PA_REUSE_REGS);
   L->ok = ralloc_array(L, bool, MAX2(nv, 1));
   L->reg_base = ralloc_array(L, unsigned, MAX2(nv, 1));
   unsigned regs = 0;
   for (unsigned v = 0; v < nv; v++) {
      const struct s2_vreg *r = s2_vreg(s, v);

      L->ok[v] = !r->min_reg && !r->spill_tmp && !r->no_pa_reuse;
      L->reg_base[v] = regs;
      regs += DIV_ROUND_UP(r->size, S2_LANES) * S2_LANES;
   }
   L->first_touch = ralloc_array(L, int, MAX2(regs, 1));
   for (unsigned k = 0; k < regs; k++)
      L->first_touch[k] = -1;
   for (unsigned p = 0; p < S2_PA_REUSE_REGS; p++) {
      L->last_read[p] = -1;
      L->first_write[p] = S2_PA_NEVER;
   }
   /* the program's own writes first: a read after one is of the program's value. A
    * read in the very word that first writes is still of the iterated one: "or pa0, pa0" (a coordinate
    * kept where it was iterated) and a smp that puts its texel over its coordinate */
   for (unsigned ip = 0; ip < n_ins; ip++) {
      const struct s2_ins *i = by_ip[ip];
      unsigned lo, n;

      if (i->dst.file != S2_PA)
         continue;
      const int f = s2_pa_reuse_final(s, i->dst.n);

      if (f < 0)
         return NULL;
      s2_pa_reuse_extent(i, -1, (unsigned)f, &lo, &n, c->debug2);
      for (unsigned p = lo; p < MIN2(lo + n, S2_PA_REUSE_REGS); p++)
         L->first_write[p] = MIN2(L->first_write[p], (int)ip);
   }
   for (unsigned ip = 0; ip < n_ins; ip++) {
      const struct s2_ins *i = by_ip[ip];

      for (int k = -1; k < (int)ARRAY_SIZE(i->src); k++) {
         const struct s2_ref *r = k < 0 ? &i->dst : &i->src[k];
         unsigned lo, n;

         if (r->file == S2_PA && k >= 0) {
            const int f = s2_pa_reuse_final(s, r->n);

            if (f < 0)
               return NULL;
            s2_pa_reuse_extent(i, k, (unsigned)f, &lo, &n, c->debug2);
            for (unsigned p = lo; p < MIN2(lo + n, S2_PA_REUSE_REGS); p++)
               if ((int)ip <= L->first_write[p])
                  L->last_read[p] = MAX2(L->last_read[p], (int)ip);
            continue;
         }
         if (r->file != S2_V)
            continue;
         const struct s2_vreg *v = s2_vreg(s, r->n);

         if (!s2_pa_reuse_slot(i, k < 0, (unsigned)MAX2(k, 0)))
            L->ok[r->n] = false;
         s2_pa_reuse_extent(i, k, r->comp, &lo, &n, c->debug2);
         for (unsigned x = lo; x < lo + n; x++) {
            int *t = &L->first_touch[L->reg_base[r->n] + s2_pa_reuse_vreg_reg(v, x)];

            if (*t < 0)
               *t = (int)ip;
         }
      }
   }
   /* the late-write probes (deplatenopa, depmidnopa): a value first written after the program's
    * last (first) dependent read stays out of dead pa; deppreonlypa: a value still read after
    * the first does too, only one whose whole life is before it may go there */
   const bool late = sgx_debug2(c, SGX_DBG2_DEP_LATE_NO_PA), mid = sgx_debug2(c, SGX_DBG2_DEP_MID_NO_PA);
   bool pre = sgx_debug2(c, SGX_DBG2_DEP_PRE_ONLY_PA);

   /* (the same where a dependent read carries its own LOD, the default: a late pa write in such
    * a program came out in other pixels, sgx_palate's ~1,700 in 300 frames on the S4, gl10g, and
    * no program of glmark2's or Weston's has one; SGX_COMPILER_DEBUG2=lodpareuse: not) */
   for (unsigned ip = 0; ip < n_ins && !pre && !sgx_debug2(c, SGX_DBG2_LOD_PA_REUSE); ip++)
      pre = by_ip[ip]->kind == S2_INS_ALU && by_ip[ip]->in.opc == SGX2_ISA_OPC_SMP &&
            by_ip[ip]->in.lod != S2_SMP_LOD_NONE;
   if (s->n_dep && (late || mid || pre)) {
      int first_smp = -1, last_smp = -1;

      for (unsigned ip = 0; ip < n_ins; ip++)
         if (by_ip[ip]->kind == S2_INS_ALU && by_ip[ip]->in.opc == SGX2_ISA_OPC_SMP) {
            if (first_smp < 0)
               first_smp = (int)ip;
            last_smp = (int)ip;
         }
      const int after = mid || pre ? first_smp : last_smp;

      if (pre && first_smp >= 0)
         for (unsigned ip = (unsigned)first_smp; ip < n_ins; ip++) {
            const struct s2_ins *i = by_ip[ip];

            for (int k = -1; k < (int)ARRAY_SIZE(i->src); k++) {
               const struct s2_ref *r = k < 0 ? &i->dst : &i->src[k];

               if (r->file == S2_V)
                  L->ok[r->n] = false;
            }
         }
      for (unsigned v = 0; v < nv && after >= 0; v++) {
         const struct s2_vreg *r = s2_vreg(s, v);
         const unsigned n_regs = DIV_ROUND_UP(r->size, S2_LANES) * S2_LANES;
         int first = -1;

         for (unsigned k = 0; k < n_regs; k++) {
            const int t = L->first_touch[L->reg_base[v] + k];

            if (t >= 0 && (first < 0 || t < first))
               first = t;
         }
         if (first > after)
            L->ok[v] = false;
      }
   }
   return L;
}

/* whether pa register p may hold register reg of vreg v over [first touch, last] */
static bool
s2_pa_reuse_reg_free(const struct s2_ctx *s, const struct s2_pa_live *L, const struct s2_ins **by_ip,
                     unsigned v, unsigned reg, unsigned p, int last)
{
   const int t = L->first_touch[L->reg_base[v] + reg];

   if (last >= L->first_write[p])
      return false;
   if (t < 0 || L->last_read[p] < t)
      return true;
   if (L->last_read[p] > t)
      return false;
   /* read at the word that first writes it: that word writes this lane alone, so no lane of
    * it writes a register another lane reads */
   const struct s2_ins *i = by_ip[t];

   return i->kind == S2_INS_ALU && !i->in.pred && i->in.rpt <= 1 && i->dst.file == S2_V &&
          i->dst.n == v && (i->in.opc == SGX2_ISA_OPC_FMA || i->in.opc == SGX2_ISA_OPC_FADD ||
                            i->in.opc == SGX2_ISA_OPC_FSUB || i->in.opc == SGX2_ISA_OPC_FMUL) &&
          i->in.wmask == BIT(reg % S2_LANES) &&
          s2_pa_reuse_vreg_reg(s2_vreg((struct s2_ctx *)s, v), i->dst.comp) / S2_LANES == reg / S2_LANES;
}

/* a smp writes its texel over the coordinate it reads (the run the read's own form shares) */
static bool
s2_smp_over_coord(const struct s2_ctx *s, const struct s2_ins *i, const struct s2_vreg *v,
                  const struct s2_vreg *holder)
{
   return i && i->kind == S2_INS_ALU && i->in.opc == SGX2_ISA_OPC_SMP && i->dst.file == S2_V &&
          i->src[0].file == S2_V && s2_vreg((struct s2_ctx *)s, i->dst.n) == v &&
          s2_vreg((struct s2_ctx *)s, i->src[0].n) == holder;
}

static unsigned
s2_place(struct s2_ctx *s, bool apply)
{
   unsigned n = util_dynarray_num_elements(&s->vregs, struct s2_vreg);
   unsigned max_units = 0;
   for (unsigned v = 0; v < n; v++)
      max_units += DIV_ROUND_UP(s2_vreg(s, v)->size, S2_LANES);
   struct s2_unit *units = ralloc_array(s->c, struct s2_unit, MAX2(max_units, 1));
   unsigned m = 0;
   for (unsigned v = 0; v < n; v++) {
      struct s2_vreg *r = s2_vreg(s, v);
      unsigned np = DIV_ROUND_UP(r->size, S2_LANES);
      unsigned minp = r->min_reg / S2_LANES;

      if (r->contig) {
         int first = -1, last = -1;
         for (unsigned j = 0; j < np; j++)
            if (r->pfirst[j] >= 0) {
               if (first < 0 || r->pfirst[j] < first)
                  first = r->pfirst[j];
               if (last < 0 || r->plast[j] > last)
                  last = r->plast[j];
            }
         if (first >= 0)
            units[m++] = (struct s2_unit){.v = r, .j = 0, .np = np,
                                          .first = first, .last = last,
                                          .minp = minp};
      } else {
         for (unsigned j = 0; j < np; j++)
            if (r->pfirst[j] >= 0)
               units[m++] = (struct s2_unit){.v = r, .j = j, .np = 1,
                                             .first = r->pfirst[j],
                                             .last = r->plast[j],
                                             .minp = minp};
      }
   }
   qsort(units, m, sizeof(*units), s2_cmp_unit_first);

   /* each instruction by its ip (s2_liveness numbered them), for s2_inplace_ok */
   unsigned n_ins = 0;
   list_for_each_entry (struct s2_ins, i, &s->ins, link)
      n_ins++;
   const struct s2_ins **by_ip = ralloc_array(s->c, const struct s2_ins *, MAX2(n_ins, 1));
   list_for_each_entry (struct s2_ins, i, &s->ins, link)
      if (i->ip < n_ins)
         by_ip[i->ip] = i;

   /* the last ip of the vreg holding each pair, -1 free */
   int busy[SGX2_ISA_PSRC_NUM_MASK + 1];
   for (unsigned p = 0; p < ARRAY_SIZE(busy); p++)
      busy[p] = -1;
   /* the vreg pair each pair holds (s2_inplace_ok) */
   const struct s2_vreg *hold_v[ARRAY_SIZE(busy)] = {0};
   unsigned hold_j[ARRAY_SIZE(busy)] = {0};
   /* dead-pa reuse: the same for the pa pairs, a vreg pair there kept until its last ip */
   struct s2_pa_live *pl = s2_pa_reuse_scan(s, by_ip, n_ins);
   int pbusy[S2_PA_REUSE_REGS / S2_LANES];
   const struct s2_vreg *phold_v[ARRAY_SIZE(pbusy)] = {0};
   unsigned phold_j[ARRAY_SIZE(pbusy)] = {0};
   for (unsigned p = 0; p < ARRAY_SIZE(pbusy); p++)
      pbusy[p] = -1;
   unsigned top = 0;
   for (unsigned k = 0; k < m; k++) {
      struct s2_unit *u = &units[k];
      unsigned np = u->np, p;
      const struct s2_ins *at = (unsigned)u->first < n_ins ? by_ip[u->first] : NULL;
      const unsigned v = (unsigned)(u->v - s2_vreg(s, 0));

      if (pl && pl->ok[v]) {
         for (p = 0; (p + np) * S2_LANES <= pl->npa; p++) {
            bool free = true;
            for (unsigned j = 0; j < np && free; j++) {
               free = pbusy[p + j] < u->first ||
                      (pbusy[p + j] == u->first &&
                       ((np == 1 && s2_inplace_ok(s, at, u->v, u->j, phold_v[p + j], phold_j[p + j])) ||
                        s2_smp_over_coord(s, at, u->v, phold_v[p + j])));
               for (unsigned l = 0; l < S2_LANES && free; l++)
                  free = s2_pa_reuse_reg_free(s, pl, by_ip, v, (u->j + j) * S2_LANES + l,
                                              (p + j) * S2_LANES + l, u->last);
            }
            if (free)
               break;
         }
         if ((p + np) * S2_LANES <= pl->npa) {
            for (unsigned j = 0; j < np; j++) {
               if (apply)
                  u->v->pairs[u->j + j] = (int)(S2_PAIR_PA_FLAG | (p + j));
               pbusy[p + j] = u->last;
               phold_v[p + j] = u->v;
               phold_j[p + j] = u->j + j;
            }
            continue;
         }
      }
      for (p = u->minp; p + np <= ARRAY_SIZE(busy); p++) {
         bool free = true;
         for (unsigned j = 0; j < np; j++)
            free &= busy[p + j] < u->first ||
                    (busy[p + j] == u->first &&
                     ((np == 1 && at && s2_inplace_ok(s, at, u->v, u->j, hold_v[p + j], hold_j[p + j])) ||
                      (!s2_no_pa_reuse(s) &&
                       s2_smp_over_coord(s, at, u->v, hold_v[p + j]))));
         if (free)
            break;
      }
      if (p + np > ARRAY_SIZE(busy))
         return S2_NO_PLACEMENT;
      if (apply)
         for (unsigned j = 0; j < np; j++)
            u->v->pairs[u->j + j] = p + j;
      for (unsigned j = 0; j < np; j++) {
         busy[p + j] = u->last;
         hold_v[p + j] = u->v;
         hold_j[p + j] = u->j + j;
         top = MAX2(top, (p + j + 1) * S2_LANES);
      }
   }
   return top;
}

/* ------------------------------------------------------------------------
 * liveness by pair and spilling (docs/porting/sgx2-spilling.md)
 *
 * s2_liveness() gives each vreg pair one interval; the spiller also needs
 * every touch of a pair: where it is read, where it is written, how deep in
 * loops each touch is, and so the next use after any point and the last use
 * of all. s2_live_build() records them per pair key (s2_sched_key_layout()'s
 * numbering), over the instruction order s2_liveness() numbered.
 */

/* a touch's kind */
#define S2_LIVE_USE_FLAG  BIT(0) /* a source reads the pair */
#define S2_LIVE_DEF_FLAG  BIT(1) /* the destination writes it */
#define S2_LIVE_PRED_FLAG BIT(2) /* ... under a predicate: the old value may survive */
#define S2_LIVE_NONE      UINT_MAX /* no touch */

struct s2_live_touch {
   unsigned ip;
   uint8_t flags;
   uint8_t depth; /* loops around the touch */
};

struct s2_live {
   unsigned n_ins;
   struct s2_ins **ins;          /* by ip */
   unsigned *depth;              /* loop depth by ip */
   unsigned *first_touch;        /* per key: index into touches */
   unsigned *n_touch;            /* per key */
   struct s2_live_touch *touches;
};

/* the key of a ref's pair, or S2_LIVE_NONE for a ref that names no vreg */
static unsigned
s2_live_key(struct s2_ctx *s, const struct s2_ref *r)
{
   if (r->file != S2_V)
      return S2_LIVE_NONE;
   struct s2_vreg *v = s2_vreg(s, r->n);
   unsigned np = DIV_ROUND_UP(v->size, S2_LANES);
   return s->vreg_key_base[r->n] + MIN2(r->comp / S2_LANES, np - 1);
}

static uint8_t
s2_live_flags(struct s2_ctx *s, const struct s2_ins *i, unsigned key)
{
   uint8_t f = 0;
   if (s2_live_key(s, &i->dst) == key)
      f |= S2_LIVE_DEF_FLAG | (i->in.pred ? S2_LIVE_PRED_FLAG : 0);
   for (unsigned k = 0; k < ARRAY_SIZE(i->src); k++)
      if (s2_live_key(s, &i->src[k]) == key)
         f |= S2_LIVE_USE_FLAG;
   return f;
}

/* every touch of every pair, after s2_liveness() numbered the instructions */
static void
s2_live_build(struct s2_ctx *s, struct s2_live *L)
{
   s2_sched_key_layout(s);
   unsigned n = 0;
   list_for_each_entry (struct s2_ins, i, &s->ins, link)
      n++;
   L->n_ins = n;
   L->ins = ralloc_array(s->c, struct s2_ins *, MAX2(n, 1));
   L->depth = rzalloc_array(s->c, unsigned, MAX2(n, 1));
   L->first_touch = rzalloc_array(s->c, unsigned, s->n_keys);
   L->n_touch = rzalloc_array(s->c, unsigned, s->n_keys);
   unsigned k = 0;
   list_for_each_entry (struct s2_ins, i, &s->ins, link)
      L->ins[k++] = i;

   /* loop depth: the loops whose head label is at or before ip and whose exit is past it */
   int *label_ip = ralloc_array(s->c, int, MAX2(s->n_labels, 1));
   for (k = 0; k < n; k++)
      if (L->ins[k]->kind == S2_INS_LABEL)
         label_ip[L->ins[k]->label] = k;
   for (unsigned l = 0; l < s->n_loops; l++)
      for (int ip = label_ip[s->loops[l].head]; ip < label_ip[s->loops[l].exit]; ip++)
         L->depth[ip]++;

   /* count, then fill (a key appears at most once per instruction) */
   unsigned total = 0;
   for (k = 0; k < n; k++) {
      struct s2_ins *i = L->ins[k];
      uint32_t seen[ARRAY_SIZE(i->src) + 1];
      unsigned ns = 0;
      unsigned keys[ARRAY_SIZE(i->src) + 1] = {
         s2_live_key(s, &i->dst), s2_live_key(s, &i->src[0]), s2_live_key(s, &i->src[1]),
         s2_live_key(s, &i->src[2]),
      };
      for (unsigned j = 0; j < ARRAY_SIZE(keys); j++) {
         bool dup = keys[j] == S2_LIVE_NONE;
         for (unsigned m = 0; m < ns && !dup; m++)
            dup = seen[m] == keys[j];
         if (dup)
            continue;
         seen[ns++] = keys[j];
         L->n_touch[keys[j]]++;
         total++;
      }
   }
   L->touches = ralloc_array(s->c, struct s2_live_touch, MAX2(total, 1));
   unsigned at = 0;
   for (unsigned key = 0; key < s->n_keys; key++) {
      L->first_touch[key] = at;
      at += L->n_touch[key];
      L->n_touch[key] = 0;
   }
   for (k = 0; k < n; k++) {
      struct s2_ins *i = L->ins[k];
      unsigned keys[ARRAY_SIZE(i->src) + 1] = {
         s2_live_key(s, &i->dst), s2_live_key(s, &i->src[0]), s2_live_key(s, &i->src[1]),
         s2_live_key(s, &i->src[2]),
      };
      for (unsigned j = 0; j < ARRAY_SIZE(keys); j++) {
         unsigned key = keys[j];
         if (key == S2_LIVE_NONE)
            continue;
         struct s2_live_touch *t = &L->touches[L->first_touch[key]];
         if (L->n_touch[key] && t[L->n_touch[key] - 1].ip == k)
            continue;
         t[L->n_touch[key]++] = (struct s2_live_touch){
            .ip = k, .flags = s2_live_flags(s, i, key), .depth = L->depth[k],
         };
      }
   }
}

/* the first touch of key after ip, or S2_LIVE_NONE */
static unsigned
s2_live_next_touch(const struct s2_live *L, unsigned key, unsigned ip)
{
   const struct s2_live_touch *t = &L->touches[L->first_touch[key]];
   for (unsigned k = 0; k < L->n_touch[key]; k++)
      if (t[k].ip > ip)
         return t[k].ip;
   return S2_LIVE_NONE;
}

/* the next read of key after ip (a use, not a write), or S2_LIVE_NONE */
static unsigned
s2_live_next_use(const struct s2_live *L, unsigned key, unsigned ip)
{
   const struct s2_live_touch *t = &L->touches[L->first_touch[key]];
   for (unsigned k = 0; k < L->n_touch[key]; k++)
      if (t[k].ip > ip && (t[k].flags & S2_LIVE_USE_FLAG))
         return t[k].ip;
   return S2_LIVE_NONE;
}

/*
 * The last instruction the pair's register must hold its value for: its
 * interval's end (s2_liveness(): the last touch, or the exit of a loop it is
 * carried around). The register is free from the next instruction on.
 */
static int
s2_live_last(struct s2_ctx *s, unsigned v, unsigned pair)
{
   return s2_vreg(s, v)->plast[pair];
}

/* spilling's limits and weights */
#define S2_SPILL_SLOT_DWORDS     S2_LANES /* a pair */
#define S2_SPILL_SLOTS_MAX       ((S2_SPILL_OFFSET_MAX + 1) / S2_SPILL_SLOT_DWORDS)
#define S2_SPILL_LOOP_WEIGHT     8u       /* a touch in a loop counts this much per depth */
#define S2_SPILL_LOOP_DEPTH_MAX  6u       /* (the weight's power stops here) */
#define S2_SPILL_SCORE_SCALE     16u      /* fixed point for the gap per weighted touch */
#define S2_SPILL_PAIR_REGS       2u       /* the spill pair: the base, then the offset (the prologue's temporary) */
#define S2_SPILL_BASE_REG        0u       /* S2_SPILL n: the base */
#define S2_SPILL_OFFSET_REG      1u       /* S2_SPILL n: the offset */
#define S2_SPILL_PAD_SET_REGS    2u       /* the dummy second iteration after one set: a pair */
#define S2_WORD_BITS             32u
#define S2_SPILL_LOCAL_SLOT_SHIFT     16u /* `l` offset register: the slot bytes in the high half */
#define S2_SPILL_LOCAL_SLOT_MIN_BYTES 16u /* S, a multiple of 16 (usse2-isa.md) */
#define S2_SPILL_LOCAL_REGION_SLOTS   SGX_SPILL_LOCAL_REGION_SLOTS /* a region is 64 x S bytes */
/* The region key is g45 x pipes + g17 (g17 the pipe, 0 to pipes - 1): on the SGX544's four
 * pipes 4 x g45 + g17, eight regions (hardware). A core with more pipes is taken to have as
 * many more regions [G] (sgx_core_spill_local_slots()). */
#define S2_SPILL_LOCAL_REGIONS(s)     sgx_core_spill_local_regions((s)->c->core)
#define S2_SPILL_LOCAL_SCRATCH_SLOTS(s) sgx_core_spill_local_slots((s)->c->core)
#define S2_SPILL_FORM_TEXT_BYTES      160u
#define S2_SPILL_LOCAL_HIGH_SHIFT(s)  util_logbase2(S2_PIPES(s)) /* g45's shift in the key */
#define S2_G_PIPE                     17u
#define S2_G_SLOT_HIGH                45u
#define S2_VS_PROBE_INS_MAX      5u /* s2_vs_probe: limm, ld, wdf, limm, st */

/* a touch's weight for the spill cost: S2_SPILL_LOOP_WEIGHT ^ depth */
static unsigned
s2_spill_weight(unsigned depth)
{
   unsigned w = 1;
   for (unsigned d = 0; d < MIN2(depth, S2_SPILL_LOOP_DEPTH_MAX); d++)
      w *= S2_SPILL_LOOP_WEIGHT;
   return w;
}

/*
 * The registers a program may use before its task's window is full, as the
 * winsys checks it: a pixel task's temporaries plus its pa registers (at
 * least the pair) in the window, 96 or pixel_window_regs (sgx544_pctl_iterated()); a vertex task's
 * temporaries, rounded up to fours, plus its attribute dwords in 64.
 */
static unsigned s2_pixel_pa_regs(struct s2_ctx *s);

static unsigned
s2_window_budget(struct s2_ctx *s)
{
   if (s->c->stage == MESA_SHADER_VERTEX) {
      unsigned attr = 0;
      for (unsigned n = 0; n < S2_PA_MASK_WORDS * S2_PA_MASK_WORD_BITS; n++)
         if (s->pa_read[n / S2_PA_MASK_WORD_BITS] & BIT(n % S2_PA_MASK_WORD_BITS))
            attr = n + 1;
      attr = MAX2(MAX2(attr, S2_VERTEX_ATTR_DWORDS_MIN), s->c->opts->vertex_attr_dwords);
      unsigned temps = MIN2((S2_VERTEX_WINDOW_MAX_REGS - attr) / S2_VERTEX_TEMPS_PER_UNIT * S2_VERTEX_TEMPS_PER_UNIT,
                            S2_VERTEX_MAX_TEMPS);
      /* (a spilling one's pair: two of them) */
      unsigned pair = s->spill_keyed ? S2_SPILL_PAIR_REGS : 0;

      return temps > pair ? temps - pair : 0;
   }
   unsigned window = s2_pixel_window_regs(s);
   unsigned pa = MAX2(s2_pixel_pa_regs(s), S2_WINDOW_PA_PAIR_REGS);
   /* a spilling program's base and offset: two temporaries past the allocator's */
   unsigned pair = s->spill_keyed ? S2_SPILL_PAIR_REGS : 0;

   return pa + pair >= window ? 0 : window - pa - pair;
}

/*
 * The groups spill code may not split: a run from a word that writes an
 * internal register to the last word reading one (a wait deschedules, and
 * i0-i3 are assumed lost over it), and a word flagged nosched with the word
 * after it. group_end[ip] is the last ip of ip's group; reloads go before the
 * group's first word, stores after its last.
 */
static void
s2_spill_groups(const struct s2_live *L, unsigned *group_start, unsigned *group_end)
{
   unsigned n = L->n_ins;
   /* each word's own reach */
   for (unsigned ip = 0; ip < n; ip++) {
      const struct s2_ins *i = L->ins[ip];
      unsigned end = ip;
      if (i->kind == S2_INS_ALU && i->dst.file == S2_I) {
         /* to the last reader of an internal register before the next write of it */
         for (unsigned k = ip + 1; k < n; k++) {
            const struct s2_ins *j = L->ins[k];
            if (j->kind != S2_INS_ALU)
               break;
            for (unsigned m = 0; m < ARRAY_SIZE(j->src); m++)
               if (j->src[m].file == S2_I)
                  end = k;
            if (j->dst.file == S2_I && j->dst.n == i->dst.n)
               break;
         }
      }
      if (i->kind == S2_INS_ALU && i->in.nosched && ip + 1 < n &&
          L->ins[ip + 1]->kind == S2_INS_ALU)
         end = MAX2(end, ip + 1);
      group_end[ip] = end;
   }
   /* overlapping reaches merge into one group */
   for (unsigned ip = 0; ip < n;) {
      unsigned st = ip, end = group_end[ip];
      for (ip++; ip < n && ip <= end; ip++)
         end = MAX2(end, group_end[ip]);
      for (unsigned k = st; k < ip; k++) {
         group_start[k] = st;
         group_end[k] = end;
      }
   }
}

/* whether a pair may be spilled: an ordinary temporary, alone */
static bool
s2_spillable(struct s2_ctx *s, unsigned v)
{
   struct s2_vreg *r = s2_vreg(s, v);
   return !r->contig && !r->min_reg && !r->spill_tmp;
}

static struct s2_ins *
s2_new_ins(struct s2_ctx *s, enum sgx2_isa_opc opc)
{
   struct s2_ins *i = rzalloc(s->c, struct s2_ins);
   i->kind = S2_INS_ALU;
   i->in.opc = opc;
   return i;
}

static void s2_spill_describe(struct s2_ctx *s, struct sgx_shader *out);

/* the second output of sgx_compile_options.o1_probe, at a pixel program's start */
static void
s2_o1_probe(struct s2_ctx *s)
{
   struct s2_ins *i = s2_new_ins(s, SGX2_ISA_OPC_LIMM);

   i->in.imm = s->c->opts->o1_probe_value;
   i->dst = s2_ref(S2_O, 1);
   s->n_ins++;
   list_add(&i->link, &s->ins);
}

/*
 * The memory probe at a vertex program's start (sgx_compile_options.vs_probe): the words a pixel
 * task's loads and stores ran with (usse2-isa.md, "Loads and stores from a pixel task"). That a
 * vertex task takes them is a guess until it has run: nothing but the probe uses this.
 */
static void
s2_vs_probe(struct s2_ctx *s)
{
   const struct sgx_compile_options *o = s->c->opts;
   const bool load = o->vs_probe == SGX_VS_PROBE_LOAD;
   const struct s2_ref value = s2_vref(s2_new_vreg(s, 1), 0);
   const struct s2_ref base = s2_vref(s2_new_vreg(s, 1), 0);
   struct s2_ins *w[S2_VS_PROBE_INS_MAX];
   unsigned n = 0;

   if (load) {
      const struct s2_ref from = s2_vref(s2_new_vreg(s, 1), 0);

      w[n] = s2_new_ins(s, SGX2_ISA_OPC_LIMM);
      w[n]->in.imm = o->vs_probe_src_va;
      w[n]->in.skipinv = true;
      w[n++]->dst = from;
      w[n] = s2_new_ins(s, SGX2_ISA_OPC_LD);
      w[n]->in.drc = S2_SPILL_DRC;
      w[n]->src[0] = from;
      w[n]->src[1] = s2_ref(S2_IMM, 0);
      w[n]->src[2] = s2_ref(S2_IMM, 0); /* no range: the assembler's unused source */
      w[n++]->dst = value;
      w[n] = s2_new_ins(s, SGX2_ISA_OPC_WDF);
      w[n++]->in.drc = S2_SPILL_DRC;
   } else {
      w[n] = s2_new_ins(s, SGX2_ISA_OPC_LIMM);
      w[n]->in.imm = SGX_VS_PROBE_VALUE;
      w[n]->in.skipinv = true;
      w[n++]->dst = value;
   }
   w[n] = s2_new_ins(s, SGX2_ISA_OPC_LIMM);
   w[n]->in.imm = o->vs_probe_va;
   w[n]->in.skipinv = true;
   w[n++]->dst = base;
   w[n] = s2_new_ins(s, SGX2_ISA_OPC_ST);
   w[n]->src[0] = base;
   w[n]->src[1] = s2_ref(S2_IMM, 0);
   w[n++]->src[2] = value;
   while (n-- > 0) {
      if (w[n]->in.opc == SGX2_ISA_OPC_LD || w[n]->in.opc == SGX2_ISA_OPC_ST) {
         w[n]->in.am = S2_LDST_AM_VAL_ABSOLUTE;
         w[n]->in.size = S2_LDST_SIZE_VAL_DWORD;
         w[n]->in.rpt = S2_SPILL_RPT;
         w[n]->in.moe = true;
      }
      s->n_ins++;
      list_add(&w[n]->link, &s->ins);
   }
}

/* SGX_VS_PROBE_SLOT's words (sgx_compiler.h): the base and region key, then each value and its store */
#define S2_VS_SLOT_PROBE_INS_MAX 32u
#define S2_VS_SLOT_PROBE_G_REGS  3u
#define S2_VS_SLOT_PROBE_G_ENV  "SGX_COMPILER_VS_PROBE_G" /* "a,b,c": the three g registers */
static const uint8_t s2_vs_slot_probe_g[S2_VS_SLOT_PROBE_G_REGS] = {21u, 22u, 24u};

/* SGX_VS_PROBE_SLOT at a vertex program's start (a probe of which instances share a region and
 * slot, and of what a core register reads in a vertex task; nothing but the probe uses it) */
static void
s2_vs_slot_probe(struct s2_ctx *s)
{
   const struct sgx_compile_options *o = s->c->opts;
   const unsigned slot_shift = util_logbase2(SGX_VS_PROBE_SLOT_BYTES * SGX_SPILL_LOCAL_REGION_SLOTS);
   const struct s2_ref base = s2_vref(s2_new_vreg(s, 1), 0), t = s2_vref(s2_new_vreg(s, 1), 0);
   struct s2_ins *w[S2_VS_SLOT_PROBE_INS_MAX];
   unsigned n = 0, g[S2_VS_SLOT_PROBE_G_REGS];
   const char *ge = getenv(S2_VS_SLOT_PROBE_G_ENV);

   for (unsigned k = 0; k < S2_VS_SLOT_PROBE_G_REGS; k++)
      g[k] = s2_vs_slot_probe_g[k];
   if (ge)
      sscanf(ge, "%u,%u,%u", &g[0], &g[1], &g[2]);
   w[n] = s2_new_ins(s, SGX2_ISA_OPC_LIMM);
   w[n]->in.imm = o->vs_probe_va;
   w[n++]->dst = base;
   for (unsigned k = 0; k < 2; k++) {
      w[n] = s2_new_ins(s, SGX2_ISA_OPC_SHL);
      w[n]->dst = t;
      w[n]->src[1] = s2_ref(S2_G, k ? S2_G_PIPE : S2_G_SLOT_HIGH);
      w[n++]->src[2] = s2_ref(S2_IMM, slot_shift + (k ? 0 : S2_SPILL_LOCAL_HIGH_SHIFT(s)));
      w[n] = s2_new_ins(s, SGX2_ISA_OPC_OR);
      w[n]->dst = base;
      w[n]->src[1] = base;
      w[n++]->src[2] = t;
   }
   for (unsigned d = 0; d <= S2_VS_SLOT_PROBE_G_REGS; d++) {
      const struct s2_ref v = s2_vref(s2_new_vreg(s, 1), 0), off = s2_vref(s2_new_vreg(s, 1), 0);

      if (!d && o->vs_probe_src_va == SGX_VS_PROBE_SLOT_NO_LDR) {
         w[n] = s2_new_ins(s, SGX2_ISA_OPC_OR);
         w[n]->dst = v;
         w[n]->src[1] = s2_ref(S2_G, S2_G_SLOT_HIGH);
         w[n++]->src[2] = s2_ref(S2_IMM, 0);
      } else if (!d) {
         w[n] = s2_new_ins(s, SGX2_ISA_OPC_LDR);
         w[n]->in.imm = o->vs_probe_src_va;
         w[n]->in.drc = S2_SPILL_DRC;
         w[n++]->dst = v;
         w[n] = s2_new_ins(s, SGX2_ISA_OPC_WDF);
         w[n++]->in.drc = S2_SPILL_DRC;
      } else {
         w[n] = s2_new_ins(s, SGX2_ISA_OPC_OR);
         w[n]->dst = v;
         w[n]->src[1] = s2_ref(S2_G, MIN2(g[d - 1], S2_G_SLOT_HIGH));
         w[n++]->src[2] = s2_ref(S2_IMM, 0);
      }
      w[n] = s2_new_ins(s, SGX2_ISA_OPC_LIMM);
      w[n]->in.imm = SGX_VS_PROBE_SLOT_BYTES << S2_SPILL_LOCAL_SLOT_SHIFT | d * S2_SPILL_DWORD_BYTES;
      w[n++]->dst = off;
      w[n] = s2_new_ins(s, SGX2_ISA_OPC_ST);
      w[n]->in.am = S2_LDST_AM_VAL_LOCAL;
      w[n]->in.size = S2_LDST_SIZE_VAL_DWORD;
      w[n]->in.rpt = S2_SPILL_RPT;
      w[n]->in.moe = true;
      w[n]->src[0] = base;
      w[n]->src[1] = off;
      w[n++]->src[2] = v;
   }
   assert(n <= S2_VS_SLOT_PROBE_INS_MAX);
   /* (each word added at the start in reverse: they run in order, before the program) */
   while (n-- > 0) {
      w[n]->in.skipinv = w[n]->in.opc == SGX2_ISA_OPC_LIMM;
      s->n_ins++;
      list_add(&w[n]->link, &s->ins);
   }
}

/* a spill word's mode: `l` with SGX_SPILL_MODE=l, `a` from a keyed base, else `l` (shared) */
static unsigned
s2_spill_am(const struct s2_ctx *s)
{
   return s->spill_keyed && !s->spill_local ? S2_LDST_AM_VAL_ABSOLUTE : S2_LDST_AM_VAL_LOCAL;
}

/*
 * A spill word's offset operand: the dword immediate, or in `l` mode the stock form
 * (usse2-isa.md, "The spill instructions"), a register holding (S << 16) | byte offset, S the
 * slot bytes: a limm into the spill pair's offset temporary, its high half filled in once S is known
 * (s2_spill_prologue). The limm goes before `at` (before) or right after it (!before).
 */
static struct s2_ref
s2_spill_offset(struct s2_ctx *s, unsigned dword, bool skipinv, struct list_head *at, bool before)
{
   if (!s->spill_local)
      return s2_ref(S2_IMM, dword);
   struct s2_ins *l = s2_new_ins(s, SGX2_ISA_OPC_LIMM);
   l->in.imm = dword * S2_SPILL_DWORD_BYTES;
   l->in.skipinv = skipinv;
   l->spill_packed = true;
   l->dst = s2_ref(S2_SPILL, S2_SPILL_OFFSET_REG);
   if (before)
      list_addtail(&l->link, at);
   else
      list_add(&l->link, at);
   return l->dst;
}

/* the register a spill load or store addresses from: this instance's base in the spill pair with
 * a slot key, else the scratch base in sa */
static struct s2_ref
s2_spill_base(const struct s2_ctx *s)
{
   return s->spill_keyed ? s2_ref(S2_SPILL, S2_SPILL_BASE_REG) : s2_ref(S2_SA, s->spill_sa);
}

/*
 * Spill everywhere: every group that touches the pair gets a new vreg in its
 * place (the allocator puts it in whatever pair is free there), loaded from
 * the pair's slot before the group when the group reads the pair or writes it
 * after its first definition (a one-lane or predicated write keeps the other
 * lane), and stored back after the group when the group writes it. Each load
 * is waited on right before the group (phase 2: DRC 0, no latency hiding).
 */
static void
s2_spill_pair(struct s2_ctx *s, const struct s2_live *L, const unsigned *group_start,
              const unsigned *group_end, unsigned v, unsigned pair)
{
   unsigned key = s->vreg_key_base[v] + pair;
   const struct s2_live_touch *t = &L->touches[L->first_touch[key]];
   unsigned nt = L->n_touch[key];
   unsigned slot = s->n_spill_slots++;
   unsigned offset = slot * S2_SPILL_SLOT_DWORDS;
   struct s2_vreg *r = s2_vreg(s, v);
   unsigned dwords = MIN2(r->size - pair * S2_LANES, S2_SPILL_SLOT_DWORDS);
   unsigned first_def_ip = S2_LIVE_NONE;
   unsigned np = DIV_ROUND_UP(r->size, S2_LANES);

   for (unsigned k = 0; k < nt && first_def_ip == S2_LIVE_NONE; k++)
      if (t[k].flags & S2_LIVE_DEF_FLAG)
         first_def_ip = t[k].ip;

   for (unsigned k = 0; k < nt;) {
      unsigned g0 = group_start[t[k].ip], g1 = group_end[t[k].ip];
      bool load = false, store = false, skipinv = false, helper = false;
      unsigned nv = s2_new_vreg(s, S2_SPILL_SLOT_DWORDS);
      s2_vreg(s, nv)->spill_tmp = true;
      r = s2_vreg(s, v); /* (the array may have moved) */

      for (; k < nt && t[k].ip <= g1; k++) {
         if (t[k].flags & S2_LIVE_USE_FLAG)
            load = true;
         if (t[k].flags & S2_LIVE_DEF_FLAG) {
            store = true;
            /* the first write needs nothing kept; any later one keeps the
             * lane (or the whole value, predicated) it does not write */
            if (t[k].ip != first_def_ip || (t[k].flags & S2_LIVE_PRED_FLAG))
               load = true;
         }
      }
      for (unsigned ip = g0; ip <= g1; ip++) {
         struct s2_ins *i = L->ins[ip];
         struct s2_ref *refs[] = {&i->dst, &i->src[0], &i->src[1], &i->src[2]};
         skipinv |= i->in.skipinv;
         helper |= i->helper;
         for (unsigned m = 0; m < ARRAY_SIZE(refs); m++)
            if (refs[m]->file == S2_V && refs[m]->n == v &&
                MIN2(refs[m]->comp / S2_LANES, np - 1) == pair) {
               refs[m]->n = nv;
               refs[m]->comp %= S2_LANES;
            }
      }
      /*
       * One word a dword, each with [moe] (the address is base + 4 x offset; without it
       * base + 4 x (offset + 1)), and no repeat: a repeat with moe steps every operand,
       * the base register too (usse2-isa.md, "Loads and stores from a pixel task").
       */
      /* (a value an uncovered pixel needs is stored and reloaded there too) */
      skipinv &= !helper;
      if (load) {
         for (unsigned d = 0; d < dwords; d++) {
            struct s2_ins *ld = s2_new_ins(s, SGX2_ISA_OPC_LD);
            ld->in.am = s2_spill_am(s);
            ld->in.size = S2_LDST_SIZE_VAL_DWORD;
            ld->in.rpt = S2_SPILL_RPT;
            ld->in.moe = true;
            ld->in.drc = S2_SPILL_DRC;
            ld->in.skipinv = skipinv;
            ld->dst = s2_vref(nv, d);
            ld->src[0] = s2_spill_base(s);
            ld->src[1] = s2_spill_offset(s, offset + d, skipinv, &L->ins[g0]->link, true);
            ld->src[2] = s2_ref(S2_IMM, 0); /* no range: the assembler's unused source */
            list_addtail(&ld->link, &L->ins[g0]->link);
         }
         struct s2_ins *w = s2_new_ins(s, SGX2_ISA_OPC_WDF);
         w->in.drc = S2_SPILL_DRC;
         w->in.skipinv = skipinv;
         list_addtail(&w->link, &L->ins[g0]->link);
      }
      if (store) {
         /* list_add after g1 in reverse, so the words run in dword order */
         for (unsigned d = dwords; d-- > 0;) {
            struct s2_ins *st = s2_new_ins(s, SGX2_ISA_OPC_ST);
            st->in.am = s2_spill_am(s);
            st->in.size = S2_LDST_SIZE_VAL_DWORD;
            st->in.rpt = S2_SPILL_RPT;
            st->in.moe = true;
            st->in.skipinv = skipinv;
            st->src[0] = s2_spill_base(s);
            st->src[2] = s2_vref(nv, d);
            list_add(&st->link, &L->ins[g1]->link);
            /* (its offset limm, added after g1 now, runs before it) */
            st->src[1] = s2_spill_offset(s, offset + d, skipinv, &L->ins[g1]->link, false);
         }
      }
   }
}

/*
 * Pick the pair to spill: over the instructions where more pairs are live
 * than the budget holds, the pair live there but not touched there whose
 * span without a touch around it is longest per weighted touch (Belady's
 * furthest next use, with loops counting S2_SPILL_LOOP_WEIGHT per depth).
 * Returns false when no pair would relieve any of them.
 */
static bool
s2_spill_pick(struct s2_ctx *s, const struct s2_live *L, unsigned budget_pairs,
              unsigned *pv, unsigned *ppair)
{
   unsigned n = L->n_ins, nv = util_dynarray_num_elements(&s->vregs, struct s2_vreg);
   unsigned *live = rzalloc_array(s->c, unsigned, MAX2(n, 1));
   for (unsigned v = 0; v < nv; v++) {
      struct s2_vreg *r = s2_vreg(s, v);
      for (unsigned j = 0; j < DIV_ROUND_UP(r->size, S2_LANES); j++)
         if (r->pfirst[j] >= 0)
            for (int ip = r->pfirst[j]; ip <= r->plast[j]; ip++)
               live[ip]++;
   }
   uint64_t best = 0;
   bool found = false;
   for (unsigned v = 0; v < nv; v++) {
      if (!s2_spillable(s, v))
         continue;
      struct s2_vreg *r = s2_vreg(s, v);
      for (unsigned j = 0; j < DIV_ROUND_UP(r->size, S2_LANES); j++) {
         unsigned key = s->vreg_key_base[v] + j;
         const struct s2_live_touch *t = &L->touches[L->first_touch[key]];
         unsigned nt = L->n_touch[key], weight = 0;
         if (r->pfirst[j] < 0 || !nt)
            continue;
         for (unsigned k = 0; k < nt; k++)
            weight += s2_spill_weight(t[k].depth);
         /* the longest gap between two touches (or the last touch and the
          * interval's end) over an instruction past the budget */
         unsigned gap = 0;
         for (unsigned k = 0; k < nt; k++) {
            unsigned from = t[k].ip;
            unsigned to = k + 1 < nt ? t[k + 1].ip : (unsigned)r->plast[j] + 1;
            bool over = false;
            for (unsigned ip = from + 1; ip < to && !over; ip++)
               over = live[ip] > budget_pairs;
            if (over)
               gap = MAX2(gap, to - from);
         }
         if (!gap)
            continue;
         uint64_t score = (uint64_t)gap * S2_SPILL_SCORE_SCALE / weight;
         if (!found || score > best) {
            best = score;
            *pv = v;
            *ppair = j;
            found = true;
         }
      }
   }
   return found;
}

/*
 * Spill pairs, one at a time, until the allocator places the program within
 * its budget. The spill code goes in after scheduling, so the words a program
 * that fits gets are never touched. Fails (and leaves the rest to
 * s2_allocate()'s messages) when nothing more can be spilled.
 */
static unsigned s2_pixel_pa_regs(struct s2_ctx *s);

/*
 * With a slot key (sgx_compile_options.spill_key_*), the program's first words make this
 * instance's base: the spill pair's base = sa base | (key x slot bytes), the key's parts
 * shifted and ORed (the pair's offset register a temporary). The scratch is aligned to its
 * size, so the OR is the add.
 */
static void
s2_spill_prologue(struct s2_ctx *s)
{
   const struct sgx_compile_options *o = s->c->opts;
   unsigned bytes = util_next_power_of_two(MAX2(s->n_spill_slots * S2_SPILL_SLOT_DWORDS * S2_SPILL_DWORD_BYTES,
                                                S2_SPILL_LOCAL_SLOT_MIN_BYTES));
   unsigned slot_shift = util_logbase2(bytes);
   struct list_head *at = &s->ins;
   struct s2_ref base = s2_ref(S2_SPILL, S2_SPILL_BASE_REG), tmp = s2_ref(S2_SPILL, S2_SPILL_OFFSET_REG);
   /* `l` mode: the region key pipes x g45 + g17 (usse2-isa.md, "The per-instance scratch
    * slot"), each region S2_SPILL_LOCAL_REGION_SLOTS slots; else the options' key */
   static const uint8_t local_g[] = {S2_G_SLOT_HIGH, S2_G_PIPE};
   const uint8_t local_shift[] = {S2_SPILL_LOCAL_HIGH_SHIFT(s), 0};
   const uint8_t *key_g = s->spill_local ? local_g : o->spill_key_g;
   const uint8_t *key_shift = s->spill_local ? local_shift : o->spill_key_shift;
   unsigned n_key = s->spill_local ? ARRAY_SIZE(local_g) : o->n_spill_key;

   s->spill_slot_bytes = bytes;
   if (s->spill_local) {
      slot_shift += util_logbase2(S2_SPILL_LOCAL_REGION_SLOTS);
      list_for_each_entry(struct s2_ins, i, &s->ins, link)
         if (i->spill_packed)
            i->in.imm |= bytes << S2_SPILL_LOCAL_SLOT_SHIFT;
   }
   for (unsigned k = 0; k <= n_key; k++) {
      bool last = k == n_key;
      struct s2_ins *i = s2_new_ins(s, last || k ? SGX2_ISA_OPC_OR : SGX2_ISA_OPC_SHL);

      if (!last && key_shift[k] + slot_shift >= S2_WORD_BITS) {
         sgx_fail(s->c, "USSE2: the spill key's part %u shifted past 32 bits", k);
         return;
      }
      if (!last && k) { /* tmp = g << shift, then base |= tmp */
         struct s2_ins *sh = s2_new_ins(s, SGX2_ISA_OPC_SHL);
         sh->dst = tmp;
         sh->src[1] = s2_ref(S2_G, key_g[k]);
         sh->src[2] = s2_ref(S2_IMM, key_shift[k] + slot_shift);
         list_add(&sh->link, at);
         at = &sh->link;
      }
      i->dst = base;
      if (last && !s->spill_sa) {
         /* a vertex program's: the scratch's address, an immediate in the offset temporary */
         struct s2_ins *l = s2_new_ins(s, SGX2_ISA_OPC_LIMM);

         l->in.imm = o->vertex_spill_base;
         l->dst = tmp;
         list_add(&l->link, at);
         at = &l->link;
         i->src[1] = base;
         i->src[2] = tmp;
      } else if (last) {
         i->src[1] = base;
         i->src[2] = s2_ref(S2_SA, s->spill_sa);
      } else if (k) {
         i->src[1] = base;
         i->src[2] = tmp;
      } else {
         i->src[1] = s2_ref(S2_G, key_g[k]);
         i->src[2] = s2_ref(S2_IMM, key_shift[k] + slot_shift);
      }
      list_add(&i->link, at);
      at = &i->link;
   }
}

static void s2_spill_loop(struct s2_ctx *s, unsigned budget);
static unsigned s2_sa_past_used(struct s2_ctx *s);

static void
s2_spill(struct s2_ctx *s, unsigned budget)
{
   const bool vertex_imm = s->c->stage == MESA_SHADER_VERTEX && s->c->opts->vertex_spill_base;

   if (vertex_imm) {
      /* a vertex program: the `l` form, its scratch base an immediate (s2_spill_prologue) */
      s->spill_keyed = true;
      s->spill_local = true;
      budget = MIN2(budget, s2_window_budget(s));
   } else if (!s->spill_sa) {
      /* (sec_sa: past the program's own values, which may reach sa10) */
      unsigned reg = s->c->sec_sa ? MAX2(S2_SA_FIRST_UNIFORM_REG + s->n_uniforms++, s2_sa_past_used(s))
                                  : S2_SA_FIRST_UNIFORM_REG + s->n_uniforms++;
      if (reg > S2_SA_LAST_REG) {
         sgx_fail(s->c, "USSE2: no sa register left for the scratch base");
         return;
      }
      s->spill_sa = reg;
   }
   if (s->c->stage == MESA_SHADER_FRAGMENT) {
      /* the stock `l` form (sgx2-spilling.md, "Sixth round": 18/18 on the tablet); a key in
       * the options is the `a`-mode debug form (SGX_SPILL_MODE=a) */
      s->spill_keyed = true;
      s->spill_local = !s->c->opts->n_spill_key;
      /* the spill pair (the base and the offset) takes two of the window's temporaries */
      budget = MIN2(budget, s2_window_budget(s));
      /* SGX_SPILL_MAX_TEMPS (an A/B knob): fewer temporaries, the pair included */
      if (s->c->opts->spill_max_temps)
         budget = MIN2(budget, s->c->opts->spill_max_temps > S2_SPILL_PAIR_REGS
                                  ? s->c->opts->spill_max_temps - S2_SPILL_PAIR_REGS : 0);
   }
   s2_spill_loop(s, budget);
   if (s->spill_keyed && s->n_spill_slots && !s->c->failed) {
      s2_spill_prologue(s);
      s2_liveness(s);
   }
}

static void
s2_spill_loop(struct s2_ctx *s, unsigned budget)
{
   /* the live pairs a spill must bring an instruction under: the budget's, then (a vertex
    * program's) fewer while the placement still passes the budget with no instruction over it
    * (contiguous blocks and fragmentation cost the allocator more than the live count). A pixel
    * program keeps the budget's: narrowed, GLES3 texture.units.all_units.only_cube.1's drew
    * wrong (vk10g; its fallback without the spill draws right) */
   unsigned pick_pairs = budget / S2_LANES;

   for (;;) {
      s2_liveness(s);
      unsigned top = s2_place(s, false);
      if (top != S2_NO_PLACEMENT && top <= budget)
         return;
      if (s->n_spill_slots == S2_SPILL_SLOTS_MAX)
         return;
      struct s2_live L;
      s2_live_build(s, &L);
      unsigned *gs = ralloc_array(s->c, unsigned, MAX2(L.n_ins, 1));
      unsigned *ge = ralloc_array(s->c, unsigned, MAX2(L.n_ins, 1));
      s2_spill_groups(&L, gs, ge);
      unsigned v, pair;
      bool picked;
      while (!(picked = s2_spill_pick(s, &L, pick_pairs, &v, &pair)) && pick_pairs &&
             s->c->stage == MESA_SHADER_VERTEX)
         pick_pairs--;
      if (!picked)
         return;
      s2_spill_pair(s, &L, gs, ge, v, pair);
   }
}

/* ------------------------------------------------------------------------
 * liveness checks on hand-built programs (sgx2_compile_test's liveness_*) */

struct s2_selftest {
   char *msg;
   size_t n;
   unsigned failed;
};

static void
s2_selftest_check(struct s2_selftest *t, bool ok, const char *what, unsigned got, unsigned want)
{
   if (ok)
      return;
   if (!t->failed++)
      snprintf(t->msg, t->n, "%s: %u, expected %u", what, got, want);
}

#define S2_SELFTEST_EQ(t, got, want, what) \
   s2_selftest_check((t), (unsigned)(got) == (unsigned)(want), (what), (got), (want))

static struct s2_ins *
s2_selftest_op(struct s2_ctx *s, struct s2_ref d, struct s2_ref a, struct s2_ref b)
{
   struct s2_ins *i = s2_add(s, SGX2_ISA_OPC_FADD);
   i->dst = d;
   i->src[1] = a;
   i->src[2] = b;
   return i;
}

static struct s2_ctx *
s2_selftest_ctx(void *mem)
{
   struct sgx_ctx *c = rzalloc(mem, struct sgx_ctx);
   struct s2_ctx *s = rzalloc(mem, struct s2_ctx);
   c->stage = MESA_SHADER_FRAGMENT;
   s->c = c;
   util_dynarray_init(&s->vregs, c);
   list_inithead(&s->ins);
   return s;
}

unsigned
sgx2_liveness_selftest(char *msg, size_t n)
{
   struct s2_selftest t = {.msg = msg, .n = n};
   void *mem = ralloc_context(NULL);
   struct s2_live L;
   const struct s2_ref none = {0}, out = s2_ref(S2_O, 0);

   if (n)
      msg[0] = '\0';

   /* straight code: a = 1; b = 2; c = a + b; o0 = c + c */
   {
      struct s2_ctx *s = s2_selftest_ctx(mem);
      unsigned a = s2_new_vreg(s, 1), b = s2_new_vreg(s, 1), c = s2_new_vreg(s, 1);
      s2_selftest_op(s, s2_vref(a, 0), none, none);
      s2_selftest_op(s, s2_vref(b, 0), none, none);
      s2_selftest_op(s, s2_vref(c, 0), s2_vref(a, 0), s2_vref(b, 0));
      s2_selftest_op(s, out, s2_vref(c, 0), s2_vref(c, 0));
      s2_liveness(s);
      s2_live_build(s, &L);
      S2_SELFTEST_EQ(&t, s2_live_last(s, a, 0), 2, "straight: a's last use");
      S2_SELFTEST_EQ(&t, s2_live_last(s, c, 0), 3, "straight: c's last use");
      S2_SELFTEST_EQ(&t, s2_live_next_use(&L, s->vreg_key_base[a], 0), 2, "straight: a's next use");
      S2_SELFTEST_EQ(&t, s2_live_next_use(&L, s->vreg_key_base[a], 2), S2_LIVE_NONE,
                     "straight: a after its last use");
      S2_SELFTEST_EQ(&t, L.touches[L.first_touch[s->vreg_key_base[c]]].flags, S2_LIVE_DEF_FLAG,
                     "straight: c's first touch");
      S2_SELFTEST_EQ(&t, L.touches[L.first_touch[s->vreg_key_base[c]] + 1].flags,
                     S2_LIVE_USE_FLAG, "straight: c's read");
      /* a and b are read for the last time at 2, where c is written: a one-pair float word
       * reads before it writes, so c takes a's pair (s2_inplace_ok) */
      S2_SELFTEST_EQ(&t, s2_place(s, false), S2_LANES * 2, "straight: temporaries");
      /* SGX_COMPILER_DEBUG2=noinplace: c takes a third pair (a register is free after its
       * last use, not at it) */
      s->c->debug2 = SGX_DBG2_NO_INPLACE;
      S2_SELFTEST_EQ(&t, s2_place(s, false), S2_LANES * 3, "straight: temporaries, noinplace");
      s->c->debug2 = 0;
   }

   /* one-lane writes: v.x = 1; v.y = 2 (predicated); o0 = v.x + v.y */
   {
      struct s2_ctx *s = s2_selftest_ctx(mem);
      unsigned v = s2_new_vreg(s, S2_LANES);
      s2_selftest_op(s, s2_vref(v, 0), none, none);
      s2_selftest_op(s, s2_vref(v, 1), none, none)->in.pred = SGX2_ISA_PRED3_P0;
      s2_selftest_op(s, out, s2_vref(v, 0), s2_vref(v, 1));
      s2_liveness(s);
      s2_live_build(s, &L);
      unsigned key = s->vreg_key_base[v];
      S2_SELFTEST_EQ(&t, L.n_touch[key], 3, "lanes: touches of the pair");
      S2_SELFTEST_EQ(&t, L.touches[L.first_touch[key] + 1].flags,
                     S2_LIVE_DEF_FLAG | S2_LIVE_PRED_FLAG, "lanes: the predicated write");
      S2_SELFTEST_EQ(&t, s2_live_next_touch(&L, key, 0), 1, "lanes: the touch after the first");
   }

   /* a loop: a = 1; loop { o0 = a + a } ; a is carried to the loop's exit */
   {
      struct s2_ctx *s = s2_selftest_ctx(mem);
      unsigned a = s2_new_vreg(s, 1);
      struct s2_loop l = {.head = s2_new_label(s), .exit = s2_new_label(s)};
      s->loops[s->n_loops++] = l;
      s2_selftest_op(s, s2_vref(a, 0), none, none); /* 0 */
      s2_label(s, l.head);                          /* 1 */
      s2_selftest_op(s, out, s2_vref(a, 0), s2_vref(a, 0)); /* 2 */
      s2_br(s, l.head, SGX2_ISA_PRED3_P0);          /* 3 */
      s2_label(s, l.exit);                          /* 4 */
      s2_liveness(s);
      s2_live_build(s, &L);
      S2_SELFTEST_EQ(&t, s2_live_last(s, a, 0), 4, "loop: a lives to the loop's exit");
      S2_SELFTEST_EQ(&t, L.depth[0], 0, "loop: depth before the loop");
      S2_SELFTEST_EQ(&t, L.depth[2], 1, "loop: depth in the loop");
      S2_SELFTEST_EQ(&t, L.touches[L.first_touch[s->vreg_key_base[a]] + 1].depth, 1,
                     "loop: the read's depth");
   }

   /* a loop-carried value with nothing before the loop: loop { o0 = a + a; b = 1; a = b } (tmp
    * of dEQP's vector_subscript dynamic-loop writes). a is read before the body writes it, so it
    * holds the last trip's value on the next one: it lives from the head to the exit, and b,
    * written between, takes another pair */
   {
      struct s2_ctx *s = s2_selftest_ctx(mem);
      unsigned a = s2_new_vreg(s, 1), b = s2_new_vreg(s, 1);
      struct s2_loop l = {.head = s2_new_label(s), .exit = s2_new_label(s)};
      s->loops[s->n_loops++] = l;
      s2_label(s, l.head);                                  /* 0 */
      s2_selftest_op(s, out, s2_vref(a, 0), s2_vref(a, 0)); /* 1 */
      s2_selftest_op(s, s2_vref(b, 0), none, none);         /* 2 */
      s2_selftest_op(s, s2_vref(a, 0), s2_vref(b, 0), none); /* 3 */
      s2_br(s, l.head, SGX2_ISA_PRED3_P0);                  /* 4 */
      s2_label(s, l.exit);                                  /* 5 */
      s2_liveness(s);
      S2_SELFTEST_EQ(&t, s2_vreg(s, a)->pfirst[0], 0, "carried: a lives from the loop's head");
      S2_SELFTEST_EQ(&t, s2_live_last(s, a, 0), 5, "carried: a lives to the loop's exit");
      S2_SELFTEST_EQ(&t, s2_vreg(s, b)->plast[0], 3, "carried: b ends at its read");
   }

   /* a group: an internal register's writer and its readers stay together */
   {
      struct s2_ctx *s = s2_selftest_ctx(mem);
      unsigned a = s2_new_vreg(s, S2_LANES), d = s2_new_vreg(s, S2_LANES);
      s2_selftest_op(s, s2_vref(a, 0), none, none);                 /* 0 */
      s2_selftest_op(s, s2_ref(S2_I, 0), s2_vref(a, 0), none);      /* 1 */
      s2_selftest_op(s, s2_vref(d, 0), s2_ref(S2_I, 0), none);      /* 2 */
      s2_selftest_op(s, s2_vref(d, 1), s2_ref(S2_I, 0), none);      /* 3 */
      s2_selftest_op(s, out, s2_vref(d, 0), s2_vref(d, 1));         /* 4 */
      s2_liveness(s);
      s2_live_build(s, &L);
      unsigned gs[5], ge[5];
      s2_spill_groups(&L, gs, ge);
      S2_SELFTEST_EQ(&t, gs[3], 1, "group: start of the internal register's run");
      S2_SELFTEST_EQ(&t, ge[1], 3, "group: end of the internal register's run");
      S2_SELFTEST_EQ(&t, ge[4], 4, "group: a word alone");
   }

   ralloc_free(mem);
   return t.failed;
}

/* ------------------------------------------------------------------------
 * copies written where they are read (s2_coalesce_copies)
 *
 * A value an ALU word makes and a copy then moves, one register at a time, into the pair that is
 * read (`or pa20, r0, #0` into a dependent read's coordinate, `or r6, r2, #0` into a pack's
 * source pair) is written there by the word itself: its destination becomes the copy's, its
 * write mask the one lane, and the copy goes. A word that made its value in lane 0 writes lane 1
 * by reading each source as a broadcast of its lane 0 (fma's and class 0x01's lane x forms, the
 * class 0x01 addend as one register). After scheduling, so the order is the one the words run
 * in, and before allocation, which then places fewer pairs.
 */
#define S2_COAL_RUN_REGS 4u /* the most registers one operand of a pair word reads: a run */

/* the ALU words whose destination and write mask may move: fma and class 0x01's float ops */
static bool
s2_coal_writer_op(enum sgx2_isa_opc opc)
{
   switch (opc) {
   case SGX2_ISA_OPC_FMA:
   case SGX2_ISA_OPC_FADD:
   case SGX2_ISA_OPC_FSUB:
   case SGX2_ISA_OPC_FMUL:
   case SGX2_ISA_OPC_FMIN:
   case SGX2_ISA_OPC_FMAX:
   case SGX2_ISA_OPC_FDP2:
      return true;
   default:
      return false;
   }
}

/* the words whose operands each name one register (or, limm, the bitwise classes) */
static bool
s2_coal_single_op(enum sgx2_isa_opc opc)
{
   switch (opc) {
   case SGX2_ISA_OPC_OR:
   case SGX2_ISA_OPC_AND:
   case SGX2_ISA_OPC_XOR:
   case SGX2_ISA_OPC_SHL:
   case SGX2_ISA_OPC_SHR:
   case SGX2_ISA_OPC_ASR:
   case SGX2_ISA_OPC_LIMM:
      return true;
   default:
      return false;
   }
}

/* a copy: `or d, v, #0` of one vreg register, unpredicated (and not held in place by nosched) */
static bool
s2_coal_copy(const struct s2_ins *i)
{
   return i->kind == S2_INS_ALU && i->in.opc == SGX2_ISA_OPC_OR && !i->in.pred && !i->in.nosched &&
          i->src[1].file == S2_V && !i->src[1].neg && !i->src[1].abs &&
          i->src[2].file == S2_IMM && i->src[2].n == 0 && i->src[0].file == S2_NONE &&
          (i->dst.file == S2_V || i->dst.file == S2_PA);
}

/* the register a ref names: its vreg's pair clamped as the encoder does (s2_operand) */
static unsigned
s2_coal_pos(struct s2_ctx *s, const struct s2_ref *r)
{
   if (r->file != S2_V)
      return r->n;
   const struct s2_vreg *v = s2_vreg(s, r->n);
   unsigned np = DIV_ROUND_UP(v->size, S2_LANES), pair = r->comp / S2_LANES;

   return MIN2(pair, np - 1) * S2_LANES + r->comp % S2_LANES;
}

/* whether ref r of word i (the destination when dst) may touch register reg of t's unit (a
 * vreg, or a bank): a single-register word's operands are the register they name, a pair word's
 * the run from their pair (a write the lanes of its mask) */
static bool
s2_coal_touches(struct s2_ctx *s, const struct s2_ins *i, const struct s2_ref *r, bool dst,
                const struct s2_ref *t, unsigned reg)
{
   if (!s2_same_unit(r, t))
      return false;
   unsigned p = s2_coal_pos(s, r);

   if (s2_coal_single_op(i->in.opc))
      return p == reg;
   unsigned base = p & ~1u;

   if (dst && s2_coal_writer_op(i->in.opc))
      return reg / S2_LANES == base / S2_LANES && (i->in.wmask & BIT(reg % S2_LANES));
   return reg >= base && reg < base + S2_COAL_RUN_REGS;
}

/* s2_coal_touches for source k of i: an fma's the registers its written lanes read (a lane it
 * doesn't write reads nothing the program needs: fs_dep's coordinate words each read one register of
 * the varying's pair, so the one written first may write the read's pair in place);
 * SGX_COMPILER_DEBUG2=nofmalanes: the run from its pair, as for other words */
static bool
s2_coal_fma_src_touches(struct s2_ctx *s, const struct s2_ins *i, unsigned k,
                        const struct s2_ref *t, unsigned reg)
{
   const struct s2_ref *r = &i->src[k];

   if (i->in.opc != SGX2_ISA_OPC_FMA || i->in.rpt > 1 || i->dst.file == S2_I ||
       (i->in.wmask & ~BITFIELD_MASK(S2_LANES)) || sgx_debug2(s->c, SGX_DBG2_NO_FMA_LANES))
      return s2_coal_touches(s, i, r, false, t, reg);
   if (!s2_same_unit(r, t))
      return false;
   const unsigned base = s2_coal_pos(s, r) & ~1u;
   const unsigned lanes = i->in.wmask ? i->in.wmask : SGX2_ISA_WMASK_VAL_XY;

   for (unsigned l = 0; l < S2_LANES; l++) {
      if (!(lanes & BIT(l)))
         continue;
      const int off = s2_float_lane_reads(i, k, l);

      if (off < 0 || off >= (int)S2_LANES)
         return s2_coal_touches(s, i, r, false, t, reg);
      if (base + (unsigned)off == reg)
         return true;
   }
   return false;
}

static bool
s2_coal_ins_touches(struct s2_ctx *s, const struct s2_ins *i, const struct s2_ref *t,
                    unsigned reg)
{
   if (i->kind != S2_INS_ALU)
      return true;
   if (s2_coal_touches(s, i, &i->dst, true, t, reg))
      return true;
   for (unsigned k = 0; k < ARRAY_SIZE(i->src); k++)
      if (s2_coal_fma_src_touches(s, i, k, t, reg))
         return true;
   return false;
}

/* whether word i names pair p of vreg v (as its destination, or in any source; a dot's A run
 * reads the pair after its own too) */
static unsigned
s2_coal_names_pair(struct s2_ctx *s, const struct s2_ins *i, unsigned v, unsigned p, bool *dst)
{
   unsigned n = 0;

   *dst = false;
   if (i->dst.file == S2_V && i->dst.n == v && s2_coal_pos(s, &i->dst) / S2_LANES == p)
      *dst = true;
   for (unsigned k = 0; k < ARRAY_SIZE(i->src); k++) {
      const struct s2_ref *r = &i->src[k];

      if (r->file != S2_V || r->n != v)
         continue;
      unsigned q = s2_coal_pos(s, r) / S2_LANES;

      n += q == p || (i->in.opc == SGX2_ISA_OPC_FDP && k == 0 && q + 1 == p);
   }
   return n;
}

/* the word writing lane 0's value writes lane 1 instead: each source read as a broadcast of its
 * lane 0. False (nothing changed) for a source no such form reads */
static bool
s2_coal_to_lane1(struct s2_ins *w)
{
   /* (fdp2 writes the one sum into each lane it writes: its operands stay) */
   if (w->in.opc == SGX2_ISA_OPC_FDP2)
      return true;
   if (w->in.opc == SGX2_ISA_OPC_FMA) {
      for (unsigned k = 0; k < ARRAY_SIZE(w->src); k++)
         if (w->in.src[k].lane != SGX2_ISA_LANE_XY && w->in.src[k].lane != SGX2_ISA_LANE_X &&
             w->in.src[k].lane != SGX2_ISA_LANE_Y && w->in.src[k].lane != SGX2_ISA_LANE_VY)
            return false;
      for (unsigned k = 0; k < ARRAY_SIZE(w->src); k++) {
         if (w->in.src[k].lane == SGX2_ISA_LANE_XY)
            w->in.src[k].lane = SGX2_ISA_LANE_X;
         /* (lane 0 read the pair's second register by its select: lane 1's own read) */
         else if (w->in.src[k].lane == SGX2_ISA_LANE_VY)
            w->in.src[k].lane = SGX2_ISA_LANE_XY;
      }
      return true;
   }
   /* class 0x01: srcb a pair or a broadcast (not a run), the addend per lane or one register */
   if (w->src[0].file != S2_NONE ||
       w->in.unnamed[SGX2_ISA_UNNAMED_C01_L15_17] != SGX2_ISA_C01_L15_17_VAL_USUAL ||
       w->in.unnamed[SGX2_ISA_UNNAMED_C01_L19_21] != SGX2_ISA_C01_L19_21_VAL_USUAL ||
       (w->in.src[1].lane != SGX2_ISA_LANE_XY && w->in.src[1].lane != SGX2_ISA_LANE_X))
      return false;
   w->in.src[1].lane = SGX2_ISA_LANE_X;
   if (w->in.unnamed[SGX2_ISA_UNNAMED_C01_H14] ==
       (S2_FALU_ADDEND_RUN_VAL ^ SGX2_ISA_C01_H14_VAL_USUAL)) {
      w->in.unnamed[SGX2_ISA_UNNAMED_C01_H14] =
         S2_FALU_ADDEND_SCALAR_VAL ^ SGX2_ISA_C01_H14_VAL_USUAL;
      w->in.unnamed[SGX2_ISA_UNNAMED_C01_H12] = 0 ^ SGX2_ISA_C01_H12_VAL_USUAL;
   }
   return true;
}

/* whether word w, writing the lanes of mask in pair tp of t's unit, would read in one lane the
 * register its other lane writes there. What that lane reads is not measured, so the allocator
 * makes no such word (s2_inplace_lane_clash); folding a copy into the word that made its value must
 * not either: c = k - c.yzwx in a loop, whose second pair reads c.w for lane 0 and writes it */
static bool
s2_coal_lane_clash(struct s2_ctx *s, const struct s2_ins *w, const struct s2_ref *t, unsigned tp,
                   unsigned mask)
{
   const bool c01 = w->in.opc != SGX2_ISA_OPC_FMA;

   if (util_bitcount(mask) < S2_LANES)
      return false;
   /* (each lane of an fdp2 reads both registers of both operands) */
   if (w->in.opc == SGX2_ISA_OPC_FDP2) {
      for (unsigned k = 1; k < ARRAY_SIZE(w->src); k++)
         if (s2_same_unit(&w->src[k], t) && s2_coal_pos(s, &w->src[k]) / S2_LANES == tp)
            return true;
      return false;
   }
   for (unsigned l = 0; l < S2_LANES; l++) {
      for (unsigned k = c01 ? 1 : 0; k < ARRAY_SIZE(w->src); k++) {
         const struct s2_ref *r = &w->src[k];
         int off = s2_float_lane_reads(w, k, l);

         /* (a class 0x01 run's third and fourth registers are its next pair, src[0]) */
         if (c01 && k == 1 && off >= (int)S2_LANES) {
            r = &w->src[0];
            off -= S2_LANES;
         }
         if (!s2_same_unit(r, t))
            continue;
         const unsigned at = s2_coal_pos(s, r);

         if (at / S2_LANES == tp && (off == S2_LANE_UNKNOWN || (at + (unsigned)off) % S2_LANES != l))
            return true;
      }
   }
   return false;
}

/* whether copy c may go: from the pa copies of a dependent read's coordinate (pa) and the
 * copies into temporaries (lanes) */
static bool
s2_coal_wanted(const struct s2_ins *c, bool pa, bool lanes)
{
   return s2_coal_copy(c) && (c->dst.file == S2_PA ? pa && c->dep_coord : lanes);
}

/* the copies at arr[ci] and on that read the pair of its value (v.c) made by that value's one
 * word instead, which then writes the copies' pair: true when they are gone (their entries
 * NULL). Every reader of the pair must be such a copy, into one pair, each lane to the same
 * lane, or one copy of lane 0 into lane 1 */
#define S2_COAL_READERS_MAX S2_LANES

/* the words that name each vreg, in order, so that a copy's test looks at its value's alone and not at the
 * whole program's */
struct s2_coal_names {
   int *head; /* by vreg, -1: none */
   struct s2_coal_name {
      unsigned at; /* the word's place in the array */
      int next;
   } *name;
   unsigned n;
};
/* a word names its destination and its sources, and a fold gives one word another destination */
#define S2_COAL_NAMES_PER_WORD (1u + ARRAY_SIZE(((struct s2_ins *)0)->src) + 1u)

/* the word at `at` put in v's list, if it isn't in it */
static void
s2_coal_name_add(struct s2_coal_names *names, unsigned v, unsigned at)
{
   int *link = &names->head[v];

   while (*link >= 0 && names->name[*link].at < at)
      link = &names->name[*link].next;
   if (*link >= 0 && names->name[*link].at == at)
      return;
   names->name[names->n] = (struct s2_coal_name){.at = at, .next = *link};
   *link = (int)names->n++;
}

static void
s2_coal_names_init(struct s2_ctx *s, struct s2_coal_names *names, struct s2_ins *const *arr, unsigned n)
{
   const unsigned nv = MAX2(util_dynarray_num_elements(&s->vregs, struct s2_vreg), 1);

   names->head = ralloc_array(s->c, int, nv);
   names->name = ralloc_array(s->c, struct s2_coal_name, MAX2(n, 1) * S2_COAL_NAMES_PER_WORD);
   names->n = 0;
   for (unsigned v = 0; v < nv; v++)
      names->head[v] = -1;
   /* (from the last word: each goes in at its list's head) */
   for (unsigned k = n; k-- > 0;) {
      if (arr[k]->dst.file == S2_V)
         s2_coal_name_add(names, arr[k]->dst.n, k);
      for (unsigned j = 0; j < ARRAY_SIZE(arr[k]->src); j++)
         if (arr[k]->src[j].file == S2_V)
            s2_coal_name_add(names, arr[k]->src[j].n, k);
   }
}

static bool
s2_coal_one(struct s2_ctx *s, struct s2_ins **arr, struct s2_coal_names *names, unsigned ci, bool pa,
            bool lanes)
{
   struct s2_ins *c = arr[ci];
   const unsigned v = c->src[1].n, p = s2_coal_pos(s, &c->src[1]) / S2_LANES;
   unsigned rd[S2_COAL_READERS_MAX], n_rd = 0;
   int wi = -1;

   /* the value's pair: one word writes it, and only copies read it */
   for (int e = names->head[v]; e >= 0; e = names->name[e].next) {
      const unsigned k = names->name[e].at;
      bool dst;

      if (!arr[k])
         continue;
      unsigned reads = s2_coal_names_pair(s, arr[k], v, p, &dst);

      if (dst) {
         if (wi >= 0 || reads)
            return false;
         wi = (int)k;
      }
      if (!reads)
         continue;
      if (reads != 1 || !s2_coal_wanted(arr[k], pa, lanes) || n_rd == S2_COAL_READERS_MAX ||
          (arr[k]->dst.file == S2_V && arr[k]->dst.n == v))
         return false;
      rd[n_rd++] = k;
   }
   if (wi < 0 || (unsigned)wi > rd[0])
      return false;
   struct s2_ins *w = arr[wi];

   if (w->kind != S2_INS_ALU || w->in.pred || !s2_coal_writer_op(w->in.opc) ||
       s2_coal_pos(s, &w->dst) % S2_LANES)
      return false;
   const bool c01 = w->in.opc != SGX2_ISA_OPC_FMA;

   if (c01 && sgx_debug(s->c, SGX_DBG_NO_FALU_MASK))
      return false;
   /* the copies: one target pair, lanes kept (or the one lane 0 to lane 1), each lane once */
   const struct s2_ref *t = &arr[rd[0]]->dst;
   const unsigned tp = s2_coal_pos(s, t) / S2_LANES;
   unsigned mask = 0;
   bool to_lane1 = false;

   for (unsigned j = 0; j < n_rd; j++) {
      const struct s2_ins *cj = arr[rd[j]];
      const unsigned from = s2_coal_pos(s, &cj->src[1]) % S2_LANES,
                     to = s2_coal_pos(s, &cj->dst);

      if (!s2_same_unit(&cj->dst, t) || to / S2_LANES != tp || (mask & BIT(to % S2_LANES)) ||
          !(w->in.wmask & BIT(from)))
         return false;
      if (from != to % S2_LANES) {
         if (n_rd != 1 || from != 0)
            return false;
         to_lane1 = true;
      }
      mask |= BIT(to % S2_LANES);
      /* nothing between the word and the copy names the copy's register (the other copies
       * write the pair's other lane) */
      for (unsigned k = (unsigned)wi + 1; k < rd[j]; k++) {
         bool other = false;

         for (unsigned m = 0; m < n_rd; m++)
            other |= k == rd[m];
         if (arr[k] && !other && s2_coal_ins_touches(s, arr[k], &cj->dst, to))
            return false;
      }
   }
   if (!sgx_debug2(s->c, SGX_DBG2_COAL_CROSS_LANE) && s2_coal_lane_clash(s, w, t, tp, mask))
      return false;
   if (to_lane1 && !s2_coal_to_lane1(w))
      return false;
   w->in.wmask = mask;
   if (c01)
      w->in.unnamed[SGX2_ISA_UNNAMED_C01_H7_8] = w->in.wmask ^ SGX2_ISA_C01_H7_8_VAL_USUAL;
   w->dst = *t;
   if (w->dst.file == S2_V) {
      w->dst.comp &= ~1u;
      s2_coal_name_add(names, w->dst.n, (unsigned)wi);
   } else {
      w->dst.n &= ~1u;
   }
   for (unsigned j = 0; j < n_rd; j++) {
      list_del(&arr[rd[j]]->link);
      arr[rd[j]] = NULL;
   }
   return true;
}

static void
s2_coalesce_copies(struct s2_ctx *s)
{
   const bool pa = !sgx_debug(s->c, SGX_DBG_NO_COPY_PA),
              lanes = !sgx_debug(s->c, SGX_DBG_NO_COPY_LANES);

   if (!pa && !lanes)
      return;
   unsigned n = list_length(&s->ins), k = 0;
   struct s2_ins **arr = ralloc_array(s->c, struct s2_ins *, MAX2(n, 1));

   list_for_each_entry (struct s2_ins, i, &s->ins, link)
      arr[k++] = i;
   struct s2_coal_names names;

   s2_coal_names_init(s, &names, arr, n);
   for (k = 0; k < n; k++)
      if (arr[k] && s2_coal_wanted(arr[k], pa, lanes))
         s2_coal_one(s, arr, &names, k, pa, lanes);
   ralloc_free(names.head);
   ralloc_free(names.name);
   ralloc_free(arr);
}

/* ------------------------------------------------------------------------
 * helper pixels
 *
 * A dependent read with no lod of its own takes its mip level from the coordinates of its 2 x 2
 * pixels, and a derivative is their difference, so whatever feeds it runs on the ones outside the triangle too: skipinv clear, as the
 * SGX545's mark_helpers() has it. With it set on the coordinate's moves every read along a
 * triangle's edges took a wrong level (hardware 2026-12-19, dEQP texture.mipmap.*.bias). Flow
 * insensitive: every writer of a needed register is needed, up to the last such read (in a
 * program with a loop, anywhere). An input's pa is not written by the program, and the
 * iterations fill it on every pixel. */

/* the pa pairs tracked: more than any window has */
#define S2_HELPER_PA_PAIRS 64u

struct s2_helper_need {
   bool *vreg;
   bool pa[S2_HELPER_PA_PAIRS];
   bool ireg, pred;
};

/* marks, or with mark false only tests, pairs pairs of registers from r */
static bool
s2_helper_ref(struct s2_helper_need *nd, const struct s2_ref *r, unsigned pairs, bool mark)
{
   bool any = false;

   switch (r->file) {
   case S2_V: /* (the whole value) */
      any = nd->vreg[r->n];
      nd->vreg[r->n] |= mark;
      return any;
   case S2_I:
      any = nd->ireg;
      nd->ireg |= mark;
      return any;
   case S2_PA:
      for (unsigned p = r->n / S2_LANES; p < MIN2(r->n / S2_LANES + pairs, S2_HELPER_PA_PAIRS); p++) {
         any |= nd->pa[p];
         nd->pa[p] |= mark;
      }
      return any;
   default:
      return false;
   }
}

static void
s2_helper_ins(struct s2_helper_need *nd, struct s2_ins *i)
{
   const bool smp = i->in.opc == SGX2_ISA_OPC_SMP;

   /* the float classes' h23, 1 in every word otherwise, is the same flag: with it set, a
    * coordinate made by a float word left dEQP's projected reads wrong along every triangle edge
    * where one made by moves was right (hardware 2026-12-20) */
   static const enum sgx2_isa_unnamed float_skipinv[] = {
      SGX2_ISA_UNNAMED_C00_H23, SGX2_ISA_UNNAMED_C01_H23, SGX2_ISA_UNNAMED_C03_H23,
      SGX2_ISA_UNNAMED_C06_H23, SGX2_ISA_UNNAMED_C07M_H23,
      SGX2_ISA_UNNAMED_C07P_H23, SGX2_ISA_UNNAMED_C08_H23,
   };

   i->helper = true;
   i->in.skipinv = false;
   for (unsigned k = 0; k < ARRAY_SIZE(float_skipinv); k++)
      i->in.unnamed[float_skipinv[k]] = sgx2_isa_unnamed_fields[float_skipinv[k]].usual; /* to 0 */
   for (unsigned k = 0; k < ARRAY_SIZE(i->src); k++)
      s2_helper_ref(nd, &i->src[k],
                    smp ? S2_DEP_CUBE_COORD_REGS / S2_LANES : MAX2(i->in.rpt, 1), true);
   nd->pred |= i->in.pred != 0;
}

static void
s2_mark_helpers(struct s2_ctx *s)
{
   const unsigned nv = util_dynarray_num_elements(&s->vregs, struct s2_vreg);
   struct s2_helper_need nd = {0};
   const struct s2_ins *last = NULL;
   bool branches = false;

   if (s->c->stage != MESA_SHADER_FRAGMENT || sgx_debug2(s->c, SGX_DBG2_NO_HELPERS))
      return;
   nd.vreg = rzalloc_array(s->c, bool, MAX2(nv, 1));
   list_for_each_entry (struct s2_ins, i, &s->ins, link) {
      branches |= i->kind == S2_INS_BR && i->in.pred;
      if (i->kind == S2_INS_ALU &&
          (i->in.opc == SGX2_ISA_OPC_FDSX || i->in.opc == SGX2_ISA_OPC_FDSY ||
           (i->in.opc == SGX2_ISA_OPC_SMP && i->in.lod != S2_SMP_LOD_EXPLICIT))) {
         s2_helper_ins(&nd, i);
         s->helpers = true;
         last = i;
      }
   }
   /* (an uncovered pixel goes the way its own predicate says) */
   nd.pred |= branches;
   for (bool progress = s->helpers; progress;) {
      progress = false;
      list_for_each_entry (struct s2_ins, i, &s->ins, link) {
         if (i == last && !s->n_loops)
            break;
         const bool smp = i->in.opc == SGX2_ISA_OPC_SMP;
         const unsigned pairs = smp ? S2_DEP_F32_REGS / S2_LANES : MAX2(i->in.rpt, 1);

         if (i->kind != S2_INS_ALU || i->helper ||
             !(s2_helper_ref(&nd, &i->dst, pairs, false) ||
               (i->in.opc == SGX2_ISA_OPC_TEST && nd.pred)))
            continue;
         s2_helper_ins(&nd, i);
         progress = true;
      }
   }
   ralloc_free(nd.vreg);
}

/* a pixel program with dependent reads, once placed: how many pairs of its own values sit in dead
 * pa from its first dependent read on (sgx_shader.late_pa; usse2-isa.md "A late pa write corrupts
 * other pixels"), a measure the driver prints with SGX_DEBUG=nir */
static void
s2_late_pa_stat(struct s2_ctx *s)
{
   memset(&s->late_pa, 0, sizeof(s->late_pa));
   if (s->c->stage != MESA_SHADER_FRAGMENT || !s->n_dep)
      return;
   int first_smp = -1;

   list_for_each_entry (struct s2_ins, i, &s->ins, link)
      if (i->kind == S2_INS_ALU && i->in.opc == SGX2_ISA_OPC_SMP && (first_smp < 0 || (int)i->ip < first_smp))
         first_smp = (int)i->ip;
   const unsigned nv = util_dynarray_num_elements(&s->vregs, struct s2_vreg);

   for (unsigned v = 0; v < nv && first_smp >= 0; v++) {
      const struct s2_vreg *r = s2_vreg(s, v);

      if (!r->pairs)
         continue;
      for (unsigned j = 0; j < DIV_ROUND_UP(r->size, S2_LANES); j++) {
         if (r->pfirst[j] < 0 || r->pairs[j] < 0 || !(r->pairs[j] & S2_PAIR_PA_FLAG))
            continue;
         if (r->pfirst[j] >= first_smp)
            s->late_pa.after++;
         else if (r->plast[j] > first_smp)
            s->late_pa.across++;
         else if (r->plast[j] == first_smp)
            s->late_pa.coord++;
      }
   }
}

static void
s2_allocate(struct s2_ctx *s)
{
   s2_mark_helpers(s);
   if (s->c->opts->spill) {
      s2_liveness(s);
      unsigned need = s2_place(s, false), budget = s2_window_budget(s);
      if (need == S2_NO_PLACEMENT || need > budget)
         s2_spill(s, budget);
      if (s->c->failed)
         return;
   }
   s2_liveness(s);

   unsigned top = s2_place(s, true);
   if (top == S2_NO_PLACEMENT) {
      sgx_fail(s->c, "USSE2: out of register pairs");
      return;
   }
   /* the spill pair: two temporaries past the rest, inside the window. As pa past the
    * iterated inputs they hung the GPU in tasks with one DOUTI (sgx2-spilling.md,
    * "Eighth round") */
   if (s->spill_keyed && s->n_spill_slots) {
      s->spill_r = ALIGN_POT(top, S2_LANES);
      top = s->spill_r + S2_SPILL_PAIR_REGS;
   }
   s->n_temps = top;
   s2_late_pa_stat(s);
   if (s->c->stage == MESA_SHADER_VERTEX) {
      /* (the window's temporaries for the draw's attributes, the spill pair's among them) */
      const unsigned window = s2_window_budget(s) + (s->spill_keyed ? S2_SPILL_PAIR_REGS : 0);

      if (top > S2_VERTEX_MAX_TEMPS || (s->c->opts->vertex_attr_dwords && top > window))
         sgx_fail(s->c, "USSE2: the vertex program needs %u temporaries; a vertex task's "
                        "window holds at most %u registers, its attributes included",
                  top, S2_VERTEX_WINDOW_MAX_REGS);
   } else if (top + S2_WINDOW_PA_PAIR_REGS > s2_pixel_window_regs(s)) {
      sgx_fail(s->c, "USSE2: the program needs %u temporaries; a pixel task's "
                     "window holds at most %u registers, %u of them the pa "
                     "pair (sgx544-a31.md \"The pixel task's register window\")",
               top, s2_pixel_window_regs(s), S2_WINDOW_PA_PAIR_REGS);
   } else if (s->c->opts->native_integers || s->spill_keyed) {
      /* the pa registers sit at the window's top: temporaries plus the
       * iterated inputs must fit the window, not just its temporaries */
      unsigned pa = MAX2(MAX2(s->c->n_pa_inputs, S2_WINDOW_PA_PAIR_REGS),
                         s->dep_pa_top);

      if (top + pa > s2_pixel_window_regs(s))
         sgx_fail(s->c, "USSE2: the program needs %u temporaries and %u pa "
                        "registers; a pixel task's window holds at most %u "
                        "registers (sgx544-a31.md \"The pixel task's register "
                        "window\")", top, pa, s2_pixel_window_regs(s));
   }
}

/* ------------------------------------------------------------------------
 * encoding */

static void
s2_operand(struct s2_ctx *s, const struct s2_ref *r, struct sgx2_isa_src *o)
{
   switch (r->file) {
   case S2_V: {
      struct s2_vreg *v = s2_vreg(s, r->n);
      unsigned np = DIV_ROUND_UP(v->size, S2_LANES);
      unsigned pair = r->comp / S2_LANES;

      if (pair >= np)
         pair = np - 1;
      if (v->pairs[pair] >= 0 && (v->pairs[pair] & S2_PAIR_PA_FLAG)) {
         /* (dead-pa reuse: s2_place) */
         o->file = SGX2_ISA_FILE_PA;
         o->num = (v->pairs[pair] & ~S2_PAIR_PA_FLAG) * S2_LANES + r->comp % S2_LANES;
         break;
      }
      o->file = SGX2_ISA_FILE_R;
      o->num = v->pairs[pair] * S2_LANES + r->comp % S2_LANES;
      s->r_used = MAX2(s->r_used, o->num + 1);
      break;
   }
   case S2_PA:
      o->file = SGX2_ISA_FILE_PA;
      o->num = r->n;
      break;
   case S2_O:
      o->file = SGX2_ISA_FILE_O;
      o->num = r->n;
      break;
   case S2_I:
      o->file = SGX2_ISA_FILE_I;
      o->num = r->n;
      break;
   case S2_SA:
      o->file = SGX2_ISA_FILE_SA;
      o->num = r->n;
      break;
   case S2_IMM:
      o->file = SGX2_ISA_FILE_IMM;
      o->num = r->n;
      break;
   case S2_G:
      o->file = SGX2_ISA_FILE_G;
      o->num = r->n;
      break;
   case S2_SPILL:
      o->file = SGX2_ISA_FILE_R;
      o->num = s->spill_r + r->n;
      s->r_used = MAX2(s->r_used, o->num + 1);
      break;
   default:
      /* (constants are legalized into registers during selection) */
      o->file = SGX2_ISA_FILE_NONE;
      break;
   }
}

/* whether source k of a word is a pair-numbered operand: fma's three, class 0x01's srcb and
 * addend, class 0x03's A, class 0x02's A and B */
static bool
s2_pair_slot(const struct sgx2_isa_instr *in, unsigned k)
{
   switch (in->opc) {
   case SGX2_ISA_OPC_FMA:
      return true;
   case SGX2_ISA_OPC_FADD:
   case SGX2_ISA_OPC_FSUB:
   case SGX2_ISA_OPC_FMUL:
   case SGX2_ISA_OPC_FMIN:
   case SGX2_ISA_OPC_FMAX:
   case SGX2_ISA_OPC_FFRC:
   case SGX2_ISA_OPC_FDSX:
   case SGX2_ISA_OPC_FDSY:
   case SGX2_ISA_OPC_FDP2:
      return k > 0;
   case SGX2_ISA_OPC_FDP:
      return k == 0;
   case SGX2_ISA_OPC_FMUL16:
      /* (class 0x02: A and B are pairs, B's bank 3 sa) */
      return k < 2;
   default:
      return false;
   }
}

/* whether a word is the class-0x08 move with a source of format fmt (S2_C08_SRC_FMT_VAL_*) */
static bool
s2_move_from(const struct sgx2_isa_instr *in, unsigned fmt)
{
   return in->opc == SGX2_ISA_OPC_PCK &&
          in->unnamed[SGX2_ISA_UNNAMED_C08_H9_11] == (fmt ^ SGX2_ISA_C08_H9_11_VAL_USUAL);
}

static uint64_t
s2_encode(struct s2_ctx *s, struct s2_ins *i)
{
   struct sgx2_isa_instr in = i->in;

   s2_operand(s, &i->dst, &in.dst);
   for (unsigned k = 0; k < ARRAY_SIZE(i->src); k++)
      s2_operand(s, &i->src[k], &in.src[k]);
   /* An F16 source is one register of the first field's pair, and the second field's lowest bit says
    * which: its number is a pair's, so pair 1 there (r2) names the second register (hardware, the
    * o0 probes of 2026-12-20: with r2 in both fields the move reads r3) */
   if (s2_move_from(&in, S2_C08_SRC_FMT_VAL_F16)) {
      const unsigned second = in.src[1].num % SGX2_ISA_REGS_PER_PAIR;

      in.src[1].num -= second;
      in.src[2].file = in.src[1].file;
      in.src[2].num = second * SGX2_ISA_REGS_PER_PAIR;
   }
   /* A U8 source is the pair's first register for the selects x and y, and the second field's lowest
    * bit says which two of its bytes they are (the same probes; z and w are the next register's) */
   if (s2_move_from(&in, S2_C08_SRC_FMT_VAL_U8)) {
      const unsigned upper = in.sel[0] / S2_C08_U8_SELECTS;

      for (unsigned k = 0; k < S2_VEC4; k++)
         in.sel[k] %= S2_C08_U8_SELECTS;
      in.src[2].file = in.src[1].file;
      in.src[2].num = upper * SGX2_ISA_REGS_PER_PAIR;
   }
   /* sa in a pair-numbered slot is bank 3 (pairsa; s2_pair_file_in), the movi's sources too
    * (s2_movi_sa_lits) */
   for (unsigned k = 0; k < ARRAY_SIZE(i->src); k++)
      if (in.src[k].file == SGX2_ISA_FILE_SA && (s2_pair_slot(&in, k) || in.opc == SGX2_ISA_OPC_VMOV))
         in.src[k].file = SGX2_ISA_FILE_B3;
   /* a pair-numbered field names i<n> as pair 60 + n, bank 0 (iregs) */
   if (in.opc != SGX2_ISA_OPC_VMOV) {
      if (in.dst.file == SGX2_ISA_FILE_I &&
          (s2_pair_slot(&in, 1) || in.opc == SGX2_ISA_OPC_FDP)) {
         in.dst.file = SGX2_ISA_FILE_R;
         in.dst.num = (S2_IREG_PAIR_FIRST + in.dst.num) * S2_LANES;
      }
      for (unsigned k = 0; k < ARRAY_SIZE(i->src); k++) {
         if (in.src[k].file == SGX2_ISA_FILE_I && s2_pair_slot(&in, k)) {
            in.src[k].file = SGX2_ISA_FILE_R;
            in.src[k].num = (S2_IREG_PAIR_FIRST + in.src[k].num) * S2_LANES;
         }
      }
   }
   /* class 0x03's B register: bit 0 in l28, bit 1 in l29 (i2 for iregs) */
   if (sgx2_isa_c03_b_internal(&in) && in.src[1].file == SGX2_ISA_FILE_I) {
      in.unnamed[SGX2_ISA_UNNAMED_C03_L29] =
         (in.src[1].num >> SGX2_ISA_FMAD_B_REG_HIGH_SHIFT) ^ SGX2_ISA_C03_L29_VAL_USUAL;
      in.src[1].num &= SGX2_ISA_FDP_B_VAL_MAX;
   }
   /* movi i<n> is the move into r124 + n (sgx2_isa.h) */
   if (in.opc == SGX2_ISA_OPC_VMOV && in.dst.file == SGX2_ISA_FILE_I) {
      in.dst.file = SGX2_ISA_FILE_R;
      in.dst.num += SGX2_ISA_MOVI_DST_VAL_I0;
   }
   if (in.opc == SGX2_ISA_OPC_WDF)
      return sgx2_isa_encode(&in, S2_ISA(s)) | s->c->opts->dep_wdf_or;
   if (in.opc == SGX2_ISA_OPC_SMP)
      return sgx2_isa_encode(&in, S2_ISA(s)) ^ s->c->opts->dep_smp_xor;
   return sgx2_isa_encode(&in, S2_ISA(s));
}

static int s2_dump(struct s2_ctx *s, const struct sgx_shader *out);

/* a pixel task's pa registers, as s2_finish() reports them (sgx_shader.n_pa) */
static unsigned s2_pixel_pa_regs_used(struct s2_ctx *s);

/* the pa a spilling program of plain iterations is padded to: a second iteration
 * (spill_pad_one_set) after one set, or SGX_SPILL_MIN_PA's count; else its own */
static unsigned
s2_spill_padded_pa(const struct s2_ctx *s)
{
   const struct sgx_compile_options *o = s->c->opts;
   unsigned n = s->c->n_pa_inputs;

   if (!s->spill_keyed || s->n_samples || s->n_dep || !s->c->n_iters)
      return n;
   if (o->spill_pad_one_set && s->c->n_iters == 1)
      n = ALIGN_POT(n, S2_LANES) + S2_SPILL_PAD_SET_REGS;
   if (o->spill_min_pa)
      n = MAX2(n, ALIGN_POT(o->spill_min_pa, S2_LANES));
   return n;
}

static bool
s2_spill_pads_pa(const struct s2_ctx *s)
{
   return s2_spill_padded_pa(s) > s->c->n_pa_inputs;
}

static unsigned
s2_pixel_pa_regs(struct s2_ctx *s)
{
   unsigned n = s2_pixel_pa_regs_used(s);

   /* (the spill pair is two temporaries, not pa: s2_allocate); a spilling program of one set
    * gets a dummy second iteration (s2_spill_padded_pa) */
   if (s2_spill_pads_pa(s))
      n = MAX2(n, s2_spill_padded_pa(s));
   if (s->kill_pa >= 0)
      n = MAX2(n, (unsigned)s->kill_pa + 1);
   if (s->depth_pa >= 0)
      n = MAX2(n, (unsigned)s->depth_pa + 1);
   return n;
}

static unsigned
s2_pixel_pa_regs_used(struct s2_ctx *s)
{
   /* a merged sample: the other iterations, the texel, then the dependent reads' pairs */
   if (s->pds_tex)
      return MAX2(s->pds_others_regs + SGX_TEXEL_F32_REGS * s2_pds_texels(s), s->pa_extra);
   if (s->n_samples) {
      unsigned mode = s->samples[0].mode;
      unsigned regs = mode == S2_SMP_F32 ? SGX_TEXEL_F32_REGS
                      : s->texel_f16 || mode == S2_SMP_F16 ? SGX_TEXEL_F16_REGS : 1;
      return s->color_regs + regs * s->n_samples;
   }
   return s->n_dep ? MAX2(ALIGN_POT(s->c->n_pa_inputs, S2_DEP_COORD_REGS) +
                             S2_DEP_COORD_REGS * MIN2(s->n_dep, S2_DEP_PA_WINDOW_READS),
                          s->pa_extra)
                   : s->c->n_pa_inputs;
}

static void
s2_block(struct util_dynarray *b, unsigned kind, unsigned label, unsigned at,
         unsigned n)
{
   struct sgx_block x = {.kind = kind, .label = label, .at = at, .n = n};
   util_dynarray_append_typed(b, struct sgx_block, x);
}

/*
 * The pa layout of a pixel task that samples: the PDS fills the registers of an iterated
 * varying first and the sample's after them (round 47: highp, the color in pa0-3 and the F32
 * texel in pa4-7, probable; mediump, the color as F16 in pa0-1 and the texel after it), and
 * iterates nothing else, so the compiler's own numbering (every iteration in the list, the
 * coordinates among them) is remapped here. A texel's registers carry S2_TEXEL_PA_TAG until now.
 */
static bool
s2_sample_layout(struct s2_ctx *s)
{
   struct sgx_ctx *c = s->c;
   unsigned others = 0, color_start = 0, color_regs = 0;

   if (s->pds_tex && sgx_debug2(c, SGX_DBG2_FAIL_MERGED)) {
      sgx_fail(c, "USSE2: a merged sample's layout failed (SGX_COMPILER_DEBUG2=failmerged)");
      return false;
   }
   if (s->pds_tex) {
      /* a merged sample (s2_plan_pds_merge): the other iterations move down over the
       * coordinate's registers, the texel follows them; the dependent reads' pairs are past
       * both already (s2_pds_merge_pa) */
      s->color_regs = s->pds_others_regs;
      list_for_each_entry (struct s2_ins, i, &s->ins, link) {
         if (i->kind != S2_INS_ALU)
            continue;
         for (unsigned j = 0; j <= ARRAY_SIZE(i->src); j++) {
            struct s2_ref *r = j < ARRAY_SIZE(i->src) ? &i->src[j] : &i->dst;

            if (r->file != S2_PA)
               continue;
            if (r->n >= S2_TEXEL_PA_TAG) {
               r->n = s->pds_others_regs + r->n - S2_TEXEL_PA_TAG;
               continue;
            }
            if (r->n >= c->n_pa_inputs)
               continue;
            /* the color's pa0 is named as it will be (pa0 is the coordinate's when the PDS
             * samples the first varying); a value the program puts over a dead iteration (a
             * dependent read's coordinate) moves with that iteration */
            if (r->final_pa)
               continue;
            unsigned k = 0;

            while (k < c->n_iters &&
                   !(r->n >= c->iters[k].pa && r->n < c->iters[k].pa + c->iters[k].comps))
               k++;
            if (k == c->n_iters || s2_pds_coord(s, k)) {
               sgx_fail(c, "USSE2: a merged sample's program names its coordinate's registers");
               return false;
            }
            r->n = s->pds_iter_pa[k] + r->n - c->iters[k].pa;
         }
      }
      return true;
   }
   for (unsigned k = 0; k < c->n_iters; k++) {
      bool coord = false;

      for (unsigned j = 0; j < s->n_samples; j++)
         coord |= s->samples[j].set == c->iters[k].set;
      if (!coord) {
         others++;
         if (s->mixed_iter != (int)k && others == 1)
            s->mixed_iter = (int)k;
      }
   }
   if (others) {
      const struct sgx_iter *it = s->mixed ? &c->iters[s->mixed_iter] : NULL;

      if (!s->mixed || others != 1 || s->n_samples != 1 || it->flat || it->pointcoord ||
          it->color || it->proj || it->comps != S2_VEC4 || s->texel_color >= 0) {
         sgx_fail(c, "USSE2: a sample beside other varyings is run for one sample and one "
                     "four-component highp or mediump varying read as numbers");
         return false;
      }
      color_start = it->pa;
      color_regs = it->f16 ? SGX_TEXEL_F16_REGS : it->comps;
   } else if (s->f16_hi >= 0 || s->f16_conv[0] >= 0 || s->f16_conv[1] >= 0 ||
              s->f16_conv[2] >= 0 || s->f16_conv[3] >= 0) {
      sgx_fail(c, "USSE2: an F16 varying is read only beside a sample");
      return false;
   }
   s->color_regs = color_regs;
   list_for_each_entry (struct s2_ins, i, &s->ins, link) {
      if (i->kind != S2_INS_ALU)
         continue;
      /* (a texel written in place: s2_color_f16_mul) */
      if (i->dst.file == S2_PA && i->dst.n >= S2_TEXEL_PA_TAG)
         i->dst.n = color_regs + i->dst.n - S2_TEXEL_PA_TAG;
      for (unsigned j = 0; j < ARRAY_SIZE(i->src); j++) {
         struct s2_ref *r = &i->src[j];

         if (r->file != S2_PA)
            continue;
         if (r->n >= S2_TEXEL_PA_TAG) {
            r->n = color_regs + r->n - S2_TEXEL_PA_TAG;
         } else if (others) {
            if (r->n < color_start || r->n >= color_start + color_regs) {
               sgx_fail(c, "USSE2: a sample beside a varying reads a register that is neither");
               return false;
            }
            r->n -= color_start;
         }
      }
   }
   return true;
}

/* ---- the SGX544 blend epilogue ----------------------------------------- */

/* Which source operand a sopwm product reads its factor from. */
enum s2_blend_read {
   S2_BLEND_READ_COLOR,
   S2_BLEND_READ_TILE,
   S2_BLEND_READ_CONSTANT,
};

struct s2_blend_sel {
   uint8_t sel;
   bool inv;
   uint8_t read;
};

static bool
s2_blend_factor_constant(uint8_t f)
{
   return f == SGX2_BLEND_FACTOR_CONST_COLOR ||
          f == SGX2_BLEND_FACTOR_ONE_MINUS_CONST_COLOR ||
          f == SGX2_BLEND_FACTOR_CONST_ALPHA ||
          f == SGX2_BLEND_FACTOR_ONE_MINUS_CONST_ALPHA;
}

static bool
s2_blend_op(uint8_t func, uint8_t *op)
{
   switch (func) {
   case SGX2_BLEND_FUNC_ADD:
      *op = S2_SOP_OP_ADD;
      return true;
   case SGX2_BLEND_FUNC_SUBTRACT:
   case SGX2_BLEND_FUNC_REVERSE_SUBTRACT:
      *op = S2_SOP_OP_SUB;
      return true;
   case SGX2_BLEND_FUNC_MIN:
      *op = S2_SOP_OP_MIN;
      return true;
   case SGX2_BLEND_FUNC_MAX:
      *op = S2_SOP_OP_MAX;
      return true;
   default:
      return false;
   }
}

/* GL blend factors as sop2's color and alpha selectors. False for the
 * constant factors (the sopwm path) and unknown values. */
static bool
s2_blend_sel_sop2_rgb(uint8_t f, uint8_t *sel, bool *inv)
{
   uint8_t s;
   bool i = false;

   switch (f) {
   case SGX2_BLEND_FACTOR_ZERO:
      s = S2_SOP2_C_ZERO;
      break;
   case SGX2_BLEND_FACTOR_ONE:
      s = S2_SOP2_C_ZERO;
      i = true;
      break;
   case SGX2_BLEND_FACTOR_SRC_COLOR:
      s = S2_SOP2_C_S1;
      break;
   case SGX2_BLEND_FACTOR_ONE_MINUS_SRC_COLOR:
      s = S2_SOP2_C_S1;
      i = true;
      break;
   case SGX2_BLEND_FACTOR_SRC_ALPHA:
      s = S2_SOP2_C_S1A;
      break;
   case SGX2_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA:
      s = S2_SOP2_C_S1A;
      i = true;
      break;
   case SGX2_BLEND_FACTOR_DST_COLOR:
      s = S2_SOP2_C_S2;
      break;
   case SGX2_BLEND_FACTOR_ONE_MINUS_DST_COLOR:
      s = S2_SOP2_C_S2;
      i = true;
      break;
   case SGX2_BLEND_FACTOR_DST_ALPHA:
      s = S2_SOP2_C_S2A;
      break;
   case SGX2_BLEND_FACTOR_ONE_MINUS_DST_ALPHA:
      s = S2_SOP2_C_S2A;
      i = true;
      break;
   case SGX2_BLEND_FACTOR_SRC_ALPHA_SATURATE:
      s = S2_SOP2_C_ASAT;
      break;
   default:
      return false;
   }
   *sel = s;
   *inv = i;
   return true;
}

static bool
s2_blend_sel_sop2_alpha(uint8_t f, uint8_t *sel, bool *inv)
{
   uint8_t s;
   bool i = false;

   switch (f) {
   case SGX2_BLEND_FACTOR_ZERO:
      s = S2_SOP2_A_ZERO;
      break;
   case SGX2_BLEND_FACTOR_ONE:
      s = S2_SOP2_A_ZERO;
      i = true;
      break;
   case SGX2_BLEND_FACTOR_SRC_COLOR:
   case SGX2_BLEND_FACTOR_SRC_ALPHA:
      s = S2_SOP2_A_S1A;
      break;
   case SGX2_BLEND_FACTOR_ONE_MINUS_SRC_COLOR:
   case SGX2_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA:
      s = S2_SOP2_A_S1A;
      i = true;
      break;
   case SGX2_BLEND_FACTOR_DST_COLOR:
   case SGX2_BLEND_FACTOR_DST_ALPHA:
      s = S2_SOP2_A_S2A;
      break;
   case SGX2_BLEND_FACTOR_ONE_MINUS_DST_COLOR:
   case SGX2_BLEND_FACTOR_ONE_MINUS_DST_ALPHA:
      s = S2_SOP2_A_S2A;
      i = true;
      break;
   case SGX2_BLEND_FACTOR_SRC_ALPHA_SATURATE:
      /* its alpha factor is 1 */
      s = S2_SOP2_A_ZERO;
      i = true;
      break;
   default:
      return false;
   }
   *sel = s;
   *inv = i;
   return true;
}

/* The selectors with the two sources traded (sop2 o0, o0, pa0). asat
 * cannot be traded: it is always min(s1.a, 1 - s2.a). */
static bool
s2_blend_swap_sop2_rgb(uint8_t *sel)
{
   switch (*sel) {
   case S2_SOP2_C_ZERO:
      return true;
   case S2_SOP2_C_S1:
      *sel = S2_SOP2_C_S2;
      return true;
   case S2_SOP2_C_S2:
      *sel = S2_SOP2_C_S1;
      return true;
   case S2_SOP2_C_S1A:
      *sel = S2_SOP2_C_S2A;
      return true;
   case S2_SOP2_C_S2A:
      *sel = S2_SOP2_C_S1A;
      return true;
   default:
      return false;
   }
}

static bool
s2_blend_swap_sop2_alpha(uint8_t *sel)
{
   switch (*sel) {
   case S2_SOP2_A_ZERO:
      return true;
   case S2_SOP2_A_S1A:
      *sel = S2_SOP2_A_S2A;
      return true;
   case S2_SOP2_A_S2A:
      *sel = S2_SOP2_A_S1A;
      return true;
   default:
      return false;
   }
}

/* A factor of one of the sopwm products: the selector, its complement,
 * and which operand carries the factor (the program's color in pa0, the
 * tile in o0, or the blend color in the constant register). */
static bool
s2_blend_sel_sopwm_rgb(uint8_t f, bool dst_side, struct s2_blend_sel *o)
{
   uint8_t s, read;
   bool i = false;

   switch (f) {
   case SGX2_BLEND_FACTOR_ZERO:
      s = S2_SOPWM_ZERO;
      read = S2_BLEND_READ_COLOR;
      break;
   case SGX2_BLEND_FACTOR_ONE:
      s = S2_SOPWM_ZERO;
      i = true;
      read = S2_BLEND_READ_COLOR;
      break;
   case SGX2_BLEND_FACTOR_SRC_COLOR:
      s = S2_SOPWM_S1;
      read = S2_BLEND_READ_COLOR;
      break;
   case SGX2_BLEND_FACTOR_ONE_MINUS_SRC_COLOR:
      s = S2_SOPWM_S1;
      i = true;
      read = S2_BLEND_READ_COLOR;
      break;
   case SGX2_BLEND_FACTOR_SRC_ALPHA:
      s = S2_SOPWM_S1A;
      read = S2_BLEND_READ_COLOR;
      break;
   case SGX2_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA:
      s = S2_SOPWM_S1A;
      i = true;
      read = S2_BLEND_READ_COLOR;
      break;
   case SGX2_BLEND_FACTOR_DST_COLOR:
      s = S2_SOPWM_S2;
      read = S2_BLEND_READ_TILE;
      break;
   case SGX2_BLEND_FACTOR_ONE_MINUS_DST_COLOR:
      s = S2_SOPWM_S2;
      i = true;
      read = S2_BLEND_READ_TILE;
      break;
   case SGX2_BLEND_FACTOR_DST_ALPHA:
      s = S2_SOPWM_S2A;
      read = S2_BLEND_READ_TILE;
      break;
   case SGX2_BLEND_FACTOR_ONE_MINUS_DST_ALPHA:
      s = S2_SOPWM_S2A;
      i = true;
      read = S2_BLEND_READ_TILE;
      break;
   case SGX2_BLEND_FACTOR_SRC_ALPHA_SATURATE:
      /* asat is min(s1.a, 1 - s2.a): s1 is pa0 and s2 o0, so the side
       * names which operand slot carries the other source */
      s = S2_SOPWM_ASAT;
      read = dst_side ? S2_BLEND_READ_COLOR : S2_BLEND_READ_TILE;
      break;
   case SGX2_BLEND_FACTOR_CONST_COLOR:
      s = dst_side ? S2_SOPWM_S1 : S2_SOPWM_S2;
      read = S2_BLEND_READ_CONSTANT;
      break;
   case SGX2_BLEND_FACTOR_ONE_MINUS_CONST_COLOR:
      s = dst_side ? S2_SOPWM_S1 : S2_SOPWM_S2;
      i = true;
      read = S2_BLEND_READ_CONSTANT;
      break;
   case SGX2_BLEND_FACTOR_CONST_ALPHA:
      s = dst_side ? S2_SOPWM_S1A : S2_SOPWM_S2A;
      read = S2_BLEND_READ_CONSTANT;
      break;
   case SGX2_BLEND_FACTOR_ONE_MINUS_CONST_ALPHA:
      s = dst_side ? S2_SOPWM_S1A : S2_SOPWM_S2A;
      i = true;
      read = S2_BLEND_READ_CONSTANT;
      break;
   default:
      return false;
   }
   *o = (struct s2_blend_sel){.sel = s, .inv = i, .read = read};
   return true;
}

static bool
s2_blend_sel_sopwm_alpha(uint8_t f, bool dst_side, struct s2_blend_sel *o)
{
   uint8_t s, read;
   bool i = false;

   switch (f) {
   case SGX2_BLEND_FACTOR_ZERO:
      s = S2_SOPWM_ZERO;
      read = S2_BLEND_READ_COLOR;
      break;
   case SGX2_BLEND_FACTOR_ONE:
      s = S2_SOPWM_ZERO;
      i = true;
      read = S2_BLEND_READ_COLOR;
      break;
   case SGX2_BLEND_FACTOR_SRC_COLOR:
   case SGX2_BLEND_FACTOR_SRC_ALPHA:
      s = S2_SOPWM_S1A;
      read = S2_BLEND_READ_COLOR;
      break;
   case SGX2_BLEND_FACTOR_ONE_MINUS_SRC_COLOR:
   case SGX2_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA:
      s = S2_SOPWM_S1A;
      i = true;
      read = S2_BLEND_READ_COLOR;
      break;
   case SGX2_BLEND_FACTOR_DST_COLOR:
   case SGX2_BLEND_FACTOR_DST_ALPHA:
      s = S2_SOPWM_S2A;
      read = S2_BLEND_READ_TILE;
      break;
   case SGX2_BLEND_FACTOR_ONE_MINUS_DST_COLOR:
   case SGX2_BLEND_FACTOR_ONE_MINUS_DST_ALPHA:
      s = S2_SOPWM_S2A;
      i = true;
      read = S2_BLEND_READ_TILE;
      break;
   case SGX2_BLEND_FACTOR_SRC_ALPHA_SATURATE:
      s = S2_SOPWM_ZERO;
      i = true;
      read = S2_BLEND_READ_COLOR;
      break;
   case SGX2_BLEND_FACTOR_CONST_COLOR:
   case SGX2_BLEND_FACTOR_CONST_ALPHA:
      s = dst_side ? S2_SOPWM_S1A : S2_SOPWM_S2A;
      read = S2_BLEND_READ_CONSTANT;
      break;
   case SGX2_BLEND_FACTOR_ONE_MINUS_CONST_COLOR:
   case SGX2_BLEND_FACTOR_ONE_MINUS_CONST_ALPHA:
      s = dst_side ? S2_SOPWM_S1A : S2_SOPWM_S2A;
      i = true;
      read = S2_BLEND_READ_CONSTANT;
      break;
   default:
      return false;
   }
   *o = (struct s2_blend_sel){.sel = s, .inv = i, .read = read};
   return true;
}

static struct sgx2_isa_src
s2_blend_operand(uint8_t read)
{
   struct sgx2_isa_src o = {0};

   switch (read) {
   case S2_BLEND_READ_COLOR:
      o.file = SGX2_ISA_FILE_PA;
      o.num = S2_BLEND_COLOR_PA;
      break;
   case S2_BLEND_READ_TILE:
      o.file = SGX2_ISA_FILE_O;
      o.num = S2_COLOR_O_REG;
      break;
   case S2_BLEND_READ_CONSTANT:
      o.file = SGX2_ISA_FILE_R;
      o.num = S2_BLEND_CONST_REG;
      break;
   }
   return o;
}

/* one sopwm product into a temporary: (src1 * c1) + (src2 * c2), with the
 * factor in c1 or c2 and the other selector zero */
static void
s2_blend_sopwm(unsigned isa, struct util_dynarray *code, uint8_t dst_reg,
               struct sgx2_isa_src src1, struct sgx2_isa_src src2,
               bool use_c1, uint8_t sel, bool inv, uint8_t mask)
{
   struct sgx2_isa_instr in = {.opc = SGX2_ISA_OPC_SOPWM};

   in.skipinv = true;
   in.dst.file = SGX2_ISA_FILE_R;
   in.dst.num = dst_reg;
   in.src[1] = src1;
   in.src[2] = src2;
   if (use_c1) {
      in.c1 = sel;
      in.c1c = inv;
      in.c2 = S2_SOPWM_ZERO;
   } else {
      in.c1 = S2_SOPWM_ZERO;
      in.c2 = sel;
      in.c2c = inv;
   }
   in.cop = S2_SOP_OP_ADD;
   in.aop = S2_SOP_OP_ADD;
   in.mask = mask;
   util_dynarray_append_typed(code, uint64_t,
                              sgx2_isa_encode(&in, isa));
}

/* the epilogue's sop2 into out, ending the program if that is o0 */
static void
s2_blend_sop2(unsigned isa, struct util_dynarray *code, struct sgx2_isa_src out, struct sgx2_isa_src src1,
              struct sgx2_isa_src src2, uint8_t c1, bool c1i, uint8_t c2,
              bool c2i, uint8_t a1, bool a1i, uint8_t a2, bool a2i,
              uint8_t cop, uint8_t aop)
{
   struct sgx2_isa_instr in = {.opc = SGX2_ISA_OPC_SOP2};

   in.skipinv = true;
   in.end_guess = out.file == SGX2_ISA_FILE_O;
   in.dst.file = out.file;
   in.dst.num = out.num;
   in.src[1] = src1;
   in.src[2] = src2;
   in.c1 = c1;
   in.c1c = c1i;
   in.c2 = c2;
   in.c2c = c2i;
   in.a1 = a1;
   in.a1c = a1i;
   in.a2 = a2;
   in.a2c = a2i;
   in.cop = cop;
   in.aop = aop;
   util_dynarray_append_typed(code, uint64_t,
                              sgx2_isa_encode(&in, isa));
}

/* a logic op's two operands and result, as bit patterns over (source, destination): the op's number
 * (enum pipe_logicop's) is its own truth table, COPY the source's 1100 and NOOP
 * the destination's 1010 */
struct s2_logicop {
   uint8_t opc;       /* enum sgx2_isa_opc: and, or or xor */
   bool inv_b;        /* the second operand inverted */
   bool tile_first;   /* the tile is the first operand, the color the second */
   bool same;         /* both operands are the first one */
   bool invert;       /* the result inverted, by a second instruction */
};
#define S2_LOGICOP_COUNT 16u
/* the packed color's bytes, B to A (SGX2_BLEND_KEEP_*_FLAG's order) */
#define S2_LOGICOP_BYTES     4u
#define S2_LOGICOP_BYTE_BITS 8u
#define S2_LOGICOP_BYTE_MASK 0xffu
static const struct s2_logicop s2_logicops[S2_LOGICOP_COUNT] = {
   {.opc = SGX2_ISA_OPC_XOR, .same = true},                         /* CLEAR */
   {.opc = SGX2_ISA_OPC_OR, .invert = true},                        /* NOR */
   {.opc = SGX2_ISA_OPC_AND, .inv_b = true, .tile_first = true},    /* AND_INVERTED */
   {.opc = SGX2_ISA_OPC_OR, .same = true, .invert = true},          /* COPY_INVERTED */
   {.opc = SGX2_ISA_OPC_AND, .inv_b = true},                        /* AND_REVERSE */
   {.opc = SGX2_ISA_OPC_OR, .tile_first = true, .same = true, .invert = true}, /* INVERT */
   {.opc = SGX2_ISA_OPC_XOR},                                       /* XOR */
   {.opc = SGX2_ISA_OPC_AND, .invert = true},                       /* NAND */
   {.opc = SGX2_ISA_OPC_AND},                                       /* AND */
   {.opc = SGX2_ISA_OPC_XOR, .inv_b = true},                        /* EQUIV */
   {.opc = SGX2_ISA_OPC_OR, .tile_first = true, .same = true},      /* NOOP */
   {.opc = SGX2_ISA_OPC_OR, .inv_b = true, .tile_first = true},     /* OR_INVERTED */
   {.opc = SGX2_ISA_OPC_OR, .same = true},                          /* COPY */
   {.opc = SGX2_ISA_OPC_OR, .inv_b = true},                         /* OR_REVERSE */
   {.opc = SGX2_ISA_OPC_OR},                                        /* OR */
   {.opc = SGX2_ISA_OPC_XOR, .inv_b = true, .same = true},          /* SET */
};

/* one bitwise instruction of the epilogue: dst = a OP b, or a OP ~b */
static void
s2_blend_bitwise(unsigned isa, struct util_dynarray *code, enum sgx2_isa_opc opc, bool inv_b,
                 struct sgx2_isa_src dst, struct sgx2_isa_src a, struct sgx2_isa_src b, bool end)
{
   struct sgx2_isa_instr in = {.opc = opc};

   in.skipinv = true;
   in.inv = inv_b;
   in.end_guess = end;
   in.dst.file = dst.file;
   in.dst.num = dst.num;
   in.src[1] = a;
   in.src[2] = b;
   util_dynarray_append_typed(code, uint64_t, sgx2_isa_encode(&in, isa));
}

/* glLogicOp: the packed color in pa0 and the tile's in o0 combined bit by bit into o0, the bytes a
 * color mask keeps (keep) left as the tile has them */
static bool
s2_emit_logicop(struct s2_ctx *s, struct util_dynarray *code, unsigned op, uint8_t keep,
                struct sgx2_isa_src to)
{
   const struct sgx2_isa_src color = {.file = SGX2_ISA_FILE_PA, .num = S2_BLEND_COLOR_PA};
   const struct sgx2_isa_src tile = {.file = SGX2_ISA_FILE_O, .num = S2_COLOR_O_REG};
   const struct sgx2_isa_src result = {.file = SGX2_ISA_FILE_R, .num = S2_BLEND_SRC_PRODUCT_REG};
   const struct sgx2_isa_src mask = {.file = SGX2_ISA_FILE_R, .num = S2_BLEND_DST_PRODUCT_REG};
   const struct sgx2_isa_src zero = {.file = SGX2_ISA_FILE_IMM, .num = 0};

   if (op >= S2_LOGICOP_COUNT) {
      sgx_fail(s->c, "USSE2: logic op %u is not supported", op);
      return false;
   }
   const struct s2_logicop *l = &s2_logicops[op];
   const struct sgx2_isa_src a = l->tile_first ? tile : color;
   const struct sgx2_isa_src b = l->same ? a : l->tile_first ? color : tile;
   const struct sgx2_isa_src out = keep ? result : to;
   const bool end = to.file == SGX2_ISA_FILE_O;

   if (keep || l->invert)
      s->n_temps = MAX2(s->n_temps, S2_BLEND_PRODUCT_TEMPS);
   s2_blend_bitwise(S2_ISA(s), code, l->opc, l->inv_b, l->invert ? result : out, a, b,
                    end && !keep && !l->invert);
   /* (not is xor.inv with 0: s2_invert) */
   if (l->invert)
      s2_blend_bitwise(S2_ISA(s), code, SGX2_ISA_OPC_XOR, true, out, result, zero, end && !keep);
   if (!keep)
      return true;
   struct sgx2_isa_instr in = {.opc = SGX2_ISA_OPC_LIMM};

   in.skipinv = true;
   in.dst.file = mask.file;
   in.dst.num = mask.num;
   for (unsigned k = 0; k < S2_LOGICOP_BYTES; k++)
      if (!(keep >> k & 1))
         in.imm |= S2_LOGICOP_BYTE_MASK << (k * S2_LOGICOP_BYTE_BITS);
   util_dynarray_append_typed(code, uint64_t, sgx2_isa_encode(&in, S2_ISA(s)));
   s2_blend_bitwise(S2_ISA(s), code, SGX2_ISA_OPC_AND, false, result, result, mask, false);
   s2_blend_bitwise(S2_ISA(s), code, SGX2_ISA_OPC_AND, true, mask, tile, mask, false);
   s2_blend_bitwise(S2_ISA(s), code, SGX2_ISA_OPC_OR, false, to, result, mask, end);
   return true;
}

/* Append the blend epilogue to the pixel program: the program's color is
 * in pa0 and the tile's in o0, and the epilogue ends in out: o0, the program's
 * end, or a pa. */
static bool
s2_emit_blend_into(struct s2_ctx *s, struct util_dynarray *code, struct sgx2_isa_src out)
{
   struct sgx2_blend b = s->c->opts->blend;

   if (b.logicop)
      return s2_emit_logicop(s, code, b.logicop - SGX2_LOGICOP_BIAS, b.keep, out);
   if (b.rgb_func >= SGX2_BLEND_FUNC_COUNT ||
       b.alpha_func >= SGX2_BLEND_FUNC_COUNT ||
       b.rgb_src >= SGX2_BLEND_FACTOR_MAX ||
       b.rgb_dst >= SGX2_BLEND_FACTOR_MAX ||
       b.alpha_src >= SGX2_BLEND_FACTOR_MAX ||
       b.alpha_dst >= SGX2_BLEND_FACTOR_MAX) {
      sgx_fail(s->c, "USSE2: blend function/factor %u/%u/%u/%u/%u/%u is not supported",
               b.rgb_func, b.alpha_func, b.rgb_src, b.rgb_dst, b.alpha_src, b.alpha_dst);
      return false;
   }
   /* MIN and MAX ignore the factors */
   if (b.rgb_func == SGX2_BLEND_FUNC_MIN || b.rgb_func == SGX2_BLEND_FUNC_MAX)
      b.rgb_src = b.rgb_dst = SGX2_BLEND_FACTOR_ONE;
   if (b.alpha_func == SGX2_BLEND_FUNC_MIN || b.alpha_func == SGX2_BLEND_FUNC_MAX)
      b.alpha_src = b.alpha_dst = SGX2_BLEND_FACTOR_ONE;

   uint8_t cop, aop;

   if (!s2_blend_op(b.rgb_func, &cop) || !s2_blend_op(b.alpha_func, &aop)) {
      sgx_fail(s->c, "USSE2: blend function %u/%u is not supported",
               b.rgb_func, b.alpha_func);
      return false;
   }

   bool constant = s2_blend_factor_constant(b.rgb_src) ||
                   s2_blend_factor_constant(b.rgb_dst) ||
                   s2_blend_factor_constant(b.alpha_src) ||
                   s2_blend_factor_constant(b.alpha_dst);
   bool rgb_rev = b.rgb_func == SGX2_BLEND_FUNC_REVERSE_SUBTRACT;
   bool alpha_rev = b.alpha_func == SGX2_BLEND_FUNC_REVERSE_SUBTRACT;
   bool rgb_sub = b.rgb_func == SGX2_BLEND_FUNC_SUBTRACT;
   bool alpha_sub = b.alpha_func == SGX2_BLEND_FUNC_SUBTRACT;
   bool swap = rgb_rev || alpha_rev;
   /* a color mask merges the tile into the products (below), so it takes the product form */
   bool single = !b.keep && !constant && !((rgb_rev && alpha_sub) || (alpha_rev && rgb_sub));
   uint8_t c1 = 0, c2 = 0, a1 = 0, a2 = 0;
   bool c1i = false, c2i = false, a1i = false, a2i = false;

   if (single &&
       (!s2_blend_sel_sop2_rgb(b.rgb_src, &c1, &c1i) ||
        !s2_blend_sel_sop2_rgb(b.rgb_dst, &c2, &c2i) ||
        !s2_blend_sel_sop2_alpha(b.alpha_src, &a1, &a1i) ||
        !s2_blend_sel_sop2_alpha(b.alpha_dst, &a2, &a2i)))
      single = false;
   if (single && swap &&
       (!s2_blend_swap_sop2_rgb(&c1) || !s2_blend_swap_sop2_rgb(&c2) ||
        !s2_blend_swap_sop2_alpha(&a1) || !s2_blend_swap_sop2_alpha(&a2)))
      single = false;
   /* sop2 is (s1 * c1) op (s2 * c2): with the tile in s1 and the color in s2 the destination
    * factor goes with c1 and the source factor with c2, not only the selectors renamed. With
    * them left in place a reverse subtract was tile * f(src) - color * f(dst), right only when
    * the two factors are the same (the 90 dEQP blend.equation_src_func_dst_func
    * reverse_subtract cases of two different non-constant factors failed) */
   if (single && swap) {
      SWAP(c1, c2);
      SWAP(c1i, c2i);
      SWAP(a1, a2);
      SWAP(a1i, a2i);
   }

   if (single) {
      struct sgx2_isa_src s1 = {0}, s2 = {0};

      if (swap) {
         s1.file = SGX2_ISA_FILE_O;
         s1.num = S2_COLOR_O_REG;
         s2.file = SGX2_ISA_FILE_PA;
         s2.num = S2_BLEND_COLOR_PA;
      } else {
         s1.file = SGX2_ISA_FILE_PA;
         s1.num = S2_BLEND_COLOR_PA;
         s2.file = SGX2_ISA_FILE_O;
         s2.num = S2_COLOR_O_REG;
      }
      s2_blend_sop2(S2_ISA(s), code, out, s1, s2, c1, c1i, c2, c2i, a1, a1i, a2, a2i, cop, aop);
      return true;
   }

   /* The product form: a constant factor, a mixed subtract/reverse, or a
    * reverse subtract with asat. The final sop2's operand order is set by
    * the color equation; the alpha products trade registers (atrade) when
    * the alpha equation subtracts the other way. */
   bool pswap = rgb_rev;
   bool atrade = (pswap && alpha_sub) || (!pswap && alpha_rev);
   struct s2_blend_sel fs, fd, fsa, fda;

   if (!s2_blend_sel_sopwm_rgb(b.rgb_src, false, &fs) ||
       !s2_blend_sel_sopwm_rgb(b.rgb_dst, true, &fd) ||
       !s2_blend_sel_sopwm_alpha(b.alpha_src, false, &fsa) ||
       !s2_blend_sel_sopwm_alpha(b.alpha_dst, true, &fda)) {
      sgx_fail(s->c, "USSE2: blend factor %u/%u/%u/%u is not supported",
               b.rgb_src, b.rgb_dst, b.alpha_src, b.alpha_dst);
      return false;
   }
   s->n_temps = MAX2(s->n_temps, constant ? S2_BLEND_CONST_TEMPS : S2_BLEND_PRODUCT_TEMPS);
   if (constant) {
      struct sgx2_isa_instr in = {.opc = SGX2_ISA_OPC_LIMM};

      in.skipinv = true;
      in.dst.file = SGX2_ISA_FILE_R;
      in.dst.num = S2_BLEND_CONST_REG;
      in.imm = b.color;
      util_dynarray_append_typed(code, uint64_t,
                                 sgx2_isa_encode(&in, S2_ISA(s)));
   }
   struct sgx2_isa_src color = {.file = SGX2_ISA_FILE_PA, .num = S2_BLEND_COLOR_PA};
   struct sgx2_isa_src tile = {.file = SGX2_ISA_FILE_O, .num = S2_COLOR_O_REG};

   s2_blend_sopwm(S2_ISA(s), code, S2_BLEND_SRC_PRODUCT_REG, color, s2_blend_operand(fs.read),
                  true, fs.sel, fs.inv, S2_SOPWM_WMASK_ALL);
   s2_blend_sopwm(S2_ISA(s), code, S2_BLEND_DST_PRODUCT_REG, s2_blend_operand(fd.read), tile,
                  false, fd.sel, fd.inv, S2_SOPWM_WMASK_ALL);
   s2_blend_sopwm(S2_ISA(s), code, atrade ? S2_BLEND_DST_PRODUCT_REG : S2_BLEND_SRC_PRODUCT_REG,
                  color, s2_blend_operand(fsa.read),
                  true, fsa.sel, fsa.inv, S2_SOPWM_WMASK_ALPHA);
   s2_blend_sopwm(S2_ISA(s), code, atrade ? S2_BLEND_SRC_PRODUCT_REG : S2_BLEND_DST_PRODUCT_REG,
                  s2_blend_operand(fda.read), tile,
                  false, fda.sel, fda.inv, S2_SOPWM_WMASK_ALPHA);
   struct sgx2_isa_src s1 = {
      .file = SGX2_ISA_FILE_R,
      .num = pswap ? S2_BLEND_DST_PRODUCT_REG : S2_BLEND_SRC_PRODUCT_REG,
   };
   struct sgx2_isa_src s2 = {
      .file = SGX2_ISA_FILE_R,
      .num = pswap ? S2_BLEND_SRC_PRODUCT_REG : S2_BLEND_DST_PRODUCT_REG,
   };

   /* A color mask: in the bytes it keeps, the sop2's first operand is the tile and its second
    * nothing (an add or subtract leaves the tile), or the tile too (a min or max does). A sopwm
    * of (tile * one) + (tile * zero) is the tile, of zero and zero nothing. */
   if (b.keep) {
      bool rgb_minmax = cop == S2_SOP_OP_MIN || cop == S2_SOP_OP_MAX;
      bool alpha_minmax = aop == S2_SOP_OP_MIN || aop == S2_SOP_OP_MAX;
      uint8_t tile_too = (rgb_minmax ? b.keep & S2_SOPWM_WMASK_RGB : 0) |
                         (alpha_minmax ? b.keep & S2_SOPWM_WMASK_ALPHA : 0);
      uint8_t nothing = b.keep & ~tile_too;

      s2_blend_sopwm(S2_ISA(s), code, s1.num, tile, tile, true, S2_SOPWM_ZERO, true, b.keep);
      if (tile_too)
         s2_blend_sopwm(S2_ISA(s), code, s2.num, tile, tile, true, S2_SOPWM_ZERO, true, tile_too);
      if (nothing)
         s2_blend_sopwm(S2_ISA(s), code, s2.num, tile, tile, true, S2_SOPWM_ZERO, false, nothing);
   }

   s2_blend_sop2(S2_ISA(s), code, out, s1, s2, S2_SOP2_C_ZERO, true, S2_SOP2_C_ZERO, true,
                 S2_SOP2_A_ZERO, true, S2_SOP2_A_ZERO, true, cop, aop);
   return true;
}

/* a movi: a move into an internal register */
static bool
s2_is_movi(const struct s2_ins *i)
{
   return i->kind == S2_INS_ALU && i->in.opc == SGX2_ISA_OPC_VMOV && i->dst.file == S2_I;
}

/*
 * An internal register's write (a movi's or a four-lane word's) that is the last word of an
 * eight-word instruction line (64 bytes) is lost for some of the instances when the word before it
 * has no nosched bit (tablet runs, 2026-12-19). On the tablet, with every movi
 * of the program put at one place of its line:
 *  - vertex (dEQP's seven shaders.invariance.*.subexpression_precision_* cases): 7 of 7 right at
 *    places 0 to 6, 0 of 7 at place 7, also after a plain nop; 7 of 7 there after a held word;
 *  - pixel (a program without the chains): some 2000 pixels of 7 x 65536 unlike the first
 *    frame's at place 7, also after a plain nop; none at the other places, or after a held word.
 * This is what made vertex dots differ from run to run before (2026-12-18): the
 * nop then put in front of each vertex movi moved most of them off the line's end, not all.
 *
 * So here, where every word's place is known (the program start, then a word each, and the kill
 * before the feedback nop), the word before such a write is held; a word without the bit gets a
 * held nop after it, which also puts the write on the next line. A write in a movi run goes to
 * the next line with the whole run, a movi having no bit. (A vertex movi keeps the nop in front of
 * it, now a held one.) Unless SGX_COMPILER_DEBUG=nomovigap.
 */
#define S2_INSTR_LINE_WORDS 8u
#define S2_INSTR_LINE_LAST  (S2_INSTR_LINE_WORDS - 1)
#define S2_START_WORDS      1u /* a pixel program's fa440700, a vertex program's phas.i */
#define S2_KILL_WORDS       2u /* the kill and its feedback nop */

static struct s2_ins *
s2_held_nop_before(struct s2_ctx *s, struct s2_ins *i)
{
   struct s2_ins *nop = s2_new_ins(s, SGX2_ISA_OPC_NOP);

   nop->in.nosched = true;
   list_addtail(&nop->link, &i->link);
   return nop;
}

static bool
s2_is_held(const struct s2_ins *i)
{
   if (i->kind != S2_INS_ALU)
      return false;
   switch (sgx2_isa_opc_class(i->in.opc)) {
   case SGX2_ISA_CLASS_VAL_FALU:
      return i->in.unnamed[SGX2_ISA_UNNAMED_C01_H9_11] & S2_C01_H11_FLAG;
   case SGX2_ISA_CLASS_VAL_FDP:
      return i->in.unnamed[SGX2_ISA_UNNAMED_C03_H11] ==
             (SGX2_ISA_FMAD_H11_VAL_PROBED ^ SGX2_ISA_C03_H11_VAL_USUAL);
   default:
      return s2_has_nosched_bit(i->in.opc) && i->in.nosched;
   }
}

static void
s2_movi_gaps(struct s2_ctx *s)
{
   if (sgx_debug(s->c, SGX_DBG_NO_MOVI_GAP))
      return;
   const bool vertex = s->c->stage == MESA_SHADER_VERTEX;
   unsigned at = S2_START_WORDS;
   struct s2_ins *prev = NULL;  /* the word before, NULL after a label, a branch or the kill */
   struct s2_ins *first = NULL; /* the first of the movi run that ends in prev */
   unsigned run = 0;

   list_for_each_entry_safe (struct s2_ins, i, &s->ins, link) {
      if (i->kind == S2_INS_LABEL) {
         prev = NULL;
         run = 0;
         continue;
      }
      const bool movi = s2_is_movi(i);

      if (vertex && movi && prev && !run && prev->in.opc != SGX2_ISA_OPC_NOP) {
         prev = s2_held_nop_before(s, i);
         at++;
      }
      if (i->kind == S2_INS_ALU && i->dst.file == S2_I &&
          at % S2_INSTR_LINE_WORDS == S2_INSTR_LINE_LAST && !(prev && s2_is_held(prev))) {
         if (run) {
            for (unsigned k = 0; k <= run; k++)
               s2_held_nop_before(s, first);
            at += run + 1;
         } else if (prev && s2_has_nosched_bit(prev->in.opc)) {
            s2_hold(prev);
         } else {
            s2_held_nop_before(s, i);
            at++;
         }
      }
      if (movi && !run++)
         first = i;
      if (!movi)
         run = 0;
      prev = i->kind == S2_INS_ALU && !i->feedback ? i : NULL;
      at += i->feedback && s->discards ? S2_KILL_WORDS : 1;
   }
}

/*
 * A discarding pixel program's layout, the stock driver's on the SGX544 (sgx544-observed.md 4;
 * usse2-isa.md "discard"):
 *    phas.i #<phase 1>, #<temporaries / 4> [wait=1]
 *    phase 0: the program up to the keep test into p1
 *    (p1) atst8 pa0, pa0, sa<k>, sa<k + 1> [end]     h18 ends phase 0: p1 false kills
 *    nop                                             the feedback nop, never run
 *    phase 1: the rest, its color move to o0 without end
 *    phas.i #0, #0 [end wait=7]
 * The phase-0 pc counts from the task's code base, so the compiler writes phase 1's index in
 * the program and the uploader adds where the program lands (sgx_shader.phase1). No pcoeff and
 * no depth plane. The atst8's color is pa0 as its source and destination, as stock's.
 */
#define S2_KILL_COLOR_PA     0u
#define S2_KILL_PHASE0_WAIT   1u
#define S2_KILL_END_WAIT      7u
/* the two sa words the atst8 reads: sa3 and sa4 as stock, unless the program uses them */
#define S2_KILL_SA_FIRST      3u
#define S2_KILL_SA_WORDS      2u
#define S2_SA_REGS            (S2_SA_LAST_REG + 1)

static void
s2_kill_sa_mark(BITSET_WORD *used, const struct s2_ref *r)
{
   if (r->file == S2_SA && r->n < S2_SA_REGS)
      BITSET_SET(used, r->n);
}

/* every sa register the program names or the draw fills for it */
static void
s2_sa_used(struct s2_ctx *s, BITSET_WORD *used)
{
   list_for_each_entry (struct s2_ins, i, &s->ins, link) {
      s2_kill_sa_mark(used, &i->dst);
      for (unsigned k = 0; k < ARRAY_SIZE(i->src); k++)
         s2_kill_sa_mark(used, &i->src[k]);
   }
   for (unsigned k = 0; k < s->n_dep_sa && s->dep_sa_base + k < S2_SA_REGS; k++)
      BITSET_SET(used, s->dep_sa_base + k);
   for (unsigned j = 0; j < s->n_lits; j++)
      if (s->lit_reg[j] < S2_SA_REGS)
         BITSET_SET(used, s->lit_reg[j]);
   for (unsigned k = 0; k < SGX_MAX_CONST_K; k++)
      if (s->sa_of_k[k] && s->sa_of_k[k] - 1u < S2_SA_REGS)
         BITSET_SET(used, s->sa_of_k[k] - 1u);
   for (unsigned j = 0; j < s->c->n_hoist_sa && s->c->hoist_reg[j] < S2_SA_REGS; j++)
      BITSET_SET(used, s->c->hoist_reg[j]);
}

/* one past the highest sa register the program names or the draw fills for it */
static unsigned
s2_sa_past_used(struct s2_ctx *s)
{
   BITSET_DECLARE(used, S2_SA_REGS) = {0};

   s2_sa_used(s, used);
   return BITSET_LAST_BIT(used);
}

/* the first of the kill's two sa registers: sa3 when the program names neither sa3 nor sa4
 * (stock's), else the two after the highest it names; -1 when none are left */
static int
s2_kill_sa(struct s2_ctx *s)
{
   BITSET_DECLARE(used, S2_SA_REGS) = {0};

   s2_sa_used(s, used);
   if (!BITSET_TEST_RANGE(used, S2_KILL_SA_FIRST, S2_KILL_SA_FIRST + S2_KILL_SA_WORDS - 1))
      return S2_KILL_SA_FIRST;
   int last = BITSET_LAST_BIT(used); /* one past the highest */
   return last + S2_KILL_SA_WORDS <= S2_SA_REGS ? last : -1;
}

/*
 * Whether a value phase 0 leaves in a temporary or an internal register is read in phase 1.
 * The pa registers survive a phase (the SGX545's vertex programs pass values through them
 * from one phase to the next; stock's discard program reads its texel's pa in phase 1), but
 * nothing says the temporaries do: phas.i gives the next phase a temporary count of its own.
 * Such a program is refused rather than run on a guess.
 */
static const char *
s2_kill_crossing(struct s2_ctx *s, const struct s2_ins *fb)
{
   if (s->n_spill_slots)
      return "it spills";
   s2_liveness(s);
   unsigned nv = util_dynarray_num_elements(&s->vregs, struct s2_vreg);
   for (unsigned v = 0; v < nv; v++) {
      const struct s2_vreg *r = s2_vreg(s, v);
      for (unsigned j = 0; j < DIV_ROUND_UP(r->size, S2_LANES); j++)
         if (r->pfirst[j] >= 0 && r->pfirst[j] < (int)fb->ip && r->plast[j] > (int)fb->ip)
            return "a temporary phase 0 writes is read in phase 1";
   }
   bool live[SGX2_ISA_I_REGS] = {false};
   bool after = false;
   list_for_each_entry (struct s2_ins, i, &s->ins, link) {
      if (i == fb) {
         after = true;
         continue;
      }
      for (unsigned k = 0; after && k < ARRAY_SIZE(i->src); k++)
         if (i->src[k].file == S2_I && i->src[k].n < SGX2_ISA_I_REGS && live[i->src[k].n])
            return "an internal register phase 0 writes is read in phase 1";
      if (i->dst.file == S2_I && i->dst.n < SGX2_ISA_I_REGS)
         live[i->dst.n] = !after;
   }
   return NULL;
}

/*
 * late_kill: phase 0 is the whole program and its color, packed in pa0, and phase 1 moves the
 * color to o0. The atst8 names pa0 as its destination, so the color crosses in a pa of its own,
 * after every other one the task has.
 */
static void
s2_late_kill_keep_color(struct s2_ctx *s)
{
   struct s2_ins *fb = NULL;
   bool read = false;

   list_for_each_entry (struct s2_ins, i, &s->ins, link) {
      if (i->feedback)
         fb = i;
      for (unsigned k = 0; fb && i != fb && k < ARRAY_SIZE(i->src); k++)
         read |= i->src[k].file == S2_PA && i->src[k].n == S2_BLEND_COLOR_PA;
   }
   if (!read)
      return;
   s->kill_pa = s2_pixel_pa_regs(s);
   list_for_each_entry_from (struct s2_ins, i, &fb->link, &s->ins, link)
      for (unsigned k = 0; k < ARRAY_SIZE(i->src); k++)
         if (i->src[k].file == S2_PA && i->src[k].n == S2_BLEND_COLOR_PA)
            i->src[k].n = s->kill_pa;
   s2_copy(s, s2_ref(S2_PA, s->kill_pa), s2_color_pa());
   struct s2_ins *keep = list_last_entry(&s->ins, struct s2_ins, link);

   list_del(&keep->link);
   list_addtail(&keep->link, &fb->link);
}

static uint64_t
s2_phas_word(unsigned isa, unsigned pc, unsigned temps, unsigned wait, bool end)
{
   struct sgx2_isa_instr in = {
      .opc = end ? SGX2_ISA_OPC_PHAS_I_END : SGX2_ISA_OPC_PHAS_I,
      .target = (int32_t)pc,
      .temps4 = (uint8_t)DIV_ROUND_UP(temps, SGX2_ISA_PHAS_TEMPS_PER_UNIT),
      .wait = (uint8_t)wait,
   };
   return sgx2_isa_encode(&in, isa);
}

static uint64_t
s2_atst8_word(unsigned isa, unsigned kill_sa)
{
   struct sgx2_isa_instr in = {
      .opc = SGX2_ISA_OPC_ATST8,
      .pred = SGX2_ISA_PRED2_P1,
      .end_guess = true,
   };
   in.dst = (struct sgx2_isa_src){.file = SGX2_ISA_FILE_PA, .num = S2_KILL_COLOR_PA};
   in.src[0] = (struct sgx2_isa_src){.file = SGX2_ISA_FILE_PA, .num = S2_KILL_COLOR_PA};
   in.src[1] = (struct sgx2_isa_src){.file = SGX2_ISA_FILE_SA, .num = kill_sa};
   in.src[2] = (struct sgx2_isa_src){.file = SGX2_ISA_FILE_SA, .num = kill_sa + 1};
   return sgx2_isa_encode(&in, isa);
}

/* (p1) depthf pa<depth_pa>, sa<k>, sa<k + 1> [end] when the program discards too, else with no
 * predicate (p1 is not computed): s2_emit_depth */
static uint64_t
s2_depthf_word(const struct s2_ctx *s, unsigned kill_sa)
{
   struct sgx2_isa_instr in = {
      .opc = SGX2_ISA_OPC_DEPTHF,
      .pred = s->depth_kills ? SGX2_ISA_PRED2_P1 : SGX2_ISA_PRED2_NONE,
      .end_guess = true,
   };
   in.src[0] = (struct sgx2_isa_src){.file = SGX2_ISA_FILE_PA, .num = (unsigned)s->depth_pa};
   in.src[1] = (struct sgx2_isa_src){.file = SGX2_ISA_FILE_SA, .num = kill_sa};
   in.src[2] = (struct sgx2_isa_src){.file = SGX2_ISA_FILE_SA, .num = kill_sa + 1};
   return sgx2_isa_encode(&in, S2_ISA(s));
}

/* ... and where the discard's mask is set, the tile's color as it was (discard_keeps_tile) */
static bool
s2_emit_blend(struct s2_ctx *s, struct util_dynarray *code)
{
   const struct sgx2_isa_src tile = {.file = SGX2_ISA_FILE_O, .num = S2_COLOR_O_REG};

   if (!s->tile_mask)
      return s2_emit_blend_into(s, code, tile);
   const struct sgx2_isa_src mask = {.file = SGX2_ISA_FILE_PA, .num = s->tile_mask->dst.n};
   const struct sgx2_isa_src blended = {.file = SGX2_ISA_FILE_PA, .num = s->kill_pa};
   const struct sgx2_isa_src kept = {.file = SGX2_ISA_FILE_R, .num = S2_BLEND_SRC_PRODUCT_REG};
   const struct sgx2_isa_src back = {.file = SGX2_ISA_FILE_R, .num = S2_BLEND_DST_PRODUCT_REG};

   if (!s2_emit_blend_into(s, code, blended))
      return false;
   s->n_temps = MAX2(s->n_temps, S2_BLEND_PRODUCT_TEMPS);
   s2_blend_bitwise(S2_ISA(s), code, SGX2_ISA_OPC_AND, true, kept, blended, mask, false);
   s2_blend_bitwise(S2_ISA(s), code, SGX2_ISA_OPC_AND, false, back, tile, mask, false);
   s2_blend_bitwise(S2_ISA(s), code, SGX2_ISA_OPC_OR, false, tile, kept, back, true);
   return true;
}

/*
 * SGX_SO_LIT_REUSE_FLAG: after allocation, so that every operand is the physical register it will
 * be, a limm whose register already holds that literal from an earlier limm in the same straight
 * run is dropped. A register's literal is forgotten at any word that may write it: the words below
 * write at most the four registers from their destination (a four-lane form, a texel's run), and
 * every other word, a label, a branch, a repeat or an indexed destination forgets them all. A limm
 * that carries a uniform's value (or its negation or magnitude) is neither dropped nor kept as a
 * holder, so that specpatch's probe compiles keep one shape (sgx_spec_patch.h); nor is a limm the
 * program names elsewhere (a texture's address, a spill's offset, the color, depth or tile mask
 * words), predicated, or ending the program.
 */
#define S2_LIT_TRACK_REGS 256u
#define S2_LIT_WRITE_BEFORE 1u /* a pair word whose destination names its odd register */
#define S2_LIT_WRITE_AFTER 4u  /* a four-lane write's run */
#define S2_LIT_FILES 2u        /* r and pa */

static bool
s2_lit_dst_described(enum sgx2_isa_opc opc)
{
   switch (opc) {
   case SGX2_ISA_OPC_FADD: case SGX2_ISA_OPC_FSUB: case SGX2_ISA_OPC_FMUL: case SGX2_ISA_OPC_FMA:
   case SGX2_ISA_OPC_FMAX: case SGX2_ISA_OPC_FMIN: case SGX2_ISA_OPC_FRCP: case SGX2_ISA_OPC_FRSQ:
   case SGX2_ISA_OPC_FEXP2: case SGX2_ISA_OPC_FLOG2: case SGX2_ISA_OPC_FFRC: case SGX2_ISA_OPC_FDSX:
   case SGX2_ISA_OPC_FDSY: case SGX2_ISA_OPC_FDP: case SGX2_ISA_OPC_FDP2: case SGX2_ISA_OPC_PCK:
   case SGX2_ISA_OPC_OR: case SGX2_ISA_OPC_AND: case SGX2_ISA_OPC_XOR: case SGX2_ISA_OPC_SHL:
   case SGX2_ISA_OPC_SHR: case SGX2_ISA_OPC_ASR: case SGX2_ISA_OPC_ROL: case SGX2_ISA_OPC_IMA8:
   case SGX2_ISA_OPC_IMA16: case SGX2_ISA_OPC_IMA32: case SGX2_ISA_OPC_IMAE: case SGX2_ISA_OPC_TEST:
   case SGX2_ISA_OPC_TESTMASK: case SGX2_ISA_OPC_SOP2: case SGX2_ISA_OPC_SOP3: case SGX2_ISA_OPC_SOPWM:
   case SGX2_ISA_OPC_LRP1: case SGX2_ISA_OPC_DOT3: case SGX2_ISA_OPC_DOT4: case SGX2_ISA_OPC_FPMA:
   case SGX2_ISA_OPC_LIMM: case SGX2_ISA_OPC_LD: case SGX2_ISA_OPC_SMP: case SGX2_ISA_OPC_ST:
   case SGX2_ISA_OPC_WDF: case SGX2_ISA_OPC_NOP:
      return true;
   default:
      return false;
   }
}

/* the tracked file of a physical operand: 0 r, 1 pa, -1 neither */
static int
s2_lit_file(const struct sgx2_isa_src *o)
{
   if (o->num >= S2_LIT_TRACK_REGS)
      return -1;
   return o->file == SGX2_ISA_FILE_R ? 0 : o->file == SGX2_ISA_FILE_PA ? 1 : -1;
}

static bool
s2_lit_is_uniform(const struct s2_ctx *s, uint32_t bits)
{
   const struct sgx_compile_options *o = s->c->opts;

   for (unsigned k = 0; o->uniform_values && k < o->uniform_dwords; k++) {
      const uint32_t u = o->uniform_values[k];

      if (bits == u || bits == (u ^ S2_F32_SIGN_FLAG) || bits == (u & S2_F32_MAGNITUDE_MASK))
         return true;
   }
   return false;
}

static void
s2_so_lit_reuse(struct s2_ctx *s)
{
   bool have[S2_LIT_FILES][S2_LIT_TRACK_REGS];
   uint32_t val[S2_LIT_FILES][S2_LIT_TRACK_REGS];

   memset(have, 0, sizeof(have));
   list_for_each_entry_safe (struct s2_ins, i, &s->ins, link) {
      if (i->kind != S2_INS_ALU || i->feedback || i->in.rpt > 1 || !s2_lit_dst_described(i->in.opc)) {
         memset(have, 0, sizeof(have));
         continue;
      }
      struct sgx2_isa_src d = {0};

      s2_operand(s, &i->dst, &d);
      const int f = i->dst.file == S2_NONE ? -1 : s2_lit_file(&d);
      const bool named = i == s->color_out || i == s->depth_ins || i == s->tile_mask ||
                         i->tex_base || i->spill_packed || i->in.end_guess;

      /* (litmask: a sign or magnitude mask is a literal whatever the uniforms' bits) */
      const bool literal = (i->lit_mask && sgx_so(s->c, SGX_SO_LIT_MASK_FLAG)) ||
                           !s2_lit_is_uniform(s, i->in.imm);

      if (i->in.opc == SGX2_ISA_OPC_LIMM && f >= 0 && !i->in.pred && !named && literal) {
         if (have[f][d.num] && val[f][d.num] == i->in.imm) {
            list_del(&i->link);
            continue;
         }
      }
      if (f >= 0) {
         const unsigned lo = d.num >= S2_LIT_WRITE_BEFORE ? d.num - S2_LIT_WRITE_BEFORE : 0;

         for (unsigned r = lo; r < d.num + S2_LIT_WRITE_AFTER && r < S2_LIT_TRACK_REGS; r++)
            have[f][r] = false;
      } else if (i->dst.file != S2_NONE && i->dst.file != S2_O && i->dst.file != S2_I) {
         /* (a destination in another file: nothing tracked is written, unless it is not known) */
         if (d.file != SGX2_ISA_FILE_SA && d.file != SGX2_ISA_FILE_O && d.file != SGX2_ISA_FILE_I)
            memset(have, 0, sizeof(have));
      }
      if (i->in.opc == SGX2_ISA_OPC_LIMM && f >= 0 && !i->in.pred && !named && literal) {
         have[f][d.num] = true;
         val[f][d.num] = i->in.imm;
      }
   }
}

/*
 * SGX_SO_COORD_PROP_FLAG (superopt8, step 7): after allocation, a dependent read that writes its
 * texel over its coordinate's pa pair (`smp.2d paP, paP, ...`), that pair made by two plain copies
 * of one even pair X just before it (`or paP, X, #0`, `or paP+1, X+1, #0`, both marked dep_coord:
 * their value is the read's alone), reads X itself (`smp.2d paP, X, ...`, the form Weston's
 * y_uv's reads have with X in r) and the copies go. Only when, from the first copy to the read's
 * wait, no word writes X or X+1 (when the read takes its coordinate is not known), nothing between
 * the copies and the read touches paP or paP+1, and no label, branch or other read lies between
 * the copies and the read (a wait may).
 */
#define S2_COORD_PROP_SCAN_INS 8u /* words looked back from the read for its copies */

static bool s2_plain_copy(const struct s2_ins *i);

/* whether word w may write register r of file f (a write's run as lit_reuse counts it) */
static bool
s2_may_write_reg(struct s2_ctx *s, const struct s2_ins *w, unsigned f, unsigned r)
{
   if (w->kind != S2_INS_ALU)
      return true;
   if (w->dst.file == S2_NONE)
      return false;
   struct sgx2_isa_src d = {0};

   s2_operand(s, &w->dst, &d);
   if (d.file != f)
      return false;
   /* (a pair word that names an odd register may write the even one below it) */
   const unsigned lo = d.num % S2_LANES ? d.num - S2_LIT_WRITE_BEFORE : d.num;

   return r >= lo && r < d.num + S2_LIT_WRITE_AFTER;
}

static bool
s2_reads_reg(struct s2_ctx *s, const struct s2_ins *w, unsigned f, unsigned r)
{
   for (unsigned k = 0; k < ARRAY_SIZE(w->src); k++) {
      struct sgx2_isa_src o = {0};

      if (w->src[k].file == S2_NONE || w->src[k].file == S2_IMM)
         continue;
      s2_operand(s, &w->src[k], &o);
      if (o.file == f && r + S2_LIT_WRITE_AFTER > o.num && r < o.num + S2_LIT_WRITE_AFTER)
         return true;
   }
   return false;
}

/* a cube's coordinate: three registers (S2_DEP_CUBE_COORD_REGS pads it to four, the fourth not
 * read) */
#define S2_COORD_PROP_CUBE_REGS 3u
#define S2_COORD_PROP_REGS_MAX  S2_COORD_PROP_CUBE_REGS
/* the word parity s2_place_even puts the cube form's reads at: a multiple of it */
#define S2_EVEN_WORDS 2u

static void
s2_so_coord_prop(struct s2_ctx *s)
{
   const bool plain = sgx_so(s->c, SGX_SO_COORD_PROP_FLAG), x = sgx_so(s->c, SGX_SO_COORD_PROP_X_FLAG);
   const bool cube_on = sgx_so(s->c, SGX_SO_COORD_PROP_CUBE_FLAG);

   list_for_each_entry (struct s2_ins, i, &s->ins, link) {
      if (i->kind != S2_INS_ALU || i->in.opc != SGX2_ISA_OPC_SMP || i->in.pred || i->in.rpt > 1)
         continue;
      struct sgx2_isa_src cs = {0}, dd = {0};

      s2_operand(s, &i->src[0], &cs);
      s2_operand(s, &i->dst, &dd);
      /* (a plain 2D read; with coordpropx also a 2D read with a bias, whose value is an operand
       * of its own. Not a cube: with a cube read's coordinate from r, dEQP-GLES3 mipmap.cube's
       * LINEAR cases (the seamless filter program's dependent reads, no lod operand) failed on
       * the S4 (4 of 7, every run; superopt9 cm, cm3 2026-12-28), though a cube without mipmaps
       * read right. Probably the read's word index: with the varying's own pa0-pa2 it failed
       * at word 1 or 3 and passed at word 2 or 4 (superopt10, usse2-isa.md "The cube form and the
       * read's word index"). Not an explicit lod: no program here reached it on the hardware.
       * coordpropcube takes the cube form from a pixel input's pa only, at an even word
       * (s2_place_even): the odd-word failures were confirmed on the A31, the S4 and the Fire,
       * superopt11) */
      const bool cube = i->in.dim == S2_SMP_DIM_3D;
      const bool plain_form = i->in.dim == S2_SMP_DIM_2D && i->in.lod == S2_SMP_LOD_NONE;
      /* (coordpropcube: an implicit-LOD cube read, placed at an even word, s2_place_even) */
      const bool cube_form = cube_on && cube && i->in.lod == S2_SMP_LOD_NONE;
      const bool form_ok = (plain && plain_form) ||
                           (x && i->in.dim == S2_SMP_DIM_2D && i->in.lod == S2_SMP_LOD_BIAS) || cube_form;
      if (cs.file != SGX2_ISA_FILE_PA || dd.file != cs.file || dd.num != cs.num || cs.num % S2_LANES ||
          !form_ok)
         continue;
      const unsigned n = cube ? S2_COORD_PROP_CUBE_REGS : S2_DEP_COORD_REGS;
      /* (the lod pair, an operand of its own, is not one the copies write) */
      if (i->in.lod != S2_SMP_LOD_NONE) {
         struct sgx2_isa_src ls = {0};

         s2_operand(s, &i->src[2], &ls);
         if (ls.file == cs.file && ls.num < cs.num + n && ls.num + S2_DEP_LOD_REGS > cs.num)
            continue;
      }
      /* the copies, one a coordinate register, in the words just before the read */
      struct s2_ins *cp[S2_COORD_PROP_REGS_MAX] = {NULL}, *p = i;
      unsigned scanned = 0, found = 0;

      while (p->link.prev != &s->ins && scanned++ < S2_COORD_PROP_SCAN_INS && found < n) {
         p = list_entry(p->link.prev, struct s2_ins, link);
         if (p->kind != S2_INS_ALU || p->in.opc == SGX2_ISA_OPC_SMP)
            break;
         struct sgx2_isa_src pd = {0};

         if (p->dst.file != S2_NONE)
            s2_operand(s, &p->dst, &pd);
         const bool to_coord = p->dst.file != S2_NONE && pd.file == cs.file &&
                               pd.num >= cs.num && pd.num < cs.num + n;

         if (!to_coord)
            continue;
         if (!s2_plain_copy(p) || !p->dep_coord || cp[pd.num - cs.num])
            break;
         cp[pd.num - cs.num] = p;
         found++;
      }
      if (found < n)
         continue;
      struct sgx2_isa_src xs[S2_COORD_PROP_REGS_MAX] = {0};
      bool ok = true;

      for (unsigned k = 0; k < n; k++) {
         s2_operand(s, &cp[k]->src[1], &xs[k]);
         ok &= (xs[k].file == SGX2_ISA_FILE_R || xs[k].file == SGX2_ISA_FILE_PA) &&
               xs[k].file == xs[0].file && xs[k].num == xs[0].num + k;
      }
      /* (a cube's from a pixel input's own pa only: the form the S4 was tried with) */
      if (!ok || xs[0].num % S2_LANES || (cube && xs[0].file != SGX2_ISA_FILE_PA))
         continue;
      /* (from the first copy) */
      bool first = false;

      for (struct s2_ins *w = p; ok; w = list_entry(w->link.next, struct s2_ins, link)) {
         bool is_copy = false;

         for (unsigned k = 0; k < n; k++)
            is_copy |= w == cp[k];
         if (is_copy) {
            first = true;
            continue;
         }
         if (!first)
            continue;
         if (w == i)
            break;
         for (unsigned k = 0; k < n && ok; k++)
            ok = !s2_may_write_reg(s, w, xs[0].file, xs[0].num + k) &&
                 !s2_may_write_reg(s, w, cs.file, cs.num + k) && !s2_reads_reg(s, w, cs.file, cs.num + k);
      }
      /* (from the read to its wait) */
      for (struct s2_ins *w = list_entry(i->link.next, struct s2_ins, link); ok; ) {
         if (&w->link == &s->ins || w->kind != S2_INS_ALU || w->in.opc == SGX2_ISA_OPC_SMP) {
            ok = false;
            break;
         }
         if (w->in.opc == SGX2_ISA_OPC_WDF)
            break;
         for (unsigned k = 0; k < n && ok; k++)
            ok = !s2_may_write_reg(s, w, xs[0].file, xs[0].num + k);
         w = list_entry(w->link.next, struct s2_ins, link);
      }
      if (!ok)
         continue;
      i->src[0] = cp[0]->src[1];
      i->even_word = cube;
      for (unsigned k = 0; k < n; k++)
         list_del(&cp[k]->link);
   }
}

/* the cube form's reads (coordpropcube) each at an even word of the program: a nop before one
 * that would be at an odd one. On the S4 an implicit-LOD cube read of a pixel input's own pa at
 * word 1 or 3 picked the wrong level for some quads and at word 2 or 4 did not (usse2-isa.md "The
 * cube form and the read's word index"). at: the word the first instruction is at (after the
 * phase word); a discard's feedback point is two words (s2_compile's layout) */
/* SGX_CUBE_ODD_PROBE=1: the hardware probe of the rule, the reads put at an odd word instead */
#define S2_CUBE_ODD_PROBE_ENV "SGX_CUBE_ODD_PROBE"

static void
s2_place_even(struct s2_ctx *s, unsigned at, bool kill)
{
   static int odd = -1;

   if (odd < 0) {
      const char *e = getenv(S2_CUBE_ODD_PROBE_ENV);

      odd = e && atoi(e) != 0;
   }
   list_for_each_entry (struct s2_ins, i, &s->ins, link) {
      if (i->kind == S2_INS_LABEL)
         continue;
      if (i->even_word && at % S2_EVEN_WORDS != (unsigned)odd) {
         struct s2_ins *nop = s2_new_ins(s, SGX2_ISA_OPC_NOP);

         nop->in.nosched = true;
         list_addtail(&nop->link, &i->link);
         at++;
      }
      at += kill && i->feedback ? 2 : 1;
   }
}

/*
 * SGX_SO_COPY_FOLD_FLAG: after allocation, a non-blended color that the word before the move to
 * o0 copies whole into pa0 (`or pa0, X, #0`: a texel's register, a value in r) is moved to o0
 * from X, and the copy is dropped. Only that pair of words, back to back, neither predicated nor
 * repeated, the copy no word the program names elsewhere and X a register of r or pa, and not in
 * a program that discards, writes its depth or blends in the program; nothing runs after the
 * move to o0, so pa0's value is not needed past it.
 */
static bool
s2_plain_copy(const struct s2_ins *i)
{
   return i->kind == S2_INS_ALU && i->in.opc == SGX2_ISA_OPC_OR && !i->in.pred && i->in.rpt <= 1 &&
          !i->feedback && i->src[2].file == S2_IMM && i->src[2].n == 0 && !i->src[1].neg &&
          !i->src[1].abs;
}

static void
s2_so_copy_fold(struct s2_ctx *s)
{
   struct s2_ins *o = s->color_out;

   if (!o || s->c->opts->blend.enable || s->discards || s->writes_depth || s->tile_mask ||
       !s2_plain_copy(o) || o->link.prev == &s->ins)
      return;
   struct s2_ins *p = list_entry(o->link.prev, struct s2_ins, link);

   if (!s2_plain_copy(p) || p == s->depth_ins || p == s->tile_mask || p->tex_base ||
       p->spill_packed || p->in.end_guess)
      return;
   struct sgx2_isa_src pd = {0}, os = {0}, ps = {0};

   s2_operand(s, &p->dst, &pd);
   s2_operand(s, &o->src[1], &os);
   s2_operand(s, &p->src[1], &ps);
   if (pd.file != SGX2_ISA_FILE_PA || os.file != pd.file || os.num != pd.num ||
       (ps.file != SGX2_ISA_FILE_PA && ps.file != SGX2_ISA_FILE_R))
      return;
   o->src[1] = p->src[1];
   list_del(&p->link);
}

/*
 * SGX_SO_PACK_END_FLAG: after allocation, a non-blended color that the word before the move to
 * o0 packs into pa0 is packed into o0 by that word, which ends the program (h18 on the pack,
 * set where the move's would be), and the move is dropped. The same conditions as copyfold's,
 * the pack whole (all four bytes written) and not predicated or repeated.
 */
static void
s2_so_pack_end(struct s2_ctx *s)
{
   struct s2_ins *o = s->color_out;

   if (!o || s->c->opts->blend.enable || s->discards || s->writes_depth || s->tile_mask ||
       !s2_plain_copy(o) || o->link.prev == &s->ins)
      return;
   struct s2_ins *p = list_entry(o->link.prev, struct s2_ins, link);

   if (p->kind != S2_INS_ALU || p->in.opc != SGX2_ISA_OPC_PCK || p->in.pred || p->in.rpt > 1 ||
       p->feedback || p->in.wmask != SGX2_ISA_MOVE_WMASK_VAL_XYZW || p == s->depth_ins)
      return;
   struct sgx2_isa_src pd = {0}, os = {0};

   s2_operand(s, &p->dst, &pd);
   s2_operand(s, &o->src[1], &os);
   if (pd.file != SGX2_ISA_FILE_PA || os.file != pd.file || os.num != pd.num)
      return;
   p->dst = o->dst;
   p->in.skipinv = o->in.skipinv;
   list_del(&o->link);
   s->color_out = p;
}

/*
 * The color moved to o0 from pa0 or pa1 (the pa registers the PDS iterates a pair into), after the
 * pack wrote it there, in a pixel program that issues dependent reads, comes out as pa0's earlier
 * value at some of the pixels on the SGX544 (A31, S4 and Fire, 2026-12-29; the emulator keeps it):
 * about 2% of the pixels of dEQP-GLES3 texture.shadow.2d.linear_mipmap_nearest, in 15-16 of its 18
 * cases on every run, with SGX_COMPILER_SO=nopackend or none. Not a latency: one to eight nops
 * between the pack and the move, a held word before the pack, skipinv set or clear on either, and
 * the end moved to a nop after the move change nothing; nor is it the pack alone: the pack into a
 * fresh pa, an `or` from there into pa0 and the move from pa0 fail the same. The pack into pa2,
 * pa14 or a fresh pa past the others with the move from there passes 18 of 18, as does the pack
 * into o0 (packend, the default where the color is not blended, discarded or crossing a depth
 * write). So here that pack writes another pa the program already has (all are dead by then),
 * past pa1 and not read by the pack, or one more where there is none; programs whose color is not
 * packed into pa0/pa1 keep their allocation. The gl7g run of 2026-12-29. (A blended color's epilogue
 * reads pa0 the same way; whether it is hit was not tried.)
 */
/* the pa registers a late write is lost in (pa0 and pa1), and how many a pack source reads */
#define S2_DEP_COLOR_PA_HIT  S2_DEP_COORD_REGS
#define S2_DEP_COLOR_SRC_REGS S2_LANES

static void
s2_dep_color_pa(struct s2_ctx *s)
{
   struct s2_ins *o = s->color_out;

   if (!s->n_dep || !o || !s2_plain_copy(o) || o->link.prev == &s->ins)
      return;
   struct s2_ins *p = list_entry(o->link.prev, struct s2_ins, link);
   struct sgx2_isa_src pd = {0}, os = {0};

   if (p->kind != S2_INS_ALU || p->in.opc != SGX2_ISA_OPC_PCK || p->in.rpt > 1)
      return;
   s2_operand(s, &p->dst, &pd);
   s2_operand(s, &o->src[1], &os);
   if (pd.file != SGX2_ISA_FILE_PA || os.file != pd.file || os.num != pd.num)
      return;
   /* the probes: the pack into the pa asked for (SGX_DEP_COLOR_PA), k nops before it
    * (SGX_DEP_COLOR_NOPS) */
   const struct sgx_compile_options *opts = s->c->opts;
   for (unsigned k = 0; k < opts->dep_color_nops; k++) {
      struct s2_ins *n = s2_add(s, SGX2_ISA_OPC_NOP);
      n->in.nosched = true;
      list_del(&n->link);
      list_addtail(&n->link, &p->link);
   }
   if (opts->dep_color_also_pa1) {
      struct s2_ins *d = s2_add(s, SGX2_ISA_OPC_PCK);
      struct list_head link = d->link;

      *d = *p;
      d->link = link;
      d->dst = s2_ref(S2_PA, opts->dep_color_also_pa1 - 1);
      s->pa_extra = MAX2(s->pa_extra, opts->dep_color_also_pa1);
      list_del(&d->link);
      /* before the pack, after the last smp's wait or before the last smp */
      struct s2_ins *at = p, *smp = NULL;
      list_for_each_entry(struct s2_ins, i, &s->ins, link)
         if (i->kind == S2_INS_ALU && i->in.opc == SGX2_ISA_OPC_SMP)
            smp = i;
      if (smp && opts->dep_color_also_at == 2)
         at = smp;
      else if (smp && opts->dep_color_also_at == 1) {
         for (struct s2_ins *w = smp; &w->link != &s->ins;
              w = list_entry(w->link.next, struct s2_ins, link))
            if (w->kind == S2_INS_ALU && w->in.opc == SGX2_ISA_OPC_WDF) {
               at = list_entry(w->link.next, struct s2_ins, link);
               break;
            }
      }
      list_addtail(&d->link, &at->link);
   }
   if (opts->dep_color_pa1) {
      const unsigned to = opts->dep_color_pa1 - 1;
      s->pa_extra = MAX2(s->pa_extra, to + 1);
      p->dst = s2_ref(S2_PA, to);
      o->src[1] = s2_ref(S2_PA, to);
      return;
   }
   if (pd.num >= S2_DEP_COLOR_PA_HIT)
      return;
   /* every pa is dead by the pack (the move to o0 is the last read): one the program has already,
    * past pa1 and not read by the pack itself, costs nothing */
   const unsigned have = s2_pixel_pa_regs(s);
   unsigned to = have;
   for (unsigned k = S2_DEP_COLOR_PA_HIT; k < have && to == have; k++) {
      bool read = false;
      for (unsigned q = 0; q < ARRAY_SIZE(p->src); q++) {
         struct sgx2_isa_src ps = {0};

         if (p->src[q].file == S2_NONE)
            continue;
         s2_operand(s, &p->src[q], &ps);
         read |= ps.file == SGX2_ISA_FILE_PA && k >= ps.num && k < ps.num + S2_DEP_COLOR_SRC_REGS;
      }
      if (!read)
         to = k;
   }
   if (to == have) {
      /* (no such pa: one more, if the window has room; else left as it is) */
      if (s->n_temps + have + 1 > s2_pixel_window_regs(s))
         return;
      s->pa_extra = MAX2(s->pa_extra, have + 1);
   }
   p->dst = s2_ref(S2_PA, to);
   o->src[1] = s2_ref(S2_PA, to);
}

/* the words before each cube read made even (opts->cube_smp_even): a nop before one that would
 * sit at an odd word index, counting from the program's first word as s2_finish lays them out
 * (from `at`, a kill's feedback point two words) */
static void
s2_cube_smp_even(struct s2_ctx *s, unsigned at, bool kill)
{
   list_for_each_entry (struct s2_ins, i, &s->ins, link) {
      if (i->kind == S2_INS_LABEL)
         continue;
      if (i->kind == S2_INS_ALU && i->in.opc == SGX2_ISA_OPC_SMP && i->in.dim == S2_SMP_DIM_3D &&
          at % 2) {
         struct s2_ins *n = s2_add(s, SGX2_ISA_OPC_NOP);
         n->in.nosched = true;
         list_del(&n->link);
         list_addtail(&n->link, &i->link);
         at++;
      }
      at += kill && i->feedback ? 2 : 1;
   }
}

static int
s2_finish(struct s2_ctx *s, struct sgx_shader *out)
{
   struct sgx_ctx *c = s->c;
   unsigned *label_at = rzalloc_array(c, unsigned, MAX2(s->n_labels, 1));
   struct util_dynarray code, blocks;
   util_dynarray_init(&code, c);
   util_dynarray_init(&blocks, NULL);
   bool frag = c->stage == MESA_SHADER_FRAGMENT;

   if (frag && s->n_samples && !s2_sample_layout(s))
      return -1;
   if (frag && s->tile_mask) {
      /* the mask's pa and the blended color's, past the others */
      s->tile_mask->dst.n = s2_pixel_pa_regs(s);
      s->kill_pa = s->tile_mask->dst.n + 1;
   } else if (frag && s->late_discard && !s->writes_depth) {
      s2_late_kill_keep_color(s);
   }
   if (frag && s->depth_ins) {
      /* the depth's pa, past every other and past the color's pa0, which the color is packed
       * to over a dead input (s2_emit_depth) */
      s->depth_pa = (int)MAX2(s2_pixel_pa_regs(s), S2_BLEND_COLOR_PA + 1);
      s->depth_ins->dst.n = (unsigned)s->depth_pa;
   }
   s2_movi_gaps(s);

   /*
    * A pixel program starts with fa440700 (the plan's "Forms the backend
    * needs": program start) and ends on its output instruction: the move to
    * o0 carries h18, or the blend epilogue's last sop2 does. A vertex program
    * is its body alone: the driver puts phas.i (wait 7) before it and the
    * vertex emit, `emit.t1 r0, #0, #0 [end f12 f3_20]`, after it, as for the
    * compiler's own vertex programs (usse2-isa.md "The end of a vertex
    * program"; sgx2.xml has no form for that emit yet). Branch targets are
    * relative, so the words around it move nothing.
    */
   /* a discard: two phases around the kill (s2_kill_sa above) */
   bool kill = frag && s->discards;
   int kill_sa = -1;
   unsigned phase1 = 0;

   if (kill) {
      const struct s2_ins *fb = NULL;
      list_for_each_entry (struct s2_ins, i, &s->ins, link)
         if (i->feedback)
            fb = i;
      const char *why = fb ? s2_kill_crossing(s, fb) : "it has no feedback point";
      if (!why && (kill_sa = s2_kill_sa(s)) < 0)
         why = "no two sa registers are left for the kill's test words";
      if (why) {
         c->kill_split_failed = true;
         sgx_fail(c, "USSE2: discard: not split into two phases: %s", why);
         return -1;
      }
   }
   if (frag) {
      /* (a discard's phas.i, written once phase 1's place and the temporaries are known) */
      struct sgx2_isa_instr start = {.opc = SGX2_ISA_OPC_FA440700};
      util_dynarray_append_typed(&code, uint64_t,
                                 sgx2_isa_encode(&start, S2_ISA(s)));
   }

   if (sgx_so(c, SGX_SO_LIT_REUSE_FLAG))
      s2_so_lit_reuse(s);
   if (frag && (sgx_so(c, SGX_SO_COORD_PROP_FLAG) || sgx_so(c, SGX_SO_COORD_PROP_X_FLAG) ||
                sgx_so(c, SGX_SO_COORD_PROP_CUBE_FLAG)))
      s2_so_coord_prop(s);
   if (frag && sgx_so(c, SGX_SO_COPY_FOLD_FLAG))
      s2_so_copy_fold(s);
   if (frag && sgx_so(c, SGX_SO_PACK_END_FLAG))
      s2_so_pack_end(s);
   if (frag)
      s2_dep_color_pa(s);
   if (frag && sgx_so(c, SGX_SO_COORD_PROP_CUBE_FLAG))
      s2_place_even(s, util_dynarray_num_elements(&code, uint64_t), kill);
   if (frag && c->opts->cube_smp_even)
      s2_cube_smp_even(s, util_dynarray_num_elements(&code, uint64_t), kill);
   /* where each label lands (the kill is a word before the feedback nop) */
   unsigned at = util_dynarray_num_elements(&code, uint64_t);
   list_for_each_entry (struct s2_ins, i, &s->ins, link) {
      if (i->kind == S2_INS_LABEL)
         label_at[i->label] = at;
      else
         at += kill && i->feedback ? 2 : 1;
   }

   /* the move to o0 ends a non-blended pixel program: h18 on that word (a discarding program
    * ends on its closing phas.i instead) */
   if (frag && !c->opts->blend.enable && s->color_out && !kill)
      s->color_out->in.end_guess = true;

   uint32_t unlisted_bases = 0;

   out->n_tex_base = 0;
   out->tex_base_units = 0;
   int run = -1;
   list_for_each_entry (struct s2_ins, i, &s->ins, link) {
      unsigned here = util_dynarray_num_elements(&code, uint64_t);
      if (i->kind != S2_INS_ALU)
         run = -1;
      switch (i->kind) {
      case S2_INS_LABEL:
         s2_block(&blocks, SGX_BLOCK_LABEL, i->label, here, 0);
         break;
      case S2_INS_BR:
         i->in.target = (int)label_at[i->label] - (int)here;
         s2_block(&blocks, SGX_BLOCK_BRANCH, i->label, here, 1);
         util_dynarray_append_typed(&code, uint64_t, s2_encode(s, i));
         out->n_flow++;
         break;
      default:
         if (i->feedback) {
            /* the kill ends phase 0; the nop after it never runs; phase 1 follows */
            run = -1;
            if (kill) {
               util_dynarray_append_typed(&code, uint64_t,
                                          s->depth_ins ? s2_depthf_word(s, kill_sa)
                                                       : s2_atst8_word(S2_ISA(s), kill_sa));
               out->n_alu++;
            }
            s2_block(&blocks, SGX_BLOCK_FEEDBACK, 0, util_dynarray_num_elements(&code, uint64_t), 1);
            util_dynarray_append_typed(&code, uint64_t, s2_encode(s, i));
            out->n_alu++;
            phase1 = util_dynarray_num_elements(&code, uint64_t);
            break;
         }
         if (run < 0) {
            run = util_dynarray_num_elements(&blocks, struct sgx_block);
            s2_block(&blocks, SGX_BLOCK_CODE, 0, here, 0);
         }
         util_dynarray_element(&blocks, struct sgx_block, run)->n++;
         if (i->tex_base) {
            const uint8_t unit = i->tex_base - 1;

            if (out->n_tex_base < SGX_TEX_BASES_MAX)
               out->tex_base[out->n_tex_base++] = (struct sgx_tex_base){.word = here, .unit = unit};
            else
               unlisted_bases |= BIT(unit);
            out->tex_base_units |= BIT(unit);
         }
         util_dynarray_append_typed(&code, uint64_t, s2_encode(s, i));
         /* (a dependent read's smp counts as a sample in s2_cost) */
         if (i->in.opc == SGX2_ISA_OPC_SMP)
            out->n_tex++;
         else
            out->n_alu++;
         break;
      }
   }

   out->tex_base_units &= ~unlisted_bases;

   /* The blend epilogue ends the program when blending is on. Otherwise the
    * move to o0 ends it (h18 on the output instruction); a program with no
    * color output keeps nop [end]. */
   if (frag) {
      if (c->opts->blend.enable) {
         if (!s2_emit_blend(s, &code))
            return -1;
      } else if (kill) {
         util_dynarray_append_typed(&code, uint64_t, s2_phas_word(S2_ISA(s), 0, 0, S2_KILL_END_WAIT, true));
      } else if (!s->color_out) {
         struct sgx2_isa_instr end = {.opc = SGX2_ISA_OPC_NOP, .end_guess = true};
         util_dynarray_append_typed(&code, uint64_t,
                                    sgx2_isa_encode(&end, S2_ISA(s)));
      }
   }
   /* phase 0's header: phase 1's index (relocated at upload) and the temporaries, which are
    * the task's own (the stock program's header and DOUTU have the same count) */
   if (kill) {
      unsigned temps = MAX2(s->n_temps, ALIGN_POT(s->r_used, S2_LANES));

      if (phase1 > SGX2_ISA_PHAS_PC_MAX ||
          DIV_ROUND_UP(temps, SGX2_ISA_PHAS_TEMPS_PER_UNIT) > SGX2_ISA_PHAS_TEMPS4_MAX) {
         sgx_fail(c, "USSE2: discard: phase 1 at %u or %u temporaries past phas.i's fields",
                  phase1, temps);
         return -1;
      }
      *util_dynarray_element(&code, uint64_t, 0) = s2_phas_word(S2_ISA(s), phase1, temps, S2_KILL_PHASE0_WAIT, false);
      out->phase1 = phase1;
      out->kill_sa = kill_sa;
   }

   out->n_code = util_dynarray_num_elements(&code, uint64_t);
   out->code = malloc(MAX2(out->n_code, 1) * sizeof(uint64_t));
   memcpy(out->code, code.data, out->n_code * sizeof(uint64_t));
   out->n_blocks = util_dynarray_num_elements(&blocks, struct sgx_block);
   out->blocks = malloc(MAX2(out->n_blocks, 1) * sizeof(struct sgx_block));
   memcpy(out->blocks, blocks.data, out->n_blocks * sizeof(struct sgx_block));
   util_dynarray_fini(&blocks);

   /* every register an instruction names, not only the ones the allocator placed (the state quad
    * a limm writes, the whole width of a vector), so the task's window covers what it uses */
   out->n_temps = MAX2(s->n_temps, ALIGN_POT(s->r_used, S2_LANES));
   out->n_temps_used = s->r_used;
   out->n_four_lane_words = 0;
   list_for_each_entry (struct s2_ins, i, &s->ins, link)
      out->n_four_lane_words += i->kind == S2_INS_ALU && i->dst.file == S2_I &&
                                (i->in.opc == SGX2_ISA_OPC_FADD || i->in.opc == SGX2_ISA_OPC_FSUB ||
                                 i->in.opc == SGX2_ISA_OPC_FMUL || i->in.opc == SGX2_ISA_OPC_FMIN ||
                                 i->in.opc == SGX2_ISA_OPC_FMAX);
   out->discards = s->discards;
   out->writes_depth = s->depth_ins != NULL;
   out->depth_pa = s->depth_ins ? (unsigned)s->depth_pa : 0;
   out->spill_dwords = s->n_spill_slots * S2_SPILL_SLOT_DWORDS;
   out->spill_sa = s->n_spill_slots ? s->spill_sa : 0;
   out->spill_slot_bytes = s->n_spill_slots ? s->spill_slot_bytes : 0;
   out->spill_form[0] = 0;
   out->uniform_dwords_read = s->uniform_dwords_read;
   out->uniform_folded = s->uniform_folded || s->c->so_folded;

   /* the constant table: one f32 record per uniform component read, its
    * slot counted from the SA base (sgx544-a31.md "The constant/uniform
    * table") */
   out->sa_base = c->sa_base;
   out->sa_slots = 0;
   out->n_consts = 0;
   for (unsigned k = 0; k < SGX_MAX_CONST_K; k++) {
      if (!s->sa_of_k[k])
         continue;
      unsigned slot = s->sa_of_k[k] - 1 - c->sa_base;
      out->consts[out->n_consts++] = (struct sgx_const_map){
         .k = k,
         .slot = slot,
         .fmt = S2_CONST_FMT_VAL_F32,
      };
      out->sa_slots = MAX2(out->sa_slots, slot + 1);
   }
   /* sec_sa: the hoisted values and the literals are the draw's secondary's, not the table's */
   out->n_sec_sa = 0;
   out->n_hoist = 0;
   if (c->sec_sa) {
      for (unsigned j = 0; j < c->n_hoist_sa; j++) {
         out->sec_sa_reg[out->n_sec_sa] = c->hoist_reg[j];
         out->sec_sa[out->n_sec_sa] = c->hoist_val[j];
         out->sec_sa_node[out->n_sec_sa++] = c->hoist_node[j];
      }
      for (unsigned j = 0; j < s->n_lits && out->n_sec_sa < SGX_SEC_SA_WIDE_MAX; j++) {
         out->sec_sa_reg[out->n_sec_sa] = s->lit_reg[j];
         out->sec_sa[out->n_sec_sa] = s->lit_bits[j];
         out->sec_sa_node[out->n_sec_sa++] = -1;
      }
      out->n_hoist = c->n_hoist;
      memcpy(out->hoist, c->hoist, c->n_hoist * sizeof(c->hoist[0]));
   }
   for (unsigned j = 0; j < s->n_lits && !c->sec_sa; j++) {
      unsigned slot = s->lit_reg[j] - c->sa_base;
      out->consts[out->n_consts++] = (struct sgx_const_map){
         .k = S2_CONST_K_VAL_LITERAL,
         .slot = slot,
         .fmt = S2_CONST_FMT_VAL_LITERAL,
         .value = s->lit_bits[j],
      };
      out->sa_slots = MAX2(out->sa_slots, slot + 1);
   }
   if (out->spill_sa)
      out->sa_slots = MAX2(out->sa_slots, out->spill_sa - c->sa_base + 1);

   if (!frag) {
      /* the input mask is the pa registers read, the PA count the last of
       * them plus one (usse2-isa.md "How the attributes arrive") */
      memcpy(out->in_mask, s->pa_read, sizeof(out->in_mask));
      out->n_pa = 0;
      for (unsigned n = 0; n < S2_PA_MASK_WORDS * S2_PA_MASK_WORD_BITS; n++)
         if (s->pa_read[n / S2_PA_MASK_WORD_BITS] & BIT(n % S2_PA_MASK_WORD_BITS))
            out->n_pa = n + 1;
      for (unsigned k = 0; k < SGX_MAX_SETS; k++)
         out->set_comps[k] = c->vary->set_comps[k];
      out->point_size = c->vary->point_size;
      out->n_out_regs = c->n_out_regs;
      /* (the units its reads take: the driver's key holds their texture words) */
      out->dep_tex_read = s->dep_units;
      out->late_pa = s->late_pa;
      out->tex_own_units = s->dep_own_units;
      return s2_dump(s, out);
   }

   if (s->n_samples) {
      /* the PDS samples, and iterates only the varying beside the sample, if any; the program is
       * the color's instructions alone for a plain color from a texel */
      bool mixed = s->color_regs != 0;
      unsigned mode = s->samples[0].mode;
      unsigned regs = mode == S2_SMP_F32 ? SGX_TEXEL_F32_REGS
                      : s->texel_f16 || mode == S2_SMP_F16 ? SGX_TEXEL_F16_REGS : 1;

      /* a plain color from a texel is the color's instructions alone: its move to o0, or with
       * blending none (the texel is in pa0, where the blend epilogue reads the color), and with
       * its alpha byte set the or, after the mask's limm unless the mask is a literal the draw's
       * secondary writes to sa (sec_sa). Nothing comes before them */
      if (!s->texel_f16 && !s->texel_u8 && !mixed &&
          (s->texel_color < 0 || s->ins_before_color != 0)) {
         sgx_fail(c, "USSE2: a sample's texel is the color as it is, or read as numbers");
         return -1;
      }
      if (s->texel_f16 && s->n_samples > 1 && !(s->pds_tex2 && mode == S2_SMP_F32)) {
         sgx_fail(c, "USSE2: arithmetic on a texel beside another sample (the second sample's "
                     "F16 return words are not known)");
         return -1;
      }
      unsigned first = mixed ? 1 : 0;

      if (s->pds_tex) {
         /* a merged sample: the other iterations in list order, then the sample (its DOUTI
          * merged into the last one's), with the dependent reads' words beside them */
         first = 0;
         for (unsigned k = 0; k < c->n_iters; k++) {
            const struct sgx_iter *it = &c->iters[k];

            if (s2_pds_coord(s, k))
               continue;
            out->iters[first++] = (struct sgx_iter_info){
               .set = it->set, .comps = it->comps, .pa = s->pds_iter_pa[k], .regs = it->comps,
            };
         }
         out->dep_tex_read = s->dep_units;
      out->late_pa = s->late_pa;
         out->tex_own_units = s->dep_own_units;
         out->dep_hw_clamp = s->c->dep_hw_clamp;
         out->dep_sa_base = s->dep_sa_base;
         out->n_dep_sa = s->n_dep_sa;
         memcpy(out->dep_sa, s->dep_sa, sizeof(out->dep_sa));
         memcpy(out->dep_read_unit, s->dep_read_unit, sizeof(s->dep_read_unit));
      } else if (mixed) {
         const struct sgx_iter *it = &c->iters[s->mixed_iter];

         out->iters[0] = (struct sgx_iter_info){
            .set = it->set, .comps = it->comps, .pa = 0, .regs = s->color_regs, .f16 = it->f16,
         };
      }

      out->n_pa = s2_pixel_pa_regs(s);
      out->n_iters = first + s->n_samples;
      for (unsigned k = 0; k < s->n_samples; k++)
         out->iters[first + k] = (struct sgx_iter_info){
            .set = s->samples[k].set,
            .comps = s->samples[k].cube ? 3 : 2,
            .pa = s->color_regs + regs * k,
            .regs = regs, /* the texel: packed U8, F16 pairs, or F32 */
            .sample = 1,
            .sampler = s->samples[k].unit,
            .cube = s->samples[k].cube,
         };
      return s2_dump(s, out);
   }
   out->n_pa = s2_pixel_pa_regs(s);
   out->dep_tex_read = s->dep_units;
      out->late_pa = s->late_pa;
   out->tex_own_units = s->dep_own_units;
   out->dep_hw_clamp = s->c->dep_hw_clamp;
   out->dep_sa_base = s->dep_sa_base;
   out->n_dep_sa = s->n_dep_sa;
   memcpy(out->dep_sa, s->dep_sa, sizeof(out->dep_sa));
   memcpy(out->dep_read_unit, s->dep_read_unit, sizeof(s->dep_read_unit));
   out->n_iters = c->n_iters;
   for (unsigned k = 0; k < c->n_iters; k++) {
      const struct sgx_iter *it = &c->iters[k];
      out->iters[k] = (struct sgx_iter_info){
         .set = it->set,
         .comps = it->comps,
         .pa = it->pa,
         .regs = it->comps, /* f32: one register per component */
         .flat = it->flat,
      };
   }
   /* a spilling program's padding (s2_spill_padded_pa): the last set iterated again into it,
    * a second DOUTI the program never reads */
   if (s2_spill_pads_pa(s) && out->n_iters < ARRAY_SIZE(out->iters)) {
      const struct sgx_iter *last = &c->iters[c->n_iters - 1];
      unsigned regs = out->n_pa - c->n_pa_inputs;

      out->iters[out->n_iters++] = (struct sgx_iter_info){
         .set = last->set,
         .comps = MIN2(regs, last->comps),
         .pa = c->n_pa_inputs,
         .regs = MIN2(regs, last->comps),
         .flat = last->flat,
      };
   }
   s2_spill_describe(s, out);
   return s2_dump(s, out);
}

/* sgx_shader.spill_form: which spill form the program uses, and its first spill word */
static void
s2_spill_describe(struct s2_ctx *s, struct sgx_shader *out)
{
   const struct sgx_compile_options *o = s->c->opts;
   char first[S2_SPILL_FORM_TEXT_BYTES] = "none found";
   int n;

   if (!s->n_spill_slots)
      return;
   for (unsigned k = 0; k < out->n_code; k++) {
      char text[S2_SPILL_FORM_TEXT_BYTES];

      if (sgx2_disasm_one(out->code[k], S2_ISA(s), text, sizeof(text)) &&
          (!strncmp(text, "st.", 3) || !strncmp(text, "ld.", 3))) {
         snprintf(first, sizeof(first), "%s", text);
         break;
      }
   }
   if (s->spill_local)
      n = snprintf(out->spill_form, sizeof(out->spill_form),
                   "l-mode, S=%u, regions %ux64*S (%u*g45+g17), scratch %u bytes",
                   s->spill_slot_bytes, S2_SPILL_LOCAL_REGIONS(s), S2_PIPES(s),
                   S2_SPILL_LOCAL_SCRATCH_SLOTS(s) * s->spill_slot_bytes);
   else if (s->spill_keyed) {
      n = snprintf(out->spill_form, sizeof(out->spill_form), "a-mode key");
      for (unsigned k = 0; k < o->n_spill_key && n > 0 && (size_t)n < sizeof(out->spill_form); k++)
         n += snprintf(out->spill_form + n, sizeof(out->spill_form) - n, "%sg%u:%u", k ? "," : " ",
                       o->spill_key_g[k], o->spill_key_shift[k]);
      if (n > 0 && (size_t)n < sizeof(out->spill_form))
         n += snprintf(out->spill_form + n, sizeof(out->spill_form) - n, ", %u bytes a key",
                       s->spill_slot_bytes);
   } else
      n = snprintf(out->spill_form, sizeof(out->spill_form), "shared (l-mode, immediate offsets, no key)");
   if (n > 0 && (size_t)n < sizeof(out->spill_form))
      snprintf(out->spill_form + n, sizeof(out->spill_form) - n, "; first spill word: %s", first);
}

static int
s2_dump(struct s2_ctx *s, const struct sgx_shader *out)
{
   if (s->c->opts->verbose) {
      for (unsigned k = 0; k < out->n_code; k++) {
         char text[160];
         sgx2_disasm_one(out->code[k], S2_ISA(s), text, sizeof(text));
         fprintf(stderr, "%04u %08x %08x  %s\n", k, (uint32_t)out->code[k],
                 (uint32_t)(out->code[k] >> 32), text);
      }
   }
   return 0;
}

/* ------------------------------------------------------------------------
 * entry */

/*
 * vec4 chains in the internal registers (iregs): on unless SGX_COMPILER_DEBUG=noiregs, since the
 * tablet ran them (2026-12-18: the o0 probes of every form, and dEQP); opts.iregs and =iregs
 * turn them on over noiregs
 */
static bool
s2_iregs_on(struct sgx_ctx *c)
{
   return c->opts->iregs || sgx_debug(c, SGX_DBG_IREGS) || !sgx_debug(c, SGX_DBG_NO_IREGS);
}

/*
 * SGX_COMPILE_TIMES=1: each compile's time on stderr, the lowering, the selections it made and
 * each of their passes, in microseconds, then the program's words, temporaries, pa, window and
 * a hash of its words. (With selections on worker threads a pass's time is the sum of theirs,
 * the select time the compile's own.)
 */
enum s2_pass {
   S2_PASS_PLAN,
   S2_PASS_EMIT,
   S2_PASS_SCHEDULE,
   S2_PASS_COALESCE,
   S2_PASS_LATE,
   S2_PASS_WAITS,
   S2_PASS_ALLOCATE,
   S2_PASS_FINISH,
   S2_PASS_COUNT,
};
#define S2_NS_PER_US 1000u
#define S2_TIMES_FNV_BASIS 0xcbf29ce484222325ull
#define S2_TIMES_FNV_PRIME 0x100000001b3ull

struct s2_times {
   uint64_t ns[S2_PASS_COUNT];
   unsigned tries;
};

/* the time since *t goes to a pass, and *t moves on */
static void
s2_time(struct s2_times *times, enum s2_pass pass, int64_t *t)
{
   if (!times)
      return;
   const int64_t now = os_time_get_nano();
   times->ns[pass] += now - *t;
   *t = now;
}

static int
s2_compile_try(struct sgx_ctx *c, struct sgx_shader *out, unsigned lean,
               struct s2_times *times, unsigned *matters)
{
   struct s2_ctx s = {.c = c, .lean = lean};
   /* (a draw value the NIR took in, s2_fold_flip_derivatives: in the key as a read one) */
   s.uniform_dwords_read = c->uniform_dwords_baked;
   int64_t t = times ? os_time_get_nano() : 0;
   if (times)
      times->tries++;
   /* (sec_sa: the draw's secondary fills the sa the pair classes read, sgx2_compile_lowered) */
   s.pair_sa = c->opts->pair_sa || sgx_debug(c, SGX_DBG_PAIR_SA) || c->sec_sa;
   s.iregs = s2_iregs_on(c) && !(lean & S2_LEAN_NO_IREGS_FLAG);
   s.iregs_cross = sgx_debug2(c, SGX_DBG2_IREGS_CROSS);
   s.sched_iregs = c->stage == MESA_SHADER_FRAGMENT && !sgx_debug2(c, SGX_DBG2_NO_VEC3_IREGS) &&
                   !sgx_debug2(c, SGX_DBG2_NO_IREG_SCHED);
   s.discard_on = !c->opts->no_discard && !sgx_debug(c, SGX_DBG_NO_DISCARD);
   s.kill_pa = -1;
   s.depth_pa = -1;
   s.texel_color = -1;
   s.texel_f16_color = -1;
   s.dep_color_pa = -1;
   s.dep_color_k_def = -1;
   s.dep_raw_pa = -1;
   memset(s.texel_conv, -1, sizeof(s.texel_conv));
   memset(s.texel_hi, -1, sizeof(s.texel_hi));
   memset(s.texel_run, -1, sizeof(s.texel_run));
   memset(s.dep_conv, -1, sizeof(s.dep_conv));
   memset(s.dep_copy, -1, sizeof(s.dep_copy));
   s.so_coord_vreg = -1;
   memset(s.f16_conv, -1, sizeof(s.f16_conv));
   s.f16_hi = -1;
   s.mixed_iter = -1;

   if (c->stage != MESA_SHADER_FRAGMENT && c->stage != MESA_SHADER_VERTEX) {
      sgx_fail(c, "USSE2: only vertex and pixel programs");
      return -1;
   }
   nir_function_impl *impl = nir_shader_get_entrypoint(c->nir);
   s.vals = rzalloc_array(c, struct s2_val, impl->ssa_alloc + 1);
   s.sa_of_k = rzalloc_array(c, uint16_t, SGX_MAX_CONST_K);
   util_dynarray_init(&s.vregs, c);
   list_inithead(&s.ins);
   s.straight = exec_list_length(&impl->body) == 1;
   if (s.straight) {
      nir_cf_node *node = exec_node_data(nir_cf_node, exec_list_get_head(&impl->body), node);
      s.straight = node->type == nir_cf_node_block;
   }
   nir_foreach_block (blk, impl)
      nir_foreach_instr (instr, blk) {
         if (instr->type == nir_instr_type_tex)
            s.n_tex_instrs++;
         else if (instr->type == nir_instr_type_intrinsic) {
            nir_intrinsic_op op = nir_instr_as_intrinsic(instr)->intrinsic;
            if (op == nir_intrinsic_terminate || op == nir_intrinsic_terminate_if ||
                op == nir_intrinsic_demote || op == nir_intrinsic_demote_if)
               s.n_discards++;
            if (op == nir_intrinsic_store_output && c->stage == MESA_SHADER_FRAGMENT &&
                nir_intrinsic_io_semantics(nir_instr_as_intrinsic(instr)).location ==
                   FRAG_RESULT_DEPTH)
               s.writes_depth = true;
         }
      }

   s.all_dep = c->opts->dep_force || c->opts->tex_float || s2_any_computed_coord(impl) ||
               sgx2_two_reads_in_arithmetic(c, impl) || sgx2_reads_a_cube(c, impl) ||
               sgx2_reads_by_state(impl) ||
               sgx2_sample_beside_varyings(c, impl);
   s.dep_eager = s.n_tex_instrs > S2_DEP_PA_WINDOW_READS ||
                 (c->stage == MESA_SHADER_FRAGMENT && s.n_tex_instrs > 1 && sgx_debug2(c, SGX_DBG2_DEP_WRAP));
   s.dep_pa0_ok = s2_no_input_after_tex(impl);
   s2_plan_pds_merge(&s, impl);
   s2_plan_layouts(&s, impl);
   s2_plan_iregs(&s, impl);
   /* (with no value planned into an internal register, and no word that writes one, the program
    * is the one without them: s2_plan_iregs and s2_ireg_nosched are all that look) */
   bool internal = false;
   for (unsigned k = 0; s.iv_internal && k < impl->ssa_alloc && !internal; k++)
      internal = s.iv_internal[k];
   s2_time(times, S2_PASS_PLAN, &t);
   s2_emit_cf_list(&s, &impl->body);
   if (!c->failed)
      s2_emit_color(&s);
   s2_time(times, S2_PASS_EMIT, &t);
   if (!c->failed)
      s2_schedule(&s);
   s2_time(times, S2_PASS_SCHEDULE, &t);
   if (!c->failed)
      s2_coalesce_copies(&s);
   s2_time(times, S2_PASS_COALESCE, &t);
   if (!c->failed)
      s2_late_again(&s);
   s2_time(times, S2_PASS_LATE, &t);
   if (!c->failed)
      s2_sink_wdf(&s);
   if (!c->failed)
      s2_so_wait_group(&s);
   list_for_each_entry (struct s2_ins, i, &s.ins, link)
      internal |= i->dst.file == S2_I;
   if (internal)
      s.lean_matters |= S2_LEAN_NO_IREGS_FLAG;
   if (!c->failed)
      s2_ireg_nosched(&s);
   if (!c->failed)
      s2_wdf_h11(&s);
   s2_time(times, S2_PASS_WAITS, &t);
   if (!c->failed && (c->opts->vs_probe == SGX_VS_PROBE_STORE ||
                      c->opts->vs_probe == SGX_VS_PROBE_LOAD) &&
       c->stage == MESA_SHADER_VERTEX)
      s2_vs_probe(&s);
   if (!c->failed && c->opts->vs_probe == SGX_VS_PROBE_SLOT && c->stage == MESA_SHADER_VERTEX)
      s2_vs_slot_probe(&s);
   if (!c->failed && c->opts->o1_probe && c->stage == MESA_SHADER_FRAGMENT)
      s2_o1_probe(&s);
   if (!c->failed)
      s2_allocate(&s);
   /* (one that failed says nothing of the others) */
   *matters = c->failed ? ~0u : s.lean_matters;
   s2_time(times, S2_PASS_ALLOCATE, &t);
   if (c->failed)
      return -1;
   const int ret = s2_finish(&s, out);
   s2_time(times, S2_PASS_FINISH, &t);
   return ret;
}

/*
 * What a pixel program costs, as the 2026-12-26 tablet sweeps measured it (sgx544-timing.md,
 * "The window"; the timing run of 2026-12-26, C 2026-12-26). The pixel control word's window (pctl
 * b27-31) sets the speed; the DOUTU word's temporaries count changes nothing. The same program
 * runs at one speed at windows 8 to 48. From 52 to 96 its words cost 1.89 times as much, and
 * each sample (smp) about 10 words more, hits and misses alike: the sampler's latency is no
 * longer hidden. A window that is a multiple of 32 (32, 64, 96) costs about 1.65 times again
 * (1.3-1.6 with samples), which is why the driver never declares 32 or 64 (sgx_frame544_rec.c,
 * s544_window_temps: 36 and 68 instead, the same pctl row) and s2_window_of counts that. Past the
 * step, a long program costs 1.64 times more again; below it the old notes' three times past 128
 * words stays (S2_COST_FAST_LONG_MUL). The units: hundredths of a word at full speed.
 * tools/usc/usse_sim.py cost_occ() is the same model, but for that factor below the step.
 */
#define S2_COST_WORD_UNIT              100u /* a word at full speed */
#define S2_COST_FULL_SPEED_WINDOW_REGS 48u  /* the largest window at full speed (C 2026-12-26) */
#define S2_COST_SLOW_WORD_PERCENT      189u /* a word past it: 1.89 words (C 2026-12-26) */
/* a sample past it: about 10.2 words more (4.0 ms a frame against 0.39 a word, C 2026-12-26) */
#define S2_COST_SLOW_SAMPLE_UNITS      1020u
/* a multiple of 32 registers: 1.65 times (1.70 at 32, 1.63 at 64, 1.64 at 96; C 2026-12-26) */
#define S2_COST_BANK_WINDOW_REGS       32u
#define S2_COST_BANK_PERCENT           165u
/* ASSUMPTION: the long-program threshold past the step is the old notes' 128 words; nothing
 * between 79 and 135 words was run. Its factor, 1.64, is C 2026-12-26 (135 and 143 words) */
#define S2_COST_SLOW_LONG_WORDS        128u
#define S2_COST_SLOW_LONG_PERCENT      164u
/*
 * Below the step, a program past 128 words still counts three times, as in the old notes
 * (2026-12-17). The 2026-12-26 sweeps saw no such cost at windows 8-16 up to 143 words, so the
 * factor itself is in doubt; what it does here is keep the four-lane estimate
 * (S2_COST_FOUR_LANE_EXTRA_WORDS, in doubt as well) from choosing a longer program. Without it
 * the compiler took sgx_regpress544's w at 135 pair words over 104 words with 53 four-lane ones
 * (49.3 against 34.6 ms a frame) and w1n at 146 words over 96 with 67 four-lane ones (51.7
 * against 30.9 ms; tablet runs of 2026-12-26, the occcost run of 2026-12-26 t1)
 */
#define S2_COST_FAST_LONG_WORDS        128u
#define S2_COST_FAST_LONG_MUL          3u
#define S2_COST_PERCENT                100u
/* the driver rounds the window up to fours (SGX544_PCTL_WINDOW_REGS_PER_UNIT), at least the
 * pa pair (SGX544_PIXEL_TASK_PA_REGS), and a window of 32 or 64 up by one four
 * (SGX544_WINDOW_BANK_PAD_REGS); 96, the field's top, stays */
#define S2_COST_WINDOW_ALIGN_REGS      4u
#define S2_COST_BANK_PAD_REGS          4u
#define S2_COST_BANK_PAD_WINDOW_MAX_REGS 64u

/*
 * SGX_COMPILER_DEBUG2=oldwindowcost: the old guessed steps, from the 2026-12-17 sweeps with an
 * older pctl table: a word nine fifths past a window of 36, and with dependent reads past 24
 * (glmark2's desktop blur); a program past 128 words three times. The 2026-12-26 sweeps found no
 * step at 36 or at 24 with today's table.
 */
#define S2_COST_OLD_FAST_WINDOW_REGS     36u
#define S2_COST_OLD_SLOW_NUM             9u /* nine fifths past the fast window */
#define S2_COST_OLD_SLOW_DEN             5u
#define S2_COST_OLD_LONG_WORDS           128u
#define S2_COST_OLD_LONG_MUL             3u
#define S2_COST_OLD_TEX_FAST_WINDOW_REGS 24u
#define S2_COST_OLD_WORD_UNIT            25u /* a word in 1/25 units */
#define S2_COST_OLD_TEX_SLOW_NUM         45u /* nine fifths of a word past that window, 1/25 units */
/* a class 0x01 word over four lanes of an internal register costs about two words: sm_jelly's
 * dependent read at 2048x1536 (2026-12-19) took 48.3 ms of 3D a frame at 19
 * words with its sums over pairs (5 four-lane words fewer) and 55.5 ms at 19 words with five of
 * them four-lane, 1.35 ms more a four-lane word where a word there is 1.2-1.4 ms. Off with
 * SGX_COMPILER_DEBUG2=nofourcost */
#define S2_COST_FOUR_LANE_EXTRA_WORDS 1u

/* a pixel program's window as the driver declares it: its temporaries and its pa (at least the
 * pa pair) in fours, and 32 or 64 one four more (s544_window_temps) */
static unsigned
s2_window_of(const struct sgx_shader *a)
{
   unsigned w = ALIGN_POT(a->n_temps + MAX2(a->n_pa, S2_WINDOW_PA_PAIR_REGS),
                          S2_COST_WINDOW_ALIGN_REGS);

   if (w % S2_COST_BANK_WINDOW_REGS == 0 && w <= S2_COST_BANK_PAD_WINDOW_MAX_REGS)
      w += S2_COST_BANK_PAD_REGS;
   return w;
}

/* the window as the old steps counted it: temporaries and pa in fours */
static unsigned
s2_window_old_of(const struct sgx_shader *a)
{
   return ALIGN_POT(a->n_temps + a->n_pa, S2_COST_WINDOW_ALIGN_REGS);
}

/*
 * Whether a pixel program is made again with fewer registers (the lean selections, and
 * sgx_compile_remat's other program), the cheaper by s2_cost kept: where its words cost more
 * than at full speed (past the step, or at 96, the multiple of 32 the driver can't step over),
 * and, so that no program loses a smaller form the old steps found, wherever the old steps
 * tried again too (past 36, past 24 with dependent reads). Only the choice follows the
 * measured rule; the tries are the old ones and more. SGX_COMPILER_DEBUG2=oldwindowcost: the
 * old steps' tries alone.
 */
static bool
s2_slow_window(uint64_t debug2, const struct sgx_shader *a)
{
   const unsigned w = s2_window_of(a);
   const bool old = s2_window_old_of(a) > (a->dep_tex_read ? S2_COST_OLD_TEX_FAST_WINDOW_REGS
                                                          : S2_COST_OLD_FAST_WINDOW_REGS);

   if (debug2 & SGX_DBG2_OLD_WINDOW_COST)
      return old;
   return old || w > S2_COST_FULL_SPEED_WINDOW_REGS || w % S2_COST_BANK_WINDOW_REGS == 0;
}

static unsigned
s2_cost_old(unsigned words, const struct sgx_shader *a)
{
   unsigned cost = words * S2_COST_OLD_WORD_UNIT;
   if (a->dep_tex_read && s2_window_old_of(a) > S2_COST_OLD_TEX_FAST_WINDOW_REGS)
      cost = words * S2_COST_OLD_TEX_SLOW_NUM;
   if (s2_window_old_of(a) > S2_COST_OLD_FAST_WINDOW_REGS)
      cost = cost * S2_COST_OLD_SLOW_NUM / S2_COST_OLD_SLOW_DEN;
   if (a->n_code > S2_COST_OLD_LONG_WORDS)
      cost *= S2_COST_OLD_LONG_MUL;
   return cost;
}

static unsigned
s2_cost_ex(uint64_t debug2, const struct sgx_shader *a, bool fast_long)
{
   const unsigned words = a->n_code + (debug2 & SGX_DBG2_NO_FOUR_COST ? 0 :
                          a->n_four_lane_words * S2_COST_FOUR_LANE_EXTRA_WORDS);
   if (debug2 & SGX_DBG2_OLD_WINDOW_COST)
      return s2_cost_old(words, a);
   const unsigned w = s2_window_of(a);
   unsigned cost = words * S2_COST_WORD_UNIT;

   if (w > S2_COST_FULL_SPEED_WINDOW_REGS) {
      cost = cost * S2_COST_SLOW_WORD_PERCENT / S2_COST_PERCENT +
             a->n_tex * S2_COST_SLOW_SAMPLE_UNITS;
      if (a->n_code > S2_COST_SLOW_LONG_WORDS)
         cost = cost * S2_COST_SLOW_LONG_PERCENT / S2_COST_PERCENT;
   } else if (fast_long && a->n_code > S2_COST_FAST_LONG_WORDS) {
      cost *= S2_COST_FAST_LONG_MUL;
   }
   if (w % S2_COST_BANK_WINDOW_REGS == 0)
      cost = cost * S2_COST_BANK_PERCENT / S2_COST_PERCENT;
   return cost;
}

static unsigned
s2_cost(uint64_t debug2, const struct sgx_shader *a)
{
   return s2_cost_ex(debug2, a, true);
}

/* whether program a beats b: a pixel program by s2_cost, else in fewer words; then in fewer
 * temporaries */
static bool
s2_better(const struct sgx_ctx *c, const struct sgx_shader *a, const struct sgx_shader *b)
{
   unsigned ca = c->stage == MESA_SHADER_FRAGMENT ? s2_cost(c->debug2, a) : a->n_code;
   unsigned cb = c->stage == MESA_SHADER_FRAGMENT ? s2_cost(c->debug2, b) : b->n_code;
   if (ca != cb)
      return ca < cb;
   return a->n_temps < b->n_temps;
}

bool
sgx2_past_fast_window(uint64_t debug2, const struct sgx_shader *a)
{
   return s2_slow_window(debug2, a);
}

/* selfold's choice (usse1_compile): s2_cost without the three times below the step past 128
 * words (S2_COST_FAST_LONG_MUL, in doubt: the folded c3-lp_brk, 157 words at a window of 28,
 * ran 106.8 ms against 142.0 for 103 words at 92 on the S4, superopt10: about 0.93 of a word
 * each, no factor of three). The factor is there to keep the four-lane estimate from choosing a
 * longer program; the fold's words are selects, not four-lane ones */
bool
sgx2_better_fold(uint64_t debug2, const struct sgx_shader *a, const struct sgx_shader *b)
{
   if (a->spill_dwords != b->spill_dwords)
      return a->spill_dwords < b->spill_dwords;
   return s2_cost_ex(debug2, a, false) < s2_cost_ex(debug2, b, false);
}

/* (a spill's cost is not in s2_cost: a program that spills less is the better one) */
bool
sgx2_better(uint64_t debug2, const struct sgx_shader *a, const struct sgx_shader *b)
{
   if (a->spill_dwords != b->spill_dwords)
      return a->spill_dwords < b->spill_dwords;
   return s2_cost(debug2, a) < s2_cost(debug2, b);
}

/* the sa register a spilling program's scratch base takes (sec_sa keeps one for it) */
#define S2_SPILL_SA_WORDS 1u
/* salit's wide secondary: the dependent read state it runs beside (all of it: the hangs of superopt4
 * were secondaries past their PDS data limit, SGX_SEC_SA_WIDE_MAX) */
#define S2_SA_LIT_WIDE_DEP_REGS_MAX SGX_DEP_SA_NARROW

/* sec_sa: the dependent reads' state quads a program may take, at most: one for each texture unit
 * its reads name, but a read the PDS samples (pds_sample_merge) */
static unsigned
s2_dep_quads_bound(struct sgx_ctx *c, nir_function_impl *impl)
{
   if (!c->opts->dep_state_sa)
      return 0;
   struct sgx2_pds_merge m = {0};
   nir_tex_instr *pick = sgx2_pds_merge_pick(c, impl, &m);
   BITSET_DECLARE(units, SGX_DEP_TEX_UNITS) = {0};
   unsigned others = 0;

   nir_foreach_block (blk, impl) {
      nir_foreach_instr (instr, blk) {
         if (instr->type != nir_instr_type_tex || nir_instr_as_tex(instr) == pick)
            continue;
         unsigned u = nir_instr_as_tex(instr)->texture_index;

         if (u < SGX_DEP_TEX_UNITS)
            BITSET_SET(units, u);
         else
            others++;
      }
   }
   return MIN2(__bitset_count(units, BITSET_WORDS(SGX_DEP_TEX_UNITS)) + others,
               s2_dep_quads_max(c));
}

bool
sgx2_any_discard(nir_function_impl *impl)
{
   nir_foreach_block (blk, impl) {
      nir_foreach_instr (instr, blk) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_op op = nir_instr_as_intrinsic(instr)->intrinsic;

         if (op == nir_intrinsic_terminate || op == nir_intrinsic_terminate_if ||
             op == nir_intrinsic_demote || op == nir_intrinsic_demote_if)
            return true;
      }
   }
   return false;
}

/* the y-flip factor a dFdy may be multiplied by: +1 or -1 exactly */
#define S2_FLIP_POS_BITS S2_F32_ONE_BITS
#define S2_FLIP_NEG_BITS (S2_F32_ONE_BITS | S2_F32_SIGN_FLAG)

/* the uniform component src's channel ch reads, if it is a plain uniform load's (-1 if not) */
static int
s2_flip_uniform_k(const struct sgx_ctx *c, nir_alu_src *src, unsigned ch)
{
   nir_instr *p = nir_def_instr(src->src.ssa);

   if (p->type != nir_instr_type_intrinsic)
      return -1;
   nir_intrinsic_instr *in = nir_instr_as_intrinsic(p);

   if (in->intrinsic != nir_intrinsic_load_uniform || in->def.bit_size != 32 ||
       !nir_src_is_const(in->src[0]))
      return -1;
   /* (as the uniform's own selection: the offset may be a float) */
   uint32_t off = nir_src_as_uint(in->src[0]);
   if (off >= S2_UNIFORM_FLOAT_OFFSET_MIN)
      off = (uint32_t)uif(off);
   unsigned k = nir_intrinsic_base(in) + off + src->swizzle[ch];

   return k < c->opts->uniform_dwords ? (int)k : -1;
}

static bool
s2_is_derivative(const nir_intrinsic_instr *in)
{
   switch (in->intrinsic) {
   case nir_intrinsic_ddx:
   case nir_intrinsic_ddx_fine:
   case nir_intrinsic_ddx_coarse:
   case nir_intrinsic_ddy:
   case nir_intrinsic_ddy_fine:
   case nir_intrinsic_ddy_coarse:
      return true;
   default:
      return false;
   }
}

/* x, n channels read whole, is the operand of a derivative other than not_d */
static bool
s2_flip_x_shared(const nir_alu_src *x, unsigned n, const nir_intrinsic_instr *not_d)
{
   if (x->src.ssa->num_components != n)
      return false;
   for (unsigned ch = 0; ch < n; ch++)
      if (x->swizzle[ch] != ch)
         return false;
   nir_foreach_use (src, x->src.ssa) {
      nir_instr *u = nir_src_use_instr(src);

      if (u != &not_d->instr && u->type == nir_instr_type_intrinsic &&
          s2_is_derivative(nir_instr_as_intrinsic(u)))
         return true;
   }
   return false;
}

/*
 * A derivative of x times a uniform whose draw value is exactly 1.0 or -1.0 is the derivative of x,
 * or its negation: GL's dFdy is st's ddy(p * the target's y direction) (nir_lower_wpos_ytransform),
 * which multiplied every dFdy's operand in the program, two words for a vec3, and kept it from
 * sharing its dFdx's copy of p (so only where p has another derivative). An fneg is a source
 * modifier wherever its users can take one.
 * Exact: a difference of negated values is the negated difference. Only a compile for the draw's
 * values (uniform_immediates with uniform_values); the component goes in the program's key
 * (uniform_dwords_baked), and its two values are special constants, so a target of the other
 * direction makes its own program.
 */
static bool
s2_fold_flip_derivatives(struct sgx_ctx *c)
{
   const struct sgx_compile_options *o = c->opts;
   bool progress = false;

   if (c->stage != MESA_SHADER_FRAGMENT || !o->uniform_immediates || !o->uniform_values)
      return false;
   nir_function_impl *impl = nir_shader_get_entrypoint(c->nir);
   nir_builder b = nir_builder_create(impl);

   nir_foreach_block (blk, impl) {
      nir_foreach_instr_safe (instr, blk) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *d = nir_instr_as_intrinsic(instr);

         if (!s2_is_derivative(d))
            continue;
         nir_instr *p = nir_def_instr(d->src[0].ssa);

         if (p->type != nir_instr_type_alu || nir_instr_as_alu(p)->op != nir_op_fmul)
            continue;
         nir_alu_instr *mul = nir_instr_as_alu(p);
         const unsigned n = mul->def.num_components;

         for (unsigned j = 0; j < nir_op_infos[nir_op_fmul].num_inputs; j++) {
            nir_alu_src *u = &mul->src[j], *x = &mul->src[!j];
            uint32_t bits = 0;
            int k_max = -1;
            bool flip = true;

            for (unsigned ch = 0; flip && ch < n; ch++) {
               const int k = s2_flip_uniform_k(c, u, ch);
               const uint32_t v = k >= 0 ? o->uniform_values[k] : 0;

               flip = k >= 0 && (v == S2_FLIP_POS_BITS || v == S2_FLIP_NEG_BITS) &&
                      (!ch || v == bits);
               bits = v;
               k_max = MAX2(k_max, k);
            }
            /* (only where x itself, whole, has another derivative, which then shares its copy:
             * the multiply alone is as cheap as the copy a derivative of x would make, which
             * takes a word a lane, where the multiply takes one a pair) */
            if (!flip || !s2_flip_x_shared(x, n, d))
               continue;
            b.cursor = nir_before_instr(&d->instr);
            nir_src_rewrite(&d->src[0], nir_mov_alu(&b, *x, n));
            /* the negation for every user but an fabs, which needs none (and an fabs of an fneg
             * would reach the backend as -|x|: the legacy modifiers apply the abs first) */
            if (bits == S2_FLIP_NEG_BITS) {
               b.cursor = nir_after_instr(&d->instr);
               nir_def *neg = nir_fneg(&b, &d->def);

               nir_foreach_use_including_if_safe (src, &d->def) {
                  nir_instr *u = nir_src_is_if(src) ? NULL : nir_src_use_instr(src);

                  if (u == nir_def_instr(neg) ||
                      (u && u->type == nir_instr_type_alu && nir_instr_as_alu(u)->op == nir_op_fabs))
                     continue;
                  nir_src_rewrite(src, neg);
               }
            }
            c->uniform_dwords_baked = MAX2(c->uniform_dwords_baked, (unsigned)k_max + 1);
            progress = true;
            break;
         }
      }
   }
   if (progress) {
      nir_progress(true, impl, nir_metadata_control_flow);
      nir_opt_copy_prop(c->nir);
      nir_opt_dce(c->nir);
   }
   return progress;
}

/*
 * sec_sa: the sa values a pixel program has of its own, which the draw's secondary writes besides
 * the dependent reads' words (room kept for those, a discard's kill words and a spill base): the
 * hoisted uniform expressions first (sgx2_hoist_uniforms), then the literals the pair classes read
 * from bank 3 (s2_lit), from the sa after the dependent reads' quads.
 */
static void
s2_plan_sec_sa(struct sgx_ctx *c)
{
   const struct sgx_compile_options *o = c->opts;

   if (c->stage != MESA_SHADER_FRAGMENT || !o->sec_sa || !o->uniform_immediates ||
       sgx_debug(c, SGX_DBG_NO_SEC_SA))
      return;
   nir_function_impl *impl = nir_shader_get_entrypoint(c->nir);
   unsigned dep = S2_DEP_TEX_STATE_REGS * s2_dep_quads_bound(c, impl);
   unsigned reserve = dep + (sgx2_any_discard(impl) ? S2_KILL_SA_WORDS : 0) +
                      (o->spill ? S2_SPILL_SA_WORDS : 0);
   unsigned budget = reserve < SGX_SEC_SA_MAX ? SGX_SEC_SA_MAX - reserve : 0;
   /* SGX_SO_SA_LIT_FLAG: the literals also take what the driver's secondary writes past
    * SGX_SEC_SA_MAX (the hoisted values keep their budget: one more of those saves less than a
    * literal's limm) */
   const unsigned wide = MIN2(o->sec_sa_wide, SGX_SEC_SA_WIDE_MAX);
   const unsigned lit_extra = sgx_so(c, SGX_SO_SA_LIT_FLAG) && wide > SGX_SEC_SA_MAX &&
                                    dep <= S2_SA_LIT_WIDE_DEP_REGS_MAX
                                 ? wide - SGX_SEC_SA_MAX
                                 : 0;

   c->so_folded |= sgx2_so_identity(c);
   c->sec_sa = true;
   c->hoist_sa_base = o->dep_state_sa_base + dep;
   c->n_hoist_sa = 0;
   c->sec_lit_base = c->hoist_sa_base;
   if (o->hoist_uniforms && !sgx_debug(c, SGX_DBG_NO_HOIST) && budget)
      c->n_hoist_sa = sgx2_hoist_uniforms(c, c->hoist_sa_base, budget, &c->sec_lit_base);
   c->sec_lit_narrow = budget - c->n_hoist_sa;
   c->sec_lit_max = c->sec_lit_narrow + lit_extra;
}

/*
 * A large pixel program's selections on worker threads. Each selection is a compile of its own
 * from the same NIR and options, and nearly all of a large program's compile is its schedule: a
 * 2D array filtering program of a thousand words made its four selections one after another,
 * about 1.5 s each on the tablet. The iregs alternative starts beside the first selection, and
 * the lean selections the rules may make start beside each other once those two are in, each
 * with a copy of the context and a log of its own. They are taken in the order and by the rules
 * the selections were made in before: one the rules skip is waited for and dropped. A selection
 * reads the context and the NIR and writes only its log, failed and the flags s2_par_take merges
 * (it never reads them), so the program and its log are the ones made one after another.
 * SGX_COMPILER_DEBUG2=serialtries: one after another.
 */
#define S2_PAR_MIN_NIR_INSTRS 128u /* the iregs selection beside the first from this size */
#define S2_PAR_MIN_WORDS 256u      /* the lean selections beside each other from this size */
#define S2_PAR_TRIES_MAX 5u        /* the iregs alternative and the four lean selections */
/* a worker's stack: the compiling thread's room, not musl's 128 KiB default (address space only
 * until touched) */
#define S2_PAR_STACK_BYTES (8u << 20)
#define S2_PAR_LOG_SLACK_BYTES 4096u /* room past a log taken in, for the next */

struct s2_par_try {
   bool started;
   unsigned lean;
   pthread_t thread;
   struct sgx_ctx *c; /* the selection's own context: the caller's copied, its log empty */
   struct sgx_shader in, out;
   unsigned matters;
   int ret;
   bool timed;
   struct s2_times times;
};

struct s2_par {
   unsigned n;
   struct s2_par_try t[S2_PAR_TRIES_MAX];
};

/* the selections one compile has made, to make none twice */
#define S2_TRIES_MAX 6u
struct s2_tried {
   unsigned n;
   unsigned lean[S2_TRIES_MAX], matters[S2_TRIES_MAX];
   struct s2_par *par; /* the selections started on worker threads, NULL none */
};

static void *
s2_par_run(void *arg)
{
   struct s2_par_try *t = arg;

   t->ret = s2_compile_try(t->c, &t->out, t->lean, t->timed ? &t->times : NULL, &t->matters);
   return NULL;
}

/* whether worker threads may make c's selections */
static bool
s2_par_on(const struct sgx_ctx *c)
{
   return c->stage == MESA_SHADER_FRAGMENT && !sgx_debug2(c, SGX_DBG2_SERIAL_TRIES) &&
          util_get_cpu_caps()->nr_cpus > 1;
}

/* selection lean of in on a worker thread, from c as it is (failed clear) */
static void
s2_par_start(struct sgx_ctx *c, struct s2_par *par, unsigned lean, const struct sgx_shader *in,
             bool timed)
{
   if (par->n >= S2_PAR_TRIES_MAX)
      return;
   struct sgx_ctx *tc = ralloc(NULL, struct sgx_ctx);

   if (!tc)
      return;
   memcpy(tc, c, sizeof(*tc));
   tc->log = NULL;
   tc->log_len = tc->log_cap = 0;
   tc->failed = false;
   struct s2_par_try *t = &par->t[par->n];

   /* (field by field: a compound literal is a 112 KB temporary on the stack) */
   memset(t, 0, sizeof(*t));
   t->lean = lean;
   t->c = tc;
   t->in = *in;
   t->out = *in;
   t->matters = ~0u;
   t->timed = timed;
   pthread_attr_t attr;
   bool made = !pthread_attr_init(&attr);

   if (made) {
      pthread_attr_setstacksize(&attr, S2_PAR_STACK_BYTES);
      made = !pthread_create(&t->thread, &attr, s2_par_run, t);
      pthread_attr_destroy(&attr);
   }
   if (!made) {
      ralloc_free(tc);
      return;
   }
   t->started = true;
   par->n++;
}

/* the selection's program freed, as a dropped selection's is */
static void
s2_par_free_out(struct s2_par_try *t)
{
   if (t->out.code != t->in.code)
      free(t->out.code);
   if (t->out.blocks != t->in.blocks)
      free(t->out.blocks);
   if (t->out.code1 != t->in.code1)
      free(t->out.code1);
   if (t->out.blocks1 != t->in.blocks1)
      free(t->out.blocks1);
}

static void
s2_par_join(struct s2_par_try *t)
{
   if (!t->started)
      return;
   pthread_join(t->thread, NULL);
   t->started = false;
}

/* every selection still on a worker thread waited for and dropped */
static void
s2_par_drop_all(struct s2_par *par)
{
   for (unsigned k = 0; par && k < par->n; k++) {
      struct s2_par_try *t = &par->t[k];

      if (!t->c)
         continue;
      s2_par_join(t);
      s2_par_free_out(t);
      free(t->c->log);
      ralloc_free(t->c);
      t->c = NULL;
   }
}

/* the started selection of lean, if any (and c's failed clear, as it started) */
static struct s2_par_try *
s2_par_find(const struct sgx_ctx *c, struct s2_par *par, unsigned lean)
{
   for (unsigned k = 0; par && k < par->n && !c->failed; k++)
      if (par->t[k].c && par->t[k].lean == lean)
         return &par->t[k];
   return NULL;
}

/* the selection's log appended to c's, as its compile on c would have written it */
static void
s2_par_log(struct sgx_ctx *c, const char *log, size_t len)
{
   if (!len)
      return;
   if (c->log_len + len + 1 > c->log_cap) {
      const size_t cap = MAX2(c->log_cap * 2, c->log_len + len + S2_PAR_LOG_SLACK_BYTES);
      char *grown = realloc(c->log, cap);

      if (!grown)
         return;
      c->log = grown;
      c->log_cap = cap;
   }
   memcpy(c->log + c->log_len, log, len);
   c->log_len += len;
   c->log[c->log_len] = '\0';
}

/* a started selection taken as if made on c now */
static int
s2_par_take(struct sgx_ctx *c, struct s2_par_try *t, struct sgx_shader *out,
            struct s2_times *times, unsigned *matters)
{
   s2_par_join(t);
   struct sgx_ctx *tc = t->c;

   *out = t->out;
   *matters = t->matters;
   s2_par_log(c, tc->log, tc->log_len);
   c->failed = tc->failed;
   c->state_first |= tc->state_first;
   c->pds_merged |= tc->pds_merged;
   c->kill_split_failed |= tc->kill_split_failed;
   if (times && t->timed) {
      for (unsigned p = 0; p < S2_PASS_COUNT; p++)
         times->ns[p] += t->times.ns[p];
      times->tries += t->times.tries;
   }
   free(tc->log);
   ralloc_free(tc);
   t->c = NULL;
   return t->ret;
}

/* whether a selection made gives the program lean would: lean only adds flags to it that would
 * have changed nothing (no reuse of copies at all stands in for a short one) */
static bool
s2_tried_same(const struct sgx_ctx *c, const struct s2_tried *t, unsigned lean)
{
   if (sgx_debug2(c, SGX_DBG2_ALL_TRIES))
      return false;
   for (unsigned k = 0; k < t->n; k++) {
      const unsigned implied = lean & S2_LEAN_NO_REUSE_FLAG ? S2_LEAN_SHORT_REUSE_FLAG : 0;

      if (!(t->lean[k] & ~(lean | implied)) && !(lean & ~t->lean[k] & t->matters[k]))
         return true;
   }
   return false;
}

static int
s2_try(struct sgx_ctx *c, struct sgx_shader *out, unsigned lean, struct s2_times *times,
       struct s2_tried *t)
{
   const unsigned k = t->n++;

   assert(k < S2_TRIES_MAX);
   t->lean[k] = lean;
   t->matters[k] = ~0u;
   struct s2_par_try *p = s2_par_find(c, t->par, lean);

   if (p)
      return s2_par_take(c, p, out, times, &t->matters[k]);
   return s2_compile_try(c, out, lean, times, &t->matters[k]);
}

/* the number of the NIR's instructions, past max not counted on */
static unsigned
s2_nir_instrs_upto(nir_shader *nir, unsigned max)
{
   unsigned n = 0;

   nir_foreach_block (blk, nir_shader_get_entrypoint(nir))
      nir_foreach_instr (instr, blk)
         if (++n >= max)
            return n;
   return n;
}

static int s2_selections_from(struct sgx_ctx *c, struct sgx_shader *out,
                              struct s2_times *times, struct s2_par *par,
                              const struct sgx_shader *in,
                              struct sgx_shader *alt);

/* (a program's copy on the heap: tens of KB, and the app's thread compiling it
 * may have a small stack) */
static struct sgx_shader *
s2_shader_dup(const struct sgx_shader *s)
{
   struct sgx_shader *d = malloc(sizeof(*d));

   if (d)
      *d = *s;
   return d;
}

/*
 * The selections made again from in with what the caller changed in c (salitwindow, wdfsink), the new
 * program kept in out; on a failure the one there was stands, and its log. Whether the new one was kept.
 */
static bool
s2_reselect(struct sgx_ctx *c, struct sgx_shader *out, struct s2_times *times, struct s2_par *par,
            const struct sgx_shader *in, struct sgx_shader *alt)
{
   struct sgx_shader *was = s2_shader_dup(out);
   size_t log_len = c->log ? strlen(c->log) : 0;

   if (!was)
      return false;
   if (par) {
      s2_par_drop_all(par);
      par->n = 0;
   }
   *out = *in;
   int ret = s2_selections_from(c, out, times, par, in, alt);

   if (ret || c->failed) {
      if (!ret) {
         free(out->code);
         free(out->blocks);
      }
      c->failed = false;
      if (c->log) {
         c->log[log_len] = '\0';
         c->log_len = log_len;
      }
      *out = *was;
      free(was);
      return false;
   }
   free(was->code);
   free(was->blocks);
   free(was);
   return true;
}

/*
 * salitwindow's second selection is made for programs of up to this many words. It costs as much
 * as the first; past this length that is seconds on the A31 (glmark2 terrain_noise, 1126 words:
 * 0.8 and 1.7 s more for its two specializations, inside glmark2's timed frames, which made Weston
 * terrain 20% slower and erratic; the recompile run of 2026-12-29), for at most the literals between
 * the narrow and the wide secondary (SGX_SEC_SA_WIDE_MAX - SGX_SEC_SA_MAX). On terrain_noise it
 * only made the program 6 words longer at the same window. The longest program of the corpus and
 * the glmark2/Weston bench is 207 words, so none of them is affected.
 */
#define S2_SA_LIT_WINDOW_MAX_WORDS 512u

static int
s2_compile_selections_on(struct sgx_ctx *c, struct sgx_shader *out, struct s2_times *times,
                         struct s2_par *par)
{
   struct sgx_shader *in = s2_shader_dup(out), *alt = malloc(sizeof(*alt));
   int ret;

   if (!in || !alt) {
      free(in);
      free(alt);
      return -1;
   }
   ret = s2_selections_from(c, out, times, par, in, alt);
   /* SGX_SO_SA_LIT_WINDOW_FLAG: past the full-speed window, the narrow secondary's literals */
   if (!ret && !c->failed && c->stage == MESA_SHADER_FRAGMENT && c->sec_sa &&
       sgx_so(c, SGX_SO_SA_LIT_WINDOW_FLAG) && c->sec_lit_max > c->sec_lit_narrow &&
       out->n_sec_sa > c->n_hoist_sa + c->sec_lit_narrow && out->n_code <= S2_SA_LIT_WINDOW_MAX_WORDS &&
       s2_window_of(out) > S2_COST_FULL_SPEED_WINDOW_REGS) {
      const unsigned lit_max = c->sec_lit_max;

      c->sec_lit_max = c->sec_lit_narrow;
      if (!s2_reselect(c, out, times, par, in, alt))
         c->sec_lit_max = lit_max;
   }
   /* SGX_SO_WDF_SINK_FLAG: past the full-speed window, the reads' waits later */
   if (!ret && !c->failed && c->stage == MESA_SHADER_FRAGMENT && sgx_so(c, SGX_SO_WDF_SINK_FLAG) &&
       !c->wdf_sink && out->dep_tex_read && s2_window_of(out) > S2_COST_FULL_SPEED_WINDOW_REGS) {
      c->wdf_sink = true;
      if (!s2_reselect(c, out, times, par, in, alt))
         c->wdf_sink = false;
   }
   free(in);
   free(alt);
   return ret;
}

static int
s2_selections_from(struct sgx_ctx *c, struct sgx_shader *out,
                   struct s2_times *times, struct s2_par *par,
                   const struct sgx_shader *in, struct sgx_shader *alt)
{
   static const unsigned leans[] = {
      S2_LEAN_SHORT_REUSE_FLAG,
      S2_LEAN_SHORT_REUSE_FLAG | S2_LEAN_NO_SPAN_FLAG,
      S2_LEAN_NO_REUSE_FLAG,
      S2_LEAN_NO_REUSE_FLAG | S2_LEAN_NO_SPAN_FLAG,
   };
   size_t log_len0 = c->log ? strlen(c->log) : 0;

   struct s2_tried tried = {.par = par};
   /* (the iregs alternative beside the first: it reads no instruction numbers, which the first
    * writes) */
   if (par && c->stage == MESA_SHADER_FRAGMENT && s2_iregs_on(c) &&
       !sgx_debug2(c, SGX_DBG2_IREGS_KEEP) && !c->failed &&
       s2_nir_instrs_upto(c->nir, S2_PAR_MIN_NIR_INSTRS) >= S2_PAR_MIN_NIR_INSTRS)
      s2_par_start(c, par, S2_LEAN_NO_IREGS_FLAG, out, times != NULL);
   int ret = s2_try(c, out, 0, times, &tried);
   /* iregs: the program without them too, the better kept */
   if (c->stage == MESA_SHADER_FRAGMENT && s2_iregs_on(c) &&
       !(sgx_debug2(c, SGX_DBG2_IREGS_KEEP) && !ret && !c->failed) &&
       !s2_tried_same(c, &tried, S2_LEAN_NO_IREGS_FLAG)) {
      *alt = *in;
      bool failed = ret || c->failed;
      c->failed = false;
      if (c->log && failed) {
         c->log[log_len0] = '\0';
         c->log_len = log_len0;
      }
      int ret2 = s2_try(c, alt, S2_LEAN_NO_IREGS_FLAG, times, &tried);
      if (!ret2 && !c->failed && (failed || s2_better(c, alt, out))) {
         if (!failed) {
            free(out->code);
            free(out->blocks);
         }
         *out = *alt;
         ret = 0;
      } else {
         free(alt->code);
         free(alt->blocks);
         c->failed = failed;
         if (failed)
            return ret ? ret : -1;
      }
   }
   /* (kept_uses: past the fast window the program that computes the kept values again is made
    * next, which gives registers back too; each selection takes as long as a compile) */
   if (ret || c->stage != MESA_SHADER_FRAGMENT || !s2_slow_window(c->debug2, out) ||
       c->kept_uses || sgx_debug(c, SGX_DBG_NO_LEAN))
      return ret;
   /* the lean selections the rules may make, beside each other (the iregs alternative's thread
    * done first: every selection with iregs reads the instruction numbers, made now once) */
   if (par && !c->failed && out->n_code >= S2_PAR_MIN_WORDS) {
      s2_par_drop_all(par);
      par->n = 0;
      nir_index_instrs(nir_shader_get_entrypoint(c->nir));
      const bool indexed = c->instrs_indexed;

      c->instrs_indexed = true;
      for (unsigned k = 0; k < ARRAY_SIZE(leans); k++)
         if (!s2_tried_same(c, &tried, leans[k]))
            s2_par_start(c, par, leans[k], in, times != NULL);
      c->instrs_indexed = indexed;
   }
   for (unsigned k = 0; k < ARRAY_SIZE(leans); k++) {
      if (s2_tried_same(c, &tried, leans[k]))
         continue;
      *alt = *in;
      size_t log_len = c->log ? strlen(c->log) : 0;
      if (s2_try(c, alt, leans[k], times, &tried) || c->failed) {
         /* the first selection stands, and its log */
         c->failed = false;
         if (c->log) {
            c->log[log_len] = '\0';
            c->log_len = log_len;
         }
         free(alt->code);
         free(alt->blocks);
         continue;
      }
      if (s2_better(c, alt, out)) {
         free(out->code);
         free(out->blocks);
         *out = *alt;
      } else {
         free(alt->code);
         free(alt->blocks);
      }
   }
   return 0;
}

static int
s2_compile_selections(struct sgx_ctx *c, struct sgx_shader *out, struct s2_times *times)
{
   /* (on the heap: a selection's programs a try, hundreds of KB, and the
    * caller's stack may be small) */
   struct s2_par *par = s2_par_on(c) ? calloc(1, sizeof(*par)) : NULL;

   /* the search's bound read once here, before a worker could read it at the same time */
   (void)debug_get_option_sgx_sched_search_words();
   const int ret = s2_compile_selections_on(c, out, times, par);

   if (par)
      s2_par_drop_all(par);
   free(par);
   return ret;
}

/* A discard whose program does not split at its test (phase 1 reads a temporary phase 0 wrote) is
 * selected again with the kill after the color, which crosses in pa. */
static int
s2_compile_kills(struct sgx_ctx *c, struct sgx_shader *out, struct s2_times *times)
{
   s2_fold_flip_derivatives(c);
   s2_plan_sec_sa(c);
   struct sgx_shader *in = s2_shader_dup(out);
   const size_t log_len = c->log ? strlen(c->log) : 0;

   if (!in)
      return -1;
   int ret = s2_compile_selections(c, out, times);

   if (!(ret || c->failed) || !c->kill_split_failed ||
       sgx_debug2(c, SGX_DBG2_NO_LATE_KILL)) {
      free(in);
      return ret;
   }
   if (c->log) {
      c->log[log_len] = '\0';
      c->log_len = log_len;
   }
   *out = *in;
   free(in);
   c->failed = false;
   c->late_kill = true;
   return s2_compile_selections(c, out, times);
}

/* The state words of a read that are not in sa are made at the program's start
 * (SGX_DEP_VARIANT_STATE_FIRST) and so hold a quad each until their smp: a program of many such reads
 * that does not compile is made again with each quad beside its smp. */
static int
s2_compile_tries(struct sgx_ctx *c, struct sgx_shader *out, struct s2_times *times)
{
   struct sgx_shader *in = s2_shader_dup(out);
   const size_t log_len = c->log ? strlen(c->log) : 0;

   if (!in)
      return -1;
   int ret = s2_compile_kills(c, out, times);

   if (!(ret || c->failed) || !c->state_first) {
      free(in);
      return ret;
   }
   char *first = c->log ? strdup(c->log + log_len) : NULL;

   *out = *in;
   free(in);
   c->failed = c->late_kill = c->kill_split_failed = false;
   c->state_late = true;
   if (c->log) {
      c->log[log_len] = '\0';
      c->log_len = log_len;
   }
   ret = s2_compile_kills(c, out, times);
   if ((ret || c->failed) && first) {
      /* (the first try's reason; the buffer only grows) */
      memcpy(c->log + log_len, first, strlen(first) + 1);
      c->log_len = log_len + strlen(first);
   }
   free(first);
   return ret;
}

DEBUG_GET_ONCE_BOOL_OPTION(sgx_compile_times,"SGX_COMPILE_TIMES", false)

int
sgx2_compile_lowered(struct sgx_ctx *c, struct sgx_shader *out)
{
   static const char *const names[S2_PASS_COUNT] = {
      [S2_PASS_PLAN] = "plan",   [S2_PASS_EMIT] = "emit",         [S2_PASS_SCHEDULE] = "schedule",
      [S2_PASS_COALESCE] = "coalesce", [S2_PASS_LATE] = "late",   [S2_PASS_WAITS] = "waits",
      [S2_PASS_ALLOCATE] = "allocate", [S2_PASS_FINISH] = "finish",
   };
   struct s2_times times = {0};

   if (!debug_get_option_sgx_compile_times())
      return s2_compile_tries(c, out, NULL);

   const int64_t start = os_time_get_nano();
   const int ret = s2_compile_tries(c, out, &times);
   char line[256]; /* one write: several threads may compile */
   int n = snprintf(line, sizeof(line), "sgx: compile %s %s: lower %u select %u us, %u tries:",
                    c->stage == MESA_SHADER_FRAGMENT ? "fs" : "vs",
                    c->nir->info.name ? c->nir->info.name : "-",
                    (unsigned)((start - c->start_ns) / S2_NS_PER_US),
                    (unsigned)((os_time_get_nano() - start) / S2_NS_PER_US), times.tries);
   for (unsigned p = 0; p < S2_PASS_COUNT && n < (int)sizeof(line); p++)
      n += snprintf(line + n, sizeof(line) - n, " %s %u", names[p],
                    (unsigned)(times.ns[p] / S2_NS_PER_US));
   /* (and the program's registers, and an FNV-1a hash of its words, to tell programs apart) */
   uint64_t hash = S2_TIMES_FNV_BASIS;

   for (unsigned k = 0; !ret && k < out->n_code; k++) {
      hash ^= out->code[k];
      hash *= S2_TIMES_FNV_PRIME;
   }
   fprintf(stderr, "%s, %u words, temps %u pa %u window %u code %016" PRIx64 "\n", line,
           ret ? 0 : out->n_code, ret ? 0 : out->n_temps, ret ? 0 : out->n_pa,
           ret ? 0 : s2_window_of(out), hash);
   return ret;
}
