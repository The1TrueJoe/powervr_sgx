// SPDX-License-Identifier: MIT
// Copyright © 2026 Andrew Haines
/*
 * scanout_tiles: what the display really scans out, tile by tile.
 *
 *   scanout_tiles grab [-D CARD] [-c CRTC_INDEX] [-t SECONDS] [-w] -o FILE
 *   scanout_tiles check [-r TOLERANCE] [-k RGB] [-a] [-v] FILE
 *   scanout_tiles thumbs FILE DIR
 *   scanout_tiles stamps [-v] FILE
 *
 * grab: at every vblank of the CRTC, the framebuffer on its primary plane (GETCRTC's fb,
 * GETFB2's handle, mapped as a dumb buffer or else through its dma-buf) is sampled at the
 * center of every 32 x 32 render tile, and one record per vblank goes to FILE: the time, the
 * vblank sequence, the fb id, the size and the tile samples (XRGB, top row first). The card
 * is opened before the compositor and its master dropped at once, so the compositor still
 * becomes master. Run as root (GETFB2 hands out handles to CAP_SYS_ADMIN). Nothing is written
 * to the display device.
 *
 * GETCRTC names the fb of the last commit, not the one being scanned out: a nonblocking commit
 * swaps the plane's state at once, then waits for the fb's write fences before the display
 * takes it. So each record also holds the fb's fence state when sampled; a "write-busy" record
 * is a buffer still being rendered that the display can't show yet. With -w, such a buffer is
 * sampled again the moment its write fences signal ("at-signal"): the first the display can
 * show, so tiles still wrong then were not written when the render was reported done.
 * -o should be on tmpfs: 16 KiB a vblank to an SD card can block the recorder for seconds.
 *
 * check: for a client that clears the whole window to one color a frame (glmark2's clear
 * scene), every tile of a scanned-out frame should hold the same color. Per record: the
 * tiles that differ from the frame's most common color by more than TOLERANCE in any
 * channel ("wrong tiles"), their bounding box, and with -v a map of them. With -k RGB (hex) the
 * wrong tiles are instead those within TOLERANCE of that color: -k 000000 counts the black of
 * a buffer's pages never rendered, for any client that draws no pure black. Key mode counts from the
 * first frame with no tile of the key color (the compositor's black start before it), up to the first
 * frame wholly of it (the client gone). Write-busy records are left out of the counts (only
 * "pending" in the summary) unless -a. A summary line at
 * the end. Records with no fb (before the compositor's first flip) are skipped.
 *
 * thumbs: each distinct frame's samples as a 64 x 48 PPM, DIR/NNNN.ppm, for looking at.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include <drm/drm.h>
#include <drm/drm_mode.h>

#define TILE_PX		32u	/* a render tile, SGX544_TILE_PX */
#define TILES_X_MAX	64u	/* 2048 px */
#define TILES_Y_MAX	64u
#define DEFAULT_CARD	"/dev/dri/card1"
#define DEFAULT_SECONDS	12u
#define CRTCS_MAX	8u
#define NS_PER_S	1000000000ull
#define NS_PER_MS	1000000ull
#define POLL_FALLBACK_US	4000u	/* no vblank events: poll this often */
#define XRGB_RGB_MASK	0x00ffffffu
#define CHANNEL_BITS	8u
#define CHANNEL_MAX	0xffu
#define CHANNELS	3u
#define RECORD_MAGIC	0x544c4b46u	/* "FKLT" */
#define DIR_MODE	0755

struct record {
	uint32_t magic;
	uint32_t fb_id;		/* 0: none on the plane */
	uint64_t t_ns;		/* CLOCK_MONOTONIC */
	uint32_t vbl_seq;
	uint16_t w, h;		/* the fb's size in px */
	uint16_t tiles_x, tiles_y;
	uint32_t map_kind;	/* MAP_KIND_MASK: 0 none, 1 dumb, 2 dma-buf, 3 failed; and the FENCE_ flags */
	uint32_t px[TILES_Y_MAX * TILES_X_MAX];
};

enum { MAP_NONE, MAP_DUMB, MAP_DMABUF, MAP_FAILED_KIND };

/* map_kind: the kind, and the fb's dma-buf fences when sampled (poll: POLLIN waits for its write
 * fences, POLLOUT for all of them) */
