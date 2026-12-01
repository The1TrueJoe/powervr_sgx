/* SPDX-License-Identifier: MIT
 *
 * Root backend smoke test: power the decoder through /dev/mem, take one empty
 * decode through the MTX queue, wait for the fence, close. It proves the
 * bring-up path of winsys/vxdu.c without libva; it makes no decoding claim.
 *
 * Needs root, the firmware installed and no other client on the decoder.
 * Build with "make probe", run as root.
 */
#include <stdio.h>
#include <string.h>
#include "vxdu.h"

int main(void)
{
	vxdu_bo cb;
	uint32_t msg[5];
	int fence, ret;

	if (vxdu_open()) {
		printf("vxdu_open failed\n");
		return 1;
	}
	if (vxdu_bo_alloc(&cb, 4096)) {
		printf("BO allocation failed\n");
		vxdu_close();
		return 1;
	}
	memset(cb.cpu, 0, 4096);
	vxdu_bo_flush(&cb);

	/* DECODE with an empty command buffer: fence, then wait for the reply */
	msg[0] = 0x8114;
	msg[1] = 0x4000;
	msg[2] = cb.dev;
	msg[3] = 1;
	msg[4] = 0;
	fence = vxdu_send(msg, sizeof(msg));
	ret = vxdu_wait(fence, 1000);
	printf("fence %d -> %s\n", fence,
	       ret == 0 ? "COMPLETED" : ret == -2 ? "PANIC/FAILED" : "TIMEOUT");

	vxdu_bo_free(&cb);
	vxdu_close();
	return ret == 0 ? 0 : 1;
}
