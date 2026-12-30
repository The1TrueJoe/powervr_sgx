/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgxv: a Vulkan 1.0 driver for the SGX cores under the powervr_sgx kernel
 * driver (docs/porting/vulkan-sgx544.md). It is not conformant: the SGX has
 * no compute unit, no geometry shaders and one color output per pixel.
 *
 * It sits on what the gallium sgx driver already uses: Mesa's Vulkan runtime
 * above, and below it the sgx winsys (sgxws.h: buffers, render contexts,
 * frames, the kernel's submit) and the sgx compiler (sgx_compiler.h, NIR to
 * USSE or USSE2). A command buffer is a list of commands that a queue
 * submit replays into the winsys, one render per vkCmdBeginRendering.
 *
 * Nothing here knows a core: what differs between cores comes from the core
 * description (sgx_core.h) and from the core's path (sgxv_path.c), which says
 * whether this driver draws on that core yet.
 */
#ifndef SGXV_PRIVATE_H
#define SGXV_PRIVATE_H

#include <stdbool.h>
#include <stdint.h>

#include "util/list.h"
#include "util/simple_mtx.h"
#include "util/u_dynarray.h"

#include "vk_buffer.h"
#include "vk_buffer_view.h"
#include "vk_command_buffer.h"
#include "vk_command_pool.h"
#include "vk_descriptor_set_layout.h"
#include "vk_device.h"
#include "vk_device_memory.h"
#include "vk_drm_syncobj.h"
#include "vk_graphics_state.h"
#include "vk_image.h"
#include "vk_instance.h"
#include "vk_log.h"
#include "vk_physical_device.h"
#include "vk_pipeline_layout.h"
#include "vk_query_pool.h"
#include "vk_queue.h"
#include "vk_sync.h"

#include "wsi_common.h"

#include "sgx_compiler.h"
#include "sgx_core.h"
#include "sgx_tex544.h"
#include "sgxws.h"

#include "sgxv_entrypoints.h"

struct sgx_shader;
struct hash_table;
struct sgxv_device;

/* SGXV_DEBUG, read once at instance creation */
enum sgxv_debug {
   SGXV_DEBUG_NIR = 1u << 0,      /* print the NIR handed to the compiler */
   SGXV_DEBUG_FPRINT = 1u << 1,   /* the winsys's one fprint line per job */
   SGXV_DEBUG_NOSUBMIT = 1u << 2, /* build every frame, never kick it */
   SGXV_DEBUG_CMD = 1u << 3,      /* print each command a submit replays */
   SGXV_DEBUG_SYNC = 1u << 4,     /* every submit waits for its renders */
   SGXV_DEBUG_FRAMETIME = 1u << 5, /* a line a presented frame: its host times */
   SGXV_DEBUG_HOSTTIME = 1u << 6,  /* the winsys's host phases */
   SGXV_DEBUG_STAMP = 1u << 7,     /* a clear's red the frame's number (sgxv_cmd.c) */
   SGXV_DEBUG_NODRAW = 1u << 8,    /* the replay skips every draw: clears and stores only */
   SGXV_DEBUG_NO_SRGB_HALF = 1u << 9, /* sRGB images kept as their bytes, decoded in the shader */
   SGXV_DEBUG_NO_MRT_CLEAR = 1u << 10, /* a clear of several attachments a render each, not one render */
};
extern uint32_t sgxv_debug;

/* the SGX family's PCI vendor id, for a core that is not a PCI function */
#define SGXV_VENDOR_ID 0x1010u

/* SGXV_DEBUG=stamp: a clear's red channel is SGXV_STAMP_BASE + its number modulo SGXV_STAMP_MOD
 * (8-bit), so a scanout grab can tell which frame is on screen at each vblank */
#define SGXV_STAMP_BASE 32u
#define SGXV_STAMP_MOD  32u
#define SGXV_UNORM8_MAX 255.0f

/* a render's wait for its frame at the end of a submit */
#define SGXV_RENDER_WAIT_MS 10000u
/* the alignment of the driver's host objects */
#define SGXV_ALLOC_ALIGN_BYTES 8u
/* the components of a vec4: an attribute slot, a varying */
/* sgx_compile_options.front_sa on a USSE2 core: not 0, gl_FrontFacing is read (its register isn't) */
#define SGXV_FRONT_SA_READ 1u
#define SGXV_VEC4_COMPS 4u
#define SGXV_ALPHA_CHANNEL 3u

/* ---- the per-core path (sgxv_path.c) ---- */

/*
 * How this driver runs one core: whether it draws there yet, and the core
 * hooks the rest of the driver calls. A core with not_yet set has a
 * physical device refused at enumeration, with that reason logged.
 */
struct sgx_compile_options;
struct sgxv_path {
   const char *name;    /* "USSE2, TA and 3D" */
   const char *not_yet; /* NULL: drawn on; else what is missing */
   /* the vertex DMAs a draw may have (the attributes a pipeline may fetch) */
   unsigned vertex_fetches;
   /* the sgx_compile_options flag of the core's compiler backend (the core itself goes in
    * sgx_compile_options.core) */
   bool usse2;
   /* the rest of the core's compile options, as the gallium driver sets them
    * for the core (sgx_program.c); NULL: none */
   void (*compile_options)(struct sgx_compile_options *opts, bool vertex);
   /* a compiled program, its code uploaded and its draw words filled in; false
    * with *why set when the core can't run it (yet) */
   bool (*finish_shader)(struct sgxv_device *dev, const struct sgx_shader *out,
                         bool vertex, const uint32_t *values,
                         unsigned n_values, struct sgxws_prog *prog,
                         const char **why);
   /* the texture words a render that doesn't clear loads its target with
    * (sgxws_target.tex544: the w x h image of format at va, pitch texels a
    * row); NULL: the core's render loads none */
   bool (*target_load_words)(VkFormat format, uint32_t w, uint32_t h,
                             uint32_t va, uint32_t pitch, uint32_t t[4]);
   /* the targets one render stores its pixels to (sgxws_target.also_va: the SGX544's end-of-tile
    * task, a PBE emit each); 1: one */
   unsigned render_targets;
};

const struct sgxv_path *sgxv_path_for(const struct sgx_core *core);

/* ---- properties (sgxv_props.c): the core description as Vulkan's ---- */

struct vk_properties;
struct vk_features;
void sgxv_props_fill(const struct sgx_core *core,
                     const struct sgxws_device_info *info,
                     const struct sgxv_path *path, struct vk_properties *p);
void sgxv_features_fill(const struct sgx_core *core, struct vk_features *f);

/* ---- formats (sgxv_formats.c) ---- */

/* how the pixel program hands over a color attachment's texel, a 32-bit word whatever the format */
enum sgxv_color_kind {
   SGXV_COLOR_KIND_NONE,  /* not a color attachment */
   SGXV_COLOR_KIND_BYTES, /* four unorm bytes, blended by the epilogue */
   SGXV_COLOR_KIND_WORD,  /* the texel packed by the program (the compiler's rt_packed) */
   /* a texel of 64 or 128 bits: its 32-bit words in planes of their own, each a WORD color of
    * plane_format (sgxv_cmd.c "Several color attachments": a render a plane) */
   SGXV_COLOR_KIND_PLANES,
};
/* the planes a PLANES color has at most: a 128-bit texel's words */
#define SGXV_PLANES_MAX 4u

/* what a VkFormat is to this driver */
struct sgxv_format {
   enum pipe_format api;  /* a texel as a buffer has it; NONE: a format not run at all */
   enum pipe_format rows; /* ... as a color attachment's rows have it: always 32 bits, so a narrower
                             format's is a wider one, the copies converting */
   enum pipe_format tex;  /* ... as the sampler's twiddled copy has it (NONE: not sampled) */
   enum sgxv_color_kind color;
   bool depth;     /* a depth attachment (kept as the ZLS's float32) */
   bool stencil;   /* ... with stencil */
   bool srgb;      /* its colors are sRGB: decoded by the program that samples them, or by the copy */
   bool blend;     /* a color attachment that blends */
   bool filter;    /* sampled with a LINEAR filter */
   bool red_first; /* a BYTES color stored R, G, B, A: red and blue change places
                      in the program's color, the blend constants and the clears */
   uint8_t vertex_bytes; /* a vertex attribute's bytes; 0: not one */
   bool vertex_raw;      /* ... of 32-bit words, floats or integers, fetched as they are; others the
                            vertex program unpacks (sgxv_nir.c) */
   bool words;          /* a program loads and stores its texels itself: a texel buffer's, a storage image's */
   enum pipe_format storage; /* a storage image's rows: api, or for one below 32 bits the format of the same
                                channels and more, so that no two pixels store in one word (NONE: not one) */
   uint8_t cpp;         /* bytes a texel of api */
   /* a PLANES color: its planes (a word each, the texel's in order), and a plane's format, a WORD
    * one (rows is that one's) */
   uint8_t planes;
   VkFormat plane_format;
};
const struct sgxv_format *sgxv_format(VkFormat f);
/* whether a logic op applies to a color attachment of the format: integers and normalized integers,
 * not floats or sRGB colors, which a logic op leaves as the program has them */
bool sgxv_format_logic_op(const struct sgxv_format *fmt);
/* a texel as the rows of an image of the usage have it */
static inline enum pipe_format
sgxv_rows_format(const struct sgxv_format *fmt, VkImageUsageFlags usage)
{
   return usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT ? fmt->rows
          : usage & VK_IMAGE_USAGE_STORAGE_BIT        ? fmt->storage
                                                      : fmt->api;
}

