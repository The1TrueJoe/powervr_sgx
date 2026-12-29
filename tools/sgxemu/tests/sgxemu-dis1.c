// SPDX-License-Identifier: MIT
/* Copyright © 2026 Joseph Telaak */

/*
 * sgxemu-dis1: USSE1 words as libsgxemu decodes them, in sgx-disasm's words, for a diff with
 * sgx-disasm (make check-dis1).
 *
 *    sgxemu-dis1 [-c core] [-F fc] [-x] [-w] [file...]
 *
 * As sgx-disasm: the files (or stdin) hold words, low word first, little endian, or with -x
 * hex text, the first two words of each line ('#' and ';' lines are skipped). One line a
 * word, the text alone or with -w "<lo> <hi>  <text>". -F is sgx-disasm's (bit 0 the C10
 * enable, bit 1 the efo F16 enable); setfc words change it for the words after them. -c
 * takes only the SGX545. The exit status is 1 if a word didn't decode.
 */
#include <errno.h>
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../src/usse1.h"

#define DIS_LINE_BYTES		512
#define HEX_LINE_BYTES		1024
#define WORD_BITS		32
#define BYTE_BITS		8

/* sgx-disasm's -F bits */
#define DIS_FC_C10_SHIFT	0
#define DIS_FC_C10_FLAG		BIT(DIS_FC_C10_SHIFT)
#define DIS_FC_F16_SHIFT	1
#define DIS_FC_F16_FLAG		BIT(DIS_FC_F16_SHIFT)

/* setfc as sgx_isa_setfc() finds it: hw 1f, h20-22 = 1 (MOE), h24-26 = 5; a0 l0, a1 l8 */
#define SETFC_GROUP_LO		USSE1_H(20)
#define SETFC_GROUP_HI		USSE1_H(22)
#define   SETFC_GROUP_VAL_MOE		1
#define SETFC_OP_LO		USSE1_H(24)
#define SETFC_OP_HI		USSE1_H(26)
#define   SETFC_OP_VAL_SETFC		5
#define SETFC_A0_POS		0
#define SETFC_A1_POS		8

#define SGX545_CORE		545

struct dis_state {
	uint8_t fc;		/* USSE1_FC_* */
	bool words;
	unsigned int errors;
};

static void setfc(uint64_t w, uint8_t *fc)
{
	if (USSE1_F(w, USSE1_CLASS_LO, USSE1_CLASS_HI) != USSE1_CLASS_VAL_SPECIAL ||
	    USSE1_F(w, SETFC_GROUP_LO, SETFC_GROUP_HI) != SETFC_GROUP_VAL_MOE ||
	    USSE1_F(w, SETFC_OP_LO, SETFC_OP_HI) != SETFC_OP_VAL_SETFC)
		return;
	*fc = (USSE1_B(w, SETFC_A0_POS) ? USSE1_FC_EFO_F16_FLAG : 0) |
	      (USSE1_B(w, SETFC_A1_POS) ? USSE1_FC_C10_FLAG : 0);
}

static void disasm_word(struct dis_state *st, uint32_t lo, uint32_t hi)
{
	uint64_t w = lo | (uint64_t)hi << WORD_BITS;
	char dis[DIS_LINE_BYTES];

	sgxemu_usse1_format(w, st->fc, dis, sizeof(dis));
	/* sgx_disasm_one()'s test for a word that didn't decode */
	if (strstr(dis, "no match") || strstr(dis, "unexpected bits") || strstr(dis, "dontcare"))
		st->errors++;
	if (st->words)
		printf("%08x %08x  %s\n", lo, hi, dis);
	else
		printf("%s\n", dis);
	setfc(w, &st->fc);
}

static uint32_t le32(const uint8_t *b)
{
	return b[0] | b[1] << BYTE_BITS | b[2] << (2 * BYTE_BITS) |
	       (uint32_t)b[3] << (3 * BYTE_BITS);
}

static void disasm_bin(struct dis_state *st, const char *name, FILE *in)
{
	uint8_t b[USSE1_INSN_BYTES];
	size_t n;

	while ((n = fread(b, 1, sizeof(b), in)) == sizeof(b))
		disasm_word(st, le32(b), le32(b + sizeof(uint32_t)));
	if (n) {
		fprintf(stderr, "%s: %zu trailing bytes\n", name, n);
		st->errors++;
	}
}

static void disasm_hex(struct dis_state *st, const char *name, FILE *in)
{
	char line[HEX_LINE_BYTES];
	unsigned int lineno = 0;

	while (fgets(line, sizeof(line), in)) {
		char *text = line + strspn(line, " \t");
		unsigned int lo, hi;

		lineno++;
		if (!*text || *text == '\n' || *text == '#' || *text == ';')
			continue;
		if (sscanf(text, "%x %x", &lo, &hi) != 2) {
			text[strcspn(text, "\r\n")] = '\0';
			fprintf(stderr, "%s:%u: not two hex words: %s\n", name, lineno, text);
			st->errors++;
			continue;
		}
		disasm_word(st, lo, hi);
	}
}

/* "545" or "sgx545": the one core sgx.xml describes */
static bool core_ok(const char *arg)
{
	char *end;
	unsigned long core;

	if (!strncmp(arg, "sgx", sizeof("sgx") - 1))
		arg += sizeof("sgx") - 1;
	core = strtoul(arg, &end, 10);
	return *arg && !*end && core == SGX545_CORE;
}

static void usage(void)
{
	fprintf(stderr, "usage: sgxemu-dis1 [-c core] [-F fc] [-x] [-w] [file...]\n");
	exit(2);
}

int main(int argc, char **argv)
{
	struct dis_state st = { .fc = USSE1_FC_START_RAW };
	bool hex = false;
	int opt;

	while ((opt = getopt(argc, argv, "c:F:xwh")) != -1) {
		switch (opt) {
		case 'c':
			if (!core_ok(optarg)) {
				fprintf(stderr, "sgxemu-dis1: core %s is not in sgx.xml\n", optarg);
				return 2;
			}
			break;
		case 'F': {
			unsigned long fc = strtoul(optarg, NULL, 0);

			/* sgx-disasm's bit 0 is C10 and bit 1 F16; the task's are the other way */
			st.fc = (fc & DIS_FC_C10_FLAG ? USSE1_FC_C10_FLAG : 0) |
				(fc & DIS_FC_F16_FLAG ? USSE1_FC_EFO_F16_FLAG : 0);
			break;
		}
		case 'x':
			hex = true;
			break;
		case 'w':
			st.words = true;
			break;
		default:
			usage();
		}
	}
	if (optind == argc) {
		if (hex)
			disasm_hex(&st, "<stdin>", stdin);
		else
			disasm_bin(&st, "<stdin>", stdin);
	}
	for (int i = optind; i < argc; i++) {
		FILE *in = fopen(argv[i], hex ? "r" : "rb");

		if (!in) {
			fprintf(stderr, "sgxemu-dis1: %s: %s\n", argv[i], strerror(errno));
			st.errors++;
			continue;
		}
		if (hex)
			disasm_hex(&st, argv[i], in);
		else
			disasm_bin(&st, argv[i], in);
		fclose(in);
	}
	return st.errors ? 1 : 0;
}
