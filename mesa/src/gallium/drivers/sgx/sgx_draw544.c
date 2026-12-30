/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * Draws on a USSE2 core (the SGX544): the vertex and fragment programs
 * are the compiler's USSE2 output (compile_shader), run by the TA and the
 * 3D on the GPU (sgx_frame544_rec.c). By default F32 attributes are DMAed from
 * the vertex buffers' device copies and 16-bit index buffers read in place;
 * SGX_DEBUG=novfetch gathers each vertex's attributes, a vec4 each in the
 * vertex shader's input order, from the buffers in CPU memory instead.
 * Triangle, line and point lists (the TA draws all three, sgx544-a31.md "Points and lines");
 * triangle strips and fans, line strips and loops become one list's indices here, on the CPU
 * (sgx_prim.c), and a draw past the index limit is split into pieces of whole primitives
 * (sgx_prim_split). An indexed point list is read through its index list as the others are: the
 * SGX545's dropped entries don't show on the SGX544 (sgx544-a31.md "Points and lines").
 */

#include "compiler/nir/nir.h"
#include "util/format/u_format.h"
#include "util/os_time.h"
#include "util/u_debug.h"
#include "util/u_dump.h"
#include "util/u_math.h"
#include "util/u_prim.h"
#include "util/u_simple_shaders.h"

#include "sgx_context.h"
#include "sgx_fprint.h"
#include "sgx_prim.h"
#include "sgx_program.h"
#include "sgx_resource.h"
#include "sgx_screen.h"
#include "sgx_tex544.h"
#include "sgx_texture.h"

#define VEC4_DWORDS 4u
/* the default vertex DMA: what it reads where it is: F32 components from 4-byte aligned
 * bytes, a stride the PDS's 16-bit multiply takes */
#define VFETCH_F32_BYTES    4u
#define VFETCH_ALIGN_BYTES  4u
#define CAPTURE_ALIGN       0x1000u /* a transform feedback buffer's device memory */
#define VFETCH_STRIDE_MAX   0xffffu
#define VFETCH_INDEX_BYTES  2u
#define VFETCH_BITS_PER_BYTE 8u
/* SGX_SPLIT_VFETCH=0: a draw past the index limit gathers every vertex on the CPU (draw_split), as
 * before, not a plain list's pieces drawn as ranges of their own with the vertex DMA */
DEBUG_GET_ONCE_BOOL_OPTION(sgx_split_vfetch, "SGX_SPLIT_VFETCH", true)
/* the vertices of a line and of a triangle in a flat draw's list (draw_flat) */
#define SGX544_FLAT_LINE_VERTS     2u
#define SGX544_FLAT_TRIANGLE_VERTS 3u

static const void *
buffer_data(const struct pipe_vertex_buffer *vb)
{
   if (vb->is_user_buffer)
      return vb->buffer.user;
   return vb->buffer.resource ? sgx_resource(vb->buffer.resource)->data : NULL;
}

/* the attribute whose values the vertex program's attribute k has: itself, or for a copy that the flat
 * outputs read (sgx_program.c copy_flat_inputs), the one it is a copy of */
static unsigned
attr_source(const struct sgx_pipe_shader *vs, unsigned k)
{
   return k < ARRAY_SIZE(vs->flat_copy) && vs->flat_copy[k] ? vs->flat_copy[k] - 1u : k;
}

/* whether attribute k is one the driver added: gl_VertexID, the vertex's index with the base vertex,
 * or gl_InstanceID, which has the base instance left out; its value in *id */
static bool
id_attr(const struct sgx_context *ctx, unsigned k, unsigned v, unsigned *id)
{
   if (ctx->vs->vertex_id_slot == k + 1)
      *id = v;
   else if (ctx->vs->instance_id_slot544 == k + 1)
      *id = ctx->instance;
   else
      return false;
   return true;
}

/* attribute k of vertex v, from vertex element el, as a vec4 (0, 0, 0, 1 for a missing element); an instanced element's
 * value is the draw's instance's (ctx->instance from ctx->base_instance on), whatever the vertex */
static void
fetch(const struct sgx_context *ctx, unsigned k, unsigned el, unsigned v, float out[VEC4_DWORDS])
{
   const struct pipe_vertex_element *ve;
   const uint8_t *base;
   unsigned id;

   out[0] = out[1] = out[2] = 0.0f;
   out[3] = 1.0f;
   if (id_attr(ctx, k, v, &id)) {
      out[0] = ctx->vs->vertex_id_int ? uif(id) : (float)id;
      return;
   }
   if (!ctx->velems || el >= ctx->velems->num_elements)
      return;
   ve = &ctx->velems->elements[el];
   if (ve->vertex_buffer_index >= ctx->num_vertex_buffers)
      return;
   base = buffer_data(&ctx->vertex_buffers[ve->vertex_buffer_index]);
   if (!base)
      return;
   base += ctx->vertex_buffers[ve->vertex_buffer_index].buffer_offset + ve->src_offset +
           (ve->instance_divisor
               ? (size_t)(ctx->base_instance + ctx->instance / ve->instance_divisor) *
                    ve->src_stride
               : (size_t)v * ve->src_stride);
   util_format_unpack_rgba(ve->src_format, out, base, 1);
}

/* the bound vertex program's attribute k of vertex v */
static void
fetch_attr(const struct sgx_context *ctx, unsigned k, unsigned v, float out[VEC4_DWORDS])
{
   const unsigned from = attr_source(ctx->vs, k);

   fetch(ctx, from, from, v, out);
}

/* the default vfetch: attribute k from vertex base on, as a DMA from where its buffer's bytes
 * are (its buffer and the bytes from vertex base to vertex last: *res, *off, *bytes); false
 * for what the CPU gathers (a client array, a format the vertex program doesn't read as is,
 * an instanced or missing attribute) */
static bool
vfetch_attr(const struct sgx_context *ctx, unsigned k, unsigned base, unsigned last,
            struct sgxws_fetch *f, struct sgx_resource **res, uint32_t *off, uint32_t *bytes)
{
   const struct pipe_vertex_element *ve;
   const struct pipe_vertex_buffer *vb;
   const struct util_format_description *desc;
   const unsigned from = attr_source(ctx->vs, k);
   uint64_t start, end;
   unsigned id;

   if (id_attr(ctx, from, base, &id))
      return false;
   if (!ctx->velems || from >= ctx->velems->num_elements)
      return false;
   ve = &ctx->velems->elements[from];
   if (ve->vertex_buffer_index >= ctx->num_vertex_buffers || ve->instance_divisor)
      return false;
   vb = &ctx->vertex_buffers[ve->vertex_buffer_index];
   desc = util_format_description(ve->src_format);
   if (vb->is_user_buffer || !vb->buffer.resource || !desc ||
       desc->layout != UTIL_FORMAT_LAYOUT_PLAIN ||
       util_format_get_first_non_void_channel(ve->src_format) < 0 ||
       !util_format_is_float(ve->src_format) ||
       desc->block.bits != desc->nr_channels * VFETCH_F32_BYTES * VFETCH_BITS_PER_BYTE ||
       desc->nr_channels > VEC4_DWORDS || ve->src_stride > VFETCH_STRIDE_MAX ||
       ve->src_stride % VFETCH_ALIGN_BYTES)
      return false;
   for (unsigned c = 0; c < desc->nr_channels; c++)
      if (desc->swizzle[c] != PIPE_SWIZZLE_X + c)
         return false;
   *res = sgx_resource(vb->buffer.resource);
   start = (uint64_t)vb->buffer_offset + ve->src_offset + (uint64_t)base * ve->src_stride;
   end = start + (uint64_t)(last - base) * ve->src_stride + desc->nr_channels * VFETCH_F32_BYTES;
   if (start % VFETCH_ALIGN_BYTES || end > (*res)->base.width0 || !(*res)->data)
      return false;
   *off = (uint32_t)start;
   *bytes = (uint32_t)(end - start);
   *f = (struct sgxws_fetch){
      .stride = ve->src_stride, .dwords = desc->nr_channels, .reg = VEC4_DWORDS * k,
      .defaults = desc->nr_channels < VEC4_DWORDS,
   };
   return true;
}

static unsigned
index_at(const struct pipe_draw_info *info, const void *idx, unsigned i)
{
   switch (info->index_size) {
   case 1:
      return ((const uint8_t *)idx)[i];
   case 2:
      return ((const uint16_t *)idx)[i];
   default:
      return ((const uint32_t *)idx)[i];
   }
}

/* The smallest and largest index of a draw (the bias added), from idx (its first index). A
 * buffer's are kept for the next draw of the same range (sgx_resource.index_bounds) while the
 * buffer is not written: a static mesh's indices were all read again every draw before. A buffer
 * mapped for writes, or user indices, are read each time. Contexts that share the buffer may draw
 * from it at once, so the kept entry is copied in and out under the screen's lock; and the write
 * count is the one from before the indices were read, so that a write in between makes the entry
 * stale, not current. SGX_DEBUG=noindexbounds reads them every draw */
static void
index_bounds(struct sgx_context *ctx, const struct pipe_draw_info *info,
             const struct pipe_draw_start_count_bias *dr, const void *idx, unsigned *lo_out, unsigned *hi_out)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   struct sgx_resource *res = info->has_user_indices ? NULL : sgx_resource(info->index.resource);
   const bool keep = res && !res->write_maps && !(sgx_drv_debug2 & SGX_DEBUG2_NO_INDEX_BOUNDS);
   const uint32_t gen = keep ? res->gen : 0;
   struct sgx_index_bounds c = {0};
   unsigned lo = ~0u, hi = 0;

   if (keep) {
      simple_mtx_lock(&screen->lock);
      c = res->index_bounds;
      simple_mtx_unlock(&screen->lock);
   }
   if (c.valid && c.gen == gen && c.start == dr->start && c.count == dr->count &&
       c.bias == dr->index_bias && c.index_size == info->index_size) {
      *lo_out = c.lo;
      *hi_out = c.hi;
      return;
   }
   for (unsigned i = 0; i < dr->count; i++) {
      unsigned x = index_at(info, idx, i) + dr->index_bias;

      lo = MIN2(lo, x);
      hi = MAX2(hi, x);
   }
   if (keep) {
      simple_mtx_lock(&screen->lock);
      res->index_bounds = (struct sgx_index_bounds){
         .gen = gen, .start = dr->start, .count = dr->count, .bias = dr->index_bias,
         .index_size = info->index_size, .lo = lo, .hi = hi, .valid = true,
      };
      simple_mtx_unlock(&screen->lock);
   }
   *lo_out = lo;
   *hi_out = hi;
}

/* A linear 2D surface the SGX544 can sample where it lies, and its row pitch in texels: a render
 * target in the texture heap (sgx_resource_target writes rows, pitch align(w, 8)), or a
 * shared/imported buffer outside it (rows stride / 4 texels apart, sgx_resource_from_handle).
 * level: the one level the view reads (SGX544_VIEW_LEVELS for more than one); a mipmapped
 * target's level is rows too, at sgx_tex_offset (sgx544_level_rows), with SGX_RT_LEVEL_INPLACE.
 * 0 for anything else. */
static unsigned
linear_rt_pitch(const struct sgx_draw_knobs *k, const struct pipe_resource *p,
                const struct sgx_resource *res, unsigned level)
{
   if (!sgx544_tex_is_2d(p->target) || p->array_size != 1 || p->nr_samples > 1 ||
       level > p->last_level || (p->last_level && (!k->rt_level_inplace || !sgx544_level_rows(p))) ||
       res->plane_format || (!res->texture && !res->bo.va) || !p->width0 || !p->height0)
      return 0;
   if (res->texture) {
      const unsigned w = u_minify(p->width0, level), h = u_minify(p->height0, level);

      return (p->bind & PIPE_BIND_RENDER_TARGET) && !sgx_tex_twiddled(p, w, h)
                ? sgx_tex_target_pitch(p, w, h)
                : 0;
   }
   return level ? 0 : res->pitch;
}

/* the one level a view reads, or SGX544_VIEW_LEVELS */
static unsigned
view_level(const struct pipe_sampler_view *view)
{
   return view->u.tex.first_level == view->u.tex.last_level ? view->u.tex.first_level
                                                            : SGX544_VIEW_LEVELS;
}

