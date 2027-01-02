// SPDX-License-Identifier: MIT
/* Copyright © 2026 Joseph Telaak */

/*
 * Host test of the command copy and checks: every rule must reject the command
 * that breaks it, and a good command must come through with its values. Built
 * and run by check.sh.
 */

#include <stdio.h>
#include <string.h>

#include <linux/bits.h>
#include <linux/errno.h>

#include "pvrsgx_cmd_checks.h"

const void *shim_fault;
void (*shim_after_get_user)(void);
static int failures;

/* A second thread shrinking the command between the kernel's two reads. */
static struct drm_powervr_sgx_cmd_render *race_target;
static void race(void)
{
	race_target->head.size = 24;
}

#define EXPECT_EQ(got, want, what)                                                  \
	do {                                                                        \
		long long g_ = (got), w_ = (want);                                  \
		if (g_ != w_) {                                                     \
			fprintf(stderr, "FAIL %s:%d: %s: got %lld, want %lld\n",   \
				__FILE__, __LINE__, what, g_, w_);                 \
			failures++;                                                 \
		}                                                                   \
	} while (0)

#define UPTR(p) ((u64)(uintptr_t)(p))

/*
 * One VM: PDS pixel heap [0x2e000000, +32 MiB), 0x2000 of it mapped; 4 + 8 MiB of general.
 * Below 2^28 for the SGX530: PDS pixel heap [0x0e000000, +16 MiB), 0x2000 mapped; 4 MiB general.
 */
static bool mapped(const void *priv, u64 addr, u64 size)
{
	(void)priv;
	return (addr >= 0x0e000000 && addr + size <= 0x0e002000) ||
	       (addr >= 0x0f000000 && addr + size <= 0x0f400000) ||
	       (addr >= 0x2e000000 && addr + size <= 0x2e002000) ||
	       (addr >= 0x3e000000 && addr + size <= 0x3e400000) ||
	       (addr >= 0x3e800000 && addr + size <= 0x3f000000);
}

static struct pvrsgx_cmd_ctx ctx(void)
{
	struct pvrsgx_cmd_ctx c = {
		.heaps[PVRSGX_CMD_HEAP_PDS_PIXEL] = { 0x2e000000, 0x2000000 },
		.limits[PVRSGX_CMD_LIMIT_TILES_X] = 22,
		.limits[PVRSGX_CMD_LIMIT_TILES_Y] = 29,
		.rt_pad_width = 736,
		.rt_pad_height = 480,
		.mapped = mapped,
	};
	return c;
}

static const struct pvrsgx_cmd_core *core545 = &pvrsgx_cmd_core_sgx545;

static struct drm_powervr_sgx_cmd_render good_render(void)
{
	struct drm_powervr_sgx_cmd_render r = {
		.head.size = sizeof(r),
		.depth_addr = 0x3e100000,
		.pixel_event_pds_addr = 0x2e000100,
		.bg_pds_secondary_addr = 0x2e000200,
		.bg_pds_primary_addr = 0x2e000300,
		.pixel_event_pds_rows = 5,
		.bg_pds_secondary_rows = 1,
		.bg_pds_primary_rows = 2,
		.bg_depth_f32 = 0x3f800000,
		.depth_bias_units = -3,
	};
	return r;
}

/* copy, then every check, as the kernel's submit runs them, into a target of @samples */
static int submit_render_ms(const struct pvrsgx_cmd_core *core, const struct pvrsgx_cmd_def *def,
			    const void *cmd, struct pvrsgx_cmd_render_all *all, u32 samples)
{
	struct pvrsgx_cmd_ctx c = ctx();
	u64 present;
	int err = pvrsgx_cmd_copy(def, UPTR(cmd), all, &present);

	c.rt_samples = samples;
	if (!err)
		err = pvrsgx_cmd_check(core, def, &c, all, present);
	if (!err)
		err = pvrsgx_cmd_check_mapped(core, def, &c, all, present);
	if (!err)
		err = pvrsgx_check_render(core, all, samples);
	return err;
}

static int submit_render(const struct pvrsgx_cmd_core *core, const struct pvrsgx_cmd_def *def,
			 const void *cmd, struct pvrsgx_cmd_render_all *all)
{
	return submit_render_ms(core, def, cmd, all, 1);
}

static int render(const void *cmd)
{
	struct pvrsgx_cmd_render_all all;

	return submit_render(core545, core545->cmds[PVRSGX_CMD_RENDER], cmd, &all);
}

