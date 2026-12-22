/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * A framebuffer's depth buffer unbound and bound again between draws into the
 * same colour buffer, which the driver records as one render (begin_frame's
 * keep_zs), and another depth buffer bound in its place, which must still end
 * the render.  64x64, depth test LESS throughout; z is NDC, depth = (z + 1) / 2.
 *
 *   same     with Z: clear (depth 1), red quad at depth 0.5.  Z unbound:
 *            green over the bottom-left at depth 0.95 (no depth buffer, so
 *            drawn, and no depth written).  Z bound again: blue at depth 0.7
 *            over all (behind the red: dropped everywhere, the bottom-left
 *            too, where a depth write of the green would let it through),
 *            then white over the top half at depth 0.3.
 *            Wants top white, bottom-left green, bottom-right red.
 *   other    with Z: clear, red at depth 0.5.  Z unbound: red again over
 *            all.  Then Z2 (cleared to 1 in a render of its own) bound:
 *            yellow over the bottom-right at depth 0.7, which passes against
 *            Z2's 1 and fails against Z's 0.5 (a frame kept with Z).
 *            Wants bottom-right yellow, the rest red.
 *
 * Each case runs -n times (default 20).  With SGX_DEBUG=stats, the last
 * stats report (at exit) counts the unbinds kept in a frame: 2 a round (one
 * in each case) with keep_zs, 0 with SGX_DEBUG=nozskeep.
 *
 *   sgx_zskeep [-n rounds]   exit 0 when every probe has its colour
 */
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SZ 64

static GLuint prog, u_col, u_z;
static int fails;

static GLuint
mk_prog(void)
{
   const char *vs = "attribute vec2 a_pos; uniform float u_z;\n"
                    "void main(){ gl_Position = vec4(a_pos, u_z, 1.0); }\n";
   const char *fs = "precision mediump float; uniform vec4 u_col;\n"
                    "void main(){ gl_FragColor = u_col; }\n";
   GLuint p = glCreateProgram();

   for (int i = 0; i < 2; i++) {
      GLuint s = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
      GLint ok;

      glShaderSource(s, 1, i ? &fs : &vs, NULL);
      glCompileShader(s);
      glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
      if (!ok) {
         fprintf(stderr, "shader %d did not compile\n", i);
         exit(2);
      }
      glAttachShader(p, s);
   }
   glBindAttribLocation(p, 0, "a_pos");
   glLinkProgram(p);
   glUseProgram(p);
   u_col = glGetUniformLocation(p, "u_col");
   u_z = glGetUniformLocation(p, "u_z");
   return p;
}

/* a quad over [x0, x1] x [y0, y1] (NDC) at depth (z + 1) / 2 */
static void
quad(float x0, float y0, float x1, float y1, float z, float r, float g,
     float b)
{
   const float v[] = {x0, y0, x1, y0, x0, y1, x1, y1};

   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, v);
   glEnableVertexAttribArray(0);
   glUniform4f(u_col, r, g, b, 1.0f);
   glUniform1f(u_z, z);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static void
probe(const char *c, int round, int x, int y, unsigned want)
{
   unsigned char px[4];
   unsigned got;

   glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   got = px[0] << 16 | px[1] << 8 | px[2];
   if (got != want) {
      if (fails < 20)
         fprintf(stderr, "%s round %d (%d,%d): %06x, want %06x\n", c, round,
                 x, y, got, want);
      fails++;
   }
}

