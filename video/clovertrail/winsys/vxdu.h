/* SPDX-License-Identifier: MIT */
/*
 * vxdu — user-space backend for the Clover Trail MSVDX decoder (ElitePad 900).
 * It replaces what the DRM "psb" driver did on Android/Medfield: map the
 * decoder window, start the firmware, own the MMU and hand out BOs.
 * power, firmware load (through the SCU), MMU, memory and message queue.
 *
 * Requires root (/dev/mem, /proc/self/pagemap, ioperm). One process at a time.
 */
#ifndef VXDU_H
#define VXDU_H
#include <stdint.h>
#include <stddef.h>

typedef struct vxdu_bo {
	void *cpu;          /* CPU mapping (cacheable: use vxdu_bo_flush) */
	uint32_t dev;       /* device address (MSVDX MMU) */
	uint32_t size;      /* bytes (multiplo de 4 KB) */
	uint32_t *pfn;      /* PFN of each page (user-space backend only) */
	uint32_t handle;    /* GEM handle (kernel backend, vxdk.c) */
} vxdu_bo;

/* Power the island, (re)start the firmware, set the MMU up and send INIT. 0 = ok */
int vxdu_open(void);
/* MTX in reset and MMU to 0: call before exiting, or the block points at freed memory */
void vxdu_close(void);

int  vxdu_bo_alloc(vxdu_bo *bo, uint32_t size);
void vxdu_bo_free(vxdu_bo *bo);
/* write back the range's cache lines (before the hardware reads them) and
 * invalidate them (before reading what the hardware wrote) */
void vxdu_flush(const void *p, size_t n);
void vxdu_bo_flush(vxdu_bo *bo);

/* the MMU page directory (for the messages' mmu_ptd field) */
uint32_t vxdu_pd_phys(void);

/* Sends one or more concatenated MTX messages (header: byte 0 size, byte 1 id).
 * DECODE (0x81) and DEBLOCK get fence and mmu_ptd, as the psb kernel did.
 * Returns the last message's fence, or -1. */
int vxdu_send(uint32_t *msgs, uint32_t nbytes);
/* Wait for the fence's COMPLETED. 0 ok, -1 timeout, -2 panic/failed */
int vxdu_wait(int fence, int timeout_ms);
/* Drain the MTX->host queue without waiting */
void vxdu_poll(void);

/* Kernel backend (vxdk.c): submit with the BOs the messages reach, and wait
 * per BO. vxdu_submit returns > 0 or -1; vxdu_bo_wait 0 ok, -1 timeout, -2 error */
int vxdu_submit(const uint32_t *handles, int nbos, uint32_t *msgs, uint32_t nbytes);
int vxdu_bo_wait(vxdu_bo *bo, int timeout_ms);
/* dma-buf (PRIME) export of the BO; the caller closes the fd. -1 on failure */
int vxdu_export_fd(vxdu_bo *bo);

/* register of the MSVDX block (direct read/write; debug only) */
uint32_t vxdu_rd(uint32_t off);
void vxdu_wr(uint32_t off, uint32_t v);

#endif
