/*
 * Copyright © 2026 servidorjarvis1-svg
 * SPDX-License-Identifier: MIT
 */

/*
 * glClearStencil's value is masked to the stencil buffer's bits (GL 2.0
 * §4.2.3: "s is masked with 2^m - 1", m the buffer's bits), so a value
 * outside 0..255 clears the low byte of it.  Gallium hands the clear value
 * sign-extended from glClearStencil's GLint, and sgxws_clear's -1 means
 * "leave the stencil": a negative value cleared nothing, and dEQP's
 * functional.depth_stencil_clear.depth_stencil (a random stencil clear,
 * 0xffff..c0) read a stencil of 0 where the reference expects 0xc0.
 *
 *   sgx_clearstencil   exit 0 when every clear value lands its low byte
 *
 * The stencil is read through 32 GL_LEQUAL quads whose green is the largest
 * step that passed: S = floor(green / 255 * 31) * 8, as dEQP visualizes it.
 *
 * zig cc -target x86-linux-gnu.2.36 -isystem <root>/usr/include \
 *   -o sgx_clearstencil sgx_clearstencil.c \
 *   <root>/usr/lib/i386-linux-gnu/libEGL.so.1 \
 *   <root>/usr/lib/i386-linux-gnu/libGLESv2.so.2
 */
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <stdio.h>
#include <stdlib.h>

#define SZ 256

static const char *vs = "attribute vec4 a; void main(){ gl_Position = a; }";
static const char *fs = "uniform mediump vec4 u; void main()"
                        "{ gl_FragColor = u; }";

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = glCreateShader(type);

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   return s;
}

/* the stencil an LEQUAL ramp reads: 32 quads, green = the last step that
 * passed, S = floor(green / 255 * 31) * 8 (a multiple of 8) */
static int
read_stencil(GLuint prog)
{
   static const unsigned char ix[6] = {0, 1, 2, 2, 1, 3};
   static const float pos[8] = {-1, -1, 1, -1, -1, 1, 1, 1};
   unsigned char px[4];
   GLint loc = glGetUniformLocation(prog, "u");

   glUseProgram(prog);
   glClearColor(0, 0, 0, 1);
   glClear(GL_COLOR_BUFFER_BIT);
   glEnable(GL_STENCIL_TEST);
   glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
   glColorMask(0, 1, 0, 0);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, pos);
   for (int n = 0; n < 32; n++) {
      glStencilFunc(GL_LEQUAL, 8 * n, 0xff);
      glUniform4f(loc, 0, n / 31.0f, 0, 1);
      glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_BYTE, ix);
   }
   glDisable(GL_STENCIL_TEST);
   glColorMask(1, 1, 1, 1);
   glFinish();
   glReadPixels(SZ / 2, SZ / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   return (int)((px[1] / 255.0f * 31.0f) + 0.5f) * 8;
}

int
main(void)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint major, minor, n;
   static const int vals[] = {192, -64, 448, -256, 0, 255};
   int fails = 0;
   GLuint prog;
   GLint sbits = 0;

   if (!eglInitialize(d, &major, &minor)) {
      printf("no EGL\n");
      return 2;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                  EGL_SURFACE_TYPE,    EGL_PBUFFER_BIT,
                  EGL_DEPTH_SIZE,      24,
                  EGL_STENCIL_SIZE,    8,
                  EGL_NONE};
   EGLConfig c;

   if (!eglChooseConfig(d, ca, &c, 1, &n) || n < 1)
      return 2;
   EGLint pa[] = {EGL_WIDTH, SZ, EGL_HEIGHT, SZ, EGL_NONE};
   EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   EGLSurface sf = eglCreatePbufferSurface(d, c, pa);
   EGLContext x = eglCreateContext(d, c, EGL_NO_CONTEXT, xa);

   if (!eglMakeCurrent(d, sf, sf, x)) {
      printf("no context (%#x)\n", eglGetError());
      return 2;
   }
   glGetIntegerv(GL_STENCIL_BITS, &sbits);
   if (sbits != 8) {
      printf("no 8-bit stencil (GL_STENCIL_BITS %d)\n", sbits);
      return 2;
   }
   glViewport(0, 0, SZ, SZ);
   prog = glCreateProgram();
   glAttachShader(prog, shader(GL_VERTEX_SHADER, vs));
   glAttachShader(prog, shader(GL_FRAGMENT_SHADER, fs));
   glBindAttribLocation(prog, 0, "a");
   glLinkProgram(prog);
   glStencilMask(0xff);

   for (unsigned i = 0; i < sizeof vals / sizeof *vals; i++) {
      int want = vals[i] & 0xff, got;

      glClearStencil(0);
      glClear(GL_STENCIL_BUFFER_BIT);
      glClearStencil(vals[i]);
      glClear(GL_STENCIL_BUFFER_BIT);
      got = read_stencil(prog);
      /* the ramp reads the low 5 bits of the step, S rounded down to 8 */
      printf("  glClearStencil %4d -> S %3d (expected %3d) %s\n", vals[i], got,
             want & ~7, (got & ~7) == (want & ~7) ? "ok" : "MISMATCH");
      if ((got & ~7) != (want & ~7))
         fails++;
   }
   printf("sgx_clearstencil: %d failed\n", fails);
   return fails ? 1 : 0;
}