#define MAP_KIND_MASK	0xffu
#define FENCE_WRITE_BUSY_SHIFT	8
#define FENCE_WRITE_BUSY_FLAG	(1u << FENCE_WRITE_BUSY_SHIFT)
#define FENCE_ANY_BUSY_SHIFT	9
#define FENCE_ANY_BUSY_FLAG	(1u << FENCE_ANY_BUSY_SHIFT)
#define FENCE_UNKNOWN_SHIFT	10
#define FENCE_UNKNOWN_FLAG	(1u << FENCE_UNKNOWN_SHIFT)
#define FENCE_AT_SIGNAL_SHIFT	11
#define FENCE_AT_SIGNAL_FLAG	(1u << FENCE_AT_SIGNAL_SHIFT)	/* sampled the moment its write fences signalled (grab -w) */
#define FENCE_WAIT_MS_MAX	500	/* grab -w: the longest wait for a write fence */
/* map_kind: the plane sampled (its index in GETPLANERESOURCES; PLANE_INDEX_VAL_CRTC: GETCRTC's
 * fb, no plane covered the mode) and how many of the CRTC's planes had an fb */
#define PLANE_INDEX_SHIFT	16
#define PLANE_INDEX_MASK	0xffu
#define PLANE_INDEX_VAL_CRTC	0xffu
#define PLANES_ON_SHIFT		24
#define PLANES_ON_MASK		0xfu
#define PLANES_MAX		32u
#define FB_PLANES_MAX		4u	/* drm_mode_fb_cmd2's handles */

static uint64_t
now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * NS_PER_S + (uint64_t)ts.tv_nsec;
}

static int
xioctl(int fd, unsigned long req, void *arg)
{
	int r;

	do
		r = ioctl(fd, req, arg);
	while (r == -1 && (errno == EINTR || errno == EAGAIN));
	return r;
}

static void
gem_close(int fd, uint32_t handle)
{
	struct drm_gem_close c = { .handle = handle };

	if (handle)
		xioctl(fd, DRM_IOCTL_GEM_CLOSE, &c);
}

/* the fb's pixels mapped read-only: as a dumb buffer, else through a dma-buf */
static void *
map_fb(int fd, uint32_t handle, size_t bytes, uint32_t *kind)
{
	struct drm_mode_map_dumb md = { .handle = handle };
	void *p;

	if (!xioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &md)) {
		p = mmap(NULL, bytes, PROT_READ, MAP_SHARED, fd, (off_t)md.offset);
		if (p != MAP_FAILED) {
			*kind = MAP_DUMB;
			return p;
		}
	}
	struct drm_prime_handle ph = { .handle = handle, .flags = DRM_CLOEXEC, .fd = -1 };

	if (!xioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &ph)) {
		p = mmap(NULL, bytes, PROT_READ, MAP_SHARED, ph.fd, 0);
		close(ph.fd);
		if (p != MAP_FAILED) {
			*kind = MAP_DMABUF;
			return p;
		}
	}
	*kind = MAP_FAILED_KIND;
	return NULL;
}

/* the fb's size, 0 when it has none */
static int
fb_size(int fd, uint32_t fb_id, uint32_t *w, uint32_t *h)
{
	struct drm_mode_fb_cmd2 f = { .fb_id = fb_id };

	if (!fb_id || xioctl(fd, DRM_IOCTL_MODE_GETFB2, &f))
		return 0;
	for (unsigned i = 0; i < FB_PLANES_MAX; i++)
		if (f.handles[i] && (i == 0 || f.handles[i] != f.handles[0]))
			gem_close(fd, f.handles[i]);
	*w = f.width;
	*h = f.height;
	return 1;
}

/*
 * The fb the CRTC shows: the topmost of its planes (the highest index: the planes' default
 * order) whose fb covers the mode, as a compositor may put a fullscreen client on an overlay
 * plane; else GETCRTC's (the primary's). *where: the PLANE_ fields.
 */
