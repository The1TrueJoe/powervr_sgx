// SPDX-License-Identifier: MIT
/* Copyright © 2026 Andrew Haines */

/*
 * The devices the model knows. Every value comes from this repository's docs
 * or the kernel's core table (drm/powervr_sgx/pvrsgx_core.c), named beside it;
 * a value marked GUESS is not in either, and the profile says so at run time.
 */
#include <string.h>

#include "sgxemu_int.h"

/* ID words, by the page that has them */
#define A31_CORE_ID_RAW			0x01191201	/* sgx544-a31.md "Identity": C 2026-12-10 */
#define A31_CORE_REV_RAW		0x00010105
#define A31_CLOCK_HZ			300000000	/* pll9, as the board's device tree sets it */
#define A31_GPU_BASE			0x01c40000	/* sun6i-a31.dtsi and sgx544-a31.md */
#define A31_GPU_SPI			97
#define OMAP4470_CORE_ID_RAW		0x01190000	/* sgx544-omap4470.md */
#define OMAP4470_CORE_REV_RAW		0x00010102
#define OMAP4470_CLOCK_HZ		307200000
/* C 2026-12-23 on the GT-I9500: the A31's ID with three in the cores field (b8-11), its 1.1.5 */
#define MP3_CORE_ID_RAW			0x01191301
#define MP3_CORE_REV_RAW		0x00010105
/* GUESS: the Exynos 5410's GPU clock is not in our docs; the A31's is used */
#define MP3_CLOCK_HZ			A31_CLOCK_HZ
/* three cores: core 2 at (2 + 2) * 16 KiB, past the MP2's 64 KiB (C 2026-12-24, its bank answers) */
#define MP3_WINDOW_BYTES		SGX_WINDOW_BYTES(3)
/*
 * The virtual SGX544MPn (n = 1 to 16): the A31's ID and revision with n in the cores field
 * (b8-11; sixteen reads 0 there, ASSUMPTION), the window (n + 2) x 16 KiB, the A31's clock,
 * and every per-core register by the formulas settled on two cores (the A31) and three
 * (the GT-I9500, C 2026-12-24); past three they are guesses
 * (docs/porting/sgx544-emulator.md, "Virtual parts"). No SoC has one past three.
 */
#define VIRTUAL_CORE_ID_RAW(n)		\
	((A31_CORE_ID_RAW & ~SGX544_CR_MASTER_CORE_ID_CORES_MASK) | \
	 FIELD_PREP(SGX544_CR_MASTER_CORE_ID_CORES_MASK, (n) % SGX_MAX_CORES))
#define VIRTUAL_MP(n) {							\
		.name = "virtual-mp" #n,					\
		.desc = "virtual SGX544MP" #n ": the per-core formulas, GUESSED past three cores", \
		.ops = &sgxemu_sgx544_ops,					\
		.family = SGXEMU_FAMILY_SGX544, .isa = SGXEMU_ISA_USSE2, .bus = SGXEMU_BUS_MMIO, \
		.cores = (n), .pipes = SGX544_PIPES, .master = true,		\
		.core_id_off = SGX544_CR_CORE_ID, .core_rev_off = SGX544_CR_CORE_REVISION, \
		.core_id = VIRTUAL_CORE_ID_RAW(n), .core_rev = A31_CORE_REV_RAW, \
		.master_core_id = VIRTUAL_CORE_ID_RAW(n), .master_core_rev = A31_CORE_REV_RAW, \
		.clock_hz = A31_CLOCK_HZ, .window_bytes = SGX_WINDOW_BYTES(n), \
		.num_dir_lists = SGX544_DIR_LISTS,				\
		.clocks_off_at_power_on = true,					\
		.dt_compatible = SGX544_EMU_COMPATIBLE,				\
		.emu_pci_device = SGX544_EMU_PCI_DEVICE,			\
		.code_base_addr_mask = SGX544_USE_CODE_BASE_ADDR_MASK,		\
		.code_base_unit_shift = SGX544_USE_CODE_BASE_UNIT_SHIFT,	\
	}