static void test_render_copy(void)
{
	const struct pvrsgx_cmd_def *def = core545->cmds[PVRSGX_CMD_RENDER];
	struct drm_powervr_sgx_cmd_render r = good_render();
	struct drm_powervr_sgx_ext_sgx545_render e = {
		.base.name = DRM_POWERVR_SGX_EXT_SGX545_RENDER,
		.zls_control = 0x00080001,	/* store, b19 */
		.flags_3d = 0x80,
	};
	struct pvrsgx_cmd_render_all all;
	struct { struct drm_powervr_sgx_cmd_render r; u8 tail[16]; } big = { .r = good_render() };
	u64 present;

	EXPECT_EQ(render(&r), 0, "a good render");

	r.head.extensions = UPTR(&e);
	r.stencil_addr = 0x3e200000;
	EXPECT_EQ(submit_render(core545, def, &r, &all), 0, "a render with the SGX545 extension");
	EXPECT_EQ(all.base.depth_bias_units, -3, "values come through");
	EXPECT_EQ(all.sgx545_render.zls_control, 0x00080001, "the extension comes through");
	r = good_render();

	/* sizes */
	r.head.size = 15;
	EXPECT_EQ(render(&r), -EINVAL, "size below the head");
	r.head.size = PVRSGX_CMD_MAX_SIZE + 8;
	EXPECT_EQ(render(&r), -EINVAL, "size above 4096");
	r.head.size = offsetof(struct drm_powervr_sgx_cmd_render, depth_bias_factor_f32);
	r.depth_bias_factor_f32 = 0x12345678;	/* past what this caller "knows" */
	EXPECT_EQ(pvrsgx_cmd_copy(def, UPTR(&r), &all, &present), 0, "an older, shorter struct");
	EXPECT_EQ(all.base.depth_bias_factor_f32, 0, "its missing tail reads as zero");
	r = good_render();

	big.r.head.size = sizeof(big);
	EXPECT_EQ(render(&big), 0, "a longer struct with a zero tail");
	big.tail[9] = 1;
	EXPECT_EQ(render(&big), -E2BIG, "a longer struct with a non-zero tail");

	r.head._padding_4 = 1;
	EXPECT_EQ(render(&r), -EINVAL, "head padding");
	r = good_render();

	EXPECT_EQ(render(NULL), -EINVAL, "no command");
	shim_fault = &r;
	EXPECT_EQ(render(&r), -EFAULT, "an unreadable command");
	shim_fault = NULL;

	race_target = &r;
	shim_after_get_user = race;
	EXPECT_EQ(render(&r), -EINVAL, "the size changed between the two reads");
	shim_after_get_user = NULL;
}

static void test_extensions(void)
{
	const struct pvrsgx_cmd_def *def = core545->cmds[PVRSGX_CMD_RENDER];
	struct drm_powervr_sgx_cmd_render r = good_render();
	struct drm_powervr_sgx_ext_sgx545_render e = { .base.name = DRM_POWERVR_SGX_EXT_SGX545_RENDER };
	struct drm_powervr_sgx_ext_sgx545_render e2 = e;
	struct drm_powervr_sgx_ext_sgx545_ta_kick k = { .base.name = DRM_POWERVR_SGX_EXT_SGX545_TA_KICK };
	struct drm_powervr_sgx_ext chain[PVRSGX_CMD_MAX_EXTS + 1];
	struct pvrsgx_cmd_def no_exts = *def;
	struct pvrsgx_cmd_render_all all;

	r.head.extensions = UPTR(&e);
	EXPECT_EQ(render(&r), 0, "one extension");

	e.base.next = UPTR(&e2);
	EXPECT_EQ(render(&r), -EINVAL, "a name twice");
	e.base.next = 0;

	e.base._padding_4 = 1;
	EXPECT_EQ(render(&r), -EINVAL, "extension head padding");
	e.base._padding_4 = 0;

	r.head.extensions = UPTR(&k);
	EXPECT_EQ(render(&r), -EINVAL, "another command's extension");

	chain[0] = (struct drm_powervr_sgx_ext){ .name = 63 };
	r.head.extensions = UPTR(&chain[0]);
	EXPECT_EQ(render(&r), -EINVAL, "an unknown name");
	chain[0].name = 0;
	EXPECT_EQ(render(&r), -EINVAL, "name 0");

	/* 17 links: the cap trips before the repeated name */
	for (unsigned i = 0; i <= PVRSGX_CMD_MAX_EXTS; i++)
		chain[i] = (struct drm_powervr_sgx_ext){ .name = 63, .next = UPTR(&chain[i + 1]) };
	chain[PVRSGX_CMD_MAX_EXTS].next = 0;
	EXPECT_EQ(render(&r), -EINVAL, "a chain past the cap");

	r.head.extensions = UPTR(&e);
	shim_fault = &e;
	EXPECT_EQ(render(&r), -EFAULT, "an unreadable extension");
	shim_fault = NULL;

	/* a core that has the render command but not this extension */
	no_exts.exts = NULL;
	no_exts.nr_exts = 0;
	EXPECT_EQ(submit_render(core545, &no_exts, &r, &all), -EOPNOTSUPP,
		  "an extension this core doesn't accept");

	EXPECT_EQ(pvrsgx_cmd_ext_mask(def), BIT_ULL(DRM_POWERVR_SGX_EXT_SGX545_RENDER) |
		  BIT_ULL(DRM_POWERVR_SGX_EXT_VIS_RESULTS),
		  "render's extension mask on the SGX545");
	EXPECT_EQ(pvrsgx_cmd_ext_mask(core545->cmds[PVRSGX_CMD_TRANSFER]), 0,
		  "transfer takes no extension");
}