bool
sgx544_level_rows(const struct pipe_resource *p)
{
   /* (a flat chain's or a word chain's levels are rows of another pitch or format: not these) */
   return sgx544_tex_is_2d(p->target) && p->array_size == 1 && p->nr_samples <= 1 &&
          (p->bind & PIPE_BIND_RENDER_TARGET) && sgx_tex544_shadowed(p) &&
          !sgx_tex_flat_chain(p) && !sgx_tex_word_chain(p) && !sgx_tex_word32(p->format) &&
          sgx_tex_bpp(p->format) == SGX544_LEVEL_ROWS_BYTES;
}

/* SGX_RT_NO_INPLACE, SGX_RT_INPLACE_ANY (linear_inplace_refusal) and SGX_RT_SAMPLE_LAYOUT
 * (sgx544_unit_words), read once (sgx_draw_knobs) */
void
sgx544_rt_knobs_read(struct sgx_draw_knobs *k)
{
   k->rt_no_inplace = debug_get_bool_option("SGX_RT_NO_INPLACE", false);
   k->rt_inplace_any = debug_get_bool_option("SGX_RT_INPLACE_ANY", false);
   k->rt_sample_layout = debug_get_num_option("SGX_RT_SAMPLE_LAYOUT", SGX544_LAYOUT_OVERRIDE_OFF);
   k->rt_level_inplace = debug_get_bool_option("SGX_RT_LEVEL_INPLACE", true);
   k->rt_gpu_shadow = debug_get_bool_option("SGX_RT_GPU_SHADOW", true);
   k->rt_copy_gpu = debug_get_bool_option("SGX_RT_COPY_GPU", true);
   k->no_level_reads = !debug_get_bool_option("SGX_LEVEL_READS", false);
   k->npot_wrap = debug_get_num_option("SGX_NPOT_WRAP", SGX_NPOT_WRAP_FORM_DEFAULT);
   k->npot_lod = debug_get_num_option("SGX_NPOT_LOD", SGX_NPOT_LOD_WRAP);
   k->npot_band = debug_get_num_option("SGX_NPOT_BAND", SGX_NPOT_BAND_DEFAULT);
   k->npot_lean = debug_get_num_option("SGX_NPOT_LEAN", SGX_NPOT_LEAN_DEFAULT);
}

/* Why a linear surface can't be sampled in place with this sampler and format, or NULL.
 * NEAREST and LINEAR with CLAMP are what the linear layouts read (rtsample: NEAREST and
 * CLAMP; LINEAR on linear rows is probed by sgx_tri544 dmabuf).  Repeat/mirror wrap and
 * mipmaps are not read on a linear layout: they take the twiddled copy.  SGX_RT_INPLACE_ANY
 * lifts the filter/wrap check, for a probe. */
static const char *
linear_inplace_refusal(const struct sgx_draw_knobs *k, const struct pipe_sampler_view *view,
                       const struct pipe_sampler_state *ss, const struct sgx544_tex_fmt *f,
                       unsigned pitch)
{
   const struct pipe_resource *p = view->texture;
   unsigned layout;

   if (k->rt_no_inplace)
      return "SGX_RT_NO_INPLACE";
   /* (one the GPU did render into is filtered as its bytes and decoded after, which ES 3.0 3.8.16
    * allows: a decoded copy would be made on the CPU after every render of it) */
   if (sgx544_tex_copy_half(p, view->format) && !sgx_resource(view->texture)->targeted &&
       (ss->min_img_filter == PIPE_TEX_FILTER_LINEAR || ss->mag_img_filter == PIPE_TEX_FILTER_LINEAR))
      return "an sRGB texture never rendered into: its decoded copy filters linear values";
   if (!k->rt_inplace_any &&
       ((ss->min_img_filter != PIPE_TEX_FILTER_NEAREST &&
         ss->min_img_filter != PIPE_TEX_FILTER_LINEAR) ||
        (ss->mag_img_filter != PIPE_TEX_FILTER_NEAREST &&
         ss->mag_img_filter != PIPE_TEX_FILTER_LINEAR) ||
        (ss->wrap_s != PIPE_TEX_WRAP_CLAMP_TO_EDGE && ss->wrap_s != PIPE_TEX_WRAP_CLAMP) ||
        (ss->wrap_t != PIPE_TEX_WRAP_CLAMP_TO_EDGE && ss->wrap_t != PIPE_TEX_WRAP_CLAMP)))
      return "filter or wrap the linear layout can't serve";
   if (!sgx544_tex_is_2d(view->target) || view_level(view) == SGX544_VIEW_LEVELS)
      return "a view of more than one level";
   const unsigned w = u_minify(p->width0, view->u.tex.first_level),
                  h = u_minify(p->height0, view->u.tex.first_level);

   /* (rows of a 32-bit plane a channel are the texture's own words for a single 32-bit channel) */
   if (f->etc1 || f->unit_bytes != 4 || sgx_tex_bpp(p->format) != 4 ||
       (sgx544_rt_words(p->format) &&
        (sgx544_rt_words(p->format) != 1 || util_format_get_blocksize(p->format) != 4)))
      return "a format the linear layout can't sample";
   if (w > SGX544_T1_SIZE_MAX || h > SGX544_T1_SIZE_MAX)
      return "a size past the texture word";
   if (!sgx544_tex_linear_layout(w, pitch, &layout))
      return "a pitch the strided layout can't encode";
   return NULL;
}

bool
sgx544_view_half(const struct sgx_context *ctx, const struct pipe_sampler_view *view,
                 const struct pipe_sampler_state *ss)
{
   const struct pipe_resource *p = view->texture;
   struct sgx544_tex_fmt f;

   if (!ss || !sgx544_tex_copy_half(p, view->format) || !sgx544_tex_res_format(p, &f))
      return false;
   const unsigned pitch = linear_rt_pitch(&ctx->knobs, p, sgx_resource(view->texture), view_level(view));

   return !pitch || linear_inplace_refusal(&ctx->knobs, view, ss, &f, pitch);
}

/* the sampling paths a linear/shared resource takes, for the once-a-path log */
enum sgx544_sample_path {
   SGX544_SAMPLE_PATH_NONE = 0,
   SGX544_SAMPLE_PATH_LINEAR,
   SGX544_SAMPLE_PATH_STRIDED,
   SGX544_SAMPLE_PATH_COPY,
   SGX544_SAMPLE_PATH_OTHER,
};

/* SGX_DEBUG=samplepaths: log once each path a linear/shared resource is sampled by (again only
 * if the path changes). Not by default: it runs on the draw path, and when stderr is a file on
 * ext4 on the SD card, the write waits out a journal commit (do_get_write_access) whenever one is
 * under way: 0.4 to 3.5 s with the GPU idle, once each run of the jellyfish scene, whose 32
 * caustic textures each printed a line in the first 64 frames. */
static void
log_sample544(struct sgx_resource *res, const struct pipe_sampler_state *ss,
              bool in_place, unsigned layout, unsigned pitch, const char *refusal)
{
   if (!(sgx_drv_debug2 & SGX_DEBUG2_SAMPLE_PATHS))
      return;
   const struct pipe_resource *p = &res->base;
   uint8_t path = !in_place ? SGX544_SAMPLE_PATH_COPY
                  : layout == SGX544_T1_LAYOUT_VAL_LINEAR ? SGX544_SAMPLE_PATH_LINEAR
                  : layout == SGX544_T1_LAYOUT_VAL_STRIDED ? SGX544_SAMPLE_PATH_STRIDED
                                                          : SGX544_SAMPLE_PATH_OTHER;

   if (res->sample544_path == path)
      return;
   res->sample544_path = path;
   if (in_place)
      fprintf(stderr, "sgx: SGX544: %s %ux%u %s sampled in place: layout %u, pitch %u, %s, clamp\n",
              res->texture ? "render target" : res->shared ? "shared buffer" : "linear buffer",
              p->width0, p->height0, util_format_short_name(p->format), layout, pitch,
              (ss->min_img_filter == PIPE_TEX_FILTER_LINEAR ||
               ss->mag_img_filter == PIPE_TEX_FILTER_LINEAR) ? "linear" : "nearest");
   else
      fprintf(stderr, "sgx: SGX544: %s %ux%u %s sampled through a twiddled CPU copy (%s)\n",
              res->texture ? "render target" : res->shared ? "shared buffer" : "linear buffer",
              p->width0, p->height0, util_format_short_name(p->format),
              refusal ? refusal : "the linear layout can't serve the sampler");
}

/* SGX_DEBUG=fprint: the content hash of the copy of unit's texture the
 * SGX544 samples (or a marker when the GPU or another device wrote it).
 * Called after sgx544_unit_words has made the cube0 or shadow copy. */
static uint64_t
sgx544_unit_fprint(struct sgx_context *ctx, unsigned unit)
{
   const struct pipe_sampler_view *view =
      unit < PIPE_MAX_SHADER_SAMPLER_VIEWS ? ctx->views[unit] : NULL;
   const struct pipe_sampler_state *ss = unit < PIPE_MAX_SAMPLERS ? ctx->samplers[unit] : NULL;
   struct sgx_resource *res;

   if (!view || !view->texture || !ss)
      return 0;
   res = sgx_resource(view->texture);
   if (res->shared || res->wrapped)
      return SGX_FPRINT_TEX_IMPORTED;
   if (res->targeted || (view->texture->bind & PIPE_BIND_RENDER_TARGET))
      return SGX_FPRINT_TEX_GPU_WRITTEN;
   if (view->target == PIPE_TEXTURE_CUBE && view->texture->last_level &&
       ss->min_mip_filter == PIPE_TEX_MIPFILTER_NONE)
      return res->cube0_fprint;
   if (sgx_tex544_layout(view->texture))
      return res->content_fprint;
   return SGX_FPRINT_TEX_GPU_WRITTEN;
}

/* The words of the texture and sampler bound to unit `unit` (sgx_tex544.h), or false, with the
 * reason in *whyp, when the unit's texture is not one the SGX544 samples. */
bool
sgx544_unit_words(struct sgx_context *ctx, unsigned unit, uint32_t tex[SGX544_TEX_WORDS],
                  const char **whyp)
{
   return sgx544_stage_unit_words(ctx, MESA_SHADER_FRAGMENT, unit, tex, whyp);
}

/* sgx544_unit_words for a stage: the fragment units, or the vertex program's (vertex texture
 * fetch, ctx->vs_views and ctx->vs_samplers) */
