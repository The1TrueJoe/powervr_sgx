/* SPDX-License-Identifier: MIT */
/*
 * port_glue.c — what this port replaces from the original driver:
 *
 *  - video output (X11/overlay/texture/PVR2D): out of scope.
 *    vaPutSurface returns VA_STATUS_ERROR_UNIMPLEMENTED.
 *  - VA images (NV12): CPU copy from the surface, following the stride
 *    psb_surface uses (linear, stride in bytes, UV at stride*height).
 *  - subpictures: not supported.
 *  - display attributes: empty list.
 *  - external surfaces (TPI): not supported.
 *  - encoder helpers (tng_ and pnw_jpeg), left out of the build.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "psb_drv_video.h"
#define INIT_DRIVER_DATA psb_driver_data_p driver_data = (psb_driver_data_p) ctx->pDriverData
#define IMAGE(id)  ((object_image_p)  object_heap_lookup(&driver_data->image_heap, id))
#define BUFFER(id) ((object_buffer_p) object_heap_lookup(&driver_data->buffer_heap, id))
#define SURFACE(id) ((object_surface_p) object_heap_lookup(&driver_data->surface_heap, id))
#include "psb_output.h"
#include "psb_surface.h"
#include "psb_buffer.h"
#include "psb_drv_debug.h"
#include "port_decls.h"
#include <unistd.h>
#include <va/va_drmcommon.h>
#include <drm_fourcc.h>
#include "vxdu.h"

/* ------------------------------------------------------------------ */
/* salida de video                                                     */
/* ------------------------------------------------------------------ */

VAStatus psb_initOutput(VADriverContextP ctx)
{
    INIT_DRIVER_DATA;

    pthread_mutex_init(&driver_data->output_mutex, NULL);
    driver_data->output_method = PSB_PUTSURFACE_NONE;
    driver_data->cur_displaying_surface = VA_INVALID_SURFACE;
    driver_data->last_displaying_surface = VA_INVALID_SURFACE;
    driver_data->ws_priv = NULL;
    drv_debug_msg(VIDEO_DEBUG_INIT, "output: sin X11/overlay (port vxdu)\n");
    return VA_STATUS_SUCCESS;
}

VAStatus psb_deinitOutput(VADriverContextP ctx)
{
    INIT_DRIVER_DATA;

    free(driver_data->ws_priv);
    driver_data->ws_priv = NULL;
    pthread_mutex_destroy(&driver_data->output_mutex);
    return VA_STATUS_SUCCESS;
}

VAStatus psb_PutSurface(VADriverContextP ctx, VASurfaceID surface, void *draw,
                        short srcx, short srcy, unsigned short srcw, unsigned short srch,
                        short destx, short desty, unsigned short destw, unsigned short desth,
                        VARectangle *cliprects, unsigned int number_cliprects,
                        unsigned int flags)
{
    (void)ctx; (void)surface; (void)draw; (void)srcx; (void)srcy; (void)srcw; (void)srch;
    (void)destx; (void)desty; (void)destw; (void)desth; (void)cliprects;
    (void)number_cliprects; (void)flags;
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}



void psb_SurfaceDeassociateSubpict(psb_driver_data_p driver_data,
                                   object_surface_p obj_surface)
{
    (void)driver_data; (void)obj_surface;
}

/* client overlay (X11): not compiled */
int psb_coverlay_stop(VADriverContextP ctx)
{
    (void)ctx;
    return 0;
}

/* ------------------------------------------------------------------ */
/* imagenes (NV12)                                                     */
/* ------------------------------------------------------------------ */

static VAImageFormat psb__port_image_nv12 = {
    .fourcc = VA_FOURCC_NV12,
    .byte_order = VA_LSB_FIRST,
    .bits_per_pixel = 12,
    .depth = 0,
    .red_mask = 0, .green_mask = 0, .blue_mask = 0, .alpha_mask = 0,
};

