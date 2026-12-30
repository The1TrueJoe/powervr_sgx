/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * scangrab: capture what the display is showing by reading the current
 * scanout framebuffer through raw DRM ioctls. Needs only libc.
 *
 * The A31 tablet's (F9X) scanout buffers are sun4i dumb buffers: XRGB8888, pitch
 * 8192, 2048x1536. The CRTC's fb_id changes on every page flip, which is
 * the whole point: a tight grab loop shows which buffer each frame is
 * scanned from and where the drawn content sits inside each one.
 *
 * Every grab re-reads the CRTC's fb_id and copies the downscaled image
 * into memory. The scanout dumb buffer is write-combined/uncached, so a
 * full-resolution read is very slow: a grab reads only the pixels the
 * nearest downscale samples, one whole 32-bit word each. The bounding
 * box of the pixels that differ from the frame's corner pixel (taken as
 * the background color) is computed on the downscaled copy and reported
 * in full-resolution coordinates as scaled x SCALE. The images and boxes
 * stay in memory until the end so the disk writes do not disturb the
 * timing; COUNT * scaled frame size must stay under 64 MiB.
 *
 *   scangrab [-D /dev/dri/card1] [-n COUNT] [-i INTERVAL_MS] [-s SCALE] -o OUTDIR
 *   scangrab --selftest
 *
 * Writes OUTDIR/grab_NNNN_fbID.ppm (P6, RGB) per grab and OUTDIR/grabs.txt
 * with one line per grab: index, monotonic time in ms, fb_id, the grab's
 * duration in us, and the bounding box (minx, miny, maxx, maxy) in
 * full-resolution pixels. -1 in all four means the frame matched its
 * corner pixel everywhere.
 *
 * GEM handles need root or DRM master; GETFB2 is tried first, the legacy
 * GETFB ioctl as a fallback. Option parsing is hand-rolled: the board's
 * libc getopt spins (see mesa/tests/kmscube).
 */

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <drm/drm_fourcc.h>

/* defaults and limits */
#define SCANGRAB_DEFAULT_CARD_PATH	"/dev/dri/card1"
#define SCANGRAB_DEFAULT_GRAB_COUNT	1U
#define SCANGRAB_DEFAULT_INTERVAL_MS	0U	/* 0: as fast as possible */
#define SCANGRAB_DEFAULT_SCALE		4U
#define SCANGRAB_MIN_SCALE		1U
#define SCANGRAB_MEMORY_CAP_BYTES	(64U * 1024U * 1024U)

/* pixel format of the scanout buffers: DRM_FORMAT_XRGB8888, 4 bytes per
 * pixel, little-endian. Byte order in memory: 0 blue, 1 green, 2 red,
 * 3 unused. The PPM drops the unused byte. */
#define SCANGRAB_FORMAT_DRM_FOURCC	DRM_FORMAT_XRGB8888
#define SCANGRAB_FORMAT_BYTES_PER_PX	4U
#define SCANGRAB_FORMAT_BLUE_BYTE	0U
#define SCANGRAB_FORMAT_GREEN_BYTE	1U
#define SCANGRAB_FORMAT_RED_BYTE	2U

/* The same pixel as one 32-bit word, little-endian: blue at bits 0-7,
 * green at 8-15, red at 16-23, bits 24-31 unused. Framebuffer reads go
 * whole-word: the buffer is write-combined/uncached, so one 32-bit access
 * per sampled pixel beats three byte accesses. */
#define SCANGRAB_FORMAT_BLUE_SHIFT	0U
#define SCANGRAB_FORMAT_GREEN_SHIFT	8U
#define SCANGRAB_FORMAT_RED_SHIFT	16U

/* the tablet's display, as seen on the F9X (only used to warn if a
 * framebuffer comes back with different geometry) */
#define SCANGRAB_DISPLAY_WIDTH_PX	2048U
#define SCANGRAB_DISPLAY_HEIGHT_PX	1536U
#define SCANGRAB_DISPLAY_PITCH_BYTES	8192U

/* output */
#define SCANGRAB_PPM_MAGIC		"P6"
#define SCANGRAB_PPM_MAX_VALUE		255U
#define SCANGRAB_PPM_BYTES_PER_PX	3U

/* timebase */
#define SCANGRAB_MS_PER_S		 1000ULL
#define SCANGRAB_US_PER_MS		 1000ULL
#define SCANGRAB_NS_PER_US		 1000ULL
#define SCANGRAB_US_PER_S		 1000000ULL

/* mapping cache: one entry per distinct (fb_id, handle) */
#define SCANGRAB_MAX_CACHED_FBS		 16U

/* selftest: background fill and a rectangle at a known spot */
#define SCANGRAB_SELFTEST_BG_RED		 0x20U
#define SCANGRAB_SELFTEST_BG_GREEN		 0x40U
#define SCANGRAB_SELFTEST_BG_BLUE		 0x60U
#define SCANGRAB_SELFTEST_RECT_RED		 0xFFU
#define SCANGRAB_SELFTEST_RECT_GREEN		 0x00U
#define SCANGRAB_SELFTEST_RECT_BLUE		 0x00U
#define SCANGRAB_SELFTEST_RECT_X0_PX		 500U
#define SCANGRAB_SELFTEST_RECT_X1_PX		 699U
#define SCANGRAB_SELFTEST_RECT_Y0_PX		 300U
#define SCANGRAB_SELFTEST_RECT_Y1_PX		 399U
/* the same rectangle after a nearest downscale by the default scale */
#define SCANGRAB_SELFTEST_SCALED_RECT_X0_PX	 125U
#define SCANGRAB_SELFTEST_SCALED_RECT_X1_PX	 174U
#define SCANGRAB_SELFTEST_SCALED_RECT_Y0_PX	 75U
#define SCANGRAB_SELFTEST_SCALED_RECT_Y1_PX	 99U
/* the reported rectangle: the scaled one x SCALE, in full-resolution
 * coordinates (125*4=500, 174*4=696, 75*4=300, 99*4=396) */
#define SCANGRAB_SELFTEST_REPORTED_RECT_X0_PX	 500U
#define SCANGRAB_SELFTEST_REPORTED_RECT_X1_PX	 696U
#define SCANGRAB_SELFTEST_REPORTED_RECT_Y0_PX	 300U
#define SCANGRAB_SELFTEST_REPORTED_RECT_Y1_PX	 396U

