/*
 * Copyright © 2026 servidorjarvis1-svg
 * SPDX-License-Identifier: MIT
 */

/*
 * GL_EXT_clip_control's [0,1] clip depth, checked per pixel: a 64x64 ES2
 * pbuffer, the same quad drawn in both clip depth modes, the depth test off
 * and the colour read back whole after each step.  The TA clips z to
 * [-w, w] whichever the mode; a [0,1] clip's z < 0 must be clipped by the
 * vertex program's own plane (sgx: add_halfz_clip_plane) or the fragment
 * reaches the ISP with its depth clamped to 0 instead of the clear's value:
 *
 *   1  default mode (-1,1), quad z -0.5..0.5     all white
 *   2  [0,1] mode, same quad                      left half black (z < 0)
 *   3  [0,1] mode, quad all at z = -0.5           all black
 *   4  [0,1] mode, quad z -0.5..-0.25             all black (nothing in front)
 *   5  [0,1] mode, quad z 0..0.5                  all white
 *   6  back to the default mode, quad z -0.5..0.5 all white
 *
 * (step 1 and 6 are the [-1,1] path's: the fix must not clip there.)
 *
 *   sgx_clip01
 *
 * zig cc -target x86_64-linux-gnu.2.36 -I<mesa include> -o sgx_clip01
 * sgx_clip01.c -ldl
 */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define EGL_EGL_PROTOTYPES 0
#define GL_GLEXT_PROTOTYPES 1
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

#define S 64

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
G(glDisable);
G(glEnableVertexAttribArray);
G(glDrawArrays);
G(glClipControlEXT);

static GLuint prog;

/* four vertices, x y z w; the quad is two triangles of a strip */
static void
draw(float zl, float zr)
{
   static const float v[4][4] = {
      {-1, -1, 0, 1}, {1, -1, 0, 1}, {-1, 1, 0, 1}, {1, 1, 0, 1}};
   float a[4][4];

   memcpy(a, v, sizeof(a));
   for (unsigned i = 0; i < 4; i++)
      a[i][2] = a[i][0] < 0 ? zl : zr;
   glClearColor_(0, 0, 0, 0);
   glClear_(GL_COLOR_BUFFER_BIT);
   glUseProgram_(prog);
   glVertexAttribPointer_(0, 4, GL_FLOAT, GL_FALSE, 0, a);
   glEnableVertexAttribArray_(0);
   glDrawArrays_(GL_TRIANGLE_STRIP, 0, 4);
   glFinish_();
}

static void
count(int *left, int *right)
{
   static unsigned char px[S * S * 4];

   glReadPixels_(0, 0, S, S, GL_RGBA, GL_UNSIGNED_BYTE, px);
   *left = *right = 0;
   for (int y = 0; y < S; y++)
      for (int x = 0; x < S; x++)
         if (px[4 * (y * S + x)] > 128) {
            if (x < S / 2)
               (*left)++;
            else
               (*right)++;
         }
}

static int
step(const char *name, float zl, float zr, int want_l, int want_r)
{
   int l, r, ok;

   draw(zl, zr);
   count(&l, &r);
   ok = l == want_l && r == want_r && glGetError_() == GL_NO_ERROR;
   printf("%s %s: %d %d, want %d %d\n", ok ? "PASS" : "FAIL", name, l, r,
          want_l, want_r);
   return !ok;
}

int
main(int argc, char **argv)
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
   int fails = 0;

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
   EGLint sa[] = {EGL_WIDTH, S, EGL_HEIGHT, S, EGL_NONE};
   EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   s = createpbuffer(d, cfg, sa);
   c = createcontext(d, cfg, EGL_NO_CONTEXT, xa);
   if (!s || !c || !makecurrent(d, s, s, c)) {
      printf("FAIL no ES2 context\n");
      return 2;
   }
   GET(glClearColor);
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
   GET(glDisable);
   GET(glEnableVertexAttribArray);
   GET(glDrawArrays);

   printf("renderer: %s\n", glGetString_(GL_RENDERER));
   ext = (const char *)glGetString_(GL_EXTENSIONS);
   int have = ext && strstr(ext, "GL_EXT_clip_control");
   printf("%s GL_EXT_clip_control in GL_EXTENSIONS\n",
          have ? "PASS" : "FAIL");
   fails += !have;
   glClipControlEXT_ = (void *)gpa("glClipControlEXT");
   if (!glClipControlEXT_) {
      printf("FAIL no glClipControlEXT\n");
      return 1;
   }
   {
      static const char *vs = "attribute vec4 p;\n"
                              "void main() { gl_Position = p; }\n";
      static const char *fs = "precision mediump float;\n"
                              "void main() { gl_FragColor = vec4(1.0); }\n";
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
   glViewport_(0, 0, S, S);
   glDisable_(GL_DEPTH_TEST);

   fails += step("1 default, z -0.5..0.5", -0.5f, 0.5f, S / 2 * S, S / 2 * S);
   glClipControlEXT_(GL_LOWER_LEFT_EXT, GL_ZERO_TO_ONE_EXT);
   fails += step("2 [0,1], z -0.5..0.5", -0.5f, 0.5f, 0, S / 2 * S);
   fails += step("3 [0,1], z -0.5", -0.5f, -0.5f, 0, 0);
   fails += step("4 [0,1], z -0.5..-0.25", -0.5f, -0.25f, 0, 0);
   fails += step("5 [0,1], z 0..0.5", 0.0f, 0.5f, S / 2 * S, S / 2 * S);
   glClipControlEXT_(GL_LOWER_LEFT_EXT, GL_NEGATIVE_ONE_TO_ONE_EXT);
   fails += step("6 default again, z -0.5..0.5", -0.5f, 0.5f, S / 2 * S,
                 S / 2 * S);
   printf("%s: %d failed\n", fails ? "FAIL" : "PASS", fails);
   return !!fails;
}
