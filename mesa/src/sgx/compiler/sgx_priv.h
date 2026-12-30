/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * SGX545 compiler internals: the backend IR between NIR and USSE words.
 *
 * One sgx_ins is one USSE instruction (a form from sgx_forms.h) over up to
 * `rpt` iterations; operands are sgx_refs that become USSE operands after
 * register allocation. Virtual registers (vregs) are runs of consecutive
 * temporaries, so a vector op can be one instruction with a repeat.
 */
#ifndef SGX_PRIV_H
#define SGX_PRIV_H

#include "util/list.h"
#include "util/macros.h"
#include "util/u_dynarray.h"

#include "sgx_compiler.h"
#include "sgx_core.h"
#include "sgx_forms.h"

struct nir_shader;
struct nir_def;

enum sgx_file {
   SGX_F_NONE,
   SGX_F_V, /* vreg: n = vreg, comp = component */
   SGX_F_R, /* physical temporary */
   SGX_F_PA,
   SGX_F_SA,
   SGX_F_O,
   SGX_F_C, /* hardware constant */
   SGX_F_G, /* special register */
   SGX_F_I, /* internal register */
   SGX_F_IMM,
   SGX_F_U,     /* uniform constant number (becomes sa after layout) */
   SGX_F_P,     /* predicate */
   SGX_F_USLOT, /* the absolute SA number of uniform constant n (an immediate,
                   after layout) */
   SGX_F_IXSA,  /* sa[idx1 + n] */
   SGX_F_IDX,   /* index register n (destination) */
   /* literal constant n (driver_consts: an SA slot the driver fills) */
   SGX_F_LIT,
};

struct sgx_ref {
   uint8_t file;
   uint8_t comp;
   uint8_t neg : 1, abs : 1;
   /* steps by one per iteration (else the same every iteration) */
   uint8_t step : 1;
   /* an F16 half: n (comp for vregs) counts halves, 2 * reg + half */
   uint8_t h16 : 1;
   uint8_t c10 : 1; /* a C10 operand of the color classes (format control) */
   uint8_t lane;    /* pck .l<n> */
   uint32_t n;
};

enum sgx_ins_kind {
   SGX_INS_ALU, /* any encoded instruction */
   SGX_INS_LABEL,
   SGX_INS_BR,       /* br to label; pred */
   SGX_INS_FEEDBACK, /* discard: the nop between the feedback and phase-1 labels
                      */
   SGX_INS_SAMPLE,   /* a USP texture sample (block 5) + unpack (block 6) */
};

#define SGX_MAX_FLD 10

struct sgx_sample;

struct sgx_ins {
   struct list_head link;
   uint8_t kind;
   uint16_t form;
   uint8_t pred; /* PRED3 code: 0 always, 1 p0, 2 p1, 5 !p0, 6 !p1 */
   uint8_t rpt;  /* iterations (1-16) */
   uint8_t ndst; /* leading operands that are written */
   uint8_t nops;
   uint8_t writes_pred; /* test: predicate number + 1 */
   bool noskip;         /* runs on helper instances too (skipinv clear) */
   uint8_t nfld;
   struct sgx_ref op[SGX_MAX_OPS];
   struct {
      uint16_t id;
      int32_t v;
   } fld[SGX_MAX_FLD];
   unsigned label; /* LABEL, BR */
   unsigned ip;    /* index in the linear order (liveness) */
   struct sgx_sample *smp;
};

struct sgx_vreg {
   unsigned size; /* registers, or halves for a 16-bit vreg */
   bool half;
   bool pa; /* phys is a PA register (place_in_pa) */
   bool o;  /* ... an output register (place_in_o) */
   int phys;
   int first, last; /* live range in ins ips, -1 = unused */
};

struct sgx_iter {
   unsigned set, comps, pa;
   bool sample;     /* non-dependent sample entry (list A) */
   bool proj;       /* ... iterated projected (x/w, y/w) */
   bool f16;        /* iterated as F16 (mediump), two components per register */
   bool pointcoord; /* gl_PointCoord (set 0) */
   bool flat;       /* every varying in the set flat */
   /* the TA's vertex color (source 0x20): one register, BGRA8 */
   bool color;
   unsigned sampler;
};

struct sgx_sample {
   unsigned id;
   unsigned sampler;
   bool dependent, proj;
   bool fetch; /* a texelFetch (SGX_TEX_FETCH) */
   bool pcf; /* a shadow compare (SGX_TEX_PCF): smp .pcf, the reference the
                coordinate's last component, r0 the result */
   unsigned plane; /* SGX_TEX_PLANAR: its plane */
   unsigned dim; /* 2 = 2D, 3 = cube */
   unsigned set; /* non-dependent: the coordinate's texture coordinate set */
   int coord_pa; /* ... and its plain iteration, -1 none */
   /* where the PDS leaves the raw texel (RGBA8, unpacked in place) */
   unsigned pa;
   unsigned lod; /* dependent: 0 none, 1 bias, 2 replace, 3 gradients */
   /* unpacked to F16 (two channels per register), else left as RGBA8 */
   bool f16;
   bool f16coord; /* dependent: F16 coordinates, two per register (smp .f16) */
   bool f16_return; /* returns F16 pairs: pa, pa + 1; dependent: its two
                       destination registers */
   unsigned state; /* dependent: its texture state block (place_constants) */
   /* dependent: its 4 texture state words are the program's, in the
    * temporaries the SAMPLE's op[3] names (a texture_handle source: a 2D
    * array layer's address, the driver's lower_tex_array) */
   bool state_reg;
   /* dependent: the SAMPLE pseudo-instruction (dst raw, coord, lod[, state]) */
   struct sgx_ins *ins;
};

/* USSE2 (the SGX544): sets are laid out, and iterated, in whole register
 * pairs (sgx_compile, assign_io). The TA has no set size of one component,
 * and a DOUTI after one of an odd register count lands a register early, on
 * the pair (sgx544-a31.md, "a fifth iterated register") */
#define SGX_USSE2_SET_COMPS_ALIGN 2u

/* the distinct literal values s2_lit_reads counts (more are not counted: given sa as before) */
#define SGX_LIT_READS_MAX 128u
/* SGX_SO_SA_LIT_READS_FLAG: the most reads a literal may have and still take an sa register of its own */
#define SGX_SA_LIT_READS_MAX 4u
#define SGX_SA_LIT_READS_ENV "SGX_SALIT_READS"

/* SGX_SO_F16_MUL_FLAG: the four-lane F16 multiply's lanes (a pair's four halves) */
#define SGX_F16_MUL_LANES 4u

struct sgx_ctx {
   uint64_t debug; /* enum sgx_debug */
   uint32_t px_cost; /* sgx_shader.px_cost */
   uint64_t debug2; /* enum sgx_debug2 */
   struct nir_shader *nir;
   int64_t start_ns; /* when sgx_compile started (SGX_COMPILE_TIMES) */
   const struct sgx_compile_options *opts;
   const struct sgx_core *core; /* opts->core, or the SGX545 */
   const struct sgx_varyings *vary;
   unsigned stage;
   char *log;
   size_t log_len, log_cap;
   bool failed;
   uint64_t so;    /* enum sgx_so: the superoptimizer's rules in force (sgx_so_env) */
   bool so_folded; /* sgx2_so_identity folded a uniform's value: the program is made for it */