/* ---- objects ---- */

struct sgxv_instance {
   struct vk_instance vk;
};
VK_DEFINE_HANDLE_CASTS(sgxv_instance, vk.base, VkInstance,
                       VK_OBJECT_TYPE_INSTANCE)

struct sgxv_physical_device {
   struct vk_physical_device vk;
   int fd;
   char path[64];
   struct sgxws_dev *ws; /* the connection, shared by the devices made on it */
   simple_mtx_t
      ws_lock; /* every winsys call through ws, and the contexts on it */
   const struct sgx_core *core;
   struct sgxws_device_info info;
   const struct sgxv_path *sgx_path;
   struct vk_sync_type syncobj_type;
   const struct vk_sync_type *sync_types[2];
   /* presentation (sgxv_wsi.c): the display device's KMS node for VK_KHR_display
    * (-1: none), which is not this GPU's */
   struct wsi_device wsi;
   int display_fd;
};
VK_DEFINE_HANDLE_CASTS(sgxv_physical_device, vk.base, VkPhysicalDevice,
                       VK_OBJECT_TYPE_PHYSICAL_DEVICE)

/* the render contexts' TA/3D structures, one per target size */
#define SGXV_RTS_MAX 8u
struct sgxv_rt {
   uint32_t w, h, samples;
   struct sgxws_rt *rt;
};

struct sgxv_queue {
   struct vk_queue vk;
   struct sgxws_ctx *ctx;
   struct sgxv_rt rts[SGXV_RTS_MAX];
   unsigned n_rts;
   uint32_t tmp_syncobj; /* binary: a timeline point on its way to a sync file (0: none yet) */
   /* SGXV_DEBUG=frametime: the host times since the last presented frame (sgxv_wsi.c) */
   struct {
      uint64_t submit_ns, wait_ns, replay_ns, acquire_ns, present_ns, last_present_ns;
      uint64_t cpu_wait_ns; /* of the replay: CPU commands waiting for the renders before them */
      unsigned submits, frames;
      unsigned deps;  /* waits that became kernel dependencies (sgxv_device.c:
                         queue_waits) */
      uint32_t stamp; /* SGXV_DEBUG=stamp: the last clear's stamp */
      uint32_t clears; /* the clears replayed (the stamp's count) */
   } ft;
   /* the render being replayed, 0 x 0 outside one */
   struct {
      uint32_t w, h;
      struct sgxws_target target; /* to begin it again (sgxv_query.c: more queries than registers) */
      bool stores;                /* a program of it writes memory (sgxv_side_render) */
      unsigned vis_regs;          /* the visibility registers its queries have taken */
      /* of several color attachments: the one being rendered, and whether this render is one of
       * those before the last, which count no query (sgxv_cmd.c "Several color attachments") */
      uint8_t att;
      bool silent;
      /* of several views (multiview): the one being rendered, and whether it is one before the last,
       * whose replay of the render's commands runs no CPU command (sgxv_cmd.c "Views") */
      uint8_t view;
      bool view_repeat;
   } render;
   /* the depth and stencil the renders of several color attachments before their last start from
    * and store into: copies of the attachment's (sgxv_cmd.c "Several color attachments") */
   struct sgxws_bo mrt_zls;
   uint32_t mrt_zls_bytes;
   /* occlusion queries (sgxv_query.c): the one that is counting, and what each has counted in
    * renders not known done */
   struct {
      struct sgxv_query *active;
      uint32_t vis; /* sgxws_state.vis of its draws */
      struct util_dynarray pending; /* struct sgxv_query_part */
   } query;
   /* the color buffer of renders that have none (sgxws_target.no_color) */
   struct sgxws_bo no_color;
   uint32_t no_color_bytes;
   bool stores; /* a program stored to memory since the last kick that wrote the caches back */
   bool cpu_stale; /* ... or since the CPU last waited for the GPU */
};

/* gl_VertexIndex's and gl_InstanceIndex's values for the vertex DMA: index k holds k, a dword each,
 * for the VDM's 16-bit indices plus a draw's first vertex */
#define SGXV_VERTEX_ID_ENTRIES (2u * (SGXWS_MAX_INDICES + 1u))
#define SGXV_VERTEX_ID_BYTES   (SGXV_VERTEX_ID_ENTRIES * sizeof(uint32_t))
/* an instanced batch's 16-bit indices: their bits, and so the indices there are */
#define SGXV_BATCH_INDEX_BITS  16u
#define SGXV_BATCH_INDICES     (1u << SGXV_BATCH_INDEX_BITS)

struct sgxv_device {
   struct vk_device vk;
   struct sgxv_physical_device *pdev;
   struct sgxv_queue queue;
   /* programs are uploaded into this context's code heaps (the queue's) */
   struct sgxws_ctx *code_ctx;
   /* the vertex index table (SGXV_VERTEX_ID_ENTRIES) */
   struct sgxws_bo vertex_id;
   /* SGXV_SCRATCH_BYTES, made with the first pipeline that needs it */
   struct sgxws_bo scratch;
   /* a spilling vertex program's scratch (sgx_compile_options.vertex_spill_base), aligned to its
    * size, sgxv_vertex_spill_bytes(): made with the first vertex program compiled */
   struct sgxws_bo vertex_spill;
   /* SGXV_VERTEX_SPILL_SCAN=K (debug, a power of two): the scratch made K times its size and filled with
    * SGXV_VERTEX_SPILL_GUARD, and at the device's end the regions (64 slots of the largest S a vertex
    * program spilled with, vertex_spill_s) that hold other words are printed: which regions a
    * draw's vertex tasks reach, also past the ones the key should name */
   uint32_t vertex_spill_scan, vertex_spill_s;
   /* SGXV_UNWRITTEN_BYTES, what a buffer descriptor never written is to a program that has reads of it it
    * doesn't reach (they may be made all the same: ACCESS_CAN_SPECULATE), made with the first such pipeline */
   struct sgxws_bo unwritten, sink;
   /* an instanced batch's vertex index tables, made when first drawn: entry j of table s holds
    * j >> s (SGXV_BATCH_INDICES entries; sgxv_cmd.c's batches) */
   struct sgxws_bo vertex_id_shifted[SGXV_BATCH_INDEX_BITS];
   /* the driver's own pipelines (sgxv_meta.c), made when first used */
   struct {
      simple_mtx_t lock;
      VkPipelineLayout layout;
      struct sgxv_pipeline *clear; /* a color drawn over a rectangle */
      bool failed;
   } meta;
};

/* the clear pipeline's vertex (sgxv_meta.c): a position and a color, each a vec4 of floats */
#define SGXV_CLEAR_VERTEX_BYTES (2u * SGXV_VEC4_COMPS * sizeof(float))
/* the clear pipeline, made the first time; NULL when it can't be */
struct sgxv_pipeline *sgxv_meta_clear_pipeline(struct sgxv_device *dev);
void sgxv_meta_finish(struct sgxv_device *dev);

/* the address of vertex_id_shifted[shift], made if it isn't yet; 0 when it can't be */
uint32_t sgxv_vertex_id_shifted(struct sgxv_device *dev, unsigned shift);
/* SGXV_VS_SLOT_PROBE (sgxv_pipeline.c compile_variant): its slots' area, past twice the vertex scratch, in a
 * scratch made SGXV_VS_SLOT_PROBE_SCAN_MIN times its size */
#define SGXV_VS_SLOT_PROBE_ENV      "SGXV_VS_SLOT_PROBE"
#define SGXV_VS_SLOT_PROBE_SCAN_MIN 4u
#define sgxv_vs_slot_probe_offset(dev) (2u * sgxv_vertex_spill_bytes(dev))
/* what SGXV_VERTEX_SPILL_SCAN fills a vertex spill scratch with */
#define SGXV_VERTEX_SPILL_GUARD 0x5ca7c4edu
/* a spilling vertex program's scratch's bytes (sgxv_device.vertex_spill) */
uint32_t sgxv_vertex_spill_bytes(const struct sgxv_device *dev);
/* a vertex program past its window spills on this device (sgxv_path.c): parts of this many cores */
#define SGXV_VERTEX_SPILL_CORES_MAX 1u
bool sgxv_vertex_spills(const struct sgxv_device *dev);
VK_DEFINE_HANDLE_CASTS(sgxv_device, vk.base, VkDevice, VK_OBJECT_TYPE_DEVICE)

static inline struct sgxv_physical_device *
sgxv_device_pdev(const struct sgxv_device *d)
{
   return d->pdev;
}

struct sgxv_device_memory {
   struct vk_device_memory vk;
   struct sgxws_bo bo;
};
VK_DEFINE_NONDISP_HANDLE_CASTS(sgxv_device_memory, vk.base, VkDeviceMemory,
                               VK_OBJECT_TYPE_DEVICE_MEMORY)

/* what a dma-buf is to this driver: importable, exportable (sgxv_device.c) */
extern const VkExternalMemoryProperties sgxv_external_memory_props;

struct sgxv_buffer {
   struct vk_buffer vk;
   struct sgxv_device_memory *mem;
   VkDeviceSize offset;
};
VK_DEFINE_NONDISP_HANDLE_CASTS(sgxv_buffer, vk.base, VkBuffer,
                               VK_OBJECT_TYPE_BUFFER)

