/*
 * SPDX-License-Identifier: MIT
 * Copyright © 2026 Andrew Haines
 */

/*
 * vkframes: checks of the frames the Vulkan driver saved (SGXV_FRAME_DUMP, binary P6 files
 * PREFIX-NNNN.ppm with NNNN the frame's number).
 *
 *   vkframes diff A.ppm B.ppm
 *      the pixels that differ, the largest channel difference, and how many of the differing
 *      pixels lie on an edge of A (a neighbor more than EDGE_DELTA away in some channel).
 *
 *   vkframes order REF TEST FIRST COUNT [REACH]
 *      geometry order. REF's frames are the reference sequence (a run that waits for every
 *      render: SGXV_DEBUG=sync), TEST's the run under test. Each frame of TEST is compared with
 *      REF's frames within REACH of its own number (default ORDER_REACH_DEFAULT); the one with
 *      the smallest sum of differences is the matrix it was drawn with. vkcube turns the cube a
 *      fixed angle a frame, so a frame that best matches another number was drawn with another
 *      frame's matrix (a uniform buffer read late or overwritten, push constants captured late).
 *      The steps between the matched numbers are the cube's rotation a frame in frames: steps
 *      back, steps off the mean by more than ORDER_STEP_SLACK, and frames matched elsewhere are
 *      counted. Last line: "order: N frames, M matched elsewhere, B back, O off the mean, ..."
 *
 *   vkframes static PREFIX FIRST COUNT
 *      geometric precision: a scene that does not move (vkcube with VKCUBE_SPIN=0) drawn again
 *      should come out the same. Each frame against the one before: the pixels that changed and
 *      how many of them lie on an edge (precision noise in the edges' coverage), and the pixels
 *      that changed in any pair. Last line: "static: N pairs, P pairs changed, ...".
 *
 * Missing frame files are skipped (an order run's last images are never saved).
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PPM_CHANNELS        3
#define PPM_MAXVAL          255
#define PATH_MAX_LEN        1024
#define FRAME_DIGITS_FORMAT "%s-%04u.ppm"
#define EDGE_DELTA          24
#define ORDER_REACH_DEFAULT 4
#define ORDER_REACH_MAX     64
#define ORDER_STEP_SLACK    0.5
/* a match no better than this fraction of the next best is called ambiguous */
#define ORDER_AMBIGUOUS_RATIO 0.9

struct img {
   unsigned w, h;
   uint8_t *px;
};

static int
img_read(const char *path, struct img *im)
{
   FILE *f = fopen(path, "rb");
   unsigned maxval;

   if (!f)
      return -1;
   if (fscanf(f, "P6 %u %u %u", &im->w, &im->h, &maxval) != 3 || maxval != PPM_MAXVAL ||
       fgetc(f) == EOF) {
      fclose(f);
      fprintf(stderr, "%s: not a P6 ppm with maxval %d\n", path, PPM_MAXVAL);
      return -2;
   }
   size_t n = (size_t)im->w * im->h * PPM_CHANNELS;

   im->px = malloc(n);
   if (!im->px || fread(im->px, 1, n, f) != n) {
      fclose(f);
      free(im->px);
      im->px = NULL;
      fprintf(stderr, "%s: short\n", path);
      return -2;
   }
   fclose(f);
   return 0;
}

static int
frame_read(const char *prefix, unsigned n, struct img *im)
{
   char path[PATH_MAX_LEN];

   snprintf(path, sizeof(path), FRAME_DIGITS_FORMAT, prefix, n);
   return img_read(path, im);
}

static int
chan_delta(const uint8_t *a, const uint8_t *b)
{
   int m = 0;

   for (int c = 0; c < PPM_CHANNELS; c++) {
      int d = abs((int)a[c] - (int)b[c]);

      if (d > m)
         m = d;
   }
   return m;
}

