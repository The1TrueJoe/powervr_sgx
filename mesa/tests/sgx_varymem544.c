/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_varymem544: varyings past the eight sets an SGX544 pixel task iterates, which go through memory
 * (docs/porting/gles3-sgx544.md "Varyings past the eight sets"). An ES 3.0 context on a surfaceless
 * display:
 *
 *   check [FRAMES [PRIMS [VARYINGS]]]   random primitives, some across the near plane and the view's
 *         edges and at many depths, with one iterated varying (a point of the plane, and the
 *         primitive's number), VARYINGS - 2 smooth ones that are linear in that point, and a flat ivec4
 *         of the provoking vertex. (With 4 VARYINGS none is in memory: the ivec4 is iterated as its
 *         halves.) The pixel program works out each from the first and turns the pixel red where one
 *         is further off than CHECK_TOLERANCE. Triangles, a strip, lines and points, each frame
 *         other ones. RESULT counts the red pixels, and the draws with no green one.
 *   time VARYINGS [FRAMES [PRIMS [SIDE]]]   the ms a frame of a grid of PRIMS triangles over a SIDE x SIDE
 *         target, its pixel program adding up VARYINGS smooth vec4s (in the vertex program, where the
 *         compiler can: SGX_COMPILER_DEBUG2=novarysum keeps them apart)
 *
 * Exit 0 when nothing is wrong. Built and run as sgx_e3probe544.c.
 */

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SOURCE_BYTES     16384
#define VARYINGS         15     /* GL_MAX_VARYING_VECTORS of ES 3.0 */
#define VARYINGS_MAX     16
#define CHECK_TOLERANCE  "0.004" /* of values up to about 30 */
#define CHECK_SIDE       256
#define CHECK_FRAMES     3
#define CHECK_PRIMS      300
#define TIME_FRAMES      100
#define TIME_PRIMS       2000
#define TIME_SIDE        512
#define TRIANGLE_VERTS   3
#define ATTR_FLOATS      4
#define PIXEL_BYTES      4
#define NUMBERS          256    /* of the provoking vertices, small enough to iterate */
#define GREEN_BYTE       1
#define CHANNEL_HALF     128
#define NS_PER_S         1e9
#define NS_PER_MS        1e6
#define POINT_SIZE       "9.0"

static void
fail(const char *what)
{
   printf("%s failed (GL %#x, EGL %#x)\n", what, glGetError(), eglGetError());
   exit(2);
}

static GLuint
shader(GLenum kind, const char *src)
{
   GLuint s = glCreateShader(kind);
   GLint ok = 0;
   char log[1024] = "";

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      glGetShaderInfoLog(s, sizeof(log), NULL, log);
      printf("compile: %s\n%s\n", log, src);
      exit(2);
   }
   return s;
}

static GLuint
program(const char *vs, const char *fs)
{
   GLuint p = glCreateProgram();
   GLint ok = 0;
   char log[1024] = "";

   glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
   glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   glBindAttribLocation(p, 0, "a_pos");
   glBindAttribLocation(p, 1, "a_at");
   glLinkProgram(p);
   glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      glGetProgramInfoLog(p, sizeof(log), NULL, log);
      printf("link: %s\n", log);
      exit(2);
   }
   return p;
}

static void
target(int side)
{
   GLuint fbo, rb;

   glGenFramebuffers(1, &fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glGenRenderbuffers(1, &rb);
   glBindRenderbuffer(GL_RENDERBUFFER, rb);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, side, side);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
      fail("framebuffer");
   glViewport(0, 0, side, side);
}

static float
rnd(float lo, float hi)
{
   return lo + (hi - lo) * ((float)rand() / (float)RAND_MAX);
}

/* varying k (1 on) is at.xyxy * its two factors and offset: the same text in both programs */
#define EXPECT "vec4(p.x * %d.0, p.y * %d.5, p.x + p.y, p.x - p.y) + %d.25"

