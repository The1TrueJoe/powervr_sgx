/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/* A USSE2 program's uniform immediates patched in place (sgx_spec_patch.h) */

#include <stdlib.h>
#include <string.h>

#include "c11/threads.h"
#include "util/macros.h"

#include "sgx2_isa.h"
#include "sgx544_words.h"
#include "sgx_spec_patch.h"

/* an f32's sign bit, exponent and mantissa fields */
#define SPEC_F32_SIGN_SHIFT     31u
#define SPEC_F32_SIGN_FLAG      BIT(SPEC_F32_SIGN_SHIFT)
#define SPEC_F32_EXP_SHIFT      23u
#define SPEC_F32_EXP_MASK       GENMASK(30, SPEC_F32_EXP_SHIFT)
#define SPEC_F32_MANTISSA_MASK  GENMASK(SPEC_F32_EXP_SHIFT - 1, 0)
#define SPEC_F32_MAGNITUDE_MASK GENMASK(30, 0)
#define SPEC_F32_EXP_BIAS       127u
/* exponent 0 is zero or denormal, 0xff infinity or NaN */
#define SPEC_F32_EXP_ZERO       0u
#define SPEC_F32_EXP_INF_NAN    0xffu

/*
 * f32 values the compiler or its NIR lowering treats specially: the
 * constants in sgx2_compile.c (S2_F32_ZERO_BITS, S2_F32_ONE_BITS,
 * S2_F32_HALF_BITS, S2_F32_2M16_BITS, S2_F32_2P16_BITS, S2_F32_NEG_2P16_BITS,
 * S2_F32_2P23_BITS, S2_F32_NEG_ZERO_BITS, S2_POINT_SIZE_MAX_BITS), the small
 * immediates sgx_nir.c inserts (0.75, 1.0, -1.0, 2.0, -2.0, 4.0) and a few
 * common ones (0.25, pi).  A uniform value equal to one of these can take a
 * different path: 1.0 folds a multiply away (s2_src_is_one), gl_PointSize is
 * clamped at 511.0 (s2_vertex_output), and a constant equal to another
 * constant can be broadcast or reused (s2_copy_lanes, s2_copy_find).
 */
#define SPEC_F32_ZERO_BITS            0x00000000u /* +0.0 */
#define SPEC_F32_NEG_ZERO_BITS        0x80000000u /* -0.0 */
#define SPEC_F32_ONE_BITS             0x3f800000u /* 1.0 */
#define SPEC_F32_NEG_ONE_BITS         0xbf800000u /* -1.0 */
#define SPEC_F32_HALF_BITS            0x3f000000u /* 0.5 */
#define SPEC_F32_NEG_HALF_BITS        0xbf000000u /* -0.5 */
#define SPEC_F32_TWO_BITS             0x40000000u /* 2.0 */
#define SPEC_F32_NEG_TWO_BITS         0xc0000000u /* -2.0 */
#define SPEC_F32_QUARTER_BITS         0x3e800000u /* 0.25 */
#define SPEC_F32_NEG_QUARTER_BITS     0xbe800000u /* -0.25 */
#define SPEC_F32_THREE_QUARTERS_BITS  0x3f400000u /* 0.75 */
#define SPEC_F32_NEG_THREE_QUARTERS_BITS 0xbf400000u /* -0.75 */
#define SPEC_F32_FOUR_BITS            0x40800000u /* 4.0 */
#define SPEC_F32_NEG_FOUR_BITS        0xc0800000u /* -4.0 */
#define SPEC_F32_2M16_BITS            0x37800000u /* 2^-16 */
#define SPEC_F32_NEG_2M16_BITS        0xb7800000u /* -2^-16 */
#define SPEC_F32_2P16_BITS            0x47800000u /* 2^16 */
#define SPEC_F32_NEG_2P16_BITS        0xc7800000u /* -2^16 */
#define SPEC_F32_2P23_BITS            0x4b000000u /* 2^23 */
#define SPEC_F32_NEG_2P23_BITS        0xcb000000u /* -2^23 */
#define SPEC_F32_PI_BITS              0x40490fdbu /* pi */
#define SPEC_F32_NEG_PI_BITS          0xc0490fdbu /* -pi */
#define SPEC_F32_POINT_SIZE_MAX_BITS  0x43ff8000u /* 511.0: gl_PointSize's clamp */

