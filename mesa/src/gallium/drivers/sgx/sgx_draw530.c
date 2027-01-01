/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * Draws on a core whose frames are binned on the CPU (sgx_core.host_tiled):
 * the draw module runs the vertex shader, clips and culls, and hands each
 * triangle in window coordinates to the winsys (sgxws_ht_tri), which bins it
 * into the tiles' streams: a draw of unclipped triangles as a vertex buffer
 * and indices (ht_render), the rest through its pipeline's last stage
 * (ht_stage); a point or a line is one quad or two (ht_point, ht_line).  The fragment shader's color is
 * a constant, a uniform, or a varying the triangle's vertices carry (Gouraud,
 * or the provoking vertex's when flat), or a 2D texture's sample at a
 * varying's x and y; or a compiled program's (ht_finish_fs), its varyings
 * the vertices carry as coordinate sets.
 */

#include "draw/draw_context.h"
#include "draw/draw_pipe.h"
#include "draw/draw_private.h"
#include "draw/draw_vbuf.h"
#include "draw/draw_vertex.h"
#include "nir.h"
#include "compiler/nir/nir_builder.h"
#if DRAW_LLVM_AVAILABLE
#include "gallivm/lp_bld_nir.h"
#endif
#include "tgsi/tgsi_from_mesa.h"
#include "tgsi/tgsi_exec.h"
#include "util/format/u_format.h"
#include "util/u_math.h"
#include "util/u_memory.h"
#include "util/u_prim.h"

#include "sgx_context.h"
#include "sgx_core.h"
#include "sgx_csb.h"
#include "sgx_program.h"
#include "sgx_resource.h"
#include "sgx_screen.h"
#include "sgx_texture.h"

struct ht_stage {
   struct draw_stage base;
   struct sgx_context *ctx;
   struct tgsi_sampler vs_sampler;
   float rgba[4];
   int pos;  /* the position output */
   int col;  /* the color's output (a varying color), else -1 */
   int flat; /* flat: the provoking vertex, else -1 */
   uint8_t flat_sets; /* a program's sets taken from it (sgx_pipe_shader.ht_flat) */
   bool textured; /* col is the texture coordinates' output */
   int tcol;      /* textured: the color's output it's multiplied by, else -1 */
   struct sgxws_ht_tex tex;
   /* a compiled program, else NULL; each of its varying sets' output */
   const struct sgx_pipe_shader *prog;
   struct sgxws_ht_prog prog_hw; /* its program, blended or masked for the draw */
   int set_out[SGXWS_HT_MAX_SETS / 2];
   uint32_t sa[128]; /* and its constants, from prog_hw.sa_base */
   unsigned n_sa;
   struct sgxws_const_mem mem; /* and those in memory (mem_dwords), if any */
   bool scissored;
   bool visible; /* scissored with the ISP's visible bit (ht_scissor), else cut */
   /* a GLES2 point or line, unclipped in x and y (ht_draw): scissored, its
    * rect the viewport's */
   bool guard;
   bool indexed; /* the draw's indices: only these take the vbuf path, where
                    shared vertices are made once (a list costs more there) */
   float scissor[4]; /* x0, y0, x1, y1, in window coordinates */
   /* a guard draw's line cut: the viewport and the target, not the scissor,
    * so a line scissored and not rasterizes alike */
   float cut[4];
   /* a varying color's program, for a triangle whose color leaves [0, 1]:
    * the core clamps a vertex's color before it interpolates */
   const struct sgxws_ht_prog *wide;
   int psize;  /* gl_PointSize's output, else -1 */
   bool front; /* the front's ISP words are [1] (ht_quad) */
   bool pntc;  /* the program's set 0 is gl_PointCoord (ht_point) */
   int fc_set; /* the program's set that is gl_FragCoord (ht_emit), else -1 */
   /* gl_FrontFacing's SA word, st->sa[face_sa], per triangle (ht_emit),
    * else -1; a quad's (a point's, a line's) always front */
   int face_sa;
   bool front_ccw, in_quad;
   int err;
   struct ht_render *vb; /* the vertex buffer path, else NULL */
};

static struct ht_stage *
ht_stage(struct draw_stage *s)
{
   return (struct ht_stage *)s;
}

/* x, y, z and 1/w, then the attributes: a compiled program's sets, a
 * texture's coordinates and color, or a color */
#define HT_ATTRS (2 * SGXWS_HT_MAX_SETS)
struct ht_vtx {
   float v[4 + HT_ATTRS];
};

static bool
ht_wide(const float *rgba)
{
   for (int k = 0; k < 4; k++) {
      if (!(rgba[k] >= 0.0f && rgba[k] <= 1.0f))
         return true;
   }
   return false;
}

/* a compiled program's triangle */
static void
ht_prog_tri(struct ht_stage *st, const struct sgxws_ht_vert *const v[3])
{
   /* gl_FrontFacing: the program's g16 b0 reads 0 for both windings of
    * our objects (STATE.md "SGX530 gl_FrontFacing"), so sa5 is the face,
    * by the area the ISP words' face is chosen by (sgxws_ht_state; [1]
    * is gallium's front with front_ccw) */
   if (st->face_sa >= 0) {
      const float *a = v[0]->xyzw, *b = v[1]->xyzw, *c = v[2]->xyzw;
      float area = (b[0] - a[0]) * (c[1] - a[1]) - (c[0] - a[0]) * (b[1] - a[1]);

      st->sa[st->face_sa] = st->in_quad || (area <= 0.0f) == st->front_ccw;
   }
   st->err = sgxws_ht_tri_prog(st->ctx->hw, v, &st->prog_hw, st->sa, st->n_sa);
}

/* a color's triangle; wide: a vertex's color leaves [0, 1] */
static void
ht_color_tri(struct ht_stage *st, const struct sgxws_ht_vert *const v[3], bool wide)
{
   if (wide && st->wide)
      st->err = sgxws_ht_tri_prog(st->ctx->hw, v, st->wide, NULL, 0);
   else
      st->err = sgxws_ht_tri_v(st->ctx->hw, v);
}

static void
ht_emit(struct ht_stage *st, const struct ht_vtx *a, const struct ht_vtx *b,
        const struct ht_vtx *c)
{
   const struct ht_vtx *t[3] = {a, b, c};
   struct sgxws_ht_vert hv[3];
   const struct sgxws_ht_vert *v[3] = {&hv[0], &hv[1], &hv[2]};
   float fc[3][HT_ATTRS];
   bool wide = false;

   if (st->err)
      return;
   for (int i = 0; i < 3; i++) {
      const float *p = t[i]->v;

      if (st->prog) {
         if (st->fc_set >= 0) {
            memcpy(fc[i], p + 4, sizeof(fc[i]));
            sgxws_ht_program_vert(&hv[i], p, fc[i], st->fc_set);
         } else {
            sgxws_ht_vert(&hv[i], p, p + 4, NULL);
         }
      } else if (st->textured) {
         sgxws_ht_vert(&hv[i], p, p + 4, st->tcol >= 0 ? p + 6 : NULL);
      } else {
         sgxws_ht_vert(&hv[i], p, p + 4, p + 4);
         wide |= ht_wide(p + 4);
      }
   }
   if (st->prog)
      ht_prog_tri(st, v);
   else if (st->textured)
      st->err = sgxws_ht_tri_tex(st->ctx->hw, v, &st->tex, st->tcol >= 0);
   else
      ht_color_tri(st, v, wide);
}

/* The scissor (this core's ISP has none). The tiles inside it take the
 * triangle whole: a cut vertex snaps to the 1/16-pixel grid off the edge it
 * cuts, and near 45 degrees that moves the line's steps far from the cut
 * (#330). The tiles its edges cross take the triangle clipped to it, a fan,
 * its attributes interpolated perspective-correct, as the core does */
static void
ht_clip(struct ht_stage *st, const struct ht_vtx in[3], unsigned n)
{
   struct ht_vtx buf[2][8];
   unsigned cnt = 3;
   /* the tiles the scissor touches (b) and those inside it (i), 16x16 */
   int sx0 = (int)st->scissor[0], sy0 = (int)st->scissor[1];
   int sx1 = (int)st->scissor[2], sy1 = (int)st->scissor[3];
   int bx0 = sx0 / 16, by0 = sy0 / 16, bx1 = (sx1 - 1) / 16, by1 = (sy1 - 1) / 16;
   int ix0 = (sx0 + 15) / 16, iy0 = (sy0 + 15) / 16, ix1 = sx1 / 16 - 1, iy1 = sy1 / 16 - 1;
   bool inner = ix0 <= ix1 && iy0 <= iy1;
   unsigned ring[4][4], n_ring = 0;

   if (inner) {
      const unsigned win[4] = {ix0, iy0, ix1, iy1};

      sgxws_ht_tile_window(st->ctx->hw, win);
      ht_emit(st, &in[0], &in[1], &in[2]);
      if (iy0 > by0)
         memcpy(ring[n_ring++], (unsigned[4]){bx0, by0, bx1, iy0 - 1}, sizeof(ring[0]));
      if (iy1 < by1)
         memcpy(ring[n_ring++], (unsigned[4]){bx0, iy1 + 1, bx1, by1}, sizeof(ring[0]));
      if (ix0 > bx0)
         memcpy(ring[n_ring++], (unsigned[4]){bx0, iy0, ix0 - 1, iy1}, sizeof(ring[0]));
      if (ix1 < bx1)
         memcpy(ring[n_ring++], (unsigned[4]){ix1 + 1, iy0, bx1, iy1}, sizeof(ring[0]));
   } else {
      memcpy(ring[n_ring++], (unsigned[4]){bx0, by0, bx1, by1}, sizeof(ring[0]));
   }

   /* cut the triangle the core draws, its corners on the 1/16 grid, so a cut
    * along an edge whose run and rise fit the grid stays on that edge */
   memcpy(buf[0], in, 3 * sizeof(*in));
   for (unsigned i = 0; i < 3; i++) {
      buf[0][i].v[0] = roundf(buf[0][i].v[0] * 16.0f) / 16.0f;
      buf[0][i].v[1] = roundf(buf[0][i].v[1] * 16.0f) / 16.0f;
   }
   /* x >= x0, y >= y0, x <= x1, y <= y1 */
   for (unsigned p = 0; p < 4 && cnt >= 3; p++) {
      const struct ht_vtx *src = buf[p & 1];
      struct ht_vtx *dst = buf[~p & 1];
      unsigned axis = p & 1, out = 0;
      float sign = p < 2 ? 1 : -1;

      for (unsigned i = 0; i < cnt; i++) {
         const struct ht_vtx *a = &src[i], *b = &src[(i + 1) % cnt];
         float da = sign * (a->v[axis] - st->scissor[p]),
               db = sign * (b->v[axis] - st->scissor[p]);

         if (da >= 0)
            dst[out++] = *a;
         if ((da >= 0) != (db >= 0)) {
            float t = da / (da - db), ra = a->v[3], rb = b->v[3], r = ra + t * (rb - ra);

            for (unsigned k = 0; k < 4; k++)
               dst[out].v[k] = a->v[k] + t * (b->v[k] - a->v[k]);
            for (unsigned k = 4; k < 4 + n; k++)
               dst[out].v[k] = (ra * a->v[k] + t * (rb * b->v[k] - ra * a->v[k])) / r;
            out++;
         }
      }
      cnt = out;
   }
   for (unsigned w = 0; cnt >= 3 && w < n_ring; w++) {
      sgxws_ht_tile_window(st->ctx->hw, ring[w]);
      for (unsigned i = 1; i + 1 < cnt; i++)
         ht_emit(st, &buf[0][0], &buf[0][i], &buf[0][i + 1]);
   }
   sgxws_ht_tile_window(st->ctx->hw, NULL);
}