bool
sgx544_stage_unit_words(struct sgx_context *ctx, mesa_shader_stage stage, unsigned unit,
                        uint32_t tex[SGX544_TEX_WORDS], const char **whyp)
{
   const bool vs = stage == MESA_SHADER_VERTEX;
   const struct pipe_sampler_view *view =
      unit < PIPE_MAX_SHADER_SAMPLER_VIEWS ? (vs ? ctx->vs_views : ctx->views)[unit] : NULL;
   const struct pipe_sampler_state *ss =
      unit < PIPE_MAX_SAMPLERS ? (vs ? ctx->vs_samplers : ctx->samplers)[unit] : NULL;
   const char *why = NULL;
   struct sgx_resource *res = NULL;
   struct pipe_resource *p = NULL;
   struct sgx544_tex_fmt f;
   uint32_t va = 0;
   unsigned was_rendered = 0; /* the levels the GPU rendered, before the CPU copy caught up */
   unsigned pitch = 0;
   const char *refusal = NULL;
   const struct sgx_pipe_shader *so = vs ? ctx->vs : ctx->fs;
   struct pipe_sampler_state all_levels;

   if (ss && so && so->nir && BITSET_TEST(so->nir->info.textures_used_by_txf, unit)) {
      /* a texelFetch reads any level of the view, whatever the MAX_LOD (spec_lod_ctl clamps the others) */
      all_levels = *ss;
      all_levels.max_lod = PIPE_MAX_TEXTURE_LEVELS;
      ss = &all_levels;
   }
   uint8_t *read = unit < PIPE_MAX_SHADER_SAMPLER_VIEWS
                      ? &(vs ? ctx->vs_read544 : ctx->read544)[unit] : NULL;

   if (!view || !view->texture || !ss) {
      why = "no texture or sampler is bound";
   } else {
      p = view->texture;
      res = sgx_resource(p);
      pitch = linear_rt_pitch(&ctx->knobs, p, res, view_level(view));
   }
   struct sgx_zls_image img;

   if (!why && view->target == PIPE_TEXTURE_2D && sgx_resource_zls_image(res, &img)) {
      static bool logged;

      if (!sgx544_tex_target_words(PIPE_FORMAT_B8G8R8A8_UNORM, img.w, img.h, img.va, img.w, tex)) {
         *whyp = "its stored depth has no texture word";
         return false;
      }
      if (!logged)
         fprintf(stderr, "sgx: SGX544: %ux%u %s: its stored depth sampled as a %ux%u image (SGX_DEPTH_RAW): "
                         "T0 %08x T1 %08x T2 %08x T3 %08x\n",
                 p->width0, p->height0, util_format_short_name(p->format), img.w, img.h, tex[0], tex[1],
                 tex[2], tex[3]);
      logged = true;
      *read = SGX544_READ_BO;
      *whyp = NULL;
      return true;
   }
   if (!why && !vs && unit < SGX_SPEC_TEX_UNITS && (ctx->inplace_units >> unit & 1)) {
      /* its stored depth, submitted before this draw: the program works the address out */
      const bool flat = ctx->inplace_flat >> unit & 1;
      const unsigned iw = flat ? SGX_DEPTH_FLAT_SIDE : ctx->inplace[unit].image[0];
      const unsigned ih = flat ? SGX_DEPTH_FLAT_SIDE : ctx->inplace[unit].image[1];

      if (!sgx544_tex_target_words(PIPE_FORMAT_B8G8R8A8_UNORM, iw, ih, ctx->inplace_va[unit], iw, tex)) {
         *whyp = "its stored depth has no texture word";
         return false;
      }
      *read = SGX544_READ_BO;
      *whyp = NULL;
      return true;
   }
   struct sgx_slices slices;

   if (!why && view->target == PIPE_TEXTURE_3D && sgx_tex544_slices(p, &slices)) {
      /* a 3D texture's slices, tiles of a 2D one (sgx_lower_slices) */
      if (!res->texture || !sgx544_tex_res_format(p, &f))
         why = "it has no device copy";
      else if (!sgx544_tex_slice_state(ss, view->u.tex.first_level, view->u.tex.last_level,
                                       &slices) ||
               !sgx544_tex_slice_words(&f, &slices, res->bo.va, tex))
         why = "its size or wrap mode has no texture word";
      *read = SGX544_READ_BO;
      *whyp = why;
      return !why;
   }
   if (!why && ((!sgx544_tex_is_2d(view->target) && view->target != PIPE_TEXTURE_CUBE &&
                 !sgx544_tex_is_array(view->target)) ||
                sgx544_tex_is_2d(view->target) != sgx544_tex_is_2d(p->target) ||
                sgx544_tex_is_array(view->target) != sgx544_tex_is_array(p->target) ||
                (!sgx_tex544_layout(p) && !sgx_tex544_shadowed(p) && !pitch))) {
      if (!ctx->warned_prim)
         fprintf(stderr, "sgx: SGX544: texture unit %u: view target %s, texture target %s, format %s, bind %#x\n",
              unit, util_str_tex_target(view->target, true),
              util_str_tex_target(p->target, true),
              util_format_short_name(p->format), p->bind);
      why = "it is not a 2D texture, 2D array or cube map of a format the SGX544 samples";
   } else if (!why && !sgx544_tex_res_format(p, &f)) {
      why = "its format has no texture word";
   } else if (!why && pitch &&
              (refusal = linear_inplace_refusal(&ctx->knobs, view, ss, &f, pitch)) == NULL &&
              (sgx_tex544_rows_need(sgx_screen(ctx->base.screen), res) ||
               !(refusal = "no memory for its rows"))) {
      /* (a one-level view of a mipmap: that level's rows, sgx_tex_offset's) */
      const unsigned level = view->u.tex.first_level;
      unsigned w = u_minify(p->width0, level), h = u_minify(p->height0, level), layout;
      int override = ctx->knobs.rt_sample_layout;

      static bool said;

      if (override != SGX544_LAYOUT_OVERRIDE_OFF && !said) {
         /* the override is a test's control: say once that it took effect */
         fprintf(stderr, "sgx: SGX544: textures that are render targets are sampled in place with layout %d "
                         "(SGX_RT_SAMPLE_LAYOUT)\n", override);
         said = true;
      }
      sgx544_tex_linear_layout(w, pitch, &layout);
      if (override != SGX544_LAYOUT_OVERRIDE_OFF)
         layout = (unsigned)override;
      /* a render of it still being recorded is kicked first: the draw reads what it wrote */
      sgx_flush_resource_writes(ctx, res);
      if (!sgx544_tex_words(view, ss, res->bo.va + (uint32_t)sgx_tex_offset(p, level, 0), tex)) {
         why = "its size or wrap mode has no texture word";
      } else {
         sgx544_tex_set_layout(tex, layout, pitch);
         SGX_DBG(DRAW, "SGX544: unit %u samples a texture in place (rows as rendered): layout %u, pitch %u, "
                       "T0 %08x T1 %08x T2 %08x T3 %08x\n",
                 unit, layout, pitch, tex[0], tex[1], tex[2], tex[3]);
         log_sample544(res, ss, true, layout, pitch, NULL);
         *read = SGX544_READ_BO;
         sgx_tex544_rows_used(res);
         *whyp = NULL;
         return true;
      }
   } else if (!why) {
      uint64_t t_copy = ctx->stats.on ? os_time_get_nano() : 0;
      const bool half = sgx544_view_half(ctx, view, ss);

      /* a texture the GPU rendered into and the sampler does not read in place: the CPU copy catches
       * up first (as for a map), and what is sampled is made from it */
      was_rendered = res->texture ? res->rendered : 0;
      /* (or the GPU made the sampled copy from the rows before the draw: sgx_tex544_gpu_shadow) */
      if (was_rendered && !sgx_tex544_gpu_shadow_current(res, half)) {
         sgx_flush_resource_writes(ctx, res);
         if (sgxws_bo_wait(&res->bo, 2000))
            fprintf(stderr, "sgx: a render into a sampled texture did not finish\n");
         u_foreach_bit (l, was_rendered)
            sgx_tex_decode_level(res, l);
         res->rendered = 0;
         res->write_gen544++;
      }
      const bool cube_mips = view->target == PIPE_TEXTURE_CUBE && sgx544_tex_reads_mips(view, ss);
      unsigned first = view->u.tex.first_level;

      if (view->target == PIPE_TEXTURE_CUBE && p->last_level && (first || !cube_mips)) {
         /* the sampler spaces the faces by the first level alone, or by the chain from it */
         va = sgx_tex544_cube0(ctx, res, first, cube_mips ? view->u.tex.last_level : first, half, &why);
         first = 0; /* (the copy starts with it) */
         *read = SGX544_READ_CUBE0;
      } else if (res->texture && sgx_tex544_layout(p)) {
         va = res->bo.va;
         *read = SGX544_READ_BO;
      } else if (res->texture) {
         va = sgx_tex544_shadow(ctx, res, half, &why);
         *read = SGX544_READ_COPY;
         if (pitch)
            log_sample544(res, ss, false, 0, pitch, refusal);
      } else {
         /* a shared/imported linear buffer the linear layout can't serve (repeat wrap, a pitch
          * it can't carry, ...): a twiddled copy from its mapped dma-buf */
         va = sgx_tex544_shared_shadow(ctx, res, &why);
         *read = SGX544_READ_COPY;
         if (pitch)
            log_sample544(res, ss, false, 0, pitch, refusal);
      }
      if (ctx->stats.on)
         ctx->stats.tex_copy_ns += os_time_get_nano() - t_copy;
      if (!why) {
         SGX_DBG(DRAW, "SGX544: unit %u samples a texture through its %s%s (target bit %u, levels rendered before the catch-up %#x), format %s %ux%u\n",
                 unit, res->texture ? "twiddled copy" : "own storage", va ? "" : " (none made)",
                 !!(p->bind & PIPE_BIND_RENDER_TARGET), was_rendered,
                 util_format_short_name(p->format), p->width0, p->height0);
         if (!va)
            why = "it has no device copy";
         else if (!sgx544_tex_copy_format(p, half, &f) ||
                  !sgx544_tex_copy_words(view, ss, half,
                                    va + sgx544_tex_level_offset(&f, p->width0, p->height0, first) +
                                       (sgx544_tex_is_array(view->target)
                                           ? view->u.tex.first_layer * sgx_tex544_layer_stride(p)
                                           : 0),
                                    tex))
            why = "its size or wrap mode has no texture word";
         else {
            *whyp = NULL;
            return true;
         }
      }
   }
   *whyp = why;
   return !why;
}

/* The words of the textures the fragment program samples, sample k's in tex[k]
 * (sgx_tex544.h): false, saying why once, when a unit's texture is not one the
 * SGX544 samples. */
static bool
sample_words(struct sgx_context *ctx, const struct sgx_pipe_shader *fs,
             uint32_t tex[SGXWS_544_SAMPLES_MAX][SGX544_TEX_WORDS],
             uint64_t fprint[SGXWS_544_SAMPLES_MAX])
{
   for (unsigned k = 0; k < fs->prog.n_sample544; k++) {
      unsigned unit = fs->prog.sample544[k].unit;
      const char *why;

      if (!sgx544_unit_words(ctx, unit, tex[k], &why)) {
         if (!ctx->warned_prim)
            fprintf(stderr, "sgx: SGX544: texture unit %u: %s: not drawn\n", unit, why);
         ctx->warned_prim = true;
         return false;
      }
      fprint[k] = sgx544_unit_fprint(ctx, unit);
   }
   return true;
}

/* the default vfetch: a draw's attributes DMAed from their buffers' device copies (attribute k:
 * res[k]'s bytes from off[k], bytes[k] of them), and its 16-bit indices read in place from
 * ib (ib_start and ib_count of them) when ib is set */
struct draw_vfetch {
   unsigned attrs;
   struct sgxws_fetch f[PIPE_MAX_ATTRIBS];
   struct sgx_resource *res[PIPE_MAX_ATTRIBS], *ib;
   uint32_t off[PIPE_MAX_ATTRIBS], bytes[PIPE_MAX_ATTRIBS];
   unsigned ib_start, ib_count;
};

/* the units whose textures a draw with fs reads: those of its iterated samples (sample544) and of
 * its dependent reads, which the program's words or sa name and sample544 doesn't */
static uint32_t
sampled_units(const struct sgx_context *ctx, const struct sgx_pipe_shader *fs)
{
   uint32_t units = 0, bound = 0;

   for (unsigned k = 0; k < fs->prog.n_sample544; k++)
      units |= 1u << fs->prog.sample544[k].unit;
   if (sgx_drv_debug2 & SGX_DEBUG2_NO_DEP_MARKS)
      return units;
   units |= sgx_fs_textures_used(fs);
   u_foreach_bit (u, units)
      if (ctx->views[u] && ctx->views[u]->texture)
         bound |= 1u << u;
   return bound;
}

/* the same for its vertex program (vertex texture fetch), whose reads are all dependent ones */
static uint32_t
vertex_sampled_units(const struct sgx_context *ctx, const struct sgx_pipe_shader *vs)
{
   uint32_t bound = 0;

   if (sgx_drv_debug2 & SGX_DEBUG2_NO_DEP_MARKS)
      return 0;
   u_foreach_bit (u, sgx_fs_textures_used(vs))
      if (ctx->vs_views[u] && ctx->vs_views[u]->texture)
         bound |= 1u << u;
   return bound;
}

/* the stage's unit u's texture is read by the frame being recorded: a write to the buffer the
 * draw reads leaves it alone until that kick is done (tex_write; copy_writable, sgx_texture.c),
 * and the texture isn't freed before it is submitted (in_frame, sgx_resource.c) */
static void
mark_sampled(struct sgx_context *ctx, mesa_shader_stage stage, unsigned u)
{
   const bool vs = stage == MESA_SHADER_VERTEX;
   struct sgx_resource *r = sgx_resource((vs ? ctx->vs_views : ctx->views)[u]->texture);
   const uint32_t seq = sgxws_next_seq(ctx->hw);

   switch ((vs ? ctx->vs_read544 : ctx->read544)[u]) {
   case SGX544_READ_COPY:
      r->shadow544_seq = seq;
      break;
   case SGX544_READ_CUBE0:
      r->cube0_seq = seq;
      break;
   default:
      r->use_seq = seq;
      break;
   }
   /* as before: every sample marked the texture's own buffer */
   if (sgx_drv_debug2 & SGX_DEBUG2_NO_DEP_MARKS)
      r->use_seq = seq;
}
/* ---- SGX_TSKIP: the draw's change-tracking signature (sgx_tskip.h) ----
 * What the draw renders from, never its vertex data: its programs, its uniform values, its
 * buffers' and textures' identities and write counts, its render state. An input that can't
 * be followed that way (user arrays, a buffer mapped for writes, a shared texture another
 * process writes) marks it unknown: changed every frame. */

