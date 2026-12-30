/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <math.h>
#include <stdlib.h>

#include "util/box.h"
#include "util/format/u_format.h"
#include "util/os_time.h"
#include "util/u_debug.h"
#include "util/u_framebuffer.h"
#include "util/u_helpers.h"
#include "util/u_inlines.h"
#include "util/u_memory.h"
#include "util/u_sampler.h"
#include "util/u_surface.h"
#include "pipe/p_shader_tokens.h"
#include "tgsi/tgsi_text.h"

#include "sgx_context.h"
#include "sgx_core.h"
#include "sgx_resource.h"
#include "sgx_screen.h"
#include "sgx_texture.h"
#include "sgx_tex544.h"

/* A blend factor as a sop2 selector (sgxws_bsel), s1 the shader's color and
 * s2 the tile's; -1 for the constant and dual-source factors (the selectors
 * those go through blend_bfactor).  Without alpha in the color buffer its
 * alpha reads as 1. */
static int
blend_sel(enum pipe_blendfactor f, bool alpha, bool dst_alpha)
{
   int s;

   switch (f) {
   case PIPE_BLENDFACTOR_ZERO:
      s = SGXWS_BS_ZERO;
      break;
   case PIPE_BLENDFACTOR_ONE:
      s = SGXWS_BS_ZERO | SGXWS_BS_INV;
      break;
   case PIPE_BLENDFACTOR_SRC_COLOR:
      s = alpha ? SGXWS_BS_S1A : SGXWS_BS_S1;
      break;
   case PIPE_BLENDFACTOR_INV_SRC_COLOR:
      s = (alpha ? SGXWS_BS_S1A : SGXWS_BS_S1) | SGXWS_BS_INV;
      break;
   case PIPE_BLENDFACTOR_SRC_ALPHA:
      s = SGXWS_BS_S1A;
      break;
   case PIPE_BLENDFACTOR_INV_SRC_ALPHA:
      s = SGXWS_BS_S1A | SGXWS_BS_INV;
      break;
   case PIPE_BLENDFACTOR_DST_COLOR:
      s = alpha ? SGXWS_BS_S2A : SGXWS_BS_S2;
      break;
   case PIPE_BLENDFACTOR_INV_DST_COLOR:
      s = (alpha ? SGXWS_BS_S2A : SGXWS_BS_S2) | SGXWS_BS_INV;
      break;
   case PIPE_BLENDFACTOR_DST_ALPHA:
      s = SGXWS_BS_S2A;
      break;
   case PIPE_BLENDFACTOR_INV_DST_ALPHA:
      s = SGXWS_BS_S2A | SGXWS_BS_INV;
      break;
   case PIPE_BLENDFACTOR_SRC_ALPHA_SATURATE:
      if (alpha)
         return SGXWS_BS_ZERO | SGXWS_BS_INV;
      return dst_alpha ? SGXWS_BS_ASAT : SGXWS_BS_ZERO; /* min(As, 1 - 1) */
   default:
      return -1;
   }
   if (!dst_alpha && (s & 7) == SGXWS_BS_S2A)
      s = (s & SGXWS_BS_INV) ^ SGXWS_BS_INV; /* 1 -> one, 1 - 1 -> zero */
   return s;
}

/* the selector with the sources traded (sop2 o0, o0, pa<c>) */
static int
blend_swap_sel(int s)
{
   static const uint8_t swap[] = {SGXWS_BS_ZERO, SGXWS_BS_S2, SGXWS_BS_S1,
                                  SGXWS_BS_S2A, SGXWS_BS_S1A};

   if ((s & 7) >= ARRAY_SIZE(swap))
      return -1; /* asat is min(s1.a, 1 - s2.a): not swappable */
   return swap[s & 7] | (s & SGXWS_BS_INV);
}

static bool
blend_op(enum pipe_blend_func func, uint8_t *op, bool *reverse)
{
   switch (func) {
   case PIPE_BLEND_ADD:
      *op = SGXWS_BOP_ADD;
      return true;
   case PIPE_BLEND_SUBTRACT:
      *op = SGXWS_BOP_SUB;
      return true;
   case PIPE_BLEND_REVERSE_SUBTRACT:
      *op = SGXWS_BOP_SUB;
      *reverse = true;
      return true;
   case PIPE_BLEND_MIN:
      *op = SGXWS_BOP_MIN;
      return true;
   case PIPE_BLEND_MAX:
      *op = SGXWS_BOP_MAX;
      return true;
   default:
      return false;
   }
}

static bool
blend_factor_constant(enum pipe_blendfactor f)
{
   return f == PIPE_BLENDFACTOR_CONST_COLOR ||
          f == PIPE_BLENDFACTOR_INV_CONST_COLOR ||
          f == PIPE_BLENDFACTOR_CONST_ALPHA ||
          f == PIPE_BLENDFACTOR_INV_CONST_ALPHA;
}

/* a factor of a constant-color blend (sgxws_bfactor); without alpha in the
 * color buffer its alpha reads as 1 */
static uint8_t
blend_bfactor(enum pipe_blendfactor f, bool dst_alpha)
{
   switch (f) {
   case PIPE_BLENDFACTOR_ONE:
      return SGXWS_BF_ONE;
   case PIPE_BLENDFACTOR_SRC_COLOR:
      return SGXWS_BF_SRC_COLOR;
   case PIPE_BLENDFACTOR_INV_SRC_COLOR:
      return SGXWS_BF_ONE_MINUS_SRC_COLOR;
   case PIPE_BLENDFACTOR_SRC_ALPHA:
      return SGXWS_BF_SRC_ALPHA;
   case PIPE_BLENDFACTOR_INV_SRC_ALPHA:
      return SGXWS_BF_ONE_MINUS_SRC_ALPHA;
   case PIPE_BLENDFACTOR_DST_ALPHA:
      return dst_alpha ? SGXWS_BF_DST_ALPHA : SGXWS_BF_ONE;
   case PIPE_BLENDFACTOR_INV_DST_ALPHA:
      return dst_alpha ? SGXWS_BF_ONE_MINUS_DST_ALPHA : SGXWS_BF_ZERO;
   case PIPE_BLENDFACTOR_DST_COLOR:
      return SGXWS_BF_DST_COLOR;
   case PIPE_BLENDFACTOR_INV_DST_COLOR:
      return SGXWS_BF_ONE_MINUS_DST_COLOR;
   case PIPE_BLENDFACTOR_SRC_ALPHA_SATURATE:
      return dst_alpha ? SGXWS_BF_SRC_ALPHA_SATURATE : SGXWS_BF_ZERO;
   case PIPE_BLENDFACTOR_CONST_COLOR:
      return SGXWS_BF_CONSTANT_COLOR;
   case PIPE_BLENDFACTOR_INV_CONST_COLOR:
      return SGXWS_BF_ONE_MINUS_CONSTANT_COLOR;
   case PIPE_BLENDFACTOR_CONST_ALPHA:
      return SGXWS_BF_CONSTANT_ALPHA;
   case PIPE_BLENDFACTOR_INV_CONST_ALPHA:
      return SGXWS_BF_ONE_MINUS_CONSTANT_ALPHA;
   default:
      return SGXWS_BF_ZERO;
   }
}

/* render target 0's blend as the color epilogue (sgxws_blend): sop2, or its
 * sopwm form with a constant factor; false when neither can express it */
static bool
blend_hw(const struct pipe_rt_blend_state *rt, bool dst_alpha, bool force_sopwm,
         struct sgxws_blend *b)
{
   bool rev_c = false, rev_a = false, min_c, min_a;
   int c1, c2, a1, a2;

   memset(b, 0, sizeof(*b));
   if (!blend_op(rt->rgb_func, &b->cop, &rev_c) ||
       !blend_op(rt->alpha_func, &b->aop, &rev_a))
      return false;
   /* MIN and MAX take no factors */
   min_c = b->cop >= SGXWS_BOP_MIN;
   min_a = b->aop >= SGXWS_BOP_MIN;
   if (force_sopwm ||
       (!min_c && (blend_factor_constant(rt->rgb_src_factor) ||
                   blend_factor_constant(rt->rgb_dst_factor))) ||
       (!min_a && (blend_factor_constant(rt->alpha_src_factor) ||
                   blend_factor_constant(rt->alpha_dst_factor)))) {
      /* dst - src reads r1, r0; a subtract on the other channel that runs
       * the other way gets its products in r0 and r1 traded */
      b->blend = 1;
      b->constant = 1;
      if (rev_c || rev_a) {
         b->swap = rev_c || b->cop != SGXWS_BOP_SUB;
         b->atrade = b->swap ? !rev_a && b->aop == SGXWS_BOP_SUB : rev_a;
      }
      b->fs =
         min_c ? SGXWS_BF_ONE : blend_bfactor(rt->rgb_src_factor, dst_alpha);
      b->fd =
         min_c ? SGXWS_BF_ONE : blend_bfactor(rt->rgb_dst_factor, dst_alpha);
      /* SRC_ALPHA_SATURATE's alpha is 1 */
      b->fsa =
         min_a || rt->alpha_src_factor == PIPE_BLENDFACTOR_SRC_ALPHA_SATURATE
            ? SGXWS_BF_ONE
            : blend_bfactor(rt->alpha_src_factor, dst_alpha);
      b->fda =
         min_a || rt->alpha_dst_factor == PIPE_BLENDFACTOR_SRC_ALPHA_SATURATE
            ? SGXWS_BF_ONE
            : blend_bfactor(rt->alpha_dst_factor, dst_alpha);
      return true;
   }
   c1 = min_c ? SGXWS_BS_ZERO | SGXWS_BS_INV
              : blend_sel(rt->rgb_src_factor, false, dst_alpha);
   c2 = min_c ? SGXWS_BS_ZERO | SGXWS_BS_INV
              : blend_sel(rt->rgb_dst_factor, false, dst_alpha);
   a1 = min_a ? SGXWS_BS_ZERO | SGXWS_BS_INV
              : blend_sel(rt->alpha_src_factor, true, dst_alpha);
   a2 = min_a ? SGXWS_BS_ZERO | SGXWS_BS_INV
              : blend_sel(rt->alpha_dst_factor, true, dst_alpha);
   if (c1 < 0 || c2 < 0 || a1 < 0 || a2 < 0)
      return false;
   if (rev_c || rev_a) {
      /* dst - src: the tile becomes s1.  A subtract on the other channel
       * would then run the wrong way; add, min and max don't care */
      if ((!rev_c && b->cop == SGXWS_BOP_SUB) ||
          (!rev_a && b->aop == SGXWS_BOP_SUB))
         return false;
      int t = c1;

      c1 = blend_swap_sel(c2);
      c2 = blend_swap_sel(t);
      t = a1;
      a1 = blend_swap_sel(a2);
      a2 = blend_swap_sel(t);
      if (c1 < 0 || c2 < 0 || a1 < 0 || a2 < 0)
         return false;
      b->swap = 1;
   }
   b->blend = 1;
   b->c1 = c1;
   b->c2 = c2;
   b->a1 = a1;
   b->a2 = a2;
   return true;
}

static void *
sgx_create_blend_state(struct pipe_context *pctx,
                       const struct pipe_blend_state *cso)
{
   struct sgx_blend *so = CALLOC_STRUCT(sgx_blend);

   if (!so)
      return NULL;
   so->base = *cso;
   for (unsigned r = 0; r < (cso->independent_blend_enable ? SGX_BLEND_RTS : 1);
        r++) {
      const struct pipe_rt_blend_state *rt = &cso->rt[r];

      if (!rt->blend_enable || cso->logicop_enable)
         continue;
      /* the sop2 form, or the sopwm one where sop2's selectors can't say it
       * (SRC_ALPHA_SATURATE with the sources traded) */
      for (unsigned i = 0; i < 2; i++)
         so->enable[r] = blend_hw(rt, i, false, &so->hw[r][i]) ||
                         blend_hw(rt, i, true, &so->hw[r][i]);
      so->enable[r] =
         so->enable[r] && so->hw[r][0].blend && so->hw[r][1].blend;
      if (!so->enable[r])
         fprintf(
            stderr,
            "sgx: blend (func %u/%u, factors %u %u %u %u) not drawn yet, drawing opaque\n",
            rt->rgb_func, rt->alpha_func, rt->rgb_src_factor,
            rt->rgb_dst_factor, rt->alpha_src_factor, rt->alpha_dst_factor);
   }
   return so;
}

static void
sgx_bind_blend_state(struct pipe_context *pctx, void *hwcso)
{
   /* (st binds the same again) */
   if ((void *)sgx_context(pctx)->blend != hwcso)
      sgx_spec_dirty(sgx_context(pctx));
   struct sgx_context *ctx = sgx_context(pctx);

   /* (a bind of the state already bound ends no memoized lookup) */
   if (ctx->blend != hwcso)
      ctx->fs_gen++;
   ctx->blend = hwcso;
}

static void *
sgx_create_rasterizer_state(struct pipe_context *pctx,
                            const struct pipe_rasterizer_state *cso)
{
   struct sgx_rasterizer *so = CALLOC_STRUCT(sgx_rasterizer);

   if (so)
      so->base = *cso;
   return so;
}

static void
sgx_bind_rasterizer_state(struct pipe_context *pctx, void *hwcso)
{
   /* (st binds the same again) */
   if ((void *)sgx_context(pctx)->rasterizer != hwcso)
      sgx_spec_dirty(sgx_context(pctx));
   struct sgx_context *ctx = sgx_context(pctx);
   struct sgx_rasterizer *rs = hwcso;

   /* the depth clamp is a program variant (sgx_fs_for, sgx_vs_for) */
   if ((ctx->rasterizer && !ctx->rasterizer->base.depth_clip_near) !=
       (rs && !rs->base.depth_clip_near)) {
      ctx->fs_gen++;
      ctx->vs_gen++;
   }
   ctx->rasterizer = rs;
}

static void *
sgx_create_dsa_state(struct pipe_context *pctx,
                     const struct pipe_depth_stencil_alpha_state *cso)
{
   struct sgx_dsa *so = CALLOC_STRUCT(sgx_dsa);

   if (so)
      so->base = *cso;
   return so;
}

static void
sgx_bind_dsa_state(struct pipe_context *pctx, void *hwcso)
{
   /* (st binds the same again) */
   if ((void *)sgx_context(pctx)->dsa != hwcso)
      sgx_spec_dirty(sgx_context(pctx));
   sgx_context(pctx)->dsa = hwcso;
}

static void
sgx_delete_state(struct pipe_context *pctx, void *hwcso)
{
   sgx_spec_dirty(sgx_context(pctx));
   struct sgx_context *ctx = sgx_context(pctx);

   /* (a state made at its address ends the lookups memoized before it: the
    * binds above compare addresses) */
   ctx->fs_gen++;
   ctx->vs_gen++;
   FREE(hwcso);
}

static void *
sgx_create_vertex_elements(struct pipe_context *pctx, unsigned num_elements,
                           const struct pipe_vertex_element *elements)
{
   struct sgx_vertex_elements *so = CALLOC_STRUCT(sgx_vertex_elements);

   if (!so)
      return NULL;
   so->num_elements = num_elements;
   memcpy(so->elements, elements, num_elements * sizeof(*elements));
   return so;
}

static void
sgx_bind_vertex_elements(struct pipe_context *pctx, void *hwcso)
{
   sgx_context(pctx)->velems = hwcso;
}

static void
sgx_set_vertex_buffers(struct pipe_context *pctx, unsigned count,
                       const struct pipe_vertex_buffer *vb)
{
   struct sgx_context *ctx = sgx_context(pctx);

   util_set_vertex_buffers_count(ctx->vertex_buffers, &ctx->num_vertex_buffers,
                                 vb, count);
}

static void
sgx_set_constant_buffer(struct pipe_context *pctx, mesa_shader_stage shader,
                        uint index, const struct pipe_constant_buffer *cb)
{
   struct sgx_context *ctx = sgx_context(pctx);
   struct pipe_constant_buffer *so =
      index == 0 ? &ctx->constants[shader]
      : index <= SGX_MAX_UBOS ? &ctx->ubos[shader][index - 1] /* block */
                              : NULL;

   if (!so)
      return;
   if (!cb) {
      pipe_resource_reference(&so->buffer, NULL);
      memset(so, 0, sizeof(*so));
      return;
   }
   pipe_resource_reference(&so->buffer, cb->buffer);
   so->buffer_offset = cb->buffer_offset;
   so->buffer_size = cb->buffer_size;
   so->user_buffer = cb->user_buffer;
}

static struct pipe_sampler_view *
sgx_create_sampler_view(struct pipe_context *pctx, struct pipe_resource *prsc,
                        const struct pipe_sampler_view *cso);

/* a swizzle through a 16-bit unorm format's own (R16: X001), for its rt8's
 * RGBX8, whose other channels hold whatever was rendered */
static unsigned
rt8_swizzle(enum pipe_format f, unsigned swz)
{
   if (swz > PIPE_SWIZZLE_W)
      return swz;
   /* (only a channel f has not is a constant: where the others lie in its texel is the twin's own) */
   const unsigned char has = util_format_description(f)->swizzle[swz];

   return has <= PIPE_SWIZZLE_W ? swz : has;
}

/* a view's format for a twin (sgx_resource.rt8: a blit's, a sampler view's, a color buffer's) where the
 * format it was given has no twin of its own: st's view of an sRGB resource with GL_FRAMEBUFFER_SRGB
 * off is the linear one (R8G8B8A8_UNORM for R8G8B8A8_SRGB), whose twin view is the twin's linear
 * format, not the twin's own sRGB one, which encoded every clear and draw */
static enum pipe_format
rt8_view_format(enum pipe_format given, const struct pipe_resource *twin)
{
   return util_format_is_srgb(given) ? twin->format : util_format_linear(twin->format);
}

