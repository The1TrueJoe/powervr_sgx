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
#include "vk_queue.h"
#include "vk_sync.h"

#include "wsi_common.h"

#include "sgx_compiler.h"
#include "sgx_core.h"
#include "sgxws.h"

#include "sgxv_entrypoints.h"

struct sgx_shader;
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
#define SGXV_VEC4_COMPS 4u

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

/* what a VkFormat is to this driver: a color attachment's PBE format, the
 * vertex fetch's dwords, a depth attachment, a sampled texture */
struct sgxv_format {
   bool color;          /* a color attachment the PBE stores */
   bool depth;          /* a depth attachment (kept as the ZLS's float32) */
   bool sampled;        /* sampled by the texture unit (sgx544_tex_format) */
   bool srgb;           /* sampled: its texels decoded from sRGB in the shader */
   uint8_t pbe_format;  /* sgxws_target.pbe_format */
   uint8_t t1_format;   /* sgxws_target.t1_format */
   uint8_t vertex_f32s; /* 1-4: a vertex attribute of this many 32-bit words (F32,
                           or integers, fetched as they are); 0 none */
   uint8_t cpp;         /* bytes a texel */
};
const struct sgxv_format *sgxv_format(VkFormat f);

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
   uint32_t w, h;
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
      uint32_t stamp; /* SGXV_DEBUG=stamp: the last clear's stamp */
      uint32_t clears; /* the clears replayed (the stamp's count) */
   } ft;
};

