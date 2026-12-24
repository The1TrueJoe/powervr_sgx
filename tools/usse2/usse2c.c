// SPDX-License-Identifier: MIT
// Copyright © 2026 Andrew Haines
//
// usse2c -- run the stock SGX544 GLSL ES compiler (Android DDK user space) as
// a black-box oracle and write out the USSE2 words it emits.
//
// Built for ARM against the Android 4.x bionic of a sysroot (build.sh) and run
// under qemu-arm with that sysroot as its prefix (run.sh). Nothing here
// contains or derives from the vendor libraries; they are loaded at run time
// from the sysroot.
//
// The program loads libglslcompiler.so, initializes it with the settings the
// stock GLES2 driver uses, and compiles each shader of a corpus file
// ("@frag name" / "@vert name" lines, each followed by the shader's source,
// as tools/isa/corpus). The GLSL compiler hands its UniFlex program to
// libusc's PVRUniFlexCompileToUspBin; usse2c replaces that import with a
// wrapper which, before calling the real function, also passes the same
// arguments to libusc's PVRUniFlexCompileToHw. That returns the finished
// main and secondary-update programs as plain 64-bit words, with branches
// resolved, which the USP container keeps symbolic.
//
// Per shader it writes, into the output directory:
//   NAME.txt  the words: "main N" / "sec N" sections, one "index lo hi" line
//             per instruction (lo = the 32-bit word stored first), and the
//             first 0x180 bytes of the HW result block as "hdr" lines;
//   NAME.usp  the USP binary the GLES driver would receive.
// The output directory holds vendor compiler output: keep it out of git.
//
// Options (experiments; see README.md):
//   -l             list the UniFlex opcodes libusc knows, and exit
//   -d             add the UniFlex program ("uf" lines) to NAME.txt
//   -u FROM:TO     rewrite UniFlex opcode FROM to TO before compiling
//   -s K:S:TYPE:NUM[:W2]  set source S of UniFlex instruction K (see uniflex_pass)
//   -D K:NUM       set UniFlex instruction K's destination register number
//   -x OFF:MASK    XOR the libusc parameter word at byte OFF, HW compile only
//   -i OFF:VALUE   set the GLSL init-block word at byte OFF before
//                  GLSLInitCompiler (-i 0x6c:4: gl_MaxDrawBuffers 4)

#ifndef USSE2C_GLIBC
#include <dlfcn.h>
#endif

#include <elf.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifdef USSE2C_GLIBC
/* A glibc (Debian armhf) sysroot: the libraries live beside libc, and a
 * newer compiler's SONAMEs can be given with -DGLSL_LIB= -DUSC_LIB=. */
#ifndef LIBDIR
#define LIBDIR "/usr/lib/arm-linux-gnueabihf/"
#endif
#ifndef GLSL_LIB
#define GLSL_LIB "libglslcompiler.so.1"
#endif
#ifndef USC_LIB
#define USC_LIB "libusc.so.1"
#endif
/* There are no libc headers in a glibc sysroot either; glibc has dlopen and
 * dlsym in libc itself. */
extern void *dlopen(const char *, int);
extern void *dlsym(void *, const char *);
#ifndef RTLD_NOW
#define RTLD_NOW 2
#endif
#else
#define LIBDIR "/system/lib/"
#define GLSL_LIB "libglslcompiler.so"
#define USC_LIB "libusc.so"
#endif

/*
 * Argument shapes, observed from the stock GLES2 driver's calls:
 *   int  GLSLInitCompiler(u32 init[0xac / 4]);             nonzero = ok
 *   res *GLSLCompileToUniflex(u32 ctx[12]);
 *   void GLSLFreeCompiledUniflexProgram(u32 init[], res *);
 *   int  PVRUniFlexCompileToUspBin(uctx, int *flag, insts, consts,
 *                                  u32 params[0x328 / 4], void **usp);
 *   int  PVRUniFlexCompileToHw(uctx, insts, consts, params, hw *out);
 *   void PVRCleanupUniflexHw(uctx, hw *out);
 * The two libusc compiles return 0 on success.
 */