/* a view of a texture with an rt8 (sgx_resource.rt8): the same view of that */
static struct pipe_sampler_view *
rt8_view(struct pipe_context *pctx, struct pipe_sampler_view *v)
{
   struct sgx_resource *r =
      v && v->texture && v->target != PIPE_BUFFER ? sgx_resource(v->texture)
                                                  : NULL;
   struct sgx_view *sv = (struct sgx_view *)v;

   /* a multisample texture: the same view of its samples' texture, which
    * texelFetch reads (lower_tex_ms) */
   if (r && r->ms) {
      if (!sv->rt8) {
         struct pipe_sampler_view t = *v;

         t.target = r->ms->target;
         t.u.tex.first_level = t.u.tex.last_level = 0;
         sv->rt8 = sgx_create_sampler_view(pctx, r->ms, &t);
      }
      return sv->rt8 ? sv->rt8 : v;
   }
   if (!r || !r->rt8)
      return v;
   if (!sv->rt8) {
      struct pipe_sampler_view t = *v;
      enum pipe_format f = sgx_rt8_format(sgx_screen(pctx->screen), v->format);

      t.format = f ? f : rt8_view_format(v->format, r->rt8);
      t.swizzle_r = rt8_swizzle(v->format, v->swizzle_r);
      t.swizzle_g = rt8_swizzle(v->format, v->swizzle_g);
      t.swizzle_b = rt8_swizzle(v->format, v->swizzle_b);
      t.swizzle_a = rt8_swizzle(v->format, v->swizzle_a);
      sv->rt8 = sgx_create_sampler_view(pctx, r->rt8, &t);
   }
   return sv->rt8 ? sv->rt8 : v;
}

/* the views bound when a texture got its rt8 */
static void
rt8_rebind(struct sgx_context *ctx)
{
   struct pipe_sampler_view **sets[] = {ctx->views, ctx->vs_views,
                                        ctx->gs_views};

   for (unsigned k = 0; k < ARRAY_SIZE(sets); k++) {
      for (unsigned i = 0; i < PIPE_MAX_SHADER_SAMPLER_VIEWS; i++) {
         struct pipe_sampler_view *nv = rt8_view(&ctx->base, sets[k][i]);

         if (nv == sets[k][i])
            continue;
         pipe_sampler_view_reference(&sets[k][i], nv);
         ctx->fs_gen++;
         ctx->vs_gen++;
      }
   }
}

static void
sgx_set_framebuffer_state(struct pipe_context *pctx,
                          const struct pipe_framebuffer_state *fb)
{
   sgx_spec_dirty(sgx_context(pctx));
   struct sgx_context *ctx = sgx_context(pctx);
   struct sgx_screen *screen = sgx_screen(pctx->screen);
   const struct pipe_surface *vol = NULL;
   struct pipe_framebuffer_state fb8;
   bool made = false;

   /* a 16-bit unorm color buffer renders into its rt8, one pass for all
    * channels, made the first time */
   for (unsigned i = 0; i < fb->nr_cbufs; i++) {
      struct pipe_resource *c = fb->cbufs[i].texture;
      struct pipe_resource *h;
      enum pipe_format f;

      if (!c || !sgx_rt8_format(screen, c->format))
         continue;
      /* (a layer's stand-in is of the rt8's format already) */
      const bool layer = sgx_tex_layer_rt(c) && screen->core->usse == SGX_USSE2;

      made |= !layer && !sgx_resource(c)->rt8;
      h = layer ? c : sgx_resource_rt8(pctx, sgx_resource(c));
      if (!h)
         continue;
      if (fb != &fb8) {
         fb8 = *fb;
         fb = &fb8;
      }
      f = sgx_rt8_format(screen, fb8.cbufs[i].format);
      fb8.cbufs[i].texture = h;
      fb8.cbufs[i].format = f ? f : rt8_view_format(fb8.cbufs[i].format, h);
   }
   if (made)
      rt8_rebind(ctx);

   /* A layer of a volume renders into the volume's 2D stand-in: the layer
    * the framebuffer leaves is stored back, the one it takes is loaded into
    * the stand-in (sgx_resource_vol_*).  Here and not in begin_frame, which
    * runs with the screen lock held.  One volume layer a framebuffer. */
   for (unsigned i = 0; i < fb->nr_cbufs && !screen->core->host_tiled; i++) {
      if (fb->cbufs[i].texture && sgx_tex_layer_rt(fb->cbufs[i].texture)) {
         vol = &fb->cbufs[i];
         break;
      }
   }
   if (ctx->vol_target &&
       (!vol || vol->texture != ctx->vol_target ||
        vol->level != ctx->vol_level || vol->first_layer != ctx->vol_layer)) {
      sgx_resource_vol_store(ctx);
      pipe_resource_reference(&ctx->vol_target, NULL);
   }
   if (vol && !ctx->vol_target)
      sgx_resource_vol_prepare(ctx, vol->texture, vol->level,
                               vol->first_layer);

   if (fb->zsbuf.texture)
      sgx_resource_zls_attach(ctx, sgx_resource(fb->zsbuf.texture),
                              fb->zsbuf.level, fb->zsbuf.first_layer);

   unsigned ss = sgx_ss(ctx);

   util_copy_framebuffer_state(&ctx->framebuffer, fb);
   ctx->fs_gen++;
   /* into or out of a multisample texture: points change size (lower_ss) */
   if (sgx_ss(ctx) != ss)
      ctx->vs_gen++;
   /* depth only: a color buffer of the context's own to render into
    * (begin_frame), at least the framebuffer's size, with the depth buffer's
    * samples.  Made here, not in begin_frame, which runs with the screen
    * lock held, as destroying the old one takes it. */
   if (fb->nr_cbufs && fb->cbufs[0].texture)
      return;
   if (!fb->zsbuf.texture || !fb->width || !fb->height)
      return;
   unsigned samples = MAX2(fb->zsbuf.texture->nr_samples, 1);
   struct pipe_resource *d = ctx->dummy_cb;

   if (d && d->width0 >= fb->width && d->height0 >= fb->height &&
       MAX2(d->nr_samples, 1) == samples)
      return;

   struct pipe_resource templ = {
      .target = PIPE_TEXTURE_2D,
      .format = PIPE_FORMAT_B8G8R8A8_UNORM,
      .width0 = MAX2(fb->width, d ? d->width0 : 0),
      .height0 = MAX2(fb->height, d ? d->height0 : 0),
      .depth0 = 1,
      .array_size = 1,
      .nr_samples = samples > 1 ? samples : 0,
      .nr_storage_samples = samples > 1 ? samples : 0,
      .bind = PIPE_BIND_RENDER_TARGET,
   };

   if (d && ctx->recording == sgx_resource(d))
      ctx->recording = NULL; /* its frame goes with it (resource destroy) */
   pipe_resource_reference(&ctx->dummy_cb, NULL);
   ctx->dummy_cb = pctx->screen->resource_create(pctx->screen, &templ);
}

static void
sgx_set_viewport_states(struct pipe_context *pctx, unsigned start_slot,
                        unsigned num_viewports,
                        const struct pipe_viewport_state *viewport)
{
   if (start_slot == 0 && num_viewports &&
       memcmp(&sgx_context(pctx)->viewport, viewport, sizeof(*viewport)))
      sgx_spec_dirty(sgx_context(pctx));
   if (start_slot == 0 && num_viewports)
      sgx_context(pctx)->viewport = viewport[0];
}

static void
sgx_set_scissor_states(struct pipe_context *pctx, unsigned start_slot,
                       unsigned num_scissors,
                       const struct pipe_scissor_state *scissor)
{
   if (start_slot == 0 && num_scissors)
      sgx_context(pctx)->scissor = scissor[0];
}

static void
sgx_set_blend_color(struct pipe_context *pctx,
                    const struct pipe_blend_color *color)
{
   sgx_spec_dirty(sgx_context(pctx));
   struct sgx_context *ctx = sgx_context(pctx);

   if (memcmp(&ctx->blend_color, color, sizeof(*color)))
      ctx->fs_gen++;
   ctx->blend_color = *color;
}

static void
sgx_set_stencil_ref(struct pipe_context *pctx,
                    const struct pipe_stencil_ref ref)
{
   sgx_context(pctx)->stencil_ref = ref;
}

/* GL_SAMPLE_POSITION of the draw framebuffer (st validates it first), top-left
 * origin.  A multisample texture's render is supersampled (sgx_ss): sample s
 * is pixel (2x + (s & 1), 2y + (s >> 1)) of its samples' image, the ordered
 * grid.  A 4x renderbuffer's is the hardware's: the pattern the microkernel
 * loads (STATE.md "Multisampling (4x)": the TA tail's +0x2a4 word eaa26e26,
 * a nibble an axis in sixteenths), a rotated grid */
static void
sgx_get_sample_position(struct pipe_context *pctx, unsigned sample_count,
                        unsigned sample_index, float *pos)
{
   static const uint8_t p4[4][2] = {{6, 2}, {14, 6}, {2, 10}, {10, 14}};

   if (sample_count == 4 && sample_index < 4 && sgx_ss(sgx_context(pctx)) > 1) {
      pos[0] = (sample_index & 1) * 0.5f + 0.25f;
      pos[1] = (sample_index >> 1) * 0.5f + 0.25f;
   } else if (sample_count == 4 && sample_index < 4) {
      pos[0] = p4[sample_index][0] / 16.0f;
      pos[1] = p4[sample_index][1] / 16.0f;
   } else {
      pos[0] = pos[1] = 0.5f;
   }
}

static void
sgx_set_sample_mask(struct pipe_context *pctx, unsigned sample_mask)
{
   sgx_spec_dirty(sgx_context(pctx));
   struct sgx_context *ctx = sgx_context(pctx);

   /* the masks st makes from GL_SAMPLE_COVERAGE (and GL_SAMPLE_MASK): the
    * fragment program emulates the coverage (lower_coverage) */
   if (ctx->sample_mask != sample_mask) {
      ctx->sample_mask = sample_mask;
      ctx->fs_gen++;
   }
}

static void
sgx_set_polygon_stipple(struct pipe_context *pctx,
                        const struct pipe_poly_stipple *stipple)
{
   sgx_spec_dirty(sgx_context(pctx));
   struct sgx_context *ctx = sgx_context(pctx);

   STATIC_ASSERT(sizeof(stipple->stipple) == sizeof(ctx->stipples[0].rows));
   for (unsigned i = 0; i < SGX_STIPPLES_MAX; i++) {
      if (ctx->stipples[i].id &&
          !memcmp(ctx->stipples[i].rows, stipple->stipple, sizeof(stipple->stipple))) {
         ctx->stipple = &ctx->stipples[i];
         return;
      }
   }
   struct sgx_stipple *s = &ctx->stipples[ctx->n_stipples % SGX_STIPPLES_MAX];

   s->id = ++ctx->n_stipples;
   memcpy(s->rows, stipple->stipple, sizeof(s->rows));
   ctx->stipple = s;
}

static void
sgx_set_clip_state(struct pipe_context *pctx,
                   const struct pipe_clip_state *clip)
{
   sgx_spec_dirty(sgx_context(pctx));
}

static void *
sgx_create_sampler_state(struct pipe_context *pctx,
                         const struct pipe_sampler_state *cso)
{
   static uint32_t next_id;
   struct sgx_sampler *so = CALLOC_STRUCT(sgx_sampler);

   if (so) {
      so->base = *cso;
      so->id = p_atomic_inc_return(&next_id);
   }
   return so;
}

static void
sgx_bind_sampler_states(struct pipe_context *pctx, mesa_shader_stage shader,
                        unsigned start, unsigned nr, void **hwcso)
{
   sgx_spec_dirty(sgx_context(pctx));
   struct sgx_context *ctx = sgx_context(pctx);
   struct pipe_sampler_state **s =
      shader == MESA_SHADER_FRAGMENT   ? ctx->samplers
      : shader == MESA_SHADER_VERTEX   ? ctx->vs_samplers
      : shader == MESA_SHADER_GEOMETRY ? ctx->gs_samplers
                                       : NULL;

   if (!s)
      return;
   bool changed = false;

   for (unsigned i = 0; i < nr && start + i < PIPE_MAX_SAMPLERS; i++) {
      void *n = hwcso ? hwcso[i] : NULL;

      changed |= s[start + i] != n;
      s[start + i] = n;
   }
   /* (a bind of what is bound ends no memoized lookup: an SDL renderer
    * rebinds its texture and sampler on every draw) */
   if (changed) {
      if (shader == MESA_SHADER_FRAGMENT)
         ctx->fs_gen++;
      else
         ctx->vs_gen++;
   }
}

static struct pipe_sampler_view *
sgx_create_sampler_view(struct pipe_context *pctx, struct pipe_resource *prsc,
                        const struct pipe_sampler_view *cso)
{
   struct sgx_view *v = CALLOC_STRUCT(sgx_view);
   struct pipe_sampler_view *so = v ? &v->base : NULL;

   if (!so)
      return NULL;
   *so = *cso;
   so->texture = NULL;
   pipe_resource_reference(&so->texture, prsc);
   so->reference.count = 1;
   so->context = pctx;
   return so;
}

static void
sgx_sampler_view_destroy(struct pipe_context *pctx,
                         struct pipe_sampler_view *view)
{
   pipe_sampler_view_reference(&((struct sgx_view *)view)->rt8, NULL);
   pipe_resource_reference(&view->texture, NULL);
   FREE(view);
}

static void
sgx_set_sampler_views(struct pipe_context *pctx, mesa_shader_stage shader,
                      unsigned start, unsigned nr,
                      unsigned unbind_num_trailing_slots,
                      struct pipe_sampler_view **views)
{
   sgx_spec_dirty(sgx_context(pctx));
   struct sgx_context *ctx = sgx_context(pctx);
   struct pipe_sampler_view **v = shader == MESA_SHADER_FRAGMENT ? ctx->views
                                  : shader == MESA_SHADER_VERTEX ? ctx->vs_views
                                  : shader == MESA_SHADER_GEOMETRY
                                     ? ctx->gs_views
                                     : NULL;

   if (!v)
      return;
   bool changed = false;

   for (unsigned i = 0; i < nr + unbind_num_trailing_slots; i++) {
      unsigned s = start + i;

      if (s < PIPE_MAX_SHADER_SAMPLER_VIEWS) {
         struct pipe_sampler_view *nv =
            rt8_view(pctx, i < nr && views ? views[i] : NULL);

         changed |= v[s] != nv;
         pipe_sampler_view_reference(&v[s], nv);
      }
   }
   /* (the same views again ends no memoized lookup, as for the samplers) */
   if (changed) {
      if (shader == MESA_SHADER_FRAGMENT)
         ctx->fs_gen++;
      else
         ctx->vs_gen++;
   }
   /* one past the highest bound (what a draw looks through) */
   unsigned *n = shader == MESA_SHADER_FRAGMENT ? &ctx->n_views
                 : shader == MESA_SHADER_VERTEX ? &ctx->n_vs_views
                                                : &ctx->n_gs_views;
   unsigned top = MIN2(MAX2(*n, start + nr + unbind_num_trailing_slots),
                       PIPE_MAX_SHADER_SAMPLER_VIEWS);

   while (top && !v[top - 1])
      top--;
   *n = top;
}

static void
sgx_texture_barrier(struct pipe_context *pctx, unsigned flags)
{
}

/* A blit from or into a multisample texture is one from or into its samples'
 * texture (sgx_resource.ms) at twice the size.  Out of one into a one-sample
 * buffer, the resolve: each pixel's 2x2 samples filtered LINEAR at their
 * center (the box filter of the PBE's own resolve).  Into one, each pixel
 * fills its 2x2 samples: NEAREST, unless a scaled blit asked for LINEAR;
 * between two, the samples copied. */
static void
ms_box(struct pipe_box *b)
{
   b->x *= 2;
   b->y *= 2;
   b->width *= 2;
   b->height *= 2;
}

static bool
ms_blit(struct pipe_context *pctx, const struct pipe_blit_info *info)
{
   struct pipe_resource *src = info->src.resource, *dst = info->dst.resource;
   struct sgx_resource *s =
      src->target != PIPE_BUFFER ? sgx_resource(src) : NULL;
   struct sgx_resource *d =
      dst->target != PIPE_BUFFER ? sgx_resource(dst) : NULL;
   struct pipe_blit_info b = *info;

   if ((!s || !s->ms) && (!d || !d->ms))
      return false;
   if (info->mask & PIPE_MASK_ZS)
      return false;
   if (s && s->ms) {
      b.src.resource = s->ms;
      b.src.level = 0;
      ms_box(&b.src.box);
   }
   if (d && d->ms) {
      b.dst.resource = d->ms;
      b.dst.level = 0;
      ms_box(&b.dst.box);
      b.scissor.minx *= 2;
      b.scissor.miny *= 2;
      b.scissor.maxx *= 2;
      b.scissor.maxy *= 2;
      if ((s && s->ms) || (info->src.box.width == info->dst.box.width &&
                           info->src.box.height == info->dst.box.height))
         b.filter = PIPE_TEX_FILTER_NEAREST;
   } else {
      b.filter = PIPE_TEX_FILTER_LINEAR;
   }
   pctx->blit(pctx, &b);
   return true;
}

/*
 * Queries.  Occlusion queries count two ways, chosen at begin from what the
 * kernel offers (sgxws_vis_ok):
 *
 * - The ISP's eight visibility registers: an object whose ISPB says so
 *   (VISTEST b3, VISREG b0-2) adds the samples that pass its depth and
 *   stencil tests to a register, and with a microkernel that collects them
 *   (PVRSGX_UKFW_VIS_RESULTS) the kernel writes a frame's eight to that
 *   frame's result slot.  A query has one of the eight from its begin to its
 *   end, one no other query has had in the frame being recorded (eight in a
 *   frame end it); its result is its register's samples over the frames it
 *   spanned (sgxws_vis_sum).  Past the eighth query in a frame, a query
 *   takes #52's store instead (below), as every query did before the
 *   counters: ending the frame for eight more registers stored and loaded the
 *   whole target again.  But a visible stored query draws again in the
 *   translucent pass, dearer than that render where the late queries cover
 *   much of the target (back to front): there the frame ends
 *   (vis_late_score; SGX_DEBUG=vissplit always).  Exact, in submission order, whether HSR keeps
 *   the object or not (docs/GL3.md H5) -- except that the ISP doesn't count
 *   a punch-through object's samples (a program that discards; no pcoeff
 *   register state tried counts them), which the floor below covers.
 * - #52's store, when the kernel lists no counters: each draw's fragment
 *   program stores 1 to the query's slot from every pixel it shades
 *   (sgxws_blend.visible), past the depth and stencil tests and a discard, in
 *   a translucent pass, which shades in submission order: a pixel a later
 *   draw hides has still counted.  ANY_SAMPLES_PASSED is exact;
 *   SAMPLES_PASSED is the most samples any of the query's draws'
 *   framebuffers has (width x height x samples, what a draw covering it once
 *   passes).  Without a kernel context nothing is stored, and a query with a
 *   draw counts as visible.
 *
 * Measured on the SGX545 (a probe of the counters, #165): exact for opaque and
 * blended draws, depth and color mask included; the samples of a program
 * that discards are not
 * counted (punch-through objects: the visibility feedback's are not, with any
 * pcoeff register state tried).
 *
 * The floor (the counters' punch-through): a query that saw a draw whose
 * program discards reports at least the samples that draw covered
 * (discarded_samples), never fewer than what was drawn -- #52's number, for
 * the draws the counters can't see.  A draw that doesn't discard sets it in
 * neither path: one hidden by an earlier draw would report a full
 * framebuffer.
 * The SGX544's result words hold 0 or 1 (a sample passed), not a count:
 * SAMPLES_PASSED is 1 there for any number, over every frame the query spans.
 * Transform feedback's queries count on the CPU (xfb_draw), from begin to
 * end; the other queries return 0.
 */
