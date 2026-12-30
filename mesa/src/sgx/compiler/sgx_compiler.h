/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * SGX545 shader compiler: NIR in, USSE code out, plus what the driver needs
 * to run it (constants, iterations, texture samples, branches). No
 * container format is written here: the caller packages struct sgx_shader.
 *
 * The input/output conventions:
 *  - uniforms: one 32-bit constant per component, constant k of the driver's
 *    constant buffer loaded into sa[base + k] (fragment base 9, vertex 10);
 *  - fragment varyings: iterated by the PDS into pa, F32, one register per
 *    component, in the order of USP list A; a varying's iterator is its
 *    texture coordinate set + 1;
 *  - fragment color: packed BGRA8 in a pa register (USP header 0x66-0x6c);
 *  - vertex attributes: attribute slot k at pa[4k..4k+3];
 *  - vertex outputs: position o0-o3, then the texture coordinate sets in
 *    order, each its size, then the point size.
 * Constant numbers, attribute slots and sampler units are the caller's to
 * choose (sgx_compile_options.layout).
 */
#ifndef SGX_COMPILER_H
#define SGX_COMPILER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "util/u_math.h"

#ifdef __cplusplus
extern "C" {
#endif

struct nir_variable;
struct sgx_core;
struct nir_shader;
struct nir_shader_compiler_options;
struct nir_tex_instr;
struct nir_builder;
struct nir_def;

#define SGX_MAX_SETS 10
/* the sets an SGX544 pixel task iterates (its primary's DOUTIs; the winsys's SGXWS_544_PIXEL_ITERS_MAX) */
#define SGX2_PIXEL_SETS_MAX 8u

enum sgx_layout_kind {
   SGX_LAYOUT_UNIFORM, /* -> first constant number (rows/elements at +4 each) */
   SGX_LAYOUT_ATTRIB,  /* -> attribute slot (pa 4*slot) */
   SGX_LAYOUT_SAMPLER, /* -> texture unit */
};

/* Where the caller wants things. place() is asked for each uniform
 * variable, struct member ("s.f") and constant array element ("a[2]"), each
 * vertex input and each sampler, and returns a number or -1 for the
 * compiler's own: uniforms vec4-aligned in declaration order, attributes in
 * declaration order, samplers in order of first use, each from first_free()
 * on. */
struct sgx_layout {
   int (*place)(void *data, enum sgx_layout_kind kind, const char *name);
   unsigned (*first_free)(void *data, enum sgx_layout_kind kind);
   void *data;
};

#define SGX_MAX_XFB_BUFFERS    4
/* four separate buffers of 32 components each */
#define SGX_MAX_XFB_COMPONENTS 128

/* a texture's state words as the SGX544's smp reads them (T0 to T3) */
#define SGX_DEP_TEX_WORDS 4u
#define SGX_DEP_TEX_BASE_WORD 2u /* T2: the texture's address */
/* the dependent read's variants (sgx_compile_options.dep_variant) */
#define SGX_DEP_VARIANT_STATE_FIRST 0x1u /* the four state limms start the program, the quad living on to the smp */
#define SGX_DEP_VARIANT_PAD         0x2u /* nops after the coordinate copy and after the state limms */
#define SGX_DEP_VARIANT_NOSCHED     0x4u /* nosched on the state limms and the coordinate copy */

/* the texture units a dependent read can name */
#define SGX_DEP_TEX_UNITS 16u
#define SGX_DEP_SA_MAX    20u /* state words in sa: four a read, up to five reads (the fifth with depquad5) */
#define SGX_DEP_SA_NARROW 16u /* the four reads' that fit SGX_SEC_SA_MAX, without depquad5 */
/* the values an SGX544 pixel secondary writes to sa, all kinds together (its DOUTA rows,
 * SGX544_SECONDARY_SA_MAX): dependent-read words, the program's own (sgx_shader.sec_sa), a
 * discard's two kill words and a spill base */
#define SGX_SEC_SA_MAX    16u
/* the same with SGX_SO_SA_LIT_FLAG where the driver's secondary writes more (sec_sa_wide): its
 * PDS data must end before row 24 (SGX544_SECONDARY_SA_MAX: 23 DOUTA rows and the DOUTU row; a
 * DOUTU row at 24 hung the A31 whatever the DOUTAs, superopt5 2026-12-28); arrays of sa values
 * are this size */
#define SGX_SEC_SA_WIDE_MAX 23u
/* the number salit takes when SGX_SEC_SA_WIDE does not say: SGX_SEC_SA_WIDE_MAX (SGX_SEC_SA_MAX until
 * superopt8). Up to SGX_SEC_SA_WIDE_MAX made bump_normals 6% and Weston's y_u_v 12% faster on all
 * three devices; glmark2 terrain's 1% loss (superopt5-7) was the compile of its blended variant
 * inside the timed frames (salitwindow selects such a program twice): with that frame left out of
 * the time terrain is the same to 0.1% on the A31, the S4 and the Fire (superopt8), its program
 * and secondary the narrow ones (salitwindow), with salitreads and salitwindow on by default */
#define SGX_SEC_SA_WIDE_DEFAULT SGX_SEC_SA_WIDE_MAX
/* and the highest sa register such a value may take: a pixel task reads sa0-sa31 of what its
 * secondary wrote (sa16-31 read right, sa17-32 did not: superopt5 2026-12-28) */
#define SGX_SEC_SA_LAST_REG 31u
/* the words of a program that hold a texture's address (sgx_shader.tex_base), the most listed: 16 cube maps
 * read across their seams have 6 each */
#define SGX_TEX_BASES_MAX 128u
struct sgx_tex_base {
   uint32_t word; /* the instruction, a limm: its immediate is the address */
   uint8_t unit;
};
/* a hoisted uniform expression (sgx_shader.hoist): its nodes, and each node's sources */
#define SGX_HOIST_NODES_MAX 64u
#define SGX_HOIST_SRCS_MAX  3u
#define SGX_SPILL_KEY_PARTS_MAX 4u /* special registers a spill slot key is built from */

/* A GL blend factor for the SGX544 pixel epilogue (sgx2_compile.c). */
enum sgx2_blend_factor {
   SGX2_BLEND_FACTOR_ZERO,
   SGX2_BLEND_FACTOR_ONE,
   SGX2_BLEND_FACTOR_SRC_COLOR,
   SGX2_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
   SGX2_BLEND_FACTOR_SRC_ALPHA,
   SGX2_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
   SGX2_BLEND_FACTOR_DST_COLOR,
   SGX2_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
   SGX2_BLEND_FACTOR_DST_ALPHA,
   SGX2_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
   SGX2_BLEND_FACTOR_SRC_ALPHA_SATURATE,
   SGX2_BLEND_FACTOR_CONST_COLOR,
   SGX2_BLEND_FACTOR_ONE_MINUS_CONST_COLOR,
   SGX2_BLEND_FACTOR_CONST_ALPHA,
   SGX2_BLEND_FACTOR_ONE_MINUS_CONST_ALPHA,
   SGX2_BLEND_FACTOR_MAX,
};

/* A GL blend equation for the SGX544 pixel epilogue. */
enum sgx2_blend_func {
   SGX2_BLEND_FUNC_ADD,
   SGX2_BLEND_FUNC_SUBTRACT,
   SGX2_BLEND_FUNC_REVERSE_SUBTRACT,
   SGX2_BLEND_FUNC_MIN,
   SGX2_BLEND_FUNC_MAX,
   SGX2_BLEND_FUNC_COUNT,
};

/* the bytes of the packed color (BGRA8, as sgx2_blend color) a color mask keeps */
#define SGX2_BLEND_KEEP_B_FLAG (1u << 0)
#define SGX2_BLEND_KEEP_G_FLAG (1u << 1)
#define SGX2_BLEND_KEEP_R_FLAG (1u << 2)
#define SGX2_BLEND_KEEP_A_FLAG (1u << 3)

/* The SGX544 pixel program's blend epilogue: an sop2 combining the
 * program's color with the tile's (o0), or sopwm products followed by an
 * sop2 when a factor reads the blend color or an equation needs them.
 * color is the blend color packed BGRA8 (A << 24 | R << 16 | G << 8 | B). */
struct sgx2_blend {
   bool enable;
   uint8_t rgb_func, alpha_func; /* enum sgx2_blend_func */
   uint8_t rgb_src, rgb_dst;     /* enum sgx2_blend_factor */
   uint8_t alpha_src, alpha_dst; /* enum sgx2_blend_factor */
   uint32_t color;
   /* the bytes of the packed color the draw leaves as the tile has them (its color mask):
    * SGX2_BLEND_KEEP_*_FLAG, 0 for none. With no blending the factors are ONE and ZERO. */
   uint8_t keep;
   /* glLogicOp: the op's number (enum pipe_logicop's, not GL's order) +
    * SGX2_LOGICOP_BIAS, the functions, factors and color then unread; 0 for none */
   uint8_t logicop;
};
#define SGX2_LOGICOP_BIAS 1u

#define SGX_VS_PROBE_STORE 1u
#define SGX_VS_PROBE_LOAD  2u
#define SGX_VS_PROBE_EACH  3u /* each vertex its own dword: in NIR (sgx_program.c), nothing for the compiler */
/* each vertex instance stores, in the `l` form, the core register vs_probe_src_va names (ldr) and
 * g21, g22 and g24 (SGX_COMPILER_VS_PROBE_G="a,b,c" names others) to a slot of SGX_VS_PROBE_SLOT_BYTES in
 * the region 4 x g45 + g17 of the scratch at vs_probe_va (regions of SGX_SPILL_LOCAL_REGION_SLOTS
 * slots): what the instances in flight read. A debug probe; its stores carry no skipinv */
#define SGX_VS_PROBE_SLOT  4u
#define SGX_VS_PROBE_SLOT_BYTES 16u
#define SGX_VS_PROBE_SLOT_NO_LDR 0xffffffffu /* vs_probe_src_va: g45 in the ldr's place */
#define SGX_VS_PROBE_VALUE 0x5eed0544u

/* what a USSE2 compile that failed was made again without (sgx_compile, sgx_shader.fallback) */
enum sgx_fallback {
   SGX_FALLBACK_NONE = 0,
   SGX_FALLBACK_NO_MERGE,  /* the merged PDS sample (pds_sample_merge) */
   SGX_FALLBACK_NO_IREGS,  /* and the internal registers (s2_plan_iregs) */
};

/* what a USSE2 program does with a cheap value read more than once (sgx_compile_remat) */
enum sgx_remat {
   SGX_REMAT_NONE = 0, /* keeps it, or has none: no other program was made */
   SGX_REMAT_KEEPS,    /* keeps it: computing it again at each use costs more */
   SGX_REMAT_USES,     /* computes it again at each use: keeping it failed or costs more */
};

/* USSE2 selfold (SGX_SO_SEL_FOLD_FLAG): which of a pixel program's two forms was kept, the one with its
 * select chains as they are or the one with them folded front to back (usse1_compile) */
enum sgx_sel_fold_choice {
   SGX_SEL_FOLD_CHOICE_NONE = 0, /* no folded program was made */
   SGX_SEL_FOLD_CHOICE_PLAIN,    /* both made, the chains as they are kept */
   SGX_SEL_FOLD_CHOICE_FOLDED,   /* both made, the folded one kept */
};

/* what a read of a uniform array in memory may reach past the array's end, whatever its index: an
 * element's stride at most (sgx_nir.c uniform_mem_split) */
#define SGX_UNIFORM_MEM_PAD_BYTES 512u
/* and at a wild index: what is readable from the array's address on, a power of two past every constant a
 * program can name, and the padding more */
#define SGX_UNIFORM_MEM_WINDOW_BYTES 0x4000u
/* USSE2: the most vec4s of a uniform array that is read at a run-time index by a chain of selects over its
 * elements (sgx_nir.c uniform_ladder_instr); a larger one is refused */
#define SGX_UNIFORM_LADDER_SLOTS_MAX 64u

struct sgx_compile_options {
   const struct sgx_layout *layout; /* NULL: the compiler's own numbering */
   /* the core the code is for (sgx_core.h: its instruction set's
    * properties); NULL: the SGX545. The caller leaves f16 off on a core
    * without it. */
   const struct sgx_core *core;
   /* SGX_COMPILER_DEBUG flags (sgx_priv.h enum sgx_debug) added to the environment's: a test
    * turns one change off for one compile */
   uint64_t debug;
   /* SGX_COMPILER_DEBUG2 flags (sgx_priv.h enum sgx_debug2), the same way: the second word, the
    * first's 64 bits being taken */
   uint64_t debug2;
   /* superoptimizer rules (enum sgx_so) off for this compile, whatever SGX_COMPILER_SO says (tests that pin an
    * older form) */
   uint64_t so_off;
   /* code for a USSE2 core (SGX543/544/554), through usse2/sgx2_compile.c
    * and the sgx2 encoder, as for a core whose usse is SGX_USSE2: no F16
    * yet (the caller leaves f16 off), sqrt and saturate lowered as on a
    * core without them, sin/cos by polynomial */
   bool usse2;
   bool verbose;
   /* highp fexp2 near one rebuilt as 1 + x*ln2 (sgx_nir.c lower_near_exp2):
    * four more instructions an exp2, so pow, exp, sinh and tanh pay them
    * too; off unless asked for (SGX_DEBUG=exactexp) */
   bool exact_exp2;
   /* mediump/lowp arithmetic in F16 (NIR from Mesa's precision lowering):
    * F16 iteration, fmad16, F16/C10 uniforms */
   bool f16;
   /* gl_FrontFacing = ((g16 ^ sa[front_sa]) & 1) != 0: g16 bit 0 is the
    * primitive's winding in memory, and the
    * driver loads this SA register with what makes that winding front.
    * 0: constant true */
   unsigned front_sa;
   /* the driver loads constant formats the USP has no list C kind for
    * (sgx_const_map fmt 0x10 / 0x11): a lowp vector's xyz pre-converted
    * to F16 and literal constants, loaded rather than computed per draw */
   bool driver_consts;
   /* (with f16) every float of a fragment program is mediump, texture
    * coordinates excepted: for programs without precision qualifiers whose
    * results only need the framebuffer's precision (st's fixed-function
    * fragment programs); off by default */
   bool fs_mediump;
   /* vertex shader: what the PDS leaves in PA[4 * driver_location] for each
    * attribute (enum sgx_vtx_fmt); 0, f32 x 4, is the default */
   uint8_t vtx_fmt[16];
   /* vertex shader: add the polygon offset's constant term to the position,
    * z += k * w, where k is twice the draw's units * r (the map from NDC to
    * window depth halves it), a float (the driver's lower_poly_offset: the
    * ISP would add the term before the divide by w).  0: none */
   unsigned poly_offset;
   /* vertex shader, a line draw: a window x or y in [0, 0.5] moves to 0.5
    * (lower_line_clamp), the four floats from this constant number the NDC
    * of window 0 and 0.5, x then y (the driver's viewport).  0: none */
   unsigned line_clamp;
   /* fragment shader: bit n set, texture unit n's texels arrive with red and
    * blue swapped (an RGBA8 view sampled as T1 0x0d):
    * byte 0 is blue, 2 red, the color output's order. A texel that is the
    * color as it is then needs no instruction; other reads unpack zyxw */
   uint32_t tex_bgra;
   /* USSE2 fragment programs: the cheap forms of a compositor's colors. A texel with its
    * alpha forced to one is the texel ORed with the alpha byte; arithmetic on the draw's
    * immediates (uniform_immediates) is done here, and a constant color packed here, one limm.
    * The driver sets it unless SGX_CHEAP_COLOR=0 */
   bool cheap_color;
   /* bit n set, texture unit n's texel is one 32-bit value in the first
    * register (a depth texture, R32F, R32UI, R32I), read as (d, 0, 0, 1),
    * an integer 1 for an integer sampler */
   uint32_t tex_f32;
   /* bit n set, texture unit n is a 4 (RGBA32) or 2 (RG32) channel 32-bit
    * texture stored as N R32 planes of its size, channel c in plane c
    * (sgx_lower_tex: one dependent read per plane, sgx_sample_info.plane) */
   uint32_t tex_r32x4, tex_r32x2;
   /* bit n set, texture unit n is an sRGB texture read from its decoded
    * copy: two planes, each a 32-bit word of two unorm16 channels (R | G
    * << 16, then B | A << 16), one dependent read per plane */
   uint32_t tex_srgb16;
   /* of those, the copies of a 16-bit norm texture (R16, RG16, RGBA16 and
    * the snorm ones): n16_one, one plane (R | G << 16; B 0, A 1);
    * n16_snorm, snorm16 halves */
   uint32_t tex_n16_one, tex_n16_snorm;
   /* of those, planes of F16 pairs (RG16F, RGBA16F: no scale) */
   uint32_t tex_f16;
   /* of those, units whose plane reads the PDS may make (non-dependent, a
    * varying as the coordinate): plane 0 from the unit's state, plane 1 from
    * unit + SGX_N16_PLANE1_UNIT's, which the driver fills */
   uint32_t tex_n16_pds;
   /* fragment shader: the driver's PDS samples a non-dependent texture from
    * the coordinate set itself, so a varying only such samples read needs no
    * plain iteration of its own (one PDS sample, no iteration).
    * Off when other code may read that iteration */
   bool pds_samples_alone;
   /* fragment shader: every sample dependent (the program samples), none by
    * the PDS: the driver's DOUTIs would overflow (sgxws.h SGXWS_MAX_DOUTI) */
   bool no_pds_samples;
   /* fragment shader: the driver can have a non-dependent sample return F16
    * (the T3 word's F16-return bits):
    * a texel read at mediump then arrives as F16, two channels per register
    * (sgx_sample_info.f16), and is not unpacked */
   bool f16_samples;
   /* fragment shader with a discard: split it at the visibility feedback.
    * Phase 0 (code)
    * runs for every rasterized fragment and computes only the discard test,
    * ending in the feedback nop; phase 1 (code1) runs for visible pixels
    * only and computes the color from the inputs again. Only PA carries
    * over: both phases share one iteration list and one constant map.
    * Straight-line programs with one discard and a color store; others stay
    * one block (n_code1 = 0) */
   bool split_phases;
   /* with f16_samples: the driver also sets the F16-return T3 bits in a
    * dependent sample's state words (sgx_sample_info.f16), so a mediump
    * texel a dependent smp reads arrives as F16 in two registers (the
    * result format is the state's) */
   bool dep_f16_samples;
   /* GLSL 1.30 and later: 32-bit integers and 0 / ~0 booleans in the
    * integer units. Off: GLSL ES 1.00, whose integers and booleans are
    * computed as floats, as the DDK's compiler does */
   bool native_integers;
   /* with native_integers: an infinity equals itself in a == b of two values (the float compare
    * tests a - b, NaN for inf - inf): the bits compared too. Vulkan's (its precision rules keep
    * IEEE 754's infinities); off, GLSL ES, whose infinities are undefined */
   bool exact_inf_equal;
   /* with native_integers: float -> int32 / uint32 of a value out of range is the nearest end of
    * the range (Vulkan's precision tests take that or C's cast); off, the conversion's bits are
    * whatever its two halves make (GLSL ES leaves it undefined) */
   bool saturate_f2i;
   /* the uniforms' integers and booleans arrive as 32-bit integer words
    * (the screen's native integers): without native_integers the program
    * reads them as floats, so the constant map marks their words (int_word)
    * for the driver to convert */
   bool int_uniform_words;
   /* the constant number whose word the driver loads with uniform block
    * 0's GPU address; block n's is constant ubo_base_k + n (raw 32 bits).
    * 0: the program has no uniform blocks. USSE2: the uniform arrays the driver keeps in memory
    * (sgx_umem.h), each a load_ubo's block with its range, and
    * SGX_UNIFORM_MEM_WINDOW_BYTES + SGX_UNIFORM_MEM_PAD_BYTES readable from its address on */
   unsigned ubo_base_k;
   /* fragment: bit i, output i (FRAG_RESULT_DATA0 + i) arrives as one 32-bit
    * word already packed for its render target's format (the driver's
    * nir_format_pack): it goes to color_pa as it is, with no BGRA8
    * conversion. Only output 0 so far. A load_output of output 0 reads the
    * tile's word in o0, for a blend the driver writes in NIR */
   uint8_t rt_packed;
   /* fragment: output 0's channels 0 and 1 go to color_pa as one word of two
    * F16 (an F16-pair plane, R | G << 16); a load_output of output 0 reads
    * the tile's pair as two F32 */
   bool rt_half;
   /* vertex: transform feedback (docs/GL3.md H4). Each captured output
    * component is st.a.d'd to its buffer at (xfb_k + buffer's constant) +
    * slot * stride + 4 * dword, slot the raw integer the draw leaves in
    * PA[xfb_slot_pa] (each captured vertex its own). The driver's constant
    * holds the buffer's address - 4 (ISA.md: st.a.d #i writes base +
    * 4 * (i + 1)). xfb_n = 0: no capture */
   unsigned xfb_n;
   struct sgx_xfb_out {
      uint16_t at;    /* varying slot * 4 + component */
      uint8_t buffer; /* 0-3 */
      uint8_t dword;  /* in the vertex's record, < 128 */
   } xfb[SGX_MAX_XFB_COMPONENTS];
   uint16_t xfb_stride[SGX_MAX_XFB_BUFFERS]; /* dwords per vertex */
   unsigned xfb_slot_pa, xfb_k;
   /* a USSE2 program with its uniforms as constants (sgx2_compile.c
    * s2_uniform): each component read becomes an immediate, from uniform_values
    * (constant buffer 0's dwords, uniform_dwords of them; a component past them
    * reads 0), so the program is made for those values. Off: the components
    * are SA registers, which the SGX544's draws cannot load yet */
   bool uniform_immediates;
   /* with uniform_immediates: arithmetic on uniform values stays in the program (and a constant
    * color made from them is packed there), not folded into one immediate, so every value is
    * its own literal and the driver can patch new values in (uniform_folded stays false) */
   bool no_uniform_fold;
   /* what an earlier compile of the program chose (sgx_shader.remat), for one with other values:
    * only that program is made, unless it fails. SGX_REMAT_NONE: the compiler chooses */
   enum sgx_remat remat;
   /* and what it chose for selfold (sgx_shader.sel_fold_choice): only that program is made, the
    * folded one compiled at once for SGX_SEL_FOLD_CHOICE_FOLDED: a program compiled again for each
    * draw's values does not pay for the other form's compile every time (sgxv keeps it a stage).
    * SGX_SEL_FOLD_CHOICE_NONE: the compiler chooses */
   enum sgx_sel_fold_choice sel_fold_choice;
   /* selfold (SGX_SO_SEL_FOLD_FLAG) made: the select chains folded front to back. The compiler
    * sets it for the second program it makes of a pixel program past the full-speed window with
    * such a chain (usse1_compile); a caller leaves it false */
   bool sel_fold;
   /* with uniform_immediates: uniform_dwords entries; a nonzero one says that component's value
    * is its own: the program never takes it for another component's or a literal's equal bits
    * (no shared copy or broadcast of them), so which values happen to be equal does not change
    * the program's words, only its literals (the driver's value signatures leave equality out
    * for these). NULL: equal bits are shared */
   const uint8_t *uniform_distinct;
   /* USSE2: a program past its task's register window spills pairs to per-instance
    * scratch memory instead of failing (docs/porting/sgx2-spilling.md). The driver
    * must then load sgx_shader.spill_sa with the scratch base; until it does,
    * leave this off */
   bool spill;
   /* USSE2 spilling is the stock `l` form: `l` words whose offset register holds
    * (S << 16) | byte offset, from a base its prologue moves by region, 64 x S x
    * (pipes x g45 + g17, sgx_core.usse_pipes); the scratch is sgx_core_spill_local_slots() x S
    * bytes (512 x S on the SGX544; spill_slot_bytes = S). A fragment
    * program only; a vertex program that spills uses the shared form (one slot).
    * Debug only (SGX_SPILL_MODE=a): n_spill_key > 0 gives the `a`-mode form instead, the
    * instance key (g<spill_key_g[k]> << spill_key_shift[k]) ORed over the parts, each base
    * the scratch base OR key x the slot bytes (7/18 on the tablet) */
   uint8_t spill_key_g[SGX_SPILL_KEY_PARTS_MAX];
   uint8_t spill_key_shift[SGX_SPILL_KEY_PARTS_MAX];
   unsigned n_spill_key;
   /* a spilling fragment program that iterates one set gets a second iteration, a pair the
    * program never reads: with one DOUTI a spilling task hung the GPU, with two it ran
    * (sgx2-spilling.md, "Tenth round"); the window's own pixel control bits ran it with one
    * (the SGX_FS_PCTL_OR runs), so the driver leaves it off unless SGX_SPILL_PAD_ONE_SET=1 */
   bool spill_pad_one_set;
   /* USSE2: the pixel task's register window, its temporaries and pa registers (0: the
    * window field's 96, the stock's limit). A fragment program spills only past it. The
    * driver sets it from SGX_FS_WINDOW_MAX (e.g. 28, the window before b30-31 were known) */
   unsigned pixel_window_regs;
   /* USSE2: sa read straight from bank 3 of the pair classes, with the literals kept in sa: the
    * reference compiler's words, which failed dEQP on the tablet (bank 3 there is not sa; on
    * for a test, or by SGX_COMPILER_DEBUG=pairsa) */
   bool pair_sa;
   /* USSE2: vec4 arithmetic as the reference compiler does it, one four-lane word an operation
    * into the internal registers i0-i2, a chain kept there. On by default (off by
    * SGX_COMPILER_DEBUG=noiregs); this forces it on over noiregs */
   bool iregs;
   /* USSE2: refuse a fragment discard, as SGX_COMPILER_DEBUG=nodiscard does. By default a
    * program's discards, wherever they are, become one kill in the stock form: the keep
    * predicate tested into p1, then (p1) atst8 [end] ending phase 0 of a two-phase program
    * (docs/porting/cores/usse2-isa.md "discard") */
   bool no_discard;
   /* USSE2 with blending: a discarded pixel is the tile's color again, not killed (the pass type of
    * a draw that blends and kills is not known). Right for a draw that writes no depth or stencil
    * and counts no samples */
   bool discard_keeps_tile;
   /* USSE2 fragment program: the PDS samples one plain texture2D(s, v) (v a vec2 varying that
    * nothing else reads) beside up to SGX2_PDS_MERGE_ITERS_MAX other F32 iterations and the
    * program's dependent reads. Its DOUTI is merged into the last iteration's (the round-47
    * iterate-and-sample word), the texel returns F32 in the four pa registers after the
    * iterations, and the coordinate's set takes no pa (the stock jellyfish program's list:
    * four F32 varyings, then a plain sample of four registers). Off: such a read is dependent
    * beside a computed one, as before */
   bool pds_sample_merge;
   /* USSE2 fragment program, with pds_sample_merge: a second plain texture2D(s, v) of the same kind
    * the PDS samples too, when one F32 varying is iterated beside the two (glmark2's jellyfish:
    * its color map and caustics). The first sample's DOUTI iterates the varying, the second's
    * samples alone; both texels return F32, four pa registers each, after the varying's
    * (sgx544_primary_sampled). Off: the second read is dependent, as before */
   bool pds_two_samples;
   /* USSE2 fragment program, the SGX544's: the draw's secondary writes sa values of the
    * program's own (sgx_shader.sec_sa) besides the dependent-read words, so the pair classes
    * read their literals from bank 3 there instead of a limm each (the pairsa forms; a uniform's
    * own immediate stays a limm, which specpatch can patch). SGX_COMPILER_DEBUG=nosecsa: off */
   bool sec_sa;
   /* with sec_sa: the sa values the driver's secondary writes when more than SGX_SEC_SA_MAX (at
    * most SGX_SEC_SA_WIDE_MAX; 0: SGX_SEC_SA_MAX); a program takes that many with
    * SGX_SO_SA_LIT_FLAG (gallium's SGX544 path) */
   unsigned sec_sa_wide;
   /* with sec_sa and uniform_immediates: an expression of uniforms and constants alone (or a
    * uniform an expression of the pixel's reads) is taken out of the program, its value one of
    * the secondary's sa values, which the driver works out once a draw from the uniform values
    * (sgx_shader.hoist, sgx_hoist_eval). SGX_COMPILER_DEBUG=nohoist: off */
   bool hoist_uniforms;
   /* with hoist_uniforms and native_integers: a 32-bit integer uniform read as it is (its word, no
    * arithmetic of its own: a move node) is hoisted too, as a buffer's address an integer address
    * computation of the pixel's takes. The driver's values are then the program's secondary's, not its
    * words (the Vulkan driver's hoisted values, sgxv_pipeline.c) */
   bool hoist_int_uniforms;
   /* debug A/B knobs for a spilling fragment program (0: off). spill_min_pa: its pa padded
    * to at least this many with a dummy iteration of its last set (a second DOUTI);
    * spill_max_temps: it spills until its temporaries, the spill pair included, are at
    * most this many (sgx2-spilling.md, "Ninth round") */
   unsigned spill_min_pa;
   unsigned spill_max_temps;
   /* USSE2, with spill: a vertex program past its task's window spills in the fragment
    * programs' `l` form too, its prologue's scratch base this address as an immediate (a
    * vertex task has no secondary to load an sa with). The scratch: sgx_core_spill_local_slots()
    * x the largest slot (SGX_VERTEX_SPILL_SLOT_BYTES_MAX), aligned to its size, the driver's own, used by
    * vertex programs only. 0: a vertex program past its window fails */
   uint32_t vertex_spill_base;
   /* USSE2: the attribute dwords a vertex task's window holds for the draw (its fetched slots,
    * which may pass the ones the program reads); the window's temporaries are what is left of
    * it. 0: the program's reads */
   unsigned vertex_attr_dwords;
   const uint32_t *uniform_values;
   unsigned uniform_dwords;
   /* a USSE2 fragment program's dependent texture reads (a sample at a computed coordinate):
    * texture unit n's four state words (T0 to T3) for each unit named in dep_tex_mask. The
    * smp reads its state from four registers the program loads with the words as immediates, so
    * the program is made for those words, as for the uniform values. A unit with no bit set
    * cannot be read this way */
   uint32_t dep_tex_mask;
   const uint32_t (*dep_tex_words)[SGX_DEP_TEX_WORDS];
   /* the units a program reads a level at a time (SGX_TEX_LEVEL_STATE), of SGX_DEP_TEX_UNITS, or NULL */
   const struct sgx_level_reads *level_reads;
   /* a probe: every dependent read takes this constant coordinate (loaded by limm into its pa
    * pair, the form that ran) instead of the computed one, to tell the state words from the
    * coordinate copy when a read faults */
   /* probes of the smp word: the first read's pair is pa0 and pa1 (over the varying, which the
    * coordinate no longer needs) as in the program that ran; dep_smp_xor is xored into every smp
    * word, to test its fields one bit at a time */
   bool dep_pa0;
   /* a probe (SGX_DEP_COLOR_PA=n): a dependent-read program's color, packed into pa and moved
    * from there to o0, is packed into pa n whatever s2_dep_color_pa would pick (0: none, else
    * n + 1); dep_color_nops (SGX_DEP_COLOR_NOPS=k) puts k nops before that pack */
   unsigned dep_color_pa1;
   unsigned dep_color_nops;
   /* a probe (SGX_DEP_COLOR_ALSO_PA=n): the color's pack written to pa n as well, by a copy of
    * the pack before it (0: none, else n + 1), to tell a late write to pa n from the color read
    * there */
   unsigned dep_color_also_pa1;
   /* where that copy goes (SGX_DEP_COLOR_ALSO_AT): 0 before the pack, 1 after the last
    * dependent read's wait, 2 before the last dependent read's smp */
   unsigned dep_color_also_at;
   /* a probe (SGX_CUBE_SMP_EVEN=1): a nop before every cube read (smp.3d) that would sit at an
    * odd word index, so each cube read is at an even one (usse2-isa.md "The cube form and the
    * read's word index") */
   bool cube_smp_even;
   /* probes of the order and spacing around the smp (SGX_DEP_VARIANT_*): a bit mask */
   unsigned dep_variant;
   bool dep_force; /* every 2D read is a dependent read with its wrap in the shader (a probe: SGX_DEP_FORCE=1) */
   bool dep_texf32; /* a probe (SGX_DEP_TEXF32=1): the dependent read's wait asks for floats, four registers from the texel's pa */
   char dep_u8_map[5]; /* a probe (SGX_DEP_U8_MAP=ABCD): the byte each channel (r, g, b, a) of a dependent read's texel is unpacked from, instead of the unit's order */
   bool dep_wrap_off; /* the in-shader wrap is left out (a probe: SGX_DEP_WRAP=0, to tell the forced path from the wrap) */
   /* probes of where the smp reads its state: temporaries from this register on (0: wherever
    * they fit), or a pa quad starting at dep_state_pa */
   unsigned dep_state_reg;
   /* a probe (SGX_DEP_TEMPS_REG=N): a dependent read's run of four temporaries (s2_dep_temps_ok)
    * is not placed below rN, to tell whether smp numbers an r destination by register or by pair */
   unsigned dep_temps_reg;
   bool dep_state_in_pa;
   unsigned dep_state_pa;
   /* the state words in sa registers the driver fills per draw (a secondary program), from
    * sa<dep_state_sa_base> on, four a read; none are loaded by the program */
   bool dep_state_sa;
   /* USSE2, fragment: gl_FrontFacing is true where the facing bit (g16 bit 0) is clear: the
    * draw's front winding is clockwise (gallium's front_ccw false), as the SGX545's sa[front_sa]
    * says it per draw */
   bool front_face_invert;
   /* USSE2: the units holding half-float texels (one bit a unit): every read of the program is
    * then a dependent one, and these units' return F32, never the packed bytes */
   uint32_t tex_float;
   /* of those, the units whose texels are 32-bit words and not floats (R32I and the like, sampled
    * by a float format that returns every bit): a copy of one is a bitwise move, as an arithmetic
    * one makes a NaN's word 0x7fffffff and a denormal's 0 */
   uint32_t tex_raw_words;
   unsigned dep_state_sa_base;
   uint64_t dep_smp_xor;
   /* probes of a dependent read's result: dep_raw_on writes the raw bits of the register dep_raw_k past the
    * read's base (the texel's first, or a coordinate register) straight to o0 with no unpack or pack;
    * dep_wdf_or is ORed into the wait's encoded word */
   bool dep_raw_on;
   unsigned dep_raw_k;
   uint64_t dep_wdf_or;
   /* USSE2 probe (SGX_VS_PROBE): a vertex program first stores SGX_VS_PROBE_VALUE to the dword at
    * vs_probe_va (SGX_VS_PROBE_STORE), or loads the dword at vs_probe_src_va and stores that there
    * (SGX_VS_PROBE_LOAD). 0: no probe */
   unsigned vs_probe;
   uint32_t vs_probe_va, vs_probe_src_va;
   /* USSE2 probe (SGX_O1_PROBE): a pixel program also writes o1_probe_value to o1 */
   bool o1_probe;
   uint32_t o1_probe_value;
   unsigned dep_smp_mask; /* the smp word's h12-15 (SGX_DEP_SMP_MASK): 0xc is the stock compiler's mark of a texel waited on and then used as floats (usse2-isa.md "The mask h12-15") */
   bool dep_coord_const;
   float dep_coord_const_val[2];
   /* a USSE2 fragment program's blend epilogue (sgx2_compile.c); disabled:
    * the program ends in nop [end] as before */
   struct sgx2_blend blend;
   /* the constant number whose word the driver loads with the address - 4
    * of SGX_GROUP_BYTES of memory: a dword for each instance slot (ISA.md
    * "Instance slots"). A vertex loop whose instances leave at different
    * trips and that has no bound runs until none of its group's four is
    * running, and they tell each other there (quad_vote_any; the SGX545's
    * instance slots only: a USSE2 vertex task has none and
    * never votes). 0: none, and such a loop keeps its plain break */
   unsigned group_k;
   /* varyings past the sets (sgx_varying.mem, docs/GL3.md "Varyings past
    * the ten sets"): the constant number whose word holds the draw piece's
    * record block address; in a fragment program spill_k + 1 and + 2 hold
    * the byte offsets of corners A and B from the provoking record.  The
    * vertex program's records are numbered by the raw integer in
    * PA[spill_slot_pa], and PA[spill_slot_pa + 1..3] is sgx_ov.  0: none.
    * USSE2 (spill_k only says that there are some): the vertex program's one input is the record's
    * address with the vertex's corner in its low bits (SGX2_VARY_MEM_CORNER_MASK), in
    * PA[spill_slot_pa]; the records lie in a window at vary_mem_va, and the pixel program mixes
    * those of vary_mem_corners vertices (3, 2 for a line's, 1 for a point's) */
   unsigned spill_k, spill_slot_pa;
   uint32_t vary_mem_va;
   uint8_t vary_mem_corners;
};

/* USSE2's records of varyings in memory (sgx_nir_usse2.c mem_varying_*). They lie in one window of the
 * context's, aligned to its size, so that a pixel's address is the window's ORed with an offset of so
 * many bits: whatever is iterated at a pixel outside of the triangle, the load is inside the window (or
 * SGX2_VARY_MEM_PAD_BYTES past it). A primitive's records lie together, the provoking vertex's (corner
 * 0) first, from a multiple of the unit on: the PDS iterates the number of units as two digits of
 * eight bits */
#define SGX2_VARY_MEM_BYTES       0x400000u
#define SGX2_VARY_MEM_UNIT_SHIFT  6u
#define SGX2_VARY_MEM_UNIT_BYTES  (1u << SGX2_VARY_MEM_UNIT_SHIFT)
#define SGX2_VARY_MEM_PAD_BYTES   0x1000u
#define SGX2_VARY_MEM_CORNERS_MAX 3u
#define SGX2_VARY_MEM_OV_COMPS    4u /* sgx_ov's: the place's low digit, two weights, its high digit */
#define SGX2_VARY_MEM_CORNER_MASK 0x3u /* of an address, whose records are of whole dwords */

/* the instance slot buffer group_k points at, for each stage: 8192 slots of
 * a dword */
#define SGX_GROUP_BYTES 32768

/* nir_tex_instr.backend_flags: a texelFetch lowered to txl (the driver's
 * lower_tex_array reads it too) */
#define SGX_TEX_FETCH 1
#define SGX_TEX_PLANAR 2 /* a plane of a tex_r32x4 / x2 / srgb16 unit: dependent, but tex_n16_pds ones */
#define SGX_TEX_PLANE_SHIFT 2
/* the PDS state slot of a tex_n16_pds unit's plane 1: unit + this */
#define SGX_N16_PLANE1_UNIT 16
/* its texel feeds a ddx/ddy (or fwidth): the sample must run on the quad's
 * helper instances, or the neighbor holds another pixel's texel. Bit 4:
 * bits 2-3 are the r32 plane index (SGX_TEX_PLANE_SHIFT), so this must not
 * share them or every marked plane read samples the next channel. */
#define SGX_TEX_DERIV 16

/* a shadow compare the sampler does (smp .pcf, TEX.md section 15): the
 * reference is the coordinate's last component, the function is the state's
 * T3 and the texel's first channel is the compare's result (bit 5: bits 2-3
 * are the plane, bit 4 is the derivative mark) */
#define SGX_TEX_PCF 32
/* a txl whose LOD is the same in a quad's four pixels, to be read through the state of the levels it
 * picks (sgx_lower_level_reads), and one of those whose LOD is a level's whole number */
#define SGX_TEX_LEVEL_READ 64
#define SGX_TEX_WHOLE_LOD  128
/* a read of one level of its unit (sgx_compile_options.level_reads), the one its min_lod source, a
 * float, picks: the nearest, the one that LOD has reached (FLOOR), or the next one (FLOOR and NEXT).
 * The compiler makes the state's words, as bits: NIR's select of them is a float's where the program has
 * no integers. A texture_handle source's T2 is the address the level's is counted from, else it is the
 * unit's, in a limm the driver can write again (sgx_shader.tex_base) */
#define SGX_TEX_LEVEL_STATE 256
#define SGX_TEX_LEVEL_FLOOR 512
#define SGX_TEX_LEVEL_NEXT  1024
/* a read of its unit's own state with T0's LINEAR mip filter cleared (SGX_T0_MIP_LINEAR_FLAG): the
 * level its LOD rounds to alone. In temporaries, made by the compiler: a program whose integers are
 * floats' would turn a state of the driver's NIR into floats' (sgx_program.c lower_seamless_cube544) */
#define SGX_TEX_NO_MIP_LINEAR 2048
#define SGX_T0_MIP_LINEAR_FLAG BITFIELD_BIT(9) /* sgx_tex544.h SGX544_T0_MIP_LINEAR_FLAG */
/* the greatest LOD that still magnifies, of a unit with mag_half (OpenGL 2.1 3.8.9) */
#define SGX_LEVEL_MAG_HALF 0.5f

/* USSE2: a texel of four bytes read as the 32-bit word it is stored as: channel 0 is that word (a
 * float's bits, for a depth buffer's), the others are nothing. Every read of a unit has the mark or
 * none has */
#define SGX_TEX_WORD 2048

/* a cube sample's explicit level from a temporary, as a fetch's (a constant
 * level in a constant register reads other texels) */
#define SGX_TEX_LOD_REG 4096

/* a vertex attribute's raw format in PA, unpacked by the shader. Components
 * a format doesn't hold read as 0, 0, 1 (y, z, w) */
enum sgx_vtx_fmt {
   SGX_VF_F32_4 = 0,
   SGX_VF_F32_1,
   SGX_VF_F32_2,
   SGX_VF_F32_3,
   SGX_VF_UNORM8_4,    /* one dword, x in the low byte, each / 255 */
   SGX_VF_SSCALED16_2, /* one dword, x the signed low half, y the high one, not
                          normalized */
   SGX_VF_BGRA8_4,     /* UNORM8_4 with x in byte 2 and z in byte 0 */
   SGX_VF_SSCALED16_4, /* two dwords of SSCALED16_2: x, y then z, w */
};

/* varying -> texture coordinate set (sgx_assign_varyings) */
struct sgx_varying {
   char name[64];
   unsigned set;  /* first set (one per row) */
   unsigned comp; /* first component in its sets: varyings may share a set */
   unsigned rows, comps;
   unsigned precision; /* GLSL: 0 none, 1 high, 2 medium, 3 low */
   /* an integer varying: each row's 16-bit halves as exact floats, the
    * low ones in set + 2 * row, the high ones in the next (rows counts
    * both) */
   bool split;
   /* noperspective in the stage the layout came from (the gallium driver's
    * fragment layouts): a vertex shader compiled to it writes v * w and w
    * (SGX_NOPERSPECTIVE_W) though its own output doesn't say noperspective,
    * as a TGSI vertex shader's never do */
   bool noperspective;
   /* flat in the fragment layout: the draw gives the vertex program the
    * provoking vertex's inputs (sgx_draw.c flat_draw) */
   bool flat;
   /* the fragment layout reads this integer varying's bits into a highp
    * unsigned output (a float bitcast): keep all 32 bits of the value, do
    * not narrow to the declared lowp/mediump number.  Also set for a vector
    * carrier, which has no two rows of its own. */
   bool bits;
   /* the varying slot, for the compiler to look bits up from the layout */
   unsigned location;
   /* the fragment program samples a texture at this varying as it is (a whole 2D or cube
    * coordinate, which the PDS can iterate and sample itself): the USSE2 packing gives it a set
    * of its own (sgx_pack_varyings) */
   bool coord;
   /* 0, or how it is interpolated: varyings of different kinds don't share a set */
   uint8_t kind;
   /* past the sets: rows * comps words of the vertex's record from dword,
    * stored by the vertex program and loaded by the fragment one; no set */
   bool mem;
   uint8_t dword;
};

/* noperspective: the vertex shader writes v * w (gl_Position.w) and w
 * itself, a float varying of this name, and the fragment shader divides by
 * w: the iteration is perspective-correct, the quotient is linear. The
 * layout needs this varying (high precision, one component) whenever a
 * varying is noperspective */
#define SGX_NOPERSPECTIVE_W "sgx_w"

/* with varyings in memory: the provoking vertex's record number and the
 * weights of corners A and B (highp, three components), the vertex
 * program's from its spill input */
#define SGX_SPILL_OV "sgx_ov"
/* a record's words at most: ld's offset is 7 bits */
#define SGX_MAX_SPILL_DWORDS 120
/* a vertex program's spill scratch (sgx_compile_options.vertex_spill_base): sgx_core_spill_local_slots()
 * slots of at most this many bytes (the ld/st offset's 128 dwords, a power of two) */
#define SGX_VERTEX_SPILL_SLOT_BYTES_MAX 512u
/* a varying component the fragment program reads as a linear form of the vertex program's
 * outputs (sgx_nir_fold_varying_sums): the vertex program writes k + the sum of coef * output
 * component there, and the outputs the forms name are not laid out */
#define SGX_MAX_VARY_SUMS 8
#define SGX_MAX_VARY_SUM_TERMS 4
struct sgx_vary_sum_term {
   uint8_t slot, comp; /* VARYING_SLOT_*, component */
   float coef;
};
/* and coef * a float uniform's component, a uniform the vertex shader declares too (the same
 * name in one program is the same uniform: jellyfish's uCurrentTime / 20 in its caustics'
 * coordinate), so the coordinate is a varying the PDS can sample with */
#define SGX_MAX_VARY_SUM_UNIFORMS     2
#define SGX_VARY_SUM_UNIFORM_NAME_MAX 32
struct sgx_vary_sum_uniform {
   char name[SGX_VARY_SUM_UNIFORM_NAME_MAX];
   uint8_t comp;
   float coef;
};
struct sgx_vary_sum {
   uint8_t slot, comp; /* the component the fragment program reads */
   uint8_t n_terms;
   float k;
   struct sgx_vary_sum_term term[SGX_MAX_VARY_SUM_TERMS];
   uint8_t n_uniforms;
   struct sgx_vary_sum_uniform uniform[SGX_MAX_VARY_SUM_UNIFORMS];
};

struct sgx_varyings {
   unsigned n;
   struct sgx_varying v[32];
   /* set 0 reserved (vertex shaders that write gl_PointSize) */
   bool point_size;
   /* set 0 is the TA's vertex color (output select b11): four F32
    * components after the position, iterated by the PDS as the color source
    * into one register as BGRA8 (B in byte 0, R in byte 2),
    * the one source it iterates flat */
   bool color;
   unsigned set_comps[SGX_MAX_SETS];
   /* the varyings don't fit the ten sets of four, packed (sgx_pack_varyings) */
   bool overflow;
   /* words a vertex's record holds (sgx_varying.mem); 0: none */
   unsigned mem_dwords;
   /* the fragment layout's varying sums, for the vertex program (sgx_nir_apply_varying_sums) */
   unsigned n_sum;
   struct sgx_vary_sum sum[SGX_MAX_VARY_SUMS];
};

/* where the driver puts what the program reads (the USP's lists, decoded) */
#define SGX_SLOT_NONE     0xffff
/* constant numbers: uniforms from 0, the driver's own above them, from 2008
 * (docs/GL3.md) */
#define SGX_MAX_CONST_K   2776
/* what an integer or boolean uniform's word is, for the program that reads it as a float */
#define SGX_INT_WORD_INT  1 /* its value, (float)(int32_t)word */
#define SGX_INT_WORD_BOOL 2 /* 1.0 when the word isn't 0, else 0.0 */
struct glsl_type;
/* marks (n_marks of them) of the integer and boolean words of a uniform of type t from word k */
void sgx_mark_int_words(const struct glsl_type *t, unsigned k, uint8_t *marks, unsigned n_marks);
#define SGX_MAX_CONST_MAP (SGX_MAX_CONST_K + 32) /* every constant and literal */
/* a memory block window per 128 words (ld.a.d's offset is 7 bits): enough
 * for every constant a program can name (a vertex program's 1572 uniform
 * dwords, the driver's and the literals); more fails the compile */
#define SGX_MAX_MEM_BASES 16

struct sgx_const_map {
   uint16_t k; /* constant number: uniform component (sgx_nir.c's numbering) */
   uint16_t slot; /* sa[sa_base + slot]; SGX_SLOT_NONE: in memory only */
   uint16_t mem;  /* word of the constant memory block (mem_dwords), 0 none */
   uint8_t shift; /* bit offset in the slot: F16 0/16, C10 0/10/20 */
   /* 1 f32, 2 F16 (round to nearest), 3 C10 (round(v * 255), signed 10
    * bits); with driver_consts: 0x10 F16 of the C10 value c (fmt 3's rule):
    * c / 255 rounded to nearest F16, as pck.f16.c10 [scale] gives it
    * (hardware, tests/c10); 0x11 a literal: k = 0xffff, value (32 bits) ORed
    * into the slot at shift; 0x12 the vec4 at constants k..k+3 as packed
    * BGRA8, A << 24 | R << 16 | G << 8 | B, each channel clamped to [0, 1]
    * and rounded to nearest (the whole slot, shift 0) */
   uint8_t fmt;
   /* an integer (1) or boolean (2) uniform's word, read as a float
    * (int_uniform_words): the driver uploads (float)(int32_t)word, or a
    * boolean's 1.0 or 0.0 (the float path's true, where st's is ~0) */
   uint8_t int_word;
   uint32_t value; /* fmt 0x11 */
};

struct sgx_iter_info {
   uint8_t set; /* texture coordinate set (DOUTI source = set + 1) */
   uint8_t comps;
   uint8_t pa;     /* first PA register */
   uint8_t regs;   /* PA registers it fills */
   uint8_t f16;    /* iterated as F16 (two components per register) */
   uint8_t sample; /* a non-dependent sample: the raw RGBA8 texel lands in pa */
   uint8_t proj;   /* ... with a projected coordinate (x/w, y/w) */
   uint8_t sampler;    /* ... of this sampler */
   uint8_t cube;       /* ... a cube map's, with a vec3 coordinate */
   uint8_t pointcoord; /* gl_PointCoord (set 0) */
   /* not interpolated: every varying in the set is flat, the provoking
    * vertex's value (DOUTI b25-26 = 2; 3 interpolates) */
   uint8_t flat;
};

/* A texture sample. A
 * non-dependent one is the PDS's: the raw RGBA8 texel lands in pa `reg`. A
 * dependent one is an smp the driver puts in before code[at], with the
 * sampler's state words as its src1, writing the raw texel to temporary
 * `reg`; the program unpacks it from there. */
struct sgx_sample_info {
   unsigned at; /* dependent: index in code[] it goes before */
   uint16_t id;
   uint8_t sampler;
   uint8_t set; /* non-dependent: the coordinate's set */
   uint8_t dim; /* 2 = 2D, 3 = cube or volume (smp.3d) */
   uint8_t dependent, proj;
   uint8_t reg; /* the raw texel: pa (non-dependent), r (dependent) */
   /* non-dependent: the coordinate's plain iteration, -1 none */
   int16_t coord_pa;
   uint8_t phase; /* dependent, split program: at indexes code1 */
   /* non-dependent, f16_samples: the texel returns F16 into reg (R lo, G hi)
    * and reg + 1 (B lo, A hi), not RGBA8 into reg; RGBA order for a
    * tex_bgra unit too (the TAG converts by channel) */
   uint8_t f16;
   /* dependent: a texelFetch (sgx_lower_tex), at the texel's center with an
    * explicit LOD; the driver gives it state of its own: NEAREST filtering
    * and mip selection, clamped, whatever the bound sampler says */
   uint8_t fetch;
   /* dependent: a tex_r32x4 / tex_r32x2 unit's plane (channel), 0-3; the
    * driver's state addresses that plane */
   uint8_t plane;
   /* dependent: its texture state block, 0 .. n_dep_states - 1. Dependent
    * samples that read a unit the same way (sampler, f16, fetch, plane)
    * share one; the driver puts block k's four words in SA after the
    * constants, at 4k on */
   uint8_t state;
   /* dependent: the state is the program's, its 4 words in r<state_r> on
    * (a texture_handle source), not the block above */
   uint8_t state_in_r, state_r;
   /* dependent: it ends the code before a label at the same index (an if's
    * then arm that ends in it): a branch to the label doesn't run it, but
    * does run the samples after the label */
   uint8_t pre_label;
   uint64_t smp; /* dependent: the smp, destination r0, texture state #0 */
};

/* The program's structure, in order: runs of code, labels, branches, the
 * discard feedback point and texture samples. A driver needs only the
 * branches (to move their offsets when it inserts code) and the samples;
 * the USP writer needs all of it. */
enum sgx_block_kind {
   SGX_BLOCK_CODE,     /* code[at .. at + n) */
   SGX_BLOCK_LABEL,    /* label */
   SGX_BLOCK_BRANCH,   /* code[at] branches to label (offset resolved) */
   SGX_BLOCK_FEEDBACK, /* code[at] is the discard feedback nop */
   SGX_BLOCK_SAMPLE,   /* samples[at] */
};

struct sgx_block {
   uint8_t kind;
   uint16_t label;
   unsigned at, n;
};

/* texture reads a program may make (a game's post-processing pass: a blur's
 * taps, each effect's own reads under a uniform branch) */
/* the registers a PDS-sampled texel takes when it returns F16 pairs (round 46): R, G and B, A */
#define SGX_TEXEL_F16_REGS 2u
/* a sample returning F32 beside a highp varying: four registers (round 47, probable) */
#define SGX_TEXEL_F32_REGS 4u
/* pds_sample_merge: the iterations a merged sample may follow, one DOUTI each, the sample's
 * merged into the last (the SGX544 primary's four DOUTIs, sgx544_words.h) */
#define SGX2_PDS_MERGE_ITERS_MAX 4u

#define SGX_MAX_SAMPLES 256

/* a source of a hoisted expression's node (struct sgx_hoist_node) */
enum sgx_hoist_src_kind {
   SGX_HOIST_SRC_CONST,   /* bits */
   SGX_HOIST_SRC_UNIFORM, /* the uniform component index (0 past the constant buffer) */
   SGX_HOIST_SRC_NODE,    /* the value of node index, an earlier one */
};

struct sgx_hoist_src {
   uint8_t kind;
   uint16_t index;
   uint32_t bits;
};

/* one scalar operation of a hoisted expression: a NIR ALU op (nir_op) on 32-bit scalars */
struct sgx_hoist_node {
   uint16_t op;
   uint8_t n_src;
   struct sgx_hoist_src src[SGX_HOIST_SRCS_MAX];
};

/* pairs of a pixel program's own values in dead pa, by their life against its first dependent
 * read: live across it (written before, read after), first written after it, and last read by it
 * (the first read's own coordinate) */
struct sgx_late_pa {
   unsigned across, after, coord;
};

struct sgx_shader {
   unsigned stage; /* MESA_SHADER_VERTEX / _FRAGMENT */
   /* what the program reads and writes */
   /* first SA register of the constants (9 fragment, 10 vertex) */
   unsigned sa_base;
   unsigned n_consts;
   struct sgx_const_map consts[SGX_MAX_CONST_MAP];
   unsigned n_iters; /* fragment: PDS iterations, in PA order */
   struct sgx_iter_info iters[16];
   unsigned color_pa; /* fragment: packed BGRA8 color register */
   bool discards; /* fragment: p1 = keep at the feedback nop (USP labels 4/5) */
   /* USSE2 fragment that discards: two phases. Word 0 is phas.i naming phase 1, whose
    * first instruction is word phase1: the uploader adds the program's place in its code
    * base window to word 0's pc. The kill (atst8) reads its two test words from
    * sa<kill_sa> and sa<kill_sa + 1>, which the draw loads. 0: one phase */
   unsigned phase1;
   unsigned kill_sa;
   /* fragment: gl_FragDepth, clamped to [0, 1], is in pa<depth_pa> at the
    * feedback nop, for a depthf there (predicated on p1 when it discards
    * too); not in the USP */
   bool writes_depth;
   unsigned depth_pa;
   /* vertex: PA registers read (attribute slot k = pa 4k..4k+3) */
   uint32_t in_mask[4];
   /* vertex: output set sizes (o4 on); 0 = unused */
   unsigned set_comps[SGX_MAX_SETS];
   bool point_size; /* vertex: writes the point size (f32), the last output */
   unsigned n_out_regs; /* vertex: o registers written */
   /* with uniform_immediates: the constant buffer dwords the program read, 1 + the
    * highest component (0: none), so a caller can tell which values the
    * program was made for */
   unsigned uniform_dwords_read;
   /* uniform_immediates: a constant the program folds from uniform values (add, multiply,
    * min, max, fma or a packed color), so its words are not just the values' literals */
   bool uniform_folded;
   /* the units whose texture words a dependent read took (bit n: unit n) */
   uint32_t dep_tex_read;
   /* fragment, a measure: the pairs of the program's own values in dead pa from its first
    * dependent read on (usse2-isa.md "A late pa write corrupts other pixels") */
   struct sgx_late_pa late_pa;
   /* the units whose dependent reads leave an axis (clamp to edge, repeat or mirror) to the
    * texture's own wrap (bit n: unit n; the in-shader wrap is not in the words): a program for other wrap words is not
    * this one (the driver's spec key holds T0, and spec_shape this mask) */
   uint32_t dep_hw_clamp;
   /* with dep_state_sa: the words the draw's secondary program writes to sa registers
    * dep_sa_base.., in order (zeros in a trial compile) */
   unsigned dep_sa_base, n_dep_sa;
   uint32_t dep_sa[SGX_DEP_SA_MAX];
   /* the sampler unit of each dependent read, in dep_sa's 4-word group order */
   uint8_t dep_read_unit[SGX_DEP_SA_MAX];
   /* USSE2: the limms that hold a dependent read's texture address (T2), for the units whose words
    * are not in sa; tex_base_units: the units all of whose such limms are listed (the driver writes
    * a new address there, sgx_usse2_specialize) */
   uint32_t tex_base_units;
   /* USSE2: the units with a read whose address the program makes from its texture state source (a 2D
    * array's layer): the address is in its arithmetic, so a new one is a new program */
   uint32_t tex_own_units;
   unsigned n_tex_base;
   struct sgx_tex_base tex_base[SGX_TEX_BASES_MAX];
   /* with sec_sa: the program's own values the draw's secondary writes, value k to
    * sa<sec_sa_reg[k]>: a literal (sec_sa_node[k] < 0, its bits in sec_sa[k]), or a hoisted value,
    * node sec_sa_node[k] of hoist[] worked out from the draw's uniform values (sec_sa[k] holds it
    * for the values the program was made with, zeros in a trial compile) */
   unsigned n_sec_sa;
   uint8_t sec_sa_reg[SGX_SEC_SA_WIDE_MAX];
   uint32_t sec_sa[SGX_SEC_SA_WIDE_MAX];
   int16_t sec_sa_node[SGX_SEC_SA_WIDE_MAX];
   unsigned n_hoist;
   struct sgx_hoist_node hoist[SGX_HOIST_NODES_MAX];
   /* vertex: user clip distances 0..n_clip-1, plane p's in o<clip_o + p>
    * through fdpc into cp<p>, after the sets; the driver enables planes
    * 0..n_clip-1 in the TA's output select (b0-7) and counts n_clip more
    * output dwords */
   unsigned n_clip, clip_o;
   /* SA registers used from sa_base on (constants and the compiler's own) */
   unsigned sa_slots;
   /* Constants past sa127 (counting 4 per dependent sample of a fragment
    * program after sa_slots): the most-used stay in SA, every constant gets
    * a word of a memory block the driver fills per draw like the SA ones,
    * and the program loads the others from it (ld.a.d). Word 0 is unused.
    * The driver loads SA slot mem_base_slot[j] with the block's address +
    * 512 * j. 0: no block */
   unsigned mem_dwords;
   unsigned n_mem_bases;
   uint8_t mem_base_slot[SGX_MAX_MEM_BASES];
   /* fragment: reads sa[front_sa], so it must be loaded */
   bool uses_front_face;
   /* main program, flat (branch targets resolved). A USSE2 vertex program
    * is its body alone: phas.i and the vertex emit are the driver's */
   uint64_t *code;
   unsigned n_code;
   unsigned n_samples;
   struct sgx_sample_info samples[SGX_MAX_SAMPLES];
   /* fragment: the dependent samples' texture state blocks (4 SA dwords
    * each, after sa_slots) */
   unsigned n_dep_states;
   struct sgx_block *blocks;
   unsigned n_blocks;
   /* split_phases: phase 1's program and its blocks (0: one block) */
   uint64_t *code1;
   unsigned n_code1;
   struct sgx_block *blocks1;
   unsigned n_blocks1;
   unsigned n_alu, n_tex, n_flow; /* instruction counts (USSE2: n_tex the smp words, s2_cost) */
   unsigned n_temps;
   unsigned n_temps_used; /* one past the highest temporary an instruction names */
   /* USSE2: the class 0x01 words that write four lanes of an internal register (s2_cost) */
   unsigned n_four_lane_words;
   unsigned n_pa; /* PA registers: inputs and color */
   /* with sgx_compile_options.spill, a program that spilled: the dwords of scratch
    * one instance uses (0: none), and the absolute sa register the driver loads
    * with the scratch base the program's `l` loads and stores address */
   unsigned spill_dwords;
   unsigned spill_sa;
   /* and with a key (n_spill_key), the bytes each key's slot takes (a power of two) */
   unsigned spill_slot_bytes;
   /* the spill form, in words, and its first spill word's disassembly (SGX_DEBUG=draw) */
   char spill_form[256];
   /* USSE2: the optional pass the program was made again without, its first compile having
    * failed (sgx_compile) */
   enum sgx_fallback fallback;
   /* USSE2: what it does with its cheap values read more than once (sgx_compile_remat) */
   enum sgx_remat remat;
   /* USSE2: which form selfold kept (usse1_compile), for the caller to give the next compile of the
    * program with other values (sgx_compile_options.sel_fold_choice) */
   enum sgx_sel_fold_choice sel_fold_choice;
   /* fragment: at least this many instructions a pixel (sgx_nir.c
    * px_cost), for the driver's split of a huge draw */
   uint32_t px_cost;
   char *log;     /* listing / errors (malloc'd) */
};

const struct nir_shader_compiler_options *sgx_nir_options(void);
/* the host-tiled core's (fewer unrolled trips) */
const struct nir_shader_compiler_options *sgx_nir_options_ht(void);

/* An ES lowp/mediump precision: the only integers that may narrow to one
 * exact F32 dword (desktop GLSL's have none, and keep 32 bits) */
bool sgx_narrow_precision(unsigned precision);
/* Whether a varying is carried as two exact 16-bit rows instead of one
 * F32 dword (not lowp/mediump, or a packed slot listing several
 * contributors). */
bool sgx_split_integer_varying(const struct nir_variable *var);
/* Whether a highp flat float travels as two exact 16-bit rows. */
bool sgx_split_flat_float(const struct nir_variable *var);
/* The same in a layout past its ten sets: a packed slot goes by its own
 * precision, the widest it holds (mesa/patches/0014), and one carrying a
 * flat float's bits keeps its two rows (0015). */
bool sgx_split_integer_varying_narrowing(const struct nir_variable *var);

/* A flat integer varying read straight into a *highp* unsigned output carries
 * a bit pattern (st lowers floatBitsToUint and dEQP compares the raw bits);
 * a mediump output wants the integer value and its declared precision. */
bool sgx_bitcast_carrier(const struct nir_shader *nir,
                         const struct nir_variable *var);
/* the layout's bit-carriers, looked up by the varying slot in the VS */
bool sgx_varying_bits(const struct sgx_varyings *vary, unsigned loc);

/* GLSL ES varyings to texture coordinate sets; call on each stage's NIR
 * before linking removes unused ones */
void sgx_assign_varyings(struct nir_shader *nir, bool vertex,
                         struct sgx_varyings *out);

/* A lowp/mediump integer varying is carried in one exact F32 dword; the
 * backend converts at the output / iterated input (sgn = signed int). */
bool sgx_int_as_float(const struct nir_shader *nir, unsigned loc, bool *sgn);
/* as above, and also reports whether the VS computed the value with integer
 * ALU (a mediump result can then overflow 16 bits and needs narrowing) */
bool sgx_int_as_float_ex(const struct nir_shader *nir, unsigned loc,
                         bool *sgn, bool *narrow);

/* In the vertex shader, before the layout, zero a NaN bit pattern in a
 * scalar int output whose value came from a float: the one-dword path this
 * replaced did the same through i2f/f2i, and dEQP's builtin vertex precision
 * cases depend on it.  The check follows the stored value's float origin,
 * not the fragment consumer. */
bool sgx_nir_sanitize_nan_varyings(struct nir_shader *nir);

/* Varyings whose sets go past the ten (or past a set's four components):
 * re-placed in their order, sharing sets
 * (sgx_varying.comp); set_comps follows. Deterministic in the list, so two
 * stages with the same list agree. Anything that already fits is left as it
 * is unless pack_shared (USSE2: pack scalars into shared sets to save the
 * pixel task's registers). False: more than 10 x 4 components */
bool sgx_pack_varyings(struct sgx_varyings *v, bool pack_shared);
/* the sets a layout iterates */
unsigned sgx_varying_sets_used(const struct sgx_varyings *v);

/* The components of a one-row fragment input var the program reads, bit k for component k (a
 * load_deref of the variable or a lowered load of its slot, through what reads the loaded
 * value), or every component of the variable when some use of it is anything else (an element,
 * an interpolateAt). 0: nothing reads it. The USSE2 layout lays a varying out only to its last
 * read component (sgx_program.c assign_varyings_pass) */
uint8_t sgx_frag_input_comps_read(struct nir_shader *nir, struct nir_variable *var);
/* whether the fragment program samples a texture at var as it is: a 2D or cube read whose
 * coordinate is a load of the whole variable (sgx_vary_sum.c; sgx_varying.coord) */
bool sgx_frag_input_is_coord(struct nir_shader *nir, const struct nir_variable *var);

/* Varying sums (sgx_vary_sum.c). In the fragment shader, before the layout: float varyings the
 * program reads through linear arithmetic with constant coefficients (vAmbient + vDiffuse,
 * vWorld.z - vWorld.y) are read as the forms instead, new varyings the vertex program writes;
 * the varyings they name are no longer read. The forms go to sums (at most max), their count
 * returned; none with SGX_COMPILER_DEBUG2=novarysum, only sums of two whole varyings with
 * novarylin; the _ex form takes the mode. The vertex shader compiled to that layout writes them
 * (sgx_nir_apply_varying_sums, before its layout): true if it changed. */
enum sgx_vary_sum_mode {
   SGX_VARY_SUM_OFF,
   SGX_VARY_SUM_PAIRS,  /* a + b of two whole varyings */
   SGX_VARY_SUM_LINEAR, /* any linear form */
};
unsigned sgx_nir_fold_varying_sums(struct nir_shader *fs, struct sgx_vary_sum *sums,
                                   unsigned max);
unsigned sgx_nir_fold_varying_sums_ex(struct nir_shader *fs, struct sgx_vary_sum *sums,
                                      unsigned max, enum sgx_vary_sum_mode mode);
/* and with uniform terms (sgx_vary_sum_uniform) when uniforms: only for a vertex shader that
 * declares every float uniform the fragment shader reads (sgx_nir_vs_has_fs_uniforms) */
unsigned sgx_nir_fold_varying_sums_u(struct nir_shader *fs, struct sgx_vary_sum *sums,
                                     unsigned max, enum sgx_vary_sum_mode mode, bool uniforms);
enum sgx_vary_sum_mode sgx_vary_sum_mode_env(void);
bool sgx_nir_vs_has_fs_uniforms(const struct nir_shader *vs, const struct nir_shader *fs);
bool sgx_nir_apply_varying_sums(struct nir_shader *vs, const struct sgx_varyings *fs_vary);

/* GL user clip planes per pixel: discard where any plane in ucp_enables
 * has a negative distance. The distances are the vertex shader's clip
 * distances (nir_lower_clip_vs: vec4 outputs clipdist_0 / clipdist_1 at
 * VARYING_SLOT_CLIP_DIST0 / 1), read here as inputs of the same names and
 * slots, which the driver places as it places other built-in varyings.
 * Call on the fragment shader before sgx_compile. Not for lines: a
 * discarding program breaks a lines draw. */
bool sgx_lower_clip_fs(struct nir_shader *fs, unsigned ucp_enables);

/* A polygon stipple (glPolygonStipple): SGX_STIPPLE_SIZE rows of as many bits, the highest bit the
 * leftmost pixel, repeated over the target from its top left */
#define SGX_STIPPLE_SIZE 32u
struct nir_builder;
struct nir_def;
/* whether the pixel with its center at x, y (floats, gl_FragCoord's) is drawn: its bit is set */
struct nir_def *sgx_stipple_bit(struct nir_builder *b, struct nir_def *x, struct nir_def *y,
                                const uint32_t rows[SGX_STIPPLE_SIZE]);
/* discard the pixels the stipple leaves out; for triangles only, as sgx_lower_clip_fs */
bool sgx_lower_stipple_fs(struct nir_shader *fs, const uint32_t rows[SGX_STIPPLE_SIZE]);

/* A 3D texture on a core whose sampler has no volume layout (the SGX544): its slices as tiles of one
 * 2D texture, cols of them to a row, each with a gutter of SGX_SLICE_GUTTER texels around it that
 * repeats the slice's opposite edge. A mipmap's levels are below one another, each with as many tiles
 * to a row and its own tiles' size. Tiles that one texture has no room for are on several of the same
 * size, the pages: each has every level, with the same number of the level's rows of tiles. A read is
 * one of every page, as of a 2D array's layers, and a pick of one: the sampler reads the state once a
 * 2 x 2, whose pixels' slices may be on different pages */
#define SGX_SLICE_GUTTER 1u
/* texels added to a tile read's position: the sampler cuts a coordinate's mantissa and a LINEAR
 * read's position down (sgx_slices_image_w), so a texel's middle computed a hair low read 1/64 of
 * the texel before; half that step up makes the cut a rounding to the nearest step */
#define SGX_SLICE_READ_BIAS 0x1p-7f
#define SGX_SLICE_AXES   3u
#define SGX_SLICE_LEVELS_MAX 9u /* 256 texels a side */
#define SGX_SLICE_PAGES_MAX  2u /* enough for 256 slices of 256 x 256 and their levels */
#define SGX_SLICE_RHO2_MIN   0x1p-64f /* texels squared: a level of detail of -32 */
enum sgx_slice_wrap {
   SGX_SLICE_WRAP_CLAMP, /* to the edge */
   SGX_SLICE_WRAP_REPEAT,
   SGX_SLICE_WRAP_MIRROR,
};
enum sgx_slice_mip {
   SGX_SLICE_MIP_NONE,
   SGX_SLICE_MIP_NEAREST,
   SGX_SLICE_MIP_LINEAR,
};
/* with one filter NEAREST and the other LINEAR, the one the program makes by rounding to a texel's
 * middle */
enum sgx_slice_snap {
   SGX_SLICE_SNAP_NONE,
   SGX_SLICE_SNAP_MIN,
   SGX_SLICE_SNAP_MAG,
};
struct sgx_slices {
   uint16_t size[SGX_SLICE_AXES]; /* level 0's texels; 0 for a unit with no 3D texture */
   uint16_t cols, rows;           /* (level 0's, of all pages) */
   uint16_t pages;                /* 0 is one */
   uint8_t levels;                /* in the tiles; 0 is one */
   uint8_t first, sampled;        /* the levels a sample reads: from first, sampled of them; 0 is one */
   uint8_t fetched;               /* the view's levels, which texelFetch reads; 0 is one */
   uint8_t mip, snap;             /* enum sgx_slice_mip, sgx_slice_snap */
   bool mag_half;                 /* a level of detail up to 0.5, not 0, magnifies */
   float bias, min_lod, max_lod;  /* the sampler's (with mip or snap alone) */
   uint8_t wrap[SGX_SLICE_AXES]; /* enum sgx_slice_wrap */
   bool linear;                  /* two slices mixed by r, else the nearest one */
};
/* a page's rows of level's tiles */
static inline unsigned
sgx_slices_level_rows(const struct sgx_slices *s, unsigned level)
{
   return DIV_ROUND_UP(DIV_ROUND_UP(u_minify(s->size[2], level), s->cols), MAX2(s->pages, 1));
}
/* the row of a page where level's tiles begin; level == the count: its height */
static inline unsigned
sgx_slices_level_y(const struct sgx_slices *s, unsigned level)
{
   unsigned y = 0;

   for (unsigned l = 0; l < level; l++)
      y += sgx_slices_level_rows(s, l) * (u_minify(s->size[1], l) + 2 * SGX_SLICE_GUTTER);
   return y;
}
/* the tiles' image's sides as its sampler words give them: padded to powers of two, as its
 * memory is, so that a texel's middle is a coordinate the sampler keeps exactly (it keeps 15 bits
 * of a coordinate's mantissa and cuts a LINEAR read's position to 1/64 of a texel: at the middles
 * of a 65 x 3953 image's texels it mixed in up to 3/64 of the texel before, job-es3p) */
static inline unsigned
sgx_slices_image_w(const struct sgx_slices *s)
{
   return util_next_power_of_two(s->cols * (s->size[0] + 2 * SGX_SLICE_GUTTER));
}
static inline unsigned
sgx_slices_image_h(const struct sgx_slices *s)
{
   return util_next_power_of_two(sgx_slices_level_y(s, MAX2(s->levels, 1)));
}
/* where str (normalized, three floats) reads the tiles of level (a whole number from 0; NULL: of
 * s->first): the coordinates of the slice (the third its page, where there are several) and, with a
 * LINEAR filter, of the next one and its weight;
 * the return says whether there is a next one. snap (or NULL): whether to read a texel's middle */
bool sgx_slice_coords(struct nir_builder *b, struct nir_def *str, const struct sgx_slices *s,
                      struct nir_def *level, struct nir_def *snap, struct nir_def *at[2],
                      struct nir_def **weight);
/* a program's 3D samples and texelFetches as samples of the tiles, units[u] (n of them) unit u's.
 * Before nir_lower_tex */
bool sgx_lower_slices(struct nir_shader *nir, const struct sgx_slices *units, unsigned n);

/* A mipmapped texture whose levels the program reads one at a time, each as a texture of its own
 * without mipmaps (the SGX544's sampler doesn't wrap a LINEAR filter's farther texel past the edge
 * of a mipmapped texture whose size is no power of two): its levels' words */
#define SGX_LEVEL_READS_MAX 13u /* 4096 texels a side */
struct sgx_level_reads {
   uint8_t levels;  /* 0 for a unit the sampler reads by itself */
   bool mip_linear; /* two levels mixed, else the nearest one */
   bool mag_half;   /* a level of detail up to 0.5, not 0, magnifies */
   uint32_t t0_mag, t0_min;           /* a level's T0 when it is magnified, and when minified */
   uint32_t t1[SGX_LEVEL_READS_MAX];  /* its size */
   uint32_t at[SGX_LEVEL_READS_MAX];  /* its bytes from the first level's */
};
/* the SGX_TEX_LEVEL_READ samples of 2D textures as reads of single levels, units[u] unit u's.
 * A sample with a state of its own (a 2D array's layer) keeps its T2 as the base */
bool sgx_lower_level_reads(struct nir_shader *s, const struct sgx_level_reads *units, unsigned n);

/*
 * A repeated or mirrored NPOT axis read LINEAR (sgx_seam544, hardware 2026-12-21): the SGX544's
 * sampler clamps the tap past the texture's real edge, so the last half texel mixes the last texel
 * with itself, not with texel 0, with mipmaps and without, in a plain (PDS), a dependent and a biased
 * read alike; and MIRRORED_REPEAT reads a texel from the wrong end at a few pixels right on a
 * period's edge. Writing into the padding changes nothing (it is not read). So the pixel program does
 * such a unit's LINEAR filter along those axes itself (sgx_lower_npot_wrap): per axis it takes the
 * two texels GL's filter mixes, wraps their indices itself, and reads each at its center inside the
 * first period, where the sampler's own filter along that axis gives that texel alone; the other
 * axis stays the sampler's. Two reads for one axis, four for two, twice that for a LINEAR mip
 * filter; NEAREST, POT, CLAMP and the other units keep their one read.
 */
#define SGX_NPOT_WRAP_S_SHIFT      0
#define SGX_NPOT_WRAP_S_FLAG       BITFIELD_BIT(SGX_NPOT_WRAP_S_SHIFT)
#define SGX_NPOT_WRAP_T_SHIFT      1
#define SGX_NPOT_WRAP_T_FLAG       BITFIELD_BIT(SGX_NPOT_WRAP_T_SHIFT)
#define SGX_NPOT_WRAP_AXES         2u
/* the mip filter: none (one level read), the nearest level, two levels mixed */
#define SGX_NPOT_WRAP_MIP_NONE     0u
#define SGX_NPOT_WRAP_MIP_NEAREST  1u
#define SGX_NPOT_WRAP_MIP_LINEAR   2u
/* the center's nudge, in texels: past the center by half the sampler's weight step (1/64 texel,
 * sgx544-a31.md "NPOT linear filtering is a fixed-point lerp"), so a position a hair under it still
 * gives the next texel a weight of 0 */
#define SGX_NPOT_WRAP_WEIGHT_STEPS 64.0f
#define SGX_NPOT_WRAP_NUDGE        (0.5f / SGX_NPOT_WRAP_WEIGHT_STEPS)
#define SGX_NPOT_WRAP_LOD_WORDS    3u /* the bias, the least and the most LOD */
/* the LOD up to which a sampler magnifies: 0, or 0.5 beside a NEAREST_MIPMAP_* minification in
 * OpenGL 2.1 and ES 2.0 (mag_half) */
#define SGX_NPOT_WRAP_MAG_HALF     0.5f
/*
 * The program's form (SGX_NPOT_WRAP=FORM, sgx_draw_knobs.npot_wrap; 0 leaves the unit to the sampler):
 * FULL: every pixel's filter done by the program, as above (two to eight reads, the LOD worked out for
 * every read). BAND: one read of the sampler's own, and the program's filter only on the pixels near a
 * period's edge, where the sampler is wrong, in a branch (the band: from half a texel before the edge to
 * SGX_NPOT_WRAP_BAND_GUARD after it, REPEAT; half a texel and the guard either side, MIRRORED_REPEAT;
 * for a mipmap the band of the coarsest level the LOD reads; widened by the 2 x 2's reach, |dx| + |dy|,
 * either side, since one pixel decides the branch for its 2 x 2; SGX_NPOT_BAND: one side). FLAT: BAND's
 * arithmetic (the band of the pixel alone), both sides worked out and one picked, no branch (for the A/B
 * of the branch, and BAND's form in divergent flow).
 */
#define SGX_NPOT_WRAP_FORM_FULL    1u
#define SGX_NPOT_WRAP_FORM_BAND    2u
#define SGX_NPOT_WRAP_FORM_FLAT    3u
/* the form unless SGX_NPOT_WRAP says */
#define SGX_NPOT_WRAP_FORM_DEFAULT SGX_NPOT_WRAP_FORM_BAND
/* past the edge, in texels: the sampler's position is the product of the coordinate and the size a
 * hair under (a relative 2e-6 to 2e-5), so a pixel just past the edge may still be in its wrong half
 * texel; the band's other end is where GL's filter and the sampler's meet, and needs none */
#define SGX_NPOT_WRAP_BAND_GUARD   0.25f
/*
 * The sampler's own LOD of an NPOT mipmap is not GL's (npotseam, 2026-12-21: NEAREST_MIPMAP_LINEAR
 * reads of 63 x 57 along t mix the next level in by about log2(64 / 57) = 0.17 more than GL, along s
 * by log2(64 / 63), lost in the tolerance): it is taken from the padded size. With lod_fix the fast
 * read of BAND and FLAT, or a unit's one read, takes the program's LOD explicitly (SGX_NPOT_LOD:
 * 0 never, 1 the units with a repeated or mirrored NPOT axis, 2 every NPOT mipmap).
 */
#define SGX_NPOT_LOD_OFF           0u
#define SGX_NPOT_LOD_WRAP          1u
#define SGX_NPOT_LOD_ALL           2u
/* an explicit LOD that magnifies: the fast read's in the magnification range, any LOD at or below 0
 * would do */
#define SGX_NPOT_WRAP_MAG_LOD      (-1.0f)
/*
 * BAND's band of a 2 x 2 (SGX_NPOT_BAND, sgx_draw_knobs.npot_band). One pixel's test takes the branch
 * for all four (ISA.md "A divergent branch"), so the band is widened by the 2 x 2's reach.
 * TWO_SIDED (0): |d/dx| + |d/dy| either side of the deciding pixel's coordinate.
 * ONE_SIDED to ONE_SIDED + 3: only toward the side the other three pixels lie on, the deciding pixel
 * at a corner, by the corner's SGX_NPOT_BAND_CORNER_* bits (the value less ONE_SIDED): the next column
 * at -d/dx with NEG_X (at +d/dx without), the next row at -d/dy with NEG_Y. The derivatives are the
 * hardware's own, fdsx and fdsy (not turned over for the target). ONE_SIDED itself: the deciding pixel
 * is the one the derivatives start from (ISA.md "Derivatives"), the others at +d/dx and +d/dy.
 * sgx_seam544 decider prints which it is on the hardware: ONE_SIDED (job-band1, 2026-12-22: the
 * first column and row of a framebuffer object's, the derivatives +1 both ways; the pbuffer the same
 * pixel, its y turned over). AUTO (the default): HW for a mipmap, TWO_SIDED without one
 * (sgx_program.c npot_band_pick): one-sided pays where the 2 x 2's reach is wide against the band,
 * minified (wrapcost's wrap-st-mips-min 72.4 ms to 56.8); magnified the same 2 x 2s take the branch
 * either way, and without a mipmap it costs one or two instructions more (wrap-s 10.5 to 11.7).
 */
#define SGX_NPOT_BAND_TWO_SIDED         0u
#define SGX_NPOT_BAND_ONE_SIDED         1u
#define SGX_NPOT_BAND_CORNERS           4u
#define SGX_NPOT_BAND_CORNER_NEG_X_SHIFT 0
#define SGX_NPOT_BAND_CORNER_NEG_X_FLAG BITFIELD_BIT(SGX_NPOT_BAND_CORNER_NEG_X_SHIFT)
#define SGX_NPOT_BAND_CORNER_NEG_Y_SHIFT 1
#define SGX_NPOT_BAND_CORNER_NEG_Y_FLAG BITFIELD_BIT(SGX_NPOT_BAND_CORNER_NEG_Y_SHIFT)
#define SGX_NPOT_BAND_AUTO              (SGX_NPOT_BAND_ONE_SIDED + SGX_NPOT_BAND_CORNERS)
/* the corner the hardware decides a 2 x 2 by (sgx_seam544 decider) */
#define SGX_NPOT_BAND_HW                SGX_NPOT_BAND_ONE_SIDED
#define SGX_NPOT_BAND_DEFAULT           SGX_NPOT_BAND_AUTO
/*
 * BAND's instructions before its branch (SGX_NPOT_LEAN, sgx_draw_knobs.npot_lean; the values are the
 * same either way). 1 (the default): the band's test for all the axes at once, a level's constant band
 * folded, and the sampler's own read in the branch's else, when its LOD is explicit or not needed (no
 * mipmaps and one filter), so its texel is not carried past the program's filter. 0: as before.
 */
#define SGX_NPOT_LEAN_OFF               0u
#define SGX_NPOT_LEAN_ON                1u
#define SGX_NPOT_LEAN_DEFAULT           SGX_NPOT_LEAN_ON

struct sgx_npot_wrap {
   uint8_t axes;      /* SGX_NPOT_WRAP_S_FLAG | SGX_NPOT_WRAP_T_FLAG: the axes filtered in the program; 0 none */
   uint8_t mirror;    /* the same bits: the axes whose wrap is MIRRORED_REPEAT (REPEAT the others) */
   uint8_t mip;       /* SGX_NPOT_WRAP_MIP_*: NONE for a view of one level */
   uint8_t form;      /* SGX_NPOT_WRAP_FORM_*; 0 for a unit with no axis */
   bool lod_fix;      /* the read takes the program's LOD (a mipmap, BAND and FLAT only) */
   bool mag_linear, min_linear;
   bool mag_half;     /* it magnifies up to a LOD of SGX_NPOT_WRAP_MAG_HALF, not 0 */
   uint8_t top;       /* the view's last level, counted from its first */
   uint8_t band;      /* BAND's: SGX_NPOT_BAND_* */
   bool lean;         /* BAND's: SGX_NPOT_LEAN_ON */
   uint16_t size[SGX_NPOT_WRAP_AXES]; /* the view's first level */
   /* the sampler's LOD bias, least and most LOD (GL's clamps, not the levels') */
   float lod[SGX_NPOT_WRAP_LOD_WORDS];
};
/* a fragment program's samples of 2D textures with the filter above, units[u] (n of them) unit u's
 * (a unit with axes or lod_fix). Before nir_lower_tex; after the divergence analysis */
bool sgx_lower_npot_wrap(struct nir_shader *s, const struct sgx_npot_wrap *units, unsigned n);
/* its arithmetic along one axis: the centers c[0] and c[1] (in the first period) of the two texels GL's
 * filter mixes along an axis of a level sz texels wide (inv: 1 / sz, both floats) at coordinate x,
 * with the wrap of a MIRRORED_REPEAT axis (mirror) or a REPEAT one; returns the second one's weight */
struct nir_def *sgx_npot_wrap_axis(struct nir_builder *b, struct nir_def *x, struct nir_def *sz,
                                   struct nir_def *inv, bool mirror, struct nir_def *c[2]);

/* GLSL 1.30's texture functions on what smp has: textureGrad as an
 * explicit LOD, the Offset variants and rectangle textures through the
 * texture's size, 1D as 2D, texelFetch as an explicit-LOD read at the
 * texel's center (marked sgx_sample_info.fetch), and the reads of
 * opts->tex_r32x4 / tex_r32x2 units as one read per plane. The txs
 * instructions it adds (and the program's own textureSize) are the driver's
 * to lower before sgx_compile. Call after the texture and sampler indices
 * are final */
bool sgx_txd_lowered(const struct nir_tex_instr *tex, const void *data);
/* one texelFetch as sgx_lower_tex makes it (false: left as it is) */
bool sgx_txf_to_txl(struct nir_builder *b, struct nir_tex_instr *tex);
bool sgx_lower_tex(struct nir_shader *s,
                   const struct sgx_compile_options *opts);

/* lower and compile; 0 on success */
int sgx_compile(struct nir_shader *nir, const struct sgx_compile_options *opts,
                const struct sgx_varyings *vary, struct sgx_shader *out);

/* One color word packed for the PBE (the driver's render-target packing).
 * kind 0/1: B, G, R, A bytes; 2: R32; 3+c: channel c of an RG32/RGBA32 plane */
struct nir_def *sgx_pack_word(struct nir_builder *b, struct nir_def *v,
                              unsigned wm, unsigned kind);

void sgx_shader_free(struct sgx_shader *s);

/* The value of each of the n nodes of a hoisted expression (sgx_shader.hoist) for the uniform
 * values cb[0..n_cb), in vals[0..n): node k may read nodes before it. A uniform past n_cb reads
 * 0. False if a node is malformed (its value is then 0) */
bool sgx_hoist_eval(const struct sgx_hoist_node *nodes, unsigned n, const uint32_t *cb,
                    unsigned n_cb, uint32_t *vals);

/* Geometry shaders as a vertex-program pass, then a draw of its slots
 * (sgx_nir_gs.c; docs/GL3.md, "Geometry shaders on the GPU") */
#define SGX_GS_MAX_OUT 32 /* vec4s an output vertex: GL 3.2's 128 components */
struct sgx_gs_pass_key {
   /* load_uniform's units, as the shaders' own (gallium's: vec4 slots,
    * rescaled to words before sgx_compile). The driver's words at k: the
    * corner records' address, the slots' address, the piece's first
    * primitive */
   uint16_t k;
   /* what the geometry shader's own uniforms move by (past the vertex
    * shader's) */
   uint16_t uniform_base;
   /* what the geometry shader's texture units move by (past the vertex
    * shader's) */
   uint8_t tex_base;
   /* what the geometry shader's uniform blocks move by (past the vertex
    * shader's) */
   uint8_t ubo_base;
   /* a corner's record: a vec4 per vertex input (as the draw fetches it),
    * then the vertex id when vertex_id */
   uint8_t record_vec4s;
   bool vertex_id;
   bool flatshade_first;
};
struct sgx_gs_pass_info {
   unsigned prim;               /* mesa_prim: points, lines, triangles */
   uint8_t verts_in;            /* corners an input primitive */
   uint16_t slots;              /* vertices an input primitive's slots hold,
                                 * a spare primitive's at the end included */
   uint8_t n_out;               /* vec4s a vertex */
   uint8_t pos;                 /* the vec4 of gl_Position, or 0xff */
   /* the vec4, in an input primitive's slots, whose x is the vertices of
    * the primitives it emitted (a float; PRIMITIVES_GENERATED) */
   uint16_t count_vec4;
   uint8_t loc[SGX_GS_MAX_OUT]; /* each vec4's varying slot */
};
/* The pass: a vertex program run once per input primitive (its vertex id);
 * NULL with *why when this pair can't run as one */
struct nir_shader *sgx_nir_gs_pass(const struct nir_shader *vs,
                                   const struct nir_shader *gs,
                                   const struct sgx_gs_pass_key *key,
                                   struct sgx_gs_pass_info *info,
                                   const char **why);
/* the draw's options (sgx_nir_gs_copy) */
struct sgx_gs_copy_opts {
   /* >= 0: only the primitives whose gl_Layer is the w of uniform vec4
    * layer_k (the key's units) are drawn; -1: all */
   int layer_k;
   /* the slots loaded by gl_VertexID from the y of uniform vec4 k (the
    * slots' address), not fetched as attributes: for outputs past the
    * varying sets, whose spill input a slot DMA can't feed */
   bool load;
   unsigned k;
};
/* The draw's vertex program: slot vec4 j from generic attribute j (or
 * loaded, opts->load) to the geometry shader's outputs */
struct nir_shader *sgx_nir_gs_copy(const struct nir_shader *gs,
                                   const struct sgx_gs_pass_info *info,
                                   const struct sgx_gs_copy_opts *opts);

#ifdef __cplusplus
}
#endif

#endif