static uint32_t
scanout_fb(int fd, uint32_t crtc_id, uint32_t *where)
{
	struct drm_mode_crtc c = { .crtc_id = crtc_id };
	uint32_t planes[PLANES_MAX], fb = 0, on = 0, idx = PLANE_INDEX_VAL_CRTC;
	struct drm_mode_get_plane_res pr = { 0 };

	if (xioctl(fd, DRM_IOCTL_MODE_GETCRTC, &c))
		return 0;
	if (!xioctl(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pr) && pr.count_planes) {
		if (pr.count_planes > PLANES_MAX)
			pr.count_planes = PLANES_MAX;
		pr.plane_id_ptr = (uintptr_t)planes;
		if (xioctl(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pr))
			pr.count_planes = 0;
		for (unsigned i = 0; i < pr.count_planes && i < PLANES_MAX; i++) {
			struct drm_mode_get_plane p = { .plane_id = planes[i] };
			uint32_t w, h;

			if (xioctl(fd, DRM_IOCTL_MODE_GETPLANE, &p) || p.crtc_id != crtc_id ||
			    !p.fb_id)
				continue;
			on++;
			if (c.mode_valid && fb_size(fd, p.fb_id, &w, &h) &&
			    w >= c.mode.hdisplay && h >= c.mode.vdisplay) {
				fb = p.fb_id;
				idx = i;
			}
		}
	}
	if (!fb)
		fb = c.fb_id;
	if (on > PLANES_ON_MASK)
		on = PLANES_ON_MASK;
	*where = (idx & PLANE_INDEX_MASK) << PLANE_INDEX_SHIFT | on << PLANES_ON_SHIFT;
	return fb;
}

/* the fences on the buffer's dma-buf now: FENCE_ flags */
static uint32_t
fence_state(int fd, uint32_t handle)
{
	struct drm_prime_handle ph = { .handle = handle, .flags = DRM_CLOEXEC, .fd = -1 };
	uint32_t s = 0;

	if (xioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &ph))
		return FENCE_UNKNOWN_FLAG;
	struct pollfd pin = { .fd = ph.fd, .events = POLLIN };
	struct pollfd pout = { .fd = ph.fd, .events = POLLOUT };

	if (poll(&pin, 1, 0) == 0)
		s |= FENCE_WRITE_BUSY_FLAG;
	if (poll(&pout, 1, 0) == 0)
		s |= FENCE_ANY_BUSY_FLAG;
	close(ph.fd);
	return s;
}

/* until the fb's write fences signal (at most FENCE_WAIT_MS_MAX): 1 when they did */
static int
wait_write_fences(int fd, uint32_t fb_id)
{
	struct drm_mode_fb_cmd2 f = { .fb_id = fb_id };
	int done = 0;

	if (!fb_id || xioctl(fd, DRM_IOCTL_MODE_GETFB2, &f) || !f.handles[0])
		return 0;
	struct drm_prime_handle ph = { .handle = f.handles[0], .flags = DRM_CLOEXEC, .fd = -1 };

	if (!xioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &ph)) {
		struct pollfd pin = { .fd = ph.fd, .events = POLLIN };

		done = poll(&pin, 1, FENCE_WAIT_MS_MAX) > 0;
		close(ph.fd);
	}
	gem_close(fd, f.handles[0]);
	return done;
}

static void
sample(int fd, uint32_t fb_id, struct record *r)
{
	struct drm_mode_fb_cmd2 f = { .fb_id = fb_id };

	r->fb_id = fb_id;
	r->map_kind = MAP_NONE;
	if (!fb_id || xioctl(fd, DRM_IOCTL_MODE_GETFB2, &f) || !f.handles[0])
		return;
	uint32_t fences = fence_state(fd, f.handles[0]);
	size_t bytes = (size_t)f.pitches[0] * f.height + f.offsets[0];
	uint32_t kind;
	const uint8_t *p = map_fb(fd, f.handles[0], bytes, &kind);

	r->map_kind = kind;
	r->map_kind |= fences;
	r->w = (uint16_t)f.width;
	r->h = (uint16_t)f.height;
	r->tiles_x = (uint16_t)((f.width + TILE_PX - 1) / TILE_PX);
	r->tiles_y = (uint16_t)((f.height + TILE_PX - 1) / TILE_PX);
	if (r->tiles_x > TILES_X_MAX)
		r->tiles_x = TILES_X_MAX;
	if (r->tiles_y > TILES_Y_MAX)
		r->tiles_y = TILES_Y_MAX;
	if (p) {
		for (unsigned ty = 0; ty < r->tiles_y; ty++) {
			unsigned y = ty * TILE_PX + TILE_PX / 2;

			if (y >= f.height)
				y = f.height - 1;
			const uint32_t *row =
				(const uint32_t *)(p + f.offsets[0] + (size_t)y * f.pitches[0]);
			for (unsigned tx = 0; tx < r->tiles_x; tx++) {
				unsigned x = tx * TILE_PX + TILE_PX / 2;

				if (x >= f.width)
					x = f.width - 1;
				r->px[ty * TILES_X_MAX + tx] = row[x];
			}
		}
		munmap((void *)p, bytes);
	}
	gem_close(fd, f.handles[0]);
}

