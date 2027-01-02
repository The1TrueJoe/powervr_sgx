// SPDX-License-Identifier: MIT
/* Copyright © 2026 Joseph Telaak */

/*
 * sgxgen: SGX545 frames from code alone. See sgxgen.h and docs/GEN.md.
 *
 * Tags in the comments follow STATE.md: [C] proven by a replay, [D] from a
 * diff or the DDK code that writes it, [G] guess (the value the DDK uses,
 * meaning unknown).
 */
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef SGXGEN_DRM
#include <dirent.h>
#include <fcntl.h>
#include <sys/mman.h>
int ioctl(int fd, unsigned long req, ...);	/* musl's sys/ioctl.h clashes with the kernel's _IOC */
#endif

#include "sgxgen.h"
#include "usse_progs.h"
#include "pvrsgx_pds_interleave.h"

/* SGX heap ids (low byte of ui32HeapID) */
enum { H_GENERAL = 0, H_TADATA = 1, H_KDATA = 3, H_PIXSHADER = 4, H_VTXSHADER = 5, H_PDSPIXEL = 6,
       H_PDSVERTEX = 7, H_SYNC = 8, H_3DPARAMS = 10 };

/* Placement: every PDS program the DDK makes starts on 32 bytes, every USSE program
 * GL allocates on 128, every DMA source on 32 [G: what the hardware needs is untested] */
#define PDS_ALIGN 0x40
#define USSE_ALIGN 0x80
#define DMA_ALIGN 0x20

#define die(...) do { fprintf(stderr, "sgxgen: " __VA_ARGS__); fputc('\n', stderr); exit(1); } while (0)

static uint32_t f32(float x)
{
	uint32_t u;

	memcpy(&u, &x, 4);
	return u;
}

/* float -> IEEE half, round to nearest even (finite inputs) */
static uint32_t f16(float x)
{
	uint32_t u = f32(x), s = (u >> 16) & 0x8000, m = u & 0x7fffff;
	int e = (int)((u >> 23) & 0xff) - 127 + 15;

	if (e >= 31)
		return s | 0x7c00;
	if (e <= 0) {
		if (e < -10)
			return s;
		m |= 0x800000;
		uint32_t sh = (uint32_t)(14 - e), r = m >> sh, rem = m & ((1u << sh) - 1), half = 1u << (sh - 1);

		if (rem > half || (rem == half && (r & 1)))
			r++;
		return s | r;
	}
	uint32_t r = (uint32_t)e << 10 | m >> 13, rem = m & 0x1fff;

	if (rem > 0x1000 || (rem == 0x1000 && (r & 1)))
		r++;
	return s | r;
}

static uint32_t u8(float x)
{
	return x <= 0 ? 0 : x >= 1 ? 255 : (uint32_t)lrintf(x * 255.0f);
}

static uint32_t argb8888(const float rgba[4])
{
	return u8(rgba[3]) << 24 | u8(rgba[0]) << 16 | u8(rgba[1]) << 8 | u8(rgba[2]);
}

/* ------------------------------------------------------------------ memory */

#ifdef SGXGEN_DRM
static int xioctl(int fd, unsigned long req, void *arg)
{
	int r;

	do
		r = ioctl(fd, req, arg);
	while (r == -1 && (errno == EINTR || errno == EAGAIN));
	return r == -1 ? -errno : 0;
}

/* Map handle's first size bytes at addr in the device's VM. */
static int vm_map(struct sgx_dev *d, uint32_t handle, uint64_t addr, uint64_t size)
{
	struct drm_powervr_sgx_vm_bind_op op = {
		.op = DRM_POWERVR_SGX_VM_BIND_OP_MAP, .handle = handle, .device_addr = addr, .size = size,
	};
	struct drm_powervr_sgx_ioctl_vm_bind_args a = {
		.vm_context_handle = d->vm, .flags = DRM_POWERVR_SGX_VM_BIND_FLAG_SYNC,
		.ops = { .stride = sizeof(op), .count = 1, .array = (uintptr_t)&op },
	};

	return xioctl(d->fd, DRM_IOCTL_POWERVR_SGX_VM_BIND, &a);
}

/*
 * A shmem object mapped in the VM at the next free address of the heap, and
 * CPU-mapped. In the USSE heaps it is a code object instead: no CPU mapping,
 * map is a copy the caller uploads (sgx_bo_upload).
 */
static void bo_alloc(struct sgx_dev *d, struct sgx_bo *bo, uint32_t heap, uint32_t attribs, uint32_t size,
		     uint32_t align)
{
	int code = heap == H_PIXSHADER || heap == H_VTXSHADER;
	struct drm_powervr_sgx_ioctl_create_bo_args cb = {
		.size = (size + 0xfff) & ~0xfffu,
		.flags = code ? DRM_POWERVR_SGX_BO_CODE : DRM_POWERVR_SGX_BO_ALLOW_CPU_ACCESS,
	};
	struct drm_powervr_sgx_ioctl_get_bo_mmap_offset_args mo = {};
	uint32_t a = align < 0x1000 ? 0x1000 : align, addr;
	void *p;
	int e;

	(void)attribs;
	if (!d->heap_base[heap])
		die("heap %u is the kernel's", heap);
	addr = ((d->heap_next[heap] ? d->heap_next[heap] : d->heap_base[heap] + 0x1000) + a - 1) & ~(a - 1);
	if ((e = xioctl(d->fd, DRM_IOCTL_POWERVR_SGX_CREATE_BO, &cb)))
		die("CREATE_BO %#x failed: %d", size, e);
	if (code) {
		p = calloc(1, cb.size);
		if (!p)
			die("out of memory");
	} else {
		mo.handle = cb.handle;
		if ((e = xioctl(d->fd, DRM_IOCTL_POWERVR_SGX_GET_BO_MMAP_OFFSET, &mo)))
			die("GET_BO_MMAP_OFFSET failed: %d", e);
		p = mmap(NULL, cb.size, PROT_READ | PROT_WRITE, MAP_SHARED, d->fd, mo.offset);
		if (p == MAP_FAILED)
			die("mmap failed: %d", errno);
	}
	if ((e = vm_map(d, cb.handle, addr, cb.size)))
		die("VM_BIND heap %u at %#x +%#llx failed: %d", heap, addr, (unsigned long long)cb.size, e);
	d->heap_next[heap] = addr + cb.size;
	bo->handle = cb.handle;
	bo->code = code;
	bo->uploaded = 0;
	bo->va = addr;
	bo->size = size;
	bo->map = p;
	memset(bo->map, 0, size);
	if (d->verbose)
		fprintf(stderr, "sgxgen: heap %2u %#010x +%#x\n", heap, bo->va, size);
}

/* An object the caller holds (an imported dma-buf) mapped at the next free address of the heap. */
static void bo_map_handle(struct sgx_dev *d, struct sgx_bo *bo, uint32_t heap, uint32_t handle, uint32_t size,
			  uint32_t *map)
{
	uint32_t addr = (d->heap_next[heap] ? d->heap_next[heap] : d->heap_base[heap] + 0x1000);
	int e;

	size = (size + 0xfff) & ~0xfffu;
	if ((e = vm_map(d, handle, addr, size)))
		die("VM_BIND of handle %u at %#x +%#x failed: %d", handle, addr, size, e);
	d->heap_next[heap] = addr + size;
	memset(bo, 0, sizeof(*bo));
	bo->handle = handle;
	bo->va = addr;
	bo->size = size;
	bo->map = map;
	if (d->verbose)
		fprintf(stderr, "sgxgen: heap %2u %#010x +%#x (handle %u)\n", heap, bo->va, size, handle);
}
#else
static void bo_alloc(struct sgx_dev *d, struct sgx_bo *bo, uint32_t heap, uint32_t attribs, uint32_t size,
		     uint32_t align)
{
	int e = pvr_alloc(&d->pvr, &bo->b, heap, attribs, size, align);

	if (e)
		die("ALLOC_DEVICEMEM heap %u size %#x failed: %d", heap, size, e);
	if ((e = pvr_map(&d->pvr, &bo->b)))
		die("map of %#x failed: %d", bo->b.devva, e);
	bo->va = bo->b.devva;
	bo->size = size;
	bo->map = bo->b.cpu;
	memset(bo->map, 0, size);
	if (d->verbose)
		fprintf(stderr, "sgxgen: heap %2u %#010x +%#x\n", heap, bo->va, size);
}
#endif

static void ring_init(struct sgx_dev *d, struct sgx_ring *r, uint32_t heap, uint32_t size)
{
	uint32_t align = 0x1000;

#ifdef SGXGEN_DRM
	/* a code ring stays in one code base window, as UPLOAD_CODE wants of an object with
	 * phas.i targets: aligned to its (power of two) size, as Mesa's code chunks are */
	if (heap == H_PIXSHADER || heap == H_VTXSHADER)
		align = size;
#endif
	bo_alloc(d, &r->bo, heap, 0x1, size, align);
	/* nothing at a heap's first byte: a PDS state word or DOUTU word of 0 would name it */
	r->used = 0x100;
}

static struct sgx_ptr ring_alloc(struct sgx_ring *r, uint32_t size, uint32_t align)
{
	struct sgx_ptr p;
	uint32_t o = (r->used + align - 1) & ~(align - 1);

	if (o + size > r->bo.size)
		die("ring at %#x full (%#x + %#x)", r->bo.va, o, size);
	r->used = o + size;
	p.va = r->bo.va + o;
	p.p = r->bo.map + o / 4;
	return p;
}

#define CTX_RINGS(c) { &(c)->pds_pix, &(c)->pds_vtx, &(c)->usse_pix, &(c)->usse_vtx, &(c)->gen }

void sgx_ctx_mark(struct sgx_ctx *c)
{
	struct sgx_ring *rs[] = CTX_RINGS(c);

	for (unsigned i = 0; i < sizeof(rs) / sizeof(rs[0]); i++)
		rs[i]->mark = rs[i]->used;
}

/*
 * A code object takes each instruction once while it is mapped (UPLOAD_CODE
 * refuses to rewrite below what it holds), so a code ring keeps what it has
 * uploaded: rewinding into it would leave the GPU running the old programs.
 */
void sgx_ctx_rewind(struct sgx_ctx *c)
{
	struct sgx_ring *rs[] = CTX_RINGS(c);

	for (unsigned i = 0; i < sizeof(rs) / sizeof(rs[0]); i++) {
		rs[i]->used = rs[i]->mark;
#ifdef SGXGEN_DRM
		if (rs[i]->bo.code && rs[i]->used < rs[i]->bo.uploaded)
			rs[i]->used = rs[i]->bo.uploaded;
#endif
	}
}

/* ------------------------------------------------------------------ USSE */

/* Load a program assembled by mkusse.py; phas.i targets are relocated to the
 * program's place in its code heap (ISA.md: pc is absolute, in instructions). */
static uint32_t usse_load(struct sgx_ctx *c, const struct usse_prog *pr, int vertex)
{
	struct sgx_ring *r = vertex ? &c->usse_vtx : &c->usse_pix;
	struct sgx_ptr p;

	/* Probe (SGX530): the SGX535's one-phase state and vertex emits. */
	/* =state or =vs limits it to the state-emit or the vertex programs; =state1 is
	 * =state with the one-emit ending, whose last instruction SGXGEN_STATE_LAST=lo,hi
	 * replaces (an emit-encoding sweep) */
	const char *e530 = getenv("SGXGEN_EMIT530");
	static uint32_t patched[64];

	/* =statep: the state task emits its DMA'd words from pa0, with no o-bank write */
	if (e530 && !strcmp(e530, "statep")) {
		for (unsigned i = 0; i < sizeof(usse_emit530p) / sizeof(usse_emit530p[0]); i++)
			if (usse_emit530p[i][0] == pr) {
				pr = usse_emit530p[i][1];
				break;
			}
		e530 = NULL;
	}
	if (e530 && !strcmp(e530, "state1")) {
		for (unsigned i = 0; i < sizeof(usse_emit530s) / sizeof(usse_emit530s[0]); i++)
			if (usse_emit530s[i][0] == pr) {
				pr = usse_emit530s[i][1];
				if (getenv("SGXGEN_STATE_LAST") && pr->n <= 32) {
					static struct usse_prog cp;
					const char *v = getenv("SGXGEN_STATE_LAST");

					memcpy(patched, pr->w, pr->n * 8);
					patched[2 * pr->n - 2] = (uint32_t)strtoul(v, NULL, 0);
					patched[2 * pr->n - 1] = (uint32_t)strtoul(strchr(v, ',') + 1, NULL, 0);
					cp = *pr;
					cp.w = patched;
					pr = &cp;
				}
				break;
			}
		e530 = NULL;
	}
	if (e530)
		for (unsigned i = 0; i < sizeof(usse_emit530) / sizeof(usse_emit530[0]); i++)
			if (usse_emit530[i][0] == pr &&
			    !(!strcmp(e530, "state") && strncmp(pr->name, "state_emit", 10)) &&
			    !(!strcmp(e530, "vs") && !strncmp(pr->name, "state_emit", 10))) {
				pr = usse_emit530[i][1];
				break;
			}
	p = ring_alloc(r, pr->n * 8, USSE_ALIGN);
	/* from the start of its 512 KiB code base window, not the heap (ISA.md) */
	uint32_t pc0 = ((p.va - c->dev->heap_base[vertex ? H_VTXSHADER : H_PIXSHADER]) & 0x7ffff) / 8;

	memcpy(p.p, pr->w, pr->n * 8);
	for (unsigned i = 0; i < pr->nreloc; i++)
		p.p[2 * pr->reloc[i]] += pc0;
	return p.va;
}

uint32_t sgx_usse_load(struct sgx_ctx *c, int vertex, const uint32_t *w, unsigned n, const unsigned *reloc,
		       unsigned nreloc)
{
	struct sgx_ring *r = vertex ? &c->usse_vtx : &c->usse_pix;
	struct sgx_ptr p = ring_alloc(r, n * 8, USSE_ALIGN);
	/* from the start of its 512 KiB code base window, not the heap (ISA.md) */
	uint32_t pc0 = ((p.va - c->dev->heap_base[vertex ? H_VTXSHADER : H_PIXSHADER]) & 0x7ffff) / 8;

	memcpy(p.p, w, n * 8);
	for (unsigned i = 0; i < nreloc; i++)
		p.p[2 * reloc[i]] += pc0;
	return p.va;
}

void sgx_bo_alloc(struct sgx_dev *d, struct sgx_bo *bo, uint32_t heap, uint32_t attribs, uint32_t size,
		  uint32_t align)
{
	bo_alloc(d, bo, heap, attribs, size, align);
}

/* The device's code base window and DOUTU offset form (DEV_QUERY: the USSE heaps'
 * usse_window_log2, DRM_POWERVR_SGX_CAP_DOUTU_OFFSET_BYTES); the SGX545's by default */
static uint32_t usse_window_log2 = 19;
static int doutu_offset_bytes;

/* DOUTU word 0 (PDS.md): code base register (pixel 0-9 at the pixel heap + n windows,
 * vertex 10+), the offset in that window at b4, temporaries in fours at b24 */
static uint32_t doutu_w0(struct sgx_ctx *c, uint32_t va, int vertex, uint32_t temps)
{
	uint32_t off = va - c->dev->heap_base[vertex ? H_VTXSHADER : H_PIXSHADER];
	uint32_t win = usse_window_log2, in = off & ((1u << win) - 1);
	uint32_t w0 = ((temps + 3) >> 2) << 24 | ((off >> win) + (vertex ? 10 : 0));

	/* The SGX530 (DRM_POWERVR_SGX_CAP_DOUTU_OFFSET_BYTES) takes the offset in bytes at
	 * b4, in a 32 KiB window (docs/PDS.md); SGXGEN_DOUTU530 forces that form. */
	if (doutu_offset_bytes || getenv("SGXGEN_DOUTU530"))
		return w0 | (in & ~7u) << 4;
	return w0 | (in >> 3) << 4;
}

/* Main vertex/pixel shader DOUTU. SGXGEN_SHADER_BIT21 probe: the 530 may drop a
 * shader task's temp/memory writes unless the launch carries the write-retire
 * context (bit21), the way §9 did for the microkernel's EDM task. Emit/state
 * tasks don't take this (they retire on emit); only the main shaders do. */
static uint32_t env_u32(const char *name)
{
	const char *v = getenv(name);

	return v ? (uint32_t)strtoul(v, NULL, 0) : 0;
}