#define SGX_QUERY_SLOTS 4096

#define SGX544_PROBE_VIS_INDEX_MAX 4095u

struct sgx_query {
   unsigned type;
   /* the counters: its visibility register, its first and last frame,
    * whether one of its draws discarded (the ISP counts none of those) and
    * what those draws covered (the floor it then reports) */
   unsigned reg;
   int probe_index; /* the result word its draws name instead, or -1 (probe_vis_index) */
   uint32_t seq_lo, seq_hi;
   bool vis, active, discards;
   /* a query that draws nothing: the frame its result follows (vis_last at
    * its begin; dep: there is one) */
   uint32_t seq_dep;
   bool dep;
   uint64_t discarded_samples;
   /* #52's store: its slot in ctx->query_bo since its last begin */
   unsigned slot;
   /* the frame its result waits for: the last it was drawn in, or (results
    * come in order) the last an earlier query was */
   uint32_t seq;
   uint64_t samples; /* the count it reports when visible */
   /* exact: its draws store to its slot; drawn: a draw was recorded since
    * its begin; stored: one of them stores */
   bool exact, pending, drawn, stored;
   /* past the eighth query in its frame (late), its result counted in
    * vis_late_score (late_seen) */
   bool late, late_seen;
   /* transform feedback's primitive counts at begin [0] and end [1], and
    * the geometry passes' count serials (sgx_gs_gen_sum) */
   uint64_t written[2], generated[2], gen[2];
   bool counts_gen, gen_active;
   struct list_head gen_link; /* in ctx->gen_list (counts_gen) */
};

static bool
occlusion(unsigned type)
{
   return type == PIPE_QUERY_OCCLUSION_COUNTER ||
          type == PIPE_QUERY_OCCLUSION_PREDICATE ||
          type == PIPE_QUERY_OCCLUSION_PREDICATE_CONSERVATIVE;
}

static struct pipe_query *
sgx_create_query(struct pipe_context *pctx, unsigned query_type, unsigned index)
{
   struct sgx_context *ctx = sgx_context(pctx);
   struct sgx_query *q = CALLOC_STRUCT(sgx_query);

   if (!q)
      return NULL;
   q->type = query_type;
   q->counts_gen = query_type == PIPE_QUERY_PRIMITIVES_GENERATED ||
                   query_type == PIPE_QUERY_SO_STATISTICS ||
                   query_type == PIPE_QUERY_SO_OVERFLOW_PREDICATE ||
                   query_type == PIPE_QUERY_SO_OVERFLOW_ANY_PREDICATE;
   if (q->counts_gen) {
      q->gen[0] = q->gen[1] = ctx->gs_gen_base + ctx->n_gs_gen;
      list_addtail(&q->gen_link, &ctx->gen_list);
   }
   return (struct pipe_query *)q;
}

/* the geometry passes' counts no query holds go */
static void
gen_trim(struct sgx_context *ctx)
{
   uint64_t lo = ctx->gs_gen_base + ctx->n_gs_gen;

   list_for_each_entry (struct sgx_query, q, &ctx->gen_list, gen_link)
      lo = MIN2(lo, q->gen[0]);
   sgx_gs_gen_trim(ctx, lo);
}

static void
sgx_destroy_query(struct pipe_context *pctx, struct pipe_query *q)
{
   struct sgx_context *ctx = sgx_context(pctx);

   if (ctx->occlusion == (struct sgx_query *)q)
      ctx->occlusion = NULL;
   if (ctx->cond_query == (struct sgx_query *)q)
      ctx->cond_query = NULL;
   if (((struct sgx_query *)q)->counts_gen) {
      struct sgx_query *g = (struct sgx_query *)q;

      if (g->gen_active)
         ctx->gen_queries--;
      list_del(&g->gen_link);
      gen_trim(ctx);
   }
   FREE(q);
}

static void
query_snap(struct pipe_context *pctx, struct pipe_query *pq, unsigned end)
{
   struct sgx_context *ctx = sgx_context(pctx);
   struct sgx_query *q = (struct sgx_query *)pq;

   q->written[end] = ctx->xfb_prims_written;
   q->generated[end] = ctx->xfb_prims_generated;
   q->gen[end] = ctx->gs_gen_base + ctx->n_gs_gen;
   if (q->counts_gen && q->gen_active == !end) {
      q->gen_active = !end;
      ctx->gen_queries += end ? -1 : 1;
      if (!end)
         gen_trim(ctx);
   }
   if (!end)
      q->written[1] = q->written[0], q->generated[1] = q->generated[0],
      q->gen[1] = q->gen[0];
}

/*
 * Waits for a frame that stores query results.  The frame being recorded is
 * flushed only when seq is its own: an app reads last frame's queries while
 * it records the next one, and ending that frame early halves its frame rate
 * (#75).  Everything submitted is waited for, not seq alone: a frame split
 * over several TA kicks stores at its last.
 */
static void
query_wait(struct sgx_context *ctx, uint32_t seq)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);

   if (seq == sgxws_next_seq(ctx->hw))
      sgx_flush_frame(ctx);
   simple_mtx_lock(&screen->lock);
   if (sgxws_wait_idle(ctx->hw, 2000))
      fprintf(stderr, "sgx: a render did not finish\n");
   simple_mtx_unlock(&screen->lock);
}

/* a visibility register no query has had in the frame being recorded; when
 * all eight have (a query each; *late), -1 (spill), or the frame ends for
 * eight more (split) where that paid (vis_late_score), a probe is due or
 * SGX_DEBUG=vissplit says.  A USSE2 core always splits: its draw path
 * (sgx_draw544.c) has no pixel program store for a spilled query, so the
 * query would read 0 */
static int
vis_reg(struct sgx_context *ctx, bool *late)
{
   const bool split_only = sgx_screen(ctx->base.screen)->core->usse == SGX_USSE2;

   *late = false;
   for (int pass = 0; pass < 2; pass++) {
      uint32_t seq = sgxws_next_seq(ctx->hw);

      for (unsigned r = 0; r < 8; r++)
         if (!ctx->vis_reg_used[r] || ctx->vis_reg_seq[r] != seq) {
            *late |= ctx->vis_split_set && seq == ctx->vis_split_seq;
            return r;
         }
      *late = true;
      if (pass || (!split_only && (sgx_drv_debug & SGX_DEBUG_VIS_SPILL)))
         return -1;
      if (!split_only && ctx->vis_late_score <= 0 &&
          !(sgx_drv_debug & SGX_DEBUG_VIS_SPLIT)) {
         if (ctx->vis_spill_visible < 8 ||
             (ctx->vis_probed && seq - ctx->vis_probe_seq < 256))
            return -1;
         ctx->vis_probed = true;
         ctx->vis_probe_seq = seq;
         ctx->vis_spill_visible = 0;
      }
      sgx_flush_frame(ctx);
      ctx->vis_split_seq = sgxws_next_seq(ctx->hw);
      ctx->vis_split_set = true;
   }
   return -1;
}

/* a late query's result into vis_late_score, once: counted (exact), what a
 * split saved, a spilled store of its samples (about 6.6 eighths of a
 * render a whole target, measured), less its eighth of a render; spilled,
 * hidden (cheap: it saved nothing) or visible (unknown: for a probe) */
static void
vis_late_seen(struct sgx_context *ctx, struct sgx_query *q, bool counted,
              uint64_t samples)
{
   int b;

   if (!q->late || q->late_seen)
      return;
   q->late_seen = true;
   if (!counted && samples) {
      ctx->vis_spill_visible = MIN2(ctx->vis_spill_visible + 1, 1024);
      return;
   }
   b = (int)MIN2(samples * 53 / MAX2(q->samples, 1), 72) - 8;
   ctx->vis_late_score = CLAMP(ctx->vis_late_score + b, -64, 64);
}

/* Bring-up, SGX544: SGX544_PROBE_VIS_INDEX=N,N,...: the process's queries, in the order they begin,
 * name these result words instead (their own results then mean nothing): how many indices the
 * hardware takes, with the module's probe_vis_log. -1: the query's own register */
static int
probe_vis_index(const struct sgx_screen *screen)
{
   static const char *next;
   static bool begun;
   char *end;
   long v;

   if (screen->core->usse != SGX_USSE2)
      return -1;
   if (!begun) {
      next = debug_get_option("SGX544_PROBE_VIS_INDEX", NULL);
      begun = true;
   }
   if (!next || !*next)
      return -1;
   v = strtol(next, &end, 0);
   next = *end == ',' ? end + 1 : "";
   return v >= 0 && v <= (long)SGX544_PROBE_VIS_INDEX_MAX ? (int)v : -1;
}

static bool
sgx_begin_query(struct pipe_context *pctx, struct pipe_query *pq)
{
   sgx_spec_dirty(sgx_context(pctx));
   struct sgx_context *ctx = sgx_context(pctx);
   struct sgx_screen *screen = sgx_screen(pctx->screen);
   struct sgx_query *q = (struct sgx_query *)pq;

   query_snap(pctx, pq, 0);
   if (!occlusion(q->type))
      return true;
   q->samples = 0;
   q->drawn = q->stored = false;
   q->discards = false;
   q->discarded_samples = 0;
   q->vis = sgx_vis_counters(screen);
   q->probe_index = -1;
   q->late = q->late_seen = false;
   if (q->vis) {
      int reg = vis_reg(ctx, &q->late);

      /* none left in this frame: #52's store */
      q->vis = reg >= 0;
      q->reg = MAX2(reg, 0);
   }
   if (q->vis) {
      q->probe_index = probe_vis_index(screen);
      q->seq_lo = q->seq_hi = sgxws_next_seq(ctx->hw);
      q->active = true;
      q->dep = ctx->vis_last_set;
      q->seq_dep = ctx->vis_last;
      /* or a stored query's (#52's, past the eighth), when that came later */
      if (ctx->query_pending &&
          (!q->dep || sgxws_seq_after(ctx->query_last, q->seq_dep))) {
         q->dep = true;
         q->seq_dep = ctx->query_last;
      }
      ctx->vis_reg_used[q->reg] = true;
      ctx->vis_reg_seq[q->reg] = q->seq_lo;
   }
   q->exact = ctx->hw != NULL;
   ctx->occlusion = q;
   if (!q->exact || q->vis)
      return true;
   if (!sgxws_bo_valid(&ctx->query_bo)) {
      int e;

      ctx->query_seq = calloc(SGX_QUERY_SLOTS, sizeof(*ctx->query_seq));
      if (!ctx->query_seq)
         goto fail;
      simple_mtx_lock(&screen->lock);
      e = sgxws_bo_alloc(screen->dev, &ctx->query_bo, SGXWS_MEM_VERTEX,
                         SGX_QUERY_SLOTS * 4, 0x1000);
      simple_mtx_unlock(&screen->lock);
      if (e)
         goto fail;
   }
   q->slot = ctx->query_next++ % SGX_QUERY_SLOTS;
   /* a slot a frame in flight may still store to: that frame first */
   if (!sgxws_seq_done(ctx->hw, ctx->query_seq[q->slot]))
      query_wait(ctx, ctx->query_seq[q->slot]);
   ctx->query_bo.map[q->slot] = 0;
   q->pending = ctx->query_pending;
   q->seq = ctx->query_last;
   return true;
fail:
   ctx->occlusion = NULL;
   return false;
}

static bool
sgx_end_query(struct pipe_context *pctx, struct pipe_query *pq)
{
   sgx_spec_dirty(sgx_context(pctx));
   struct sgx_context *ctx = sgx_context(pctx);
   struct sgx_query *q = (struct sgx_query *)pq;

   query_snap(pctx, pq, 1);
   if (q->vis && q->active) {
      q->seq_hi = sgxws_next_seq(ctx->hw);
      q->active = false;
      /* (none other takes its register in the frame it ended in) */
      ctx->vis_reg_seq[q->reg] = q->seq_hi;
      if (q->drawn) {
         ctx->vis_last = q->seq_hi;
         ctx->vis_last_set = true;
      }
   }
   if (ctx->occlusion == q)
      ctx->occlusion = NULL;
   return true;
}

uint16_t
sgx_vis_draw(struct sgx_context *ctx, bool discards)
{
   struct sgx_query *q = ctx->occlusion;
   const struct pipe_framebuffer_state *fb = &ctx->framebuffer;

   if (!q || !q->vis || ctx->queries_off)
      return 0;
   /* the register stays the query's in each frame it reaches */
   ctx->vis_reg_seq[q->reg] = sgxws_next_seq(ctx->hw);
   q->drawn = true;
   /* the target's samples (vis_late_seen) */
   q->samples = MAX2(q->samples, (uint64_t)MAX2(fb->width, 1) *
                                    MAX2(fb->height, 1) *
                                    MAX2(fb->samples, 1));
   if (discards) {
      /* the floor: what this draw covered, #52's number (a draw that
       * doesn't discard leaves it: one hidden by an earlier draw would
       * report a whole framebuffer) */
      q->discards = true;
      q->discarded_samples =
         MAX2(q->discarded_samples, (uint64_t)MAX2(fb->width, 1) *
                                        MAX2(fb->height, 1) *
                                        MAX2(fb->samples, 1));
   }
   return 1 + (q->probe_index >= 0 ? (unsigned)q->probe_index : q->reg);
}

uint32_t
sgx_query_va(const struct sgx_context *ctx)
{
   if (!ctx->occlusion || !ctx->occlusion->exact || ctx->occlusion->vis ||
       ctx->queries_off)
      return 0;
   return ctx->query_bo.va + ctx->occlusion->slot * 4 - 4;
}

void
sgx_query_drawn(struct sgx_context *ctx, bool stored)
{
   struct sgx_query *q = ctx->occlusion;
   const struct pipe_framebuffer_state *fb = &ctx->framebuffer;
   uint64_t samples = (uint64_t)MAX2(fb->width, 1) * MAX2(fb->height, 1) *
                      MAX2(fb->samples, 1);

   if (q->vis) /* the counters count it (sgx_vis_draw) */
      return;
   q->samples = MAX2(q->samples, samples);
   q->drawn = true;
   if (!stored)
      return;
   q->seq = ctx->query_seq[q->slot] = ctx->query_last =
      sgxws_next_seq(ctx->hw);
   q->pending = q->stored = ctx->query_pending = true;
   sgxws_use_bo(ctx->hw, &ctx->query_bo, true);
}

/* a transform feedback query's result, from its CPU counts and the
 * geometry passes' (read only now: a query no one reads waits for nothing) */
static bool
xfb_query_result(struct sgx_context *ctx, const struct sgx_query *q, bool wait,
                 bool flush, union pipe_query_result *result)
{
   uint64_t written = q->written[1] - q->written[0],
            generated = q->generated[1] - q->generated[0], gs = 0;

   if (q->counts_gen &&
       !sgx_gs_gen_sum(ctx, q->gen[0], q->gen[1], wait, flush, &gs))
      return false;
   generated += gs;

   switch (q->type) {
   case PIPE_QUERY_PRIMITIVES_EMITTED:
      result->u64 = written;
      break;
   case PIPE_QUERY_PRIMITIVES_GENERATED:
      result->u64 = generated;
      break;
   case PIPE_QUERY_SO_STATISTICS:
      result->so_statistics.num_primitives_written = written;
      result->so_statistics.primitives_storage_needed = generated;
      break;
   case PIPE_QUERY_SO_OVERFLOW_PREDICATE:
   case PIPE_QUERY_SO_OVERFLOW_ANY_PREDICATE:
      result->b = generated > written;
      break;
   default:
      break;
   }
   return true;
}

/* the counters' result: false when it isn't in (wait: never; flush: a query's
 * last frame, when still being recorded, is flushed so it will be) */
static bool
vis_result(struct sgx_context *ctx, struct sgx_query *q, bool wait, bool flush,
           uint64_t *samples)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   bool ok;

   if (q->active)
      return false;
   /* nothing drawn since its begin: no frame holds a count for it, and
    * waiting for one would report it visible.  It counts 0, in its turn:
    * once the last query before it that drew is in (results in order) */
   if (!q->drawn) {
      if (q->dep && !sgxws_seq_done(ctx->hw, q->seq_dep)) {
         if (flush && !sgxws_seq_after(sgxws_next_seq(ctx->hw), q->seq_dep))
            sgx_flush_frame(ctx);
         if (!wait)
            return false;
         simple_mtx_lock(&screen->lock);
         sgxws_wait_seq(ctx->hw, q->seq_dep, 5000);
         simple_mtx_unlock(&screen->lock);
      }
      *samples = 0;
      return true;
   }
   /* its last frame on its way first: the one being recorded only when it is
    * the query's own (#75), and only when the caller may flush one */
   if (flush && !sgxws_seq_after(sgxws_next_seq(ctx->hw), q->seq_hi))
      sgx_flush_frame(ctx);
   simple_mtx_lock(&screen->lock);
   if (wait)
      sgxws_wait_seq(ctx->hw, q->seq_hi, 5000);
   ok = sgxws_vis_sum(ctx->hw, q->seq_lo, q->seq_hi, q->reg, samples);
   simple_mtx_unlock(&screen->lock);
   if (ok && q->discards)
      *samples = MAX2(*samples, q->discarded_samples);
   /* waited for, and still not there: its slot went to a later frame */
   if (!ok && wait) {
      *samples = 1;
      ok = true;
   }
   return ok;
}

