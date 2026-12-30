/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * The replay's half of a draw. A recorded draw (struct sgxv_cmd_draw) has its programs, state and
 * texture words; what it reads from buffers is looked at when it is replayed, once every write
 * before it is done: only the CPU writes buffers (there is no compute and no storage write), so a
 * buffer's bytes then are the draw's. That is what an indirect draw's parameters need, and it lets the
 * CPU do what the VDM can't.
 *
 * The VDM draws lists of triangles, lines and points from 16-bit indices, its vertex DMAs reading
 * 4-byte aligned words at a stride of up to 16 bits, 8 streams of them. A draw of that shape goes to
 * it as it is, its buffers read where they are. A strip or fan, a primitive restart, or indices of
 * another width become a list of 16-bit ones made here (walk). A draw whose vertices the DMAs can't
 * read has them gathered into the frame (gather). Instances are drawn in batches when their strides
 * allow it (batch_plan), else one at a time.
 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "util/u_math.h"

#include "sgxv_private.h"

/* a 16-bit index's bytes */
#define INDEX16_BYTES 2u
/* the vertices of a list drawn at once: whole triangles and lines, within the VDM's 16-bit count */
#define LIST_MAX (SGXWS_MAX_INDICES / 6u * 6u)
/* the vertices gathered at once (their memory is the frame's) */
#define GATHER_MAX (12288u)
/* the most vertices of a primitive */
#define PRIM_VERTICES_MAX 3u
/* the vertices a batch's index may name: its field of the index (struct batch) */
#define BATCH_VERTEX_BITS_MIN 1u
#define BATCH_VERTICES_MAX    (SGXV_BATCH_INDICES / 2u)
/* the most a stride may be (the MUL16 of index by stride is 16 x 16 bits), and its unit */
#define FETCH_STRIDE_MAX  0xffffu
#define FETCH_ALIGN_BYTES 4u
/* 1.0f: a vertex's w that its format leaves out */
#define ONE_F32 0x3f800000u

/* a draw on its way: its parameters, and the lists made of it */
struct replay {
   struct sgxv_queue *q;
   struct sgxv_device *dev;
   const struct sgxv_cmd_draw *dr;
   const struct sgxv_pipeline *p;
   struct sgxws_state st;
   struct sgxv_draw_params pr;
   uint32_t instance, instances; /* those a list is drawn for */
   uint32_t per_prim;            /* the vertices of a primitive */
   uint32_t prim;                /* SGXWS_* */
   bool dma;                     /* the vertex DMAs can read every attribute */
   uint32_t *list;               /* the vertices of the primitives walked, up to list_max */
   uint32_t n_list, list_max;
   uint16_t *idx;
   uint32_t *verts;
   VkResult r;
};

/* ---- what the draw reads ---- */

/* whether the vertex DMAs can read the draw's attributes where they are */
static bool
dma_reads(const struct sgxv_cmd_draw *dr)
{
   const struct sgxv_pipeline *p = dr->p;

   if (sgxv_pipeline_streams(p) > dr->fetches_max || p->flat_slots || p->flat_vertex_id)
      return false;
   for (unsigned k = 0; k < p->n_attrs; k++) {
      const struct sgxv_vertex_attr *a = &p->attrs[k];
      const struct sgxv_draw_vb *vb = &dr->vb[a->binding];

      if (!vb->map || (vb->va + a->offset) % FETCH_ALIGN_BYTES || vb->stride % FETCH_ALIGN_BYTES ||
          vb->stride > FETCH_STRIDE_MAX)
         return false;
   }
   return true;
}

bool
sgxv_draw_cpu_reads(const struct sgxv_cmd_draw *dr)
{
   return dr->indirect || dr->params.indexed || !dma_reads(dr);
}

/* the vertices (instances) from 0 on that every attribute's buffer has whole, for a DMA to read; all of
 * them where the application didn't ask for a check (robustBufferAccess) */
static uint64_t
steps_in_buffers(const struct replay *rp, bool per_instance)
{
   uint64_t n = UINT64_MAX;

   if (!rp->dev->vk.enabled_features.robustBufferAccess)
      return n;
   for (unsigned k = 0; k < rp->p->n_attrs; k++) {
      const struct sgxv_vertex_attr *a = &rp->p->attrs[k];
      const struct sgxv_draw_vb *vb = &rp->dr->vb[a->binding];
      const uint64_t end = (uint64_t)a->offset + a->bytes;

      if (a->per_instance != per_instance)
         continue;
      if (end > vb->bytes)
         return 0;
      if (vb->stride)
         n = MIN2(n, (vb->bytes - end) / vb->stride + 1);
   }
   return n;
}

