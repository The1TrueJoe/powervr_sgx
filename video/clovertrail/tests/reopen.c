/* SPDX-License-Identifier: MIT */
/*
 * A BO kept in the cache must not outlive the node it came from. The cache
 * asks the kernel whether a BO is idle before it reuses it, so a stale one is
 * only handed out when its handle also exists on the new node. Make that so:
 * a large BO gets handle 1, and after a reopen a small one gets it.
 * Needs msvdx loaded. Exit status 0 = ok.
 */
#include <stdio.h>
#include "vxdu.h"

#define LARGE	(2u << 20)	/* large enough for the cache */

int main(void)
{
	vxdu_bo large, small;

	if (vxdu_open() || vxdu_bo_alloc(&large, LARGE))
		return 2;
	printf("first open:  large BO %u\n", large.handle);
	vxdu_bo_free(&large);
	vxdu_close();

	if (vxdu_open() || vxdu_bo_alloc(&small, 4096) || vxdu_bo_alloc(&large, LARGE))
		return 2;
	printf("second open: small BO %u, large BO %u\n", small.handle, large.handle);
	if (small.handle == large.handle) {
		printf("FAIL: the large BO is from the closed node\n");
		return 1;
	}
	vxdu_bo_free(&large);
	vxdu_bo_free(&small);
	vxdu_close();
	printf("PASS\n");
	return 0;
}
