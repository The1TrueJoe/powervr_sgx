/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/* The SGX544's primitives the hardware doesn't have as lists, drawn as lists
 * on the CPU (sgx_expanded_count/sgx_expanded_vertex, as sgx_draw.c's own
 * for the other cores but without the adjacency forms, which need a
 * geometry shader the SGX544 doesn't offer; sgx_draw544.c's
 * sgx_prim_expand: a strip or fan as one triangle list's indices), and the
 * split of a draw longer than the hardware's index limit into pieces
 * (sgx_prim_split, sgx_prim_piece_fit). */

#include <stdlib.h>

#include "sgx_prim.h"

#include "pipe/p_defines.h"
#include "util/u_prim.h"

/* expanded-list indices one primitive instance takes */
#define SGX_PRIM_POINT_INDICES    1u
#define SGX_PRIM_LINE_INDICES     2u
#define SGX_PRIM_TRIANGLE_INDICES 3u
#define SGX_PRIM_QUAD_INDICES     6u

/* a quad's vertices, and how far apart a quad strip's quads start */
#define SGX_PRIM_QUAD_VERTICES    4u
#define SGX_PRIM_QUAD_STRIP_STEP  2u

/* the most vertices 16-bit indices can name in a piece (0xffff values) */
#define SGX_PRIM_FIT_MAX_VERTICES 0xffffu

/* sgx_prim_piece_fit's compaction hash: slots at least twice the vertices,
 * and a slot holds the local index + bias (0 is empty) */
#define SGX_PRIM_FIT_HASH_MIN_SLOTS     4u
#define SGX_PRIM_FIT_HASH_SLOTS_FACTOR  2u
#define SGX_PRIM_FIT_HASH_MUL           2654435761u
#define SGX_PRIM_FIT_SLOT_EMPTY         0u
#define SGX_PRIM_FIT_SLOT_BIAS          1u

/* expanded-list indices one primitive instance takes, 0 for a mode that is
 * not drawn as lists here */
static unsigned
prim_list_indices(enum mesa_prim mode)
{
   switch (mode) {
   case MESA_PRIM_POINTS:
      return SGX_PRIM_POINT_INDICES;
   case MESA_PRIM_LINES:
   case MESA_PRIM_LINE_STRIP:
   case MESA_PRIM_LINE_LOOP:
      return SGX_PRIM_LINE_INDICES;
   case MESA_PRIM_TRIANGLES:
   case MESA_PRIM_TRIANGLE_STRIP:
   case MESA_PRIM_TRIANGLE_FAN:
   case MESA_PRIM_POLYGON:
      return SGX_PRIM_TRIANGLE_INDICES;
   case MESA_PRIM_QUADS:
   case MESA_PRIM_QUAD_STRIP:
      return SGX_PRIM_QUAD_INDICES;
   default:
      return 0;
   }
}

/* primitive instances a trimmed draw has */
static unsigned
prim_instances(enum mesa_prim mode, unsigned count)
{
   switch (mode) {
   case MESA_PRIM_POINTS:
      return count;
   case MESA_PRIM_LINES:
      return count / SGX_PRIM_LINE_INDICES;
   case MESA_PRIM_LINE_STRIP:
      return count - 1u;
   case MESA_PRIM_LINE_LOOP:
      return count;
   case MESA_PRIM_TRIANGLES:
      return count / SGX_PRIM_TRIANGLE_INDICES;
   case MESA_PRIM_TRIANGLE_STRIP:
   case MESA_PRIM_TRIANGLE_FAN:
   case MESA_PRIM_POLYGON:
      return count - 2u;
   case MESA_PRIM_QUADS:
      return count / 4u;
   case MESA_PRIM_QUAD_STRIP:
      return count / 2u - 1u;
   default:
      return 0;
   }
}

/* how many vertices the list has (the count already trimmed to whole
 * primitives) */
unsigned
sgx_expanded_count(enum mesa_prim mode, unsigned count)
{
   switch (mode) {
   case MESA_PRIM_TRIANGLE_FAN:
   case MESA_PRIM_POLYGON:
      return (count - 2) * 3;
   case MESA_PRIM_TRIANGLE_STRIP:
      return (count - 2) * 3;
   case MESA_PRIM_LINE_STRIP:
      return 2 * (count - 1);
   case MESA_PRIM_LINE_LOOP:
      return 2 * count;
   case MESA_PRIM_QUADS:
      return count / 4 * 6;
   case MESA_PRIM_QUAD_STRIP:
      return (count / 2 - 1) * 6;
   default:
      return count;
   }
}

