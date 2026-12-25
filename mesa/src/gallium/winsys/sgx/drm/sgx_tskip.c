/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/* SGX_TSKIP's per-draw change tracking (sgx_tskip.h) */

#include "sgx_tskip.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* the arena's first size, in words; it doubles */
#define TSKIP_ARENA_WORDS_MIN 4096u
/* draws a frame, to start; doubles */
#define TSKIP_DRAWS_MIN       64u
#define TSKIP_NS_PER_S        1000000000ull
/* the CSV's path, <prefix>.<pid>.csv, at most */
#define TSKIP_CSV_PATH_BYTES  512u
/* how much the draws and the arena grow when full */
#define TSKIP_GROWTH          2u

struct tskip_draw {
   uint32_t off, words; /* in the arena; words 0: no signature (changed) */
   uint32_t pds[SGXWS_TSKIP_PDS_WORDS];
   uint64_t ns;
};

/* a frame's draws and their signatures */
struct tskip_frame {
   struct tskip_draw *draws;
   unsigned n, cap;
   uint32_t *arena;
   unsigned used, arena_cap;
};

/* a target's last frame */
struct tskip_target {
   bool valid;
   uint32_t seq;
   struct sgxws_tskip_frame_key key;
   struct tskip_frame f;
};

struct sgxws_tskip {
   FILE *csv;
   uint32_t pid, seq;
   struct tskip_frame cur;
   struct tskip_target targets[SGXWS_TSKIP_TARGETS_MAX];
};

static uint64_t
tskip_now_ns(void)
{
   struct timespec ts;

   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * TSKIP_NS_PER_S + ts.tv_nsec;
}

struct sgxws_tskip *
sgxws_tskip_create_for(FILE *csv, uint32_t pid)
{
   struct sgxws_tskip *t = calloc(1, sizeof(*t));

   if (!t)
      return NULL;
   t->csv = csv;
   t->pid = pid;
   if (csv)
      fprintf(csv, "pid,seq,prev_seq,target,width,height,load,draws,unchanged,history,"
                   "sig_ns,cmp_ns\n");
   return t;
}

struct sgxws_tskip *
sgxws_tskip_create(void)
{
   const char *prefix = getenv(SGXWS_TSKIP_ENV);
   char path[TSKIP_CSV_PATH_BYTES];
   FILE *csv;

   if (!prefix || !*prefix)
      return NULL;
   snprintf(path, sizeof(path), "%s.%d.csv", prefix, (int)getpid());
   csv = fopen(path, "w");
   if (!csv)
      return NULL;
   setvbuf(csv, NULL, _IOLBF, 0);
   return sgxws_tskip_create_for(csv, (uint32_t)getpid());
}

static void
frame_free(struct tskip_frame *f)
{
   free(f->draws);
   free(f->arena);
   memset(f, 0, sizeof(*f));
}

void
sgxws_tskip_destroy(struct sgxws_tskip *t)
{
   if (!t)
      return;
   frame_free(&t->cur);
   for (unsigned i = 0; i < SGXWS_TSKIP_TARGETS_MAX; i++)
      frame_free(&t->targets[i].f);
   if (t->csv)
      fclose(t->csv);
   free(t);
}

void
sgxws_tskip_draw(struct sgxws_tskip *t, unsigned index, const uint32_t *sig,
                 unsigned words, uint64_t sig_ns, const uint32_t pds[SGXWS_TSKIP_PDS_WORDS])
{
   struct tskip_frame *f = &t->cur;

   if (!index) {
      f->n = 0;
      f->used = 0;
   }
   if (index != f->n)
      return; /* not in order: the frame's records are the draws before it */
   if (f->n == f->cap) {
      unsigned cap = f->cap ? TSKIP_GROWTH * f->cap : TSKIP_DRAWS_MIN;
      struct tskip_draw *d = realloc(f->draws, cap * sizeof(*d));

      if (!d)
         return;
      f->draws = d;
      f->cap = cap;
   }
   if (sig && words && words <= SGXWS_TSKIP_SIG_WORDS_MAX && f->used + words > f->arena_cap) {
      unsigned cap = f->arena_cap ? f->arena_cap : TSKIP_ARENA_WORDS_MIN;
      uint32_t *a;

      while (cap < f->used + words)
         cap *= TSKIP_GROWTH;
      a = realloc(f->arena, cap * sizeof(*a));
      if (a) {
         f->arena = a;
         f->arena_cap = cap;
      }
   }
   struct tskip_draw *d = &f->draws[f->n++];

   *d = (struct tskip_draw){.ns = sig_ns};
   if (pds)
      memcpy(d->pds, pds, sizeof(d->pds));
   if (sig && words && words <= SGXWS_TSKIP_SIG_WORDS_MAX && f->used + words <= f->arena_cap &&
       !(sig[SGXWS_TSKIP_SIG_FLAGS_WORD] & SGXWS_TSKIP_SIG_UNKNOWN_FLAG)) {
      memcpy(f->arena + f->used, sig, words * sizeof(*sig));
      d->off = f->used;
      d->words = words;
      f->used += words;
   }
}