/* gl_VertexIndex's values for the vertex DMA: index k holds k as a float (the
 * programs' integers are floats), one dword each, for the VDM's 16-bit indices
 * plus a draw's first vertex */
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
 *  - ROWS: linear rows of stride_px texels, top row first, padded to whole
 *    tiles both ways (what the PBE writes); rendered to, copied, and sampled
 *    where it lies (T1's strided layout);
 *  - TWIDDLED: the sampler's twiddled mip chain (sgx_tex544.h), for an image
 *    that is only sampled and copied to (a copy into it twiddles, as the GL
 *    driver's texture upload does);
 *  - ZLS: a depth attachment, the ZLS buffer the render stores and loads its
 *    depth in (sgxws_target.zls_va: a float32 a pixel of the tile-padded size,
 *    then a stencil byte each) */
enum sgxv_image_layout {
   SGXV_IMAGE_LAYOUT_ROWS,
   SGXV_IMAGE_LAYOUT_TWIDDLED,
   SGXV_IMAGE_LAYOUT_ZLS,
};

#define SGXV_IMAGE_TILE_PX     32u
#define SGXV_IMAGE_ALIGN_BYTES 4096u
/* one memory type and heap */
#define SGXV_MEMORY_TYPE_BITS 0x1u
/* the levels a sampled image may have: a 4096-texel side's */
#define SGXV_MIP_LEVELS_MAX 13u
/* sgxws_target.t1_layout: strided rows (TEX.md section 11) */
#define SGXV_T1_LAYOUT_VAL_STRIDED 6u
/* sgxws_clear's byte mask: every byte of the color, or none */
#define SGXV_CLEAR_WMASK_ALL  0xfu
#define SGXV_CLEAR_WMASK_NONE 0x0u
/* the ZLS buffer's bytes a pixel: a float32 depth and a stencil byte */
#define SGXV_ZLS_PIXEL_BYTES 5u
struct sgxv_image {
   struct vk_image vk;
   struct sgxv_device_memory *mem;
   VkDeviceSize offset;
   enum sgxv_image_layout layout;
   uint32_t stride_px, rows; /* ROWS */
   VkDeviceSize size;
   /* a presentable image (a swapchain's, VK_KHR_display's): its memory is
    * the contiguous kind a display without an IOMMU scans out */
   bool scanout;
   /* a sampled-only sRGB 8888 image whose texels are kept decoded, four half
    * floats each (the shared code's srgb_half, as the GL driver's SGX_ES3
    * textures): the copies into it decode, the sampler filters linear values and
    * the program has no decode (SGXV_DEBUG=nosrgbhalf: the bytes as they are) */
   bool srgb_half;
};
VK_DEFINE_NONDISP_HANDLE_CASTS(sgxv_image, vk.base, VkImage,
                               VK_OBJECT_TYPE_IMAGE)

struct sgxv_image_view {
   struct vk_image_view vk;
};
VK_DEFINE_NONDISP_HANDLE_CASTS(sgxv_image_view, vk.base, VkImageView,
                               VK_OBJECT_TYPE_IMAGE_VIEW)

/* a swapchain's image index as the driver's image, or NULL (sgxv_wsi.c) */
const struct sgxv_image *sgxv_chain_image(struct vk_device *dev, VkSwapchainKHR chain,
                                          uint32_t index);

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

/* a TWIDDLED image's level: its byte offset in the image and its size (the
 * shared texture code's chain, sgxv_image.c) */
VkDeviceSize sgxv_image_level_offset(const struct sgxv_image *img,
                                     uint32_t level);
/* the texture words (T0-T3) a sample of the view through the sampler takes;
 * false with *why set when the texture unit has no words for it */
struct sgxv_sampler;
bool sgxv_view_tex_words(const struct sgxv_image_view *view,
                         const struct sgxv_sampler *sampler, uint32_t t[4],
                         const char **why);
/* copy a buffer's rows into an image's level, or back: the CPU's, at its place
 * in the replay (a TWIDDLED level twiddled or untwiddled on the way) */
void sgxv_image_copy_rows(const struct sgxv_image *img, uint32_t level,
                          const VkOffset3D *at, const VkExtent3D *size,
                          uint8_t *rows, uint32_t row_bytes, bool to_image);

/* ---- presentation (sgxv_wsi.c) ---- */

/* Mesa's common WSI on the physical device: VK_KHR_swapchain on the Wayland,
 * display and headless surfaces */
VkResult sgxv_wsi_init(struct sgxv_physical_device *pdev);
void sgxv_wsi_finish(struct sgxv_physical_device *pdev);
/* the display device's KMS node for VK_KHR_display: the first primary node
 * with a connected connector that is not the GPU's own; -1 when none */
int sgxv_wsi_open_display(const struct vk_instance *instance);

/* ---- samplers and descriptors (sgxv_descriptor.c) ---- */

/* a sampler, as the texture words take it (sgx544_tex_state: gallium's enums) */
struct sgxv_sampler {
   struct vk_object_base base;
   uint8_t wrap_s, wrap_t;
   uint8_t min_linear, mag_linear, mip_filter;
   /* what it asks that the texture unit has no word for (a border color, a
    * compare, anisotropy): NULL none */
   const char *unsupported;
};
VK_DEFINE_NONDISP_HANDLE_CASTS(sgxv_sampler, base, VkSampler,
                               VK_OBJECT_TYPE_SAMPLER)

/* what a pipeline's descriptors may number, both stages together */
#define SGXV_SETS_MAX            4u
#define SGXV_UBOS_MAX            12u /* uniform buffers: Vulkan's floor */
#define SGXV_BINDING_NUMBER_MAX  65536u /* the highest descriptor binding number, one past */
#define SGXV_TEX_UNITS_MAX       8u  /* combined image samplers */
#define SGXV_DYNAMIC_BUFFERS_MAX 8u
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
};

struct sgxv_binding_layout {
   VkDescriptorType type;
   uint32_t count;
   uint32_t desc; /* its first descriptor in the set */
   uint32_t ubo;  /* its first uniform buffer among the set's */
   uint32_t tex;  /* its first texture unit among the set's */
   uint32_t dyn;  /* its first dynamic buffer among the set's */
   const struct sgxv_sampler **immutable; /* count of them, or NULL */
};

struct sgxv_descriptor_set_layout {
   struct vk_descriptor_set_layout vk;
   uint32_t n_bindings; /* one past the highest binding number */
   uint32_t n_descs, n_ubos, n_texs, n_dyn;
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

/* where a pipeline layout's set puts its uniform buffers and texture units
 * among the pipeline's (the programs number them all together) */
struct sgxv_layout_bases {
   uint32_t ubo[SGXV_SETS_MAX], tex[SGXV_SETS_MAX], dyn[SGXV_SETS_MAX];
   uint32_t n_ubos, n_texs, n_dyn;
};
/* false when the layout has more than the driver takes */
bool sgxv_layout_bases(const struct vk_pipeline_layout *layout,
                       struct sgxv_layout_bases *b, const char **why);

/* ---- pipelines (sgxv_pipeline.c) ---- */

/* the vertex streams a pipeline's draws take: a DMA each, and one more for an attribute's
 * defaults (the SGX544's, sgx_frame544_rec.c s544_fetch_streams) */
struct sgxv_pipeline;
unsigned sgxv_pipeline_streams(const struct sgxv_pipeline *p);

/* one vertex attribute a pipeline fetches */
struct sgxv_vertex_attr {
   uint8_t binding, dwords, reg;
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
#define SGXV_VALUES_MAX  (SGXV_PUSH_DWORDS_MAX + SGXV_UBOS_MAX)
#define SGXV_TEX_WORDS   4u /* T0-T3 */
struct sgxv_key {
   uint32_t values[SGXV_VALUES_MAX];
   /* fragment: each texture unit's words, and the units whose texels are
    * blue first (the compiler's tex_bgra), sRGB (decoded in the shader) or
    * half floats (an sRGB image kept decoded, sgxv_image srgb_half: read as F32,
    * the compiler's tex_float) */
   uint32_t tex[SGXV_TEX_UNITS_MAX][SGXV_TEX_WORDS];
   uint32_t bgra, srgb, tex_float;
   /* fragment: the blend epilogue (the compiler's; disabled: none) */
   struct sgx2_blend blend;
};

struct sgxv_variant {
   struct sgxv_key key;
   struct sgxws_prog prog;
};

struct sgxv_stage {
   struct nir_shader *nir;      /* lowered for the compiler, cloned for each variant */
   struct util_dynarray variants; /* struct sgxv_variant *, kept for the pipeline's life */
};

struct sgxv_pipeline {
   struct vk_object_base base;
   void *mem; /* ralloc: the stages' NIR and the varyings' layout */
   simple_mtx_t lock; /* the variants */
   struct sgxv_stage vs, fs;
   struct sgx_varyings *vary;
   struct sgxv_layout_bases bases;
   uint32_t push_dwords; /* of the layout's push constants */
   uint32_t ubos;        /* the uniform buffers the programs read (a bit each) */
   uint32_t tex_units;   /* the units the pixel program samples (a bit each) */
   uint32_t prim; /* SGXWS_* */
   struct sgxv_vertex_attr attrs[SGXV_VERTEX_ATTRS_MAX];
   unsigned n_attrs;
   uint32_t binding_stride[SGXV_VERTEX_BINDINGS_MAX];
   /* gl_VertexIndex: the attribute register its DMA fills, -1 none */
   int vertex_id_reg;
   /* the static state; the dynamic state is the command buffer's */
   struct vk_dynamic_graphics_state dynamic;
   uint32_t color_mask; /* sgxws_state.color_mask */
   bool front_ccw;
   uint32_t cull; /* sgxws_state.cull */
};
VK_DEFINE_NONDISP_HANDLE_CASTS(sgxv_pipeline, base, VkPipeline,
                               VK_OBJECT_TYPE_PIPELINE)

/* the stage's program for the key, made the first time it is asked for;
 * NULL with the reason logged when it can't be */
const struct sgxws_prog *sgxv_pipeline_variant(struct sgxv_device *dev,
                                               struct sgxv_pipeline *p,
                                               bool vertex,
                                               const struct sgxv_key *key);

/* ---- command buffers (sgxv_cmd.c) ---- */

enum sgxv_cmd_type {
   SGXV_CMD_BEGIN_RENDERING,
   SGXV_CMD_DRAW,
   SGXV_CMD_END_RENDERING,
   SGXV_CMD_COPY_IMAGE_TO_BUFFER,
   SGXV_CMD_COPY_BUFFER_TO_IMAGE,
   SGXV_CMD_COPY_BUFFER,
   SGXV_CMD_FILL_BUFFER,
};

struct sgxv_cmd_begin_rendering {
   struct sgxv_image *color;
   bool clear;
   float clear_rgba[4];
   /* the depth attachment, NULL none: cleared, loaded, stored */
   struct sgxv_image *depth;
   bool depth_clear, depth_load, depth_store;
   float clear_depth;
   VkRect2D area;
};

/* the fetches a draw may have: the attributes, and gl_VertexIndex's */
#define SGXV_FETCHES_MAX (SGXV_VERTEX_ATTRS_MAX + 1u)

/* a draw with everything it reads resolved: its programs, the vertex fetches'
 * and the indices' addresses, the texture words of the pixel task's samples */
struct sgxv_cmd_draw {
   const struct sgxws_prog *vs, *fs;
   uint32_t prim;
   uint32_t vertex_count;
   uint32_t idx_va, n_indices; /* 16-bit indices in memory; n_indices 0: none */
   const uint16_t *indices;    /* or the draw's own (an instanced draw's, sgxv_cmd.c) */
   struct sgxws_fetch fetch[SGXV_FETCHES_MAX];
   unsigned n_fetch;
   uint32_t tex[SGXWS_544_SAMPLES_MAX][SGXV_TEX_WORDS];
   struct sgxws_state state;
};

struct sgxv_cmd_copy {
   void *dst;
   const void *src;
   uint32_t rows, row_bytes, src_pitch, dst_pitch;
};

/* a copy between a buffer's rows and an image's level */
struct sgxv_cmd_image_copy {
   const struct sgxv_image *img;
   uint32_t level;
   VkOffset3D at;
   VkExtent3D size;
   uint8_t *rows;
   uint32_t row_bytes;
};

struct sgxv_cmd_fill {
   uint32_t *dst;
   uint32_t dwords, value;
};

struct sgxv_cmd {
   enum sgxv_cmd_type type;
   union {
      struct sgxv_cmd_begin_rendering begin;
      struct sgxv_cmd_draw draw;
      struct sgxv_cmd_copy copy;
      struct sgxv_cmd_image_copy image_copy;
      struct sgxv_cmd_fill fill;
   };
};

struct sgxv_cmd_buffer {
   struct vk_command_buffer vk;
   struct util_dynarray cmds; /* struct sgxv_cmd */
   struct util_dynarray keep; /* void *: vkCmdUpdateBuffer's bytes */
   /* struct sgxws_bo: the vertices of the clears drawn (sgxv_meta.c), the last one's bytes used */
   struct util_dynarray clear_bos;
   uint32_t clear_used;
   /* recording state */
   struct sgxv_pipeline *pipeline;
   struct {
      const struct sgxv_buffer *buffer;
      VkDeviceSize offset;
   } vbs[SGXV_VERTEX_BINDINGS_MAX];
   struct {
      const struct sgxv_buffer *buffer;
      VkDeviceSize offset;
      VkIndexType type;
   } ib;
   struct {
      const struct sgxv_descriptor_set *set;
      uint32_t dyn[SGXV_DYNAMIC_BUFFERS_MAX];
   } sets[SGXV_SETS_MAX];
   uint32_t push[SGXV_PUSH_DWORDS_MAX];
   bool rendering;
   bool has_depth;
   uint32_t fb_w, fb_h;
};
VK_DEFINE_HANDLE_CASTS(sgxv_cmd_buffer, vk.base, VkCommandBuffer,
                       VK_OBJECT_TYPE_COMMAND_BUFFER)

extern const struct vk_command_buffer_ops sgxv_cmd_buffer_ops;

/* replay one command buffer into the queue's render context (sgxv_cmd.c) */
VkResult sgxv_cmd_buffer_replay(struct sgxv_queue *q,
                                struct sgxv_cmd_buffer *cmd);

/* the queue's TA/3D structures for a w x h target */
struct sgxws_rt *sgxv_queue_rt(struct sgxv_queue *q, uint32_t w, uint32_t h);

/* the image's whole size padded to tiles */
static inline uint32_t
sgxv_align_tile(uint32_t px)
{
   return (px + SGXV_IMAGE_TILE_PX - 1) / SGXV_IMAGE_TILE_PX *
          SGXV_IMAGE_TILE_PX;
}

#endif
