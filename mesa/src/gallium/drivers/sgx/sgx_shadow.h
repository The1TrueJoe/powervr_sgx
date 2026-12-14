/*
 * SPDX-License-Identifier: MIT
 *
 * When a shadow sample is lowered into the shader, which references GL
 * clamps to [0, 1].  Shared by sgx_program.c and the native test
 * (mesa/tests/sgx_shadow_ref.c).
 */
#ifndef SGX_SHADOW_H
#define SGX_SHADOW_H

#include <stdbool.h>

/* GL clamps the reference of a fixed-point depth sampler, but not of a
 * float one (ES 3.0 section 3.8.16).  dEQP's *_depth_component32f cube
 * shadow cases use references of -0.1 and 1.1 and need them verbatim.
 * The SGX530 keeps its historic all-clamped shader path: smp .pcf and
 * T3's compare bits are measured on the SGX545 alone. */
static inline bool
sgx_shadow_ref_clamp(bool fixed_point, bool host_tiled)
{
   return host_tiled || fixed_point;
}

/* Mesa core's nir_lower_tex_shadow() takes one flag for the whole shader:
 * when set, it clamps every reference.  Only the SGX530 path may still ask
 * for that; the SGX545 clamps per unit before calling it with false. */
static inline bool
sgx_shadow_core_clamp_all(bool host_tiled)
{
   return host_tiled;
}

#endif /* SGX_SHADOW_H */
