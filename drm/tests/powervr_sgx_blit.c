// SPDX-License-Identifier: MIT
/* Copyright © 2026 Joseph Telaak */

/*
 * Transfer jobs through powervr_sgx: tools/tex's blit builder (sgxtex) writes the
 * background block, the pixel program and the end-of-tile program into client
 * memory, and one SUBMIT_JOBS transfer job with a CMD_TRANSFER stream runs each
 * blit (docs/TEX.md 3 and 10). Every destination byte is checked.
 *
 *   powervr_sgx_blit [-v] [-n rounds] [-T] [-2] [-c] [-C] [-p bytes]
 *
 * -T puts the sampled source in the texture heap instead of the general heap.
 * -2 first runs one round in a process of its own, to its exit, then the rounds
 * in a new one: the second client's programs sit at the first's addresses, so
 * the GPU's caches must not keep the first's (released-context invalidate).
 * -c runs only the clear, -C only the copy (one transfer a round: on the SGX530 only
 * the first transfer after the module loads runs, docs/log 2026-11-30). -p puts that many bytes of general heap before the
 * clear and copy destination, to see where a misplaced write moves.
 *
 * Bring-up flags for a new core (docs/porting/first-output.md), each off by default:
 *   -B bytes   general heap before the background block (moves 3D_REQ_BASE)
 *   -w n       the clear's destination is n x n
 *   -E, -E -E  the end-of-tile program, then the emit task too, is `nop [end]`
 *   -Z         the pixel-event program at the start of the PDS pixel heap
 *   -K         the clear writes 0x12345678
 *   -S words|@file   the clear shader (hex words, low word first)
 *   -X words   the end-of-tile program
 *   -P i=v     PBE word i (4: the sideband)
 *   -Q         o0 of the end-of-tile task points at the PBE words
 *   -t n       DOUTU word 0 b24-31 of the end-of-tile task and the clear
 *   -V w1      a one-DOUTU pixel-event program with this word 1
 *   -W w2, -O bits   the clear's DOUTU word 2, and bits ORed into its word 0
 *   -1 w1      the clear's DOUTU word 1 (default 4)
 *   -A off     an inline clear shader at this offset of the code object (0x140)
 *   -a off     a clear shader with a code object of its own starts this far into it
 *   -G         the pixel-event program in the SGX535's form: its tile word, no emit task
 *   -D         list the destination's nonzero words
 *   -g s0,m0,s1,m1,c   the end-of-tile tile word: in0 << s0 & m0 | in1 << s1 & m1 | c
 *   -R x0,y0,x1,y1   render only these tiles
 *   -k mask    the in1 bits that run the ptoff task (default 8)
 *   -j         the ptoff event runs the end-of-tile program too
 *   -Y         the clear, or each copy, as one job per tile
 *   -U bits    ORed into the end-of-tile task's DOUTU word 0
 *   -H         a host-written parameter buffer for tile (0,0) (addresses printed), rendered
 *              through the SGX530 transfer extension (render type 0)
 *   -I off     its region array entry's low bits
 *   -J off=val,...   words poked into it (byte offsets; from 0x3000, the background block,
 *              also without -H)
 *   -L         with -H, a stream and region header for every tile of the 64x64 target
 *   -o words   with -H, the object's own pixel shader (hex words, comma separated)
 *   -q n       with -H, n TSP words per vertex in the object (default 2), its vertex format 0x40 | n
 *   -x word    (SGX530) the textured primary program's DOUTI word
 *   -5 bits    ORed into a copy's primary DOUTU word 0 (b19 the iterator wait, b20 the texture wait)
 *   -e i=x,... (SGX530) bits x flipped in word i of the end-of-tile program
 *   -i n       the pixel-event program's task words get b24-31 = n (the clear's are left alone)
 *   -h words   (SGX530, with -P) instructions before the limm end-of-tile program
 *   -u off     with -o, the object's shader at this offset (below 0x200) of the main shader buffer
 *   -z         with -o and a source, the object's program also samples it (ignored by its shader)
 *   -y word[:or[:first]]   with -o, its primary PDS program also issues a DOUTI with this
 *              iterator word; or: ORed into its DOUTU word 0; first: the DOUTI before the DOUTU
 *   -F val     tile (0,0) of the clear's destination starts as val, not 0
 *   -b n       (bring-up) tiles 2^n pixels wide (an SGX535's width is unconfirmed)
 *   -3         (bring-up) the SGX530's words on any core (8-word PDS, 16-wide tiles, its 3D set)
 *   -l i=v     (bring-up) pixel-event program word i (its data rows first) set to v
 *   -d i=v     (bring-up) the SGX530's DMA'd PBE word i (4: the pitch), 5: the sideband
 *   -f         (bring-up) DOUTU code offsets in bytes (the driver's cap says otherwise)
 *   -N off     (bring-up) a page of `nop [end]` at this offset in the pixel shader heap
 *   -m words|@file   (bring-up) with -N, these code words at the page's start (hex, low word first)
 *   -s words   (bring-up) the emit task's shader (hex words), at 0xe0 of the static code
 *   -M w0,w1,w2,w3[,ctl]   the end of tile DMAs these into pa0-pa3 (ctl default 0x80000003)
 *
 * Cases, 64x64 BGRA8888:
 *   clear    nothing  -> strided            every pixel the clear shader's color
 * and from a CPU-written pattern:
 *   copy   strided  -> strided            exact copy
 *   up     strided  -> twiddled           (texture upload)
 *   down   twiddled -> linear             the upload read back: equals the pattern
 *   mipl   twiddled -> 32x32 strided, LINEAR  box filter
 * On the SGX530 the upload is twiddled on the CPU (no PBE twiddled write is known there),
 * and down and mipl read that.
 *
 * Exit 0 when every byte is right; 77 when there is no powervr_sgx device.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <drm.h>

#include "powervr_sgx_drm.h"
#include "sgxtex.h"

int ioctl(int fd, unsigned long req, ...);

#define DRM_POWERVR_SGX_OBJ_ARRAY(cnt, ptr) \
	{ .stride = sizeof((ptr)[0]), .count = (cnt), .array = (__u64)(uintptr_t)(ptr) }

static int fd, verbose;
static uint32_t vm, ctx, syncobj;
static uint64_t heap_base[DRM_POWERVR_SGX_HEAP_COUNT], heap_next[DRM_POWERVR_SGX_HEAP_COUNT];
/* -T: the sampled source in the texture heap, as the sample-cache erratum wants. */
static int src_heap = DRM_POWERVR_SGX_HEAP_GENERAL;

static int xioctl(unsigned long req, void *arg)
{
	int r;

	do
		r = ioctl(fd, req, arg);
	while (r == -1 && (errno == EINTR || errno == EAGAIN));
	return r == -1 ? -errno : 0;
}

static void die(const char *what, int e)
{
	fprintf(stderr, "powervr_sgx_blit: %s: %d\n", what, e);
	exit(1);
}

struct buf {
	uint32_t va, handle, size;
	uint8_t *cpu;	/* a code object's: a CPU copy, uploaded with upload() */
};

/*
 * A buffer object at the next free address of a heap: CPU-mapped, or in a
 * USSE heap a code object with a CPU copy.
 */
static struct buf bo(int heap, uint32_t size)
{
	int code = heap == DRM_POWERVR_SGX_HEAP_USSE_PIXEL || heap == DRM_POWERVR_SGX_HEAP_USSE_VERTEX;
	struct drm_powervr_sgx_ioctl_create_bo_args cb = {
		.size = (size + 0xfff) & ~0xfffu,
		.flags = code ? DRM_POWERVR_SGX_BO_CODE : DRM_POWERVR_SGX_BO_ALLOW_CPU_ACCESS,
	};
	struct drm_powervr_sgx_ioctl_get_bo_mmap_offset_args mo = {};
	struct drm_powervr_sgx_vm_bind_op op = { .op = DRM_POWERVR_SGX_VM_BIND_OP_MAP };
	struct drm_powervr_sgx_ioctl_vm_bind_args m = {
		.flags = DRM_POWERVR_SGX_VM_BIND_FLAG_SYNC,
		.ops = { .stride = sizeof(op), .count = 1, .array = (uintptr_t)&op },
	};
	struct buf b;
	int e;

