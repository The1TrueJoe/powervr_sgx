// SPDX-License-Identifier: MIT
/* Copyright © 2026 Joseph Telaak */

/*
 * A real frame through powervr_sgx: tools/gen's frame builder (sgxgen, built
 * with -DSGXGEN_DRM) records a clear and a triangle, and one SUBMIT_JOBS render
 * job draws it. The pixels are checked against what the frame should contain.
 *
 *   powervr_sgx_frame [-v] [-k kicks] [-n frames] [-q depth] [-s WxH] [-c contexts] [-C]
 *                     [-o out.bgra] [-P -F fd [-b first]]
 *
 * -k 2 (default except on SGX531) records the scene as two TA kicks, the stream and then the
 * terminate words; -k 1 as one kick that also renders. -r gives every frame a
 * new render target (RT dataset). -c N draws the frames round robin on N render
 * contexts in the same VM; -C replaces the context after every frame (same VM).
 * -q N submits each frame's render N times in one SUBMIT_JOBS, so N jobs queue
 * behind each other on the same RT dataset and run back to back.
 * -D prints debugfs "render_before" (with powervr_sgx.snapshot=1, the
 * structures as the last kick was written) and "render" (what the microkernel
 * left in them) after every frame; SGXGEN_DUMP_PROGS=1 adds the client's 3D
 * programs.
 *
 * On SGX531, use -P to check and print each pixel in a square frame and
 * count bad guard words. -b sets the first frame number for independent
 * launches. -F borrows a render-node file kept open by a supervisor until
 * physical power-off. Use fresh targets and keep all published allocations.
 *
 * Exit 0 when every frame's pixels are right.
 */
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>

#include "sgxgen.h"

static void dump_file(const char *name, const char *title, unsigned f)
{
	char path[128], line[512];
	FILE *fp;

	snprintf(path, sizeof path, "/sys/kernel/debug/dri/128/%s", name);
	fp = fopen(path, "r");
	if (!fp)
		return;
	printf("== %s frame %u\n", title, f + 1);
	while (fgets(line, sizeof line, fp))
		fputs(line, stdout);
	fclose(fp);
}

static void dump_render(unsigned f)
{
	usleep(100000);
	dump_file("render_before", "before the 3D of", f);
	dump_file("render", "after", f);
}

/* The mapped RT structures after a render, read straight from the client's BOs
 * (works with no render debugfs). Fields and format match tools/gen dump_after /
 * dump64.txt, so a 530 result diffs 1:1 against the 64x64 reference. rgn0/1 and
 * tailptr are the "did the TA emit tiles" signal. */
static void dump_bo(const char *name, const struct sgx_bo *b, uint32_t words)
{
	/* Kernel-owned structures (e.g. region headers) are not client-mapped. */
	if (!b->map) {
		printf("%s @ 0x%08x: <not client-mapped>\n", name, b->va);
		return;
	}
	printf("%s @ 0x%08x:", name, b->va);
	for (uint32_t i = 0; i < words; i++)
		printf("%s%08x", i % 8 ? " " : "\n  ", b->map[i]);
	putchar('\n');
}

static void dump_rt(const struct sgx_surface *s)
{
	printf("== RT structures after render\n");
	dump_bo("rtdata", &s->rtdata, (2 * 0x38 + 0x18) / 4);
	dump_bo("rtword", &s->rtword, 1);
	dump_bo("entword0", &s->entword[0], 1);
	dump_bo("entword1", &s->entword[1], 1);
	dump_bo("rgn0", &s->rgn[0], 0x60 / 4);
	dump_bo("rgn1", &s->rgn[1], 0x60 / 4);
	dump_bo("tailptr", &s->tailptr, 0x40 / 4);
	dump_bo("hwsync", &s->hwsync, 0x28 / 4);
}

/* The frame's render, depth times back to back in one SUBMIT_JOBS, then a wait. */
static int flush_deep(struct sgx_ctx *c, unsigned depth, unsigned timeout_ms)
{
	static struct sgx_job js[64];
	static struct drm_powervr_sgx_job jj[64];
	struct drm_powervr_sgx_ioctl_submit_jobs_args sj = {
		.jobs = { .stride = sizeof(jj[0]), .count = depth, .array = (uintptr_t)jj },
	};
	uint32_t h = c->syncobj;
	struct drm_syncobj_wait w = { .handles = (uintptr_t)&h, .count_handles = 1 };
	struct timespec ts;
	int e;

	for (unsigned q = 0; q < depth; q++) {
		sgx_render_job(c, &js[q]);
		jj[q] = js[q].job;
	}
	if (ioctl(c->dev->fd, DRM_IOCTL_POWERVR_SGX_SUBMIT_JOBS, &sj)) {
		e = -errno;
		fprintf(stderr, "powervr_sgx_frame: SUBMIT_JOBS: %d (job %d)\n", e, (int)sj.failed_index);
		return e;
	}
	clock_gettime(CLOCK_MONOTONIC, &ts);
	w.timeout_nsec = ts.tv_sec * 1000000000ll + ts.tv_nsec +
			 (int64_t)timeout_ms * depth * 1000000;
	return ioctl(c->dev->fd, DRM_IOCTL_SYNCOBJ_WAIT, &w) ? -errno : 0;
}

