/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * Loops whose trip count differs between neighboring pixels.
 *
 * Each pixel runs a loop n times, where n depends on its position, and
 * writes the count it reached as red (and n as green). A pattern passes when
 * every pixel's count is its own n. When it doesn't, the counts and the map
 * of the first 32x8 pixels show what a branch does when its pixels disagree
 * (ISA.md, "A divergent branch": every pixel of a 2x2 quad follows one of
 * them). The compiler runs a loop with a bound to that bound for the whole
 * quad, so each pixel stops counting at its own n; `noquadloops` in
 * SGX_COMPILER_DEBUG turns that off. A loop without one (`while`) runs until
 * none of the quad's pixels does (`noanyloops` turns that off). The vs- shapes run the loop in the
 * vertex shader, one point per pixel.
 *
 * `sgx_divloop d` prints dFdx and dFdy of a value distinct at each pixel of
 * a 2x2 quad instead, to show which pixels a derivative reads.
 * `sgx_divloop g` with SGX_COMPILER_DEBUG=g17colour prints each pixel's g17
 * (the instance slots the loops above share their flags through);
 * `sgx_divloop x [1 [count]]` captures each vertex's through transform
 * feedback (with 1, the slot check, on count vertices).
 * `sgx_divloop b [frames]` times loops with a uniform count.
 *
 *   SGX_DEBUG=hangabort EGL_PLATFORM=surfaceless LD_LIBRARY_PATH=<lib> \
 *     ./sgx_divloop [pattern | d] [shape]
 *
 * A pattern of -1 runs them all; a shape name runs that shape alone.
 */

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define W 64
#define H 64

static const char *vs =
   "#version 300 es\n"
   "layout(location = 0) in vec4 a;\n"
   "void main() { gl_Position = a; }\n";

/* n(x, y) for each pattern */
#define NFUNC                                                                 \
   "int nof(int x, int y) {\n"                                                \
   "   if (pat == 0) return (x & 3) + 1;\n"                                   \
   "   if (pat == 1) return x == y ? 8 : 1;\n"                                \
   "   if (pat == 2) return x == y ? 1 : 8;\n"                                \
   "   if (pat == 3) return (x >> 3 & 1) != 0 ? 8 : 1;\n"                     \
   "   if (pat == 4) return (y >> 2 & 1) != 0 ? 8 : 1;\n"                     \
   "   if (pat == 5) return (x & 1) != 0 ? 8 : 1;\n"                          \
   "   if (pat == 6) return (y & 1) != 0 ? 8 : 1;\n"                          \
   "   return ((x & 15) == 0 && (y & 3) == 0) ? 8 : 1;\n"                     \
   "}\n"

/* the loops: each adds 1 to a, n times */
static const struct {
   const char *name, *loop;
   int vertex; /* run in the vertex shader, one point per pixel */
} shapes[] = {
   {"for", "for (int i = 0; i < n; i++) a += 1.0;", 0},
   /* a break in the middle of an endless loop */
   {"break",
    "int i = 0; while (true) { a += 1.0; i++; if (i >= n) break; }", 0},
   /* a constant bound and a break */
   {"bound",
    "for (int i = 0; i < 16; i++) { if (i >= n) break; a += 1.0; }", 0},
   /* a discard no pixel reaches while it runs */
   {"kill",
    "for (int i = 0; i < 16; i++) { if (i >= n) break; a += 1.0;"
    " if (i >= 7 && n < 8) discard; }", 0},
   /* no bound the compiler knows (zero is 0, but a uniform): the loop runs
    * until none of the quad's pixels does */
   {"while", "int m = n ^ zero, i = 0; while (i < m) { a += 1.0; i++; }", 0},
   {"vs-for", "for (int i = 0; i < n; i++) a += 1.0;", 1},
   {"vs-bound",
    "for (int i = 0; i < 16; i++) { if (i >= n) break; a += 1.0; }", 1},
   {"vs-while", "int m = n ^ zero, i = 0; while (i < m) { a += 1.0; i++; }",
    1},
};