/* a uniform block compared by its contents up to this many bytes, else by its write count */
#define TSKIP_UBO_CONTENT_BYTES_MAX 1024u
#define TSKIP_U32_BYTES             4u
#define TSKIP_PTR_BITS              32u

static bool
tskip_on(void)
{
   static int on = -1;

   if (on < 0) {
      const char *e = getenv(SGXWS_TSKIP_ENV);

      on = e && *e;
   }
   return on;
}

static void
tskip_put(struct sgx_context *ctx, uint32_t v)
{
   if (ctx->tskip_words < SGXWS_TSKIP_SIG_WORDS_MAX)
      ctx->tskip_sig[ctx->tskip_words++] = v;
   else
      ctx->tskip_sig[SGXWS_TSKIP_SIG_FLAGS_WORD] |= SGXWS_TSKIP_SIG_UNKNOWN_FLAG;
}

static void
tskip_unknown(struct sgx_context *ctx)
{
   ctx->tskip_sig[SGXWS_TSKIP_SIG_FLAGS_WORD] |= SGXWS_TSKIP_SIG_UNKNOWN_FLAG;
}

static void
tskip_ptr(struct sgx_context *ctx, const void *p)
{
   uint64_t u = (uintptr_t)p;

   tskip_put(ctx, (uint32_t)u);
   tskip_put(ctx, (uint32_t)(u >> TSKIP_PTR_BITS));
}

static void
tskip_bytes(struct sgx_context *ctx, const void *p, size_t bytes)
{
   const uint8_t *b = p;
   size_t whole = bytes / TSKIP_U32_BYTES;

   tskip_put(ctx, (uint32_t)bytes);
   if (ctx->tskip_words + whole + 1 > SGXWS_TSKIP_SIG_WORDS_MAX) {
      tskip_unknown(ctx);
      return;
   }
   memcpy(ctx->tskip_sig + ctx->tskip_words, b, whole * TSKIP_U32_BYTES);
   ctx->tskip_words += whole;
   if (bytes % TSKIP_U32_BYTES) {
      uint32_t last = 0;

      memcpy(&last, b + whole * TSKIP_U32_BYTES, bytes % TSKIP_U32_BYTES);
      tskip_put(ctx, last);
   }
}

/* a buffer: its identity and write count, or unknown */
static void
tskip_buffer(struct sgx_context *ctx, struct pipe_resource *p, bool user)
{
   struct sgx_resource *res = p ? sgx_resource(p) : NULL;

   if (user || !res || res->write_maps)
      tskip_unknown(ctx);
   tskip_put(ctx, res ? res->uid : 0);
   tskip_put(ctx, res ? res->gen : 0);
}

/* a stage's constants: the uniform values themselves; its blocks by contents or count */
static void
tskip_constants(struct sgx_context *ctx, mesa_shader_stage stage)
{
   const struct pipe_constant_buffer *cb = &ctx->constants[stage];
   const uint8_t *data = cb->user_buffer;

   if (!data && cb->buffer)
      data = (const uint8_t *)sgx_resource(cb->buffer)->data + cb->buffer_offset;
   tskip_bytes(ctx, data, data ? cb->buffer_size : 0);
   for (unsigned i = 0; i < SGX_MAX_UBOS; i++) {
      const struct pipe_constant_buffer *u = &ctx->ubos[stage][i];
      const uint8_t *d = u->user_buffer;

      if (!d && !u->buffer)
         continue;
      tskip_put(ctx, i);
      if (!d && u->buffer_size > TSKIP_UBO_CONTENT_BYTES_MAX) {
         tskip_buffer(ctx, u->buffer, false);
         tskip_put(ctx, u->buffer_offset);
         tskip_put(ctx, u->buffer_size);
         continue;
      }
      if (!d)
         d = (const uint8_t *)sgx_resource(u->buffer)->data + u->buffer_offset;
      tskip_bytes(ctx, d, u->buffer_size);
   }
}

/* the views a stage samples: each texture's identity and write counts, its sampler */
static void
tskip_views(struct sgx_context *ctx, struct pipe_sampler_view *const *views,
            struct pipe_sampler_state *const *samplers, unsigned n)
{
   for (unsigned i = 0; i < n; i++) {
      struct pipe_sampler_view *v = views[i];
      struct sgx_resource *res = v && v->texture ? sgx_resource(v->texture) : NULL;

      if (!v)
         continue;
      tskip_put(ctx, i);
      tskip_ptr(ctx, v);
      tskip_ptr(ctx, res);
      tskip_ptr(ctx, samplers[i]);
      if (!res)
         continue;
      /* another process's buffer is written where no count sees it; a buffer texture's
       * buffer by its own count */
      if (res->shared || res->write_maps)
         tskip_unknown(ctx);
      tskip_put(ctx, res->uid);
      tskip_put(ctx, res->gen);
      tskip_put(ctx, res->write_gen544);
      tskip_put(ctx, res->level0_gen);
      tskip_put(ctx, res->rendered);
   }
}

/* The part every draw of the call shares: programs, uniforms, state, buffers, textures */
static void
tskip_base(struct sgx_context *ctx, const struct pipe_draw_info *info)
{
   uint64_t t0 = os_time_get_nano();

   ctx->tskip_words = 0;
   tskip_put(ctx, 0); /* the flags */
   tskip_ptr(ctx, ctx->vs);
   tskip_ptr(ctx, ctx->fs);
   tskip_put(ctx, ctx->vs->prog.code);
   tskip_put(ctx, ctx->fs->prog.code);
   tskip_put(ctx, ctx->fs->prog.sec);
   tskip_put(ctx, info->mode);
   tskip_put(ctx, info->index_size);
   tskip_put(ctx, info->primitive_restart ? info->restart_index : 0);
   tskip_put(ctx, info->start_instance);
   tskip_put(ctx, info->instance_count);
   if (info->index_size)
      tskip_buffer(ctx, info->has_user_indices ? NULL : info->index.resource,
                   info->has_user_indices);
   tskip_constants(ctx, MESA_SHADER_VERTEX);
   tskip_constants(ctx, MESA_SHADER_FRAGMENT);
   /* the vertex buffers the elements read */
   tskip_ptr(ctx, ctx->velems);
   for (unsigned k = 0; ctx->velems && k < ctx->velems->num_elements; k++) {
      const struct pipe_vertex_element *ve = &ctx->velems->elements[k];
      const struct pipe_vertex_buffer *vb;

      if (ve->vertex_buffer_index >= ctx->num_vertex_buffers) {
         tskip_unknown(ctx);
         continue;
      }
      vb = &ctx->vertex_buffers[ve->vertex_buffer_index];
      tskip_buffer(ctx, vb->is_user_buffer ? NULL : vb->buffer.resource, vb->is_user_buffer);
      tskip_put(ctx, vb->buffer_offset);
   }
   tskip_views(ctx, ctx->views, ctx->samplers, ctx->n_views);
   tskip_views(ctx, ctx->vs_views, ctx->vs_samplers, ctx->n_vs_views);
   /* the state objects (immutable once made) and the values set beside them */
   tskip_ptr(ctx, ctx->blend);
   tskip_ptr(ctx, ctx->dsa);
   tskip_ptr(ctx, ctx->rasterizer);
   tskip_bytes(ctx, &ctx->blend_color, sizeof(ctx->blend_color));
   tskip_bytes(ctx, &ctx->stencil_ref, sizeof(ctx->stencil_ref));
   tskip_put(ctx, ctx->sample_mask);
   ctx->tskip_base_words = ctx->tskip_words;
   ctx->tskip_ns += os_time_get_nano() - t0;
}

/* One draw of the call (an instance's range) on top of the base */
static void
tskip_range(struct sgx_context *ctx, unsigned instance,
            const struct pipe_draw_start_count_bias *dr)
{
   ctx->tskip_words = ctx->tskip_base_words;
   tskip_put(ctx, instance);
   tskip_put(ctx, dr->start);
   tskip_put(ctx, dr->count);
   tskip_put(ctx, (uint32_t)dr->index_bias);
   ctx->tskip_dr_words = ctx->tskip_words;
}

/* A piece the range is drawn as: what reached the winsys (the render state, its vertex
 * DMAs and texture words), on the draw @d it is handed on with */
static void
tskip_piece(struct sgx_context *ctx, struct sgxws_draw *d, const struct sgxws_state *st,
            const struct draw_vfetch *vf)
{
   uint64_t t0 = os_time_get_nano();

   ctx->tskip_words = ctx->tskip_dr_words;
   tskip_put(ctx, d->count);
   tskip_put(ctx, d->n_indices);
   tskip_put(ctx, d->idx_va);
   tskip_bytes(ctx, st, sizeof(*st));
   for (unsigned k = 0; vf && k < vf->attrs; k++)
      tskip_bytes(ctx, &vf->f[k], sizeof(vf->f[k]));
   if (d->tex)
      tskip_bytes(ctx, d->tex, d->fs->n_sample544 * sizeof(*d->tex));
   d->tskip_sig = ctx->tskip_sig;
   d->tskip_words = ctx->tskip_words;
   d->tskip_ns = ctx->tskip_ns + (os_time_get_nano() - t0);
   ctx->tskip_ns = 0;
}

/* A draw of gathered vertices (verts, n_verts of them, and indices), or with vf set the
 * vertex DMAs it describes (verts NULL; indices too when vf->ib is set) */
