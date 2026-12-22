/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * Instanced draws, checked a pixel at a time, and timed.  The X server's
 * glamor draws text and rectangles as glDrawArraysInstanced(GL_TRIANGLE_STRIP,
 * 0, 4, n): a rectangle an instance from divisor-1 attributes, its corner from
 * gl_VertexID.  The driver draws the instances of a vertex shader that doesn't
 * read gl_InstanceID as one draw (sgx_draw.c batch_draw), and one at a time
 * otherwise.
 *
 * Cases (256x256 RGBA8 target, every pixel against the expected image):
 *   strip      glamor's: strip of 4, corners from gl_VertexID, rect and
 *              colour divisor 1
 *   instanceid the same rectangles placed from gl_InstanceID (one at a time)
 *   divisor2   triangles of 6 per-vertex corners, rect divisor 1, colour
 *              divisor 2
 *   indexed    glDrawElementsInstanced, 4 corners and 6 indices
 *   fan        a fan of 4 corners
 *   first      strip from vertex 3 (gl_VertexID 3-6)
 *   firstfan   the fan's corners past 2 unused ones (first 2)
 *   points     a 1-pixel point an instance
 *   chunks     65536 1-pixel rectangles (more than one draw's indices)
 *
 *   sgx_instdraw [-b] [-n instances] [-d per] [-f frames]
 *     -b  also time: strip, instanceid, and the same rectangles as one
 *         glDrawArrays of triangles (not instanced), ms a frame
 *     -n  rectangles a frame for -b (default 2000, 6x10 pixels: text)
 *     -d  strip and shorts as draws of this many instances each, from
 *         consecutive offsets, as glamor draws a request's rectangles
 *         (default: one draw of them all)
 *     -f  frames for -b (default 100)
 *
 * SGX_DEBUG=noinstbatch draws every instance on its own, as before batching.
 * Prints a line a case, then PASS or FAIL.  Surfaceless EGL, ES 3.0.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>

#define MIN2(a, b) ((a) < (b) ? (a) : (b))

#define W 256
#define H 256

static int fails;
static unsigned char want[W * H * 4], got[W * H * 4];

struct rect {
   float x, y, w, h;
};

static GLuint
prog(const char *vs, const char *fs)
{
   GLuint p = glCreateProgram();
   const char *src[2] = {vs, fs};
   GLenum ty[2] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER};
   GLint ok = 0;

   for (int i = 0; i < 2; i++) {
      GLuint s = glCreateShader(ty[i]);

      glShaderSource(s, 1, &src[i], NULL);
      glCompileShader(s);
      glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
      if (!ok) {
         char l[2048];
         glGetShaderInfoLog(s, sizeof l, NULL, l);
         printf("  compile %s: %.300s\n", i ? "fragment" : "vertex", l);
      }
      glAttachShader(p, s);
   }
   glLinkProgram(p);
   glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      char l[2048];
      glGetProgramInfoLog(p, sizeof l, NULL, l);
      printf("  link: %.300s\n", l);
      return 0;
   }
   return p;
}

#define PIX2NDC "vec4(p / vec2(256.0) * 2.0 - 1.0, 0.0, 1.0)"

static const char *fs_src =
   "#version 300 es\nprecision mediump float;\nin vec4 v;\nout vec4 o;\n"
   "void main() { o = v; }\n";

/* glamor's: the corner from gl_VertexID */
static const char *vs_strip =
   "#version 300 es\nlayout(location = 0) in vec4 r;\n"
   "layout(location = 1) in vec4 c;\nout vec4 v;\n"
   "void main() {\n"
   " vec2 p = r.xy + r.zw * vec2(gl_VertexID & 1, (gl_VertexID & 2) >> 1);\n"
   " gl_Position = " PIX2NDC ";\n v = c;\n}\n";

/* vs_strip's, drawn from vertex 3 */
static const char *vs_first =
   "#version 300 es\nlayout(location = 0) in vec4 r;\n"
   "layout(location = 1) in vec4 c;\nout vec4 v;\n"
   "void main() {\n int i = gl_VertexID - 3;\n"
   " vec2 p = r.xy + r.zw * vec2(i & 1, (i & 2) >> 1);\n"
   " gl_Position = " PIX2NDC ";\n v = c;\n}\n";

/* the rectangle from gl_InstanceID: cell i of a 16 x 16 grid of 16 pixels
 * (round again past 256) */