static const char *fs_tmpl =
   "#version 300 es\n"
   "precision highp float;\n"
   "precision highp int;\n"
   "uniform int pat, zero;\n"
   "out vec4 c;\n" NFUNC
   "void main() {\n"
   "   ivec2 p = ivec2(gl_FragCoord.xy);\n"
   "   int n = nof(p.x, p.y);\n"
   "   float a = 0.0;\n"
   "   %s\n"
   "   c = vec4(a / 255.0, float(n) / 255.0, 0.0, 1.0);\n"
   "}\n";

/* a point at the center of pixel (x, y) for vertex y * W + x */
static const char *vs_tmpl =
   "#version 300 es\n"
   "precision highp float;\n"
   "precision highp int;\n"
   "uniform int pat, zero;\n"
   "flat out vec2 cv;\n" NFUNC
   "void main() {\n"
   "   int x = gl_VertexID %% 64, y = gl_VertexID / 64;\n"
   "   int n = nof(x, y);\n"
   "   float a = 0.0;\n"
   "   %s\n"
   "   cv = vec2(a, float(n)) / 255.0;\n"
   "   gl_Position = vec4((vec2(x, y) + 0.5) / 32.0 - 1.0, 0.0, 1.0);\n"
   "   gl_PointSize = 1.0;\n"
   "}\n";

static const char *fs_point =
   "#version 300 es\n"
   "precision highp float;\n"
   "flat in vec2 cv;\n"
   "out vec4 c;\n"
   "void main() { c = vec4(cv, 0.0, 1.0); }\n";

/* per-pixel derivatives: v = a distinct value per pixel; r = dFdx(v),
 * g = dFdy(v) (offset by 128), b = v */
static const char *fs_deriv =
   "#version 300 es\n"
   "precision highp float;\n"
   "out vec4 c;\n"
   "void main() {\n"
   "   ivec2 p = ivec2(gl_FragCoord.xy);\n"
   "   float v = float((p.x & 1) * 3 + (p.y & 1) * 17 + (p.x & p.y & 1) * 29 + (p.x >> 1 & 1) * 41 + (p.y >> 1 & 1) * 83);\n"
   "   c = vec4((dFdx(v) + 128.0) / 255.0, (dFdy(v) + 128.0) / 255.0, v / 255.0, 1.0);\n"
   "}\n";

static void
deriv(void)
{
   static unsigned char px[W * H * 4];

   glClearColor(0, 0, 0, 1);
   glClear(GL_COLOR_BUFFER_BIT);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
   /* the 4x4 pixels at (8..11, 8..11), GL y up: v, dx, dy */
   for (int y = 11; y >= 8; y--) {
      printf("  y%-2d", y);
      for (int x = 8; x < 12; x++) {
         unsigned char *q = &px[(y * W + x) * 4];
         printf("  v%3d dx%4d dy%4d", q[2], q[0] - 128, q[1] - 128);
      }
      printf("\n");
   }
}

static GLuint shader(GLenum type, const char *src);
static GLuint program(const char *v, const char *fs);

/* sgx_divloop b [frames [w]]: loops with a uniform count, which take no vote:
 * per frame 4096 points whose vertex shader loops n = 64 times, then the
 * surface with a fragment loop of n = 16; glFinish each frame. Prints the
 * median frame time.  With w, the fragment loop is a while whose count the
 * compiler can't prove uniform (n plus x & zero, zero = 0): every pixel runs
 * 16, but it takes the vote where fragment votes are on (fsanyloops), so
 * the two times show the vote's cost */
