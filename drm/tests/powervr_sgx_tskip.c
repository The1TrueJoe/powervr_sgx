// SPDX-License-Identifier: GPL-2.0-only
/* Copyright © 2026 Andrew Haines */

/*
 * powervr_sgx_tskip: the SGX544 tile-skip walk (../powervr_sgx/pvrsgx_tskip_walk.h) on the PC,
 * over captures the module took (sgx544_tskip_cap, debugfs pvrsgx_tskip_capture).
 *
 *   cc -O2 -o powervr_sgx_tskip powervr_sgx_tskip.c
 *   powervr_sgx_tskip [-m SEARCH] [-d TILES] [-s RANGE] [-q] [-r N] [-p DWORDS | -f WORD] CAPTURE...
 *
 * For each record: its header and trailer; the region arrays' entry forms; the streams' word
 * forms; where, around each object pointer, a word equals one of the frame's draws' PDS words
 * (offsets -RANGE..RANGE words); the tail-pointer check and the one-block streams' shapes; the
 * address-order test (objects laid out draw by draw); then the walk's line with a marker
 * search of SEARCH words (-m; the kernel's sgx544_tskip_mark) against the records before it as
 * history ("line:"), and again with the address-order marker added for the objects whose PDS
 * words were not found ("line-range:"). -d dumps the first TILES non-empty tiles' streams; -p
 * prints the PB words around a dword offset; -f finds a word (hex) in the PB window. -q prints
 * only the walk's lines; -r walks each file's records N times over (the CPU cost on a
 * tablet: the walk's time per scene, its history carried from record to record).
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* What the walk header takes from the kernel, for the PC. */
typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t s32;
typedef int16_t s16;
#define BIT(n)			(1u << (n))
#define GENMASK(h, l)		(((~0u) << (l)) & (~0u >> (31 - (h))))
#define FIELD_GET(m, v)		(((v) & (m)) / ((m) & ~((m) << 1)))
#define ARRAY_SIZE(a)		(sizeof(a) / sizeof((a)[0]))
static inline u64 tskip_now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (u64)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}
#define tskip_zalloc(n)		calloc(1, (n))
#define tskip_free(p)		free(p)
#define tskip_rgn_ptr(m, off)	((const u32 *)((const u8 *)(m).map + (off)))

/* A core's region array as the walk reads it: here a pointer into the capture. */
struct pvrsgx_tskip_rgn {
	const u32 *map;
};

#include "../powervr_sgx/pvrsgx_tskip_walk.h"

#define RANGE_DEFAULT	32
#define RANGE_MAX	256
#define CAP_HEADER_BYTES (PVRSGX_TSKIP_CAP_HEADER_WORDS * 4u)

static u32 rd(const u8 *p)
{
	u32 w;

	memcpy(&w, p, 4);
	return w;
}

/* one record's parts */
struct rec {
	const u32 *h;
	const u32 *rgn[PVRSGX_TSKIP_CORES_MAX];
	const u32 *tail;
	const u32 *trailer;
	const u8 *pb;
};

static int split(const u8 *p, size_t left, struct rec *r)
{
	const u32 *h = (const u32 *)p;
	size_t need;

	if (left < CAP_HEADER_BYTES || h[PVRSGX_TSKIP_CAP_MAGIC] != PVRSGX_TSKIP_CAP_MAGIC_RAW ||
	    h[PVRSGX_TSKIP_CAP_BYTES] > left || h[PVRSGX_TSKIP_CAP_NCORES] > PVRSGX_TSKIP_CORES_MAX)
		return -1;
	need = CAP_HEADER_BYTES +
	       (size_t)h[PVRSGX_TSKIP_CAP_NCORES] * h[PVRSGX_TSKIP_CAP_ENTRIES] * 12u +
	       (size_t)h[PVRSGX_TSKIP_CAP_NCORES] * h[PVRSGX_TSKIP_CAP_TAIL_CORE_BYTES] +
	       h[PVRSGX_TSKIP_CAP_TRAILER_WORDS] * 4u + h[PVRSGX_TSKIP_CAP_PB_BYTES];
	if (need != h[PVRSGX_TSKIP_CAP_BYTES])
		return -1;
	r->h = h;
	p += CAP_HEADER_BYTES;
	for (u32 c = 0; c < h[PVRSGX_TSKIP_CAP_NCORES]; c++) {
		r->rgn[c] = (const u32 *)p;
		p += h[PVRSGX_TSKIP_CAP_ENTRIES] * 12u;
	}
	r->tail = (const u32 *)p;
	p += h[PVRSGX_TSKIP_CAP_NCORES] * h[PVRSGX_TSKIP_CAP_TAIL_CORE_BYTES];
	r->trailer = (const u32 *)p;
	p += h[PVRSGX_TSKIP_CAP_TRAILER_WORDS] * 4u;
	r->pb = p;
	return 0;
}