#define SGX545_CORE_ID_RAW		0x01150000	/* pvrsgx_core.c families[0] */
#define SGX545_CE5300_REV_RAW		0x0001000e
#define SGX545_CEDARVIEW_REV_RAW	0x0001000d
#define SGX545_CLOCK_HZ			400000000
#define SGX545_PCI_VENDOR		0x8086		/* AGENTS.md: CE5300 01:02.0 8086:089b */
#define SGX545_CE5300_PCI_DEVICE	0x089b
#define SGX530_CORE_ID_RAW		0x01120000	/* pvrsgx_core.c families[1] */
#define SGX530_OMAP3630_REV_RAW		0x00010205
#define SGX530_CLOCK_HZ			200000000
#define SGX535_CORE_ID_RAW		0x01130000	/* sgx535.md "Identity", read on our CE4100 */
#define SGX535_CE4100_REV_RAW		0x00010201
#define SGX535_CLOCK_HZ			400000000	/* the driver's; the CE4100's own is unknown */
#define SGX535_CE4100_PCI_DEVICE	0x2e5b		/* sgx535.md "The CE4100 integration" */
#define SGX_WINDOW_ONE_BANK_BYTES	0x4000		/* PVRSGX_REGS_MIN */
/* USSE pipes a core: the SGX544's four (g17 reads 0-3, docs/porting/sgx2-spilling.md) */
#define SGX544_PIPES			4
#define SGX544_DIR_LISTS		8
#define SGX545_DIR_LISTS		16
#define SGX530_DIR_LISTS		1

/* sgxemu-pci's IDs under QEMU's vendor ID (drm/powervr_sgx/pvrsgx_drv.c binds them) */
#define SGX544_EMU_PCI_DEVICE		0x5440
#define SGX530_EMU_PCI_DEVICE		0x5300
#define SGX544_EMU_COMPATIBLE		"img,powervr-sgx544-emu"
#define SGX530_EMU_COMPATIBLE		"img,powervr-sgx530-emu"