/* ---- images ---- */

/* How an image's texels lie in its memory:
 *  - ROWS: linear rows, top row first, each level and layer padded to whole
 *    tiles both ways (what the PBE writes); rendered to and copied;
 *  - TWIDDLED: the sampler's twiddled mip chain (sgx_tex544.h), a chain a layer, for an image
 *    that is only sampled and copied to (a copy into it twiddles, as the GL
 *    driver's texture upload does);
 *  - ZLS: a depth attachment, the ZLS buffer the render stores and loads its
 *    depth in (sgxws_target.zls_va: a float32 a pixel of the tile-padded size,
 *    then a stencil byte each)
 * A sampled image of the first or third kind has the sampler's chain after it (tex), made from it
 * on the CPU when a draw is about to sample it (tex_stale), unless its rows can be sampled where they
 * lie: one level of one layer (T1's strided layout). */
enum sgxv_image_layout {
   SGXV_IMAGE_LAYOUT_ROWS,
   SGXV_IMAGE_LAYOUT_TWIDDLED,
   SGXV_IMAGE_LAYOUT_ZLS,
};

#define SGXV_IMAGE_TILE_PX     32u
#define SGXV_IMAGE_ALIGN_BYTES 4096u
/* one memory type and heap */
#define SGXV_MEMORY_TYPE_BITS 0x1u
/* the levels an image may have: a 4096-texel side's */
#define SGXV_MIP_LEVELS_MAX 13u
/* a 3D image's side (its slices go in one 2D image the sampler reads, SGX544_T1_SIZE_MAX a side and
 * SGX_SLICE_LEVELS_MAX levels: under Vulkan's floor of 256), an
 * array's layers and the bytes of any image, Vulkan's floors */
#define SGXV_IMAGE_3D_MAX       128u
#define SGXV_IMAGE_LAYERS_MAX   256u
#define SGXV_RESOURCE_BYTES_MAX (1ull << 31)
/* sgxws_target.t1_layout: strided rows (TEX.md section 11) */
#define SGXV_T1_LAYOUT_VAL_STRIDED 6u
/* sgxws_clear's byte mask: every byte of the color, or none */
#define SGXV_CLEAR_WMASK_ALL  0xfu
#define SGXV_CLEAR_WMASK_NONE 0x0u
/* the ZLS buffer's bytes a pixel: a float32 depth and a stencil byte */
/* A 4x multisampled image. The tiles hold four samples a pixel and the pixel back end averages them as it
 * stores (sgxws_target.samples), so a color image's memory is one resolved texel a pixel, which a fetch of
 * any of its samples reads; a depth image keeps every sample's depth and stencil.
 * The back end averages bytes: a 4x color of a word format (SGXV_COLOR_KIND_WORD or _PLANES) would have
 * the bytes of its words averaged, and without the resolve a 4x render's store writes a quarter tile's
 * samples, the same quarter for every tile (sgx544-a31.md "What a 4x render stores without the
 * resolve"). So a render with such a color is drawn one sample a pixel (SGXV_SAMPLES_WORD_RENDER): every
 * sample of the pixel is its center's. */
#define SGXV_SAMPLES 4u
#define SGXV_SAMPLES_WORD_RENDER 1u
#define SGXV_ZLS_DEPTH_BYTES 4u
#define SGXV_ZLS_PIXEL_BYTES 5u

/* a level of a ROWS or ZLS image */
struct sgxv_image_level {
   VkDeviceSize at;          /* from the image's start (its first layer's) */
   VkDeviceSize slice_bytes; /* one layer or depth slice of it */
   uint32_t stride_px, rows; /* padded */
   VkDeviceSize plane_bytes; /* a PLANES color's: from a plane to the next in a slice */
};

struct sgxv_image {
   struct vk_image vk;
   struct sgxv_device_memory *mem;
   VkDeviceSize offset;
   enum sgxv_image_layout layout;
   VkDeviceSize size;
   /* ROWS and ZLS: the levels of a layer, and the bytes from a layer to the next (a 3D image's
    * slices follow each other in their level) */
   struct sgxv_image_level level[SGXV_MIP_LEVELS_MAX];
   VkDeviceSize layer_stride;
   enum pipe_format rows_format; /* ROWS: a texel's (of a plane's word when planes > 1) */
   uint8_t planes;               /* ROWS: a PLANES color attachment's planes; 1 otherwise */
   /* the sampler's chain, if there is one: where it starts, its texels, the bytes from a layer to
    * the next and (a texel of two halves) from the first halves to the second ones */
   bool tex;
   bool tex_stale; /* the replay's: written since the chain was made from it */
   VkDeviceSize tex_at;
   enum pipe_format tex_format;
   struct sgx544_tex_fmt tex_f;
   VkDeviceSize tex_layer_stride, tex_half_stride;
   /* a sampled depth/stencil image's second chain: its stencil bytes as R8_UINT texels, made with the
    * depth one (sgxv_image_refresh_tex); a view of the stencil aspect reads it (sgxv_image_stencil_chain) */
   bool stencil_tex;
   VkDeviceSize stencil_at, stencil_layer_stride;
   struct sgx544_tex_fmt stencil_f;
   struct sgx_slices slices; /* a 3D image's chain: its slices in a 2D one */
   /* a presentable image (a swapchain's, VK_KHR_display's): its memory is
    * the contiguous kind a display without an IOMMU scans out */
   bool scanout;
   /* a sampled-only sRGB 8888 image whose texels are kept decoded, four half
    * floats each (the shared code's srgb_half, as the GL driver's SGX_ES3
    * textures): the copies into it decode, the sampler filters linear values and
    * the program has no decode (SGXV_DEBUG=nosrgbhalf: the bytes as they are) */
   bool srgb_half;
};
VkSampleCountFlags sgxv_image_samples(const struct sgxv_physical_device *pdev, const struct sgxv_format *fmt,
                                      VkImageType type, VkImageTiling tiling, VkImageUsageFlags usage,
                                      VkImageCreateFlags flags);
VK_DEFINE_NONDISP_HANDLE_CASTS(sgxv_image, vk.base, VkImage,
                               VK_OBJECT_TYPE_IMAGE)

struct sgxv_image_view {
   struct vk_image_view vk;
};
VK_DEFINE_NONDISP_HANDLE_CASTS(sgxv_image_view, vk.base, VkImageView,
                               VK_OBJECT_TYPE_IMAGE_VIEW)

static inline uint32_t
sgxv_image_va(const struct sgxv_image *img)
{
   return img->mem->bo.va + (uint32_t)img->offset;
}

static inline void *
sgxv_image_map(const struct sgxv_image *img)
{
   return (uint8_t *)img->mem->bo.map + img->offset;
}

/* where a ROWS or ZLS image has a level's slice (its layer, or a 3D image's depth slice), from the
 * image's start */
static inline VkDeviceSize
sgxv_image_slice_at(const struct sgxv_image *img, uint32_t level, uint32_t slice)
{
   const struct sgxv_image_level *l = &img->level[level];

   return l->at + slice * (img->vk.image_type == VK_IMAGE_TYPE_3D ? l->slice_bytes
                                                                  : img->layer_stride);
}

/* a box of one slice of an image's level: of one aspect, its texels in format, the aspect's own
 * (sgxv_aspect_format), rows row_bytes apart from texel (x, y) on */
struct sgxv_image_box {
   VkImageAspectFlagBits aspect;
   uint32_t level, slice;
   uint32_t x, y, w, h;
};
/* an aspect's texels as a buffer has them */
enum pipe_format sgxv_aspect_format(const struct sgxv_image *img, VkImageAspectFlagBits aspect);
/* copy rows into the box, or back: the CPU's, at its place in the replay */
void sgxv_image_copy_box(struct sgxv_image *img, const struct sgxv_image_box *box, uint8_t *rows,
                         size_t row_bytes, bool to_image);
/* VK_KHR_depth_stencil_resolve: the CPU's resolve of a depth/stencil attachment's samples, of the
 * modes below, at the render's end (sgxv_transfer.c) */
#define SGXV_DEPTH_RESOLVE_MODES                                                                          \
   (VK_RESOLVE_MODE_SAMPLE_ZERO_BIT | VK_RESOLVE_MODE_AVERAGE_BIT | VK_RESOLVE_MODE_MIN_BIT |              \
    VK_RESOLVE_MODE_MAX_BIT)
#define SGXV_STENCIL_RESOLVE_MODES                                                                        \
   (VK_RESOLVE_MODE_SAMPLE_ZERO_BIT | VK_RESOLVE_MODE_MIN_BIT | VK_RESOLVE_MODE_MAX_BIT)
/* where a sample of pixel (x, y) of a level's ZLS buffer zls lies: its depth and its stencil byte */
void sgxv_zls_sample(const struct sgxv_image *img, uint32_t level, uint8_t *zls, uint32_t x, uint32_t y,
                     uint32_t sample, float **depth, uint8_t **stencil);
/* the image as its stencil chain's: its chain fields those of the stencil one (img->stencil_tex) */
void sgxv_image_stencil_chain(const struct sgxv_image *img, struct sgxv_image *out);
/* the sampler's chain made again from an image written since (tex_stale) */
void sgxv_image_refresh_tex(struct sgxv_image *img);

/* ---- presentation (sgxv_wsi.c) ---- */

/* Mesa's common WSI on the physical device: VK_KHR_swapchain on the Wayland,
 * display and headless surfaces */
