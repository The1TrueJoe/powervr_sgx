/* SPDX-License-Identifier: MIT
 *
 * psb_drm.h — the interface types the AOSP psb_video code expects from the
 * (long gone) "psb" DRM driver, as this port needs them.
 *
 * No ioctl of that driver is issued here. The structures exist because
 * psb_cmdbuf.c writes its relocations into the command buffer in this format
 * and the backend reads them back; the layout is ours to define because both
 * ends live in this tree. The values (magic, engine numbers, placement flags)
 * are the ones the AOSP source already uses by name.
 *
 * Written for this port; it is not a copy of the vendor kernel driver's header.
 */
#ifndef _PSB_DRM_H_PORT_
#define _PSB_DRM_H_PORT_

#include <stdint.h>
#include <errno.h>

#ifdef PSB_PORT_PC
/* PORT: there is no "psb" driver in the kernel (the decoder is handled by
 * vxdu). Any inherited ioctl fails cleanly instead of touching /dev/dri.
 * Declared as functions, not macros, so xf86drm.h's declarations still parse. */
int drmCommandWrite(int fd, unsigned long idx, void *data, unsigned long size);
int drmCommandWriteRead(int fd, unsigned long idx, void *data, unsigned long size);
int drmCommandRead(int fd, unsigned long idx, void *data, unsigned long size);

/* xf86drm.h types and macros the driver uses (DRI1 lock; not used, because
 * dri_dummy=1 makes LOCK_HARDWARE return before it). */
typedef unsigned int drm_context_t;
typedef struct _port_drmLock { int dummy; } drmLock;
#define DRM_LOCK_HELD 0x80000000U
#define DRM_CAS(lock, old, new, ret) do { (void)(lock); (void)(old); (void)(new); (ret) = 0; } while (0)
#define DRM_UNLOCK(fd, lock, ctx) do { (void)(fd); (void)(lock); (void)(ctx); } while (0)
static inline int drmGetLock(int fd, drm_context_t ctx, unsigned int flags)
{ (void)fd; (void)ctx; (void)flags; return 0; }
#endif

/* --- relocations --- */
#define PSB_RELOC_MAGIC         0x67676767
#define PSB_RELOC_SHIFT_MASK    0x0000FFFF
#define PSB_RELOC_SHIFT_SHIFT   0
#define PSB_RELOC_ALSHIFT_MASK  0xFFFF0000
#define PSB_RELOC_ALSHIFT_SHIFT 16
#define PSB_RELOC_OP_OFFSET     0

struct drm_psb_reloc {
    uint32_t reloc_op;
    uint32_t where;
    uint32_t buffer;
    uint32_t mask;
    uint32_t shift;
    uint32_t pre_add;
    uint32_t background;
    uint32_t dst_buffer;
    uint32_t arg0;
    uint32_t arg1;
};

#define PSB_GPU_ACCESS_READ         (1ULL << 32)
#define PSB_GPU_ACCESS_WRITE        (1ULL << 33)
#define PSB_GPU_ACCESS_MASK         (PSB_GPU_ACCESS_READ | PSB_GPU_ACCESS_WRITE)

#define PSB_ENGINE_2D 0
#define PSB_ENGINE_VIDEO 1
#define PSB_ENGINE_DECODE 3

#define _PSB_FENCE_EXE_SHIFT           0
#define _PSB_FENCE_FEEDBACK_SHIFT      4
#define _PSB_FENCE_TYPE_EXE         (1 << _PSB_FENCE_EXE_SHIFT)
#define _PSB_FENCE_TYPE_FEEDBACK    (1 << _PSB_FENCE_FEEDBACK_SHIFT)

#define PSB_NUM_ENGINES 6

/* --- placement flags (libwsbm values; only stored here) --- */
#define WSBM_PL_FLAG_SYSTEM     0x00000001
#define WSBM_PL_FLAG_TT         0x00000002
#define WSBM_PL_FLAG_VRAM       0x00000004
#define WSBM_PL_FLAG_WC         0x00000008
#define WSBM_PL_FLAG_NO_EVICT   0x00000010
#define WSBM_PL_FLAG_SHARED     0x00000020
#define WSBM_PL_FLAG_CACHED     0x00000040
#define WSBM_PL_FLAG_UNCACHED   0x00000080
#define WSBM_PL_MASK_MEM        0x0000000f
#define TTM_PL_FLAG_VRAM        0x00000004

