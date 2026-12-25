/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * The SGX544 fingerprint hash (SGX_DEBUG=fprint): FNV-1a 64 over the words
 * that determine a submitted job's result.  The words are hashed little
 * endian, whatever the host's endianness, so two runs on the same machine
 * and different GPU addresses give the same hash when the GPU work is the
 * same.
 */
#ifndef SGX_FPRINT_H
#define SGX_FPRINT_H

#include <stddef.h>
#include <stdint.h>

/* FNV-1a 64-bit: the offset basis and prime */
#define SGX_FPRINT_HASH_OFFSET       0xcbf29ce484222325ull
#define SGX_FPRINT_HASH_PRIME        0x100000001b3ull
#define SGX_FPRINT_HASH_BITS_PER_BYTE 8u
#define SGX_FPRINT_HASH_BYTE_MASK    0xffu

/* A texture whose bytes the GPU or another device writes (a render target,
 * an imported dma-buf): the draw hash gets this marker in place of the
 * texture's content hash. */
#define SGX_FPRINT_TEX_GPU_WRITTEN   0xffffffffffffffffull
#define SGX_FPRINT_TEX_IMPORTED      0xfffffffffffffffeull

uint64_t sgx_fprint_init(void);
uint64_t sgx_fprint_bytes(uint64_t hash, const void *data, size_t size);
uint64_t sgx_fprint_u32(uint64_t hash, uint32_t value);
uint64_t sgx_fprint_u64(uint64_t hash, uint64_t value);
uint64_t sgx_fprint_f32(uint64_t hash, float value);
uint64_t sgx_fprint_words(uint64_t hash, const uint32_t *words, unsigned n);

#endif