VkResult sgxv_wsi_init(struct sgxv_physical_device *pdev);
void sgxv_wsi_finish(struct sgxv_physical_device *pdev);
/* the display device's KMS node for VK_KHR_display: the first primary node
 * with a connected connector that is not the GPU's own; -1 when none */
int sgxv_wsi_open_display(const struct vk_instance *instance);

/* a dword's bytes */
#define SGXV_DWORD_BYTES 4u
#define SGXV_BYTE_BITS   8u

/* ---- samplers and descriptors (sgxv_descriptor.c) ---- */

/* a texture coordinate's wrap along an axis. From BORDER on the texture unit has no word for it */
enum sgxv_wrap {
   SGXV_WRAP_REPEAT,
   SGXV_WRAP_MIRROR,
   SGXV_WRAP_CLAMP,
   SGXV_WRAP_BORDER,
   SGXV_WRAP_MIRROR_CLAMP,
};
#define SGXV_TEX_AXES 3u

struct sgxv_sampler {
   struct vk_object_base base;
   uint8_t wrap[SGXV_TEX_AXES]; /* enum sgxv_wrap */
   bool min_linear, mag_linear, mip_linear;
   bool unnormalized;
   uint8_t compare; /* 0: none; else 1 + the VkCompareOp */
   VkBorderColor border;
   float bias, min_lod, max_lod;
};
VK_DEFINE_NONDISP_HANDLE_CASTS(sgxv_sampler, base, VkSampler,
                               VK_OBJECT_TYPE_SAMPLER)

/* what a pipeline's descriptors may number, both stages together */
#define SGXV_SETS_MAX            4u
/* a pushed set's descriptors (VK_KHR_push_descriptor's floor; a pushed set is a set like any other) */
#define SGXV_PUSH_DESCRIPTORS_MAX 32u
#define SGXV_STAGE_UBOS          12u /* the uniform buffers of a stage: Vulkan's floor */
#define SGXV_STAGE_SSBOS         4u  /* the storage buffers: Vulkan's floor */
#define SGXV_UBOS_MAX            (SGXV_STAGE_UBOS + SGXV_STAGE_SSBOS)
#define SGXV_IMAGES_MAX          4u /* storage images and storage texel buffers: Vulkan's floor */
#define SGXV_BINDING_NUMBER_MAX  65536u /* the highest descriptor binding number, one past */
#define SGXV_TEX_UNITS_MAX       SGX_DEP_TEX_UNITS /* images with their samplers */
#define SGXV_DYNAMIC_BUFFERS_MAX 12u
/* push constants: 128 bytes (Vulkan's floor), dwords of the programs' values */
#define SGXV_PUSH_BYTES_MAX  128u
#define SGXV_PUSH_DWORDS_MAX (SGXV_PUSH_BYTES_MAX / sizeof(uint32_t))
/* a uniform buffer's range: the window a dynamic index reaches
 * (SGX_UNIFORM_MEM_WINDOW_BYTES, sgx_compiler.h) */
#define SGXV_UBO_RANGE_MAX SGX_UNIFORM_MEM_WINDOW_BYTES
/* the bytes past every allocation's end: the most a uniform buffer's read at
 * a computed offset reaches past its address (sgx_compile_options.ubo_base_k) */
#define SGXV_MEM_TAIL_BYTES (SGX_UNIFORM_MEM_WINDOW_BYTES + SGX_UNIFORM_MEM_PAD_BYTES)

struct sgxv_descriptor {
   VkDescriptorType type;
   /* a uniform buffer: its address and bytes (a dynamic one's offset is the
    * bind's, added at the draw) */
   uint32_t va, range;
   const struct sgxv_image_view *view;
   const struct sgxv_sampler *sampler;
   const struct vk_buffer_view *texels; /* a texel buffer */
};

struct sgxv_binding_layout {
   VkDescriptorType type;
   uint32_t count;
   uint32_t desc; /* its first descriptor in the set */
   uint32_t dyn;  /* its first dynamic buffer among the set's */
   const struct sgxv_sampler **immutable; /* count of them, or NULL */
};

struct sgxv_descriptor_set_layout {
   struct vk_descriptor_set_layout vk;
   uint32_t n_bindings; /* one past the highest binding number */
   uint32_t n_descs, n_dyn;
   struct sgxv_binding_layout *bindings;
};
VK_DEFINE_NONDISP_HANDLE_CASTS(sgxv_descriptor_set_layout, vk.base,
                               VkDescriptorSetLayout,
                               VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT)

struct sgxv_descriptor_set {
   struct vk_object_base base;
   struct sgxv_descriptor_set_layout *layout;
   struct list_head link; /* the pool's */
   struct sgxv_descriptor *descs;
};
VK_DEFINE_NONDISP_HANDLE_CASTS(sgxv_descriptor_set, base, VkDescriptorSet,
                               VK_OBJECT_TYPE_DESCRIPTOR_SET)

struct sgxv_descriptor_pool {
   struct vk_object_base base;
   struct list_head sets;
};
VK_DEFINE_NONDISP_HANDLE_CASTS(sgxv_descriptor_pool, base, VkDescriptorPool,
                               VK_OBJECT_TYPE_DESCRIPTOR_POOL)

/* a descriptor as a pipeline names it: element elem of a set's binding */
struct sgxv_desc_ref {
   uint32_t set, binding, elem;
};
/* the descriptor ref names in the sets bound; NULL: none. dyn: a dynamic buffer's offset (or NULL) */
struct sgxv_cmd_buffer;
const struct sgxv_descriptor *sgxv_cmd_descriptor(const struct sgxv_cmd_buffer *cmd,
                                                  const struct sgxv_desc_ref *ref, uint32_t *dyn);

/* ---- texture units (sgxv_tex.c) ---- */

enum sgxv_tex_kind {
   SGXV_TEX_2D, /* (and 1D, a texel high) */
   SGXV_TEX_CUBE,
   SGXV_TEX_3D,
};

/* An image view and a sampler as a program has them, constants of its variant; all 0: none known yet
 * (the first variant's, made with the pipeline) */
struct sgxv_tex_unit {
   uint32_t t[SGX544_TEX_WORDS]; /* the texture words; T2 (the base) alone for a texel buffer */
   uint32_t layer_stride, half_stride; /* bytes from a layer to the next, and (0: one) a texel's halves */
   uint32_t border[SGXV_VEC4_COMPS];
   uint32_t elements; /* a texel buffer's, of buffer_format (enum pipe_format) */
   uint32_t buffer_format;
   float bias, min_lod, max_lod;
   uint16_t w, h, d;      /* the image's first level */
   uint16_t cols, rows;   /* the tiles of a 3D image's slices (struct sgx_slices) */
   uint16_t layers;       /* the view's (cubes, of a cube map's) */
   uint8_t kind;          /* enum sgxv_tex_kind */
   uint8_t image_levels, base_level, levels; /* the image's, the view's first and its number */
   uint8_t wrap[SGXV_TEX_AXES];              /* enum sgxv_wrap */
   uint8_t compare;                          /* sgxv_sampler's */
   uint8_t int_texel;                        /* enum sgx544_int_texel */
   uint8_t samples;                          /* the image's: what textureSamples returns */
   /* PIPE_SWIZZLE_*: the format's R, G, B, A of what the sampler returns, and the view's of those */
   uint8_t texel[SGXV_VEC4_COMPS], swizzle[SGXV_VEC4_COMPS];
   bool min_linear, mag_linear, mip_linear;
   bool unnormalized, integer, srgb, unorm_depth;
   bool mipmapped;      /* the words are a mipmap's: a read names its level */
   bool own, own_lod;   /* the filter is the program's; the level of detail is */
   bool bgra, is_float; /* the compiler's tex_bgra and tex_float */
};

/* A storage image's level, or a storage texel buffer, as a program has it: its rows in memory. All 0: none
 * known yet, or one of no texels */
struct sgxv_image_unit {
   uint32_t va, stride, slice_stride; /* bytes from a row, and a slice, to the next */
   uint32_t w, h, d;                  /* d: a 3D image's slices, or the view's layers */
   uint32_t format;                   /* enum pipe_format */
   uint32_t plane_stride; /* a PLANES color's: bytes from a plane to the next, each 32-bit word of a texel
                             in its own (0: texels whole) */
};
/* the program's image instructions as loads and stores (sgxv_compute.c); locked: its atomics under the GPU's lock */
bool sgxv_lower_images(struct nir_shader *nir, const struct sgxv_image_unit units[SGXV_IMAGES_MAX], bool locked);

/* a view through a sampler (NULL: read a texel at a time); false with *why set when it can't be */
bool sgxv_tex_unit_fill(const struct sgxv_image_view *view, const struct sgxv_sampler *sampler,
                        struct sgxv_tex_unit *u, const char **why);
/* the program's texture instructions as the reads the texture unit has */
struct nir_def *sgxv_load_words(struct nir_builder *b, unsigned n, struct nir_def *base, struct nir_def *off,
                                uint32_t at);