static void scene_of(const struct rec *r, struct pvrsgx_tskip_scene *s, s32 mark)
{
	const u32 *h = r->h;

	memset(s, 0, sizeof(*s));
	s->trailer = r->trailer;
	s->trailer_words = h[PVRSGX_TSKIP_CAP_TRAILER_WORDS];
	s->tiles_x = h[PVRSGX_TSKIP_CAP_TILES_X];
	s->tiles_y = h[PVRSGX_TSKIP_CAP_TILES_Y];
	s->entries = h[PVRSGX_TSKIP_CAP_ENTRIES];
	s->ncores = h[PVRSGX_TSKIP_CAP_NCORES];
	for (u32 c = 0; c < s->ncores; c++)
		s->rgn_map[c].map = r->rgn[c];
	s->pb_base = h[PVRSGX_TSKIP_CAP_PB_BASE];
	s->pb = r->pb;
	s->pb_va = h[PVRSGX_TSKIP_CAP_PB_WINDOW_VA];
	s->pb_bytes = h[PVRSGX_TSKIP_CAP_PB_BYTES];
	s->vm_key = 1;
	s->marker_search = mark;

}

/* the marker test: around every object pointer, the offsets where a draw's PDS word is */
static void study(const struct rec *r, const struct pvrsgx_tskip_scene *s, int range, int dump)
{
	const u32 *h = r->h;
	static u32 hit_sec[2 * RANGE_MAX + 1], hit_pri[2 * RANGE_MAX + 1], hit_pctl[2 * RANGE_MAX + 1];
	u32 forms_w0[4] = {0}, words_other = 0, heads = 0, terms = 0, pairs = 0, nostream = 0;
	u32 objs = 0, n = s->trailer_words ? s->trailer[PVRSGX_TSKIP_TR_N_DRAWS] : 0;
	u32 ptr_min = ~0u, ptr_max = 0, dumped = 0, other_sample[8], n_other = 0;

	memset(hit_sec, 0, sizeof(hit_sec));
	memset(hit_pri, 0, sizeof(hit_pri));
	memset(hit_pctl, 0, sizeof(hit_pctl));
	printf("record: scene %u, %ux%u tiles, grid %u, macrotile %ux%u, %u entries, %u cores; "
	       "PB base 0x%08x, PB 0x%08x, half %u, window 0x%08x + 0x%x; tail 0x%08x (%u a core); "
	       "bg block 0x%08x (copy 0x%08x); trailer %u words; reads: arrays %u ns, tails %u ns, "
	       "window %u ns\n",
	       h[PVRSGX_TSKIP_CAP_SCENE], s->tiles_x, s->tiles_y, h[PVRSGX_TSKIP_CAP_GRID],
	       h[PVRSGX_TSKIP_CAP_MT_X], h[PVRSGX_TSKIP_CAP_MT_Y], s->entries, s->ncores, s->pb_base,
	       h[PVRSGX_TSKIP_CAP_PB_VA], h[PVRSGX_TSKIP_CAP_PB_HALF], s->pb_va, s->pb_bytes,
	       h[PVRSGX_TSKIP_CAP_TAIL_VA], h[PVRSGX_TSKIP_CAP_TAIL_CORE_BYTES],
	       h[PVRSGX_TSKIP_CAP_BG_BLOCK], h[PVRSGX_TSKIP_CAP_BG_COPY], s->trailer_words,
	       h[PVRSGX_TSKIP_CAP_RGN_NS], h[PVRSGX_TSKIP_CAP_TAIL_NS], h[PVRSGX_TSKIP_CAP_PB_NS]);
	if (s->trailer_words) {
		printf("trailer: pid %u seq %u prev %u target 0x%08x size %ux%u flags 0x%x, %u draws:",
		       s->trailer[PVRSGX_TSKIP_TR_PID], s->trailer[PVRSGX_TSKIP_TR_SEQ],
		       s->trailer[PVRSGX_TSKIP_TR_PREV_SEQ], s->trailer[PVRSGX_TSKIP_TR_TARGET],
		       s->trailer[PVRSGX_TSKIP_TR_SIZE] >> 16, s->trailer[PVRSGX_TSKIP_TR_SIZE] & 0xffff,
		       s->trailer[PVRSGX_TSKIP_TR_FLAGS], n);
		for (u32 i = 0; i < n; i++) {
			const u32 *d = s->trailer + PVRSGX_TSKIP_TR_HEADER_WORDS + i * PVRSGX_TSKIP_DR_WORDS;

			printf(" [%u: ch %u sec %08x pctl %08x pri %08x]", i, d[0], d[1], d[2], d[3]);
		}
		printf("\n");
	}
	for (u32 c = 0; c < s->ncores; c++) {
		for (u32 e = 0; e < s->entries; e++) {
			u32 w0 = r->rgn[c][e * 3], w1 = r->rgn[c][e * 3 + 1], w, i;

			if (w0 & PVRSGX_TSKIP_RGN_W0_OUTSIDE_FLAG) {
				forms_w0[0]++;
				continue;
			}
			if (w0 & PVRSGX_TSKIP_RGN_W0_EMPTY_FLAG) {
				forms_w0[1]++;
				continue;
			}
			forms_w0[2]++;
			if (!pvrsgx_tskip_pb_word(s, s->pb_base + w1, &w)) {
				nostream++;
				continue;
			}
			if (dump && dumped < (u32)dump) {
				printf("tile core %u entry %u w0 %08x w1 %08x:", c, e, w0, w1);
				for (i = 0; i < PVRSGX_TSKIP_STREAM_WORDS_MAX; i++) {
					u32 x = 0;

					pvrsgx_tskip_pb_word(s, s->pb_base + w1 + 4 * i, &x);
					printf(" %08x", x);
				}
				printf("\n");
				dumped++;
			}
			heads += w == PVRSGX_TSKIP_STREAM_HEAD_RAW;
			for (i = 1; i < PVRSGX_TSKIP_STREAM_WORDS_MAX; i++) {
				u32 x, y;

				if (!pvrsgx_tskip_pb_word(s, s->pb_base + w1 + 4 * i, &x))
					break;
				if (x == PVRSGX_TSKIP_STREAM_TERM_RAW) {
					terms++;
					break;
				}
				if (pvrsgx_tskip_pb_word(s, s->pb_base + w1 + 4 * (i + 1), &y) &&
				    (y & PVRSGX_TSKIP_STREAM_PTR_FLAG) && !(y & PVRSGX_TSKIP_STREAM_CLASS_MASK)) {
					u32 p = FIELD_GET(PVRSGX_TSKIP_STREAM_PTR_DWORDS_MASK, y);

					pairs++;
					objs++;
					ptr_min = p < ptr_min ? p : ptr_min;
					ptr_max = p > ptr_max ? p : ptr_max;
					for (int o = -range; o <= range; o++) {
						u32 m;

						if (!pvrsgx_tskip_pb_word(s, s->pb_base + (p + o) * 4u, &m))
							continue;
						for (u32 d = 0; d < n; d++) {
							const u32 *dw = s->trailer + PVRSGX_TSKIP_TR_HEADER_WORDS +
									d * PVRSGX_TSKIP_DR_WORDS;

							hit_sec[o + range] += m == dw[PVRSGX_TSKIP_DR_PDS_SECONDARY];
							hit_pri[o + range] += m == dw[PVRSGX_TSKIP_DR_PDS_PRIMARY];
							hit_pctl[o + range] += m == dw[PVRSGX_TSKIP_DR_PDS_PCTL];
						}
					}
					i++;
					continue;
				}
				words_other++;
				if (n_other < ARRAY_SIZE(other_sample))
					other_sample[n_other++] = x;
				break;
			}
		}
	}
	printf("entries: %u outside, %u empty (b10), %u with a stream (%u outside the window); "
	       "streams: %u heads, %u end words, %u object entries, %u other words",
	       forms_w0[0], forms_w0[1], forms_w0[2], nostream, heads, terms, pairs, words_other);
	for (u32 i = 0; i < n_other; i++)
		printf(" %08x", other_sample[i]);
	printf("\nobject pointers: %u, dwords 0x%x-0x%x\n", objs, ptr_min, ptr_max);
	printf("marker test (offset: objects whose word there equals a draw's secondary/pctl/primary):");
	for (int o = -range; o <= range; o++)
		if (hit_sec[o + range] || hit_pri[o + range] || hit_pctl[o + range])
			printf(" %d:%u/%u/%u", o, hit_sec[o + range], hit_pctl[o + range],
			       hit_pri[o + range]);
	printf("\n");
}


