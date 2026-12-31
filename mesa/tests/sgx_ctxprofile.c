/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * Desktop GL contexts through EGL by version, profile and forward
 * compatibility (EGL_KHR_create_context), on a surfaceless display.
 *
 * The highest core version is the first of 3.3 to 3.0 a core request gets.
 * Every request then:
 *   - above it: no context, EGL_BAD_MATCH;
 *   - otherwise a context of at least the version asked, with
 *     - forward compatible: GL_CONTEXT_FLAG_FORWARD_COMPATIBLE_BIT, no
 *       ARB_compatibility;
 *     - 3.2 or later: the profile asked (GL_CONTEXT_PROFILE_MASK), and
 *       ARB_compatibility only in a compatibility context;
 *   - a core-style draw (VAO, VBO, GLSL 1.40, user framebuffer) giving
 *     the program's color, and no GL error.
 *
 *   sgx_ctxprofile        exit 0: all as above
 *
 * MESA_GL_VERSION_OVERRIDE=3.2 runs it as the 3.2 flip will: every 3.2
 * request gets a context, and a 3.1 one a 3.2 core context (Mesa's pick, as
 * EGL_KHR_create_context allows).
 *
 * gcc -o sgx_ctxprofile sgx_ctxprofile.c -lEGL -lGL
 */
#define GL_GLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <stdio.h>
#include <string.h>

#define CORE EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT
#define COMPAT EGL_CONTEXT_OPENGL_COMPATIBILITY_PROFILE_BIT

static EGLDisplay dpy;
static EGLConfig cfg;

static EGLContext
create(int maj, int min, int prof, int fwd)
{
   EGLint a[16], k = 0;

   a[k++] = EGL_CONTEXT_MAJOR_VERSION;
   a[k++] = maj;
   a[k++] = EGL_CONTEXT_MINOR_VERSION;
   a[k++] = min;
   if (prof) {
      a[k++] = EGL_CONTEXT_OPENGL_PROFILE_MASK;
      a[k++] = prof;
   }
   if (fwd) {
      a[k++] = EGL_CONTEXT_OPENGL_FORWARD_COMPATIBLE;
      a[k++] = EGL_TRUE;
   }
   a[k] = EGL_NONE;
   return eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, a);
}

static int
has_ext(const char *e)
{
   GLint n = 0;

   glGetIntegerv(GL_NUM_EXTENSIONS, &n);
   for (int i = 0; i < n; i++)
      if (!strcmp((const char *)glGetStringi(GL_EXTENSIONS, i), e))
         return 1;
   return 0;
}

/* a full-target triangle in the core style; the pixel read back */
static unsigned
draw(void)
{
   static const char *src[2] = {
      "#version 140\nin vec2 p;\n"
      "void main() { gl_Position = vec4(p, 0.0, 1.0); }\n",
      "#version 140\nout vec4 c;\n"
      "void main() { c = vec4(0.25, 0.5, 0.75, 1.0); }\n",
   };
   static const float tri[] = {-1, -1, 3, -1, -1, 3};
   GLuint pr = glCreateProgram(), vao, vb, rb, fb;
   unsigned char px[4] = {0};
   GLint ok = 0;

   for (int i = 0; i < 2; i++) {
      GLuint s = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);

      glShaderSource(s, 1, &src[i], NULL);
      glCompileShader(s);
      glAttachShader(pr, s);
      glDeleteShader(s);
   }
   glBindAttribLocation(pr, 0, "p");
   glBindFragDataLocation(pr, 0, "c");
   glLinkProgram(pr);
   glGetProgramiv(pr, GL_LINK_STATUS, &ok);
   if (!ok)
      return ~0u;
   glGenRenderbuffers(1, &rb);
   glBindRenderbuffer(GL_RENDERBUFFER, rb);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, 32, 32);
   glGenFramebuffers(1, &fb);
   glBindFramebuffer(GL_FRAMEBUFFER, fb);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                             GL_RENDERBUFFER, rb);
   glViewport(0, 0, 32, 32);
   glClearColor(0, 0, 0, 1);
   glClear(GL_COLOR_BUFFER_BIT);
   glGenVertexArrays(1, &vao);
   glBindVertexArray(vao);
   glGenBuffers(1, &vb);
   glBindBuffer(GL_ARRAY_BUFFER, vb);
   glBufferData(GL_ARRAY_BUFFER, sizeof(tri), tri, GL_STATIC_DRAW);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
   glEnableVertexAttribArray(0);
   glUseProgram(pr);
   glDrawArrays(GL_TRIANGLES, 0, 3);
   glReadPixels(16, 16, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   glDeleteProgram(pr);
   glDeleteBuffers(1, &vb);
   glDeleteVertexArrays(1, &vao);
   glDeleteFramebuffers(1, &fb);
   glDeleteRenderbuffers(1, &rb);
   return px[0] << 16 | px[1] << 8 | px[2];
}