static void
check_programs(char *vs, char *fs, bool own_flat, int varyings)
{
   int v = snprintf(vs, SOURCE_BYTES,
                    "#version 300 es\nin vec4 a_pos;\nin vec4 a_at;\nout vec4 v0;\nflat out ivec4 vf;\n");
   int f = snprintf(fs, SOURCE_BYTES,
                    "#version 300 es\nprecision highp float;\nprecision highp int;\nin vec4 v0;\n"
                    "flat in ivec4 vf;\nout vec4 color;\n");

   for (int k = 1; k < varyings - 1; k++) {
      v += snprintf(vs + v, SOURCE_BYTES - v, "out vec4 v%d;\n", k);
      f += snprintf(fs + f, SOURCE_BYTES - f, "in vec4 v%d;\n", k);
   }
   v += snprintf(vs + v, SOURCE_BYTES - v,
                 "void main() {\n vec2 p = a_at.xy;\n gl_Position = a_pos;\n gl_PointSize = " POINT_SIZE ";\n"
                 " v0 = a_at;\n vf = ivec4(gl_VertexID, -gl_VertexID, gl_VertexID << 20, 0x7fc00001);\n");
   f += snprintf(fs + f, SOURCE_BYTES - f,
                 "void main() {\n vec2 p = v0.xy;\n vec4 e = vec4(0.0);\n int id = int(v0.z + 0.5);\n");
   for (int k = 1; k < varyings - 1; k++) {
      v += snprintf(vs + v, SOURCE_BYTES - v, " v%d = " EXPECT ";\n", k, k, k + 1, k);
      f += snprintf(fs + f, SOURCE_BYTES - f, " e = max(e, abs(v%d - (" EXPECT ")));\n", k, k, k + 1, k);
   }
   snprintf(vs + v, SOURCE_BYTES - v, "}\n");
   snprintf(fs + f, SOURCE_BYTES - f,
            " bool far = any(greaterThan(e, vec4(" CHECK_TOLERANCE ")));\n"
            " bool flat_wrong = %s;\n"
            " color = vec4(far || flat_wrong ? 1.0 : 0.0, far || flat_wrong ? 0.0 : 1.0,\n"
            "               flat_wrong ? 1.0 : 0.0, 1.0);\n}\n",
            own_flat ? "(vf.x & 255) != id || vf.yzw != ivec3(-vf.x, vf.x << 20, 0x7fc00001)"
                     : "vf.yzw != ivec3(-vf.x, vf.x << 20, 0x7fc00001)");
}