/* Block sizes, from the driver's calls. */
#define INIT_BLOCK_SIZE 0xac
#define INIT_BLOCK_WORDS (INIT_BLOCK_SIZE / 4)
#define PARAM_BLOCK_SIZE 0x328
#define PARAM_BLOCK_WORDS (PARAM_BLOCK_SIZE / 4)
/* last_params is printed 8 words to a line: round up to 8 words. */
#define PARAM_DUMP_WORDS ((PARAM_BLOCK_WORDS + 7) & ~7)
/* GLSLCompileToUniflex's context, in words. */
#define CTX_WORDS 12

typedef int (*init_fn)(uint32_t *);
typedef uint32_t *(*compile_fn)(uint32_t *);
typedef void (*free_fn)(uint32_t *, uint32_t *);
typedef int (*usp_fn)(void *, void *, void *, void *, void *, void **);
typedef int (*hw_fn)(void *, void *, void *, void *, void *);
typedef void (*hwclean_fn)(void *, void *);

static usp_fn real_usp;
static hw_fn real_hw;
static hwclean_fn real_hwclean;

/* The HW result block. Its size isn't known; its fields seen so far are in
 * the first 0x180 bytes: [1] main count, [3] main words, [4] secondary
 * count, [6] secondary words. */
#define HWOUT_WORDS 16384
#define HWOUT_MAIN_COUNT 1
#define HWOUT_MAIN_WORDS 3
#define HWOUT_SEC_COUNT 4
#define HWOUT_SEC_WORDS 6
/* The part of the HW result block NAME.txt records ("hdr" lines). */
#define HWOUT_DUMP_BYTES 0x180
static uint32_t hwout[HWOUT_WORDS];
static int hw_status;
static int hw_valid;
static void *last_usp;
static void *hw_ctx;
/* The parameter block as the GLSL compiler passed it, and an optional
 * experiment: XOR one of its words for the HW compile only (-x WORD:MASK). */
static uint32_t last_params[PARAM_DUMP_WORDS];
static int param_xor_word = -1;
static uint32_t param_xor;
static uint32_t last_usp_size;
/* USP header: magic, version, size - 12 (as on DDK 1.7). */
#define USP_MAGIC 0x55535020
#define USP_HEADER_BYTES 12
#define USP_SIZE_WORD 2
/* Larger than any USP the corpus makes: a bigger size is a bad header. */
#define USP_MAX_BYTES (1u << 20)

/*
 * UniFlex experiments. The GLSL compiler's UniFlex program is a list of
 * 0x150-byte instructions (the size PVRUniFlexInitInst clears), opcode in
 * word 0, the next instruction's address at byte 0x148 (observed). -u FROM:TO
 * rewrites every instruction with opcode FROM to TO before both compiles,
 * which gives libusc inputs GLSL ES 1.00 can't express (bitwise ops, for
 * one). -l lists the opcodes PVRUniFlexGetInputInstDesc knows.
 */
#define UF_INST_SIZE 0x150
#define UF_NEXT 0x148
#define MAX_REWRITES 16
static uint32_t rewrite_from[MAX_REWRITES], rewrite_to[MAX_REWRITES];
static int rewrites;
/* -s K:S:TYPE:NUM sets source S of the K-th UniFlex instruction. A source is
 * 10 words from byte 0x54: number, type, word 2 (unknown; -s can set it), swizzle (3 bits per
 * channel). Types seen: 0 temporary, 3 constant, 5 immediate (number = the
 * value; also every unused source), 0xa compare op, 0xb label, 0xf input,
 * 0x10 output (observed). */
#define UF_SRC0 0x54
#define UF_SRC_SIZE 0x28
#define MAX_SETS 16
static uint32_t set_inst[MAX_SETS], set_src[MAX_SETS], set_type[MAX_SETS], set_num[MAX_SETS];
static int set_w2[MAX_SETS];
static int sets;
/* -D K:NUM sets the K-th UniFlex instruction's destination register number,
 * which is word 1 of the instruction (byte 4): word 0 is the opcode and the
 * words after it are flags, so this is the only number an instruction has.
 * Its type is left alone -- -s cannot reach a destination and -x only touches
 * the parameter block, so without this there was no way to vary one. Observed:
 * a program's instructions take destination temporaries 0, 1, 2 ... in the
 * order they appear, and an instruction that writes an output carries 0 there
 * with word 2 set to 0x10. */