/* an axis-aligned rectangle in pixels; min > max means empty */
typedef struct {
	int32_t minx, miny, maxx, maxy;
} scangrab_bbox;

/* one grab: when it ran, how long it took, from which fb, the image and
 * its bbox */
typedef struct {
	uint64_t time_ms;	/* CLOCK_MONOTONIC, ms since boot */
	uint64_t dur_us;	/* the grab's own work, us */
	uint32_t fb_id;
	scangrab_bbox bbox;	/* full-resolution pixels */
	uint8_t *rgb;		/* dst_w * dst_h * SCANGRAB_PPM_BYTES_PER_PX */
} scangrab_grab;

/* geometry and GEM handle of one framebuffer */
typedef struct {
	uint32_t fb_id;
	uint32_t width_px, height_px, pitch_bytes;
	uint32_t handle;
} scangrab_fb_info;

/* one cached MAP_DUMB mapping */
typedef struct {
	uint32_t fb_id;
	uint32_t handle;
	void *addr;
	size_t size_bytes;
} scangrab_map_entry;

static scangrab_map_entry scangrab_maps[SCANGRAB_MAX_CACHED_FBS];
static unsigned scangrab_map_count;

static void scangrab_die(const char *what, int err)
{
	fprintf(stderr, "scangrab: %s: %s\n", what, strerror(err));
	exit(EXIT_FAILURE);
}

static uint64_t scangrab_now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * SCANGRAB_MS_PER_S +
		(uint64_t)ts.tv_nsec / (SCANGRAB_US_PER_MS * SCANGRAB_NS_PER_US);
}

static uint64_t scangrab_now_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * SCANGRAB_US_PER_S +
		(uint64_t)ts.tv_nsec / SCANGRAB_NS_PER_US;
}

/*
 * The first CRTC with a non-zero fb_id, i.e. the one being scanned out.
 * Returns its crtc_id through *out_crtc_id.
 */
static uint32_t scangrab_find_scanout_fb(int fd, uint32_t *out_crtc_id)
{
	struct drm_mode_card_res res, res2;
	__u32 *crtcs = NULL;
	uint32_t fb_id = 0;
	unsigned i;

	memset(&res, 0, sizeof res);
	if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res))
		scangrab_die("DRM_IOCTL_MODE_GETRESOURCES", errno);
	if (res.count_crtcs == 0) {
		errno = ENODEV;
		scangrab_die("the card has no CRTCs", errno);
	}
	crtcs = calloc(res.count_crtcs, sizeof *crtcs);
	if (!crtcs)
		abort();
	/* Second call: this kernel copies by the count fields whatever the
	 * pointers hold, so set only count_crtcs and crtc_id_ptr and leave
	 * the other counts and pointers zero; older kernels skip the fields
	 * whose pointer is NULL. */
	memset(&res2, 0, sizeof res2);
	res2.count_crtcs = res.count_crtcs;
	res2.crtc_id_ptr = (uint64_t)(uintptr_t)crtcs;
	if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res2))
		scangrab_die("DRM_IOCTL_MODE_GETRESOURCES", errno);
	for (i = 0; i < res.count_crtcs; i++) {
		struct drm_mode_crtc crtc;

		if (crtcs[i] == 0)
			continue;	/* not filled */
		memset(&crtc, 0, sizeof crtc);
		crtc.crtc_id = crtcs[i];
		if (ioctl(fd, DRM_IOCTL_MODE_GETCRTC, &crtc))
			scangrab_die("DRM_IOCTL_MODE_GETCRTC", errno);
		if (crtc.fb_id != 0) {
			fb_id = crtc.fb_id;
			*out_crtc_id = crtc.crtc_id;
			break;
		}
	}
	free(crtcs);
	if (fb_id == 0) {
		errno = ENOENT;
		scangrab_die("no CRTC has a framebuffer", errno);
	}
	return fb_id;
}

/* Re-read the CRTC's current fb_id: it changes on every page flip. */
static uint32_t scangrab_crtc_fb(int fd, uint32_t crtc_id)
{
	struct drm_mode_crtc crtc;

	memset(&crtc, 0, sizeof crtc);
	crtc.crtc_id = crtc_id;
	if (ioctl(fd, DRM_IOCTL_MODE_GETCRTC, &crtc))
		scangrab_die("DRM_IOCTL_MODE_GETCRTC", errno);
	if (crtc.fb_id == 0) {
		errno = ENOENT;
		scangrab_die("the CRTC has no framebuffer", errno);
	}
	return crtc.fb_id;
}

/*
 * Geometry and GEM handle for one framebuffer. DRM_IOCTL_MODE_GETFB2
 * needs root or DRM master; fall back to the legacy DRM_IOCTL_MODE_GETFB.
 * A zero handle counts as a refusal too: the kernel hands back metadata
 * without a usable handle for framebuffers it owns (e.g. the fbdev
 * emulation's boot framebuffers).
 */
static void scangrab_fb_info_get(int fd, uint32_t fb_id, scangrab_fb_info *out)
{
	struct drm_mode_fb_cmd2 fb2;
	struct drm_mode_fb_cmd fb;
	int err2;

	out->fb_id = fb_id;
	memset(&fb2, 0, sizeof fb2);
	fb2.fb_id = fb_id;
	if (ioctl(fd, DRM_IOCTL_MODE_GETFB2, &fb2) == 0 && fb2.handles[0] != 0) {
		if (fb2.pixel_format != SCANGRAB_FORMAT_DRM_FOURCC)
			fprintf(stderr,
				"scangrab: warning: fb %u format 0x%08x is not XRGB8888; reading it as XRGB8888\n",
				fb_id, fb2.pixel_format);
		out->width_px = fb2.width;
		out->height_px = fb2.height;
		out->pitch_bytes = fb2.pitches[0];
		out->handle = fb2.handles[0];
		return;
	}
	err2 = errno;
	memset(&fb, 0, sizeof fb);
	fb.fb_id = fb_id;
	if (ioctl(fd, DRM_IOCTL_MODE_GETFB, &fb) == 0 && fb.handle != 0) {
		out->width_px = fb.width;
		out->height_px = fb.height;
		out->pitch_bytes = fb.pitch;
		out->handle = fb.handle;
		return;
	}
	fprintf(stderr,
		"scangrab: fb %u: no GEM handle (GETFB2 failed with %s, GETFB with %s); GEM handles need root or DRM master\n",
		fb_id,
		err2 ? strerror(err2) : "refused the handle",
		errno ? strerror(errno) : "refused the handle");
	exit(EXIT_FAILURE);
}

