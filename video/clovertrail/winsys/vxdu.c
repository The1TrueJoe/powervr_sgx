/* SPDX-License-Identifier: MIT */
/*
 * vxdu.c — user-space backend for the MSVDX (Clover Trail). See vxdu.h.
 *
 * Start-up sequence, confirmed on the tablet: power the video island through
 * the P-Unit, then
 *   reset the core and the MTX -> SCU IPC 0xDE (or 0xDF with the signed image
 *   the first time) -> signature 0xA5A5A5A5 -> page directory in the four MMU
 *   banks -> INIT with the RENDEC buffers.
 * Without an IRQ: the line is shared with the SGX; this backend polls.
 * (vxdk.c uses the module's interrupt instead.)
 */
#define _GNU_SOURCE
#include "vxdu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/io.h>
#include <sys/stat.h>
#include <pthread.h>

#define GFX_RESOURCE   "/sys/bus/pci/devices/0000:00:02.0/resource"
#define PCI_ROOT       "/sys/bus/pci/devices/0000:00:00.0/config"
#define MSVDX_OFF      0x90000
#define MSVDX_LEN      0x4000
#define IPC_BASE       0xFF11C000UL
#define FW_PATH_DEF    "/lib/firmware/msvdx/ved_ctp_signed.bin"

#define VA_BASE        0x01000000u   /* first device address handed to buffers */
#define VA_END         0xF0000000u

#define LOG(...) do { if (vxdu_verbose) fprintf(stderr, "vxdu: " __VA_ARGS__); } while (0)

static int vxdu_verbose;
static volatile uint32_t *M;          /* bloque MSVDX */
static volatile uint32_t *IPC;        /* SCU mailbox */
static int pm_fd = -1;
static uint32_t *pd;                  /* page directory (CPU) */
static uint32_t pd_phys;
static uint32_t *pts[1024];           /* page tables (CPU) */
static uint32_t va_next = VA_BASE;
static vxdu_bo rendec0, rendec1;
static uint16_t fence_seq = 0x100;
static uint16_t last_done = 0;
static int last_err;
static int opened;
static volatile int fw_dead;          /* firmware sent HW_PANIC/FAILED: restart it */
static pthread_mutex_t qlock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t poll_thr;
static volatile int poll_run;
static struct timespec sent_at[256];
static double lat_sum; static unsigned lat_n;
static double wait_ms; static unsigned wait_n, wait_loops, qfull_loops;
static int mmu_dirty = 1;          /* tables changed since the last DECODE */

uint32_t vxdu_rd(uint32_t off) { return M[off / 4]; }
void vxdu_wr(uint32_t off, uint32_t v) { M[off / 4] = v; }
uint32_t vxdu_pd_phys(void) { return pd_phys; }

static uint64_t pfn_of(void *va)
{
	uint64_t e = 0;
	if (pread(pm_fd, &e, 8, ((uintptr_t)va / 4096) * 8) != 8) return 0;
	if (!(e & (1ULL << 63))) return 0;
	return e & ((1ULL << 55) - 1);
}

void vxdu_flush(const void *p, size_t n)
{
	const char *c = (const char *)((uintptr_t)p & ~63u);
	const char *end = (const char *)p + n;
	for (; c < end; c += 64)
		__asm__ volatile("clflush (%0)" :: "r"(c) : "memory");
	__asm__ volatile("mfence" ::: "memory");
}

void vxdu_bo_flush(vxdu_bo *bo) { vxdu_flush(bo->cpu, bo->size); }

static void *page_alloc(unsigned n, uint32_t *pfns)
{
	void *p = mmap(NULL, (size_t)n * 4096, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS | MAP_LOCKED | MAP_POPULATE, -1, 0);
	if (p == MAP_FAILED) return NULL;
	memset(p, 0, (size_t)n * 4096);
	for (unsigned i = 0; i < n; i++) {
		uint64_t f = pfn_of((char *)p + (size_t)i * 4096);
		if (!f || f >= (1ULL << 20)) { munmap(p, (size_t)n * 4096); return NULL; }
		if (pfns) pfns[i] = (uint32_t)f;
	}
	return p;
}

