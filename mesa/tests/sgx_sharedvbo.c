/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * Many small indexed draws from one big shared vertex buffer, the way a
 * Source engine game (Counter-Strike: Source, Half-Life 2) draws its dynamic
 * geometry (issue #72): a 65,536-vertex ring the CPU writes a few dozen
 * vertices into before each glDrawRangeElements of them, 16-bit indices.
 * Prints the CPU time a draw costs and the frames per second, then checks
 * that a draw sees vertices written just before it:
 *
 *   sgx_sharedvbo [-m static|persist|map] [-d draws/frame] [-v verts/draw]
 *                 [-n frames] [-s stride]
 *
 *   static   glBufferData once; nothing written a draw
 *   persist  glBufferStorage, mapped once persistent and coherent (togl with
 *            GL_ARB_buffer_storage); the default
 *   map      glMapBufferRange unsynchronized each draw, then unmapped
 *
 * With SGX_DEBUG=stats the driver says where the time goes.
 *
 * Surfaceless EGL, desktop GL on a pbuffer.
 * zig cc -target x86_64-linux-gnu.2.36 -O2 -I<mesa include> -o sgx_sharedvbo
 * sgx_sharedvbo.c -ldl
 */
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>
#define EGL_EGL_PROTOTYPES 0
#define GL_GLEXT_PROTOTYPES 1
#include <EGL/egl.h>
#include <GL/gl.h>
#include <GL/glext.h>

#define W 640
#define H 480
#define RING 65536 /* vertices: every 16-bit index */

static PFNEGLGETPROCADDRESSPROC gpa;

static void *
L(const char *n)
{
   void *p = (void *)gpa(n);
   if (!p) {
      fprintf(stderr, "no %s\n", n);
      exit(2);
   }
   return p;
}
#define G(n) static __typeof__(&n) n##_
#define GET(n) n##_ = L(#n)

G(glClearColor);
G(glClear);
G(glReadPixels);
G(glGetError);
G(glGetString);
G(glFinish);
G(glViewport);
G(glDrawRangeElements);
G(glGenBuffers);
G(glBindBuffer);
G(glBufferData);
G(glBufferStorage);
G(glMapBufferRange);
G(glUnmapBuffer);
G(glCreateShader);
G(glShaderSource);
G(glCompileShader);
G(glGetShaderiv);
G(glCreateProgram);
G(glAttachShader);
G(glBindAttribLocation);
G(glLinkProgram);
G(glGetProgramiv);
G(glUseProgram);
G(glVertexAttribPointer);
G(glEnableVertexAttribArray);

static double
now(void)
{
   struct timespec t;
   clock_gettime(CLOCK_MONOTONIC, &t);
   return t.tv_sec + t.tv_nsec * 1e-9;
}

static double
cpu(void)
{
   struct rusage r;
   getrusage(RUSAGE_SELF, &r);
   return r.ru_utime.tv_sec + r.ru_utime.tv_usec * 1e-6 + r.ru_stime.tv_sec +
          r.ru_stime.tv_usec * 1e-6;
}

static void
shader(GLuint prog, GLenum type, const char *src)
{
   GLuint s = glCreateShader_(type);
   GLint ok = 0;
   glShaderSource_(s, 1, &src, NULL);
   glCompileShader_(s);
   glGetShaderiv_(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      fprintf(stderr, "shader did not compile\n");
      exit(2);
   }
   glAttachShader_(prog, s);
}

enum { M_STATIC, M_PERSIST, M_MAP };
static int mode = M_PERSIST;
static unsigned stride = 48;
static uint8_t *ring_map; /* persist: the buffer, mapped for good */
static uint8_t *scratch;

/* a fan of nv vertices around (x, y), radius r, one color */
static void
fan(uint8_t *dst, unsigned nv, float x, float y, float r, const float col[4])
{
   for (unsigned k = 0; k < nv; k++) {
      float *v = (float *)(dst + (size_t)k * stride);
      float a = k * 6.2831853f / nv;
      v[0] = x + r * __builtin_cosf(a);
      v[1] = y + r * __builtin_sinf(a);
      v[2] = 0.0f;
      memcpy(&v[3], col, 16);
      v[7] = 0.5f, v[8] = 0.5f;
   }
}

/* nv vertices at ring vertex first, written the mode's way */
static void
write_verts(unsigned first, unsigned nv, float x, float y, float r,
            const float col[4])
{
   size_t off = (size_t)first * stride, bytes = (size_t)nv * stride;

   if (mode == M_PERSIST) {
      fan(ring_map + off, nv, x, y, r, col);
   } else if (mode == M_MAP) {
      uint8_t *p = glMapBufferRange_(
         GL_ARRAY_BUFFER, off, bytes,
         GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT |
            GL_MAP_INVALIDATE_RANGE_BIT);
      fan(p, nv, x, y, r, col);
      glUnmapBuffer_(GL_ARRAY_BUFFER);
   } else {
      fan(scratch, nv, x, y, r, col);
   }
}

/* the center pixel after a fan over the whole view in color col, drawn from
 * vertices written at ring vertex first just before the draw */
static int
check(unsigned first, unsigned nv, unsigned slot_indices, const float col[4])
{
   uint8_t px[4];

   glClear_(GL_COLOR_BUFFER_BIT);
   if (mode == M_STATIC) {
      fan(scratch, nv, 0, 0, 3.0f, col);
      glBufferData_(GL_ARRAY_BUFFER, (size_t)RING * stride, NULL,
                    GL_STATIC_DRAW);
      /* (a fresh buffer: static never writes one in place) */
      uint8_t *p = glMapBufferRange_(GL_ARRAY_BUFFER, 0, (size_t)RING * stride,
                                     GL_MAP_WRITE_BIT);
      memcpy(p + (size_t)first * stride, scratch, (size_t)nv * stride);
      glUnmapBuffer_(GL_ARRAY_BUFFER);
   } else {
      write_verts(first, nv, 0, 0, 3.0f, col);
   }
   glDrawRangeElements_(GL_TRIANGLES, first, first + nv - 1, slot_indices,
                        GL_UNSIGNED_SHORT,
                        (void *)(uintptr_t)(first / nv * slot_indices * 2));
   glReadPixels_(W / 2, H / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (int c = 0; c < 4; c++)
      if (abs(px[c] - (int)(col[c] * 255.0f + 0.5f)) > 2) {
         printf("FAIL: center %u,%u,%u,%u, expected %.0f,%.0f,%.0f,%.0f\n",
                px[0], px[1], px[2], px[3], col[0] * 255, col[1] * 255,
                col[2] * 255, col[3] * 255);
         return 1;
      }
   return 0;
}

int
main(int argc, char **argv)
{
   unsigned draws = 500, nv = 40, frames = 30;
   int c;

   while ((c = getopt(argc, argv, "m:d:v:n:s:")) != -1) {
      switch (c) {
      case 'm':
         mode = !strcmp(optarg, "static")  ? M_STATIC
                : !strcmp(optarg, "map")   ? M_MAP
                : !strcmp(optarg, "persist") ? M_PERSIST
                                             : -1;
         break;
      case 'd': draws = atoi(optarg); break;
      case 'v': nv = atoi(optarg); break;
      case 'n': frames = atoi(optarg); break;
      case 's': stride = atoi(optarg); break;
      default: return 2;
      }
   }
   if (mode < 0 || nv < 3 || nv > 1024 || stride < 36 || stride % 4 ||
       !draws || !frames)
      return 2;

   void *egl = dlopen("libEGL.so.1", RTLD_NOW);
   if (!egl)
      return 2;
   gpa = (PFNEGLGETPROCADDRESSPROC)dlsym(egl, "eglGetProcAddress");
   PFNEGLGETDISPLAYPROC getdisplay = (void *)dlsym(egl, "eglGetDisplay");
   PFNEGLINITIALIZEPROC initialize = (void *)dlsym(egl, "eglInitialize");
   PFNEGLBINDAPIPROC bindapi = (void *)dlsym(egl, "eglBindAPI");
   PFNEGLCHOOSECONFIGPROC chooseconfig = (void *)dlsym(egl, "eglChooseConfig");
   PFNEGLCREATECONTEXTPROC createcontext =
      (void *)dlsym(egl, "eglCreateContext");
   PFNEGLCREATEPBUFFERSURFACEPROC createpbuffer =
      (void *)dlsym(egl, "eglCreatePbufferSurface");
   PFNEGLMAKECURRENTPROC makecurrent = (void *)dlsym(egl, "eglMakeCurrent");
   EGLDisplay d = getdisplay(EGL_DEFAULT_DISPLAY);
   if (!initialize(d, NULL, NULL))
      return 2;
   bindapi(EGL_OPENGL_API);
   EGLint ca[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RED_SIZE,
                  8,                EGL_ALPHA_SIZE,  8,
                  EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_NONE};
   EGLConfig cfg;
   EGLint n = 0;
   if (!chooseconfig(d, ca, &cfg, 1, &n) || !n)
      return 2;
   EGLint sa[] = {EGL_WIDTH, W, EGL_HEIGHT, H, EGL_NONE};
   EGLSurface s = createpbuffer(d, cfg, sa);
   EGLContext cx = createcontext(d, cfg, EGL_NO_CONTEXT, NULL);
   if (!s || !cx || !makecurrent(d, s, s, cx))
      return 2;
   GET(glClearColor);
   GET(glClear);
   GET(glReadPixels);
   GET(glGetError);
   GET(glGetString);
   GET(glFinish);
   GET(glViewport);
   GET(glDrawRangeElements);
   GET(glGenBuffers);
   GET(glBindBuffer);
   GET(glBufferData);
   GET(glMapBufferRange);
   GET(glUnmapBuffer);
   GET(glCreateShader);
   GET(glShaderSource);
   GET(glCompileShader);
   GET(glGetShaderiv);
   GET(glCreateProgram);
   GET(glAttachShader);
   GET(glBindAttribLocation);
   GET(glLinkProgram);
   GET(glGetProgramiv);
   GET(glUseProgram);
   GET(glVertexAttribPointer);
   GET(glEnableVertexAttribArray);
   printf("renderer: %s\n", glGetString_(GL_RENDERER));
   if (mode == M_PERSIST) {
      if (!strstr((const char *)glGetString_(GL_EXTENSIONS),
                  "GL_ARB_buffer_storage")) {
         printf("SKIP: no GL_ARB_buffer_storage\n");
         return 0;
      }
      GET(glBufferStorage);
   }

   GLuint prog = glCreateProgram_();
   GLint ok = 0;
   shader(prog, GL_VERTEX_SHADER,
          "#version 120\n"
          "attribute vec3 p;\nattribute vec4 col;\nattribute vec2 tc;\n"
          "varying vec4 c;\n"
          "void main() {\n"
          "   c = col + vec4(tc - 0.5, 0.0, 0.0);\n"
          "   gl_Position = vec4(p, 1.0);\n"
          "}\n");
   shader(prog, GL_FRAGMENT_SHADER,
          "#version 120\nvarying vec4 c;\nvoid main() { gl_FragColor = c; }\n");
   glBindAttribLocation_(prog, 0, "p");
   glBindAttribLocation_(prog, 1, "col");
   glBindAttribLocation_(prog, 2, "tc");
   glLinkProgram_(prog);
   glGetProgramiv_(prog, GL_LINK_STATUS, &ok);
   if (!ok)
      return printf("FAIL: link\n"), 1;
   glUseProgram_(prog);
   glViewport_(0, 0, W, H);
   glClearColor_(0.1f, 0.1f, 0.2f, 1.0f);

   /* the ring: slot k holds the fan drawn from vertex k * nv; the index
    * buffer holds every slot's triangles, as absolute 16-bit indices */
   unsigned slots = RING / nv, ni = (nv - 2) * 3;
   uint16_t *ix = malloc((size_t)slots * ni * 2);
   GLuint vb, ib;

   scratch = malloc((size_t)RING * stride);
   for (unsigned k = 0; k < slots; k++)
      for (unsigned t = 0; t < nv - 2; t++) {
         ix[(k * (nv - 2) + t) * 3 + 0] = k * nv;
         ix[(k * (nv - 2) + t) * 3 + 1] = k * nv + t + 1;
         ix[(k * (nv - 2) + t) * 3 + 2] = k * nv + t + 2;
      }
   glGenBuffers_(1, &ib);
   glBindBuffer_(GL_ELEMENT_ARRAY_BUFFER, ib);
   glBufferData_(GL_ELEMENT_ARRAY_BUFFER, (size_t)slots * ni * 2, ix,
                 GL_STATIC_DRAW);
   glGenBuffers_(1, &vb);
   glBindBuffer_(GL_ARRAY_BUFFER, vb);
   if (mode == M_PERSIST) {
      GLbitfield fl =
         GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
      glBufferStorage_(GL_ARRAY_BUFFER, (size_t)RING * stride, NULL, fl);
      ring_map =
         glMapBufferRange_(GL_ARRAY_BUFFER, 0, (size_t)RING * stride, fl);
      if (!ring_map)
         return printf("FAIL: persistent map\n"), 1;
   } else {
      /* static: every slot's fan written once */
      float col[4] = {0.8f, 0.4f, 0.2f, 1.0f};
      for (unsigned k = 0; k < slots; k++)
         fan(scratch + (size_t)k * nv * stride, nv,
             (k % 64) / 32.0f - 1.0f, ((k / 64) % 48) / 24.0f - 1.0f, 0.01f,
             col);
      glBufferData_(GL_ARRAY_BUFFER, (size_t)RING * stride, scratch,
                    mode == M_STATIC ? GL_STATIC_DRAW : GL_DYNAMIC_DRAW);
   }
   glVertexAttribPointer_(0, 3, GL_FLOAT, GL_FALSE, stride, (void *)0);
   glVertexAttribPointer_(1, 4, GL_FLOAT, GL_FALSE, stride, (void *)12);
   glVertexAttribPointer_(2, 2, GL_FLOAT, GL_FALSE, stride, (void *)28);
   for (int a = 0; a < 3; a++)
      glEnableVertexAttribArray_(a);
   printf("mode %s, %u draws a frame of %u vertices (%u indices), stride %u "
          "(%u KiB buffer)\n",
          mode == M_STATIC ? "static" : mode == M_MAP ? "map" : "persist",
          draws, nv, ni, stride, RING * stride / 1024);

   unsigned slot = 0, warm = 3;
   double t0 = 0, c0 = 0, t_draw = 0;
   for (unsigned fr = 0; fr < frames + warm; fr++) {
      if (fr == warm)
         t0 = now(), c0 = cpu(), t_draw = 0;
      glClear_(GL_COLOR_BUFFER_BIT);
      double a = now();
      for (unsigned i = 0; i < draws; i++) {
         float col[4] = {(fr & 7) / 8.0f, (i & 15) / 16.0f, 0.5f, 1.0f};
         if (slot == slots) {
            /* the ring wraps: what the GPU still reads is done first */
            glFinish_();
            slot = 0;
         }
         if (mode != M_STATIC)
            write_verts(slot * nv, nv, (i % 64) / 32.0f - 1.0f,
                        ((i / 64) % 48) / 24.0f - 1.0f, 0.01f, col);
         glDrawRangeElements_(GL_TRIANGLES, slot * nv, slot * nv + nv - 1, ni,
                              GL_UNSIGNED_SHORT,
                              (void *)(uintptr_t)(slot * ni * 2));
         slot++;
      }
      t_draw += now() - a;
      glFinish_();
   }
   double t = now() - t0, ct = cpu() - c0;
   printf("%.1f FPS; CPU %.0f%% of %.2f s; draw calls %.1f us each "
          "(%.1f ms a frame)\n",
          frames / t, 100.0 * ct / t, t, 1e6 * t_draw / ((double)frames * draws),
          1e3 * t_draw / frames);

   /* the same vertices rewritten twice: each draw sees its own */
   glFinish_();
   int fail = 0;
   const float red[4] = {1, 0, 0, 1}, green[4] = {0, 1, 0, 1};
   unsigned first = (slots / 2) * nv;
   fail |= check(first, nv, ni, red);
   glFinish_();
   fail |= check(first, nv, ni, green);
   if (glGetError_() != GL_NO_ERROR)
      fail = printf("FAIL: GL error\n");
   printf("%s\n", fail ? "FAIL" : "PASS");
   return fail;
}