static uint32_t doutu_w0_shader(struct sgx_ctx *c, uint32_t va, int vertex, uint32_t temps)
{
	uint32_t w0 = doutu_w0(c, va, vertex, temps);

	if (getenv("SGXGEN_SHADER_BIT21"))
		w0 |= 0x200000;
	/* SGXGEN_VS_W0OR / SGXGEN_FS_W0OR: bits ORed into the vertex / pixel main
	 * shader's DOUTU word 0 (530 write-retire probes). */
	return w0 | env_u32(vertex ? "SGXGEN_VS_W0OR" : "SGXGEN_FS_W0OR");
}

/* LIMM rN, #v (STATE.md, from the DDK's end-of-tile generator) */
static void usse_limm(uint32_t *w, uint32_t v, uint32_t reg)
{
	w[0] = (v & 0x1fffff) | reg << 21;
	w[1] = 0xfca00000 | ((v >> 21) & 0x1f) << 4 | (v >> 26) << 12;
}

/* LIMM paN, #v: the same fields with the primary bank's destination bits (bring-up) */
static void usse_limm_pa(uint32_t *w, uint32_t v, uint32_t reg)
{
	w[0] = (v & 0x1fffff) | reg << 21;
	w[1] = 0xfc200002 | ((v >> 21) & 0x1f) << 4 | (v >> 26) << 12;
}

/* ------------------------------------------------------------------ PDS */

struct pds {
	uint32_t ds0[64], ds1[64];
	unsigned n0, n1;		/* words used in each data store */
	uint32_t code[64];
	unsigned nc;
};

/* MOVS (DOUT): src1 = DS0 pair row, src2 = DS1 pair row; selects 0 s1.lo, 1 s1.hi, 2 s2.lo, 3 s2.hi */
#define MOVS(top, r1, r2, a, b, c_, d_, dest) \
	((uint32_t)(top) << 24 | (uint32_t)(r1) << 18 | (uint32_t)(r2) << 13 | (a) << 11 | (b) << 9 | (c_) << 7 | \
	 (d_) << 5 | (dest))
#define DOUTI 2
#define DOUTD 3
#define DOUTT 4
#define DOUTU 5
#define DOUTA 6
#define MV 0x07			/* always */
#define MV_X 0x2f		/* .x2.s27: DOUTD adds word 2 to its address */
#define MV_CC3 0x03		/* the vertex-fetch DOUTU form */
/* ALU: op, sub-op, src1 (S1: 16-bit units, DS0 then inputs), src2 (S2: DS1, 16-bit units), dst (U) */
#define ALU(op, s, s1, s2, dst) (0x07000000u | (uint32_t)(op) << 28 | (uint32_t)(s) << 27 | (s1) << 16 | (s2) << 9 | (dst))
#define S1_DS0(w) (2 * (w))
#define S1_IN(n) (2 * (0x40 + (n)))
#define S2_DS1(w) (2 * (w))
#define U_DS0(w) (w)
#define U_DS1(w) (0x40 + (w))
#define U_IN(n) (0x80 + (n))
#define OP_ADD 4
#define OP_MUL16 6
#define OP_ANDOR 0xc		/* s 1 AND, s 0 OR */
#define OP_XOR 0xd
#define SHL(src, n, dst) (0xf7000000u | (src) << 16 | (n) << 8 | (dst))
#define TST1(s1) (0x87000000u | (s1) << 16)			/* p0 = src1 == 0 */
#define TST2(s2) (0x87000000u | (s2) << 9 | 0x100)		/* p0 = src2 == 0 */
#define BRA_P0(t) (0x90000000u | (t))
#define HALT 0xaf000000u

static void pds_d0(struct pds *p, unsigned i, uint32_t v)
{
	p->ds0[i] = v;
	if (i + 1 > p->n0)
		p->n0 = i + 1;
}

static void pds_d1(struct pds *p, unsigned i, uint32_t v)
{
	p->ds1[i] = v;
	if (i + 1 > p->n1)
		p->n1 = i + 1;
}

/* The device's PDS data interleave (2-dword for the 545, 8-word for the 530);
 * set at sgx_dev_open. sgxgen drives one device per run. */
static int pds_2dwords = 1;

/* Lay a program out as 16-byte data rows, code after. DS0/DS1 interleave per the
 * device's rule (pvrsgx_pds_interleave.h); 2-dword is DS0 DS0 DS1 DS1 per row. */
/* SGXGEN_PDS_TIGHT (8-word interleave): only the rows up to the last data word, with
 * DS1[0] always inside, as the 530 vendor stream's 3-row (48-byte) programs; the
 * default rounds each 8-word block pair up to 4 rows. */
static uint32_t pds_rows(const struct pds *p)
{
	uint32_t last = 0;

	if (pds_2dwords || !getenv("SGXGEN_PDS_TIGHT"))
		return pvrsgx_pds_ds_rows(p->n0, p->n1, pds_2dwords);
	if (p->n0)
		last = pvrsgx_pds_ds_word(p->n0 - 1, 0);
	if (pvrsgx_pds_ds_word(0x40 + (p->n1 ? p->n1 - 1 : 0), 0) > last)
		last = pvrsgx_pds_ds_word(0x40 + (p->n1 ? p->n1 - 1 : 0), 0);
	return last / 4 + 1;
}

static uint32_t pds_emit(struct sgx_ring *r, const struct pds *p, uint32_t *rows_out)
{
	uint32_t rows = pds_rows(p);
	struct sgx_ptr m = ring_alloc(r, rows * 16 + p->nc * 4, PDS_ALIGN);

	memset(m.p, 0, rows * 16);
	for (unsigned i = 0; i < p->n0; i++)
		m.p[pvrsgx_pds_ds_word(i, pds_2dwords)] = p->ds0[i];
	for (unsigned i = 0; i < p->n1; i++)
		m.p[pvrsgx_pds_ds_word(0x40 + i, pds_2dwords)] = p->ds1[i];
	memcpy(m.p + 4 * rows, p->code, p->nc * 4);
	/* SGXGEN_DUMP_PDS: the data segment as uploaded, to confirm the interleave
	 * reached the client BOs (2word: DS0 DS0 DS1 DS1 per 16-byte row). */
	if (getenv("SGXGEN_DUMP_PDS")) {
		fprintf(stderr, "pds @ 0x%08x rows=%u %s:", m.va, rows, pds_2dwords ? "2word" : "8word");
		for (unsigned j = 0; j < rows * 4 && j < 16; j++)
			fprintf(stderr, " %08x", m.p[j]);
		fputc('\n', stderr);
	}
	if (rows_out)
		*rows_out = rows;
	return m.va;
}

#define CODE(p, w) ((p)->code[(p)->nc++] = (w))

/* TA/3D state word for a pixel PDS program: rows<<26 | offset in the PDS pixel heap >> 4 */
static uint32_t pds_word(struct sgx_ctx *c, uint32_t va, uint32_t rows)
{
	/* SGXGEN_PDS_ABS (SGX535 bring-up probe): the address absolute, as its VDM takes it */
	if (getenv("SGXGEN_PDS_ABS"))
		return rows << 26 | va >> 4;
	return rows << 26 | (va - c->dev->heap_base[H_PDSPIXEL]) >> 4;
}

/* pixel program: DOUTU (+ one DOUTI) -- the DDK's 0x1e970 layout for 0 or 1 iterated input */
static uint32_t pds_pixel(struct sgx_ctx *c, uint32_t task_w0, uint32_t task_w1, uint32_t douti, uint32_t *rows)
{
	struct pds p = { 0 };

	pds_d0(&p, 0, task_w0);
	pds_d0(&p, 1, task_w1);
	pds_d1(&p, 0, env_u32("SGXGEN_FS_W2"));	/* DOUTU word 2 (0; 530 probes) */
	pds_d1(&p, 1, douti);
	CODE(&p, MOVS(MV, 0, 0, 0, 1, 2, 3, DOUTU));
	if (douti) {
		pds_d0(&p, 2, 0);
		pds_d0(&p, 3, 0);
		CODE(&p, MOVS(MV, 1, 0, 3, 0, 1, 1, DOUTI));
	}
	CODE(&p, HALT);
	return pds_emit(&c->pds_pix, &p, rows);
}

/* secondary/state program (0x1ed20): an optional DOUTD of n dwords, then a task */
static uint32_t pds_secondary(struct sgx_ring *r, uint32_t src, uint32_t dma_ctrl, uint32_t task_w0,
			      uint32_t task_w1, uint32_t *rows)
{
	struct pds p = { 0 };

	if (src) {
		pds_d0(&p, 0, src);
		pds_d0(&p, 1, dma_ctrl);
		pds_d1(&p, 0, 0);
		pds_d0(&p, 2, task_w0);
		pds_d0(&p, 3, task_w1);
		CODE(&p, MOVS(MV, 0, 0x18, 0, 1, 0, 1, DOUTD));
		CODE(&p, MOVS(MV, 1, 0, 0, 1, 2, 2, DOUTU));
	} else {
		pds_d0(&p, 0, task_w0);
		pds_d0(&p, 1, task_w1);
		CODE(&p, MOVS(MV, 0, 0, 0, 1, 2, 2, DOUTU));
	}
	CODE(&p, HALT);
	return pds_emit(r, &p, rows);
}

/*
 * DOUTD control: dwords-1, attribute register at b8, b22-24 [G], b25 = secondary attributes [G].
 * SGXGEN_DMA530: the 530 vendor stream has the fields above the register one bit lower
 * (kind at b21-23, secondary at b24: 0x01000018 for a 25-dword block, 0x0140000a for
 * 11 dwords of pixel uniforms).
 */
static uint32_t dma_ctrl(uint32_t dwords, uint32_t reg, uint32_t kind, int secondary)
{
	if (getenv("SGXGEN_DMA530"))
		return (dwords - 1) | reg << 8 | kind << 21 | (secondary ? 0x1000000 : 0);
	return (dwords - 1) | reg << 8 | kind << 22 | (secondary ? 0x2000000 : 0);
}

/* ------------------------------------------------------------------ device */

#ifdef SGXGEN_DRM
/* The powervr_sgx render node, found by driver name: a rebind can give it a new minor. */
static int open_render_node(void)
{
	DIR *dir = opendir("/dev/dri");
	struct dirent *e;
	int fd = -1;

	if (!dir)
		return -1;
	while (fd < 0 && (e = readdir(dir))) {
		char path[300], name[16] = "";
		struct drm_version v = { .name_len = sizeof(name) - 1, .name = name };

		if (strncmp(e->d_name, "renderD", 7))
			continue;
		snprintf(path, sizeof(path), "/dev/dri/%s", e->d_name);
		fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd >= 0 && (ioctl(fd, DRM_IOCTL_VERSION, &v) || strcmp(name, "powervr_sgx"))) {
			close(fd);
			fd = -1;
		}
	}
	closedir(dir);
	if (fd < 0)
		errno = ENOENT;
	return fd;
}

int sgx_dev_open(struct sgx_dev *d, const char *node, const char *trace)
{
	int fd = node ? open(node, O_RDWR | O_CLOEXEC) : open_render_node();
	int err;

	(void)trace;
	if (fd < 0)
		return -errno;
	err = sgx_dev_open_fd(d, fd);
	if (err)
		close(fd);
	return err;
}

int sgx_dev_open_fd(struct sgx_dev *d, int fd)
{
	struct drm_powervr_sgx_dev_query_gpu_info gpu = {};
	struct drm_powervr_sgx_ioctl_dev_query_args qg = {
		.type = DRM_POWERVR_SGX_DEV_QUERY_GPU_INFO_GET, .size = sizeof(gpu), .pointer = (uintptr_t)&gpu,
	};
	struct drm_powervr_sgx_heap h[DRM_POWERVR_SGX_HEAP_COUNT];
	struct drm_powervr_sgx_dev_query_heap_info info = {
		.heaps = { .stride = sizeof(h[0]), .count = DRM_POWERVR_SGX_HEAP_COUNT, .array = (uintptr_t)h },
	};
	struct drm_powervr_sgx_ioctl_dev_query_args q = {
		.type = DRM_POWERVR_SGX_DEV_QUERY_HEAP_INFO_GET, .size = sizeof(info), .pointer = (uintptr_t)&info,
	};
	struct drm_powervr_sgx_ioctl_create_vm_context_args vm = {};
	int e;

	struct drm_powervr_sgx_dev_query_limits lim = {};
	struct drm_powervr_sgx_ioctl_dev_query_args ql = {
		.type = DRM_POWERVR_SGX_DEV_QUERY_LIMITS_GET, .size = sizeof(lim), .pointer = (uintptr_t)&lim,
	};

	memset(d, 0, sizeof *d);
	/* Bring-up: SGXGEN_PDS_8WORD selects the 530 interleave. The proper source
	 * is a DEV_QUERY core/quirk field; wire that once the uAPI carries it. */
	pds_2dwords = getenv("SGXGEN_PDS_8WORD") ? 0 : 1;
	if (!pds_2dwords)
		fprintf(stderr, "sgxgen: PDS data interleave: 8-word (SGX530)\n");
	d->fd = fd;
	if (d->fd < 0)
		return -EBADF;
	if ((e = xioctl(d->fd, DRM_IOCTL_POWERVR_SGX_DEV_QUERY, &qg)) ||
	    (e = xioctl(d->fd, DRM_IOCTL_POWERVR_SGX_DEV_QUERY, &q)) ||
	    (e = xioctl(d->fd, DRM_IOCTL_POWERVR_SGX_DEV_QUERY, &ql)) ||
	    (e = xioctl(d->fd, DRM_IOCTL_POWERVR_SGX_CREATE_VM_CONTEXT, &vm)))
		return e;
	/* SGXGEN_NATIVE: the SGX535 on the SGX531's native frame (bring-up, with
	 * powervr_sgx.sgx535_native=1) */
	d->native535 = (gpu.core_id >> 16) == 0x0113 && getenv("SGXGEN_NATIVE");
	/* SGXGEN_NATIVE on the SGX530 too: the SGX531's native frame as a TA probe (bring-up) */
	d->native530 = (gpu.core_id >> 16) == 0x0112 && getenv("SGXGEN_NATIVE");
	d->sgx531 = (gpu.core_id >> 16) == 0x0116 || d->native535 || d->native530;
	usse_window_log2 = h[DRM_POWERVR_SGX_HEAP_USSE_PIXEL].usse_window_log2;
	doutu_offset_bytes = !!(lim.caps & DRM_POWERVR_SGX_CAP_DOUTU_OFFSET_BYTES);
	if (usse_window_log2 != 19 || doutu_offset_bytes)
		fprintf(stderr, "sgxgen: code window 2^%u, DOUTU offset in %s\n", usse_window_log2,
			doutu_offset_bytes ? "bytes" : "instructions");
	d->vm = vm.handle;
	d->heap_base[H_GENERAL] = h[DRM_POWERVR_SGX_HEAP_GENERAL].base;
	d->heap_base[H_PDSPIXEL] = h[DRM_POWERVR_SGX_HEAP_PDS_PIXEL].base;
	d->heap_base[H_PDSVERTEX] = h[DRM_POWERVR_SGX_HEAP_PDS_VERTEX].base;
	d->heap_base[H_PIXSHADER] = h[DRM_POWERVR_SGX_HEAP_USSE_PIXEL].base;
	d->heap_base[H_VTXSHADER] = h[DRM_POWERVR_SGX_HEAP_USSE_VERTEX].base;
	/* SGXGEN_MAP_PDS0=<fill> (bring-up probe, SGX530): map the PDS pixel heap's first
	 * page (PDS_EXEC_BASE + 0), filled with <fill>, so an access there doesn't fault */
	if (getenv("SGXGEN_MAP_PDS0")) {
		static struct sgx_bo pad0;

		d->heap_next[H_PDSPIXEL] = d->heap_base[H_PDSPIXEL];
		bo_alloc(d, &pad0, H_PDSPIXEL, 0, 0x1000, 0x1000);
		for (unsigned i = 0; i < 0x400; i++)
			pad0.map[i] = env_u32("SGXGEN_MAP_PDS0");
	}
	return 0;
}

void sgx_dev_close(struct sgx_dev *d)
{
	close(d->fd);
}
#else
int sgx_dev_open(struct sgx_dev *d, const char *node, const char *trace)
{
	int e;

	memset(d, 0, sizeof *d);
	pds_2dwords = getenv("SGXGEN_PDS_8WORD") ? 0 : 1;
	if ((e = pvr_open(&d->pvr, node)))
		return e;
	if (trace && (e = pvr_trace_open(&d->pvr, trace)))
		return e;
	if ((e = pvr_connect(&d->pvr)) || (e = pvr_acquire(&d->pvr, 0, 0)) || (e = pvr_memctx(&d->pvr)) ||
	    (e = pvr_heapinfo(&d->pvr)))
		return e;
	for (unsigned i = 0; i < d->pvr.nheaps; i++)
		d->heap_base[d->pvr.heaps[i].ui32HeapID & 0xf] = d->pvr.heaps[i].sDevVAddrBase.uiAddr;
	return 0;
}