/* a vertex's position and attributes (a color, the provoking vertex pv's
 * when flat), the attributes' count */
static unsigned
ht_load(const struct ht_stage *st, const struct vertex_header *vh,
        const struct vertex_header *pv, struct ht_vtx *v)
{
   memcpy(v->v, vh->data[st->pos], 4 * sizeof(float));
   /* (an unclipped point or line's vertex off the viewport: the draw
    * module passes it on in clip coordinates, its viewport transform left
    * to a guard band, which this draw doesn't use) */
   if (st->guard && (vh->clipmask & 0xf)) {
      const struct pipe_viewport_state *vp = &st->ctx->viewport;
      const float w = 1.0f / vh->clip_pos[3];

      for (unsigned k = 0; k < 3; k++)
         v->v[k] = vh->clip_pos[k] * w * vp->scale[k] + vp->translate[k];
      v->v[3] = w;
   }
   if (st->prog) {
      static const float zero[4];

      for (unsigned s = 0; s < st->prog_hw.n_sets / 2; s++) {
         const struct vertex_header *from = pv && (st->flat_sets >> s & 1) ? pv : vh;

         memcpy(v->v + 4 + 4 * s, st->set_out[s] >= 0 ? from->data[st->set_out[s]] : zero,
                4 * sizeof(float));
      }
      return 2 * st->prog_hw.n_sets;
   }
   if (st->textured) {
      memcpy(v->v + 4, vh->data[st->col], 2 * sizeof(float));
      if (st->tcol >= 0)
         memcpy(v->v + 6, vh->data[st->tcol], 4 * sizeof(float));
      return 6;
   }
   memcpy(v->v + 4, st->col < 0 ? st->rgba : (pv ? pv : vh)->data[st->col],
          4 * sizeof(float));
   return 4;
}

/* The scissor with the visible bit: the draw's triangles go only to the
 * tiles it touches, which have the bit reset, then set over the scissor, so
 * each triangle is drawn whole, its pixels outside left out (#330: a cut
 * vertex snaps to the 1/16 grid, off its edge).  After the draw, set again
 * over those tiles.  begin: before the draw */
static void
ht_scissor(struct ht_stage *st, bool begin)
{
   struct sgxws_ctx *hw = st->ctx->hw;
   const struct pipe_framebuffer_state *fb = &st->ctx->framebuffer;
   const unsigned sx0 = st->scissor[0], sy0 = st->scissor[1];
   const unsigned sx1 = st->scissor[2], sy1 = st->scissor[3];
   const unsigned win[4] = {sx0 / 16, sy0 / 16, (sx1 - 1) / 16, (sy1 - 1) / 16};
   const unsigned tiles[4] = {win[0] * 16, win[1] * 16, MIN2((win[2] + 1) * 16, fb->width),
                              MIN2((win[3] + 1) * 16, fb->height)};
   const unsigned rect[4] = {sx0, sy0, sx1, sy1};
   int e;

   if (begin) {
      sgxws_ht_tile_window(hw, win);
      e = sgxws_ht_visible(hw, tiles, false);
      if (!e)
         e = sgxws_ht_visible(hw, rect, true);
   } else {
      e = sgxws_ht_visible(hw, tiles, true);
      sgxws_ht_tile_window(hw, NULL);
   }
   if (e && !st->err)
      st->err = e;
}

/* Whether a draw may write depth or stencil.  The visible bit keeps a hidden
 * pixel's color but not its depth and stencil (STATE.md "Scissor and
 * partial viewports"), so such a draw is cut to the scissor instead.  In
 * doubt (no state), it may. */
static bool
ht_writes_zs(const struct sgx_context *ctx)
{
   const struct pipe_depth_stencil_alpha_state *z = ctx->dsa ? &ctx->dsa->base : NULL;

   return !z || z->depth_writemask || z->stencil[0].enabled || z->stencil[1].enabled;
}

/* a triangle, cut to the scissor if it crosses it (no visible bit) */
static void
ht_put(struct ht_stage *st, const struct ht_vtx *a, const struct ht_vtx *b,
       const struct ht_vtx *c, unsigned n)
{
   const struct ht_vtx *t[3] = {a, b, c};

   for (int i = 0; st->scissored && !st->visible && i < 3; i++) {
      const float *p = t[i]->v;

      if (p[0] < st->scissor[0] || p[1] < st->scissor[1] || p[0] > st->scissor[2] ||
          p[1] > st->scissor[3]) {
         struct ht_vtx in[3] = {*a, *b, *c};

         ht_clip(st, in, n);
         return;
      }
   }
   ht_emit(st, a, b, c);
}

static void
ht_tri(struct draw_stage *s, struct prim_header *h)
{
   struct ht_stage *st = ht_stage(s);
   struct ht_vtx v[3] = {0};
   unsigned n = 0;

   /* (a texture's coordinates not written: undefined; not drawn) */
   if (st->textured && st->col < 0)
      return;
   for (int i = 0; i < 3; i++)
      n = ht_load(st, h->v[i], st->flat < 0 ? NULL : h->v[st->flat], &v[i]);
   ht_put(st, &v[0], &v[1], &v[2], n);
}

/* A point or a line is a quad, q its corners in order around, front facing:
 * its triangles take the front's ISP words (sgxws_ht_state takes [0] for a
 * positive area, y down; gallium's front is [1] when two-sided with
 * front_ccw, sgx_draw.c) */
static void
ht_quad(struct ht_stage *st, const struct ht_vtx q[4], unsigned n)
{
   float area = (q[1].v[0] - q[0].v[0]) * (q[2].v[1] - q[0].v[1]) -
                (q[2].v[0] - q[0].v[0]) * (q[1].v[1] - q[0].v[1]);

   st->in_quad = true;
   if ((area <= 0.0f) == st->front) {
      ht_put(st, &q[0], &q[1], &q[2], n);
      ht_put(st, &q[0], &q[2], &q[3], n);
   } else {
      ht_put(st, &q[0], &q[2], &q[1], n);
      ht_put(st, &q[0], &q[3], &q[2], n);
   }
   st->in_quad = false;
}

/* a point: a square its size wide (gl_PointSize, clamped, or the
 * rasterizer's), nudged as the draw module's wide points are */
static void
ht_point(struct draw_stage *s, struct prim_header *h)
{
   static const float dx[4] = {-1, 1, 1, -1}, dy[4] = {-1, -1, 1, 1};
   struct ht_stage *st = ht_stage(s);
   const struct pipe_rasterizer_state *rs = s->draw->rasterizer;
   struct ht_vtx q[4] = {0};
   float r, b = rs->half_pixel_center ? 0.125f : 0.0f;
   unsigned n;

   if (st->textured && st->col < 0)
      return;
   n = ht_load(st, h->v[0], NULL, &q[0]);
   /* (clamped to the size range: no fixed-function clamp on this path) */
   r = 0.5f * CLAMP(st->psize >= 0 ? h->v[0]->data[st->psize][0] : rs->point_size, 1.0f,
                    st->ctx->base.screen->caps.max_point_size);
   /* (unclipped: a square off the viewport has no pixel to draw, and its
    * corners may be past what the core takes) */
   if (st->guard &&
       !(q[0].v[0] + r + 1 > st->scissor[0] && q[0].v[0] - r - 1 < st->scissor[2] &&
         q[0].v[1] + r + 1 > st->scissor[1] && q[0].v[1] - r - 1 < st->scissor[3]))
      return;
   for (int i = 3; i >= 0; i--) {
      q[i] = q[0];
      q[i].v[0] += dx[i] * r + b;
      q[i].v[1] += dy[i] * r - b;
      /* gl_PointCoord: (0, 0) at the top left, as the draw module's
       * sprites (y down), its t flipped for a lower-left origin */
      if (st->pntc) {
         q[i].v[4] = 0.5f * (dx[i] + 1);
         q[i].v[5] = rs->sprite_coord_mode == PIPE_SPRITE_COORD_LOWER_LEFT
                        ? 0.5f * (1 - dy[i])
                        : 0.5f * (dy[i] + 1);
      }
   }
   ht_quad(st, q, n);
}

/* o: the line a to b's vertex g along it (0 at a, 1 at b) in window
 * coordinates, z and 1/w, its attributes perspective-correct; its x and y a's */
static void
ht_along(const struct ht_vtx *a, const struct ht_vtx *b, float g, unsigned n,
         struct ht_vtx *o)
{
   float ra = a->v[3], rb = b->v[3], r = ra + g * (rb - ra);

   *o = *a;
   o->v[2] = a->v[2] + g * (b->v[2] - a->v[2]);
   o->v[3] = r;
   for (unsigned k = 4; k < 4 + n; k++)
      o->v[k] = (ra * a->v[k] + g * (rb * b->v[k] - ra * a->v[k])) / r;
}

/* a band from a to b, r either side of it across axis w and nudged by bias
 * there, as the draw module draws a wide line; its ends' attributes a's and
 * b's */
static void
ht_band(struct ht_stage *st, const struct ht_vtx *a, const struct ht_vtx *b, unsigned w,
        float r, float bias, unsigned n)
{
   struct ht_vtx q[4] = {*a, *b, *b, *a};

   for (int i = 0; i < 4; i++)
      q[i].v[w] += (i < 2 ? -r : r) + bias;
   ht_quad(st, q, n);
}

/* An unclipped line (st->guard) cut to st->cut grown by m, in window
 * coordinates: its ends far off it may be past what the core takes.
 * The pixels a band draws inside the rect come from the part of the line
 * within m of it.  False when none is */