/*
 * MAP_DUMB + mmap the framebuffer read-only, cached per fb_id,
 * so repeated grabs of the same buffer do no ioctls.
 */
static const void *scangrab_map_fb(int fd, const scangrab_fb_info *info,
	size_t *out_size)
{
	unsigned i;

	for (i = 0; i < scangrab_map_count; i++)
		if (scangrab_maps[i].fb_id == info->fb_id) {
			/* GETFB hands out a new GEM handle each call: drop the extra one */
			if (info->handle != scangrab_maps[i].handle) {
				struct drm_gem_close gc = { .handle = info->handle };

				ioctl(fd, DRM_IOCTL_GEM_CLOSE, &gc);
			}
			*out_size = scangrab_maps[i].size_bytes;
			return scangrab_maps[i].addr;
		}
	if (scangrab_map_count >= SCANGRAB_MAX_CACHED_FBS) {
		errno = E2BIG;
		scangrab_die("too many distinct framebuffers", errno);
	}
	{
		struct drm_mode_map_dumb md;
		size_t size = (size_t)info->pitch_bytes * info->height_px;
		void *addr;

		memset(&md, 0, sizeof md);
		md.handle = info->handle;
		if (ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &md) == 0) {
			addr = mmap(NULL, size, PROT_READ, MAP_SHARED, fd,
				(off_t)md.offset);
		} else {
			/*
			 * Not a dumb buffer of this device: an imported dma-buf (a
			 * client's buffer the compositor put on the plane). The
			 * handle exported again is that dma-buf, which maps from
			 * offset 0.
			 */
			struct drm_prime_handle ph;
			int map_dumb_errno = errno;

			memset(&ph, 0, sizeof ph);
			ph.handle = info->handle;
			ph.flags = DRM_CLOEXEC;
			if (ioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &ph)) {
				fprintf(stderr, "scangrab: fb %u: DRM_IOCTL_MODE_MAP_DUMB: %s\n",
					info->fb_id, strerror(map_dumb_errno));
				scangrab_die("DRM_IOCTL_PRIME_HANDLE_TO_FD", errno);
			}
			addr = mmap(NULL, size, PROT_READ, MAP_SHARED, ph.fd, 0);
			close(ph.fd);
		}
		if (addr == MAP_FAILED)
			scangrab_die("mmap of the framebuffer", errno);
		scangrab_maps[scangrab_map_count].fb_id = info->fb_id;
		scangrab_maps[scangrab_map_count].handle = info->handle;
		scangrab_maps[scangrab_map_count].addr = addr;
		scangrab_maps[scangrab_map_count].size_bytes = size;
		scangrab_map_count++;
		*out_size = size;
		return addr;
	}
}

/*
 * One 8-bit color channel out of a whole-word XRGB8888 pixel. The
 * uint8_t cast keeps the channel's 8-bit field in place; the shift is a
 * named _SHIFT constant.
 */
static uint8_t scangrab_word_channel(uint32_t word, uint32_t shift)
{
	return (uint8_t)(word >> shift);
}

/*
 * Nearest-neighbor downscale of a source frame into packed RGB.
 * dst holds (src_w / scale) * (src_h / scale) * SCANGRAB_PPM_BYTES_PER_PX
 * bytes; dst pixel (x, y) samples src pixel (x * scale, y * scale).
 * Each sampled source pixel is read as one whole 32-bit word: the scanout
 * buffer is write-combined/uncached and every access to it is slow, so a
 * grab touches only the sampled pixels, never the full frame.
 */
static void scangrab_downscale_nearest(const uint8_t *src, uint32_t src_pitch,
	uint32_t src_w, uint32_t src_h, uint32_t scale, uint8_t *dst_rgb)
{
	uint32_t dst_w = src_w / scale;
	uint32_t dst_h = src_h / scale;
	uint32_t x, y;

	for (y = 0; y < dst_h; y++) {
		const uint8_t *row = src + (size_t)y * scale * src_pitch;
		uint8_t *drow = dst_rgb + (size_t)y * dst_w * SCANGRAB_PPM_BYTES_PER_PX;

		for (x = 0; x < dst_w; x++) {
			const uint8_t *p = row +
				(size_t)x * scale * SCANGRAB_FORMAT_BYTES_PER_PX;
			uint32_t word;

			/* one aligned 32-bit read of the sampled pixel */
			memcpy(&word, p, sizeof word);
			drow[x * SCANGRAB_PPM_BYTES_PER_PX + SCANGRAB_FORMAT_RED_BYTE] =
				scangrab_word_channel(word, SCANGRAB_FORMAT_RED_SHIFT);
			drow[x * SCANGRAB_PPM_BYTES_PER_PX + SCANGRAB_FORMAT_GREEN_BYTE] =
				scangrab_word_channel(word, SCANGRAB_FORMAT_GREEN_SHIFT);
			drow[x * SCANGRAB_PPM_BYTES_PER_PX + SCANGRAB_FORMAT_BLUE_BYTE] =
				scangrab_word_channel(word, SCANGRAB_FORMAT_BLUE_SHIFT);
		}
	}
}

/*
 * Bounding box of the pixels that differ from the frame's corner pixel,
 * taken as the background color. min > max in all four axes when every
 * pixel matches, i.e. an empty box. ppb is the source's bytes per pixel:
 * SCANGRAB_FORMAT_BYTES_PER_PX for the XRGB8888 framebuffers,
 * SCANGRAB_PPM_BYTES_PER_PX for the packed-RGB scaled copies.
 */
