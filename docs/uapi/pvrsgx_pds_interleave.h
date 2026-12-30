/* SPDX-License-Identifier: (GPL-2.0-only WITH Linux-syscall-note) OR MIT */
/* Copyright © 2026 Joseph Telaak */

/*
 * PDS data-segment interleave: where DS0[k] / DS1[k] land in the data segment.
 *
 * The PDS reads its data store in fixed blocks, and how DS0 and DS1 interleave
 * within a block is a per-core property:
 *
 *   - 2-dword interleave (PVRSGX_FEATURE_PDS_DATA_INTERLEAVE_2DWORDS, e.g.
 *     SGX545): two words at a time. Each 16-byte row is DS0 DS0 DS1 DS1, so
 *     DS0[k] is at (k>>1)*4 + (k&1) and DS1[k] is 2 words after.
 *   - 8-word interleave (no feature bit, e.g. SGX530): eight words at a time.
 *     Each 64-byte block is DS0[0..7] then DS1[0..7], so DS0[k] is at
 *     (k>>3)*16 + (k&7) and DS1[k] is 8 words after.
 *
 * The PDS instruction encodings and the USSE task words are identical across
 * both; only the byte placement of the data segment differs. A program packed
 * for the wrong interleave has its DOUTU/DOUTD launch sources land on the
 * cores's zero/other words -- on the SGX530 the state-emit DOUTU source (ds0[4])
 * falls on memory word 4 = 0, so the task launches at code base 0 and emits
 * nothing (docs/PDS.md "Program layout"; the §9 vlaunch and the 64x64 board
 * proof, 2026-11-13).
 *
 * Shared by the kernel driver (drm/powervr_sgx) and the frame generator
 * (tools/gen) so the two agree by construction rather than by a second
 * implementation.
 *
 * @reg: 0x00-0x3f selects DS0[reg]; 0x40-0x7f selects DS1[reg - 0x40].
 * @interleave_2dwords: nonzero for the 2-dword layout, zero for the 8-word one.
 *
 * Returns the 32-bit word index of that register within the data segment.
 */
#ifndef PVRSGX_PDS_INTERLEAVE_H
#define PVRSGX_PDS_INTERLEAVE_H

/* An operand's unified register number: 0x00-0x3f DS0, 0x40-0x7f DS1, 0x80 on inputs. */
#define PDS_INTERLEAVE_WORD_MASK	0x3fU
#define PDS_INTERLEAVE_DS1_BASE		0x40
#define PDS_INTERLEAVE_WORD_EVEN_MASK	0x1U	/* the word in its pair */

/* The 2-dword layout: rows of DS0 DS0 DS1 DS1. */
#define PDS_INTERLEAVE_2DWORDS_PER_ROW	2	/* DS0 words in a row */
#define PDS_INTERLEAVE_2DWORDS_ROW_WORDS 4	/* words in a row */
#define PDS_INTERLEAVE_2DWORDS_PAIR_LOG2	1	/* a row holds two words of each */
#define PDS_INTERLEAVE_2DWORDS_DS1_OFFSET 2	/* DS1 two words after DS0 */

/* The 8-word layout: blocks of DS0[0..7] then DS1[0..7]. */
#define PDS_INTERLEAVE_8WORDS_PER_BLOCK	8	/* DS0 words in a block */
#define PDS_INTERLEAVE_8WORDS_BLOCK_WORDS 16	/* words in a block */
#define PDS_INTERLEAVE_8WORDS_BLOCK_ROWS 4	/* 16-byte rows in a block */
#define PDS_INTERLEAVE_8WORDS_BLOCK_LOG2	3	/* a block holds eight words of each */
#define PDS_INTERLEAVE_8WORDS_DS1_OFFSET 8	/* DS1 eight words after DS0 */
#define PDS_INTERLEAVE_8WORDS_IN_BLOCK_MASK 0x7U

/* An operand's word inside DS0 or DS1, 0-0x3f; inputs (0x80 on) read DS0. */
static inline unsigned int pvrsgx_pds_ds_k(unsigned int reg)
{
	return reg & PDS_INTERLEAVE_WORD_MASK;
}

/* DS1's words start at 0x40; a DS1 operand's index is what is above it. */
static inline unsigned int pvrsgx_pds_ds_ds1(unsigned int reg)
{
	return reg >= PDS_INTERLEAVE_DS1_BASE ? 1u : 0u;
}

static inline unsigned int pvrsgx_pds_ds_word(unsigned int reg, int interleave_2dwords)
{
	unsigned int k = pvrsgx_pds_ds_k(reg), ds1 = pvrsgx_pds_ds_ds1(reg);

	if (interleave_2dwords)
		return (k >> PDS_INTERLEAVE_2DWORDS_PAIR_LOG2) *
		       PDS_INTERLEAVE_2DWORDS_ROW_WORDS +
		       ds1 * PDS_INTERLEAVE_2DWORDS_DS1_OFFSET +
		       (k & PDS_INTERLEAVE_WORD_EVEN_MASK);
	return (k >> PDS_INTERLEAVE_8WORDS_BLOCK_LOG2) * PDS_INTERLEAVE_8WORDS_BLOCK_WORDS +
	       ds1 * PDS_INTERLEAVE_8WORDS_DS1_OFFSET + (k & PDS_INTERLEAVE_8WORDS_IN_BLOCK_MASK);
}

/* 16-byte data rows a program of @n0 DS0 words and @n1 DS1 words occupies. */
static inline unsigned int pvrsgx_pds_ds_rows(unsigned int n0, unsigned int n1,
					      int interleave_2dwords)
{
	unsigned int n = n0 > n1 ? n0 : n1;
	unsigned int blocks = (n + PDS_INTERLEAVE_8WORDS_PER_BLOCK - 1) /
			      PDS_INTERLEAVE_8WORDS_PER_BLOCK;

	return interleave_2dwords ? (n + 1) / PDS_INTERLEAVE_2DWORDS_PER_ROW :
				    blocks * PDS_INTERLEAVE_8WORDS_BLOCK_ROWS;
}

#endif /* PVRSGX_PDS_INTERLEAVE_H */