#define DRM_PSB_FLAG_MEM_MMU        0x00010000
#define DRM_PSB_FLAG_MEM_MMU_TILING 0x00020000
#define DRM_PSB_FLAG_MEM_RAR        0x00040000

/* --- extension / getparam --- */
#define DRM_PSB_EXTENSION 0x06
#define DRM_PSB_HW_INFO   0x1a
#define DRM_PSB_REGISTER_RW 0x26

#define DRM_PSB_EXT_NAME_LEN 128

struct drm_psb_extension_rep {
    int32_t exists;
    uint32_t driver_ioctl_offset;
    uint32_t sarea_offset;
    uint32_t major;
    uint32_t minor;
    uint32_t pl;
};

union drm_psb_extension_arg {
    char extension[DRM_PSB_EXT_NAME_LEN];
    struct drm_psb_extension_rep rep;
};

struct drm_psb_hw_info {
    uint32_t caps;
    uint32_t rev_id;
};

/* --- execbuf (validation and submit; not issued by this port) --- */
struct psb_validate_req {
    uint64_t set_flags;
    uint64_t clear_flags;
    uint64_t next;
    uint64_t presumed_gpu_offset;
    uint32_t buffer_handle;
    uint32_t presumed_flags;
    uint32_t group;
    uint32_t pad64;
};

struct psb_validate_rep {
    uint64_t gpu_offset;
    uint32_t placement;
    uint32_t fence_type_mask;
};

#define PSB_USE_PRESUMED     (1 << 0)

struct psb_validate_arg {
    int handled;
    int ret;
    union {
        struct psb_validate_req req;
        struct psb_validate_rep rep;
    } d;
};

#define DRM_PSB_FENCE_NO_USER        (1 << 0)

struct psb_ttm_fence_rep {
    uint32_t handle;
    uint32_t fence_class;
    uint32_t fence_type;
    uint32_t signaled_types;
    uint32_t error;
};

typedef struct drm_psb_cmdbuf_arg {
    uint64_t buffer_list;
    uint64_t clip_rects;
    uint64_t scene_arg;
    uint64_t fence_arg;

    uint32_t ta_flags;
    uint32_t ta_handle;
    uint32_t ta_offset;
    uint32_t ta_size;

    uint32_t oom_handle;
    uint32_t oom_offset;
    uint32_t oom_size;

    uint32_t cmdbuf_handle;
    uint32_t cmdbuf_offset;
    uint32_t cmdbuf_size;

    uint32_t reloc_handle;
    uint32_t reloc_offset;
    uint32_t num_relocs;

    int32_t damage;
    uint32_t fence_flags;
    uint32_t engine;

    uint32_t feedback_ops;
    uint32_t feedback_handle;
    uint32_t feedback_offset;
    uint32_t feedback_breakpoints;
    uint32_t feedback_size;
} drm_psb_cmdbuf_arg_t;

/* --- getparam keys (lnc_video_getparam) --- */
typedef enum {
    LNC_VIDEO_DEVICE_INFO,
    LNC_VIDEO_GETPARAM_RAR_INFO,
    LNC_VIDEO_GETPARAM_CI_INFO,
    LNC_VIDEO_GETPARAM_RAR_HANDLER_OFFSET,
    LNC_VIDEO_FRAME_SKIP,
    IMG_VIDEO_DECODE_STATUS,
    IMG_VIDEO_NEW_CONTEXT,
    IMG_VIDEO_RM_CONTEXT,
    IMG_VIDEO_MB_ERROR,
    IMG_VIDEO_IED_STATE,
    IMG_VIDEO_SET_DISPLAYING_FRAME,
    IMG_VIDEO_UPDATE_CONTEXT,
    PNW_VIDEO_QUERY_ENTRY   /* only in the MFLD psb_drm.h */
} lnc_getparam_key_t;

struct drm_lnc_video_getparam_arg {
    lnc_getparam_key_t key;
    uint64_t arg;
    uint64_t value;
};

/* decode status the psb kernel used to return (MB error positions) */
struct psb_msvdx_mb_region {
    uint32_t start;
    uint32_t end;
};

typedef struct drm_psb_msvdx_decode_status {
    uint32_t decode_status;
    uint32_t frame_count;
    uint32_t slice_count;
    uint32_t error_count;
    uint32_t num_region;
    struct psb_msvdx_mb_region mb_regions[72];   /* MAX_MB_ERRORS */
    uint32_t slice_missing_or_error[72];
} drm_psb_msvdx_decode_status_t;

#endif