static void test_render_fields(void)
{
	struct drm_powervr_sgx_cmd_render r = good_render();
	struct drm_powervr_sgx_ext_sgx545_render e = { .base.name = DRM_POWERVR_SGX_EXT_SGX545_RENDER };
	struct pvrsgx_cmd_core narrow = *core545;
	struct pvrsgx_cmd_render_all all;

	r.pixel_event_pds_rows = 0;
	EXPECT_EQ(render(&r), -EINVAL, "rows 0");
	r.pixel_event_pds_rows = 64;
	EXPECT_EQ(render(&r), -EINVAL, "rows 64");
	r = good_render();

	r.bg_pds_primary_addr = 0x2e000308;
	EXPECT_EQ(render(&r), -EINVAL, "a PDS address not 16-aligned");
	r.bg_pds_primary_addr = 0x3e000000;
	EXPECT_EQ(render(&r), -EINVAL, "a PDS address outside the PDS pixel heap");
	r.bg_pds_primary_addr = 0;
	EXPECT_EQ(render(&r), -EINVAL, "a required address left 0");
	r = good_render();

	r.pixel_event_pds_addr = 0x2e001ff0;	/* 5 rows of 16 run past the mapping */
	EXPECT_EQ(render(&r), -EINVAL, "a pixel event program not mapped for its rows");
	r = good_render();

	r.depth_addr = 0x1003e100000ull;
	EXPECT_EQ(render(&r), -EINVAL, "an address above 2^32");
	r = good_render();
	narrow.va_bits = 28;
	EXPECT_EQ(submit_render(&narrow, core545->cmds[PVRSGX_CMD_RENDER], &r, &all), -EINVAL,
		  "an address above 2^va_bits on a 28-bit core");

	r.head.extensions = UPTR(&e);
	e.zls_control = 0x8;	/* bit 3: the kernel's tile count */
	EXPECT_EQ(render(&r), -EINVAL, "a ZLS control bit the client may not set");
	e.zls_control = 0x1;	/* uses the stencil */
	EXPECT_EQ(render(&r), -EINVAL, "ZLS stencil bits without a stencil address");
	e.zls_control = 0;
	e.flags_3d = 0x100;
	EXPECT_EQ(render(&r), -EINVAL, "the 3D stencil flag without a stencil address");
	e.flags_3d = 0;
	r.depth_addr = 0;
	e.zls_control = 0x00080000;
	EXPECT_EQ(render(&r), -EINVAL, "ZLS without a depth address");
}

/* 4x: depth and stencil per sample, and ZLS always on. */
static void test_render_4x(void)
{
	struct drm_powervr_sgx_ext_sgx545_render e = {
		.base.name = DRM_POWERVR_SGX_EXT_SGX545_RENDER,
		.zls_control = 0x00080000,
	};
	const struct pvrsgx_cmd_def *def = core545->cmds[PVRSGX_CMD_RENDER];
	struct drm_powervr_sgx_cmd_render r = good_render();
	struct pvrsgx_cmd_render_all all;

	EXPECT_EQ(submit_render_ms(core545, def, &r, &all, 4), -EINVAL, "a 4x render without ZLS");
	r.head.extensions = UPTR(&e);
	r.depth_addr = 0x3e800000;	/* 8 MiB mapped: 4 x 736 x 480 x 4 fits */
	EXPECT_EQ(submit_render_ms(core545, def, &r, &all, 4), 0, "a 4x render with ZLS");
	r.depth_addr = 0x3ec00000;	/* 4 MiB left: one sample's depth only */
	EXPECT_EQ(submit_render_ms(core545, def, &r, &all, 1), 0, "1x depth in 4 MiB");
	EXPECT_EQ(submit_render_ms(core545, def, &r, &all, 4), -EINVAL,
		  "4x depth past the mapping");
}

static void test_ta_kick(void)
{
	const struct pvrsgx_cmd_def *def = core545->cmds[PVRSGX_CMD_TA_KICK];
	struct drm_powervr_sgx_ext_sgx545_ta_kick e = {
		.base.name = DRM_POWERVR_SGX_EXT_SGX545_TA_KICK,
		.ta_flags2 = 0x02400000,
	};
	struct drm_powervr_sgx_cmd_ta_kick k = {
		.head = { .size = sizeof(k), .extensions = UPTR(&e) },
		.vdm_base = 0x3e000040,
	};
	struct pvrsgx_cmd_ta_kick_all all;
	struct pvrsgx_cmd_ctx c = ctx();
	u64 present;

	EXPECT_EQ(pvrsgx_cmd_take_elem(def, &k, sizeof(k), &all, &present), 0, "a kick element");
	EXPECT_EQ(pvrsgx_cmd_check(core545, def, &c, &all, present), 0, "a kick's checks");
	EXPECT_EQ(all.sgx545_ta_kick.ta_flags2, 0x02400000, "its extension comes through");
	EXPECT_EQ(pvrsgx_cmd_take_elem(def, &k, sizeof(k) + 8, &all, &present), -EINVAL,
		  "head.size differs from the stride");

	e._padding_14 = 1;
	pvrsgx_cmd_take_elem(def, &k, sizeof(k), &all, &present);
	EXPECT_EQ(pvrsgx_cmd_check(core545, def, &c, &all, present), -EINVAL, "extension padding");
	e._padding_14 = 0;
	e.ta_flags2 = 0x1;
	pvrsgx_cmd_take_elem(def, &k, sizeof(k), &all, &present);
	EXPECT_EQ(pvrsgx_cmd_check(core545, def, &c, &all, present), -EINVAL, "a TA flag not allowed");

	k.head.extensions = 0;
	k.vdm_base = 0x3e000042;
	pvrsgx_cmd_take_elem(def, &k, sizeof(k), &all, &present);
	EXPECT_EQ(pvrsgx_cmd_check(core545, def, &c, &all, present), -EINVAL, "a VDM base not 4-aligned");
}

