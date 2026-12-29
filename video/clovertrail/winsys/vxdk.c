/* SPDX-License-Identifier: MIT */
/*
 * vxdk.c — the MSVDX backend over the msvdx.ko kernel module.
 * Same API as vxdu.h, without root: a DRM render node with GEM BOs, submit
 * and wait.
 *
 * The node is found by driver name ("msvdx") among /dev/dri/renderD*, because
 * libva may have given us another device's fd (X11/DRI3 -> powervr_sgx).
 * VXDK_DEVICE=/dev/dri/renderDNNN overrides it.
 */
#define _GNU_SOURCE
#include "vxdu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <pthread.h>
#include <xf86drm.h>
#include "msvdx_drm.h"

static int fd = -1;

/* Per-operation time counters (VXDU_STATS=1): they separate decoder time
 * from mapping, allocation and download time.
 * decodificacion (submit/wait) de gestion de memoria (create/mmap/flush).
 * Printed when the node is closed. */
struct vxdk_stats {
	unsigned long long n_create, t_create;	/* ioctl BO_CREATE */
	unsigned long long n_mmap, t_mmap;	/* BO_MMAP_OFFSET + mmap() */
	unsigned long long n_free, t_free;	/* munmap + GEM_CLOSE */
	unsigned long long n_flush, t_flush;	/* clflush de BOs sucios */
	unsigned long long n_submit, t_submit;	/* ioctl SUBMIT */
	unsigned long long n_wait, t_wait, t_wait_max;	/* ioctl BO_WAIT */
	unsigned long long n_export, t_export;
};
static struct vxdk_stats st;
static int stats_on = -1;

static double now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static int want_stats(void)
{
	if (stats_on < 0)
		stats_on = getenv("VXDU_STATS") != NULL;
	return stats_on;
}

static void stats_dump(void)
{
	if (!want_stats())
		return;
	fprintf(stderr,
		"vxdk: create %llu/%llu ms  mmap %llu/%llu ms  free %llu/%llu ms  "
		"flush %llu/%llu ms  submit %llu/%llu ms  wait %llu/%llu ms (max %.2f)  export %llu/%llu ms\n",
		st.n_create, st.t_create, st.n_mmap, st.t_mmap, st.n_free, st.t_free,
		st.n_flush, st.t_flush, st.n_submit, st.t_submit,
		st.n_wait, st.t_wait, (double)st.t_wait_max / 1000.0,
		st.n_export, st.t_export);
}

static int is_msvdx(int f)
{
	drmVersionPtr v = drmGetVersion(f);
	int ok = v && v->name && !strcmp(v->name, "msvdx");
	if (v)
		drmFreeVersion(v);
	return ok;
}

int vxdu_open(void)
{
	char path[64];
	const char *dev = getenv("VXDK_DEVICE");

	if (fd >= 0)
		return 0;
	if (dev) {
		fd = open(dev, O_RDWR | O_CLOEXEC);
		if (fd >= 0 && !is_msvdx(fd)) { close(fd); fd = -1; }
	}
	for (int i = 128; fd < 0 && !dev && i < 192; i++) {
		snprintf(path, sizeof(path), "/dev/dri/renderD%d", i);
		int f = open(path, O_RDWR | O_CLOEXEC);
		if (f < 0)
			continue;
		if (is_msvdx(f))
			fd = f;
		else
			close(f);
	}
	if (fd < 0) {
		fprintf(stderr, "vxdk: no render node of the msvdx driver (modprobe msvdx?)\n");
		return -ENODEV;
	}
	if (want_stats())
		atexit(stats_dump);

	if (getenv("VXDU_DEBUG")) {
		struct drm_msvdx_get_param p = { .param = DRM_MSVDX_PARAM_FW_ID };
		ioctl(fd, DRM_IOCTL_MSVDX_GET_PARAM, &p);
		fprintf(stderr, "vxdk: msvdx abierto, firmware %08llx\n", (unsigned long long)p.value);
	}
	return 0;
}