	if (!heap_next[heap])
		heap_next[heap] = heap_base[heap] + 0x1000;
	if ((e = xioctl(DRM_IOCTL_POWERVR_SGX_CREATE_BO, &cb)))
		die("CREATE_BO", e);
	if (code) {
		b.cpu = calloc(1, cb.size);
		if (!b.cpu)
			die("calloc", ENOMEM);
	} else {
		mo.handle = cb.handle;
		if ((e = xioctl(DRM_IOCTL_POWERVR_SGX_GET_BO_MMAP_OFFSET, &mo)))
			die("GET_BO_MMAP_OFFSET", e);
		b.cpu = mmap(NULL, cb.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, mo.offset);
		if (b.cpu == MAP_FAILED)
			die("mmap", errno);
		memset(b.cpu, 0, cb.size);
	}
	b.handle = cb.handle;
	b.size = cb.size;
	m.vm_context_handle = vm;
	op.handle = cb.handle;
	op.device_addr = heap_next[heap];
	op.size = cb.size;
	if ((e = xioctl(DRM_IOCTL_POWERVR_SGX_VM_BIND, &m)))
		die("VM_BIND", e);
	b.va = (uint32_t)heap_next[heap];
	heap_next[heap] += cb.size;
	return b;
}

static void put(struct buf *b, uint32_t va, const uint32_t *w, uint32_t n)
{
	memcpy(b->cpu + (va - b->va), w, n * 4);
}

/* A code object's bytes [va, va + bytes) to the GPU. */
static void upload(struct buf *b, uint32_t va, uint32_t bytes)
{
	struct drm_powervr_sgx_ioctl_upload_code_args a = {
		.handle = b->handle, .offset = va - b->va, .size = (bytes + 7) & ~7u,
		.pointer = (uintptr_t)(b->cpu + (va - b->va)),
	};
	int e = xioctl(DRM_IOCTL_POWERVR_SGX_UPLOAD_CODE, &a);

	if (e) {
		fprintf(stderr, "powervr_sgx_blit: UPLOAD_CODE rejected offset %#llx\n",
			(unsigned long long)a.bad_offset);
		die("UPLOAD_CODE", e);
	}
}

/* The context's static programs, as blitest's context() (TEX.md 10). */
static struct sgxtex_blit_ctx X;
static struct buf usse, bgb, pdsc, pdsp;
static uint32_t emit, eot_next, clear_use;
/* -4 i=v (bring-up): word i of a copy's primary PDS program (data, then code from 12) */
static uint32_t cpds_poke[16][2];
static int cpds_npoke;
/* -5 bits (bring-up): ORed into a copy's primary DOUTU word 0 (ds0[0]) */
static uint32_t cpds_w0_or;
/* -r (bring-up): the first end-of-tile program's offset in the code buffer; each job takes the next 0x80 */
static uint32_t eot_first = 0x200;
/* the next job is one tile: on the SGX535 its tile word ends the render itself (sgx535.md) */
static int eot_one_tile;
/*
 * -E (bring-up): the end-of-tile program is `nop [end]`, so nothing reaches the PBE;
 * -EE: the pixel event's emit task too.
 */
static int eot_nop;
/* -G (bring-up): the end-of-tile task's tile word in the SGX535's form (sgxtex) */
static int pe_tile535;
/* -g s0,m0,s1,m1,c (bring-up): the end-of-tile tile word's in0/in1 shifts and masks, and its constant */
static uint32_t pe_tile[5];
/* -R x0,y0,x1,y1 (bring-up): render only these tiles (first and last, inclusive) */
static int tile_range[4] = { -1 };
/* -k mask (bring-up): in1 bits that run the ptoff task */
static uint32_t ptoff_mask;
/* -M w0,w1,w2,w3[,ctl] (bring-up): the end of tile DMAs these four words into pa0-pa3 */
static uint32_t pe_words[5] = { 0, 0, 0, 0, 0x80000003 };
static int pe_dma_on;
/* -j (bring-up): the ptoff event runs the end-of-tile program too */
static int ptoff_eot;
/* -U bits (bring-up): ORed into the end-of-tile task's DOUTU word 0 */
static uint32_t eot_w0_or;
static struct buf peblk;
/* -H (bring-up): a host-written parameter buffer for tile (0,0): region array, region header,
 * control stream and one object (a triangle), stock-observed form; its addresses are printed */
static int host_pb;
/* -I off (bring-up): the region array entry's low bits (default 0) */
static uint32_t hpb_ra_low;
/* -J off=val,... (bring-up): words poked into the host PB (byte offsets) */
static uint32_t hpb_poke[128][2];
static int hpb_npoke;
/* -L (bring-up): the host PB covers every tile, each stream holding the one object */
static int hpb_all_tiles;
/* -q n (bring-up): the host-PB object's TSP words per vertex (default 2: 1.0 and the color) */
static uint32_t hpb_tsp = 2;
/* -b n (bring-up): tiles 2^n pixels wide, for a core whose width is unconfirmed */
static unsigned int tile_w_log2_set;

/* -3 (bring-up): the SGX530's words (sgxtex_core.sgx530) on another core */
static int as_sgx530;

/* -f (bring-up): DOUTU code offsets in bytes, whatever the driver reports */
static int doutu_bytes;

/*
 * -N off, -m words|@file (bring-up): a page of code at this offset in the pixel
 * shader heap, for a task that runs code where none was put: `nop [end]`
 * repeated, or these words from the page's start.
 */
static uint32_t code_page_off, code_page_words;
static uint32_t code_page[1024];

/* -v: words as the tool wrote them, low word first, for -X and the assembler */
static void print_words(const char *what, const uint32_t *w, uint32_t n)
{
	printf("%s:", what);
	for (uint32_t i = 0; i < n; i++)
		printf("%s%08x", i ? "," : " ", w[i]);
	printf("\n");
}

static void code_page_place(void)
{
	const int h = DRM_POWERVR_SGX_HEAP_USSE_PIXEL;
	uint64_t next = heap_next[h];
	struct buf p;

	heap_next[h] = heap_base[h] + code_page_off;
	p = bo(h, 0x1000);
	heap_next[h] = next;
	for (uint32_t o = 0; o < 0x1000; o += sizeof(sgxtex_nop_shader))
		put(&p, p.va + o, sgxtex_nop_shader, 4);
	if (code_page_words)
		put(&p, p.va, code_page, code_page_words);
	upload(&p, p.va, 0x1000);
	if (verbose)
		printf("code page at 0x%08x: %u words, then nop [end]\n", p.va, code_page_words);
}

/* -x word (bring-up, SGX530): the textured primary program's DOUTI word (ds1[1]) */
static uint32_t tex_douti;
static int tex_douti_set;
/* -o words (bring-up): the host-PB object's pixel shader, its PDS program at the clear's + 0x200 */
static uint32_t obj_shader[64];
static uint32_t obj_words, obj_use;
/* -y word (bring-up): the object's primary program also issues a DOUTI with this iterator word */
static uint32_t obj_iter, obj_w0_or;
static int obj_iter_set, obj_iter_first;
/* -z (bring-up, SGX530): the object's own program takes the copy's texture issue too (a dummy
 * sample its shader ignores), DOUTU waiting on it */
static int obj_dummy_tex;
/* -u off (bring-up): the object's shader at this offset (< 0x200) of the main shader buffer */
static uint32_t obj_in_usse;
/* -e idx=xor,... (bring-up): bits flipped in end-of-tile program words after it is built */
static uint32_t eot_xor[8][2];
static int eot_nxor;
/* -h words (bring-up, SGX530): instructions run before the limm end-of-tile program (with -P) */
static uint32_t eot_pre[16];
static uint32_t eot_npre;
static struct buf objb;
/* -F val (bring-up): tile (0,0) of the clear's destination starts as val */
static int prefill_set;
static uint32_t prefill;
static struct buf hpb;
static struct sgxtex_core core_cfg;
/* -D (bring-up): list the destination's nonzero words after the check */
static int dump_nonzero;
/* -B (bring-up): bytes of general heap before the background block, which moves 3D_REQ_BASE */
static uint32_t bg_pad;
/* -w (bring-up): the clear's destination is w x w (at most 64) */
static uint32_t clear_w = 64;
/* -Z (bring-up): the pixel-event program at the start of the PDS pixel heap (PDS_EXEC_BASE + 0) */
static int event_at_0;
static struct buf evb;

