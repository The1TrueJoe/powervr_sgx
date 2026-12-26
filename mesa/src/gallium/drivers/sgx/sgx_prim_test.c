/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_prim: the triangle lists sgx_draw544.c draws, and the split of a draw
 * past the hardware's index limit into pieces (sgx_prim_split,
 * sgx_prim_piece_fit). The SGX544 has triangle lists only, so a strip or fan
 * becomes one list's indices on the CPU (sgx_prim_expand): a strip's
 * triangles keep the strip's winding, its odd ones swapping their first two
 * vertices (t+1, t, t+2, sgx_draw.c's order), a fan's triangle t is 0, t+1,
 * t+2. Strips and fans of three, four and five vertices, and the degenerate
 * two-vertex ones. A long draw is split into pieces of whole primitives,
 * each tested for every primitive type around the index limit.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "pipe/p_defines.h"
#include "util/u_prim.h"

#include "sgx_prim.h"

static int failures;

/* a generated list, room for the largest draw the tests make */
#define LIST_MAX 16
static uint32_t list[LIST_MAX];

/* the lists the tests expect */
static const uint32_t strip3[] = {0, 1, 2};
static const uint32_t strip4[] = {0, 1, 2, 2, 1, 3};
static const uint32_t strip5[] = {0, 1, 2, 2, 1, 3, 2, 3, 4};
static const uint32_t fan3[] = {0, 1, 2};
static const uint32_t fan4[] = {0, 1, 2, 0, 2, 3};
static const uint32_t fan5[] = {0, 1, 2, 0, 2, 3, 0, 3, 4};

/* the index and vertex limit the SGX544 driver passes (SGXWS_MAX_INDICES) */
#define TEST_MAX_INDICES 0xffffu
/* a small limit, to make many pieces and change strip parity between them */
#define TEST_SMALL_MAX_INDICES 6u
/* counts around the limit */
#define TEST_COUNT_65535  65535u
#define TEST_COUNT_65536  65536u
#define TEST_COUNT_144000 144000u
#define TEST_COUNT_SMALL  100u
/* fit tests: a full 16-bit vertex set and a span one past the limit */
#define TEST_FIT_COUNT     65535u
#define TEST_FIT_STRIDE    2u
#define TEST_FIT_DUP_MOD   100u
#define TEST_FIT_SPAN      65535u
#define TEST_FIT_OFFSET    5u
#define TEST_FIT_REBASE    100000u

/* A mode's count vertices as a list, against the want list (n_want indices;
 * want is unused when there is no list). */
static void
check(const char *what, enum mesa_prim mode, unsigned count, const uint32_t *want,
       unsigned n_want)
{
   unsigned n = sgx_prim_expand(mode, count, list);

   if (n != n_want) {
      printf("FAIL %s: %u indices, want %u\n", what, n, n_want);
      failures++;
      return;
   }
   for (unsigned i = 0; i < n; i++) {
      if (list[i] != want[i]) {
         printf("FAIL %s: index %u is %u, want %u\n", what, i, list[i], want[i]);
         failures++;
         return;
      }
   }
   printf("ok   %s (%u indices)\n", what, n);
}

static const char *
mode_name(enum mesa_prim mode)
{
   switch (mode) {
   case MESA_PRIM_POINTS:
      return "points";
   case MESA_PRIM_LINES:
      return "lines";
   case MESA_PRIM_LINE_LOOP:
      return "line loop";
   case MESA_PRIM_LINE_STRIP:
      return "line strip";
   case MESA_PRIM_TRIANGLES:
      return "triangles";
   case MESA_PRIM_TRIANGLE_STRIP:
      return "triangle strip";
   case MESA_PRIM_TRIANGLE_FAN:
      return "triangle fan";
   case MESA_PRIM_QUADS:
      return "quads";
   case MESA_PRIM_QUAD_STRIP:
      return "quad strip";
   case MESA_PRIM_POLYGON:
      return "polygon";
   default:
      return "unknown";
   }
}

/* expanded-list indices one primitive instance takes */
static unsigned
ref_list_indices(enum mesa_prim mode)
{
   switch (mode) {
   case MESA_PRIM_POINTS:
      return 1u;
   case MESA_PRIM_LINES:
   case MESA_PRIM_LINE_STRIP:
   case MESA_PRIM_LINE_LOOP:
      return 2u;
   case MESA_PRIM_TRIANGLES:
   case MESA_PRIM_TRIANGLE_STRIP:
   case MESA_PRIM_TRIANGLE_FAN:
   case MESA_PRIM_POLYGON:
      return 3u;
   case MESA_PRIM_QUADS:
   case MESA_PRIM_QUAD_STRIP:
      return 6u;
   default:
      return 0;
   }
}

/* primitive instances a trimmed draw has */
static unsigned
ref_prim_count(enum mesa_prim mode, unsigned count)
{
   switch (mode) {
   case MESA_PRIM_POINTS:
      return count;
   case MESA_PRIM_LINES:
      return count / 2u;
   case MESA_PRIM_LINE_STRIP:
      return count - 1u;
   case MESA_PRIM_LINE_LOOP:
      return count;
   case MESA_PRIM_TRIANGLES:
      return count / 3u;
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

/* the list's i-th vertex, written out again from the primitive's own order
 * (strips swap odd triangles' first two vertices, fans and polygons use
 * vertex 0, quads are 0 1 3, 1 2 3 and quad strips 0 1 3, 2 0 3) */
static unsigned
ref_vertex(enum mesa_prim mode, unsigned i, unsigned total)
{
   switch (mode) {
   case MESA_PRIM_LINE_STRIP:
      return (i + 1u) / 2u;
   case MESA_PRIM_LINE_LOOP:
      return i == total - 1u ? 0u : (i + 1u) / 2u;
   case MESA_PRIM_TRIANGLE_STRIP: {
      static const uint8_t odd[3] = {1, 0, 2};
      unsigned t = i / 3u;

      return t + (t & 1u ? odd[i % 3u] : i % 3u);
   }
   case MESA_PRIM_TRIANGLE_FAN:
   case MESA_PRIM_POLYGON:
      return i % 3u == 0u ? 0u : i / 3u + i % 3u;
   case MESA_PRIM_QUADS: {
      static const uint8_t quad[6] = {0, 1, 3, 1, 2, 3};

      return i / 6u * 4u + quad[i % 6u];
   }
   case MESA_PRIM_QUAD_STRIP: {
      static const uint8_t quad[6] = {0, 1, 3, 2, 0, 3};

      return i / 6u * 2u + quad[i % 6u];
   }
   default:
      return i;
   }
}

/* A draw of count vertices split at max_indices: whole primitives in order,
 * each piece's expanded list a contiguous slice of the whole list and every
 * entry the primitive's own vertex (global indices, so strip winding parity
 * is right even when a piece starts on an odd triangle). */
static void
check_split(const char *what, enum mesa_prim mode, unsigned count, unsigned max_indices)
{
   unsigned trimmed = count;
   unsigned ip = ref_list_indices(mode);
   bool valid = u_trim_pipe_prim(mode, &trimmed);
   unsigned prims = valid ? ref_prim_count(mode, trimmed) : 0;
   unsigned total = valid ? sgx_expanded_count(mode, trimmed) : 0;
   unsigned n = sgx_prim_split(mode, count, max_indices, NULL, 0);
   unsigned expect = 0;
   struct sgx_prim_split_piece *pieces;
   unsigned next_list = 0, next_prim = 0;

   if (valid && prims && ip <= max_indices) {
      unsigned per_piece = max_indices / ip;

      expect = (prims + per_piece - 1u) / per_piece;
   }
   if (n != expect) {
      printf("FAIL %s: %u pieces, want %u\n", what, n, expect);
      failures++;
      return;
   }
   if (!n) {
      printf("ok   %s (no pieces)\n", what);
      return;
   }
   pieces = malloc(n * sizeof(*pieces));
   if (!pieces) {
      printf("FAIL %s: no memory for %u pieces\n", what, n);
      failures++;
      return;
   }
   if (sgx_prim_split(mode, count, max_indices, pieces, n) != n) {
      printf("FAIL %s: the second split returned another count\n", what);
      failures++;
      free(pieces);
      return;
   }
   for (unsigned p = 0; p < n; p++) {
      const struct sgx_prim_split_piece *piece = &pieces[p];

      if (piece->list_first != next_list || piece->prim_first != next_prim ||
          !piece->list_count || piece->list_count > max_indices ||
          piece->list_count % ip || piece->prim_count != piece->list_count / ip) {
         printf("FAIL %s: piece %u is list %u+%u prim %u+%u\n", what, p,
                piece->list_first, piece->list_count, piece->prim_first,
                piece->prim_count);
         failures++;
         free(pieces);
         return;
      }
      for (unsigned j = 0; j < piece->list_count; j++) {
         unsigned g = piece->list_first + j;
         unsigned got = sgx_expanded_vertex(mode, g, total);
         unsigned want = ref_vertex(mode, g, total);

         if (got != want) {
            printf("FAIL %s: piece %u index %u (global %u) is vertex %u, want %u\n",
                   what, p, j, g, got, want);
            failures++;
            free(pieces);
            return;
         }
      }
      next_list += piece->list_count;
      next_prim += piece->prim_count;
   }
   if (next_list != total || next_prim != prims) {
      printf("FAIL %s: covered %u of %u indices, %u of %u primitives\n", what,
             next_list, total, next_prim, prims);
      failures++;
      free(pieces);
      return;
   }
   free(pieces);
   printf("ok   %s (%u pieces)\n", what, n);
}

static void
check_fit(const char *what, const uint32_t *src, unsigned count, unsigned max_indices,
          bool want_compact, unsigned want_n, uint32_t want_first,
          const uint16_t *want_idx, const uint32_t *want_unique)
{
   uint16_t *idx = malloc((count ? count : 1u) * sizeof(*idx));
   uint32_t *uniq = malloc((count ? count : 1u) * sizeof(*uniq));
   struct sgx_prim_piece_verts got;
   int before = failures;

   if (!idx || !uniq) {
      printf("FAIL %s: no memory\n", what);
      failures++;
      free(idx);
      free(uniq);
      return;
   }
   got = sgx_prim_piece_fit(src, count, max_indices, idx, uniq);
   if (got.n_verts != want_n || got.compact != want_compact) {
      printf("FAIL %s: %u vertices compact %d, want %u compact %d\n", what,
             got.n_verts, got.compact, want_n, want_compact);
      failures++;
   } else if (!want_compact && want_n && got.first != want_first) {
      printf("FAIL %s: first %u, want %u\n", what, got.first, want_first);
      failures++;
   } else {
      for (unsigned i = 0; i < count; i++) {
         if (idx[i] != want_idx[i]) {
            printf("FAIL %s: index %u is %u, want %u\n", what, i, idx[i], want_idx[i]);
            failures++;
            break;
         }
      }
      if (want_compact && want_unique) {
         for (unsigned v = 0; v < want_n; v++) {
            if (uniq[v] != want_unique[v]) {
               printf("FAIL %s: unique %u is %u, want %u\n", what, v, uniq[v],
                      want_unique[v]);
               failures++;
               break;
            }
         }
      }
   }
   if (failures == before)
      printf("ok   %s (%u vertices)\n", what, want_n);
   free(idx);
   free(uniq);
}

static void
test_split(void)
{
   static const enum mesa_prim modes[] = {
      MESA_PRIM_POINTS,         MESA_PRIM_LINES,
      MESA_PRIM_LINE_LOOP,      MESA_PRIM_LINE_STRIP,
      MESA_PRIM_TRIANGLES,      MESA_PRIM_TRIANGLE_STRIP,
      MESA_PRIM_TRIANGLE_FAN,   MESA_PRIM_QUADS,
      MESA_PRIM_QUAD_STRIP,     MESA_PRIM_POLYGON,
   };
   static const unsigned counts[] = {
      TEST_COUNT_65535, TEST_COUNT_65536, TEST_COUNT_144000,
   };
   char what[96];

   for (unsigned m = 0; m < sizeof(modes) / sizeof(modes[0]); m++) {
      for (unsigned c = 0; c < sizeof(counts) / sizeof(counts[0]); c++) {
         snprintf(what, sizeof(what), "%s x%u", mode_name(modes[m]), counts[c]);
         check_split(what, modes[m], counts[c], TEST_MAX_INDICES);
      }
      snprintf(what, sizeof(what), "%s x%u, limit %u", mode_name(modes[m]),
               TEST_COUNT_SMALL, TEST_SMALL_MAX_INDICES);
      check_split(what, modes[m], TEST_COUNT_SMALL, TEST_SMALL_MAX_INDICES);
   }
   /* no whole primitive, and a limit too small for one primitive */
   check_split("triangles x2", MESA_PRIM_TRIANGLES, 2, TEST_MAX_INDICES);
   check_split("lines x3, limit 1", MESA_PRIM_LINES, 3, 1);
   check_split("triangles x9, limit 2", MESA_PRIM_TRIANGLES, 9, 2);
}

static void
test_fit(void)
{
   static const uint32_t contiguous_src[] = {10, 11, 12, 13};
   static const uint16_t contiguous_idx[] = {0, 1, 2, 3};
   static const uint32_t rebase_src[] = {TEST_FIT_REBASE, TEST_FIT_REBASE + 2u,
                                         TEST_FIT_REBASE + 1u};
   static const uint16_t rebase_idx[] = {0, 2, 1};
   static const uint32_t compact_src[] = {0, 70000, 100000, 70000, 0};
   static const uint16_t compact_idx[] = {0, 1, 2, 1, 0};
   static const uint32_t compact_unique[] = {0, 70000, 100000};
   static const uint32_t span_src[] = {TEST_FIT_OFFSET, TEST_FIT_OFFSET + TEST_FIT_SPAN - 1u};
   static const uint16_t span_idx[] = {0, TEST_FIT_SPAN - 1u};
   static const uint32_t past_src[] = {TEST_FIT_OFFSET, TEST_FIT_OFFSET + TEST_FIT_SPAN};
   static const uint16_t past_idx[] = {0, 1};
   static const uint32_t past_unique[] = {TEST_FIT_OFFSET, TEST_FIT_OFFSET + TEST_FIT_SPAN};
   uint32_t *src = malloc(TEST_FIT_COUNT * sizeof(*src));
   uint16_t *idx = malloc(TEST_FIT_COUNT * sizeof(*idx));
   uint32_t *uniq = malloc(TEST_FIT_COUNT * sizeof(*uniq));
   struct sgx_prim_piece_verts got;
   int before;

   check_fit("fit contiguous", contiguous_src, 4, TEST_MAX_INDICES, false, 4, 10,
             contiguous_idx, NULL);
   check_fit("fit rebase", rebase_src, 3, TEST_MAX_INDICES, false, 3, TEST_FIT_REBASE,
             rebase_idx, NULL);
   check_fit("fit compact", compact_src, 5, TEST_MAX_INDICES, true, 3, 0, compact_idx,
             compact_unique);
   check_fit("fit span at the limit", span_src, 2, TEST_MAX_INDICES, false,
             TEST_FIT_SPAN, TEST_FIT_OFFSET, span_idx, NULL);
   check_fit("fit span past the limit", past_src, 2, TEST_MAX_INDICES, true, 2, 0,
             past_idx, past_unique);
   check_fit("fit empty", contiguous_src, 0, TEST_MAX_INDICES, false, 0, 0, NULL, NULL);
   if (!src || !idx || !uniq) {
      printf("FAIL fit large: no memory\n");
      failures++;
      goto out;
   }
   /* 65535 distinct vertices, spread over more than the limit: compacted to
    * 16-bit indices 0..65534 */
   before = failures;
   for (unsigned i = 0; i < TEST_FIT_COUNT; i++)
      src[i] = i * TEST_FIT_STRIDE;
   got = sgx_prim_piece_fit(src, TEST_FIT_COUNT, TEST_MAX_INDICES, idx, uniq);
   if (got.n_verts != TEST_FIT_COUNT || !got.compact) {
      printf("FAIL fit large compact: %u vertices compact %d\n", got.n_verts,
             got.compact);
      failures++;
   } else {
      for (unsigned i = 0; i < TEST_FIT_COUNT; i++) {
         if (uniq[i] != i * TEST_FIT_STRIDE || idx[i] != (uint16_t)i) {
            printf("FAIL fit large compact: vertex %u is %u at index %u\n", i, uniq[i],
                   idx[i]);
            failures++;
            break;
         }
      }
   }
   if (failures == before)
      printf("ok   fit large compact (%u vertices)\n", got.n_verts);
   /* the same count repeated inside the limit: contiguous, 100 vertices */
   before = failures;
   for (unsigned i = 0; i < TEST_FIT_COUNT; i++)
      src[i] = i % TEST_FIT_DUP_MOD;
   got = sgx_prim_piece_fit(src, TEST_FIT_COUNT, TEST_MAX_INDICES, idx, uniq);
   if (got.n_verts != TEST_FIT_DUP_MOD || got.compact || got.first != 0) {
      printf("FAIL fit large contiguous: %u vertices compact %d first %u\n", got.n_verts,
             got.compact, got.first);
      failures++;
   } else {
      for (unsigned i = 0; i < TEST_FIT_COUNT; i++) {
         if (idx[i] != (uint16_t)(i % TEST_FIT_DUP_MOD)) {
            printf("FAIL fit large contiguous: index %u is %u\n", i, idx[i]);
            failures++;
            break;
         }
      }
   }
   if (failures == before)
      printf("ok   fit large contiguous (%u vertices)\n", got.n_verts);
   got = sgx_prim_piece_fit(src, TEST_FIT_COUNT + 1u, TEST_MAX_INDICES, idx, uniq);
   if (got.n_verts != 0) {
      printf("FAIL fit over the limit: %u vertices\n", got.n_verts);
      failures++;
   } else {
      printf("ok   fit over the limit\n");
   }
out:
   free(src);
   free(idx);
   free(uniq);
}

/* sgx_prim_edges: the lines of a filled draw */
static void
check_edges(const char *name, enum mesa_prim mode, unsigned count, const uint32_t *want, unsigned n)
{
   uint32_t got[LIST_MAX];
   unsigned counted = sgx_prim_edges(mode, count, NULL);
   unsigned made = counted <= LIST_MAX ? sgx_prim_edges(mode, count, got) : 0;
   bool ok = counted == n && made == n;

   for (unsigned i = 0; ok && i < n; i++)
      ok = got[i] == want[i];
   printf("%s edges of %s\n", ok ? "ok  " : "FAIL", name);
   failures += !ok;
}

static void
test_edges(void)
{
   static const uint32_t tri[] = {0, 1, 1, 2, 2, 0, 3, 4, 4, 5, 5, 3};
   static const uint32_t strip[] = {0, 1, 1, 2, 2, 0, 2, 1, 1, 3, 3, 2};
   static const uint32_t fan[] = {0, 1, 1, 2, 2, 0, 0, 2, 2, 3, 3, 0};
   static const uint32_t quads[] = {0, 1, 1, 2, 2, 3, 3, 0, 4, 5, 5, 6, 6, 7, 7, 4};
   static const uint32_t quad_strip[] = {0, 1, 1, 3, 3, 2, 2, 0, 2, 3, 3, 5, 5, 4, 4, 2};
   static const uint32_t polygon[] = {0, 1, 1, 2, 2, 3, 3, 4, 4, 0};

   check_edges("two triangles", MESA_PRIM_TRIANGLES, 6, tri, 12);
   check_edges("two triangles and a vertex", MESA_PRIM_TRIANGLES, 7, tri, 12);
   check_edges("a strip of 4", MESA_PRIM_TRIANGLE_STRIP, 4, strip, 12);
   check_edges("a fan of 4", MESA_PRIM_TRIANGLE_FAN, 4, fan, 12);
   check_edges("two quads", MESA_PRIM_QUADS, 8, quads, 16);
   check_edges("a quad strip of 6", MESA_PRIM_QUAD_STRIP, 6, quad_strip, 16);
   check_edges("a polygon of 5", MESA_PRIM_POLYGON, 5, polygon, 10);
   check_edges("a strip of 2", MESA_PRIM_TRIANGLE_STRIP, 2, strip, 0);
   check_edges("lines", MESA_PRIM_LINES, 4, tri, 0);
}

static void
check_offset(const char *name, float factor, float units, bool polygon, unsigned fill, bool want,
             int want_factor, int want_units)
{
   /* on for filled polygons and their edges, off for their vertices */
   const struct pipe_rasterizer_state rs = {
      .offset_tri = 1, .offset_line = 1, .offset_scale = factor, .offset_units = units};
   int f, u;
   const bool on = sgx544_polygon_offset(&rs, polygon, fill, &f, &u);

   if (on != want || f != want_factor || u != want_units) {
      printf("FAIL offset, %s: %d, factor %d, units %d (want %d, %d, %d)\n", name, on, f, u, want,
             want_factor, want_units);
      failures++;
   }
}

static void
test_offset(void)
{
   const unsigned fill = PIPE_POLYGON_MODE_FILL, line = PIPE_POLYGON_MODE_LINE;

   check_offset("whole numbers", 1, -2, true, fill, true, 1, -2);
   check_offset("the range's ends", -16, 15, true, fill, true, -16, 15);
   check_offset("past the range", 1000, -1e30f, true, fill, true, 15, -16);
   check_offset("a fraction dropped", 0.5f, 1.5f, true, fill, true, 0, 1);
   check_offset("nothing left", 0.5f, 0, true, fill, false, 0, 0);
   check_offset("a polygon's edges", 1, 1, true, line, true, 1, 1);
   check_offset("a polygon's vertices, off", 1, 1, true, PIPE_POLYGON_MODE_POINT, false, 0, 0);
   check_offset("a line of its own", 1, 1, false, fill, false, 0, 0);
}

int
main(void)
{
   check("a strip of 3", MESA_PRIM_TRIANGLE_STRIP, 3, strip3, 3);
   check("a strip of 4", MESA_PRIM_TRIANGLE_STRIP, 4, strip4, 6);
   check("a strip of 5", MESA_PRIM_TRIANGLE_STRIP, 5, strip5, 9);
   check("a fan of 3", MESA_PRIM_TRIANGLE_FAN, 3, fan3, 3);
   check("a fan of 4", MESA_PRIM_TRIANGLE_FAN, 4, fan4, 6);
   check("a fan of 5", MESA_PRIM_TRIANGLE_FAN, 5, fan5, 9);
   /* fewer than three vertices: no triangles */
   check("a strip of 2", MESA_PRIM_TRIANGLE_STRIP, 2, strip3, 0);
   check("a fan of 2", MESA_PRIM_TRIANGLE_FAN, 2, fan3, 0);
   test_split();
   test_fit();
   test_edges();
   test_offset();
   if (failures)
      printf("%d failed\n", failures);
   else
      printf("all passed\n");
   return failures ? 1 : 0;
}