VAStatus psb_QueryImageFormats(VADriverContextP ctx, VAImageFormat *format_list,
                               int *num_formats)
{
    (void)ctx;
#if defined(PSB_PORT_PC) && defined(PORT_TRACE_API)
    fprintf(stderr, "psb: QueryImageFormats(list=%p)\n", (void *)format_list);
#endif
    if (NULL == format_list || NULL == num_formats)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    *num_formats = 1;
    format_list[0] = psb__port_image_nv12;
    return VA_STATUS_SUCCESS;
}

/* create the VAImage (contents not copied) */
static VAStatus port_create_image(psb_driver_data_p driver_data, VAImageFormat *format,
                                  int width, int height, VAImage *image)
{
    VAImageID imageID;
    object_image_p obj_image;
    VABufferID bufferID;
    object_buffer_p obj_buffer;
    psb_buffer_p buf;
    VAStatus ret;

    if (format->fourcc != VA_FOURCC_NV12)
        return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;

    imageID = object_heap_allocate(&driver_data->image_heap);
    obj_image = IMAGE(imageID);
    if (NULL == obj_image)
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    MEMSET_OBJECT(obj_image, struct object_image_s);

    bufferID = object_heap_allocate(&driver_data->buffer_heap);
    obj_buffer = BUFFER(bufferID);
    if (NULL == obj_buffer) {
        object_heap_free(&driver_data->image_heap, (object_base_p) obj_image);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    MEMSET_OBJECT(obj_buffer, struct object_buffer_s);

    buf = calloc(1, sizeof(*buf));
    if (NULL == buf) {
        object_heap_free(&driver_data->buffer_heap, (object_base_p) obj_buffer);
        object_heap_free(&driver_data->image_heap, (object_base_p) obj_image);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }

    obj_image->image.image_id = imageID;
    obj_image->image.format = *format;
    obj_image->image.buf = bufferID;
    obj_image->image.width = width;
    obj_image->image.height = height;
    obj_image->image.num_planes = 2;
    obj_image->image.pitches[0] = (width + 0x3f) & ~0x3f;
    obj_image->image.pitches[1] = obj_image->image.pitches[0];
    obj_image->image.pitches[2] = 0;
    obj_image->image.pitches[3] = 0;
    obj_image->image.data_size = obj_image->image.pitches[0] * height * 3 / 2;
    obj_image->image.offsets[0] = 0;
    obj_image->image.offsets[1] = obj_image->image.pitches[0] * height;
    obj_image->image.offsets[2] = 0;
    obj_image->image.offsets[3] = 0;
    obj_image->subpic_ref = 0;
    obj_image->derived_surface = VA_INVALID_SURFACE;

    ret = psb_buffer_create(driver_data, obj_image->image.data_size, psb_bt_cpu_vpu, buf);
    if (ret != VA_STATUS_SUCCESS) {
        free(buf);
        object_heap_free(&driver_data->buffer_heap, (object_base_p) obj_buffer);
        object_heap_free(&driver_data->image_heap, (object_base_p) obj_image);
        return ret;
    }

    obj_buffer->type = VAImageBufferType;
    obj_buffer->psb_buffer = buf;
    obj_buffer->size = obj_image->image.data_size;
    obj_buffer->alloc_size = obj_image->image.data_size;
    obj_buffer->max_num_elements = 0;
    obj_buffer->num_elements = 0;

    *image = obj_image->image;
    return VA_STATUS_SUCCESS;
}

/* copy the surface into the image (linear NV12) */
VAStatus psb_GetImage(VADriverContextP ctx, VASurfaceID surface, int x, int y,
                      unsigned int width, unsigned int height, VAImageID image_id)
{
    INIT_DRIVER_DATA;
    object_image_p obj_image = IMAGE(image_id);
    object_surface_p obj_surface = SURFACE(surface);
    object_buffer_p obj_buffer;
    psb_surface_p psb_surface;
    unsigned char *src = NULL, *dst = NULL;
    unsigned int i, w, h, src_w;
    VAStatus vaStatus = VA_STATUS_SUCCESS;

    CHECK_IMAGE(obj_image);
    CHECK_SURFACE(obj_surface);

    psb_surface = obj_surface->psb_surface;
    obj_buffer = BUFFER(obj_image->image.buf);
    CHECK_BUFFER(obj_buffer);

    if (psb_buffer_map(&psb_surface->buf, &src))
        return VA_STATUS_ERROR_UNKNOWN;
    if (psb_buffer_map(obj_buffer->psb_buffer, &dst)) {
        psb_buffer_unmap(&psb_surface->buf);
        return VA_STATUS_ERROR_UNKNOWN;
    }
    src += psb_surface->buf.buffer_ofs;

    w = width  ? width  : obj_image->image.width;
    h = height ? height : obj_image->image.height;
    if (w > (unsigned)obj_image->image.width)  w = obj_image->image.width;
    if (h > (unsigned)obj_image->image.height) h = obj_image->image.height;
    src_w = w;
    if ((unsigned)(x + (int)w) > (unsigned)obj_surface->width)
        src_w = obj_surface->width - x;

    /* plano Y */
    for (i = 0; i < h; i++) {
        memcpy(dst + i * obj_image->image.pitches[0],
               src + (y + i) * psb_surface->stride + x, src_w);
        if (src_w < w)
            memset(dst + i * obj_image->image.pitches[0] + src_w, 0, w - src_w);
    }

    /* plano UV entrelazado (media resolucion) */
    {
        unsigned char *src_uv = src + (size_t)psb_surface->stride * obj_surface->height
                                    + (y / 2) * psb_surface->stride + (x & ~1);
        unsigned char *dst_uv = dst + obj_image->image.offsets[1];
        unsigned int uv_w = (w + 1) & ~1;
        if (uv_w > (unsigned)(obj_surface->width - (x & ~1)))
            uv_w = obj_surface->width - (x & ~1);
        for (i = 0; i < (h + 1) / 2; i++) {
            memcpy(dst_uv + i * obj_image->image.pitches[1], src_uv, uv_w);
            src_uv += psb_surface->stride;
        }
    }

    psb_buffer_unmap(obj_buffer->psb_buffer);
    psb_buffer_unmap(&psb_surface->buf);
    return vaStatus;
}

VAStatus psb_CreateImage(VADriverContextP ctx, VAImageFormat *format, int width,
                         int height, VAImage *image)
{
    INIT_DRIVER_DATA;
    if (NULL == format || NULL == image)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    return port_create_image(driver_data, format, width, height, image);
}

VAStatus psb_DeriveImage(VADriverContextP ctx, VASurfaceID surface, VAImage *image)
{
    INIT_DRIVER_DATA;
    VAStatus vaStatus = VA_STATUS_SUCCESS;
    object_surface_p obj_surface = SURFACE(surface);

    CHECK_SURFACE(obj_surface);
    if (NULL == image)
        return VA_STATUS_ERROR_INVALID_PARAMETER;

    /* this port's surfaces are linear NV12 */
    vaStatus = port_create_image(driver_data, &psb__port_image_nv12,
                                 obj_surface->width, obj_surface->height, image);
    if (vaStatus != VA_STATUS_SUCCESS)
        return vaStatus;

    IMAGE(image->image_id)->derived_surface = surface;
    vaStatus = psb_GetImage(ctx, surface, 0, 0, obj_surface->width,
                            obj_surface->height, image->image_id);
    if (vaStatus != VA_STATUS_SUCCESS)
        psb_DestroyImage(ctx, image->image_id);
    return vaStatus;
}

VAStatus psb_DestroyImage(VADriverContextP ctx, VAImageID image_id)
{
    INIT_DRIVER_DATA;
    VAStatus vaStatus = VA_STATUS_SUCCESS;
    object_image_p obj_image = IMAGE(image_id);
    object_buffer_p obj_buffer;

    CHECK_IMAGE(obj_image);

    obj_buffer = BUFFER(obj_image->image.buf);
    if (obj_buffer) {
        if (obj_buffer->buffer_data)
            psb_buffer_unmap(obj_buffer->psb_buffer);
        psb_buffer_destroy(obj_buffer->psb_buffer);
        free(obj_buffer->psb_buffer);
        object_heap_free(&driver_data->buffer_heap, (object_base_p) obj_buffer);
    }
    object_heap_free(&driver_data->image_heap, (object_base_p) obj_image);
    return VA_STATUS_SUCCESS;
}

VAStatus psb_PutImage(VADriverContextP ctx, VASurfaceID surface, VAImageID image,
                      int src_x, int src_y, unsigned int src_width,
                      unsigned int src_height, int dest_x, int dest_y,
                      unsigned int dest_width, unsigned int dest_height)
{
    (void)ctx; (void)surface; (void)image; (void)src_x; (void)src_y; (void)src_width;
    (void)src_height; (void)dest_x; (void)dest_y; (void)dest_width; (void)dest_height;
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

VAStatus psb_SetImagePalette(VADriverContextP ctx, VAImageID image,
                            unsigned char *palette)
{
    (void)ctx; (void)image; (void)palette;
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

/* ------------------------------------------------------------------ */
/* subpictures: not supported                                           */
/* ------------------------------------------------------------------ */

VAStatus psb_QuerySubpictureFormats(VADriverContextP ctx, VAImageFormat *format_list,
                                    unsigned int *flags, unsigned int *num_formats)
{
    (void)ctx; (void)format_list; (void)flags;
    if (num_formats)
        *num_formats = 0;
    return VA_STATUS_SUCCESS;
}

VAStatus psb_CreateSubpicture(VADriverContextP ctx, VAImageID image,
                              VASubpictureID *subpicture)
{
    (void)ctx; (void)image; (void)subpicture;
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}
VAStatus psb_DestroySubpicture(VADriverContextP ctx, VASubpictureID subpicture)
{
    (void)ctx; (void)subpicture;
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}
VAStatus psb_SetSubpictureImage(VADriverContextP ctx, VASubpictureID subpicture,
                               VAImageID image)
{
    (void)ctx; (void)subpicture; (void)image;
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}
VAStatus psb_SetSubpictureChromakey(VADriverContextP ctx, VASubpictureID subpicture,
                                    unsigned int chromakey_min, unsigned int chromakey_max,
                                    unsigned int chromakey_mask)
{
    (void)ctx; (void)subpicture; (void)chromakey_min; (void)chromakey_max; (void)chromakey_mask;
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}
VAStatus psb_SetSubpictureGlobalAlpha(VADriverContextP ctx, VASubpictureID subpicture,
                                      float global_alpha)
{
    (void)ctx; (void)subpicture; (void)global_alpha;
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}
VAStatus psb_AssociateSubpicture(VADriverContextP ctx, VASubpictureID subpicture,
                                 VASurfaceID *target_surfaces, int num_surfaces,
                                 short src_x, short src_y, unsigned short src_width,
                                 unsigned short src_height, short dest_x, short dest_y,
                                 unsigned short dest_width, unsigned short dest_height,
                                 unsigned int flags)
{
    (void)ctx; (void)subpicture; (void)target_surfaces; (void)num_surfaces;
    (void)src_x; (void)src_y; (void)src_width; (void)src_height;
    (void)dest_x; (void)dest_y; (void)dest_width; (void)dest_height; (void)flags;
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}
VAStatus psb_DeassociateSubpicture(VADriverContextP ctx, VASubpictureID subpicture,
                                   VASurfaceID *target_surfaces, int num_surfaces)
{
    (void)ctx; (void)subpicture; (void)target_surfaces; (void)num_surfaces;
    return VA_STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* atributos de display: lista vacia                                   */
/* ------------------------------------------------------------------ */

VAStatus psb_QueryDisplayAttributes(VADriverContextP ctx, VADisplayAttribute *attr_list,
                                    int *num_attributes)
{
    (void)ctx; (void)attr_list;
    if (num_attributes)
        *num_attributes = 0;
    return VA_STATUS_SUCCESS;
}
VAStatus psb_GetDisplayAttributes(VADriverContextP ctx, VADisplayAttribute *attr_list,
                                  int num_attributes)
{
    (void)ctx; (void)attr_list; (void)num_attributes;
    return VA_STATUS_SUCCESS;
}
VAStatus psb_SetDisplayAttributes(VADriverContextP ctx, VADisplayAttribute *attr_list,
                                  int num_attributes)
{
    (void)ctx; (void)attr_list; (void)num_attributes;
    return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;   /* PORT: no settable attributes */
}

/* ------------------------------------------------------------------ */
/* external surfaces (TPI) and other unused entry points               */
/* ------------------------------------------------------------------ */

VAStatus psb_CreateSurfacesWithAttribute(VADriverContextP ctx, int width, int height,
                                         int format, int num_surfaces,
                                         VASurfaceID *surface_list,
                                         VASurfaceAttributeTPI *attribute_tpi)
{
    (void)ctx; (void)width; (void)height; (void)format; (void)num_surfaces;
    (void)surface_list; (void)attribute_tpi;
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}


/* ------------------------------------------------------------------ */
/* encoder/rotation helpers left out of the build                      */
/* ------------------------------------------------------------------ */


int tng_get_pipe_number(object_context_p obj_context)
{
    (void)obj_context;
    return 0;
}

unsigned int tng_align_KB(unsigned int size)
{
    return (size + 0x3ff) & ~0x3ffu;
}

VAStatus pnw_set_frame_skip_flag(object_context_p obj_context)
{
    (void)obj_context;
    return VA_STATUS_SUCCESS;
}

VAStatus pnw_jpeg_AppendMarkers(object_context_p obj_context, unsigned char *raw_coded_buf)
{
    (void)obj_context; (void)raw_coded_buf;
    return VA_STATUS_SUCCESS;
}


/* ------------------------------------------------------------------ */
/* rotation / scaling (psb_surface_attrib.c and pnw_rotate.c are not    */
/* compiled: with no VPP and no video output they are only needed when */
/* the application asks for rotation, and then we return unimplemented)*/
/* ------------------------------------------------------------------ */

VAStatus psb_CreateScalingSurface(object_context_p obj_context, object_surface_p obj_surface)
{
    (void)obj_context; (void)obj_surface;
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

VAStatus psb_CreateRotateSurface(object_context_p obj_context, object_surface_p obj_surface,
                                 int msvdx_rotate)
{
    (void)obj_context; (void)obj_surface; (void)msvdx_rotate;
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

/* as in pnw_rotate.c: marks the stream as interlaced (that is all it did for
 * H.264; the bob deinterlacer is only consumed by the overlay) */
void psb_CheckInterlaceRotate(object_context_p obj_context, unsigned char *pic_param_tmp)
{
    object_surface_p obj_surface = obj_context->current_render_target;

    switch (obj_context->profile) {
    case VAProfileH264Baseline:
    case VAProfileH264Main:
    case VAProfileH264High:
    case VAProfileH264ConstrainedBaseline: {
        VAPictureParameterBufferH264 *pic_params = (VAPictureParameterBufferH264 *)pic_param_tmp;
        if (pic_params->pic_fields.bits.field_pic_flag ||
            pic_params->seq_fields.bits.mb_adaptive_frame_field_flag)
            obj_context->interlaced_stream = 1;
        break;
    }
    default:
        break;
    }

    if (obj_surface->share_info) {
        psb_surface_share_info_p share_info = obj_surface->share_info;
        if (obj_context->interlaced_stream) {
            SET_SURFACE_INFO_rotate(obj_surface->psb_surface, 0);
            obj_context->msvdx_rotate = 0;
            share_info->bob_deinterlace = 1;
        } else {
            share_info->bob_deinterlace = 0;
        }
    }
}

/* VED scaling register: there is no VPP in this port */
void tng_ved_write_scale_reg(object_context_p obj_context)
{
    (void)obj_context;
}

/* YUV processor (VPP) vtable: unused (vpp_profile = NULL) */
struct format_vtable_s tng_yuv_processor_vtable;

/* RAR/protected buffers (Widevine): not supported */
VAStatus psb_buffer_reference_imr(psb_driver_data_p driver_data, uint32_t imr_offset,
                                  psb_buffer_p buf)
{
    (void)driver_data; (void)imr_offset; (void)buf;
    return VA_STATUS_ERROR_ALLOCATION_FAILED;
}

/* image/subpicture cleanup on close (the original lived in psb_output.c) */
VAStatus psb__destroy_image(psb_driver_data_p driver_data, object_image_p obj_image)
{
    object_buffer_p obj_buffer;

    if (NULL == obj_image)
        return VA_STATUS_SUCCESS;

    obj_buffer = BUFFER(obj_image->image.buf);
    if (obj_buffer) {
        if (obj_buffer->buffer_data)
            psb_buffer_unmap(obj_buffer->psb_buffer);
        if (obj_buffer->psb_buffer) {
            psb_buffer_destroy(obj_buffer->psb_buffer);
            free(obj_buffer->psb_buffer);
        }
        object_heap_free(&driver_data->buffer_heap, (object_base_p) obj_buffer);
    }
    object_heap_free(&driver_data->image_heap, (object_base_p) obj_image);
    return VA_STATUS_SUCCESS;
}

VAStatus psb__destroy_subpicture(psb_driver_data_p driver_data, object_subpic_p obj_subpic)
{
    if (NULL == obj_subpic)
        return VA_STATUS_SUCCESS;
    if (obj_subpic->surfaces)
        free(obj_subpic->surfaces);
    object_heap_free(&driver_data->subpic_heap, (object_base_p) obj_subpic);
    return VA_STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* export surfaces as dma-buf (zero copy into EGL)                     */
/* ------------------------------------------------------------------ */

/*
 * Linear NV12 in a single msvdx.ko BO: Y at buffer_ofs, UV interleaved at
 * stride * height (the surface's aligned height, as psb_GetImage does).
 * With VA_EXPORT_SURFACE_SEPARATE_LAYERS there are two layers, R8 and GR88
 * (what mpv and ffmpeg import through EGL); otherwise one two-plane NV12
 * layer.
 */
VAStatus psb_ExportSurfaceHandle(VADriverContextP ctx, VASurfaceID surface_id,
                                 uint32_t mem_type, uint32_t flags, void *descriptor)
{
    INIT_DRIVER_DATA;
    VAStatus vaStatus = VA_STATUS_SUCCESS;
    object_surface_p obj_surface = SURFACE(surface_id);
    VADRMPRIMESurfaceDescriptor *d = descriptor;
    psb_surface_p s;
    struct _WsbmBufferObject *bo;
    uint32_t y_off, uv_off;
    int fd;

    CHECK_SURFACE(obj_surface);
    if (mem_type != VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2)
        return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
    if (!d)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    s = obj_surface->psb_surface;
    bo = s ? s->buf.drm_buf : NULL;
    if (!bo || !bo->bo.handle)
        return VA_STATUS_ERROR_INVALID_SURFACE;
    fd = vxdu_export_fd(&bo->bo);
    if (fd < 0)
        return VA_STATUS_ERROR_OPERATION_FAILED;

    y_off = s->buf.buffer_ofs;
    uv_off = y_off + s->stride * obj_surface->height;

    memset(d, 0, sizeof(*d));
    d->fourcc = VA_FOURCC_NV12;
    d->width = obj_surface->width;
    d->height = obj_surface->height_origin ? obj_surface->height_origin : obj_surface->height;
    d->num_objects = 1;
    d->objects[0].fd = fd;
    d->objects[0].size = bo->bo.size;
    d->objects[0].drm_format_modifier = DRM_FORMAT_MOD_LINEAR;
    if (flags & VA_EXPORT_SURFACE_SEPARATE_LAYERS) {
        d->num_layers = 2;
        d->layers[0].drm_format = DRM_FORMAT_R8;
        d->layers[0].num_planes = 1;
        d->layers[0].offset[0] = y_off;
        d->layers[0].pitch[0] = s->stride;
        d->layers[1].drm_format = DRM_FORMAT_GR88;
        d->layers[1].num_planes = 1;
        d->layers[1].offset[0] = uv_off;
        d->layers[1].pitch[0] = s->stride;
    } else {
        d->num_layers = 1;
        d->layers[0].drm_format = DRM_FORMAT_NV12;
        d->layers[0].num_planes = 2;
        d->layers[0].offset[0] = y_off;
        d->layers[0].pitch[0] = s->stride;
        d->layers[0].offset[1] = uv_off;
        d->layers[0].pitch[1] = s->stride;
    }
    return VA_STATUS_SUCCESS;
}