static void
draw_submit(struct sgx_context *ctx, const uint32_t *verts, unsigned n_verts,
            const uint16_t *indices, unsigned n_indices, struct draw_vfetch *vf,
            const uint32_t (*tex)[SGX544_TEX_WORDS],
            const uint64_t *tex_fprint, const uint64_t *sa_fprint)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   const struct sgx_pipe_shader *vs = ctx->vs, *fs = ctx->fs;
   const struct sgxws_bo *shared[2 * PIPE_MAX_SHADER_SAMPLER_VIEWS];
   const uint32_t units = sampled_units(ctx, fs), vs_units = vertex_sampled_units(ctx, vs);
   unsigned n_shared = 0;

   u_foreach_bit (u, units) {
      struct sgx_resource *tres = sgx_resource(ctx->views[u]->texture);

      if (tres->shared)
         shared[n_shared++] = &tres->bo;
   }
   u_foreach_bit (u, vs_units) {
      struct sgx_resource *tres = sgx_resource(ctx->vs_views[u]->texture);

      if (tres->shared)
         shared[n_shared++] = &tres->bo;
   }
   /* (without memory for the target's buffer no frame begins, and the draw is left out) */
   sgx_frame_rows_need(ctx);
   simple_mtx_lock(&screen->lock);
   bool begun = sgx_draw_begin_frame(ctx);

   if (begun && !sgxws_use_bo_room(ctx->hw, shared, n_shared)) {
      /* the frame's list of shared buffers is full: submit it, then start again */
      sgxws_flush(ctx->hw, 0);
      ctx->recording = NULL;
      ctx->stats.fl_other++;
      begun = sgx_draw_begin_frame(ctx);
   }
   /* the buffers' device copies (a buffer mapped for writes: the draw's bytes again) */
   for (unsigned k = 0; begun && vf && k < vf->attrs; k++) {
      if (!sgx_buffer_vbo(ctx, vf->res[k], vf->off[k], vf->bytes[k])) {
         begun = false;
         break;
      }
      vf->f[k].va = vf->res[k]->vbo.va + vf->off[k];
   }
   if (begun && vf && vf->ib &&
       !sgx_buffer_vbo(ctx, vf->ib, vf->ib_start * VFETCH_INDEX_BYTES,
                       vf->ib_count * VFETCH_INDEX_BYTES))
      begun = false;
   if (begun) {
      for (unsigned k = 0; k < n_shared; k++)
         sgxws_use_bo(ctx->hw, shared[k], false);
      SGX_DBG(DRAW, "SGX544: the draw's pixel program declares %u temporaries and %u pa registers (the window's units are made from these, plus the probes' extras); n_sa %u from sa%u\n",
              fs->prog.temps, MAX2(fs->prog.pa544, fs->prog.pa_dwords), fs->prog.n_sa544, fs->prog.sa544_base);
      struct sgxws_state st;
      struct sgxws_draw d = {
         .prim = ctx->prim544,
         .count = n_verts,
         .verts = verts,
         .indices = indices,
         .n_indices = vf && vf->ib ? vf->ib_count : n_indices,
         .fetch = vf ? vf->f : NULL,
         .n_fetch = vf ? vf->attrs : 0,
         .idx_va = vf && vf->ib ? vf->ib->vbo.va + vf->ib_start * VFETCH_INDEX_BYTES : 0,
         .vs = &vs->prog,
         .fs = &fs->prog,
         /* the depth state (sgx_frame544_rec.c) */
         .state = &st,
         .tex = tex,
         .tex_fprint = tex_fprint,
         .sa_fprint = sa_fprint,
      };

      memset(&st, 0, sizeof(st)); /* no stray padding in SGX_TSKIP's signature */
      sgx_draw_build_state(ctx, &st);
      /* glPolygonOffset, per draw on this core, in whole numbers (sgx544_ispb) */
      if (ctx->rasterizer) {
         int factor, units;

         st.depth_bias = sgx544_polygon_offset(
            &ctx->rasterizer->base,
            ctx->prim544 == SGXWS_TRIANGLES || ctx->unfilled544 != PIPE_POLYGON_MODE_FILL,
            ctx->unfilled544, &factor, &units);
         st.bias_units = units;
         st.bias_factor = factor;
      }
      struct sgx2_blend blend;

      if ((sgx544_blend_options(ctx, &blend) && blend.enable) || fs->keeps_tile544 ||
          fs->fetches_tile544)
         st.pass_type = SGXWS_PASS_TYPE_VAL_TRANSLUCENT;
      /* a discarding program draws punch-through, as the stock driver's does (the compiler
       * refuses a discard with blending, whose pass type is not known here) */
      if (fs->discards544)
         st.pass_type = SGXWS_PASS_TYPE_VAL_PUNCH_THROUGH;
      /* a program that writes depth (and may discard): depthf's pass type */
      if (fs->writes_depth544)
         st.pass_type = SGXWS_PASS_TYPE_VAL_DEPTH_FEEDBACK;
      /* a line or point whose discards keep the tile's color writes no depth: the gaps would too
       * (a triangle's program keeps it only where none is written: sgx_usse2_specialize_for) */
      if (fs->keeps_tile544)
         st.depth_write = false;
      /* an occlusion query's draw: its result word (sgx_state.c) */
      st.vis = sgx_vis_draw(ctx, fs->discards544);
      if (tskip_on())
         tskip_piece(ctx, &d, &st, vf);
      if (sgxws_draw(ctx->hw, &d)) {
         SGX_DBG(DRAW, "SGX544: the draw wasn't recorded\n");
      } else {
         sgx_umem_drawn(ctx, vs);
         sgx_umem_drawn(ctx, fs);
         if (vs->spill_slot)
            sgx544_vary_mem_drawn(ctx);
         /* the kick that reads the buffers' copies: stamped after the draw, which may have
          * submitted the frame and started the next (zc_draw_resident) */
         if (vf) {
            for (unsigned k = 0; k < vf->attrs; k++)
               vf->res[k]->vbo_seq = sgxws_next_seq(ctx->hw);
            if (vf->ib)
               vf->ib->vbo_seq = sgxws_next_seq(ctx->hw);
            ctx->stats.zc_draws++;
         }
         for (unsigned k = 0; k < ctx->n_draw_tbos; k++)
            ctx->draw_tbos[k]->vbo_seq = sgxws_next_seq(ctx->hw);
         u_foreach_bit (u, units)
            mark_sampled(ctx, MESA_SHADER_FRAGMENT, u);
         u_foreach_bit (u, vs_units)
            mark_sampled(ctx, MESA_SHADER_VERTEX, u);
      }
   }
   simple_mtx_unlock(&screen->lock);
}

/* room for a split piece's gathered vertices */
static bool
split_verts_room(float **verts, unsigned *cap, unsigned n_verts, unsigned attrs)
{
   size_t bytes = (size_t)n_verts * attrs * VEC4_DWORDS * sizeof(float);
   float *p;

   if (n_verts <= *cap)
      return true;
   p = realloc(*verts, bytes);
   if (!p)
      return false;
   *verts = p;
   *cap = n_verts;
   return true;
}

static void draw_one(struct sgx_context *ctx, const struct pipe_draw_info *info,
                     const struct pipe_draw_start_count_bias *dr_in,
                     const uint32_t (*tex)[SGX544_TEX_WORDS], const uint64_t *tex_fprint,
                     const uint64_t *sa_fprint);

/* A draw past the hardware's index or vertex limit, in pieces of whole
 * primitives (sgx_prim_split): each piece's vertices are fetched as a
 * contiguous range or compacted to the vertices it uses, and its indices
 * fit 16 bits (sgx_prim_piece_fit). */
static void
draw_split(struct sgx_context *ctx, const struct pipe_draw_info *info,
           const struct pipe_draw_start_count_bias *dr,
           const uint32_t (*tex)[SGX544_TEX_WORDS],
           const uint64_t *tex_fprint, const uint64_t *sa_fprint)
{
   const struct sgx_pipe_shader *vs = ctx->vs;
   unsigned attrs = vs->prog.attr_dwords / VEC4_DWORDS;
   const void *idx = NULL;
   struct sgx_prim_split_piece *pieces = NULL;
   uint32_t *src = NULL, *unique = NULL;
   uint16_t *indices = NULL;
   float *verts = NULL;
   unsigned n_pieces, total_list, max_list, verts_cap = 0;
   bool identity_list;

   if (info->index_size) {
      idx = info->has_user_indices ? info->index.user
                                   : sgx_resource(info->index.resource)->data;
      if (!idx)
         return;
      idx = (const uint8_t *)idx + (size_t)dr->start * info->index_size;
   }
   n_pieces = sgx_prim_split(info->mode, dr->count, SGXWS_MAX_INDICES, NULL, 0);
   if (!n_pieces) {
      SGX_DBG(DRAW, "SGX544: a draw of %u vertices (%s): not drawn\n",
              dr->count, u_prim_name(info->mode));
      return;
   }
   pieces = malloc(n_pieces * sizeof(*pieces));
   if (!pieces || sgx_prim_split(info->mode, dr->count, SGXWS_MAX_INDICES,
                                 pieces, n_pieces) != n_pieces)
      goto out;
   total_list = pieces[n_pieces - 1].list_first + pieces[n_pieces - 1].list_count;
   max_list = MIN2(total_list, SGXWS_MAX_INDICES);
   src = malloc((size_t)max_list * sizeof(*src));
   unique = malloc((size_t)max_list * sizeof(*unique));
   indices = malloc((size_t)max_list * sizeof(*indices));
   if (!src || !unique || !indices)
      goto out;
   identity_list = !info->index_size &&
                   (info->mode == MESA_PRIM_POINTS || info->mode == MESA_PRIM_LINES ||
                    info->mode == MESA_PRIM_TRIANGLES);
   /* a plain list's pieces are ranges of its vertices that fit: each drawn as a draw of its own,
    * its attributes DMAed from the vertex buffers as a small draw's are (draw_one), not gathered
    * here (72,000 vertices took 41 ms a frame on the CPU, 36,000 4 ms) */
   if (identity_list && debug_get_option_sgx_split_vfetch()) {
      for (unsigned p = 0; p < n_pieces; p++) {
         struct pipe_draw_start_count_bias piece = *dr;

         piece.start = dr->start + pieces[p].list_first;
         piece.count = pieces[p].list_count;
         draw_one(ctx, info, &piece, tex, tex_fprint, sa_fprint);
      }
      goto out;
   }
   for (unsigned p = 0; p < n_pieces; p++) {
      const struct sgx_prim_split_piece *piece = &pieces[p];
      struct sgx_prim_piece_verts fv;
      unsigned n_verts;

      if (identity_list) {
         n_verts = piece->list_count;
         if (!split_verts_room(&verts, &verts_cap, n_verts, attrs))
            goto out;
         for (unsigned v = 0; v < n_verts; v++)
            for (unsigned k = 0; k < attrs; k++)
               fetch_attr(ctx, k, dr->start + piece->list_first + v,
                     verts + (v * attrs + k) * VEC4_DWORDS);
         draw_submit(ctx, (const uint32_t *)verts, n_verts, NULL, 0, NULL,
                     tex, tex_fprint, sa_fprint);
         continue;
      }
      for (unsigned j = 0; j < piece->list_count; j++) {
         unsigned seq = sgx_expanded_vertex(info->mode, piece->list_first + j, total_list);

         src[j] = info->index_size ? index_at(info, idx, seq) + dr->index_bias
                                   : dr->start + seq;
      }
      fv = sgx_prim_piece_fit(src, piece->list_count, SGXWS_MAX_INDICES, indices, unique);
      n_verts = fv.n_verts;
      if (!n_verts)
         continue;
      if (!split_verts_room(&verts, &verts_cap, n_verts, attrs))
         goto out;
      if (fv.compact) {
         for (unsigned v = 0; v < n_verts; v++)
            for (unsigned k = 0; k < attrs; k++)
               fetch_attr(ctx, k, unique[v], verts + (v * attrs + k) * VEC4_DWORDS);
      } else {
         for (unsigned v = 0; v < n_verts; v++)
            for (unsigned k = 0; k < attrs; k++)
               fetch_attr(ctx, k, fv.first + v, verts + (v * attrs + k) * VEC4_DWORDS);
      }
      draw_submit(ctx, (const uint32_t *)verts, n_verts, indices, piece->list_count,
                  NULL, tex, tex_fprint, sa_fprint);
   }
out:
   free(pieces);
   free(src);
   free(unique);
   free(indices);
   free(verts);
}

static void
draw_one(struct sgx_context *ctx, const struct pipe_draw_info *info,
         const struct pipe_draw_start_count_bias *dr_in,
         const uint32_t (*tex)[SGX544_TEX_WORDS],
         const uint64_t *tex_fprint, const uint64_t *sa_fprint)
{
   /* the list's whole primitives (none: nothing drawn) */
   struct pipe_draw_start_count_bias trimmed = *dr_in;
   const struct pipe_draw_start_count_bias *dr = &trimmed;

   if (!u_trim_pipe_prim(info->mode, &trimmed.count))
      return;

   const struct sgx_pipe_shader *vs = ctx->vs;
   unsigned attrs = vs->prog.attr_dwords / VEC4_DWORDS, first = dr->start, n_verts;
   const void *idx = NULL;
   uint16_t *indices = NULL;
   float *verts = NULL;

   if (info->index_size) {
      unsigned lo = ~0u, hi = 0;

      idx = info->has_user_indices ? info->index.user
                                   : sgx_resource(info->index.resource)->data;
      if (!idx)
         return;
      idx = (const uint8_t *)idx + (size_t)dr->start * info->index_size;
      index_bounds(ctx, info, dr, idx, &lo, &hi);
      first = lo;
      if ((uint64_t)hi - lo + 1u > SGXWS_MAX_INDICES) {
         draw_split(ctx, info, dr, tex, tex_fprint, sa_fprint);
         return;
      }
      n_verts = hi - lo + 1;
   } else {
      n_verts = dr->count;
   }
   if (n_verts > SGXWS_MAX_INDICES || dr->count > SGXWS_MAX_INDICES) {
      draw_split(ctx, info, dr, tex, tex_fprint, sa_fprint);
      return;
   }
   /* every attribute DMAed from its buffer's device copy, and 16-bit indices in a buffer
    * read where they are (from vertex 0, as they are), unless SGX_DEBUG=novfetch */
   struct draw_vfetch vf = { .attrs = attrs };
   bool vfetch = !(sgx_drv_debug2 & SGX_DEBUG2_NO_VFETCH) && attrs <= SGXWS_544_FETCHES_MAX;

   if (vfetch && info->index_size == VFETCH_INDEX_BYTES && !info->has_user_indices &&
       !dr->index_bias && !info->primitive_restart) {
      vf.ib = sgx_resource(info->index.resource);
      vf.ib_start = dr->start;
      vf.ib_count = dr->count;
   }
   /* (an attribute of fewer than four components has a second DMA, of the rest: a draw past the DMAs there
    * are is copied) */
   unsigned dmas = 0;
   for (unsigned k = 0; vfetch && k < attrs; k++) {
      vfetch = vfetch_attr(ctx, k, vf.ib ? 0 : first, first + n_verts - 1,
                           &vf.f[k], &vf.res[k], &vf.off[k], &vf.bytes[k]);
      dmas += vfetch ? 1 + (vf.f[k].defaults && vf.f[k].dwords < VEC4_DWORDS) : 0;
      vfetch = vfetch && dmas <= SGXWS_544_FETCHES_MAX;
   }
   if (!vfetch)
      vf.ib = NULL;

   if (!vfetch) {
      verts = malloc((size_t)n_verts * attrs * VEC4_DWORDS * sizeof(float));
      if (!verts)
         goto out;
      for (unsigned v = 0; v < n_verts; v++)
         for (unsigned k = 0; k < attrs; k++)
            fetch_attr(ctx, k, first + v, verts + (v * attrs + k) * VEC4_DWORDS);
   }
   if (info->index_size && !vf.ib) {
      indices = malloc(dr->count * sizeof(*indices));
      if (!indices)
         goto out;
      for (unsigned i = 0; i < dr->count; i++)
         indices[i] = index_at(info, idx, i) + dr->index_bias - first;
   }

   draw_submit(ctx, (const uint32_t *)verts, n_verts, indices,
               indices ? dr->count : 0, vfetch ? &vf : NULL, tex, tex_fprint, sa_fprint);
out:
   free(verts);
   free(indices);
}