   /* I/O */
   /* register per I/O component: [location * 4 + component] (VARYING_SLOT_* /
    * VERT_ATTRIB_*), -1 none */
   int in_reg[512], out_reg[512];
   /* a split (integer) varying's high halves, per component; -1 none */
   int in_hi[512], out_hi[512];
   /* a varying in memory (sgx_varying.mem), per component: its word in
    * the record, -1 none; and whether it is flat (fragment) */
   int16_t spill_dw[512];
   bool spill_flat[512];
   /* vertex: sgx_ov's first o register; -1 none */
   int spill_ov_out;
   /* the record address - 4 (vertex: this vertex's; fragment: the
    * provoking vertex's, then corners A's and B's), made at entry; -1 none */
   int spill_base, spill_a, spill_b;
#define SGX_SPILL_OV_AT 508 /* in_reg of sgx_ov's components (fragment); USSE2's vertex programs:
                             * in_reg of the record's address, out_reg of sgx_ov's */
#define SGX_IN_HALF                                                            \
   0x10000 /* in_reg: an F16-iterated component, low bits = its half */
#define SGX_IN_U8                                                              \
   0x20000 /* in_reg: a vertex color component, low bits = 4 * pa + it */
#define SGX_ITER_FRAGCOORD 14 /* list A iterator of gl_FragCoord */
   struct sgx_iter iters[16];
   unsigned n_iters;
   unsigned n_pa_inputs;
   /* pds_sample_merge: the texture unit + 1 of the read lower_dep_wrap left to the PDS
    * (sgx2_pds_merge_pick), 0 none */
   unsigned pds_merge_unit;
   unsigned pds_merge_unit2; /* pds_two_samples: the second read's unit + 1, 0 none */
   /* the program was planned with a merged PDS sample (pds_sample_merge): a compile that fails
    * is made again without it (sgx_compile) */
   bool pds_merged;
   /* USSE2: a cheap value read more than once is computed once and kept (sgx_compile_remat), and
    * whether the program has one, so that computing it again at each use gives another program */
   bool keep_uses;
   bool kept_uses;
   /* the NIR has a select chain selfold would fold (sel_fold, sgx_nir.c): made again folded when
    * the pixel program's window is past the full-speed one (usse1_compile) */
   bool sel_chain;
   /* the texture units whose dependent reads' wrap lower_dep_wrap left to the texture unit (bit
    * n: unit n, an axis of it clamping to edge, repeating or mirroring), sgx_shader.dep_hw_clamp */
   uint32_t dep_hw_clamp;
   /* USSE2: 1 + the highest uniform component whose draw value a NIR rewrite took into the program
    * (s2_fold_flip_derivatives, sgx2_so_identity), so that the program's key holds it: the backend
    * counts it read */
   unsigned uniform_dwords_baked;
   /* USSE2 sec_sa: the program's own sa values the draw's secondary writes. The hoisted ones
    * (sgx2_hoist_uniforms) take sa<hoist_sa_base> on, value j in sa<hoist_reg[j]> (each value
    * from an even register, its components in a row), read as the uniform component
    * SGX_HOIST_K_BASE + j and worked out by node hoist_node[j] of hoist[] (its value for the
    * compile's uniforms in hoist_val[j]); the literals follow from sa<sec_lit_base>, at most
    * sec_lit_max of them */
   bool sec_sa;
   /* SGX_SO_WDF_SINK_FLAG: this selection moves the reads' waits later (s2_sink_wdf), made again
    * so for a program past the full-speed window (s2_compile_selections_on) */
   bool wdf_sink;
   unsigned hoist_sa_base, n_hoist_sa;
   /* USSE2 discard: a selection did not split into two phases at its test; the kill goes after
    * the color instead */
   bool kill_split_failed, late_kill;
   /* a dependent read's state quad started the program (state_first), and the retry without that */
   bool state_first, state_late;
   /* the NIR's instructions are numbered already (nir_index_instrs): a selection on a worker
    * thread does not number them again, as the others read them (s2_par_start) */
   bool instrs_indexed;
   uint8_t hoist_reg[SGX_SEC_SA_WIDE_MAX];
   uint32_t hoist_val[SGX_SEC_SA_WIDE_MAX];
   int16_t hoist_node[SGX_SEC_SA_WIDE_MAX];
   struct sgx_hoist_node hoist[SGX_HOIST_NODES_MAX];
   unsigned n_hoist;
   /* SGX_SO_F16_MUL_FLAG: the multiply (NULL none) whose uniform's F16 halves the hoist put in
    * sa<f16_mul_reg> on, lane k of the four-lane multiply's B reading select f16_mul_sel[k] */
   const struct nir_alu_instr *f16_mul;
   unsigned f16_mul_reg;
   uint8_t f16_mul_sel[SGX_F16_MUL_LANES];
   unsigned sec_lit_base, sec_lit_max;
   /* how many of them fit without SGX_SO_SA_LIT_FLAG's values past SGX_SEC_SA_MAX */
   unsigned sec_lit_narrow;
   /* SGX_SO_SA_LIT_READS_FLAG: how many times the NIR reads each literal value (its bits less the
    * sign: a negate is a modifier), counted once a compile (s2_lit_reads), lit_reads_done after */
   bool lit_reads_done;
   unsigned lit_reads_n;
   uint32_t lit_reads_bits[SGX_LIT_READS_MAX];
   uint16_t lit_reads[SGX_LIT_READS_MAX];
   unsigned psize_reg, n_out_regs;
   /* vertex: user clip distances 0..n_clip-1, one fdpc each into
    * o<clip_o + p> and cp<p> */
   unsigned n_clip, clip_o;

   /* NIR def -> value */
   struct sgx_val *vals;
   struct util_dynarray vregs; /* struct sgx_vreg */
   struct list_head ins;
   unsigned n_labels;

