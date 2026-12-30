/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * Between sgx_program.c and sgx_program_usse2.c: the USSE2 hooks the shared
 * shader code calls, and the shared helpers the USSE2 code uses. Internal to
 * the driver.
 */

#ifndef SGX_PROGRAM_USSE2_H
#define SGX_PROGRAM_USSE2_H

#include <inttypes.h>

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_xfb_info.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/nir/nir_builtin_builder.h"
#include "compiler/nir/nir_control_flow.h"
#include "compiler/nir/nir_format_convert.h"
#include "compiler/nir/nir_serialize.h"
#include "nir/tgsi_to_nir.h"
#include "util/blob.h"
#include "util/format/u_format.h"
#include "util/os_time.h"
#include "util/u_math.h"
#include "util/u_debug.h"
#include "util/u_memory.h"

#include "sgx_compiler.h"
#include "sgx_context.h"
#include "sgx_core.h"
#include "sgx_csb.h"
#include "sgx_disk_cache.h"
#include "sgx_program.h"
#include "sgx_resource.h"
#include "sgx_screen.h"
#include "sgx_tex544.h"
#include "sgx_texture.h"

/*
 * User clip planes on a USSE2 core: no state is known that makes the TA clip to them, so the pixel
 * program does. The vertex program's distances (st lowers the planes to CLIP_DIST0 and 1) go into two
 * varyings of the driver's own, and the pixel program of a draw with planes enabled discards where
 * one of those is negative. It needs the discard (SGX_DISCARD_ENV).
 */
#define SGX_CLIP_VARYING_SLOT  VARYING_SLOT_VAR29 /* planes 0-3, then 4-7 in the next slot */
#define SGX_CLIP_SETS          2u
#define SGX_CLIP_SET_PLANES    4u

/*
 * GL_EXT_clip_control's [0,1] clip depth on a USSE2 core: the TA clips z to [-w, w], so the pixel
 * program of such a draw discards where z is below 0. The vertex program writes z as a user clip
 * plane of the driver's own, the first of the second set (move_clip_distances). An application that
 * has planes there itself keeps them, and its draw is not clipped at z = 0.
 */
#define SGX_HALFZ_CLIP_SET  1u
#define SGX_HALFZ_CLIP_FLAG BITFIELD_BIT(SGX_HALFZ_CLIP_SET * SGX_CLIP_SET_PLANES)

/* SGX_DUMP_CODE's constant maps: a literal's k and format, as usse_sim.py reads them */
#define DUMP_LITERAL_K   0xffffu
#define DUMP_FMT_LITERAL 0x11u

#define SPILL_KNOB_REGS_MAX 96u /* the window and spill knobs' cap: the pixel window's registers */

/* SGX_DEP_CLAMP (a probe): a computed texture coordinate is clamped into [0, DEP_CLAMP_MAX]
 * before the sample, for the dependent read whose smp may fault on coordinates at or past the
 * edge (the TPU's clamp-mode wrap on a dependent read is not known to apply). Right only for
 * clamp-to-edge wraps. */
#define DEP_CLAMP_ENV "SGX_DEP_CLAMP"

/* lower_depth_taps' state: each unit's size (usse2_spec depth_taps, 0 for none), the units read in place
 * (usse2_spec inplace) and the form (SGX_DEPTH_PCF_VAL_*) */
struct depth_taps_data {
   const uint16_t (*size)[2];
   const struct sgx_depth_inplace *inplace;
   unsigned mode;
   const struct sgx_depth_mip *mip; /* usse2_spec depth_mip: the units of the level form */
};

/* sgx_program.c's, for the USSE2 code */
bool frag_input_used(nir_shader *nir, nir_variable *var);
void lower_shadow_in_shader(nir_shader *nir, const uint8_t *compare, const uint16_t *swz,
                            uint32_t ref_clamp, bool host_tiled);
uint32_t shadow_units(nir_shader *nir);
nir_variable *add_vertex_input(nir_shader *nir, const struct glsl_type *type, const char *name);
bool same_varyings(const struct sgx_varyings *a, const struct sgx_varyings *b);
uint32_t offset_units(nir_shader *nir);
bool lod_ctl_unit(const struct pipe_sampler_view *v, const struct pipe_sampler_state *s);
bool float_ints(const nir_shader *nir, const struct sgx_pipe_shader *so, bool usse2);
bool compile_shader(struct sgx_context *ctx, struct sgx_pipe_shader *so, nir_shader *orig,
                    const struct sgx_varyings *fs_vary, unsigned srgb, uint32_t srgb_filter,
                    const uint16_t *swz, uint32_t not_bgra, const uint8_t *vtx_fmt, bool points,
                    uint32_t depth, const uint8_t *compare, uint32_t ref_clamp,
                    uint32_t shadow_lin, uint32_t dep_mip, uint32_t es2_mag, bool cov,
                    unsigned pos_epi);
void destroy_variant(struct sgx_context *ctx, struct sgx_pipe_shader *v);
void sgx_delete_shader_state(struct pipe_context *pctx, void *hwcso);

/* sgx_program_usse2.c's: the hooks sgx_program.c calls on a USSE2 core */
const char *usse2_unsupported(const struct sgx_shader *out, bool vertex);
bool spill_mode_a_key(void);
uint32_t spill_key_parse(struct sgx_compile_options *opts);
bool tex_bases_fill(struct sgx_shader *out, const uint32_t (*tex)[SGX_DEP_TEX_WORDS]);
bool usse2_finish(struct sgx_context *ctx, struct sgx_pipe_shader *so,
                  const struct sgx_shader *out, bool vertex);
void usse2_settle_ints(const struct pipe_screen *pscreen, struct sgx_pipe_shader *so, bool floats);
void usse2_push_blocks(struct sgx_pipe_shader *so);
void usse2_push_tbos(struct sgx_pipe_shader *so);
nir_def *usse2_tbo_words(nir_builder *b, const struct sgx_pipe_shader *so, unsigned unit);
bool compile_with_arrays(struct sgx_context *ctx, struct sgx_pipe_shader *so);
bool clamp_dep_coord(nir_builder *b, nir_instr *instr, void *data);
void demote_sample_noperspective(nir_shader *nir);
bool lower_point_coord_fs(nir_shader *nir, bool lower_left);
void lower_point_coord_vs(nir_shader *nir, const float vp[SGX_SPEC_POINT_VP_WORDS], float size_max);
bool lower_line_stipple_fs(nir_shader *nir, uint32_t stipple);
unsigned lower_line_start_vs(nir_shader *nir, const float vp[SGX_SPEC_POINT_VP_WORDS]);
bool move_clip_distances(nir_shader *nir, nir_variable_mode mode);
void add_halfz_distance(nir_shader *nir);
bool lower_depth_taps(nir_builder *b, nir_tex_instr *tex, void *data);
uint32_t npot_wrap_units(const struct sgx_usse2_spec *spec);
void lower_z24_samples(nir_shader *nir, uint32_t zunpack, const struct sgx_depth_inplace *inplace,
                       const uint8_t *compare, const uint16_t *swz,
                       uint16_t swz_out[PIPE_MAX_SAMPLERS]);
void lower_int_samples(nir_shader *nir, const uint8_t kind[SGX_SPEC_TEX_UNITS], const uint16_t *swz,
                       uint16_t swz_out[PIPE_MAX_SAMPLERS]);

#endif /* SGX_PROGRAM_USSE2_H */