static const char *vs_bench = "#version 300 es\n"
                              "uniform int n;\n"
                              "out float v;\n"
                              "void main() {\n"
                              "   float a = 0.0;\n"
                              "   for (int i = 0; i < n; i++)\n"
                              "      a = a * 0.5 + float(i ^ gl_VertexID);\n"
                              "   v = a;\n"
                              "   gl_Position = vec4(float(gl_VertexID % 64) / 32.0 - 1.0,\n"
                              "                      float(gl_VertexID / 64) / 32.0 - 1.0,\n"
                              "                      0.0, 1.0);\n"
                              "   gl_PointSize = 1.0;\n"
                              "}\n";
static const char *fs_bench = "#version 300 es\n"
                              "precision highp float;\n"
                              "uniform int n;\n"
                              "out vec4 o;\n"
                              "void main() {\n"
                              "   float a = 0.0;\n"
                              "   for (int i = 0; i < n; i++)\n"
                              "      a = a * 0.5 + gl_FragCoord.x;\n"
                              "   o = vec4(fract(a), 0.0, 0.0, 1.0);\n"
                              "}\n";
static const char *fs_benchw =
   "#version 300 es\n"
   "precision highp float;\n"
   "uniform int n, zero;\n"
   "out vec4 o;\n"
   "void main() {\n"
   "   float a = 0.0;\n"
   "   int m = n + (int(gl_FragCoord.x) & zero), i = 0;\n"
   "   while (i < m) { a = a * 0.5 + gl_FragCoord.x; i++; }\n"
   "   o = vec4(fract(a), 0.0, 0.0, 1.0);\n"
   "}\n";
static const char *fs_benchpt = "#version 300 es\n"
                                "precision mediump float;\n"
                                "in float v;\n"
                                "out vec4 o;\n"
                                "void main() { o = vec4(fract(v)); }\n";

static int
cmp_double(const void *a, const void *b)
{
   double x = *(const double *)a, y = *(const double *)b;
   return x < y ? -1 : x > y;
}