struct nir_def *sgxv_unpack_rgba(struct nir_builder *b, struct nir_def *words, enum pipe_format format);
/* a half float's 16 bits as a float (in 32-bit integers and floats: the USSE2 compiler has no 16-bit types) */
#define SGXV_HALF_MAGNITUDE_BITS 0x7fffu
struct nir_def *sgxv_half_to_f32(struct nir_builder *b, struct nir_def *h);
/* a float's half float in the low 16 bits: the nearest, and toward zero (sgxv_nir.c) */
struct nir_def *sgxv_f32_to_half(struct nir_builder *b, struct nir_def *v);
struct nir_def *sgxv_f32_to_half_rtz(struct nir_builder *b, struct nir_def *v);
struct nir_def *sgxv_pack_rgba(struct nir_builder *b, struct nir_def *rgba, enum pipe_format format);
bool sgxv_lower_tex(struct nir_shader *nir, const struct sgxv_tex_unit units[SGXV_TEX_UNITS_MAX]);

/* PIPE_TEX_WRAP_* of a wrap the texture unit has */
static inline unsigned
sgxv_pipe_wrap(uint8_t w)
{
   return w == SGXV_WRAP_REPEAT   ? PIPE_TEX_WRAP_REPEAT
          : w == SGXV_WRAP_MIRROR ? PIPE_TEX_WRAP_MIRROR_REPEAT
                                  : PIPE_TEX_WRAP_CLAMP_TO_EDGE;
}

/* ---- pipelines (sgxv_pipeline.c) ---- */

/* the vertex streams a pipeline's draws take: a DMA each, and one more for an attribute's
 * defaults (the SGX544's, sgx_frame544_rec.c s544_fetch_streams) */
struct sgxv_pipeline;
unsigned sgxv_pipeline_streams(const struct sgxv_pipeline *p);

/* one vertex attribute a pipeline fetches */
struct sgxv_vertex_attr {
   uint8_t binding, dwords, reg;
   uint8_t bytes;     /* what of its dwords its format has */
   bool per_instance; /* its binding's input rate INSTANCE (divisor 1) */
   bool defaults;     /* the program reads components past its dwords: 0, 0, 0, 1 there */
   uint32_t offset;
};

/* the most a pipeline's vertex input can name */
#define SGXV_VERTEX_ATTRS_MAX    16u
#define SGXV_VERTEX_BINDINGS_MAX 16u
/* the dwords one vertex DMA of several attributes fetches: 8 is the most run on the SGX544
 * (the field holds 16, SGX544_PDS_DOUTD_DWORDS_MAX) */
#define SGXV_FETCH_MERGE_DWORDS_MAX 8u

/*
 * The SGX544's programs have their uniforms as immediates (sgx_compile_options
 * uniform_immediates), so a program is made for a draw's values: the push
 * constants, then each uniform buffer's address (the compiler loads a buffer's
 * words from memory at the address in constant SGXV_UBO_BASE_K + n), and for a
 * pixel program the texture words its dependent reads take. A pipeline keeps
 * each stage's NIR and makes a variant for each set of values it is drawn with.
 */
#define SGXV_UBO_BASE_K  SGXV_PUSH_DWORDS_MAX
/* the viewport's x and y scale, then their translate, of a vertex program whose point's coordinate is
 * read (sgxv_pipeline.c point_varying) */
#define SGXV_VIEWPORT_K      (SGXV_PUSH_DWORDS_MAX + SGXV_UBOS_MAX)
#define SGXV_VIEWPORT_DWORDS 4u
/* each buffer's bytes (a storage buffer's length) */
#define SGXV_BUFFER_SIZE_K   (SGXV_VIEWPORT_K + SGXV_VIEWPORT_DWORDS)
/* the device's scratch buffer (sgxv_compute.c) */
#define SGXV_SCRATCH_K       (SGXV_BUFFER_SIZE_K + SGXV_UBOS_MAX)
/* ... and the bits by which a pixel's place is more than its invocation's (struct sgxv_compute.quad) */
#define SGXV_QUAD_K          (SGXV_SCRATCH_K + 1u)
/* gl_ViewIndex: the view of a render of several (multiview) the draw is replayed for (sgxv_cmd.c "Views") */
#define SGXV_VIEW_INDEX_K    (SGXV_QUAD_K + 1u)
#define SGXV_VALUES_MAX      (SGXV_VIEW_INDEX_K + 1u)
#define SGXV_TEX_WORDS   4u /* T0-T3 */
/*
 * Color attachments a render may have (maxColorAttachments, Vulkan's floor). The SGX544's pixel task
 * has one output a pixel (o0: every PBE emit stores it, sgx544-a31.md "Several color targets on the
 * A31"), so a render of several is a render for each (sgxv_cmd.c "Several color attachments"), each
 * running a variant of the fragment program whose o0 is that attachment's output (sgxv_key.att).
 * Each attachment costs its render, the TA's work again; a clear of them all to one color is one
 * render with a PBE emit each, and five emits a tile are what ran (SGXWS_TARGETS_ALSO_MAX).
 */
#define SGXV_COLOR_ATTACHMENTS_MAX 4u
/* the renders a render of several color attachments may be: a plane of each (SGXV_COLOR_KIND_PLANES),
 * numbered attachment by attachment (sgxv_target) */
#define SGXV_TARGETS_MAX (SGXV_COLOR_ATTACHMENTS_MAX * SGXV_PLANES_MAX)
static inline unsigned
sgxv_target(unsigned att, unsigned plane)
{
   return att * SGXV_PLANES_MAX + plane;
}
static inline unsigned
sgxv_target_att(unsigned target)
{
   return target / SGXV_PLANES_MAX;
}
static inline unsigned
sgxv_target_plane(unsigned target)
{
   return target % SGXV_PLANES_MAX;
}
struct sgxv_key {
   uint32_t values[SGXV_VALUES_MAX];
   struct sgxv_tex_unit tex[SGXV_TEX_UNITS_MAX]; /* those the stage samples */
   struct sgxv_image_unit image[SGXV_IMAGES_MAX]; /* those a compute program loads and stores */
   bool keeps_tile;   /* fragment: a discarded pixel is the tile's color again (discard_keeps_tile) */
   bool front_invert; /* fragment: gl_FrontFacing's sense (sgx_compile_options.front_face_invert) */
   /* fragment: the blend epilogue (the compiler's; disabled: none) */
   struct sgx2_blend blend;
   float blend_constants[SGXV_VEC4_COMPS]; /* ... a blend the program does (sgxv_program_packs) */
   uint8_t att; /* fragment: the color attachment whose output the program writes (to o0) */
   uint8_t plane; /* ... and of a PLANES one, the plane (its word of the texel) */
   /* fragment: the program's memory writes and atomics left out (sgxv_drop_stores): the draw of a
    * program with side effects whose tests are late, its effects made by a draw of their own
    * (sgxv_cmd.c "Late tests") */
   bool no_stores;
   /* fragment: the draw of the side effects alone (late tests): gl_FragDepth's writes left out too */
   bool effects;
};

/* a program made for a key: its pipeline's, and the command buffers' that draw with it, until each lets
 * go (sgxv_variant_unref) */
struct sgxv_variant {
   uint32_t refs;
   uint32_t hash; /* the key's words' */
   /* a pixel program's hoisted uniform expressions (struct sgx_hoist_node, n_hoist of them; NULL none)
    * and the node each of its own sa values is (prog.xsa544[k], -1 a literal): what a draw with other
    * values of its family's hoisted ones works its sa values out from (hoisted_values: there are some) */
   void *hoist;
   unsigned n_hoist;
   bool hoisted_values;
   /* its family (sgxv_stage.families) as its number + 1, 0 none */
   uint16_t family;
   int16_t xsa_node[SGXWS_544_SA_MAX];
   struct sgxv_key key;
   struct sgxws_prog prog;
   /* the key's words: those of its fields that the stage reads (sgxv_pipeline.c key_words), what a
    * draw's key is found by */
   uint32_t n_words;
   uint32_t words[];
};
/* where a key's fields past its values, texture units and images start (sgxv_pipeline.c key_words) */
#define SGXV_KEY_TAIL_OFFSET offsetof(struct sgxv_key, keeps_tile)
/* the most of a draw's values a vertex program reads from attribute slots of the driver's (four slots), and
 * the most one of their DMAs fetches (two slots: SGX544_PDS_DOUTD_DWORDS_MAX's 4 and 8 have run) */
#define SGXV_FETCHED_SLOTS_MAX   4u
#define SGXV_FETCHED_VALUES_MAX  (SGXV_FETCHED_SLOTS_MAX * SGXV_VEC4_COMPS)
#define SGXV_FETCHED_DMA_DWORDS  8u
/* the slots and the DMAs of n fetched values */
#define SGXV_FETCHED_SLOTS(n)    DIV_ROUND_UP(n, SGXV_VEC4_COMPS)
#define SGXV_FETCHED_DMAS(n)     DIV_ROUND_UP(SGXV_FETCHED_SLOTS(n) * SGXV_VEC4_COMPS, SGXV_FETCHED_DMA_DWORDS)
/* the most words a key has (all of it) */
#define SGXV_KEY_WORDS_MAX (sizeof(struct sgxv_key) / sizeof(uint32_t) + 1u)
/* the variants a pipeline keeps that no command buffer draws with */
#define SGXV_VARIANTS_KEPT 32u

/* a pixel program's keys alike but for their values (sgxv_stage.families) */
struct sgxv_hoist_family {
   uint32_t hash, n_words;
   uint32_t *words; /* the key's words with no values (sgxv_pipeline.c key_words) */
   BITSET_DECLARE(hoisted, SGXV_VALUES_MAX);
};

