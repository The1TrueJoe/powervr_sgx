/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_mrtclear544: glClear of several color buffers on the SGX544. An ES 3.0 context on a surfaceless display and
 * a framebuffer of N RGBA8 textures (N 1 to MRT_MAX), all draw buffers on:
 *
 *   check [N]   each round clears every buffer to one color (and again to another), then reads each buffer back
 *         (glReadBuffer, glReadPixels) and checks every pixel; a round with a draw after the clear (a quad of
 *         another color over the left half, its program writing every output) checks that the draw lands in
 *         every buffer and the clear stays in the right half; a round clearing the buffers one at a time
 *         (glClearBufferfv, each its own color) checks each keeps its own. Then a texture cleared with the
 *         others is drawn from into a buffer of its own: the clear reached it.
 *   time N [FRAMES [SIDE]]   the ms a frame of: clear all N buffers of SIDE x SIDE to one color, read one pixel
 *         of each (so every clear is done, each frame), with nothing drawn.
 *
 * The driver holds a clear of a whole target until it must be done; on the SGX544 a clear of several targets to
 * one color is then one render storing every tile to each (SGX_DEBUG=noclearstogether: a render each).
 * Exit 0 when nothing is wrong. Built and run as sgx_e3probe544.c.
 */

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MRT_MAX       4
#define CHECK_SIDE    64
#define PIXEL_BYTES   4
#define BYTE_MAX      255.0f
#define BYTE_TOLERANCE 1
#define TIME_FRAMES   200
#define TIME_SIDE     512
#define QUAD_VERTS    6
#define POS_FLOATS    2
#define NS_PER_S      1e9
#define NS_PER_MS     1e6
#define HALF_LEFT_X   0.0f /* the draw's quad covers x < this, in clip units */

static const float color_a[4] = {0.2f, 0.4f, 0.6f, 0.8f};
static const float color_b[4] = {1.0f, 0.0f, 0.5f, 1.0f};
static const float color_draw[4] = {0.0f, 1.0f, 0.0f, 1.0f};
/* glClearBufferfv's colors, one a buffer */
static const float color_each[MRT_MAX][4] = {
   {1.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 1.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 1.0f, 1.0f}, {1.0f, 1.0f, 0.0f, 1.0f}};

static const char *const vs_src = "#version 300 es\n"
                                  "in vec2 a_pos;\n"
                                  "out vec2 uv;\n"
                                  "void main() {\n"
                                  "   uv = a_pos * 0.5 + 0.5;\n"
                                  "   gl_Position = vec4(a_pos, 0.0, 1.0);\n"
                                  "}\n";

static const char *const fs_draw = "#version 300 es\nprecision mediump float;\n"
                                   "layout(location = 0) out vec4 c0;\n"
                                   "layout(location = 1) out vec4 c1;\n"
                                   "layout(location = 2) out vec4 c2;\n"
                                   "layout(location = 3) out vec4 c3;\n"
                                   "uniform vec4 col;\n"
                                   "void main() { c0 = col; c1 = col; c2 = col; c3 = col; }\n";

static const char *const fs_copy = "#version 300 es\nprecision mediump float;\nout vec4 c;\nin vec2 uv;\n"
                                   "uniform sampler2D t;\n"
                                   "void main() { c = texture(t, uv); }\n";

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
program(const char *fs)
{
   GLuint p = glCreateProgram();
   GLint ok = 0;

   glAttachShader(p, shader(GL_VERTEX_SHADER, vs_src));
   glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   glBindAttribLocation(p, 0, "a_pos");
   glLinkProgram(p);
   glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok)
      fail("link");
   return p;
}

static double
now(void)
{
   struct timespec ts;

   clock_gettime(CLOCK_MONOTONIC, &ts);
   return ts.tv_sec * NS_PER_S + ts.tv_nsec;
}

/* a quad from x0 to x1 (clip units), the whole height */
static void
quad(float x0, float x1)
{
   const float pos[QUAD_VERTS * POS_FLOATS] = {x0, -1, x1, -1, x0, 1, x0, 1, x1, -1, x1, 1};

   glBindBuffer(GL_ARRAY_BUFFER, 0);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, POS_FLOATS, GL_FLOAT, GL_FALSE, 0, pos);
   glDrawArrays(GL_TRIANGLES, 0, QUAD_VERTS);
}

static GLuint
target_texture(int side)
{
   GLuint t;

   glGenTextures(1, &t);
   glBindTexture(GL_TEXTURE_2D, t);
   glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, side, side);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   return t;
}

/* a framebuffer of n textures, all draw buffers on */
static GLuint
mrt_fbo(int n, const GLuint *tex)
{
   static const GLenum bufs[MRT_MAX] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2,
                                        GL_COLOR_ATTACHMENT3};
   GLuint f;

   glGenFramebuffers(1, &f);
   glBindFramebuffer(GL_FRAMEBUFFER, f);
   for (int k = 0; k < n; k++)
      glFramebufferTexture2D(GL_FRAMEBUFFER, bufs[k], GL_TEXTURE_2D, tex[k], 0);
   glDrawBuffers(n, bufs);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
      fail("framebuffer");
   return f;
}

static bool
near(uint8_t got, float want)
{
   const int w = (int)(want * BYTE_MAX + 0.5f);

   return abs((int)got - w) <= BYTE_TOLERANCE;
}