static const char *vs_iid =
   "#version 300 es\nlayout(location = 1) in vec4 c;\nout vec4 v;\n"
   "void main() {\n"
   " vec2 cell = vec2(gl_InstanceID % 16, gl_InstanceID / 16 % 16);\n"
   " vec2 p = cell * 16.0 + 2.0 +\n"
   "          12.0 * vec2(gl_VertexID & 1, (gl_VertexID & 2) >> 1);\n"
   " gl_Position = " PIX2NDC ";\n v = c;\n}\n";

/* a per-vertex corner (0..1) scaled into the rectangle */
static const char *vs_corner =
   "#version 300 es\nlayout(location = 0) in vec4 r;\n"
   "layout(location = 1) in vec4 c;\nlayout(location = 2) in vec2 k;\n"
   "out vec4 v;\n"
   "void main() {\n vec2 p = r.xy + r.zw * k;\n"
   " gl_Position = " PIX2NDC ";\n v = c;\n}\n";

/* a point at the pixel's centre */
static const char *vs_point =
   "#version 300 es\nlayout(location = 0) in vec4 r;\n"
   "layout(location = 1) in vec4 c;\nout vec4 v;\n"
   "void main() {\n vec2 p = r.xy + 0.5;\n"
   " gl_Position = " PIX2NDC ";\n gl_PointSize = 1.0;\n v = c;\n}\n";

static void
colour(unsigned i, unsigned char *c)
{
   c[0] = i * 37 + 11;
   c[1] = i >> 8 ? (i >> 8) * 29 + 3 : i * 13 + 90;
   c[2] = i * 7 + 200;
   c[3] = 255;
}

/* the expected image: rect i in colour col(i) */
static void
expect(const struct rect *r, unsigned n, unsigned colour_div)
{
   memset(want, 0, sizeof(want));
   for (unsigned i = 0; i < n; i++) {
      unsigned char c[4];

      colour(i / colour_div, c);
      for (int y = r[i].y; y < r[i].y + r[i].h; y++)
         for (int x = r[i].x; x < r[i].x + r[i].w; x++)
            memcpy(&want[(y * W + x) * 4], c, 4);
   }
}

static void
check(const char *name)
{
   glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, got);
   for (int i = 0; i < W * H; i++) {
      for (int c = 0; c < 4; c++) {
         if (abs(got[i * 4 + c] - want[i * 4 + c]) > 1) {
            printf("%-12s FAIL at (%d, %d): %d %d %d %d, want %d %d %d %d\n",
                   name, i % W, i / W, got[i * 4], got[i * 4 + 1],
                   got[i * 4 + 2], got[i * 4 + 3], want[i * 4],
                   want[i * 4 + 1], want[i * 4 + 2], want[i * 4 + 3]);
            fails++;
            return;
         }
      }
   }
   GLenum e = glGetError();
   if (e) {
      printf("%-12s FAIL: GL error 0x%x\n", name, e);
      fails++;
      return;
   }
   printf("%-12s PASS\n", name);
}

/* the 16 x 16 grid's rectangles, 12 pixels inside their cells */
static unsigned
grid(struct rect *r)
{
   for (unsigned i = 0; i < 256; i++)
      r[i] = (struct rect){(i % 16) * 16 + 2, (i / 16) * 16 + 2, 12, 12};
   return 256;
}

/* instance arrays: rect at 0, colour at 1, both divisor 1 (the colour's
 * divisor colour_div) */
/* the rectangles as GL_SHORT, as glamor's are, instead of floats */
static bool shorts;

static GLuint colour_buf; /* instance_arrays' colours */

static GLuint
instance_arrays(const struct rect *r, unsigned n, unsigned colour_div)
{
   unsigned char *c = malloc(n * 4);
   GLuint b[2];

   for (unsigned i = 0; i < n; i++)
      colour(i, c + i * 4);
   glGenBuffers(2, b);
   glBindBuffer(GL_ARRAY_BUFFER, b[0]);
   if (shorts) {
      int16_t *s = malloc(n * 8);

      for (unsigned i = 0; i < n; i++) {
         s[i * 4] = r[i].x;
         s[i * 4 + 1] = r[i].y;
         s[i * 4 + 2] = r[i].w;
         s[i * 4 + 3] = r[i].h;
      }
      glBufferData(GL_ARRAY_BUFFER, n * 8, s, GL_STATIC_DRAW);
      glVertexAttribPointer(0, 4, GL_SHORT, GL_FALSE, 0, 0);
      free(s);
   } else {
      glBufferData(GL_ARRAY_BUFFER, n * sizeof(*r), r, GL_STATIC_DRAW);
      glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, 0);
   }
   glEnableVertexAttribArray(0);
   glVertexAttribDivisor(0, 1);
   glBindBuffer(GL_ARRAY_BUFFER, b[1]);
   glBufferData(GL_ARRAY_BUFFER, n * 4, c, GL_STATIC_DRAW);
   colour_buf = b[1];
   glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, 0, 0);
   glEnableVertexAttribArray(1);
   glVertexAttribDivisor(1, colour_div);
   free(c);
   return b[0];
}