static uint32_t px(const struct sgx_surface *s, unsigned x, unsigned y)
{
	return s->color.map[y * s->stride + x];
}

/* The triangle has a horizontal base and slope +/-2. Use doubled
 * pixel centers so there are no edge ties for sizes divisible by four. */
static int pixels(const struct sgx_surface *s, unsigned frame, int dx, uint32_t bg, uint32_t fg,
		  uint32_t guard)
{
	unsigned bad = 0, guards = 0, size = s->color.size / 4;
	const volatile uint32_t *map = s->color.map;
	int w = s->w;

	__atomic_thread_fence(__ATOMIC_ACQUIRE);
	printf("FRAME %u VA %08x WIDTH %u STRIDE %u WORDS %u SHIFT %d BG %08x FG %08x GUARD %08x\n",
	       frame, s->color.va, s->w, s->stride, size, dx, bg, fg, guard);
	for (unsigned i = 0; i < size; i++) {
		int x = i % s->stride, y = i / s->stride;
		uint32_t v = map[i];

		if (x >= w || y >= w) {
			guards += v != guard;
			continue;
		}
		int dy = 2 * y + 1 - w / 2;
		int inside = dy < w && 2 * abs(2 * x + 1 - w - 2 * dx) < dy;

		if (x == 0)
			printf("ROW %u %d", frame, y);
		printf(" %08x", v);
		if (x == w - 1)
			putchar('\n');
		bad += v != (inside ? fg : bg);
	}
	printf("CHECK %u MISMATCH %u GUARDS %u BAD %u\n",
	       frame, bad, size - s->w * s->h, guards);
	return bad || guards;
}

static int number(const char *arg, unsigned max, unsigned *out)
{
	char *end;
	unsigned long n;

	errno = 0;
	n = strtoul(arg, &end, 0);
	if (errno || *arg < '0' || *arg > '9' || *end || n > max)
		return -EINVAL;
	*out = n;
	return 0;
}

