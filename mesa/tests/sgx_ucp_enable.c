/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * A user clip plane enabled after the program has drawn without it (issue
 * #73).  st lowers the planes into the vertex shader, and the variant for a
 * new enable reads the plane from a constant the program didn't have before:
 * it has to be uploaded with the enable, not only when something else (such
 * as glLoadIdentity) dirties the constants.  Nothing below touches the
 * matrices between the steps, except where a step says so.
 *
 * Each step draws a white quad over black into a 64x64 pbuffer and counts
 * the lit pixels per quadrant (bottom left, bottom right, top left, top
 * right; 1024 each).  Plane 0 keeps x >= 0, plane 1 y >= 0.  The same
 * steps run with fixed function (glBegin) and with a GLSL 1.20 program
 * that writes gl_ClipVertex, each in its own first use:
 *
 *   1  no plane                  2  plane 0 enabled          3  drawn again
 *   4  after glLoadIdentity      5  plane 0 disabled         6  enabled again
 *   7  plane 1 enabled too (first use of plane 1)
 *   8  plane 0 disabled: plane 1 alone
 *   9  plane 1 changed to keep y <= 0, no enable change
 *
 *   sgx_ucp_enable [ff|glsl...]
 *
 * zig cc -target x86_64-linux-gnu.2.36 -I<mesa include> -o sgx_ucp_enable
 * sgx_ucp_enable.c -ldl
 */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define EGL_EGL_PROTOTYPES 0
#define GL_GLEXT_PROTOTYPES 1
#include <EGL/egl.h>
#include <GL/gl.h>
#include <GL/glext.h>

#define S 64
#define Q (S / 2 * S / 2)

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
G(glEnable);
G(glDisable);
G(glClipPlane);
G(glMatrixMode);
G(glLoadIdentity);
G(glReadPixels);
G(glBegin);
G(glEnd);
G(glVertex2f);
G(glColor3f);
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

static const double keep_right[4] = {1, 0, 0, 0}, keep_top[4] = {0, 1, 0, 0},
                    keep_bottom[4] = {0, -1, 0, 0};

/* lit pixels per quadrant: bottom left, bottom right, top left, top right */
static void
draw_count(int *q)
{
   static unsigned char px[S * S * 4];

   glClearColor_(0, 0, 0, 0);
   glClear_(GL_COLOR_BUFFER_BIT);
   glColor3f_(1, 1, 1);
   glBegin_(GL_QUADS);
   glVertex2f_(-1, -1);
   glVertex2f_(1, -1);
   glVertex2f_(1, 1);
   glVertex2f_(-1, 1);
   glEnd_();
   glFinish_();
   glReadPixels_(0, 0, S, S, GL_RGBA, GL_UNSIGNED_BYTE, px);
   memset(q, 0, 4 * sizeof(*q));
   for (int y = 0; y < S; y++)
      for (int x = 0; x < S; x++)
         if (px[4 * (y * S + x)] > 128)
            q[(y >= S / 2) * 2 + (x >= S / 2)]++;
}

static int
step(const char *mode, const char *name, unsigned want_mask)
{
   int q[4], ok = 1;

   draw_count(q);
   for (unsigned i = 0; i < 4; i++)
      ok &= q[i] == (want_mask >> i & 1 ? Q : 0);
   ok &= glGetError_() == GL_NO_ERROR;
   printf("%s %s %s: %d %d %d %d, want %d %d %d %d\n", ok ? "PASS" : "FAIL",
          mode, name, q[0], q[1], q[2], q[3], want_mask & 1 ? Q : 0,
          want_mask & 2 ? Q : 0, want_mask & 4 ? Q : 0, want_mask & 8 ? Q : 0);
   return !ok;
}

static GLuint
program(void)
{
   const char *vs = "#version 120\nvoid main() {\n"
                    "   gl_Position = ftransform();\n"
                    "   gl_ClipVertex = gl_ModelViewMatrix * gl_Vertex;\n}\n";
   const char *fs =
      "#version 120\nvoid main() { gl_FragColor = vec4(1.0); }\n";
   GLuint p = glCreateProgram_();
   GLuint v = glCreateShader_(GL_VERTEX_SHADER),
          f = glCreateShader_(GL_FRAGMENT_SHADER);
   GLint ok = 0;

   glShaderSource_(v, 1, &vs, NULL);
   glCompileShader_(v);
   glShaderSource_(f, 1, &fs, NULL);
   glCompileShader_(f);
   glAttachShader_(p, v);
   glAttachShader_(p, f);
   glLinkProgram_(p);
   glGetProgramiv_(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      printf("link failed\n");
      exit(2);
   }
   return p;
}

/* quadrant masks: bit 0 bottom left, 1 bottom right, 2 top left, 3 top right */
#define ALL 0xf
#define RIGHT 0xa
#define TOP 0xc
#define BOTTOM 0x3

static int
run(const char *mode)
{
   int fails = 0;

   if (strcmp(mode, "ff") && strcmp(mode, "glsl")) {
      printf("no case %s\n", mode);
      return 1;
   }
   for (unsigned i = 0; i < 2; i++)
      glDisable_(GL_CLIP_PLANE0 + i);
   glMatrixMode_(GL_PROJECTION);
   glLoadIdentity_();
   glMatrixMode_(GL_MODELVIEW);
   glLoadIdentity_();
   glClipPlane_(GL_CLIP_PLANE0, keep_right);
   glClipPlane_(GL_CLIP_PLANE1, keep_top);
   glUseProgram_(!strcmp(mode, "glsl") ? program() : 0);

   fails += step(mode, "1 no plane", ALL);
   glEnable_(GL_CLIP_PLANE0);
   fails += step(mode, "2 plane0 enabled", RIGHT);
   fails += step(mode, "3 plane0 again", RIGHT);
   glLoadIdentity_();
   fails += step(mode, "4 after glLoadIdentity", RIGHT);
   glDisable_(GL_CLIP_PLANE0);
   fails += step(mode, "5 plane0 disabled", ALL);
   glEnable_(GL_CLIP_PLANE0);
   fails += step(mode, "6 plane0 enabled again", RIGHT);
   glEnable_(GL_CLIP_PLANE1);
   fails += step(mode, "7 plane1 enabled too", RIGHT & TOP);
   glDisable_(GL_CLIP_PLANE0);
   fails += step(mode, "8 plane1 alone", TOP);
   glClipPlane_(GL_CLIP_PLANE1, keep_bottom);
   fails += step(mode, "9 plane1 changed", BOTTOM);
   glDisable_(GL_CLIP_PLANE1);
   glUseProgram_(0);
   return fails;
}

int
main(int argc, char **argv)
{
   static const char *all[] = {"ff", "glsl"};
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
   EGLint ca[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RED_SIZE, 8,
                  EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_NONE};
   EGLConfig cfg;
   EGLint n = 0;
   if (!chooseconfig(d, ca, &cfg, 1, &n) || !n)
      return 2;
   EGLint sa[] = {EGL_WIDTH, S, EGL_HEIGHT, S, EGL_NONE};
   EGLSurface s = createpbuffer(d, cfg, sa);
   EGLContext c = createcontext(d, cfg, EGL_NO_CONTEXT, NULL);
   if (!s || !c || !makecurrent(d, s, s, c))
      return 2;
   GET(glClearColor);
   GET(glClear);
   GET(glViewport);
   GET(glEnable);
   GET(glDisable);
   GET(glClipPlane);
   GET(glMatrixMode);
   GET(glLoadIdentity);
   GET(glReadPixels);
   GET(glBegin);
   GET(glEnd);
   GET(glVertex2f);
   GET(glColor3f);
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
   printf("renderer: %s\n", glGetString_(GL_RENDERER));
   glViewport_(0, 0, S, S);

   int fails = 0;
   if (argc > 1)
      for (int i = 1; i < argc; i++)
         fails += run(argv[i]);
   else
      for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]); i++)
         fails += run(all[i]);
   printf("%s: %d failed\n", fails ? "FAIL" : "PASS", fails);
   return !!fails;
}