static void test_transfer(void)
{
	const struct pvrsgx_cmd_def *def = core545->cmds[PVRSGX_CMD_TRANSFER];
	struct drm_powervr_sgx_cmd_transfer t = {
		.head.size = sizeof(t),
		.bg_block_addr = 0x3e000200,
		.pixel_event_pds_addr = 0x2e000100,
		.pixel_event_pds_rows = 5,
		.last_tile_x = 22,
		.last_tile_y = 29,
	};
	struct pvrsgx_cmd_transfer_all all;
	struct pvrsgx_cmd_ctx c = ctx();
	u64 present;

	EXPECT_EQ(pvrsgx_cmd_copy(def, 0, &all, &present), -EINVAL, "a transfer needs its command");
	EXPECT_EQ(pvrsgx_cmd_copy(def, UPTR(&t), &all, &present), 0, "a transfer");
	EXPECT_EQ(pvrsgx_cmd_check(core545, def, &c, &all, present), 0, "a transfer's checks");
	EXPECT_EQ(pvrsgx_cmd_check_mapped(core545, def, &c, &all, present), 0, "its extents");
	EXPECT_EQ(pvrsgx_check_transfer(core545, &all), 0, "its tile range");

	t.last_tile_x = 23;
	pvrsgx_cmd_copy(def, UPTR(&t), &all, &present);
	EXPECT_EQ(pvrsgx_cmd_check(core545, def, &c, &all, present), -EINVAL, "a tile past the limit");
	t.last_tile_x = 22;
	t.first_tile_y = 29;
	t.last_tile_y = 3;
	pvrsgx_cmd_copy(def, UPTR(&t), &all, &present);
	EXPECT_EQ(pvrsgx_check_transfer(core545, &all), -EINVAL, "first tile after last");
}

static void test_sgx530(void)
{
	const struct pvrsgx_cmd_core *c = &pvrsgx_cmd_core_sgx530;
	struct drm_powervr_sgx_cmd_render r = good_render();
	struct pvrsgx_cmd_render_all all;
	u64 present;

	EXPECT_EQ(c->va_bits, 28, "the SGX530's address bits");
	EXPECT_EQ(c->max_samples, 1, "the SGX530 is single-sampled");
	EXPECT_EQ(core545->max_samples, 4, "the SGX545 renders 4x");
	EXPECT_EQ(c->pds_row_bytes, 16, "the SGX530's PDS data row size");
	/* The 545's command layout; only the transfer adds an extension. */
	for (unsigned t = 0; t < PVRSGX_CMD_COUNT; t++) {
		EXPECT_EQ(c->cmds[t]->supported, 1, "the SGX530 command is enabled");
		EXPECT_EQ(c->cmds[t]->nr_fields, core545->cmds[t]->nr_fields,
			  "the SGX530 checks the SGX545's fields");
	}
	EXPECT_EQ(pvrsgx_cmd_copy(c->cmds[PVRSGX_CMD_RENDER], UPTR(&r), &all, &present), 0,
		  "an SGX530 render copies");
	/* The SGX545's render extension; occlusion results are the SGX545's alone. */
	EXPECT_EQ(pvrsgx_cmd_ext_mask(c->cmds[PVRSGX_CMD_RENDER]),
		  BIT_ULL(DRM_POWERVR_SGX_EXT_SGX545_RENDER),
		  "the SGX530 has the SGX545 render extension");
	EXPECT_EQ(pvrsgx_cmd_ext_mask(c->cmds[PVRSGX_CMD_TRANSFER]),
		  BIT_ULL(DRM_POWERVR_SGX_EXT_SGX530_TRANSFER) | BIT_ULL(DRM_POWERVR_SGX_EXT_SGX530_ZLS),
		  "the SGX530 transfer extensions");
}

static void test_sgx531_render(void)
{
	const struct pvrsgx_cmd_core *c = &pvrsgx_cmd_core_sgx531;
	struct pvrsgx_cmd_render_all r = { 0 };

	EXPECT_EQ(pvrsgx_check_render(c, &r, 1), 0, "no ZLS");
	r.sgx545_render.zls_control = PVRSGX_ZLS531_STORE;
	r.base.depth_addr = 0x01000010;
	EXPECT_EQ(pvrsgx_check_render(c, &r, 1), -EINVAL, "missing stencil");
	r.base.stencil_addr = 0x01400000;
	EXPECT_EQ(pvrsgx_check_render(c, &r, 1), 0, "store both planes");
	r.sgx545_render.zls_control = PVRSGX_ZLS531_LDST;
	EXPECT_EQ(pvrsgx_check_render(c, &r, 1), 0, "load and store both planes");
	r.base.depth_addr = 0;
	EXPECT_EQ(pvrsgx_check_render(c, &r, 1), -EINVAL, "missing depth");
	r.base.depth_addr = 0x01000004;
	EXPECT_EQ(pvrsgx_check_render(c, &r, 1), -EINVAL, "unaligned depth");
	r.base.depth_addr = 0x01000010;
	r.base.stencil_addr = 0x01400004;
	EXPECT_EQ(pvrsgx_check_render(c, &r, 1), -EINVAL, "unaligned stencil");
	r.base.stencil_addr = 0x04fffff0;
	EXPECT_EQ(pvrsgx_check_render(c, &r, 1), 0, "last aligned offset");
	r.base.stencil_addr += 16;
	EXPECT_EQ(pvrsgx_check_render(c, &r, 1), -EINVAL, "offset exceeds 26 bits");
	r.base.stencil_addr = 0x01400000;
	r.sgx545_render.zls_control = 4;
	EXPECT_EQ(pvrsgx_check_render(c, &r, 1), -EINVAL, "unsupported control");
}