static int
grab(const char *card, unsigned crtc_index, unsigned seconds, const char *out, int wait_signal)
{
	int fd = open(card, O_RDWR | O_CLOEXEC);

	if (fd < 0) {
		perror(card);
		return 1;
	}
	/* never master: the compositor is */
	xioctl(fd, DRM_IOCTL_DROP_MASTER, NULL);
	/* every plane, the primary too, so a client on an overlay plane is seen */
	struct drm_set_client_cap cap = { .capability = DRM_CLIENT_CAP_UNIVERSAL_PLANES, .value = 1 };

	if (xioctl(fd, DRM_IOCTL_SET_CLIENT_CAP, &cap))
		perror("UNIVERSAL_PLANES");

	FILE *o = fopen(out, "wb");

	if (!o) {
		perror(out);
		return 1;
	}
	struct drm_mode_card_res res = { 0 };
	uint32_t crtcs[CRTCS_MAX];

	if (xioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res)) {
		perror("GETRESOURCES");
		return 1;
	}
	if (res.count_crtcs > CRTCS_MAX)
		res.count_crtcs = CRTCS_MAX;
	struct drm_mode_card_res res2 = { .count_crtcs = res.count_crtcs,
					  .crtc_id_ptr = (uintptr_t)crtcs };
	if (xioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res2) || crtc_index >= res.count_crtcs) {
		fprintf(stderr, "no crtc %u (%u)\n", crtc_index, res.count_crtcs);
		return 1;
	}
	uint32_t crtc_id = crtcs[crtc_index];
	uint64_t end = now_ns() + (uint64_t)seconds * NS_PER_S;
	struct record *r = calloc(1, sizeof(*r));
	unsigned n = 0, vbl_fail = 0, at_signal = 0;

	if (!r)
		return 1;
	fprintf(stderr, "scanout_tiles: crtc %u (id %u), %u s, to %s\n", crtc_index, crtc_id,
		seconds, out);
	while (now_ns() < end) {
		union drm_wait_vblank v = { 0 };

		v.request.type = _DRM_VBLANK_RELATIVE |
				 ((crtc_index << _DRM_VBLANK_HIGH_CRTC_SHIFT) &
				  _DRM_VBLANK_HIGH_CRTC_MASK);
		v.request.sequence = 1;
		uint32_t seq = 0;

		if (ioctl(fd, DRM_IOCTL_WAIT_VBLANK, &v)) {
			vbl_fail++;
			usleep(POLL_FALLBACK_US);
		} else {
			seq = v.reply.sequence;
		}
		memset(r, 0, sizeof(*r));
		r->magic = RECORD_MAGIC;
		r->t_ns = now_ns();
		r->vbl_seq = seq;
		uint32_t where = 0;

		sample(fd, scanout_fb(fd, crtc_id, &where), r);
		r->map_kind |= where;
		if (fwrite(r, sizeof(*r), 1, o) != 1) {
			perror("write");
			return 1;
		}
		n++;
		/* -w: a buffer committed before its render finished (GETCRTC gives the
		 * committed fb at once; the display takes it only once its write fences
		 * signal): sampled again the moment they do, what the display can show
		 * first */
		uint32_t fb_id = r->fb_id;

		if (wait_signal && (r->map_kind & FENCE_WRITE_BUSY_FLAG) &&
		    wait_write_fences(fd, fb_id)) {
			memset(r, 0, sizeof(*r));
			r->magic = RECORD_MAGIC;
			r->t_ns = now_ns();
			r->vbl_seq = seq;
			sample(fd, fb_id, r);
			r->map_kind |= where;
			r->map_kind |= FENCE_AT_SIGNAL_FLAG;
			if (fwrite(r, sizeof(*r), 1, o) != 1) {
				perror("write");
				return 1;
			}
			n++;
			at_signal++;
		}
	}
	fclose(o);
	fprintf(stderr, "scanout_tiles: %u records (%u at a write fence's signal), %u vblank waits failed\n", n,
		at_signal, vbl_fail);
	return 0;
}

static unsigned
chan_diff(uint32_t a, uint32_t b)
{
	unsigned m = 0;

	for (unsigned c = 0; c < CHANNELS; c++) {
		int d = (int)((a >> (c * CHANNEL_BITS)) & CHANNEL_MAX) -
			(int)((b >> (c * CHANNEL_BITS)) & CHANNEL_MAX);

		d = d < 0 ? -d : d;
		if ((unsigned)d > m)
			m = (unsigned)d;
	}
	return m;
}