void sgx_dev_close(struct sgx_dev *d)
{
	pvr_trace_close(&d->pvr);
}
#endif

/* ------------------------------------------------------------------ context */

#ifndef SGXGEN_DRM
/* The parameter buffer (STATE.md section 6). */
static void ctx_pb(struct sgx_ctx *c, uint32_t bytes)
{
	struct sgx_dev *d = c->dev;
	uint32_t pages = (bytes + 0x22000) >> 12, first, last, *fl, *pd;

	bo_alloc(d, &c->pbdesc, H_KDATA, 0xf, 0x3c, 0x20);
	bo_alloc(d, &c->pbblocks, H_KDATA, 0xf, 0x10, 4);
	bo_alloc(d, &c->pb, H_3DPARAMS, 0xb, pages << 12, 0x1000);
	first = (c->pb.va - d->heap_base[H_3DPARAMS]) >> 12;
	last = first + pages - 1;
	/* the free list is indexed by page number from the heap base: prev<<16 | next */
	/* the DDK always allocates 0x40000: one u32 per page of the whole 256 MB heap */
	bo_alloc(d, &c->freelist, H_3DPARAMS, 0xb, (last + 1) * 4 > 0x40000 ? (last + 1) * 4 : 0x40000, 0x10);
	fl = c->freelist.map;
	for (uint32_t i = first; i <= last; i++)
		fl[i] = (i == first ? 0xffffu : i - 1) << 16 | (i == last ? 0xffffu : i + 1);
	/* block list: {pages, first | last<<16, PB descriptor, 0} */
	c->pbblocks.map[0] = pages;
	c->pbblocks.map[1] = first | last << 16;
	c->pbblocks.map[2] = c->pbdesc.va;
	pd = c->pbdesc.map;
	uint32_t zls = (pages - 0x22) & 0xfffff, ta = pages + 0x10, pds = zls < ta ? zls : ta;

	pd[1] = pages;
	pd[2] = last << 16 | first;		/* free list head */
	pd[3] = (last - 1) << 16;
	pd[4] = c->freelist.va;
	pd[6] = pd[2];
	pd[7] = pd[3];
	pd[10] = ta;				/* TA threshold */
	pd[11] = zls;				/* ZLS threshold */
	pd[12] = zls;				/* global threshold */
	pd[13] = pds > 0x100 ? pds - 0x100 : 0;	/* PDS threshold */
	pd[14] = c->pbblocks.va;
	c->pb_pages = pages;
}
#endif

/* SGX531 programs run in one phase. There is no implicit load through pa0. */
static void programs531(struct sgx_ctx *c)
{
	struct pds p = { 0 };

	c->empty_v = usse_load(c, &usse_empty_531, 1);
	c->empty_p = usse_load(c, &usse_empty_531, 0);
	c->state_emit[12] = usse_load(c, &usse_state_531, 1);
	c->state_emit[2] = usse_load(c, &usse_close_531, 1);
	c->clear_vs = usse_load(c, &usse_vertex_531, 1);
	c->copy_fs = usse_load(c, &usse_color_531, 0);
	c->pe_ptoff = usse_load(c, &usse_ptoff_531, 0);
	/* SGXGEN_EOT535 (bring-up probe): the SGX535's end of tile, PBE words and tile mask, as
	 * its host-tiled frames have them */
	c->pe_emit = usse_load(c, getenv("SGXGEN_EOT535") ? &usse_eot_535 : &usse_eot_531, 0);
	c->empty_state = pds_secondary(&c->pds_vtx, 0, 0, doutu_w0(c, c->empty_v, 1, 0), 0, &c->empty_rows);
	c->pds_empty_p = pds_secondary(&c->pds_pix, 0, 0, doutu_w0(c, c->empty_p, 0, 0), 0, &c->empty_p_rows);
	/* One packed color iterator, one row. */
	pds_d0(&p, 0, doutu_w0(c, c->copy_fs, 0, 0) | 0x80000);
	pds_d1(&p, 0, 0x20);
	pds_d1(&p, 1, 0x0fc0a00f);
	CODE(&p, MOVS(MV, 0, 0, 0, 1, 2, 3, DOUTU));
	CODE(&p, MOVS(MV, 1, 0, 3, 0, 1, 1, DOUTI));
	CODE(&p, HALT);
	c->clear_pds = pds_emit(&c->pds_pix, &p, &c->clear_rows);
}

struct sgx_ctx *sgx_ctx_create(struct sgx_dev *d)
{
	struct sgx_ctx *c = calloc(1, sizeof *c);
	struct sgx_bo dummy;
	uint32_t hw[17] = { 0 };
	struct sgx_ptr p;
	struct pds t = { 0 };
	int e;

	c->dev = d;
#ifdef SGXGEN_DRM
	{
		struct drm_powervr_sgx_ioctl_create_context_args cc = {
			.type = DRM_POWERVR_SGX_CTX_TYPE_RENDER, .vm_context_handle = d->vm,
			/* SGXGEN_PB_PAGES: a PB size other than the device default */
			.param_buffer_pages = env_u32("SGXGEN_PB_PAGES"),
		};
		struct drm_syncobj_create sc = {};

		(void)dummy;
		(void)hw;
		(void)e;
		if (xioctl(d->fd, DRM_IOCTL_POWERVR_SGX_CREATE_CONTEXT, &cc) ||
		    xioctl(d->fd, DRM_IOCTL_SYNCOBJ_CREATE, &sc))
			die("CREATE_CONTEXT failed");
		c->ctx = cc.handle;
		c->syncobj = sc.handle;
		c->ta_kicks = getenv("SGXGEN_TA_KICKS") ? atoi(getenv("SGXGEN_TA_KICKS")) : d->sgx531 ? 1 : 2;
	}
#else
	ctx_pb(c, 0x400000);
	bo_alloc(d, &c->ccb, H_KDATA, 0x4f, 0x10420, 0x1000);
	bo_alloc(d, &c->ccbctl, H_KDATA, 0x4f, 8, 0x20);
	bo_alloc(d, &dummy, H_SYNC, 0x3, 4, 0x10);		/* SGXCreateRenderContext's own sync word */
	bo_alloc(d, &c->scratch, H_3DPARAMS, 0xb, 0x40, 0x40);
	bo_alloc(d, &dummy, H_SYNC, 0x4b, 0x80, 0x20);		/* and its 0x80-byte buffer for GL */
	/* The kernel-data and sync allocations of the DDK's two transfer contexts, which we
	 * don't use: they only keep every later structure at the address the DDK gives it.
	 * The microkernel keeps pointers to the previous client's render details and RT
	 * data and reads them when the next client's TA starts; after a DDK client, a
	 * frame with any other layout hangs the TA (docs/GEN.md, "Layout"). */
	for (int i = 0; i < 2; i++) {
		bo_alloc(d, &dummy, H_KDATA, 0x4f, 0x104c8, 0x1000);
		bo_alloc(d, &dummy, H_KDATA, 0x4f, 8, 0x20);
		bo_alloc(d, &dummy, H_SYNC, 0x3, 4, 0x10);
		bo_alloc(d, i ? &dummy : &c->sync3d, H_SYNC, 0x3, 4, 0x10);	/* the DDK's 3D sync */
		bo_alloc(d, &dummy, H_KDATA, 0x4f, 4, 4);
	}

	/* HW render context (SGXCreateRenderContext): the kernel fills the PD at word 2 */
	hw[0] = 0x21;			/* b0, b5 = per-context PB [D] */
	hw[3] = c->ccb.va;
	hw[4] = c->ccbctl.va;
	hw[6] = c->pbdesc.va;
	hw[7] = c->scratch.va;
	hw[16] = (uint32_t)getpid();
	if ((e = pvr_register_render_ctx(&d->pvr, hw, sizeof hw, 8, &c->hwctx, &c->hwctx_va)))
		die("SGX_REGISTER_HW_RENDER_CONTEXT failed: %d", e);
#endif

	/* SGXGEN_CODE_RING: the code rings' size, and so (aligned to it) their window offset.
	 * The 530's DOUTU offset reaches less than 32 KiB (board, 2026-11-15), so 0x4000
	 * puts the code at window offset 0x4000. */
	uint32_t code_ring = getenv("SGXGEN_CODE_RING") ? env_u32("SGXGEN_CODE_RING") :
			     usse_window_log2 < 17 ? 1u << (usse_window_log2 - 1) : 0x8000;

	ring_init(d, &c->usse_pix, H_PIXSHADER, code_ring);
	ring_init(d, &c->usse_vtx, H_VTXSHADER, code_ring);
	ring_init(d, &c->pds_pix, H_PDSPIXEL, 0x10000);
	ring_init(d, &c->pds_vtx, H_PDSVERTEX, 0x10000);
	ring_init(d, &c->gen, H_GENERAL, 0x40000);
	/* SGXGEN_GEN_PAD: bytes skipped at the gen ring's start, moving every buffer in it
	 * (bring-up probe: does a fault address move with the vertex and index data?) */
	if (getenv("SGXGEN_GEN_PAD"))
		c->gen.used += env_u32("SGXGEN_GEN_PAD");
	ring_init(d, &c->vdm, H_GENERAL, 0x5000);

	if (d->sgx531) {
		programs531(c);
		/* SGXGEN_PE530 (bring-up probe, SGX530): the SGX530's own background and
		 * end-of-tile programs under the SGX531's stream */
		if (getenv("SGXGEN_PE530")) {
			c->copy_fs530 = usse_load(c, &usse_copy_fs, 0);
			c->pe_ptoff530 = usse_load(c, &usse_pe_ptoff, 0);
			c->pe_emit530 = usse_load(c, &usse_pe_emit, 0);
		}
		sgx_ctx_mark(c);
		return c;
	}

	/* fixed USSE programs */
	c->empty_v = usse_load(c, &usse_empty, 1);
	c->empty_p = usse_load(c, &usse_empty, 0);
	c->copy_fs = usse_load(c, &usse_copy_fs, 0);
	c->clear_vs = usse_load(c, &usse_clear_vs, 1);
	c->pe_ptoff = usse_load(c, &usse_pe_ptoff, 0);
	c->pe_emit = usse_load(c, &usse_pe_emit, 0);
	for (int n = 1; n <= 32; n++)
		c->state_emit[n] = 0;	/* loaded on first use */

	/* VDM state programs that every frame ends with */
	c->empty_state = pds_secondary(&c->pds_vtx, 0, 0, doutu_w0(c, c->empty_v, 1, 0), 0, &c->empty_rows);
	/* TA terminate (VDM type 6): DOUTA (0x2000, 0), 3 x (0x16000e, 0x100), then
	 * a state-emit task for the two attributes [D; the values' meaning G] */
	c->state_emit[2] = usse_load(c, &usse_state_emit_2, 1);
	/* SGXGEN_TERM_A0=<w> / SGXGEN_PRETERM_A0=<w> (bring-up probes, SGX530): the first
	 * word each end-of-stream task hands the MTE (0x2000, 0x800), to see whether the
	 * MTE takes it as an address */
	/* SGXGEN_END_PTR (bring-up probe, SGX530): the SGX530's MTE takes each update's
	 * first output word as its record's address, so the end tasks hand it the address
	 * of a record holding their two words, and 0 */
	uint32_t term_w[2] = { getenv("SGXGEN_TERM_A0") ? env_u32("SGXGEN_TERM_A0") : 0x2000,
			       getenv("SGXGEN_TERM530") ? env_u32("SGXGEN_TERM530") : 0x0016000e };
	uint32_t pre_w[2] = { getenv("SGXGEN_PRETERM_A0") ? env_u32("SGXGEN_PRETERM_A0") : 0x800,
			      env_u32("SGXGEN_PRETERM_A1") };
	if (getenv("SGXGEN_END_PTR")) {
		struct sgx_ptr tr = ring_alloc(&c->pds_vtx, 16, DMA_ALIGN), pr = ring_alloc(&c->pds_vtx, 16, DMA_ALIGN);

		memset(tr.p, 0, 16);
		memset(pr.p, 0, 16);
		tr.p[0] = term_w[0];
		tr.p[1] = term_w[1];
		/* SGXGEN_TERM_W2=<w>: a third word in the terminate's record (a Rogue-style
		 * terminate: header, TERMINATE0, TERMINATE1) */
		tr.p[2] = env_u32("SGXGEN_TERM_W2");
		pr.p[0] = pre_w[0];
		pr.p[1] = pre_w[1];
		term_w[0] = tr.va;
		term_w[1] = 0;
		pre_w[0] = pr.va;
		pre_w[1] = 0;
	}
	pds_d0(&t, 0, term_w[0]);
	pds_d0(&t, 1, 0);
	/* SGXGEN_TERM530=<word>: the 530 form seen from the vendor stack, one second
	 * DOUTA of <word> (0x00030003 for a 64x64 target: the last tile, y<<16 | x) */
	pds_d0(&t, 2, term_w[1]);
	pds_d0(&t, 3, 0x100);
	pds_d0(&t, 4, doutu_w0(c, c->state_emit[2], 1, 0));
	pds_d0(&t, 5, 0);
	CODE(&t, MOVS(MV, 0, 0x18, 0, 1, 2, 2, DOUTA));
	for (int i = 0; i < (getenv("SGXGEN_TERM530") ? 1 : 3); i++)
		CODE(&t, MOVS(MV, 1, 0x18, 0, 1, 2, 2, DOUTA));
	/* SGXGEN_TERM_NOTASK (bring-up probe, SGX530): the terminate without its task */
	if (!getenv("SGXGEN_TERM_NOTASK"))
		CODE(&t, MOVS(MV, 2, 0, 0, 1, 2, 2, DOUTU));
	CODE(&t, HALT);
	c->terminate = pds_emit(&c->pds_vtx, &t, &c->term_rows);
	/* SGXGEN_PRETERM530: the vendor stream on the 530 runs a type 4 program of
	 * DOUTA (0x800, 0), DOUTA (0, 0x100) and a task just before the terminate */
	{
		struct pds q = { 0 };

		pds_d0(&q, 0, pre_w[0]);
		pds_d0(&q, 1, 0);
		/* SGXGEN_PRETERM_A1=<w> (bring-up probe, SGX530): its second DOUTA's word */
		pds_d0(&q, 2, pre_w[1]);
		pds_d0(&q, 3, 0x100);
		pds_d0(&q, 4, doutu_w0(c, c->state_emit[2], 1, 0));
		pds_d0(&q, 5, 0);
		CODE(&q, MOVS(MV, 0, 0x18, 0, 1, 2, 2, DOUTA));
		CODE(&q, MOVS(MV, 1, 0x18, 0, 1, 2, 2, DOUTA));
		CODE(&q, MOVS(MV, 2, 0, 0, 1, 2, 2, DOUTU));
		CODE(&q, HALT);
		c->preterm = pds_emit(&c->pds_vtx, &q, &c->preterm_rows);
	}

	/* pixel programs shared by every object without inputs, and the clear's */
	c->pds_empty_p = pds_secondary(&c->pds_pix, 0, 0, doutu_w0(c, c->empty_p, 0, 0), 0, &c->empty_p_rows);
	/* DOUTI: iterate the color (source 0x20 at b11), 4 components, plain iteration, last [D] */
	c->clear_pds = pds_pixel(c, doutu_w0(c, c->copy_fs, 0, 0), 0x01000004,
				 0x20u << 11 | 3u << 22 | 1u << 24 | 1u << 29, &c->clear_rows);

	/* identity index buffer: glDrawArrays draws through it (STATE.md section 2) */
	p = ring_alloc(&c->gen, 1024 * 2, 4);
	for (int i = 0; i < 1024; i += 2)
		p.p[i / 2] = (uint32_t)i | (uint32_t)(i + 1) << 16;
	c->idx = p.va;
	sgx_ctx_mark(c);
	return c;
}

/* ------------------------------------------------------------------ render target */

