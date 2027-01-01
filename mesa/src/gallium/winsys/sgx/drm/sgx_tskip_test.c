/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/* SGX_TSKIP's change tracking (sgx_tskip.c) on replayed draw sequences: a swapchain of
 * targets, draws that change and don't, a changed clear, a draw with an input that can't be
 * followed, a frame with fewer draws. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sgx_tskip.h"

#define TARGET_A      0x10000000u
#define TARGET_B      0x20000000u
#define TARGET_C      0x30000000u
#define WIDTH         800u
#define HEIGHT        600u
#define SIG_WORDS     6u
#define DRAWS_MAX     8u
#define PID           1234u
#define CLEAR_COLOR  0xff102030u
#define CLEAR_OTHER   0xff405060u

static int failures;

#define CHECK(cond, ...)                                                                           \
   do {                                                                                            \
      if (!(cond)) {                                                                               \
         fprintf(stderr, "FAIL line %d: ", __LINE__);                                             \
         fprintf(stderr, __VA_ARGS__);                                                            \
         fprintf(stderr, "\n");                                                                   \
         failures++;                                                                               \
      }                                                                                            \
   } while (0)

/* a draw's signature: the flags, then words from its number and a value */
static void
sig(uint32_t *w, unsigned draw, uint32_t value, bool unknown)
{
   w[SGXWS_TSKIP_SIG_FLAGS_WORD] = unknown ? SGXWS_TSKIP_SIG_UNKNOWN_FLAG : 0;
   for (unsigned i = 1; i < SIG_WORDS; i++)
      w[i] = draw * 1000u + i + value;
}

struct frame_out {
   unsigned unchanged;
   uint8_t changed[DRAWS_MAX];
   uint32_t trailer[SGXWS_TSKIP_TRAILER_WORDS(DRAWS_MAX)];
};

/* one frame of n draws into target; values[i] is draw i's value (~0u: unknown) */
static void
frame(struct sgxws_tskip *t, uint32_t target, uint32_t clear, unsigned n, const uint32_t *values,
      struct frame_out *o)
{
   uint32_t w[SIG_WORDS], pds[SGXWS_TSKIP_PDS_WORDS];
   struct sgxws_tskip_frame_key key = {
      .target = target, .width = WIDTH, .height = HEIGHT, .stride = WIDTH, .clear_argb = clear,
   };

   for (unsigned i = 0; i < n; i++) {
      sig(w, i, values[i], values[i] == ~0u);
      pds[SGXWS_TSKIP_PDS_SECONDARY] = 0x100 + i, pds[SGXWS_TSKIP_PDS_PCTL] = 0x200 + i, pds[SGXWS_TSKIP_PDS_PRIMARY] = 0x300 + i;
      sgxws_tskip_draw(t, i, w, SIG_WORDS, 10, pds);
   }
   memset(o, 0, sizeof(*o));
   o->unchanged = sgxws_tskip_frame(t, &key, n, o->trailer, o->changed);
}

static uint32_t
tr_draw(const struct frame_out *o, unsigned i, unsigned word)
{
   return o->trailer[SGXWS_TSKIP_TR_HEADER_WORDS + i * SGXWS_TSKIP_DR_WORDS + word];
}

