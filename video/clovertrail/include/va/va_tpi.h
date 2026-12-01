/* SPDX-License-Identifier: MIT */
/*
 * va/va_tpi.h — libva 2.x emptied this header (the TPI API was removed).
 * psb_video only needs the type name for its prototypes and the external
 * memory types; external surfaces are not used in this port
 * (vaCreateSurfaces2 with user memory returns VA_STATUS_ERROR_UNIMPLEMENTED).
 * VA_STATUS_ERROR_UNIMPLEMENTED).
 */
#ifndef _VA_TPI_H_PORT_
#define _VA_TPI_H_PORT_

#include <va/va.h>

typedef enum {
    VAExternalMemoryNULL = 0,
    VAExternalMemoryV4L2Buffer,
    VAExternalMemoryCIFrame,
    VAExternalMemoryUserPointer,
    VAExternalMemoryKernelDRMBufffer,
    VAExternalMemoryAndroidGrallocBuffer,
    VAExternalMemoryIONSharedFD,
    VAExternalMemoryNoneCacheUserPointer,
    VAExternalMemoryDmaBuf
} VASurfaceMemoryType;

/* external memory types that libva 1.x defined in va_tpi.h */
#ifndef VA_SURFACE_ATTRIB_MEM_TYPE_ANDROID_GRALLOC
#define VA_SURFACE_ATTRIB_MEM_TYPE_ANDROID_GRALLOC 0x00100000
#endif
#ifndef VA_SURFACE_ATTRIB_MEM_TYPE_ANDROID_ION
#define VA_SURFACE_ATTRIB_MEM_TYPE_ANDROID_ION     0x00200000
#endif
#ifndef VA_SURFACE_ATTRIB_MEM_TYPE_USER_PTR
#define VA_SURFACE_ATTRIB_MEM_TYPE_USER_PTR        0x00000001
#endif

typedef struct _VASurfaceAttributeTPI {
    unsigned int size;
    unsigned int count;
    unsigned int *buffers;
    unsigned int width;
    unsigned int height;
    unsigned int stride;
    unsigned int pixel_format;
    unsigned int tiling;
    unsigned int luma_stride;
    unsigned int chroma_u_stride;
    unsigned int chroma_v_stride;
    unsigned int luma_offset;
    unsigned int chroma_u_offset;
    unsigned int chroma_v_offset;
    unsigned int type;
    unsigned long user_ptr;
    unsigned long reserved[4];
} VASurfaceAttributeTPI;

#endif