/* The SGX544 in bring-up: a transfer as the SGX545's, a render with its own extension. */
static void test_sgx544(void)
{
	const struct pvrsgx_cmd_core *c = &pvrsgx_cmd_core_sgx544;
	const struct pvrsgx_cmd_def *def = c->cmds[PVRSGX_CMD_TRANSFER];
	struct drm_powervr_sgx_cmd_transfer t = {
		.head.size = sizeof(t),
		.bg_block_addr = 0x3e000200,
		.pixel_event_pds_addr = 0x2e000100,
		.pixel_event_pds_rows = 4,
		.last_tile_x = 3,
		.last_tile_y = 3,
	};
	struct pvrsgx_cmd_transfer_all all;
	struct pvrsgx_cmd_ctx x = ctx();
	u64 present;

	EXPECT_EQ(c->va_bits, 32, "the SGX544's address bits");
	EXPECT_EQ(c->max_samples, 4, "the SGX544 renders 4x");
	EXPECT_EQ(c->cmds[PVRSGX_CMD_RENDER]->supported, 1, "the SGX544 render");
	EXPECT_EQ(c->cmds[PVRSGX_CMD_TA_KICK]->supported, 1, "the SGX544 TA kick");
	EXPECT_EQ(pvrsgx_cmd_ext_mask(c->cmds[PVRSGX_CMD_RENDER]),
		  BIT_ULL(DRM_POWERVR_SGX_EXT_SGX544_RENDER) |
		  BIT_ULL(DRM_POWERVR_SGX_EXT_VIS_RESULTS) |
		  BIT_ULL(DRM_POWERVR_SGX_EXT_SGX544_ZLS), "the SGX544 render extensions");
	EXPECT_EQ(pvrsgx_cmd_ext_mask(c->cmds[PVRSGX_CMD_TA_KICK]), 0, "no SGX544 kick extension");
	EXPECT_EQ(def->supported, 1, "the SGX544 transfer");
	EXPECT_EQ(pvrsgx_cmd_ext_mask(def),
		  BIT_ULL(DRM_POWERVR_SGX_EXT_SGX544_TRANSFER_REGIONS) |
		  BIT_ULL(DRM_POWERVR_SGX_EXT_SGX544_TA),
		  "the SGX544 transfer extension");
	EXPECT_EQ(pvrsgx_cmd_copy(def, UPTR(&t), &all, &present), 0, "an SGX544 transfer copies");
	EXPECT_EQ(pvrsgx_cmd_check(c, def, &x, &all, present), 0, "its checks");
}

/* The SGX544 render: its extension's fields, and the kick's stream at 16 bytes. */
static void test_sgx544_render(void)
{
	const struct pvrsgx_cmd_core *c = &pvrsgx_cmd_core_sgx544;
	const struct pvrsgx_cmd_def *def = c->cmds[PVRSGX_CMD_RENDER];
	const struct pvrsgx_cmd_def *kdef = c->cmds[PVRSGX_CMD_TA_KICK];
	struct drm_powervr_sgx_cmd_render r = good_render();
	struct drm_powervr_sgx_ext_sgx544_render e = {
		.base.name = DRM_POWERVR_SGX_EXT_SGX544_RENDER,
		.bg_block_addr = 0x3e000200,
		.region_headers_addr = 0x3e001000,
	};
	struct drm_powervr_sgx_ext_sgx544_zls z = {
		.base.name = DRM_POWERVR_SGX_EXT_SGX544_ZLS,
		.flags = DRM_POWERVR_SGX_EXT_SGX544_ZLS_LOAD_FLAG,
	};
	struct drm_powervr_sgx_cmd_ta_kick k = { .head.size = sizeof(k), .vdm_base = 0x3e002000 };
	struct pvrsgx_cmd_render_all all;
	struct pvrsgx_cmd_ta_kick_all kall;
	struct pvrsgx_cmd_ctx x = ctx();
	u64 present;

	r.depth_addr = 0;
	r.head.extensions = UPTR(&e);
	EXPECT_EQ(submit_render(c, def, &r, &all), 0, "an SGX544 render");
	EXPECT_EQ(all.sgx544_render.bg_block_addr, 0x3e000200, "its background block");
	EXPECT_EQ(all.sgx544_render.region_headers_addr, 0x3e001000, "its region headers");
	e.flags = 1;
	EXPECT_EQ(submit_render(c, def, &r, &all), -EINVAL, "a reserved flag");
	e.flags = 0;
	e.region_headers_core_stride = 0x400;
	EXPECT_EQ(submit_render(c, def, &r, &all), 0, "a second core's region headers");
	e.region_headers_core_stride = 0x40010;
	EXPECT_EQ(submit_render(c, def, &r, &all), -EINVAL, "a core stride past the limit");
	e.region_headers_core_stride = 0;
	e.bg_block_addr = 0x3e000208;
	EXPECT_EQ(submit_render(c, def, &r, &all), -EINVAL, "a misaligned background block");
	e.bg_block_addr = 0x3e3fff00;
	EXPECT_EQ(submit_render(c, def, &r, &all), -EINVAL, "a background block past the mapping");
	e.bg_block_addr = 0x3e000200;
	e.region_headers_addr = 0;
	EXPECT_EQ(submit_render(c, def, &r, &all), -EINVAL, "no region headers");
	e.region_headers_addr = 0x3e001000;
	e.base.next = UPTR(&z);
	EXPECT_EQ(submit_render(c, def, &r, &all), 0, "depth and stencil kept");
	EXPECT_EQ(all.sgx544_zls.flags, DRM_POWERVR_SGX_EXT_SGX544_ZLS_LOAD_FLAG, "and loaded");
	z.flags = DRM_POWERVR_SGX_EXT_SGX544_ZLS_LOAD_FLAG << 1;
	EXPECT_EQ(submit_render(c, def, &r, &all), -EINVAL, "an unknown ZLS flag");
	z.flags = 0;
	z._padding_14 = 1;
	EXPECT_EQ(submit_render(c, def, &r, &all), -EINVAL, "ZLS padding in use");

	EXPECT_EQ(pvrsgx_cmd_copy(kdef, UPTR(&k), &kall, &present), 0, "an SGX544 TA kick copies");
	EXPECT_EQ(pvrsgx_cmd_check(c, kdef, &x, &kall, present), 0, "its checks");
	EXPECT_EQ(pvrsgx_cmd_check_mapped(c, kdef, &x, &kall, present), 0, "its 4 KiB mapped");
	k.vdm_base = 0x3e002004;
	EXPECT_EQ(pvrsgx_cmd_copy(kdef, UPTR(&k), &kall, &present), 0, "copies");
	EXPECT_EQ(pvrsgx_cmd_check(c, kdef, &x, &kall, present), -EINVAL, "a stream not at 16 bytes");
}