static void
bench(int frames, int w)
{
   GLuint pv = program(vs_bench, fs_benchpt),
          pf = program(vs, w ? fs_benchw : fs_bench);
   double *t = calloc(frames, sizeof(*t));
   unsigned char px[4];

   glUseProgram(pv);
   glUniform1i(glGetUniformLocation(pv, "n"), 64);
   glUseProgram(pf);
   glUniform1i(glGetUniformLocation(pf, "n"), 16);
   if (w)
      glUniform1i(glGetUniformLocation(pf, "zero"), 0);
   for (int f = -20; f < frames; f++) {
      struct timespec a, b;
      clock_gettime(CLOCK_MONOTONIC, &a);
      glClear(GL_COLOR_BUFFER_BIT);
      glUseProgram(pv);
      glDisableVertexAttribArray(0); /* (it reads none) */
      glDrawArrays(GL_POINTS, 0, 4096);
      glEnableVertexAttribArray(0);
      glUseProgram(pf);
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      glFinish();
      clock_gettime(CLOCK_MONOTONIC, &b);
      if (f >= 0)
         t[f] = (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6;
   }
   glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   qsort(t, frames, sizeof(*t), cmp_double);
   printf("bench: %d frames, median %.4f ms, p10 %.4f, p90 %.4f (pixel %u)\n",
          frames, t[frames / 2], t[frames / 10], t[frames * 9 / 10], px[0]);
   free(t);
}

/* for groups of four words: per byte, how many groups hold one value and
 * how many four distinct ones, and how many distinct words in all */
static void
groups(const char *what, const uint32_t *w, int n)
{
   int one[4] = {0}, four[4] = {0}, distinct = 0;
   uint32_t all = 0;

   for (int i = 0; i < n; i++) {
      all |= w[i];
      int seen = 0;
      for (int j = 0; j < i && !seen; j++)
         seen = w[j] == w[i];
      distinct += !seen;
   }
   for (int g = 0; g + 3 < n; g += 4) {
      for (int b = 0; b < 4; b++) {
         unsigned v[4];
         for (int k = 0; k < 4; k++) {
            v[k] = w[g + k] >> (8 * b) & 0xff;
         }
         one[b] += v[0] == v[1] && v[0] == v[2] && v[0] == v[3];
         four[b] += v[0] != v[1] && v[0] != v[2] && v[0] != v[3] &&
                    v[1] != v[2] && v[1] != v[3] && v[2] != v[3];
      }
   }
   printf("%s: %d words, %d distinct, bits %08x\n", what, n, distinct, all);
   for (int b = 0; b < 4; b++)
      printf("  byte %d: one value in %d of %d groups, four distinct in %d\n",
             b, one[b], n / 4, four[b]);
}

/* run with SGX_COMPILER_DEBUG=g17colour and transform feedback: each
 * vertex's captured output is its g17 (or SGX_COMPILER_GREG's); groups are
 * vertex indices 4k..4k+3 */
static const char *vs_x = "#version 300 es\n"
                          "uniform int zero, pat;\n"
                          "flat out int v;\n"
                          "void main() {\n"
                          "   v = (gl_VertexID | pat << 16) ^ zero;\n"
                          "   gl_Position = vec4(0.0, 0.0, 0.0, 1.0);\n"
                          "   gl_PointSize = 1.0;\n"
                          "}\n";
static const char *fs_x = "#version 300 es\n"
                          "precision mediump float;\n"
                          "flat in int v;\n"
                          "out vec4 o;\n"
                          "void main() { o = vec4(float(v)); }\n";

/* SGX_COMPILER_GREG=slot: each pixel's colour should be pixel (x ^ 1, y)'s
 * (R x, G y, B pat) */
static const char *fs_slot = "#version 300 es\n"
                             "precision highp float;\n"
                             "uniform int pat;\n"
                             "out vec4 o;\n"
                             "void main() {\n"
                             "   o = vec4(floor(gl_FragCoord.xy) / 255.0,\n"
                             "            float(pat) / 255.0, 1.0);\n"
                             "}\n";

static void
fslot(int pat)
{
   static unsigned char px[W * H * 4];
   int right = 0, own = 0, stale = 0, other = 0;
   GLint prog;

   glGetIntegerv(GL_CURRENT_PROGRAM, &prog);
   glUniform1i(glGetUniformLocation(prog, "pat"), pat);
   glClearColor(0, 0, 0, 0);
   glClear(GL_COLOR_BUFFER_BIT);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (int y = 0; y < H; y++)
      for (int x = 0; x < W; x++) {
         const unsigned char *p = &px[(y * W + x) * 4];
         if (p[2] != pat)
            stale++;
         else if (p[0] == (x ^ 1) && p[1] == y)
            right++;
         else if (p[0] == x && p[1] == y)
            own++;
         else
            other++;
      }
   printf("fragment slots, pat %d: %d of %d right (the lane-mate's), %d "
          "their own, %d from another draw, %d another pixel's\n",
          pat, right, W * H, own, stale, other);
   for (int x = 0; x < 6; x++)
      printf(" (%d,%d,%d)", px[x * 4], px[x * 4 + 1], px[x * 4 + 2]);
   printf("\n");
}

/* pat 0: print; else SGX_COMPILER_GREG=slot: each vertex should capture
 * vertex (i ^ 1)'s token from this draw (pat) */
static void
vtx(int pat, int count)
{
   enum { N = 1024 };
   static uint32_t w[N];
   const char *names[] = {"v"};
   GLuint p = glCreateProgram(), buf;
   GLint ok;

   glAttachShader(p, shader(GL_VERTEX_SHADER, vs_x));
   glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs_x));
   glTransformFeedbackVaryings(p, 1, names, GL_INTERLEAVED_ATTRIBS);
   glLinkProgram(p);
   glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      printf("link failed\n");
      exit(2);
   }
   glUseProgram(p);
   glUniform1i(glGetUniformLocation(p, "pat"), pat);
   glGenBuffers(1, &buf);
   glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, buf);
   glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, sizeof(w), NULL, GL_STREAM_READ);
   glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, buf);
   glEnable(GL_RASTERIZER_DISCARD);
   glBeginTransformFeedback(GL_POINTS);
   glDrawArrays(GL_POINTS, 0, count);
   glEndTransformFeedback();
   glDisable(GL_RASTERIZER_DISCARD);
   const uint32_t *m = glMapBufferRange(GL_TRANSFORM_FEEDBACK_BUFFER, 0,
                                        sizeof(w), GL_MAP_READ_BIT);
   if (!m) {
      printf("map failed: 0x%x\n", glGetError());
      exit(2);
   }
   memcpy(w, m, sizeof(w));
   glUnmapBuffer(GL_TRANSFORM_FEEDBACK_BUFFER);
   if (pat) {
      /* (a vertex whose lane-mate is past the count has an invalid one) */
      int right = 0, own = 0, stale = 0, other = 0, n = 0;
      for (uint32_t i = 0; i < (uint32_t)count; i++) {
         if ((i ^ 1) >= (uint32_t)count)
            continue;
         n++;
         if (w[i] == ((i ^ 1) | (uint32_t)pat << 16))
            right++;
         else if (w[i] == (i | (uint32_t)pat << 16))
            own++;
         else if (w[i] >> 16 != (uint32_t)pat)
            stale++;
         else
            other++;
      }
      printf("vertex slots, pat %d, %d vertices: %d of %d right (the "
             "lane-mate's), %d their own, %d from another draw, %d another "
             "vertex's\n",
             pat, count, right, n, own, stale, other);
      for (int i = 0; i < 8; i++)
         printf(" %08x", w[i]);
      printf("\n");
      return;
   }
   for (int r = 0; r < 2; r++) {
      printf("  v%-3d", 16 * r);
      for (int i = 0; i < 16; i++)
         printf(" %08x", w[16 * r + i]);
      printf("\n");
   }
   groups("vertex", w, N);
}