static bool
ht_line_cut(const struct ht_stage *st, struct ht_vtx e[2], float m, unsigned n)
{
   double g0 = 0.0, g1 = 1.0;

   for (unsigned k = 0; k < 2; k++) {
      double a = e[0].v[k], d = (double)e[1].v[k] - a;
      double lo = st->cut[k] - m, hi = st->cut[k + 2] + m;

      if (d == 0.0) {
         if (a < lo || a > hi)
            return false;
         continue;
      }
      double ta = (lo - a) / d, tb = (hi - a) / d;

      g0 = MAX2(g0, MIN2(ta, tb));
      g1 = MIN2(g1, MAX2(ta, tb));
   }
   if (g0 > g1)
      return false;
   if (g0 > 0.0 || g1 < 1.0) {
      struct ht_vtx c[2];
      const double g[2] = {g0, g1};

      for (unsigned i = 0; i < 2; i++) {
         ht_along(&e[0], &e[1], (float)g[i], n, &c[i]);
         for (unsigned k = 0; k < 2; k++)
            c[i].v[k] = (float)(e[0].v[k] + g[i] * ((double)e[1].v[k] - e[0].v[k]));
      }
      e[0] = c[0];
      e[1] = c[1];
   }
   return true;
}

/* a line: a band its width wide across its major axis, moved half a pixel
 * back along that axis so its first pixel is drawn and its last isn't. The
 * moved end takes the line's z and attributes there, so each pixel takes its
 * own; the half pixel before the start keeps the start's, not extrapolated
 * past it (a color at a vertex clamps to [0, 1]) */
static void
ht_line(struct draw_stage *s, struct prim_header *h)
{
   struct ht_stage *st = ht_stage(s);
   const struct pipe_rasterizer_state *rs = s->draw->rasterizer;
   const struct vertex_header *pv = st->flat < 0 ? NULL : h->v[st->flat ? 1 : 0];
   struct ht_vtx e[2] = {0};
   float r = 0.5f * rs->line_width, b = rs->half_pixel_center ? 0.125f : 0.0f;
   unsigned n;

   if (st->textured && st->col < 0)
      return;
   n = ht_load(st, h->v[0], pv, &e[0]);
   ht_load(st, h->v[1], pv, &e[1]);
   if (st->guard && !ht_line_cut(st, e, r + 1.0f, n))
      return;

   /* w: the axis it's widened along, l: the one it runs along */
   bool xmajor = fabsf(e[1].v[0] - e[0].v[0]) > fabsf(e[1].v[1] - e[0].v[1]);
   unsigned w = xmajor ? 1 : 0, l = !w;
   float shift = !rs->half_pixel_center ? 0.0f : e[0].v[l] < e[1].v[l] ? -0.5f : 0.5f;
   float d = e[1].v[l] - e[0].v[l], bias = xmajor ? -b : b;

   if (shift != 0.0f && fabsf(d) >= 1.0f) {
      struct ht_vtx end, pre = e[0];

      ht_along(&e[0], &e[1], 1.0f + shift / d, n, &end);
      memcpy(end.v, e[1].v, 2 * sizeof(float));
      end.v[l] += shift;
      pre.v[l] += shift;
      ht_band(st, &e[0], &end, w, r, bias, n);
      ht_band(st, &pre, &e[0], w, r, bias, n);
      return;
   }
   e[0].v[l] += shift;
   e[1].v[l] += shift;
   ht_band(st, &e[0], &e[1], w, r, bias, n);
}

/* The vertex buffer path (vbuf_render): a draw whose triangles need none of
 * the pipeline's stages (unclipped, filled, no offset or two-sided color)
 * comes as shaded vertices, ht_vtx's layout (ht_vinfo), and the triangles'
 * indices.  Each vertex's words are made once (sgxws_ht_vert) for all its
 * triangles, which go to the winsys as ht_tri's would, culled as the cull
 * stage does, in the same order.  Points, lines, a scissor cut (ht_clip),
 * clipped vertices' triangles and draws without indices stay on the
 * pipeline */
struct ht_render {
   struct vbuf_render base;
   struct ht_stage *st;
   struct vertex_info vinfo;
   enum mesa_prim prim;
   unsigned cull;  /* PIPE_FACE_x */
   bool front_ccw;
   float *verts;   /* stride floats each, at most an ht_vtx */
   struct sgxws_ht_vert *hv;
   bool *wide;     /* a color leaving [0, 1] (ht_color_tri) */
   unsigned stride, n, max;
};

static struct ht_render *
ht_render(struct vbuf_render *r)
{
   return (struct ht_render *)r;
}

/* the vertex: the position, then what ht_load loads */
static void
ht_vinfo(const struct ht_stage *st, struct vertex_info *vi)
{
   memset(vi, 0, sizeof(*vi));
   draw_emit_vertex_attr(vi, EMIT_4F, st->pos);
   if (st->prog) {
      for (unsigned s = 0; s < st->prog_hw.n_sets / 2; s++)
         draw_emit_vertex_attr(vi, EMIT_4F, st->set_out[s]);
      if (st->prog_hw.n_sets & 1) /* (zeros, as ht_vtx's) */
         draw_emit_vertex_attr(vi, EMIT_2F, -1);
   } else if (st->textured) {
      draw_emit_vertex_attr(vi, EMIT_2F, st->col);
      if (st->tcol >= 0)
         draw_emit_vertex_attr(vi, EMIT_4F, st->tcol);
   } else if (st->col >= 0) {
      draw_emit_vertex_attr(vi, EMIT_4F, st->col);
   }
   draw_compute_vertex_size(vi);
}

/* draw_need_pipeline's triangles, and the scissor's cut */
static bool
ht_vb_need_pipeline(const struct vbuf_render *vr, const struct pipe_rasterizer_state *rs,
                    unsigned prim)
{
   const struct ht_stage *st = ((const struct ht_render *)vr)->st;
   const struct draw_context *draw = st->base.draw;

   return !st->indexed || u_reduced_prim(prim) != MESA_PRIM_TRIANGLES ||
          (st->scissored && !st->visible) ||
          (rs->poly_stipple_enable && draw->pipeline.pstipple) ||
          rs->fill_front != PIPE_POLYGON_MODE_FILL || rs->fill_back != PIPE_POLYGON_MODE_FILL ||
          rs->offset_point || rs->offset_line || rs->offset_tri || rs->light_twoside ||
          draw_current_shader_num_written_culldistances(draw);
}

static const struct vertex_info *
ht_vb_get_vertex_info(struct vbuf_render *vr)
{
   return &ht_render(vr)->vinfo;
}

static bool
ht_vb_allocate_vertices(struct vbuf_render *vr, uint16_t size, uint16_t n)
{
   struct ht_render *r = ht_render(vr);

   r->n = 0;
   r->stride = size / 4;
   if (size > sizeof(struct ht_vtx))
      return false;
   if (n > r->max) {
      float *verts = realloc(r->verts, (size_t)n * sizeof(struct ht_vtx));
      struct sgxws_ht_vert *hv;
      bool *wide;

      if (!verts)
         return false;
      r->verts = verts;
      if (!(hv = realloc(r->hv, n * sizeof(*hv))))
         return false;
      r->hv = hv;
      if (!(wide = realloc(r->wide, n)))
         return false;
      r->wide = wide;
      r->max = n;
   }
   r->n = n;
   return true;
}

static void *
ht_vb_map_vertices(struct vbuf_render *vr)
{
   struct ht_render *r = ht_render(vr);

   return r->n ? r->verts : NULL;
}

/* each vertex's words, as ht_emit makes them */
static void
ht_vb_unmap_vertices(struct vbuf_render *vr, uint16_t min, uint16_t max)
{
   struct ht_render *r = ht_render(vr);
   const struct ht_stage *st = r->st;

   for (unsigned i = min; i <= max && i < r->n; i++) {
      float *p = r->verts + i * r->stride;

      if (st->prog) {
         sgxws_ht_program_vert(&r->hv[i], p, p + 4, st->fc_set);
      } else if (st->textured) {
         sgxws_ht_vert(&r->hv[i], p, p + 4, st->tcol >= 0 ? p + 6 : NULL);
      } else {
         const float *rgba = st->col < 0 ? st->rgba : p + 4;

         sgxws_ht_vert(&r->hv[i], p, rgba, rgba);
         r->wide[i] = ht_wide(rgba);
      }
   }
}

static void
ht_vb_set_primitive(struct vbuf_render *vr, enum mesa_prim prim)
{
   ht_render(vr)->prim = prim;
}

/* a triangle: the cull stage's test (cull_tri), then ht_emit's */
static void
ht_vb_tri(struct ht_render *r, unsigned i0, unsigned i1, unsigned i2)
{
   struct ht_stage *st = r->st;
   const unsigned ix[3] = {i0, i1, i2};
   const struct sgxws_ht_vert *v[3] = {&r->hv[i0], &r->hv[i1], &r->hv[i2]};

   if (st->err)
      return;
   if (r->cull) {
      const float *v0 = v[0]->xyzw, *v1 = v[1]->xyzw, *v2 = v[2]->xyzw;
      const float ex = v0[0] - v2[0], ey = v0[1] - v2[1];
      const float fx = v1[0] - v2[0], fy = v1[1] - v2[1];
      const float det = ex * fy - ey * fx;
      unsigned face = det == 0 ? PIPE_FACE_BACK
                      : (det < 0) == r->front_ccw ? PIPE_FACE_FRONT
                                                  : PIPE_FACE_BACK;

      if (face & r->cull)
         return;
   }
   if (st->prog && st->flat_sets && st->flat >= 0) {
      /* the flat sets: the provoking vertex's */
      const struct sgxws_ht_vert *pv = v[st->flat];
      const unsigned n = 2 * st->prog_hw.n_sets;
      float a[3][2 * SGXWS_HT_MAX_SETS];
      struct sgxws_ht_vert f[3] = {*v[0], *v[1], *v[2]};
      const struct sgxws_ht_vert *fv[3] = {&f[0], &f[1], &f[2]};

      for (int i = 0; i < 3; i++) {
         memcpy(a[i], v[i]->attr, n * sizeof(float));
         for (unsigned s = 0; 4 * s < n; s++)
            if (st->flat_sets >> s & 1)
               memcpy(a[i] + 4 * s, pv->attr + 4 * s, MIN2(4, n - 4 * s) * sizeof(float));
         f[i].attr = a[i];
      }
      ht_prog_tri(st, fv);
   } else if (st->prog) {
      ht_prog_tri(st, v);
   } else if (st->textured) {
      st->err = sgxws_ht_tri_tex(st->ctx->hw, v, &st->tex, st->tcol >= 0);
   } else if (st->flat >= 0) {
      /* the provoking vertex's color */
      const struct sgxws_ht_vert *pv = v[st->flat];
      struct sgxws_ht_vert f[3] = {*v[0], *v[1], *v[2]};
      const struct sgxws_ht_vert *fv[3] = {&f[0], &f[1], &f[2]};

      for (int i = 0; i < 3; i++)
         f[i].attr = pv->attr, f[i].argb = pv->argb;
      ht_color_tri(st, fv, r->wide[ix[st->flat]]);
   } else {
      ht_color_tri(st, v, r->wide[i0] || r->wide[i1] || r->wide[i2]);
   }
}