static scangrab_bbox scangrab_diff_bbox(const uint8_t *src, uint32_t pitch,
	uint32_t w, uint32_t h, uint32_t ppb)
{
	const uint8_t *bg = src;	/* the corner pixel */
	scangrab_bbox box = { INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN };
	uint32_t x, y;

	for (y = 0; y < h; y++) {
		const uint8_t *row = src + (size_t)y * pitch;

		for (x = 0; x < w; x++) {
			const uint8_t *p = row + (size_t)x * ppb;

			if (p[SCANGRAB_FORMAT_RED_BYTE] == bg[SCANGRAB_FORMAT_RED_BYTE] &&
			    p[SCANGRAB_FORMAT_GREEN_BYTE] == bg[SCANGRAB_FORMAT_GREEN_BYTE] &&
			    p[SCANGRAB_FORMAT_BLUE_BYTE] == bg[SCANGRAB_FORMAT_BLUE_BYTE])
				continue;
			if ((int32_t)x < box.minx) box.minx = (int32_t)x;
			if ((int32_t)x > box.maxx) box.maxx = (int32_t)x;
			if ((int32_t)y < box.miny) box.miny = (int32_t)y;
			if ((int32_t)y > box.maxy) box.maxy = (int32_t)y;
		}
	}
	if (box.minx > box.maxx) {	/* nothing differed: empty box */
		box.minx = box.miny = box.maxx = box.maxy = -1;
	}
	return box;
}

/*
 * The bbox is computed on the downscaled copy (a grab must not read the
 * full-resolution framebuffer); report it in full-resolution coordinates
 * as scaled x SCALE. An empty box stays empty.
 */
static scangrab_bbox scangrab_bbox_scale_back(const scangrab_bbox *b,
	uint32_t scale)
{
	scangrab_bbox out = *b;

	if (out.minx < 0)
		return out;
	out.minx *= (int32_t)scale;
	out.miny *= (int32_t)scale;
	out.maxx *= (int32_t)scale;
	out.maxy *= (int32_t)scale;
	return out;
}

/* ---------------- selftest ---------------- */

static int scangrab_selftest_failures;

static int scangrab_check(int ok, const char *what)
{
	if (!ok) {
		fprintf(stderr, "scangrab: selftest FAILED: %s\n", what);
		scangrab_selftest_failures++;
	}
	return ok;
}

/* read one pixel out of a packed-RGB buffer */
static int scangrab_rgb_at(const uint8_t *rgb, uint32_t w, uint32_t x,
	uint32_t y, uint8_t r, uint8_t g, uint8_t b)
{
	const uint8_t *p = rgb + (size_t)(y * w + x) * SCANGRAB_PPM_BYTES_PER_PX;

	return p[SCANGRAB_FORMAT_RED_BYTE] == r &&
		p[SCANGRAB_FORMAT_GREEN_BYTE] == g &&
		p[SCANGRAB_FORMAT_BLUE_BYTE] == b;
}

static int scangrab_box_is(const scangrab_bbox *b, int32_t x0, int32_t y0,
	int32_t x1, int32_t y1)
{
	return b->minx == x0 && b->miny == y0 && b->maxx == x1 && b->maxy == y1;
}

/* build a synthetic frame: background fill, rectangle at a known spot */
static uint8_t *scangrab_selftest_frame(int with_rect)
{
	uint8_t *frame = calloc(SCANGRAB_DISPLAY_HEIGHT_PX,
		SCANGRAB_DISPLAY_PITCH_BYTES);
	uint32_t x, y;

	if (!frame)
		abort();
	for (y = 0; y < SCANGRAB_DISPLAY_HEIGHT_PX; y++) {
		uint8_t *row = frame + (size_t)y * SCANGRAB_DISPLAY_PITCH_BYTES;

		for (x = 0; x < SCANGRAB_DISPLAY_WIDTH_PX; x++) {
			uint8_t *p = row + (size_t)x * SCANGRAB_FORMAT_BYTES_PER_PX;

			p[SCANGRAB_FORMAT_RED_BYTE] = SCANGRAB_SELFTEST_BG_RED;
			p[SCANGRAB_FORMAT_GREEN_BYTE] = SCANGRAB_SELFTEST_BG_GREEN;
			p[SCANGRAB_FORMAT_BLUE_BYTE] = SCANGRAB_SELFTEST_BG_BLUE;
			if (with_rect &&
			    x >= SCANGRAB_SELFTEST_RECT_X0_PX &&
			    x <= SCANGRAB_SELFTEST_RECT_X1_PX &&
			    y >= SCANGRAB_SELFTEST_RECT_Y0_PX &&
			    y <= SCANGRAB_SELFTEST_RECT_Y1_PX) {
				p[SCANGRAB_FORMAT_RED_BYTE] = SCANGRAB_SELFTEST_RECT_RED;
				p[SCANGRAB_FORMAT_GREEN_BYTE] = SCANGRAB_SELFTEST_RECT_GREEN;
				p[SCANGRAB_FORMAT_BLUE_BYTE] = SCANGRAB_SELFTEST_RECT_BLUE;
			}
		}
	}
	return frame;
}