struct sgxv_stage {
   struct nir_shader *nir;      /* lowered for the compiler, cloned for each variant */
   struct util_dynarray variants; /* struct sgxv_variant * */
   struct hash_table *index;      /* the variants by their key's words */
   BITSET_DECLARE(values, SGXV_VALUES_MAX); /* the key's that its program reads */
   /* a pixel program's families: keys alike but for their values (struct sgxv_hoist_family), each with the
    * values its program reads only through its hoisted expressions (its secondary's sa values, never its
    * words), which its variants' keys leave out (sgxv_pipeline.c learn_hoisted) */
   struct util_dynarray families;
   /* the family the last key was of (its number + 1, 0 none): a draw's key is looked for in it first,
    * so a frame of draws of one family costs no family words, hash and compare a draw (sgxv_pipeline.c
    * sgxv_pipeline_variant) */
   uint16_t last_family;
   /* what the stage's first compile chose for selfold (sgx_shader.sel_fold_choice), given to its later
    * variants' compiles, so a program with other values is not made in both forms again (under the
    * pipeline's lock, as the variants are) */
   enum sgx_sel_fold_choice sel_fold_choice;
};

/* the most families of a stage whose hoisted values are learnt (one compile more each); a later one
 * keys every value */
#define SGXV_HOIST_FAMILIES_MAX 16u

/* ---- compute (sgxv_compute.c) ---- */

/* how a compute program runs as a pixel program */
struct sgxv_compute {
   uint32_t local[3]; /* the workgroup's size */
   bool per_group;    /* a pixel is a workgroup, not an invocation */
   bool serial;       /* ... and runs several, one after another (its atomics) */
   bool locked;       /* its buffer and image atomics under the GPU's lock (unless SGX_COMPILER_DEBUG2=serialatomics) */
   bool barriers;
   bool quad;         /* a 2 x 2 of pixels each, which branch together (sgxv_flow.c) */
   uint32_t shared_bytes, spill_bytes; /* of the scratch: a workgroup's, and an invocation's past them */
   uint32_t stride;                    /* ... a pixel's in all */
};
/* the scratch of the pixels of one render */
#define SGXV_SCRATCH_BYTES (4u * 1024u * 1024u)
#define SGXV_UNWRITTEN_BYTES (64u * 1024u) /* (a uniform buffer's most) */
/* the vertices of a dispatch (sgxv_compute.c struct vertex): the position and three vec4 */
#define SGXV_COMPUTE_VERTEX_VEC4S 4u
#define SGXV_COMPUTE_VERTEX_BYTES (SGXV_COMPUTE_VERTEX_VEC4S * SGXV_VEC4_COMPS * (uint32_t)sizeof(float))
struct nir_shader *sgxv_compute_vs(void);
/* fresh from SPIR-V: what form it takes, its shared variables' places */
void sgxv_compute_prepare(struct nir_shader *nir, struct sgxv_compute *cs);
void sgxv_compute_sysvals(struct nir_shader *nir, const struct sgxv_compute *cs);
/* lowered: a pixel program that runs the invocations; why not, or NULL */
const char *sgxv_compute_wrap(struct nir_shader *nir, struct sgxv_compute *cs);
/* whether its first pixel of a 2 x 2 is this one (quad) */
struct nir_def *sgxv_compute_leads(struct nir_builder *b);
/* the ifs a group's instances take differently made selects, sink the memory of the side not taken; false
 * when they may still part (sgxv_flow.c) */
/* the program's memory writes and atomics taken out (an atomic's result undefined) */
bool sgxv_drop_stores(struct nir_shader *nir);
/* the program's writes of gl_FragDepth taken out (early fragment tests: the depth is the fixed one) */
bool sgxv_drop_depth_output(struct nir_shader *nir);
bool sgxv_flatten(struct nir_shader *nir, uint32_t sink);
/* the stores of the instances where cond is false to the sink */
void sgxv_gate_stores(struct nir_shader *nir, struct nir_def *cond, uint32_t sink);
#define SGXV_SINK_BYTES 4096u
/* what an atomic stores over old (nir_atomic_op) */
struct nir_def *sgxv_atomic(struct nir_builder *b, unsigned op, struct nir_def *old, struct nir_def *a,
                            struct nir_def *swap);
/* a locked atomic (sgxv_compute.c) on the dword at `at`: the old value */
struct nir_def *sgxv_locked_atomic(struct nir_builder *b, struct nir_def *at, unsigned op, struct nir_def *a,
                                   struct nir_def *swap);

struct sgxv_pipeline {
   struct vk_object_base base;
   bool compute;
   struct sgxv_compute cs;
   struct sgxv_desc_ref image[SGXV_IMAGES_MAX]; /* the storage images it reads and writes */
   unsigned n_images;
   uint32_t images_written; /* a bit each */
   void *mem; /* ralloc: the stages' NIR and the varyings' layout */
   simple_mtx_t lock; /* the variants */
   struct sgxv_stage vs, fs;
   struct sgx_varyings *vary;
   uint32_t push_dwords; /* of the layout's push constants */
   /* the buffers the programs read, and the texture units they sample: an image, and the sampler it is
    * sampled with (none: tex_sampled's bit clear); both stages number them together */
   struct sgxv_desc_ref ubo[SGXV_UBOS_MAX];
   struct sgxv_desc_ref tex[SGXV_TEX_UNITS_MAX], tex_sampler[SGXV_TEX_UNITS_MAX];
   unsigned n_ubos, n_tex;
   bool ubo_array; /* one is picked by an index the program computes */
   uint32_t tex_sampled;
   uint32_t vs_units, fs_units; /* the units each stage samples (a bit each) */
   struct sgxv_vertex_attr attrs[SGXV_VERTEX_ATTRS_MAX];
   unsigned n_attrs;
   /* gl_VertexIndex and gl_InstanceIndex: the attribute register their DMAs fill, -1 none */
   int vertex_id_reg, instance_id_reg;
   /* the draw's values the vertex program reads as attributes of the driver's (fetched[j], the key's value
    * number, in word j of the slots), not as immediates: its push constants and the buffers' addresses and
    * sizes, so a draw with other values is the same program (sgxv_pipeline.c fetch_values). The first
    * slot's first register, -1 none */
   int values_reg;
   uint8_t fetched[SGXV_FETCHED_VALUES_MAX];
   unsigned n_fetched;
   /* a program reads gl_ViewIndex: a draw of a render of several views is a draw for each */
   bool reads_view;
   /* the attribute slots (a bit each) that only flat varyings are made of, and whether
    * gl_VertexIndex is such: the draw gives every vertex of a primitive its first one's (no flat
    * iteration is known on the SGX544) */
   uint32_t flat_slots;
   bool flat_vertex_id;
   /* the static state; the dynamic state is the command buffer's */
   struct vk_dynamic_graphics_state dynamic;
   const struct sgxv_format *color; /* the color attachment's format, NULL none (colors[0]) */
   /* each color attachment's format (NULL none), and the attachments the fragment program writes an
    * output for (a bit each) */
   const struct sgxv_format *colors[SGXV_COLOR_ATTACHMENTS_MAX];
   uint8_t outputs;
   bool reads_front_face;
   bool point_coord; /* the fragment program reads gl_PointCoord, of a point list */
   bool discards;
   bool fs_stores; /* the fragment program writes memory */
   bool early_tests; /* ... and its depth and stencil tests are before it (early_fragment_tests) */
};
VK_DEFINE_NONDISP_HANDLE_CASTS(sgxv_pipeline, base, VkPipeline,
                               VK_OBJECT_TYPE_PIPELINE)

/* lets go of a variant by its program (NULL: none); the last to frees it */
void sgxv_variant_unref(struct sgxv_device *dev, const struct sgxws_prog *prog);
/* the stage's program for the key, the caller's to let go of, made the first time it is asked for;
 * NULL with the reason logged when it can't be */
const struct sgxws_prog *sgxv_pipeline_variant(struct sgxv_device *dev,
                                               struct sgxv_pipeline *p,
                                               bool vertex,
                                               const struct sgxv_key *key);
/* a pixel program's own sa values for the draw's key (its stage's hoisted values worked out): false when
 * those it was made with are right (no hoisted values) */
bool sgxv_variant_xsa(const struct sgxv_pipeline *p, const struct sgxws_prog *prog, const struct sgxv_key *key,
                      uint32_t xsa[SGXWS_544_SA_MAX]);

/* ---- command buffers (sgxv_cmd.c) ---- */

enum sgxv_cmd_type {
   SGXV_CMD_BEGIN_RENDERING,
   SGXV_CMD_DRAW,
   SGXV_CMD_END_RENDERING,
   SGXV_CMD_HOST,        /* the CPU's, once the renders before it are done */
   SGXV_CMD_QUERY_BEGIN, /* (these two are in a render or out of one) */
   SGXV_CMD_QUERY_END,
   SGXV_CMD_EXECUTE,     /* a secondary command buffer's commands */
   SGXV_CMD_DISPATCH,
};

/* an attachment: one slice of a level of its image */
struct sgxv_attachment {
   struct sgxv_image *img; /* NULL none */
   uint32_t level, slice;
   uint8_t plane; /* a PLANES color's (sgxv_image.planes) */
};

/* where an attachment's rows are, from the image's start: its slice's, and its plane's in it */
static inline VkDeviceSize
sgxv_attachment_at(const struct sgxv_attachment *att)
{
   return sgxv_image_slice_at(att->img, att->level, att->slice) + att->plane * att->img->level[att->level].plane_bytes;
}