/* A triangle strip's or fan's draw as a triangle list's draw, a line strip's or loop's as a line
 * list's: one list of indices (sgx_prim_expand), each entry resolved to the draw's own vertex,
 * so a strip, fan or loop that fits is one draw; a longer one is split (draw_split). The VDM
 * has no line strip (STATE.md "Lines and points": the stock driver's own line strip draws
 * stray lines). */
static void
draw_prim(struct sgx_context *ctx, const struct pipe_draw_info *info,
          const struct pipe_draw_start_count_bias *dr,
          const uint32_t (*tex)[SGX544_TEX_WORDS],
          const uint64_t *tex_fprint, const uint64_t *sa_fprint)
{
   struct pipe_draw_info list_info;
   struct pipe_draw_start_count_bias list_dr;
   unsigned n_list, count = dr->count;
   uint32_t *pos, *verts;

   if (!u_trim_pipe_prim(info->mode, &count))
      return; /* a degenerate strip, fan or loop: no primitive */
   /* the list's indices, a whole strip, fan or loop in one */
   pos = malloc((size_t)sgx_expanded_count(info->mode, count) * sizeof(*pos));
   if (!pos)
      return;
   n_list = sgx_prim_expand(info->mode, dr->count, pos);
   verts = malloc((size_t)dr->count * sizeof(*verts));
   if (!verts)
      goto out;
   if (info->index_size) {
      const void *idx = info->has_user_indices ? info->index.user
                                               : sgx_resource(info->index.resource)->data;

      if (!idx)
         goto out;
      idx = (const uint8_t *)idx + (size_t)dr->start * info->index_size;
      for (unsigned i = 0; i < dr->count; i++)
         verts[i] = index_at(info, idx, i) + dr->index_bias;
   } else {
      for (unsigned i = 0; i < dr->count; i++)
         verts[i] = dr->start + i;
   }
   for (unsigned i = 0; i < n_list; i++)
      pos[i] = verts[pos[i]];

   list_info = *info;
   list_info.mode = u_reduced_prim(info->mode);
   list_info.index_size = sizeof(*pos);
   list_info.has_user_indices = true;
   list_info.index.user = pos;
   list_dr = *dr;
   list_dr.start = 0;
   list_dr.count = n_list;
   list_dr.index_bias = 0;
   draw_one(ctx, &list_info, &list_dr, tex, tex_fprint, sa_fprint);
out:
   free(pos);
   free(verts);
}

/*
 * A draw whose pixel program reads a flat varying (sgx_pipe_shader.flat544): no flat DOUTI form
 * is known on the SGX544, so the set is iterated as a plain one, and the draw makes its values
 * equal over each primitive instead, as the SGX545's flat_draw does: the primitives become a
 * list of their own vertices, each fetched on its own, its inputs that only flat outputs read
 * (sgx_pipe_shader.flat_inputs) from its primitive's provoking vertex (the last, or the first
 * with flatshade_first). A flat output computed from other inputs too (lighting) stays
 * interpolated. Lines and triangles; false when the draw is not one for this path.
 *
 * A stippled line's vertices are made here too: each has an input of its own that says which end of
 * the line it is (sgx_pipe_shader.line_start_slot544). So are those of a program with varyings in
 * memory (sgx_pipe_shader.spill_slot), points too: each has a record, whose address and corner of the
 * primitive (0 the provoking vertex) is an input (sgx_vary_mem544.h).
 */
static bool
draw_flat(struct sgx_context *ctx, const struct pipe_draw_info *info,
          const struct pipe_draw_start_count_bias *dr,
          const uint32_t (*tex)[SGX544_TEX_WORDS],
          const uint64_t *tex_fprint, const uint64_t *sa_fprint)
{
   const struct sgx_pipe_shader *vs = ctx->vs;
   const uint32_t flat = ctx->fs->flat544 ? vs->flat_inputs : 0;
   const unsigned per = ctx->prim544 == SGXWS_POINTS  ? 1
                        : ctx->prim544 == SGXWS_LINES ? SGX544_FLAT_LINE_VERTS
                                                      : SGX544_FLAT_TRIANGLE_VERTS;
   const uint32_t record = vs->spill_slot ? vs->vary->mem_dwords * sizeof(uint32_t) : 0;
   const uint32_t prim_bytes = align(per * record, SGX2_VARY_MEM_UNIT_BYTES);
   const bool first = ctx->rasterizer && ctx->rasterizer->base.flatshade_first;
   unsigned attrs = vs->prog.attr_dwords / VEC4_DWORDS, count = dr->count, n_list, chunk;
   const void *idx = NULL;
   float *verts = NULL;

   if (!record && ((!flat && !vs->line_start_slot544) || ctx->prim544 == SGXWS_POINTS))
      return false;
   if (!u_trim_pipe_prim(info->mode, &count))
      return true; /* no primitive */
   n_list = sgx_expanded_count(info->mode, count);
   if (info->index_size) {
      idx = info->has_user_indices ? info->index.user
                                   : sgx_resource(info->index.resource)->data;
      if (!idx)
         return true;
      idx = (const uint8_t *)idx + (size_t)dr->start * info->index_size;
   }
   /* whole primitives a piece, within the hardware's vertex limit */
   chunk = SGXWS_MAX_INDICES / per * per;
   if (record)
      chunk = MIN2(chunk, SGX544_VARY_SEGMENT_BYTES / prim_bytes * per);
   verts = malloc((size_t)MIN2(n_list, chunk) * attrs * VEC4_DWORDS * sizeof(float));
   if (!verts)
      return true;
   for (unsigned base = 0, n; base < n_list; base += n) {
      uint32_t records = 0;

      n = MIN2(chunk, n_list - base);
      if (record) {
         n = per * sgx544_vary_mem_room(ctx, n / per, prim_bytes, &records);
         if (!n) {
            SGX_DBG(DRAW, "SGX544: no memory for a draw's varyings\n");
            break;
         }
      }

      for (unsigned i = 0; i < n; i++) {
         const unsigned li = base + i;
         const unsigned prov = li - li % per + (first ? 0 : per - 1);
         const unsigned seq = sgx_expanded_vertex(info->mode, li, n_list);
         const unsigned pseq = sgx_expanded_vertex(info->mode, prov, n_list);
         const unsigned v = info->index_size ? index_at(info, idx, seq) + dr->index_bias
                                             : dr->start + seq;
         const unsigned pv = info->index_size ? index_at(info, idx, pseq) + dr->index_bias
                                              : dr->start + pseq;

         for (unsigned k = 0; k < attrs; k++)
            fetch_attr(ctx, k, flat >> k & 1 ? pv : v, verts + (i * attrs + k) * VEC4_DWORDS);
         if (vs->line_start_slot544)
            verts[(i * attrs + vs->line_start_slot544 - 1) * VEC4_DWORDS] = li % per == 0;
         if (record) {
            /* (the provoking vertex is the primitive's first or its last) */
            const unsigned corner = first ? i % per : (i + 1) % per;

            verts[(i * attrs + vs->spill_slot - 1) * VEC4_DWORDS] =
               uif(records + i / per * prim_bytes + corner * record + corner);
         }
      }
      draw_submit(ctx, (const uint32_t *)verts, n, NULL, 0, NULL, tex, tex_fprint, sa_fprint);
   }
   free(verts);
   return true;
}

/* Desktop GL's quads, quad strips and polygons: no such VDM primitive, so each is a triangle
 * list's draw (sgx_prim_expand: a quad's two triangles both end on its last vertex, GL's
 * provoking vertex), as strips and fans are */
static bool
draw544_as_triangles(enum mesa_prim mode)
{
   return mode == MESA_PRIM_QUADS || mode == MESA_PRIM_QUAD_STRIP || mode == MESA_PRIM_POLYGON;
}

/* glPolygonMode: how this draw's polygons are drawn, PIPE_POLYGON_MODE_FILL when they are filled (or
 * it draws none). The hardware has no such mode known, so a line or point mode is a draw of the
 * edges or the vertices (draw_unfilled). The mode is the visible face's: with both faces visible
 * and modes of their own the facing would be needed on the CPU, and the draw is filled. */
static unsigned
draw544_polygon_mode(struct sgx_context *ctx, enum mesa_prim mode)
{
   const struct pipe_rasterizer_state *rs = ctx->rasterizer ? &ctx->rasterizer->base : NULL;

   if (!rs || u_reduced_prim(mode) != MESA_PRIM_TRIANGLES ||
       (rs->fill_front == PIPE_POLYGON_MODE_FILL && rs->fill_back == PIPE_POLYGON_MODE_FILL))
      return PIPE_POLYGON_MODE_FILL;
   if (rs->cull_face != PIPE_FACE_NONE && !ctx->warned_fill)
      fprintf(stderr, "sgx: SGX544: glPolygonMode with culling: the culled faces' edges or "
                      "vertices are drawn too\n");
   else if (rs->cull_face == PIPE_FACE_NONE && rs->fill_front != rs->fill_back && !ctx->warned_fill)
      fprintf(stderr, "sgx: SGX544: glPolygonMode with a mode a face: drawn filled\n");
   if (rs->cull_face != PIPE_FACE_NONE || rs->fill_front != rs->fill_back)
      ctx->warned_fill = true;
   if (rs->cull_face == PIPE_FACE_FRONT)
      return rs->fill_back;
   if (rs->cull_face == PIPE_FACE_BACK)
      return rs->fill_front;
   return rs->fill_front == rs->fill_back ? rs->fill_front : PIPE_POLYGON_MODE_FILL;
}

/* a filled draw in a line or point mode: a line list of its polygons' edges (sgx_prim_edges), or
 * its vertices as points, drawn as any such list */
static void draw544_pass(struct sgx_context *ctx, const struct pipe_draw_info *info,
                         unsigned drawid_offset, const struct pipe_draw_indirect_info *indirect,
                         const struct pipe_draw_start_count_bias *draws, unsigned num_draws);

static void
draw_unfilled(struct sgx_context *ctx, const struct pipe_draw_info *info, unsigned drawid_offset,
              const struct pipe_draw_start_count_bias *draws, unsigned num_draws, unsigned fill)
{
   for (unsigned i = 0; i < num_draws; i++) {
      struct pipe_draw_info list_info = *info;
      struct pipe_draw_start_count_bias dr = draws[i];
      uint32_t *list = NULL;

      if (!u_trim_pipe_prim(info->mode, &dr.count))
         continue;
      if (fill == PIPE_POLYGON_MODE_LINE) {
         const void *idx = NULL;
         unsigned n = sgx_prim_edges(info->mode, dr.count, NULL);

         if (info->index_size) {
            idx = info->has_user_indices ? info->index.user
                                         : sgx_resource(info->index.resource)->data;
            if (!idx)
               continue;
            idx = (const uint8_t *)idx + (size_t)dr.start * info->index_size;
         }
         list = n ? malloc((size_t)n * sizeof(*list)) : NULL;
         if (!list)
            continue;
         sgx_prim_edges(info->mode, dr.count, list);
         for (unsigned k = 0; k < n; k++)
            list[k] = info->index_size ? index_at(info, idx, list[k]) + dr.index_bias
                                       : dr.start + list[k];
         list_info.mode = MESA_PRIM_LINES;
         list_info.index_size = sizeof(*list);
         list_info.has_user_indices = true;
         list_info.index.user = list;
         dr = (struct pipe_draw_start_count_bias){.start = 0, .count = n};
      } else {
         list_info.mode = MESA_PRIM_POINTS;
      }
      ctx->unfilled544 = fill;
      draw544_pass(ctx, &list_info, drawid_offset + i, NULL, &dr, 1);
      ctx->unfilled544 = PIPE_POLYGON_MODE_FILL;
      free(list);
   }
}