/* SGXAddRenderTarget's numbers (STATE.md section 6; tools/state/build.py rt_numbers) */
static void rt_numbers(struct sgx_rt_numbers *r, uint32_t w, uint32_t h)
{
	uint32_t n, big, m;

	/* SGXGEN_TILE16: the SGX530's 16x16 tiles (the vendor stack's 64x64 TA
	 * command has 4x4 tiles); the SGX545's are 32 wide */
	r->xt = getenv("SGXGEN_TILE16") ? (w + 15) >> 4 : (w + 31) >> 5;
	r->yt = (h + 15) >> 4;
	if (w * h < 0x4b000) {
		r->mode = 0;
		r->mx = (((r->xt + 1) >> 1) + 3) & ~3u;
		r->my = (((r->yt + 1) >> 1) + 3) & ~3u;
		r->mtile1 = r->mx << 22 | r->mx << 12 | r->mx;
		r->mtile2 = r->my << 22 | r->my << 12 | r->my;
		n = 2;
	} else {
		r->mode = 1;
		r->mx = (((r->xt + 3) >> 2) + 3) & ~3u;
		r->my = (((r->yt + 3) >> 2) + 3) & ~3u;
		r->mtile1 = 1u << 31 | r->mx << 22 | 2 * r->mx << 12 | 3 * r->mx;
		r->mtile2 = r->my << 22 | 2 * r->my << 12 | 3 * r->my;
		n = 4;
	}
	r->padx = r->mx * n;
	r->pady = r->my * n;
	r->te_screen = (r->yt - 1) << 12 | (r->xt - 1);
	r->mt_tiles = r->mx * r->my;
	r->region_bytes = r->padx * r->pady * 12;
	m = (r->padx > r->pady ? r->padx : r->pady) - 1;
	for (big = 1; m; m >>= 1)
		big <<= 1;
	r->tailptr_bytes = big * big * 4;
}

/* The end-of-tile program: LIMM r0-r3 = the four PBE words, EMITPIX them,
 * EMITPIX the sideband word (STATE.md section 4) */
static uint32_t eot_program(struct sgx_ctx *c, struct sgx_surface *s)
{
	struct sgx_ptr p = ring_alloc(&c->usse_pix, 7 * 8, USSE_ALIGN);
	uint32_t pbe[4], side;

	pbe[0] = 0;					/* clip min y<<16 | x [D] */
	pbe[1] = (s->h - 1) << 16 | (s->w - 1);		/* clip max [C] */
	pbe[2] = ((s->stride - 1) >> 1) << 16 | 0x8000;	/* stride/2-1 [C]; b15: not the scanout buffer [D] */
	pbe[3] = s->color.va & ~3u;			/* address [D] */
	if (getenv("SGXGEN_PBE_ADDR"))			/* tests: write the pixels elsewhere */
		pbe[3] = (uint32_t)strtoul(getenv("SGXGEN_PBE_ADDR"), NULL, 0) & ~3u;
	side = 0x200 | 0 /* BGRA8888 */ | 0x400 /* dither */;
	p.p[0] = 0;					/* phas.i #0, #0 [wait=7] */
	p.p[1] = 0xfa440700;
	for (uint32_t r = 0; r < 4; r++)
		usse_limm(p.p + 2 + 2 * r, pbe[r], r);
	p.p[10] = 0x00200080;				/* emit the four PBE words */
	p.p[11] = 0xfb200100;
	p.p[12] = (side & 0x3f) << 22 | 0x00208180;	/* emit the sideband word, end */
	p.p[13] = 0xfb240000 | (side & 0x3000) << 10 | ((side >> 3) & 0x1f8);
	return p.va;
}

/* The pixel event program, written for the event word the 3D passes it
 * (STATE.md "The pixel event program"; the same program as the Mesa winsys's
 * sgx_frame.c): in1 holds the event flags, in0 the tile position, in2 the word
 * DOUTA forwards.
 *   in1 & 8   -> the ptoff task, done;
 *   in1 & 2   -> without in1 & 0x100: DOUTA in2, then the end-of-tile task, its
 *                w1 the tile position (in0 << 3 within 0x3ffff8) | b23 | b22
 *                from in1 & 4; with it: the emit task;
 *   in1 & 4   -> the emit task;
 *   otherwise -> done. */
static uint32_t pixel_event(struct sgx_ctx *c, uint32_t eot, uint32_t *rows)
{
	struct pds p = { 0 };
	int native = c->dev->sgx531 && !getenv("SGXGEN_PE530") && !getenv("SGXGEN_EOT_LIMM");

	pds_d0(&p, 0, doutu_w0(c, c->pe_ptoff, 0, 0));	/* the ptoff task */
	pds_d0(&p, 1, 0);
	pds_d0(&p, 2, doutu_w0(c, c->pe_emit, 0, 4));	/* the emit task, w1 b22 | b23 */
	pds_d0(&p, 3, 0x00c00000);
	pds_d1(&p, 1, 0);				/* DOUTA's control */
	pds_d1(&p, 2, 8);
	pds_d1(&p, 3, 2);
	if (native) {
		/* As for a transfer, DMA five PBE words and construct DOUTU
		 * word 2 from the tile address and the end-of-render bit. */
		pds_d0(&p, 4, getenv("SGXGEN_EOT535") ? 0x07fff800 : 0x07f7f800);
		pds_d0(&p, 5, 0x08000000);
		pds_d0(&p, 6, eot);
		pds_d0(&p, 7, getenv("SGXGEN_EOT_DMA") ? env_u32("SGXGEN_EOT_DMA") : 0x80000004);	/* bring-up: the DOUTD control */
		/* bring-up: SGXGEN_EOT_TEMPS = the end-of-tile task's temporaries, SGXGEN_EOT_W1 =
		 * the bits ORed into its DOUTU word 1 (default 0x10000000) */
		pds_d1(&p, 0, doutu_w0(c, c->pe_emit, 0, env_u32("SGXGEN_EOT_TEMPS")));
		pds_d1(&p, 6, getenv("SGXGEN_EOT_W1") ? env_u32("SGXGEN_EOT_W1") : 0x10000000);
	} else {
		pds_d0(&p, 4, 0x003ffff8);		/* the tile position field */
		pds_d0(&p, 5, 0x00400000);		/* b22 */
		pds_d1(&p, 0, doutu_w0(c, eot, 0, 4));	/* the end-of-tile task's w0 */
		pds_d1(&p, 4, 4);
		pds_d1(&p, 5, 0x100);
		pds_d1(&p, 6, 0x00800000);		/* b23 */
	}
	/*  0 */ CODE(&p, ALU(OP_ANDOR, 1, S1_IN(1), S2_DS1(2), U_DS1(0x30)));
	/*  1 */ CODE(&p, TST2(S2_DS1(0x30)));
	/*  2 */ CODE(&p, BRA_P0(5));
	/*  3 */ CODE(&p, MOVS(MV, 0, 0, 0, 1, 0, 0, DOUTU));	/* ptoff */
	/*  4 */ CODE(&p, HALT);
	/*  5 */ CODE(&p, ALU(OP_ANDOR, 1, S1_IN(1), S2_DS1(3), U_DS1(0x30)));
	/*  6 */ CODE(&p, TST2(S2_DS1(0x30)));
	/*  7 */ CODE(&p, BRA_P0(22));
	/*  8 */ CODE(&p, ALU(OP_ANDOR, 1, S1_IN(1), S2_DS1(5), U_DS1(0x30)));
	/*  9 */ CODE(&p, TST2(S2_DS1(0x30)));
	/* 10 */ CODE(&p, BRA_P0(13));
	/* 11 */ CODE(&p, MOVS(MV, 1, 0, 0, 1, 0, 0, DOUTU));	/* emit */
	/* 12 */ CODE(&p, HALT);
	/* 13 */ CODE(&p, native && getenv("SGXGEN_EOT_NODMA") ?
				   ALU(OP_ANDOR, 1, S1_IN(1), S2_DS1(2), U_DS1(0x30)) :	/* no DMA: a no-op */
				   native ? MOVS(MV, 3, 0, 0, 1, 0, 0, DOUTD) :
				   MOVS(MV, 0x21, 0, 0, 3, 0, 0, DOUTA));
	/* 14 */ CODE(&p, SHL(U_IN(0), native ? 11 : 3, U_DS1(0x30)));
	/* 15 */ CODE(&p, ALU(OP_ANDOR, 1, S1_DS0(4), S2_DS1(0x30), U_DS0(0x30)));
	/* 16 */ CODE(&p, ALU(OP_ANDOR, 0, S1_DS0(0x30), S2_DS1(6), U_DS0(0x30)));
	/* 17 */ CODE(&p, SHL(U_IN(1), native ? 25 : 20, U_DS1(0x30)));
	/* 18 */ CODE(&p, ALU(OP_ANDOR, 1, S1_DS0(5), S2_DS1(0x30), U_DS1(0x30)));
	/* 19 */ CODE(&p, ALU(OP_ANDOR, 0, S1_DS0(0x30), S2_DS1(0x30), U_DS0(0x30)));
	/* 20 */ CODE(&p, MOVS(MV, 0x18, 0, 2, native ? 3 : 0, 0, 0, DOUTU));
	/* 21 */ CODE(&p, HALT);
	/* 22 */ CODE(&p, ALU(OP_ANDOR, 1, S1_IN(1), S2_DS1(4), U_DS1(0x30)));
	/* 23 */ CODE(&p, TST2(S2_DS1(0x30)));
	/* 24 */ CODE(&p, BRA_P0(27));
	/* 25 */ CODE(&p, MOVS(MV, 1, 0, 0, 1, 0, 0, DOUTU));	/* emit */
	/* 26 */ CODE(&p, HALT);
	/* 27 */ CODE(&p, HALT);
	return pds_emit(&c->pds_pix, &p, rows);
}

/* The background object: every tile starts by loading the render target's old
 * contents (a sample of the surface as a strided texture) [D]. */
static void background(struct sgx_ctx *c, struct sgx_surface *s)
{
	struct pds p = { 0 };
	uint32_t rows, va;
	uint32_t *b = s->bgblock.map;

	pds_d0(&p, 0, doutu_w0(c, c->copy_fs, 0, 0));
	pds_d0(&p, 1, 0x02000004);		/* DOUTU w1: samples (b25), b2 */
	pds_d1(&p, 0, 0);
	/* DOUTI: sample texcoord set 0 (b0-4 = set+1), pure sample (b13, b16), last sample (b30) */
	pds_d1(&p, 1, 1u | 0x12000u | 1u << 30);
	pds_d0(&p, 2, 0);
	pds_d0(&p, 3, 0);
	/* DOUTT: T0 = stride/16-1 at b18 [G], 0x20e90 (clamp S/T b7/b4; the rest G);
	 * T1 = layout 6 (strided) | format 0x0c (BGRA8888) | w-1 | h-1; T2 = address; T3 [G] */
	pds_d1(&p, 2, (s->stride / 16 - 1) << 18 | 0x20e90);
	pds_d1(&p, 3, 6u << 29 | 0x0cu << 24 | (s->w - 1) << 12 | (s->h - 1));
	pds_d0(&p, 4, s->color.va);
	pds_d0(&p, 5, 0x00800000);
	CODE(&p, MOVS(MV, 0, 0, 0, 1, 2, 3, DOUTU));
	CODE(&p, MOVS(MV, 1, 0, 3, 0, 1, 1, DOUTI));
	CODE(&p, MOVS(MV, 2, 1, 2, 3, 0, 1, DOUTT));
	CODE(&p, HALT);
	va = pds_emit(&c->pds_pix, &p, &rows);
	s->bg_pds[0] = pds_word(c, c->pds_empty_p, c->empty_p_rows);
	s->bg_pds[1] = 0x00030001;		/* [G] */
	s->bg_pds[2] = pds_word(c, va, rows);

#ifdef SGXGEN_DRM
	(void)b;	/* the kernel fills the block (CREATE_RT_DATASET) */
#else
	/* the background object's vertices in the PB: fixed point, offset 0x1000 */
	b[5] = f32(1.0f);
	b[8] = f32(1.0f);
	b[10] = 0x202;
	b[15] = 0x100000;
	b[16] = 0x1000;
	b[17] = 0x3f80;
	b[18] = ((s->w + 0x1000) * 0x100) << 8 | 0x10;
	b[19] = f32(1.0f);
	b[20] = (s->h + 0x1000) * 0x100;
	b[21] = 0x1000;
	b[22] = 0x3f80;
#endif
}

#ifdef SGXGEN_DRM
/* The RT dataset and the per-surface programs for a surface whose color buffer is set. */
static struct sgx_surface *surface_finish(struct sgx_ctx *c, struct sgx_surface *s)
{
	struct sgx_dev *d = c->dev;
	struct drm_powervr_sgx_ioctl_create_rt_dataset_args a = {
		.context_handle = c->ctx, .width = s->w, .height = s->h, .samples = 1,
	};
	int e = xioctl(d->fd, DRM_IOCTL_POWERVR_SGX_CREATE_RT_DATASET, &a);

	if (e)
		die("CREATE_RT_DATASET %ux%u failed: %d", s->w, s->h, e);
	s->rtds = a.handle;
	if (d->sgx531 && getenv("SGXGEN_PE530")) {
		uint32_t cf = c->copy_fs, pt = c->pe_ptoff, pe = c->pe_emit;

		c->copy_fs = c->copy_fs530;
		c->pe_ptoff = c->pe_ptoff530;
		c->pe_emit = c->pe_emit530;
		s->eot = eot_program(c, s);
		s->pixev = pixel_event(c, s->eot, &s->pixev_rows);
		background(c, s);
		c->copy_fs = cf;
		c->pe_ptoff = pt;
		c->pe_emit = pe;
		return s;
	}
	if (d->sgx531 && getenv("SGXGEN_EOT_LIMM")) {
		/* bring-up: the host-tiled form's end of tile (the PBE words by LIMM, no DMA) under the
		 * native stream, with the 531's background */
		struct sgx_ptr data = ring_alloc(&c->gen, 5 * 4, DMA_ALIGN);
		uint32_t bg = usse_load(c, &usse_bg_531, 0);

		s->bg_pds[0] = pds_word(c, c->pds_empty_p, c->empty_p_rows);
		uint32_t bg_rows, bg_va = pds_secondary(&c->pds_pix, 0, 0, doutu_w0(c, bg, 0, 0), 0,
							&bg_rows);

		s->bg_pds[2] = pds_word(c, bg_va, bg_rows);
		(void)data;
		s->eot = eot_program(c, s);
		s->pixev = pixel_event(c, s->eot, &s->pixev_rows);
		return s;
	}
	if (d->sgx531) {
		struct sgx_ptr data = ring_alloc(&c->gen, 5 * 4, DMA_ALIGN);
		uint32_t bg = usse_load(c, &usse_bg_531, 0);

		/* A conspicuous background, distinct from the drawn clear. */
		s->bg_pds[0] = pds_word(c, c->pds_empty_p, c->empty_p_rows);
		uint32_t bg_rows, bg_va = pds_secondary(&c->pds_pix, 0, 0, doutu_w0(c, bg, 0, 0), 0,
							&bg_rows);

		s->bg_pds[2] = pds_word(c, bg_va, bg_rows);
		data.p[0] = 0;
		data.p[1] = (s->h - 1) << 12 | (s->w - 1);
		data.p[2] = 0x8000;
		if (getenv("SGXGEN_EOT535")) {	/* the SGX545's form, the pitch in word 2 */
			data.p[1] = (s->h - 1) << 16 | (s->w - 1);
			data.p[2] = ((s->stride - 1) >> 1) << 16 | 0x8000;
		}
		data.p[3] = s->color.va;
		data.p[4] = (s->stride - 1) >> 1;
		if (getenv("SGXGEN_EOT_NODMA")) {
			/* bring-up: the five PBE words by LIMM into pa0-pa4 inside the task, no DOUTD */
			static uint32_t w[14];
			static struct usse_prog pr = { .name = "eot_nodma", .w = w, .n = 7 };

			for (unsigned i = 0; i < 5; i++)
				usse_limm_pa(w + 2 * i, data.p[i], i);
			w[10] = usse_eot_531_w[0];
			w[11] = usse_eot_531_w[1];
			w[12] = usse_eot_531_w[2];
			w[13] = usse_eot_531_w[3];
			c->pe_emit = usse_load(c, &pr, 0);
		}
		s->eot = c->pe_emit;
		s->pixev = pixel_event(c, data.va, &s->pixev_rows);
		return s;
	}
	s->eot = eot_program(c, s);
	s->pixev = pixel_event(c, s->eot, &s->pixev_rows);
	background(c, s);
	return s;
}

struct sgx_surface *sgx_surface_import(struct sgx_ctx *c, uint32_t w, uint32_t h, uint32_t stride,
				       uint32_t handle, uint32_t size, uint32_t *map)
{
	struct sgx_surface *s = calloc(1, sizeof *s);

	s->w = w;
	s->h = h;
	s->stride = stride;
	rt_numbers(&s->rt, w, h);
	bo_map_handle(c->dev, &s->color, H_GENERAL, handle, size, map);
	return surface_finish(c, s);
}
#endif

struct sgx_surface *sgx_surface_create(struct sgx_ctx *c, uint32_t w, uint32_t h, uint32_t flags)
{
	struct sgx_dev *d = c->dev;
	struct sgx_surface *s = calloc(1, sizeof *s);
	struct sgx_rt_numbers *r = &s->rt;
	uint32_t *rd, *rt;