static const struct sgxemu_profile profiles[] = {
	{
		.name = "a31-mp2",
		.desc = "Allwinner A31, SGX544MP2 1.1.5 (the Nextway F9X)",
		.ops = &sgxemu_sgx544_ops,
		.family = SGXEMU_FAMILY_SGX544, .isa = SGXEMU_ISA_USSE2, .bus = SGXEMU_BUS_MMIO,
		.cores = 2, .pipes = SGX544_PIPES, .master = true,
		.core_id_off = SGX544_CR_CORE_ID, .core_rev_off = SGX544_CR_CORE_REVISION,
		.core_id = A31_CORE_ID_RAW, .core_rev = A31_CORE_REV_RAW,
		.master_core_id = A31_CORE_ID_RAW, .master_core_rev = A31_CORE_REV_RAW,
		.clock_hz = A31_CLOCK_HZ, .window_bytes = SGX_WINDOW_MP_BYTES,
		.soc_base = A31_GPU_BASE, .soc_irq = A31_GPU_SPI,
		.num_dir_lists = SGX544_DIR_LISTS,
		.clocks_off_at_power_on = true,
		.dt_compatible = SGX544_EMU_COMPATIBLE,
		.emu_pci_device = SGX544_EMU_PCI_DEVICE,
		.code_base_addr_mask = SGX544_USE_CODE_BASE_ADDR_MASK,
		.code_base_unit_shift = SGX544_USE_CODE_BASE_UNIT_SHIFT,
	},
	{
		.name = "omap4470",
		.desc = "TI OMAP4470, SGX544 1.1.2, one core (Kindle Fire HD 7 2013)",
		.ops = &sgxemu_sgx544_ops,
		.family = SGXEMU_FAMILY_SGX544, .isa = SGXEMU_ISA_USSE2, .bus = SGXEMU_BUS_MMIO,
		.wrapper = SGXEMU_WRAPPER_TI_OCP,
		.cores = 1, .pipes = SGX544_PIPES, .master = false,
		.core_id_off = SGX544_CR_CORE_ID, .core_rev_off = SGX544_CR_CORE_REVISION,
		.core_id = OMAP4470_CORE_ID_RAW, .core_rev = OMAP4470_CORE_REV_RAW,
		/* 0x4010 and 0x4014 read 0 (sgx544-omap4470.md) */
		.clock_hz = OMAP4470_CLOCK_HZ, .window_bytes = SGX_WINDOW_MP_BYTES,
		/* the OMAP4's GPU address and interrupt are omap4.dtsi's, not in our docs */
		.num_dir_lists = SGX544_DIR_LISTS,
		.dt_compatible = SGX544_EMU_COMPATIBLE,
		.emu_pci_device = SGX544_EMU_PCI_DEVICE,
		.code_base_addr_mask = SGX544_USE_CODE_BASE_ADDR_MASK,
		.code_base_unit_shift = SGX544_USE_CODE_BASE_UNIT_SHIFT,
	},
	{
		.name = "exynos5410-mp3",
		.desc = "Samsung Exynos 5410, SGX544MP3 (Galaxy S4 GT-I9500): GUESSED from the A31's",
		.ops = &sgxemu_sgx544_ops,
		.family = SGXEMU_FAMILY_SGX544, .isa = SGXEMU_ISA_USSE2, .bus = SGXEMU_BUS_MMIO,
		.cores = 3, .pipes = SGX544_PIPES, .master = true,
		.core_id_off = SGX544_CR_CORE_ID, .core_rev_off = SGX544_CR_CORE_REVISION,
		.core_id = MP3_CORE_ID_RAW, .core_rev = MP3_CORE_REV_RAW,
		.master_core_id = MP3_CORE_ID_RAW, .master_core_rev = MP3_CORE_REV_RAW,
		.clock_hz = MP3_CLOCK_HZ, .window_bytes = MP3_WINDOW_BYTES,
		.num_dir_lists = SGX544_DIR_LISTS,
		.clocks_off_at_power_on = true,
		.dt_compatible = SGX544_EMU_COMPATIBLE,
		.emu_pci_device = SGX544_EMU_PCI_DEVICE,
		.code_base_addr_mask = SGX544_USE_CODE_BASE_ADDR_MASK,
		.code_base_unit_shift = SGX544_USE_CODE_BASE_UNIT_SHIFT,
	},
	{
		.name = "ce5300",
		.desc = "Intel CE5300, SGX545 1.0.14 (PCI)",
		.ops = &sgxemu_sgx545_ops,
		.family = SGXEMU_FAMILY_SGX545, .isa = SGXEMU_ISA_USSE1, .bus = SGXEMU_BUS_PCI,
		.cores = 1,
		.core_id_off = SGX545_CR_CORE_ID, .core_rev_off = SGX545_CR_CORE_REVISION,
		.core_id = SGX545_CORE_ID_RAW, .core_rev = SGX545_CE5300_REV_RAW,
		.clock_hz = SGX545_CLOCK_HZ, .window_bytes = SGX_WINDOW_ONE_BANK_BYTES,
		.num_dir_lists = SGX545_DIR_LISTS, .pds_2dword_interleave = true,
		.pci_vendor = SGX545_PCI_VENDOR, .pci_device = SGX545_CE5300_PCI_DEVICE,
		.code_base_addr_mask = SGX545_USE_CODE_BASE_ADDR_MASK,
		.code_base_unit_shift = SGX545_USE_CODE_BASE_UNIT_SHIFT,
	},
	{
		/* Behind gma500's PCI function in the real machine; alone here. */
		.name = "cedarview",
		.desc = "Intel Cedarview, SGX545 1.0.13",
		.ops = &sgxemu_sgx545_ops,
		.family = SGXEMU_FAMILY_SGX545, .isa = SGXEMU_ISA_USSE1, .bus = SGXEMU_BUS_PCI,
		.cores = 1,
		.core_id_off = SGX545_CR_CORE_ID, .core_rev_off = SGX545_CR_CORE_REVISION,
		.core_id = SGX545_CORE_ID_RAW, .core_rev = SGX545_CEDARVIEW_REV_RAW,
		.clock_hz = SGX545_CLOCK_HZ, .window_bytes = SGX_WINDOW_ONE_BANK_BYTES,
		.num_dir_lists = SGX545_DIR_LISTS, .pds_2dword_interleave = true,
		.pci_vendor = SGX545_PCI_VENDOR,
		.code_base_addr_mask = SGX545_USE_CODE_BASE_ADDR_MASK,
		.code_base_unit_shift = SGX545_USE_CODE_BASE_UNIT_SHIFT,
	},
	{
		.name = "omap3630",
		.desc = "TI OMAP3630, SGX530 1.2.5",
		.family = SGXEMU_FAMILY_SGX530, .isa = SGXEMU_ISA_USSE1, .bus = SGXEMU_BUS_MMIO,
		.wrapper = SGXEMU_WRAPPER_TI_OCP,
		.cores = 1,
		.core_id_off = SGX530_CR_CORE_ID, .core_rev_off = SGX530_CR_CORE_REVISION,
		.core_id = SGX530_CORE_ID_RAW, .core_rev = SGX530_OMAP3630_REV_RAW,
		.clock_hz = SGX530_CLOCK_HZ, .window_bytes = SGX_WINDOW_ONE_BANK_BYTES,
		.num_dir_lists = SGX530_DIR_LISTS,
		.dt_compatible = SGX530_EMU_COMPATIBLE,
		.code_base_addr_mask = SGX530_USE_CODE_BASE_ADDR_MASK,
		.code_base_unit_shift = SGX530_USE_CODE_BASE_UNIT_SHIFT,
		.doutu_offset_bytes = true, .event_pds_offset = true,
		.emu_pci_device = SGX530_EMU_PCI_DEVICE,
	},
	{
		/*
		 * The SGX530's identity, clock and reset registers, invalidates and PDS data
		 * layout; the SGX545's BIF (16 directory lists, 32-bit), code bases and full-range
		 * event PDS address; DOUTU offsets in bytes (docs/porting/cores/sgx535.md). The
		 * microkernel runs the SGX545's TA and 3D tables, so the model is the SGX545's.
		 */
		.name = "ce4100",
		.desc = "Intel CE4100, SGX535 1.2.1 (PCI)",
		.ops = &sgxemu_sgx545_ops,
		.family = SGXEMU_FAMILY_SGX535, .isa = SGXEMU_ISA_USSE1, .bus = SGXEMU_BUS_PCI,
		.cores = 1,
		.core_id_off = SGX530_CR_CORE_ID, .core_rev_off = SGX530_CR_CORE_REVISION,
		.core_id = SGX535_CORE_ID_RAW, .core_rev = SGX535_CE4100_REV_RAW,
		.clock_hz = SGX535_CLOCK_HZ, .window_bytes = SGX_WINDOW_ONE_BANK_BYTES,
		.num_dir_lists = SGX545_DIR_LISTS,
		.pci_vendor = SGX545_PCI_VENDOR, .pci_device = SGX535_CE4100_PCI_DEVICE,
		.code_base_addr_mask = SGX545_USE_CODE_BASE_ADDR_MASK,
		.code_base_unit_shift = SGX545_USE_CODE_BASE_UNIT_SHIFT,
		.doutu_offset_bytes = true,
	},
	VIRTUAL_MP(1), VIRTUAL_MP(2), VIRTUAL_MP(3), VIRTUAL_MP(4),
	VIRTUAL_MP(5), VIRTUAL_MP(6), VIRTUAL_MP(7), VIRTUAL_MP(8),
	VIRTUAL_MP(9), VIRTUAL_MP(10), VIRTUAL_MP(11), VIRTUAL_MP(12),
	VIRTUAL_MP(13), VIRTUAL_MP(14), VIRTUAL_MP(15), VIRTUAL_MP(16),
};