/* phas.i #0, #0 [wait=7]; limm o0, #CLEAR_COLOR [end] */
static uint32_t CLEAR_COLOR = 0xff00ff00u;
static uint32_t clear_shader[4096] = { 0x00000000, 0xfa440700, 0x0000ff00, 0xfc27f181 };
static uint32_t clear_words = 4;
static int clear_user;	/* -S or -K given: the clear shader as given, on any core */
/* a clear shader past its slot (to 0x200) gets a code object of its own */
static struct buf clear_bo;
/* -P i=v (bring-up): PBE word i (0-3, 4 the sideband) is v in the end-of-tile program */
/* -X (bring-up): the end-of-tile program as up to 32 hex words, low word first */
static uint32_t eot_words[32], eot_n;
/* -s words (bring-up): the emit task's shader, at 0xe0 of the static code; ds0[2] runs it */
static uint32_t eor_words[8], eor_n;
/* -t (bring-up): DOUTU word 0 b24-31 of the end-of-tile task (and the clear's), raw */
/*
 * -Q (bring-up): the end-of-tile program also puts the address of a block
 * holding the PBE words and the sideband in o0 (an SGX530 task hands some
 * units a pointer in o0: docs/porting/cores/sgx530.md).
 */
static int pbe_ptr;
/*
 * -V w1 (bring-up): the pixel-event program is one DOUTU of the end-of-tile
 * task with this word 1, then HALT, instead of tools/gen's tile-field program.
 */
static int event_simple;
static uint32_t event_w1;
static struct buf pbeblk;
/* SGX530: each blit's PBE words, DMA'd into its end-of-tile task (one 32-byte slot per program) */
static struct buf pbeb;
static int eot_dma;
static uint32_t pbe_va;
/* -W w2, -O bits (bring-up): the clear's DOUTU word 2, and bits ORed into its word 0 */
static uint32_t clear_w2, clear_w0_or, clear_w1 = 4;
/* -A off (bring-up): an inline clear shader at this offset in the code object (default 0x140) */
static uint32_t clear_off = 0x140;
/* -a off (bring-up): a clear shader in its own code object starts this far into it */
static uint32_t clear_bo_off;
static int temps_set;
/* -i n (bring-up): the pixel-event program's task words get b24-31 = n, the clear's untouched */
static int ev_temps_set;
/* -l i=v (bring-up): pixel-event program word i (data rows first) set to v */
static int ev_poke_n;
static uint32_t ev_poke[16][2];
static uint32_t ev_temps;
static uint32_t temps_field;
static int pbe_set[5];
static uint32_t pbe_val[5];
/* -d i=v (bring-up, the SGX530's DMA'd PBE words): DMA word i (4: the pitch), 5: the sideband */
static int dma_set[6];
static uint32_t dma_val[6];
/* -K (bring-up): the clear writes 0x12345678 instead, to tell its pixels from other writes */
static const uint32_t clear_shader_k[4] = { 0x00000000, 0xfa440700, 0x00145678, 0xfc244111 };

/* A PDS program built in 2-dword rows, into client memory in the core's layout. */
static uint32_t put_pds(struct buf *b, uint32_t va, const uint32_t *w, uint32_t rows, uint32_t code)
{
	uint32_t t[64];
	uint32_t out = sgxtex_pds_layout(t, w, rows, code);

	put(b, va, t, out * 4 + code);
	return out;
}

/*
 * Each blit's end-of-tile program goes to the next 128 bytes of the code
 * object: once mapped, a code object only takes uploads past its end.
 */
static void eot_place(void)
{
	uint32_t ev[SGXTEX_EVENT_WORDS];

	if (eot_next + 0x80 > usse.size)
		die("out of code space", ENOSPC);
	X.eot_use = usse.va + eot_next;
	pbe_va = pbeb.va + eot_next / 0x80 * 32;
	eot_next += 0x80;
	if (eot_dma)
		sgxtex_xctx_pixel_event_dma(ev, X.eot_use, emit, pbe_va);
	else
		sgxtex_xctx_pixel_event(ev, X.eot_use, emit);
	if (eor_n)
		ev[4] = sgxtex_doutu(usse.va + 0xe0, 4);
	if (eot_one_tile)
		ev[14] |= 0x08000000;	/* the tile word's base: b27, the end of render */
	for (int i = 0; i < ev_poke_n; i++)
		ev[ev_poke[i][0]] = ev_poke[i][1];
	if (event_simple) {
		/* DOUTU ds0[0..1] (ds1[0] word 2), HALT, after the 4 data rows the command names */
		memset(ev, 0, sizeof(ev));
		ev[0] = sgxtex_doutu(X.eot_use, 4);
		ev[1] = event_w1;
		ev[4 * SGXTEX_EVENT_ROWS] = 0x07000305;
		ev[4 * SGXTEX_EVENT_ROWS + 1] = 0xaf000000;
		put_pds(event_at_0 ? &evb : &pdsc, X.pds_event, ev, SGXTEX_EVENT_ROWS, 2);
		return;
	}
	if (temps_set || ev_temps_set) {
		uint32_t tf = ev_temps_set ? ev_temps : temps_field;

		/* ds0[0] and ds1[0]: the end-of-tile task's word 0 (sgxtex_xctx_pixel_event) */
		ev[0] = (ev[0] & 0x00ffffff) | tf << 24;
		ev[2] = (ev[2] & 0x00ffffff) | tf << 24;
	}
	put_pds(event_at_0 ? &evb : &pdsc, X.pds_event, ev, SGXTEX_EVENT_ROWS,
		SGXTEX_EVENT_WORDS - 4 * SGXTEX_EVENT_ROWS);
}

static void programs(void)
{
	uint32_t sec[SGXTEX_SECONDARY_WORDS], nop;

	usse = bo(DRM_POWERVR_SGX_HEAP_USSE_PIXEL, 0x20000);
	if (code_page_off)
		code_page_place();
	if (bg_pad)
		bo(DRM_POWERVR_SGX_HEAP_GENERAL, bg_pad);
	if (host_pb)		/* before the background block: with -B, at its 1 MiB base */
		hpb = bo(DRM_POWERVR_SGX_HEAP_GENERAL, 0x3000);
	bgb = bo(DRM_POWERVR_SGX_HEAP_GENERAL, 0x4800);
	pdsc = bo(DRM_POWERVR_SGX_HEAP_PDS_PIXEL, 0x1800);
	pdsp = bo(DRM_POWERVR_SGX_HEAP_PDS_PIXEL, 0x400);
	X.bg = bgb.va;
	X.pds_secondary = pdsc.va;
	X.pds_event = pdsc.va + 0x40;	/* past an 8-word core's secondary */
	if (event_at_0) {
		uint64_t next = heap_next[DRM_POWERVR_SGX_HEAP_PDS_PIXEL];

		heap_next[DRM_POWERVR_SGX_HEAP_PDS_PIXEL] = heap_base[DRM_POWERVR_SGX_HEAP_PDS_PIXEL];
		evb = bo(DRM_POWERVR_SGX_HEAP_PDS_PIXEL, 0x1000);
		heap_next[DRM_POWERVR_SGX_HEAP_PDS_PIXEL] = next;
		X.pds_event = evb.va;
	}
	X.pds_primary = pdsp.va;
	emit = usse.va + 0x80;
	nop = usse.va + 0xc0;
	X.copy_use = usse.va + 0x100;
	clear_use = usse.va + clear_off;
	put(&usse, emit, sgxtex_emit_shader, 6);
	if (eot_nop > 1)
		put(&usse, emit, (const uint32_t[6]){ 0, 0xfa440700, 0, 0xf8040140 }, 6);
	/* the SGX535's ptoff task, `ptoff [end]`, in the unused emit slot */
	if (pe_tile535 || core_cfg.sgx530)
		put(&usse, emit, (const uint32_t[2]){ 0, 0xf8348000 }, 2);
	put(&usse, nop, sgxtex_nop_shader, 4);
	if (eor_n)
		put(&usse, usse.va + 0xe0, eor_words, eor_n);
	if (obj_words && obj_in_usse) {	/* below 0x200: uploaded with the static programs */
		obj_use = usse.va + obj_in_usse;
		put(&usse, obj_use, obj_shader, obj_words);
	} else if (obj_words) {
		objb = bo(DRM_POWERVR_SGX_HEAP_USSE_PIXEL, 0x200);
		obj_use = objb.va;
		put(&objb, obj_use, obj_shader, obj_words);
		upload(&objb, obj_use, obj_words * 4);
	}
	if (core_cfg.sgx530)
		put(&usse, X.copy_use, sgxtex_copy_shader_530, 2);
	else
		put(&usse, X.copy_use, sgxtex_copy_shader, 4);
	if (clear_words * 4 > 0x200 - clear_off) {
		clear_bo = bo(DRM_POWERVR_SGX_HEAP_USSE_PIXEL, clear_bo_off + clear_words * 4);
		clear_use = clear_bo.va + clear_bo_off;
		put(&clear_bo, clear_use, clear_shader, clear_words);
		upload(&clear_bo, clear_use, clear_words * 4);
	} else {
		put(&usse, clear_use, clear_shader, clear_words);
	}
	upload(&usse, usse.va, 0x200);
	eot_next = eot_first;
	sgxtex_xctx_secondary(sec, nop);
	put_pds(&pdsc, X.pds_secondary, sec, 1, 2);
}

