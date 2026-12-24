/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * Clears of a whole render target that the driver holds for the target's
 * next render (lazy clears, sgx_draw.c), and every way the held clear must
 * still show.  Two 64x64 framebuffers A and B, each an RGBA8 texture, with a
 * 16-bit depth buffer Z that both use (each case says when); depth test
 * LESS; a quad at z is at depth (z + 1) / 2.
 *
 *   fold      A: clear red, B: clear and draw, A: green over the left half.
 *             A is green on the left, red on the right.
 *   sample    A: clear blue, B: a quad sampling A.  B is blue.
 *   shared    B+Z: a quad at depth 0.5 (writes Z), A+Z: clear color and
 *             depth to 1, B+Z: yellow at depth 0.75.  Z was cleared: B is
 *             yellow.
 *   midframe  as shared, with B still drawn into (its render recorded) when
 *             A+Z is cleared.
 *   read      A: clear cyan, glReadPixels.  Cyan.
 *   copy      A: clear magenta, glCopyTexImage2D from A into T, B: a quad
 *             sampling T.  Magenta.
 *   twice     A: clear red, then white, B: clear, A: read.  White.
 *   color    A+Z: a quad at depth 0.5, B: clear, A+Z: clear color only
 *             (gray), A+Z: red at depth 0.75 (fails: Z is 0.5), green at
 *             0.25 over the top half.  Top green, bottom gray.
 *   depth     A+Z: clear black and depth 0.5, B: clear, A+Z: red at 0.6
 *             (fails), blue at 0.4 over the left half.  Left blue, right
 *             black.
 *   gone      A2: clear, delete it, then the fold case again (no crash).
 *   gone z    B+Z: a quad at depth 0.25 (writes Z), A2+Z: clear color and
 *             depth to 1, delete A2, B+Z: yellow at depth 0.75.  Z was
 *             cleared: B is yellow.
 *   upload    A2: clear red, glTexSubImage2D green into its left half, B:
 *             a quad sampling A2.  Left green, right red.  Then all of A2
 *             green: all green.
 *
 * Before each clear of A that the driver may hold, a draw into B ends A's
 * render (away): a clear into a render being recorded is never held.
 *
 * Runs each case for at least 2.5 s (rounds), so SGX_DEBUG=stats reports
 * the clears held and what became of them.
 *
 *   sgx_lazyclear [-s seconds]   exit 0 when every probe has its color
 */
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define SZ 64

static GLuint plain, texd, u_col, u_z, t_z;
static GLuint fa, fb, ta, tb, z;
static int fails, probes;

static GLuint
mk_prog(const char *fs, GLuint *col, GLuint *zl)
{
   const char *vs = "attribute vec2 a_pos; uniform float u_z;\n"
                    "varying vec2 v_uv;\n"
                    "void main(){ v_uv = a_pos * 0.5 + 0.5;\n"
                    "  gl_Position = vec4(a_pos, u_z, 1.0); }\n";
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
   if (col)
      *col = glGetUniformLocation(p, "u_col");
   *zl = glGetUniformLocation(p, "u_z");
   return p;
}

/* a quad over [x0, x1] x [y0, y1] (NDC) at depth (z + 1) / 2, in color c
 * (0xRRGGBB), or sampling unit 0 when tex */
static void
quad(float x0, float y0, float x1, float y1, float zz, unsigned c, bool tex)
{
   const float v[] = {x0, y0, x1, y0, x0, y1, x1, y1};

   glUseProgram(tex ? texd : plain);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, v);
   glEnableVertexAttribArray(0);
   if (tex) {
      glUniform1f(t_z, zz);
   } else {
      glUniform4f(u_col, (c >> 16 & 0xff) / 255.0f, (c >> 8 & 0xff) / 255.0f,
                  (c & 0xff) / 255.0f, 1.0f);
      glUniform1f(u_z, zz);
   }
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static void
clear(unsigned c, float d, GLbitfield bits)
{
   glClearColor((c >> 16 & 0xff) / 255.0f, (c >> 8 & 0xff) / 255.0f,
                (c & 0xff) / 255.0f, 1.0f);
   glClearDepthf(d);
   glClear(bits);
}

static void
bind(GLuint f, bool with_z)
{
   glBindFramebuffer(GL_FRAMEBUFFER, f);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                             GL_RENDERBUFFER, with_z ? z : 0);
}

static void
probe(const char *c, int x, int y, unsigned want)
{
   unsigned char px[4];
   unsigned got;

   glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   got = px[0] << 16 | px[1] << 8 | px[2];
   probes++;
   /* RGBA8: a gray 0x808080 clear reads back within one step */
   for (int s = 0; s < 24; s += 8) {
      int d = (int)(got >> s & 0xff) - (int)(want >> s & 0xff);

      if (d < -1 || d > 1) {
         if (fails < 20)
            fprintf(stderr, "%s (%d,%d): %06x, want %06x\n", c, x, y, got,
                    want);
         fails++;
         return;
      }
   }
}