/* the target's slot: its own, else the oldest */
static struct tskip_target *
target_slot(struct sgxws_tskip *t, const struct sgxws_tskip_frame_key *key, bool *found)
{
   struct tskip_target *old = &t->targets[0];

   for (unsigned i = 0; i < SGXWS_TSKIP_TARGETS_MAX; i++) {
      struct tskip_target *g = &t->targets[i];

      if (g->valid && g->key.target == key->target) {
         *found = true;
         return g;
      }
      if (!g->valid || (old->valid && g->seq < old->seq))
         old = g;
   }
   *found = false;
   return old;
}

static bool
draw_same(const struct tskip_frame *a, unsigned i, const struct tskip_frame *b, unsigned j)
{
   const struct tskip_draw *x = &a->draws[i], *y = &b->draws[j];

   return x->words && x->words == y->words &&
          !memcmp(a->arena + x->off, b->arena + y->off, x->words * sizeof(uint32_t));
}

unsigned
sgxws_tskip_frame(struct sgxws_tskip *t, const struct sgxws_tskip_frame_key *key,
                  unsigned n_draws, uint32_t *trailer, uint8_t *changed)
{
   uint64_t t0 = tskip_now_ns(), sig_ns = 0;
   struct tskip_frame *f = &t->cur;
   bool found;
   struct tskip_target *g = target_slot(t, key, &found);
   bool history = found && !memcmp(&g->key, key, sizeof(*key));
   unsigned unchanged = 0;
   uint32_t prev_seq = found ? g->seq : 0;

   if (f->n < n_draws) /* draws not recorded: no signature, changed */
      for (unsigned i = f->n; i < n_draws; i++)
         sgxws_tskip_draw(t, i, NULL, 0, 0, NULL);
   t->seq++;
   if (trailer) {
      trailer[SGXWS_TSKIP_TR_MAGIC0] = SGXWS_TSKIP_MAGIC0_RAW;
      trailer[SGXWS_TSKIP_TR_MAGIC1] = SGXWS_TSKIP_MAGIC1_RAW;
      trailer[SGXWS_TSKIP_TR_VERSION] = SGXWS_TSKIP_VERSION_VAL;
      trailer[SGXWS_TSKIP_TR_WORDS] = SGXWS_TSKIP_TRAILER_WORDS(n_draws);
      trailer[SGXWS_TSKIP_TR_PID] = t->pid;
      trailer[SGXWS_TSKIP_TR_SEQ] = t->seq;
      trailer[SGXWS_TSKIP_TR_PREV_SEQ] = prev_seq;
      trailer[SGXWS_TSKIP_TR_TARGET] = key->target;
      trailer[SGXWS_TSKIP_TR_SIZE] = key->width << SGXWS_TSKIP_TR_SIZE_WIDTH_SHIFT | key->height;
      trailer[SGXWS_TSKIP_TR_FLAGS] = history ? SGXWS_TSKIP_TR_FLAGS_HISTORY_FLAG : 0;
      trailer[SGXWS_TSKIP_TR_N_DRAWS] = n_draws;
   }
   for (unsigned i = 0; i < n_draws && i < f->n; i++) {
      bool same = history && i < g->f.n && draw_same(f, i, &g->f, i);

      unchanged += same;
      sig_ns += f->draws[i].ns;
      if (changed)
         changed[i] = !same;
      if (trailer) {
         uint32_t *w = trailer + SGXWS_TSKIP_TR_HEADER_WORDS + i * SGXWS_TSKIP_DR_WORDS;

         w[SGXWS_TSKIP_DR_CHANGED] = !same;
         w[SGXWS_TSKIP_DR_PDS_SECONDARY] = f->draws[i].pds[SGXWS_TSKIP_PDS_SECONDARY];
         w[SGXWS_TSKIP_DR_PDS_PCTL] = f->draws[i].pds[SGXWS_TSKIP_PDS_PCTL];
         w[SGXWS_TSKIP_DR_PDS_PRIMARY] = f->draws[i].pds[SGXWS_TSKIP_PDS_PRIMARY];
      }
   }
   /* this frame is the target's last now: the two frames' storage swapped */
   struct tskip_frame old = g->f;

   g->f = *f;
   g->f.n = n_draws < f->n ? n_draws : f->n;
   *f = old;
   f->n = 0;
   f->used = 0;
   g->valid = true;
   g->seq = t->seq;
   g->key = *key;

   uint64_t cmp_ns = tskip_now_ns() - t0;

   if (t->csv)
      fprintf(t->csv, "%u,%u,%u,0x%08x,%u,%u,%u,%u,%u,%u,%llu,%llu\n", t->pid, t->seq, prev_seq,
              key->target, key->width, key->height, key->load, n_draws, unchanged, history,
              (unsigned long long)sig_ns, (unsigned long long)cmp_ns);
   return unchanged;
}