static const uint32_t spec_special_bits[] = {
   SPEC_F32_ZERO_BITS,
   SPEC_F32_NEG_ZERO_BITS,
   SPEC_F32_ONE_BITS,
   SPEC_F32_NEG_ONE_BITS,
   SPEC_F32_HALF_BITS,
   SPEC_F32_NEG_HALF_BITS,
   SPEC_F32_TWO_BITS,
   SPEC_F32_NEG_TWO_BITS,
   SPEC_F32_QUARTER_BITS,
   SPEC_F32_NEG_QUARTER_BITS,
   SPEC_F32_THREE_QUARTERS_BITS,
   SPEC_F32_NEG_THREE_QUARTERS_BITS,
   SPEC_F32_FOUR_BITS,
   SPEC_F32_NEG_FOUR_BITS,
   SPEC_F32_2M16_BITS,
   SPEC_F32_NEG_2M16_BITS,
   SPEC_F32_2P16_BITS,
   SPEC_F32_NEG_2P16_BITS,
   SPEC_F32_2P23_BITS,
   SPEC_F32_NEG_2P23_BITS,
   SPEC_F32_PI_BITS,
   SPEC_F32_NEG_PI_BITS,
   SPEC_F32_POINT_SIZE_MAX_BITS,
};

/* the class of one f32 value: an exact special constant, or a category of
 * values that compile alike (the sign is part of the class) */
static uint8_t
spec_value_class(uint32_t bits)
{
   for (unsigned i = 0; i < sizeof(spec_special_bits) / sizeof(spec_special_bits[0]); i++)
      if (bits == spec_special_bits[i])
         return (uint8_t)(SGX_SPEC_CLASS_SPECIAL_FIRST + i);
   uint32_t exp = (bits & SPEC_F32_EXP_MASK) >> SPEC_F32_EXP_SHIFT;
   bool neg = (bits & SPEC_F32_SIGN_FLAG) != 0;

   if (exp == SPEC_F32_EXP_ZERO)
      return neg ? SGX_SPEC_CLASS_DENORM_NEG : SGX_SPEC_CLASS_DENORM_POS;
   if (exp == SPEC_F32_EXP_INF_NAN)
      return neg ? SGX_SPEC_CLASS_INF_NAN_NEG : SGX_SPEC_CLASS_INF_NAN_POS;
   if ((bits & SPEC_F32_MAGNITUDE_MASK) > SPEC_F32_POINT_SIZE_MAX_BITS)
      return neg ? SGX_SPEC_CLASS_OVER_MAX_NEG : SGX_SPEC_CLASS_OVER_MAX_POS;
   return neg ? SGX_SPEC_CLASS_GENERIC_NEG : SGX_SPEC_CLASS_GENERIC_POS;
}

/* the bits of an exact special class, if it is one */
static bool
spec_class_exact_bits(uint8_t cls, uint32_t *bits)
{
   unsigned i;

   if (cls < SGX_SPEC_CLASS_SPECIAL_FIRST)
      return false;
   i = cls - SGX_SPEC_CLASS_SPECIAL_FIRST;
   if (i >= sizeof(spec_special_bits) / sizeof(spec_special_bits[0]))
      return false;
   *bits = spec_special_bits[i];
   return true;
}

static bool
spec_class_negative(uint8_t cls)
{
   uint32_t bits;

   if (spec_class_exact_bits(cls, &bits))
      return (bits & SPEC_F32_SIGN_FLAG) != 0;
   switch (cls) {
   case SGX_SPEC_CLASS_GENERIC_NEG:
   case SGX_SPEC_CLASS_DENORM_NEG:
   case SGX_SPEC_CLASS_INF_NAN_NEG:
   case SGX_SPEC_CLASS_OVER_MAX_NEG:
      return true;
   default:
      return false;
   }
}

static uint32_t
spec_class_sign_bits(uint8_t cls)
{
   return spec_class_negative(cls) ? SPEC_F32_SIGN_FLAG : 0u;
}

/* a probe value's sign for a component of class cls: a moving component (SGX_SPEC_CLASS_DYN) is
 * positive in probe A and negative in probe B, so one template serves both of its signs */
static uint32_t
spec_probe_sign_bits(uint8_t cls, unsigned p)
{
   if (cls == SGX_SPEC_CLASS_DYN)
      return p == SGX_SPEC_PROBE_B ? SPEC_F32_SIGN_FLAG : 0u;
   return spec_class_sign_bits(cls);
}

/* whether a probe value of bits has class cls (a moving component's: any normal number) */
static bool
spec_probe_class_ok(uint32_t bits, uint8_t cls)
{
   uint8_t c = spec_value_class(bits);

   if (cls == SGX_SPEC_CLASS_DYN)
      return c == SGX_SPEC_CLASS_GENERIC_POS || c == SGX_SPEC_CLASS_GENERIC_NEG;
   return c == cls;
}

/* the kind of magnitude a variable class's group takes */
enum spec_category {
   SPEC_CAT_GENERIC,
   SPEC_CAT_OVER_MAX,
   SPEC_CAT_DENORM,
   SPEC_CAT_INF_NAN,
   SPEC_CAT_NONE,
};