static int scangrab_selftest(void)
{
	uint8_t *frame = scangrab_selftest_frame(1);
	uint8_t *plain = scangrab_selftest_frame(0);
	uint32_t dst_w = SCANGRAB_DISPLAY_WIDTH_PX / SCANGRAB_DEFAULT_SCALE;
	uint32_t dst_h = SCANGRAB_DISPLAY_HEIGHT_PX / SCANGRAB_DEFAULT_SCALE;
	uint8_t *scaled = malloc((size_t)dst_w * dst_h * SCANGRAB_PPM_BYTES_PER_PX);
	scangrab_bbox box;

	if (!scaled)
		abort();

	/* whole-word channel extraction: blue | green << 8 | red << 16 */
	{
		uint32_t word = (uint32_t)SCANGRAB_SELFTEST_BG_BLUE |
			((uint32_t)SCANGRAB_SELFTEST_BG_GREEN << SCANGRAB_FORMAT_GREEN_SHIFT) |
			((uint32_t)SCANGRAB_SELFTEST_RECT_RED << SCANGRAB_FORMAT_RED_SHIFT);

		scangrab_check(scangrab_word_channel(word, SCANGRAB_FORMAT_BLUE_SHIFT) ==
			SCANGRAB_SELFTEST_BG_BLUE, "word channel: blue");
		scangrab_check(scangrab_word_channel(word, SCANGRAB_FORMAT_GREEN_SHIFT) ==
			SCANGRAB_SELFTEST_BG_GREEN, "word channel: green");
		scangrab_check(scangrab_word_channel(word, SCANGRAB_FORMAT_RED_SHIFT) ==
			SCANGRAB_SELFTEST_RECT_RED, "word channel: red");
	}

	/* exact bbox of the rectangle, full resolution */
	box = scangrab_diff_bbox(frame, SCANGRAB_DISPLAY_PITCH_BYTES,
		SCANGRAB_DISPLAY_WIDTH_PX, SCANGRAB_DISPLAY_HEIGHT_PX,
		SCANGRAB_FORMAT_BYTES_PER_PX);
	scangrab_check(scangrab_box_is(&box,
		(int32_t)SCANGRAB_SELFTEST_RECT_X0_PX, (int32_t)SCANGRAB_SELFTEST_RECT_Y0_PX,
		(int32_t)SCANGRAB_SELFTEST_RECT_X1_PX, (int32_t)SCANGRAB_SELFTEST_RECT_Y1_PX),
		"full-resolution bbox of the rectangle");

	/* nearest downscale samples (x * scale, y * scale) */
	scangrab_downscale_nearest(frame, SCANGRAB_DISPLAY_PITCH_BYTES,
		SCANGRAB_DISPLAY_WIDTH_PX, SCANGRAB_DISPLAY_HEIGHT_PX,
		SCANGRAB_DEFAULT_SCALE, scaled);
	scangrab_check(scangrab_rgb_at(scaled, dst_w,
		SCANGRAB_SELFTEST_SCALED_RECT_X0_PX, SCANGRAB_SELFTEST_SCALED_RECT_Y0_PX,
		SCANGRAB_SELFTEST_RECT_RED, SCANGRAB_SELFTEST_RECT_GREEN,
		SCANGRAB_SELFTEST_RECT_BLUE),
		"scaled pixel at the rectangle's top-left corner");
	scangrab_check(scangrab_rgb_at(scaled, dst_w,
		SCANGRAB_SELFTEST_SCALED_RECT_X1_PX, SCANGRAB_SELFTEST_SCALED_RECT_Y1_PX,
		SCANGRAB_SELFTEST_RECT_RED, SCANGRAB_SELFTEST_RECT_GREEN,
		SCANGRAB_SELFTEST_RECT_BLUE),
		"scaled pixel at the rectangle's bottom-right corner");
	scangrab_check(scangrab_rgb_at(scaled, dst_w,
		SCANGRAB_SELFTEST_SCALED_RECT_X0_PX - 1, SCANGRAB_SELFTEST_SCALED_RECT_Y0_PX,
		SCANGRAB_SELFTEST_BG_RED, SCANGRAB_SELFTEST_BG_GREEN,
		SCANGRAB_SELFTEST_BG_BLUE),
		"scaled pixel just left of the rectangle");
	scangrab_check(scangrab_rgb_at(scaled, dst_w,
		SCANGRAB_SELFTEST_SCALED_RECT_X1_PX + 1, SCANGRAB_SELFTEST_SCALED_RECT_Y0_PX,
		SCANGRAB_SELFTEST_BG_RED, SCANGRAB_SELFTEST_BG_GREEN,
		SCANGRAB_SELFTEST_BG_BLUE),
		"scaled pixel just right of the rectangle");
	scangrab_check(scangrab_rgb_at(scaled, dst_w,
		SCANGRAB_SELFTEST_SCALED_RECT_X0_PX, SCANGRAB_SELFTEST_SCALED_RECT_Y0_PX - 1,
		SCANGRAB_SELFTEST_BG_RED, SCANGRAB_SELFTEST_BG_GREEN,
		SCANGRAB_SELFTEST_BG_BLUE),
		"scaled pixel just above the rectangle");
	scangrab_check(scangrab_rgb_at(scaled, dst_w,
		SCANGRAB_SELFTEST_SCALED_RECT_X0_PX, SCANGRAB_SELFTEST_SCALED_RECT_Y1_PX + 1,
		SCANGRAB_SELFTEST_BG_RED, SCANGRAB_SELFTEST_BG_GREEN,
		SCANGRAB_SELFTEST_BG_BLUE),
		"scaled pixel just below the rectangle");

	/* bbox of the scaled copy: the rectangle, in scaled pixels */
	box = scangrab_diff_bbox(scaled, dst_w * SCANGRAB_PPM_BYTES_PER_PX,
		dst_w, dst_h, SCANGRAB_PPM_BYTES_PER_PX);
	scangrab_check(scangrab_box_is(&box,
		(int32_t)SCANGRAB_SELFTEST_SCALED_RECT_X0_PX,
		(int32_t)SCANGRAB_SELFTEST_SCALED_RECT_Y0_PX,
		(int32_t)SCANGRAB_SELFTEST_SCALED_RECT_X1_PX,
		(int32_t)SCANGRAB_SELFTEST_SCALED_RECT_Y1_PX),
		"scaled bbox of the rectangle");

	/* the reported bbox: the scaled box back in full-resolution
	 * coordinates, scaled x SCALE */
	{
		scangrab_bbox reported = scangrab_bbox_scale_back(&box,
			SCANGRAB_DEFAULT_SCALE);

		scangrab_check(scangrab_box_is(&reported,
			(int32_t)SCANGRAB_SELFTEST_REPORTED_RECT_X0_PX,
			(int32_t)SCANGRAB_SELFTEST_REPORTED_RECT_Y0_PX,
			(int32_t)SCANGRAB_SELFTEST_REPORTED_RECT_X1_PX,
			(int32_t)SCANGRAB_SELFTEST_REPORTED_RECT_Y1_PX),
			"reported bbox scaled back to full resolution");
	}

	/* a frame with no rectangle has an empty bbox */
	box = scangrab_diff_bbox(plain, SCANGRAB_DISPLAY_PITCH_BYTES,
		SCANGRAB_DISPLAY_WIDTH_PX, SCANGRAB_DISPLAY_HEIGHT_PX,
		SCANGRAB_FORMAT_BYTES_PER_PX);
	scangrab_check(scangrab_box_is(&box, -1, -1, -1, -1),
		"bbox of an all-background frame is empty");

	/* an empty box scales back to empty */
	{
		scangrab_bbox empty_back = scangrab_bbox_scale_back(&box,
			SCANGRAB_DEFAULT_SCALE);

		scangrab_check(scangrab_box_is(&empty_back, -1, -1, -1, -1),
			"empty bbox scales back to empty");
	}

	free(frame);
	free(plain);
	free(scaled);
	if (scangrab_selftest_failures) {
		printf("scangrab: selftest FAIL (%d)\n", scangrab_selftest_failures);
		return EXIT_FAILURE;
	}
	printf("scangrab: selftest PASS\n");
	return EXIT_SUCCESS;
}