void vxdu_close(void)
{
	/* cache BOs are dropped before the node is closed */
	void vxdk_pool_drain(void);

	vxdk_pool_drain();
	/* the kernel waits for pending jobs before the memory goes away */
	if (fd >= 0)
		close(fd);
	fd = -1;
}

/*
 * Large-BO cache. ffmpeg downloads every frame with vaDeriveImage/
 * vaDestroyImage, and that created and freed a 3 MB image per frame: 3.4 ms
 * of BO_CREATE plus 0.7 ms of munmap + GEM_CLOSE, measured. The kernel keeps
 * the BO alive and it can be reused as is (same device address), so freed
 * ones are kept and a new one is only asked for when none is free. Only large
 * allocations (images and surfaces) are cached; small command structures are
 * not worth holding memory for.
 */
#define POOL_MAX	4
#define POOL_MIN_SIZE	(1u << 20)
#define POOL_MAX_BYTES	(14u << 20)

static struct {
	pthread_mutex_t lock;
	int n;
	unsigned long long bytes;
	vxdu_bo slot[POOL_MAX];
} pool = { .lock = PTHREAD_MUTEX_INITIALIZER };

static void pool_put_locked(vxdu_bo *bo)
{
	pool.slot[pool.n] = *bo;
	pool.bytes += bo->size;
	pool.n++;
	memset(bo, 0, sizeof(*bo));
}

/* Unmap a BO and close its handle, without going through the cache. */
static void bo_destroy(vxdu_bo *bo)
{
	double t0 = want_stats() ? now_ms() : 0;

	if (bo->cpu)
		munmap(bo->cpu, bo->size);
	if (bo->handle && fd >= 0) {
		struct drm_gem_close gc = { .handle = bo->handle };

		ioctl(fd, DRM_IOCTL_GEM_CLOSE, &gc);
	}
	st.n_free++;
	st.t_free += (unsigned long long)((now_ms() - t0) * 1000);
	memset(bo, 0, sizeof(*bo));
}

/*
 * Not vxdu_bo_free(): it would put idle BOs straight back into the cache, and
 * after the next vxdu_open() their handles can name other BOs.
 */
void vxdk_pool_drain(void)
{
	pthread_mutex_lock(&pool.lock);
	while (pool.n > 0)
		bo_destroy(&pool.slot[--pool.n]);
	pool.bytes = 0;
	pthread_mutex_unlock(&pool.lock);
}

int vxdu_bo_alloc(vxdu_bo *bo, uint32_t size)
{
	struct drm_msvdx_bo_create c = { .size = size };
	struct drm_msvdx_bo_mmap_offset o = { 0 };
	uint32_t asize = (size + 4095) & ~4095u;

	memset(bo, 0, sizeof(*bo));
	if (fd < 0 && vxdu_open())
		return -ENODEV;
	if (asize >= POOL_MIN_SIZE) {
		pthread_mutex_lock(&pool.lock);
		for (int i = 0; i < pool.n; i++) {
			if (pool.slot[i].size != asize)
				continue;
			/* the MSVDX may still be using it: then it does not count */
			if (vxdu_bo_wait(&pool.slot[i], 0) != 0)
				continue;
			*bo = pool.slot[i];
			pool.bytes -= bo->size;
			pool.slot[i] = pool.slot[--pool.n];
			memset(&pool.slot[pool.n], 0, sizeof(pool.slot[0]));
			pthread_mutex_unlock(&pool.lock);
			return 0;
		}
		pthread_mutex_unlock(&pool.lock);
	}
	{
		double t0 = want_stats() ? now_ms() : 0;

		if (ioctl(fd, DRM_IOCTL_MSVDX_BO_CREATE, &c))
			return -errno;
		st.n_create++;
		st.t_create += (unsigned long long)((now_ms() - t0) * 1000);
	}
	o.handle = c.handle;
	{
		double t0 = want_stats() ? now_ms() : 0;

		if (ioctl(fd, DRM_IOCTL_MSVDX_BO_MMAP_OFFSET, &o))
			goto fail;
		bo->size = (size + 4095) & ~4095u;
		bo->cpu = mmap(NULL, bo->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)o.offset);
		st.n_mmap++;
		st.t_mmap += (unsigned long long)((now_ms() - t0) * 1000);
	}
	if (bo->cpu == MAP_FAILED) {
		bo->cpu = NULL;
		goto fail;
	}
	bo->handle = c.handle;
	bo->dev = c.dev_addr;
	return 0;