static void
reset(void)
{
   for (int a = 0; a < 3; a++) {
      glDisableVertexAttribArray(a);
      glVertexAttribDivisor(a, 0);
   }
   glBindBuffer(GL_ARRAY_BUFFER, 0);
   glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
   glClear(GL_COLOR_BUFFER_BIT);
}

static double
now_ms(void)
{
   struct timespec t;

   clock_gettime(CLOCK_MONOTONIC, &t);
   return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static unsigned per_draw; /* -d */

/* n instances as draws of per_draw each, from consecutive offsets of the
 * arrays instance_arrays made (buffer b: 8 bytes an instance as shorts, a
 * struct rect as floats; colours 4 bytes) */
static void
draw_split(GLuint b, GLuint cb, unsigned n, bool as_shorts)
{
   unsigned step = per_draw ? per_draw : n, sz = as_shorts ? 8 : sizeof(struct rect);

   for (unsigned k = 0; k < n; k += step) {
      glBindBuffer(GL_ARRAY_BUFFER, b);
      glVertexAttribPointer(0, 4, as_shorts ? GL_SHORT : GL_FLOAT, GL_FALSE, 0,
                            (void *)(uintptr_t)(k * sz));
      glBindBuffer(GL_ARRAY_BUFFER, cb);
      glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, 0,
                            (void *)(uintptr_t)(k * 4));
      glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, MIN2(step, n - k));
   }
}

static void
bench(GLuint strip, GLuint iid, GLuint corner, unsigned n, unsigned frames)
{
   struct rect *r = malloc(n * sizeof(*r));
   double t;

   srand(1);
   for (unsigned i = 0; i < n; i++)
      r[i] = (struct rect){rand() % (W - 6), rand() % (H - 10), 6, 10};
   /* glamor's */
   reset();
   GLuint sb = instance_arrays(r, n, 1);
   glUseProgram(strip);
   draw_split(sb, colour_buf, n, false);
   glFinish();
   t = now_ms();
   for (unsigned f = 0; f < frames; f++) {
      glClear(GL_COLOR_BUFFER_BIT);
      draw_split(sb, colour_buf, n, false);
      glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, got);
   }
   printf("bench strip       %.2f ms a frame (%u instances, %u a draw)\n",
          (now_ms() - t) / frames, n, per_draw ? MIN2(per_draw, n) : n);
   /* glamor's attribute formats */
   shorts = true;
   reset();
   sb = instance_arrays(r, n, 1);
   shorts = false;
   glUseProgram(strip);
   draw_split(sb, colour_buf, n, true);
   glFinish();
   t = now_ms();
   for (unsigned f = 0; f < frames; f++) {
      glClear(GL_COLOR_BUFFER_BIT);
      draw_split(sb, colour_buf, n, true);
      glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, got);
   }
   printf("bench shorts      %.2f ms a frame (%u instances, GL_SHORT, %u a draw)\n",
          (now_ms() - t) / frames, n, per_draw ? MIN2(per_draw, n) : n);
   /* gl_InstanceID's: one draw an instance (the grid's cells, round again) */
   reset();
   instance_arrays(r, n, 1);
   glUseProgram(iid);
   glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, n);
   glFinish();
   t = now_ms();
   for (unsigned f = 0; f < frames; f++) {
      glClear(GL_COLOR_BUFFER_BIT);
      glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, n);
      glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, got);
   }
   printf("bench instanceid  %.2f ms a frame (%u instances)\n",
          (now_ms() - t) / frames, n);
   /* not instanced: the rectangles as one draw of triangles, every
    * attribute a vertex's own */
   {
      static const float k[6][2] = {{0, 0}, {1, 0}, {0, 1},
                                    {0, 1}, {1, 0}, {1, 1}};
      struct rect *rv = malloc(n * 6 * sizeof(*rv));
      unsigned char *cv = malloc(n * 6 * 4);
      float *kv = malloc(n * 6 * 2 * sizeof(float));
      GLuint b[3];

      for (unsigned i = 0; i < n; i++)
         for (unsigned j = 0; j < 6; j++) {
            rv[i * 6 + j] = r[i];
            colour(i, cv + (i * 6 + j) * 4);
            memcpy(kv + (i * 6 + j) * 2, k[j], 8);
         }
      reset();
      glGenBuffers(3, b);
      glBindBuffer(GL_ARRAY_BUFFER, b[0]);
      glBufferData(GL_ARRAY_BUFFER, n * 6 * sizeof(*rv), rv, GL_STATIC_DRAW);
      glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, 0);
      glEnableVertexAttribArray(0);
      glBindBuffer(GL_ARRAY_BUFFER, b[1]);
      glBufferData(GL_ARRAY_BUFFER, n * 6 * 4, cv, GL_STATIC_DRAW);
      glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, 0, 0);
      glEnableVertexAttribArray(1);
      glBindBuffer(GL_ARRAY_BUFFER, b[2]);
      glBufferData(GL_ARRAY_BUFFER, n * 6 * 8, kv, GL_STATIC_DRAW);
      glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, 0, 0);
      glEnableVertexAttribArray(2);
      glUseProgram(corner);
      glDrawArrays(GL_TRIANGLES, 0, n * 6);
      glFinish();
      t = now_ms();
      for (unsigned f = 0; f < frames; f++) {
         glClear(GL_COLOR_BUFFER_BIT);
         glDrawArrays(GL_TRIANGLES, 0, n * 6);
         glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, got);
      }
      printf("bench triangles   %.2f ms a frame (%u rectangles, not "
             "instanced)\n",
             (now_ms() - t) / frames, n);
      free(rv);
      free(cv);
      free(kv);
   }
   free(r);
}