/* ---------------- planes (-P) ---------------- */

/* a plane's properties scangrab reports, by name */
#define SCANGRAB_PLANE_PROPS		6U
#define SCANGRAB_MAX_PLANES		32U
#define SCANGRAB_MAX_PLANE_PROPS	32U
static const char *const scangrab_plane_prop_names[SCANGRAB_PLANE_PROPS] = {
	"type", "zpos", "CRTC_X", "CRTC_Y", "CRTC_W", "CRTC_H",
};

/* the named properties' values of a plane; -1 for one it lacks */
static void scangrab_plane_props(int fd, uint32_t plane_id,
	int64_t out[SCANGRAB_PLANE_PROPS])
{
	uint32_t ids[SCANGRAB_MAX_PLANE_PROPS];
	uint64_t values[SCANGRAB_MAX_PLANE_PROPS];
	struct drm_mode_obj_get_properties op;
	unsigned i, k;

	for (k = 0; k < SCANGRAB_PLANE_PROPS; k++)
		out[k] = -1;
	memset(&op, 0, sizeof op);
	op.obj_id = plane_id;
	op.obj_type = DRM_MODE_OBJECT_PLANE;
	op.props_ptr = (uintptr_t)ids;
	op.prop_values_ptr = (uintptr_t)values;
	op.count_props = SCANGRAB_MAX_PLANE_PROPS;
	if (ioctl(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &op))
		return;
	for (i = 0; i < op.count_props && i < SCANGRAB_MAX_PLANE_PROPS; i++) {
		struct drm_mode_get_property p;

		memset(&p, 0, sizeof p);
		p.prop_id = ids[i];
		if (ioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &p))
			continue;
		for (k = 0; k < SCANGRAB_PLANE_PROPS; k++)
			if (!strcmp(p.name, scangrab_plane_prop_names[k]))
				out[k] = (int64_t)values[i];
	}
}

/*
 * Every plane with a framebuffer: one line of planes.txt each (plane id,
 * CRTC, fb id, the fb's size, type 0 overlay 1 primary 2 cursor, zpos and
 * the CRTC rectangle) and its framebuffer as plane_ID_fbID.ppm,
 * downscaled by scale. What the panel shows is the planes stacked by
 * zpos, each at its CRTC rectangle.
 */
static int scangrab_planes(int fd, const char *outdir, uint32_t scale)
{
	uint32_t plane_ids[SCANGRAB_MAX_PLANES];
	struct drm_mode_get_plane_res res;
	struct drm_set_client_cap cap = {
		.capability = DRM_CLIENT_CAP_UNIVERSAL_PLANES, .value = 1,
	};
	char path[4096];
	FILE *list;
	unsigned i;

	if (ioctl(fd, DRM_IOCTL_SET_CLIENT_CAP, &cap))
		scangrab_die("DRM_CLIENT_CAP_UNIVERSAL_PLANES", errno);
	memset(&res, 0, sizeof res);
	res.plane_id_ptr = (uintptr_t)plane_ids;
	res.count_planes = SCANGRAB_MAX_PLANES;
	if (ioctl(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &res))
		scangrab_die("DRM_IOCTL_MODE_GETPLANERESOURCES", errno);
	if (mkdir(outdir, 0755) && errno != EEXIST)
		scangrab_die("mkdir of the output directory", errno);
	snprintf(path, sizeof path, "%s/planes.txt", outdir);
	list = fopen(path, "w");
	if (!list)
		scangrab_die("writing planes.txt", errno);
	for (i = 0; i < res.count_planes && i < SCANGRAB_MAX_PLANES; i++) {
		struct drm_mode_get_plane pl;
		scangrab_fb_info info = {0};
		int64_t props[SCANGRAB_PLANE_PROPS];
		size_t map_size = 0;
		const uint8_t *src;
		uint8_t *rgb;
		uint32_t dst_w, dst_h;
		FILE *f;

		memset(&pl, 0, sizeof pl);
		pl.plane_id = plane_ids[i];
		if (ioctl(fd, DRM_IOCTL_MODE_GETPLANE, &pl))
			scangrab_die("DRM_IOCTL_MODE_GETPLANE", errno);
		if (!pl.fb_id)
			continue;
		scangrab_plane_props(fd, pl.plane_id, props);
		scangrab_fb_info_get(fd, pl.fb_id, &info);
		fprintf(list, "plane %u crtc %u fb %u %ux%u type %lld zpos %lld at %lld,%lld %lldx%lld\n",
			pl.plane_id, pl.crtc_id, pl.fb_id, info.width_px, info.height_px,
			(long long)props[0], (long long)props[1], (long long)props[2],
			(long long)props[3], (long long)props[4], (long long)props[5]);
		dst_w = info.width_px / scale;
		dst_h = info.height_px / scale;
		if (!dst_w || !dst_h)
			continue;
		src = scangrab_map_fb(fd, &info, &map_size);
		rgb = malloc((size_t)dst_w * dst_h * SCANGRAB_PPM_BYTES_PER_PX);
		if (!rgb)
			abort();
		scangrab_downscale_nearest(src, info.pitch_bytes, info.width_px,
			info.height_px, scale, rgb);
		snprintf(path, sizeof path, "%s/plane_%u_fb%u.ppm", outdir,
			pl.plane_id, pl.fb_id);
		f = fopen(path, "wb");
		if (!f)
			scangrab_die("writing a plane's PPM", errno);
		fprintf(f, "%s\n%u %u\n%u\n", SCANGRAB_PPM_MAGIC, dst_w, dst_h,
			SCANGRAB_PPM_MAX_VALUE);
		fwrite(rgb, 1, (size_t)dst_w * dst_h * SCANGRAB_PPM_BYTES_PER_PX, f);
		if (fclose(f))
			scangrab_die("writing a plane's PPM", errno);
		free(rgb);
	}
	if (fclose(list))
		scangrab_die("writing planes.txt", errno);
	return EXIT_SUCCESS;
}