/* the triangles as the pipeline decomposes them (draw_pipe.c) */
#define LOCAL_VARS                                                                         \
   const bool quads_flatshade_last = r->st->base.draw->quads_always_flatshade_last;       \
   const bool last_vertex_last = !r->st->base.draw->rasterizer->flatshade_first;
#define TRIANGLE(flags, i0, i1, i2) ht_vb_tri(r, i0, i1, i2)
#define LINE(flags, i0, i1)         do {} while (0)
#define POINT(i0)                   do {} while (0)
#define GET_ELT(idx)                (elts[idx])
#define FUNC                        ht_vb_run_elts
#define FUNC_VARS                                                                          \
   struct ht_render *r, enum mesa_prim prim, unsigned prim_flags, const uint16_t *elts,  \
      unsigned count
#include "draw/draw_decompose_tmp.h"

#define LOCAL_VARS                                                                         \
   const bool quads_flatshade_last = r->st->base.draw->quads_always_flatshade_last;       \
   const bool last_vertex_last = !r->st->base.draw->rasterizer->flatshade_first;
#define TRIANGLE(flags, i0, i1, i2) ht_vb_tri(r, i0, i1, i2)
#define LINE(flags, i0, i1)         do {} while (0)
#define POINT(i0)                   do {} while (0)
#define GET_ELT(idx)                (start + (idx))
#define FUNC                        ht_vb_run_linear
#define FUNC_VARS                                                                          \
   struct ht_render *r, enum mesa_prim prim, unsigned prim_flags, unsigned start,        \
      unsigned count
#include "draw/draw_decompose_tmp.h"

static void
ht_vb_draw_elements(struct vbuf_render *vr, const uint16_t *indices, unsigned n)
{
   struct ht_render *r = ht_render(vr);

   if (r->st->textured && r->st->col < 0)
      return;
   ht_vb_run_elts(r, r->prim, 0, indices, n);
}

static void
ht_vb_draw_arrays(struct vbuf_render *vr, unsigned start, unsigned n)
{
   struct ht_render *r = ht_render(vr);

   if (r->st->textured && r->st->col < 0)
      return;
   ht_vb_run_linear(r, r->prim, 0, start, n);
}

static void
ht_vb_release_vertices(struct vbuf_render *vr)
{
   ht_render(vr)->n = 0;
}

static void
ht_vb_destroy(struct vbuf_render *vr)
{
   struct ht_render *r = ht_render(vr);

   free(r->verts);
   free(r->hv);
   free(r->wide);
   FREE(r);
}

static void
ht_vb_set_stream_output_info(struct vbuf_render *vr, unsigned stream, unsigned n,
                             unsigned generated)
{
}

static void
ht_vb_pipeline_statistics(struct vbuf_render *vr,
                          const struct pipe_query_data_pipeline_statistics *stats)
{
}

static void
ht_flush(struct draw_stage *s, unsigned flags)
{
}

static void
ht_reset_stipple(struct draw_stage *s)
{
}

static void
ht_destroy(struct draw_stage *s)
{
   FREE(s);
}

/* Normalized coordinates, with the wrap applied to each tap, including
 * both sides of a repeat boundary for a linear sample. */
static int
ht_wrap_texel(int i, int size, unsigned wrap)
{
   if (wrap == PIPE_TEX_WRAP_REPEAT)
      return (i % size + size) % size;
   if (wrap == PIPE_TEX_WRAP_MIRROR_REPEAT) {
      int period = 2 * size;
      int x = (i % period + period) % period;

      return x < size ? x : period - x - 1;
   }
   return CLAMP(i, 0, size - 1);
}

static unsigned
ht_cube_face(float *s, float *t, float r)
{
   float v[3] = {*s, *t, r};
   unsigned axis = fabsf(*s) > fabsf(*t) ? 0 : 1;

   if (fabsf(r) >= fabsf(v[axis]))
      axis = 2;

   float major = v[axis], sign = major < 0 ? -1 : 1;
   float scale = major ? 0.5f / fabsf(major) : 0;

   *s = 0.5f + scale * (axis == 0 ? -sign * r : axis == 1 ? v[0] : sign * v[0]);
   *t = 0.5f + scale * (axis == 1 ? sign * r : -v[1]);
   return 2 * axis + (major < 0);
}

/* Read a level of a 2D view or a cube face from its linear CPU rows. */
static void
ht_vs_level(const struct pipe_sampler_view *view, const struct pipe_sampler_state *smp,
            unsigned level, unsigned face, float s, float t, bool linear, float out[4])
{
   struct pipe_resource *tex = view->texture;
   struct sgx_resource *res = sgx_resource(tex);
   unsigned w = u_minify(tex->width0, level), h = u_minify(tex->height0, level);
   unsigned stride = res->data ? util_format_get_stride(tex->format, w) : res->stride;
   const uint8_t *base = (const uint8_t *)res->bo.map;

   if (res->data) {
      unsigned slice = stride * util_format_get_nblocksy(tex->format, h);

      base = (const uint8_t *)res->data + res->level_offset[level] +
             (view->u.tex.first_layer + face) * slice;
   }
   unsigned bw = util_format_get_blockwidth(view->format);
   unsigned bh = util_format_get_blockheight(view->format);
   unsigned bytes = util_format_get_blocksize(view->format);
   util_format_fetch_rgba_func_ptr fetch = util_format_fetch_rgba_func(view->format);
   float u = CLAMP(s, -65536.0f, 65536.0f) * w - (linear ? 0.5f : 0);
   float v = CLAMP(t, -65536.0f, 65536.0f) * h - (linear ? 0.5f : 0);
   int x = (int)floorf(u), y = (int)floorf(v);
   float a = u - x, b = v - y;

   memset(out, 0, 4 * sizeof(float));
   for (unsigned j = 0; j <= linear; j++) {
      for (unsigned i = 0; i <= linear; i++) {
         unsigned ix = ht_wrap_texel(x + (int)i, w, smp->wrap_s);
         unsigned iy = ht_wrap_texel(y + (int)j, h, smp->wrap_t);
         float rgba[4], weight = linear ? (i ? a : 1 - a) * (j ? b : 1 - b) : 1;

         fetch(rgba, base + iy / bh * stride + ix / bw * bytes, ix % bw, iy % bh);
         for (unsigned c = 0; c < 4; c++)
            out[c] += weight * rgba[c];
      }
   }
}

/* A vertex has no implicit derivatives. Ordinary reads use LOD zero.
 * TXL supplies the level in the last sampler argument. */
static void
ht_vs_samples(struct tgsi_sampler *sampler, unsigned unit, unsigned state,
              const float s[4], const float t[4], const float r[4], const float ref[4],
              const float lod[4], float derivs[3][2][4], const int8_t offset[3],
              enum tgsi_sampler_control control, float rgba[4][4])
{
   struct ht_stage *st = container_of(sampler, struct ht_stage, vs_sampler);
   struct pipe_sampler_view *view = st->ctx->vs_views[unit];
   const struct pipe_sampler_state *smp = st->ctx->vs_samplers[state];

   memset(rgba, 0, 16 * sizeof(float));
   if (!view || !smp || !util_format_fetch_rgba_func(view->format))
      return;
   struct sgx_resource *res = sgx_resource(view->texture);
   if (!res->data && (!res->bo.map || res->plane_format))
      return;

   unsigned first = view->u.tex.first_level, last = view->u.tex.last_level;
   if (!res->data && (first || last || view->target == PIPE_TEXTURE_CUBE))
      return;
   bool mip = smp->min_mip_filter == PIPE_TEX_MIPFILTER_LINEAR;
   float split = sgx_es2_mag_unit(smp) ? 0.5f : 0;
   for (unsigned i = 0; i < 4; i++) {
      float u = s[i], v = t[i];
      unsigned face = 0;
      if (view->target == PIPE_TEXTURE_CUBE)
         face = ht_cube_face(&u, &v, r[i]);
      float l = control == TGSI_SAMPLER_LOD_EXPLICIT ? lod[i] : 0;
      l = CLAMP(l, smp->min_lod, smp->max_lod);
      /* ES 2.0 section 3.7.8: magnification always uses the base
       * image, even for a positive LOD up to the crossover at 0.5. */
      bool magnify = l <= split;
      bool linear = (magnify ? smp->mag_img_filter : smp->min_img_filter) ==
                    PIPE_TEX_FILTER_LINEAR;
      if (magnify || smp->min_mip_filter == PIPE_TEX_MIPFILTER_NONE)
         l = 0;
      else
         l = MIN2(l, last - first);
      unsigned level = first + (unsigned)floorf(l + (mip ? 0 : 0.5f));
      float a[6] = {0, 0, 0, 0, 0, 1};

      ht_vs_level(view, smp, level, face, u, v, linear, a);
      if (mip && !magnify && level < last) {
         float b[4];

         ht_vs_level(view, smp, level + 1, face, u, v, linear, b);
         for (unsigned c = 0; c < 4; c++)
            a[c] += (b[c] - a[c]) * (l - floorf(l));
      }
      rgba[0][i] = a[view->swizzle_r];
      rgba[1][i] = a[view->swizzle_g];
      rgba[2][i] = a[view->swizzle_b];
      rgba[3][i] = a[view->swizzle_a];
   }
}