static enum spec_category
spec_class_category(uint8_t cls)
{
   switch (cls) {
   case SGX_SPEC_CLASS_GENERIC_POS:
   case SGX_SPEC_CLASS_GENERIC_NEG:
   case SGX_SPEC_CLASS_DYN:
      return SPEC_CAT_GENERIC;
   case SGX_SPEC_CLASS_OVER_MAX_POS:
   case SGX_SPEC_CLASS_OVER_MAX_NEG:
      return SPEC_CAT_OVER_MAX;
   case SGX_SPEC_CLASS_DENORM_POS:
   case SGX_SPEC_CLASS_DENORM_NEG:
      return SPEC_CAT_DENORM;
   case SGX_SPEC_CLASS_INF_NAN_POS:
   case SGX_SPEC_CLASS_INF_NAN_NEG:
      return SPEC_CAT_INF_NAN;
   default:
      return SPEC_CAT_NONE;
   }
}

bool
sgx_spec_value_exact(uint32_t bits)
{
   return spec_value_class(bits) >= SGX_SPEC_CLASS_SPECIAL_FIRST;
}

/* whether a marked component with class cls is SGX_SPEC_CLASS_DYN (sgx_spec_signature_build_dyn) */
static bool
spec_class_dyn_ok(uint8_t cls, bool over_max_dyn)
{
   if (cls >= SGX_SPEC_CLASS_SPECIAL_FIRST)
      return true;
   switch (cls) {
   case SGX_SPEC_CLASS_GENERIC_POS:
   case SGX_SPEC_CLASS_GENERIC_NEG:
      return true;
   case SGX_SPEC_CLASS_OVER_MAX_POS:
   case SGX_SPEC_CLASS_OVER_MAX_NEG:
      return over_max_dyn;
   default:
      return false;
   }
}

bool
sgx_spec_signature_build_dyn(const uint32_t *values, unsigned n_values, const uint8_t *dyn,
                             bool over_max_dyn, struct sgx_spec_signature *sig)
{
   memset(sig, 0, sizeof(*sig));
   if (n_values > SGX_SPEC_MAX_VALUES || (n_values && !values))
      return false;
   sig->n_values = n_values;
   if (!n_values)
      return true;
   sig->comp = calloc(n_values, sizeof(*sig->comp));
   if (!sig->comp) {
      memset(sig, 0, sizeof(*sig));
      return false;
   }
   unsigned n_groups = 0;

   for (unsigned k = 0; k < n_values; k++) {
      uint32_t mag = values[k] & SPEC_F32_MAGNITUDE_MASK;
      uint8_t cls = spec_value_class(values[k]);
      bool is_dyn = dyn && dyn[k] && spec_class_dyn_ok(cls, over_max_dyn);
      bool exact = !is_dyn && cls >= SGX_SPEC_CLASS_SPECIAL_FIRST;
      unsigned g = n_groups;

      /* (a value that is not a special constant is its component's own in the program,
       * sgx_compile_options.uniform_distinct: a group of its own, whatever it equals; so is a
       * moving one) */
      for (unsigned j = 0; j < k && exact; j++)
         if (sig->comp[j].cls >= SGX_SPEC_CLASS_SPECIAL_FIRST &&
             sig->comp[j].cls != SGX_SPEC_CLASS_DYN &&
             (values[j] & SPEC_F32_MAGNITUDE_MASK) == mag) {
            g = sig->comp[j].group;
            break;
         }
      if (g == n_groups)
         n_groups++;
      sig->comp[k].cls = is_dyn ? SGX_SPEC_CLASS_DYN : cls;
      sig->comp[k].group = (uint16_t)g;
   }
   sig->n_groups = n_groups;
   return true;
}

bool
sgx_spec_signature_build(const uint32_t *values, unsigned n_values,
                         struct sgx_spec_signature *sig)
{
   return sgx_spec_signature_build_dyn(values, n_values, NULL, false, sig);
}

bool
sgx_spec_signature_has_dyn(const struct sgx_spec_signature *sig)
{
   for (unsigned k = 0; k < sig->n_values; k++)
      if (sig->comp[k].cls == SGX_SPEC_CLASS_DYN)
         return true;
   return false;
}

/* the signature of a probe's values for the signature ref: its moving components marked as
 * ref's are (a probe's are generic values, so each is SGX_SPEC_CLASS_DYN again) */