#define UF_DST 4
#define MAX_DSTS 16
static uint32_t dst_inst[MAX_DSTS], dst_num[MAX_DSTS];
static int dsts;
static int dump_uf;
static FILE *uf_out, *uf_tmp;

static void uniflex_pass(uint32_t *q)
{
	int i, k = 0;

	for (; q; q = (uint32_t *)q[UF_NEXT / 4], k++) {
		for (i = 0; i < sets; i++) {
			if (set_inst[i] == (uint32_t)k) {
				uint32_t *src = q + (UF_SRC0 + set_src[i] * UF_SRC_SIZE) / 4;
				src[0] = set_num[i];
				src[1] = set_type[i];
				if (set_w2[i] >= 0)
					src[2] = set_w2[i];
			}
		}
		/* Same place and same time as the sources: before both compiles. */
		for (i = 0; i < dsts; i++) {
			if (dst_inst[i] == (uint32_t)k)
				q[UF_DST / 4] = dst_num[i];
		}
		for (i = 0; i < rewrites; i++) {
			if (q[0] == rewrite_from[i]) {
				q[0] = rewrite_to[i];
				break;
			}
		}
		if (uf_out) {
			fprintf(uf_out, "uf %d", k);
			for (i = 0; i < UF_NEXT / 4; i++)
				fprintf(uf_out, " %x", q[i]);
			fprintf(uf_out, "\n");
		}
	}
}

static int hook_usp(void *ctx, void *flag, void *insts, void *consts,
		    void *params, void **usp)
{
	/* CompileToHw may adjust the parameter block; give the USP compile
	 * the block as the GLSL compiler built it. */
	static uint32_t saved[PARAM_BLOCK_WORDS];
	int r;

	uniflex_pass(insts);
	memcpy(saved, params, sizeof(saved));
	memcpy(last_params, params, PARAM_BLOCK_SIZE);
	if (param_xor_word >= 0)
		((uint32_t *)params)[param_xor_word] ^= param_xor;
	memset(hwout, 0, sizeof(hwout));
	hw_status = real_hw(ctx, insts, consts, params, hwout);
	hw_valid = 1;
	hw_ctx = ctx;
	memcpy(params, saved, sizeof(saved));
	r = real_usp(ctx, flag, insts, consts, params, usp);
	if (r == 0 && usp && *usp) {
		const uint32_t *u = *usp;
		last_usp = *usp;
		last_usp_size = u[0] == USP_MAGIC ? u[USP_SIZE_WORD] + USP_HEADER_BYTES : 0;
	}
	return r;
}

#ifdef USSE2C_GLIBC
/* glibc keeps no bionic thread block to fix, and has no dlerror that is
 * safe to call here. */
static void fix_tid(void) { }
#else
/*
 * Old bionic (Android 4.1) records a mutex owner in 16 bits but compares it
 * with the full thread id, so on a host whose pids exceed 65535 a recursive
 * mutex (the dynamic linker's) deadlocks. Truncate the cached thread id.
 */
static void fix_tid(void)
{
	uint32_t *tls, *thr;
	int tid = syscall(__NR_gettid), i;

	__asm__ volatile("mrc p15, 0, %0, c13, c0, 3" : "=r"(tls));
	thr = (uint32_t *)tls[1];
	for (i = 0; i < 16; i++) {
		if (thr[i] == (uint32_t)tid) {
			thr[i] = tid & 0xffff;
			return;
		}
	}
	fprintf(stderr, "usse2c: thread id not found in the thread block\n");
}
#endif

/* Find the GOT slot of an imported function in a loaded library, from the
 * library file's own dynamic symbols and PLT relocations. */