static struct draw_context *
ht_draw(struct sgx_context *ctx)
{
   struct ht_stage *st;

   if (ctx->ht_draw)
      return ctx->ht_draw;
   if (!(ctx->ht_draw = draw_create(&ctx->base)))
      return NULL;
   /* the JIT bounds a constant buffer in dwords (gallivm's load_ubo), as
    * llvmpipe sets it; draw's default counts vec4s and so the JIT read only a
    * vec4 uniform's .x. (The interpreter bounds by the buffer's bytes.) */
   draw_set_constant_buffer_stride(ctx->ht_draw, sizeof(float));
   if (!(st = CALLOC_STRUCT(ht_stage))) {
      draw_destroy(ctx->ht_draw);
      return ctx->ht_draw = NULL;
   }
   st->base.draw = ctx->ht_draw;
   st->base.name = "sgx_ht";
   st->base.point = ht_point;
   st->base.line = ht_line;
   st->base.tri = ht_tri;
   st->base.flush = ht_flush;
   st->base.reset_stipple_counter = ht_reset_stipple;
   st->base.destroy = ht_destroy;
   st->ctx = ctx;
   draw_set_rasterize_stage(ctx->ht_draw, &st->base);
   /* a point is ht_point's quad, gl_PointCoord its corners': not the draw
    * module's sprites (which read a fragment shader it isn't given) */
   draw_enable_point_sprites(ctx->ht_draw, false);
   /* a wide line is ht_line's band too, not the draw module's quad, whose
    * ends keep their vertices' attributes half a pixel off */
   draw_wide_line_threshold(ctx->ht_draw, 1e6f);
   /* GLES2 points and lines (point_line_tri_clip) aren't clipped in x and y:
    * a wide one centered outside the viewport keeps its pixels inside it, and
    * the draw cuts them to the viewport (sgx_draw530_vbo) */
   draw_set_driver_clipping(ctx->ht_draw, false, false, false, true);
   if (!(sgx_drv_debug & SGX_DEBUG_NO_VBUF) && (st->vb = CALLOC_STRUCT(ht_render))) {
      struct vbuf_render *r = &st->vb->base;

      st->vb->st = st;
      r->max_indices = 4096;
      r->max_vertex_buffer_bytes = 4096 * sizeof(struct ht_vtx);
      r->need_pipeline = ht_vb_need_pipeline;
      r->get_vertex_info = ht_vb_get_vertex_info;
      r->allocate_vertices = ht_vb_allocate_vertices;
      r->map_vertices = ht_vb_map_vertices;
      r->unmap_vertices = ht_vb_unmap_vertices;
      r->set_primitive = ht_vb_set_primitive;
      r->draw_elements = ht_vb_draw_elements;
      r->draw_arrays = ht_vb_draw_arrays;
      r->release_vertices = ht_vb_release_vertices;
      r->destroy = ht_vb_destroy; /* (by draw_destroy) */
      r->set_stream_output_info = ht_vb_set_stream_output_info;
      r->pipeline_statistics = ht_vb_pipeline_statistics;
      draw_set_render(ctx->ht_draw, r);
   }
   if (!ctx->ht_draw->llvm) {
      st->vs_sampler.get_samples = ht_vs_samples;
      draw_texture_sampler(ctx->ht_draw, MESA_SHADER_VERTEX, &st->vs_sampler);
   }
   ctx->ht_stage = st;
   return ctx->ht_draw;
}

/* fmad, which st fuses for our options (sgx_nir.c), has no code in gallivm:
 * the product rounded, then the add, as fmad means */
static bool
ht_split_fmad(nir_builder *b, nir_alu_instr *alu, void *data)
{
   if (alu->op != nir_op_fmad)
      return false;
   b->cursor = nir_before_instr(&alu->instr);
   nir_def *mul = nir_fmul(b, nir_ssa_for_alu_src(b, alu, 0),
                           nir_ssa_for_alu_src(b, alu, 1));
   nir_def_replace(&alu->def, nir_fadd(b, mul, nir_ssa_for_alu_src(b, alu, 2)));
   return true;
}

#if DRAW_LLVM_AVAILABLE
/* what the draw module's JIT has code for: llvmpipe's NIR options
 * (gallivm_nir_options in lp_screen.c). Ours (sgx_nir.c) keep ops the USSE
 * has and gallivm hasn't (flrp, fmad, the comparisons that give floats,
 * bitfield and pack ops, ...). Two fields say what the shader already is and
 * stay ours: no_integers (integer uniforms are stored as floats; gallivm's
 * prepasses read it) and lower_uniforms_to_ubo (off, so draw lowers them) */
static const struct nir_shader_compiler_options ht_gallivm_options = {
   .lower_scmp = true,
   .lower_flrp32 = true,
   .lower_flrp64 = true,
   .lower_fsat = true,
   .lower_bitfield_insert = true,
   .lower_bitfield_extract8 = true,
   .lower_bitfield_extract16 = true,
   .lower_bitfield_extract = true,
   .lower_fdph = true,
   .float_mul_add16 = nir_float_muladd_support_keep_weak_ffma,
   .float_mul_add32 = nir_float_muladd_support_keep_weak_ffma,
   .float_mul_add64 = nir_float_muladd_support_keep_weak_ffma,
   .lower_flrp16 = true,
   .lower_fmod = true,
   .lower_hadd = true,
   .lower_uadd_sat = true,
   .lower_usub_sat = true,
   .lower_iadd_sat = true,
   .lower_pack_snorm_2x16 = true,
   .lower_pack_snorm_4x8 = true,
   .lower_pack_unorm_2x16 = true,
   .lower_pack_unorm_4x8 = true,
   .lower_pack_half_2x16 = true,
   .lower_pack_64_4x16 = true,
   .lower_pack_split = true,
   .lower_unpack_snorm_2x16 = true,
   .lower_unpack_snorm_4x8 = true,
   .lower_unpack_unorm_2x16 = true,
   .lower_unpack_unorm_4x8 = true,
   .lower_unpack_half_2x16 = true,
   .lower_extract_byte = true,
   .lower_extract_word = true,
   .lower_insert_byte = true,
   .lower_insert_word = true,
   .lower_uadd_carry = true,
   .lower_usub_borrow = true,
   .lower_mul_2x32_64 = true,
   .lower_ifind_msb = true,
   .lower_int64_options = nir_lower_imul_2x32_64 | nir_lower_bitfield_extract64,
   .lower_doubles_options = nir_lower_dround_even,
   .max_unroll_iterations = 32,
   .lower_to_scalar = true,
   .lower_device_index_to_zero = true,
   .support_16bit_alu = true,
   .lower_fisnormal = true,
   .lower_fquantize2f16 = true,
   .lower_fminmax_signed_zero = true,
   .driver_functions = true,
   .scalarize_ddx = true,
   .no_integers = true,
   .support_indirect_inputs = (uint8_t)BITFIELD_MASK(MESA_SHADER_STAGES),
   .support_indirect_outputs = (uint8_t)BITFIELD_MASK(MESA_SHADER_STAGES),
};
#endif

/* the vertex shader for the draw module: from the shader's own NIR, kept for
 * it (sgx_create_shader_state); on a copy, which only the draw module sees */
static struct draw_vertex_shader *
ht_vs(struct sgx_context *ctx, struct sgx_pipe_shader *vs)
{
   struct pipe_shader_state state = {.type = PIPE_SHADER_IR_NIR};

   if (vs->ht_dvs || !vs->ht_nir)
      return vs->ht_dvs;
   state.ir.nir = nir_shader_clone(NULL, vs->ht_nir);
   nir_shader_alu_pass(state.ir.nir, ht_split_fmad, nir_metadata_control_flow, NULL);
#if DRAW_LLVM_AVAILABLE
   /* for the JIT: gallivm's options, and the lowering llvmpipe's finalize_nir
    * gives a shader under them (flrp, fsat, scmp, fmod, bitfield, pack, ...) */
   if (ctx->ht_draw->llvm) {
      assert(state.ir.nir->options->no_integers == ht_gallivm_options.no_integers &&
             !state.ir.nir->options->lower_uniforms_to_ubo);
      state.ir.nir->options = &ht_gallivm_options;
      /* the linker's nir_lower_flrp (ours: 32-bit only) marks the shader
       * lowered, and gallivm's own would then skip the flrp left */
      state.ir.nir->info.flrp_lowered = false;
      lp_build_opt_nir(state.ir.nir);
   }
#endif
   vs->ht_dvs = draw_create_vertex_shader(ctx->ht_draw, &state);
   return vs->ht_dvs;
}

void
sgx_draw530_shader_deleted(struct sgx_context *ctx, struct sgx_pipe_shader *so)
{
   if (so->ht_dvs && ctx->ht_draw) {
      /* (the draw module keeps the shader it last bound: a later draw's
       * viewport update reads it) */
      if (ctx->ht_draw->vs.vertex_shader == so->ht_dvs)
         draw_bind_vertex_shader(ctx->ht_draw, NULL);
      draw_delete_vertex_shader(ctx->ht_draw, so->ht_dvs);
   }
   so->ht_dvs = NULL;
   ralloc_free(so->ht_nir);
   so->ht_nir = NULL;
}

void
sgx_draw530_fini(struct sgx_context *ctx)
{
   if (ctx->ht_draw)
      draw_destroy(ctx->ht_draw); /* and its stages, ours too */
   ctx->ht_draw = NULL;
   ctx->ht_stage = NULL;
}

/* The draw module runs host-tiled vertex programs on the CPU. Gallivm
 * has its own sampler. The interpreter calls ht_vs_samples. */
bool
sgx_draw530_vtf(void)
{
   return !(sgx_drv_debug & SGX_DEBUG_NO_VTF);
}

/* The vertex shader's texture units: each texture's texels where the
 * CPU has them, its linear CPU copy (sgx_resource.c level_offset) or a
 * render target's rows, brought up to date with its renders and direct
 * writes first; zeros for what has neither (an imported plane) */
