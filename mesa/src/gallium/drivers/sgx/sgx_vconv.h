/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * The GPU vertex conversion, the parts no core is assumed in. A draw's client arrays (user vertex
 * buffers) are copied as their bytes are into the vertex ring (sgx_vring_put: one copy a buffer a
 * draw, no work a vertex) for the core's vertex fetch to read as it reads a buffer's device copy,
 * and an attribute in a format the core's vertex programs can unpack (enum sgx_vtx_fmt) is fetched
 * in it, the bound program swapped for its variant that unpacks those formats (sgx_vconv_bind).
 * What a core can't fetch so stays the CPU's gather, as before.
 *
 * A core takes part through its hooks (struct sgx_vconv_core, sgx_context.vconv_core): which
 * formats its programs unpack, and how a program's variant for them is made. Only the SGX544's
 * (USSE2, sgx_vconv_usse2) are set; with none (ctx->vconv_core NULL) nothing here is used, and
 * SGX_GPU_VCONV=0 turns it off on every core.
 */

#ifndef SGX_VCONV_H
#define SGX_VCONV_H

#include <stdbool.h>
#include <stdint.h>

#include "util/format/u_formats.h"

struct sgx_context;
struct sgx_pipe_shader;

/* SGX_GPU_VCONV=0: every draw's vertices as before (the A/B switch) */
#define SGX_GPU_VCONV_ENV "SGX_GPU_VCONV"

/* the raw formats a vertex program keeps a variant for (sgx_pipe_shader.vconv_variants), and the
 * attributes a variant's formats cover (sgx_pipe_shader.vtx_fmt) */
#define SGX_VCONV_VARIANTS_MAX 4u
#define SGX_VCONV_FMT_ATTRS    16u

/* The vertex ring (sgx_vring_put): client arrays' bytes copied as they are, in chunks of device
 * memory taken again when the renders that read them are done (as sgx_umem.h's): their size, how
 * many at most, the page past each that a fetch may read into, a copy's alignment (a cache line of
 * the CPU's), and the longest wait for a chunk */
#define SGX_VRING_CHUNK_BYTES       0x40000u
#define SGX_VRING_CHUNKS_MAX        64u
#define SGX_VRING_PAD_BYTES         0x1000u
#define SGX_VRING_CHUNK_ALIGN_BYTES 0x1000u
#define SGX_VRING_ALIGN_BYTES       64u
#define SGX_VRING_WAIT_MS           2000u

/* a core's hooks */
struct sgx_vconv_core {
   /* the raw format (enum sgx_vtx_fmt) this core's vertex programs unpack an attribute of format f
    * in; 0 for one fetched or gathered as floats */
   uint8_t (*raw_format)(enum pipe_format f);
   /* vs's variant that unpacks the raw formats fmt (an attribute each, 0 for one as floats),
    * kept with vs (vconv_variants) and marked sgx_pipe_shader.vconv; NULL if it can't be made */
   struct sgx_pipe_shader *(*variant)(struct sgx_context *ctx, struct sgx_pipe_shader *vs,
                                      const uint8_t fmt[SGX_VCONV_FMT_ATTRS]);
};

/* the USSE2's (sgx_program_usse2.c): RGBA8 and BGRA8 unorm, unpacked by the input's load
 * (the compiler's s2_vertex_raw_input) */
extern const struct sgx_vconv_core sgx_vconv_usse2;

/* whether the context's draws use it: a core with hooks, and not SGX_GPU_VCONV=0 */
bool sgx_vconv_on(const struct sgx_context *ctx);

/* the raw format vs reads attribute (element) from in; 0: as floats */
uint8_t sgx_vconv_attr_raw(const struct sgx_pipe_shader *vs, unsigned from);

/* the program to draw with: the bound vertex program vs's variant for the bound elements' raw
 * formats, or vs when they have none, vs has refused one, it is a variant itself, or is not a
 * compiled program of its own. skip_elems: elements the core feeds otherwise (gl_VertexID, a
 * streamed uniform's copy), a bit each */
struct sgx_pipe_shader *sgx_vconv_bind(struct sgx_context *ctx, struct sgx_pipe_shader *vs,
                                       uint32_t skip_elems);

/* a variant of bound (sgx_vconv_bind's) could not be specialized for the draw: bound draws as
 * before from now on */
void sgx_vconv_refuse(struct sgx_context *ctx, struct sgx_pipe_shader *bound);

/* A draw's client arrays into the ring. n attributes: user[i] where attribute i's bytes start in
 * its client array (NULL for one not from a client array), bytes[i] of them, buf[i] which client
 * array (the attributes of one are one copy, of the bytes they reach); va[i] gets the address the
 * fetch reads attribute i from. align: the alignment an attribute's start needs, relative to its
 * array's. *chunks gets a bit for each chunk copied into (sgx_vring_mark them after the draw).
 * False when there is no room, a copy is longer than a chunk or an attribute is misaligned: the
 * draw is gathered. */
bool sgx_vconv_ring_copies(struct sgx_context *ctx, unsigned n, const uint8_t *user[],
                           const uint32_t bytes[], const void *buf[], unsigned align,
                           uint32_t va[], uint64_t *chunks);

/* the chunks a draw's copies are in (sgx_vconv_ring_copies' *chunks), read by the kick being
 * recorded: none is taken again until that is done */
void sgx_vring_mark(struct sgx_context *ctx, uint64_t chunks);

void sgx_vring_fini(struct sgx_context *ctx);

#endif