static int
check(int frames, int prims, int varyings)
{
   static const struct {
      const char *name;
      GLenum mode;
      int per;
      bool own_flat; /* v0.z is the provoking vertex's number over the primitive */
   } kind[] = {{"triangles", GL_TRIANGLES, 3, true},
               {"strip", GL_TRIANGLE_STRIP, 1, false},
               {"lines", GL_LINES, 2, true},
               {"points", GL_POINTS, 1, true}};
   static char vs[SOURCE_BYTES], fs[SOURCE_BYTES];
   GLuint p[2];
   uint8_t *px = malloc(CHECK_SIDE * CHECK_SIDE * PIXEL_BYTES);
   int wrong = 0;

   for (int k = 0; k < 2; k++) {
      check_programs(vs, fs, k, varyings);
      p[k] = program(vs, fs);
   }
   target(CHECK_SIDE);
   glEnableVertexAttribArray(0);
   glEnableVertexAttribArray(1);
   for (int frame = 0; frame < frames; frame++) {
      for (unsigned d = 0; d < sizeof(kind) / sizeof(kind[0]); d++) {
         const int n = prims * kind[d].per;
         float *pos = malloc(n * ATTR_FLOATS * sizeof(float)), *at = malloc(n * ATTR_FLOATS * sizeof(float));
         int red = 0, flat_red = 0, green = 0;

         for (int i = 0; i < n; i++) {
            const float w = rnd(-0.2f, 4.0f), *first = &pos[i / kind[d].per * kind[d].per * ATTR_FLOATS];
            const bool lead = i % kind[d].per == 0;

            pos[i * ATTR_FLOATS + 0] = lead ? rnd(-1.5f, 1.5f) * w : first[0] + rnd(-0.7f, 0.7f);
            pos[i * ATTR_FLOATS + 1] = lead ? rnd(-1.5f, 1.5f) * w : first[1] + rnd(-0.7f, 0.7f);
            pos[i * ATTR_FLOATS + 2] = w * rnd(-1.2f, 0.9f);
            pos[i * ATTR_FLOATS + 3] = w;
            at[i * ATTR_FLOATS + 0] = rnd(-1.0f, 1.0f);
            at[i * ATTR_FLOATS + 1] = rnd(-1.0f, 1.0f);
            at[i * ATTR_FLOATS + 2] = (float)((i / kind[d].per * kind[d].per + kind[d].per - 1) % NUMBERS);
            at[i * ATTR_FLOATS + 3] = 0.0f;
         }
         glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
         glClear(GL_COLOR_BUFFER_BIT);
         glUseProgram(p[kind[d].own_flat]);
         glVertexAttribPointer(0, ATTR_FLOATS, GL_FLOAT, GL_FALSE, 0, pos);
         glVertexAttribPointer(1, ATTR_FLOATS, GL_FLOAT, GL_FALSE, 0, at);
         glDrawArrays(kind[d].mode, 0, n);
         glReadPixels(0, 0, CHECK_SIDE, CHECK_SIDE, GL_RGBA, GL_UNSIGNED_BYTE, px);
         for (int i = 0; i < CHECK_SIDE * CHECK_SIDE; i++) {
            const uint8_t *q = &px[i * PIXEL_BYTES];

            red += q[0] >= CHANNEL_HALF;
            flat_red += q[2] >= CHANNEL_HALF;
            green += q[GREEN_BYTE] >= CHANNEL_HALF;
         }
         printf("frame %d %s: %d pixels right, %d wrong (%d of them the flat one)\n", frame, kind[d].name,
                green, red, flat_red);
         wrong += red + !green;
         free(pos);
         free(at);
      }
   }
   if (glGetError())
      fail("a draw");
   free(px);
   printf("RESULT %d wrong\n", wrong);
   return wrong != 0;
}

static double
now(void)
{
   struct timespec t;

   clock_gettime(CLOCK_MONOTONIC, &t);
   return t.tv_sec * NS_PER_S + t.tv_nsec;
}