/* within one step of 8 bits: 0.25, 0.5, 0.75 */
static int
color_ok(unsigned px)
{
   static const int want[3] = {64, 128, 191};

   for (int i = 0; i < 3; i++) {
      int c = px >> (16 - 8 * i) & 0xff;

      if (c < want[i] - 1 || c > want[i] + 1)
         return 0;
   }
   return 1;
}

static int
check(int maj, int min, int prof, int fwd, int max)
{
   const char *name = prof == CORE ? " core" : prof == COMPAT ? " compat" : "";
   int want = maj * 10 + min, fails = 0;
   EGLContext x = create(maj, min, prof, fwd);

   printf("%d.%d%s%s: ", maj, min, name, fwd ? " forward-compatible" : "");
   if (want > max) {
      EGLint e = eglGetError();

      if (x != EGL_NO_CONTEXT) {
         printf("FAIL: a context above %d.%d\n", max / 10, max % 10);
         eglDestroyContext(dpy, x);
         return 1;
      }
      printf("%s (0x%x)\n", e == EGL_BAD_MATCH ? "EGL_BAD_MATCH" : "FAIL", e);
      return e != EGL_BAD_MATCH;
   }
   if (x == EGL_NO_CONTEXT) {
      printf("FAIL: no context (0x%x)\n", eglGetError());
      return 1;
   }
   if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, x)) {
      printf("FAIL: eglMakeCurrent 0x%x\n", eglGetError());
      eglDestroyContext(dpy, x);
      return 1;
   }

   GLint gmaj = 0, gmin = 0, flags = 0, mask = 0;
   int compat_ext;
   unsigned px;

   glGetIntegerv(GL_MAJOR_VERSION, &gmaj);
   glGetIntegerv(GL_MINOR_VERSION, &gmin);
   glGetIntegerv(GL_CONTEXT_FLAGS, &flags);
   if (gmaj * 10 + gmin >= 32)
      glGetIntegerv(GL_CONTEXT_PROFILE_MASK, &mask);
   compat_ext = has_ext("GL_ARB_compatibility");
   px = draw();
   printf("%d.%d, flags 0x%x, profile 0x%x, ARB_compatibility %d, "
          "pixel %06x",
          gmaj, gmin, flags, mask, compat_ext, px);

   if (gmaj * 10 + gmin < want) {
      printf(", FAIL: below %d.%d", maj, min);
      fails++;
   }
   if (fwd && (!(flags & GL_CONTEXT_FLAG_FORWARD_COMPATIBLE_BIT) ||
               compat_ext)) {
      printf(", FAIL: not forward compatible");
      fails++;
   }
   if (want >= 32 && prof &&
       (!(mask & (prof == CORE ? GL_CONTEXT_CORE_PROFILE_BIT
                               : GL_CONTEXT_COMPATIBILITY_PROFILE_BIT)) ||
        compat_ext != (prof == COMPAT))) {
      printf(", FAIL: not the profile asked");
      fails++;
   }
   if (!color_ok(px)) {
      printf(", FAIL: pixel");
      fails++;
   }
   if (glGetError() != GL_NO_ERROR) {
      printf(", FAIL: GL error");
      fails++;
   }
   printf("\n");
   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglDestroyContext(dpy, x);
   return fails != 0;
}

int
main(void)
{
   static const EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
                               EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE};
   static const struct { int maj, min, prof, fwd; } req[] = {
      {3, 0, 0, 0},      {3, 0, 0, 1},    {3, 1, 0, 0},
      {3, 1, 0, 1},      {3, 1, CORE, 0}, {3, 2, CORE, 0},
      {3, 2, CORE, 1},   {3, 2, COMPAT, 0}, {3, 3, CORE, 0},
      {3, 3, CORE, 1},
   };
   int max = 0, fails = 0;
   EGLint n;

   dpy = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA,
                               EGL_DEFAULT_DISPLAY, NULL);
   if (!eglInitialize(dpy, NULL, NULL) || !eglBindAPI(EGL_OPENGL_API) ||
       !eglChooseConfig(dpy, ca, &cfg, 1, &n) || n < 1) {
      printf("FAIL: no desktop GL config\n");
      return 2;
   }
   for (int v = 33; v >= 30 && !max; v--) {
      EGLContext x = create(v / 10, v % 10, v >= 32 ? CORE : 0, 0);

      if (x != EGL_NO_CONTEXT) {
         max = v;
         eglDestroyContext(dpy, x);
      }
   }
   if (!max) {
      printf("FAIL: no 3.x context\n");
      return 1;
   }
   printf("highest core version %d.%d\n", max / 10, max % 10);
   for (unsigned i = 0; i < sizeof(req) / sizeof(req[0]); i++)
      fails += check(req[i].maj, req[i].min, req[i].prof, req[i].fwd, max);
   printf("%s: %d of %u\n", fails ? "FAIL" : "PASS", fails,
          (unsigned)(sizeof(req) / sizeof(req[0])));
   eglTerminate(dpy);
   return fails != 0;
}
