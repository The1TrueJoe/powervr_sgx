/* SPDX-License-Identifier: MIT */

#ifndef SGX_FRAME531_H
#define SGX_FRAME531_H

#include <stdint.h>

#include "sgxws.h"

#define SGX531_MAX_OUTPUTS (4 + 2 * SGXWS_HT_MAX_SETS)

struct sgx531_programs {
   uint32_t passthrough[SGX531_MAX_OUTPUTS + 1];
};

struct sgx531_batch {
   uint32_t *vertices;
   uint32_t base, used, capacity; /* base in bytes, sizes in words */
   uint32_t state[13];
   unsigned n_state, outputs, first, count, triangles, draws;
};

int sgx531_init(struct sgxws_ctx *c, struct sgx531_programs *progs);

/* Append three vertices. The optional color and XY pairs follow XYZW.
 * win holds inclusive tile bounds, not the triangle's bounding box. */
int sgx531_triangle(struct sgxws_ctx *c, const struct sgx531_programs *progs,
                    struct sgx531_batch *batch, const uint32_t pds[3],
                    const struct sgxws_ht_isp *isp, const uint16_t win[4],
                    const uint32_t xy[3], const float z[3], const float rhw[3],
                    const uint32_t *argb, unsigned pairs, const float *sets);

int sgx531_end(struct sgxws_ctx *c, const struct sgx531_programs *progs,
               struct sgx531_batch *batch);

#endif