/* index i of the index buffer (0 past its end), and whether it is the restart's */
static uint32_t
read_index(const struct sgxv_draw_ib *ib, uint64_t i, bool *restart)
{
   const uint32_t size = ib->type == VK_INDEX_TYPE_UINT32  ? sizeof(uint32_t)
                         : ib->type == VK_INDEX_TYPE_UINT8 ? sizeof(uint8_t)
                                                           : sizeof(uint16_t);
   uint32_t v = 0;

   if ((i + 1) * size > ib->bytes) {
      *restart = false;
      return 0;
   }
   memcpy(&v, ib->map + i * size, size); /* (little-endian, as the GPU's) */
   *restart = v == BITFIELD_MASK(size * 8u);
   return v;
}

/* ---- the lists' draws ---- */

static void
submit(struct replay *rp, const struct sgxws_draw *in)
{
   struct sgxws_draw d = *in;

   if (rp->r != VK_SUCCESS)
      return;
   d.prim = rp->prim;
   d.vs = rp->dr->vs;
   d.fs = rp->dr->fs;
   d.state = &rp->st;
   d.tex = rp->dr->fs->n_sample544 ? rp->dr->tex : NULL;
   d.fs_xsa = rp->dr->xsa;
   const int e = sgxws_draw(rp->q->ctx, &d);

   /* a draw the winsys refuses before placing anything (its window, its set sizes, its size past
    * the rings: the winsys has said why) is left out and the rest drawn; anything else loses the
    * device */
   if (e == -E2BIG || e == -EINVAL)
      mesa_logw_once("sgxv: a draw the winsys refuses is left out (the others are drawn)");
   else if (e)
      rp->r = VK_ERROR_DEVICE_LOST;
}

/*
 * A draw of several instances is drawn in batches of instances, each a list of the draw's own 16-bit
 * indices, the vertex's number and the instance's in a batch each a field of its own: the
 * vertex DMAs AND the index with the field of theirs, then multiply it by their stride (the
 * SGX544's vertex PDS has the AND and the MUL16, no shift is known), so the field's shift
 * must divide the stride. Two forms: the instance in the low bits (every
 * per-instance attribute as it is; a per-vertex one's stride a multiple of the vertex
 * field's 2^m; gl_VertexIndex from a table of j >> m) or the vertex in the low bits (the other
 * way round). The vertex field has k bits, the vertices' count's, at least 1; the instance field
 * the other 16 - k. A batch never makes the index 0xffff (a primitive restart's).
 */
struct batch {
   unsigned vshift, ishift;
   uint32_t vmask, imask;
   uint32_t per; /* the instances of one */
};

static bool
divides(uint32_t stride, unsigned shift)
{
   return !(stride & BITFIELD_MASK(shift));
}

/* the batches of a list of n indices over the vertices [base, base + verts); false when there is no
 * form for them */
static bool
batch_plan(const struct replay *rp, uint32_t n, uint32_t base, uint32_t verts, struct batch *b)
{
   const struct sgxv_pipeline *p = rp->p;

   if (!verts || verts > BATCH_VERTICES_MAX)
      return false;
   const unsigned k = MAX2(BATCH_VERTEX_BITS_MIN, util_logbase2_ceil(verts));
   const unsigned m = SGXV_BATCH_INDEX_BITS - k;
   /* (the shifted tables of the vertices' and the instances' numbers start at 0) */
   const bool all = rp->instances <= BITFIELD_MASK(m) && rp->instances <= SGXWS_MAX_INDICES / n;
   bool low_instance = p->vertex_id_reg < 0 || !base;
   bool low_vertex = p->instance_id_reg < 0 || (all && !rp->pr.first_instance);

   for (unsigned a = 0; a < p->n_attrs; a++) {
      const uint32_t stride = rp->dr->vb[p->attrs[a].binding].stride;

      if (p->attrs[a].per_instance)
         low_vertex &= divides(stride, k);
      else
         low_instance &= divides(stride, m);
   }
   if (low_instance)
      *b = (struct batch){.vshift = m, .ishift = 0};
   else if (low_vertex)
      *b = (struct batch){.vshift = 0, .ishift = k};
   else
      return false;
   b->vmask = BITFIELD_MASK(k) << b->vshift;
   b->imask = BITFIELD_MASK(m) << b->ishift;
   /* (not the last instance number of the field: no index 0xffff) */
   b->per = MIN2(BITFIELD_MASK(m), SGXWS_MAX_INDICES / n);
   return b->per > 1;
}