/* a color attachment of a render: what it begins with */
struct sgxv_color_begin {
   struct sgxv_attachment att; /* (img NULL: none) */
   bool clear, load;
   uint32_t clear_words[SGXV_PLANES_MAX]; /* the color, as the attachment stores it (a word a plane) */
};

struct sgxv_cmd_begin_rendering {
   struct sgxv_attachment color, zs;
   uint32_t w, h, samples;
   bool color_clear, color_load;
   uint32_t clear_word; /* the color, as the attachment stores it */
   /* a render of several color attachments (n_colors > 1): each one's; the fields above are the
    * attachment the replay renders (sgxv_cmd.c "Several color attachments") */
   struct sgxv_color_begin colors[SGXV_COLOR_ATTACHMENTS_MAX];
   uint8_t n_colors;
   /* the replay's: depth and stencil from (and to) this buffer instead of the attachment's (0: the
    * attachment's) */
   uint32_t zls_va;
   /* depth and stencil lie in one buffer: loaded and stored together */
   bool zs_load, zs_store, depth_clear;
   float clear_depth;
   /* multiview: the views (a bit each, 0 none), each a render of its own, into its layer of the
    * attachments (sgxv_cmd.c "Views") */
   uint32_t view_mask;
};

/* the views a render may have (maxMultiviewViewCount; Vulkan's floor is 6): each is a replay of its commands */
#define SGXV_VIEWS_MAX 8u
/* the Vulkan the driver gives (docs/VULKAN.md) */
#define SGXV_API_VERSION VK_MAKE_API_VERSION(0, 1, 1, VK_HEADER_VERSION)
/* the invocations of a subgroup (Vulkan 1.1): one, each its own */
#define SGXV_SUBGROUP_SIZE 1u
/* a draw of every view (struct sgxv_cmd_draw.view) */
#define SGXV_VIEW_ALL 0xffu

/* the fetches a draw may have: the attributes, gl_VertexIndex's and gl_InstanceIndex's */
#define SGXV_FETCHES_MAX (SGXV_VERTEX_ATTRS_MAX + 2u + SGXV_FETCHED_DMAS(SGXV_FETCHED_VALUES_MAX))

struct sgxv_draw_params {
   bool indexed;
   uint32_t count, instances;
   uint32_t first; /* the first vertex, or the first index */
   int32_t vertex_offset;
   uint32_t first_instance;
};

/* a bound vertex or index buffer from its offset on: bytes to its end (map NULL: none bound) */
struct sgxv_draw_vb {
   const uint8_t *map;
   uint32_t va, stride;
   VkDeviceSize bytes;
};
struct sgxv_draw_ib {
   const uint8_t *map;
   uint32_t va;
   VkIndexType type;
   VkDeviceSize bytes;
};

/* a draw with what it reads resolved: its programs, state, buffers' places, the texture words of the
 * pixel task's samples and the images it samples (sgxv_draw.c) */
/* a draw's program and what goes with it for a color attachment past the first (sgxv_cmd.c "Several
 * color attachments") */
struct sgxv_draw_att {
   const struct sgxws_prog *fs;
   /* the program's own sa values for the draw's values (sgxv_variant_xsa, SGXWS_544_SA_MAX words in the
    * command buffer's host memory, cmd_host); NULL: those it was made with */
   const uint32_t *xsa;
   uint32_t tex[SGXWS_544_SAMPLES_MAX][SGXV_TEX_WORDS];
   uint8_t color_mask, pass_type;
};

struct sgxv_cmd_draw {
   const struct sgxv_pipeline *p;
   const struct sgxws_prog *vs, *fs;
   VkPrimitiveTopology topology;
   bool restart;
   unsigned fetches_max; /* the core's vertex DMAs */
   struct sgxv_draw_params params;
   const uint8_t *indirect; /* its parameters are in a buffer instead (params.indexed alone is read) */
   uint32_t indirect_draws, indirect_stride;
   struct sgxv_draw_vb vb[SGXV_VERTEX_BINDINGS_MAX];
   struct sgxv_draw_ib ib;
   uint32_t tex[SGXWS_544_SAMPLES_MAX][SGXV_TEX_WORDS];
   struct sgxv_image *images[SGXV_TEX_UNITS_MAX];
   unsigned n_images;
   struct sgxws_state state;
   /* a render of several color attachments or planes: att[t] for target t > 0 (sgxv_target; NULL:
    * one); the fields above are target 0's */
   const struct sgxv_draw_att *att;
   uint8_t n_att;
   /* the driver's clear (sgxv_meta.c): the target it writes (sgxv_target; its color_mask in that
    * target's render alone) */
   uint8_t clear_att;
   /* the vertex program's fetched values (sgxv_pipeline.values_reg): their words (the command buffer's
    * host memory, cmd_host; SGXV_FETCHED_SLOTS(n_fetched) slots), and where the command buffer keeps
    * them for the vertex DMA. (Out of the draw: a draw's bytes are made and copied each draw, and the
    * fewer the cheaper, sgx_apibench544 draws on the S4) */
   const uint32_t *values;
   uint32_t values_va;
   /* the fragment program's own sa values for the draw's values (struct sgxv_draw_att's) */
   const uint32_t *xsa;
   /* the view the draw is for, of a render of several whose programs read gl_ViewIndex (SGXV_VIEW_ALL: any) */
   uint8_t view;
};

struct sgxv_cmd_dispatch {
   struct sgxv_cmd_draw draw; /* its programs, and the images it samples */
   uint32_t groups[3];
   uint32_t base[3]; /* the first workgroup's id (vkCmdDispatchBase) */
   const uint8_t *indirect; /* the groups are in a buffer instead */
   struct sgxv_image *stores[SGXV_IMAGES_MAX]; /* the images it may write */
   unsigned n_stores;
};

struct sgxv_cmd_host {
   void (*run)(struct sgxv_queue *q, const void *args);
   const void *args;
};

struct sgxv_cmd {
   enum sgxv_cmd_type type;
   union {
      struct sgxv_cmd_begin_rendering begin;
      struct sgxv_cmd_draw draw;
      struct sgxv_cmd_host host;
      struct sgxv_cmd_dispatch dispatch;
      struct sgxv_query *query;
      struct sgxv_cmd_buffer *execute;
   };
};

/* a descriptor set bound, with its dynamic offsets */
struct sgxv_bound_set {
   const struct sgxv_descriptor_set *set;
   bool pushed; /* the command buffer's own (VK_KHR_push_descriptor: sgxv_descriptor.c) */
   uint32_t dyn[SGXV_DYNAMIC_BUFFERS_MAX];
};

/* struct sgxv_cmd_buffer.clear_bo before the command buffer's first BO is used */
#define SGXV_CMD_SPACE_NONE UINT32_MAX

struct sgxv_cmd_buffer {
   struct vk_command_buffer vk;
   struct util_dynarray cmds; /* struct sgxv_cmd */
   struct util_dynarray keep; /* void *: the host commands' arguments */
   /* struct sgxws_bo: the command buffer's memory the GPU reads (cmd_space: the vertices of the clears
    * drawn, sgxv_meta.c, and the draws' fetched values), kept across resets; the one in use (clear_bo,
    * an index, SGXV_CMD_SPACE_NONE before the first) and its bytes used */
   struct util_dynarray clear_bos;
   uint32_t clear_bo, clear_used;
   /* host memory for what a draw keeps beside its command (cmd_host): chunks (void *) of
    * SGXV_CMD_HOST_CHUNK_BYTES kept across resets, the one in use (an index, SGXV_CMD_SPACE_NONE before
    * the first) and its bytes used */
   struct util_dynarray host_chunks;
   uint32_t host_chunk, host_used;
   /* the last draw's fetched values (sgxv_cmd_draw.values, values_n words) and their address: a draw with
    * the same ones reads them there (0: none yet) */
   uint32_t last_values[SGXV_FETCHED_VALUES_MAX];
   uint32_t last_values_n, last_values_va;
   const uint32_t *last_values_host; /* (their host copy, the draw's sgxv_cmd_draw.values) */
   /* the render's views (VkRenderingInfo.viewMask, a secondary's inherited one; 0 none), and the view the
    * draw being recorded is for (its key's SGXV_VIEW_INDEX_K, its sgxv_cmd_draw.view) */
   uint32_t view_mask;
   uint8_t view, draw_view;
   /* recording state */
   struct sgxv_pipeline *pipeline;
   struct {
      const struct sgxv_buffer *buffer;
      VkDeviceSize offset;
   } vbs[SGXV_VERTEX_BINDINGS_MAX];
   struct {
      const struct sgxv_buffer *buffer;
      VkDeviceSize offset, size; /* (size: VK_KHR_maintenance5's bound, VK_WHOLE_SIZE the buffer's rest) */
      VkIndexType type;
   } ib;
   struct sgxv_bound_set sets[SGXV_SETS_MAX];
   /* the compute bind point's */
   struct sgxv_pipeline *compute;
   struct sgxv_bound_set compute_sets[SGXV_SETS_MAX];
   uint32_t push[SGXV_PUSH_DWORDS_MAX];
   /* the render's attachments: the color's format (NULL none) */
   bool rendering;
   /* a draw of the render wrote memory from its pixels: the draws after it are translucent, since a
    * later opaque pixel that passes its tests takes a pending translucent one's place before its pixel
    * task runs (sgxv_cmd.c draw_fs) */
   bool render_stores;
   /* Of a render to layers. A program has no layer to choose (no geometry stage), so draws go to the first
    * and only clears reach the others, each a render of its own at the render's end. */
   uint32_t layers;
   struct sgxv_cmd_begin_rendering layer_begin; /* the first's */
   struct util_dynarray layer_clears;           /* struct layer_clear */
   /* the resolves the render's end records, a color attachment's each (from: NULL none), unless the
    * render went to its image itself */
   struct {
      struct sgxv_attachment from, to;
      VkRect2D area;
   } resolve[SGXV_COLOR_ATTACHMENTS_MAX];
   /* the depth/stencil resolve the render's end records (to.img NULL: none): each aspect's mode
    * (VK_RESOLVE_MODE_NONE: that aspect not resolved), done by the CPU (sgxv_transfer.c) */
   struct {
      struct sgxv_attachment from, to;
      VkRect2D area;
      VkResolveModeFlagBits depth, stencil;
   } zs_resolve;
   const struct sgxv_format *color;
   /* every color attachment's format (NULL none; colors[0] is color), and their count */
   const struct sgxv_format *colors[SGXV_COLOR_ATTACHMENTS_MAX];
   uint8_t n_colors;
   bool has_depth, has_stencil;
   VkFormat depth_format; /* the depth attachment's (its polygon-offset unit: sgxv_cmd.c depth_bias) */
};
VK_DEFINE_HANDLE_CASTS(sgxv_cmd_buffer, vk.base, VkCommandBuffer,
                       VK_OBJECT_TYPE_COMMAND_BUFFER)