int
main(int argc, char **argv)
{
   unsigned bn = 2000, frames = 100;
   int b = 0, o;

   while ((o = getopt(argc, argv, "bn:d:f:")) != -1) {
      if (o == 'b')
         b = 1;
      else if (o == 'n')
         bn = atoi(optarg);
      else if (o == 'd')
         per_draw = atoi(optarg);
      else if (o == 'f')
         frames = atoi(optarg);
      else {
         fprintf(stderr, "usage: sgx_instdraw [-b] [-n instances] [-d per] [-f frames]\n");
         return 2;
      }
   }

   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   if (!eglInitialize(d, NULL, NULL)) {
      printf("eglInitialize failed\n");
      return 1;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   const EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                        EGL_SURFACE_TYPE, 0, EGL_NONE};
   EGLConfig cfg;
   EGLint n = 0;
   eglChooseConfig(d, ca, &cfg, 1, &n);
   const EGLint xa[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE};
   EGLContext c = eglCreateContext(d, cfg, EGL_NO_CONTEXT, xa);
   if (c == EGL_NO_CONTEXT ||
       !eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, c)) {
      printf("SKIP: no ES 3.0 context (0x%x)\n", eglGetError());
      return 0;
   }
   printf("%s\n", glGetString(GL_RENDERER));

   GLuint fb, rb, vao;
   glGenFramebuffers(1, &fb);
   glBindFramebuffer(GL_FRAMEBUFFER, fb);
   glGenRenderbuffers(1, &rb);
   glBindRenderbuffer(GL_RENDERBUFFER, rb);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, W, H);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                             GL_RENDERBUFFER, rb);
   glGenVertexArrays(1, &vao);
   glBindVertexArray(vao);
   glViewport(0, 0, W, H);
   glClearColor(0, 0, 0, 0);

   GLuint strip = prog(vs_strip, fs_src), iid = prog(vs_iid, fs_src),
          corner = prog(vs_corner, fs_src), point = prog(vs_point, fs_src),
          first = prog(vs_first, fs_src);
   if (!strip || !iid || !corner || !point || !first) {
      printf("FAIL: a program didn't link\n");
      return 1;
   }

   static struct rect r[W * H];
   unsigned nr = grid(r);

   /* strip: glamor's */
   reset();
   instance_arrays(r, nr, 1);
   glUseProgram(strip);
   glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, nr);
   expect(r, nr, 1);
   check("strip");

   /* shorts: the same, the rectangles as GL_SHORT */
   shorts = true;
   reset();
   instance_arrays(r, nr, 1);
   glUseProgram(strip);
   glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, nr);
   shorts = false;
   expect(r, nr, 1);
   check("shorts");

   /* instanceid: the same picture, placed from gl_InstanceID */
   reset();
   instance_arrays(r, nr, 1);
   glDisableVertexAttribArray(0);
   glUseProgram(iid);
   glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, nr);
   check("instanceid");

   /* divisor2: 6 corners a rectangle, the colour every second instance */
   {
      static const float k[6][2] = {{0, 0}, {1, 0}, {0, 1},
                                    {0, 1}, {1, 0}, {1, 1}};
      GLuint kb;

      reset();
      instance_arrays(r, nr, 2);
      glGenBuffers(1, &kb);
      glBindBuffer(GL_ARRAY_BUFFER, kb);
      glBufferData(GL_ARRAY_BUFFER, sizeof(k), k, GL_STATIC_DRAW);
      glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, 0, 0);
      glEnableVertexAttribArray(2);
      glUseProgram(corner);
      glDrawArraysInstanced(GL_TRIANGLES, 0, 6, nr);
      expect(r, nr, 2);
      check("divisor2");
   }

   /* indexed: 4 corners, 6 indices (offset past 2 unused ones) */
   {
      static const float k[4][2] = {{0, 0}, {1, 0}, {0, 1}, {1, 1}};
      static const GLushort ix[8] = {7, 7, 0, 1, 2, 2, 1, 3};
      GLuint kb, ib;

      reset();
      instance_arrays(r, nr, 1);
      glGenBuffers(1, &kb);
      glBindBuffer(GL_ARRAY_BUFFER, kb);
      glBufferData(GL_ARRAY_BUFFER, sizeof(k), k, GL_STATIC_DRAW);
      glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, 0, 0);
      glEnableVertexAttribArray(2);
      glGenBuffers(1, &ib);
      glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ib);
      glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(ix), ix, GL_STATIC_DRAW);
      glUseProgram(corner);
      glDrawElementsInstanced(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT,
                              (void *)(2 * sizeof(GLushort)), nr);
      expect(r, nr, 1);
      check("indexed");
   }

   /* fan: 4 corners around */
   {
      static const float k[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
      GLuint kb;

      reset();
      instance_arrays(r, nr, 1);
      glGenBuffers(1, &kb);
      glBindBuffer(GL_ARRAY_BUFFER, kb);
      glBufferData(GL_ARRAY_BUFFER, sizeof(k), k, GL_STATIC_DRAW);
      glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, 0, 0);
      glEnableVertexAttribArray(2);
      glUseProgram(corner);
      glDrawArraysInstanced(GL_TRIANGLE_FAN, 0, 4, nr);
      check("fan");
   }

   /* first: the strip from vertex 3 */
   reset();
   instance_arrays(r, nr, 1);
   glUseProgram(first);
   glDrawArraysInstanced(GL_TRIANGLE_STRIP, 3, 4, nr);
   check("first");

   /* firstfan: the fan from vertex 2 */
   {
      static const float k[6][2] = {{9, 9}, {9, 9}, {0, 0},
                                    {1, 0}, {1, 1}, {0, 1}};
      GLuint kb;

      reset();
      instance_arrays(r, nr, 1);
      glGenBuffers(1, &kb);
      glBindBuffer(GL_ARRAY_BUFFER, kb);
      glBufferData(GL_ARRAY_BUFFER, sizeof(k), k, GL_STATIC_DRAW);
      glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, 0, 0);
      glEnableVertexAttribArray(2);
      glUseProgram(corner);
      glDrawArraysInstanced(GL_TRIANGLE_FAN, 2, 4, nr);
      check("firstfan");
   }

   /* points: a pixel each, at each cell's corner */
   {
      static struct rect p[256];

      for (unsigned i = 0; i < 256; i++)
         p[i] = (struct rect){(i % 16) * 16 + 5, (i / 16) * 16 + 7, 1, 1};
      reset();
      instance_arrays(p, 256, 1);
      glUseProgram(point);
      glDrawArraysInstanced(GL_POINTS, 0, 1, 256);
      expect(p, 256, 1);
      check("points");
   }

   /* chunks: every pixel a rectangle of its own, 65536 instances */
   {
      for (unsigned i = 0; i < W * H; i++)
         r[i] = (struct rect){i % W, i / W, 1, 1};
      reset();
      instance_arrays(r, W * H, 1);
      glUseProgram(strip);
      glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, W * H);
      expect(r, W * H, 1);
      check("chunks");
   }

   if (b)
      bench(strip, iid, corner, bn, frames);
   printf("%s\n", fails ? "FAIL" : "PASS");
   return fails != 0;
}