const struct sgxemu_profile *sgxemu_profile_get(unsigned int i)
{
	return i < sizeof(profiles) / sizeof(profiles[0]) ? &profiles[i] : NULL;
}

const struct sgxemu_profile *sgxemu_profile_find(const char *name)
{
	for (unsigned int i = 0; sgxemu_profile_get(i); i++)
		if (!strcmp(profiles[i].name, name))
			return &profiles[i];
	return NULL;
}

const char *sgxemu_profile_name(const struct sgxemu_profile *p)
{
	return p->name;
}

const char *sgxemu_profile_desc(const struct sgxemu_profile *p)
{
	return p->desc;
}

unsigned int sgxemu_profile_cores(const struct sgxemu_profile *p)
{
	return p->cores;
}

unsigned int sgxemu_profile_pipes(const struct sgxemu_profile *p)
{
	return p->pipes;
}

uint32_t sgxemu_profile_window_bytes(const struct sgxemu_profile *p)
{
	return p->window_bytes;
}

uint64_t sgxemu_profile_soc_base(const struct sgxemu_profile *p)
{
	return p->soc_base;
}

unsigned int sgxemu_profile_soc_irq(const struct sgxemu_profile *p)
{
	return p->soc_irq;
}

const char *sgxemu_profile_dt_compatible(const struct sgxemu_profile *p)
{
	return p->dt_compatible;
}

bool sgxemu_profile_pci_id(const struct sgxemu_profile *p, uint16_t *vendor, uint16_t *device)
{
	if (!p->pci_vendor || !p->pci_device)
		return false;
	*vendor = p->pci_vendor;
	*device = p->pci_device;
	return true;
}

/* sgxemu-pci's device ID under QEMU's vendor ID, for a profile with no real PCI ID; 0 if none */
uint16_t sgxemu_profile_emu_pci_device(const struct sgxemu_profile *p)
{
	return p->emu_pci_device;
}
