/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * The memory of an SGX544 program's varyings past the eight sets its pixel task iterates
 * (docs/porting/gles3-sgx544.md "Varyings past the eight sets"): each vertex of each primitive has a
 * record there, which the vertex program writes and the pixel program reads (compiler/sgx_nir_usse2.c
 * mem_varying_access). One window a context, at a place the pixel programs have as an immediate,
 * filled segment after segment; a segment is filled again when the renders that read it are done.
 */

#ifndef SGX_VARY_MEM544_H
#define SGX_VARY_MEM544_H

#include <stdbool.h>
#include <stdint.h>

#include "compiler/sgx_compiler.h"
#include "sgxws.h"

struct sgx_context;

#define SGX544_VARY_SEGMENT_BYTES 0x40000u
#define SGX544_VARY_SEGMENTS      (SGX2_VARY_MEM_BYTES / SGX544_VARY_SEGMENT_BYTES)
#define SGX544_VARY_WAIT_MS       2000u /* for a render to be done with a segment */

struct sgx544_vary_mem {
   struct sgxws_bo bo;
   uint32_t seq[SGX544_VARY_SEGMENTS]; /* the last kick that reads each */
   unsigned cur, used;                 /* the segment being filled, and its bytes */
};

/* The window, made at the first need (screen lock not held); false: no memory for it */
bool sgx544_vary_mem_get(struct sgx_context *ctx);
/* Room for up to prims primitives' records of prim_bytes each: how many there is room for, and the
 * first's address (0: none) */
unsigned sgx544_vary_mem_room(struct sgx_context *ctx, unsigned prims, unsigned prim_bytes,
                              uint32_t *va);
/* The present segment's records are read by the render being recorded */
void sgx544_vary_mem_drawn(struct sgx_context *ctx);
void sgx544_vary_mem_fini(struct sgx_context *ctx);

#endif