/* the DMAs of a draw whose index 0 is vertex base and its first instance the draw's inst-th; b: a
 * batch's, or NULL. Their count, 0 when one can't be made */
static unsigned
fetches(const struct replay *rp, uint32_t base, uint32_t inst, const struct batch *b,
        struct sgxws_fetch f[SGXV_FETCHES_MAX])
{
   const struct sgxv_pipeline *p = rp->p;
   const uint32_t instance = rp->pr.first_instance + inst;
   unsigned n = 0;

   for (unsigned k = 0; k < p->n_attrs; k++) {
      const struct sgxv_vertex_attr *a = &p->attrs[k];
      const struct sgxv_draw_vb *vb = &rp->dr->vb[a->binding];
      const uint32_t from = a->per_instance ? instance : base;

      /* (a field's index, its bits where they are: the stride over their shift) */
      f[n++] = (struct sgxws_fetch){
         .va = vb->va + a->offset + from * vb->stride,
         .stride = a->per_instance ? (b ? vb->stride >> b->ishift : 0)
                                   : vb->stride >> (b ? b->vshift : 0),
         .dwords = a->dwords,
         .reg = a->reg,
         .defaults = a->defaults,
         .idx_op = b ? SGXWS_IDX_AND : SGXWS_IDX,
         .idx_arg = !b ? 0 : (uint16_t)(a->per_instance ? b->imask : b->vmask),
      };
   }
   /* gl_VertexIndex and gl_InstanceIndex: the device's table of numbers, from the first one on (a
    * field that is shifted: the table of j >> its shift, from 0) */
   const struct {
      int reg;
      uint32_t from, mask;
      unsigned shift;
      bool steps;
   } ids[] = {
      {p->vertex_id_reg, base, b ? b->vmask : 0, b ? b->vshift : 0, true},
      {p->instance_id_reg, instance, b ? b->imask : 0, b ? b->ishift : 0, b != NULL},
   };

   for (unsigned k = 0; k < ARRAY_SIZE(ids); k++) {
      uint32_t va = rp->dev->vertex_id.va + ids[k].from * (uint32_t)sizeof(uint32_t);

      if (ids[k].reg < 0)
         continue;
      if (ids[k].shift && !(va = sgxv_vertex_id_shifted(rp->dev, ids[k].shift)))
         return 0;
      f[n++] = (struct sgxws_fetch){
         .va = va,
         .stride = ids[k].steps ? sizeof(uint32_t) : 0,
         .dwords = 1,
         .reg = (uint8_t)ids[k].reg,
         .idx_op = b ? SGXWS_IDX_AND : SGXWS_IDX,
         .idx_arg = (uint16_t)ids[k].mask,
      };
   }
   /* the vertex program's fetched values: the same slots for every vertex */
   const unsigned value_dwords = SGXV_FETCHED_SLOTS(p->n_fetched) * SGXV_VEC4_COMPS;

   for (unsigned at = 0; p->values_reg >= 0 && at < value_dwords; at += SGXV_FETCHED_DMA_DWORDS)
      f[n++] = (struct sgxws_fetch){
         .va = rp->dr->values_va + at * (uint32_t)sizeof(uint32_t),
         .stride = 0,
         .dwords = MIN2(SGXV_FETCHED_DMA_DWORDS, value_dwords - at),
         .reg = (uint8_t)(p->values_reg + at),
         .idx_op = b ? SGXWS_IDX_AND : SGXWS_IDX,
         .idx_arg = b ? (uint16_t)b->vmask : 0,
      };
   return n;
}

/* the list's n vertices gathered, one after another, for each instance: each attribute's bytes as the
 * buffer has them, 0 past its end */
