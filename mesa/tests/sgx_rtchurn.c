/* SPDX-License-Identifier: MIT */
/* Copyright © 2026 Joseph Telaak */
/* sgx_rtchurn: render targets made, drawn into once and dropped, each a size
 * the last few haven't had, as X makes its pixmaps under glamor (issue #36).
 * Each new size is a new render target dataset in the kernel.
 *
 *   sgx_rtchurn [targets] [sizes]
 *
 * Makes targets RGBA8 textures, sizes distinct sizes in turn (default 2000
 * and 64), clears each with its own colour through an FBO, reads one pixel
 * back every 50, and prints the time a target and a check of the last one.
 *
 * Surfaceless EGL, OpenGL ES 2.0.
 * zig cc -target x86_64-linux-gnu.2.36 -O2 -I<mesa include> -o sgx_rtchurn sgx_rtchurn.c -ldl
 */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define EGLF(X)                                                                                    \
   X(EGLDisplay, eglGetPlatformDisplay, (EGLenum, void *, const EGLAttrib *))                     \
   X(EGLBoolean, eglInitialize, (EGLDisplay, EGLint *, EGLint *))                                 \
   X(EGLBoolean, eglBindAPI, (EGLenum))                                                            \
   X(EGLBoolean, eglChooseConfig, (EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *))    \
   X(EGLContext, eglCreateContext, (EGLDisplay, EGLConfig, EGLContext, const EGLint *))           \
   X(EGLBoolean, eglMakeCurrent, (EGLDisplay, EGLSurface, EGLSurface, EGLContext))
#define GLF(X)                                                                                     \
   X(void, glViewport, (GLint, GLint, GLsizei, GLsizei))                                           \
   X(void, glClearColor, (GLfloat, GLfloat, GLfloat, GLfloat))                                     \
   X(void, glClear, (GLbitfield))                                                                  \
   X(void, glGenTextures, (GLsizei, GLuint *))                                                     \
   X(void, glBindTexture, (GLenum, GLuint))                                                        \
   X(void, glTexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum,           \
                          const void *))                                                           \
   X(void, glTexParameteri, (GLenum, GLenum, GLint))                                               \
   X(void, glDeleteTextures, (GLsizei, const GLuint *))                                            \
   X(void, glGenFramebuffers, (GLsizei, GLuint *))                                                 \
   X(void, glBindFramebuffer, (GLenum, GLuint))                                                    \
   X(void, glFramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint))                        \
   X(GLenum, glCheckFramebufferStatus, (GLenum))                                                   \
   X(void, glDeleteFramebuffers, (GLsizei, const GLuint *))                                        \
   X(void, glReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *))                 \
   X(void, glFinish, (void))                                                                       \
   X(GLenum, glGetError, (void))

#define DECL(r, n, a) static r(*p_##n) a;
EGLF(DECL)
GLF(DECL)

static double
now_ms(void)
{
   struct timespec t;

   clock_gettime(CLOCK_MONOTONIC, &t);
   return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

int
main(int argc, char **argv)
{
   int targets = argc > 1 ? atoi(argv[1]) : 2000, sizes = argc > 2 ? atoi(argv[2]) : 64;
   void *egl = dlopen("libEGL.so.1", RTLD_NOW), *gles = dlopen("libGLESv2.so.2", RTLD_NOW);

   if (!egl || !gles || sizes < 1) {
      fprintf(stderr, "dlopen: %s\n", dlerror());
      return 1;
   }
#define LOADE(r, n, a) p_##n = (r(*) a)dlsym(egl, #n);
   EGLF(LOADE)
#define LOADG(r, n, a) p_##n = (r(*) a)dlsym(gles, #n);
   GLF(LOADG)

   EGLDisplay d = p_eglGetPlatformDisplay(0x31DD /* EGL_PLATFORM_SURFACELESS_MESA */,
                                        EGL_DEFAULT_DISPLAY, NULL);
   EGLint maj, min, nc;
   EGLConfig cfg;
   const EGLint ca[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                        EGL_RED_SIZE, 8, EGL_NONE};
   const EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};

   if (!p_eglInitialize(d, &maj, &min) || !p_eglBindAPI(EGL_OPENGL_ES_API) ||
       !p_eglChooseConfig(d, ca, &cfg, 1, &nc) || nc < 1) {
      fprintf(stderr, "EGL setup failed\n");
      return 1;
   }
   EGLContext c = p_eglCreateContext(d, cfg, EGL_NO_CONTEXT, xa);
   if (!p_eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, c)) {
      fprintf(stderr, "eglMakeCurrent failed\n");
      return 1;
   }

   uint8_t px[4] = {0};
   unsigned want = 0;
   double t0 = 0;

   /* the first round of sizes is the warm-up, not timed */
   for (int i = -sizes; i < targets; i++) {
      int k = (i + sizes) % sizes, w = 48 + 24 * k, h = 32 + 12 * (k % 16);
      GLuint tex, fbo;

      if (i == 0) {
         p_glFinish();
         t0 = now_ms();
      }
      p_glGenTextures(1, &tex);
      p_glBindTexture(GL_TEXTURE_2D, tex);
      p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
      p_glGenFramebuffers(1, &fbo);
      p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
      p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
      if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
         fprintf(stderr, "FBO %dx%d incomplete\n", w, h);
         return 1;
      }
      p_glViewport(0, 0, w, h);
      want = (unsigned)(i & 0xff);
      p_glClearColor(want / 255.0f, 0.5f, 0.0f, 1.0f);
      p_glClear(GL_COLOR_BUFFER_BIT);
      if (i % 50 == 49 || i == targets - 1)
         p_glReadPixels(w / 2, h / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
      p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
      p_glDeleteFramebuffers(1, &fbo);
      p_glDeleteTextures(1, &tex);
   }
   p_glFinish();
   double ms = now_ms() - t0;
   int good = abs(px[0] - (int)want) <= 1 && abs(px[1] - 128) <= 1;

   printf("%d targets of %d sizes: %.1f ms, %.1f us a target; last %d,%d,%d %s\n", targets,
          sizes, ms, ms * 1e3 / targets, px[0], px[1], px[2], good ? "PASS" : "FAIL");
   return p_glGetError() != GL_NO_ERROR || !good;
}