/* a query's result: false when it isn't in (wait: never; flush: its frame,
 * if still recorded, is flushed so it will be) */
static bool
query_result(struct sgx_context *ctx, struct sgx_query *q, bool wait,
             bool flush, union pipe_query_result *result)
{
   bool visible;
   uint64_t samples;

   memset(result, 0, sizeof(*result));
   if (!occlusion(q->type))
      return xfb_query_result(ctx, q, wait, flush, result);
   if (q->vis) {
      samples = 0;
      if (!vis_result(ctx, q, wait, flush, &samples))
         return false;
      vis_late_seen(ctx, q, true, samples);
      if (sgx_screen(ctx->base.screen)->core->usse == SGX_USSE2)
         samples = samples != 0;
      if (q->type == PIPE_QUERY_OCCLUSION_COUNTER)
         result->u64 = samples;
      else
         result->b = samples != 0;
      return true;
   }
   if (sgx_nosubmit()) {
      visible = false;
   } else if (!q->exact) {
      visible = q->drawn;
   } else if (!q->pending) {
      visible = false;
   } else {
      if (!sgxws_seq_done(ctx->hw, q->seq)) {
         /* its frame: still recorded, or in flight */
         if (!wait) {
            if (flush && q->seq == sgxws_next_seq(ctx->hw))
               sgx_flush_frame(ctx);
            return false;
         }
         query_wait(ctx, q->seq);
      }
      visible = q->stored && ctx->query_bo.map[q->slot];
   }
   vis_late_seen(ctx, q, false, visible);
   if (q->type == PIPE_QUERY_OCCLUSION_COUNTER)
      result->u64 = visible ? q->samples : 0;
   else
      result->b = visible;
   return true;
}

static bool
sgx_get_query_result(struct pipe_context *pctx, struct pipe_query *pq,
                     bool wait, union pipe_query_result *result)
{
   struct sgx_context *ctx = sgx_context(pctx);
   struct sgx_query *q = (struct sgx_query *)pq;

   return query_result(ctx, q, wait, true, result);
}

/*
 * Conditional rendering (NV_conditional_render, GL 3.0): no predicate is
 * known in the VDM or ISP, so the query's result is read on the CPU before
 * each draw, glClear and blit that honors it, as llvmpipe does.  A wait mode
 * flushes the query's frame and waits for it; a no-wait mode draws while the
 * result isn't in (GL allows it) and flushes nothing -- the check passes
 * flush=false only for no-wait modes, as #75 asks: ending the frame on every
 * conditional draw is the split it removed.  Only the result is read: how the
 * query counts is its own business.
 */
static void
sgx_render_condition(struct pipe_context *pctx, struct pipe_query *pq,
                     bool condition, enum pipe_render_cond_flag mode)
{
   struct sgx_context *ctx = sgx_context(pctx);

   ctx->cond_query = (struct sgx_query *)pq;
   ctx->cond_cond = condition;
   ctx->cond_mode = mode;
}

bool
sgx_render_condition_passes(struct sgx_context *ctx)
{
   struct sgx_query *q = ctx->cond_query;
   union pipe_query_result r;
   bool wait, passed;

   if (!q)
      return true;
   wait = ctx->cond_mode == PIPE_RENDER_COND_WAIT ||
          ctx->cond_mode == PIPE_RENDER_COND_BY_REGION_WAIT;
   /* a wait must have the result in: on the counters' path its last frame
    * is still being recorded, so submit it before waiting.  No-wait modes
    * flush nothing (#75) and draw when the result isn't in (dev's path). */
   if (!query_result(ctx, q, wait, wait, &r))
      return true;
   passed = q->type == PIPE_QUERY_OCCLUSION_COUNTER ? r.u64 != 0 : r.b;
   /* condition: draw when it didn't pass (ARB_conditional_render_inverted) */
   return passed != ctx->cond_cond;
}

/* st turns queries off around its own draws (blits, util_blitter) */
static void
sgx_set_active_query_state(struct pipe_context *pctx, bool enable)
{
   sgx_spec_dirty(sgx_context(pctx));
   sgx_context(pctx)->queries_off = !enable;
}

/* copies on the CPU: textures and buffers are CPU-visible, render targets are
 * waited for by the map */
static bool sgx_blit_gpu(struct pipe_context *pctx, const struct pipe_blit_info *info);

/* A copy of a rendered level 0 into a render target's level 0 of the same 4-byte color format,
 * on the SGX544 a 1:1 NEAREST GPU blit (exact for these formats) from the source's rows into the
 * destination's: st's new storage at a texture's first glGenerateMipmap copies level 0 over, and
 * the CPU's copy read it back and left the new level un-rendered, so the mip chain after it was the
 * CPU's too (blit_mip_step takes rendered levels). SGX_RT_COPY_GPU=0: the CPU's copy. */
static bool
copy_region_gpu(struct pipe_context *pctx, struct pipe_resource *dst, unsigned dst_level,
                unsigned dstx, unsigned dsty, unsigned dstz, struct pipe_resource *src,
                unsigned src_level, const struct pipe_box *src_box)
{
   struct sgx_context *ctx = sgx_context(pctx);
   const struct sgx_resource *s = sgx_resource(src);

   SGX_DBG(DRAW, "copy %s %ux%u level %u (rendered %#x, bind %#x) -> %s %ux%u level %u (bind %#x)\n",
           util_format_short_name(src->format), src->width0, src->height0, src_level, s->rendered,
           src->bind, util_format_short_name(dst->format), dst->width0, dst->height0, dst_level,
           dst->bind);
   if (!ctx->knobs.rt_copy_gpu || sgx_screen(pctx->screen)->core->usse != SGX_USSE2 ||
       src == dst || src->target != PIPE_TEXTURE_2D || dst->target != PIPE_TEXTURE_2D ||
       src->format != dst->format || src->nr_samples > 1 || dst->nr_samples > 1 ||
       src_level || dst_level || dstz || src_box->z || src_box->depth != 1 ||
       src_box->width <= 0 || src_box->height <= 0 || !s->texture || src->last_level ||
       !(s->rendered & BITFIELD_BIT(src_level)) || !(dst->bind & PIPE_BIND_RENDER_TARGET) ||
       !dst->last_level || sgx_resource(dst)->rendered || !sgx544_level_rows(dst) ||
       util_format_is_srgb(dst->format))
      return false;
   struct pipe_blit_info bi = {
      .dst = {.resource = dst, .level = dst_level, .format = dst->format,
              .box = {.x = dstx, .y = dsty, .width = src_box->width, .height = src_box->height,
                      .depth = 1}},
      .src = {.resource = src, .level = src_level, .format = src->format, .box = *src_box},
      .mask = PIPE_MASK_RGBA,
      .filter = PIPE_TEX_FILTER_NEAREST,
   };

   ctx->rt_copy_new_chain = true;
   const bool ok = sgx_blit_gpu(pctx, &bi);

   ctx->rt_copy_new_chain = false;
   return ok;
}

static void
sgx_resource_copy_region(struct pipe_context *pctx, struct pipe_resource *dst,
                         unsigned dst_level, unsigned dstx, unsigned dsty,
                         unsigned dstz, struct pipe_resource *src,
                         unsigned src_level, const struct pipe_box *src_box)
{
   struct pipe_box b;

   /* two multisample textures: their samples' textures (sgx_resource.ms) */
   if (src->target != PIPE_BUFFER && dst->target != PIPE_BUFFER &&
       sgx_resource(src)->ms && sgx_resource(dst)->ms) {
      b = *src_box;
      ms_box(&b);
      src = sgx_resource(src)->ms;
      dst = sgx_resource(dst)->ms;
      src_level = dst_level = 0;
      src_box = &b;
      dstx *= 2;
      dsty *= 2;
   }
   sgx_lazy_apply(sgx_context(pctx), sgx_resource(src));
   sgx_lazy_apply(sgx_context(pctx), sgx_resource(dst));
   if (!copy_region_gpu(pctx, dst, dst_level, dstx, dsty, dstz, src, src_level, src_box))
      util_resource_copy_region(pctx, dst, dst_level, dstx, dsty, dstz, src,
                                src_level, src_box);
   sgx_tex_fprint_inherit(sgx_resource(dst), sgx_resource(src));
}

/* A mip level from the one above (glGenerateMipmap, credit danilolc, #131):
 * the same format, every channel 8-bit UNORM and linear, exactly 2:1 on each
 * axis, bilinear.  Each byte is the average of its 2x2 block, ties to even,
 * where the float path unpacked every texel (and was off by one on ~10% of
 * the bytes). */
static bool
box_mip_ok(const struct pipe_blit_info *info)
{
   const struct pipe_box *sb = &info->src.box, *db = &info->dst.box;
   const struct util_format_description *d =
      util_format_description(info->src.format);

   if (info->src.format != info->dst.format ||
       info->filter != PIPE_TEX_FILTER_LINEAR || info->mask != PIPE_MASK_RGBA ||
       sb->width <= 0 || sb->height <= 0 || db->width <= 0 || db->height <= 0 ||
       sb->width != 2 * db->width || sb->height != 2 * db->height || !d ||
       d->layout != UTIL_FORMAT_LAYOUT_PLAIN ||
       d->colorspace != UTIL_FORMAT_COLORSPACE_RGB || d->block.width != 1 ||
       d->block.height != 1 || d->block.bits != 8 * d->nr_channels)
      return false;
   for (unsigned i = 0; i < d->nr_channels; i++) {
      const struct util_format_channel_description *c = &d->channel[i];

      if (c->size != 8 ||
          (c->type != UTIL_FORMAT_TYPE_VOID &&
           (c->type != UTIL_FORMAT_TYPE_UNSIGNED || !c->normalized)))
         return false;
   }
   return true;
}

static void
box_mip(uint8_t *dst, unsigned dstride, const uint8_t *src, unsigned sstride,
        unsigned dw, unsigned dh, unsigned bpp)
{
   for (unsigned y = 0; y < dh; y++) {
      const uint8_t *s0 = src + 2 * y * sstride, *s1 = s0 + sstride;
      uint8_t *o = dst + y * dstride;

      for (unsigned x = 0; x < dw; x++, s0 += 2 * bpp, s1 += 2 * bpp) {
         for (unsigned c = 0; c < bpp; c++) {
            unsigned sum = s0[c] + s0[bpp + c] + s1[c] + s1[bpp + c];

            /* sum / 4, an exact half to even */
            *o++ = (sum + 1 + ((sum >> 2) & 1)) >> 2;
         }
      }
   }
}

/* A color blit on the CPU, through the resources' transfers (which wait for
 * the GPU and re-lay textures out): nearest or bilinear, any scale, any pair
 * of formats util_format can unpack and pack, integer ones included
 * (nearest). What st/mesa blits are mostly mipmap levels (generated a level
 * from the one above) and glCopyTexImage.  A blit st clipped against the
 * source keeps its boxes and comes with the clipped destination as its
 * scissor (a scaled blit can't be clipped in whole pixels): only the pixels
 * inside it are written, the source read clamped to its level. */
static bool
sgx_blit_cpu(struct pipe_context *pctx, const struct pipe_blit_info *info)
{
   const struct pipe_box *sb = &info->src.box, *db = &info->dst.box;
   struct pipe_transfer *st, *dt;
   uint8_t *src, *dst;
   int sw = abs(sb->width), sh = abs(sb->height), dw = abs(db->width),
       dh = abs(db->height);

   if (info->mask != PIPE_MASK_RGBA && (info->mask & ~PIPE_MASK_RGBA))
      return false;
   if (info->alpha_blend ||
       info->num_window_rectangles || sb->depth != 1 || db->depth != 1 ||
       !sw || !sh || !dw || !dh ||
       util_format_is_depth_or_stencil(info->src.format) ||
       !util_format_unpack_description(info->src.format)->unpack_rgba)
      return false;
   /* integer to integer of the same signedness only (GL's rule); the
    * texel's words go through as they are, nearest */
   const struct util_format_pack_description *pack =
      util_format_pack_description(info->dst.format);
   bool is_int = util_format_is_pure_integer(info->src.format);
   bool sint = util_format_is_pure_sint(info->dst.format);
   bool packs = !is_int ? pack->pack_rgba_float != NULL
                : sint  ? pack->pack_rgba_sint != NULL
                        : pack->pack_rgba_uint != NULL;
   if (is_int != util_format_is_pure_integer(info->dst.format) ||
       util_format_is_pure_sint(info->src.format) != sint || !packs)
      return false;

   /* the destination pixels written: the box, in the scissor and the level */
   int slw = u_minify(info->src.resource->width0, info->src.level),
       slh = u_minify(info->src.resource->height0, info->src.level),
       dlw = u_minify(info->dst.resource->width0, info->dst.level),
       dlh = u_minify(info->dst.resource->height0, info->dst.level);
   int dx0 = MIN2(db->x, db->x + db->width), dy0 = MIN2(db->y, db->y + db->height);
   int dx1 = dx0 + dw, dy1 = dy0 + dh;
   int bx0 = dx0, by0 = dy0;

   if (info->scissor_enable) {
      dx0 = MAX2(dx0, (int)info->scissor.minx);
      dy0 = MAX2(dy0, (int)info->scissor.miny);
      dx1 = MIN2(dx1, (int)info->scissor.maxx);
      dy1 = MIN2(dy1, (int)info->scissor.maxy);
   }
   dx0 = MAX2(dx0, 0);
   dy0 = MAX2(dy0, 0);
   dx1 = MIN2(dx1, dlw);
   dy1 = MIN2(dy1, dlh);
   if (dx0 >= dx1 || dy0 >= dy1)
      return true;
   /* the source read: its box inside its level (at least a texel) */
   int sbx = MIN2(sb->x, sb->x + sb->width), sby = MIN2(sb->y, sb->y + sb->height);
   int sx0 = CLAMP(sbx, 0, slw - 1), sy0 = CLAMP(sby, 0, slh - 1);
   int sx1 = CLAMP(sbx + sw, sx0 + 1, slw), sy1 = CLAMP(sby + sh, sy0 + 1, slh);
   bool whole = dx0 == bx0 && dy0 == by0 && dx1 - dx0 == dw &&
                dy1 - dy0 == dh && sx0 == sbx && sy0 == sby &&
                sx1 - sx0 == sw && sy1 - sy0 == sh;

   src = pipe_texture_map(pctx, info->src.resource, info->src.level, sb->z,
                          PIPE_MAP_READ, sx0, sy0, sx1 - sx0, sy1 - sy0, &st);
   if (!src)
      return false;
   dst = pipe_texture_map(pctx, info->dst.resource, info->dst.level, db->z,
                          PIPE_MAP_WRITE, dx0, dy0, dx1 - dx0, dy1 - dy0, &dt);
   if (!dst) {
      pipe_texture_unmap(pctx, st);
      return false;
   }
   sgx_tex_fprint_inherit(sgx_resource(info->dst.resource),
                          sgx_resource(info->src.resource));

   unsigned sbpp = util_format_get_blocksize(info->src.format);

   if (whole && box_mip_ok(info)) {
      box_mip(dst, dt->stride, src, st->stride, dw, dh, sbpp);
      pipe_texture_unmap(pctx, st);
      pipe_texture_unmap(pctx, dt);
      return true;
   }

   /* the same size, not mirrored left to right (glCopyTexSubImage): a row at
    * a time through util_format's row converters, a vertical flip by the
    * order of the rows */
   if (whole && sw == dw && sh == dh && (sb->width < 0) == (db->width < 0) &&
       util_format_translate(info->dst.format, dst, dt->stride, 0, 0,
                             info->src.format, src, st->stride, 0, 0, 0, 0)) {
      for (int y = 0; y < dh; y++) {
         int sy = (sb->height < 0) != (db->height < 0) ? sh - 1 - y : y;

         util_format_translate(info->dst.format, dst + y * dt->stride,
                               dt->stride, 0, 0, info->src.format,
                               src + sy * st->stride, st->stride, 0, 0, dw, 1);
      }
      pipe_texture_unmap(pctx, st);
      pipe_texture_unmap(pctx, dt);
      return true;
   }

   bool linear = !is_int && info->filter == PIPE_TEX_FILTER_LINEAR &&
                 (sw != dw || sh != dh);
   int ow = dx1 - dx0;
   float *row = malloc(sizeof(float) * 4 * ow);

   /* a destination pixel's center at fraction t of its box is the source's
    * sb->x + t * sb->width (a negative size flips) */
   for (int y = dy0; y < dy1 && row; y++) {
      float py = sb->y + (y + 0.5f - db->y) / db->height * sb->height;

      for (int x = dx0; x < dx1; x++) {
         float px = sb->x + (x + 0.5f - db->x) / db->width * sb->width;
         /* (an integer texel's words: unpack_rgba gives ints) */
         float c[4] = {0};

         if (linear) {
            float fx = px - 0.5f, fy = py - 0.5f;
            int x0 = (int)floorf(fx), y0 = (int)floorf(fy);
            float ax = fx - x0, ay = fy - y0, t[4][4];
            const int px4[4] = {x0, x0 + 1, x0, x0 + 1},
                      py4[4] = {y0, y0, y0 + 1, y0 + 1};
            const float wt[4] = {(1 - ax) * (1 - ay), ax * (1 - ay),
                                 (1 - ax) * ay, ax * ay};

            for (int k = 0; k < 4; k++) {
               int sx = CLAMP(px4[k], sx0, sx1 - 1) - sx0,
                   sy = CLAMP(py4[k], sy0, sy1 - 1) - sy0;

               util_format_unpack_rgba(info->src.format, t[k],
                                       src + sy * st->stride + sx * sbpp, 1);
               for (int i = 0; i < 4; i++)
                  c[i] += wt[k] * t[k][i];
            }
         } else {
            int sx = CLAMP((int)floorf(px), sx0, sx1 - 1) - sx0,
                sy = CLAMP((int)floorf(py), sy0, sy1 - 1) - sy0;

            util_format_unpack_rgba(info->src.format, c,
                                    src + sy * st->stride + sx * sbpp, 1);
         }
         memcpy(&row[4 * (x - dx0)], c, sizeof(c));
      }
      util_format_pack_rgba(info->dst.format, dst + (y - dy0) * dt->stride,
                            row, ow);
   }
   free(row);
   pipe_texture_unmap(pctx, st);
   pipe_texture_unmap(pctx, dt);
   return true;
}