/* the list's i-th vertex, as an offset into the draw */
unsigned
sgx_expanded_vertex(enum mesa_prim mode, unsigned i, unsigned out_count)
{
   switch (mode) {
   case MESA_PRIM_TRIANGLE_FAN:
   case MESA_PRIM_POLYGON:
      return i % 3 == 0 ? 0 : i / 3 + i % 3;
   /* a quad's two triangles keep its winding and both end on its last
    * vertex, GL's provoking vertex for quads: 0 1 3, 1 2 3 */
   case MESA_PRIM_QUADS: {
      static const uint8_t quad[6] = {0, 1, 3, 1, 2, 3};
      return i / 6 * 4 + quad[i % 6];
   }
   /* a strip's quad is 2q, 2q+1, 2q+3, 2q+2 around, its last vertex 2q+3:
    * 0 1 3, 2 0 3 */
   case MESA_PRIM_QUAD_STRIP: {
      static const uint8_t quad[6] = {0, 1, 3, 2, 0, 3};
      return i / 6 * 2 + quad[i % 6];
   }
   /* a strip's triangle t is t, t+1, t+2, its odd ones t+1, t, t+2 (GL's
    * order, so every triangle keeps the strip's winding) */
   case MESA_PRIM_TRIANGLE_STRIP: {
      static const uint8_t odd[3] = {1, 0, 2};
      return i / 3 + (i / 3 & 1 ? odd[i % 3] : i % 3);
   }
   case MESA_PRIM_LINE_STRIP:
      return (i + 1) / 2;
   case MESA_PRIM_LINE_LOOP:
      return i == out_count - 1 ? 0 : (i + 1) / 2;
   default:
      return i;
   }
}

/* A triangle strip's or fan's draw as one triangle list's indices: the n
 * indices, each a vertex of the draw's own count, 0 when the draw has
 * fewer than three vertices (u_trim_pipe_prim's minimum). */
unsigned
sgx_prim_expand(enum mesa_prim mode, unsigned count, uint32_t *out)
{
   unsigned n;

   if (!u_trim_pipe_prim(mode, &count))
      return 0;
   n = sgx_expanded_count(mode, count);
   for (unsigned i = 0; i < n; i++)
      out[i] = sgx_expanded_vertex(mode, i, n);
   return n;
}

unsigned
sgx_prim_split(enum mesa_prim mode, unsigned count, unsigned max_indices,
               struct sgx_prim_split_piece *out, unsigned max_pieces)
{
   unsigned per_prim = prim_list_indices(mode), prims, per_piece;
   uint64_t total;

   if (!per_prim || !max_indices || !u_trim_pipe_prim(mode, &count))
      return 0;
   prims = prim_instances(mode, count);
   if (!prims || per_prim > max_indices || (uint64_t)prims * per_prim > UINT32_MAX)
      return 0;
   per_piece = max_indices / per_prim;
   total = ((uint64_t)prims + per_piece - 1u) / per_piece;
   if (total > UINT32_MAX)
      return 0;
   for (unsigned p = 0; p < (unsigned)total; p++) {
      unsigned first = p * per_piece;
      unsigned n = prims - first < per_piece ? prims - first : per_piece;

      if (out && p < max_pieces) {
         out[p].list_first = first * per_prim;
         out[p].list_count = n * per_prim;
         out[p].prim_first = first;
         out[p].prim_count = n;
      }
   }
   return (unsigned)total;
}