/* run with SGX_COMPILER_DEBUG=g17colour: each pixel's colour word is its
 * instance's g17 (BGRA8: B the low byte). Prints the words of an 8x4 block,
 * the bits seen, and whether each 2x2 quad's four share g17 >> 2 with
 * distinct low bits */
static void
g17(void)
{
   static unsigned char px[W * H * 4];
   uint32_t all = 0, hi = 0;
   int same = 0, distinct = 0, nq = 0, pos[4][4] = {{0}};

   glClearColor(0, 0, 0, 0);
   glClear(GL_COLOR_BUFFER_BIT);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
#define WORD(x, y)                                                            \
   ((uint32_t)px[((y) * W + (x)) * 4 + 2] |                                  \
    (uint32_t)px[((y) * W + (x)) * 4 + 1] << 8 |                             \
    (uint32_t)px[((y) * W + (x)) * 4] << 16 |                                \
    (uint32_t)px[((y) * W + (x)) * 4 + 3] << 24)
   for (int y = 3; y >= 0; y--) {
      printf("  y%d", y);
      for (int x = 0; x < 8; x++)
         printf(" %08x", WORD(x, y));
      printf("\n");
   }
   for (int y = 0; y < H; y += 2) {
      for (int x = 0; x < W; x += 2) {
         uint32_t w[4] = {WORD(x, y), WORD(x + 1, y), WORD(x, y + 1),
                          WORD(x + 1, y + 1)};
         unsigned low = 0;
         for (int k = 0; k < 4; k++) {
            all |= w[k];
            hi = w[k] > hi ? w[k] : hi;
            low |= 1u << (w[k] & 3);
            pos[k][w[k] & 3]++;
         }
         nq++;
         same += (w[0] >> 2) == (w[1] >> 2) && (w[0] >> 2) == (w[2] >> 2) &&
                 (w[0] >> 2) == (w[3] >> 2);
         distinct += low == 0xf;
      }
   }
   {
      static uint32_t q[W * H];
      int n = 0;
      for (int y = 0; y < H; y += 2)
         for (int x = 0; x < W; x += 2) {
            q[n++] = WORD(x, y);
            q[n++] = WORD(x + 1, y);
            q[n++] = WORD(x, y + 1);
            q[n++] = WORD(x + 1, y + 1);
         }
      groups("fragment (groups: 2x2 quads)", q, n);
   }
   printf("g17: bits seen %08x, highest %08x; of %d quads, %d share g17 >> 2, "
          "%d have four distinct low bits\n",
          all, hi, nq, same, distinct);
   for (int k = 0; k < 4; k++)
      printf("  pixel %d of a quad (x%+d, y%+d): low bits 0 x%d, 1 x%d, "
             "2 x%d, 3 x%d\n",
             k, k & 1, k >> 1, pos[k][0], pos[k][1], pos[k][2], pos[k][3]);
}

