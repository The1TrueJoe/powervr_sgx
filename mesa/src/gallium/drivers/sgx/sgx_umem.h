/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * Uniform arrays in memory, for the USSE2 core (the SGX544). Its programs have their uniforms as
 * immediates, so an array read at an index known only at run time costs a compare and a select for
 * each element (sgx_nir.c uniform_ladder_instr) and past 64 vec4s there is no program at all. Such a
 * program has those arrays moved out of its constants when it is created (sgx_umem_move): each read
 * of them, at any index, is a load_ubo of the array's number, which the compiler makes loads from
 * memory. The other uniforms close up, so that a program's values, and its key, are only those it
 * has as immediates, with the arrays' addresses after them. A draw's arrays are copied into the
 * context's chunks (sgx_umem_constants), once while they do not change.
 */

#ifndef SGX_UMEM_H
#define SGX_UMEM_H

#include <stdbool.h>
#include <stdint.h>

#include "util/macros.h"
#include "sgxws.h"

struct sgx_context;
struct sgx_pipe_shader;
struct nir_shader;

#define SGX_UMEM_ARRAYS_MAX  16u /* of a program; one with more is not changed */
#define SGX_UMEM_CHUNKS_MAX  64u
#define SGX_UMEM_CHUNKS_MIN  2u  /* one for each program of a draw */
#define SGX_UMEM_CHUNK_BYTES 0x10000u /* of copies; the window of the last is past it */
#define SGX_UMEM_CHUNK_ALIGN 0x1000u
#define SGX_UMEM_ALIGN_BYTES 64u   /* of a copy: a cache line of the CPU's */
#define SGX_UMEM_WAIT_MS     2000u /* for a render to be done with a chunk */

/* the arrays of a program (sgx_pipe_shader.umem, its variants' too) */
struct sgx_umem {
   unsigned n;
   struct {
      uint16_t slot, slots; /* where it is in st's constants, in vec4 slots */
      uint32_t at;          /* where its copy is, from the program's first array's, in bytes */
   } array[SGX_UMEM_ARRAYS_MAX];
   unsigned k;     /* the constant that holds the first array's address, the others' after it */
   unsigned bytes; /* of the copies, their padding included */
   /* the last copy: its words, address and place (gen 0: none) */
   uint32_t *words;
   uint32_t va;
   unsigned chunk, gen;
   /* the draw's constants as the program numbers them */
   uint32_t *values;
};

/* a context's memory for them, filled from the front and taken again when the renders that read it
 * are done */
struct sgx_umem_chunk {
   struct sgxws_bo bo;
   unsigned used;
   unsigned gen;       /* how often it was taken: a copy of an older one is gone */
   uint32_t seq;       /* the last kick that reads it */
};

struct sgx_umem_chunks {
   struct sgx_umem_chunk chunk[SGX_UMEM_CHUNKS_MAX];
   unsigned n, cur;
   unsigned read_by[2]; /* the chunk the vertex, the pixel program last had its arrays in */
};

/* the shader reads a uniform array at an index */
bool sgx_umem_indexed(const struct sgx_pipe_shader *so);
/* Moves the arrays that shader reads at an index and that have more than max_slots vec4s; false when
 * there is none, or no way */
bool sgx_umem_move(struct sgx_pipe_shader *so, unsigned max_slots);
/* SGX_UNIFORM_MEM=N: the arrays of more than N vec4s are moved to memory from the start, in either program;
 * -1: never; -2: only those of a program that has no form with them as immediates. Without it
 * (SGX_UMEM_DEFAULT) those of more than the program's stage keeps (sgx_umem_slots_kept), and other sizes for a
 * program that has no form that way */
#define SGX_UMEM_DEFAULT     (-3)
#define SGX_UMEM_WHEN_NEEDED (-2)
#define SGX_UMEM_NEVER       (-1)
/* A read as selects is a compare and a select for each element after the first (sgx_nir.c
 * uniform_ladder_instr); one from memory is a load and a wait whatever the size, and a copy of the
 * array when its values change. The words of uarrN's programs, one read each (tools/usc/tests/umem: vertex,
 * pixel), are in memory 39 and 24 at any size, as selects 12 and 3 for one vec4, 34 and 18 for two, 45 and
 * 25 for three. On the tablet (ms a frame, selects against memory):
 *   vertex program: pick1 5.44 / 5.71, pick2 5.77 / 5.57, pick3 5.94 / 5.63, rigid1 4.04 / 3.94,
 *                   skin1 6.69 / 6.01 (rigid1 and skin1 three vec4s)
 *   pixel program:  pickfs1 49.5 / 59.8, pickfs2 58.2 / 60.0, pickfs3 62.6 / 60.0
 * So a vertex program keeps only an array of one vec4 as selects (its 12 words and no wait beat the load),
 * and a pixel program those of one and two vec4s. A read at a constant index never moves an array
 * (umem_find); an array also read at an index moves whole */
#define SGX_UMEM_SLOTS_KEPT_VERTEX 1
#define SGX_UMEM_SLOTS_KEPT_PIXEL  2
/* SGX_UMEM_VERTEX_KEPT=N: a vertex program keeps arrays of up to N vec4s as selects (2 was the
 * default of an earlier tuning), for a timing against the default without a rebuild. Read only
 * without SGX_UNIFORM_MEM */
unsigned sgx_umem_slots_kept(bool fragment);
int sgx_umem_mode(void);

/* the draw's constants for the shader and how many words there are: st's, or, with arrays in memory, those
 * that are left and the addresses of the arrays' copies; NULL for none */
const uint32_t *sgx_umem_constants(struct sgx_context *ctx, struct sgx_pipe_shader *so,
                                   unsigned *avail);
/* the same as last made, for the same draw */
const uint32_t *sgx_umem_values(struct sgx_context *ctx, const struct sgx_pipe_shader *so,
                                unsigned *avail);
/* the frame being recorded reads the shader's copy (screen lock held) */
void sgx_umem_drawn(struct sgx_context *ctx, const struct sgx_pipe_shader *so);
void sgx_umem_fini(struct sgx_context *ctx);

#endif