/* the FENCE_ flags of a record's map_kind, as a word */
static const char *
fence_name(uint32_t k)
{
	if (k & FENCE_AT_SIGNAL_FLAG)
		return "at-signal";
	if (k & FENCE_UNKNOWN_FLAG)
		return "unknown";
	if (k & FENCE_WRITE_BUSY_FLAG)
		return "write-busy";
	if (k & FENCE_ANY_BUSY_FLAG)
		return "read-busy";
	return "idle";
}

/* wrong: unlike the frame's color m, or with a key color (-k), like it */
static int
tile_wrong(uint32_t px, uint32_t m, unsigned tol, int use_key)
{
	unsigned d = chan_diff(px, m);

	return use_key ? d <= tol : d > tol;
}

/* the most common color of the record's tiles */
static uint32_t
majority(const struct record *r)
{
	static uint32_t vals[TILES_X_MAX * TILES_Y_MAX];
	static unsigned cnt[TILES_X_MAX * TILES_Y_MAX];
	unsigned nv = 0, best = 0;

	for (unsigned ty = 0; ty < r->tiles_y; ty++)
		for (unsigned tx = 0; tx < r->tiles_x; tx++) {
			uint32_t v = r->px[ty * TILES_X_MAX + tx] & XRGB_RGB_MASK;
			unsigned i;

			for (i = 0; i < nv && vals[i] != v; i++)
				;
			if (i == nv) {
				vals[nv] = v;
				cnt[nv++] = 0;
			}
			cnt[i]++;
		}
	for (unsigned i = 1; i < nv; i++)
		if (cnt[i] > cnt[best])
			best = i;
	return nv ? vals[best] : 0;
}