static void
gather(struct replay *rp, const uint32_t *list, uint32_t n)
{
   const struct sgxv_pipeline *p = rp->p;
   const uint32_t dwords = rp->dr->vs->attr_dwords;

   if (!rp->verts && !(rp->verts = malloc((size_t)GATHER_MAX * dwords * sizeof(uint32_t)))) {
      rp->r = VK_ERROR_OUT_OF_HOST_MEMORY;
      return;
   }
   for (uint32_t i = 0; i < rp->instances; i++) {
      const uint32_t instance = rp->pr.first_instance + rp->instance + i;

      memset(rp->verts, 0, (size_t)n * dwords * sizeof(uint32_t));
      for (unsigned k = 0; k < p->n_attrs; k++) {
         const struct sgxv_vertex_attr *a = &p->attrs[k];
         const struct sgxv_draw_vb *vb = &rp->dr->vb[a->binding];
         const bool flat = p->flat_slots >> (a->reg / SGXV_VEC4_COMPS) & 1;
         const unsigned past = a->defaults ? a->dwords % SGXV_VEC4_COMPS : 0;

         for (uint32_t v = 0; v < n; v++) {
            /* (a flat input is its primitive's first vertex's) */
            const uint32_t from = a->per_instance ? instance : list[flat ? v - v % rp->per_prim : v];
            const uint64_t at = a->offset + (uint64_t)from * vb->stride;
            uint32_t *out = rp->verts + (size_t)v * dwords + a->reg;

            if (vb->map && at + a->bytes <= vb->bytes)
               memcpy(out, vb->map + at, a->bytes);
            if (past)
               out[ALIGN_POT(a->dwords, SGXV_VEC4_COMPS) - 1] = ONE_F32;
         }
      }
      for (uint32_t v = 0; v < n; v++) {
         uint32_t *out = rp->verts + (size_t)v * dwords;

         if (p->vertex_id_reg >= 0)
            out[p->vertex_id_reg] = list[p->flat_vertex_id ? v - v % rp->per_prim : v];
         if (p->instance_id_reg >= 0)
            out[p->instance_id_reg] = instance;
         if (p->values_reg >= 0)
            memcpy(out + p->values_reg, rp->dr->values,
                   SGXV_FETCHED_SLOTS(p->n_fetched) * SGXV_VEC4_COMPS * sizeof(uint32_t));
      }
      submit(rp, &(struct sgxws_draw){.count = n, .verts = rp->verts});
   }
}

/* the list walked so far, drawn for the replay's instances */
static void
flush_list(struct replay *rp)
{
   const uint32_t n = rp->n_list - rp->n_list % rp->per_prim;
   struct sgxws_fetch f[SGXV_FETCHES_MAX];
   uint32_t lo = UINT32_MAX, hi = 0;
   bool in_order = true;
   struct batch b;

   rp->n_list = 0;
   if (!n)
      return;
   for (uint32_t i = 0; i < n; i++) {
      lo = MIN2(lo, rp->list[i]);
      hi = MAX2(hi, rp->list[i]);
      in_order &= rp->list[i] == rp->list[0] + i;
   }
   const bool ids = (rp->p->vertex_id_reg < 0 || hi < SGXV_VERTEX_ID_ENTRIES) &&
                    (rp->p->instance_id_reg < 0 ||
                     (uint64_t)rp->pr.first_instance + rp->instance + rp->instances <=
                        SGXV_VERTEX_ID_ENTRIES);

   if (!rp->dma || !ids || hi >= steps_in_buffers(rp, false) ||
       (uint64_t)rp->pr.first_instance + rp->instance + rp->instances > steps_in_buffers(rp, true) || hi - lo >= SGXWS_MAX_INDICES ||
       (!rp->idx && !(rp->idx = malloc(LIST_MAX * sizeof(*rp->idx))))) {
      for (uint32_t at = 0; at < n; at += GATHER_MAX)
         gather(rp, rp->list + at, MIN2(GATHER_MAX, n - at));
      return;
   }
   const uint32_t verts = hi - lo + 1;

   if (rp->instances > 1 && batch_plan(rp, n, lo, verts, &b)) {
      uint32_t made = 0; /* the instances idx has the indices of: every batch's are the same */

      for (uint32_t done = 0; done < rp->instances; done += b.per) {
         const uint32_t k = MIN2(b.per, rp->instances - done);
         const unsigned nf = fetches(rp, lo, rp->instance + done, &b, f);

         for (; made < k; made++)
            for (uint32_t i = 0; i < n; i++)
               rp->idx[made * n + i] =
                  (uint16_t)(made << b.ishift | (rp->list[i] - lo) << b.vshift);
         /* (the vertices the indices reach: up to the largest) */
         submit(rp, &(struct sgxws_draw){
                       .count = ((k - 1) << b.ishift | (verts - 1) << b.vshift) + 1,
                       .indices = rp->idx, .n_indices = k * n, .fetch = f, .n_fetch = nf});
      }
      return;
   }
   for (uint32_t i = 0; !in_order && i < n; i++)
      rp->idx[i] = (uint16_t)(rp->list[i] - lo);
   for (uint32_t i = 0; i < rp->instances; i++) {
      const unsigned nf = fetches(rp, lo, rp->instance + i, NULL, f);

      submit(rp, &(struct sgxws_draw){.count = verts, .indices = in_order ? NULL : rp->idx,
                                      .n_indices = in_order ? 0 : n, .fetch = f, .n_fetch = nf});
   }
}