/* ---------------- main ---------------- */

static void scangrab_usage(FILE *f)
{
	fprintf(f,
		"usage: scangrab [-D CARD] [-n COUNT] [-i INTERVAL_MS] [-s SCALE] -o OUTDIR\n"
		"       scangrab -P [-D CARD] [-s SCALE] -o OUTDIR   (every plane's framebuffer)\n"
		"       scangrab --selftest\n"
		"  -D CARD          DRM card (default %s)\n"
		"  -n COUNT         number of grabs (default %u)\n"
		"  -i INTERVAL_MS   ms between grabs; 0 as fast as possible (default %u)\n"
		"  -s SCALE         downscale factor, nearest (default %u)\n"
		"  -o OUTDIR        output directory\n",
		SCANGRAB_DEFAULT_CARD_PATH, SCANGRAB_DEFAULT_GRAB_COUNT,
		SCANGRAB_DEFAULT_INTERVAL_MS, SCANGRAB_DEFAULT_SCALE);
}

static uint32_t scangrab_parse_u32(const char *what, const char *text)
{
	char *end;
	unsigned long v;

	errno = 0;
	v = strtoul(text, &end, 0);
	if (errno || end == text || *end != '\0' || v > UINT32_MAX) {
		fprintf(stderr, "scangrab: bad %s: '%s'\n", what, text);
		exit(EXIT_FAILURE);
	}
	return (uint32_t)v;
}