/* whether pixel (x, y) of a has a 4-neighbor more than EDGE_DELTA away */
static int
on_edge(const struct img *a, unsigned x, unsigned y)
{
   static const int dx[] = {1, -1, 0, 0}, dy[] = {0, 0, 1, -1};
   const uint8_t *p = a->px + ((size_t)y * a->w + x) * PPM_CHANNELS;

   for (int k = 0; k < 4; k++) {
      long nx = (long)x + dx[k], ny = (long)y + dy[k];

      if (nx < 0 || ny < 0 || nx >= (long)a->w || ny >= (long)a->h)
         continue;
      if (chan_delta(p, a->px + ((size_t)ny * a->w + (size_t)nx) * PPM_CHANNELS) > EDGE_DELTA)
         return 1;
   }
   return 0;
}

struct diff {
   unsigned long changed, edge;
   int max;
   uint64_t sad;
};

static int
diff(const struct img *a, const struct img *b, struct diff *d, uint8_t *mark)
{
   memset(d, 0, sizeof(*d));
   if (a->w != b->w || a->h != b->h)
      return -1;
   for (unsigned y = 0; y < a->h; y++)
      for (unsigned x = 0; x < a->w; x++) {
         size_t i = (size_t)y * a->w + x;
         const uint8_t *p = a->px + i * PPM_CHANNELS, *q = b->px + i * PPM_CHANNELS;
         int m = chan_delta(p, q);

         for (int c = 0; c < PPM_CHANNELS; c++)
            d->sad += (uint64_t)abs((int)p[c] - (int)q[c]);
         if (!m)
            continue;
         d->changed++;
         if (m > d->max)
            d->max = m;
         if (on_edge(a, x, y))
            d->edge++;
         if (mark)
            mark[i] = 1;
      }
   return 0;
}

static int
cmd_diff(const char *pa, const char *pb)
{
   struct img a = {0}, b = {0};
   struct diff d;

   if (img_read(pa, &a) || img_read(pb, &b)) {
      fprintf(stderr, "cannot read %s or %s\n", pa, pb);
      return 2;
   }
   if (diff(&a, &b, &d, NULL)) {
      fprintf(stderr, "sizes differ: %ux%u, %ux%u\n", a.w, a.h, b.w, b.h);
      return 2;
   }
   printf("diff: %lu of %lu pixels differ, largest channel difference %d, %lu on an edge\n",
          d.changed, (unsigned long)a.w * a.h, d.max, d.edge);
   free(a.px);
   free(b.px);
   return d.changed ? 1 : 0;
}

static int
cmd_order(const char *ref, const char *test, unsigned first, unsigned count, unsigned reach)
{
   unsigned frames = 0, elsewhere = 0, back = 0, off = 0, ambiguous = 0, steps = 0;
   long prev = -1;
   double step_sum = 0.0;
   long *matched = calloc(count, sizeof(*matched));

   if (!matched)
      return 2;
   if (reach > ORDER_REACH_MAX)
      reach = ORDER_REACH_MAX;
   for (unsigned k = 0; k < count; k++) {
      const unsigned n = first + k;
      struct img t = {0};

      matched[k] = -1;
      if (frame_read(test, n, &t))
         continue;
      long best = -1;
      uint64_t best_sad = UINT64_MAX, next_sad = UINT64_MAX, own_sad = UINT64_MAX;
      for (long m = (long)n - (long)reach; m <= (long)(n + reach); m++) {
         struct img r = {0};
         struct diff d;

         if (m < 0 || frame_read(ref, (unsigned)m, &r))
            continue;
         if (!diff(&r, &t, &d, NULL)) {
            if (m == (long)n)
               own_sad = d.sad;
            if (d.sad < best_sad) {
               next_sad = best_sad;
               best_sad = d.sad;
               best = m;
            } else if (d.sad < next_sad) {
               next_sad = d.sad;
            }
         }
         free(r.px);
      }
      free(t.px);
      if (best < 0)
         continue;
      frames++;
      matched[k] = best;
      const int amb = next_sad != UINT64_MAX && best_sad > ORDER_AMBIGUOUS_RATIO * next_sad;

      ambiguous += amb;
      if (best != (long)n)
         elsewhere++;
      printf("frame %u: drawn as %ld%s%s, difference %llu (own %llu)\n", n, best,
             best != (long)n ? " ELSEWHERE" : "", amb ? " (ambiguous)" : "",
             (unsigned long long)best_sad, (unsigned long long)own_sad);
      if (prev >= 0) {
         step_sum += (double)(best - prev);
         steps++;
      }
      prev = best;
   }
   const double mean = steps ? step_sum / steps : 0.0;

   prev = -1;
   for (unsigned k = 0; k < count; k++) {
      if (matched[k] < 0)
         continue;
      if (prev >= 0) {
         const double s = (double)(matched[k] - prev);

         if (s < 0)
            back++;
         if (s - mean > ORDER_STEP_SLACK || mean - s > ORDER_STEP_SLACK)
            off++;
      }
      prev = matched[k];
   }
   free(matched);
   printf("order: %u frames, %u matched elsewhere, %u back, %u off the mean, %u ambiguous, "
          "mean step %.3f frames\n",
          frames, elsewhere, back, off, ambiguous, mean);
   return frames && !elsewhere && !back ? 0 : 1;
}