static int
check(const char *in, unsigned tol, int verbose, int use_key, uint32_t key, int all)
{
	FILE *f = fopen(in, "rb");
	struct record *r = calloc(1, sizeof(*r));
	unsigned n = 0, with_fb = 0, bad_frames = 0, max_wrong = 0, total_wrong = 0;
	unsigned pending = 0, pending_wrong = 0, at_signal = 0, late_frames = 0, late_tiles = 0;
	struct record *prev = calloc(1, sizeof(*prev));
	int prev_ok = 0;
	uint64_t t0 = 0;
	uint32_t last_fb = 0;
	unsigned flips = 0;
	int armed = 0;

	if (!f || !r || !prev) {
		perror(in);
		return 1;
	}
	while (fread(r, sizeof(*r), 1, f) == 1) {
		if (r->magic != RECORD_MAGIC) {
			fprintf(stderr, "bad record %u\n", n);
			return 1;
		}
		n++;
		if (!r->fb_id || (r->map_kind & MAP_KIND_MASK) == MAP_NONE ||
		    (r->map_kind & MAP_KIND_MASK) == MAP_FAILED_KIND) {
			if (r->fb_id && verbose)
				printf("rec %u fb %u: not mapped (%u)\n", n - 1, r->fb_id,
				       r->map_kind);
			continue;
		}
		if (!t0)
			t0 = r->t_ns;
		with_fb++;
		if (r->fb_id != last_fb)
			flips++;
		last_fb = r->fb_id;

		uint32_t m = use_key ? key : majority(r);
		unsigned wrong = 0, x0 = TILES_X_MAX, y0 = TILES_Y_MAX, x1 = 0, y1 = 0;

		for (unsigned ty = 0; ty < r->tiles_y; ty++)
			for (unsigned tx = 0; tx < r->tiles_x; tx++)
				if (tile_wrong(r->px[ty * TILES_X_MAX + tx], m, tol, use_key)) {
					wrong++;
					x0 = tx < x0 ? tx : x0;
					y0 = ty < y0 ? ty : y0;
					x1 = tx > x1 ? tx : x1;
					y1 = ty > y1 ? ty : y1;
				}
		/* late writes: a displayed buffer is not rendered into, so a tile that changes between
		 * two displayable samples of the same fb, one after the other, was written after the
		 * display took it (stale tiles of any color, shown until then) */
		if (!(r->map_kind & FENCE_WRITE_BUSY_FLAG)) {
			if (prev_ok && prev->fb_id == r->fb_id) {
				unsigned late = 0, lx0 = TILES_X_MAX, ly0 = TILES_Y_MAX, lx1 = 0, ly1 = 0;

				for (unsigned ty = 0; ty < r->tiles_y; ty++)
					for (unsigned tx = 0; tx < r->tiles_x; tx++)
						if (chan_diff(r->px[ty * TILES_X_MAX + tx],
							      prev->px[ty * TILES_X_MAX + tx]) > tol) {
							late++;
							lx0 = tx < lx0 ? tx : lx0;
							ly0 = ty < ly0 ? ty : ly0;
							lx1 = tx > lx1 ? tx : lx1;
							ly1 = ty > ly1 ? ty : ly1;
						}
				if (late) {
					late_frames++;
					late_tiles += late;
					printf("late: rec %u t %.1f ms mono %llu fb %u fences %s: %u tiles changed while displayed, x %u-%u y %u-%u\n",
					       n - 1, (double)(r->t_ns - t0) / NS_PER_MS,
					       (unsigned long long)r->t_ns, r->fb_id, fence_name(r->map_kind),
					       late, lx0, lx1, ly0, ly1);
				}
			}
			memcpy(prev, r, sizeof(*r));
			prev_ok = 1;
		} else {
			prev_ok = 0;
		}
		/* key mode: from the first frame without the key color (the client's first frame whole) */
		if (use_key && !armed) {
			armed = !wrong;
			continue;
		}
		/* and up to the first frame all of it (the client gone, the compositor's black again) */
		if (use_key && wrong == (unsigned)r->tiles_x * r->tiles_y) {
			printf("rec %u: all key color: the client is gone; stop\n", n - 1);
			break;
		}
		if (r->map_kind & FENCE_AT_SIGNAL_FLAG)
			at_signal++;
		/* committed, its render still running: GETCRTC already names it, but the display
		 * takes it only once its write fences signal, so not what the panel shows (-a: counted) */
		if ((r->map_kind & FENCE_WRITE_BUSY_FLAG) && !all) {
			pending++;
			pending_wrong += !!wrong;
			if (verbose)
				printf("rec %u t %.1f ms mono %llu seq %u fb %u fences %s: %u wrong tiles, pending: not counted\n",
				       n - 1, (double)(r->t_ns - t0) / NS_PER_MS, (unsigned long long)r->t_ns,
				       r->vbl_seq, r->fb_id, fence_name(r->map_kind), wrong);
			continue;
		}
		total_wrong += wrong;
		if (wrong > max_wrong)
			max_wrong = wrong;
		if (wrong) {
			bad_frames++;
			printf("rec %u t %.1f ms mono %llu seq %u fb %u %ux%u map %u fences %s: %s %06x, %u wrong tiles, x %u-%u y %u-%u\n",
			       n - 1, (double)(r->t_ns - t0) / NS_PER_MS, (unsigned long long)r->t_ns, r->vbl_seq, r->fb_id,
			       r->w, r->h, r->map_kind & MAP_KIND_MASK, fence_name(r->map_kind), use_key ? "key" : "majority", m, wrong, x0, x1, y0, y1);
			if (verbose)
				for (unsigned ty = 0; ty < r->tiles_y; ty++) {
					putchar(' ');
					for (unsigned tx = 0; tx < r->tiles_x; tx++)
						putchar(tile_wrong(r->px[ty * TILES_X_MAX + tx], m, tol, use_key)
							? '#' : '.');
					putchar('\n');
				}
		} else if (verbose) {
			printf("rec %u t %.1f ms mono %llu seq %u fb %u fences %s: %s %06x, 0 wrong\n", n - 1,
			       (double)(r->t_ns - t0) / NS_PER_MS, (unsigned long long)r->t_ns, r->vbl_seq, r->fb_id, fence_name(r->map_kind),
			       use_key ? "key" : "majority", m);
		}
	}
	printf("SUMMARY records %u with_fb %u fb_changes %u frames_with_wrong %u max_wrong_tiles %u total_wrong_tiles %u pending %u pending_with_wrong %u at_signal %u late_frames %u late_tiles %u\n",
	       n, with_fb, flips, bad_frames, max_wrong, total_wrong, pending, pending_wrong, at_signal,
	       late_frames, late_tiles);
	fclose(f);
	return 0;
}