static int map_page(uint32_t va, uint32_t pfn)
{
	unsigned pdi = va >> 22, pti = (va >> 12) & 0x3ff;
	if (!pts[pdi]) {
		uint32_t f;
		pts[pdi] = page_alloc(1, &f);
		if (!pts[pdi]) return -1;
		pd[pdi] = (f << 12) | 1;
		vxdu_flush(&pd[pdi], 4);
	}
	static int pte_extra = -1;
	if (pte_extra < 0) pte_extra = getenv("VXDU_PTE_FLAGS") ? (int)strtoul(getenv("VXDU_PTE_FLAGS"), 0, 0) : 0;
	pts[pdi][pti] = (pfn << 12) | 1 | (uint32_t)pte_extra;    /* PSB_PTE_VALID (+ 0x8 = PSB_PTE_CACHED) */
	return 0;
}

int vxdu_bo_alloc(vxdu_bo *bo, uint32_t size)
{
	unsigned n = (size + 4095) / 4096;
	memset(bo, 0, sizeof(*bo));
	bo->pfn = calloc(n, sizeof(uint32_t));
	if (!bo->pfn) return -ENOMEM;
	bo->cpu = page_alloc(n, bo->pfn);
	if (!bo->cpu) { free(bo->pfn); return -ENOMEM; }
	if (va_next + n * 4096 > VA_END) return -ENOSPC;
	bo->dev = va_next;
	bo->size = n * 4096;
	va_next += (n + 1) * 4096;            /* pagina de guarda */
	for (unsigned i = 0; i < n; i++)
		if (map_page(bo->dev + i * 4096, bo->pfn[i])) return -ENOMEM;
	for (unsigned i = 0; i < n; i++)
		vxdu_flush(&pts[(bo->dev + i * 4096) >> 22][((bo->dev + i * 4096) >> 12) & 0x3ff], 4);
	vxdu_bo_flush(bo);
	/* invalidate the MSVDX TLB */
	if (M) { M[0x680 / 4] = 0x8; M[0x680 / 4] = 0; }
	mmu_dirty = 1;
	return 0;
}

void vxdu_bo_free(vxdu_bo *bo)
{
	/* the VA is not recycled (bump allocator): only the mapping is cleared */
	unsigned n = bo->size / 4096;
	for (unsigned i = 0; i < n; i++) {
		uint32_t va = bo->dev + i * 4096;
		if (pts[va >> 22]) { pts[va >> 22][(va >> 12) & 0x3ff] = 0;
			vxdu_flush(&pts[va >> 22][(va >> 12) & 0x3ff], 4); }
	}
	if (M) { M[0x680 / 4] = 0x8; M[0x680 / 4] = 0; }
	mmu_dirty = 1;
	if (bo->cpu) munmap(bo->cpu, bo->size);
	free(bo->pfn);
	memset(bo, 0, sizeof(*bo));
}

/* ---------- IPC al SCU ---------- */
static int scu_cmd(uint32_t cmd, uint32_t sptr, uint32_t wbuf)
{
	for (int i = 0; i < 100000 && (IPC[1] & 1); i++) usleep(10);
	if (IPC[1] & 1) return -EBUSY;
	IPC[0x80 / 4] = wbuf;
	IPC[0x08 / 4] = sptr;
	IPC[0x0C / 4] = 0;
	IPC[0] = cmd;
	for (int i = 0; i < 1000000 && (IPC[1] & 1); i++) usleep(10);
	uint32_t s = IPC[1];
	if (s & 1) return -ETIMEDOUT;
	return (s & 2) ? (int)((s >> 16) & 0xff) : 0;
}