int main(int argc, char **argv)
{
	const char *card = SCANGRAB_DEFAULT_CARD_PATH;
	uint32_t count = SCANGRAB_DEFAULT_GRAB_COUNT;
	uint32_t interval_ms = SCANGRAB_DEFAULT_INTERVAL_MS;
	uint32_t scale = SCANGRAB_DEFAULT_SCALE;
	const char *outdir = NULL;
	int planes = 0;
	uint32_t crtc_id = 0;
	uint32_t fb_id;
	scangrab_fb_info info = {0};
	scangrab_grab *grabs;
	uint32_t dst_w, dst_h, frame_bytes;
	uint64_t total_bytes;
	size_t map_size = 0;
	const uint8_t *src;
	int fd, n;
	unsigned i;

	if (argc == 2 && !strcmp(argv[1], "--selftest"))
		return scangrab_selftest();

	for (int ai = 1; ai < argc; ai++) {
		const char *a = argv[ai];

		if (!strcmp(a, "-D") || !strcmp(a, "-n") || !strcmp(a, "-i") ||
		    !strcmp(a, "-s") || !strcmp(a, "-o")) {
			if (ai + 1 >= argc) {
				fprintf(stderr, "scangrab: %s needs an argument\n", a);
				return EXIT_FAILURE;
			}
			ai++;
		}
		if (!strcmp(a, "-P")) {
			planes = 1;
		} else if (!strcmp(a, "-D")) {
			card = argv[ai];
		} else if (!strcmp(a, "-n")) {
			count = scangrab_parse_u32("-n", argv[ai]);
		} else if (!strcmp(a, "-i")) {
			interval_ms = scangrab_parse_u32("-i", argv[ai]);
		} else if (!strcmp(a, "-s")) {
			scale = scangrab_parse_u32("-s", argv[ai]);
		} else if (!strcmp(a, "-o")) {
			outdir = argv[ai];
		} else {
			fprintf(stderr, "scangrab: unknown argument '%s'\n", a);
			scangrab_usage(stderr);
			return EXIT_FAILURE;
		}
	}
	if (!outdir) {
		scangrab_usage(stderr);
		return EXIT_FAILURE;
	}
	if (count == 0) {
		fprintf(stderr, "scangrab: -n must be at least 1\n");
		return EXIT_FAILURE;
	}
	if (scale < SCANGRAB_MIN_SCALE) {
		fprintf(stderr, "scangrab: -s must be at least %u\n",
			SCANGRAB_MIN_SCALE);
		return EXIT_FAILURE;
	}

	fd = open(card, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		scangrab_die("open of the DRM card", errno);
	if (planes)
		return scangrab_planes(fd, outdir, scale);

	fb_id = scangrab_find_scanout_fb(fd, &crtc_id);
	scangrab_fb_info_get(fd, fb_id, &info);
	if (info.width_px != SCANGRAB_DISPLAY_WIDTH_PX ||
	    info.height_px != SCANGRAB_DISPLAY_HEIGHT_PX ||
	    info.pitch_bytes != SCANGRAB_DISPLAY_PITCH_BYTES)
		fprintf(stderr,
			"scangrab: note: fb %u is %ux%u pitch %u, not %ux%u pitch %u\n",
			fb_id, info.width_px, info.height_px, info.pitch_bytes,
			SCANGRAB_DISPLAY_WIDTH_PX, SCANGRAB_DISPLAY_HEIGHT_PX,
			SCANGRAB_DISPLAY_PITCH_BYTES);

	dst_w = info.width_px / scale;
	dst_h = info.height_px / scale;
	if (dst_w == 0 || dst_h == 0) {
		fprintf(stderr, "scangrab: scale %u is larger than the framebuffer %ux%u\n",
			scale, info.width_px, info.height_px);
		return EXIT_FAILURE;
	}
	frame_bytes = dst_w * dst_h * SCANGRAB_PPM_BYTES_PER_PX;
	total_bytes = (uint64_t)frame_bytes * count;
	if (total_bytes > SCANGRAB_MEMORY_CAP_BYTES) {
		fprintf(stderr,
			"scangrab: %u grabs of %u bytes = %llu bytes, over the %u byte cap\n",
			count, frame_bytes, (unsigned long long)total_bytes,
			SCANGRAB_MEMORY_CAP_BYTES);
		return EXIT_FAILURE;
	}

	grabs = calloc(count, sizeof *grabs);
	if (!grabs)
		abort();

	for (n = 0; n < (int)count; n++) {
		struct timespec nap;
		uint64_t t0_us;

		if (n > 0 && interval_ms != 0) {
			nap.tv_sec = interval_ms / SCANGRAB_MS_PER_S;
			nap.tv_nsec = (long)(interval_ms % SCANGRAB_MS_PER_S) *
				SCANGRAB_US_PER_MS * SCANGRAB_NS_PER_US;
			while (nanosleep(&nap, &nap))
				;	/* EINTR: finish the nap */
		}
		t0_us = scangrab_now_us();
		grabs[n].time_ms = scangrab_now_ms();
		/* the fb_id changes on every page flip: re-read it each grab */
		fb_id = scangrab_crtc_fb(fd, crtc_id);
		grabs[n].fb_id = fb_id;
		if (fb_id != info.fb_id) {
			scangrab_fb_info_get(fd, fb_id, &info);
		}
		src = scangrab_map_fb(fd, &info, &map_size);
		if (map_size < (size_t)info.pitch_bytes * info.height_px) {
			errno = EINVAL;
			scangrab_die("framebuffer mapping is too small", errno);
		}
		grabs[n].rgb = malloc(frame_bytes);
		if (!grabs[n].rgb)
			abort();
		scangrab_downscale_nearest(src, info.pitch_bytes,
			info.width_px, info.height_px, scale, grabs[n].rgb);
		/* the bbox comes off the downscaled copy, which is in memory
		 * and cached; the grab itself never reads the full-resolution
		 * framebuffer. Reported in full-resolution coordinates. */
		{
			scangrab_bbox scaled_box = scangrab_diff_bbox(grabs[n].rgb,
				dst_w * SCANGRAB_PPM_BYTES_PER_PX, dst_w, dst_h,
				SCANGRAB_PPM_BYTES_PER_PX);

			grabs[n].bbox = scangrab_bbox_scale_back(&scaled_box, scale);
		}
		grabs[n].dur_us = scangrab_now_us() - t0_us;
	}

	if (mkdir(outdir, 0755) && errno != EEXIST)
		scangrab_die("mkdir of the output directory", errno);

	for (n = 0; n < (int)count; n++) {
		char path[4096];
		FILE *f;

		snprintf(path, sizeof path, "%s/grab_%04u_fb%u.ppm", outdir,
			(unsigned)n, grabs[n].fb_id);
		f = fopen(path, "wb");
		if (!f)
			scangrab_die("writing the PPM", errno);
		fprintf(f, "%s\n%u %u\n%u\n", SCANGRAB_PPM_MAGIC, dst_w, dst_h,
			SCANGRAB_PPM_MAX_VALUE);
		fwrite(grabs[n].rgb, 1, frame_bytes, f);
		if (fclose(f))
			scangrab_die("writing the PPM", errno);
	}

	{
		char path[4096];
		FILE *f;

		snprintf(path, sizeof path, "%s/grabs.txt", outdir);
		f = fopen(path, "w");
		if (!f)
			scangrab_die("writing grabs.txt", errno);
		for (n = 0; n < (int)count; n++)
			fprintf(f, "%u %llu %u %llu %d %d %d %d\n",
				(unsigned)n, (unsigned long long)grabs[n].time_ms,
				grabs[n].fb_id, (unsigned long long)grabs[n].dur_us,
				grabs[n].bbox.minx, grabs[n].bbox.miny,
				grabs[n].bbox.maxx, grabs[n].bbox.maxy);
		if (fclose(f))
			scangrab_die("writing grabs.txt", errno);
	}

	/* one summary line per distinct fb_id, in the order first seen */
	{
		uint32_t summarized[SCANGRAB_MAX_CACHED_FBS];
		unsigned summarized_count = 0;

		for (i = 0; i < (unsigned)count; i++) {
			unsigned s, k, grabs_with_box = 0, grabs_empty = 0;
			int32_t miny_lo = INT32_MAX, miny_hi = INT32_MIN;
			int32_t maxy_lo = INT32_MAX, maxy_hi = INT32_MIN;
			uint64_t miny_sum = 0, maxy_sum = 0;

			for (s = 0; s < summarized_count; s++)
				if (summarized[s] == grabs[i].fb_id)
					break;
			if (s < summarized_count)
				continue;	/* summarized with its first grab */
			if (summarized_count >= SCANGRAB_MAX_CACHED_FBS) {
				/* the mapping cache bounds distinct framebuffers,
				 * so this cannot happen */
				errno = E2BIG;
				scangrab_die("too many distinct framebuffers", errno);
			}
			summarized[summarized_count++] = grabs[i].fb_id;
			for (k = i; k < (unsigned)count && grabs[k].fb_id == grabs[i].fb_id; k++) {
				if (grabs[k].bbox.minx < 0) {
					grabs_empty++;
					continue;
				}
				grabs_with_box++;
				miny_sum += (uint32_t)grabs[k].bbox.miny;
				maxy_sum += (uint32_t)grabs[k].bbox.maxy;
				if (grabs[k].bbox.miny < miny_lo) miny_lo = grabs[k].bbox.miny;
				if (grabs[k].bbox.miny > miny_hi) miny_hi = grabs[k].bbox.miny;
				if (grabs[k].bbox.maxy < maxy_lo) maxy_lo = grabs[k].bbox.maxy;
				if (grabs[k].bbox.maxy > maxy_hi) maxy_hi = grabs[k].bbox.maxy;
			}
			printf("fb %u: %u grabs", grabs[i].fb_id, k - i);
			if (grabs_with_box)
				printf(", miny mean %.1f range %d-%d, maxy mean %.1f range %d-%d",
					(double)miny_sum / grabs_with_box, miny_lo, miny_hi,
					(double)maxy_sum / grabs_with_box, maxy_lo, maxy_hi);
			if (grabs_empty)
				printf(", %u with empty bbox", grabs_empty);
			printf("\n");
		}
	}

	for (n = 0; n < (int)count; n++)
		free(grabs[n].rgb);
	free(grabs);
	close(fd);
	return EXIT_SUCCESS;
}