/* copy, checks and cross-field checks of a transfer on @core */
static int submit_transfer(const struct pvrsgx_cmd_core *core,
			   const struct drm_powervr_sgx_cmd_transfer *t)
{
	const struct pvrsgx_cmd_def *def = core->cmds[PVRSGX_CMD_TRANSFER];
	struct pvrsgx_cmd_transfer_all all;
	struct pvrsgx_cmd_ctx c = ctx();
	u64 present;
	int err;

	if (core->va_bits == 28)
		c.heaps[PVRSGX_CMD_HEAP_PDS_PIXEL].base = 0x0e000000;
	err = pvrsgx_cmd_copy(def, UPTR(t), &all, &present);
	if (!err)
		err = pvrsgx_cmd_check(core, def, &c, &all, present);
	if (!err)
		err = pvrsgx_cmd_check_mapped(core, def, &c, &all, present);
	return err ? err : pvrsgx_check_transfer(core, &all);
}

static void test_sgx530_transfer(void)
{
	const struct pvrsgx_cmd_core *c530 = &pvrsgx_cmd_core_sgx530;
	struct drm_powervr_sgx_ext_sgx530_transfer e = {
		.base.name = DRM_POWERVR_SGX_EXT_SGX530_TRANSFER,
		.flags = DRM_POWERVR_SGX_EXT_SGX530_TRANSFER_HOST_TILED,
		.region_headers_addr = 0x0f000400,
	};
	struct drm_powervr_sgx_cmd_transfer t = {
		.head.size = sizeof(t),
		.head.extensions = UPTR(&e),
		.bg_block_addr = 0x0f000200,
		.pixel_event_pds_addr = 0x0e000100,
		.pixel_event_pds_rows = 5,
		.last_tile_x = 3,
		.last_tile_y = 3,
	};

	EXPECT_EQ(submit_transfer(c530, &t), 0, "a host-tiled transfer on the SGX530");
	EXPECT_EQ(submit_transfer(core545, &t), -EOPNOTSUPP, "the SGX545 refuses it");
	e.region_headers_addr = 0x0f000408;
	EXPECT_EQ(submit_transfer(c530, &t), -EINVAL, "region headers not 16-aligned");
	e.region_headers_addr = 0;
	EXPECT_EQ(submit_transfer(c530, &t), -EINVAL, "host tiled without region headers");
	e.flags = 0;
	EXPECT_EQ(submit_transfer(c530, &t), 0, "the extension with both zero");
	e.region_headers_addr = 0x0f000400;
	EXPECT_EQ(submit_transfer(c530, &t), -EINVAL, "region headers without the flag");
	e.flags = 2;
	EXPECT_EQ(submit_transfer(c530, &t), -EINVAL, "an unknown flag");
	e.flags = DRM_POWERVR_SGX_EXT_SGX530_TRANSFER_HOST_TILED;
	e._padding_14 = 1;
	EXPECT_EQ(submit_transfer(c530, &t), -EINVAL, "nonzero padding");
	e._padding_14 = 0;

	/* the whole header array is mapped: 12 bytes a tile of the tile range */
	t.last_tile_x = 22;
	t.last_tile_y = 29;	/* 23 x 30 tiles, 8280 bytes */
	e.region_headers_addr = 0x0f400000 - 8288;	/* 16-aligned, 8 bytes to spare */
	EXPECT_EQ(submit_transfer(c530, &t), 0, "a header array inside its BO");
	e.region_headers_addr += 16;
	EXPECT_EQ(submit_transfer(c530, &t), -EINVAL, "a header array that runs past its BO");
	t.first_tile_x = 10;	/* 13 x 30 tiles: fits again */
	EXPECT_EQ(submit_transfer(c530, &t), 0, "a narrower tile range");
	t.first_tile_x = 23;
	t.last_tile_x = 3;
	EXPECT_EQ(submit_transfer(c530, &t), -EINVAL, "an inverted tile range");
}