	s->w = w;
	s->h = h;
	s->flags = flags;
	s->stride = (w + 31) & ~31u;
	rt_numbers(r, w, h);
	/* Leave guard words for -P even if the last row ends on a page boundary. */
	bo_alloc(d, &s->color, H_GENERAL, 0x10000003,
		 d->sgx531 ? (s->stride * h * 4 + 0x1000) & ~0xfffu : s->stride * h * 4, 0x1000);
#ifdef SGXGEN_DRM
	(void)rd;
	(void)rt;
	return surface_finish(c, s);
#else

	/* SGXAddRenderTarget: RT data (2 entries), tail pointers, region headers (double
	 * buffered), TA data blocks, the background object block */
	/* three render-details sets, as the DDK makes them; the third renders (see the
	 * transfer-context note in sgx_ctx_create: this keeps the DDK's addresses) */
	for (int i = 0; i < 3; i++) {
		bo_alloc(d, &s->rd, H_KDATA, 0xf, 0x1ec, 0x20);
		bo_alloc(d, &s->rd_sync, H_SYNC, 0xf, 8, 4);
		bo_alloc(d, &s->rd_w8, H_KDATA, 0xf, 8, 0x20);
		bo_alloc(d, &s->rd_w4, H_KDATA, 0xf, 4, 0x20);
		bo_alloc(d, &s->hwsync, H_KDATA, 0xf, 0x28, 0x20);
		bo_alloc(d, &s->hwsync_access, H_SYNC, 0xf, 8, 4);
	}
	bo_alloc(d, &s->rtword, H_KDATA, 0x4f, 4, 0x20);
	bo_alloc(d, &s->rtdata, H_KDATA, 0x4f, 2 * 0x38 + 0x18, 0x20);
	bo_alloc(d, &s->tailptr, H_TADATA, 0xb, r->tailptr_bytes, 0x40);
	bo_alloc(d, &s->ta40, H_TADATA, 0xb, 0x40, 0x10);
	bo_alloc(d, &s->ta50, H_TADATA, 0xb, 0x50, 0x1000);
	bo_alloc(d, &s->bgblock, H_3DPARAMS, 0x4b, 0x200, 0x1000);
	for (int i = 0; i < 2; i++) {
		bo_alloc(d, &s->rgn[i], H_TADATA, 0xb, r->region_bytes, 0x40);
		bo_alloc(d, &s->ta88[i], H_TADATA, 0xb, 0x88, 0x10);
		bo_alloc(d, &s->entword[i], H_KDATA, 0x4f, 4, 0x20);
	}

	s->eot = eot_program(c, s);
	s->pixev = pixel_event(c, s->eot, &s->pixev_rows);
	background(c, s);

	/* RT data: header, then per entry {HW ctx, render details in flight (the microkernel
	 * fills it), tiles/16, tiles*12, bg block, TA data 0x88/0x40/0x50, tail pointers and
	 * size, RTs, 0, kdata word, 0x10} */
	s->rtword.map[0] = 1;			/* the frame counter: entry (1 & 1) renders first */
	rt = s->rtdata.map;
	rt[0] = s->rtword.va;
	rt[2] = r->padx;
	rt[5] = 2;
	for (int i = 0; i < 2; i++) {
		uint32_t *e = rt + 6 + 14 * i;

		e[0] = c->hwctx_va;
		e[2] = r->mt_tiles >> 4;
		e[3] = r->mt_tiles * 0xc;
		e[4] = s->bgblock.va;
		e[5] = s->ta88[i].va;
		e[6] = s->ta40.va;
		e[7] = s->ta50.va;
		e[8] = s->tailptr.va;
		e[9] = r->tailptr_bytes;
		e[10] = 1;
		e[12] = s->entword[i].va;
		e[13] = 0x10;
	}

	/* render details (STATE.md section 6) */
	rd = s->rd.map;
	rd[0x00 / 4] = c->pb.va & 0xfff00000;	/* 3D request base */
	rd[0x08 / 4] = 0x80;			/* [G] */
	rd[0x0c / 4] = 0x000f0000;		/* [G] */
	rd[0x10 / 4] = 0x80000000;
	rd[0x20 / 4] = s->rgn[1].va;		/* region headers of this render */
	rd[0x28 / 4] = s->rgn[0].va;		/* and of the next */
	rd[0x38 / 4] = 0x80000000;		/* no depth load */
	rd[0x3c / 4] = 0x80000000;		/* no stencil load */
	rd[0x40 / 4] = f32(1.0f);		/* ISP background depth [C] */
	rd[0x44 / 4] = 0x300;			/* [G] */
	rd[0x48 / 4] = 0x2000000 | (s->bgblock.va - (c->pb.va & 0xfff00000)) >> 4;
	rd[0x50 / 4] = 0x88;
	rd[0x58 / 4] = 0x30;
	rd[0x5c / 4] = s->pixev;
	rd[0x60 / 4] = s->pixev_rows;
	rd[0x64 / 4] = 1;			/* [G] */
	rd[0x68 / 4] = 1;
	rd[0xcc / 4] = 0x100;
	rd[0xd0 / 4] = s->rd_sync.va;
	rd[0xd8 / 4] = s->rtdata.va;
	rd[0xdc / 4] = s->rtdata.va + 0x18 + 0x38;
	rd[0x104 / 4] = 1;			/* [G] */
	rd[0x110 / 4] = s->rd_w8.va;
	rd[0x114 / 4] = s->rd_w4.va;
	rd[0x13c / 4] = 0x07c00000;		/* [G] */
	s->rd_w4.map[0] = s->bg_pds[2];
	s->rd_sync.map[0] = 1;
	s->hwsync.map[0] = s->hwsync_access.va;	/* SGXMKIF_HWDEVICE_SYNC_LIST.sAccessDevAddr */
	s->hwsync_access.map[0] = 1;
	return s;
#endif
}

#ifdef SGXGEN_DRM
void sgx_surface_destroy(struct sgx_ctx *c, struct sgx_surface *s)
{
	struct drm_powervr_sgx_ioctl_destroy_rt_dataset_args a = { .handle = s->rtds };

	if (xioctl(c->dev->fd, DRM_IOCTL_POWERVR_SGX_DESTROY_RT_DATASET, &a))
		fprintf(stderr, "sgxgen: DESTROY_RT_DATASET failed\n");
	if (c->fb == s)
		c->fb = NULL;
	free(s);
}

void sgx_ctx_destroy(struct sgx_ctx *c)
{
	struct drm_powervr_sgx_ioctl_destroy_context_args a = { .handle = c->ctx };

	if (xioctl(c->dev->fd, DRM_IOCTL_POWERVR_SGX_DESTROY_CONTEXT, &a))
		fprintf(stderr, "sgxgen: DESTROY_CONTEXT failed\n");
	free(c);
}
#else
void sgx_surface_destroy(struct sgx_ctx *c, struct sgx_surface *s)
{
	/* SGX_FLUSH_HW_RENDER_TARGET is what the DDK sends here, but on the CE5300 board
	 * (srvinit-started microkernel) the cleanup never completes and the GPU
	 * locks up after it (docs/GEN.md); only on request */
	int e = getenv("SGXGEN_FLUSH_RT") ? pvr_flush_rt(&c->dev->pvr, s->rtdata.va) : 0;

	if (e)
		fprintf(stderr, "sgxgen: SGX_FLUSH_HW_RENDER_TARGET %#x failed: %d\n", s->rtdata.va, e);
	if (c->fb == s)
		c->fb = NULL;
	free(s);	/* device memory goes with the process (resman) */
}

void sgx_ctx_destroy(struct sgx_ctx *c)
{
	int e = pvr_unregister_render_ctx(&c->dev->pvr, c->hwctx);

	if (e)
		fprintf(stderr, "sgxgen: SGX_UNREGISTER_HW_RENDER_CONTEXT failed: %d\n", e);
	free(c);
}
#endif

void sgx_set_framebuffer(struct sgx_ctx *c, struct sgx_surface *s)
{
	c->fb = s;
	if (!c->dev->sgx531)
		c->vdm.used = 0;
	c->vdm_start = ring_alloc(&c->vdm, 0, 64).va;
}

/* ------------------------------------------------------------------ shaders */

struct sgx_shader *sgx_shader_builtin(struct sgx_ctx *c, enum sgx_builtin which)
{
	struct sgx_shader *s = calloc(1, sizeof *s);

	switch (which) {
	case SGX_VS_XY:
		s->vertex = 1;
		s->code = c->dev->sgx531 ? c->clear_vs : usse_load(c, &usse_vs_xy, 1);
		s->in_dwords = 4;
		s->out_dwords = 4;
		s->attr_dwords = 2;
		break;
	case SGX_VS_XYZ:
		s->vertex = 1;
		s->code = usse_load(c, &usse_vs_xyz, 1);
		s->in_dwords = 4;
		s->out_dwords = 4;
		s->attr_dwords = 3;
		break;
	case SGX_FS_UNIFORM:
		if (c->dev->sgx531) {
			s->code = c->copy_fs;
			break;
		}
		s->sec = usse_load(c, &usse_fs_uniform_sec, 0);
		s->code = usse_load(c, &usse_fs_uniform, 0);
		s->sec_dwords = 11;
		s->uniform_off = 9;
		break;
	}
	return s;
}

/* ------------------------------------------------------------------ recording */

static void vdm(struct sgx_ctx *c, uint32_t w)
{
	*ring_alloc(&c->vdm, 4, 4).p = w;
}

/* A PDS program's address in a VDM word, >>4. The SGX545 takes it absolute; the
 * SGX530 takes it as an offset from the PDS exec base (the PDS pixel heap base),
 * like the TA/3D state words (vendor stack on an OMAP3630 board, 2026-11-14).
 * SGXGEN_VDM_REL selects the 530 form (bring-up knob). */
static uint32_t vdm_pds(struct sgx_ctx *c, uint32_t va)
{
	/* The SGX535 takes it absolute: relative, its PDS fetch faults (sgx535.md, "TA") */
	if ((c->dev->sgx531 && !c->dev->native535 && !getenv("SGXGEN_VDM_ABS")) || getenv("SGXGEN_VDM_REL"))
		va -= c->dev->heap_base[H_PDSPIXEL];
	return va >> 4;
}

/* A TA state block goes to the MTE through a VDM state program: DMA the block into
 * USSE attributes, run a task that emits them (STATE.md section 2) */
static void state_block(struct sgx_ctx *c, const uint32_t *blk, uint32_t n, uint32_t dma_dwords, uint32_t kind)
{
	struct sgx_ptr b = ring_alloc(&c->pds_vtx, dma_dwords * 4, DMA_ALIGN);
	struct pds p = { 0 };
	uint32_t rows, va;

	memcpy(b.p, blk, n * 4);
	/* SGXGEN_STATE_PTR (bring-up probe, SGX530): the MTE takes the first emitted word
	 * as an address, so emit one word, the block's address, and let it fetch the block */
	if (getenv("SGXGEN_STATE_PTR")) {
		struct sgx_ptr q = ring_alloc(&c->pds_vtx, 16, DMA_ALIGN);

		memset(q.p, 0, 16);
		q.p[0] = b.va + env_u32("SGXGEN_STATE_PTR_ADD");
		/* SGXGEN_STATE_PTR_FILL=<v>: point it at 256 bytes of <v> instead of the block */
		if (getenv("SGXGEN_STATE_PTR_FILL")) {
			struct sgx_ptr f = ring_alloc(&c->pds_vtx, 256, DMA_ALIGN);

			for (unsigned i = 0; i < 64; i++)
				f.p[i] = env_u32("SGXGEN_STATE_PTR_FILL");
			/* SGXGEN_STATE_PTR_HDR=<h>: word 0 of that buffer is <h> (a header-bit sweep:
			 * which header bit makes the MTE take an address from the words after it) */
			if (getenv("SGXGEN_STATE_PTR_HDR"))
				f.p[0] = env_u32("SGXGEN_STATE_PTR_HDR");
			/* SGXGEN_STATE_PTR_REC=<w0>,<w1>,...: the buffer's first words (up to 64),
			 * the rest stay <fill> (a per-word sweep of the fetched record) */
			if (getenv("SGXGEN_STATE_PTR_REC")) {
				char *s = getenv("SGXGEN_STATE_PTR_REC"), *e;

				for (unsigned i = 0; i < 64 && *s; i++, s = *e ? e + 1 : e)
					f.p[i] = (uint32_t)strtoul(s, &e, 0);
			}
			q.p[0] = f.va;
		}
		b = q;
		dma_dwords = 1;
		kind = 0;
		/* SGXGEN_STATE_PTR_WORDS=<w1>,<w2>,... (bring-up probe, SGX530): more output words
		 * after the pointer (up to 15), DMA'd with it, and the matching state task */
		if (getenv("SGXGEN_STATE_PTR_WORDS")) {
			struct sgx_ptr q2 = ring_alloc(&c->pds_vtx, 64, DMA_ALIGN);
			char *sp = getenv("SGXGEN_STATE_PTR_WORDS"), *ep;
			unsigned m = 1;

			memset(q2.p, 0, 64);
			q2.p[0] = q.p[0];
			for (; m < 16 && *sp; m++, sp = *ep ? ep + 1 : ep)
				q2.p[m] = (uint32_t)strtoul(sp, &ep, 0);
			b = q2;
			dma_dwords = m;
			kind = 3;
			if (!c->state_emit[m])
				c->state_emit[m] = usse_load(c, usse_state_emit[m], 1);
		}
		/* SGXGEN_STATE_PTR_W1=<v>: a second output word, <v> (is o1 a PDS program word?) */
		if (getenv("SGXGEN_STATE_PTR_W1")) {
			q.p[1] = env_u32("SGXGEN_STATE_PTR_W1");
			dma_dwords = 2;
			kind = 1;
		}
		if (!c->state_emit[dma_dwords])
			c->state_emit[dma_dwords] = usse_load(c, usse_state_emit[dma_dwords], 1);
		/* SGXGEN_STATE_PTR_N=<k> (bring-up probe, SGX530): launch the k-word state task
		 * (its one-emit ending passes #k) while DMAing only the pointer: does the MTE fetch
		 * #k words at the pointer? */
		if (getenv("SGXGEN_STATE_PTR_N")) {
			uint32_t k = env_u32("SGXGEN_STATE_PTR_N");

			if (k >= 1 && k <= 32 && !c->state_emit[k])
				c->state_emit[k] = usse_load(c, usse_state_emit[k], 1);
		}
	} else if (!c->state_emit[n])
		c->state_emit[n] = usse_load(c, usse_state_emit[n], 1);
	/* Bring-up probes (SGX530), once per run, ahead of the first state program:
	 * SGXGEN_LEAD_EMPTY an empty update (DOUTU of the empty vertex task),
	 * SGXGEN_LEAD_HALT a program that is only HALT. Whether the PDS then moves on
	 * to this program tells a blocked fetch from a blocked DMA/task. */
	static int lead_done;
	if (!lead_done && (getenv("SGXGEN_LEAD_EMPTY") || getenv("SGXGEN_LEAD_HALT"))) {
		uint32_t lrows = c->empty_rows, lva = c->empty_state;

		if (getenv("SGXGEN_LEAD_HALT")) {
			struct pds h = { 0 };

			pds_d0(&h, 0, 0);
			CODE(&h, HALT);
			lva = pds_emit(&c->pds_vtx, &h, &lrows);
		}
		vdm(c, 0x40000000 | vdm_pds(c, lva));
		vdm(c, lrows << 26 | 0x16100);
		lead_done = 1;
	}
	/* the DDK's static state program: tst; bra; doutd; tst; bra; doutd; doutu */
	/* SGXGEN_STATE_EMPTYTASK (below): the empty vertex task instead of the state emit
	 * (bring-up probe: is a fault the MTE's, fed by the emit?) */
	/* SGXGEN_STATE_NODMA: DS0[0] = 0, so the program's own tst/bra skips the DOUTD
	 * (bring-up probe: does the PDS block in the DMA?) */
	pds_d0(&p, 0, getenv("SGXGEN_STATE_NODMA") ? 0 : b.va);
	/* SGXGEN_STATE_PRIMARY: the 530 vendor's TA state block DMA, 0x00e00007 for 8 dwords:
	 * kind (dwords - 1) & 7 and no secondary bit (its vertex secondary DMA has it) */
	if (getenv("SGXGEN_STATE_PRIMARY"))
		pds_d0(&p, 1, dma_ctrl(dma_dwords, 0, (dma_dwords - 1) & 7, 0));
	else
		pds_d0(&p, 1, dma_ctrl(dma_dwords, 0, kind, 1));
	/* SGXGEN_STATE_DMA_B31 (bring-up probe, SGX530): b31 in the state DMA control, as the
	 * public SGX535 driver sets it (the SGX530 stock leaves it clear) */
	if (getenv("SGXGEN_STATE_DMA_B31"))
		p.ds0[1] |= 0x80000000u;
	pds_d0(&p, 2, 0);
	pds_d0(&p, 3, 0);
	/* SGXGEN_DOUTU_B4: b4, set in every 530 vendor DOUTU of a task that emits to the MTE
	 * (0x00200f1a, 0x0020111a, 0x00201a1a, 0x0000281a) and in none of the others */
	pds_d0(&p, 4, doutu_w0(c, getenv("SGXGEN_STATE_EMPTYTASK") ? c->empty_v :
			       c->state_emit[getenv("SGXGEN_STATE_PTR") ?
					     (getenv("SGXGEN_STATE_PTR_N") ? env_u32("SGXGEN_STATE_PTR_N") :
					      getenv("SGXGEN_STATE_PTR_WORDS") ? dma_dwords :
					      getenv("SGXGEN_STATE_PTR_W1") ? 2 : 1) : n], 1, 0) |
		      (getenv("SGXGEN_STATE_BIT21") ? 0x200000 : 0) | (getenv("SGXGEN_DOUTU_B4") ? 0x10 : 0));
	/* SGXGEN_STATE_W1 / SGXGEN_STATE_W2 (bring-up probes, SGX530): the state task's
	 * DOUTU words 1 and 2 (0; the 530 microkernel's launch needs word 2 = 1 with b21) */
	pds_d0(&p, 5, env_u32("SGXGEN_STATE_W1"));
	pds_d1(&p, 0, env_u32("SGXGEN_STATE_W2"));
	/* SGXGEN_STATE_1DMA (bring-up probe, SGX530): one unconditional DOUTD and the DOUTU,
	 * without the tst/bra pairs or the optional second DMA */
	if (getenv("SGXGEN_STATE_1DMA")) {
		CODE(&p, MOVS(MV, 0, 0, 0, 1, 0, 0, DOUTD));
		CODE(&p, MOVS(MV, 2, 0, 0, 1, 2, 0, DOUTU));
		CODE(&p, HALT);
	} else {
		CODE(&p, TST1(S1_DS0(0)));
		CODE(&p, BRA_P0(6));
		CODE(&p, MOVS(MV, 0, 0, 0, 1, 0, 0, DOUTD));
		CODE(&p, TST1(S1_DS0(2)));
		CODE(&p, BRA_P0(6));
		CODE(&p, MOVS(MV, 1, 0, 0, 1, 0, 0, DOUTD));
		CODE(&p, MOVS(MV, 2, 0, 0, 1, 2, 0, DOUTU));
		CODE(&p, HALT);
	}
	va = pds_emit(&c->pds_vtx, &p, &rows);
	/* SGXGEN_VDM_PDS_ADD: bytes added to the state program's address in the VDM word
	 * (bring-up probe: point the PDS at an unmapped page to see whether its fetch faults) */
	if (getenv("SGXGEN_VDM_PDS_ADD"))
		va += env_u32("SGXGEN_VDM_PDS_ADD");
	vdm(c, 0x40000000 | vdm_pds(c, va));
	/* info: rows, the rotating buffer index + 0x2000, 0x2020400, dwords */
	/* SGXGEN_VDMINFO530: the 530 vendor stream's low bits, 0x2a200 | dwords */
	/* SGXGEN_STATE_INFO=<form>: the state program's info-word form instead (bring-up probe:
	 * the 530 runs programs under 0x16100 but holds the PC at one under 0x2a200) */
	if (getenv("SGXGEN_STATE_INFO"))
		vdm(c, rows << 26 | env_u32("SGXGEN_STATE_INFO") | ((n + 3) >> 2));
	else if (getenv("SGXGEN_VDMINFO530"))
		vdm(c, rows << 26 | 0x2a200 | ((n + 3) >> 2));
	else
		vdm(c, rows << 26 | ((c->vdm_counter + 0x2000) | 0x2020400 | ((n + 3) >> 2)));
	c->vdm_counter = (c->vdm_counter + 1) & 3;
}