/* Bring-up: at most SGX_CAPTURE_VERTS vertices a capture draw, and with SGX_CAPTURE_RENDERS a render of
 * its own for each (a draw of 65535 stopped the TA, sgx544-a31.md "Transform feedback") */
#define CAPTURE_VERTS_ENV   "SGX_CAPTURE_VERTS"
#define CAPTURE_RENDERS_ENV "SGX_CAPTURE_RENDERS"

/* the pieces of a capture: the vertices gathered so far, drawn when there are SGXWS_MAX_INDICES */
static void
capture_submit(struct sgx_context *ctx, const float *verts, unsigned n)
{
   uint32_t tex[SGXWS_544_SAMPLES_MAX][SGX544_TEX_WORDS] = {0};
   uint64_t tex_fprint[SGXWS_544_SAMPLES_MAX] = {0};
   uint64_t sa_fprint[SGXWS_544_SA_READS_MAX] = {0};

   if (n)
      draw_submit(ctx, (const uint32_t *)verts, n, NULL, 0, NULL, tex, tex_fprint, sa_fprint);
}

/* one capture program's pass over the first total vertices of the draws' whole primitives, as points;
 * false when its program could not be made */
static bool
capture_pass(struct sgx_context *ctx, struct sgx_pipe_shader *cvs, const struct pipe_draw_info *info,
             const struct pipe_draw_start_count_bias *draws, unsigned num_draws, const void *idx,
             const unsigned stride[PIPE_MAX_SO_BUFFERS], uint64_t total)
{
   struct sgx_pipe_shader *pfs;
   unsigned n = 0, done = 0;
   float *verts;

   ctx->vs = cvs;
   ctx->fs = ctx->capture_fs544;
   if (!(pfs = sgx_usse2_specialize_fs(ctx, ctx->fs)))
      return false;
   ctx->fs = pfs;
   if (!sgx_usse2_specialize(ctx, cvs))
      return false;

   const unsigned attrs = cvs->prog.attr_dwords / VEC4_DWORDS;
   const unsigned verts_max =
      CLAMP(debug_get_num_option(CAPTURE_VERTS_ENV, SGXWS_MAX_INDICES), 1, SGXWS_MAX_INDICES);
   const unsigned room = MIN2(total, verts_max);

   if (!(verts = malloc((size_t)room * attrs * VEC4_DWORDS * sizeof(float))))
      return false;
   for (unsigned inst = 0; inst < info->instance_count; inst++) {
      ctx->instance = inst;
      for (unsigned i = 0; i < num_draws && done < total; i++) {
         const struct pipe_draw_start_count_bias *dr = &draws[i];
         unsigned count = dr->count, n_list;

         if (!u_trim_pipe_prim(info->mode, &count))
            continue;
         n_list = sgx_expanded_count(info->mode, count);
         for (unsigned li = 0; li < n_list && done < total; li++) {
            const unsigned seq = dr->start + sgx_expanded_vertex(info->mode, li, n_list);
            const unsigned v = idx ? index_at(info, idx, seq) + dr->index_bias : seq;
            float *out = verts + (size_t)n * attrs * VEC4_DWORDS;

            for (unsigned k = 0; k < attrs; k++, out += VEC4_DWORDS) {
               /* (the slots after the addresses' are the driver's own: the vertex's IDs) */
               if (k + 1 != cvs->capture_slot544) {
                  fetch(ctx, k, k + 1 < cvs->capture_slot544 ? cvs->capture_attr544[k] : k, v, out);
                  continue;
               }
               uint32_t addr[VEC4_DWORDS] = {0};

               for (unsigned b = 0; b < PIPE_MAX_SO_BUFFERS; b++)
                  if (stride[b])
                     addr[b] = sgx_so_target(ctx->so_targets[b])->bo.va +
                               sgx_so_target(ctx->so_targets[b])->written + done * stride[b];
               memcpy(out, addr, sizeof(addr));
            }
            done++;
            if (++n == room) {
               capture_submit(ctx, verts, n);
               if (debug_get_bool_option(CAPTURE_RENDERS_ENV, false))
                  sgx_finish(ctx);
               n = 0;
            }
         }
      }
   }
   capture_submit(ctx, verts, n);
   free(verts);
   return true;
}

/*
 * Transform feedback: the draws' vertices through the vertex program's capture form
 * (sgx_program.c sgx_capture544; a pass each when it takes several), as a list of points outside the view, one for each vertex of each
 * whole primitive in order, then their bytes into the buffers' own memory, where everything that
 * reads a buffer looks. The draws are drawn after it as any others. A primitive that doesn't fit in
 * every buffer is not captured, nor one after it.
 */
static void
capture_draws(struct sgx_context *ctx, const struct pipe_draw_info *info,
              const struct pipe_draw_start_count_bias *draws, unsigned num_draws)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   struct sgx_pipe_shader *vs = ctx->vs, *fs = ctx->fs;
   struct sgx_pipe_shader *cvs = sgx_capture544(ctx, vs);
   const enum mesa_prim reduced = u_reduced_prim(info->mode);
   const unsigned per = mesa_vertices_per_prim(reduced);
   const uint32_t prim544 = ctx->prim544;
   unsigned stride[PIPE_MAX_SO_BUFFERS] = {0};
   uint64_t total = 0, fits = UINT32_MAX;
   const void *idx = NULL;

   for (unsigned i = 0; i < num_draws; i++) {
      unsigned count = draws[i].count;

      if (u_trim_pipe_prim(info->mode, &count))
         total += (uint64_t)sgx_expanded_count(info->mode, count) * info->instance_count;
   }
   ctx->xfb_prims_generated += total / per;
   if (!ctx->capture_fs544)
      ctx->capture_fs544 = util_make_empty_fragment_shader(&ctx->base);
   if (!cvs || !ctx->capture_fs544) {
      if (!ctx->warned_capture)
         fprintf(stderr, "sgx: SGX544: transform feedback is not captured (no program for it)\n");
      ctx->warned_capture = true;
      return;
   }
   for (unsigned b = 0; b < PIPE_MAX_SO_BUFFERS; b++) {
      struct pipe_stream_output_target *t = b < ctx->num_so_targets ? ctx->so_targets[b] : NULL;

      stride[b] = vs->xfb_stride[b] * sizeof(uint32_t);
      if (!stride[b])
         continue;
      if (!t)
         return;
      struct sgx_so_target *so = sgx_so_target(t);

      fits = MIN2(fits, (t->buffer_size > so->written ? t->buffer_size - so->written : 0) / stride[b]);
      if (!sgxws_bo_valid(&so->bo) &&
          sgxws_bo_alloc(screen->dev, &so->bo, SGXWS_MEM_VERTEX, align(t->buffer_size, CAPTURE_ALIGN),
                         CAPTURE_ALIGN))
         return;
   }
   if (info->index_size) {
      idx = info->has_user_indices ? info->index.user : sgx_resource(info->index.resource)->data;
      if (!idx)
         return;
   }
   total = MIN2(total, fits / per * per);
   if (!total)
      return;

   /* the state a point outside the view still depends on: no clip planes or stipple of the
    * application's, which make a pixel program that discards */
   struct sgx_rasterizer raster = {0}, *bound_raster = ctx->rasterizer;
   struct sgx_query *occlusion = ctx->occlusion;

   raster.base.point_size = 1.0f;
   raster.base.line_width = 1.0f;
   raster.base.depth_clip_near = raster.base.depth_clip_far = true;
   ctx->rasterizer = &raster;
   ctx->occlusion = NULL;
   ctx->prim544 = SGXWS_POINTS;
   ctx->base_instance = info->start_instance;
   bool made = true;

   for (; cvs && made; cvs = cvs->capture_next544)
      made = capture_pass(ctx, cvs, info, draws, num_draws, idx, stride, total);
   if (!made && !ctx->warned_capture) {
      fprintf(stderr, "sgx: SGX544: transform feedback is not captured (its program did not "
                      "compile)\n");
      ctx->warned_capture = true;
   }
   ctx->instance = ctx->base_instance = 0;
   ctx->rasterizer = bound_raster;
   ctx->occlusion = occlusion;
   ctx->vs = vs;
   ctx->fs = fs;
   ctx->prim544 = prim544;
   if (!made)
      return;
   sgx_finish(ctx);
   for (unsigned b = 0; b < PIPE_MAX_SO_BUFFERS; b++) {
      if (!stride[b])
         continue;
      struct sgx_so_target *so = sgx_so_target(ctx->so_targets[b]);
      struct sgx_resource *res = sgx_resource(so->base.buffer);

      memcpy((uint8_t *)res->data + so->base.buffer_offset + so->written,
             (const uint8_t *)so->bo.map + so->written, total * stride[b]);
      so->written += total * stride[b];
      /* (its device copy and its kept index range are old now) */
      sgx_buffer_written(ctx, res);
   }
   ctx->xfb_prims_written += total / per;
}