/* buffer k's pixels: columns below split the color left, the rest right; the wrong ones counted */
static unsigned
check_buffer(int k, int side, int split, const float *left, const float *right)
{
   static uint8_t px[CHECK_SIDE * CHECK_SIDE * PIXEL_BYTES];
   unsigned bad = 0;

   glReadBuffer(GL_COLOR_ATTACHMENT0 + k);
   glReadPixels(0, 0, side, side, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (int y = 0; y < side; y++) {
      for (int x = 0; x < side; x++) {
         const uint8_t *p = &px[(y * side + x) * PIXEL_BYTES];
         const float *w = x < split ? left : right;

         if (!near(p[0], w[0]) || !near(p[1], w[1]) || !near(p[2], w[2]) || !near(p[3], w[3])) {
            if (!bad)
               printf("   buffer %d pixel %d,%d: %u %u %u %u\n", k, x, y, p[0], p[1], p[2], p[3]);
            bad++;
         }
      }
   }
   return bad;
}

static int
check(int n)
{
   GLuint tex[MRT_MAX], own = target_texture(CHECK_SIDE);
   unsigned bad, total = 0;

   for (int k = 0; k < n; k++)
      tex[k] = target_texture(CHECK_SIDE);
   GLuint fbo = mrt_fbo(n, tex);
   GLuint pd = program(fs_draw), pc = program(fs_copy);

   glViewport(0, 0, CHECK_SIDE, CHECK_SIDE);
   /* 1. cleared twice, read back */
   glClearColor(color_a[0], color_a[1], color_a[2], color_a[3]);
   glClear(GL_COLOR_BUFFER_BIT);
   glClearColor(color_b[0], color_b[1], color_b[2], color_b[3]);
   glClear(GL_COLOR_BUFFER_BIT);
   for (int k = 0, b = 0; k < n; k++, total += b)
      printf("clear %d buffers, buffer %d: %u wrong\n", n, k, b = check_buffer(k, CHECK_SIDE, 0, color_b, color_b));
   /* 2. cleared, then a draw over the left half */
   glClearColor(color_a[0], color_a[1], color_a[2], color_a[3]);
   glClear(GL_COLOR_BUFFER_BIT);
   glUseProgram(pd);
   glUniform4fv(glGetUniformLocation(pd, "col"), 1, color_draw);
   quad(-1.0f, HALF_LEFT_X);
   for (int k = 0, b = 0; k < n; k++, total += b)
      printf("clear + draw, buffer %d: %u wrong\n", k,
             b = check_buffer(k, CHECK_SIDE, CHECK_SIDE / 2, color_draw, color_a));
   /* 3. each buffer its own color */
   for (int k = 0; k < n; k++)
      glClearBufferfv(GL_COLOR, k, color_each[k]);
   for (int k = 0, b = 0; k < n; k++, total += b)
      printf("own colors, buffer %d: %u wrong\n", k,
             b = check_buffer(k, CHECK_SIDE, 0, color_each[k], color_each[k]));
   /* 4. cleared, then the last buffer sampled into a texture of its own */
   glClearColor(color_a[0], color_a[1], color_a[2], color_a[3]);
   glClear(GL_COLOR_BUFFER_BIT);
   GLuint f2 = mrt_fbo(1, &own);

   glUseProgram(pc);
   glActiveTexture(GL_TEXTURE0);
   glBindTexture(GL_TEXTURE_2D, tex[n - 1]);
   glUniform1i(glGetUniformLocation(pc, "t"), 0);
   quad(-1.0f, 1.0f);
   printf("cleared buffer %d sampled: %u wrong\n", n - 1,
          bad = check_buffer(0, CHECK_SIDE, 0, color_a, color_a));
   total += bad;
   glDeleteFramebuffers(1, &f2);
   glDeleteFramebuffers(1, &fbo);
   printf("RESULT %u wrong pixels (GL error %#x)\n", total, glGetError());
   return total || glGetError();
}

static int
timed(int n, int frames, int side)
{
   GLuint tex[MRT_MAX];
   uint8_t px[PIXEL_BYTES];

   for (int k = 0; k < n; k++)
      tex[k] = target_texture(side);
   mrt_fbo(n, tex);
   glViewport(0, 0, side, side);
   double t0 = now();

   for (int i = 0; i < frames; i++) {
      glClearColor(i & 1 ? 1.0f : 0.0f, 0.5f, 0.25f, 1.0f);
      glClear(GL_COLOR_BUFFER_BIT);
      for (int k = 0; k < n; k++) {
         glReadBuffer(GL_COLOR_ATTACHMENT0 + k);
         glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
      }
   }
   printf("TIME clear %d buffers %dx%d: %.3f ms a frame\n", n, side, side, (now() - t0) / NS_PER_MS / frames);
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

   if (!eglInitialize(dpy, NULL, NULL) || !eglBindAPI(EGL_OPENGL_ES_API) ||
       !eglChooseConfig(dpy, config_attribs, &config, 1, &n) || !n)
      fail("EGL");
   EGLContext ctx = eglCreateContext(dpy, config, EGL_NO_CONTEXT, context_attribs);
   if (!ctx || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx))
      fail("context");
   printf("%s\n", glGetString(GL_RENDERER));
   if (argc > 1 && !strcmp(argv[1], "check")) {
      const int k = argc > 2 ? atoi(argv[2]) : MRT_MAX;

      return check(k < 1 ? 1 : k > MRT_MAX ? MRT_MAX : k);
   }
   if (argc > 2 && !strcmp(argv[1], "time")) {
      const int k = atoi(argv[2]);

      return timed(k < 1 ? 1 : k > MRT_MAX ? MRT_MAX : k, argc > 3 ? atoi(argv[3]) : TIME_FRAMES,
                   argc > 4 ? atoi(argv[4]) : TIME_SIDE);
   }
   printf("usage: %s check [N] | time N [FRAMES [SIDE]]\n", argv[0]);
   return 1;
}