/* A color blit into a render target from anything the TPU samples, drawn
 * by u_blitter through our own shaders: the swap's copy of the back buffer
 * to fb0 (a CPU copy reads the back buffer out of uncached memory), and a
 * game's FBO presented to its window.  Into a texture the PBE renders (an
 * FBO's, in a render-target format) too: a post-processing chain's scaled
 * copies between FBOs went through the CPU, reading every source back from
 * the device (OpenArena's renderer_opengl2: a quarter of its frame time). */
static bool
blit_dst_ok(struct pipe_screen *pscreen, const struct sgx_resource *dst,
            enum pipe_format format, bool whole, bool new_chain)
{
   if (!dst->texture)
      return dst->bo.va && dst->pitch;
   /* (a texture larger than a render target, sampled only: written on the CPU) */
   if (pscreen->caps.max_render_target_size &&
       MAX2(dst->base.width0, dst->base.height0) > pscreen->caps.max_render_target_size)
      return false;
   /* (the SGX544 samples a texture from its twiddled copy, and a blit the PBE wrote into a
    * texture that was never rendered into is a layout it does not sample: sgx_tex544_shadow
    * refuses it, so a glCopyTexSubImage2D of an RGBA or RGB texture drew nothing right;
    * the CPU copy writes the texture through its own path. A texture already rendered into
    * is a render target and keeps the blit.
    * A blit that writes all of a texture of one level is a render of the whole of it, as an
    * FBO's first draw into it is, and nothing outside it is lost: the resolve of a 4x
    * renderbuffer into a one-sample one, which went through the CPU, about 100 ms a frame at
    * 1024 x 1024 on the tablet.) */
   struct sgx_slices slices;

   /* (nor is a mip chain's new storage whose level 0 the copy writes whole, copy_region_gpu: its
    * levels are rows, rendered from here on) */
   if (sgx_screen(pscreen)->core->usse == SGX_USSE2 && !dst->rendered &&
       !(whole && (!dst->base.last_level || new_chain)) &&
       (sgx_tex544_shadowed(&dst->base) || sgx_tex544_slices(&dst->base, &slices)))
      return false;
   if (sgx_drv_debug & SGX_DEBUG_NO_TEX_BLITS)
      return false;
   /* (a host-tiled core's PBE writes rows only: a mipmapped texture's
    * twiddled level 0 is written on the CPU; and an X8 texture's X byte
    * stays 1 only through a compiled program's epilogue, which u_blitter's
    * noperspective one isn't) */
   if (sgx_screen(pscreen)->core->host_tiled &&
       (sgx_tex_twiddled(&dst->base, dst->base.width0, dst->base.height0) ||
        !util_format_has_alpha(format)))
      return false;
   return dst->base.target == PIPE_TEXTURE_2D && dst->base.array_size == 1 &&
          dst->base.nr_samples <= 1 &&
          pscreen->is_format_supported(pscreen, format, PIPE_TEXTURE_2D, 0, 0,
                                       PIPE_BIND_RENDER_TARGET);
}

/* the blit writes every pixel of the destination's level (a box over all of it, flipped or not,
 * and no scissor that leaves any out) */
static bool
blit_covers_dst(const struct pipe_blit_info *info)
{
   const struct pipe_box *b = &info->dst.box;
   const unsigned w = u_minify(info->dst.resource->width0, info->dst.level);
   const unsigned h = u_minify(info->dst.resource->height0, info->dst.level);
   const int x0 = MIN2(b->x, b->x + b->width), x1 = MAX2(b->x, b->x + b->width);
   const int y0 = MIN2(b->y, b->y + b->height), y1 = MAX2(b->y, b->y + b->height);

   if (x0 > 0 || y0 > 0 || x1 < (int)w || y1 < (int)h)
      return false;
   return !info->scissor_enable ||
          (info->scissor.minx == 0 && info->scissor.miny == 0 && info->scissor.maxx >= w &&
           info->scissor.maxy >= h);
}

/* the context's state, which u_blitter's draw replaces and puts back
 * (scissor: the copy it restores, which outlives the draw) */
static void
blitter_save(struct sgx_context *ctx, struct pipe_scissor_state *scissor)
{
   unsigned n_samplers = 0, n_views = 0;

   for (unsigned i = 0; i < PIPE_MAX_SAMPLERS; i++)
      if (ctx->samplers[i])
         n_samplers = i + 1;
   for (unsigned i = 0; i < PIPE_MAX_SAMPLERS; i++)
      if (ctx->views[i])
         n_views = i + 1;
   util_blitter_save_vertex_buffers(ctx->blitter, ctx->vertex_buffers,
                                    ctx->num_vertex_buffers);
   util_blitter_save_vertex_elements(ctx->blitter, ctx->velems);
   util_blitter_save_vertex_shader(ctx->blitter, ctx->vs);
   util_blitter_save_so_targets(ctx->blitter, ctx->num_so_targets, ctx->so_targets,
                                MESA_PRIM_UNKNOWN);
   util_blitter_save_rasterizer(ctx->blitter, ctx->rasterizer);
   util_blitter_save_viewport(ctx->blitter, &ctx->viewport);
   util_blitter_save_scissor(ctx->blitter, scissor);
   util_blitter_save_fragment_shader(ctx->blitter, ctx->fs);
   /* with a geometry stage (SGX_DEBUG=gs) the blitter unbinds it for its
    * draw and binds back what it was given: unsaved, an invalid pointer */
   util_blitter_save_geometry_shader(ctx->blitter, ctx->gs);
   util_blitter_save_blend(ctx->blitter, ctx->blend);
   util_blitter_save_depth_stencil_alpha(ctx->blitter, ctx->dsa);
   /* the context's own: the blitter sets both for its draw and puts back
    * what it was given, and cso won't resend a value it thinks unchanged
    * (a stencil ref of 1 came back 0, a coverage mask of 0 came back all
    * samples, after a resolve blit) */
   util_blitter_save_stencil_ref(ctx->blitter, &ctx->stencil_ref);
   util_blitter_save_sample_mask(ctx->blitter, ctx->sample_mask, 0);
   util_blitter_save_framebuffer(ctx->blitter, &ctx->framebuffer);
   util_blitter_save_fragment_sampler_states(ctx->blitter, n_samplers,
                                             (void **)ctx->samplers);
   util_blitter_save_fragment_sampler_views(ctx->blitter, n_views, ctx->views);
   util_blitter_save_fragment_constant_buffer_slot(
      ctx->blitter, &ctx->constants[MESA_SHADER_FRAGMENT]);
   /* (sgx_blit checked it: the blitter's own draws drop it) */
   util_blitter_save_render_condition(ctx->blitter,
                                      (struct pipe_query *)ctx->cond_query,
                                      ctx->cond_cond, ctx->cond_mode);
}

/* SGX_BLIT_TEX544=0: the SGX544's same-size blits take u_blitter's own texelFetch program (A/B) */
DEBUG_GET_ONCE_BOOL_OPTION(sgx_blit_tex544, "SGX_BLIT_TEX544", true)

/* The SGX544's program for a same-size blit: u_blitter reads such a blit with texelFetch (its txf
 * program, a 24-register window here), which took 29 ms for 1024 x 1024 on the S4 and 47 ms on the
 * tablet, a 4x resolve's whole cost; a plain read at the texel's center takes 3.2 ms on the S4
 * (sgx_msfbo_es3 blitcost, texcost). u_blitter still hands the program the texel coordinates it
 * gives its txf one (the source box, the pixel's center half a texel in), so this one scales them
 * by the source's size and reads with its sampler (NEAREST, as u_blitter takes for an unscaled
 * blit). One a source size, kept in blit_fs544. */
static void *
blit_fs544(struct sgx_context *ctx, unsigned w, unsigned h)
{
   struct tgsi_token tokens[SGX_BLIT_FS544_TOKENS];
   struct pipe_shader_state ss;
   char text[SGX_BLIT_FS544_TEXT_BYTES];
   void *fs;

   for (unsigned i = 0; i < ARRAY_SIZE(ctx->blit_fs544); i++)
      if (ctx->blit_fs544[i].fs && ctx->blit_fs544[i].w == w && ctx->blit_fs544[i].h == h)
         return ctx->blit_fs544[i].fs;
   snprintf(text, sizeof(text),
            "FRAG\n"
            "DCL IN[0], GENERIC[0], LINEAR\n"
            "DCL OUT[0], COLOR\n"
            "DCL SAMP[0]\n"
            "DCL SVIEW[0], 2D, FLOAT\n"
            "DCL TEMP[0]\n"
            "IMM[0] FLT32 { %.9g, %.9g, 0.0, 0.0 }\n"
            "MUL TEMP[0].xy, IN[0].xyyy, IMM[0].xyyy\n"
            "TEX OUT[0], TEMP[0], SAMP[0], 2D\n"
            "END\n",
            1.0 / w, 1.0 / h);
   if (!tgsi_text_translate(text, tokens, ARRAY_SIZE(tokens))) {
      fprintf(stderr, "sgx: the blit program did not parse\n");
      return NULL;
   }
   pipe_shader_state_from_tgsi(&ss, tokens);
   fs = ctx->base.create_fs_state(&ctx->base, &ss);
   if (!fs)
      return NULL;
   unsigned i = ctx->blit_fs544_next++ % ARRAY_SIZE(ctx->blit_fs544);
   if (ctx->blit_fs544[i].fs)
      ctx->base.delete_fs_state(&ctx->base, ctx->blit_fs544[i].fs);
   ctx->blit_fs544[i].w = w;
   ctx->blit_fs544[i].h = h;
   ctx->blit_fs544[i].fs = fs;
   return fs;
}

/* blit_fs544's program for this blit, or NULL for u_blitter's own: an SGX544 color blit of the
 * same size from level 0 of a one-sample 2D source, its box inside the source (u_blitter's txf
 * case, which gives the texel coordinates blit_fs544 scales) */
static void *
blit_fs544_for(struct sgx_context *ctx, const struct pipe_blit_info *info)
{
   const struct pipe_resource *src = info->src.resource;
   const struct pipe_box *s = &info->src.box, *d = &info->dst.box;
   const int x0 = MIN2(s->x, s->x + s->width), x1 = MAX2(s->x, s->x + s->width);
   const int y0 = MIN2(s->y, s->y + s->height), y1 = MAX2(s->y, s->y + s->height);

   if (sgx_screen(ctx->base.screen)->core->usse != SGX_USSE2 || !debug_get_option_sgx_blit_tex544() ||
       src->target != PIPE_TEXTURE_2D || src->nr_samples > 1 || info->src.level ||
       d->width != abs(s->width) || d->height != abs(s->height) || x0 < 0 || y0 < 0 ||
       x1 > (int)src->width0 || y1 > (int)src->height0 || x1 == x0 || y1 == y0)
      return NULL;
   return blit_fs544(ctx, src->width0, src->height0);
}

/* A level of a mipmapped render target made from the one before it, glGenerateMipmap's blit
 * (util_gen_mipmap): on the SGX544 the source level is sampled where it was rendered, a view of
 * that level alone (sgx_draw544.c linear_rt_pitch), and the render writes the next level's rows.
 * It took the CPU, reading every level back out of the device: glmark2 terrain's 2048 x 1536
 * screen texture, twice a frame (SGX_RT_LEVEL_INPLACE=0 keeps that). */
static bool
blit_mip_step(const struct sgx_context *ctx, const struct pipe_blit_info *info)
{
   struct pipe_resource *p = info->src.resource;

   return ctx->knobs.rt_level_inplace && p == info->dst.resource &&
          sgx_screen(p->screen)->core->usse == SGX_USSE2 && sgx544_level_rows(p) &&
          info->dst.level == info->src.level + 1 && !info->src.box.z && !info->dst.box.z &&
          info->src.format == p->format && info->dst.format == p->format && sgx_resource(p)->rendered;
}

/* a destination the blitter's draw renders: a word a texel, or on a USSE1 core
 * RG16F / RGBA16F's planes of F16 pairs, a pass a plane as any draw into them
 * (ioquake3's opengl2 renderer blits the frame into its RGBA16F target) */
static bool
blit_dst_size_ok(const struct sgx_context *ctx, enum pipe_format format)
{
   return util_format_get_blocksize(format) == 4 ||
          (sgx_tex_half_pairs(format) &&
           sgx_screen(ctx->base.screen)->core->usse != SGX_USSE2);
}

static bool
sgx_blit_gpu(struct pipe_context *pctx, const struct pipe_blit_info *info)
{
   struct sgx_context *ctx = sgx_context(pctx);
   struct sgx_resource *src = sgx_resource(info->src.resource);
   struct sgx_resource *dst = sgx_resource(info->dst.resource);
   /* st hands the clipped destination of a blit to the driver as info->scissor
    * (it clips against the scissor and the framebuffer bounds), and the
    * blitter draws in it.  save_scissor must restore the context's scissor,
    * not {0}: with {0}, later draws of the context, until st re-sends the
    * scissor (GL_SCISSOR_TEST on, same rectangle), are clipped to nothing. */
   struct pipe_scissor_state scissor = ctx->scissor;

   /* (a scissor, st's clip of a scaled blit: the blitter draws in it) */
   if (!ctx->blitter || info->mask != PIPE_MASK_RGBA || info->alpha_blend ||
       info->num_window_rectangles || info->src.box.depth != 1 ||
       info->dst.box.depth != 1 ||
       ((info->dst.level || info->src.level || src == dst) && !blit_mip_step(ctx, info)) ||
       !sgx_resource_sampleable(src) ||
       !blit_dst_ok(pctx->screen, dst, info->dst.format, blit_covers_dst(info),
                    ctx->rt_copy_new_chain) ||
       !blit_dst_size_ok(ctx, info->dst.format) ||
       util_format_is_pure_integer(info->src.format) ||
       util_format_is_depth_or_stencil(info->src.format))
      return false;
   blitter_save(ctx, &scissor);
   SGX_DBG(DRAW, "GPU blit %s %ux%u (%d,%d %dx%d) -> %s %ux%u (%d,%d %dx%d)\n",
           util_format_short_name(info->src.format), info->src.resource->width0,
           info->src.resource->height0, info->src.box.x, info->src.box.y,
           info->src.box.width, info->src.box.height,
           util_format_short_name(info->dst.format), info->dst.resource->width0,
           info->dst.resource->height0, info->dst.box.x, info->dst.box.y,
           info->dst.box.width, info->dst.box.height);
   util_blitter_blit(ctx->blitter, info, blit_fs544_for(ctx, info));
   return true;
}

/*
 * The ZLS copy (sgx_resource_zls_for_sampling): a depth texture a render
 * stored into, its depth carried from the ZLS buffer into its sampled copy by
 * a render, where it can't be sampled in the buffer (sgx_resource_zls_direct:
 * NPOT, or under 32 x 16).  The CPU way waits for the GPU to go idle and
 * re-encodes the whole texture through the write-combined buffer.
 *
 * At one sample the buffer keeps 16 x 16 Morton tiles (y in bit 0) row-major
 * over the width padded to 32 (sgx_resource.c zls_index): the order of a
 * twiddled texture's 16 x 16 tiles (sgx_texture.c twiddle_index).  So it is
 * read as a twiddled R32F texture m tiles wide whose k-th tile is the
 * buffer's, and the program finds texel (x, y)'s tile, k = (y / 16) T +
 * x / 16 with T tiles across the buffer, and writes the word into the
 * sampled copy's F32 rows (sgx_resource_target's depth case).  F32 holds the
 * integers exactly: k < 2^14.  Not on a USSE2 core (the SGX544), whose ZLS
 * buffer keeps the host-tiled order (sgx_resource.c zls_ht).
 */
static bool
zls_copy_ok(const struct sgx_context *ctx, const struct sgx_resource *res)
{
   const struct pipe_resource *p = &res->base;

   return ctx->blitter && sgx_tex_depth(p->format) &&
          p->target == PIPE_TEXTURE_2D && !p->last_level &&
          p->array_size <= 1 && p->nr_samples <= 1 && p->width0 <= 2048 &&
          p->height0 <= 2048 && sgxws_bo_valid(&res->zls) &&
          res->zls_newest && !res->zls_invalid && !res->zls_level &&
          !res->zls_layer && res->zls_samples <= 1 &&
          res->zls_w == p->width0 && res->zls_h == p->height0 &&
          !sgx_tex_word_chain(p) &&
          !(sgx_drv_debug & SGX_DEBUG_NO_ZLS_SAMPLE) &&
          sgx_screen(p->screen)->core->zls_morton &&
          sgx_screen(p->screen)->core->usse != SGX_USSE2;
}

/* the ZLS buffer's depth as a 16m x 16rows twiddled R32F texture, its memory
 * res's (borrowed: freed with res, which waits for the GPU first) */
static struct pipe_resource *
zls_tiles_res(struct sgx_resource *res, unsigned m, unsigned rows)
{
   struct sgx_resource *a = CALLOC_STRUCT(sgx_resource);

   if (!a)
      return NULL;
   a->base.target = PIPE_TEXTURE_2D;
   a->base.format = PIPE_FORMAT_R32_FLOAT;
   a->base.width0 = 16 * m;
   a->base.height0 = 16 * rows;
   a->base.depth0 = 1;
   a->base.array_size = 1;
   a->base.bind = PIPE_BIND_SAMPLER_VIEW;
   a->base.screen = res->base.screen;
   pipe_reference_init(&a->base.reference, 1);
   a->bo = res->zls;
   a->borrowed = true;
   a->texture = true;
   a->stride = a->base.width0 * 4;
   return &a->base;
}

/* the program of one layout: T tiles across the buffer, m across the
 * texture, rows of them */