fail:
	{
		int e = -errno;
		struct drm_gem_close gc = { .handle = c.handle };
		ioctl(fd, DRM_IOCTL_GEM_CLOSE, &gc);
		return e ? e : -EIO;
	}
}

void vxdu_bo_free(vxdu_bo *bo)
{
	/* the kernel holds the BO while a job uses it: no need to wait here */
	if (bo->cpu && bo->handle && fd >= 0 && bo->size >= POOL_MIN_SIZE) {
		pthread_mutex_lock(&pool.lock);
		if (pool.n < POOL_MAX && pool.bytes + bo->size <= POOL_MAX_BYTES &&
		    vxdu_bo_wait(bo, 0) == 0) {
			pool_put_locked(bo);
			pthread_mutex_unlock(&pool.lock);
			return;
		}
		pthread_mutex_unlock(&pool.lock);
	}
	bo_destroy(bo);
}

void vxdu_flush(const void *p, size_t n)
{
	const char *c = (const char *)((uintptr_t)p & ~63u);
	const char *end = (const char *)p + n;
	for (; c < end; c += 64)
		__asm__ volatile("clflush (%0)" :: "r"(c) : "memory");
	__asm__ volatile("mfence" ::: "memory");
}

void vxdu_bo_flush(vxdu_bo *bo)
{
	if (want_stats()) {
		double t0 = now_ms();

		vxdu_flush(bo->cpu, bo->size);
		st.n_flush++;
		st.t_flush += (unsigned long long)((now_ms() - t0) * 1000);
		return;
	}
	vxdu_flush(bo->cpu, bo->size);
}

int vxdu_submit(const uint32_t *handles, int nbos, uint32_t *msgs, uint32_t nbytes)
{
	struct drm_msvdx_submit s = {
		.msgs = (uintptr_t)msgs,
		.bo_handles = (uintptr_t)handles,
		.msg_size = nbytes,
		.bo_count = (uint32_t)nbos,
	};
	double t0 = want_stats() ? now_ms() : 0;

	if (ioctl(fd, DRM_IOCTL_MSVDX_SUBMIT, &s)) {
		fprintf(stderr, "vxdk: submit fallo: %s\n", strerror(errno));
		return -1;
	}
	st.n_submit++;
	st.t_submit += (unsigned long long)((now_ms() - t0) * 1000);
	return (int)(s.seqno & 0x7fffffff) | 1;
}

int vxdu_bo_wait(vxdu_bo *bo, int timeout_ms)
{
	struct drm_msvdx_bo_wait w = {
		.handle = bo->handle,
		.timeout_ns = (int64_t)timeout_ms * 1000000,
	};
	double t0 = want_stats() ? now_ms() : 0;
	int ret = 0;

	if (ioctl(fd, DRM_IOCTL_MSVDX_BO_WAIT, &w))
		ret = errno == ETIME ? -1 : -2;
	if (want_stats()) {
		unsigned long long dt = (unsigned long long)((now_ms() - t0) * 1000);

		st.n_wait++;
		st.t_wait += dt;
		if (dt > st.t_wait_max)
			st.t_wait_max = dt;
	}
	return ret;
}

int vxdu_export_fd(vxdu_bo *bo)
{
	int out = -1;

	if (fd < 0 || !bo->handle || drmPrimeHandleToFD(fd, bo->handle, DRM_CLOEXEC | DRM_RDWR, &out))
		return -1;
	return out;
}

/* they only existed to debug the user-space backend */
uint32_t vxdu_pd_phys(void) { return 0; }
void vxdu_poll(void) { }
uint32_t vxdu_rd(uint32_t off) { (void)off; return 0; }
void vxdu_wr(uint32_t off, uint32_t v) { (void)off; (void)v; }