int
main(void)
{
   struct sgxws_tskip *t = sgxws_tskip_create_for(NULL, PID);
   const uint32_t same[] = {1, 2, 3};
   const uint32_t moved[] = {1, 2, 4};
   const uint32_t unknown[] = {1, ~0u, 3};
   struct frame_out o;

   if (!t)
      return 1;

   /* the first frame into A: nothing to compare with */
   frame(t, TARGET_A, CLEAR_COLOR, 3, same, &o);
   CHECK(o.unchanged == 0, "first frame: %u unchanged", o.unchanged);
   CHECK(o.trailer[SGXWS_TSKIP_TR_MAGIC0] == SGXWS_TSKIP_MAGIC0_RAW &&
         o.trailer[SGXWS_TSKIP_TR_MAGIC1] == SGXWS_TSKIP_MAGIC1_RAW, "magic");
   CHECK(o.trailer[SGXWS_TSKIP_TR_WORDS] == SGXWS_TSKIP_TRAILER_WORDS(3), "trailer words");
   CHECK(o.trailer[SGXWS_TSKIP_TR_SEQ] == 1 && o.trailer[SGXWS_TSKIP_TR_PREV_SEQ] == 0,
         "seq %u prev %u", o.trailer[SGXWS_TSKIP_TR_SEQ], o.trailer[SGXWS_TSKIP_TR_PREV_SEQ]);
   CHECK(!(o.trailer[SGXWS_TSKIP_TR_FLAGS] & SGXWS_TSKIP_TR_FLAGS_HISTORY_FLAG), "no history");
   CHECK(o.trailer[SGXWS_TSKIP_TR_PID] == PID && o.trailer[SGXWS_TSKIP_TR_TARGET] == TARGET_A &&
         o.trailer[SGXWS_TSKIP_TR_SIZE] == (WIDTH << SGXWS_TSKIP_TR_SIZE_WIDTH_SHIFT | HEIGHT), "pid, target, size");
   CHECK(tr_draw(&o, 2, SGXWS_TSKIP_DR_PDS_PRIMARY) == 0x302, "marker words");

   /* a swapchain: B, C, then A again with the same draws */
   frame(t, TARGET_B, CLEAR_COLOR, 3, same, &o);
   CHECK(o.unchanged == 0, "B's first frame: %u", o.unchanged);
   frame(t, TARGET_C, CLEAR_COLOR, 3, same, &o);
   frame(t, TARGET_A, CLEAR_COLOR, 3, same, &o);
   CHECK(o.unchanged == 3, "A again: %u unchanged", o.unchanged);
   CHECK(o.trailer[SGXWS_TSKIP_TR_PREV_SEQ] == 1 && o.trailer[SGXWS_TSKIP_TR_SEQ] == 4,
         "A's previous frame is seq 1: %u", o.trailer[SGXWS_TSKIP_TR_PREV_SEQ]);
   CHECK(o.trailer[SGXWS_TSKIP_TR_FLAGS] & SGXWS_TSKIP_TR_FLAGS_HISTORY_FLAG, "history");

   /* B with draw 2 changed */
   frame(t, TARGET_B, CLEAR_COLOR, 3, moved, &o);
   CHECK(o.unchanged == 2 && o.changed[2] && !o.changed[0] && !o.changed[1],
         "B, draw 2 moved: %u unchanged", o.unchanged);
   CHECK(tr_draw(&o, 2, SGXWS_TSKIP_DR_CHANGED) == 1 && tr_draw(&o, 0, SGXWS_TSKIP_DR_CHANGED) == 0,
         "trailer's changed flags");
   /* and the same again: compared with the moved frame, unchanged */
   frame(t, TARGET_B, CLEAR_COLOR, 3, moved, &o);
   CHECK(o.unchanged == 3, "B again: %u", o.unchanged);

   /* a changed clear: every draw changed, no history */
   frame(t, TARGET_A, CLEAR_OTHER, 3, same, &o);
   CHECK(o.unchanged == 0, "new clear: %u", o.unchanged);
   CHECK(!(o.trailer[SGXWS_TSKIP_TR_FLAGS] & SGXWS_TSKIP_TR_FLAGS_HISTORY_FLAG), "new clear: no history");
   frame(t, TARGET_A, CLEAR_OTHER, 3, same, &o);
   CHECK(o.unchanged == 3, "clear kept: %u", o.unchanged);

   /* an input that can't be followed: that draw changed, every time */
   frame(t, TARGET_A, CLEAR_OTHER, 3, unknown, &o);
   CHECK(o.unchanged == 2 && o.changed[1], "unknown: %u", o.unchanged);
   frame(t, TARGET_A, CLEAR_OTHER, 3, unknown, &o);
   CHECK(o.unchanged == 2 && o.changed[1], "unknown again: %u", o.unchanged);

   /* fewer draws, then more: the missing ones changed */
   frame(t, TARGET_C, CLEAR_COLOR, 2, same, &o);
   CHECK(o.unchanged == 2, "C with 2 draws: %u", o.unchanged);
   frame(t, TARGET_C, CLEAR_COLOR, 3, same, &o);
   CHECK(o.unchanged == 2 && o.changed[2], "C with 3 draws: %u", o.unchanged);

   /* a frame of draws not recorded in order: those after the gap have no signature */
   {
      uint32_t w[SIG_WORDS];
      struct sgxws_tskip_frame_key key = {
         .target = TARGET_C, .width = WIDTH, .height = HEIGHT, .stride = WIDTH,
         .clear_argb = CLEAR_COLOR,
      };

      sig(w, 0, same[0], false);
      sgxws_tskip_draw(t, 0, w, SIG_WORDS, 0, NULL);
      sig(w, 2, same[2], false);
      sgxws_tskip_draw(t, 2, w, SIG_WORDS, 0, NULL);
      CHECK(sgxws_tskip_frame(t, &key, 3, NULL, o.changed) == 1 && o.changed[1] && o.changed[2],
            "a gap: draws after it changed");
   }

   sgxws_tskip_destroy(t);
   if (failures)
      fprintf(stderr, "%d failures\n", failures);
   else
      printf("sgx_tskip: all checks passed\n");
   return failures ? 1 : 0;
}
