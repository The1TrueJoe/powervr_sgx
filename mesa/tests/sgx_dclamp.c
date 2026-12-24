/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * GL_EXT_depth_clamp (ARB_depth_clamp's ES name) on a 720x480 ES2 pbuffer
 * with a 24-bit depth buffer: the clamp's results, then what it costs.
 *
 * Checks (white pixels over the whole surface, depth test as listed):
 *   1  clamp off, quad at z 1.5, no depth test     none (clipped by far)
 *   2  clamp on, same                              all
 *   3  clamp on, z 1.5, LESS against a clear of 1   none (clamped to 1.0)
 *   4  clamp on, z 1.5, LEQUAL against 1            all
 *   5  clamp on, z -1.5, GREATER against 0          none (clamped to 0.0)
 *   6  clamp on, z -1.5, GEQUAL against 0           all
 *   7  clamp on, z 0.5, LESS against 1              all (inside: as before)
 *   8  clamp off again, z 1.5, no depth test        none
 *
 * Cost: 64 full-surface quads front to back (z -0.9 to 0.9), depth test
 * LESS, writes on, 20 frames a run, ms a frame (median), clamp off and on in
 * turn, four runs each.  Without the extension only the off runs.
 *
 *   sgx_dclamp
 *
 * zig cc -target x86_64-linux-gnu.2.36 -I<mesa include> -o sgx_dclamp
 * sgx_dclamp.c -ldl
 */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#define EGL_EGL_PROTOTYPES 0
#define GL_GLEXT_PROTOTYPES 1
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

#ifndef GL_DEPTH_CLAMP_EXT
#define GL_DEPTH_CLAMP_EXT 0x864F
#endif

#define W 720
#define H 480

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
G(glClearDepthf);
G(glClear);
G(glViewport);
G(glReadPixels);
G(glGetString);
G(glFinish);
G(glGetError);
G(glCreateShader);
G(glShaderSource);
G(glCompileShader);
G(glCreateProgram);
G(glAttachShader);
G(glLinkProgram);
G(glGetProgramiv);
G(glUseProgram);
G(glBindAttribLocation);
G(glVertexAttribPointer);
G(glEnable);
G(glDisable);
G(glDepthFunc);
G(glDepthMask);
G(glEnableVertexAttribArray);
G(glDrawArrays);
G(glGetUniformLocation);
G(glUniform4f);

static GLint color;
static unsigned char px[W * H * 4];

static void
quad(float z)
{
   float a[4][4] = {{-1, -1, z, 1}, {1, -1, z, 1}, {-1, 1, z, 1}, {1, 1, z, 1}};

   glVertexAttribPointer_(0, 4, GL_FLOAT, GL_FALSE, 0, a);
   glDrawArrays_(GL_TRIANGLE_STRIP, 0, 4);
}

static int
white(void)
{
   int n = 0;

   glReadPixels_(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (int i = 0; i < W * H; i++)
      n += px[4 * i] > 128;
   return n;
}

/* clamp, the quad's z, the depth function (0: no test) against clear d */
static int
step(const char *name, int clamp, float z, GLenum func, float d, int want)
{
   int n, ok;

   (clamp ? glEnable_ : glDisable_)(GL_DEPTH_CLAMP_EXT);
   glClearColor_(0, 0, 0, 0);
   glClearDepthf_(d);
   glClear_(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
   if (func) {
      glEnable_(GL_DEPTH_TEST);
      glDepthFunc_(func);
   } else {
      glDisable_(GL_DEPTH_TEST);
   }
   glUniform4f_(color, 1, 1, 1, 1);
   quad(z);
   n = white();
   ok = n == want && glGetError_() == GL_NO_ERROR;
   printf("%s %s: %d, want %d\n", ok ? "PASS" : "FAIL", name, n, want);
   return !ok;
}

static double
now(void)
{
   struct timespec t;

   clock_gettime(CLOCK_MONOTONIC, &t);
   return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static int
cmp(const void *a, const void *b)
{
   double x = *(const double *)a, y = *(const double *)b;

   return x < y ? -1 : x > y;
}

/* ms a frame, the median of 20 */
static double
run(int clamp)
{
   double t[20];

   (clamp ? glEnable_ : glDisable_)(GL_DEPTH_CLAMP_EXT);
   glEnable_(GL_DEPTH_TEST);
   glDepthFunc_(GL_LESS);
   glDepthMask_(GL_TRUE);
   glClearDepthf_(1);
   for (int f = -2; f < 20; f++) {
      double t0 = now();

      glClear_(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
      for (int i = 0; i < 64; i++) {
         glUniform4f_(color, (i & 7) / 7.0f, (i >> 3) / 7.0f, 0.5f, 1);
         quad(-0.9f + 1.8f * i / 63);
      }
      glReadPixels_(W / 2, H / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
      if (f >= 0)
         t[f] = now() - t0;
   }
   qsort(t, 20, sizeof(t[0]), cmp);
   return (t[9] + t[10]) / 2;
}

int
main(void)
{
   void *egl = dlopen("libEGL.so.1", RTLD_NOW);
   PFNEGLGETDISPLAYPROC getdisplay;
   PFNEGLINITIALIZEPROC initialize;
   PFNEGLBINDAPIPROC bindapi;
   PFNEGLCHOOSECONFIGPROC chooseconfig;
   PFNEGLCREATECONTEXTPROC createcontext;
   PFNEGLCREATEPBUFFERSURFACEPROC createpbuffer;
   PFNEGLMAKECURRENTPROC makecurrent;
   EGLDisplay d;
   EGLConfig cfg;
   EGLSurface s;
   EGLContext c;
   EGLint n = 0;
   const char *ext;
   int fails = 0, have;
   GLuint prog;

   if (!egl)
      return 2;
   gpa = (PFNEGLGETPROCADDRESSPROC)dlsym(egl, "eglGetProcAddress");
   getdisplay = (void *)dlsym(egl, "eglGetDisplay");
   initialize = (void *)dlsym(egl, "eglInitialize");
   bindapi = (void *)dlsym(egl, "eglBindAPI");
   chooseconfig = (void *)dlsym(egl, "eglChooseConfig");
   createcontext = (void *)dlsym(egl, "eglCreateContext");
   createpbuffer = (void *)dlsym(egl, "eglCreatePbufferSurface");
   makecurrent = (void *)dlsym(egl, "eglMakeCurrent");
   d = getdisplay(EGL_DEFAULT_DISPLAY);
   if (!initialize(d, NULL, NULL))
      return 2;
   bindapi(EGL_OPENGL_ES_API);
   EGLint ca[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RED_SIZE, 8,
                  EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                  EGL_DEPTH_SIZE, 24, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                  EGL_NONE};
   if (!chooseconfig(d, ca, &cfg, 1, &n) || !n) {
      printf("FAIL no EGL config\n");
      return 2;
   }
   EGLint sa[] = {EGL_WIDTH, W, EGL_HEIGHT, H, EGL_NONE};
   EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   s = createpbuffer(d, cfg, sa);
   c = createcontext(d, cfg, EGL_NO_CONTEXT, xa);
   if (!s || !c || !makecurrent(d, s, s, c)) {
      printf("FAIL no ES2 context\n");
      return 2;
   }
   GET(glClearColor);
   GET(glClearDepthf);
   GET(glClear);
   GET(glViewport);
   GET(glReadPixels);
   GET(glGetString);
   GET(glFinish);
   GET(glGetError);
   GET(glCreateShader);
   GET(glShaderSource);
   GET(glCompileShader);
   GET(glCreateProgram);
   GET(glAttachShader);
   GET(glLinkProgram);
   GET(glGetProgramiv);
   GET(glUseProgram);
   GET(glBindAttribLocation);
   GET(glVertexAttribPointer);
   GET(glEnable);
   GET(glDisable);
   GET(glDepthFunc);
   GET(glDepthMask);
   GET(glEnableVertexAttribArray);
   GET(glDrawArrays);
   GET(glGetUniformLocation);
   GET(glUniform4f);

   printf("renderer: %s\n", glGetString_(GL_RENDERER));
   ext = (const char *)glGetString_(GL_EXTENSIONS);
   have = ext && strstr(ext, "GL_EXT_depth_clamp");
   printf("%s GL_EXT_depth_clamp\n", have ? "have" : "no");
   {
      static const char *vs = "attribute vec4 p;\n"
                              "void main() { gl_Position = p; }\n";
      static const char *fs = "precision mediump float;\n"
                              "uniform vec4 c;\n"
                              "void main() { gl_FragColor = c; }\n";
      GLuint v = glCreateShader_(GL_VERTEX_SHADER);
      GLuint f = glCreateShader_(GL_FRAGMENT_SHADER);
      GLint ok = 0;

      glShaderSource_(v, 1, &vs, NULL);
      glCompileShader_(v);
      glShaderSource_(f, 1, &fs, NULL);
      glCompileShader_(f);
      prog = glCreateProgram_();
      glAttachShader_(prog, v);
      glAttachShader_(prog, f);
      glBindAttribLocation_(prog, 0, "p");
      glLinkProgram_(prog);
      glGetProgramiv_(prog, GL_LINK_STATUS, &ok);
      if (!ok) {
         printf("FAIL link\n");
         return 2;
      }
   }
   glUseProgram_(prog);
   color = glGetUniformLocation_(prog, "c");
   glEnableVertexAttribArray_(0);
   glViewport_(0, 0, W, H);

   if (have) {
      fails += step("1 off, z 1.5", 0, 1.5f, 0, 1, 0);
      fails += step("2 on, z 1.5", 1, 1.5f, 0, 1, W * H);
      fails += step("3 on, z 1.5 LESS 1", 1, 1.5f, GL_LESS, 1, 0);
      fails += step("4 on, z 1.5 LEQUAL 1", 1, 1.5f, GL_LEQUAL, 1, W * H);
      fails += step("5 on, z -1.5 GREATER 0", 1, -1.5f, GL_GREATER, 0, 0);
      fails += step("6 on, z -1.5 GEQUAL 0", 1, -1.5f, GL_GEQUAL, 0, W * H);
      fails += step("7 on, z 0.5 LESS 1", 1, 0.5f, GL_LESS, 1, W * H);
      fails += step("8 off, z 1.5", 0, 1.5f, 0, 1, 0);
   }
   for (int r = 0; r < 4; r++) {
      double off = run(0);

      if (have)
         printf("cost run %d: off %.2f ms, on %.2f ms\n", r, off, run(1));
      else
         printf("cost run %d: off %.2f ms\n", r, off);
   }
   printf("%s: %d failed\n", fails ? "FAIL" : "PASS", fails);
   return !!fails;
}