/* Vertices per USSE task and index batch (the GL driver limits them by the
 * USSE attribute space; the two values here fit every draw seen [G]). */
static uint32_t vertices_per_task(uint32_t out_dwords)
{
	uint32_t o = (out_dwords + 3) & ~3u, v = 64 / (o ? o : 4);

	return v > 16 ? 16 : v;
}

/* a draw: index list + vertex fetch program (STATE.md section 2; PDS.md 0x1f3d0) */
static void vdm_draw(struct sgx_ctx *c, uint32_t prim, uint32_t count, uint32_t idx, uint32_t vb,
		     uint32_t stride, uint32_t attr_dwords, uint32_t vs_w0, uint32_t in_dwords, uint32_t out_dwords)
{
	struct pds p = { 0 };
	uint32_t rows, va, vpt = vertices_per_task(out_dwords), batch = 16;

	/* SGXGEN_DRAW_EMPTYVS: launch the empty vertex task instead of the draw's (bring-up
	 * probe: is a fault the vertex program's or the TA's behind it?) */
	if (getenv("SGXGEN_DRAW_EMPTYVS"))
		vs_w0 = doutu_w0(c, c->empty_v, 1, 0);
	if (getenv("SGXGEN_DOUTU_B4"))
		vs_w0 |= 0x10;
	pds_d0(&p, 0, vb);
	pds_d0(&p, 1, attr_dwords - 1);		/* DOUTD: dwords-1, attribute register 0 */
	pds_d1(&p, 0, stride);
	pds_d1(&p, 1, env_u32("SGXGEN_VS_W2"));	/* DOUTU word 2 (0; 530 probes) */
	pds_d0(&p, 2, vs_w0);
	pds_d0(&p, 3, 0);
	if (c->dev->sgx531) {
		/* One vertex per task. The address adder reads DS1[48].
		 * SGXGEN_NAT_FETCH (SGX535 bring-up probe): 1 fetches every vertex from
		 * the buffer's start (index * 0), 2 drops the fetch, to place a fault. */
		uint32_t nf = env_u32("SGXGEN_NAT_FETCH");

		CODE(&p, ALU(OP_MUL16, 0, S1_IN(0), S2_DS1(nf == 1 ? 1 : 0), U_DS1(0x30)));
		if (nf != 2)
			CODE(&p, MOVS(MV_X, 0, 0x18, 0, 1, 2, 2, DOUTD));
		CODE(&p, MOVS(MV_CC3, 1, 0, 0, 1, 3, 0, DOUTU));
		CODE(&p, HALT);
		va = pds_emit(&c->pds_vtx, &p, &rows);
		vdm(c, 0x81c00000 | prim << 26 | count);
		vdm(c, idx);
		vdm(c, 7u << 28);
		vdm(c, 0x003fffff);
		vdm(c, vdm_pds(c, va));
		vdm(c, ((out_dwords + 3) / 4) << 25 | 3 << 23 | 2 << 7 | rows);
		return;
	}
	CODE(&p, ALU(OP_MUL16, 0, S1_IN(0), S2_DS1(0), U_DS1(0x32)));	/* index * stride */
	CODE(&p, MOVS(MV_X, 0, 0x19, 0, 1, 2, 2, DOUTD));		/* + ds1[0x32] */
	CODE(&p, MOVS(MV_CC3, 1, 0, 0, 1, 3, 3, DOUTU));
	CODE(&p, HALT);
	va = pds_emit(&c->pds_vtx, &p, &rows);
	/* SGXGEN_DRAW_PDS_ADD=<bytes> (bring-up probe, SGX530): move the vertex program's
	 * address in the draw entry, to see whether a PDS fault follows it */
	va += env_u32("SGXGEN_DRAW_PDS_ADD");
	/* SGXGEN_DRAW530: the 530 vendor stream's draw: word 0 b24 set, index
	 * batches of 8, and the batching field 2 at 8 vertices per task */
	int d530 = getenv("SGXGEN_DRAW530") != NULL;
	uint32_t bf = vpt - 1 < 3 ? vpt - 1 : 3;

	if (d530) {
		batch = 8;
		bf = vpt >= 16 ? 3 : vpt >= 8 ? 2 : vpt >= 4 ? 1 : 0;
	}
	/* SGXGEN_DRAW535 (bring-up probe): the public SGX535 driver's draw entry, without
	 * b23 and the index-range word it flags (https://github.com/ishad0w/poulsback) */
	int d535 = getenv("SGXGEN_DRAW535") != NULL;

	vdm(c, 0x80000000 | (d535 ? 0x00400000 : 0x00c00000) | (d530 ? 0x01000000 : 0) | prim << 26 | count);
	vdm(c, idx & ~1u);				/* 16-bit indices */
	vdm(c, (batch - 1) << 28);
	if (!d535)
		vdm(c, 0x003fffff);
	vdm(c, (vpt - 1) << 28 | vdm_pds(c, va));
	vdm(c, (out_dwords + 3) >> 2 << 24 | ((in_dwords * 4 + 0xf) >> 4) << 7 | bf << 22 | rows);
}

/* A native SGX531 solid primitive. The TA fetches indexed XY/Z/ARGB
 * records and generates the parameter pages and region array itself. */
static void solid531(struct sgx_ctx *c, uint32_t vb)
{
	struct sgx_surface *s = c->fb;
	uint32_t state[] = {
		0xd4c3, 0x01d00200, 0xf0,
		pds_word(c, c->pds_empty_p, c->empty_p_rows),
		/* SGXGEN_PDSTASK (bring-up probe): the objects' PDS task size, not 16 */
		getenv("SGXGEN_PIXCTL") ? env_u32("SGXGEN_PIXCTL") :	/* the whole word */
		/* the SGX530 (and the SGX535) need the host path's PDSTASK 2 with b15 past one tile */
		c->dev->native530 ? 0x04038001 :
		(getenv("SGXGEN_PDSTASK") ? env_u32("SGXGEN_PDSTASK") << 25 : 16u << 25) | 0x00030001,
		pds_word(c, c->clear_pds, c->clear_rows),
		0x80000000 | ((s->w - 1) >> 4), (s->h - 1) >> 4,
		0x08001800, 0x00010000, 0, 0,
	};
	/* SGXGEN_CLIP_T=n (bring-up): the clear's region clip limited to n x n tiles */
	if (getenv("SGXGEN_CLIP_T")) {
		uint32_t n = env_u32("SGXGEN_CLIP_T");

		if (n && n - 1 < (state[6] & 0xffff))
			state[6] = 0x80000000 | (n - 1);
		if (n && n - 1 < state[7])
			state[7] = n - 1;
		if (getenv("SGXGEN_CLIP_H"))	/* the height in tiles, if not n */
			state[7] = env_u32("SGXGEN_CLIP_H") - 1;
	}
	struct sgx_ptr b = ring_alloc(&c->gen, sizeof(state), DMA_ALIGN);
	struct sgx_ptr idx = ring_alloc(&c->gen, 8, DMA_ALIGN);
	struct pds p = { 0 };
	uint32_t rows, va;

	memcpy(b.p, state, sizeof(state));
	pds_d0(&p, 0, b.va);
	pds_d0(&p, 1, 11 << 21 | 11);
	pds_d0(&p, 2, doutu_w0(c, c->state_emit[12], 1, 0) | 0x200000);
	CODE(&p, MOVS(MV, 0, 0, 0, 1, 0, 0, DOUTD));
	CODE(&p, MOVS(MV, 1, 0, 0, 1, 2, 0, DOUTU));
	CODE(&p, HALT);
	va = pds_emit(&c->pds_vtx, &p, &rows);
	vdm(c, 0x40000000 | vdm_pds(c, va));
	/* In this state update, bit 15 stalls before the first primitive. */
	vdm(c, rows << 26 | 0x02022203);

	idx.p[0] = 1 << 16;
	idx.p[1] = 2;
	vdm_draw(c, SGX_TRIANGLES, 3, idx.va, vb, 16, 4, doutu_w0(c, c->clear_vs, 1, 0), 4, 8);
}

static void close531(struct sgx_ctx *c, int terminate)
{
	struct pds p = { 0 };
	uint32_t rows, va, x = (c->fb->w - 1) >> 4, y = (c->fb->h - 1) >> 4;

	/* SGXGEN_C531_HDR/_LAST/_D5 (bring-up probes): the terminate's header word, its
	 * last-tile word and its d5 (0x2000, x << 16 | y, 0x100) */
	if (terminate && getenv("SGXGEN_C531_LAST") && sscanf(getenv("SGXGEN_C531_LAST"), "%i,%i", (int *)&x, (int *)&y) != 2)
		die("SGXGEN_C531_LAST=<x>,<y>");
	pds_d0(&p, 0, doutu_w0(c, c->state_emit[2], 1, 0));
	pds_d0(&p, 2, terminate ? (getenv("SGXGEN_C531_HDR") ? env_u32("SGXGEN_C531_HDR") : 0x2000) : 0x800);
	pds_d0(&p, 4, terminate ? x << 16 | y : 0);
	pds_d0(&p, 5, terminate && getenv("SGXGEN_C531_D5") ? env_u32("SGXGEN_C531_D5") : 0x100);
	CODE(&p, MOVS(MV, 1, 0, 0, 1, 0, 0, DOUTA));
	CODE(&p, MOVS(MV, 2, 0, 0, 1, 0, 0, DOUTA));
	CODE(&p, MOVS(MV, 0, 0, 0, 1, 2, 0, DOUTU));
	CODE(&p, HALT);
	va = pds_emit(&c->pds_vtx, &p, &rows);
	vdm(c, (terminate ? 0x60000000 : 0x40000000) | vdm_pds(c, va));
	vdm(c, rows << 26 | (terminate ? 0x02022201 : 0x02024201));
}

/* glClear(COLOR): a screen-covering triangle, the DDK's way (NOTES.md "Clear") */
void sgx_clear(struct sgx_ctx *c, const float rgba[4], float depth)
{
	struct sgx_surface *s = c->fb;
	struct sgx_ptr v = ring_alloc(&c->gen, 3 * 16, DMA_ALIGN);
	uint32_t argb = argb8888(rgba);
	float xy[3][2] = { { 0, 0 }, { 2.0f * s->w, 0 }, { 0, 2.0f * s->h } };
	uint32_t blk[12];

	/* SGXGEN_SKIP_CLEAR (bring-up probe, SGX530): no clear at all, so the TA stream is
	 * only its end (is a fault the clear's, or the end's and the kick's?) */
	if (getenv("SGXGEN_SKIP_CLEAR"))
		return;

	for (int i = 0; i < 3; i++) {
		v.p[4 * i + 0] = f32(xy[i][0]);
		v.p[4 * i + 1] = f32(xy[i][1]);
		v.p[4 * i + 2] = f32(depth);
		v.p[4 * i + 3] = argb;
	}
	if (c->dev->sgx531) {
		solid531(c, v.va);
		return;
	}
	/* TA state block: ISPA ISPB PDS region-clip output-select MTE TSP (header 0xd4c3) */
	blk[0] = 0x1 | 0x2 | 0x40 | 0x80 | 0x400 | 0x1000 | 0x4000 | 0x8000;
	blk[1] = depth == 1.0f ? 0x01d00200 : 0x01c00200;	/* always; depth write only for a depth clear */
	blk[2] = 0xf << 4;					/* ISPB: color mask */
	blk[3] = pds_word(c, c->pds_empty_p, c->empty_p_rows);
	blk[4] = 0x00030001;					/* [G] */
	blk[5] = pds_word(c, c->clear_pds, 2);
	blk[6] = 0x80000000 | 0 << 16 | (s->rt.xt - 1);		/* region clip: whole surface, in tiles */
	blk[7] = 0 << 16 | (s->rt.yt - 1);
	/* SGXGEN_PIX535 / SGXGEN_RGN535 (bring-up probes): the public SGX535 driver's forms of
	 * the pixel group (secondary word without rows, DMS 0x30000) and the region clip (0, 0) */
	if (getenv("SGXGEN_PIX535")) {
		blk[3] &= 0x03ffffff;
		blk[4] = 0x00030000;
	}
	/* SGXGEN_PIXDMS=<word> (bring-up probe, SGX530): the pixel PDS control word, e.g. a
	 * nonzero PDSTASK (b25-29), which a host-built SGX530 render needs (docs/log 2026-11-29) */
	if (getenv("SGXGEN_PIXDMS"))
		blk[4] = env_u32("SGXGEN_PIXDMS");
	if (getenv("SGXGEN_RGN535"))
		blk[6] = blk[7] = 0;
	/* SGXGEN_OUTSEL530: the 530 vendor stream has the output dword count at b24 */
	blk[8] = 8 << (getenv("SGXGEN_OUTSEL530") ? 24 : 16) | 0x1800;	/* 8 output dwords [D], 0x1800 [G] */
	/* SGXGEN_MTE530: the 530 vendor clear's MTE control */
	blk[9] = getenv("SGXGEN_MTE530") ? 0x00010000 : 0x40;	/* MTE ctrl of the clear [G] */
	blk[10] = 5;						/* one 4-component set */
	blk[11] = 0;
	/* SGXGEN_CLEAR_KIND: the DMA kind (ours 3; the 530 vendor's 10-dword state block uses 1) */
	/* SGXGEN_CLEAR_PDSADD=<bytes> (bring-up probe): move the block's secondary PDS word
	 * by <bytes> and its primary by twice that, to see whether a fault follows them */
	if (getenv("SGXGEN_CLEAR_PDSADD")) {
		blk[3] += env_u32("SGXGEN_CLEAR_PDSADD") >> 4;
		blk[5] += env_u32("SGXGEN_CLEAR_PDSADD") >> 3;
	}
	/* SGXGEN_CLEAR_NOB15 (bring-up probe): the clear's block without its last group
	 * (header 0x54c3, 11 dwords), to see whether a fault address follows the header */
	if (getenv("SGXGEN_CLEAR_NOB15")) {
		blk[0] &= ~0x8000u;
		state_block(c, blk, 11, 11, 3);
	} else
		state_block(c, blk, 12, 12,
			    getenv("SGXGEN_CLEAR_KIND") ? env_u32("SGXGEN_CLEAR_KIND") : 3);
	/* SGXGEN_CLEAR_NODRAW (bring-up probe, SGX530): the clear's state update without its
	 * draw, to see which faults the draw's own fetches cause */
	if (getenv("SGXGEN_CLEAR_NODRAW"))
		return;
	vdm_draw(c, SGX_TRIANGLES, 3, c->idx, v.va, 16, 4, doutu_w0_shader(c, c->clear_vs, 1, 0), 4, 8);
}