int
main(int argc, char **argv)
{
   int rounds = 20, o;
   EGLDisplay dpy;
   EGLConfig cfg;
   EGLint n;
   EGLSurface surf;
   EGLContext ctx;
   GLuint fb, col, z, z2, fb2;
   static const EGLint cattr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                                  EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                                  EGL_NONE};
   static const EGLint sattr[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
   static const EGLint xattr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};

   while ((o = getopt(argc, argv, "n:")) != -1)
      if (o == 'n')
         rounds = atoi(optarg);
   dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   if (!eglInitialize(dpy, NULL, NULL) ||
       !eglChooseConfig(dpy, cattr, &cfg, 1, &n) || !n) {
      fprintf(stderr, "no EGL\n");
      return 2;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   surf = eglCreatePbufferSurface(dpy, cfg, sattr);
   ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xattr);
   if (!eglMakeCurrent(dpy, surf, surf, ctx)) {
      fprintf(stderr, "no context\n");
      return 2;
   }
   prog = mk_prog();

   glGenFramebuffers(1, &fb);
   glGenFramebuffers(1, &fb2);
   glGenRenderbuffers(1, &col);
   glGenRenderbuffers(1, &z);
   glGenRenderbuffers(1, &z2);
   glBindRenderbuffer(GL_RENDERBUFFER, col);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA4, SZ, SZ);
   glBindRenderbuffer(GL_RENDERBUFFER, z);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, SZ, SZ);
   glBindRenderbuffer(GL_RENDERBUFFER, z2);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, SZ, SZ);
   glBindFramebuffer(GL_FRAMEBUFFER, fb);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                             GL_RENDERBUFFER, col);
   glViewport(0, 0, SZ, SZ);
   glEnable(GL_DEPTH_TEST);
   glDepthFunc(GL_LESS);

   for (int r = 0; r < rounds; r++) {
      /* same */
      glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                GL_RENDERBUFFER, z);
      glClearColor(0, 0, 0, 1);
      glClearDepthf(1.0f);
      glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
      quad(-1, -1, 1, 1, 0.0f, 1, 0, 0);
      glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                GL_RENDERBUFFER, 0);
      quad(-1, -1, 0, 0, 0.9f, 0, 1, 0);
      glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                GL_RENDERBUFFER, z);
      quad(-1, -1, 1, 1, 0.4f, 0, 0, 1);
      quad(-1, 0, 1, 1, -0.4f, 1, 1, 1);
      if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
         fprintf(stderr, "framebuffer incomplete\n");
         return 2;
      }
      probe("same", r, SZ / 4, 3 * SZ / 4, 0xffffff);
      probe("same", r, 3 * SZ / 4, 3 * SZ / 4, 0xffffff);
      probe("same", r, SZ / 4, SZ / 4, 0x00ff00);
      probe("same", r, 3 * SZ / 4, SZ / 4, 0xff0000);

      /* other: Z2 cleared to 1 in a render of its own first */
      glBindFramebuffer(GL_FRAMEBUFFER, fb2);
      glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                GL_RENDERBUFFER, z2);
      glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                GL_RENDERBUFFER, col);
      glClear(GL_DEPTH_BUFFER_BIT);
      glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                GL_RENDERBUFFER, 0);
      glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                GL_RENDERBUFFER, 0);
      glBindFramebuffer(GL_FRAMEBUFFER, fb);
      glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                GL_RENDERBUFFER, z);
      glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
      quad(-1, -1, 1, 1, 0.0f, 1, 0, 0);
      glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                GL_RENDERBUFFER, 0);
      quad(-1, -1, 1, 1, 0.0f, 1, 0, 0); /* red again, with none bound */
      glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                GL_RENDERBUFFER, z2);
      quad(0, -1, 1, 0, 0.4f, 1, 1, 0);
      probe("other", r, SZ / 4, 3 * SZ / 4, 0xff0000);
      probe("other", r, 3 * SZ / 4, 3 * SZ / 4, 0xff0000);
      probe("other", r, SZ / 4, SZ / 4, 0xff0000);
      probe("other", r, 3 * SZ / 4, SZ / 4, 0xffff00);
   }
   printf("sgx_zskeep: %d rounds, %d probes wrong: %s\n", rounds, fails,
          fails ? "FAIL" : "PASS");
   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglDestroyContext(dpy, ctx);
   eglTerminate(dpy);
   return fails ? 1 : 0;
}
