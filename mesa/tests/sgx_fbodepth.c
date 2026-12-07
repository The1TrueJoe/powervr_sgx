/*
 * Copyright © 2026 servidorjarvis1-svg
 * SPDX-License-Identifier: MIT
 */

/*
 * A depth buffer cleared to 1.0 before its first render, then used by a
 * render of its own.  dEQP-GLES2's
 * fbo.render.shared_colorbuffer.<colorbuffer>_depth_component16 does it: fbo
 * A owns the colour texture and a depth buffer and draws green at z = 0;
 * fbo B attaches A's colour with a depth buffer of its own, clears that to
 * 1.0, and draws red over the top-right quadrant at z = 0.5.  The quadrant
 * must be red.
 *
 * A render that starts with a clear of all the depth need load nothing (it
 * starts at 1.0), but its ZLS buffer is what a later render at this size
 * loads: a 1.0 clear that writes nothing leaves it holding whatever the
 * buffer had, and the quadrant at z = 0.5 is then dropped (measured: 0 of
 * the 1024 pixels red).
 *
 *   clear            B's depth cleared after A's colour is attached (dEQP's
 *                    order)          before   cleared while B is depth-only,
 *                                     a render of its own
 *   off              the quadrant with the depth test disabled: the control
 *                    that says the draw reaches A's colour at all
 *   fresh            A's depth never written
 *
 *   sgx_fbodepth   exit 0 when every case draws its 32x32 quadrant
 *
 * zig cc -target x86-linux-gnu.2.36 -isystem <root>/usr/include -o sgx_fbodepth
 * sgx_fbodepth.c <root>/usr/lib/i386-linux-gnu/libEGL.so.1 \
 *   <root>/usr/lib/i386-linux-gnu/libGLESv2.so.2
 */
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef GL_DEPTH_COMPONENT24_OES
#define GL_DEPTH_COMPONENT24_OES 0x81A6
#endif

#define SZ 128
#define WANT 1024 /* the 32x32 quadrant of a 128x128 render */

static GLuint prog, g_col;
static int fails;

static GLuint
mk_prog(void)
{
   const char *vs = "attribute vec4 a_pos; attribute vec2 a_uv;\n"
                    "varying vec2 v_uv;\n"
                    "void main(){ v_uv = a_uv; gl_Position = a_pos; }\n";
   const char *fs = "precision mediump float; uniform vec4 u_col;\n"
                    "varying vec2 v_uv;\n"
                    "void main(){ gl_FragColor = u_col; }\n";
   GLuint p = glCreateProgram();

   for (int i = 0; i < 2; i++) {
      GLuint s = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);

      glShaderSource(s, 1, i ? &fs : &vs, NULL);
      glCompileShader(s);
      glAttachShader(p, s);
   }
   glBindAttribLocation(p, 0, "a_pos");
   glBindAttribLocation(p, 1, "a_uv");
   glLinkProgram(p);
   return p;
}

static void
quad(float x0, float y0, float x1, float y1, float z)
{
   const float v[] = {x0, y0, z, 0, 0, x1, y0, z, 1, 0, x0, y1, z, 0, 1,
                      x0, y1, z, 0, 1, x1, y0, z, 1, 0, x1, y1, z, 1, 1};

   glEnableVertexAttribArray(0);
   glEnableVertexAttribArray(1);
   glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 20, v);
   glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 20, v + 3);
   glDrawArrays(GL_TRIANGLES, 0, 6);
}

/* clear_early: B's depth is cleared while it has no colour attachment (a
 * render of its own, a fresh ZLS buffer); otherwise after the attachment, as
 * dEQP does.  test: the quadrant's depth test.  bg: A draws at z = 0. */