   /* uniforms */
   uint8_t const_used[SGX_MAX_CONST_K];
   /* 1 f32 (list C kind 1), 2 f16 (kind 2), 3 c10 (kind 3) */
   uint8_t const_fmt[SGX_MAX_CONST_K];
   int const_slot[SGX_MAX_CONST_K];
   /* bit offset in the slot (f16 0/16, c10 0/10/20) */
   uint8_t const_shift[SGX_MAX_CONST_K];
   /* the first of a lowp vec4 uniform (C10 candidate) */
   uint8_t const_lowp[SGX_MAX_CONST_K];
   /* GLSL precision of the uniform behind constant k (0 unknown) */
   uint8_t const_prec[SGX_MAX_CONST_K];
   /* an integer (1) or boolean (2) uniform's word, uploaded as a float
    * (the map's int_word) */
   uint8_t const_int[SGX_MAX_CONST_K];
   /* dynamically indexed arrays: first constant, constants it spans */
   struct {
      uint16_t k, range;
   } ix_arr[64];
   unsigned n_ix_arr;
   unsigned n_sa; /* slots (constants, then literals) */
   unsigned sa_base;
   /* where the slots live (place_constants): SA slot from sa_base, -1 memory
    * only; with mem_dwords every slot is also block word slot + 1 */
   int slot_sa[SGX_MAX_CONST_MAP];
   unsigned n_sa_phys; /* SA slots used: kept slots, then the bases */
   unsigned mem_dwords;
   unsigned n_mem_bases;
   uint8_t mem_base_sa[SGX_MAX_MEM_BASES]; /* SA slot holding block address + 512 * j */
   uint32_t lit_bits[32];  /* driver_consts: literal slots' values */
   /* ... or, >= 0, the slot is constants k..k+3 packed to BGRA8 (0x12) */
   int lit_packed_k[32];
   int lit_slot[32];
   unsigned n_lits;
   bool lit_off; /* while a register is needed (fmad16 src0) */

   /* fragment */
   struct sgx_ref color[4];
   unsigned color_mask; /* the channels of color[] a store wrote */
   bool has_color;
   struct sgx_ref depth; /* gl_FragDepth */
   bool has_depth;
   bool depth_done; /* emit_depth ran */
   unsigned depth_pa;
   int keep_vreg; /* discard: 1.0 = keep, -1 none */
   bool discards;
   bool keep_pred; /* the single discard wrote p1 (= keep) itself */
   bool p16;       /* mediump in F16 */
   /* emit_alu writes its def, never the register NIR stores it to */
   bool def_dest;
   int face_vreg; /* gl_FrontFacing as made at entry; -1 none */
   /* quad_vote_any: the instance's slot address - 4 and its group's, made
    * at entry; -1 none */
   int group_own, group_base, group_k_reg;
   bool face_int; /* ... as (g16 ^ sa) & 1, read only by selects */
   int face_f32;  /* ... as 1.0 / 0.0 (face_int: made when a select needs it) */
   struct sgx_ins *face_and; /* the and that makes face_int */
   unsigned color_pa;
   struct sgx_sample *samples[SGX_MAX_SAMPLES];
   unsigned n_dep_states; /* place_constants: dependent state blocks */
   unsigned n_samples;

   struct set *skip;        /* NIR instructions the backend doesn't emit */
   struct set *shadow_regs; /* decl_regs read as aliases (find_shadow_regs) */
   /* the color as a lowp C10 expression (emit_c10) */
   struct nir_def *c10_root;
   /* the color is a texel or a vec4 uniform as it is, through conversions
    * (find_color_source): the def the store reads, the texel, the
    * uniform's constant number (-1 none) */
   struct nir_def *color_end;
   struct nir_tex_instr *color_tex;
   int color_k;
   /* emit_color: the raw RGBA8 texel register / the packed literal slot */
   bool has_color_raw, has_color_packed;
   bool color_raw_bgra; /* ... already in the color's byte order */
   struct sgx_ref color_raw;
   /* the one discard's comparison (p1 directly) */
   struct nir_alu_instr *discard_cmp;
   struct hash_table *proj; /* nir_tex_instr -> its projected varying load */
   struct hash_table *efo; /* nir_alu_instr (a chain's root) -> its efo_chain */
   /* nir_if -> the comparison it alone reads, tested into p0 directly */
   struct hash_table *if_cmp;
   /* a varying load only non-dependent samples read -> its set + 1 */
   struct hash_table *sample_set;
   /* nir_tex_instr -> its sgx_sample (a split program's phase 1 reuses a
    * non-dependent one) */
   struct hash_table *tex_sample;
   /* split_phases: the NIR instructions this pass emits (NULL all), and
    * whether it is phase 1's (no feedback nop) */
   struct set *emit_filter;
   bool phase1;

   /* results */
   unsigned n_temps, n_pa;
   struct util_dynarray words; /* flat main program (uint64_t) */
};

void sgx_lower(struct sgx_ctx *c);
void sgx_logf(struct sgx_ctx *c, const char *fmt, ...);
void sgx_fail(struct sgx_ctx *c, const char *fmt, ...);
/* the USSE2 backend (sgx2_compile.c), over sgx_lower()'s NIR */
int sgx2_compile_lowered(struct sgx_ctx *c, struct sgx_shader *out);
bool sgx2_any_discard(struct nir_function_impl *impl);
/* whether a pixel program is made again with fewer registers (s2_slow_window), and whether program a costs less than b
 * (s2_cost); debug2: SGX_COMPILER_DEBUG2's flags */
bool sgx2_past_fast_window(uint64_t debug2, const struct sgx_shader *a);
bool sgx2_better(uint64_t debug2, const struct sgx_shader *a, const struct sgx_shader *b);
bool sgx2_better_fold(uint64_t debug2, const struct sgx_shader *a, const struct sgx_shader *b);
/* the USSE2 backend's liveness checks on hand-built programs (sgx2_compile_test):
 * the number that failed, the first one's description in msg */
unsigned sgx2_liveness_selftest(char *msg, size_t n);
/* pds_sample_merge (sgx2_compile.c): the read the PDS samples beside the other iterations, or
 * NULL; m gets the coordinate's iteration, each other iteration's pa and their registers */
struct sgx2_pds_merge {
   int coord_iter;
   /* pds_two_samples: the second read the PDS samples, NULL none, and its coordinate's iteration */
   struct nir_tex_instr *tex2;
   int coord_iter2;
   unsigned others_regs;
   uint8_t iter_pa[16];
};
struct nir_function_impl;
struct nir_tex_instr *sgx2_pds_merge_pick(const struct sgx_ctx *c, struct nir_function_impl *impl,
                                          struct sgx2_pds_merge *m);
/* a pixel program of several reads that computes with a texel: all dependent (sgx2_compile.c) */
bool sgx2_two_reads_in_arithmetic(const struct sgx_ctx *c, struct nir_function_impl *impl);
bool sgx2_reads_a_cube(const struct sgx_ctx *c, struct nir_function_impl *impl);
bool sgx2_reads_by_state(struct nir_function_impl *impl);
/* a read whose texture state is the program's, not the draw's */
static inline bool
sgx_tex_own_state(const nir_tex_instr *tex)
{
   return nir_tex_instr_src_index(tex, nir_tex_src_texture_handle) >= 0 ||
          (tex->backend_flags & SGX_TEX_LEVEL_STATE);
}
bool sgx2_sample_beside_varyings(const struct sgx_ctx *c, struct nir_function_impl *impl);
int sgx_finish_program(struct sgx_ctx *c, struct sgx_shader *out);
/* the uniform component numbers that name a hoisted value (sgx2_hoist_uniforms): value j is
 * SGX_HOIST_K_BASE + j, past every real component */
