/*
 * Copyright © 2026 servidorjarvis1-svg
 * SPDX-License-Identifier: MIT
 */

/*
 * PR #200, Joe's Q1 and Q3 on the SGX545 tablet.
 *
 * Q1: write a depth at window 0.5 with the same glPolygonOffset units through
 * the two paths the PR takes -- the vertex program (factor 0, so lower_poly_offset
 * adds units*r*w to clip z) and the fragment program (factor != 0, flat quad,
 * so add_poly_clamp adds units*r to window depth) -- then probe the stored
 * depth back with GL_EQUAL at 0.5 + k*2^-24.  The k that matches is the
 * offset in units of 2^-24 of window depth; the two paths have to agree.
 *
 * Q3: many overlapping quads at the same depth with GL_LESS.  With no offset
 * (or units only) the depth test rejects the later quads before the shader;
 * with a slope factor the fragment program writes gl_FragDepth, so every
 * fragment is shaded (pass type 5, ISA.md H10).  Print ms/frame for both.
 *
 *   zig cc -target x86-linux-gnu.2.36 -O2 -isystem <root>/usr/include \
 *     -o sgx_polyr2 sgx_polyr2.c \
 *     <root>/usr/lib/i386-linux-gnu/libEGL.so.1 \
 *     <root>/usr/lib/i386-linux-gnu/libGLESv2.so.2
 */
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define SZ 256
#define V 40

static unsigned char px[SZ * SZ * 4];
static GLuint prog;

static const char *vs = "attribute vec4 a_pos; void main(){ gl_Position = a_pos; }";
static const char *fs = "precision mediump float; void main(){ gl_FragColor = vec4(0.0,1.0,0.0,1.0); }";

/* a flat quad, window depth 0.5 at w = 1 */
static const float flat[4][4] = {
   {-1, -1, 0, 1}, {1, -1, 0, 1}, {-1, 1, 0, 1}, {1, 1, 0, 1},
};

static int
count_green(int v)
{
   int n = 0;

   glFinish();
   glReadPixels(0, 0, v, v, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (int i = 0; i < v * v; i++)
      n += px[4 * i + 1] > 128 && px[4 * i] < 64;
   return n;
}

/* write a flat quad with an offset, then probe its stored depth with EQUAL */
static int
store_equal(float cf, float cu, int k)
{
   float quad[4][4];
   double delta = (double)k / 16777216.0; /* k * 2^-24 of window depth */

   glViewport(0, 0, V, V);
   glUseProgram(prog);
   glClearColor(0, 0, 0, 1);
   glClearDepthf(1.0f);
   glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
   glEnable(GL_DEPTH_TEST);
   glDepthMask(GL_TRUE);
   glDepthFunc(GL_ALWAYS);
   glEnable(GL_POLYGON_OFFSET_FILL);
   glPolygonOffset(cf, cu);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, &flat[0][0]);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   /* remove the writer's colour, keep its depth */
   glDepthMask(GL_FALSE);
   glClearColor(0, 0, 0, 1);
   glClear(GL_COLOR_BUFFER_BIT);
   glDepthMask(GL_TRUE);
   glDisable(GL_POLYGON_OFFSET_FILL);
   glDepthFunc(GL_EQUAL);
   for (int i = 0; i < 4; i++) {
      for (int j = 0; j < 4; j++)
         quad[i][j] = flat[i][j];
      quad[i][2] = (float)(2.0 * delta); /* window 0.5 + delta */
   }
   glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, &quad[0][0]);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   glDisable(GL_DEPTH_TEST);
   return count_green(V);
}

static void
sweep(const char *name, float cf, float cu)
{
   printf("  %-28s (factor %.1f, units %.1f): full-match k:", name, cf, cu);
   for (int k = -8; k <= 256; k++)
      if (store_equal(cf, cu, k) == V * V)
         printf(" %d", k);
   printf("\n");
}

static double
now_ms(void)
{
   struct timespec t;

   clock_gettime(CLOCK_MONOTONIC, &t);
   return 1000.0 * t.tv_sec + t.tv_nsec / 1000000.0;
}