static void
ht_vs_textures(struct sgx_context *ctx, struct draw_context *draw,
               const struct sgx_pipe_shader *vs)
{
   static const uint32_t zero[16];
   const nir_shader *nir = vs->ht_nir;
   unsigned n = MAX2(BITSET_LAST_BIT(nir->info.textures_used),
                     BITSET_LAST_BIT(nir->info.samplers_used));

   if (!n || !sgx_draw530_vtf())
      return;
   n = MIN2(n, PIPE_MAX_SAMPLERS);
   struct pipe_sampler_state *smp[PIPE_MAX_SAMPLERS] = {0};
   for (unsigned i = 0; i < n; i++) {
      if (ctx->vs_samplers[i]) {
         /* ES 2.0 and GL 2.1: magnified up to lod 0.5 under a LINEAR mag
          * and a NEAREST_MIPMAP_* min (Mesa patch 0029) */
         ctx->ht_vs_samplers[i] = *ctx->vs_samplers[i];
         ctx->ht_vs_samplers[i].min_mag_switch_half = 1;
         smp[i] = &ctx->ht_vs_samplers[i];
      }
   }
   draw_set_samplers(draw, MESA_SHADER_VERTEX, smp, n);
   draw_set_sampler_views(draw, MESA_SHADER_VERTEX, ctx->vs_views, n);
   for (unsigned i = 0; i < n; i++) {
      struct pipe_sampler_view *view = ctx->vs_views[i];
      uint32_t row[PIPE_MAX_TEXTURE_LEVELS] = {0}, img[PIPE_MAX_TEXTURE_LEVELS] = {0},
               off[PIPE_MAX_TEXTURE_LEVELS] = {0};
      uint32_t w = 1, h = 1, layers = 1, first = 0, last = 0;
      const void *base = zero;

      if (!view || !view->texture)
         continue;

      struct pipe_resource *prsc = view->texture;
      struct sgx_resource *res = sgx_resource(prsc);

      if (prsc->target == PIPE_BUFFER) {
         if (res->data) {
            base = (const uint8_t *)res->data + view->u.buf.offset;
            w = view->u.buf.size / util_format_get_blocksize(view->format);
         }
      } else if (res->data || (res->bo.map && !res->plane_format)) {
         sgx_resource_cpu_current(ctx, res);
         w = prsc->width0, h = prsc->height0;
         layers = prsc->target == PIPE_TEXTURE_3D
                     ? prsc->depth0
                     : view->u.tex.last_layer - view->u.tex.first_layer + 1;
         if (res->data) {
            base = res->data;
            first = view->u.tex.first_level;
            last = MIN2(view->u.tex.last_level, PIPE_MAX_TEXTURE_LEVELS - 1);
            for (unsigned l = first; l <= last; l++) {
               row[l] = util_format_get_stride(prsc->format, u_minify(w, l));
               img[l] = row[l] * util_format_get_nblocksy(prsc->format, u_minify(h, l));
               off[l] = res->level_offset[l] + view->u.tex.first_layer * img[l];
            }
         } else {
            /* a render target's one level, read in place */
            base = res->bo.map;
            row[0] = res->stride;
            img[0] = res->stride * h;
         }
      }
      draw_set_mapped_texture(draw, MESA_SHADER_VERTEX, i, w, h, layers, first, last, 0, 0,
                              base, row, img, off);
   }
}

static const void *
buffer_data(const struct pipe_vertex_buffer *vb, size_t *size)
{
   if (vb->is_user_buffer) {
      *size = ~(size_t)0 >> 1; /* a client array: as long as the draw reads */
      return vb->buffer.user;
   }
   if (!vb->buffer.resource)
      return NULL;
   *size = vb->buffer.resource->width0;
   return sgx_resource(vb->buffer.resource)->data;
}

static unsigned
ht_wrap(enum pipe_tex_wrap w)
{
   switch (w) {
   case PIPE_TEX_WRAP_MIRROR_REPEAT:
      return 1;
   case PIPE_TEX_WRAP_CLAMP:
   case PIPE_TEX_WRAP_CLAMP_TO_EDGE:
   case PIPE_TEX_WRAP_CLAMP_TO_BORDER:
      return 2;
   default:
      return 0;
   }
}

/* The texture a unit samples: a 2D texture or a cube map, not A8, L8 or
 * LA88; false when this core can't sample it yet.  Mipmaps are sampled from
 * a twiddled chain (each level after the last, TEX.md "Mipmaps"), so a
 * linear texture (an NPOT one, or a render target made without mipmaps,
 * sgx_tex_twiddled) is sampled at its base level only.  A linear level's rows are its width
 * rounded up to the core's step apart (sgx_tex_row_align: 8, the SGX535's 32), as in the texture heap; a buffer read
 * in place (a render target, an import) has to have rows so far apart (its
 * pitch, a multiple of 32).  A cube's faces are twiddled, square and a power of two,
 * one after the other (sgx_tex_offset); an NPOT cube's level 0 is an atlas,
 * its faces one under the other, read as a linear w x 6h 2D texture
 * (sgx_program.c lower_npot_cube_ht).  A 1D texture is a 2D one a texel
 * high, as the program samples it (lower_1d) */
static bool
ht_texture(struct sgx_context *ctx, unsigned unit, struct sgxws_ht_tex *t)
{
   struct pipe_sampler_view *view = unit < PIPE_MAX_SAMPLERS ? ctx->views[unit] : NULL;
   const struct pipe_sampler_state *sampler = unit < PIPE_MAX_SAMPLERS ? ctx->samplers[unit] : NULL;
   struct sgx_resource *res;
   unsigned w, h, base;
   bool cube, mips, atlas;

   if (!view || !view->texture ||
       (view->target != PIPE_TEXTURE_2D && view->target != PIPE_TEXTURE_RECT &&
        view->target != PIPE_TEXTURE_CUBE && view->target != PIPE_TEXTURE_1D) ||
       !sgx_resource_sampleable(res = sgx_resource(view->texture)))
      return false;
   /* Depth writes land in the tile store. Bring the sampled copy up to
    * date before taking its address, as for the native draw path. */
   if (sgx_tex_depth(view->texture->format))
      sgx_resource_zls_for_sampling(ctx, res);

   cube = view->target == PIPE_TEXTURE_CUBE;
   atlas = cube && sgx_tex_npot_cube(view->texture);
   if (atlas) {
      if (!res->texture || view->u.tex.first_level)
         return false;
      cube = false;
   }
   if (cube && (view->texture->target != PIPE_TEXTURE_CUBE || !res->texture ||
                !sgx_tex_twiddled(view->texture, view->texture->width0,
                                  view->texture->height0)))
      return false;
   base = cube ? 0 : view->u.tex.first_level;
   w = u_minify(view->texture->width0, base), h = u_minify(view->texture->height0, base);
   if (atlas)
      h *= 6;
   mips = !atlas && sampler && sampler->min_mip_filter != PIPE_TEX_MIPFILTER_NONE &&
          view->u.tex.last_level > base;
   /* a linear texture's levels aren't a chain the TPU knows (chain_offset
    * stores them apart): its base level is sampled alone */
   bool chain = sgx_tex_ht_chain_needed(view->texture);
   /* Depth is uploaded in F32 rows unless its levels form a twiddled
    * chain. Match the sampler to the copy sgx_tex_encode_box wrote. */
   bool twiddled = chain || sgx_tex_twiddled(view->texture, w, h);
   if (sgx_tex_depth(view->texture->format) && !sgx_tex_word_chain(view->texture))
      twiddled = false;

   if (mips && (!res->texture || !twiddled))
      mips = false;
   if (base && !twiddled)
      return false;
   memset(t, 0, sizeof(*t));
   t->lod_bias = -(int)sgx_screen(ctx->base.screen)->core->ht_lod_down;
   t->mips = mips;
   t->mip_linear = mips && sampler->min_mip_filter == PIPE_TEX_MIPFILTER_LINEAR;
   t->w = w, t->h = h;
   t->cube = cube;
   t->t1_format = res->plane_format        ? res->plane_format
                  : sgx_tex_rb_swap(&res->base) ? 0x0c
                                               : sgx_tex_format(view->texture->format);
   /* (A8, L8 and LA88 read as other formats here, and past the texture:
    * the SGX545's T1 numbers aren't this core's for them, 2026-12-07) */
   if (t->t1_format == SGX_TEXSTATE_FORMAT_A8 || t->t1_format == SGX_TEXSTATE_FORMAT_L8 ||
       t->t1_format == SGX_TEXSTATE_FORMAT_LA88)
      return false;
   t->wrap_s = t->wrap_t = 2;
   if (sampler) {
      t->linear = sampler->mag_img_filter == PIPE_TEX_FILTER_LINEAR;
      t->min_linear = sampler->min_img_filter == PIPE_TEX_FILTER_LINEAR;
      t->wrap_s = ht_wrap(sampler->wrap_s);
      t->wrap_t = ht_wrap(sampler->wrap_t);
   }
   if (atlas)
      t->wrap_s = t->wrap_t = ht_wrap(PIPE_TEX_WRAP_CLAMP_TO_EDGE);
   if (res->texture) {
      t->twiddled = cube || twiddled;
      if (chain) {
         t->va = sgx_tex_ht_chain(ctx, res, base);
         return t->va && t->t1_format;
      }
      t->va = res->bo.va + sgx_tex_offset(view->texture, base, 0);
      /* a cube with levels sampled without mipmaps: its faces are a chain
       * apart, a single level's sampler steps from one face to the next as
       * if each were level 0 alone, so it reads the level-0 copy */
      if (cube && sgx_tex_uses_cube0(view, sampler)) {
         if (!sgx_resource_cube0(ctx, res, 0))
            return false;
         t->va = res->cube0.va;
      }
   } else {
      t->va = res->bo.va + res->plane_offset;
      if (res->pitch != ALIGN_POT(w, sgx_tex_row_align(view->texture->screen)))
         return false;
   }
   return t->t1_format != 0;
}

/* (once a context) */
/* a draw's own word in sa<reg> below the program's constants (a
 * constant-color blend's sa2, a discard's sa3, sa4, gl_FrontFacing's sa5):
 * the constants move up so that the secondary attributes start at reg */
static bool
ht_sa_word(struct ht_stage *st, unsigned reg, uint32_t w)
{
   if (reg < st->prog_hw.sa_base) {
      const unsigned skip = st->prog_hw.sa_base - reg;

      if (st->n_sa + skip > ARRAY_SIZE(st->sa))
         return false;
      memmove(st->sa + skip, st->sa, st->n_sa * 4);
      memset(st->sa, 0, skip * 4);
      st->n_sa += skip;
      st->prog_hw.sa_base = reg;
   }
   st->sa[reg - st->prog_hw.sa_base] = w;
   return true;
}

static void
ht_cant_sample(struct sgx_context *ctx)
{
   if (!ctx->warned_shader) {
      fprintf(stderr, "sgx: a texture this core can't sample yet (not 2D "
                      "or a cube, A8, L8 or LA88)\n");
      ctx->warned_shader = true;
   }
}

/* a sampled texture's buffer, as the frame reads it */
static void
ht_use_texture(struct sgx_context *ctx, unsigned unit)
{
   struct sgx_resource *tex = sgx_resource(ctx->views[unit]->texture);

   if (sgx_tex_ht_chain_needed(&tex->base))
      tex->shadow544_seq = sgxws_next_seq(ctx->hw);
   else
      tex->use_seq = sgxws_next_seq(ctx->hw);
   if (tex->shared)
      sgxws_use_bo(ctx->hw, &tex->bo, false);
}

/* a program's set's varying (sgx_pipe_shader.ht_slot) */
static unsigned
ht_slot_loc(uint8_t slot)
{
   return slot & SGX_HT_SLOT_BUILTIN ? slot & ~SGX_HT_SLOT_BUILTIN : VARYING_SLOT_VAR0 + slot;
}