static int load_signed_fw(void)
{
	const char *path = getenv("VXDU_FW") ? getenv("VXDU_FW") : FW_PATH_DEF;
	int fd = open(path, O_RDONLY);
	if (fd < 0) { fprintf(stderr, "vxdu: firmware %s not found\n", path); return -ENOENT; }
	struct stat st; fstat(fd, &st);
	unsigned n = (st.st_size + 4095) / 4096;
	/* necesita memoria fisicamente contigua: buscar n paginas seguidas en un pool */
	const unsigned POOLP = 2048;
	uint8_t *pool = mmap(NULL, POOLP * 4096, PROT_READ | PROT_WRITE,
			     MAP_PRIVATE | MAP_ANONYMOUS | MAP_LOCKED | MAP_POPULATE, -1, 0);
	if (pool == MAP_FAILED) { close(fd); return -ENOMEM; }
	unsigned run = 0, start = 0; uint64_t prev = 0;
	for (unsigned i = 0; i < POOLP; i++) {
		uint64_t p = pfn_of(pool + (size_t)i * 4096);
		if (p && p < (1ULL << 20) && run && p == prev + 1) run++;
		else { run = p ? 1 : 0; start = i; }
		prev = p;
		if (run == n) break;
	}
	int ret = -ENOMEM;
	if (run == n) {
		uint8_t *buf = pool + (size_t)start * 4096;
		if (read(fd, buf, st.st_size) == st.st_size) {
			vxdu_flush(buf, st.st_size);
			ret = scu_cmd(0xDF, (uint32_t)(pfn_of(buf) * 4096), (uint32_t)st.st_size);
			LOG("SCU 0xDF -> %d\n", ret);
			usleep(100000);
		}
	}
	munmap(pool, POOLP * 4096);
	close(fd);
	return ret;
}

/* ---------- arranque ---------- */
static void core_reset_and_prep(void)
{
	int i;
	M[0x620 / 4] = 1; (void)M[0x620 / 4];
	M[0x620 / 4] = 0x7f; (void)M[0x620 / 4];
	M[0x600 / 4] = 0xfffffeffu; (void)M[0x600 / 4];
	M[0x600 / 4] = 0;
	for (i = 0; i < 10000 && (M[0x6D0 / 4] & 0xff); i++) usleep(100);
	M[0x600 / 4] = 0x100;
	for (i = 0; i < 100000 && (M[0x600 / 4] & 0x100); i++) usleep(100);
	M[0x610 / 4] = 0;                 /* no host IRQ (line shared with the SGX) */
	M[0x60C / 4] = 0xffffffffu;
	M[0x620 / 4] = 1; (void)M[0x620 / 4];
	M[0x620 / 4] = 0x7f; (void)M[0x620 / 4];
	M[0x60C / 4] = 0x4000;
	M[0x200 / 4] = 1;                 /* MTX reset */
	M[0x2FE0 / 4] = 0; M[0x2FDC / 4] = 0; M[0x2FD4 / 4] = 0; M[0x2FD8 / 4] = 0;
	M[0x2FE8 / 4] = 0; M[0x2FEC / 4] = 0; M[0x2FF4 / 4] = 0; M[0x2FFC / 4] = 0;
	M[0x2FF8 / 4] = 0;                /* flags */
	M[0x208 / 4] = 199;
}

static int wait_sig(void)
{
	for (int i = 0; i < 1000; i++) {
		if (M[0x2FE0 / 4] == 0xA5A5A5A5u) return 0;
		usleep(1000);
	}
	return -1;
}

static void set_mmu(void)
{
	M[0x688 / 4] = 0;
	M[0x694 / 4] = pd_phys; M[0x6A4 / 4] = pd_phys;
	M[0x6B4 / 4] = pd_phys; M[0x6C4 / 4] = pd_phys;
	M[0x690 / 4] = 0;                 /* MMU_CONTROL2 (sin tiling 512x8) */
	M[0x680 / 4] = 0x8; usleep(1000); M[0x680 / 4] = 0;
}