static void
put_prim(struct replay *rp, const uint32_t v[PRIM_VERTICES_MAX])
{
   if (rp->n_list + rp->per_prim > rp->list_max)
      flush_list(rp);
   for (uint32_t k = 0; k < rp->per_prim; k++)
      rp->list[rp->n_list++] = v[k];
}

/* the draw's primitives in order, each its provoking vertex first (Vulkan's strips and fans), the
 * lists drawn as they fill */
static void
walk(struct replay *rp)
{
   const struct sgxv_draw_params *pr = &rp->pr;
   const VkPrimitiveTopology t = rp->dr->topology;
   uint32_t first = 0;  /* a fan's first vertex */
   uint32_t a = 0, b = 0; /* the two vertices before */
   uint32_t k = 0;      /* the vertices since the last restart */

   for (uint32_t i = 0; i < pr->count; i++) {
      uint32_t v = pr->first + i;

      if (pr->indexed) {
         bool restart;

         v = read_index(&rp->dr->ib, (uint64_t)pr->first + i, &restart);
         if (restart && rp->dr->restart) {
            k = 0;
            continue;
         }
         v += (uint32_t)pr->vertex_offset;
      }
      switch (t) {
      case VK_PRIMITIVE_TOPOLOGY_POINT_LIST:
         put_prim(rp, (const uint32_t[]){v, 0, 0});
         break;
      case VK_PRIMITIVE_TOPOLOGY_LINE_LIST:
         if (k % 2)
            put_prim(rp, (const uint32_t[]){b, v, 0});
         break;
      case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP:
         if (k)
            put_prim(rp, (const uint32_t[]){b, v, 0});
         break;
      case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST:
         if (k % 3 == 2)
            put_prim(rp, (const uint32_t[]){a, b, v});
         break;
      case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP:
         /* (an odd triangle: a, v, b, which keeps the strip's winding) */
         if (k >= 2)
            put_prim(rp, k % 2 ? (const uint32_t[]){a, v, b} : (const uint32_t[]){a, b, v});
         break;
      case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN:
         if (!k)
            first = v;
         else if (k >= 2)
            put_prim(rp, (const uint32_t[]){b, v, first});
         break;
      default:
         break;
      }
      a = b;
      b = v;
      k++;
   }
   flush_list(rp);
}

/* the most vertices the draw's lists have */
static uint64_t
walked_vertices(const struct replay *rp)
{
   const uint64_t n = rp->pr.count;

   switch (rp->dr->topology) {
   case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP:
      return n * 2;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP:
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN:
      return n * 3;
   default:
      return n;
   }
}

/* a list of one instance the VDM draws from the buffers as they are; false when it isn't one */
static bool
draw_direct(struct replay *rp)
{
   const struct sgxv_draw_params *pr = &rp->pr;
   const struct sgxv_draw_ib *ib = &rp->dr->ib;
   const bool list = rp->dr->topology == VK_PRIMITIVE_TOPOLOGY_POINT_LIST ||
                     rp->dr->topology == VK_PRIMITIVE_TOPOLOGY_LINE_LIST ||
                     rp->dr->topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
   const uint32_t n = pr->count - pr->count % rp->per_prim;
   const int64_t base = pr->indexed ? pr->vertex_offset : (int64_t)pr->first;
   struct sgxws_fetch f[SGXV_FETCHES_MAX];
   struct sgxws_draw d = {.count = n, .fetch = f};

   if (!list || !rp->dma || pr->instances != 1 || n > SGXWS_MAX_INDICES || base < 0 ||
       (rp->p->vertex_id_reg >= 0 &&
        base + (pr->indexed ? SGXWS_MAX_INDICES + 1 : n) > SGXV_VERTEX_ID_ENTRIES) ||
       (rp->p->instance_id_reg >= 0 && pr->first_instance >= SGXV_VERTEX_ID_ENTRIES))
      return false;
   const uint64_t steps = steps_in_buffers(rp, false);

   if (pr->first_instance >= steps_in_buffers(rp, true) || (!pr->indexed && (uint64_t)base + n > steps))
      return false;
   if (pr->indexed) {
      const uint64_t at = (uint64_t)pr->first * INDEX16_BYTES;

      if (rp->dr->restart || ib->type != VK_INDEX_TYPE_UINT16 || ib->va % INDEX16_BYTES ||
          at + (uint64_t)n * INDEX16_BYTES > ib->bytes)
         return false;
      for (uint32_t i = 0; steps != UINT64_MAX && i < n; i++) {
         bool restart;

         if ((uint64_t)base + read_index(ib, (uint64_t)pr->first + i, &restart) >= steps)
            return false;
      }
      d.idx_va = ib->va + (uint32_t)at;
      d.n_indices = n;
   }
   if (n) {
      d.n_fetch = fetches(rp, (uint32_t)base, 0, NULL, f);
      submit(rp, &d);
   }
   return true;
}