static bool
spec_signature_build_like(const uint32_t *values, unsigned n_values,
                          const struct sgx_spec_signature *ref, struct sgx_spec_signature *sig)
{
   uint8_t *dyn = NULL;
   bool ok;

   if (ref->n_values == n_values && n_values && sgx_spec_signature_has_dyn(ref)) {
      dyn = malloc(n_values);
      if (!dyn)
         return false;
      for (unsigned k = 0; k < n_values; k++)
         dyn[k] = ref->comp[k].cls == SGX_SPEC_CLASS_DYN;
   }
   ok = sgx_spec_signature_build_dyn(values, n_values, dyn, false, sig);
   free(dyn);
   return ok;
}

void
sgx_spec_signature_free(struct sgx_spec_signature *sig)
{
   free(sig->comp);
   memset(sig, 0, sizeof(*sig));
}

bool
sgx_spec_signature_equal(const struct sgx_spec_signature *a,
                         const struct sgx_spec_signature *b)
{
   if (a->n_values != b->n_values || a->n_groups != b->n_groups)
      return false;
   if (!a->n_values)
      return true;
   return memcmp(a->comp, b->comp, a->n_values * sizeof(*a->comp)) == 0;
}

static bool
signature_copy(const struct sgx_spec_signature *src, struct sgx_spec_signature *dst)
{
   memset(dst, 0, sizeof(*dst));
   dst->n_values = src->n_values;
   dst->n_groups = src->n_groups;
   if (!src->n_values)
      return true;
   dst->comp = malloc(src->n_values * sizeof(*dst->comp));
   if (!dst->comp)
      return false;
   memcpy(dst->comp, src->comp, src->n_values * sizeof(*dst->comp));
   return true;
}

/* the xorshift32 generator's shifts and its seeds, one a random probe */
#define SPEC_XORSHIFT_A         13u
#define SPEC_XORSHIFT_B         17u
#define SPEC_XORSHIFT_C         5u
#define SPEC_PROBE_SEED_A       0x9e3779b9u
#define SPEC_PROBE_SEED_B       0x85ebca6bu

/*
 * Probe magnitudes: A's generic values are small normal numbers (2^-20 to
 * 2^-11), B's are large (256.0 to 511.0).  Both sets have the signature's
 * classes and magnitude groups, with every variable group a different
 * magnitude in each probe, so a literal's word differs between them.
 */
#define SPEC_PROBE_A_EXP_HALF        20u
#define SPEC_PROBE_A_EXP_SPAN        10u
#define SPEC_PROBE_B_EXP_ADD         8u
#define SPEC_PROBE_B_MANTISSA_MAX    0x007f8000u /* 511.0's mantissa */
#define SPEC_PROBE_OVER_A_EXP_ADD    9u         /* 512.0 to 1024.0 */
#define SPEC_PROBE_OVER_B_EXP_ADD    13u        /* 8192.0 to 16384.0 */
#define SPEC_PROBE_DENORM_A_MIN      1u
#define SPEC_PROBE_DENORM_SPAN       0x003fffffu
#define SPEC_PROBE_DENORM_B_MIN      0x00400000u
#define SPEC_PROBE_INFNAN_A_MIN      1u
#define SPEC_PROBE_INFNAN_SPAN       0x003fffffu
#define SPEC_PROBE_INFNAN_B_MIN      0x00400000u
#define SPEC_PROBE_ATTEMPTS_MAX      65536u

static uint32_t
xorshift32(uint32_t *s)
{
   uint32_t x = *s;

   x ^= x << SPEC_XORSHIFT_A;
   x ^= x >> SPEC_XORSHIFT_B;
   x ^= x << SPEC_XORSHIFT_C;
   return *s = x;
}

/* a magnitude (sign clear) for category cat and probe p */
static uint32_t
spec_gen_magnitude(enum spec_category cat, unsigned p, uint32_t *rng)
{
   uint32_t r = xorshift32(rng);
   uint32_t mant;

   switch (cat) {
   case SPEC_CAT_GENERIC: {
      uint32_t exp;

      if (p == SGX_SPEC_PROBE_A) {
         exp = SPEC_F32_EXP_BIAS - SPEC_PROBE_A_EXP_HALF + r % SPEC_PROBE_A_EXP_SPAN;
         mant = xorshift32(rng) & SPEC_F32_MANTISSA_MASK;
      } else {
         exp = SPEC_F32_EXP_BIAS + SPEC_PROBE_B_EXP_ADD;
         mant = xorshift32(rng) % (SPEC_PROBE_B_MANTISSA_MAX + 1u);
      }
      return (exp << SPEC_F32_EXP_SHIFT) | mant;
   }
   case SPEC_CAT_OVER_MAX: {
      uint32_t exp = SPEC_F32_EXP_BIAS +
                     (p == SGX_SPEC_PROBE_A ? SPEC_PROBE_OVER_A_EXP_ADD
                                            : SPEC_PROBE_OVER_B_EXP_ADD);

      mant = xorshift32(rng) & SPEC_F32_MANTISSA_MASK;
      return (exp << SPEC_F32_EXP_SHIFT) | mant;
   }
   case SPEC_CAT_DENORM:
      mant = (r % SPEC_PROBE_DENORM_SPAN) +
             (p == SGX_SPEC_PROBE_A ? SPEC_PROBE_DENORM_A_MIN : SPEC_PROBE_DENORM_B_MIN);
      return mant;
   case SPEC_CAT_INF_NAN:
      mant = (r % SPEC_PROBE_INFNAN_SPAN) +
             (p == SGX_SPEC_PROBE_A ? SPEC_PROBE_INFNAN_A_MIN : SPEC_PROBE_INFNAN_B_MIN);
      return (SPEC_F32_EXP_INF_NAN << SPEC_F32_EXP_SHIFT) | mant;
   default:
      return 0;
   }
}