/* one color buffer's pass of a draw (ctx->rt_index, sgx_draw544_vbo) */
static void
draw544_pass(struct sgx_context *ctx, const struct pipe_draw_info *info,
             unsigned drawid_offset, const struct pipe_draw_indirect_info *indirect,
             const struct pipe_draw_start_count_bias *draws, unsigned num_draws)
{
   uint32_t tex[SGXWS_544_SAMPLES_MAX][SGX544_TEX_WORDS];
   uint64_t tex_fprint[SGXWS_544_SAMPLES_MAX] = {0};
   uint64_t sa_fprint[SGXWS_544_SA_READS_MAX] = {0};

   if (indirect ||
       (info->mode != MESA_PRIM_TRIANGLES && info->mode != MESA_PRIM_TRIANGLE_STRIP &&
        info->mode != MESA_PRIM_TRIANGLE_FAN && info->mode != MESA_PRIM_POINTS &&
        info->mode != MESA_PRIM_LINES && info->mode != MESA_PRIM_LINE_STRIP &&
        info->mode != MESA_PRIM_LINE_LOOP && !draw544_as_triangles(info->mode))) {
      if (!ctx->warned_prim)
         fprintf(stderr, "sgx: SGX544: only direct triangles, lines and points are drawn "
                         "yet (%s)\n", u_prim_name(info->mode));
      ctx->warned_prim = true;
      return;
   }
   /* the buffer textures' device copies the programs' words name (sgx_program_usse2.c
    * tbo_slot_words), marked read by the kicks of this pass's draws (draw_submit) */
   ctx->n_draw_tbos = 0;
   ctx->tbo_failed = false;
   /* the list the draw becomes: triangles, lines (strips and loops expanded, draw_prim) or
    * points */
   enum mesa_prim reduced = u_reduced_prim(info->mode);

   ctx->prim544 = reduced == MESA_PRIM_POINTS ? SGXWS_POINTS
                  : reduced == MESA_PRIM_LINES ? SGXWS_LINES
                                               : SGXWS_TRIANGLES;
   /* (not draw_unfilled's lists, nor a later color buffer's pass) */
   if (ctx->vs && ctx->unfilled544 == PIPE_POLYGON_MODE_FILL && !ctx->rt_later_pass) {
      if (ctx->num_so_targets && (ctx->vs->capture_nir544 || ctx->vs->capture544))
         capture_draws(ctx, info, draws, num_draws);
      else
         for (unsigned i = 0; i < num_draws; i++)
            ctx->xfb_prims_generated +=
               (uint64_t)u_decomposed_prims_for_vertices(info->mode, draws[i].count) *
               info->instance_count;
   }
   if (ctx->rasterizer && ctx->rasterizer->base.rasterizer_discard)
      return;
   /* (a program that failed for this draw's values or textures keeps its key, and is made again
    * below when they change: sgx_usse2_specialize) */
   if (!ctx->vs || !ctx->fs || (ctx->vs->kind != SGX_SHADER_COMPILED && !ctx->vs->spec.key) ||
       (ctx->fs->kind != SGX_SHADER_COMPILED && !ctx->fs->spec.key)) {
      SGX_DBG(DRAW, "SGX544: a draw without both programs compiled for USSE2: not drawn\n");
      return;
   }
   /* both faces culled: no triangle is drawn, and the hardware is not asked
    * (sgx544-a31.md round 36); lines and points are not culled */
   if (ctx->prim544 == SGXWS_TRIANGLES && ctx->rasterizer &&
       ctx->rasterizer->base.cull_face == PIPE_FACE_FRONT_AND_BACK)
      return;
   const unsigned fill = draw544_polygon_mode(ctx, info->mode);

   if (fill != PIPE_POLYGON_MODE_FILL) {
      draw_unfilled(ctx, info, drawid_offset, draws, num_draws, fill);
      return;
   }
   /* the programs, made for this draw's uniform values (the draws have no
    * SA load: per-value immediates): sgx_usse2_specialize. The vertex
    * program hands the TA clip coordinates; the TA's viewport group maps
    * them (sgx544-a31.md round 36) */
   uint64_t ht = (sgx_drv_debug2 & SGX_DEBUG2_HOST_TIME) ? os_time_get_nano() : 0;
   /* the pixel program is the bound one's variant for the draw's shape (its texture words but
    * the bases, blend state and flags: sgx_usse2_specialize_fs), ctx->fs until the draw is
    * recorded, and the vertex program is made for its varyings */
   struct sgx_pipe_shader *bound_fs = ctx->fs;
   struct sgx_pipe_shader *fs = sgx_usse2_specialize_fs(ctx, bound_fs);

   if (!fs && ctx->inplace_units && bound_fs->nir) {
      /* a program too large with the addresses worked out in it: from the sampled copies, as before */
      uint32_t units = ctx->inplace_units;

      ctx->inplace_units = 0;
      u_foreach_bit (u, units)
         sgx_resource_zls_for_sampling(ctx, sgx_resource(ctx->views[u]->texture));
      fs = sgx_usse2_specialize_fs(ctx, bound_fs);
   }
   if (fs)
      ctx->fs = fs;
   bool made = fs && sgx_usse2_specialize(ctx, ctx->vs);

   if (ht) {
      uint64_t now = os_time_get_nano();

      sgxws_host_time_add(ctx->hw, SGXWS_HOST_PHASE_DRAW_PROGRAMS, now - ht);
      ht = now;
   }
   if (!made) {
      SGX_DBG(DRAW, "SGX544: a program could not be made for this draw's values: not "
                    "drawn\n");
      ctx->fs = bound_fs;
      return;
   }
   if (ctx->tbo_failed) {
      SGX_DBG(DRAW, "SGX544: no device copy of a buffer texture: not drawn\n");
      ctx->fs = bound_fs;
      return;
   }
   /* a line drawn by a discarding program locked the SGX545's 3D up (STATE.md "Lines and
    * points"), and nothing says the SGX544 is different: not drawn. (Most keep the tile's color
    * instead and don't come here; those that write stencil do) */
   if (ctx->prim544 != SGXWS_TRIANGLES && ctx->fs->discards544) {
      if (!ctx->warned_prim)
         fprintf(stderr, "sgx: SGX544: lines or points of a discarding pixel program are "
                         "not drawn\n");
      ctx->warned_prim = true;
      ctx->fs = bound_fs;
      return;
   }
   /* the pixel program's hoisted uniform expressions, for this draw's values */
   sgx_usse2_hoist_values(ctx, ctx->fs);
   made = !ctx->fs->prog.n_sample544 || sample_words(ctx, ctx->fs, tex, tex_fprint);
   if (ht)
      sgxws_host_time_add(ctx->hw, SGXWS_HOST_PHASE_DRAW_TEXTURES, os_time_get_nano() - ht);
   if (!made) {
      ctx->fs = bound_fs;
      return;
   }
   {
      unsigned n_reads = ctx->fs->prog.n_sa544 / SGXWS_544_SA_READ_WORDS;

      for (unsigned j = 0; j < n_reads && j < SGXWS_544_SA_READS_MAX; j++)
         sa_fprint[j] = sgx544_unit_fprint(ctx, ctx->fs->prog.sa544_unit[j]);
   }
   /* Instancing: one draw per instance, as the SGX545's (sgx_draw_vbo): its instanced elements
    * gathered on the CPU for it (fetch), the same programs (gl_InstanceID is an
    * input as well, id_attr) */
   if (tskip_on())
      tskip_base(ctx, info);
   ctx->base_instance = info->start_instance;
   for (unsigned inst = 0; inst < info->instance_count; inst++) {
      ctx->instance = inst;
      for (unsigned i = 0; i < num_draws; i++) {
         const struct pipe_draw_start_count_bias *dr = &draws[i];

         if (tskip_on())
            tskip_range(ctx, inst, dr);
         if (draw_flat(ctx, info, dr, tex, tex_fprint, sa_fprint))
            continue;
         if (info->mode == MESA_PRIM_TRIANGLE_STRIP || info->mode == MESA_PRIM_TRIANGLE_FAN ||
             info->mode == MESA_PRIM_LINE_STRIP || info->mode == MESA_PRIM_LINE_LOOP ||
             draw544_as_triangles(info->mode)) {
            unsigned count = dr->count;

            if (count > SGXWS_MAX_INDICES ||
                (u_trim_pipe_prim(info->mode, &count) &&
                 sgx_expanded_count(info->mode, count) > SGXWS_MAX_INDICES))
               draw_split(ctx, info, dr, tex, tex_fprint, sa_fprint);
            else
               draw_prim(ctx, info, dr, tex, tex_fprint, sa_fprint);
         } else if (dr->count > SGXWS_MAX_INDICES) {
            draw_split(ctx, info, dr, tex, tex_fprint, sa_fprint);
         } else {
            draw_one(ctx, info, dr, tex, tex_fprint, sa_fprint);
         }
      }
   }
   ctx->instance = ctx->base_instance = 0;
   ctx->fs = bound_fs;
}

/* whether a pixel shader writes color buffer t (gl_FragColor writes them all) */
static bool
fs_writes_buffer(const struct sgx_pipe_shader *fs, unsigned t)
{
   const nir_shader *nir = fs ? fs->nir : NULL;

   if (!nir)
      return t == 0;
   return nir->info.outputs_written &
          (BITFIELD64_BIT(FRAG_RESULT_COLOR) | BITFIELD64_BIT(FRAG_RESULT_DATA0 + t));
}

/* the color mask of color buffer t (one blend state for them all) */
static unsigned
buffer_mask(const struct sgx_context *ctx, unsigned t)
{
   if (ctx->quad_rt544)
      return ctx->quad_rt544 == t + 1 ? ctx->quad_mask544 : 0;
   return ctx->blend ? ctx->blend->base.rt[sgx_blend_rt(ctx->blend, t)].colormask : PIPE_MASK_RGBA;
}

/*
 * A draw on the SGX544. Its end-of-tile task stores one target, so a draw into several color
 * buffers is a pass a buffer, as the SGX545's (sgx_draw.c sgx_draw_vbo): each pass begins a
 * render into its buffer (sgx_draw_begin_frame's target switch), its pixel shader the one with
 * that buffer's output as its color (sgx_usse2_mrt_variant). A target of 32-bit words of more
 * than one channel (sgx544_rt_words) is a pass a channel the same way, into its plane
 * (ctx->rt_plane), the program handing over that channel's word. The first pass tests and writes
 * depth and stencil; the later ones test depth EQUAL and write neither (build_state's
 * rt_later_pass), and capture nothing. A buffer the shader does not write, or a channel masked
 * off, is left as it is.
 */
void
sgx_draw544_vbo(struct sgx_context *ctx, const struct pipe_draw_info *info,
                unsigned drawid_offset, const struct pipe_draw_indirect_info *indirect,
                const struct pipe_draw_start_count_bias *draws, unsigned num_draws)
{
   const unsigned targets = MAX2(ctx->framebuffer.nr_cbufs, 1);
   struct sgx_pipe_shader *st_fs = ctx->fs;
   bool drawn = false;

   for (unsigned t = 0; t < targets; t++) {
      const struct pipe_surface *cb = t < ctx->framebuffer.nr_cbufs ? &ctx->framebuffer.cbufs[t]
                                                                    : NULL;
      const unsigned planes = cb && cb->texture ? sgx544_rt_words(cb->format) : 0;

      /* (a draw that reaches no buffer still runs once, for depth, stencil and its capture) */
      if (targets > 1 && (!cb || !cb->texture || !fs_writes_buffer(st_fs, t) ||
                          (ctx->quad_rt544 && ctx->quad_rt544 != t + 1)) &&
          (drawn || t + 1 < targets))
         continue;
      struct sgx_pipe_shader *fs = st_fs ? sgx_usse2_mrt_variant(ctx, st_fs, t) : NULL;

      if (st_fs && !fs)
         continue;
      /* (a packed texel's word has two of the channels: sgx544_rt_packing) */
      const unsigned per_word = planes > 1 && sgx544_rt_packing(cb->format) ? 2 : 1;

      for (unsigned c = 0; c < MAX2(planes, 1); c++) {
         if (planes > 1 && !(buffer_mask(ctx, t) >> (c * per_word) & BITFIELD_MASK(per_word)) &&
             (drawn || c + 1 < planes))
            continue;
         ctx->rt_index = t;
         ctx->rt_plane = planes > 1 ? c : 0;
         ctx->rt_later_pass = drawn;
         ctx->fs = fs;
         draw544_pass(ctx, info, drawid_offset, indirect, draws, num_draws);
         drawn = true;
      }
   }
   ctx->fs = st_fs;
   ctx->rt_index = 0;
   ctx->rt_plane = 0;
   ctx->rt_later_pass = false;
}

/*
 * glClear's stencil on the SGX544. The render's background clears color and depth, and no
 * background stencil is known on this core, so the stencil is cleared by a quad over the
 * target, as the SGX545's clear object does it (STATE.md "ISPC": ALWAYS, REPLACE with the
 * value as the reference, write mask 0xff): the blitter's depth-keeping stencil clear, whose
 * draw writes no color (ISP A's no-color bit) and tests no depth. The frame's background
 * stays as it is: a later color or depth clear doesn't start a render after it
 * (sgxws_544_clear).
 *
 * A color or depth clear after draws whose order matters ends the render (sgxws_544_clear),
 * and a render keeps no stencil (nor depth) from the one before: with a stencil buffer the
 * driver clears them as this quad too (clear_one), so the stencil stays.
 */
void
sgx544_clear_quad(struct sgx_context *ctx, unsigned buffers, const union pipe_color_union *color,
                  double depth, unsigned stencil)
{
   struct pipe_scissor_state scissor = ctx->scissor;

   if (!ctx->blitter || !ctx->framebuffer.width || !ctx->framebuffer.height)
      return;
   util_blitter_save_vertex_buffers(ctx->blitter, ctx->vertex_buffers, ctx->num_vertex_buffers);
   util_blitter_save_vertex_elements(ctx->blitter, ctx->velems);
   util_blitter_save_vertex_shader(ctx->blitter, ctx->vs);
   util_blitter_save_so_targets(ctx->blitter, ctx->num_so_targets, ctx->so_targets,
                                MESA_PRIM_UNKNOWN);
   util_blitter_save_rasterizer(ctx->blitter, ctx->rasterizer);
   util_blitter_save_viewport(ctx->blitter, &ctx->viewport);
   util_blitter_save_scissor(ctx->blitter, &scissor);
   util_blitter_save_fragment_shader(ctx->blitter, ctx->fs);
   util_blitter_save_blend(ctx->blitter, ctx->blend);
   util_blitter_save_depth_stencil_alpha(ctx->blitter, ctx->dsa);
   util_blitter_save_stencil_ref(ctx->blitter, &ctx->stencil_ref);
   util_blitter_save_sample_mask(ctx->blitter, ctx->sample_mask, 0);
   util_blitter_save_fragment_constant_buffer_slot(ctx->blitter,
                                                   &ctx->constants[MESA_SHADER_FRAGMENT]);
   util_blitter_save_render_condition(ctx->blitter, (struct pipe_query *)ctx->cond_query,
                                      ctx->cond_cond, ctx->cond_mode);
   SGX_DBG(DRAW, "SGX544: clear %#x (depth %.3f, stencil %u) as a quad\n", buffers, depth,
           stencil & SGX544_STENCIL_MAX);
   /* (the blitter's program writes every color buffer) */
   if ((buffers & PIPE_CLEAR_COLOR0) && !ctx->quad_rt544) {
      ctx->quad_rt544 = ctx->rt_index + 1;
      ctx->quad_mask544 = PIPE_MASK_RGBA;
   }
   util_blitter_clear(ctx->blitter, ctx->framebuffer.width, ctx->framebuffer.height, 1, buffers,
                      color, depth, stencil & SGX544_STENCIL_MAX, false);
   ctx->quad_rt544 = 0;
}

void
sgx544_clear_quad_masked(struct sgx_context *ctx, const union pipe_color_union *color, unsigned mask)
{
   ctx->quad_rt544 = ctx->rt_index + 1;
   ctx->quad_mask544 = mask;
   sgx544_clear_quad(ctx, PIPE_CLEAR_COLOR0, color, 0.0, 0);
   ctx->quad_rt544 = 0;
}