/* a varying's output in the draw module's numbering (nir_to_tgsi's: VARn is
 * GENERIC n), or -1 */
static int
find_output(struct draw_context *draw, unsigned loc)
{
   unsigned name, index;

   if (loc >= VARYING_SLOT_VAR0 && loc < VARYING_SLOT_PATCH0)
      name = TGSI_SEMANTIC_GENERIC, index = loc - VARYING_SLOT_VAR0;
   else
      tgsi_get_gl_varying_semantic(loc, true, &name, &index);
   return draw_find_shader_output(draw, name, index);
}

void
sgx_draw530_vbo(struct sgx_context *ctx, const struct pipe_draw_info *info,
                unsigned drawid_offset, const struct pipe_draw_indirect_info *indirect,
                const struct pipe_draw_start_count_bias *draws, unsigned num_draws)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   struct sgx_pipe_shader *vs = ctx->vs, *fs = ctx->fs;
   struct draw_context *draw;
   struct draw_vertex_shader *dvs;
   struct ht_stage *st;

   if (fs && !(fs = sgx_fs_for_ht(ctx, fs, u_reduced_prim(info->mode) == MESA_PRIM_TRIANGLES))) {
      ht_cant_sample(ctx);
      return;
   }
   if (indirect || !vs || !fs || !ctx->rasterizer || !ctx->velems ||
       ctx->rasterizer->base.rasterizer_discard || !(draw = ht_draw(ctx)) ||
       !(dvs = ht_vs(ctx, vs)))
      return;
   st = ctx->ht_stage;
   st->col = st->flat = -1;
   st->flat_sets = 0;
   st->wide = NULL;
   st->guard = false;
   /* the scissor, when it leaves out part of the target: the visible bit
    * (ht_scissor), or a cut (ht_put) for a draw that may write depth or
    * stencil */
   st->scissored = ctx->rasterizer->base.scissor;
   if (st->scissored) {
      const struct pipe_scissor_state *sc = &ctx->scissor;

      if (sc->minx >= sc->maxx || sc->miny >= sc->maxy)
         return;
      st->scissored = sc->minx > 0 || sc->miny > 0 || sc->maxx < ctx->framebuffer.width ||
                      sc->maxy < ctx->framebuffer.height;
      st->scissor[0] = sc->minx, st->scissor[1] = sc->miny;
      st->scissor[2] = sc->maxx, st->scissor[3] = sc->maxy;
   }
   st->visible = st->scissored && !ht_writes_zs(ctx);
   /* GLES2 points and lines, unclipped in x and y (ht_draw): cut to the
    * viewport and the target, whatever the scissor */
   if (u_reduced_prim(info->mode) != MESA_PRIM_TRIANGLES &&
       ctx->rasterizer->base.point_line_tri_clip) {
      const struct pipe_viewport_state *vp = &ctx->viewport;
      const float vr[4] = {
         roundf(vp->translate[0] - fabsf(vp->scale[0])),
         roundf(vp->translate[1] - fabsf(vp->scale[1])),
         roundf(vp->translate[0] + fabsf(vp->scale[0])),
         roundf(vp->translate[1] + fabsf(vp->scale[1])),
      };

      st->cut[0] = MAX2(vr[0], 0.0f);
      st->cut[1] = MAX2(vr[1], 0.0f);
      st->cut[2] = MIN2(vr[2], (float)ctx->framebuffer.width);
      st->cut[3] = MIN2(vr[3], (float)ctx->framebuffer.height);
      if (!st->scissored) {
         st->scissor[0] = st->scissor[1] = 0;
         st->scissor[2] = ctx->framebuffer.width;
         st->scissor[3] = ctx->framebuffer.height;
      }
      st->scissor[0] = MAX2(st->scissor[0], vr[0]);
      st->scissor[1] = MAX2(st->scissor[1], vr[1]);
      st->scissor[2] = MIN2(st->scissor[2], vr[2]);
      st->scissor[3] = MIN2(st->scissor[3], vr[3]);
      if (st->scissor[0] >= st->scissor[2] || st->scissor[1] >= st->scissor[3])
         return;
      /* a rect that is the whole target needs no cut: the core draws only
       * inside it.  Else the visible bit as for a scissor, so a thin band
       * isn't cut on the 1/16 grid (ht_clip) */
      st->scissored = st->scissor[0] > 0 || st->scissor[1] > 0 ||
                      st->scissor[2] < ctx->framebuffer.width ||
                      st->scissor[3] < ctx->framebuffer.height;
      st->visible = st->scissored && !ht_writes_zs(ctx);
      st->guard = true;
   }

   /* the ISP words (STATE.md "ISPA", "ISPB"): the depth compare and write,
    * the color mask; a blend's pass is translucent (o0 starts as the
    * tile's color).  A blend or a partial mask is the program's epilogue,
    * so such a draw takes the compiled program, a fixed kind's too */
   struct sgxws_state hs;
   struct sgxws_blend epi = {0};
   bool epilogue = sgx_cbuf(ctx)->texture && sgx_draw_color_epilogue(ctx, &epi);
   struct sgxws_ht_isp isp[2];

   /* glLogicOp, on an 8-bit RGBA target's packed color, in place of the
    * blend; an alphaless texture keeps its alpha byte's 1 */
   if (sgx_cbuf(ctx)->texture && ctx->blend && ctx->blend->base.logicop_enable &&
       ctx->blend->base.logicop_func != PIPE_LOGICOP_COPY &&
       !util_format_is_srgb(sgx_cbuf(ctx)->format) &&
       util_format_is_rgba8_variant(util_format_description(sgx_cbuf(ctx)->format))) {
      const bool keep_a = !util_format_has_alpha(sgx_cbuf(ctx)->format) &&
                          sgx_resource(sgx_cbuf(ctx)->texture)->texture;

      epi = (struct sgxws_blend){.logicop = ctx->blend->base.logicop_func + 1,
                                 .wmask = keep_a ? epi.wmask & ~8u : epi.wmask,
                                 .visible = epi.visible};
      epilogue = true;
   }

   sgx_draw_build_state(ctx, &hs);
   isp[0].a = 0x200 | (hs.depth_func ? (hs.depth_func - SGXWS_NEVER) & 7 : 7) << 22 |
              (hs.depth_write ? 0 : 1u << 20) | (epi.blend || epi.logicop ? 1u << 25 : 0) |
              (hs.color_mask ? 0 : 1u << 21);
   isp[0].b = hs.color_mask << 4;
   isp[0].c = 0;
   isp[1] = isp[0];
   /* the stencil: ISPA b8 and the reference, ISPC; each triangle takes its
    * face's words (sgxws_ht_state), so there's no two-sided bit */
   if (hs.stencil) {
      for (unsigned f = 0; f < 2; f++) {
         unsigned g = hs.two_sided ? f : 0;

         isp[f].a |= 1u << 8 | hs.stencil_ref[g];
         isp[f].c = hs.ispc[g];
      }
   }
   enum sgx_shader_kind kind = fs->kind;

   if (epilogue && hs.color_mask) {
      if (!fs->ht_compiled) {
         if (!ctx->warned_shader) {
            fprintf(stderr, "sgx: a blend or color mask needs a program this core can't "
                            "run yet (%s)\n", fs->ht_why ? fs->ht_why : "not compiled");
            ctx->warned_shader = true;
         }
         return;
      }
      kind = SGX_SHADER_COMPILED;
   }
   switch (kind) {
   case SGX_SHADER_FS_CONSTANT:
      memcpy(st->rgba, fs->color, sizeof(st->rgba));
      break;
   case SGX_SHADER_FS_UNIFORM: {
      const uint8_t *cb = sgx_draw_constants(ctx, MESA_SHADER_FRAGMENT);

      if (!cb)
         return;
      memcpy(st->rgba, cb + fs->ubo_offset, sizeof(st->rgba));
      break;
   }
   case SGX_SHADER_COMPILED: {
      uint32_t block[SGXWS_HT_SA_BASE + ARRAY_SIZE(st->sa)] = {0};

      st->n_sa = MIN2(fs->ht_n_sa, ARRAY_SIZE(st->sa));
      memset(&st->mem, 0, sizeof(st->mem));
      if (fs->mem_dwords)
         sgx_draw_mem_consts(ctx, MESA_SHADER_FRAGMENT, fs, block, SGXWS_HT_SA_BASE,
                             &st->mem);
      else if (st->n_sa)
         sgx_draw_fill_consts(ctx, MESA_SHADER_FRAGMENT, fs, block, SGXWS_HT_SA_BASE);
      if (st->n_sa)
         memcpy(st->sa, block + SGXWS_HT_SA_BASE, st->n_sa * 4);
      /* its dependent samples' texture states, the units' now */
      for (unsigned k = 0; k < fs->n_deps; k++) {
         struct sgxws_ht_tex t;

         if (!ht_texture(ctx, fs->dep_sampler[k], &t)) {
            ht_cant_sample(ctx);
            return;
         }
         /* 1/8 less for the level it comes early, and as it is cut to a
          * level, half a level more to round it to the nearest. That moves
          * the turn from mag to min as well, so not when those filters
          * differ. */
         if (fs->dep_explicit_lod[k] && screen->core->ht_explicit_lod_cut)
            t.lod_bias += t.mips && !t.mip_linear && t.linear == t.min_linear ? 3 : -1;
         sgxws_ht_tex_words(&t, st->sa + fs->dep_sa[k] - SGXWS_HT_SA_BASE);
      }
      break;
   }
   case SGX_SHADER_FS_VARYING:
      break; /* the vertex shader's output, once bound */
   case SGX_SHADER_FS_TEXTURE:
      if (!ht_texture(ctx, fs->tex_unit, &st->tex)) {
         if (!ctx->warned_shader) {
            fprintf(stderr, "sgx: a texture this core can't sample yet\n");
            ctx->warned_shader = true;
         }
         return;
      }
      break;
   default:
      if (!ctx->warned_shader) {
         fprintf(stderr, "sgx: only a constant, uniform or varying fragment "
                         "color is drawn on this core yet\n");
         ctx->warned_shader = true;
      }
      return;
   }

   /* (its variant: sgx_fs_program takes the screen's lock) */
   if (kind == SGX_SHADER_COMPILED) {
      st->prog_hw = fs->ht_prog;
      /* its samples' textures, the units' now */
      for (unsigned k = 0; k < st->prog_hw.n_tex; k++) {
         if (!ht_texture(ctx, fs->ht_tex_unit[k], &st->prog_hw.tex[k])) {
            ht_cant_sample(ctx);
            return;
         }
      }
      /* (a discard's variant: its own phase 1 entry in DOUTU word 1) */
      if (epilogue && hs.color_mask &&
          !(st->prog_hw.code = sgx_fs_program(ctx, fs, &epi, false, &st->prog_hw.doutu1)))
         return;
      /* a constant-color blend: the color, packed BGRA8, in sa2 ahead of
       * the program's constants, and r0, r1 for the blend's products (the
       * pixel size is the primary attributes and the temporaries) */
      if (epilogue && hs.color_mask && epi.blend && epi.constant) {
         const float *k = ctx->blend_color.color;
         unsigned psize = st->prog_hw.psize - fs->temps + MAX2(fs->temps, 2);

         if (psize > 48 ||
             !ht_sa_word(st, SGXWS_BLEND_CONST_SA,
                         (uint32_t)float_to_ubyte(k[3]) << 24 |
                            (uint32_t)float_to_ubyte(k[0]) << 16 |
                            (uint32_t)float_to_ubyte(k[1]) << 8 | float_to_ubyte(k[2]))) {
            if (!ctx->warned_shader) {
               fprintf(stderr, "sgx: a constant-color blend over this program's "
                               "registers isn't drawn on this core yet\n");
               ctx->warned_shader = true;
            }
            return;
         }
         st->prog_hw.psize = psize;
         st->prog_hw.temps = MAX2(st->prog_hw.temps, 2);
      }
   }
   /* gl_FrontFacing: g16 b0 ^ sa5 b0 (SGX_SA_FRONT, ISA.md "gl_FrontFacing"),
    * sa5 the triangle's face (ht_emit) */
   if (kind == SGX_SHADER_COMPILED && fs->uses_front_face &&
       !ht_sa_word(st, SGX_SA_FRONT, 1))
      return;
   /* a discard: punch-through objects (ISPA pass type 4), and the visibility
    * test's words in sa3, sa4 ahead of the program's constants, as on the
    * SGX545 (sgx_draw.c; STATE.md "SGX530 discard"): sa3 = 0xe000 | the
    * depth compare (7 with the test off) | 8 without depth writes, sa4 =
    * 0xee00 */
   if (kind == SGX_SHADER_COMPILED && st->prog_hw.doutu1) {
      if (!ht_sa_word(st, 4, 0xee00) ||
          !ht_sa_word(st, 3, 0xe000 |
                                (hs.depth_func ? (hs.depth_func - SGXWS_NEVER) & 7 : 7) |
                                (hs.depth_write ? 0 : 8)))
         return;
      /* punch-through (4), or translucent + discard (2) over a blend's
       * translucent (1) */
      for (unsigned f = 0; f < 2; f++)
         isp[f].a = (isp[f].a & ~(7u << 25)) |
                    (((isp[f].a >> 25) & 7) == 1 ? 2u : 4u) << 25;
   }
   /* a draw whose program or texture the frame has no room for starts the
    * next frame (its depth and stencil kept, ZLS) */
   if (!sgxws_ht_fits(ctx->hw, kind == SGX_SHADER_COMPILED ? &st->prog_hw : NULL,
                      kind == SGX_SHADER_FS_TEXTURE ? &st->tex : NULL))
      sgx_flush_frame(ctx);
   draw_set_viewport_states(draw, 0, 1, &ctx->viewport);
   /* polygon offset is the draw module's (draw_pipe_offset), on the z the
    * ISP takes: its units term is units * mrd * 2, so mrd is half the
    * r: 2^-14 on Z16, else 2^-19 (2^-20, the SGX545's, is short here) */
   if (ctx->framebuffer.zsbuf.format != PIPE_FORMAT_NONE) {
      draw_set_zs_format(draw, ctx->framebuffer.zsbuf.format);
      if (!draw->floating_point_depth)
         draw->mrd = ctx->framebuffer.zsbuf.format == PIPE_FORMAT_Z16_UNORM
                        ? 0.5 / 16384.0
                        : 0.5 / 524288.0;
   }
   draw_set_rasterizer_state(draw, &ctx->rasterizer->base, ctx->rasterizer);
   draw_bind_vertex_shader(draw, dvs);
   ht_vs_textures(ctx, draw, vs);
   draw_set_vertex_elements(draw, ctx->velems->num_elements, ctx->velems->elements);
   draw_set_vertex_buffers(draw, ctx->num_vertex_buffers, ctx->vertex_buffers);
   for (unsigned i = 0; i < ctx->num_vertex_buffers; i++) {
      size_t size = 0;
      const void *p = buffer_data(&ctx->vertex_buffers[i], &size);

      draw_set_mapped_vertex_buffer(draw, i, p, size);
   }
   {
      const struct pipe_constant_buffer *cb = &ctx->constants[MESA_SHADER_VERTEX];
      const void *p = sgx_draw_constants(ctx, MESA_SHADER_VERTEX);

      draw_set_mapped_constant_buffer(draw, MESA_SHADER_VERTEX, 0, p,
                                      p ? cb->buffer_size : 0);
   }
   if (info->index_size) {
      const void *idx = info->has_user_indices
                           ? info->index.user
                           : sgx_resource(info->index.resource)->data;
      unsigned avail = info->has_user_indices ? ~0u : info->index.resource->width0;

      draw_set_indexes(draw, idx, info->index_size, avail);
   } else {
      draw_set_indexes(draw, NULL, 0, 0);
   }
   st->indexed = info->index_size != 0;

   sgx_frame_rows_need(ctx);
   simple_mtx_lock(&screen->lock);
   if (sgx_draw_begin_frame(ctx)) {
      st->pos = draw_current_shader_position_output(draw);
      st->psize = ctx->rasterizer->base.point_size_per_vertex
                     ? draw_find_shader_output(draw, TGSI_SEMANTIC_PSIZE, 0)
                     : -1;
      st->front = hs.stencil && hs.two_sided && ctx->rasterizer->base.front_ccw;
      st->front_ccw = ctx->rasterizer->base.front_ccw;
      st->in_quad = false;
      st->face_sa = kind == SGX_SHADER_COMPILED && fs->uses_front_face
                       ? SGX_SA_FRONT - st->prog_hw.sa_base
                       : -1;
      st->err = 0;
      st->textured = kind == SGX_SHADER_FS_TEXTURE;
      st->prog = kind == SGX_SHADER_COMPILED ? fs : NULL;
      st->pntc = st->prog && fs->ht_slot[0] == SGX_HT_SLOT_PNTC &&
                 ctx->rasterizer->base.point_quad_rasterization;
      st->fc_set = -1;
      for (unsigned s = 0; st->prog && s < fs->ht_prog.n_sets / 2; s++)
         if (fs->ht_slot[s] == SGX_HT_SLOT_FRAGCOORD)
            st->fc_set = s;
      sgxws_ht_state(ctx->hw, isp);
      /* its constants in memory, the block's address in its base words */
      sgxws_ht_const_mem(ctx->hw,
                         kind == SGX_SHADER_COMPILED && st->mem.dwords ? &st->mem : NULL,
                         st->prog_hw.sa_base);
      for (unsigned s = 0; st->prog && s < fs->ht_prog.n_sets / 2; s++)
         st->set_out[s] = fs->ht_slot[s] == 0xff || fs->ht_slot[s] == SGX_HT_SLOT_PNTC ||
                                fs->ht_slot[s] == SGX_HT_SLOT_FRAGCOORD
                             ? -1
                             : find_output(draw, ht_slot_loc(fs->ht_slot[s]));
      if (st->prog && fs->ht_flat) {
         st->flat_sets = fs->ht_flat;
         st->flat = ctx->rasterizer->base.flatshade_first ? 0 : 2;
      }
      if (st->textured)
         ht_use_texture(ctx, fs->tex_unit);
      for (unsigned k = 0; st->prog && k < st->prog_hw.n_tex; k++)
         ht_use_texture(ctx, fs->ht_tex_unit[k]);
      for (unsigned k = 0; st->prog && k < fs->n_deps; k++)
         ht_use_texture(ctx, fs->dep_sampler[k]);
      if (kind == SGX_SHADER_FS_VARYING || st->textured) {
         bool color = fs->varying_loc == VARYING_SLOT_COL0 ||
                       fs->varying_loc == VARYING_SLOT_COL1;

         st->col = find_output(draw, fs->varying_loc);
         /* (a color the texel is multiplied by that isn't written: white) */
         st->tcol = st->textured && fs->tex_color_loc >= 0
                       ? find_output(draw, fs->tex_color_loc)
                       : -1;
         if (fs->varying_flat || (color && ctx->rasterizer->base.flatshade))
            st->flat = ctx->rasterizer->base.flatshade_first ? 0 : 2;
         if (st->col < 0) { /* not written: undefined; black */
            static const float black[4] = {0, 0, 0, 1};

            memcpy(st->rgba, black, sizeof(black));
         }
         /* its compiled program reads the same four floats a vertex as one
          * set (a flat color isn't interpolated: nothing to clamp) */
         if (kind == SGX_SHADER_FS_VARYING && st->col >= 0 && st->flat < 0 &&
             fs->ht_compiled && fs->ht_prog.n_sets == 2 && !fs->ht_prog.n_tex &&
             !fs->ht_n_sa && fs->ht_slot[0] != 0xff &&
             ht_slot_loc(fs->ht_slot[0]) == fs->varying_loc)
            st->wide = &fs->ht_prog;
      }
      if (st->vb) {
         struct vertex_info vi;

         ht_vinfo(st, &vi);
         if (draw_vinfo_compare(&vi, &st->vb->vinfo)) {
            draw_do_flush(draw, DRAW_FLUSH_STATE_CHANGE);
            draw_vinfo_copy(&st->vb->vinfo, &vi);
         }
         st->vb->cull = ctx->rasterizer->base.cull_face;
         st->vb->front_ccw = ctx->rasterizer->base.front_ccw;
      }
      if (st->visible)
         ht_scissor(st, true);
      draw_vbo(draw, info, drawid_offset, NULL, draws, num_draws, 0);
      draw_flush(draw);
      sgxws_ht_const_mem(ctx->hw, NULL, 0);
      if (st->visible)
         ht_scissor(st, false);
      if (st->err)
         fprintf(stderr, "sgx: a draw's triangles weren't recorded: %d\n", st->err);
   }
   simple_mtx_unlock(&screen->lock);
   for (unsigned i = 0; i < ctx->num_vertex_buffers; i++)
      draw_set_mapped_vertex_buffer(draw, i, NULL, 0);
}