struct spec_group_info {
   bool pinned;
   uint32_t pinned_mag;
   enum spec_category cat;
};

bool
sgx_spec_probe_values(const struct sgx_spec_signature *sig, unsigned p, uint32_t *values)
{
   unsigned n = sig->n_values;
   struct spec_group_info *groups = NULL;
   uint32_t *used = NULL;
   uint32_t *mags = NULL;
   uint32_t rng[SGX_SPEC_PROBES];
   unsigned n_used = 0;
   bool ok = false;

   if (p >= SGX_SPEC_PROBES || (n && (!values || !sig->comp)))
      return false;
   if (!n)
      return true;
   groups = calloc(sig->n_groups, sizeof(*groups));
   used = malloc(2u * sig->n_groups * sizeof(*used));
   mags = malloc(SGX_SPEC_PROBES * sizeof(*mags));
   if (!groups || !used || !mags)
      goto out;
   rng[SGX_SPEC_PROBE_A] = SPEC_PROBE_SEED_A;
   rng[SGX_SPEC_PROBE_B] = SPEC_PROBE_SEED_B;
   for (unsigned g = 0; g < sig->n_groups; g++) {
      groups[g].cat = SPEC_CAT_NONE;
      for (unsigned k = 0; k < n; k++) {
         uint32_t bits;

         if (sig->comp[k].group != g)
            continue;
         if (spec_class_exact_bits(sig->comp[k].cls, &bits)) {
            uint32_t mag = bits & SPEC_F32_MAGNITUDE_MASK;

            if (!groups[g].pinned) {
               groups[g].pinned = true;
               groups[g].pinned_mag = mag;
            } else if (groups[g].pinned_mag != mag) {
               goto out;
            }
         } else {
            enum spec_category cat = spec_class_category(sig->comp[k].cls);

            if (cat == SPEC_CAT_NONE)
               goto out;
            if (groups[g].cat == SPEC_CAT_NONE)
               groups[g].cat = cat;
            else if (groups[g].cat != cat)
               goto out;
         }
      }
   }
   /* pinned magnitudes first, so variable groups avoid them */
   for (unsigned g = 0; g < sig->n_groups; g++) {
      if (!groups[g].pinned)
         continue;
      for (unsigned j = 0; j < n_used; j++)
         if (used[j] == groups[g].pinned_mag)
            goto out;
      used[n_used++] = groups[g].pinned_mag;
      for (unsigned k = 0; k < n; k++) {
         uint32_t bits;

         if (sig->comp[k].group != g)
            continue;
         if (spec_class_exact_bits(sig->comp[k].cls, &bits)) {
            /* fixed special value */
         } else {
            bits = spec_class_sign_bits(sig->comp[k].cls) | groups[g].pinned_mag;
            if (spec_value_class(bits) != sig->comp[k].cls)
               goto out;
         }
         values[k] = bits;
      }
   }
   for (unsigned g = 0; g < sig->n_groups; g++) {
      if (groups[g].pinned)
         continue;
      for (unsigned pp = 0; pp < SGX_SPEC_PROBES; pp++) {
         bool found = false;

         for (unsigned attempt = 0; attempt < SPEC_PROBE_ATTEMPTS_MAX && !found; attempt++) {
            uint32_t mag = spec_gen_magnitude(groups[g].cat, pp, &rng[pp]);
            bool good = true;

            for (unsigned j = 0; j < n_used && good; j++)
               good = used[j] != mag;
            for (unsigned k = 0; k < n && good; k++) {
               uint32_t bits;

               if (sig->comp[k].group != g)
                  continue;
               bits = spec_probe_sign_bits(sig->comp[k].cls, pp) | mag;
               good = spec_probe_class_ok(bits, sig->comp[k].cls);
            }
            if (good) {
               mags[pp] = mag;
               used[n_used++] = mag;
               found = true;
            }
         }
         if (!found)
            goto out;
      }
      for (unsigned k = 0; k < n; k++) {
         if (sig->comp[k].group != g)
            continue;
         if (p == SGX_SPEC_PROBE_A)
            values[k] = spec_probe_sign_bits(sig->comp[k].cls, SGX_SPEC_PROBE_A) | mags[SGX_SPEC_PROBE_A];
         else
            values[k] = spec_probe_sign_bits(sig->comp[k].cls, SGX_SPEC_PROBE_B) | mags[SGX_SPEC_PROBE_B];
      }
   }
   /* the generated set must have the signature it was generated for */
   struct sgx_spec_signature check;

   if (!spec_signature_build_like(values, n, sig, &check))
      goto out;
   bool same = sgx_spec_signature_equal(&check, sig);

   sgx_spec_signature_free(&check);
   if (!same)
      goto out;
   ok = true;
out:
   free(groups);
   free(used);
   free(mags);
   return ok;
}