static int mtx_queue_write(const uint32_t *w, uint32_t nwords)
{
	uint32_t info = M[0x2FF0 / 4], off = info >> 16, sz = info & 0xffff;
	if (!sz || nwords >= sz) return -EINVAL;
	for (int tries = 0; tries < 2000; tries++) {
		uint32_t rd = M[0x2FF4 / 4], wr = M[0x2FFC / 4];
		uint32_t free_words = (rd > wr) ? rd - wr - 1 : sz - wr + rd - 1;
		uint32_t tail = sz - wr;
		if (nwords > tail) {
			/* does not fit before the end: a padding message (id 0) up to it */
			if (free_words < tail + nwords) { usleep(1000); continue; }
			M[(0x2000 + off + wr * 4) / 4] = (tail * 4) & 0xff;
			wr = 0;
			M[0x2FFC / 4] = wr;
			continue;
		}
		if (free_words < nwords) { qfull_loops++; usleep(1000); continue; }
		for (uint32_t i = 0; i < nwords; i++) {
			M[(0x2000 + off + wr * 4) / 4] = w[i];
			wr = (wr + 1 == sz) ? 0 : wr + 1;
		}
		M[0x2FFC / 4] = wr;
		M[0x080 / 4] = 1;                 /* MTX_KICK */
		return 0;
	}
	return -ETIMEDOUT;
}

static void *poll_main(void *arg)
{
	(void)arg;
	while (poll_run) {
		vxdu_poll();
		usleep(500);
	}
	return NULL;
}

/* restart after a panic: reset + 0xDE + MMU + INIT (BOs and page tables stay) */
static uint32_t init_msg[4];
static int fw_restart(void)
{
	core_reset_and_prep();
	int r = scu_cmd(0xDE, 0, 0);
	if (r != 0 || wait_sig()) {
		core_reset_and_prep();
		if (load_signed_fw() || wait_sig()) { fprintf(stderr, "vxdu: could not restart the firmware\n"); return -1; }
	}
	set_mmu();
	mmu_dirty = 1;
	if (mtx_queue_write(init_msg, 4)) return -1;
	for (int i = 0; i < 100 && M[0x2FF4 / 4] != M[0x2FFC / 4]; i++) usleep(1000);
	usleep(20000);
	last_err = 0;
	fw_dead = 0;
	return 0;
}