/* ---- the tail-pointer check: each tile's tail words (Morton order of the tile in its core's
 * array, x in the even bits), word 0's block (b0-21, 64-byte units from the request base)
 * against the entry's stream block, b22-31 the words used in that block; the shapes of the
 * one-block streams (H head, O object word b30, P pointer b26, D other, T the end word) */
#define SHAPE_MAX	40
#define SHAPES_MAX	64
static u32 morton(u32 x, u32 y)
{
	u32 m = 0;

	for (u32 b = 0; b < 16; b++)
		m |= ((x >> b) & 1) << (2 * b) | ((y >> b) & 1) << (2 * b + 1);
	return m;
}

static char word_class(u32 w)
{
	if (w == PVRSGX_TSKIP_STREAM_TERM_RAW)
		return 'T';
	if (w >> 31)
		return 'H';
	if (w >> 30)
		return 'O';
	if (w & PVRSGX_TSKIP_STREAM_PTR_FLAG)
		return 'P';
	return 'D';
}

static void chain(const struct rec *r, const struct pvrsgx_tskip_scene *s)
{
	static char shapes[SHAPES_MAX][SHAPE_MAX + 1];
	static u32 shape_n[SHAPES_MAX], n_shapes;
	u32 one = 0, multi = 0, endok = 0, endbad = 0, tailx = 0, used_hist[64] = {0};
	u32 core_bytes = r->h[PVRSGX_TSKIP_CAP_TAIL_CORE_BYTES], shown = 0;

	n_shapes = 0;
	memset(shape_n, 0, sizeof(shape_n));
	for (u32 c = 0; c < s->ncores; c++)
		for (u32 e = 0; e < s->entries; e++) {
			u32 w0 = r->rgn[c][e * 3], w1 = r->rgn[c][e * 3 + 1], x, y, i, t0, t1, used, k;
			char sh[SHAPE_MAX + 1];

			if (w0 & (PVRSGX_TSKIP_RGN_W0_OUTSIDE_FLAG | PVRSGX_TSKIP_RGN_W0_EMPTY_FLAG))
				continue;
			x = ((w0 >> 16) & 0xff) / 2;
			y = (w0 & 0xff) / 2;
			k = morton(x, y);
			if ((k * 2 + 1) * 4 >= core_bytes) {
				tailx++;
				continue;
			}
			t0 = r->tail[c * core_bytes / 4 + k * 2];
			t1 = r->tail[c * core_bytes / 4 + k * 2 + 1];
			used = t0 >> 22;
			used_hist[used & 63]++;
			if ((t0 & GENMASK(21, 0)) != w1 >> 6) {
				multi++;
				if (shown++ < 6) {
					printf("multi: core %u tile %u,%u w1 %08x tail %08x %08x; first block:", c, x, y,
					       w1, t0, t1);
					for (i = 0; i < 16; i++) {
						u32 w = 0;

						pvrsgx_tskip_pb_word(s, s->pb_base + w1 + 4 * i, &w);
						printf(" %08x", w);
					}
					printf("; last block:");
					for (i = 0; i < 16; i++) {
						u32 w = 0;

						pvrsgx_tskip_pb_word(s, s->pb_base + ((t0 & GENMASK(21, 0)) << 6) + 4 * i, &w);
						printf(" %08x", w);
					}
					printf("\n");
				}
				continue;
			}
			one++;
			for (i = 0; i <= used && i < SHAPE_MAX; i++) {
				u32 w = 0;

				pvrsgx_tskip_pb_word(s, s->pb_base + w1 + 4 * i, &w);
				sh[i] = word_class(w);
			}
			sh[i] = 0;
			if (i && sh[i - 1] == 'T')
				endok++;
			else
				endbad++;
			for (k = 0; k < n_shapes && strcmp(shapes[k], sh); k++)
				;
			if (k == n_shapes && n_shapes < SHAPES_MAX)
				strcpy(shapes[n_shapes++], sh);
			if (k < SHAPES_MAX)
				shape_n[k]++;
		}
	printf("tails: %u one-block streams (%u end word right after the used words, %u not), %u chained, "
	       "%u beyond the tail array; used words:", one, endok, endbad, multi, tailx);
	for (u32 i = 0; i < 64; i++)
		if (used_hist[i])
			printf(" %u:%u", i, used_hist[i]);
	printf("\nshapes:");
	for (u32 k = 0; k < n_shapes; k++)
		printf(" %s:%u", shapes[k], shape_n[k]);
	printf("\n");
}