static void test_sgx530_zls(void)
{
	const struct pvrsgx_cmd_core *c530 = &pvrsgx_cmd_core_sgx530;
	struct drm_powervr_sgx_ext_sgx530_zls z = {
		.base.name = DRM_POWERVR_SGX_EXT_SGX530_ZLS,
		.flags = DRM_POWERVR_SGX_EXT_SGX530_ZLS_LOAD,
		.depth_addr = 0x0f100000,
		.stencil_addr = 0x0f104000,
	};
	struct drm_powervr_sgx_ext_sgx530_transfer e = {
		.base.name = DRM_POWERVR_SGX_EXT_SGX530_TRANSFER,
		.base.next = UPTR(&z),
		.flags = DRM_POWERVR_SGX_EXT_SGX530_TRANSFER_HOST_TILED,
		.region_headers_addr = 0x0f000400,
	};
	struct drm_powervr_sgx_cmd_transfer t = {
		.head.size = sizeof(t),
		.head.extensions = UPTR(&e),
		.bg_block_addr = 0x0f000200,
		.pixel_event_pds_addr = 0x0e000100,
		.pixel_event_pds_rows = 5,
		.last_tile_x = 3,
		.last_tile_y = 3,
	};

	EXPECT_EQ(pvrsgx_zls530_control(3, 1, 1, 0), 0x3d9, "store both planes");
	EXPECT_EQ(pvrsgx_zls530_control(3, 1, 1, 1), 0x3ff, "also reload both planes");
	EXPECT_EQ(pvrsgx_zls530_control(49, 1, 0, 1), 0x317d, "800 pixels, depth only");
	EXPECT_EQ(pvrsgx_zls530_control(0, 0, 1, 1), 0x8b, "one tile, stencil only");
	EXPECT_EQ(submit_transfer(c530, &t), 0, "a host-tiled transfer with ZLS");
	EXPECT_EQ(submit_transfer(core545, &t), -EOPNOTSUPP, "the SGX545 refuses it");
	/* 4 x 4 tiles: 2 x 2 blocks, 16 KiB of depth and 4 KiB of stencil */
	z.depth_addr = 0x0f400000 - 0x4000;
	EXPECT_EQ(submit_transfer(c530, &t), 0, "depth that ends at its BO's end");
	z.depth_addr += 16;
	EXPECT_EQ(submit_transfer(c530, &t), -EINVAL, "depth that runs past its BO");
	z.depth_addr = 0x0f100008;
	EXPECT_EQ(submit_transfer(c530, &t), -EINVAL, "depth not 16-aligned");
	z.depth_addr = 0x0f100000;
	z.stencil_addr = 0x0f400000 - 0x1000;
	EXPECT_EQ(submit_transfer(c530, &t), 0, "stencil that ends at its BO's end");
	/* 5 x 3 tiles round up to 3 x 2 blocks: 24 KiB of depth, 6 KiB of stencil */
	t.last_tile_x = 4;
	t.last_tile_y = 2;
	EXPECT_EQ(submit_transfer(c530, &t), -EINVAL, "stencil short of a padded block");
	z.stencil_addr = 0x0f400000 - 0x1800;
	z.depth_addr = 0x0f400000 - 0x1800 - 0x6000;
	EXPECT_EQ(submit_transfer(c530, &t), 0, "padded depth and stencil, end to end");
	z.stencil_addr = 0;
	EXPECT_EQ(submit_transfer(c530, &t), 0, "depth only");
	z.flags = 2;
	EXPECT_EQ(submit_transfer(c530, &t), -EINVAL, "an unknown flag");
	z.flags = DRM_POWERVR_SGX_EXT_SGX530_ZLS_LOAD;
	z.depth_addr = 0;
	EXPECT_EQ(submit_transfer(c530, &t), -EINVAL, "a load with nothing to load");
	z.flags = 0;
	EXPECT_EQ(submit_transfer(c530, &t), 0, "the extension with all zero");
	/* mapped, but BIF_ZLS_REQ_BASE holds only bits 27:20 */
	z.depth_addr = 0x3e100000;
	z.stencil_addr = 0x3e104000;
	EXPECT_EQ(submit_transfer(c530, &t), -EINVAL, "ZLS buffers at or above 256 MiB");
	z.depth_addr = 0x0f100000;
	EXPECT_EQ(submit_transfer(c530, &t), -EINVAL, "stencil at or above 256 MiB");
	/* the SGX535's virtual addresses are 32-bit: its BIF_ZLS_REQ_BASE takes bits 31:20 */
	z.depth_addr = 0x3e100000;
	z.stencil_addr = 0x3e108000;
	e.region_headers_addr = 0x3e000400;
	t.bg_block_addr = 0x3e000200;
	t.pixel_event_pds_addr = 0x2e000100;
	EXPECT_EQ(submit_transfer(&pvrsgx_cmd_core_sgx535, &t), 0, "the SGX535's ZLS above 256 MiB");
	e.region_headers_addr = 0x0f000400;
	t.bg_block_addr = 0x0f000200;
	t.pixel_event_pds_addr = 0x0e000100;
	z.depth_addr = 0x0f100000;
	z.stencil_addr = 0;
	e.flags = 0;
	e.region_headers_addr = 0;
	EXPECT_EQ(submit_transfer(c530, &t), -EINVAL, "ZLS without host tiling");
	e.base.name = 0;	/* only the ZLS extension, first in the chain */
	t.head.extensions = UPTR(&z);
	EXPECT_EQ(submit_transfer(c530, &t), -EINVAL, "ZLS alone");
}