/*
 * One blit, or with clr the clear (the background pixel program runs the clear
 * shader): sgxtex's words into client memory, the rest as the transfer command.
 */
static int submit(const struct sgxtex_surface *src, const struct sgxtex_surface *dst, int filter, int clr)
{
	struct sgxtex_blit b;
	struct drm_powervr_sgx_cmd_transfer t = { .head.size = sizeof(t) };
	struct drm_powervr_sgx_ext_sgx530_transfer ht = {
		.base.name = DRM_POWERVR_SGX_EXT_SGX530_TRANSFER,
		.flags = DRM_POWERVR_SGX_EXT_SGX530_TRANSFER_HOST_TILED,
	};
	struct drm_powervr_sgx_sync_op op = {
		.handle = syncobj,
		.flags = DRM_POWERVR_SGX_SYNC_OP_FLAG_SIGNAL |
			 DRM_POWERVR_SGX_SYNC_OP_FLAG_HANDLE_TYPE_SYNCOBJ,
	};
	struct drm_powervr_sgx_job j = {
		.type = DRM_POWERVR_SGX_JOB_TYPE_TRANSFER, .context_handle = ctx,
		.flags = dst->layout == SGXTEX_LAYOUT_TWIDDLED ? DRM_POWERVR_SGX_SUBMIT_JOB_TRANSFER_DST_TWIDDLED : 0,
		.cmd = (uintptr_t)&t,
		.sync_ops = DRM_POWERVR_SGX_OBJ_ARRAY(1, &op),
	};
	struct drm_powervr_sgx_ioctl_submit_jobs_args a = { .jobs = DRM_POWERVR_SGX_OBJ_ARRAY(1, &j) };
	struct drm_syncobj_wait w = {
		.handles = (uintptr_t)&syncobj, .count_handles = 1, .timeout_nsec = INT64_MAX,
	};
	struct drm_syncobj_array r = { .handles = (uintptr_t)&syncobj, .count_handles = 1 };
	struct timespec now;
	int e;

	eot_one_tile = core_cfg.pbe_words_545 &&
		       ((dst->w <= 16 && dst->h <= 16) ||
			(tile_range[0] >= 0 && tile_range[0] == tile_range[2] &&
			 tile_range[1] == tile_range[3]));
	eot_place();
	sgxtex_blit_build(&b, &X, src, dst, filter);
	if (clr) {
		sgxtex_clear_pixel_program(b.pds, clear_use);
		b.pds[0] |= clear_w0_or;
		b.pds[1] = clear_w1;	/* ds0[1], DOUTU word 1 */
		b.pds[2] = clear_w2;	/* ds1[0], DOUTU word 2 */
		if (temps_set)
			b.pds[0] = (b.pds[0] & 0x00ffffff) | temps_field << 24;
	}
	if (tex_douti_set && !clr)
		b.pds[3] = tex_douti;
	if (!clr)
		b.pds[0] |= cpds_w0_or;
	for (int i = 0; i < cpds_npoke && !clr; i++)
		b.pds[cpds_poke[i][0]] = cpds_poke[i][1];
	put_pds(&pdsp, X.pds_primary, b.pds, 3, 4);
	if (obj_words) {
		uint32_t op[SGXTEX_BLIT_PDS_WORDS];

		sgxtex_clear_pixel_program(op, obj_use);
		if (obj_dummy_tex && !clr) {
			memcpy(op, b.pds, sizeof(op));
			op[0] = sgxtex_doutu(obj_use, 0) | 1u << 20;
		}
		if (obj_iter_set) {	/* DOUTU; DOUTI ds1[1] (with ds0[2], ds0[3] zero); HALT */
			op[0] |= obj_w0_or;
			op[3] = obj_iter;
			op[12 + !obj_iter_first] = 0x070418a2;
			op[12 + obj_iter_first] = 0x07000305;
			op[14] = 0xaf000000;
		}
		put_pds(&pdsp, X.pds_primary + 0x200, op, 3, 4);
	}
	/* -J offsets from 0x3000: the background block (right after the PB with -H) */
	for (int i = 0; i < hpb_npoke; i++)
		if (hpb_poke[i][0] >= 0x3000 && hpb_poke[i][0] < 0x3000 + 4 * SGXTEX_BLIT_BG_WORDS)
			b.bg[(hpb_poke[i][0] - 0x3000) / 4] = hpb_poke[i][1];
	put(&bgb, X.bg, b.bg, SGXTEX_BLIT_BG_WORDS);
	if (host_pb) {
		/* at 3D_REQ_BASE, as the stock frame's PB: object page 0, control streams page 1,
		 * region array 0x2000 and region headers 0x2640 */
		static uint32_t w[0x3000 / 4];
		uint32_t base = X.bg & 0xfff00000u, *o = w + 3 + 3 * hpb_tsp;
		static const uint32_t isp[] = {
			0x01d00200, 0x000000f0, 0x46124612, 0x00000040, 0x40000000,
			0x41004000, 0x3f000000, 0x40004100, 0x3f000000, 0x40004000, 0x3f000000,
		};

		memset(w, 0, sizeof(w));
		w[0] = b.bg[0];			/* PDS: the clear's secondary, control, primary */
		w[1] = b.bg[1];
		w[2] = b.bg[2] + (obj_words ? 0x200 >> 4 : 0);	/* -o: the object's own program */
		for (uint32_t i = 0; i < 3; i++) {	/* per vertex: 1.0, the color, then zeros */
			w[3 + i * hpb_tsp] = 0x3f800000;
			if (hpb_tsp > 1)
				w[4 + i * hpb_tsp] = 0xff00ff00;
		}
		memcpy(o, isp, sizeof(isp));
		o[3] |= hpb_tsp;		/* the vertex format: TSP words per vertex */
		w[0x1000 / 4] = 0x44a8ffff;		/* tile 0's stream: one object, at its ISP word A */
		w[0x1000 / 4 + 1] = o - w;
		w[0x1000 / 4 + 2] = 0xc0000000;
		w[0x2000 / 4] = 0x90000000 | hpb_ra_low;	/* region array: tile 0, the last */
		w[0x2640 / 4] = 0x90000000;		/* region header: tile (0,0), the last */
		w[0x2640 / 4 + 1] = 0x1000;		/* its stream */
		if (hpb_all_tiles) {	/* the stock frame's layout: headers row by row at 8-pixel positions */
			uint32_t tw = 1u << core_cfg.tile_w_log2, nx = 64 / tw, ny = 64 / 16;

			for (uint32_t t = 0; t < nx * ny; t++) {
				uint32_t *st = w + (0x1000 + 0x40 * t) / 4, *h = w + 0x2640 / 4 + 3 * t;

				st[0] = 0x44a8ffff;
				st[1] = o - w;
				st[2] = 0xc0000000;
				h[0] = (t % nx) * tw / 8 << 16 | (t / nx) * 16 / 8;
				h[1] = 0x1000 + 0x40 * t;
				h[2] = 0;
			}
			w[0x2640 / 4 + 3 * (nx * ny - 1)] |= 0x90000000;
		}
		for (int i = 0; i < hpb_npoke; i++)
			if (hpb_poke[i][0] < sizeof(w))
				w[hpb_poke[i][0] / 4] = hpb_poke[i][1];
		put(&hpb, hpb.va, w, 0x3000 / 4);
		printf("host PB at 0x%08x (3D base 0x%08x): region array +0x2000, region header +0x2640; PDS %08x %08x %08x\n",
		       hpb.va, base, b.bg[0], b.bg[1], b.bg[2]);
		if (obj_words)
			printf("object's own pixel program: PDS word 2 %08x, shader at 0x%08x\n", w[2], obj_use);
	}
	if (verbose)
		printf("background block at 0x%08x; shaders at 0x%08x (end of tile 0x%08x), PDS event at 0x%08x\n",
		       X.bg, usse.va, X.eot_use, X.pds_event);
	if (pbe_set[0] | pbe_set[1] | pbe_set[2] | pbe_set[3] | pbe_set[4]) {
		struct sgxpbe p;
		int tw = dst->layout == SGXTEX_LAYOUT_TWIDDLED;

		sgxpbe_words(&p, dst->w, dst->h, tw ? dst->w : dst->pitch, dst->addr, dst->pbefmt, tw, 0);
		for (int i = 0; i < 4; i++)
			if (pbe_set[i])
				p.w[i] = pbe_val[i];
		if (pbe_set[4])
			p.side = pbe_val[4];
		if (verbose)
			printf("PBE %08x %08x %08x %08x side %08x\n", p.w[0], p.w[1], p.w[2], p.w[3], p.side);
		sgxpbe_eot_program(b.eot, &p);
		for (int i = 0; i < eot_nxor; i++)
			b.eot[eot_xor[i][0]] ^= eot_xor[i][1];
		if (eot_npre) {
			memcpy(eot_words, eot_pre, eot_npre * 4);
			memcpy(eot_words + eot_npre, b.eot, SGXPBE_EOT_WORDS * 4);
			eot_n = eot_npre + SGXPBE_EOT_WORDS;
		}
	}
	if (pbe_ptr) {
		struct sgxpbe p;
		int tw = dst->layout == SGXTEX_LAYOUT_TWIDDLED;
		uint32_t blk[8] = {}, v = pbeblk.va;

		sgxpbe_words(&p, dst->w, dst->h, tw ? dst->w : dst->pitch, dst->addr, dst->pbefmt, tw, 0);
		memcpy(blk, p.w, sizeof(p.w));
		blk[4] = p.side;
		put(&pbeblk, pbeblk.va, blk, 8);
		/* phas, limm o0, #block (bank 1 in word 1 b0-1), then the rest of the program */
		eot_n = SGXPBE_EOT_WORDS + 2;
		memcpy(eot_words, b.eot, 2 * 4);
		eot_words[2] = v & 0x1fffff;
		eot_words[3] = 0xfca00000 | (v >> 21 & 0x1f) << 4 | (v >> 26) << 12 | 1;
		memcpy(eot_words + 4, b.eot + 2, (SGXPBE_EOT_WORDS - 2) * 4);
	}
	if (eot_dma) {
		uint32_t w[SGXPBE_DMA_WORDS];

		sgxpbe_dma_words(w, &b.pbe);
		for (int i = 0; i < 5; i++)
			if (dma_set[i])
				w[i] = dma_val[i];
		if (dma_set[5])
			b.pbe.side = dma_val[5];
		put(&pbeb, pbe_va, w, SGXPBE_DMA_WORDS);
		if (verbose)
			print_words("PBE DMA words", w, SGXPBE_DMA_WORDS);
		sgxpbe_eot_program_dma(b.eot, &b.pbe);
		for (int i = 0; i < eot_nxor; i++)
			b.eot[eot_xor[i][0]] ^= eot_xor[i][1];
	}
	if (eot_nop) {
		memset(b.eot, 0, sizeof(b.eot));
		memcpy(b.eot, sgxtex_nop_shader, sizeof(sgxtex_nop_shader));
	}
	if (eot_n) {
		put(&usse, X.eot_use, eot_words, eot_n);
		upload(&usse, X.eot_use, eot_n * 4);
	} else {
		put(&usse, X.eot_use, b.eot, SGXPBE_EOT_WORDS);
		upload(&usse, X.eot_use, SGXPBE_EOT_WORDS * 4);
	}
	if (verbose)
		print_words("end of tile", eot_n ? eot_words : b.eot, eot_n ? eot_n : SGXPBE_EOT_WORDS);
	__sync_synchronize();

	/* The transfer command (uAPI revision 3): what the kernel turns into the firmware's */
	t.bg_block_addr = X.bg;
	t.pixel_event_pds_addr = b.cmd[9];
	t.pixel_event_pds_rows = b.cmd[10];
	t.first_tile_x = b.cmd[12] >> 16;
	t.first_tile_y = b.cmd[12] & 0xffff;
	t.last_tile_x = b.cmd[13] >> 16;
	t.last_tile_y = b.cmd[13] & 0xffff;
	if (tile_range[0] >= 0) {
		t.first_tile_x = tile_range[0];
		t.first_tile_y = tile_range[1];
		t.last_tile_x = tile_range[2];
		t.last_tile_y = tile_range[3];
	}
	t.bg_depth_f32 = b.cmd[2];
	if (host_pb) {		/* render type 0 over the host PB's region headers */
		ht.region_headers_addr = hpb.va + 0x2640;
		t.head.extensions = (uintptr_t)&ht;
	}

	xioctl(DRM_IOCTL_SYNCOBJ_RESET, &r);
	if ((e = xioctl(DRM_IOCTL_POWERVR_SGX_SUBMIT_JOBS, &a)))
		die("SUBMIT_JOBS", e);
	clock_gettime(CLOCK_MONOTONIC, &now);
	w.timeout_nsec = now.tv_sec * 1000000000ll + now.tv_nsec + 2000000000ll;
	return xioctl(DRM_IOCTL_SYNCOBJ_WAIT, &w);
}

