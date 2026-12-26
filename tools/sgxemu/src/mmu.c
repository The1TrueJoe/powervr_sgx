// SPDX-License-Identifier: MIT
/* Copyright © 2026 Andrew Haines */

/*
 * The BIF's MMU: two levels, 4 KiB pages, 32-bit device addresses and entries
 * (drm/powervr_sgx/pvrsgx_hw.h, the same on every core). A requestor's
 * directory list comes from BIF_BANK0's index for it; the 3D's goes through
 * list 0 while 0x0bb4 reads 0 ("End of tile", thirteenth round). A fault
 * latches BIF_INT_STAT (requestor bit, type 1) and BIF_FAULT (the page) in the
 * core that made the request ("The first task ran").
 */
#include <string.h>

#include "sgxemu_int.h"
#include "usse2_jit.h"

/* BIF_FAULT keeps the page and, in the hardware's words, low bits whose meaning is unknown; the model keeps the page */
#define SGX_BIF_FAULT_ADDR_MASK		SGX_MMU_ADDR_MASK

static uint32_t dir_list_reg(unsigned int n)
{
	return n ? SGX_CR_BIF_DIR_LIST_BASE1 + 4 * (n - 1) : SGX_CR_BIF_DIR_LIST_BASE0;
}

static unsigned int dir_list(struct sgxemu *e, unsigned int core, enum sgxemu_req req)
{
	uint32_t bank0 = e->core[core].w[SGX_CR_BIF_BANK0 / 4];

	if (e->p->num_dir_lists <= 1)
		return 0;
	switch (req) {
	case SGXEMU_REQ_EDM:
		return FIELD_GET(SGX_CR_BIF_BANK0_INDEX_EDM_MASK, bank0);
	case SGXEMU_REQ_TA:
		return FIELD_GET(SGX_CR_BIF_BANK0_INDEX_TA_MASK, bank0);
	case SGXEMU_REQ_3D:
		if (e->p->family == SGXEMU_FAMILY_SGX544 && !e->core[core].w[SGX544_CR_0BB4 / 4])
			return 0;
		return FIELD_GET(SGX_CR_BIF_BANK0_INDEX_3D_MASK, bank0);
	case SGXEMU_REQ_HOST:
		return FIELD_GET(SGX_CR_BIF_BANK0_INDEX_HOST_MASK, bank0);
	case SGXEMU_REQ_2D:
		return FIELD_GET(SGX_CR_BIF_BANK0_INDEX_2D_MASK, bank0);
	}
	return 0;
}

static int rd32(struct sgxemu *e, uint64_t pa, uint32_t *v)
{
	uint8_t b[4];

	if (!e->host.dma_read || e->host.dma_read(e->host.opaque, pa, b, sizeof(b)))
		return -1;
	*v = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
	return 0;
}

static void fault(struct sgxemu *e, unsigned int core, unsigned int reqbit, uint32_t va)
{
	struct sgxemu_bank *b = &e->core[core];

	e->stats.mmu_faults++;
	if (!(b->w[SGX_CR_BIF_INT_STAT / 4] & SGX_CR_BIF_INT_STAT_FAULT_REQ_MASK)) {
		b->w[SGX_CR_BIF_INT_STAT / 4] =
			BIT(reqbit) | (sgxemu_layout_530(e->p) ? 0 :
				       FIELD_PREP(SGX_CR_BIF_INT_STAT_FAULT_TYPE_MASK,
						  SGX_CR_BIF_INT_STAT_FAULT_TYPE_VAL_UNMAPPED));
		b->w[SGX_CR_BIF_FAULT / 4] = va & SGX_BIF_FAULT_ADDR_MASK;
	}
	sgxemu_logf(e, SGXEMU_TRACE_MMU_FLAG, "core %u: page fault at 0x%08x (requestor b%u)", core,
		    va, reqbit);
}

