/* SPDX-License-Identifier: MIT */
/* port_decls.h — declarations of what the port replaces */
#ifndef _PORT_DECLS_H_
#define _PORT_DECLS_H_
#include "psb_drv_video.h"
void vld_dec_yuv_rotate(object_context_p obj_context);
VAStatus psb_ExportSurfaceHandle(VADriverContextP ctx, VASurfaceID surface_id,
                                 uint32_t mem_type, uint32_t flags, void *descriptor);
#endif