static void *
zls_copy_fs(struct sgx_context *ctx, unsigned t, unsigned m, unsigned rows)
{
   uint32_t key = t | m << 8 | rows << 16;
   struct tgsi_token tokens[1024];
   struct pipe_shader_state ss;
   char text[2048];
   void *fs;

   for (unsigned i = 0; i < ARRAY_SIZE(ctx->zls_fs); i++)
      if (ctx->zls_fs[i].fs && ctx->zls_fs[i].key == key)
         return ctx->zls_fs[i].fs;
   snprintf(text, sizeof(text),
            "FRAG\n"
            "PROPERTY FS_COORD_ORIGIN UPPER_LEFT\n"
            "PROPERTY FS_COORD_PIXEL_CENTER HALF_INTEGER\n"
            "DCL IN[0], POSITION, LINEAR\n"
            "DCL OUT[0], COLOR\n"
            "DCL SAMP[0]\n"
            "DCL SVIEW[0], 2D, FLOAT\n"
            "DCL TEMP[0..2]\n"
            "IMM[0] FLT32 { 0.0625, 16.0, %.9g, %u.0 }\n"
            "IMM[1] FLT32 { %u.0, 0.5, %.9g, %.9g }\n"
            /* x, y; their tile; inside it */
            "FLR TEMP[0].xy, IN[0].xyyy\n"
            "MUL TEMP[1].xy, TEMP[0].xyyy, IMM[0].xxxx\n"
            "FLR TEMP[1].xy, TEMP[1].xyyy\n"
            "MAD TEMP[2].xy, TEMP[1].xyyy, -IMM[0].yyyy, TEMP[0].xyyy\n"
            /* k, then its row and column of the texture's tiles */
            "MAD TEMP[1].x, TEMP[1].yyyy, IMM[1].xxxx, TEMP[1].xxxx\n"
            "MUL TEMP[1].y, TEMP[1].xxxx, IMM[0].zzzz\n"
            "FLR TEMP[1].y, TEMP[1].yyyy\n"
            "MAD TEMP[1].x, TEMP[1].yyyy, -IMM[0].wwww, TEMP[1].xxxx\n"
            /* the texel's center */
            "MAD TEMP[0].xy, TEMP[1].xyyy, IMM[0].yyyy, TEMP[2].xyyy\n"
            "ADD TEMP[0].xy, TEMP[0].xyyy, IMM[1].yyyy\n"
            "MUL TEMP[0].xy, TEMP[0].xyyy, IMM[1].zwww\n"
            "TEX TEMP[0], TEMP[0], SAMP[0], 2D\n"
            "MOV OUT[0], TEMP[0].xxxx\n"
            "END\n",
            1.0 / m, m, t, 1.0 / (16 * m), 1.0 / (16 * rows));
   if (!tgsi_text_translate(text, tokens, ARRAY_SIZE(tokens))) {
      fprintf(stderr, "sgx: the ZLS copy program did not parse\n");
      return NULL;
   }
   pipe_shader_state_from_tgsi(&ss, tokens);
   fs = ctx->base.create_fs_state(&ctx->base, &ss);
   if (!fs)
      return NULL;
   unsigned i = ctx->zls_fs_next++ % ARRAY_SIZE(ctx->zls_fs);
   if (ctx->zls_fs[i].fs)
      ctx->base.delete_fs_state(&ctx->base, ctx->zls_fs[i].fs);
   ctx->zls_fs[i].key = key;
   ctx->zls_fs[i].fs = fs;
   return fs;
}

bool
sgx_zls_copy_gpu(struct sgx_context *ctx, struct sgx_resource *res)
{
   unsigned w = res->base.width0, h = res->base.height0;
   unsigned t = align(w, 32) / 16, tiles = t * (align(h, 16) / 16);
   unsigned m = MIN2(128, util_next_power_of_two(t));
   unsigned rows = util_next_power_of_two(DIV_ROUND_UP(tiles, m));
   struct pipe_scissor_state scissor = ctx->scissor;
   struct pipe_resource *tiles_res;
   struct pipe_blit_info info;
   uint32_t rendered = res->rendered;
   bool drawn;
   void *fs;

   if (!zls_copy_ok(ctx, res) || !(fs = zls_copy_fs(ctx, t, m, rows)) ||
       !(tiles_res = zls_tiles_res(res, m, rows)))
      return false;
   /* the render that stores the buffer goes first */
   if (ctx->recording_zs == res && sgx_recording(ctx))
      sgx_flush_frame(ctx);
   memset(&info, 0, sizeof(info));
   info.src.resource = tiles_res;
   info.src.format = PIPE_FORMAT_R32_FLOAT;
   u_box_2d(0, 0, tiles_res->width0, tiles_res->height0, &info.src.box);
   info.dst.resource = &res->base;
   info.dst.format = PIPE_FORMAT_R32_FLOAT;
   u_box_2d(0, 0, w, h, &info.dst.box);
   info.mask = PIPE_MASK_RGBA;
   info.filter = PIPE_TEX_FILTER_NEAREST;
   SGX_DBG(SYNC, "ZLS copy on the GPU: %s %ux%u, %u tiles a row, read as %ux%u\n",
           util_format_short_name(res->base.format), w, h, t,
           tiles_res->width0, tiles_res->height0);
   blitter_save(ctx, &scissor);
   /* (begin_frame marks level 0 rendered once the render into it starts) */
   res->rendered &= ~1u;
   util_blitter_blit(ctx->blitter, &info, fs);
   pipe_resource_reference(&tiles_res, NULL);
   drawn = res->rendered & 1;
   /* the CPU copy still comes from the buffer (zls_stored), not from the
    * render into the sampled copy */
   res->rendered = rendered;
   res->zls_sampled = drawn;
   return drawn;
}

/*
 * The SGX544's sampled copy of a rendered mipmap, made on the GPU.
 *
 * A mipmap is sampled twiddled (sgx_tex544.h), and the PBE writes rows only, so a mipmapped
 * render target (every level rows: sgx_resource_target) was sampled through a copy the CPU made:
 * it waited for the renders, read every level back out of the device into the CPU copy and
 * twiddled that into shadow544 (sgx_draw544.c, sgx_tex544_shadow). glmark2 terrain does that to
 * its 2048 x 1536 screen texture twice a frame: about 1.3 s of its 3.1 s frame on the A31.
 *
 * Here the GPU writes shadow544 instead, a render whose target is shadow544's memory taken as rows
 * of a window SGX_GPU_SHADOW_WINDOW texels wide. A pixel of those rows is a texel index of the
 * chain; its level's place gives the index inside the level, and the pixel program undoes the
 * twiddle: the index's odd bits are x, the even ones y (sgx544_tex_twiddle), split by a table of
 * the window's width (gshadow_lut: entry k is k's odd and even bits gathered, X(k) and Y(k)) read
 * twice, for the column and for the row. Beyond one min(pw, ph) square the squares follow along
 * the longer side. The texel is then read from the level's rows where they lie (a one-level
 * view: sgx_draw544.c linear_rt_pitch), NEAREST at its center, and stored as it is.
 *
 * Each level is a draw of its own into the window (the levels lie one after the other, each
 * within whole rows or within one row); a window as high as a render target may be is one
 * render. The padding texels are written with the edge's (never sampled, as on the CPU). The rows
 * past the chain's end up to the window's last row are inside the allocation (shadow544_bytes).
 * The CPU copy is left as it is, the levels still marked rendered: a map reads them back as
 * before.
 */
#define GPU_SHADOW_WINDOW_LOG2   11u /* the window's rows: 2048 texels, the table's length too */
#define GPU_SHADOW_WINDOW        (1u << GPU_SHADOW_WINDOW_LOG2)
#define GPU_SHADOW_LUT_UNORM_MAX 255.0 /* the table's bytes as the sampler gives them */
#define GPU_SHADOW_TEXEL_BYTES   4u
#define GPU_SHADOW_ALLOC_ALIGN   4096u
#define GPU_SHADOW_LEVELS_MAX    (PIPE_MAX_TEXTURE_LEVELS + 1) /* and the chain's end (sgx544_tex_chain_end) */
#define GPU_SHADOW_TEXT_BYTES    4096u
#define GPU_SHADOW_TOKENS        1024u
/* the bits of a twiddled index that are x's and y's, from bit 0 up by two (sgx_tex544.c TWIDDLE_*) */
#define GPU_SHADOW_X_FIRST_BIT   1u
#define GPU_SHADOW_Y_FIRST_BIT   0u

/* k's bits at odd places gathered (x), or at even ones (y) */
static unsigned
gshadow_bits(unsigned k, unsigned first)
{
   unsigned v = 0;

   for (unsigned b = first, i = 0; b < GPU_SHADOW_WINDOW_LOG2; b += 2, i++)
      v |= (k >> b & 1u) << i;
   return v;
}

static bool
gshadow_lut(struct sgx_context *ctx)
{
   struct pipe_context *pctx = &ctx->base;
   struct pipe_resource templ = {
      .target = PIPE_TEXTURE_2D,
      .format = PIPE_FORMAT_R8G8B8A8_UNORM,
      .width0 = GPU_SHADOW_WINDOW,
      .height0 = 1,
      .depth0 = 1,
      .array_size = 1,
      .bind = PIPE_BIND_SAMPLER_VIEW,
   };
   struct pipe_sampler_view vt;
   struct pipe_sampler_state ss = {
      .wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
      .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
      .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
      .min_img_filter = PIPE_TEX_FILTER_NEAREST,
      .mag_img_filter = PIPE_TEX_FILTER_NEAREST,
      .min_mip_filter = PIPE_TEX_MIPFILTER_NONE,
   };
   uint8_t *texels;

   if (ctx->gshadow_lut_view)
      return true;
   if (!(ctx->gshadow_lut = pctx->screen->resource_create(pctx->screen, &templ)))
      return false;
   if (!(texels = malloc(GPU_SHADOW_WINDOW * GPU_SHADOW_TEXEL_BYTES)))
      return false;
   for (unsigned k = 0; k < GPU_SHADOW_WINDOW; k++) {
      texels[k * GPU_SHADOW_TEXEL_BYTES + 0] = gshadow_bits(k, GPU_SHADOW_X_FIRST_BIT);
      texels[k * GPU_SHADOW_TEXEL_BYTES + 1] = gshadow_bits(k, GPU_SHADOW_Y_FIRST_BIT);
      texels[k * GPU_SHADOW_TEXEL_BYTES + 2] = 0;
      texels[k * GPU_SHADOW_TEXEL_BYTES + 3] = 0;
   }
   struct pipe_box box;

   u_box_2d(0, 0, GPU_SHADOW_WINDOW, 1, &box);
   pctx->texture_subdata(pctx, ctx->gshadow_lut, 0, 0, &box, texels,
                         GPU_SHADOW_WINDOW * GPU_SHADOW_TEXEL_BYTES, 0);
   free(texels);
   u_sampler_view_default_template(&vt, ctx->gshadow_lut, ctx->gshadow_lut->format);
   ctx->gshadow_lut_view = pctx->create_sampler_view(pctx, ctx->gshadow_lut, &vt);
   ctx->gshadow_sampler = pctx->create_sampler_state(pctx, &ss);
   return ctx->gshadow_lut_view && ctx->gshadow_sampler;
}

void
sgx_gpu_shadow_fini(struct sgx_context *ctx)
{
   for (unsigned i = 0; i < ARRAY_SIZE(ctx->gshadow_fs); i++)
      if (ctx->gshadow_fs[i].fs)
         ctx->base.delete_fs_state(&ctx->base, ctx->gshadow_fs[i].fs);
   if (ctx->gshadow_lut_view)
      pipe_sampler_view_reference(&ctx->gshadow_lut_view, NULL);
   if (ctx->gshadow_sampler)
      ctx->base.delete_sampler_state(&ctx->base, ctx->gshadow_sampler);
   pipe_resource_reference(&ctx->gshadow_lut, NULL);
}

/* the program of one level's place (sgx_gpu_shadow_key) */
static void *
gshadow_fs(struct sgx_context *ctx, const struct sgx_gpu_shadow_key *k)
{
   const unsigned win = 1u << k->win_log2, s_log2 = MIN2(k->pw_log2, k->ph_log2);
   const unsigned s = 1u << s_log2, s2 = s * s;
   /* x and y from the row's table entry: an even window width keeps the bits' parity, an odd one
    * trades them (the row's bit 0 is the index's bit win_log2) */
   const bool odd = k->win_log2 & 1;
   const double row_x = odd ? (double)(1u << ((k->win_log2 - 1) / 2)) : (double)(1u << (k->win_log2 / 2));
   const double row_y = odd ? (double)(1u << ((k->win_log2 + 1) / 2)) : row_x;
   const bool rows_in_square = k->whole_rows && s2 >= win;
   struct tgsi_token tokens[GPU_SHADOW_TOKENS];
   struct pipe_shader_state ss;
   char text[GPU_SHADOW_TEXT_BYTES];
   int n;
   void *fs;

   for (unsigned i = 0; i < ARRAY_SIZE(ctx->gshadow_fs); i++)
      if (ctx->gshadow_fs[i].fs && !memcmp(&ctx->gshadow_fs[i].key, k, sizeof(*k)))
         return ctx->gshadow_fs[i].fs;
   /* TEMP[0]: the column c and row r in the level; TEMP[1].x the square q, .y the index or row
    * inside it; TEMP[2].xy the texel; TEMP[3] the row's table entry */
   n = snprintf(text, sizeof(text),
                "FRAG\n"
                "PROPERTY FS_COORD_ORIGIN UPPER_LEFT\n"
                "PROPERTY FS_COORD_PIXEL_CENTER HALF_INTEGER\n"
                "DCL IN[0], POSITION, LINEAR\n"
                "DCL OUT[0], COLOR\n"
                "DCL SAMP[0]\n"
                "DCL SAMP[1]\n"
                "DCL SVIEW[0], 2D, FLOAT\n"
                "DCL SVIEW[1], 2D, FLOAT\n"
                "DCL TEMP[0..3]\n"
                "IMM[0] FLT32 { %u.0, %u.0, %.9g, %.9g }\n"   /* x0, row0, 1 / table, 0.5 / table */
                "IMM[1] FLT32 { %.9g, %u.0, %.9g, %u.0 }\n"   /* 1 / rows of a square, rows of one, 1 / s2, s2 */
                "IMM[2] FLT32 { %.1f, 0.5, %u.0, %.9g }\n"    /* the bytes' max, 0.5, s, (unused) */
                "IMM[3] FLT32 { %.9g, %.9g, %.9g, %.9g }\n"   /* 1 / w, 1 / h, 0.5 / w, 0.5 / h */
                "IMM[4] FLT32 { %.9g, %.9g, %u.0, 1.0 }\n"    /* the row entry's x and y scale, window */
                "FLR TEMP[0].xy, IN[0].xyyy\n"
                "ADD TEMP[0].xy, TEMP[0].xyyy, -IMM[0].xyyy\n",
                k->x0, k->row0, 1.0 / GPU_SHADOW_WINDOW, 0.5 / GPU_SHADOW_WINDOW,
                rows_in_square ? (double)win / s2 : 1.0, rows_in_square ? s2 / win : 1u, 1.0 / s2, s2,
                GPU_SHADOW_LUT_UNORM_MAX, s, 0.0,
                1.0 / k->w, 1.0 / k->h, 0.5 / k->w, 0.5 / k->h, row_x, row_y, win);
   if (rows_in_square) {
      /* the square: whole rows of it; the column's entry and the row's inside the square */
      n += snprintf(text + n, sizeof(text) - n,
                    "MUL TEMP[1].x, TEMP[0].yyyy, IMM[1].xxxx\n"
                    "FLR TEMP[1].x, TEMP[1].xxxx\n"
                    "MAD TEMP[1].y, TEMP[1].xxxx, -IMM[1].yyyy, TEMP[0].yyyy\n"
                    "MAD TEMP[2].x, TEMP[0].xxxx, IMM[0].zzzz, IMM[0].wwww\n"
                    "MOV TEMP[2].y, IMM[2].yyyy\n"
                    "TEX TEMP[2], TEMP[2], SAMP[1], 2D\n"
                    "MAD TEMP[3].x, TEMP[1].yyyy, IMM[0].zzzz, IMM[0].wwww\n"
                    "MOV TEMP[3].y, IMM[2].yyyy\n"
                    "TEX TEMP[3], TEMP[3], SAMP[1], 2D\n"
                    "MAD TEMP[2].xy, TEMP[2].xyyy, IMM[2].xxxx, IMM[2].yyyy\n"
                    "FLR TEMP[2].xy, TEMP[2].xyyy\n"
                    "MAD TEMP[3].xy, TEMP[3].xyyy, IMM[2].xxxx, IMM[2].yyyy\n"
                    "FLR TEMP[3].xy, TEMP[3].xyyy\n"
                    "MAD TEMP[2].x, TEMP[3].%s, IMM[4].xxxx, TEMP[2].xxxx\n"
                    "MAD TEMP[2].y, TEMP[3].%s, IMM[4].yyyy, TEMP[2].yyyy\n",
                    odd ? "yyyy" : "xxxx", odd ? "xxxx" : "yyyy");
   } else {
      /* the index in the level, its square and the index inside that */
      n += snprintf(text + n, sizeof(text) - n,
                    "MAD TEMP[1].y, TEMP[0].yyyy, IMM[4].zzzz, TEMP[0].xxxx\n"
                    "MUL TEMP[1].x, TEMP[1].yyyy, IMM[1].zzzz\n"
                    "FLR TEMP[1].x, TEMP[1].xxxx\n"
                    "MAD TEMP[1].y, TEMP[1].xxxx, -IMM[1].wwww, TEMP[1].yyyy\n"
                    "MAD TEMP[2].x, TEMP[1].yyyy, IMM[0].zzzz, IMM[0].wwww\n"
                    "MOV TEMP[2].y, IMM[2].yyyy\n"
                    "TEX TEMP[2], TEMP[2], SAMP[1], 2D\n"
                    "MAD TEMP[2].xy, TEMP[2].xyyy, IMM[2].xxxx, IMM[2].yyyy\n"
                    "FLR TEMP[2].xy, TEMP[2].xyyy\n");
   }
   /* the squares along the longer side (pw >= ph: along x, as sgx544_tex_twiddle) */
   const bool along_x = k->pw_log2 >= k->ph_log2;

   n += snprintf(text + n, sizeof(text) - n,
                 "MAD TEMP[2].%s, TEMP[1].xxxx, IMM[2].zzzz, TEMP[2].%s\n"
                 "MAD TEMP[2].xy, TEMP[2].xyyy, IMM[3].xyyy, IMM[3].zwww\n",
                 along_x ? "x" : "y", along_x ? "xxxx" : "yyyy");
   if (k->force_alpha)
      n += snprintf(text + n, sizeof(text) - n,
                    "TEX TEMP[3], TEMP[2], SAMP[0], 2D\n"
                    "MOV OUT[0].xyz, TEMP[3].xyzz\n"
                    "MOV OUT[0].w, IMM[4].wwww\n"
                    "END\n");
   else
      n += snprintf(text + n, sizeof(text) - n, "TEX OUT[0], TEMP[2], SAMP[0], 2D\nEND\n");
   if (n >= (int)sizeof(text) || !tgsi_text_translate(text, tokens, ARRAY_SIZE(tokens))) {
      fprintf(stderr, "sgx: the GPU sampled copy's program did not parse\n%s", text);
      return NULL;
   }
   pipe_shader_state_from_tgsi(&ss, tokens);
   fs = ctx->base.create_fs_state(&ctx->base, &ss);
   if (!fs)
      return NULL;
   unsigned i = ctx->gshadow_fs_next++ % ARRAY_SIZE(ctx->gshadow_fs);

   if (ctx->gshadow_fs[i].fs)
      ctx->base.delete_fs_state(&ctx->base, ctx->gshadow_fs[i].fs);
   ctx->gshadow_fs[i].key = *k;
   ctx->gshadow_fs[i].fs = fs;
   return fs;
}

