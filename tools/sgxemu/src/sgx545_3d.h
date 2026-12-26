/* SPDX-License-Identifier: MIT */
/* Copyright © 2026 Joseph Telaak */

/*
 * The SGX545's 3D side shared by its files: the pixel-side PDS (pds_sgx545.c), the
 * texture unit (sgx545_tex.c) and the 3D (sgx545_3d.c), which usse1_smp.c samples
 * through too. Encodings are docs/PDS.md's, docs/TEX.md's and docs/STATE.md's.
 */
#ifndef SGXEMU_SGX545_3D_H
#define SGXEMU_SGX545_3D_H

#include "pixel.h"

/* SGX545 TE tiles are 32 x 16 pixels (STATE.md "Screen and tiles"); the shared tile
 * buffer is 32 x 32, and the 3D uses its first 16 rows */
#define SGX545_TILE_W_PX		32
#define SGX545_TILE_H_PX		16

/* DOUTU word 0 (PDS.md "DOUTU"): code base index b0-3, entry in 8-byte units b4-21 */
#define SGX545_DOUTU_W0_BASE_MASK	GENMASK(3, 0)
#define SGX545_DOUTU_W0_ENTRY_MASK	GENMASK(21, 4)
#define SGX545_USSE_INSN_BYTES		8

/* A PDS program's inputs (in0-in15) and which side it runs for. */
#define SGX545_PDS_INPUTS		16
enum sgxemu_pds545_side {
	SGXEMU_PDS545_PRIMARY,		/* a pixel primary, the pixel event: DOUTA to pa */
	SGXEMU_PDS545_SECONDARY,	/* a pixel secondary: DOUTA to the core's sa */
};

/*
 * pds_sgx545.c: run the program at @addr, its first @rows 16-byte rows the data (0: pds.c's
 * heuristic finds the code), with inputs @in (SGX545_PDS_INPUTS words, or NULL). @out gets
 * the DOUTU, DOUTA, DOUTI and DOUTT words. 0, or -1 with the error set.
 */
int sgxemu_pds545_run(struct sgxemu *e, unsigned int core, uint32_t addr, unsigned int rows,
		      const uint32_t *in, enum sgxemu_pds545_side side, struct sgxemu_pds_out *out);

/* a DOUTU word 0's code base and its entry's device address */
static inline uint32_t sgxemu_pds545_doutu_base(struct sgxemu *e, unsigned int core, uint32_t w0)
{
	return sgxemu_code_base(e, core, FIELD_GET(SGX545_DOUTU_W0_BASE_MASK, w0));
}

static inline uint32_t sgxemu_pds545_doutu_pc(struct sgxemu *e, unsigned int core, uint32_t w0)
{
	return sgxemu_pds545_doutu_base(e, core, w0) +
	       SGX545_USSE_INSN_BYTES * FIELD_GET(SGX545_DOUTU_W0_ENTRY_MASK, w0);
}

/*
 * sgx545_tex.c: the texture unit. _sample filters the texel of the texture @words name at
 * @tc into @c, channels R, G, B, A (normalized for the fixed-point formats); 0, or -1 with
 * the reason in sgxemu_fail. _ret_regs is the registers T3's return form fills (1 U8,
 * 2 F16, 4 F32; 1 for the F32 depth format's own), _put writes them. _compare is the
 * shadow compare of T3 b29-31 on the F32 depth format: *applies false on any other format.
 * _f16 is an F16's bits, rounded to nearest even.
 * _twiddle is the twiddled layout's texel index (TEX.md section 1), which the PBE's
 * twiddled destination uses too.
 */
int sgxemu_tex545_sample(struct sgxemu *e, unsigned int core,
			 const uint32_t words[SGXEMU_PDS_DOUTT_WORDS],
			 const struct sgxemu_tex_coord *tc, float c[SGXEMU_TEX_CHANNELS]);
unsigned int sgxemu_tex545_ret_regs(const uint32_t words[SGXEMU_PDS_DOUTT_WORDS]);
void sgxemu_tex545_put(const uint32_t words[SGXEMU_PDS_DOUTT_WORDS],
		       const float c[SGXEMU_TEX_CHANNELS], unsigned int regs, uint32_t *out);
uint32_t sgxemu_tex545_f16(float v);
float sgxemu_tex545_compare(const uint32_t words[SGXEMU_PDS_DOUTT_WORDS], float texel, float ref,
			    bool *applies);
bool sgxemu_tex545_cube(const uint32_t words[SGXEMU_PDS_DOUTT_WORDS]);
uint32_t sgxemu_tex545_twiddle(unsigned int x, unsigned int y, unsigned int w, unsigned int h);

/*
 * sgx545_3d.c, for the unit test only: draw @sc instead of the TA's scene (NULL: the TA's
 * again). A render then leaves the TA's scene alone (no sgxemu_ta545_drawn()).
 */
void sgxemu_3d545_set_scene(struct sgxemu *e, const struct sgxemu_ta_scene *sc);

#endif /* SGXEMU_SGX545_3D_H */
