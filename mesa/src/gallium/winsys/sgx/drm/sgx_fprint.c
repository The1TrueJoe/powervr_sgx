/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

#include <string.h>

#include "sgx_fprint.h"

uint64_t
sgx_fprint_init(void)
{
   return SGX_FPRINT_HASH_OFFSET;
}

uint64_t
sgx_fprint_bytes(uint64_t hash, const void *data, size_t size)
{
   const uint8_t *p = data;

   for (size_t i = 0; i < size; i++) {
      hash ^= p[i];
      hash *= SGX_FPRINT_HASH_PRIME;
   }
   return hash;
}

uint64_t
sgx_fprint_u32(uint64_t hash, uint32_t value)
{
   for (unsigned b = 0; b < sizeof(value); b++) {
      hash ^= (value >> (b * SGX_FPRINT_HASH_BITS_PER_BYTE)) &
              SGX_FPRINT_HASH_BYTE_MASK;
      hash *= SGX_FPRINT_HASH_PRIME;
   }
   return hash;
}

uint64_t
sgx_fprint_u64(uint64_t hash, uint64_t value)
{
   hash = sgx_fprint_u32(hash, (uint32_t)value);
   return sgx_fprint_u32(hash, (uint32_t)(value >> 32));
}

uint64_t
sgx_fprint_f32(uint64_t hash, float value)
{
   uint32_t bits;

   memcpy(&bits, &value, sizeof(bits));
   return sgx_fprint_u32(hash, bits);
}

uint64_t
sgx_fprint_words(uint64_t hash, const uint32_t *words, unsigned n)
{
   for (unsigned i = 0; i < n; i++)
      hash = sgx_fprint_u32(hash, words[i]);
   return hash;
}