#define SGX_HOIST_K_BASE (SGX_MAX_CONST_MAP + 0x100u)
/* sec_sa: hoist the program's uniform expressions into at most budget sa values from sa<base>
 * on (c->hoist_reg); *next_reg is one past the last
 * (sgx2_hoist.c); the number hoisted */
/* SGX_SO_IDENTITY_FLAG: fold x * 1.0 and x + 0.0 by uniform values on the NIR (sgx2_hoist.c); whether
 * anything was folded */
bool sgx2_so_identity(struct sgx_ctx *c);
unsigned sgx_uniform_prec(struct sgx_ctx *c, unsigned k);
unsigned sgx2_hoist_uniforms(struct sgx_ctx *c, unsigned base, unsigned budget,
                             unsigned *next_reg);
int sgx_encode_ins(struct sgx_ctx *c, const struct sgx_ins *i, uint64_t *w);
unsigned sgx_ins_lanes(const struct sgx_ctx *c, const struct sgx_ins *i);
int sgx_encode_lane(struct sgx_ctx *c, const struct sgx_ins *i, unsigned lane, uint64_t *w);

static inline struct sgx_vreg *
sgx_vreg(struct sgx_ctx *c, unsigned i)
{
   return util_dynarray_element(&c->vregs, struct sgx_vreg, i);
}

/* the SA register of uniform constant k / literal i (kept in SA) */
/* SGX_COMPILER_DEBUG flags (sgx_compile.c): each no* flag turns one
 * optimization off, to bisect a miscompile without rebuilding */
enum sgx_debug {
   SGX_DBG_NO_PA = BITFIELD64_BIT(0),
   SGX_DBG_NO_OUT = BITFIELD64_BIT(1),
   SGX_DBG_NO_COALESCE = BITFIELD64_BIT(2),
   SGX_DBG_NO_SPLIT = BITFIELD64_BIT(3),
   SGX_DBG_NO_FOLD = BITFIELD64_BIT(4),
   SGX_DBG_NO_SELFMOV = BITFIELD64_BIT(5),
   SGX_DBG_NO_LIT32 = BITFIELD64_BIT(6),
   SGX_DBG_NO_NARROW16 = BITFIELD64_BIT(7),
   SGX_DBG_NO_MEDIUMP = BITFIELD64_BIT(8),
   SGX_DBG_NO_MINMAX32 = BITFIELD64_BIT(9),
   SGX_DBG_NO_CONDMASK = BITFIELD64_BIT(10),
   SGX_DBG_NO_CSEL1 = BITFIELD64_BIT(11),
   SGX_DBG_NO_CSEL32 = BITFIELD64_BIT(12),
   SGX_DBG_NO_COISSUE = BITFIELD64_BIT(13),
   SGX_DBG_NO_F16_CONST = BITFIELD64_BIT(14),
   SGX_DBG_NO_F16_ITER = BITFIELD64_BIT(15),
   SGX_DBG_UNROLL_EXITS = BITFIELD64_BIT(18),
   SGX_DBG_NO_MASK_BOOL = BITFIELD64_BIT(19),
   SGX_DBG_NO_IF_TEST = BITFIELD64_BIT(20),
   SGX_DBG_KEEP_COORD_ITERS = BITFIELD64_BIT(21),
   SGX_DBG_NO_EFO_CHAIN = BITFIELD64_BIT(22),
   SGX_DBG_NO_F16_SAMPLES = BITFIELD64_BIT(23),
   SGX_DBG_NO_PHASES = BITFIELD64_BIT(24),
   SGX_DBG_NO_CONST_SWAP = BITFIELD64_BIT(25),
   SGX_DBG_NO_PROJ_ALONE = BITFIELD64_BIT(26),
   SGX_DBG_NO_DEP_F16 = BITFIELD64_BIT(27),
   SGX_DBG_NO_INTERLEAVE = BITFIELD64_BIT(28),
   SGX_DBG_FLATTEN_UNIFORM = BITFIELD64_BIT(29),
   SGX_DBG_NO_QUAD_LOOPS = BITFIELD64_BIT(30),
   SGX_DBG_LOOPS = BITFIELD64_BIT(31),
   SGX_DBG_NO_UBO_CLAMP = BITFIELD64_BIT(32),
   SGX_DBG_NO_ANY_LOOPS = BITFIELD64_BIT(33),
   SGX_DBG_G17_COLOR = BITFIELD64_BIT(34),
   SGX_DBG_NO_PAIR_REUSE = BITFIELD64_BIT(47),
   SGX_DBG_NO_PAIR_BCAST = BITFIELD64_BIT(62),
   SGX_DBG_NO_PAIR_LAYOUT = BITFIELD64_BIT(37),
   SGX_DBG_NO_OUT_DIRECT = BITFIELD64_BIT(38),
   SGX_DBG_NO_FALU_SEL = BITFIELD64_BIT(39),
   SGX_DBG_NO_FALU_SPAN = BITFIELD64_BIT(40),
   SGX_DBG_NO_FALU_MASK = BITFIELD64_BIT(41),
   SGX_DBG_NO_LEAN = BITFIELD64_BIT(42),
   SGX_DBG_NO_FMAD4 = BITFIELD64_BIT(43),
   SGX_DBG_NO_FMAD4_REUSE = BITFIELD64_BIT(44),
   SGX_DBG_PAIR_SA = BITFIELD64_BIT(45),
   SGX_DBG_IREGS = BITFIELD64_BIT(46),
   SGX_DBG2_IREGS_CROSS = BITFIELD64_BIT(39),
   SGX_DBG_NO_IREGS = BITFIELD64_BIT(48),
   SGX_DBG_NO_DISCARD = BITFIELD64_BIT(49),
   SGX_DBG_NO_MOVI_GAP = BITFIELD64_BIT(50),
   SGX_DBG_NO_DEP_F32 = BITFIELD64_BIT(53),
   SGX_DBG_NO_ALPHA_OR = BITFIELD64_BIT(54),
   SGX_DBG_NO_COLOR_VEC = BITFIELD64_BIT(55),
   SGX_DBG_NO_SEC_SA = BITFIELD64_BIT(56),
   SGX_DBG_NO_HOIST = BITFIELD64_BIT(57),
   SGX_DBG_NO_COORD_VEC = BITFIELD64_BIT(58),
   SGX_DBG_NO_DEP_HW_CLAMP = BITFIELD64_BIT(59),
   SGX_DBG_NO_COPY_PA = BITFIELD64_BIT(60),
   SGX_DBG_NO_COPY_LANES = BITFIELD64_BIT(61),
   SGX_DBG2_WDF_SINK = BITFIELD64_BIT(40),
   SGX_DBG_NO_DEP_TEMPS = BITFIELD64_BIT(63),
   SGX_DBG_NO_PA_COPY_CACHE = BITFIELD64_BIT(51),
   SGX_DBG_REMAT_EVERY_USE = BITFIELD64_BIT(52),
   SGX_DBG_NO_TEX_COLOR = BITFIELD64_BIT(16),
   SGX_DBG_NO_PACKED_COLOR = BITFIELD64_BIT(17),
};