/* ---- the address-order test of a cheaper marker: are a scene's objects laid out draw by
 * draw, so that each draw's objects fill one pointer range? Every pointer in the streams'
 * first blocks, its draw by the PDS search; sorted by pointer, the draws must not go down. */
#define ORDER_OBJS_MAX	(1u << 16)
struct order_obj {
	u32 ptr;
	int draw;
};

static int order_cmp(const void *a, const void *b)
{
	const struct order_obj *x = a, *y = b;

	return x->ptr < y->ptr ? -1 : x->ptr > y->ptr;
}

static void order(const struct pvrsgx_tskip_scene *s, const struct rec *r, u32 *lo, u32 *hi)
{
	static struct order_obj o[ORDER_OBJS_MAX];
	static struct pvrsgx_tskip_obj_cache oc;
	struct pvrsgx_tskip_line l;
	u32 n = 0, uniq = 0, down = 0, none = 0;
	u32 nd = s->trailer_words ? s->trailer[PVRSGX_TSKIP_TR_N_DRAWS] : 0;
	int prev = -1;

	memset(&l, 0, sizeof(l));
	for (u32 c = 0; c < s->ncores; c++)
		for (u32 e = 0; e < s->entries; e++) {
			u32 w0 = r->rgn[c][e * 3], w1 = r->rgn[c][e * 3 + 1];

			if (w0 & (PVRSGX_TSKIP_RGN_W0_OUTSIDE_FLAG | PVRSGX_TSKIP_RGN_W0_EMPTY_FLAG))
				continue;
			for (u32 i = 1; i < PVRSGX_TSKIP_STREAM_WORDS_MAX && n < ORDER_OBJS_MAX; i++) {
				u32 w;

				if (!pvrsgx_tskip_pb_word(s, s->pb_base + w1 + 4 * i, &w) ||
				    w == PVRSGX_TSKIP_STREAM_TERM_RAW)
					break;
				if ((w & PVRSGX_TSKIP_STREAM_CLASS_MASK) || !(w & PVRSGX_TSKIP_STREAM_PTR_FLAG))
					continue;
				o[n++].ptr = FIELD_GET(PVRSGX_TSKIP_STREAM_PTR_DWORDS_MASK, w);
			}
		}
	qsort(o, n, sizeof(*o), order_cmp);
	for (u32 i = 0; i < nd && i < PVRSGX_TSKIP_DRAWS_MAX; i++) {
		lo[i] = ~0u;
		hi[i] = 0;
	}
	for (u32 i = 0; i < n; i++) {
		if (i && o[i].ptr == o[i - 1].ptr)
			continue;
		uniq++;
		memset(&oc, 0, sizeof(oc));
		o[i].draw = pvrsgx_tskip_object_draw(s, o[i].ptr, &oc, &l);
		if (o[i].draw < 0) {
			none++;
			continue;
		}
		if (o[i].draw < prev)
			down++;
		prev = o[i].draw;
		lo[o[i].draw] = o[i].ptr < lo[o[i].draw] ? o[i].ptr : lo[o[i].draw];
		hi[o[i].draw] = o[i].ptr > hi[o[i].draw] ? o[i].ptr : hi[o[i].draw];
	}
	printf("order: %u pointers, %u distinct, %u of no draw found, %u steps down in draw by address; ranges:",
	       n, uniq, none, down);
	for (u32 i = 0; i < nd && i < PVRSGX_TSKIP_DRAWS_MAX; i++)
		printf(" d%u 0x%x-0x%x", i, lo[i], hi[i]);
	printf("\n");
}