static const float quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = glCreateShader(type);
   GLint ok;

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      char log[1024] = {0};

      glGetShaderInfoLog(s, sizeof(log), NULL, log);
      printf("compile: %s\n", log);
      exit(2);
   }
   return s;
}

static GLuint
program(const char *v, const char *fs)
{
   GLuint p = glCreateProgram();
   GLint ok;

   glAttachShader(p, shader(GL_VERTEX_SHADER, v));
   glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   glLinkProgram(p);
   glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      char log[1024] = {0};

      glGetProgramInfoLog(p, sizeof(log), NULL, log);
      printf("link: %s\n", log);
      exit(2);
   }
   return p;
}

/* draw one pattern; print the (n, count) pairs, and a map of the top-left
 * 32x8 pixels' counts; return the number of wrong pixels */
static int
run(GLuint prog, const char *shape, int vertex, int pat)
{
   static unsigned char px[W * H * 4];
   int hist[256][256];
   int wrong = 0;

   /* a fresh frame: the clear's blue is new each draw and read back before
    * the draw (the shaders write blue 0), so a lost GPU's stale frame can't
    * pass */
   static int nonce;
   nonce = nonce % 254 + 1;
   glUseProgram(prog);
   glUniform1i(glGetUniformLocation(prog, "pat"), pat);
   glClearColor(0, 0, nonce / 255.0f, 1);
   glClear(GL_COLOR_BUFFER_BIT);
   glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   if (px[2] != nonce) {
      printf("%-8s pattern %d: the clear didn't land (blue %d, not %d): the "
             "GPU is lost\n",
             shape, pat, px[2], nonce);
      return W * H;
   }
   if (vertex) {
      glDisableVertexAttribArray(0);
      glDrawArrays(GL_POINTS, 0, W * H);
      glEnableVertexAttribArray(0);
   } else {
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   }
   glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);

   memset(hist, 0, sizeof(hist));
   int undrawn = 0;
   for (int i = 0; i < W * H; i++) {
      hist[px[i * 4 + 1]][px[i * 4]]++;
      undrawn += px[i * 4 + 2] != 0;
      wrong += px[i * 4] != px[i * 4 + 1] || px[i * 4 + 1] == 0 ||
               px[i * 4 + 2] != 0;
   }
   printf("%-8s pattern %d: %d wrong of %d (%d undrawn);", shape, pat, wrong,
          W * H, undrawn);
   for (int n = 0; n < 256; n++)
      for (int k = 0; k < 256; k++)
         if (hist[n][k])
            printf(" n%d->%d x%d", n, k, hist[n][k]);
   printf("\n");
   if (wrong) {
      for (int y = 0; y < 8; y++) {
         printf("  y%d ", y);
         for (int x = 0; x < 32; x++) {
            int k = px[(y * W + x) * 4], n = px[(y * W + x) * 4 + 1];
            printf("%c", k == n ? '.' : k < 10 ? '0' + k : '+');
         }
         printf("\n");
      }
   }
   return wrong;
}

