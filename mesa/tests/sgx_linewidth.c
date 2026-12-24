/*
 * Copyright © 2026 servidorjarvis1-svg
 * SPDX-License-Identifier: MIT
 */

/*
 * A line as wide as GL_ALIASED_LINE_WIDTH_RANGE says it can be, has to
 * rasterize that many pixels across.  ISPB b8-15 is the width times 16
 * truncated at 0xff (docs/STATE.md, "Lines and points"), so a range that
 * ends at 16 asks for 0xff = 15.9375 and the widest line comes out 15
 * pixels: dEQP-GLES2 takes that maximum as the last iteration of
 * functional.rasterization.primitives.*_wide and found 15 where 16 were
 * expected.
 *
 *   sgx_linewidth   exit 0 when every width draws its own count
 *
 * zig cc -target x86-linux-gnu.2.36 -isystem <root>/usr/include -o sgx_linewidth
 * sgx_linewidth.c <root>/usr/lib/i386-linux-gnu/libEGL.so.1
 * <root>/usr/lib/i386-linux-gnu/libGLESv2.so.2
 */
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <stdio.h>
#include <stdlib.h>

#define SZ 256

int
main(void)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint major, minor, n;
   int fails = 0;
   GLfloat range[2];
   GLuint p, s;
   static unsigned char px[SZ * 4];
   const char *vs = "attribute vec4 a; void main(){ gl_Position = a; }";
   const char *fs = "precision mediump float; void main()"
                    "{ gl_FragColor = vec4(0.0, 1.0, 0.0, 1.0); }";

   if (!eglInitialize(d, &major, &minor)) {
      printf("no EGL\n");
      return 2;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                  EGL_SURFACE_TYPE,    EGL_PBUFFER_BIT,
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
   p = glCreateProgram();
   for (int i = 0; i < 2; i++) {
      s = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
      glShaderSource(s, 1, i ? &fs : &vs, NULL);
      glCompileShader(s);
      glAttachShader(p, s);
   }
   glBindAttribLocation(p, 0, "a");
   glLinkProgram(p);
   glUseProgram(p);
   glViewport(0, 0, SZ, SZ);
   glGetFloatv(GL_ALIASED_LINE_WIDTH_RANGE, range);
   printf("GL_ALIASED_LINE_WIDTH_RANGE = [%g, %g]\n", range[0], range[1]);
   for (int k = 0; k < 3; k++) {
      float w = k == 0 ? 1.0f : k == 1 ? 5.0f : range[1];
      /* a vertical line through the middle of the target: its width is the
       * number of columns it covers */
      const float v[] = {2.0f * 100.5f / SZ - 1, 2.0f * 20 / SZ - 1, 0,
                         2.0f * 100.5f / SZ - 1, 2.0f * 236 / SZ - 1, 0};
      int cols = 0, first = -1, last = -1;

      glClearColor(0, 0, 0, 1);
      glClear(GL_COLOR_BUFFER_BIT);
      glLineWidth(w);
      glEnableVertexAttribArray(0);
      glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, v);
      glDrawArrays(GL_LINES, 0, 2);
      glReadPixels(0, SZ / 2, SZ, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
      for (int i = 0; i < SZ; i++)
         if (px[4 * i + 1] > 128) {
            cols++;
            if (first < 0)
               first = i;
            last = i;
         }
      int want = (int)(w + 0.5f);

      printf("  width %5.1f -> %2d columns (x %d..%d), want %d: %s\n", w, cols,
             first, last, want, cols == want ? "ok" : "FAIL");
      fails += cols != want;
   }
   printf("result: %d failed\n", fails);
   glFinish();
   return fails != 0;
}