int main(int argc, char **argv)
{
	struct sgx_state st = { .front = SGX_CCW };
	float clear[4] = { 0, 0, 0.5f, 1 };
	const float tri[6] = { -0.5f, -0.5f, 0.5f, -0.5f, 0, 0.5f };
	unsigned w = 256, h = 256, frames = 1, bad = 0;
	const char *out = NULL;
	struct sgx_shader *vss[8], *fss[8];
	struct sgx_surface *ss[8], *s = NULL;
	struct sgx_ctx *cs[8], *c;
	struct sgx_dev dev;
	int opt, e, verbose = 0, kicks = 0, fresh = 0, dump = 0, nctx = 1, renew = 0;
	unsigned depth = 1, start = 0, value;
	int readback = 0, fd = -1;

	while ((opt = getopt(argc, argv, "vDrCPF:b:c:k:n:q:s:o:")) != -1) {
		switch (opt) {
		case 'P': readback = 1; break;
		case 'F':
			if (number(optarg, INT_MAX, &value))
				return 2;
			fd = value;
			break;
		case 'b':
			if (number(optarg, UINT_MAX, &start))
				return 2;
			break;
		case 'v': verbose = 1; break;
		case 'k':
			if (number(optarg, 2, &value) || !value)
				return 2;
			kicks = value;
			break;
		case 'r': fresh = 1; break;	/* a new RT dataset every frame */
		case 'D': dump = 1; break;
		case 'c':
			if (number(optarg, 8, &value) || !value)
				return 2;
			nctx = value;
			break;
		case 'C': renew = 1; break;	/* a new context every frame */
		case 'q':
			if (number(optarg, 64, &depth) || !depth)
				return 2;
			break;
		case 'n':
			if (number(optarg, UINT_MAX, &frames) || !frames)
				return 2;
			break;
		case 's': {
			char tail;

			if (sscanf(optarg, "%4ux%4u%c", &w, &h, &tail) != 2 || !w || !h ||
			    w > 2048 || h > 2048)
				return 2;
			break;
		}
		case 'o': out = optarg; break;
		default:
			fprintf(stderr, "usage: powervr_sgx_frame [-v] [-D] [-P -F fd [-b first]] "
				"[-r] [-C] [-c contexts] [-k kicks] [-n frames] [-q depth] "
				"[-s WxH] [-o out]\n");
			return 2;
		}
	}
	if (optind != argc || readback != (fd >= 0) || (start && !readback))
		return 2;
	if (readback) {
		if (w != h || w < 16 || w % 16 || w > 1024 || frames > 64 ||
		    start > UINT_MAX - (frames - 1) || renew || depth != 1 || nctx != 1 || kicks == 2)
			return 2;
		setvbuf(stdout, NULL, _IOLBF, 0);
		fresh = 1;
	}
	if ((e = readback ? sgx_dev_open_fd(&dev, fd) : sgx_dev_open(&dev, NULL, NULL))) {
		fprintf(stderr, "powervr_sgx_frame: open: %d\n", e);
		return 77;
	}
	dev.verbose = verbose;
	if (!kicks)
		kicks = dev.sgx531 ? 1 : 2;
	if (readback != dev.sgx531) {
		fprintf(stderr, "SGX531 requires -P -F fd with a retained render file\n");
		return 2;
	}
	for (int i = 0; i < nctx; i++) {
		cs[i] = sgx_ctx_create(&dev);
		cs[i]->ta_kicks = kicks;
		ss[i] = sgx_surface_create(cs[i], w, h, 0);
		vss[i] = sgx_shader_builtin(cs[i], SGX_VS_XY);
		fss[i] = sgx_shader_builtin(cs[i], SGX_FS_UNIFORM);
		sgx_ctx_mark(cs[i]);
	}

	for (unsigned n = 0; n < frames; n++) {
		unsigned f = start + n;
		int i = n % nctx;
		/* each frame a different triangle color, so a stale frame cannot pass */
		struct sgx_draw d = {
			.prim = SGX_TRIANGLES, .count = 3, .verts = tri, .state = &st,
			.color = { f & 1 ? 1.0f : 0, 1, 0, 1 },
		};
		uint32_t want_tri = f & 1 ? 0xffffff00 : 0xff00ff00, want_bg = 0xff000080;
		uint32_t center, corner, guard = 0xa55ac000 | (f & 0x3fff);
		int dx = 0;

		if (readback) {
			dx = (int)((f % 5 * 3 + 2) % 5) - 2;
			st.vp_x = dx;
			st.vp_w = w;
			st.vp_h = h;
			want_bg |= (f & 255) << 16;
			want_tri |= (17 * f) & 255;
			clear[0] = (f & 255) / 255.0f;
			d.color[2] = ((17 * f) & 255) / 255.0f;
		}
		if (renew && n) {
			sgx_surface_destroy(cs[i], ss[i]);
			sgx_ctx_destroy(cs[i]);
			cs[i] = sgx_ctx_create(&dev);
			cs[i]->ta_kicks = kicks;
			ss[i] = sgx_surface_create(cs[i], w, h, 0);
			vss[i] = sgx_shader_builtin(cs[i], SGX_VS_XY);
			fss[i] = sgx_shader_builtin(cs[i], SGX_FS_UNIFORM);
			sgx_ctx_mark(cs[i]);
		} else if (fresh && n) {
			if (!readback)
				sgx_surface_destroy(cs[i], ss[i]);
			ss[i] = sgx_surface_create(cs[i], w, h, 0);
		}
		c = cs[i];
		s = ss[i];
		d.vs = vss[i];
		d.fs = fss[i];
		if (readback) {
			for (unsigned word = 0; word < s->color.size / 4; word++)
				s->color.map[word] = guard;
		} else {
			memset(s->color.map, 0, s->stride * h * 4);
		}
		sgx_set_framebuffer(c, s);
		sgx_clear(c, clear, 1.0f);
		/* SGXGEN_CLEAR_ONLY (bring-up): the clear alone, so the center wants the clear color */
		if (getenv("SGXGEN_CLEAR_ONLY"))
			want_tri = want_bg;
		else if ((e = sgx_draw(c, &d))) {
			fprintf(stderr, "powervr_sgx_frame: draw: %d\n", e);
			return 1;
		}
		e = depth > 1 ? flush_deep(c, depth, 2000) : sgx_flush(c, 2000);
		center = px(s, w / 2, h / 2);
		corner = px(s, 2, 2);
		printf("frame %u: render %s, center %08x (want %08x), corner %08x (want %08x)\n", f,
		       e ? "FAILED" : "done", center, want_tri, corner, want_bg);
		int mismatch = readback ? pixels(s, f, dx, want_bg, want_tri, guard) :
			       center != want_tri || corner != want_bg;
		if (e || mismatch)
			bad++;
		if (dump)
			dump_rt(s);
		/* In retained mode, even a completed frame keeps all its storage. */
		if (!readback)
			sgx_ctx_rewind(c);
		if (dump)
			dump_render(f);
		if (readback && bad)
			return 1;
	}

	if (out) {
		FILE *fp = fopen(out, "wb");

		if (fp) {
			fwrite(s->color.map, 4, (size_t)s->stride * h, fp);
			fclose(fp);
		}
	}
	if (!readback) {
		for (int i = 0; i < nctx; i++) {
			sgx_surface_destroy(cs[i], ss[i]);
			sgx_ctx_destroy(cs[i]);
		}
		sgx_dev_close(&dev);
	}
	printf("%u/%u frames right\n", frames - bad, frames);
	return bad ? 1 : 0;
}