int vxdu_open(void)
{
	if (opened) return 0;
	vxdu_verbose = getenv("VXDU_DEBUG") != NULL;
	int fd = open("/dev/mem", O_RDWR | O_SYNC);
	if (fd < 0) { perror("vxdu: /dev/mem"); return -errno; }
	FILE *f = fopen(GFX_RESOURCE, "r");
	unsigned long long bar0 = 0;
	if (!f || fscanf(f, "%llx", &bar0) != 1 || !bar0) { fprintf(stderr, "vxdu: sin BAR0\n"); return -ENODEV; }
	fclose(f);
	M = mmap(NULL, MSVDX_LEN, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)(bar0 + MSVDX_OFF));
	IPC = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, IPC_BASE);
	close(fd);
	if (M == MAP_FAILED || IPC == MAP_FAILED) { perror("vxdu: mmap"); return -EIO; }
	if (M[0x630 / 4] != 0x03038fffu) { fprintf(stderr, "vxdu: CORE_ID inesperado %08x\n", M[0x630 / 4]); return -ENODEV; }
	pm_fd = open("/proc/self/pagemap", O_RDONLY);
	if (pm_fd < 0) { perror("vxdu: pagemap"); return -errno; }

	uint32_t f0;
	pd = page_alloc(1, &f0);
	if (!pd) return -ENOMEM;
	pd_phys = f0 << 12;

	core_reset_and_prep();
	int r = scu_cmd(0xDE, 0, 0);
	LOG("SCU 0xDE -> %d\n", r);
	if (r != 0 || wait_sig()) {
		core_reset_and_prep();
		r = load_signed_fw();
		if (r != 0) { fprintf(stderr, "vxdu: the SCU rejected the firmware (%d)\n", r); return -EIO; }
	}
	if (wait_sig()) { fprintf(stderr, "vxdu: firmware sin firma (FW_STATUS=%u)\n", M[0x2FD0 / 4]); return -EIO; }
	LOG("firmware vivo, id %08x\n", M[0x2FD4 / 4]);

	set_mmu();
	/* RENDEC: 2 MB + 512 KB as this decoder is sized elsewhere; 4 MB + 1 MB here */
	unsigned ra = 0x400, rb = 0x100;
	if (getenv("VXDU_RENDEC")) sscanf(getenv("VXDU_RENDEC"), "%x,%x", &ra, &rb);
	if (vxdu_bo_alloc(&rendec0, ra * 4096) || vxdu_bo_alloc(&rendec1, rb * 4096))
		return -ENOMEM;
	uint32_t init[4] = { 0x00008010, rendec0.dev, rendec1.dev, (rb << 16) | ra };
	memcpy(init_msg, init, sizeof(init));
	if (mtx_queue_write(init, 4)) return -EIO;
	for (int i = 0; i < 100 && M[0x2FF4 / 4] != M[0x2FFC / 4]; i++) usleep(1000);
	usleep(20000);                        /* INIT and DECODE cannot share one kick */
	opened = 1;
	if (!getenv("VXDU_NOTHREAD")) { poll_run = 1; pthread_create(&poll_thr, NULL, poll_main, NULL); }
	LOG("listo: PD=%08x rendec0=%08x rendec1=%08x\n", pd_phys, rendec0.dev, rendec1.dev);
	return 0;
}

void vxdu_close(void)
{
	if (!M) return;
	if (poll_run) { poll_run = 0; pthread_join(poll_thr, NULL); }
	if (getenv("VXDU_STATS") && lat_n)
		fprintf(stderr, "vxdu: %u fences, latencia media envio->COMPLETED %.2f ms; %u waits, %.0f ms esperando, %u vueltas; cola llena %u veces\n", lat_n, lat_sum / lat_n, wait_n, wait_ms, wait_loops, qfull_loops);
	M[0x200 / 4] = 1;                     /* MTX in reset */
	usleep(1000);
	M[0x694 / 4] = 0; M[0x6A4 / 4] = 0; M[0x6B4 / 4] = 0; M[0x6C4 / 4] = 0;
	M[0x680 / 4] = 0x8; usleep(1000); M[0x680 / 4] = 0;
	opened = 0;
}

/* ---------- mensajes ---------- */
static void poll_locked(void);
void vxdu_poll(void)
{
	pthread_mutex_lock(&qlock);
	poll_locked();
	pthread_mutex_unlock(&qlock);
}