uint32_t
sgx_spec_fold_bits(enum sgx_spec_fold fold, uint32_t bits)
{
   switch (fold) {
   case SGX_SPEC_FOLD_NEG:
      return bits ^ SPEC_F32_SIGN_FLAG;
   case SGX_SPEC_FOLD_ABS:
      return bits & ~SPEC_F32_SIGN_FLAG;
   case SGX_SPEC_FOLD_NEG_ABS:
      return bits | SPEC_F32_SIGN_FLAG;
   default:
      return bits;
   }
}

/* a limm of imm into r0, through the text assembler (every field but the immediate as it
 * makes them) */
#define SPEC_LIMM_LINE    "limm r0, #0"
#define SPEC_ASM_ERR_BYTES 128u

static bool
limm_line(struct sgx2_isa_instr *in)
{
   char err[SPEC_ASM_ERR_BYTES];

   memset(in, 0, sizeof(*in));
   return sgx2_isa_asm_line(SPEC_LIMM_LINE, in, err, sizeof(err));
}

/* the line's word with imm for its immediate */
static uint64_t
limm_word(const struct sgx2_isa_instr *line, uint32_t imm)
{
   struct sgx2_isa_instr in = *line;

   in.imm = imm;
   return sgx2_isa_encode(&in, SGXWS_544_ISA_CORE);
}

uint64_t
sgx_spec_limm_place(uint32_t imm)
{
   struct sgx2_isa_instr line;

   return limm_line(&line) ? limm_word(&line, imm) ^ limm_word(&line, 0) : 0;
}

/* values whose immediate bits' scatter place_table checks: every bit, the sign and the
 * lowest bit, 1.0, and a mixed pattern */
#define SPEC_PLACE_CHECK_ALL_BITS 0xffffffffu
#define SPEC_PLACE_CHECK_SIGN_LOW 0x80000001u
#define SPEC_PLACE_CHECK_ONE_BITS SPEC_F32_ONE_BITS
#define SPEC_PLACE_CHECK_MIXED    0x12345678u

/* the scatter of each immediate bit, and whether it is a scatter at all
 * (every value's place the XOR of its bits' places) */
static bool
place_table_make(uint64_t table[SGX_SPEC_IMM_BITS])
{
   static const uint32_t checks[] = {SPEC_PLACE_CHECK_ALL_BITS, SPEC_PLACE_CHECK_SIGN_LOW,
                                     SPEC_PLACE_CHECK_ONE_BITS, SPEC_PLACE_CHECK_MIXED};
   struct sgx2_isa_instr line;

   if (!limm_line(&line))
      return false;

   const uint64_t zero = limm_word(&line, 0);

   for (unsigned b = 0; b < SGX_SPEC_IMM_BITS; b++)
      table[b] = limm_word(&line, BIT(b)) ^ zero;
   for (unsigned i = 0; i < sizeof(checks) / sizeof(checks[0]); i++) {
      uint64_t x = 0;

      for (unsigned b = 0; b < SGX_SPEC_IMM_BITS; b++)
         if (checks[i] >> b & 1)
            x ^= table[b];
      if (x != (limm_word(&line, checks[i]) ^ zero))
         return false;
   }
   return true;
}

/* the same for every program, so made once: 72 lines through the assembler for each template
 * were most of its time */
static once_flag place_once = ONCE_FLAG_INIT;
static uint64_t place_bits[SGX_SPEC_IMM_BITS];
static bool place_ok;

static void
place_init(void)
{
   place_ok = place_table_make(place_bits);
}