static uint32_t *find_plt_slot(const char *path, void *handle, const char *anchor,
			       const char *import)
{
	struct stat st;
	int fd = open(path, O_RDONLY);
	uint8_t *f;
	Elf32_Ehdr *eh;
	Elf32_Shdr *sh;
	Elf32_Sym *dynsym = NULL;
	const char *dynstr = NULL;
	uint32_t nsym = 0, anchor_val = 0, slot = 0, sym_idx = 0;
	int i;

	if (fd < 0 || fstat(fd, &st))
		return NULL;
	f = malloc(st.st_size);
	if (!f || read(fd, f, st.st_size) != st.st_size) {
		close(fd);
		return NULL;
	}
	close(fd);
	eh = (Elf32_Ehdr *)f;
	sh = (Elf32_Shdr *)(f + eh->e_shoff);
	for (i = 0; i < eh->e_shnum; i++) {
		if (sh[i].sh_type == SHT_DYNSYM) {
			dynsym = (Elf32_Sym *)(f + sh[i].sh_offset);
			nsym = sh[i].sh_size / sizeof(Elf32_Sym);
			dynstr = (const char *)(f + sh[sh[i].sh_link].sh_offset);
		}
	}
	for (i = 0; dynsym && i < (int)nsym; i++) {
		const char *n = dynstr + dynsym[i].st_name;
		if (!strcmp(n, anchor))
			anchor_val = dynsym[i].st_value;
		if (!strcmp(n, import))
			sym_idx = i;
	}
	for (i = 0; i < eh->e_shnum; i++) {
		Elf32_Rel *r;
		uint32_t j, n;

		if (sh[i].sh_type != SHT_REL)
			continue;
		r = (Elf32_Rel *)(f + sh[i].sh_offset);
		n = sh[i].sh_size / sizeof(*r);
		for (j = 0; j < n; j++)
			if (ELF32_R_SYM(r[j].r_info) == sym_idx &&
			    ELF32_R_TYPE(r[j].r_info) == R_ARM_JUMP_SLOT)
				slot = r[j].r_offset;
	}
	free(f);
	if (!anchor_val || !slot || !sym_idx)
		return NULL;
	return (uint32_t *)((uintptr_t)dlsym(handle, anchor) - anchor_val + slot);
}

/* The GLSL init block as the stock GLES2 driver fills it: default
 * precisions and the GLES2 limits. The word at byte 0x6c is
 * gl_MaxDrawBuffers, which the tablet's driver passes as 1 (oracle: with 1,
 * gl_FragData has one element; with -i 0x6c:4 a shader writing gl_FragData[0]
 * to [3] compiles). */
static uint32_t init_block[INIT_BLOCK_WORDS];
#define INIT_MAX_DRAW_BUFFERS 0x6c
#define INIT_MAX_DRAW_BUFFERS_DEFAULT 1
/* -i OFF:VALUE: words set over the driver's values before GLSLInitCompiler. */
#define MAX_INIT_SETS 16
static uint32_t init_set_word[MAX_INIT_SETS], init_set_val[MAX_INIT_SETS];
static int init_sets;

static void fill_init(uint32_t *p)
{
	static const uint8_t prec[] = {
		[0x08 / 4] = 3, [0x0c / 4] = 3, [0x10 / 4] = 1, [0x14 / 4] = 0,
		[0x18 / 4] = 2, [0x1c / 4] = 1, [0x20 / 4] = 3, [0x24 / 4] = 3,
		[0x2c / 4] = 3, [0x38 / 4] = 2, [0x3c / 4] = 3, [0x40 / 4] = 2,
		[0x44 / 4] = 2, [0x48 / 4] = 3,
	};
	unsigned i;

	memset(p, 0, INIT_BLOCK_SIZE);
	for (i = 0; i < sizeof(prec); i++)
		p[i] = prec[i];
	p[0x64 / 4] = 16;
	p[0x68 / 4] = 8;
	p[INIT_MAX_DRAW_BUFFERS / 4] = INIT_MAX_DRAW_BUFFERS_DEFAULT;
	p[0x70 / 4] = 8;
	p[0x74 / 4] = 8;
	p[0x78 / 4] = 128;
	p[0x7c / 4] = 8;
	p[0x80 / 4] = 64;
	p[0x88 / 4] = 1;
	p[0x8c / 4] = 1;
	p[0x90 / 4] = 10;
	p[0x94 / 4] = 32;
	p[0x98 / 4] = 1;
	p[0x9c / 4] = 1;
	p[0xa0 / 4] = 50;
}