extern const struct vk_command_buffer_ops sgxv_cmd_buffer_ops;

/* record a CPU command: run(q, args) at its place in the replay, once the renders before it are done.
 * The args are copied, with extra bytes of room after them; the copy, or NULL (the buffer fails) */
void *sgxv_cmd_keep(struct sgxv_cmd_buffer *cmd, size_t bytes);
void *sgxv_cmd_host(struct sgxv_cmd_buffer *cmd, void (*run)(struct sgxv_queue *q, const void *args),
                    const void *args, size_t bytes, size_t extra);
struct sgxv_cmd *sgxv_cmd_add(struct sgxv_cmd_buffer *cmd, enum sgxv_cmd_type type);
/* a command the driver doesn't run: the buffer fails, the reason logged */
void sgxv_cmd_refuse(struct sgxv_cmd_buffer *cmd, const char *what);
/* a depth/stencil resolve at the render's end (SGXV_DEPTH_RESOLVE_MODES), by the CPU */
void sgxv_cmd_zs_resolve(struct sgxv_cmd_buffer *cmd, const struct sgxv_attachment *from,
                         const struct sgxv_attachment *to, const VkRect2D *area, uint32_t layers,
                         VkResolveModeFlagBits depth, VkResolveModeFlagBits stencil);
/* wait for the renders in flight */
VkResult sgxv_cpu_wait(struct sgxv_queue *q);

/* whether the CPU reads any of the draw's buffers (its parameters, indices or vertices) */
bool sgxv_draw_cpu_reads(const struct sgxv_cmd_draw *dr);
/* a recorded draw into the render of fb_w x fb_h being replayed, vis its sgxws_state.vis
 * (sgxv_draw.c) */
VkResult sgxv_draw_replay(struct sgxv_queue *q, const struct sgxv_cmd_draw *dr, uint32_t fb_w,
                          uint32_t fb_h, uint32_t vis);

/* every channel of ISPB's color mask */
#define SGXV_ISPB_COLOR_MASK_ALL 0xfu

/* a render of the driver's own, of w x h pixels and no attachments, with one draw (NULL: none) */
VkResult sgxv_side_render(struct sgxv_queue *q, uint32_t w, uint32_t h, const struct sgxv_cmd_draw *dr);
VkResult sgxv_dispatch_replay(struct sgxv_queue *q, const struct sgxv_cmd_dispatch *d);
/* the programs' stores kicked so far on their way to memory, where the CPU reads them */
VkResult sgxv_stores_flush(struct sgxv_queue *q);

/* replay one command buffer into the queue's render context (sgxv_cmd.c) */
VkResult sgxv_cmd_buffer_replay(struct sgxv_queue *q,
                                struct sgxv_cmd_buffer *cmd);

/* the queue's TA/3D structures for a w x h target */
struct sgxws_rt *sgxv_queue_rt(struct sgxv_queue *q, uint32_t w, uint32_t h, uint32_t samples);

/* ---- queries and events (sgxv_query.c) ---- */

struct sgxv_query {
   uint64_t samples;
   uint32_t pending; /* the parts of it not added up yet (struct sgxv_query_part) */
   bool ended;       /* its end replayed: with nothing pending its result is there */
};
struct sgxv_query_part {
   struct sgxv_query *query;
   uint32_t seq, reg; /* the render's kick, and its visibility register */
};
struct sgxv_query_pool {
   struct vk_query_pool vk;
   struct sgxv_query *queries;
};
VK_DEFINE_NONDISP_HANDLE_CASTS(sgxv_query_pool, vk.base, VkQueryPool, VK_OBJECT_TYPE_QUERY_POOL)

/* the replay's: a query begun or ended, a render begun (the query counting goes on in it), and the
 * counts of the renders done since added up */
VkResult sgxv_query_begin(struct sgxv_queue *q, struct sgxv_query *query);
void sgxv_query_end(struct sgxv_queue *q, struct sgxv_query *query);
VkResult sgxv_query_render(struct sgxv_queue *q);
void sgxv_query_harvest(struct sgxv_queue *q);

/* ---- NIR helpers (sgxv_nir.c) ---- */

struct nir_shader;
struct nir_builder;
struct nir_def;
/* (the integer functions SPIR-V has and GLSL ES 3.0 has not) */
const struct nir_shader_compiler_options *sgxv_nir_options(void);
void sgxv_lower_integers(struct nir_shader *nir);
/* 8- and 16-bit values of buffers and push constants on 32 bits (sgxv_narrow.c): false where a narrow
 * value is left that it doesn't take */
bool sgxv_lower_narrow(struct nir_shader *nir);
/* 16-bit inputs and outputs as 32-bit ones (sgxv_narrow.c), while they are variables */
void sgxv_widen_io(struct nir_shader *nir);
/* the program's color (its one store of a vec4) as the attachment takes it: in the order of its
 * bytes, or (sgxv_color_packs) blended with the tile's and packed as its word. bl: the epilogue's
 * blend, which the program does in the second case, with its constants, and a discarded pixel's word
 * the tile's when keeps_tile (sgxv_key.keeps_tile). Whether it is a word */
bool sgxv_lower_color(struct nir_shader *nir, const struct sgxv_format *fmt,
                      const struct sgx2_blend *bl, const float constants[SGXV_VEC4_COMPS],
                      bool keeps_tile);
/* the program's color as plane `plane` of a PLANES color has it: that plane's channels first, for
 * sgxv_lower_color with the plane's format */
void sgxv_select_plane(struct nir_shader *nir, const struct sgxv_format *fmt, unsigned plane);
/* whether the program packs a color of the format: other than four unorm bytes */
static inline bool
sgxv_program_packs(const struct sgxv_format *fmt)
{
   return fmt->color == SGXV_COLOR_KIND_WORD || fmt->color == SGXV_COLOR_KIND_PLANES || fmt->srgb;
}

/* Dual-source blending: the factors of the second color (location 0, index 1), past the epilogue's
 * (enum sgx2_blend_factor), which has no second color. A blend that reads one is the program's
 * (sgxv_lower_color), on any format. */
#define SGXV_BLEND_FACTOR_SRC1_COLOR           (SGX2_BLEND_FACTOR_MAX + 0u)
#define SGXV_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR (SGX2_BLEND_FACTOR_MAX + 1u)
#define SGXV_BLEND_FACTOR_SRC1_ALPHA           (SGX2_BLEND_FACTOR_MAX + 2u)
#define SGXV_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA (SGX2_BLEND_FACTOR_MAX + 3u)
/* the color attachments that may read the second color (maxFragmentDualSrcAttachments) */
#define SGXV_DUAL_SRC_ATTACHMENTS_MAX 1u

static inline bool
sgxv_blend_reads_src1(const struct sgx2_blend *b)
{
   return b->enable && !b->logicop &&
          (b->rgb_src >= SGXV_BLEND_FACTOR_SRC1_COLOR || b->rgb_dst >= SGXV_BLEND_FACTOR_SRC1_COLOR ||
           b->alpha_src >= SGXV_BLEND_FACTOR_SRC1_COLOR || b->alpha_dst >= SGXV_BLEND_FACTOR_SRC1_COLOR);
}

/* whether the program packs the color of a draw of the format with the blend: a format the program
 * packs, or a blend the epilogue doesn't do (one that reads the second color) */
static inline bool
sgxv_color_packs(const struct sgxv_format *fmt, const struct sgx2_blend *b)
{
   return sgxv_program_packs(fmt) || sgxv_blend_reads_src1(b);
}

/* the image's whole size padded to tiles */
static inline uint32_t
sgxv_align_tile(uint32_t px)
{
   return (px + SGXV_IMAGE_TILE_PX - 1) / SGXV_IMAGE_TILE_PX *
          SGXV_IMAGE_TILE_PX;
}

#endif