static bool
place_table(uint64_t table[SGX_SPEC_IMM_BITS])
{
   call_once(&place_once, place_init);
   memcpy(table, place_bits, sizeof(place_bits));
   return place_ok;
}

static uint64_t
place_of(const uint64_t table[SGX_SPEC_IMM_BITS], uint32_t v)
{
   uint64_t x = 0;

   for (unsigned b = 0; v; b++, v >>= 1)
      if (v & 1)
         x ^= table[b];
   return x;
}

bool
sgx_spec_limm_rewrite(uint64_t *word, uint32_t old, uint32_t new_bits)
{
   call_once(&place_once, place_init);
   if (!place_ok)
      return false;
   *word ^= place_of(place_bits, old ^ new_bits);
   return true;
}

void
sgx_spec_patch_clear(struct sgx_spec_patch *t)
{
   free(t->code);
   free(t->relocs);
   t->code = NULL;
   t->relocs = NULL;
   t->n_code = 0;
   t->n_relocs = 0;
   t->n_values = 0;
   t->n_out = 0;
   t->phase1 = 0;
   t->shape = 0;
   t->ok = false;
}

/* a candidate word's meaning in sgx_spec_patch_build: 0 or 1, the sign its bits take, or from
 * here on a moving component's fold */
#define SPEC_RELOC_HOW_FOLD_FIRST 2u

bool
sgx_spec_patch_build(const struct sgx_spec_probe *probes, struct sgx_spec_patch *t,
                     const char **why)
{
   const struct sgx_spec_probe *a = &probes[SGX_SPEC_PROBE_A];
   const uint64_t *table = t->place;
   unsigned n = a->n_code;
   struct sgx_spec_signature s0, s1;
   bool ok_sig = false;

   sgx_spec_patch_clear(t);
   *why = NULL;
   if (!t->sig.comp || !t->sig.n_values) {
      *why = "no signature to patch";
      return false;
   }
   if (!place_table(t->place)) {
      *why = "a limm's immediate is not a fixed scatter of its bits";
      return false;
   }
   for (unsigned p = 0; p < SGX_SPEC_PROBES; p++) {
      if (!probes[p].code || probes[p].n_code != n || probes[p].shape != a->shape ||
          probes[p].n_values != a->n_values) {
         *why = "the probe values gave programs of different shapes";
         return false;
      }
   }
   if (a->n_values != t->sig.n_values || !a->values ||
       !spec_signature_build_like(a->values, a->n_values, &t->sig, &s0) ||
       !spec_signature_build_like(probes[SGX_SPEC_PROBE_B].values,
                                 probes[SGX_SPEC_PROBE_B].n_values, &t->sig, &s1))
      goto bad_probes;
   ok_sig = sgx_spec_signature_equal(&s0, &t->sig) &&
            sgx_spec_signature_equal(&s1, &t->sig) &&
            sgx_spec_signature_equal(&s0, &s1);
   sgx_spec_signature_free(&s0);
   sgx_spec_signature_free(&s1);
   if (!ok_sig) {
      *why = "the probe values do not have the signature";
      return false;
   }
   t->code = malloc(MAX2(n, 1) * sizeof(*t->code));
   t->relocs = malloc(MAX2(n, 1) * sizeof(*t->relocs));
   /* each value's place by its fold and probe */
   uint64_t *places = malloc(a->n_values * SGX_SPEC_FOLDS * SGX_SPEC_PROBES * sizeof(*places));

   if (!t->code || !t->relocs || !places) {
      free(places);
      sgx_spec_patch_clear(t);
      *why = "no memory";
      return false;
   }
   t->n_code = n;
   t->n_values = a->n_values;
   /* the immediate's bits in a word: a candidate's word with its value taken out must have
    * none left (the sign fold is a constant, which XOR alone would fold into the word) */
   uint64_t imm_bits = 0;

   for (unsigned b = 0; b < SGX_SPEC_IMM_BITS; b++)
      imm_bits |= table[b];
   for (unsigned k = 0; k < a->n_values; k++)
      for (unsigned f = 0; f < SGX_SPEC_FOLDS; f++)
         for (unsigned p = 0; p < SGX_SPEC_PROBES; p++)
            places[(k * SGX_SPEC_FOLDS + f) * SGX_SPEC_PROBES + p] =
               place_of(table, sgx_spec_fold_bits(f, probes[p].values[k]));
   for (unsigned i = 0; i < n; i++) {
      bool same = true;

      for (unsigned p = 1; p < SGX_SPEC_PROBES; p++)
         same &= probes[p].code[i] == a->code[i];
      t->code[i] = a->code[i];
      if (same)
         continue;
      /* the one component and fold that explain this word in every probe, modulo candidates
       * that give the same bits for every value set of this signature (same magnitude group,
       * same resulting sign) */
      bool have = false, conflict = false;
      uint16_t cgroup = 0;
      unsigned csign = 0;
      struct sgx_spec_reloc r = {0};
      uint64_t base = 0;

      for (unsigned k = 0; k < a->n_values; k++) {
         for (unsigned f = 0; f < SGX_SPEC_FOLDS; f++) {
            const uint64_t *pl = places + (k * SGX_SPEC_FOLDS + f) * SGX_SPEC_PROBES;
            uint64_t b = a->code[i] ^ pl[SGX_SPEC_PROBE_A];
            bool all = !(b & imm_bits);

            for (unsigned p = 1; p < SGX_SPEC_PROBES && all; p++)
               all = probes[p].code[i] == (b ^ pl[p]);
            if (!all)
               continue;
            uint16_t g = t->sig.comp[k].group;
            /* (a moving component's sign is not the signature's: its fold alone says what
             * the word holds for each value) */
            unsigned sign =
               t->sig.comp[k].cls == SGX_SPEC_CLASS_DYN
                  ? SPEC_RELOC_HOW_FOLD_FIRST + f
                  : (sgx_spec_fold_bits(f, spec_class_sign_bits(t->sig.comp[k].cls)) &
                     SPEC_F32_SIGN_FLAG) != 0;

            if (!have) {
               have = true;
               cgroup = g;
               csign = sign;
               r = (struct sgx_spec_reloc){.word = i, .k = (uint16_t)k, .fold = (uint8_t)f};
               base = b;
            } else if (g != cgroup || sign != csign) {
               conflict = true;
            }
         }
      }
      if (!have || conflict) {
         *why = conflict ? "a word more than one uniform component explains"
                         : "a word that changes with the values other than as one uniform's limm";
         free(places);
         sgx_spec_patch_clear(t);
         return false;
      }
      t->code[i] = base;
      t->relocs[t->n_relocs++] = r;
   }
   free(places);
   t->ok = true;
   return true;
bad_probes:
   sgx_spec_signature_free(&s0);
   sgx_spec_signature_free(&s1);
   *why = "no memory";
   return false;
}