/* a 2D one-level texture over bytes of another's memory (borrowed, as zls_tiles_res's): rows of
 * w x h at pitch w (align: sgx_tex_target_pitch), a render target if rt */
static struct pipe_resource *
gshadow_rows_res(struct sgx_resource *of, const struct sgxws_bo *bo, uint32_t offset,
                 enum pipe_format format, unsigned w, unsigned h)
{
   struct sgx_resource *a = CALLOC_STRUCT(sgx_resource);

   if (!a)
      return NULL;
   a->base.target = PIPE_TEXTURE_2D;
   a->base.format = format;
   a->base.width0 = w;
   a->base.height0 = h;
   a->base.depth0 = 1;
   a->base.array_size = 1;
   a->base.bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET;
   a->base.screen = of->base.screen;
   pipe_reference_init(&a->base.reference, 1);
   a->bo = *bo;
   a->bo.va += offset;
   a->bo.map = (uint32_t *)((uint8_t *)bo->map + offset);
   a->borrowed = true;
   a->texture = true;
   a->stride = w * GPU_SHADOW_TEXEL_BYTES;
   a->rows544_used = true; /* (counted with of: sgx_tex544_rows_used) */
   return &a->base;
}

bool
sgx_tex544_gpu_shadow_current(const struct sgx_resource *res, bool half)
{
   return res->shadow544_gpu && !half && !res->shadow544_half && res->shadow544.va &&
          res->shadow544_render_gen == res->render_gen544 && res->shadow544_gen == res->write_gen544;
}

/* a level of the chain the window holds: where its texels are, how many, from which level */
struct gshadow_level {
   uint32_t first;          /* the level's first texel in the chain */
   unsigned pw_log2, ph_log2, from;
};

/* whether res is a mipmap the GPU path makes the sampled copy of */
static bool
gshadow_ok(const struct sgx_context *ctx, const struct pipe_sampler_view *view,
           struct sgx544_tex_fmt *f)
{
   struct pipe_resource *p = view->texture;
   const struct sgx_resource *res = sgx_resource(p);

   return ctx->knobs.rt_gpu_shadow && ctx->knobs.rt_level_inplace && ctx->blitter &&
          !ctx->blitter->running && sgx_screen(p->screen)->core->usse == SGX_USSE2 && res->texture &&
          /* (every level's rows rendered: a level the CPU wrote is not in its rows) */
          p->last_level && (res->rendered & BITFIELD_MASK(p->last_level + 1)) ==
                              BITFIELD_MASK(p->last_level + 1) &&
          view->target == PIPE_TEXTURE_2D &&
          view->u.tex.first_level != view->u.tex.last_level && sgx544_level_rows(p) &&
          (p->format == PIPE_FORMAT_B8G8R8A8_UNORM || p->format == PIPE_FORMAT_B8G8R8X8_UNORM) &&
          view->format == p->format && !sgx544_tex_copy_half(p, view->format) &&
          sgx544_tex_copy_format(p, false, f) && f->unit_bytes == GPU_SHADOW_TEXEL_BYTES &&
          !f->etc1 && !f->halves && !f->srgb_half && !f->widen8 && !f->snorm8 && !f->snorm16 &&
          !f->zf32 && f->block_w == 1 && f->block_h == 1 && p->width0 <= GPU_SHADOW_WINDOW &&
          p->height0 <= GPU_SHADOW_WINDOW && sgxws_bo_valid(&res->bo);
}

bool
sgx_tex544_gpu_shadow(struct sgx_context *ctx, const struct pipe_sampler_view *view)
{
   struct pipe_context *pctx = &ctx->base;
   struct sgx_screen *screen = sgx_screen(pctx->screen);
   struct pipe_resource *p = view->texture;
   struct sgx_resource *res = sgx_resource(p);
   struct gshadow_level lv[GPU_SHADOW_LEVELS_MAX];
   struct sgx544_tex_fmt f;
   unsigned n = 0;
   uint64_t t0;

   if (!gshadow_ok(ctx, view, &f))
      return false;
   if (sgx_tex544_gpu_shadow_current(res, false))
      return true;
   t0 = os_time_get_nano();
   /* the levels and the chain's end, a copy of the last (sgx544_tex_encode_level) */
   for (unsigned l = 0; l <= p->last_level; l++) {
      const bool end = sgx544_tex_chain_end(p->width0, p->height0, l);

      for (unsigned e = 0; e <= (unsigned)end; e++) {
         const unsigned at = l + e;

         lv[n++] = (struct gshadow_level){
            .first = (uint32_t)(sgx544_tex_level_offset(&f, p->width0, p->height0, at) /
                                GPU_SHADOW_TEXEL_BYTES),
            .pw_log2 = util_logbase2(sgx544_tex_pad(u_minify(p->width0, at))),
            .ph_log2 = util_logbase2(sgx544_tex_pad(u_minify(p->height0, at))),
            .from = l,
         };
      }
   }
   /* the window: as wide as the largest level, up to the table */
   const unsigned top = lv[0].pw_log2 + lv[0].ph_log2;
   const unsigned win_log2 = MIN2(top, GPU_SHADOW_WINDOW_LOG2), win = 1u << win_log2;
   const unsigned rows_max = MIN2(pctx->screen->caps.max_render_target_size, SGX544_T1_SIZE_MAX);
   const struct gshadow_level *last = &lv[n - 1];
   const uint32_t end = last->first + (1u << (last->pw_log2 + last->ph_log2));
   /* (and the chain's room as the CPU's copy has it, which may be made into it later) */
   const uint32_t need =
      align(MAX2(DIV_ROUND_UP(end, win) * win * GPU_SHADOW_TEXEL_BYTES,
                 (uint32_t)sgx544_tex_face_stride(&f, p->width0, p->height0, p->last_level)),
            GPU_SHADOW_ALLOC_ALIGN);

   if (win < sgx_tex_row_align(pctx->screen) ||
       sgx_tex_target_pitch(p, win, 1) != win)
      return false;
   if (!res->shadow544.va) {
      simple_mtx_lock(&screen->lock);
      int e = sgxws_bo_alloc(screen->dev, &res->shadow544, SGXWS_MEM_TEXTURE, need, 0x1000);
      simple_mtx_unlock(&screen->lock);
      if (e) {
         memset(&res->shadow544, 0, sizeof(res->shadow544));
         return false;
      }
      res->shadow544_bytes = need;
   } else if (res->shadow544_bytes < need) {
      return false; /* (the CPU's copy, of the chain's size alone) */
   }
   if (!gshadow_lut(ctx))
      return false;
   /* the renders into the rows go first */
   sgx_flush_resource_writes(ctx, res);

   struct pipe_sampler_view *keep_view = NULL;
   void *keep_sampler = ctx->samplers[1];
   uint32_t seq_rows = 0, seq_copy = 0;
   bool ok = true;

   pipe_sampler_view_reference(&keep_view, ctx->views[1]);
   for (unsigned i = 0; i < n && ok;) {
      /* a window: levels while its rows fit a render target */
      const uint32_t base_row = lv[i].first / win;
      unsigned j = i, rows = 0;

      while (j < n) {
         const uint32_t texels = 1u << (lv[j].pw_log2 + lv[j].ph_log2);
         const uint32_t last_row = (lv[j].first + texels - 1) / win;

         if (last_row - base_row + 1 > rows_max)
            break;
         rows = last_row - base_row + 1;
         j++;
      }
      if (j == i) {
         ok = false;
         break;
      }
      struct pipe_resource *dst =
         gshadow_rows_res(res, &res->shadow544, base_row * win * GPU_SHADOW_TEXEL_BYTES, p->format, win, rows);

      if (!dst) {
         ok = false;
         break;
      }
      for (; i < j && ok; i++) {
         const struct gshadow_level *l = &lv[i];
         const unsigned w = u_minify(p->width0, l->from), h = u_minify(p->height0, l->from);
         const uint32_t texels = 1u << (l->pw_log2 + l->ph_log2);
         const struct sgx_gpu_shadow_key key = {
            .x0 = texels >= win ? 0 : l->first % win,
            .row0 = l->first / win - base_row,
            .w = w,
            .h = h,
            .win_log2 = win_log2,
            .pw_log2 = l->pw_log2,
            .ph_log2 = l->ph_log2,
            .whole_rows = texels >= win,
            .force_alpha = !util_format_has_alpha(p->format),
         };
         void *fs = gshadow_fs(ctx, &key);
         struct pipe_resource *src =
            fs && sgx_tex_target_pitch(p, w, h) == align(w, sgx_tex_row_align(pctx->screen))
               ? gshadow_rows_res(res, &res->bo, (uint32_t)sgx_tex_offset(p, l->from, 0), p->format, w, h)
               : NULL;
         struct pipe_scissor_state scissor = ctx->scissor;
         struct pipe_blit_info info;

         if (!src) {
            ok = false;
            break;
         }
         memset(&info, 0, sizeof(info));
         info.src.resource = src;
         info.src.format = p->format;
         u_box_2d(0, 0, w, h, &info.src.box);
         info.dst.resource = dst;
         info.dst.format = p->format;
         u_box_2d(key.x0, key.row0, texels >= win ? win : texels, texels >= win ? texels / win : 1,
                  &info.dst.box);
         info.mask = PIPE_MASK_RGBA;
         info.filter = PIPE_TEX_FILTER_NEAREST;
         blitter_save(ctx, &scissor);
         pctx->set_sampler_views(pctx, MESA_SHADER_FRAGMENT, 1, 1, 0, &ctx->gshadow_lut_view);
         pctx->bind_sampler_states(pctx, MESA_SHADER_FRAGMENT, 1, 1, &ctx->gshadow_sampler);
         util_blitter_blit(ctx->blitter, &info, fs);
         /* (the rows were sampled where they lie: a write to them waits for this render) */
         if (!seq_rows || sgxws_seq_after(sgx_resource(src)->use_seq, seq_rows))
            seq_rows = sgx_resource(src)->use_seq;
         ctx->stats.gpu_shadow_px += (uint64_t)texels;
         pipe_resource_reference(&src, NULL);
      }
      /* the window's render goes before it is let go (it is the recording target) */
      seq_copy = sgx_resource(dst)->use_seq;
      sgx_flush_resource_writes(ctx, sgx_resource(dst));
      pipe_resource_reference(&dst, NULL);
   }
   pctx->set_sampler_views(pctx, MESA_SHADER_FRAGMENT, 1, 1, 0, &keep_view);
   pctx->bind_sampler_states(pctx, MESA_SHADER_FRAGMENT, 1, 1, &keep_sampler);
   pipe_sampler_view_reference(&keep_view, NULL);
   if (seq_rows && (!res->use_seq || sgxws_seq_after(seq_rows, res->use_seq)))
      res->use_seq = seq_rows;
   if (seq_copy)
      res->shadow544_seq = seq_copy;
   if (!ok) {
      /* (part of it written: the CPU makes it again) */
      res->shadow544_gpu = false;
      res->shadow544_gen = res->write_gen544 - 1;
      return false;
   }
   res->shadow544_gpu = true;
   res->shadow544_half = false;
   res->shadow544_render_gen = res->render_gen544;
   res->shadow544_gen = res->write_gen544;
   ctx->stats.gpu_shadows++;
   ctx->stats.gpu_shadow_ns += os_time_get_nano() - t0;
   SGX_DBG(DRAW, "SGX544: %s %ux%u, %u levels: its sampled copy made on the GPU from its rows\n",
           util_format_short_name(p->format), p->width0, p->height0, p->last_level + 1);
   return true;
}

/* A depth and/or stencil blit on the CPU: nearest (the only filter GL allows
 * for them), any scale, mirrored or not, between formats util_format can
 * unpack and pack.  Depth scaled LINEAR (util_gen_mipmap's levels) is
 * bilinear, a 2x2 box at 2:1: nearest took one texel of four, half a texel
 * off at each level.  The source map brings the CPU copy up from the ZLS
 * buffer (sample 0 of a 4x one: a resolve may take any one sample) and the
 * destination's unmap writes it back (sgx_resource.c, zls_write).  With a
 * scissor only the pixels inside it change; the rest keep what they held. */
static bool
sgx_blit_zs(struct pipe_context *pctx, const struct pipe_blit_info *info)
{
   const struct pipe_box *sb = &info->src.box, *db = &info->dst.box;
   enum pipe_format sf = info->src.format, df = info->dst.format;
   const struct util_format_description *sd = util_format_description(sf),
                                        *dd = util_format_description(df);
   bool z = (info->mask & PIPE_MASK_Z) && util_format_has_depth(sd) &&
            util_format_has_depth(dd),
        s = (info->mask & PIPE_MASK_S) && util_format_has_stencil(sd) &&
            util_format_has_stencil(dd);
   int sw = abs(sb->width), sh = abs(sb->height), dw = abs(db->width),
       dh = abs(db->height);
   struct pipe_transfer *st, *dt;
   uint8_t *src, *dst;

   if (!z && !s)
      return true; /* nothing either side has */
   if (info->render_condition_enable || info->num_window_rectangles ||
       sb->depth != 1 || db->depth != 1 || !sw || !sh || !dw || !dh)
      return false;

   /* the destination box's columns and rows the scissor keeps */
   int bx = MIN2(db->x, db->x + db->width), by = MIN2(db->y, db->y + db->height);
   int cx0 = 0, cy0 = 0, cx1 = dw, cy1 = dh;

   if (info->scissor_enable) {
      cx0 = MAX2(0, (int)info->scissor.minx - bx);
      cy0 = MAX2(0, (int)info->scissor.miny - by);
      cx1 = MIN2(dw, (int)info->scissor.maxx - bx);
      cy1 = MIN2(dh, (int)info->scissor.maxy - by);
      if (cx0 >= cx1 || cy0 >= cy1)
         return true;
   }
   src = pipe_texture_map(pctx, info->src.resource, info->src.level, sb->z,
                          PIPE_MAP_READ, MIN2(sb->x, sb->x + sb->width),
                          MIN2(sb->y, sb->y + sb->height), sw, sh, &st);
   if (!src)
      return false;
   /* not a discard: a depth-only blit keeps the stencil (and the other way) */
   dst = pipe_texture_map(pctx, info->dst.resource, info->dst.level, db->z,
                          PIPE_MAP_READ_WRITE, bx, by, dw, dh, &dt);
   if (!dst) {
      pipe_texture_unmap(pctx, st);
      return false;
   }
   sgx_tex_fprint_inherit(sgx_resource(info->dst.resource),
                          sgx_resource(info->src.resource));
   unsigned sbpp = util_format_get_blocksize(sf);
   bool lin = z && info->filter == PIPE_TEX_FILTER_LINEAR &&
              (sw != dw || sh != dh);
   float *zr = malloc(sizeof(float) * dw);
   uint8_t *sr = malloc(dw);
   float *r0 = lin ? malloc(sizeof(float) * 2 * sw) : NULL;
   float *r1 = r0 ? r0 + sw : NULL;

   for (int y = 0; y < dh && zr && sr && (!lin || r0); y++) {
      int sy = CLAMP((int)((y + 0.5f) * sh / dh), 0, sh - 1);
      int yy = db->height < 0 ? dh - 1 - y : y;

      if (sb->height < 0)
         sy = sh - 1 - sy;
      if (yy < cy0 || yy >= cy1)
         continue;
      /* a scissored row: what is outside it packs back as it was */
      if (info->scissor_enable) {
         if (z)
            util_format_unpack_z_float(df, zr, dst + yy * dt->stride, dw);
         if (s)
            util_format_unpack_s_8uint(df, sr, dst + yy * dt->stride, dw);
      }
      for (int x = 0; x < dw && (!lin || s); x++) {
         int sx = CLAMP((int)((x + 0.5f) * sw / dw), 0, sw - 1);
         int xx = db->width < 0 ? dw - 1 - x : x;
         const uint8_t *p = src + sy * st->stride +
                            (sb->width < 0 ? sw - 1 - sx : sx) * sbpp;

         if (xx < cx0 || xx >= cx1)
            continue;
         if (z && !lin)
            util_format_unpack_z_float(sf, &zr[xx], p, 1);
         if (s)
            util_format_unpack_s_8uint(sf, &sr[xx], p, 1);
      }
      if (lin) {
         float fy = (y + 0.5f) * sh / dh - 0.5f, wy = fy - floorf(fy);
         int y0 = CLAMP((int)floorf(fy), 0, sh - 1),
             y1 = CLAMP((int)floorf(fy) + 1, 0, sh - 1);

         if (sb->height < 0) {
            y0 = sh - 1 - y0;
            y1 = sh - 1 - y1;
         }
         util_format_unpack_z_float(sf, r0, src + y0 * st->stride, sw);
         util_format_unpack_z_float(sf, r1, src + y1 * st->stride, sw);
         for (int x = 0; x < dw; x++) {
            float fx = (x + 0.5f) * sw / dw - 0.5f, wx = fx - floorf(fx);
            int x0 = CLAMP((int)floorf(fx), 0, sw - 1),
                x1 = CLAMP((int)floorf(fx) + 1, 0, sw - 1);
            int xx = db->width < 0 ? dw - 1 - x : x;

            if (xx < cx0 || xx >= cx1)
               continue;
            if (sb->width < 0) {
               x0 = sw - 1 - x0;
               x1 = sw - 1 - x1;
            }
            float a = r0[x0] + (r0[x1] - r0[x0]) * wx,
                  b = r1[x0] + (r1[x1] - r1[x0]) * wx;
            zr[xx] = a + (b - a) * wy;
         }
      }
      if (z)
         util_format_pack_z_float(df, dst + yy * dt->stride, zr, dw);
      if (s)
         util_format_pack_s_8uint(df, dst + yy * dt->stride, sr, dw);
   }
   free(zr);
   free(sr);
   free(r0);
   pipe_texture_unmap(pctx, st);
   pipe_texture_unmap(pctx, dt);
   return true;
}