static void
draw_one(struct replay *rp)
{
   const struct sgxv_draw_params *pr = &rp->pr;

   if (!pr->count || !pr->instances || draw_direct(rp))
      return;
   if (!rp->list) {
      rp->list_max = MIN2(walked_vertices(rp), LIST_MAX);
      rp->list_max = MAX2(rp->list_max, PRIM_VERTICES_MAX);
      rp->list = malloc(rp->list_max * sizeof(*rp->list));
      if (!rp->list) {
         rp->r = VK_ERROR_OUT_OF_HOST_MEMORY;
         return;
      }
   }
   /* the instances follow each other: together when one list has them all, else a walk each */
   const bool once = walked_vertices(rp) <= rp->list_max;

   rp->instances = once ? pr->instances : 1;
   for (rp->instance = 0; rp->instance < pr->instances && rp->r == VK_SUCCESS;
        rp->instance += rp->instances)
      walk(rp);
}

VkResult
sgxv_draw_replay(struct sgxv_queue *q, const struct sgxv_cmd_draw *dr, uint32_t fb_w, uint32_t fb_h,
                 uint32_t vis)
{
   struct replay rp = {
      .q = q,
      .dev = container_of(q->vk.base.device, struct sgxv_device, vk),
      .dr = dr,
      .p = dr->p,
      .st = dr->state,
      .r = VK_SUCCESS,
   };

   rp.st.clip.x1 = MIN2(rp.st.clip.x1, fb_w);
   rp.st.clip.y1 = MIN2(rp.st.clip.y1, fb_h);
   if (rp.st.clip.x0 >= rp.st.clip.x1 || rp.st.clip.y0 >= rp.st.clip.y1)
      return VK_SUCCESS;
   rp.st.vis = (uint16_t)vis;
   switch (dr->topology) {
   case VK_PRIMITIVE_TOPOLOGY_POINT_LIST:
      rp.prim = SGXWS_POINTS;
      rp.per_prim = 1;
      break;
   case VK_PRIMITIVE_TOPOLOGY_LINE_LIST:
   case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP:
      rp.prim = SGXWS_LINES;
      rp.per_prim = 2;
      break;
   default:
      rp.prim = SGXWS_TRIANGLES;
      rp.per_prim = 3;
      break;
   }
   rp.dma = dma_reads(dr);
   if (!dr->indirect) {
      rp.pr = dr->params;
      draw_one(&rp);
   }
   for (uint32_t k = 0; dr->indirect && k < dr->indirect_draws && rp.r == VK_SUCCESS; k++) {
      const uint8_t *at = dr->indirect + (size_t)k * dr->indirect_stride;

      if (dr->params.indexed) {
         VkDrawIndexedIndirectCommand c;

         memcpy(&c, at, sizeof(c));
         rp.pr = (struct sgxv_draw_params){.indexed = true, .count = c.indexCount,
                                           .instances = c.instanceCount, .first = c.firstIndex,
                                           .vertex_offset = c.vertexOffset,
                                           .first_instance = c.firstInstance};
      } else {
         VkDrawIndirectCommand c;

         memcpy(&c, at, sizeof(c));
         rp.pr = (struct sgxv_draw_params){.count = c.vertexCount, .instances = c.instanceCount,
                                           .first = c.firstVertex, .first_instance = c.firstInstance};
      }
      free(rp.list); /* (its size is a draw's) */
      rp.list = NULL;
      draw_one(&rp);
   }
   free(rp.list);
   free(rp.idx);
   free(rp.verts);
   return rp.r;
}