static int
thumbs(const char *in, const char *dir)
{
	FILE *f = fopen(in, "rb");
	struct record *r = calloc(1, sizeof(*r));
	unsigned n = 0, k = 0;
	uint32_t prev_sum = 0;

	if (!f || !r)
		return 1;
	mkdir(dir, DIR_MODE);
	while (fread(r, sizeof(*r), 1, f) == 1) {
		uint32_t sum = r->fb_id;

		n++;
		if (!r->fb_id || (r->map_kind & MAP_KIND_MASK) == MAP_NONE ||
		    (r->map_kind & MAP_KIND_MASK) == MAP_FAILED_KIND)
			continue;
		for (unsigned i = 0; i < TILES_X_MAX * TILES_Y_MAX; i++)
			sum = sum * 31u + r->px[i];
		if (sum == prev_sum)
			continue;
		prev_sum = sum;

		char path[512];

		snprintf(path, sizeof(path), "%s/%04u-r%05u-fb%u.ppm", dir, k++, n - 1, r->fb_id);
		FILE *o = fopen(path, "wb");

		if (!o)
			return 1;
		fprintf(o, "P6\n%u %u\n255\n", r->tiles_x, r->tiles_y);
		for (unsigned ty = 0; ty < r->tiles_y; ty++)
			for (unsigned tx = 0; tx < r->tiles_x; tx++) {
				uint32_t v = r->px[ty * TILES_X_MAX + tx];
				uint8_t rgb[CHANNELS] = {
					(uint8_t)(v >> (2 * CHANNEL_BITS)),
					(uint8_t)(v >> CHANNEL_BITS), (uint8_t)v };

				fwrite(rgb, 1, sizeof(rgb), o);
			}
		fclose(o);
	}
	printf("%u distinct frames of %u records\n", k, n);
	return 0;
}

/*
 * stamps: for a client whose clear's red channel numbers its frames (sgxv's SGXV_DEBUG=stamp:
 * STAMP_BASE + n % STAMP_MOD), which frame each vblank's record shows, read at the four corner
 * tiles (where vkcube draws no cube). Per record with -v: the vblank, the time, the fb, its fence
 * state and the four stamps. Then a summary: the frames shown, how many vblanks each stayed
 * (1, 2, 3, 4 or more), the steps back (a frame older than the one before it: shown out of
 * order, or an image shown again before it was rendered anew), the frames skipped, a new frame
 * appearing in the buffer already on screen (rendered while scanned out), the records
 * whose corners disagree (torn: part of the image from another frame), the write-busy records
 * (a commit of an image still being rendered) and the at-signal ones.
 */
#define STAMP_BASE	32u
#define STAMP_MOD	32u
#define STAMP_NONE	0xffu	/* a corner whose red is no stamp */
#define STAMP_HOLD_MAX	4u	/* vblanks a frame stayed: 1 to 4 and more */
#define CORNERS		4u

static unsigned
stamp_of(uint32_t px)
{
	unsigned r = (px >> (2 * CHANNEL_BITS)) & CHANNEL_MAX;

	return r >= STAMP_BASE && r < STAMP_BASE + STAMP_MOD ? r - STAMP_BASE : STAMP_NONE;
}