/* -Y (bring-up): the clear, or each copy, as one job per tile, each waited for */
static int per_tile_jobs;

static int blit(const struct sgxtex_surface *src, const struct sgxtex_surface *dst, int filter)
{
	int e = 0;

	if (!per_tile_jobs)
		return submit(src, dst, filter, 0);
	for (int y = 0; y < (int)(dst->h + 15) / 16; y++)
		for (int x = 0; x < (int)(dst->w + 15) / 16; x++) {
			tile_range[0] = tile_range[2] = x;
			tile_range[1] = tile_range[3] = y;
			e |= submit(src, dst, filter, 0);
		}
	tile_range[0] = -1;
	return e;
}

static int clear(const struct sgxtex_surface *dst)
{
	int e = 0;

	if (!per_tile_jobs)
		return submit(dst, dst, SGXTEX_FILTER_NEAREST, 1);
	for (int y = 0; y < (int)(dst->h + 15) / 16; y++)
		for (int x = 0; x < (int)(dst->w + 15) / 16; x++) {
			tile_range[0] = tile_range[2] = x;
			tile_range[1] = tile_range[3] = y;
			e |= submit(dst, dst, SGXTEX_FILTER_NEAREST, 1);
		}
	tile_range[0] = -1;
	return e;
}

static uint32_t pattern(uint32_t x, uint32_t y)
{
	return 0xff000000 | (x * 4) << 16 | (y * 4) << 8 | ((x ^ y) * 4 & 0xff);
}