static int
timed(int varyings, int frames, int prims, int side)
{
   static char vs[SOURCE_BYTES], fs[SOURCE_BYTES];
   const int cells = (int)ceil(sqrt(prims / 2.0)), n = cells * cells * 2 * TRIANGLE_VERTS;
   static const int corner[2 * TRIANGLE_VERTS][2] = {{0, 0}, {1, 0}, {0, 1}, {0, 1}, {1, 0}, {1, 1}};
   float *pos = malloc(n * ATTR_FLOATS * sizeof(float));
   uint8_t px[PIXEL_BYTES];
   GLuint buffer;
   int v, f;

   varyings = varyings < 1 ? 1 : varyings > VARYINGS_MAX ? VARYINGS_MAX : varyings;
   v = snprintf(vs, SOURCE_BYTES, "#version 300 es\nin vec4 a_pos;\nin vec4 a_at;\n");
   f = snprintf(fs, SOURCE_BYTES, "#version 300 es\nprecision highp float;\nout vec4 color;\n");
   for (int k = 0; k < varyings; k++) {
      v += snprintf(vs + v, SOURCE_BYTES - v, "out vec4 v%d;\n", k);
      f += snprintf(fs + f, SOURCE_BYTES - f, "in vec4 v%d;\n", k);
   }
   v += snprintf(vs + v, SOURCE_BYTES - v, "void main() {\n gl_Position = a_pos;\n");
   f += snprintf(fs + f, SOURCE_BYTES - f, "void main() {\n vec4 s = vec4(0.0);\n");
   for (int k = 0; k < varyings; k++) {
      v += snprintf(vs + v, SOURCE_BYTES - v, " v%d = a_pos.xyxy * %d.0 + 0.5;\n", k, k + 1);
      f += snprintf(fs + f, SOURCE_BYTES - f, " s += v%d;\n", k);
   }
   snprintf(vs + v, SOURCE_BYTES - v, "}\n");
   snprintf(fs + f, SOURCE_BYTES - f, " color = s / %d.0;\n}\n", varyings * varyings);
   for (int i = 0; i < n; i++) {
      const int cell = i / (2 * TRIANGLE_VERTS), *c = corner[i % (2 * TRIANGLE_VERTS)];

      pos[i * ATTR_FLOATS + 0] = (float)(cell % cells + c[0]) / cells * 2.0f - 1.0f;
      pos[i * ATTR_FLOATS + 1] = (float)(cell / cells + c[1]) / cells * 2.0f - 1.0f;
      pos[i * ATTR_FLOATS + 2] = 0.0f;
      pos[i * ATTR_FLOATS + 3] = 1.0f;
   }
   glUseProgram(program(vs, fs));
   target(side);
   glGenBuffers(1, &buffer);
   glBindBuffer(GL_ARRAY_BUFFER, buffer);
   glBufferData(GL_ARRAY_BUFFER, n * ATTR_FLOATS * sizeof(float), pos, GL_STATIC_DRAW);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, ATTR_FLOATS, GL_FLOAT, GL_FALSE, 0, NULL);
   glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
   double t0 = 0.0;
   for (int frame = -1; frame < frames; frame++) {
      if (!frame)
         t0 = now(); /* (the first compiles the programs) */
      glClear(GL_COLOR_BUFFER_BIT);
      glDrawArrays(GL_TRIANGLES, 0, n);
      if (frame < 0 || frame == frames - 1)
         glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
      else
         glFlush();
   }
   printf("TIME varyings %d triangles %d side %d: %.3f ms a frame\n", varyings, n / TRIANGLE_VERTS, side,
          (now() - t0) / NS_PER_MS / frames);
   free(pos);
   return glGetError() != 0;
}

int
main(int argc, char **argv)
{
   static const EGLint config_attribs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE,
                                           EGL_PBUFFER_BIT, EGL_NONE};
   static const EGLint context_attribs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLConfig config = NULL;
   EGLint n = 0;
   GLint vectors = 0;

   if (!eglInitialize(dpy, NULL, NULL) || !eglBindAPI(EGL_OPENGL_ES_API) ||
       !eglChooseConfig(dpy, config_attribs, &config, 1, &n) || !n)
      fail("EGL");
   EGLContext ctx = eglCreateContext(dpy, config, EGL_NO_CONTEXT, context_attribs);
   if (!ctx || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx))
      fail("context");
   glGetIntegerv(GL_MAX_VARYING_VECTORS, &vectors);
   printf("%s, %d varying vectors\n", glGetString(GL_RENDERER), vectors);
   if (argc > 1 && !strcmp(argv[1], "check"))
      return check(argc > 2 ? atoi(argv[2]) : CHECK_FRAMES, argc > 3 ? atoi(argv[3]) : CHECK_PRIMS,
                   argc > 4 ? atoi(argv[4]) : VARYINGS);
   if (argc > 2 && !strcmp(argv[1], "time"))
      return timed(atoi(argv[2]), argc > 3 ? atoi(argv[3]) : TIME_FRAMES,
                   argc > 4 ? atoi(argv[4]) : TIME_PRIMS, argc > 5 ? atoi(argv[5]) : TIME_SIDE);
   printf("usage: sgx_varymem544 check [FRAMES [PRIMS [VARYINGS]]] | time VARYINGS [FRAMES [PRIMS [SIDE]]]\n");
   return 2;
}