static uint32_t ispa(const struct sgx_state *st)
{
	uint32_t v = 0x200;			/* b9: ISPB follows */

	if (!st->depth_func)
		v |= 7u << 22 | 0x100000;	/* always, no write */
	else
		v |= (st->depth_func - 0x200) << 22 | (st->depth_write ? 0 : 0x100000);
	return v;
}

static uint32_t mte_ctrl(const struct sgx_state *st)
{
	uint32_t ccw = st->front != SGX_CW, k = 0;

	if (st->cull == SGX_BACK)
		k = ccw ? 1 : 2;
	else if (st->cull == SGX_FRONT)
		k = ccw ? 2 : 1;
	return 0x1555620 | k;
}

int sgx_draw(struct sgx_ctx *c, const struct sgx_draw *d)
{
	struct sgx_surface *s = c->fb;
	const struct sgx_state *st = d->state;
	const struct sgx_shader *vs = d->vs, *fs = d->fs;
	uint32_t blk[18], n = 0, rows, sec, prim, vrows;
	uint32_t vw = vs->attr_dwords * 4;
	struct sgx_ptr v, u, vsec;
	float vx = st->vp_x, vy = st->vp_y, vwid = st->vp_w, vh = st->vp_h, zn = st->depth_n, zf = st->depth_f;

	if (vwid == 0) {
		vx = vy = 0;
		vwid = (float)s->w;
		vh = (float)s->h;
	}
	if (zn == 0 && zf == 0)
		zf = 1.0f;
	if (c->dev->sgx531) {
		uint32_t color = argb8888(d->color);

		if (d->prim != SGX_TRIANGLES || d->count != 3 || vs->code != c->clear_vs ||
		    fs->code != c->copy_fs || vs->attr_dwords != 2 ||
		    st->depth_func || st->depth_write || st->cull)
			return -ENOTSUP;
		v = ring_alloc(&c->gen, 3 * 16, DMA_ALIGN);
		for (unsigned i = 0; i < 3; i++) {
			v.p[4 * i] = f32(vx + (1 + d->verts[2 * i]) * vwid * 0.5f);
			v.p[4 * i + 1] = f32(s->h - vy - (1 + d->verts[2 * i + 1]) * vh * 0.5f);
			v.p[4 * i + 2] = f32((zn + zf) * 0.5f);
			v.p[4 * i + 3] = color;
		}
		solid531(c, v.va);
		return 0;
	}
	v = ring_alloc(&c->gen, d->count * vw, DMA_ALIGN);
	memcpy(v.p, d->verts, d->count * vw);

	/* fragment: the uniforms (FP16 pairs) and the secondary program that DMAs them,
	 * then the primary program that runs the shader */
	u = ring_alloc(&c->pds_pix, fs->sec_dwords * 4, DMA_ALIGN);
	memset(u.p, 0, fs->sec_dwords * 4);
	u.p[fs->uniform_off] = f16(d->color[0]) | f16(d->color[1]) << 16;
	u.p[fs->uniform_off + 1] = f16(d->color[2]) | f16(d->color[3]) << 16;
	for (uint32_t i = 0; i < fs->sec_init_n; i++)
		u.p[i] = fs->sec_init[i];
	sec = pds_secondary(&c->pds_pix, u.va, dma_ctrl(fs->sec_dwords, 0, 2, 1),
			    doutu_w0(c, fs->sec, 0, 0), 4, &rows);
	blk[n++] = 0;
	blk[n++] = ispa(st);
	/* SGXGEN_ISPB530: the 530 vendor draw's ISPB has no line width */
	blk[n++] = (getenv("SGXGEN_ISPB530") ? 0 : 0x10 << 8) | 0xf << 4;	/* ISPB: line width 1.0, color mask */
	blk[n++] = pds_word(c, sec, rows);
	/* PDS middle word: b18-24 = (secondary dwords+3)>>2 [D]; the rest from the DDK's
	 * shader object (b0, b16-17 constant; b25-28 = 0xb for this shader) [G] */
	blk[n++] = 0x00030001 | ((fs->sec_dwords + 3) >> 2) << 18 | 0xbu << 25;
	prim = pds_pixel(c, fs->w0 ? fs->w0 : doutu_w0_shader(c, fs->code, 0, fs->temps), 4, 0, &rows);
	blk[n++] = pds_word(c, prim, rows);
	/* viewport: a window flips y, a pbuffer doesn't [C x offset, D rest] */
	blk[n++] = f32(vx + vwid * 0.5f);
	blk[n++] = f32(vwid * 0.5f);
	if (s->flags & SGX_SURFACE_Y_UP) {
		blk[n++] = f32(vy + vh * 0.5f);
		blk[n++] = f32(vh * 0.5f);
	} else {
		blk[n++] = f32((float)s->h - (vy + vh * 0.5f));
		blk[n++] = f32(-vh * 0.5f);
	}
	blk[n++] = f32((zn + zf) * 0.5f);
	blk[n++] = f32((zf - zn) * 0.5f);
	blk[n++] = 0;						/* header 0x200 */
	blk[n++] = vs->out_dwords << (getenv("SGXGEN_OUTSEL530") ? 24 : 16) | 0x3000;	/* output select */
	blk[n++] = 0x3727c5ac;					/* W clamp 1e-5 */
	blk[n++] = getenv("SGXGEN_MTE530") ? 0x00088000 : mte_ctrl(st);	/* SGXGEN_MTE530: the vendor draw's */
	blk[n++] = 0;						/* TSP: no texcoords */
	blk[n++] = 0;
	blk[0] = 0x1 | 0x2 | 0x40 | 0x100 | 0x200 | 0x400 | 0x800 | 0x1000 | 0x4000 | 0x8000;
	/* the DDK DMAs 25 dwords for a draw's block (kind 0); the header says where it ends */
	state_block(c, blk, n, 25, 0);

	/* vertex secondary attributes: the block's own address, then the driver constants
	 * 2/255, 1/255, 2/65535, 1/65535 [D] */
	vsec = ring_alloc(&c->pds_vtx, 10 * 4, DMA_ALIGN);
	memset(vsec.p, 0, 40);
	vsec.p[0] = vsec.va;
	vsec.p[2] = f32(2.0f / 255);
	vsec.p[3] = f32(1.0f / 255);
	vsec.p[4] = f32(2.0f / 65535);
	vsec.p[5] = f32(1.0f / 65535);
	for (uint32_t i = 0; i < vs->sec_init_n; i++)
		vsec.p[6 + i] = vs->sec_init[i];
	sec = pds_secondary(&c->pds_vtx, vsec.va, dma_ctrl(10, 0, 1, 1), doutu_w0(c, c->empty_v, 1, 0), 0, &vrows);
	vdm(c, 0x40000000 | vdm_pds(c, sec));
	/* SGXGEN_VSEC530: the 530 vendor stream's secondary-DMA form, 0x16100 (0xc016103 for 10 dwords) */
	/* SGXGEN_VSEC_INFO=<form>: the info word's form instead (bring-up probe: b15 clear, as the SGX531's TA needs) */
	vdm(c, vrows << 26 | (getenv("SGXGEN_VSEC_INFO") ? env_u32("SGXGEN_VSEC_INFO") :
			      getenv("SGXGEN_VSEC530") ? 0x16100 : getenv("SGXGEN_VDMINFO530") ? 0x2a200 : 0xe100) |
	    (10 + 3) >> 2);

	/* SGXGEN_FAULT: vertices from an unmapped address, a TA page fault (recovery tests) */
	if (getenv("SGXGEN_FAULT"))
		v.va = c->dev->heap_base[H_GENERAL] + 0x800000;
	vdm_draw(c, d->prim, d->count, c->idx, v.va, vw, vs->attr_dwords,
		 vs->w0 ? vs->w0 : doutu_w0_shader(c, vs->code, 1, vs->temps), vs->in_dwords, vs->out_dwords);
	return 0;
}

/* ------------------------------------------------------------------ submission */

/* the end of a kick's stream: an empty secondary update, the TA terminate, VDM terminate */
static uint32_t vdm_end(struct sgx_ctx *c)
{
	uint32_t at = c->vdm.bo.va + c->vdm.used;

	if (c->dev->sgx531) {
		/* SGXGEN_C531_NOEMPTY/_NOPRE (bring-up probes): leave out the empty secondary
		 * update / the pre-terminate */
		if (!getenv("SGXGEN_C531_NOEMPTY")) {
			vdm(c, 0x40000000 | vdm_pds(c, c->empty_state));
			vdm(c, c->empty_rows << 26 | 0xe100);
		}
		if (!getenv("SGXGEN_C531_NOPRE"))
			close531(c, 0);
		close531(c, 1);
		vdm(c, 0xc0000000);
		return at;
	}

	int i530 = getenv("SGXGEN_VDMINFO530") != NULL;

	/* SGXGEN_END_ADD=<a>,<b>,<c> (bring-up probe, SGX530): bytes added to the empty
	 * secondary update's, the pre-terminate's and the terminate's program addresses,
	 * to see which one a PDS fault follows */
	uint32_t add[3] = { 0 };
	if (getenv("SGXGEN_END_ADD"))
		sscanf(getenv("SGXGEN_END_ADD"), "%i,%i,%i", (int *)&add[0], (int *)&add[1], (int *)&add[2]);
	/* SGXGEN_END_NOEMPTY (bring-up probe, SGX530): leave out the empty secondary update,
	 * whose task emits nothing (does the MTE take its o0 = 0 as a record address?) */
	if (!getenv("SGXGEN_END_NOEMPTY")) {
		vdm(c, 0x40000000 | vdm_pds(c, c->empty_state + add[0]));
		/* each word's rows are its program's own (the 8-word interleave gives 4 where
		 * the 2-dword one gives 1 or 3; a mismatch starts the PDS inside the data) */
		vdm(c, c->empty_rows << 26 | (i530 ? 0x16100 : 0xe100));
	}
	if (getenv("SGXGEN_PRETERM530")) {
		vdm(c, 0x40000000 | vdm_pds(c, c->preterm + add[1]));
		/* SGXGEN_PRETERM_INFO=<form> (bring-up probe): its info word's low bits */
		vdm(c, c->preterm_rows << 26 | (getenv("SGXGEN_PRETERM_INFO") ? env_u32("SGXGEN_PRETERM_INFO") : 0x2c201));
	}
	/* SGXGEN_VDM_EXTRA=<w>,<w>,... (bring-up probe, SGX530): raw VDM words ahead of the
	 * terminate (e.g. a block type the stream doesn't use otherwise) */
	if (getenv("SGXGEN_VDM_EXTRA")) {
		char *sp = getenv("SGXGEN_VDM_EXTRA"), *ep;

		for (unsigned i = 0; i < 16 && *sp; i++, sp = *ep ? ep + 1 : ep)
			vdm(c, (uint32_t)strtoul(sp, &ep, 0));
	}
	/* SGXGEN_END_NOTERM (bring-up probe, SGX530): no TA terminate program, only the
	 * stream's end word; SGXGEN_TERM_INFO=<form>: the terminate's info-word low bits;
	 * SGXGEN_VDM_ENDWORD=<w>: the end word (0xc0000000) */
	if (!getenv("SGXGEN_END_NOTERM")) {
		vdm(c, 0x60000000 | vdm_pds(c, c->terminate + add[2]));
		vdm(c, c->term_rows << 26 | (getenv("SGXGEN_TERM_INFO") ? env_u32("SGXGEN_TERM_INFO") :
					     i530 ? 0x2a201 : 0x2022401));
	}
	vdm(c, getenv("SGXGEN_VDM_ENDWORD") ? env_u32("SGXGEN_VDM_ENDWORD") : 0xc0000000);
	return at;
}

/* SGXGEN_DUMP_PROGS: the 3D's client programs, word by word (DDK path: with SGXGEN_DUMP/_AFTER; DRM path: with debugfs render_before/render). */
static void dump_prog(struct sgx_ctx *c, const char *name, uint32_t va, uint32_t bytes)
{
	const struct sgx_ring *rs[] = { &c->pds_pix, &c->usse_pix };

	for (unsigned i = 0; i < 2; i++) {
		const struct sgx_bo *b = &rs[i]->bo;

		if (va < b->va || va >= b->va + b->size)
			continue;
		if (bytes > b->va + b->size - va)
			bytes = b->va + b->size - va;
		fprintf(stderr, "%s @ 0x%08x:", name, va);
		for (uint32_t j = 0; j < bytes / 4; j++)
			fprintf(stderr, "%s%08x", j % 8 ? " " : "\n  ", b->map[(va - b->va) / 4 + j]);
		fputc('\n', stderr);
		return;
	}
	fprintf(stderr, "%s @ 0x%08x: not in the pixel rings\n", name, va);
}

static void dump_progs(struct sgx_ctx *c, const char *when, unsigned frame)
{
	struct sgx_surface *s = c->fb;
	uint32_t base = c->dev->heap_base[H_PDSPIXEL];

	if (!getenv("SGXGEN_DUMP_PROGS"))
		return;
	fprintf(stderr, "== programs %s frame %u: pixel event 0x%08x rows %u, eot 0x%08x, bg pds %08x %08x %08x\n",
		when, frame, s->pixev, s->pixev_rows, s->eot, s->bg_pds[0], s->bg_pds[1], s->bg_pds[2]);
	dump_prog(c, "pixel_event_pds", s->pixev, s->pixev_rows * 16 + 0x60);
	dump_prog(c, "eot_usse", s->eot, 7 * 8);
	dump_prog(c, "pe_ptoff_usse", c->pe_ptoff, 0x40);
	dump_prog(c, "pe_emit_usse", c->pe_emit, 0x40);
	dump_prog(c, "bg_primary_pds", base + ((s->bg_pds[2] & 0x3ffffff) << 4), (s->bg_pds[2] >> 26) * 16 + 0x40);
	dump_prog(c, "bg_secondary_pds", base + ((s->bg_pds[0] & 0x3ffffff) << 4), (s->bg_pds[0] >> 26) * 16 + 0x20);
}

/*
 * One render job: the scene is the whole VDM stream in one TA kick, which the
 * kernel marks first and last (it starts the 3D). The client's part of the
 * command is two streams (docs/UAPI.md section 3).
 */
#ifdef SGXGEN_DRM
static int64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

int sgx_bo_upload(struct sgx_dev *d, struct sgx_bo *bo, uint32_t off, uint32_t size)
{
	struct drm_powervr_sgx_ioctl_upload_code_args a = {
		.handle = bo->handle, .offset = off, .size = size,
		.pointer = (uintptr_t)((uint8_t *)bo->map + off),
	};
	int e = xioctl(d->fd, DRM_IOCTL_POWERVR_SGX_UPLOAD_CODE, &a);

	if (e)
		fprintf(stderr, "sgxgen: UPLOAD_CODE %#x +%#x: %d (bad offset %#llx)\n", off, size, e,
			(unsigned long long)a.bad_offset);
	else if (off + size > bo->uploaded)
		bo->uploaded = off + size;
	return e;
}