int main(int argc, char **argv)
{
	s32 mark = PVRSGX_TSKIP_MARK_SEARCH_DEFAULT;

	int range = RANGE_DEFAULT, dump = 0, opt;
	int quiet = 0, repeat = 1;
	long peek = -1;
	long find = -1;
	struct pvrsgx_tskip_hist hist;

	memset(&hist, 0, sizeof(hist));
	while ((opt = getopt(argc, argv, "m:d:s:p:f:qr:")) != -1) {
		switch (opt) {
		case 'm': mark = atoi(optarg); break;
		case 'd': dump = atoi(optarg); break;
		case 's': range = atoi(optarg); break;
		case 'p': peek = strtol(optarg, NULL, 0); break;
		case 'f': find = strtoul(optarg, NULL, 16); break;
		case 'q': quiet = 1; break;
		case 'r': repeat = atoi(optarg); break;
		default:
			fprintf(stderr, "usage: %s [-m SEARCH] [-d TILES] [-s RANGE] [-p DWORDS | -f WORD] CAPTURE...\n",
				argv[0]);
			return 2;
		}
	}
	if (range < 0 || range > RANGE_MAX)
		range = RANGE_DEFAULT;
	printf("# line: %s\n", PVRSGX_TSKIP_LINE_HEADER);
	for (int a = optind; a < argc; a++) {
		FILE *f = fopen(argv[a], "rb");
		size_t len, off = 0;
		u8 *buf;

		if (!f) {
			perror(argv[a]);
			return 1;
		}
		fseek(f, 0, SEEK_END);
		len = ftell(f);
		fseek(f, 0, SEEK_SET);
		buf = malloc(len);
		if (!buf || fread(buf, 1, len, f) != len) {
			fprintf(stderr, "%s: read failed\n", argv[a]);
			return 1;
		}
		fclose(f);
		for (int rep = 0; rep < (repeat > 0 ? repeat : 1); rep++)
		for (off = 0; off < len;) {
			struct rec r;
			struct pvrsgx_tskip_scene s;
			struct pvrsgx_tskip_line l;
			char line[PVRSGX_TSKIP_LINE_CHARS];
			u64 t0, t1;

			if (split(buf + off, len - off, &r)) {
				fprintf(stderr, "%s: a bad record at 0x%zx\n", argv[a], off);
				break;
			}
			scene_of(&r, &s, mark);
			if (find >= 0) {
				u32 cnt = 0;

				for (u32 i = 0; i < s.pb_bytes / 4; i++) {
					u32 x;

					memcpy(&x, s.pb + i * 4, 4);
					if (x != (u32)find)
						continue;
					if (cnt++ < 3) {
						printf("find scene %u at dwords 0x%x:", r.h[PVRSGX_TSKIP_CAP_SCENE],
						       (s.pb_va - s.pb_base) / 4 + i);
						for (u32 k = i >= 24 ? i - 24 : 0; k < i + 3 && k < s.pb_bytes / 4; k++) {
							memcpy(&x, s.pb + k * 4, 4);
							printf(" %08x", x);
						}
						printf("\n");
					}
				}
				printf("find scene %u: %u\n", r.h[PVRSGX_TSKIP_CAP_SCENE], cnt);
				off += r.h[PVRSGX_TSKIP_CAP_BYTES];
				continue;
			}
			if (peek >= 0) {
				printf("peek scene %u dwords 0x%lx:", r.h[PVRSGX_TSKIP_CAP_SCENE], peek);
				for (int i = -4; i < 20; i++) {
					u32 x = 0;

					pvrsgx_tskip_pb_word(&s, s.pb_base + (u32)(peek + i) * 4u, &x);
					printf("%s%08x", i ? " " : " [", x);
					if (!i)
						printf("]");
				}
				printf("\n");
				off += r.h[PVRSGX_TSKIP_CAP_BYTES];
				continue;
			}
			static u32 lo[PVRSGX_TSKIP_DRAWS_MAX], hi[PVRSGX_TSKIP_DRAWS_MAX];
			static struct pvrsgx_tskip_hist hist_r;

			if (!quiet) {
			study(&r, &s, range, dump);
			chain(&r, &s);
			order(&s, &r, lo, hi);

				struct pvrsgx_tskip_scene s2 = s;
				struct pvrsgx_tskip_line l2;

				memset(&l2, 0, sizeof(l2));
				s2.range_lo = lo;
				s2.range_hi = hi;
				pvrsgx_tskip_walk(&s2, &hist_r, &l2);
				l2.scene = r.h[PVRSGX_TSKIP_CAP_SCENE];
				pvrsgx_tskip_line_print(line, sizeof(line), &l2);
				printf("line-range: %s\n", line);
			}
			memset(&l, 0, sizeof(l));
			t0 = tskip_now_ns();
			t1 = pvrsgx_tskip_walk(&s, &hist, &l);
			l.scene = r.h[PVRSGX_TSKIP_CAP_SCENE];
			l.walk_ns = t1 - t0;
			l.total_ns = tskip_now_ns() - t0;
			pvrsgx_tskip_line_print(line, sizeof(line), &l);
			printf("line: %s\n", line);
			off += r.h[PVRSGX_TSKIP_CAP_BYTES];
			(void)rd;
		}
		free(buf);
	}
	pvrsgx_tskip_hist_free(&hist);
	return 0;
}