void
sgx_spec_patch_apply(const struct sgx_spec_patch *t, const uint32_t *values, uint64_t *out)
{
   memcpy(out, t->code, t->n_code * sizeof(*out));
   for (unsigned j = 0; j < t->n_relocs; j++) {
      const struct sgx_spec_reloc *r = &t->relocs[j];

      out[r->word] |= place_of(t->place, sgx_spec_fold_bits(r->fold, values[r->k]));
   }
}

void
sgx_spec_patch_free(struct sgx_spec_patch *t)
{
   sgx_spec_patch_clear(t);
   sgx_spec_signature_free(&t->sig);
   memset(t, 0, sizeof(*t));
}

void
sgx_spec_patch_cache_init(struct sgx_spec_patch_cache *c)
{
   memset(c, 0, sizeof(*c));
}

void
sgx_spec_patch_cache_free(struct sgx_spec_patch_cache *c)
{
   for (unsigned i = 0; i < SGX_SPEC_MAX_TEMPLATES; i++)
      if (c->entries[i].present)
         sgx_spec_patch_free(&c->entries[i]);
   memset(c, 0, sizeof(*c));
}

struct sgx_spec_patch *
sgx_spec_patch_cache_lookup(struct sgx_spec_patch_cache *c,
                            const struct sgx_spec_signature *sig)
{
   for (unsigned i = 0; i < SGX_SPEC_MAX_TEMPLATES; i++) {
      struct sgx_spec_patch *e = &c->entries[i];

      if (e->present && sgx_spec_signature_equal(&e->sig, sig)) {
         e->last_use = ++c->use_clock;
         return e;
      }
   }
   return NULL;
}

struct sgx_spec_patch *
sgx_spec_patch_cache_insert(struct sgx_spec_patch_cache *c,
                            const struct sgx_spec_signature *sig)
{
   struct sgx_spec_patch *e = NULL;
   uint64_t oldest = UINT64_MAX;

   for (unsigned i = 0; i < SGX_SPEC_MAX_TEMPLATES; i++) {
      if (!c->entries[i].present) {
         e = &c->entries[i];
         break;
      }
      if (c->entries[i].last_use < oldest) {
         oldest = c->entries[i].last_use;
         e = &c->entries[i];
      }
   }
   if (!e)
      return NULL;
   if (e->present)
      sgx_spec_patch_free(e);
   memset(e, 0, sizeof(*e));
   if (!signature_copy(sig, &e->sig)) {
      memset(e, 0, sizeof(*e));
      return NULL;
   }
   e->present = true;
   e->last_use = ++c->use_clock;
   return e;
}