/* The libusc parameter block for one stage, as the GLES2 driver's
 * glCompileShader fills it. */
static void fill_params(uint32_t *hw, int frag)
{
	memset(hw, 0, PARAM_BLOCK_SIZE);
	if (frag) {
		hw[0x10 / 4] = 5;
		hw[0x20 / 4] = 9;	/* first constant SA */
		hw[0x24 / 4] = 0x77;	/* constant SAs available */
		hw[0x28 / 4] = 1;
		hw[0x38 / 4] = 2;
		hw[0x3c / 4] = 5;
	} else {
		hw[0x10 / 4] = 6;
		hw[0x20 / 4] = 10;
		hw[0x24 / 4] = 0x1f6;
	}
	/* The driver puts a device-info value / 4 here; which one isn't known.
	 * Below 16 texture, loop and sin/cos shaders fail to compile; from 16
	 * to 1024 the c1 corpus's words don't change. */
	hw[0x48 / 4] = 64;
	hw[0x88 / 4] = 0xffffffff;
	hw[0x8c / 4] = 0xffffffff;
}

static compile_fn glsl_compile;
static free_fn glsl_free;
static void write_words(FILE *o, const char *tag, uint32_t n, const uint32_t *w)
{
	uint32_t i;

	fprintf(o, "%s %u\n", tag, n);
	for (i = 0; w && i < n; i++)
		fprintf(o, "%04u %08x %08x\n", i, w[2 * i], w[2 * i + 1]);
}

static int compile_one(const char *outdir, const char *name, int frag, char *src)
{
	static uint32_t params[PARAM_BLOCK_WORDS];
	uint32_t ctx[CTX_WORDS], *res;
	void *params_ref[4] = { params, 0, 0, 0 };
	char *srcp = src;
	char path[512];
	FILE *o;
	int ok;

	fill_params(params, frag);
	memset(ctx, 0, sizeof(ctx));
	ctx[0] = 2;
	ctx[2] = (uint32_t)params_ref;
	ctx[3] = (uint32_t)&ctx[4];
	ctx[4] = (uint32_t)init_block;
	ctx[5] = (uint32_t)&srcp;
	ctx[6] = 1;			/* source strings */
	ctx[7] = frag ? 1 : 0;		/* 0 vertex, 1 fragment */
	ctx[8] = 1;
	ctx[11] = 0x7fffffff;

	if (dump_uf) {
		uf_tmp = tmpfile();
		uf_out = uf_tmp;
	}
	hw_valid = 0;
	last_usp = NULL;
	last_usp_size = 0;
	res = glsl_compile(ctx);
	if (!res) {
		fprintf(stderr, "%s: compiler returned nothing\n", name);
		return 1;
	}
	ok = res[2];
	snprintf(path, sizeof(path), "%s/%s.txt", outdir, name);
	o = fopen(path, "w");
	if (!o) {
		perror(path);
		return 1;
	}
	fprintf(o, "name %s\nstage %s\nok %d\n", name, frag ? "frag" : "vert", ok);
	if (dump_uf && uf_tmp) {
		/* the UniFlex dump was written during the compile */
		char line[4096];

		rewind(uf_tmp);
		while (fgets(line, sizeof(line), uf_tmp))
			fputs(line, o);
	}
	if (!ok)
		fprintf(o, "log %s\n", res[3] ? (char *)res[3] : "");
	if (!hw_valid)
		fprintf(stderr, "%s: failed: %s\n", name, res[3] ? (char *)res[3] : "");
	else {
		unsigned i;

		fprintf(o, "hwstatus %d\n", hw_status);
		write_words(o, "main", hwout[HWOUT_MAIN_COUNT], (uint32_t *)hwout[HWOUT_MAIN_WORDS]);
		write_words(o, "sec", hwout[HWOUT_SEC_COUNT], (uint32_t *)hwout[HWOUT_SEC_WORDS]);
		for (i = 0; i < PARAM_BLOCK_WORDS; i += 8)
			fprintf(o, "param %03x %08x %08x %08x %08x %08x %08x %08x %08x\n",
				i * 4, last_params[i], last_params[i + 1], last_params[i + 2],
				last_params[i + 3], last_params[i + 4], last_params[i + 5],
				last_params[i + 6], last_params[i + 7]);
		for (i = 0; i < HWOUT_DUMP_BYTES / 4; i += 8)
			fprintf(o, "hdr %03x %08x %08x %08x %08x %08x %08x %08x %08x\n",
				i * 4, hwout[i], hwout[i + 1], hwout[i + 2], hwout[i + 3],
				hwout[i + 4], hwout[i + 5], hwout[i + 6], hwout[i + 7]);
		if (real_hwclean && hw_status == 0)
			real_hwclean(hw_ctx, hwout);
	}
	fclose(o);
	if (last_usp && last_usp_size && last_usp_size < USP_MAX_BYTES) {
		snprintf(path, sizeof(path), "%s/%s.usp", outdir, name);
		o = fopen(path, "wb");
		if (o) {
			fwrite(last_usp, 1, last_usp_size, o);
			fclose(o);
		}
	}
	glsl_free(init_block, res);
	if (uf_tmp)
		fclose(uf_tmp);
	uf_tmp = uf_out = NULL;
	return !(hw_valid && hw_status == 0);
}

