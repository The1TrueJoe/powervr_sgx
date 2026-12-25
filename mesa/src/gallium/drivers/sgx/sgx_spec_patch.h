/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * A USSE2 program made again for new uniform values without the compiler
 * (SGX_DEBUG=specpatch).
 *
 * The SGX544's draws have no SA load yet, so the compiler puts each uniform
 * component a program reads into a limm of its value (sgx2_compile.c
 * s2_uniform, uniform_immediates), and sgx_usse2_specialize compiles the
 * program again from its NIR whenever a value changes: about 1.3 million
 * host instructions a program, which kept glmark2's pulsar CPU-bound.
 *
 * The values only reach the program as limm immediates, possibly with a
 * sign modifier folded in (s2_k_bits).  The program's compiled shape depends
 * on the values through a small set of classes: the constants the compiler
 * treats specially (1.0 folds a multiply away, gl_PointSize is clamped above
 * 511.0, zero and denormals, infinities and NaNs), and which values are equal
 * or negated equal (the compiler broadcasts equal lanes and reuses copies of
 * equal constants: s2_copy_lanes, s2_copy_find).  Only the special constants
 * are shared that way: every other value is its component's own in the
 * program (sgx_compile_options.uniform_distinct), so which of them happen to
 * be equal does not change it (a rotating matrix's entries that are equal in
 * some frames and an ulp apart in others made a new signature each time).  A
 * value set's signature is, for each uniform component the program reads, its
 * value class and, for a special constant, the equality class of its
 * magnitude.  Two value sets with the same signature compile to the same
 * program shape with the literals in the same words.
 *
 * For a new signature the program is compiled twice with two different value
 * sets of that signature (fresh distinct non-special magnitudes for every
 * generic class, keeping equal or negated components equal in magnitude and
 * special components at their special value).  The words that differ between
 * the two compiles are the limms of uniform components.  Each such word is
 * matched to one component k and one fold (as is, negated, absolute, negated
 * absolute), modulo components and folds that produce the same bits for every
 * value of the signature (same magnitude class and same resulting sign).  A
 * program whose words differ in any other way between probes (a value that
 * changes the code's shape, or a folded expression of values) gets no
 * template, and keeps being compiled.
 *
 * A component whose value has changed while the program was kept is moving
 * (sgx_pipe_shader spec.dyn): its class in the signature is
 * SGX_SPEC_CLASS_DYN whatever its sign and whether it is a special constant,
 * and it is its own value to the compiler.  Its probes are positive in A and
 * negative in B, so the template's fold for it holds for both signs; a
 * special constant patched into its limm is a value like any other.  Without
 * this a time uniform passing 0.25, 0.5 or 0.75 and a rotation's sines
 * changing sign each made a new signature: two probe compiles and a compile
 * on the draw thread, a stall of 70 to 110 ms in the frame.  When such a
 * template's shape is not the program's (the program was made for values
 * that folded), the program is made once for the template's probe values and
 * patched from then on.  SGX_DEBUG=nospecdyn: every value keeps its class.
 *
 * Templates are cached per program by signature (LRU, SGX_SPEC_MAX_TEMPLATES).
 * A signature whose probes fail verification is cached as non-patchable and
 * compiled normally.  SGX_DEBUG=specpatchcheck compiles the program again for
 * the actual values of every patched program and compares its words.
 */

#ifndef SGX_SPEC_PATCH_H
#define SGX_SPEC_PATCH_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* how a uniform component's bits reach the immediate (s2_k_bits's folds) */
enum sgx_spec_fold {
   SGX_SPEC_FOLD_NONE,
   SGX_SPEC_FOLD_NEG,      /* the sign flipped */
   SGX_SPEC_FOLD_ABS,      /* the sign cleared */
   SGX_SPEC_FOLD_NEG_ABS,  /* the sign set */
   SGX_SPEC_FOLDS,
};

/* the probe value sets a template is built from: two value sets of one signature */
#define SGX_SPEC_PROBE_A 0u
#define SGX_SPEC_PROBE_B 1u
#define SGX_SPEC_PROBES  2u
/* the bits of a limm's immediate */
#define SGX_SPEC_IMM_BITS 32u
/* templates kept per program (LRU) and the most uniform components a signature covers */
#define SGX_SPEC_MAX_TEMPLATES 8u
#define SGX_SPEC_MAX_VALUES    512u
/* a program stops looking for templates once it has built this many and they served fewer
 * than this many patches each (sgx_usse2_specialize) */
#define SGX_SPEC_GIVE_UP_BUILDS            16u
#define SGX_SPEC_GIVE_UP_PATCHES_PER_BUILD 4u

/* a uniform component's value class (see the file comment): exact special constants get their
 * own class, from SGX_SPEC_CLASS_SPECIAL_FIRST on, in spec_special_bits[]'s order */
#define SGX_SPEC_CLASS_GENERIC_POS      0u
#define SGX_SPEC_CLASS_GENERIC_NEG      1u
#define SGX_SPEC_CLASS_DENORM_POS       2u
#define SGX_SPEC_CLASS_DENORM_NEG       3u
#define SGX_SPEC_CLASS_INF_NAN_POS      4u
#define SGX_SPEC_CLASS_INF_NAN_NEG      5u
#define SGX_SPEC_CLASS_OVER_MAX_POS     6u /* positive, above the gl_PointSize clamp */
#define SGX_SPEC_CLASS_OVER_MAX_NEG     7u
#define SGX_SPEC_CLASS_SPECIAL_FIRST    8u
/* a component whose value has changed since the program was made (sgx_spec_signature_build_dyn):
 * any finite normal value or special constant of either sign, its own group.  Its probes are a
 * positive value in probe A and a negative one in probe B, so a template for it holds for both
 * signs, and the special constants it may take are patched in as values like any other */
#define SGX_SPEC_CLASS_DYN              0xffu

/* one component of a signature: its value class and the equality class of its magnitude */
struct sgx_spec_comp {
   uint8_t cls;
   uint16_t group;
};

/* the signature of a value set: n_values components' classes and magnitude groups */
struct sgx_spec_signature {
   unsigned n_values;
   unsigned n_groups;
   struct sgx_spec_comp *comp;
};

/* one patched word: instruction `word` holds component k's bits, folded */
struct sgx_spec_reloc {
   uint32_t word;
   uint16_t k;
   uint8_t fold;
};

/* one probe compile: the values it was given and the words it made */
struct sgx_spec_probe {
   const uint32_t *values;
   unsigned n_values;
   const uint64_t *code;
   unsigned n_code;
   /* a hash of everything else about the program (its registers, outputs,
    * iterations): probes whose shapes differ give no template */
   uint64_t shape;
};

/* a template for one signature (also a cache entry, present when it has a signature) */
struct sgx_spec_patch {
   bool present; /* a cache entry: sig is valid (ok or marked non-patchable) */
   bool ok;      /* a template was built and verified for sig */
   struct sgx_spec_signature sig;
   uint64_t *code; /* the program, each patched word's immediate zero */
   unsigned n_code;
   unsigned n_out; /* a vertex program's output registers (the upload's) */
   unsigned phase1; /* a discarding pixel program's phase 1 (its phas.i target, the upload's) */
   unsigned n_values; /* the components the signature covers */
   struct sgx_spec_reloc *relocs;
   unsigned n_relocs;
   /* the probes' program shape (the driver's hash: it patches only a program of that shape) */
   uint64_t shape;
   /* where each immediate bit lies in a limm's word (sgx_spec_limm_place) */
   uint64_t place[SGX_SPEC_IMM_BITS];
   uint64_t last_use; /* LRU stamp within the cache */
};

/* a program's templates, by signature (SGX_SPEC_MAX_TEMPLATES, LRU) */
struct sgx_spec_patch_cache {
   struct sgx_spec_patch entries[SGX_SPEC_MAX_TEMPLATES];
   uint64_t use_clock;
};

/* Whether a value is one of the special constants the compiler treats alike
 * wherever it is (a value class of its own, shared between components); every
 * other value is its component's own (sgx_compile_options.uniform_distinct). */
bool sgx_spec_value_exact(uint32_t bits);

/* The signature of values[0 .. n_values) (malloc'd in *sig).  False if too
 * many components or no memory. */
bool sgx_spec_signature_build(const uint32_t *values, unsigned n_values,
                              struct sgx_spec_signature *sig);
/* The same with the components dyn[k] marks (NULL: none) in SGX_SPEC_CLASS_DYN when their value
 * is a normal number or a special constant (above gl_PointSize's clamp too when over_max_dyn),
 * so a value set of a program whose values move is one signature whatever their signs and
 * whichever of them pass through a special constant (a time at 0.25 or 0.5, a sine at 0 or 1).
 * A marked component that is a denormal, an infinity or a NaN keeps its own class. */
bool sgx_spec_signature_build_dyn(const uint32_t *values, unsigned n_values, const uint8_t *dyn,
                                  bool over_max_dyn, struct sgx_spec_signature *sig);
/* whether sig has a SGX_SPEC_CLASS_DYN component */
bool sgx_spec_signature_has_dyn(const struct sgx_spec_signature *sig);
void sgx_spec_signature_free(struct sgx_spec_signature *sig);
bool sgx_spec_signature_equal(const struct sgx_spec_signature *a,
                              const struct sgx_spec_signature *b);

/* The probe values for probe p (SGX_SPEC_PROBE_*), sig->n_values of them,
 * generated from the signature: every generic class gets a fresh distinct
 * non-special magnitude, equal or negated components keep one magnitude, and
 * special components stay at their special value.  False if the signature
 * cannot be generated. */
bool sgx_spec_probe_values(const struct sgx_spec_signature *sig, unsigned p, uint32_t *values);

void sgx_spec_patch_cache_init(struct sgx_spec_patch_cache *c);
void sgx_spec_patch_cache_free(struct sgx_spec_patch_cache *c);
/* an entry for sig (updating its LRU stamp), or NULL if none is cached */
struct sgx_spec_patch *sgx_spec_patch_cache_lookup(struct sgx_spec_patch_cache *c,
                                                   const struct sgx_spec_signature *sig);
/* a slot for sig (evicting the LRU entry when full), present with ok false; NULL on memory
 * failure.  The signature is copied into the entry. */
struct sgx_spec_patch *sgx_spec_patch_cache_insert(struct sgx_spec_patch_cache *c,
                                                   const struct sgx_spec_signature *sig);

/* A template from the probes (SGX_SPEC_PROBES of them, in SGX_SPEC_PROBE_*
 * order) for t->sig: true and *t filled (its code and relocs malloc'd), or
 * false with the reason in *why (t keeps its signature and is non-patchable). */
bool sgx_spec_patch_build(const struct sgx_spec_probe *probes, struct sgx_spec_patch *t,
                          const char **why);

/* The program for values (at least t->n_values of them) into out (t->n_code
 * words). */
void sgx_spec_patch_apply(const struct sgx_spec_patch *t, const uint32_t *values, uint64_t *out);

/* Free a template's code and relocs (keeping its signature and cache place). */
void sgx_spec_patch_clear(struct sgx_spec_patch *t);
void sgx_spec_patch_free(struct sgx_spec_patch *t);

/* bits as the fold leaves them */
uint32_t sgx_spec_fold_bits(enum sgx_spec_fold fold, uint32_t bits);
/* where a limm's immediate lies in its word: the word's bits for imm, with
 * every other field zero (the immediate's fields are a fixed scatter, so
 * word ^ place(old) ^ place(new) moves a limm from old to new) */
uint64_t sgx_spec_limm_place(uint32_t imm);
/* the limm *word's immediate, from old to new; false (the word as it was) if a limm's immediate is
 * not a fixed scatter of its bits */
bool sgx_spec_limm_rewrite(uint64_t *word, uint32_t old, uint32_t new_bits);

#ifdef __cplusplus
}
#endif

#endif