static int
stamps(const char *in, int verbose)
{
	FILE *f = fopen(in, "rb");
	struct record *r = calloc(1, sizeof(*r));
	unsigned n = 0, shown = 0, back = 0, skipped = 0, torn = 0, busy = 0, at_signal = 0, none = 0;
	unsigned hold[STAMP_HOLD_MAX + 1] = {0}, prev = STAMP_NONE, rewritten = 0;
	uint32_t prev_vbl = 0, prev_fb = 0, run_vbl = 0;	/* run_vbl: the vblank the frame on screen first showed */

	if (!f || !r) {
		perror(in);
		return 1;
	}
	while (fread(r, sizeof(*r), 1, f) == 1) {
		if (r->magic != RECORD_MAGIC) {
			fprintf(stderr, "bad record %u\n", n);
			return 1;
		}
		n++;
		if (!r->fb_id || (r->map_kind & MAP_KIND_MASK) == MAP_NONE ||
		    (r->map_kind & MAP_KIND_MASK) == MAP_FAILED_KIND || !r->tiles_x || !r->tiles_y)
			continue;
		const unsigned xs[CORNERS] = {0, r->tiles_x - 1u, 0, r->tiles_x - 1u};
		const unsigned ys[CORNERS] = {0, 0, r->tiles_y - 1u, r->tiles_y - 1u};
		unsigned s[CORNERS], agree = 1;

		for (unsigned k = 0; k < CORNERS; k++) {
			s[k] = stamp_of(r->px[ys[k] * TILES_X_MAX + xs[k]]);
			agree &= s[k] == s[0];
		}
		const int at = (r->map_kind & FENCE_AT_SIGNAL_FLAG) != 0;
		const int wbusy = (r->map_kind & FENCE_WRITE_BUSY_FLAG) != 0;

		if (verbose)
			printf("rec %u vbl %u t %.3f fb %u %s%s stamps %u %u %u %u%s\n", n - 1, r->vbl_seq,
			       r->t_ns / (double)NS_PER_S, r->fb_id, wbusy ? "write-busy" : "idle",
			       at ? " at-signal" : "", s[0], s[1], s[2], s[3], agree ? "" : " TORN");
		if (at) {
			at_signal++;
			continue; /* the same vblank's image again, sampled at its fence */
		}
		if (wbusy) {
			busy++;	/* not on screen yet: the display still shows the one before */
			continue;
		}
		if (!agree) {
			torn++;
			continue;
		}
		if (s[0] == STAMP_NONE) {
			none++;
			continue;
		}
		if (prev_vbl && r->vbl_seq == prev_vbl)
			continue;
		prev_vbl = r->vbl_seq;
		if (s[0] == prev)
			continue;
		/* the same buffer on screen with a new frame in it: rendered while it was scanned out */
		if (r->fb_id == prev_fb)
			rewritten++;
		prev_fb = r->fb_id;
		if (prev != STAMP_NONE) {
			const unsigned step = (s[0] + STAMP_MOD - prev) % STAMP_MOD;

			/* by the vblank counter: the grab misses vblanks, so records undercount */
			const uint32_t held = r->vbl_seq - run_vbl;

			hold[held < STAMP_HOLD_MAX ? held : STAMP_HOLD_MAX]++;
			if (step > STAMP_MOD / 2)
				back++;
			else if (step > 1)
				skipped += step - 1;
		}
		shown++;
		prev = s[0];
		run_vbl = r->vbl_seq;
	}
	printf("stamps: %u records, %u frames shown, held 1/2/3/4+ vblanks %u/%u/%u/%u, back %u, "
	       "skipped %u, rewritten on screen %u, torn %u, write-busy %u, at-signal %u, no stamp %u\n",
	       n, shown, hold[1], hold[2], hold[3], hold[4], back, skipped, rewritten, torn, busy, at_signal,
	       none);
	return 0;
}

int
main(int argc, char **argv)
{
	const char *card = DEFAULT_CARD, *out = NULL;
	unsigned crtc = 0, seconds = DEFAULT_SECONDS, tol = 0;
	int verbose = 0, use_key = 0, wait_signal = 0, all = 0, opt;
	uint32_t key = 0;

	if (argc < 2) {
		fprintf(stderr, "usage: %s grab|check|thumbs|stamps ...\n", argv[0]);
		return 2;
	}
	const char *cmd = argv[1];

	optind = 2;
	while ((opt = getopt(argc, argv, "D:c:t:o:r:k:vwa")) != -1) {
		switch (opt) {
		case 'D': card = optarg; break;
		case 'c': crtc = (unsigned)atoi(optarg); break;
		case 't': seconds = (unsigned)atoi(optarg); break;
		case 'o': out = optarg; break;
		case 'r': tol = (unsigned)atoi(optarg); break;
		case 'v': verbose = 1; break;
		case 'w': wait_signal = 1; break;
		case 'a': all = 1; break;
		case 'k': use_key = 1; key = (uint32_t)strtoul(optarg, NULL, 16) & XRGB_RGB_MASK; break;
		default: return 2;
		}
	}
	if (!strcmp(cmd, "grab") && out)
		return grab(card, crtc, seconds, out, wait_signal);
	if (!strcmp(cmd, "check") && optind < argc)
		return check(argv[optind], tol, verbose, use_key, key, all);
	if (!strcmp(cmd, "thumbs") && optind + 1 < argc)
		return thumbs(argv[optind], argv[optind + 1]);
	if (!strcmp(cmd, "stamps") && optind < argc)
		return stamps(argv[optind], verbose);
	fprintf(stderr, "usage: %s grab [-D card] [-c crtc] [-t s] [-w] -o FILE | check [-r tol] [-k rgb] [-a] [-v] FILE | thumbs FILE DIR | stamps [-v] FILE\n",
		argv[0]);
	return 2;
}
