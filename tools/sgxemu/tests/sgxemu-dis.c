// SPDX-License-Identifier: MIT
/* Copyright © 2026 Andrew Haines */

/* Prints a raw USSE2 program as libsgxemu decodes it, one line an instruction, for a diff with sgx2-disasm. */
#include <stdio.h>
#include <stdint.h>

#include "../src/sgxemu_int.h"

#define DIS_LINE_BYTES	256
#define INSN_BYTES	8

int main(int argc, char **argv)
{
	unsigned char b[INSN_BYTES];
	char line[DIS_LINE_BYTES];
	FILE *f;

	if (argc != 2) {
		fprintf(stderr, "usage: %s program.raw\n", argv[0]);
		return 2;
	}
	f = fopen(argv[1], "rb");
	if (!f) {
		perror(argv[1]);
		return 1;
	}
	while (fread(b, 1, INSN_BYTES, f) == INSN_BYTES) {
		uint32_t lo = b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24;
		uint32_t hi = b[4] | b[5] << 8 | b[6] << 16 | (uint32_t)b[7] << 24;

		sgxemu_usse2_format(lo, hi, line, sizeof(line));
		puts(line);
	}
	fclose(f);
	return 0;
}