/* The color of a blit out of a 4x buffer on the GPU: the buffer's memory is
 * a one-sample image of the resolved pixels, so the blitter samples it as
 * one, at any scale or format it draws.  The copy this replaces mapped the
 * buffer on the CPU, waiting for the render and reading it back out of
 * write-combined memory: about 21 ms a frame at 1024x600 (issue #43).
 *
 * The resource itself is presented as one-sample for the blit's length, not a
 * copy of it: the draw marks what it samples (use_seq, the render's buffer
 * list) on the resource it sees, and a later write to the 4x buffer must
 * wait for this read.  Its render is flushed first, so no frame records
 * into it while it reads as one-sample. */
static bool
sgx_blit_resolve_gpu(struct pipe_context *pctx, const struct pipe_blit_info *info)
{
   struct pipe_resource *src = info->src.resource;
   unsigned samples = src->nr_samples, storage = src->nr_storage_samples;
   bool ok;

   if (sgx_drv_debug & SGX_DEBUG_CPU_RESOLVE)
      return false;
   sgx_flush_resource_writes(sgx_context(pctx), sgx_resource(src));
   src->nr_samples = 0;
   src->nr_storage_samples = 0;
   ok = sgx_blit_gpu(pctx, info);
   src->nr_samples = samples;
   src->nr_storage_samples = storage;
   if (ok)
      sgx_context(pctx)->stats.blit_gpu++;
   return ok;
}

/* A blit out of a 4x color buffer: its memory holds the resolved pixels
 * (the PBE resolves each tile as it stores it, sgx_draw.c begin_frame), so
 * the resolve is a GPU blit from them (sgx_blit_resolve_gpu).  What that
 * refuses (a scissored blit, a format the TPU can't sample) is a CPU copy;
 * a scaled or converting one copies into a one-sample texture first and
 * blits from that.  Depth and stencil go through the CPU (sgx_blit_zs),
 * from sample 0 of the ZLS buffer. */
static bool
sgx_blit_resolve(struct pipe_context *pctx, const struct pipe_blit_info *info)
{
   const struct pipe_resource *src = info->src.resource;
   struct pipe_blit_info b = *info;
   struct pipe_resource templ, *tmp;
   struct pipe_box box = info->src.box;

   if (info->mask & PIPE_MASK_ZS) {
      if (!sgx_blit_zs(pctx, info))
         fprintf(stderr, "sgx: depth/stencil blit from a 4x buffer not done\n");
      if (!(info->mask & PIPE_MASK_RGBA))
         return true;
      b.mask &= PIPE_MASK_RGBA;
      pctx->blit(pctx, &b);
      return true;
   }
   if (sgx_blit_resolve_gpu(pctx, info))
      return true;
   if (box.width < 0) {
      box.x += box.width;
      box.width = -box.width;
   }
   if (box.height < 0) {
      box.y += box.height;
      box.height = -box.height;
   }
   if (info->src.format == info->dst.format &&
       info->src.format == src->format &&
       info->dst.format == info->dst.resource->format &&
       info->src.box.width == info->dst.box.width &&
       info->src.box.height == info->dst.box.height && !info->scissor_enable &&
       !info->render_condition_enable && info->mask == PIPE_MASK_RGBA) {
      pctx->resource_copy_region(pctx, info->dst.resource, info->dst.level,
                                 info->dst.box.x, info->dst.box.y,
                                 info->dst.box.z, info->src.resource,
                                 info->src.level, &box);
      return true;
   }
   templ = (struct pipe_resource){
      .target = PIPE_TEXTURE_2D,
      .format = src->format,
      .width0 = box.width,
      .height0 = box.height,
      .depth0 = 1,
      .array_size = 1,
      .bind = PIPE_BIND_SAMPLER_VIEW,
   };
   if (!(tmp = pctx->screen->resource_create(pctx->screen, &templ)))
      return false;
   pctx->resource_copy_region(pctx, tmp, 0, 0, 0, 0, info->src.resource,
                              info->src.level, &box);
   b.src.resource = tmp;
   b.src.level = 0;
   b.src.box.x = info->src.box.width < 0 ? box.width : 0;
   b.src.box.y = info->src.box.height < 0 ? box.height : 0;
   b.src.box.z = 0;
   pctx->blit(pctx, &b);
   pipe_resource_reference(&tmp, NULL);
   return true;
}

/* A blit of boxes more than a layer deep on the CPU: a volume's mip level
 * from the one before (util_gen_mipmap's glGenerateMipmap, two slices into
 * one) and an array's layers.  Nearest, or LINEAR in each axis the blit
 * scales (in z too: a 3D level's eight taps); not mirrored. */
static bool
sgx_blit_cpu_box(struct pipe_context *pctx, const struct pipe_blit_info *info)
{
   const struct pipe_box *sb = &info->src.box, *db = &info->dst.box;
   enum pipe_format sf = info->src.format, df = info->dst.format;
   struct pipe_transfer *st, *dt;
   uint8_t *src, *dst;
   int sw = sb->width, sh = sb->height, sd = sb->depth, dw = db->width,
       dh = db->height, dd = db->depth;

   /* every channel of a texel is written: a partial color mask isn't
    * honored here, so such a blit is refused */
   if (info->mask != PIPE_MASK_RGBA)
      return false;
   if (info->scissor_enable || info->render_condition_enable ||
       info->alpha_blend || info->num_window_rectangles || sw <= 0 ||
       sh <= 0 || sd <= 0 || dw <= 0 || dh <= 0 || dd <= 0 ||
       util_format_is_depth_or_stencil(sf) ||
       util_format_is_pure_integer(sf) ||
       !util_format_unpack_description(sf)->unpack_rgba ||
       !util_format_pack_description(df)->pack_rgba_float)
      return false;
   src = pctx->texture_map(pctx, info->src.resource, info->src.level,
                           PIPE_MAP_READ, sb, &st);
   if (!src)
      return false;
   dst = pctx->texture_map(pctx, info->dst.resource, info->dst.level,
                           PIPE_MAP_WRITE, db, &dt);
   if (!dst) {
      pipe_texture_unmap(pctx, st);
      return false;
   }
   sgx_tex_fprint_inherit(sgx_resource(info->dst.resource),
                          sgx_resource(info->src.resource));
   unsigned sbpp = util_format_get_blocksize(sf);
   bool lin = info->filter == PIPE_TEX_FILTER_LINEAR;
   bool lx = lin && sw != dw, ly = lin && sh != dh, lz = lin && sd != dd;
   float *row = malloc(sizeof(float) * 4 * dw);

   for (int z = 0; z < dd && row; z++) {
      for (int y = 0; y < dh; y++) {
         for (int x = 0; x < dw; x++) {
            float f[3] = {(x + 0.5f) * sw / dw - 0.5f,
                          (y + 0.5f) * sh / dh - 0.5f,
                          (z + 0.5f) * sd / dd - 0.5f};
            const int n[3] = {sw, sh, sd};
            const bool l[3] = {lx, ly, lz};
            int i0[3], i1[3];
            float a[3], c[4] = {0};

            for (int k = 0; k < 3; k++) {
               if (l[k]) {
                  i0[k] = CLAMP((int)floorf(f[k]), 0, n[k] - 1);
                  i1[k] = MIN2(i0[k] + 1, n[k] - 1);
                  a[k] = CLAMP(f[k] - floorf(f[k]), 0.0f, 1.0f);
                  if (f[k] < 0)
                     a[k] = 0;
               } else {
                  i0[k] = i1[k] = CLAMP((int)floorf(f[k] + 0.5f), 0, n[k] - 1);
                  a[k] = 0;
               }
            }
            for (int t = 0; t < 8; t++) {
               float w = 1, v[4];
               int p[3];

               for (int k = 0; k < 3; k++) {
                  bool hi = t >> k & 1;
                  w *= hi ? a[k] : 1 - a[k];
                  p[k] = hi ? i1[k] : i0[k];
               }
               if (w == 0)
                  continue;
               util_format_unpack_rgba(sf, v,
                                       src + p[2] * st->layer_stride +
                                          p[1] * st->stride + p[0] * sbpp,
                                       1);
               for (int i = 0; i < 4; i++)
                  c[i] += w * v[i];
            }
            memcpy(&row[4 * x], c, sizeof(c));
         }
         util_format_pack_rgba(df, dst + z * dt->layer_stride + y * dt->stride,
                               row, dw);
      }
   }
   free(row);
   pipe_texture_unmap(pctx, st);
   pipe_texture_unmap(pctx, dt);
   return !!row;
}

static void
sgx_blit(struct pipe_context *pctx, const struct pipe_blit_info *info)
{
   struct sgx_context *ctx = sgx_context(pctx);
   struct pipe_blit_info b;
   uint64_t t0;
   struct pipe_blit_info b8;
   const struct pipe_blit_info *gi;

   /* held clears of either (lazy clears, sgx_draw.c) */
   sgx_lazy_apply(ctx, sgx_resource(info->src.resource));
   sgx_lazy_apply(ctx, sgx_resource(info->dst.resource));

   /* the render condition, once: the blits below and their own draws
    * ignore it */
   if (info->render_condition_enable) {
      if (!sgx_render_condition_passes(ctx))
         return;
      b = *info;
      b.render_condition_enable = false;
      info = &b;
   }
   if (ms_blit(pctx, info))
      return;
   /* a 16-bit unorm destination renders into its rt8, made now, and a
    * source with one is read there (sgx_resource.rt8): on the GPU (gi);
    * the CPU ways keep info, as maps carry the texels across */
   gi = info;
   if (info->dst.resource->target != PIPE_BUFFER &&
       (sgx_rt8_format(sgx_screen(pctx->screen), info->dst.resource->format) ||
        (info->src.resource->target != PIPE_BUFFER &&
         sgx_resource(info->src.resource)->rt8))) {
      struct sgx_resource *d = sgx_resource(info->dst.resource);
      struct sgx_resource *s = sgx_resource(info->src.resource);
      bool made = !d->rt8;
      struct pipe_resource *dh = sgx_rt8_format(sgx_screen(pctx->screen), d->base.format)
                                    ? sgx_resource_rt8(pctx, d)
                                    : NULL;
      struct pipe_resource *sh =
         info->src.resource->target != PIPE_BUFFER ? s->rt8 : NULL;
      enum pipe_format f;

      if (made && dh)
         rt8_rebind(ctx);
      if (dh || sh) {
         b8 = *info;
         if (dh) {
            f = sgx_rt8_format(sgx_screen(pctx->screen), b8.dst.format);
            b8.dst.resource = dh;
            b8.dst.format = f ? f : rt8_view_format(b8.dst.format, dh);
            /* all of R16's or RG16's channels: the RGBX8's whole texel
             * (what the others get is never read) */
            if ((b8.mask & PIPE_MASK_RGBA) ==
                util_format_get_mask(info->dst.format))
               b8.mask |= PIPE_MASK_RGBA;
         }
         if (sh) {
            f = sgx_rt8_format(sgx_screen(pctx->screen), b8.src.format);
            b8.src.resource = sh;
            b8.src.format = f ? f : rt8_view_format(b8.src.format, sh);
            /* R16's G, B and A as 0, 0 and 1, not what the RGBX8 holds */
            for (unsigned i = 0; i < 4; i++)
               b8.swizzle[i] = rt8_swizzle(
                  info->src.format, info->swizzle_enable ? info->swizzle[i] : i);
            b8.swizzle_enable = true;
         }
         gi = &b8;
      }
   }
   if (gi->src.resource->nr_samples > 1 &&
       sgx_blit_resolve(pctx, gi))
      return;
   /* depth and stencil: through their CPU copies and ZLS buffers; a blit of
    * color and depth together goes as two */
   if (info->mask & PIPE_MASK_ZS) {
      struct pipe_blit_info c = *info;

      if (!util_try_blit_via_copy_region(pctx, info, false) &&
          !sgx_blit_zs(pctx, info))
         fprintf(stderr, "sgx: depth/stencil blit %s -> %s not supported\n",
                 util_format_short_name(info->src.format),
                 util_format_short_name(info->dst.format));
      c.mask &= PIPE_MASK_RGBA;
      if (!c.mask)
         return;
      info = &c;
      sgx_blit(pctx, info);
      return;
   }
   if (sgx_blit_gpu(pctx, gi)) {
      ctx->stats.blit_gpu++;
      return;
   }
   if (util_try_blit_via_copy_region(pctx, info, false)) {
      ctx->stats.blit_copy++;
      return;
   }
   t0 = os_time_get_nano();
   if (sgx_blit_cpu(pctx, info)) {
      ctx->stats.blit_cpu++;
      ctx->stats.blit_cpu_px +=
         (uint64_t)abs(info->dst.box.width) * abs(info->dst.box.height);
      ctx->stats.blit_cpu_ns += os_time_get_nano() - t0;
      SGX_DBG(DRAW, "CPU blit %s %ux%u -> %s %ux%u (dst texture %d)\n",
              util_format_short_name(info->src.format), info->src.box.width,
              info->src.box.height, util_format_short_name(info->dst.format),
              info->dst.box.width, info->dst.box.height,
              sgx_resource(info->dst.resource)->texture);
      return;
   }
   if ((info->src.box.depth != 1 || info->dst.box.depth != 1) &&
       sgx_blit_cpu_box(pctx, info)) {
      ctx->stats.blit_cpu++;
      return;
   }
   fprintf(stderr, "sgx: blit %s -> %s not supported yet\n",
           util_format_short_name(info->src.format),
           util_format_short_name(info->dst.format));
}

static struct pipe_stream_output_target *
sgx_create_so_target(struct pipe_context *pctx, struct pipe_resource *res,
                     unsigned offset, unsigned size)
{
   struct sgx_so_target *t = CALLOC_STRUCT(sgx_so_target);

   if (!t)
      return NULL;
   pipe_reference_init(&t->base.reference, 1);
   pipe_resource_reference(&t->base.buffer, res);
   t->base.context = pctx;
   t->base.buffer_offset = offset;
   t->base.buffer_size = size;
   return &t->base;
}

static void
sgx_so_target_destroy(struct pipe_context *pctx,
                      struct pipe_stream_output_target *t)
{
   struct sgx_so_target *so = sgx_so_target(t);

   if (sgxws_bo_valid(&so->bo)) {
      sgx_finish(sgx_context(pctx));
      sgxws_bo_free(sgx_screen(pctx->screen)->dev, &so->bo);
   }
   pipe_resource_reference(&t->buffer, NULL);
   FREE(t);
}

/* offsets[i] == -1: append where the buffer's last capture stopped */
static void
sgx_set_so_targets(struct pipe_context *pctx, unsigned n,
                   struct pipe_stream_output_target **targets,
                   const unsigned *offsets, enum mesa_prim prim)
{
   struct sgx_context *ctx = sgx_context(pctx);

   for (unsigned i = 0; i < PIPE_MAX_SO_BUFFERS; i++) {
      struct pipe_stream_output_target *t = i < n ? targets[i] : NULL;

      if (t && offsets[i] != (unsigned)-1)
         sgx_so_target(t)->written = offsets[i];
      pipe_so_target_reference(&ctx->so_targets[i], t);
   }
   ctx->num_so_targets = n;
}

void
sgx_state_init(struct sgx_context *ctx)
{
   struct pipe_context *p = &ctx->base;

   list_inithead(&ctx->gen_list);
   p->create_blend_state = sgx_create_blend_state;
   p->bind_blend_state = sgx_bind_blend_state;
   p->delete_blend_state = sgx_delete_state;
   p->create_rasterizer_state = sgx_create_rasterizer_state;
   p->bind_rasterizer_state = sgx_bind_rasterizer_state;
   p->delete_rasterizer_state = sgx_delete_state;
   p->create_depth_stencil_alpha_state = sgx_create_dsa_state;
   p->bind_depth_stencil_alpha_state = sgx_bind_dsa_state;
   p->delete_depth_stencil_alpha_state = sgx_delete_state;
   p->create_vertex_elements_state = sgx_create_vertex_elements;
   p->bind_vertex_elements_state = sgx_bind_vertex_elements;
   p->delete_vertex_elements_state = sgx_delete_state;
   p->set_vertex_buffers = sgx_set_vertex_buffers;
   p->create_stream_output_target = sgx_create_so_target;
   p->stream_output_target_destroy = sgx_so_target_destroy;
   p->set_stream_output_targets = sgx_set_so_targets;
   p->set_constant_buffer = sgx_set_constant_buffer;
   p->set_framebuffer_state = sgx_set_framebuffer_state;
   p->set_viewport_states = sgx_set_viewport_states;
   p->set_scissor_states = sgx_set_scissor_states;
   p->set_blend_color = sgx_set_blend_color;
   p->set_stencil_ref = sgx_set_stencil_ref;
   p->set_sample_mask = sgx_set_sample_mask;
   p->get_sample_position = sgx_get_sample_position;
   p->set_polygon_stipple = sgx_set_polygon_stipple;
   p->set_clip_state = sgx_set_clip_state;
   p->create_sampler_state = sgx_create_sampler_state;
   p->bind_sampler_states = sgx_bind_sampler_states;
   p->delete_sampler_state = sgx_delete_state;
   p->create_sampler_view = sgx_create_sampler_view;
   p->sampler_view_destroy = sgx_sampler_view_destroy;
   p->sampler_view_release = u_default_sampler_view_release;
   p->set_sampler_views = sgx_set_sampler_views;
   p->texture_barrier = sgx_texture_barrier;
   p->resource_release = u_default_resource_release;
   p->create_query = sgx_create_query;
   p->destroy_query = sgx_destroy_query;
   p->begin_query = sgx_begin_query;
   p->end_query = sgx_end_query;
   p->get_query_result = sgx_get_query_result;
   p->set_active_query_state = sgx_set_active_query_state;
   p->render_condition = sgx_render_condition;
   p->resource_copy_region = sgx_resource_copy_region;
   p->blit = sgx_blit;
}
