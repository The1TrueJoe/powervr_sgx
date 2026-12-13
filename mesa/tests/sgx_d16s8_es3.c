/*
 * Copyright © 2026 servidorjarvis1-svg
 * SPDX-License-Identifier: MIT
 */

/*
 * The ES3 half of the depth16 + stencil8 regression.
 *
 * sgx_d16s8.c asks for an ES2 context, where Mesa's fbobject.c check for two
 * separate depth/stencil renderbuffers is relaxed by screen->caps.
 * depth_stencil_combine (mesa/patches/0010).  dev made ES3 the default
 * (commit ac28cf9d), and ES3 has an additional completeness rule - "depth and
 * stencil attachments, if present, are the same image" - which is not gated
 * on that cap and rejected the pair before st could combine it.  The 91
 * dEQP-GLES2.functional.fbo.render.*depth_component16_stencil_index8 cases
 * then came back NotSupported with GL_FRAMEBUFFER_UNSUPPORTED.
 *
 * This test asks for ES3 explicitly, checks the framebuffer is complete and
 * that the cleared stencil gates a draw through the combined resource: a
 * matching value draws red and a non-matching value must leave the red alone.
 * It fails on b2e7c68c and passes with mesa/patches/0014.
 *
 *   sgx_d16s8_es3   exit 0 when the ES3 context exists, the separate pair is
 *                   complete and the stencil reaches the ISP; 1 on a
 *                   regression, 2 when this stack has no ES3 at all
 *
 * zig cc -target x86-linux-gnu.2.36 -isystem <root>/usr/include \
 *   -o sgx_d16s8_es3 sgx_d16s8_es3.c \
 *   <root>/usr/lib/i386-linux-gnu/libEGL.so.1 \
 *   <root>/usr/lib/i386-linux-gnu/libGLESv2.so.2
 */
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <stdio.h>
#include <string.h>

#define SZ 64
#define RED 0xff0000u

static const char *vs = "#version 300 es\n"
                        "in vec4 a; void main(){ gl_Position = a; }";
static const char *fs = "#version 300 es\n"
                        "precision mediump float; uniform vec4 u; out vec4 frag;"
                        " void main(){ frag = u; }";

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = glCreateShader(type);

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   return s;
}

static unsigned
rgb_at(GLint x, GLint y)
{
   unsigned char px[4] = {0};

   glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   return px[0] << 16 | px[1] << 8 | px[2];
}

int
main(void)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint major, minor, n;
   EGLConfig c;
   EGLSurface sf;
   EGLContext x;
   GLuint fbo, cb, db, sb, prog;
   GLint st, loc_a, loc_u;
   float pos[16] = {-1, -1, 0, 1, 0, -1, 0, 1,
                    -1, 1, 0, 1,  0, 1, 0, 1};
   const char *ver;
   int fails = 0;

   if (!eglInitialize(d, &major, &minor)) {
      printf("no EGL\n");
      return 2;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   {
      EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                     EGL_SURFACE_TYPE,    EGL_PBUFFER_BIT,
                     EGL_NONE};
      if (!eglChooseConfig(d, ca, &c, 1, &n) || n < 1) {
         printf("no ES3 config\n");
         return 2;
      }
   }
   {
      EGLint pa[] = {EGL_WIDTH, SZ, EGL_HEIGHT, SZ, EGL_NONE};
      EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
      sf = eglCreatePbufferSurface(d, c, pa);
      x = eglCreateContext(d, c, EGL_NO_CONTEXT, xa);
   }
   if (!eglMakeCurrent(d, sf, sf, x)) {
      printf("no ES3 context (%#x)\n", eglGetError());
      return 2;
   }
   ver = (const char *) glGetString(GL_VERSION);
   printf("GL_VERSION: %s\n", ver ? ver : "(null)");
   printf("GL_RENDERER: %s\n", (const char *) glGetString(GL_RENDERER));
   if (!ver || strncmp(ver, "OpenGL ES 3", 11)) {
      printf("sgx_d16s8_es3: no ES3 context, not a regression\n");
      return 2;
   }
   glViewport(0, 0, SZ, SZ);
   prog = glCreateProgram();
   glAttachShader(prog, shader(GL_VERTEX_SHADER, vs));
   glAttachShader(prog, shader(GL_FRAGMENT_SHADER, fs));
   glBindAttribLocation(prog, 0, "a");
   glLinkProgram(prog);
   loc_a = glGetAttribLocation(prog, "a");
   loc_u = glGetUniformLocation(prog, "u");

   glGenFramebuffers(1, &fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glGenRenderbuffers(1, &cb);
   glBindRenderbuffer(GL_RENDERBUFFER, cb);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, SZ, SZ);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                             GL_RENDERBUFFER, cb);
   glGenRenderbuffers(1, &db);
   glBindRenderbuffer(GL_RENDERBUFFER, db);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, SZ, SZ);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                             GL_RENDERBUFFER, db);
   glGenRenderbuffers(1, &sb);
   glBindRenderbuffer(GL_RENDERBUFFER, sb);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_STENCIL_INDEX8, SZ, SZ);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT,
                             GL_RENDERBUFFER, sb);
   st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
   printf("  ES3 depth16 + stencil8 FBO: %#x (complete %#x)\n", st,
          GL_FRAMEBUFFER_COMPLETE);
   if (st != GL_FRAMEBUFFER_COMPLETE) {
      printf("  %-46s MISMATCH\n", "ES3 framebuffer complete");
      printf("sgx_d16s8_es3: %d failed\n", ++fails);
      return 1;
   }
   printf("  %-46s ok\n", "ES3 framebuffer complete");

   glClearColor(0, 0, 0, 1);
   glClearStencil(0x3c);
   glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
   glEnable(GL_STENCIL_TEST);
   glStencilFunc(GL_EQUAL, 0x3c, 0xff);
   glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
   glUseProgram(prog);
   glUniform4f(loc_u, 1, 0, 0, 1);
   glVertexAttribPointer(loc_a, 4, GL_FLOAT, GL_FALSE, 0, pos);
   glEnableVertexAttribArray(loc_a);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   /* A non-matching value must NOT draw: without this the assertion above
    * would pass even if the stencil were silently absent. */
   glStencilFunc(GL_EQUAL, 0x00, 0xff);
   glUniform4f(loc_u, 0, 1, 0, 1);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   glDisable(GL_STENCIL_TEST);
   {
      unsigned left = rgb_at(SZ / 4, SZ / 2);
      unsigned right = rgb_at(3 * SZ / 4, SZ / 2);

      printf("  %-46s %s (got %06x, want %06x)\n",
             "cleared stencil 0x3c passes (left)",
             left == RED ? "ok" : "MISMATCH", left, RED);
      printf("  %-46s %s (got %06x, want 000000)\n",
             "... and only there", right == 0 ? "ok" : "MISMATCH", right);
      printf("  %-46s %s (got %06x, want %06x)\n",
             "non-matching stencil blocks the draw",
             left == RED ? "ok" : "MISMATCH", left, RED);
      if (left != RED)
         fails++;
      if (right != 0)
         fails++;
   }
   printf("sgx_d16s8_es3: %d failed\n", fails);
   return fails ? 1 : 0;
}