/* SGX_COMPILER_DEBUG2: the switches past the first word's 64 */
enum sgx_debug2 {
   /* USSE2: an instruction's destination never takes a pair one of its own operands reads for
    * the last time (s2_place) */
   SGX_DBG2_NO_INPLACE = BITFIELD64_BIT(18),
   /* USSE2: a program with dependent reads is scheduled for fewer temporaries only past the
    * window of 28 less its iterated pa, as other programs are (s2_sched_budget) */
   SGX_DBG2_NO_TEX_BUDGET = BITFIELD64_BIT(20),
   /* USSE2: a dependent read's repeat or mirror axis is wrapped in the shader, not by the texture
    * unit (lower_dep_wrap) */
   SGX_DBG2_NO_DEP_HW_WRAP = BITFIELD64_BIT(2),
   /* USSE2: no vreg pair is placed in a pa pair whose iterated value is dead (s2_place), and a
    * dependent read's coordinate shares its texel's run of temporaries as before */
   SGX_DBG2_NO_PA_REUSE = BITFIELD64_BIT(3),
   /* USSE2: vec3 chains stay out of the internal registers, and the wait's h11 is left clear
    * (s2_v4_op, s2_wdf_h11) */
   SGX_DBG2_NO_VEC3_IREGS = BITFIELD64_BIT(4),
   /* USSE2: a nop [nosched] before every dependent read's smp, as before */
   SGX_DBG2_SMP_NOP = BITFIELD64_BIT(5),
   /* USSE2: the wait's h11 left clear whatever the word after it (s2_wdf_h11) */
   SGX_DBG2_NO_WDF_H11 = BITFIELD64_BIT(6),
   /* USSE2: a four-lane internal-register word costs one word in choosing a program (s2_cost) */
   SGX_DBG2_NO_FOUR_COST = BITFIELD64_BIT(7),
   /* USSE2: a uniform read at a run-time index is left to the backend (which refuses it), not
    * made a chain of selects over the elements (uniform_ladder_instr) */
   SGX_DBG2_NO_UNIFORM_LADDER = BITFIELD64_BIT(16),
   /* USSE2: a dependent read's F32 texel comes back as 0-255 (T3 b31 clear) and is scaled by
    * 1/255 in the program, as before (s2_dep_unorm) */
   SGX_DBG2_DEP_F32_SCALE = BITFIELD64_BIT(8),
   /* USSE2: an internal-register multiply of a run by an internal register as one class 0x03
    * word of width 6 (usse2-isa.md "Class 0x03 width 6"), not class 0x01's four-lane form
    * (s2_v4_c03_mul, s2_v4_c03_add); a probe. On the tablet (2026-12-19)
    * sm_jelly's color came out wrong with it and 3D took longer: an operand reading of the
    * oracle decode is off, and the words are no cheaper than class 0x01's */
   SGX_DBG2_C03_FOUR = BITFIELD64_BIT(9),
   /* USSE2: a pixel program keeps its internal-register form when it compiles, not the better of
    * it and the form without (sgx2_compile_lowered); a probe of the four-lane words' cost */
   SGX_DBG2_IREGS_KEEP = BITFIELD64_BIT(10),
   /* USSE2: every word that reads or writes an internal register a scheduling barrier again, as
    * before the internal registers were scheduled (s2_sched_ireg_word); the vec3 chains kept (a probe: the 11 dynamic-indexing
    * cases failed with it as without, 2026-12-19) */
   SGX_DBG2_NO_IREG_SCHED = BITFIELD64_BIT(11),
   /* USSE2: only the four-lane writes and the fmad4 words carry h11, not every word over an
    * internal value's life (s2_ireg_nosched), as before */
   SGX_DBG2_NO_IREG_NOSCHED = BITFIELD64_BIT(12),
   /* USSE2: a dependent read whose texel is the color with some channels constant
    * (vec4(t.rgb, 0.6)) returns F32 and the color is packed from it, as before, not packed U8
    * with the constant bytes masked in (s2_dep_color_k) */
   SGX_DBG2_NO_U8_CONST = BITFIELD64_BIT(13),
   /* USSE2: an fma writing lane 0 alone copies a product operand held in a pair's second
    * register into a pair of its own, as before, not read through the operand's lane select
    * (sela l18, selb l21: lane 0 reads the pair's second register; s2_pair_form) */
   SGX_DBG2_NO_FMA_VY = BITFIELD64_BIT(17),
   /* the fragment program reads two float varyings it only adds as they are, as before, not
    * one varying the vertex program writes as their sum (sgx_vary_sum.c) */
   SGX_DBG2_NO_VARY_SUM = BITFIELD64_BIT(0),
   /* USSE2: no second late order once the copies are coalesced, as before (s2_late_again) */
   SGX_DBG2_NO_LATE_AGAIN = BITFIELD64_BIT(19),
   /* only sums of two whole varyings are read as one, as before, not every linear form with
    * constant coefficients (sgx_vary_sum.c) */
   SGX_DBG2_NO_VARY_LIN = BITFIELD64_BIT(1),
   /* USSE2: the packing may put a varying the program samples at as it is in a set with others,
    * as before, not in a set of its own (sgx_pack_varyings, sgx_varying.coord) */
   SGX_DBG2_NO_COORD_SET = BITFIELD64_BIT(21),
   /* USSE2, the lane select in vertex programs (s2_fma): a vertex program's fma reads a pair's
    * second register through srca's select (sela, l18) too, a probe (wrong on the tablet on an
    * input pa pair); none through srcb's (selb, l21), as before */
   SGX_DBG2_VS_VY_A = BITFIELD64_BIT(22),
   SGX_DBG2_NO_VS_VY_B = BITFIELD64_BIT(23),
   /* USSE2: dead-pa reuse counts an fma's source as its whole pair, as before, not the registers
    * its written lanes read (s2_pa_reuse_extent) */
   SGX_DBG2_NO_FMA_LANES = BITFIELD64_BIT(24),
   /* USSE2: a dependent read's coordinate may go to dead pa when its texel comes back in
    * temporaries (slower on the tablet: s2_emit_dep_tex) */
   SGX_DBG2_DEP_COORD_PA = BITFIELD64_BIT(25),
   /* USSE2: the relocation search places every move from scratch, and both treatments of a testmask
    * are tried without one, as before (slower, the same code: s2_fast_sched) */
   SGX_DBG2_SLOW_SCHED = BITFIELD64_BIT(26),
   /* USSE2: a selection is made for each way of making it, as before, though an earlier one is
    * known to give the same program (s2_tried_same) */
   SGX_DBG2_ALL_TRIES = BITFIELD64_BIT(27),
   /* USSE2: two plain reads used in arithmetic stay the PDS's, packed U8, as before, not
    * dependent reads that return F32 (sgx2_two_reads_in_arithmetic) */
   SGX_DBG2_NO_DEP_TWO = BITFIELD64_BIT(28),
   /* USSE2: the moves that make a dependent read's coordinate skip a quad's uncovered pixels, as
    * before: its level is wrong along triangle edges (s2_mark_helpers) */
   SGX_DBG2_NO_HELPERS = BITFIELD64_BIT(29),
   /* USSE2: a cube map read at a varying is the PDS's, as before: its level is wrong along
    * triangle edges (sgx2_reads_a_cube) */
   SGX_DBG2_CUBE_PDS = BITFIELD64_BIT(30),
   /* USSE2: a discard whose program does not split into two phases at its test is refused, as
    * before, not killed after its color (s2_compile_tries) */
   SGX_DBG2_NO_LATE_KILL = BITFIELD64_BIT(31),
   /* USSE2: a copy is folded into the word that made its value even when one lane of it then reads
    * the register the other lane writes, as before (s2_coal_lane_clash), to measure that form */
   SGX_DBG2_COAL_CROSS_LANE = BITFIELD64_BIT(32),
   /* USSE2: a program whose compile fails is not made again without the merged PDS sample and the
    * internal registers: the failure stands, as before (sgx_compile) */
   SGX_DBG2_NO_FALLBACK = BITFIELD64_BIT(33),
   /* USSE2, for the tests: a program planned with a merged PDS sample fails its layout, as one
    * whose merge cannot keep its rule would (s2_sample_layout; the fallback's test) */
   SGX_DBG2_FAIL_MERGED = BITFIELD64_BIT(34),
   /* USSE2: a word with no nosched bit is moved out of the one internal value's life it is in, as
    * before, not out of the whole run of lives that meet it (s2_ireg_chain); a word moved into the
    * next life of a chain then went back and forth until the move count ran out, and stayed */
   SGX_DBG2_IREG_ONE_LIFE = BITFIELD64_BIT(35),
   /* USSE2: a cheap value read more than once is computed again at each use, as before, also where
    * the registers do not run short (sgx_compile_remat) */
   SGX_DBG2_REMAT_ALWAYS = BITFIELD64_BIT(36),
   /* one wait after a run of uniform array reads (load_global_constant_offset), not one after each */
   SGX_DBG2_MEM_BATCH = BITFIELD64_BIT(37),
   /* USSE2, for the depwrap check: every dependent read of a pixel program with two reads or more is
    * unpacked after its wait and takes the pa of the window's first read again, as a program with more
    * reads than the window does past it (s2_emit_dep_tex) */
   SGX_DBG2_DEP_WRAP = BITFIELD64_BIT(38),
   /* a fragment loop whose pixels leave at different trips and that has no bound runs until none of its
    * quad's four does, as vertex loops do (an experiment, #279; the upstream SGX_COMPILER_DEBUG bit 35
    * is SGX_DBG_NO_PAIR_REUSE here, every one of that word's 64 bits being taken) */
   SGX_DBG_FS_ANY_LOOPS = BITFIELD64_BIT(35),
   /* every quad vote shares the group's flags through memory, even while the instance that decides
    * still runs (upstream SGX_COMPILER_DEBUG bit 36, SGX_DBG_NO_PAIR_BCAST here) */
   SGX_DBG_NO_VOTE_SKIP = BITFIELD64_BIT(36),
   /* USSE2: sin and cos lowered before the optimization loop, as on the other cores, not after
    * it (sgx2_sincos_late) */
   SGX_DBG2_SINCOS_EARLY = BITFIELD64_BIT(41),
   /* USSE2: every program scheduled, none given the order remembered for the same words
    * (s2_sched_memo_key) */
   SGX_DBG2_NO_SCHED_MEMO = BITFIELD64_BIT(42),
   /* USSE2: a program with a remembered order is scheduled anyway, and a remembered order that
    * is not the one made is printed */
   SGX_DBG2_SCHED_CHECK = BITFIELD64_BIT(43),
   /* USSE2: a large pixel program's selections made one after another on the compiling thread,
    * as before, not beside each other on worker threads (s2_compile_selections) */
   SGX_DBG2_SERIAL_TRIES = BITFIELD64_BIT(44),
   /* USSE2: a pixel program chosen by the old guessed window steps (past 36, and past 24 with
    * dependent reads, nine fifths), not the measured window rule of 2026-12-26 (s2_cost) */
   SGX_DBG2_OLD_WINDOW_COST = BITFIELD64_BIT(45),
   /* USSE2: a select between two floats on a float comparison stays the integer mask select
    * (usse2_float_select_instr) */
   SGX_DBG2_INT_SELECT = BITFIELD64_BIT(46),
   /* USSE2: a test operand copied into lane 0 of a pair is copied again at every test, not
    * read again from the block's copy (s2_lane0_r) */
   SGX_DBG2_NO_LANE0_REUSE = BITFIELD64_BIT(47),
   /* USSE2: a dword a load from memory, not a pair (s2_emit_load_global) */
   SGX_DBG2_DWORD_LOADS = BITFIELD64_BIT(48),
   /* USSE2: a two-lane dot product as a movi into i0 and an fdp3 (s2_dot), not one fdp2 (class 0x01
    * sub-op 7, usse2-isa.md "fdp2"), which is the default */
   SGX_DBG2_NO_FDP2 = BITFIELD64_BIT(49),
   /* Vulkan: a dispatch with atomics on buffers runs every workgroup in turn in one pixel, as before, not an
    * invocation a pixel with each atomic under the GPU's lock (lock and release, usse2-isa.md;
    * sgxv_compute.c) */
   SGX_DBG2_SERIAL_ATOMICS = BITFIELD64_BIT(50),
   /* USSE2: a pixel program with dependent reads keeps its values out of dead pa, in
    * temporaries only (s2_no_pa_reuse), a probe: a late write to a pa register of such a program
    * can come out in other pixels (usse2-isa.md "Late pa writes in dependent-read programs"),
    * but the guard's programs grow (terrain's window 48 -> 60, Weston's YUV ones 4 words) */
   SGX_DBG2_DEP_NO_PA_REUSE = BITFIELD64_BIT(51),
   /* USSE2, probes of the late pa write: a pixel program with dependent reads keeps the values
    * it first writes after its last (deplatenopa) or its first (depmidnopa) dependent read out of
    * dead pa, the earlier ones may still go there (s2_pa_reuse_scan) */
   SGX_DBG2_DEP_LATE_NO_PA = BITFIELD64_BIT(52),
   SGX_DBG2_DEP_MID_NO_PA = BITFIELD64_BIT(53),
   SGX_DBG2_DEP_PRE_ONLY_PA = BITFIELD64_BIT(55),
   /* a GL ES 3 program's a >= b as the test of a - b, as before, not by the max of the two
    * (inf_cmp_instr's exact_ge, the default since gl9g: the test finds a difference below the
    * smallest normal zero and inf - inf NaN, so step(edge, x) was wrong at both) */
   SGX_DBG2_NO_EXACT_GE = BITFIELD64_BIT(54),
   /* USSE2: a pixel program one of whose dependent reads carries its own level of detail (a bias,
    * a LOD or gradients: the level reads of a mipmapped shadow lookup, sgx_palate's) keeps
    * dead-pa reuse from its first dependent read on, as before, not deppreonlypa's rule, the
    * default for such a program since gl10g (s2_pa_reuse_scan; the late pa write corrupted about
    * 1,700 pixels in 300 frames of sgx_palate on the S4 and none with the rule; glmark2's and
    * Weston's dependent reads carry no LOD, and none of their programs changes) */
   SGX_DBG2_LOD_PA_REUSE = BITFIELD64_BIT(56),
};