/* The programs written to the USSE rings since the last submit, to the GPU. */
static void usse_sync(struct sgx_ctx *c)
{
	struct sgx_ring *rs[] = { &c->usse_pix, &c->usse_vtx };

	for (unsigned i = 0; i < 2; i++) {
		uint32_t end = (rs[i]->used + 7) & ~7u;

		if (end > rs[i]->bo.uploaded &&
		    sgx_bo_upload(c->dev, &rs[i]->bo, rs[i]->bo.uploaded, end - rs[i]->bo.uploaded))
			die("shader upload refused");
	}
}

void sgx_render_job(struct sgx_ctx *c, struct sgx_job *j)
{
	struct sgx_surface *s = c->fb;
	uint32_t k2;

	usse_sync(c);
	memset(j, 0, sizeof *j);
	vdm_end(c);
	k2 = c->ta_kicks == 2 ? vdm_end(c) : 0;	/* the second kick's VDM: the terminate words only */
	if (c->dev->sgx531 && c->dev->verbose) {
		fprintf(stderr, "VDM %08x", c->vdm_start);
		for (unsigned i = (c->vdm_start - c->vdm.bo.va) / 4; i < c->vdm.used / 4; i++)
			fprintf(stderr, " %08x", c->vdm.bo.map[i]);
		fputc('\n', stderr);
	}
	/* The render command (uAPI revision 3); no ZLS or 3D flags: no extension. */
	j->render.head.size = sizeof(j->render);
	j->render.pixel_event_pds_addr = s->pixev;
	{
		uint32_t pb = getenv("SGXGEN_PDS_ABS") ? 0 : c->dev->heap_base[H_PDSPIXEL];

		j->render.bg_pds_secondary_addr = pb + ((s->bg_pds[0] & 0x3ffffff) << 4);
		j->render.bg_pds_primary_addr = pb + ((s->bg_pds[2] & 0x3ffffff) << 4);
	}
	j->render.pixel_event_pds_rows = s->pixev_rows;
	j->render.bg_pds_secondary_rows = s->bg_pds[0] >> 26;
	j->render.bg_pds_primary_rows = s->bg_pds[2] >> 26;
	j->render.bg_depth_f32 = f32(1.0f);
	/* The TA kicks: the scene's VDM, then (two kicks) the terminate words */
	for (int i = 0; i < 2; i++)
		j->kick[i].head.size = sizeof(j->kick[i]);
	j->kick[0].vdm_base = c->vdm_start;
	j->kick[1].vdm_base = k2;
	j->op.handle = c->syncobj;
	j->op.flags = DRM_POWERVR_SGX_SYNC_OP_FLAG_SIGNAL;
	j->job = (struct drm_powervr_sgx_job){
		.type = DRM_POWERVR_SGX_JOB_TYPE_RENDER,
		.context_handle = c->ctx,
		.cmd = (uintptr_t)&j->render,
		.sync_ops = { .stride = sizeof(j->op), .count = 1, .array = (uintptr_t)&j->op },
		.ta_kicks = { .stride = sizeof(j->kick[0]), .count = (uint32_t)c->ta_kicks,
			      .array = (uintptr_t)j->kick },
		.rt_dataset_handle = s->rtds,
	};
	dump_progs(c, "before", ++c->frames);
}

int sgx_flush(struct sgx_ctx *c, unsigned timeout_ms)
{
	struct sgx_job j;
	struct drm_powervr_sgx_ioctl_submit_jobs_args sj = {
		.jobs = { .stride = sizeof(j.job), .count = 1, .array = (uintptr_t)&j.job },
	};
	uint32_t h = c->syncobj;
	struct drm_syncobj_wait w = { .handles = (uintptr_t)&h, .count_handles = 1 };
	int64_t t0;
	int e;

	sgx_render_job(c, &j);
	t0 = now_ns();
	if ((e = xioctl(c->dev->fd, DRM_IOCTL_POWERVR_SGX_SUBMIT_JOBS, &sj))) {
		fprintf(stderr, "sgxgen: SUBMIT_JOBS failed: %d (job %d)\n", e, (int)sj.failed_index);
		return e;
	}
	w.timeout_nsec = t0 + (int64_t)timeout_ms * 1000000;
	e = xioctl(c->dev->fd, DRM_IOCTL_SYNCOBJ_WAIT, &w);
	if (c->dev->verbose)
		fprintf(stderr, "sgxgen: render %s after %lld us\n", e ? "NOT done" : "done",
			(long long)(now_ns() - t0) / 1000);
	dump_progs(c, "after", c->frames);
	return e == -ETIME ? -ETIMEDOUT : e;
}
#else
/* SGXMKIF_CMDTA, client part (STATE.md section 1) */
/*
 * Every render is the surface's first (RT-data entry 1, region array 1, frame
 * counter 0), which any number of frames and processes accept. SGXGEN_ALTERNATE=1
 * counts frames and alternates the two entries and region arrays instead, as
 * the DDK and powervr_sgx (pvrsgx_render.c) do.
 */
static uint32_t frame_no(struct sgx_surface *s)
{
	return getenv("SGXGEN_ALTERNATE") ? s->frames : 0;
}

static uint32_t rgn_this(struct sgx_surface *s)
{
	return s->rgn[frame_no(s) & 1 ? 0 : 1].va;
}

static uint32_t rt_entry(struct sgx_surface *s)
{
	return s->rtdata.va + 0x18 + 0x38 * (frame_no(s) & 1 ? 0 : 1);
}

/* what the microkernel clears and the client sets before a scene (SGXGEN_ALTERNATE) */
static void scene_start(struct sgx_surface *s)
{
	uint32_t *rd = s->rd.map;

	rd[0x20 / 4] = rgn_this(s);
	rd[0x28 / 4] = s->rgn[frame_no(s) & 1 ? 1 : 0].va;
	rd[0xdc / 4] = rt_entry(s);
	s->rtword.map[0] = frame_no(s) + 1;
	s->rd_sync.map[0] = 1;
	s->hwsync_access.map[0] = 1;
}

static void ta_command(struct sgx_ctx *c, uint32_t vdm_base, int last)
{
	struct sgx_surface *s = c->fb;
	uint32_t *cmd = c->ccb.map + c->ccb_woff / 4, *t = cmd + 0x238 / 4, f = frame_no(s);

	memset(cmd, 0, 0x2c0);
	cmd[0x00 / 4] = 0x2c0;				/* size, rounded to 64 */
	cmd[0x04 / 4] = last ? 0x62 : 0x61 | (f ? 0 : 0x10);	/* TA flags [D]; 0x10 on the first render */
	cmd[0x08 / 4] = s->bg_pds[0];
	cmd[0x0c / 4] = s->bg_pds[1];
	cmd[0x10 / 4] = s->bg_pds[2];
	cmd[0x14 / 4] = 0x50000000;
	cmd[0x18 / 4] = 0x50000000;
	cmd[0x1c / 4] = last ? 0x400 | f << 14 : 0;	/* 3D flags: render */
	cmd[0x20 / 4] = f;
	cmd[0x24 / 4] = c->pbdesc.va;
	cmd[0x38 / 4] = s->rd.va;
	cmd[0x3c / 4] = s->hwsync.va;
	cmd[0x40 / 4] = s->rtdata.va;
	cmd[0x44 / 4] = rt_entry(s);
	t[0x00 / 4] = 0x20000000;			/* TE AA */
	t[0x04 / 4] = s->rt.mtile1;
	t[0x08 / 4] = s->rt.mtile2;
	t[0x0c / 4] = s->rt.te_screen;
	t[0x10 / 4] = s->rt.mt_tiles;
	t[0x14 / 4] = last ? 0x400000 : 0;		/* TA flags 2 */
	t[0x18 / 4] = vdm_base;
	t[0x1c / 4] = 0xa2;				/* [G] */
	t[0x20 / 4] = rgn_this(s);
	t[0x24 / 4] = s->tailptr.va;
	t[0x28 / 4] = f32(1e-6f);
	t[0x2c / 4] = f32(1e-6f);
	t[0x30 / 4] = (s->h - 1) << 16 | (s->w - 1);
	t[0x3c / 4] = c->pb.va & 0xfff00000;
	t[0x6c / 4] = 0x88;
}

/* SGXGEN_DUMP: the structures of the kick, word by word (A/B with powervr_sgx's debugfs "render"). */
static void dump_words(const char *name, uint32_t va, const uint32_t *w, uint32_t bytes)
{
	fprintf(stderr, "%s @ 0x%08x:", name, va);
	for (uint32_t i = 0; i < bytes / 4; i++)
		fprintf(stderr, "%s%08x", i % 8 ? " " : "\n  ", w[i]);
	fputc('\n', stderr);
}

static void dump_kick(struct sgx_ctx *c, uint32_t woff)
{
	struct sgx_surface *s = c->fb;
	uint32_t first = (c->pb.va - c->dev->heap_base[H_3DPARAMS]) >> 12;

	if (!getenv("SGXGEN_DUMP"))
		return;
	fprintf(stderr, "PB 0x%08x pages 0x%x base 0x%08x; free list 0x%08x; scratch 0x%08x\n", c->pb.va,
		c->pb_pages, c->pb.va & 0xfff00000, c->freelist.va, c->scratch.va);
	dump_words("hwctx(va)", c->hwctx_va, NULL, 0);
	dump_words("ccbctl", c->ccbctl.va, c->ccbctl.map, 8);
	dump_words("pbdesc", c->pbdesc.va, c->pbdesc.map, 0x3c);
	dump_words("pbblocks", c->pbblocks.va, c->pbblocks.map, 0x10);
	dump_words("freelist[first..]", c->freelist.va + first * 4, c->freelist.map + first, 0x20);
	dump_words("ta_cmd", c->ccb.va + woff, c->ccb.map + woff / 4, 0x2c0);
	dump_words("render_details", s->rd.va, s->rd.map, 0x1ec & ~3u);
	dump_words("rtdata", s->rtdata.va, s->rtdata.map, 2 * 0x38 + 0x18);
	dump_words("rtword", s->rtword.va, s->rtword.map, 4);
	dump_words("hwsync", s->hwsync.va, s->hwsync.map, 0x28);
	dump_words("bgblock", s->bgblock.va, s->bgblock.map, 0x60);
	fprintf(stderr, "rgn 0x%08x 0x%08x tailptr 0x%08x ta40 0x%08x ta50 0x%08x ta88 0x%08x 0x%08x\n",
		s->rgn[0].va, s->rgn[1].va, s->tailptr.va, s->ta40.va, s->ta50.va, s->ta88[0].va, s->ta88[1].va);
}

static void kick(struct sgx_ctx *c, int last)
{
	struct sgx_surface *s = c->fb;
	SGX_CCB_KICK k;
	IMG_HANDLE dst[1] = { s->color.b.sync };
	int e;

	memset(&k, 0, sizeof k);
	k.hDevMemContext = c->dev->pvr.memctx;
	k.hCCBKernelMemInfo = c->ccb.b.mem;
	k.ui32CCBOffset = c->ccb_woff + 0x58;
	dump_kick(c, c->ccb_woff);
	k.sCommand.ui32Data[1] = c->hwctx_va;
	k.hKernelHWSyncListMemInfo = s->hwsync.b.mem;
	k.ui32NumDstSyncObjects = 1;
	k.pahDstSyncHandles = dst;
	if (last) {
		k.bLastInScene = IMG_TRUE;
		k.h3DSyncInfo = c->sync3d.b.sync;
	} else {
		k.bFirstKickOrResume = IMG_TRUE;
	}
	c->ccb_woff += 0x2c0;
	c->ccbctl.map[0] = c->ccb_woff;		/* CCB write offset */
	__sync_synchronize();
	if ((e = pvr_kick(&c->dev->pvr, &k)))
		die("SGX_DOKICK failed: %d", e);
}

static int wait_render(struct sgx_ctx *c, unsigned ms)
{
	struct pvr_buf sb = { .mem = c->fb->color.b.sync };
	volatile PVRSRV_SYNC_DATA *sd;
	unsigned t = 0;
	int e;

	if (pvr_map(&c->dev->pvr, &sb))
		die("map of the render target's sync data failed");
	sd = sb.cpu;
	while (sd->ui32WriteOpsComplete < sd->ui32WriteOpsPending && t < ms) {
		struct timespec ts = { 0, 1000000 };

		nanosleep(&ts, NULL);
		t++;
	}
	if (c->dev->verbose)
		fprintf(stderr, "sgxgen: render target write ops %u/%u after %u ms\n", sd->ui32WriteOpsComplete,
			sd->ui32WriteOpsPending, t);
	e = sd->ui32WriteOpsComplete < sd->ui32WriteOpsPending ? -ETIMEDOUT : 0;
	pvr_unmap(&c->dev->pvr, &sb);
	return e;
}

/* SGXGEN_DUMP_AFTER: what the microkernel left in the structures once the render is done. */
static void dump_after(struct sgx_ctx *c)
{
	struct sgx_surface *s = c->fb;
	uint32_t first = (c->pb.va - c->dev->heap_base[H_3DPARAMS]) >> 12;
	struct timespec ts = { 0, 100 * 1000000 };

	if (!getenv("SGXGEN_DUMP_AFTER"))
		return;
	nanosleep(&ts, NULL);
	fprintf(stderr, "== after frame %u\n", c->frames);
	dump_words("pbdesc", c->pbdesc.va, c->pbdesc.map, 0x3c);
	dump_words("freelist[first..]", c->freelist.va + first * 4, c->freelist.map + first, 0x20);
	dump_words("scratch", c->scratch.va, c->scratch.map, 0x40);
	dump_words("sync3d", c->sync3d.va, c->sync3d.map, 0x18);
	dump_words("ccbctl", c->ccbctl.va, c->ccbctl.map, 8);
	dump_words("render_details", s->rd.va, s->rd.map, 0x1ec & ~3u);
	dump_words("rtdata", s->rtdata.va, s->rtdata.map, 2 * 0x38 + 0x18);
	dump_words("rtword", s->rtword.va, s->rtword.map, 4);
	dump_words("entword0", s->entword[0].va, s->entword[0].map, 4);
	dump_words("entword1", s->entword[1].va, s->entword[1].map, 4);
	dump_words("hwsync", s->hwsync.va, s->hwsync.map, 0x28);
	dump_words("bgblock", s->bgblock.va, s->bgblock.map, 0x60);
	/* what the TA wrote for the 3D: region headers, tail pointers, its state blocks */
	for (int i = 0; i < 2; i++)
		dump_words(i ? "rgn1" : "rgn0", s->rgn[i].va, s->rgn[i].map, 0x60);
	dump_words("tailptr", s->tailptr.va, s->tailptr.map, 0x40);
	dump_words("ta40", s->ta40.va, s->ta40.map, 0x40);
	dump_words("ta50", s->ta50.va, s->ta50.map, 0x50);
	dump_words("ta88[0]", s->ta88[0].va, s->ta88[0].map, 0x88);
	dump_words("ta88[1]", s->ta88[1].va, s->ta88[1].map, 0x88);
}

int sgx_flush(struct sgx_ctx *c, unsigned timeout_ms)
{
	uint32_t k2;
	int e;
	struct timespec ts = { 0, 200 * 1000000 };

	vdm_end(c);
	k2 = vdm_end(c);
	dump_progs(c, "before", c->frames + 1);
	if (getenv("SGXGEN_ALTERNATE"))
		scene_start(c->fb);
	ta_command(c, c->vdm_start, 0);
	kick(c, 0);
	nanosleep(&ts, NULL);
	if (c->dev->verbose)	/* words the microkernel writes once the TA has run */
		fprintf(stderr, "sgxgen: after kick 1: PB pages in use %#x, RT data +4 %#x, frame word %#x\n",
			c->pbdesc.map[5], c->fb->rtdata.map[1], c->fb->rtword.map[0]);
	if (getenv("SGXGEN_KICK1_ONLY"))
		return 0;
	ta_command(c, k2, 1);
	kick(c, 1);
	c->frames++;
	c->fb->frames++;
	e = wait_render(c, timeout_ms);
	if (c->dev->verbose)
		fprintf(stderr, "sgxgen: after kick 2: PB pages in use %#x, RT data +4 %#x, frame word %#x\n",
			c->pbdesc.map[5], c->fb->rtdata.map[1], c->fb->rtword.map[0]);
	dump_after(c);
	dump_progs(c, "after", c->frames);
	return e;
}
#endif