/* Bytes of a strided/linear BGRA8888 surface that differ from want(). */
static int check(const char *name, int e, const struct buf *b, uint32_t w, uint32_t h, uint32_t pitch,
		 uint32_t (*want)(uint32_t, uint32_t))
{
	const uint32_t *p = (const uint32_t *)b->cpu;
	int bad = 0;

	for (uint32_t y = 0; y < h; y++)
		for (uint32_t x = 0; x < w; x++)
			if (p[y * pitch + x] != want(x, y)) {
				if (verbose && bad < 4)
					printf("  %s (%u,%u) %08x want %08x\n", name, x, y, p[y * pitch + x],
					       want(x, y));
				bad++;
			}
	printf("%-5s %s, %u/%u pixels right\n", name, e ? "TIMED OUT" : "done", w * h - bad, w * h);
	if (dump_nonzero) {
		uint32_t n = 0, x0 = ~0u, y0 = ~0u, x1 = 0, y1 = 0;

		for (uint32_t i = 0; i < h * pitch; i++) {
			if (!p[i])
				continue;
			if (n++ < 4096)	/* a whole 64x64 target */
				printf("  nz %5u (%u,%u) %08x\n", i, i % pitch, i / pitch, p[i]);
			x0 = i % pitch < x0 ? i % pitch : x0;
			x1 = i % pitch > x1 ? i % pitch : x1;
			y0 = i / pitch < y0 ? i / pitch : y0;
			y1 = i / pitch > y1 ? i / pitch : y1;
		}
		printf("  %u nonzero words, box (%u,%u)-(%u,%u), last word %08x\n", n, x0, y0, x1, y1,
		       p[h * pitch - 1]);
	}
	return e || bad;
}

/* LINEAR at half size: (((a+b+1)>>1) + ((c+d+1)>>1) + 1) >> 1 per channel (TEX.md 10). */
static uint32_t box(uint32_t x, uint32_t y)
{
	uint32_t a = pattern(2 * x, 2 * y), b = pattern(2 * x + 1, 2 * y);
	uint32_t c = pattern(2 * x, 2 * y + 1), d = pattern(2 * x + 1, 2 * y + 1), v = 0;

	for (int s = 0; s < 32; s += 8) {
		uint32_t ab = (((a >> s) & 0xff) + ((b >> s) & 0xff) + 1) >> 1;
		uint32_t cd = (((c >> s) & 0xff) + ((d >> s) & 0xff) + 1) >> 1;

		v |= ((ab + cd + 1) >> 1) << s;
	}
	return v;
}

static uint32_t clear_color(uint32_t x, uint32_t y)
{
	(void)x, (void)y;
	return CLEAR_COLOR;
}

/*
 * The core's words for sgxtex: an SGX530 (core id 0x0112) has 8-word PDS data,
 * 16-pixel-wide tiles, and the DOUTU form and code window DEV_QUERY reports.
 * An SGX535 (0x0113): 8-word PDS data, 16-wide tiles, the SGX530's transfer with
 * the SGX545's PBE word form. An SGX531 (0x0116): the SGX545's 2-dword PDS
 * data, 16-wide tiles and the SGX530's transfer.
 */
static void set_core(const struct drm_powervr_sgx_heap *use)
{
	struct drm_powervr_sgx_dev_query_gpu_info gi = {};
	struct drm_powervr_sgx_dev_query_limits lim = {};
	struct drm_powervr_sgx_ioctl_dev_query_args q = {
		.type = DRM_POWERVR_SGX_DEV_QUERY_GPU_INFO_GET, .size = sizeof(gi), .pointer = (uintptr_t)&gi,
	};
	struct sgxtex_core c = {
		.pds_base = (uint32_t)heap_base[DRM_POWERVR_SGX_HEAP_PDS_PIXEL],
		.use_base = (uint32_t)heap_base[DRM_POWERVR_SGX_HEAP_USSE_PIXEL],
		.use_window_log2 = use->usse_window_log2, .tile_w_log2 = 5,
	};
	int e;

	if ((e = xioctl(DRM_IOCTL_POWERVR_SGX_DEV_QUERY, &q)))
		die("DEV_QUERY gpu info", e);
	q = (struct drm_powervr_sgx_ioctl_dev_query_args){
		.type = DRM_POWERVR_SGX_DEV_QUERY_LIMITS_GET, .size = sizeof(lim), .pointer = (uintptr_t)&lim,
	};
	if ((e = xioctl(DRM_IOCTL_POWERVR_SGX_DEV_QUERY, &q)))
		die("DEV_QUERY limits", e);
	c.doutu_offset_bytes = !!(lim.caps & DRM_POWERVR_SGX_CAP_DOUTU_OFFSET_BYTES);
	if (gi.core_id >> 16 == 0x0112) {
		c.pds_8word = 1;
		c.tile_w_log2 = 4;
		c.sgx530 = 1;
	}
	/*
	 * An SGX535 (0x0113), as a CE4100 measured: 8-word PDS data, 16-pixel tiles,
	 * the SGX530's transfer with the PBE words in the SGX545's form.
	 */
	if (gi.core_id >> 16 == 0x0113) {
		c.pds_8word = 1;
		c.tile_w_log2 = 4;
		c.sgx530 = 1;
		c.pbe_words_545 = 1;
	}
	/* An SGX531 (0x0116): the SGX530's transfer, the SGX545's 2-dword PDS data */
	if (gi.core_id >> 16 == 0x0116) {
		c.tile_w_log2 = 4;
		c.sgx530 = 1;
	}
	if (doutu_bytes)
		c.doutu_offset_bytes = 1;
	if (as_sgx530) {
		c.pds_8word = 1;
		c.tile_w_log2 = 4;
		c.sgx530 = 1;
	}
	if (tile_w_log2_set)
		c.tile_w_log2 = tile_w_log2_set;
	c.pe_tile535 = pe_tile535;
	memcpy(c.pe_tile, pe_tile, sizeof(pe_tile));
	c.pe_ptoff_mask = ptoff_mask;
	c.pe_ptoff_eot = ptoff_eot;
	c.pe_eot_w0_or = eot_w0_or;
	if (verbose)
		printf("core id 0x%08x: PDS %s, code window 2^%u, DOUTU offset in %s, tiles %u wide\n",
		       gi.core_id, c.pds_8word ? "8-word" : "2-dword", c.use_window_log2,
		       c.doutu_offset_bytes ? "bytes" : "instructions", 1u << c.tile_w_log2);
	core_cfg = c;
	sgxtex_set_core(&c);
}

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