/* @tables, if not NULL, gets the directory's and the page table's own addresses */
int sgxemu_mmu_walk(struct sgxemu *e, unsigned int core, enum sgxemu_req req, uint32_t va,
		    uint64_t *pa, uint64_t tables[SGXEMU_MMU_LEVELS])
{
	uint32_t pd = e->core[core].w[dir_list_reg(dir_list(e, core, req)) / 4] & SGX_MMU_ADDR_MASK;
	uint32_t pde, pte;

	if (!pd || rd32(e, pd + 4 * FIELD_GET(SGX_MMU_PD_INDEX_MASK, va), &pde) ||
	    !(pde & SGX_MMU_PDE_VALID_FLAG))
		return -1;
	if (rd32(e, (pde & SGX_MMU_ADDR_MASK) + 4 * FIELD_GET(SGX_MMU_PT_INDEX_MASK, va), &pte) ||
	    !(pte & SGX_MMU_PTE_VALID_FLAG))
		return -1;
	if (tables) {
		tables[0] = pd;
		tables[1] = pde & SGX_MMU_ADDR_MASK;
	}
	*pa = (pte & SGX_MMU_ADDR_MASK) | (va & (SGX_MMU_PAGE_BYTES - 1));
	return 0;
}

int sgxemu_mmu_translate(struct sgxemu *e, unsigned int core, enum sgxemu_req req, uint32_t va,
			 bool write, uint64_t *pa)
{
	(void)write;
	if (e->jit)
		return sgxemu_jit_translate(e, core, req, va, pa);
	return sgxemu_mmu_walk(e, core, req, va, pa, NULL);
}

/* With the reset's bypass bits left in BIF_CTRL nothing kicked reaches memory and nothing faults. */
static bool bypassed(struct sgxemu *e, unsigned int core)
{
	return e->p->family == SGXEMU_FAMILY_SGX544 &&
	       (e->core[core].w[SGX_CR_BIF_CTRL / 4] & SGX544_CR_BIF_CTRL_RESET_RAW);
}

static int access(struct sgxemu *e, unsigned int core, enum sgxemu_req req, unsigned int reqbit,
		  uint32_t va, void *buf, size_t len, bool write)
{
	uint8_t *p = buf;

	if (bypassed(e, core)) {
		sgxemu_logf(e, SGXEMU_TRACE_MMU_FLAG, "core %u: 0x%08x with the MMU bypassed: dropped",
			    core, va);
		if (!write)
			memset(buf, 0, len);
		return 0;
	}
	while (len) {
		uint32_t in_page = SGX_MMU_PAGE_BYTES - (va & (SGX_MMU_PAGE_BYTES - 1));
		size_t n = len < in_page ? len : in_page;
		uint64_t pa;
		int err;

		if (sgxemu_mmu_translate(e, core, req, va, write, &pa)) {
			fault(e, core, reqbit, va);
			return -1;
		}
		if (write && e->jit)
			sgxemu_jit_written(e, pa, n);
		err = write ? (e->host.dma_write ? e->host.dma_write(e->host.opaque, pa, p, n) : -1) :
			      (e->host.dma_read ? e->host.dma_read(e->host.opaque, pa, p, n) : -1);
		if (err) {
			fault(e, core, reqbit, va);
			return -1;
		}
		va += (uint32_t)n;
		p += n;
		len -= n;
	}
	return 0;
}

bool sgxemu_mmu_bypassed(struct sgxemu *e, unsigned int core)
{
	return bypassed(e, core);
}

int sgxemu_mmu_read(struct sgxemu *e, unsigned int core, enum sgxemu_req req, unsigned int reqbit,
		    uint32_t va, void *buf, size_t len)
{
	return access(e, core, req, reqbit, va, buf, len, false);
}

int sgxemu_mmu_write(struct sgxemu *e, unsigned int core, enum sgxemu_req req, unsigned int reqbit,
		     uint32_t va, const void *buf, size_t len)
{
	return access(e, core, req, reqbit, va, (void *)buf, len, true);
}