/* The SGX544's 3D-only render: the region headers come from the transfer extension. */
static void test_sgx544_transfer_regions(void)
{
	const struct pvrsgx_cmd_core *c = &pvrsgx_cmd_core_sgx544;
	struct drm_powervr_sgx_ext_sgx544_transfer_regions e = {
		.base.name = DRM_POWERVR_SGX_EXT_SGX544_TRANSFER_REGIONS,
		.region_headers_addr = 0x3e100000,
	};
	struct drm_powervr_sgx_cmd_transfer t = {
		.head.size = sizeof(t),
		.head.extensions = UPTR(&e),
		.bg_block_addr = 0x3e000200,
		.pixel_event_pds_addr = 0x2e000100,
		.pixel_event_pds_rows = 4,
		.last_tile_x = 3,
		.last_tile_y = 3,
	};

	EXPECT_EQ(submit_transfer(c, &t), 0, "a 3D-only render on the SGX544");
	EXPECT_EQ(submit_transfer(core545, &t), -EOPNOTSUPP, "the SGX545 refuses it");
	EXPECT_EQ(submit_transfer(&pvrsgx_cmd_core_sgx530, &t), -EOPNOTSUPP, "the SGX530 refuses it");
	e.region_headers_addr = 0;
	EXPECT_EQ(submit_transfer(c, &t), -EINVAL, "region headers with no address");
	e.region_headers_addr = 0x3e100008;
	EXPECT_EQ(submit_transfer(c, &t), -EINVAL, "region headers not 16-aligned");
	e.region_headers_addr = 0x3e100000;
	e.flags = 1;
	EXPECT_EQ(submit_transfer(c, &t), -EINVAL, "a flag the SGX544 has none of");
	e.flags = 0;
	e._padding_14 = 1;
	EXPECT_EQ(submit_transfer(c, &t), -EINVAL, "nonzero padding");
	e._padding_14 = 0;

	/* 4 x 4 tiles: 192 bytes of headers, the last ones ending at the heap's end */
	e.region_headers_addr = 0x3e400000 - 192;
	EXPECT_EQ(submit_transfer(c, &t), 0, "a header array ending at its heap's end");
	e.region_headers_addr += 16;
	EXPECT_EQ(submit_transfer(c, &t), -EINVAL, "a header array that runs past its heap");
	t.last_tile_x = 2;	/* 3 x 4 tiles: 144 bytes, so it fits again */
	EXPECT_EQ(submit_transfer(c, &t), 0, "a narrower tile range");
}

/* The SGX544's TA pass: the VDM control stream comes from the transfer extension. */
static void test_sgx544_ta(void)
{
	const struct pvrsgx_cmd_core *c = &pvrsgx_cmd_core_sgx544;
	struct drm_powervr_sgx_ext_sgx544_ta e = {
		.base.name = DRM_POWERVR_SGX_EXT_SGX544_TA,
		.vdm_addr = 0x3e100000,
		.width = 64,
		.height = 64,
	};
	struct drm_powervr_sgx_ext_sgx544_transfer_regions r = {
		.base.name = DRM_POWERVR_SGX_EXT_SGX544_TRANSFER_REGIONS,
		.region_headers_addr = 0x3e200000,
	};
	struct drm_powervr_sgx_cmd_transfer t = {
		.head.size = sizeof(t),
		.head.extensions = UPTR(&e),
		.bg_block_addr = 0x3e000200,
		.pixel_event_pds_addr = 0x2e000100,
		.pixel_event_pds_rows = 4,
		.last_tile_x = 3,
		.last_tile_y = 3,
	};

	e.base.next = UPTR(&r);
	EXPECT_EQ(submit_transfer(c, &t), 0, "a transfer with a TA on the SGX544");
	e.base.next = 0;
	EXPECT_EQ(submit_transfer(c, &t), -EINVAL, "a TA with no region array to mark");
	e.base.next = UPTR(&r);
	EXPECT_EQ(submit_transfer(core545, &t), -EOPNOTSUPP, "the SGX545 refuses it");
	EXPECT_EQ(submit_transfer(&pvrsgx_cmd_core_sgx530, &t), -EOPNOTSUPP, "the SGX530 refuses it");
	e.vdm_addr = 0;
	EXPECT_EQ(submit_transfer(c, &t), -EINVAL, "a TA with no VDM stream");
	e.vdm_addr = 0x3e100008;
	EXPECT_EQ(submit_transfer(c, &t), -EINVAL, "the VDM stream not 16-aligned");
	e.vdm_addr = 0x3e400000 - 4096;
	EXPECT_EQ(submit_transfer(c, &t), 0, "a stream ending at its heap's end");
	e.vdm_addr += 16;
	EXPECT_EQ(submit_transfer(c, &t), -EINVAL, "a stream that runs past its heap");
	e.vdm_addr = 0x3e100000;
	e.flags = 1;
	EXPECT_EQ(submit_transfer(c, &t), -EINVAL, "a flag the SGX544 has none of");
	e.flags = 0;
	e._padding_14 = 1;
	EXPECT_EQ(submit_transfer(c, &t), -EINVAL, "nonzero padding");
	e._padding_14 = 0;
	/* The target's size: 4 x 4 tiles of 32 pixels, so 128 x 128 is the most. */
	e.width = 128;
	e.height = 128;
	EXPECT_EQ(submit_transfer(c, &t), 0, "a target the size of the tile range");
	e.width = 129;
	EXPECT_EQ(submit_transfer(c, &t), -EINVAL, "a width past the tile range");
	e.width = 64;
	e.height = 129;
	EXPECT_EQ(submit_transfer(c, &t), -EINVAL, "a height past the tile range");
	e.height = 0;
	EXPECT_EQ(submit_transfer(c, &t), -EINVAL, "a TA with no height");
	e.height = 64;
	e.width = 0;
	EXPECT_EQ(submit_transfer(c, &t), -EINVAL, "a TA with no width");
	e.width = 64;
}

int main(void)
{
	test_render_copy();
	test_extensions();
	test_render_fields();
	test_render_4x();
	test_ta_kick();
	test_transfer();
	test_sgx530();
	test_sgx530_transfer();
	test_sgx530_zls();
	test_sgx531_render();
	test_sgx544();
	test_sgx544_render();
	test_sgx544_transfer_regions();
	test_sgx544_ta();
	if (failures) {
		fprintf(stderr, "cmd_test: %d failures\n", failures);
		return 1;
	}
	printf("cmd_test: all passed\n");
	return 0;
}