static int
cmd_static(const char *prefix, unsigned first, unsigned count)
{
   struct img prev = {0};
   uint8_t *mark = NULL;
   unsigned pairs = 0, changed_pairs = 0;
   unsigned long changed = 0, edge = 0;
   int max = 0;
   int have = 0;

   for (unsigned k = 0; k < count; k++) {
      struct img cur = {0};
      struct diff d;

      if (frame_read(prefix, first + k, &cur)) {
         continue;
      }
      if (have) {
         if (!mark)
            mark = calloc((size_t)cur.w * cur.h, 1);
         if (!mark || diff(&prev, &cur, &d, mark)) {
            fprintf(stderr, "frame %u: size differs or no memory\n", first + k);
            free(cur.px);
            continue;
         }
         pairs++;
         changed_pairs += d.changed != 0;
         changed += d.changed;
         edge += d.edge;
         if (d.max > max)
            max = d.max;
         printf("frame %u against the one before: %lu pixels changed, %lu on an edge, largest %d\n",
                first + k, d.changed, d.edge, d.max);
         free(prev.px);
      }
      prev = cur;
      have = 1;
   }
   unsigned long ever = 0;

   if (mark)
      for (size_t i = 0; i < (size_t)prev.w * prev.h; i++)
         ever += mark[i];
   printf("static: %u pairs, %u pairs changed, %lu pixel changes (%lu on an edge), %lu pixels "
          "changed in some pair, largest channel difference %d\n",
          pairs, changed_pairs, changed, edge, ever, max);
   free(prev.px);
   free(mark);
   return pairs && !changed_pairs ? 0 : 1;
}

static unsigned
num(const char *s)
{
   char *end;
   unsigned long v;

   errno = 0;
   v = strtoul(s, &end, 0);
   if (errno || *end) {
      fprintf(stderr, "not a number: %s\n", s);
      exit(2);
   }
   return (unsigned)v;
}

int
main(int argc, char **argv)
{
   if (argc == 4 && !strcmp(argv[1], "diff"))
      return cmd_diff(argv[2], argv[3]);
   if ((argc == 6 || argc == 7) && !strcmp(argv[1], "order"))
      return cmd_order(argv[2], argv[3], num(argv[4]), num(argv[5]),
                       argc == 7 ? num(argv[6]) : ORDER_REACH_DEFAULT);
   if (argc == 5 && !strcmp(argv[1], "static"))
      return cmd_static(argv[2], num(argv[3]), num(argv[4]));
   fprintf(stderr, "usage: vkframes diff A.ppm B.ppm\n"
                   "       vkframes order REF TEST FIRST COUNT [REACH]\n"
                   "       vkframes static PREFIX FIRST COUNT\n");
   return 2;
}