int main(int argc, char **argv)
{
	struct drm_powervr_sgx_heap h[DRM_POWERVR_SGX_HEAP_COUNT];
	struct drm_powervr_sgx_dev_query_heap_info info = {
		.heaps = { .stride = sizeof(h[0]), .count = DRM_POWERVR_SGX_HEAP_COUNT, .array = (uintptr_t)h },
	};
	struct drm_powervr_sgx_ioctl_dev_query_args q = {
		.type = DRM_POWERVR_SGX_DEV_QUERY_HEAP_INFO_GET, .size = sizeof(info), .pointer = (uintptr_t)&info,
	};
	struct drm_powervr_sgx_ioctl_create_vm_context_args cv = {};
	struct drm_powervr_sgx_ioctl_create_context_args cc = { .type = DRM_POWERVR_SGX_CTX_TYPE_TRANSFER };
	struct drm_syncobj_create sc = {};
	struct buf src, sb, tw, lin, mip;
	struct sgxtex_surface s_src = { 0, 64, 64, 64, SGXTEX_LAYOUT_STRIDED, SGXTEX_FMT_BGRA8888,
					SGXPBE_FMT_BGRA8888 };
	struct sgxtex_surface s_copy = s_src, s_tw = s_src, s_lin = s_src, s_mip = s_src, s_clr;
	unsigned rounds = 1;
	int opt, e, bad = 0, two = 0, clear_only = 0, copy_only = 0;
	uint32_t pad = 0;

	static const char *opts =
		"vn:T23fN:m:d:l:s:cCp:EB:w:ZKS:P:X:t:QV:W:O:A:a:1:Gb:Dg:R:k:M:jYU:HI:J:F:o:Ly:q:x:zu:e:h:i:r:4:5:";

	while ((opt = getopt(argc, argv, opts)) != -1) {
		switch (opt) {
		case 'v': verbose = 1; break;
		case 'T': src_heap = DRM_POWERVR_SGX_HEAP_TEXTURE; break;
		case 'n': rounds = (unsigned)strtoul(optarg, NULL, 0); break;
		case '2': two = 1; break;
		case 'c': clear_only = 1; break;
		case 'C': copy_only = 1; break;
		case 'E': eot_nop++; break;
		case 'Z': event_at_0 = 1; break;
		case 'S': /* (bring-up) the clear shader as hex words, low word first, or @file of them (whitespace-separated) */
			clear_words = 0;
			clear_user = 1;
			if (*optarg == '@') {
				FILE *f = fopen(optarg + 1, "r");
				unsigned int v;

				if (!f)
					die("clear shader file", -errno);
				while (clear_words < 4096 && fscanf(f, " %x", &v) == 1)
					clear_shader[clear_words++] = v;
				fclose(f);
				break;
			}
			for (char *t = strtok(optarg, ","); t && clear_words < 16; t = strtok(NULL, ","))
				clear_shader[clear_words++] = (uint32_t)strtoul(t, NULL, 16);
			break;
		case 'a': clear_bo_off = (uint32_t)strtoul(optarg, NULL, 0) & 0xff8; break;
		case 'A': clear_off = (uint32_t)strtoul(optarg, NULL, 0) & 0x1f8; break;
		case '1': clear_w1 = (uint32_t)strtoul(optarg, NULL, 0); break;
		case 'W': clear_w2 = (uint32_t)strtoul(optarg, NULL, 0); break;
		case 'O': clear_w0_or = (uint32_t)strtoul(optarg, NULL, 0); break;
		case 'V':
			event_simple = 1;
			event_w1 = (uint32_t)strtoul(optarg, NULL, 0);
			break;
		case 'Q': pbe_ptr = 1; break;
		case 'G': pe_tile535 = 1; break;
		case '3': as_sgx530 = 1; break;
		case 'f': doutu_bytes = 1; break;
		case 'N': code_page_off = (uint32_t)strtoul(optarg, NULL, 0) & ~0xfffu; break;
		case 'm':
			code_page_words = 0;
			if (*optarg == '@') {
				FILE *f = fopen(optarg + 1, "r");
				unsigned int v;

				if (!f)
					die("code page file", -errno);
				while (code_page_words < 1024 && fscanf(f, " %x", &v) == 1)
					code_page[code_page_words++] = v;
				fclose(f);
				break;
			}
			for (char *t = strtok(optarg, ","); t && code_page_words < 64; t = strtok(NULL, ","))
				code_page[code_page_words++] = (uint32_t)strtoul(t, NULL, 16);
			break;
		case 'b': tile_w_log2_set = (unsigned int)strtoul(optarg, NULL, 0) & 7; break;
		case 'L': hpb_all_tiles = 1; break;
		case 'z': obj_dummy_tex = 1; break;
		case 'h':
			eot_npre = 0;
			for (char *t = strtok(optarg, ","); t && eot_npre < 16;
			     t = strtok(NULL, ","))
				eot_pre[eot_npre++] = strtoul(t, NULL, 16);
			eot_npre &= ~1u;	/* whole instructions */
			break;
		case 'e':
			for (char *t = strtok(optarg, ","); t && eot_nxor < 8; t = strtok(NULL, ",")) {
				char *eq = strchr(t, '=');

				if (!eq || strtoul(t, NULL, 0) >= SGXPBE_EOT_WORDS)
					continue;
				eot_xor[eot_nxor][0] = strtoul(t, NULL, 0);
				eot_xor[eot_nxor++][1] = strtoul(eq + 1, NULL, 0);
			}
			break;
		case 'u': obj_in_usse = strtoul(optarg, NULL, 0); break;
		case 'x': tex_douti = strtoul(optarg, NULL, 0); tex_douti_set = 1; break;
		case 'q': hpb_tsp = strtoul(optarg, NULL, 0); break;
		case 'y': {
			char *e;

			obj_iter = strtoul(optarg, &e, 0);
			obj_iter_set = 1;
			if (*e == ':')
				obj_w0_or = strtoul(e + 1, &e, 0);
			if (*e == ':')
				obj_iter_first = !!strtoul(e + 1, &e, 0);
			break;
		}
		case 'o':
			obj_words = 0;
			for (char *t = strtok(optarg, ","); t && obj_words < 64; t = strtok(NULL, ","))
				obj_shader[obj_words++] = strtoul(t, NULL, 16);
			break;
		case 'D': dump_nonzero = 1; break;
		case 'j': ptoff_eot = 1; break;
		case 'Y': per_tile_jobs = 1; break;
		case 'U': eot_w0_or = strtoul(optarg, NULL, 0); break;
		case 'H': host_pb = 1; break;
		case 'F': prefill_set = 1; prefill = strtoul(optarg, NULL, 0); break;
		case 'I': hpb_ra_low = strtoul(optarg, NULL, 0); break;
		case 'J':
			for (char *t = strtok(optarg, ","); t && hpb_npoke < 128; t = strtok(NULL, ",")) {
				char *eq = strchr(t, '=');

				if (!eq)
					continue;
				hpb_poke[hpb_npoke][0] = strtoul(t, NULL, 0);
				hpb_poke[hpb_npoke++][1] = strtoul(eq + 1, NULL, 0);
			}
			break;
		case 'k': ptoff_mask = strtoul(optarg, NULL, 0); break;
		case 'M':
			sscanf(optarg, "%i,%i,%i,%i,%i", (int *)&pe_words[0], (int *)&pe_words[1], (int *)&pe_words[2],
			       (int *)&pe_words[3], (int *)&pe_words[4]);
			pe_dma_on = 1;
			break;
		case 'R':
			sscanf(optarg, "%d,%d,%d,%d", &tile_range[0], &tile_range[1], &tile_range[2], &tile_range[3]);
			break;
		case '5': cpds_w0_or = (uint32_t)strtoul(optarg, NULL, 0); break;
		case '4': {
			unsigned int i = (unsigned int)strtoul(optarg, &optarg, 0);

			if (i < 16 && *optarg == '=' && cpds_npoke < 16) {
				cpds_poke[cpds_npoke][0] = i;
				cpds_poke[cpds_npoke++][1] = (uint32_t)strtoul(optarg + 1, NULL, 0);
			}
			break;
		}
		case 'r': eot_first = (uint32_t)strtoul(optarg, NULL, 0) & 0x1ff80; break;
		case 'g':
			sscanf(optarg, "%i,%i,%i,%i,%i", (int *)&pe_tile[0], (int *)&pe_tile[1], (int *)&pe_tile[2],
			       (int *)&pe_tile[3], (int *)&pe_tile[4]);
			break;
		case 'i':
			ev_temps = strtoul(optarg, NULL, 0) & 0xff;
			ev_temps_set = 1;
			break;
		case 't':
			temps_set = 1;
			temps_field = (uint32_t)strtoul(optarg, NULL, 0) & 0xff;
			break;
		case 's':
			eor_n = 0;
			for (char *t = strtok(optarg, ","); t && eor_n < 8; t = strtok(NULL, ","))
				eor_words[eor_n++] = (uint32_t)strtoul(t, NULL, 16);
			break;
		case 'X': /* -T is taken by the texture heap */
			eot_n = 0;
			for (char *t = strtok(optarg, ","); t && eot_n < 32; t = strtok(NULL, ","))
				eot_words[eot_n++] = (uint32_t)strtoul(t, NULL, 16);
			break;
		case 'l': {
			unsigned int i = (unsigned int)strtoul(optarg, &optarg, 0);

			if (i < SGXTEX_EVENT_WORDS && *optarg == '=' && ev_poke_n < 16) {
				ev_poke[ev_poke_n][0] = i;
				ev_poke[ev_poke_n++][1] = (uint32_t)strtoul(optarg + 1, NULL, 0);
			}
			break;
		}
		case 'd': {
			unsigned int i = (unsigned int)strtoul(optarg, &optarg, 0);

			if (i < 6 && *optarg == '=') {
				dma_set[i] = 1;
				dma_val[i] = (uint32_t)strtoul(optarg + 1, NULL, 0);
			}
			break;
		}
		case 'P': {
			unsigned int i = (unsigned int)strtoul(optarg, &optarg, 0);

			if (i < 5 && *optarg == '=') {
				pbe_set[i] = 1;
				pbe_val[i] = (uint32_t)strtoul(optarg + 1, NULL, 0);
			}
			break;
		}
		case 'K':
			CLEAR_COLOR = 0x12345678;
			memcpy(clear_shader, clear_shader_k, sizeof(clear_shader_k));
			clear_user = 1;
			break;
		case 'w': clear_w = (uint32_t)strtoul(optarg, NULL, 0); break;
		case 'B': bg_pad = (uint32_t)strtoul(optarg, NULL, 0); break;
		case 'p': pad = (uint32_t)strtoul(optarg, NULL, 0); break;
		default:
			fprintf(stderr, "usage: powervr_sgx_blit [-v] [-n rounds] [-T] [-2] [-c] [-C] [-p bytes]\n");
			return 2;
		}
	}
	if (two) {
		char *args[] = { argv[0], "-n", "1",
				 src_heap == DRM_POWERVR_SGX_HEAP_TEXTURE ? "-T" : NULL, NULL };
		pid_t pid = fork();
		int status;

		if (pid < 0)
			die("fork", -errno);
		if (!pid) {
			execv("/proc/self/exe", args);
			_exit(127);
		}
		if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status))
			die("first client", -1);
		if (WEXITSTATUS(status) == 77)
			return 77;
		printf("first client: %s\n", WEXITSTATUS(status) ? "FAILED" : "all blits right");
		bad |= WEXITSTATUS(status) != 0;
	}
	fd = open_render_node();
	if (fd < 0 || xioctl(DRM_IOCTL_POWERVR_SGX_DEV_QUERY, &q))
		return 77;
	for (int i = 0; i < DRM_POWERVR_SGX_HEAP_COUNT; i++)
		heap_base[i] = h[i].base;
	set_core(&h[DRM_POWERVR_SGX_HEAP_USSE_PIXEL]);
	if ((e = xioctl(DRM_IOCTL_POWERVR_SGX_CREATE_VM_CONTEXT, &cv)))
		die("CREATE_VM_CONTEXT", e);
	vm = cc.vm_context_handle = cv.handle;
	if ((e = xioctl(DRM_IOCTL_POWERVR_SGX_CREATE_CONTEXT, &cc)) ||
	    (e = xioctl(DRM_IOCTL_SYNCOBJ_CREATE, &sc)))
		die("CREATE_CONTEXT", e);
	ctx = cc.handle;
	syncobj = sc.handle;
	/* The SGX530's clear: `limm o0, #c [skipinv end]`, no phas (docs/log 2026-11-30) */
	if (core_cfg.sgx530 && !clear_user) {
		clear_shader[0] = clear_shader[2];
		clear_shader[1] = clear_shader[3] | 0x00800000;
		clear_words = 2;
	}
	programs();
	if (pbe_ptr)
		pbeblk = bo(DRM_POWERVR_SGX_HEAP_GENERAL, 0x1000);

	src = bo(src_heap, 64 * 64 * 4);
	if (pad)
		bo(DRM_POWERVR_SGX_HEAP_GENERAL, pad);
	sb = bo(DRM_POWERVR_SGX_HEAP_GENERAL, 64 * 64 * 4);
	if (verbose)
		printf("clear/copy destination at 0x%08x\n", sb.va);
	tw = bo(DRM_POWERVR_SGX_HEAP_TEXTURE, 64 * 64 * 4);
	lin = bo(DRM_POWERVR_SGX_HEAP_GENERAL, 64 * 64 * 4);
	mip = bo(DRM_POWERVR_SGX_HEAP_GENERAL, 32 * 32 * 4);

	eot_dma = core_cfg.sgx530 && !pe_dma_on && !pbe_ptr && !event_simple && !eot_nop &&
		  !(pbe_set[0] | pbe_set[1] | pbe_set[2] | pbe_set[3] | pbe_set[4]);
	if (eot_dma)		/* after the others, so their addresses don't move */
		pbeb = bo(DRM_POWERVR_SGX_HEAP_GENERAL, 0x8000);
	if (pe_dma_on) {	/* after the others, so their addresses don't move */
		peblk = bo(DRM_POWERVR_SGX_HEAP_GENERAL, 0x1000);
		put(&peblk, peblk.va, pe_words, 4);
		core_cfg.pe_dma[0] = peblk.va;
		core_cfg.pe_dma[1] = pe_words[4];
		sgxtex_set_core(&core_cfg);
	}
	for (uint32_t y = 0; y < 64; y++)
		for (uint32_t x = 0; x < 64; x++)
			((uint32_t *)src.cpu)[y * 64 + x] = pattern(x, y);
	s_src.addr = src.va;
	s_copy.addr = sb.va;
	s_tw.addr = tw.va;
	s_tw.layout = SGXTEX_LAYOUT_TWIDDLED;
	s_lin.addr = lin.va;
	s_lin.layout = SGXTEX_LAYOUT_LINEAR;
	s_mip.addr = mip.va;
	s_mip.w = s_mip.h = s_mip.pitch = 32;

	for (unsigned r = 0; r < rounds; r++) {
		memset(sb.cpu, 0, 64 * 64 * 4);
		if (prefill_set)
			for (uint32_t y = 0; y < 16; y++)
				for (uint32_t x = 0; x < 16; x++)
					((uint32_t *)sb.cpu)[y * 64 + x] = prefill;
		s_clr = s_copy;
		s_clr.w = s_clr.h = clear_w;
		if (!copy_only) {
			e = clear(&s_clr);
			bad |= check("clear", e, &sb, clear_w, clear_w, 64, clear_color);
		}
		if (clear_only)
			continue;
		memset(sb.cpu, 0, 64 * 64 * 4);
		memset(tw.cpu, 0, 64 * 64 * 4);
		memset(lin.cpu, 0, 64 * 64 * 4);
		memset(mip.cpu, 0, 32 * 32 * 4);
		e = blit(&s_src, &s_copy, SGXTEX_FILTER_NEAREST);
		bad |= check("copy", e, &sb, 64, 64, 64, pattern);
		if (copy_only)
			continue;
		if (core_cfg.sgx530) {
			/* the upload twiddled on the CPU: no PBE twiddled write found here yet */
			sgxtex_encode_level(tw.cpu, src.cpu, 64 * 4, 64, 64, 4);
			if (verbose)
				printf("up    on the CPU\n");
			e = blit(&s_tw, &s_lin, SGXTEX_FILTER_NEAREST);
			bad |= check("down", e, &lin, 64, 64, sgxtex_pitch(64), pattern);
			e = blit(&s_tw, &s_mip, SGXTEX_FILTER_LINEAR);
			bad |= check("mipl", e, &mip, 32, 32, 32, box);
			continue;
		}
		e = blit(&s_src, &s_tw, SGXTEX_FILTER_NEAREST);
		e |= blit(&s_tw, &s_lin, SGXTEX_FILTER_NEAREST);
		bad |= check("down", e, &lin, 64, 64, sgxtex_pitch(64), pattern);
		e = blit(&s_tw, &s_mip, SGXTEX_FILTER_LINEAR);
		bad |= check("mipl", e, &mip, 32, 32, 32, box);
	}
	printf("%s\n", bad ? "FAILED" : "all blits right");
	return bad ? 1 : 0;
}