static inline bool
sgx_debug(const struct sgx_ctx *c, uint64_t flag)
{
   return (c->debug & flag) != 0;
}

static inline bool
sgx_debug2(const struct sgx_ctx *c, uint64_t flag)
{
   return (c->debug2 & flag) != 0;
}

/* SGX_COMPILER_DEBUG2 from the environment (sgx_compile.c), for passes before sgx_compile */
uint64_t sgx_debug2_env(void);

/*
 * USSE2 rules found by the superoptimizer (the superopt run of 2026-12-27 and superopt2), each its own flag
 * so that it can be turned on or off alone. SGX_COMPILER_SO=a,b turns rules on, =noa turns a default
 * one off, =none turns them all off (sgx_so_env). A rule's _FLAG is its bit in sgx_ctx.so; its
 * SGX_SO_OFF_SHIFT copy is the "no" name's bit in the environment's set.
 */
enum sgx_so {
   /* an F16 texel's second register (blue, alpha) read in place by its conversion moves, not copied
    * to a pair of its own first (the second operand's pair field, probes3) */
   SGX_SO_CVT_SECOND_FLAG = BITFIELD64_BIT(0),
   /* each channel of an F16 texel converted straight into its lane of one four-register run per
    * sample (the conversion's write mask on lane 1 for y and w), so that a pair word reads two
    * channels with no copy (s2_f16_channel_lane) */
   SGX_SO_CVT_LANE_FLAG = BITFIELD64_BIT(1),
   /* a float multiply by a uniform of value 1.0, or an add of one of 0.0, in a program made for its
    * uniform values, is a copy of the other operand (sgx2_so_identity, s2_falu_identity) */
   SGX_SO_IDENTITY_FLAG = BITFIELD64_BIT(2),
   /* the color pack and folded copies may read pa (probes3: every pack from pa works) */
   SGX_SO_PACK_PA_FLAG = BITFIELD64_BIT(3),
   /* a second texture read with the same coordinate reuses the first read's coordinate copy */
   SGX_SO_COORD_REUSE_FLAG = BITFIELD64_BIT(6),
   /* reads issued back to back share one wait (s2_so_wait_group) */
   SGX_SO_WAIT_GROUP_FLAG = BITFIELD64_BIT(7),
   /* a color that is the one sample's F16 texel, in any channel order, is one pack from its F16
    * halves (h9-11 = 5), not a conversion per channel and a pack (s2_color_f16_pack; hardware:
    * superopt3 probe f16 round 4) */
   SGX_SO_PACK_F16_FLAG = BITFIELD64_BIT(8),
   /* a limm of a literal its register already holds from an earlier limm in the same straight run,
    * nothing written to the register between, is dropped, after allocation (s2_so_lit_reuse) */
   SGX_SO_LIT_REUSE_FLAG = BITFIELD64_BIT(9),
   /* a pixel program's own sa values (hoisted uniform values and the pair classes' literals) may
    * number up to SGX_SEC_SA_WIDE_MAX with the secondary's other values, where the driver's
    * secondary writes that many (sgx_compile_options.sec_sa_wide), not SGX_SEC_SA_MAX: more
    * literals read from sa, fewer limms (s2_plan_sec_sa) */
   SGX_SO_SA_LIT_FLAG = BITFIELD64_BIT(10),
   /* a non-blended color copied whole into pa0 by the word before the move to o0 (a texel's
    * register, a value in r) is moved to o0 from where it was, the copy dropped, after
    * allocation (s2_so_copy_fold) */
   SGX_SO_COPY_FOLD_FLAG = BITFIELD64_BIT(11),
   /* a non-blended color packed into pa0 by the word before the move to o0 is packed into o0
    * by that word with h18 set, which ends the program there (usse2-isa.md: h18 ends the program
    * in the pack), and the move is dropped (s2_so_pack_end) */
   SGX_SO_PACK_END_FLAG = BITFIELD64_BIT(12),
   /* a literal the program reads more than SGX_SA_LIT_READS_MAX times (SGX_SALIT_READS overrides) is
    * not given one of salit's sa registers past SGX_SEC_SA_MAX values: an sa operand costs issue time on every read (Fire,
    * superopt6 satime: fma r, sa, sa +0.22 of a word, fmul r, sa +0.22, fma r, sa, r +0.06), a limm
    * one word once (s2_lit) */
   SGX_SO_SA_LIT_READS_FLAG = BITFIELD64_BIT(13),
   /* a pixel program whose window is past the full-speed one (S2_COST_FULL_SPEED_WINDOW_REGS) with
    * salit's literals past SGX_SEC_SA_MAX values is selected again with SGX_SEC_SA_MAX of them, and
    * that one kept: glmark2 terrain (window 52 and 56) ran +1.3% slower with 23 (A31, superopt6 and
    * superopt7), the small windows of bump_normals and y_u_v -7% and -12% faster
    * (s2_compile_selections_on) */
   SGX_SO_SA_LIT_WINDOW_FLAG = BITFIELD64_BIT(14),
   /* a mediump color that is the one sample's F16 texel times a mediump uniform (glmark2's
    * terrain_overlay, opacity * texel) is one four-lane F16 multiply (class 0x02 fmul16) into the
    * texel's own pair and the F16 pack, the uniform's F16 halves hoisted to sa (sgx2_f16_mul_find,
    * sgx_hoist_eval of pack_half_2x16_split), not four conversions, two multiplies and a pack. The
    * product is the F16 one: within mediump's precision, not highp's */
   SGX_SO_F16_MUL_FLAG = BITFIELD64_BIT(15),
   /* a dependent read's wait later: the words after its wdf that need nothing of the read go
    * between the smp and the wdf (s2_sink_wdf, SGX_COMPILER_DEBUG=wdfsink's pass), for a read whose
    * coordinate and state are pa and sa (no temporary the allocator could give to a word that now
    * runs while the read is in flight), and only in a program past the full-speed window (made
    * again so): sgx544-timing.md has a read cost nothing beyond its words at a window of 48 or
    * less, and ideas_logo_shadow (a small window) ran 2.4% slower sunk on the S4. glmark2 terrain
    * (window 56, five reads each waited for at once) went from 430.7 to 387.5 ms on the A31 and
    * 269.8 to 243.4 on the S4 (superopt7) */
   SGX_SO_WDF_SINK_FLAG = BITFIELD64_BIT(16),
   /* a four-lane word's run that is copied to registers of its own (its values not one pair-aligned
    * run) with the same negate and absolute value on every lane is copied plain and the modifiers
    * kept on the run's operand (s2_v4_run), not a limm of the sign mask and an xor (or and, or) a
    * lane: glmark2 terrain's mix() copied two negated texels so, eight limms and eight xors */
   SGX_SO_RUN_NEG_FLAG = BITFIELD64_BIT(17),
   /* litreuse takes the sign and magnitude masks of a negate, absolute value or copy (s2_copy) for
    * the literals they are, also where a uniform's value (or its negation) has the same bits: a
    * 0.0 uniform's negation is the sign mask 0x80000000 (s2_so_lit_reuse) */
   SGX_SO_LIT_MASK_FLAG = BITFIELD64_BIT(18),
   /* a fifth dependent read's texture state in sa (sa16-19 past four reads' quads), from the draw's
    * secondary as the others', not four limms into temporaries held from the program's start to
    * its smp: glmark2 terrain has five reads (s2_dep_quads_max) */
   SGX_SO_DEP_QUAD5_FLAG = BITFIELD64_BIT(19),
   /* wdfsink may move words that read or write pa under a read (rounds 7 and before; off by
    * default since superopt8, 1% faster on glmark2 terrain on all three devices): off, such a
    * word stays after the wait and the moved words keep out of dead pa (s2_sink_wdf) */
   SGX_SO_WDF_SINK_PA_FLAG = BITFIELD64_BIT(20),
   /* after allocation, a dependent read whose coordinate was copied into its pa pair reads the
    * copies' source pair instead, and the copies go (s2_so_coord_prop) */
   SGX_SO_COORD_PROP_FLAG = BITFIELD64_BIT(21),
   /* a program with more reads than the pa window (dep_eager) also takes temporaries for an F32
    * read's coordinate and texel (s2_dep_temps_ok), not a pa pair it copies the texel out of */
   SGX_SO_EAGER_TEMPS_FLAG = BITFIELD64_BIT(22),
   /* coordprop for a 2D read with a bias (its bias pair is an operand of its own, left where it
    * is). Not a cube (mipmapped seamless cube reads went wrong on the S4) nor an explicit lod
    * nor gradients (s2_so_coord_prop) */
   SGX_SO_COORD_PROP_X_FLAG = BITFIELD64_BIT(23),
   /* a chain of selects nested one in another (an unrolled loop's breaks after if-conversion:
    * sel(c0, sel(c1, sel(c2, ..), y1), y0), evaluated from the inside out, so every value the
    * chain picks from is live to its end) is made again front to back: the value so far and a
    * "not yet picked" condition, one select and one and/or a step, each value taken where it is
    * made. The same value on every input; one more word a step (sgx_nir.c sel_fold) */
   SGX_SO_SEL_FOLD_FLAG = BITFIELD64_BIT(24),
   /* an fma's factors are swapped where the swap needs fewer copy words in all, not only where
    * srca cannot take the first without a copy and can take the second (s2_fma) */
   SGX_SO_FMA_SWAP_FLAG = BITFIELD64_BIT(25),
   /* coordprop for an implicit-LOD cube read of a pixel input's own iterated pa (its three
    * copies go), the read placed at an even word: a nop before it where it would be at an odd
    * one, which picks the wrong level for some quads with a LINEAR minification on the A31, the
    * S4 and the Fire (usse2-isa.md "The cube form and the read's word index"; s2_so_coord_prop,
    * s2_place_even). On by default since superopt11 */
   SGX_SO_COORD_PROP_CUBE_FLAG = BITFIELD64_BIT(26),
   /* the special "none": every rule off */
   SGX_SO_NONE_FLAG = BITFIELD64_BIT(31),
};