/* a draw into B: A's render, if one is being recorded, ends, so a clear
 * of A after this is one the driver may hold */
static void
away(void)
{
   bind(fb, false);
   quad(0.9f, 0.9f, 1, 1, 0, 0x101010, false);
}

static GLuint
mk_tex(void)
{
   GLuint t;

   glGenTextures(1, &t);
   glBindTexture(GL_TEXTURE_2D, t);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, SZ, SZ, 0, GL_RGBA,
                GL_UNSIGNED_BYTE, NULL);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   return t;
}

static GLuint
mk_fb(GLuint t)
{
   GLuint f;

   glGenFramebuffers(1, &f);
   glBindFramebuffer(GL_FRAMEBUFFER, f);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                          t, 0);
   return f;
}

static void
round_(void)
{
   const int L = SZ / 4, R = 3 * SZ / 4, B = SZ / 4, T = 3 * SZ / 4;
   GLuint t, a2, f2;

   /* fold */
   away();
   bind(fa, false);
   clear(0xff0000, 1, GL_COLOR_BUFFER_BIT);
   bind(fb, false);
   clear(0x000000, 1, GL_COLOR_BUFFER_BIT);
   quad(-1, -1, 1, 1, 0, 0x404040, false);
   bind(fa, false);
   quad(-1, -1, 0, 1, 0, 0x00ff00, false);
   probe("fold", L, B, 0x00ff00);
   probe("fold", R, T, 0xff0000);

   /* sample */
   away();
   bind(fa, false);
   clear(0x0000ff, 1, GL_COLOR_BUFFER_BIT);
   bind(fb, false);
   glBindTexture(GL_TEXTURE_2D, ta);
   quad(-1, -1, 1, 1, 0, 0, true);
   probe("sample", L, B, 0x0000ff);
   probe("sample", R, T, 0x0000ff);

   /* shared, then midframe (B's render still recorded at A's clear) */
   for (int mid = 0; mid < 2; mid++) {
      const char *n = mid ? "midframe" : "shared";

      bind(fb, true);
      clear(0x000000, 1, GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
      quad(-1, -1, 1, 1, 0.0f, 0x404040, false);
      if (!mid)
         probe(n, L, B, 0x404040); /* B's render ends here */
      bind(fa, true);
      clear(0x000000, 1, GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
      bind(fb, true);
      quad(-1, -1, 1, 1, 0.5f, 0xffff00, false);
      probe(n, L, B, 0xffff00);
      probe(n, R, T, 0xffff00);
   }

   /* read */
   away();
   bind(fa, false);
   clear(0x00ffff, 1, GL_COLOR_BUFFER_BIT);
   probe("read", L, T, 0x00ffff);

   /* copy */
   away();
   bind(fa, false);
   clear(0xff00ff, 1, GL_COLOR_BUFFER_BIT);
   t = mk_tex();
   glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 0, 0, SZ, SZ, 0);
   bind(fb, false);
   quad(-1, -1, 1, 1, 0, 0, true);
   probe("copy", L, B, 0xff00ff);
   probe("copy", R, T, 0xff00ff);
   glDeleteTextures(1, &t);

   /* twice */
   away();
   bind(fa, false);
   clear(0xff0000, 1, GL_COLOR_BUFFER_BIT);
   clear(0xffffff, 1, GL_COLOR_BUFFER_BIT);
   bind(fb, false);
   clear(0x000000, 1, GL_COLOR_BUFFER_BIT);
   bind(fa, false);
   probe("twice", R, B, 0xffffff);

   /* color: Z keeps what was drawn */
   bind(fa, true);
   clear(0x000000, 1, GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
   quad(-1, -1, 1, 1, 0.0f, 0x000000, false);
   away();
   bind(fa, true);
   clear(0x808080, 1, GL_COLOR_BUFFER_BIT);
   quad(-1, -1, 1, 1, 0.5f, 0xff0000, false);
   quad(-1, 0, 1, 1, -0.5f, 0x00ff00, false);
   probe("color", L, T, 0x00ff00);
   probe("color", R, B, 0x808080);

   /* depth: a held clear to 0.5 */
   away();
   bind(fa, true);
   clear(0x000000, 0.5f, GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
   away();
   bind(fa, true);
   quad(-1, -1, 1, 1, 0.2f, 0xff0000, false);
   quad(-1, -1, 0, 1, -0.2f, 0x0000ff, false);
   probe("depth", L, B, 0x0000ff);
   probe("depth", R, T, 0x000000);

   /* gone: a target with a held clear deleted */
   a2 = mk_tex();
   f2 = mk_fb(a2);
   clear(0x123456, 1, GL_COLOR_BUFFER_BIT);
   glDeleteFramebuffers(1, &f2);
   glDeleteTextures(1, &a2);
   away();
   bind(fa, false);
   clear(0xff0000, 1, GL_COLOR_BUFFER_BIT);
   away();
   bind(fa, false);
   quad(0, -1, 1, 1, 0, 0x00ff00, false);
   probe("gone", L, B, 0xff0000);
   probe("gone", R, B, 0x00ff00);

   /* gone z: a target whose held clear clears Z deleted, Z still cleared */
   bind(fb, true);
   clear(0x000000, 1, GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
   quad(-1, -1, 1, 1, -0.5f, 0x404040, false);
   probe("gone z", L, B, 0x404040); /* B's render ends here */
   a2 = mk_tex();
   f2 = mk_fb(a2);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                             GL_RENDERBUFFER, z);
   clear(0x123456, 1, GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
   glDeleteFramebuffers(1, &f2);
   glDeleteTextures(1, &a2);
   bind(fb, true);
   quad(-1, -1, 1, 1, 0.5f, 0xffff00, false);
   probe("gone z", L, B, 0xffff00);
   probe("gone z", R, T, 0xffff00);

   /* upload: a part, then all of a target with a held clear */
   for (int all = 0; all < 2; all++) {
      const char *n = all ? "upload all" : "upload";
      static unsigned char g[SZ * SZ * 4];

      for (int i = 0; i < SZ * SZ; i++) {
         g[4 * i] = g[4 * i + 2] = 0;
         g[4 * i + 1] = g[4 * i + 3] = 0xff;
      }
      a2 = mk_tex();
      f2 = mk_fb(a2);
      away();
      glBindFramebuffer(GL_FRAMEBUFFER, f2);
      clear(0xff0000, 1, GL_COLOR_BUFFER_BIT);
      glBindTexture(GL_TEXTURE_2D, a2);
      glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, all ? SZ : SZ / 2, SZ, GL_RGBA,
                      GL_UNSIGNED_BYTE, g);
      bind(fb, false);
      quad(-1, -1, 1, 1, 0, 0, true);
      probe(n, L, B, 0x00ff00);
      probe(n, R, T, all ? 0x00ff00 : 0xff0000);
      glDeleteFramebuffers(1, &f2);
      glDeleteTextures(1, &a2);
   }
}

int
main(int argc, char **argv)
{
   double secs = 2.5, t0;
   int o, rounds = 0;
   EGLDisplay dpy;
   EGLConfig cfg;
   EGLint n;
   EGLSurface surf;
   EGLContext ctx;
   struct timespec ts;
   static const EGLint cattr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                                  EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                                  EGL_NONE};
   static const EGLint sattr[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
   static const EGLint xattr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};

   while ((o = getopt(argc, argv, "s:")) != -1)
      if (o == 's')
         secs = atof(optarg);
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
   plain = mk_prog("precision mediump float; uniform vec4 u_col;\n"
                   "void main(){ gl_FragColor = u_col; }\n",
                   &u_col, &u_z);
   texd = mk_prog("precision mediump float; uniform sampler2D u_tex;\n"
                  "varying vec2 v_uv;\n"
                  "void main(){ gl_FragColor = texture2D(u_tex, v_uv); }\n",
                  NULL, &t_z);
   ta = mk_tex();
   tb = mk_tex();
   fa = mk_fb(ta);
   fb = mk_fb(tb);
   glGenRenderbuffers(1, &z);
   glBindRenderbuffer(GL_RENDERBUFFER, z);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, SZ, SZ);
   bind(fa, true);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      fprintf(stderr, "framebuffer incomplete\n");
      return 2;
   }
   glViewport(0, 0, SZ, SZ);
   glEnable(GL_DEPTH_TEST);
   glDepthFunc(GL_LESS);
   clock_gettime(CLOCK_MONOTONIC, &ts);
   t0 = ts.tv_sec + ts.tv_nsec * 1e-9;
   do {
      round_();
      rounds++;
      clock_gettime(CLOCK_MONOTONIC, &ts);
   } while (ts.tv_sec + ts.tv_nsec * 1e-9 - t0 < secs);
   printf("sgx_lazyclear: %d rounds, %d of %d probes wrong, GL error %#x: %s\n",
          rounds, fails, probes, glGetError(),
          fails ? "FAIL" : "PASS");
   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglDestroyContext(dpy, ctx);
   eglTerminate(dpy);
   return fails ? 1 : 0;
}