int
main(int argc, char **argv)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLConfig cfg;
   EGLint n, major, minor;
   GLuint vao, vbo;
   int only = argc > 1 ? atoi(argv[1]) : -1;
   const char *shape = argc > 2 ? argv[2] : NULL;
   int fails = 0;

   if (!eglInitialize(d, &major, &minor)) {
      printf("no EGL (%#x)\n", eglGetError());
      return 2;
   }
   EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                  EGL_SURFACE_TYPE,    EGL_PBUFFER_BIT,
                  EGL_RED_SIZE,        8,
                  EGL_GREEN_SIZE,      8,
                  EGL_BLUE_SIZE,       8,
                  EGL_ALPHA_SIZE,      8,
                  EGL_NONE};
   if (!eglChooseConfig(d, ca, &cfg, 1, &n) || n < 1) {
      printf("no ES3 config (%#x)\n", eglGetError());
      return 2;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   EGLint pa[] = {EGL_WIDTH, W, EGL_HEIGHT, H, EGL_NONE};
   EGLint xa[] = {EGL_CONTEXT_MAJOR_VERSION, 3,
                  EGL_CONTEXT_MINOR_VERSION, 0, EGL_NONE};
   EGLSurface s = eglCreatePbufferSurface(d, cfg, pa);
   EGLContext x = eglCreateContext(d, cfg, EGL_NO_CONTEXT, xa);

   if (!s || !x || !eglMakeCurrent(d, s, s, x)) {
      printf("no context (%#x)\n", eglGetError());
      return 2;
   }
   printf("renderer: %s, %s\n", (const char *)glGetString(GL_RENDERER),
          (const char *)glGetString(GL_VERSION));

   glGenVertexArrays(1, &vao);
   glBindVertexArray(vao);
   glGenBuffers(1, &vbo);
   glBindBuffer(GL_ARRAY_BUFFER, vbo);
   glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
   glEnableVertexAttribArray(0);
   glViewport(0, 0, W, H);
   glDisable(GL_DEPTH_TEST);
   glDisable(GL_BLEND);

   if (argc > 1 && argv[1][0] == 'b') {
      bench(argc > 2 ? atoi(argv[2]) : 3000, argc > 3);
      return 0;
   }
   if (argc > 1 && argv[1][0] == 'x') {
      int count = argc > 3 ? atoi(argv[3]) : 1024;
      count = count < 1 ? 1 : count > 1024 ? 1024 : count;
      for (int i = 0; i < (argc > 2 ? 3 : 1); i++)
         vtx(argc > 2 ? i + 1 : 0, count);
      return 0;
   }
   if (argc > 1 && argv[1][0] == 's') {
      glUseProgram(program(vs, fs_slot));
      for (int i = 1; i <= 3; i++)
         fslot(i);
      return 0;
   }
   if (argc > 1 && argv[1][0] == 'g') {
      glUseProgram(program(vs, fs_deriv));
      g17();
      return 0;
   }
   if (argc > 1 && argv[1][0] == 'd') {
      glUseProgram(program(vs, fs_deriv));
      deriv();
      return 0;
   }
   int ns = sizeof(shapes) / sizeof(shapes[0]);
   GLuint progs[sizeof(shapes) / sizeof(shapes[0])];
   for (int k = 0; k < ns; k++) {
      static char src[4096];

      snprintf(src, sizeof(src), shapes[k].vertex ? vs_tmpl : fs_tmpl,
               shapes[k].loop);
      progs[k] = shapes[k].vertex ? program(src, fs_point) : program(vs, src);
   }
   for (int p = 0; p < 8; p++) {
      if (only >= 0 && p != only)
         continue;
      for (int k = 0; k < ns; k++)
         if (!shape || !strcmp(shape, shapes[k].name))
            fails += run(progs[k], shapes[k].name, shapes[k].vertex, p) != 0;
   }
   printf("gl error: %#x\n", glGetError());
   printf("RESULT %s\n", fails ? "FAIL" : "PASS");
   return fails ? 1 : 0;
}
