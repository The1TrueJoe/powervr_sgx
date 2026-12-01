/* SPDX-License-Identifier: MIT */
/*
 * va/va_backend_egl.h — libva 2.x removed the EGL vtable. psb_video assigns
 * it but it is not used in this port (no EGL/gralloc); the type is left empty.
 */
#ifndef _VA_BACKEND_EGL_H_PORT_
#define _VA_BACKEND_EGL_H_PORT_
#include <va/va.h>
#include <va/va_backend.h>

struct VADriverVTableEGL {
    VAStatus (*vaGetEGLClientBufferFromSurface)(VADriverContextP ctx,
                                                VASurfaceID surface,
                                                void **buffer);
};
#endif