int main(int argc, char **argv)
{
	void *glsl, *usc;
	init_fn glsl_init;
	uint32_t *slot;
	FILE *in;
	char *buf, *p, *next;
	long len;
	int fails = 0, count = 0, list_ops = 0;

	setvbuf(stdout, NULL, _IONBF, 0);
	setvbuf(stderr, NULL, _IONBF, 0);
	while (argc > 1 && argv[1][0] == '-') {
		char *colon;

		if (!strcmp(argv[1], "-l")) {
			list_ops = 1;
			argv++;
			argc--;
		} else if (!strcmp(argv[1], "-d")) {
			dump_uf = 1;
			argv++;
			argc--;
		} else if (argc > 2 && !strcmp(argv[1], "-x")) {
			param_xor_word = strtoul(argv[2], &colon, 0) / 4;
			param_xor = strtoul(colon + 1, NULL, 0);
			argv += 2;
			argc -= 2;
		} else if (argc > 2 && !strcmp(argv[1], "-i") && init_sets < MAX_INIT_SETS) {
			uint32_t off = strtoul(argv[2], &colon, 0);

			if (*colon != ':' || off % 4 || off >= INIT_BLOCK_SIZE) {
				fprintf(stderr, "usse2c: -i wants OFF:VALUE, OFF a word inside the 0x%x-byte init block\n",
					INIT_BLOCK_SIZE);
				return 2;
			}
			init_set_word[init_sets] = off / 4;
			init_set_val[init_sets++] = strtoul(colon + 1, NULL, 0);
			argv += 2;
			argc -= 2;
		} else if (argc > 2 && !strcmp(argv[1], "-u") && rewrites < MAX_REWRITES) {
			rewrite_from[rewrites] = strtoul(argv[2], &colon, 0);
			rewrite_to[rewrites++] = strtoul(colon + 1, NULL, 0);
			argv += 2;
			argc -= 2;
		} else if (argc > 2 && !strcmp(argv[1], "-s") && sets < MAX_SETS) {
			set_w2[sets] = -1;
			if (sscanf(argv[2], "%u:%u:%i:%i:%i", &set_inst[sets], &set_src[sets],
				   (int *)&set_type[sets], (int *)&set_num[sets], &set_w2[sets]) >= 4)
				sets++;
			argv += 2;
			argc -= 2;
		} else if (argc > 2 && !strcmp(argv[1], "-D") && dsts < MAX_DSTS) {
			if (sscanf(argv[2], "%u:%u", &dst_inst[dsts], &dst_num[dsts]) >= 2)
				dsts++;
			argv += 2;
			argc -= 2;
		} else {
			break;
		}
	}
	if (argc != 3 && !list_ops) {
		fprintf(stderr, "usage: usse2c [-l] [-d] [-x BYTEOFF:MASK] [-i BYTEOFF:VALUE]... [-u FROM:TO]... [-s K:S:TYPE:NUM]... [-D K:NUM]... "
			"CORPUS.glsl OUTDIR\n");
		return 2;
	}
	fix_tid();
	glsl = dlopen(GLSL_LIB, RTLD_NOW);
	usc = dlopen(USC_LIB, RTLD_NOW);
	if (!glsl || !usc) {
#ifdef USSE2C_GLIBC
		fprintf(stderr, "dlopen %s failed\n", !glsl ? GLSL_LIB : USC_LIB);
#else
		fprintf(stderr, "dlopen: %s\n", dlerror());
#endif
		return 1;
	}
	glsl_init = (init_fn)dlsym(glsl, "GLSLInitCompiler");
	glsl_compile = (compile_fn)dlsym(glsl, "GLSLCompileToUniflex");
	glsl_free = (free_fn)dlsym(glsl, "GLSLFreeCompiledUniflexProgram");
	real_usp = (usp_fn)dlsym(usc, "PVRUniFlexCompileToUspBin");
	real_hw = (hw_fn)dlsym(usc, "PVRUniFlexCompileToHw");
	real_hwclean = (hwclean_fn)dlsym(usc, "PVRCleanupUniflexHw");
	if (!glsl_init || !glsl_compile || !glsl_free || !real_usp || !real_hw) {
		fprintf(stderr, "missing entry points\n");
		return 1;
	}
	if (list_ops) {
		typedef const uint32_t *(*desc_fn)(int);
		desc_fn desc = (desc_fn)dlsym(usc, "PVRUniFlexGetInputInstDesc");
		const uint32_t *d;
		int op;

		/* descriptor: destinations, sources, name */
		for (op = 0; desc && (d = desc(op)); op++)
			printf("%d %u %u %s\n", op, d[0], d[1], (const char *)d[2]);
		return 0;
	}
	slot = find_plt_slot(LIBDIR GLSL_LIB, glsl, "GLSLInitCompiler",
			     "PVRUniFlexCompileToUspBin");
	if (!slot) {
		fprintf(stderr, "PVRUniFlexCompileToUspBin import not found\n");
		return 1;
	}
	mprotect((void *)((uintptr_t)slot & ~0xfffu), 0x1000, PROT_READ | PROT_WRITE);
	*slot = (uint32_t)hook_usp;

	fill_init(init_block);
	{
		int i;

		for (i = 0; i < init_sets; i++)
			init_block[init_set_word[i]] = init_set_val[i];
	}
	if (!glsl_init(init_block)) {
		fprintf(stderr, "GLSLInitCompiler failed\n");
		return 1;
	}

	in = fopen(argv[1], "r");
	if (!in) {
		perror(argv[1]);
		return 1;
	}
	fseek(in, 0, SEEK_END);
	len = ftell(in);
	fseek(in, 0, SEEK_SET);
	buf = malloc(len + 2);
	if (!buf || fread(buf, 1, len, in) != (size_t)len)
		return 1;
	buf[len] = 0;
	fclose(in);
	mkdir(argv[2], 0755);

	/* Sections: "@frag NAME" or "@vert NAME", then source up to the next '@'
	 * at the start of a line. */
	for (p = strstr(buf, "@"); p; p = next) {
		char name[128];
		char *src, *eol;
		int frag;

		eol = strchr(p, '\n');
		if (!eol)
			break;
		*eol = 0;
		frag = !strncmp(p, "@frag ", 6);
		if (sscanf(p + 6, "%127s", name) != 1)
			break;
		src = eol + 1;
		next = strstr(src, "\n@");
		if (next) {
			/* end this source after its last newline */
			next[1] = 0;
			src = strdup(src);
			next[1] = '@';
			next++;
		} else {
			src = strdup(src);
		}
		fails += compile_one(argv[2], name, frag, src);
		free(src);
		count++;
	}
	printf("%d shaders, %d failed\n", count, fails);
	return fails ? 1 : 0;
}
