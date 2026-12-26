/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

#ifndef SGX_PRIM_H
#define SGX_PRIM_H

#include <stdbool.h>
#include <stdint.h>

#include "compiler/shader_enums.h"
#include "pipe/p_state.h"

/* The primitives the hardware doesn't have as lists (fans, quads, quad
 * strips, polygons, line strips and loops), drawn as lists here on the CPU:
 * how many indices a draw's list has (the count already trimmed to whole
 * primitives, u_trim_pipe_prim), and the list's i-th vertex as an offset
 * into the draw.  A strip's odd triangles swap their first two vertices, so
 * every triangle keeps the strip's winding; a fan's triangle t is 0, t+1,
 * t+2. */
unsigned sgx_expanded_count(enum mesa_prim mode, unsigned count);
unsigned sgx_expanded_vertex(enum mesa_prim mode, unsigned i, unsigned out_count);

/* A triangle strip's or fan's draw as one triangle list's indices: the n
 * indices of one list, each entry a vertex of the draw's own count (0 to
 * count - 1), the draw's indices and vertex buffers then applied to them
 * (sgx_draw544.c).  n is 0 when there are fewer than count's three
 * vertices, so a degenerate strip or fan is skipped. */
unsigned sgx_prim_expand(enum mesa_prim mode, unsigned count, uint32_t *out);

/* glPolygonMode(GL_LINE): the edges of a filled draw's polygons as a line list's indices, each entry
 * a vertex of the draw's own count: three lines a triangle (a strip's and a fan's shared edges
 * too), a quad's or a polygon's outline without the diagonals its triangles have. count is trimmed
 * to whole primitives. Returns the entries the list has, 0 for a mode that is not filled; out may
 * be NULL, to count them. */
unsigned sgx_prim_edges(enum mesa_prim mode, unsigned count, uint32_t *out);

/* The SGX544's glPolygonOffset, per draw: the factor and the units are whole numbers of this range */
#define SGX544_OFFSET_VAL_MIN (-16)
#define SGX544_OFFSET_VAL_MAX 15

/* A draw's glPolygonOffset as the SGX544 takes it: each value's fraction dropped, then clamped.
 * polygon says the draw's source primitives are polygons, fill (PIPE_POLYGON_MODE_*) how they are
 * drawn: lines and points of their own have no offset. False, and zeros, when nothing is offset. */
bool sgx544_polygon_offset(const struct pipe_rasterizer_state *rs, bool polygon, unsigned fill,
                           int *factor, int *units);

/* A draw too long for the hardware's index limit, split into pieces of whole
 * primitives.  A piece is a contiguous range of the draw's expanded index
 * list (sgx_expanded_vertex, using the global index so a strip's odd
 * triangles keep their winding): strips, fans, line strips, line loops and
 * quad strips overlap their source vertices between pieces as needed; every
 * primitive is in exactly one piece, in order. */
struct sgx_prim_split_piece {
   uint32_t list_first; /* first index in the draw's expanded list */
   uint32_t list_count; /* indices in the piece, at most max_indices */
   uint32_t prim_first; /* first primitive instance in the draw */
   uint32_t prim_count; /* whole primitive instances in the piece */
};

/* Writes up to max_pieces pieces to out (when out is not NULL) and returns the
 * number of pieces the draw needs, 0 for no primitives or when max_indices is
 * smaller than one primitive.  count is trimmed to whole primitives as
 * sgx_prim_expand does. */
unsigned sgx_prim_split(enum mesa_prim mode, unsigned count, unsigned max_indices,
                        struct sgx_prim_split_piece *out, unsigned max_pieces);

/* How a piece's vertices are given to the hardware (sgx_prim_piece_fit). */
struct sgx_prim_piece_verts {
   uint32_t first;   /* contiguous: the first source vertex */
   unsigned n_verts; /* vertices to fetch */
   bool compact;     /* false: [first, first + n_verts); true: unique[0..n_verts) */
};

/* Resolve a piece's source vertex numbers (one per expanded-list index, each
 * source vertex a draw vertex's number) to 16-bit indices and the vertices to
 * fetch.  When the source vertices span at most max_indices values, the range
 * is contiguous: *first is its lowest vertex, the span is returned, indices[i]
 * is src[i] - *first, and unique is untouched.  Otherwise the distinct source
 * vertices are compacted in first-seen order into unique[0..return), indices[i]
 * is the position of src[i] in unique, and *first is 0.  count must be at most
 * max_indices (and at most 0xffff, the largest 16-bit vertex set); returns
 * n_verts 0 when count is 0 or too large or memory runs out. */
struct sgx_prim_piece_verts
sgx_prim_piece_fit(const uint32_t *src, unsigned count, unsigned max_indices,
                   uint16_t *indices, uint32_t *unique);

#endif