struct sgx_prim_piece_verts
sgx_prim_piece_fit(const uint32_t *src, unsigned count, unsigned max_indices,
                   uint16_t *indices, uint32_t *unique)
{
   struct sgx_prim_piece_verts out = {0};
   uint32_t lo = UINT32_MAX, hi = 0;
   uint64_t span;

   if (!count || count > max_indices || count > SGX_PRIM_FIT_MAX_VERTICES)
      return out;
   for (unsigned i = 0; i < count; i++) {
      if (src[i] < lo)
         lo = src[i];
      if (src[i] > hi)
         hi = src[i];
   }
   span = (uint64_t)hi - lo + 1u;
   if (span <= max_indices) {
      out.first = lo;
      out.n_verts = (unsigned)span;
      out.compact = false;
      for (unsigned i = 0; i < count; i++)
         indices[i] = (uint16_t)(src[i] - lo);
      return out;
   }

   unsigned cap = SGX_PRIM_FIT_HASH_MIN_SLOTS;

   while ((uint64_t)cap < (uint64_t)count * SGX_PRIM_FIT_HASH_SLOTS_FACTOR)
      cap *= 2u;
   uint32_t *keys = malloc((size_t)cap * sizeof(*keys));
   uint32_t *slots = calloc((size_t)cap, sizeof(*slots));
   unsigned n_unique = 0;

   if (!keys || !slots) {
      free(keys);
      free(slots);
      return out;
   }
   for (unsigned i = 0; i < count; i++) {
      uint32_t key = src[i];
      unsigned slot = (key * SGX_PRIM_FIT_HASH_MUL) & (cap - 1u);

      for (;;) {
         if (slots[slot] == SGX_PRIM_FIT_SLOT_EMPTY) {
            keys[slot] = key;
            slots[slot] = n_unique + SGX_PRIM_FIT_SLOT_BIAS;
            unique[n_unique] = key;
            indices[i] = (uint16_t)n_unique;
            n_unique++;
            break;
         }
         if (keys[slot] == key) {
            indices[i] = (uint16_t)(slots[slot] - SGX_PRIM_FIT_SLOT_BIAS);
            break;
         }
         slot = (slot + 1u) & (cap - 1u);
      }
   }
   free(keys);
   free(slots);
   out.first = 0;
   out.n_verts = n_unique;
   out.compact = true;
   return out;
}
/* the outline of the n vertices around, v[0] to v[n - 1], as n lines */
static unsigned
prim_outline(const uint32_t *v, unsigned n, uint32_t *out, unsigned at)
{
   for (unsigned k = 0; k < n; k++) {
      if (out) {
         out[at] = v[k];
         out[at + 1] = v[(k + 1) % n];
      }
      at += SGX_PRIM_LINE_INDICES;
   }
   return at;
}

unsigned
sgx_prim_edges(enum mesa_prim mode, unsigned count, uint32_t *out)
{
   unsigned n = 0;

   if (u_reduced_prim(mode) != MESA_PRIM_TRIANGLES || !prim_list_indices(mode) ||
       !u_trim_pipe_prim(mode, &count))
      return 0;
   const unsigned n_prims = prim_instances(mode, count);

   switch (mode) {
   case MESA_PRIM_POLYGON:
      /* one outline through every vertex */
      for (unsigned k = 0; k < count; k++) {
         if (out) {
            out[n] = k;
            out[n + 1] = (k + 1) % count;
         }
         n += SGX_PRIM_LINE_INDICES;
      }
      return n;
   case MESA_PRIM_QUADS:
   case MESA_PRIM_QUAD_STRIP:
      for (unsigned p = 0; p < n_prims; p++) {
         const bool strip = mode == MESA_PRIM_QUAD_STRIP;
         const uint32_t f = p * (strip ? SGX_PRIM_QUAD_STRIP_STEP : SGX_PRIM_QUAD_VERTICES);
         /* a strip's quad is 2q, 2q+1, 2q+3, 2q+2 around */
         const uint32_t v[SGX_PRIM_QUAD_VERTICES] = {f, f + 1, strip ? f + 3 : f + 2,
                                                     strip ? f + 2 : f + 3};

         n = prim_outline(v, SGX_PRIM_QUAD_VERTICES, out, n);
      }
      return n;
   default:
      for (unsigned p = 0; p < n_prims; p++) {
         uint32_t v[SGX_PRIM_TRIANGLE_INDICES];

         for (unsigned k = 0; k < SGX_PRIM_TRIANGLE_INDICES; k++)
            v[k] = sgx_expanded_vertex(mode, p * SGX_PRIM_TRIANGLE_INDICES + k,
                                       n_prims * SGX_PRIM_TRIANGLE_INDICES);
         n = prim_outline(v, SGX_PRIM_TRIANGLE_INDICES, out, n);
      }
      return n;
   }
}

static int
offset544_val(float v)
{
   /* (written so that a NaN takes the minimum: its conversion is undefined) */
   if (!(v > SGX544_OFFSET_VAL_MIN))
      return SGX544_OFFSET_VAL_MIN;
   return v < SGX544_OFFSET_VAL_MAX ? (int)v : SGX544_OFFSET_VAL_MAX;
}

bool
sgx544_polygon_offset(const struct pipe_rasterizer_state *rs, bool polygon, unsigned fill,
                      int *factor, int *units)
{
   const bool on = polygon && (fill == PIPE_POLYGON_MODE_LINE    ? rs->offset_line
                               : fill == PIPE_POLYGON_MODE_POINT ? rs->offset_point
                                                                 : rs->offset_tri);

   *factor = on ? offset544_val(rs->offset_scale) : 0;
   *units = on ? offset544_val(rs->offset_units) : 0;
   return *factor || *units;
}