static void
one(GLenum fmt, const char *label, int clear_early, int bg, int test)
{
   GLuint tex, fba, fbb, rba, rbb;
   static unsigned char px[SZ * SZ * 4];
   int red = 0;
   GLenum s;

   glActiveTexture(GL_TEXTURE7);
   glGenTextures(1, &tex);
   glBindTexture(GL_TEXTURE_2D, tex);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, SZ, SZ, 0, GL_RGBA,
                GL_UNSIGNED_BYTE, NULL);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
   glGenRenderbuffers(1, &rba);
   glGenRenderbuffers(1, &rbb);
   glBindRenderbuffer(GL_RENDERBUFFER, rba);
   glRenderbufferStorage(GL_RENDERBUFFER, fmt, SZ, SZ);
   glBindRenderbuffer(GL_RENDERBUFFER, rbb);
   glRenderbufferStorage(GL_RENDERBUFFER, fmt, SZ, SZ);

   glGenFramebuffers(1, &fba);
   glBindFramebuffer(GL_FRAMEBUFFER, fba);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                          tex, 0);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                             GL_RENDERBUFFER, rba);
   s = glCheckFramebufferStatus(GL_FRAMEBUFFER);
   if (s != GL_FRAMEBUFFER_COMPLETE)
      printf("  %s: fbo A incomplete %#x\n", label, s);
   glViewport(0, 0, SZ, SZ);
   glUseProgram(prog);

   glGenFramebuffers(1, &fbb);
   glBindFramebuffer(GL_FRAMEBUFFER, fbb);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                             GL_RENDERBUFFER, rbb);
   if (clear_early) {
      glClearDepthf(1.0f);
      glClear(GL_DEPTH_BUFFER_BIT);
   }
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                          tex, 0);
   s = glCheckFramebufferStatus(GL_FRAMEBUFFER);
   if (s != GL_FRAMEBUFFER_COMPLETE)
      printf("  %s: fbo B incomplete %#x\n", label, s);
   if (!clear_early) {
      glClearDepthf(1.0f);
      glClear(GL_DEPTH_BUFFER_BIT);
   }

   /* fbo A: green everywhere, its depth at 0 if bg */
   glBindFramebuffer(GL_FRAMEBUFFER, fba);
   glClearColor(0, 1, 0, 1);
   glClearDepthf(1.0f);
   glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
   glUniform4f(g_col, 0, 1, 0, 1);
   if (bg) {
      glEnable(GL_DEPTH_TEST);
      glDepthFunc(GL_LESS);
      quad(-1, -1, 1, 1, 0.0f);
      glDisable(GL_DEPTH_TEST);
   }

   /* fbo B: red over the top-right quadrant at z = 0.5 */
   glBindFramebuffer(GL_FRAMEBUFFER, fbb);
   glUniform4f(g_col, 1, 0, 0, 1);
   if (test) {
      glEnable(GL_DEPTH_TEST);
      glDepthFunc(GL_LESS);
   }
   quad(0.5f, 0.5f, 1, 1, 0.5f);
   glDisable(GL_DEPTH_TEST);
   glFinish();

   glBindFramebuffer(GL_FRAMEBUFFER, fba);
   glReadPixels(0, 0, SZ, SZ, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (int i = 0; i < SZ * SZ; i++)
      red += px[4 * i] > 128 && px[4 * i + 1] < 128;
   printf("  %-10s %4d px red, want %d: %s\n", label, red, WANT,
          red == WANT ? "ok" : "FAIL");
   fails += red != WANT;
   glBindFramebuffer(GL_FRAMEBUFFER, 0);
   glDeleteRenderbuffers(1, &rba);
   glDeleteRenderbuffers(1, &rbb);
   glDeleteFramebuffers(1, &fba);
   glDeleteFramebuffers(1, &fbb);
   glDeleteTextures(1, &tex);
   s = glGetError();
   if (s != GL_NO_ERROR)
      printf("  %s: GL error %#x\n", label, s);
}

int
main(void)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint major, minor, n;

   if (!eglInitialize(d, &major, &minor)) {
      printf("no EGL\n");
      return 2;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                  EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE};
   EGLConfig c;

   if (!eglChooseConfig(d, ca, &c, 1, &n) || n < 1) {
      printf("no config\n");
      return 2;
   }
   EGLint pa[] = {EGL_WIDTH, 64, EGL_HEIGHT, 64, EGL_NONE};
   EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   EGLSurface sf = eglCreatePbufferSurface(d, c, pa);
   EGLContext x = eglCreateContext(d, c, EGL_NO_CONTEXT, xa);

   if (!eglMakeCurrent(d, sf, sf, x)) {
      printf("no context (%#x)\n", eglGetError());
      return 2;
   }
   printf("GL %s\n", glGetString(GL_RENDERER));
   prog = mk_prog();
   g_col = glGetUniformLocation(prog, "u_col");

   one(GL_DEPTH_COMPONENT16, "off16", 0, 1, 0);
   one(GL_DEPTH_COMPONENT16, "clear16", 0, 1, 1);
   one(GL_DEPTH_COMPONENT16, "before16", 1, 1, 1);
   one(GL_DEPTH_COMPONENT24_OES, "clear24", 0, 1, 1);
   one(GL_DEPTH_COMPONENT24_OES, "before24", 1, 1, 1);
   one(GL_DEPTH_COMPONENT16, "fresh16", 0, 0, 1);
   printf("result: %d failed\n", fails);
   glFinish();
   return fails != 0;
}