/* frames of N overlapping quads at the same depth, GL_LESS; ms/frame */
static double
bench(float cf, float cu, int nquads, int frames)
{
   double t0, t1;

   glViewport(0, 0, SZ, SZ);
   glUseProgram(prog);
   glEnable(GL_DEPTH_TEST);
   glDepthFunc(GL_LESS);
   glDepthMask(GL_TRUE);
   glEnableVertexAttribArray(0);
   glEnable(GL_POLYGON_OFFSET_FILL);
   glPolygonOffset(cf, cu);
   t0 = now_ms();
   for (int f = 0; f < frames; f++) {
      glClearColor(0, 0, 0, 1);
      glClearDepthf(1.0f);
      glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
      for (int i = 0; i < nquads; i++) {
         glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, &flat[0][0]);
         glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      }
   }
   glFinish();
   t1 = now_ms();
   glDisable(GL_POLYGON_OFFSET_FILL);
   glDisable(GL_DEPTH_TEST);
   return (t1 - t0) / frames;
}

int
main(void)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint major, minor, n, cfg_n;
   EGLConfig c;

   if (!eglInitialize(d, &major, &minor)) {
      printf("no EGL\n");
      return 2;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                  EGL_SURFACE_TYPE,    EGL_PBUFFER_BIT,
                  EGL_DEPTH_SIZE,      24,
                  EGL_NONE};
   if (!eglChooseConfig(d, ca, &c, 1, &cfg_n) || cfg_n < 1) {
      printf("no config\n");
      return 2;
   }
   EGLint pa[] = {EGL_WIDTH, SZ, EGL_HEIGHT, SZ, EGL_NONE};
   EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   EGLSurface sf = eglCreatePbufferSurface(d, c, pa);
   EGLContext x = eglCreateContext(d, c, EGL_NO_CONTEXT, xa);

   if (!sf || !x || !eglMakeCurrent(d, sf, sf, x)) {
      printf("no surface or context (%#x)\n", eglGetError());
      return 2;
   }
   prog = glCreateProgram();
   for (n = 0; n < 2; n++) {
      GLuint s = glCreateShader(n ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);

      glShaderSource(s, 1, n ? &fs : &vs, NULL);
      glCompileShader(s);
      glAttachShader(prog, s);
   }
   glBindAttribLocation(prog, 0, "a_pos");
   glLinkProgram(prog);
   {
      GLint linked = 0;

      glGetProgramiv(prog, GL_LINK_STATUS, &linked);
      if (!linked) {
         char log[1024];
         glGetProgramInfoLog(prog, sizeof log, NULL, log);
         printf("no program: %s\n", log);
         return 2;
      }
   }

   /* control: the quad covers the viewport, and EQUAL at its own depth works */
   glViewport(0, 0, V, V);
   glDisable(GL_DEPTH_TEST);
   glDisable(GL_POLYGON_OFFSET_FILL);
   glClearColor(0, 0, 0, 1);
   glClear(GL_COLOR_BUFFER_BIT);
   glUseProgram(prog);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, &flat[0][0]);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   int covered = count_green(V);
   printf("sgx_polyr2: control quad covers %d/%d px\n", covered, V * V);
   if (covered != V * V)
      return 2;

   printf("Q1: stored depth, EQUAL probe at 0.5 + k*2^-24 (k = full matches)\n");
   sweep("no offset (control)", 0.0f, 0.0f);
   sweep("units only, vertex path", 0.0f, 8.0f);
   sweep("flat slope, fragment path", 10.0f, 8.0f);
   sweep("units only, negative", 0.0f, -8.0f);
   sweep("flat slope, negative", 10.0f, -8.0f);

   printf("Q3: %d overlapping quads at one depth, GL_LESS, ms/frame\n", 64);
   printf("  no offset           %7.3f\n", bench(0.0f, 0.0f, 64, 40));
   printf("  units only          %7.3f\n", bench(0.0f, 8.0f, 64, 40));
   printf("  slope factor 10     %7.3f\n", bench(10.0f, 0.0f, 64, 40));
   printf("  slope + units       %7.3f\n", bench(10.0f, 8.0f, 64, 40));
   return 0;
}