static void poll_locked(void)
{
	uint32_t hi = M[0x2FE4 / 4], hoff = hi >> 16, hsz = hi & 0xffff;
	uint32_t r = M[0x2FE8 / 4], w = M[0x2FEC / 4];
	if (!hsz) return;
	while (r != w) {
		uint32_t h = M[(0x2000 + hoff + r * 4) / 4];
		uint32_t nw = ((h & 0xff) + 3) / 4, id = (h >> 8) & 0xff, fence = h >> 16;
		uint32_t body[8] = { 0 };
		for (uint32_t k = 0; k < nw; k++) {
			if (k < 8) body[k] = M[(0x2000 + hoff + r * 4) / 4];
			r = (r + 1 == hsz) ? 0 : r + 1;
		}
		if (nw == 0) r = (r + 1 == hsz) ? 0 : r + 1;
		LOG("MTX->host id=%02x fence=%04x %08x %08x %08x\n", id, fence, body[1], body[2], body[3]);
		if (id == 0xC0 || id == 0xC1) {
			struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
			struct timespec *t0 = &sent_at[fence & 255];
			if (t0->tv_sec) { lat_sum += (now.tv_sec - t0->tv_sec) * 1e3 + (now.tv_nsec - t0->tv_nsec) / 1e6; lat_n++; t0->tv_sec = 0; }
			last_done = fence;
		}
		else if (id == 0xC5 || id == 0xC7) {
			fprintf(stderr, "vxdu: firmware %s (fence %04x, estado %08x, mb %08x)\n", id == 0xC7 ? "HW_PANIC" : "FAILED", fence, body[2], body[3]);
			last_err = (fence << 16) | id; last_done = fence;
			if (id == 0xC7) fw_dead = 1;
		}
	}
	M[0x2FE8 / 4] = r;
	if (M[0x2FD0 / 4] == 3) { M[0x60C / 4] = 0x4000; M[0x2FD0 / 4] = 4; }
}

static int fw_restart(void);
int vxdu_send(uint32_t *msgs, uint32_t nbytes)
{
	int fence = -1;
	pthread_mutex_lock(&qlock);
	if (fw_dead) {
		fprintf(stderr, "vxdu: restarting the firmware after a panic\n");
		if (fw_restart()) { pthread_mutex_unlock(&qlock); return -1; }
	}
	uint32_t pos = 0;
	while (pos + 4 <= nbytes) {
		uint32_t *m = msgs + pos / 4;
		uint32_t size = m[0] & 0xff, id = (m[0] >> 8) & 0xff;
		if (size < 4 || pos + size > nbytes) break;
		if (id == 0x81 || id == 0x82 || id == 0x83 || id == 0x84 || id == 0x85 ||
		    id == 0x40 || id == 0x41 || id == 0x42 || id == 0x43) {
			fence = fence_seq++;
			if (fence_seq == 0xffff) fence_seq = 0x100;
			m[0] = (m[0] & 0xffff) | ((uint32_t)fence << 16);
			if (id == 0x81 || id == 0x84) {
				/* fw_decode_msg: +0x0C context:8 | mmu_ptd:24 */
				m[3] = (m[3] & 0xff) | (pd_phys & ~0xffu);
				if (mmu_dirty) { m[1] |= 0x10; mmu_dirty = 0; }   /* FW_INVALIDATE_MMU */
			} else if (size >= 16) {
				/* deblock: +0x0C mmu_context */
				m[3] = (m[3] & 0xff) | (pd_phys & ~0xffu);
			}
		}
		if (fence >= 0) clock_gettime(CLOCK_MONOTONIC, &sent_at[fence & 255]);
		LOG("send id=%02x size=%u fence=%d w1=%08x\n", (m[0] >> 8) & 0xff, size, (int)(m[0] >> 16), size > 4 ? m[1] : 0);
		if (mtx_queue_write(m, size / 4)) { pthread_mutex_unlock(&qlock); return -1; }
		pos += size;
	}
	pthread_mutex_unlock(&qlock);
	return fence;
}

int vxdu_wait(int fence, int timeout_ms)
{
	struct timespec t0, t;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (;;) {
		if (!poll_run) vxdu_poll();
		if ((int16_t)(last_done - (uint16_t)fence) >= 0) {
			clock_gettime(CLOCK_MONOTONIC, &t);
			wait_ms += (t.tv_sec - t0.tv_sec) * 1e3 + (t.tv_nsec - t0.tv_nsec) / 1e6;
			wait_n++;
			if (last_err && (uint16_t)(last_err >> 16) == (uint16_t)fence) { last_err = 0; return -2; }
			return 0;
		}
		if (fw_dead) return -2;
		clock_gettime(CLOCK_MONOTONIC, &t);
		if ((t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000 > timeout_ms) return -1;
		wait_loops++;
		usleep(200);
	}
}
