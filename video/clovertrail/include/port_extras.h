/* SPDX-License-Identifier: MIT */
/* port_extras.h — prototypes of helpers of the original driver that this
 * port replaces (Topaz/MRFL encoders, rotation). Included where the code
 * used them through headers that are no longer compiled. */
#ifndef _PORT_EXTRAS_H_
#define _PORT_EXTRAS_H_
#include "psb_drv_video.h"

#define PNW_JPEG_MAX_SCAN_NUM 8

/* client overlay (psb_overlay.c and the x11 files are not compiled) */
int psb_coverlay_stop(VADriverContextP ctx);
int psb_coverlay_init(VADriverContextP ctx);
int psb_coverlay_deinit(VADriverContextP ctx);

int tng_get_pipe_number(object_context_p obj_context);
unsigned int tng_align_KB(unsigned int size);
VAStatus pnw_set_frame_skip_flag(object_context_p obj_context);
VAStatus pnw_jpeg_AppendMarkers(object_context_p obj_context, unsigned char *raw_coded_buf);
#endif
