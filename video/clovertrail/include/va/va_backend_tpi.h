/* SPDX-License-Identifier: MIT */
/*
 * va/va_backend_tpi.h — libva 2.x no longer has the TPI vtable; psb_video
 * fills it in and hangs it off ctx->vtable_tpi. This is the minimum
 * definition with the three hooks the driver assigns.
 */
#ifndef _VA_BACKEND_TPI_H_PORT_
#define _VA_BACKEND_TPI_H_PORT_

#include <va/va.h>
#include <va/va_backend.h>
#include <va/va_tpi.h>

struct VADriverVTableTPI {
    VAStatus (*vaCreateSurfacesWithAttribute)(VADriverContextP ctx,
                                               int width, int height, int format,
                                               int num_surfaces, VASurfaceID *surfaces,
                                               VASurfaceAttributeTPI *attribute_tpi);
    VAStatus (*vaPutSurfaceBuf)(VADriverContextP ctx, VASurfaceID surface,
                                unsigned char *data, int *data_len,
                                short srcx, short srcy, unsigned short srcw,
                                unsigned short srch, short destx, short desty,
                                unsigned short destw, unsigned short desth,
                                VARectangle *cliprects, unsigned int number_cliprects,
                                unsigned int flags);
    VAStatus (*vaSetTimestampForSurface)(VADriverContextP ctx, VASurfaceID surface,
                                         long long timestamp);
};

#endif
