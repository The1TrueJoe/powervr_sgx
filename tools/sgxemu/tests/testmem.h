/* SPDX-License-Identifier: MIT */
/* Copyright © 2026 Andrew Haines */

/* A small flat memory for the tests: the host side of libsgxemu's DMA, and a GPU page table over it. */
#ifndef SGXEMU_TESTMEM_H
#define SGXEMU_TESTMEM_H

#include <stdint.h>
#include <string.h>

#include "sgxemu.h"

#define TESTMEM_BYTES		(4u << 20)
#define TESTMEM_PAGE_BYTES	4096u
#define TESTMEM_PD_PA		0x1000u
#define TESTMEM_PT_PA		0x2000u
#define TESTMEM_PTE_VALID_FLAG	1u

struct testmem {
	uint8_t b[TESTMEM_BYTES];
};

static int testmem_read(void *opaque, uint64_t pa, void *buf, size_t len)
{
	struct testmem *m = opaque;

	if (pa >= TESTMEM_BYTES || len > TESTMEM_BYTES - pa)
		return -1;
	memcpy(buf, m->b + pa, len);
	return 0;
}

static int testmem_write(void *opaque, uint64_t pa, const void *buf, size_t len)
{
	struct testmem *m = opaque;

	if (pa >= TESTMEM_BYTES || len > TESTMEM_BYTES - pa)
		return -1;
	memcpy(m->b + pa, buf, len);
	return 0;
}

static void testmem_w32(struct testmem *m, uint32_t pa, uint32_t v)
{
	memcpy(m->b + pa, &v, sizeof(v));
}

static inline uint32_t testmem_r32(const struct testmem *m, uint32_t pa)
{
	uint32_t v;

	memcpy(&v, m->b + pa, sizeof(v));
	return v;
}

/* One page directory entry, one page table: device address = physical address over the whole memory. */
static inline void testmem_map_identity(struct testmem *m)
{
	testmem_w32(m, TESTMEM_PD_PA, TESTMEM_PT_PA | TESTMEM_PTE_VALID_FLAG);
	for (uint32_t pa = 0; pa < TESTMEM_BYTES; pa += TESTMEM_PAGE_BYTES)
		testmem_w32(m, TESTMEM_PT_PA + pa / TESTMEM_PAGE_BYTES * 4, pa | TESTMEM_PTE_VALID_FLAG);
}

#endif
