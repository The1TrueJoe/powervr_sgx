/* SPDX-License-Identifier: (GPL-2.0 WITH Linux-syscall-note) OR MIT */
/*
 * uAPI of msvdx: the MSVDX (VXD) video decoder of Intel Clover Trail (Atom Z2760).
 *
 * The kernel owns the firmware, the decoder's MMU and its message queue. User
 * space (the psb_video VA-API driver) builds the command buffers itself: every
 * buffer object has a fixed device address in the client's own MMU context,
 * returned at creation, so relocations are resolved in user space and a submit
 * only names the buffers it uses.
 *
 * Buffers are cached, CPU-mapped shmem: the decoder does not snoop, so user
 * space writes back (clflush) what the CPU wrote before submitting and discards
 * its cache lines before reading what the decoder wrote.
 */
#ifndef _MSVDX_DRM_H_
#define _MSVDX_DRM_H_

#include "drm.h"

#if defined(__cplusplus)
extern "C" {
#endif

#define DRM_MSVDX_GET_PARAM		0x00
#define DRM_MSVDX_BO_CREATE		0x01
#define DRM_MSVDX_BO_MMAP_OFFSET	0x02
#define DRM_MSVDX_SUBMIT		0x03
#define DRM_MSVDX_BO_WAIT		0x04

#define DRM_MSVDX_PARAM_FW_ID		0	/* firmware id word of the running image */
#define DRM_MSVDX_PARAM_CORE_REV	1	/* CORE_REV register */
#define DRM_MSVDX_PARAM_VA_START	2	/* first device address handed to clients */
#define DRM_MSVDX_PARAM_RESETS		3	/* firmware restarts since load */
#define DRM_MSVDX_PARAM_IRQS		4	/* decoder interrupts taken */
#define DRM_MSVDX_PARAM_RESCUES		5	/* completions the safety poll found first */
#define DRM_MSVDX_PARAM_IRQ_LATE	6	/* interrupts that found a second event behind the latch */

struct drm_msvdx_get_param {
	__u32 param;
	__u32 pad;
	__u64 value;		/* out */
};

struct drm_msvdx_bo_create {
	__u32 size;		/* in: bytes, rounded up to pages */
	__u32 flags;		/* in: must be 0 */
	__u32 handle;		/* out */
	__u32 dev_addr;		/* out: address in the client's MMU context */
};

struct drm_msvdx_bo_mmap_offset {
	__u32 handle;
	__u32 pad;
	__u64 offset;		/* out: for mmap() on the DRM fd */
};

/*
 * One or more firmware messages back to back (byte 0 size, byte 1 id). Only
 * the decode family (0x81-0x85) is accepted; the kernel writes the fence and
 * the MMU context of each one. Every buffer the messages reach must be listed
 * in bo_handles: the kernel keeps them alive and fences them until the
 * decoder is done.
 */
struct drm_msvdx_submit {
	__u64 msgs;		/* in: user pointer */
	__u64 bo_handles;	/* in: user pointer to __u32[bo_count] */
	__u32 msg_size;		/* in: bytes, at most 4096 */
	__u32 bo_count;		/* in: at most 256 */
	__u32 flags;		/* in: must be 0 */
	__u32 pad;
	__u64 seqno;		/* out */
};

/*
 * Wait for the decoder to be done with a buffer. timeout_ns is relative; 0
 * only tests. Returns 0, -ETIME (still busy) or -EIO (a job using it failed
 * since the last wait that returned -EIO, or since it was created).
 */
struct drm_msvdx_bo_wait {
	__u32 handle;
	__u32 pad;
	__s64 timeout_ns;
};

#define DRM_IOCTL_MSVDX_GET_PARAM	DRM_IOWR(DRM_COMMAND_BASE + DRM_MSVDX_GET_PARAM, struct drm_msvdx_get_param)
#define DRM_IOCTL_MSVDX_BO_CREATE	DRM_IOWR(DRM_COMMAND_BASE + DRM_MSVDX_BO_CREATE, struct drm_msvdx_bo_create)
#define DRM_IOCTL_MSVDX_BO_MMAP_OFFSET	DRM_IOWR(DRM_COMMAND_BASE + DRM_MSVDX_BO_MMAP_OFFSET, struct drm_msvdx_bo_mmap_offset)
#define DRM_IOCTL_MSVDX_SUBMIT		DRM_IOWR(DRM_COMMAND_BASE + DRM_MSVDX_SUBMIT, struct drm_msvdx_submit)
#define DRM_IOCTL_MSVDX_BO_WAIT		DRM_IOW(DRM_COMMAND_BASE + DRM_MSVDX_BO_WAIT, struct drm_msvdx_bo_wait)

#if defined(__cplusplus)
}
#endif

#endif