#define SGX_SO_OFF_SHIFT 32u
/* the rules on by default: each measured better on the A31, the S4 and the Fire with the same pixels
 * and no dEQP or CTS sample lost (the superopt2 run of 2026-12-27; Weston's rgba surface at
 * view_alpha 1.0: 12.5 -> 3.1 ms for eight 512 x 512 draws on the A31; litreuse, salit at
 * SGX_SEC_SA_WIDE_DEFAULT, copyfold and packend: the superopt5 run of 2026-12-28; wdfsink and f16mul:
 * the superopt7 run of 2026-12-28, terrain -7% and terrain_overlay -57% on the A31 and the S4;
 * salitreads and salitwindow with the wide secondary (SGX_SEC_SA_WIDE_DEFAULT), and litmask:
 * the superopt8 run of 2026-12-28, bump_normals -6%, y_u_v -12%, rgba_matrix -2% on all three;
 * coordprop, eagertemps and wdfsinkpa off: the same README, glmark2 terrain -5% for coordprop,
 * -1% for nowdfsinkpa and -63% (A31) for eagertemps, its window 60 -> 48 under the 52 step;
 * coordpropx: the superopt9 run of 2026-12-28, a bias read 7 -> 5 words, -27% S4, -28% Fire) */
#define SGX_SO_DEFAULT_MASK                                                                         \
   (SGX_SO_CVT_SECOND_FLAG | SGX_SO_CVT_LANE_FLAG | SGX_SO_IDENTITY_FLAG | SGX_SO_PACK_PA_FLAG |      \
    SGX_SO_COORD_REUSE_FLAG | SGX_SO_PACK_F16_FLAG | SGX_SO_LIT_REUSE_FLAG | SGX_SO_SA_LIT_FLAG |  \
    SGX_SO_COPY_FOLD_FLAG | SGX_SO_PACK_END_FLAG | SGX_SO_WDF_SINK_FLAG | SGX_SO_F16_MUL_FLAG |     \
    SGX_SO_SA_LIT_READS_FLAG | SGX_SO_SA_LIT_WINDOW_FLAG | SGX_SO_LIT_MASK_FLAG |                \
    SGX_SO_COORD_PROP_FLAG | SGX_SO_EAGER_TEMPS_FLAG | SGX_SO_COORD_PROP_X_FLAG |          \
    SGX_SO_SEL_FOLD_FLAG | SGX_SO_FMA_SWAP_FLAG | SGX_SO_COORD_PROP_CUBE_FLAG)

/* SGX_COMPILER_SO from the environment, as the set of rules in force (sgx_compile.c) */
uint64_t sgx_so_env(void);

static inline bool
sgx_so(const struct sgx_ctx *c, uint64_t flag)
{
   return (c->so & flag) != 0;
}

/* the driver's copy of a uniform array (sgx_nir.c uniform_mem_instr): read only, and the address inside
 * the copy whatever the index, so a pixel program reads it too, also for a pixel that is not covered */
static inline bool
sgx_is_uniform_mem(nir_instr *instr)
{
   return instr && instr->type == nir_instr_type_intrinsic &&
          nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_load_global_constant_offset;
}

static inline unsigned
sgx_const_sa(const struct sgx_ctx *c, unsigned k)
{
   return c->sa_base + c->slot_sa[c->const_slot[k]];
}

static inline unsigned
sgx_lit_sa(const struct sgx_ctx *c, unsigned i)
{
   return c->sa_base + c->slot_sa[c->lit_slot[i]];
}

#endif
