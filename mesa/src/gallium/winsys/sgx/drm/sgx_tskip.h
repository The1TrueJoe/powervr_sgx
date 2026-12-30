/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * SGX_TSKIP=<csv prefix>: a measurement of tile skipping, off by default. Nothing it does
 * changes what is rendered.
 *
 * Per draw the driver hands the winsys a signature: the words that say what the draw
 * renders (its programs, its uniform values, its buffers' and textures' write counts, its
 * render state), never its vertex data. At the frame's build each draw is compared with
 * the draw of the same number in the last frame rendered into the same target (the
 * target's previous contents, which a skipped tile would keep): changed or unchanged. The
 * result goes to a per-process CSV (<prefix>.<pid>.csv) and, for the kernel's tile walk
 * (the module's sgx544_tskip), into a trailer after the frame's VDM stream, past its end
 * word, where the TA never reads.
 */
#ifndef SGX_TSKIP_H
#define SGX_TSKIP_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#define SGXWS_TSKIP_ENV               "SGX_TSKIP"
/* a draw's signature, at most (past it the draw counts as changed) */
#define SGXWS_TSKIP_SIG_WORDS_MAX     2048u
/* the signature's first word: its flags */
#define SGXWS_TSKIP_SIG_FLAGS_WORD    0u
/* an input the signature can't follow (user arrays or indices, a copy of client vertices,
 * a signature too long): the draw is changed every frame */
#define SGXWS_TSKIP_SIG_UNKNOWN_SHIFT 0
#define SGXWS_TSKIP_SIG_UNKNOWN_FLAG  (1u << SGXWS_TSKIP_SIG_UNKNOWN_SHIFT)
/* the targets whose last frame is kept */
#define SGXWS_TSKIP_TARGETS_MAX       16u

/* The trailer (u32 words), after the VDM stream's end word: the kernel looks for the two
 * magic words in the SGXWS_TSKIP_TRAILER_SEARCH_WORDS words from the closing kick's start
 * (its terminate frame and end word come first). */
#define SGXWS_TSKIP_MAGIC0_RAW        0x50494b53u /* "SKIP" */
#define SGXWS_TSKIP_MAGIC1_RAW        0x31544b53u
#define SGXWS_TSKIP_VERSION_VAL       1u
#define SGXWS_TSKIP_TRAILER_SEARCH_WORDS 64u
enum sgxws_tskip_trailer_word {
   SGXWS_TSKIP_TR_MAGIC0,
   SGXWS_TSKIP_TR_MAGIC1,
   SGXWS_TSKIP_TR_VERSION,
   SGXWS_TSKIP_TR_WORDS,    /* the trailer's words, these included */
   SGXWS_TSKIP_TR_PID,
   SGXWS_TSKIP_TR_SEQ,      /* this process's frame number, from 1 */
   SGXWS_TSKIP_TR_PREV_SEQ, /* the last frame into the same target (0: none) */
   SGXWS_TSKIP_TR_TARGET,   /* the target's device address */
   SGXWS_TSKIP_TR_SIZE,     /* width << 16 | height */
   SGXWS_TSKIP_TR_FLAGS,    /* SGXWS_TSKIP_TR_FLAGS_* */
   SGXWS_TSKIP_TR_N_DRAWS,
   SGXWS_TSKIP_TR_HEADER_WORDS,
};
/* the previous frame is comparable: the same target, size, background and clear */
#define SGXWS_TSKIP_TR_FLAGS_HISTORY_SHIFT 0
#define SGXWS_TSKIP_TR_FLAGS_HISTORY_FLAG  (1u << SGXWS_TSKIP_TR_FLAGS_HISTORY_SHIFT)
/* per draw: changed (0/1), then the object's PDS words (secondary, pixel control, primary),
 * which mark the draw's objects in the parameter buffer if the TA keeps them there */
enum sgxws_tskip_draw_word {
   SGXWS_TSKIP_DR_CHANGED,
   SGXWS_TSKIP_DR_PDS_SECONDARY,
   SGXWS_TSKIP_DR_PDS_PCTL,
   SGXWS_TSKIP_DR_PDS_PRIMARY,
   SGXWS_TSKIP_DR_WORDS,
};
#define SGXWS_TSKIP_TRAILER_WORDS(n) (SGXWS_TSKIP_TR_HEADER_WORDS + (n) * SGXWS_TSKIP_DR_WORDS)
/* SGXWS_TSKIP_TR_SIZE: the width in the high half, the height in the low */
#define SGXWS_TSKIP_TR_SIZE_WIDTH_SHIFT 16

/* an object's PDS words as sgxws_tskip_draw takes them, in the trailer's order */
enum sgxws_tskip_pds_word {
   SGXWS_TSKIP_PDS_SECONDARY,
   SGXWS_TSKIP_PDS_PCTL,
   SGXWS_TSKIP_PDS_PRIMARY,
   SGXWS_TSKIP_PDS_WORDS,
};

/* What makes a frame comparable with the one before it in the same target: any change
 * here dirties every tile */
struct sgxws_tskip_frame_key {
   uint32_t target, width, height, stride;
   uint32_t load;       /* the background loads the target, else clears it */
   uint32_t clear_argb; /* the clear's color */
   uint32_t clear_depth_bits, depth_write;
};

struct sgxws_tskip;

/* The state, or NULL when SGX_TSKIP is not set */
struct sgxws_tskip *sgxws_tskip_create(void);
/* With csv NULL nothing is written (the unit test) */
struct sgxws_tskip *sgxws_tskip_create_for(FILE *csv, uint32_t pid);
void sgxws_tskip_destroy(struct sgxws_tskip *t);

/* Draw @index of the frame being recorded (index 0 starts a frame): its signature (NULL:
 * changed), the driver's ns building it, its object PDS words */
void sgxws_tskip_draw(struct sgxws_tskip *t, unsigned index, const uint32_t *sig,
                      unsigned words, uint64_t sig_ns, const uint32_t pds[SGXWS_TSKIP_PDS_WORDS]);

/* The frame's build: each of its @n_draws draws compared with the target's last frame,
 * which it then replaces. The trailer into @trailer (SGXWS_TSKIP_TRAILER_WORDS(n_draws)),
 * one CSV line. Returns the draws unchanged; *@changed (may be NULL) gets a flag per draw. */
unsigned sgxws_tskip_frame(struct sgxws_tskip *t, const struct sgxws_tskip_frame_key *key,
                           unsigned n_draws, uint32_t *trailer, uint8_t *changed);

#endif
