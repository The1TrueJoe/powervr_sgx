/*
 * Copyright © 2026 servidorjarvis1-svg
 * SPDX-License-Identifier: MIT
 */

/*
 * A depth renderbuffer (GL_DEPTH_COMPONENT16) and a stencil renderbuffer
 * (GL_STENCIL_INDEX8) attached to one FBO are two separate buffers, and a
 * pipe_framebuffer_state carries one zsbuf: the SGX keeps depth and stencil
 * per tile and has no second surface to give it, so the framebuffer came out
 * GL_FRAMEBUFFER_UNSUPPORTED (91
 * dEQP-GLES2.functional.fbo.render.*depth_component16_stencil_index8 cases).
 * st combines the pair into one Z24_UNORM_S8_UINT resource
 * (mesa/patches/0010, the driver's caps.depth_stencil_combine), copying each
 * channel in when the framebuffer is bound and back out before the
 * attachments are read.
 *
 * What is asserted is what the hardware does with the buffers, the way dEQP
 * checks it: the framebuffer is complete, the cleared stencil reaches the
 * ISP and gates a draw, a stencil a draw writes is what the next test
 * compares against (with a glReadPixels in between, which resolves the pair),
 * and drawing still works afterwards.
 *
 * Two things are printed rather than asserted, because they behave the same
 * without this change (checked here against a single GL_DEPTH24_STENCIL8_OES
 * renderbuffer on the library before it): glReadPixels of a zs attachment is
 * GL_INVALID_ENUM in this ES2 context (no OES_depth_texture), and a draw with
 * GL_DEPTH_TEST against the cleared depth of an FBO renders nothing.
 *
 *   sgx_d16s8   exit 0 when the framebuffer is complete, the stencil clear
 *               and the stencil a draw writes reach the ISP, and drawing
 *               survives the readbacks in between
 *
 * zig cc -target x86-linux-gnu.2.36 -isystem <root>/usr/include \
 *   -o sgx_d16s8 sgx_d16s8.c \
 *   <root>/usr/lib/i386-linux-gnu/libEGL.so.1 \
 *   <root>/usr/lib/i386-linux-gnu/libGLESv2.so.2
 */
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <stdio.h>

#define SZ 256

/* desktop GL's name for the one-channel stencil read, for the print below */
#ifndef GL_STENCIL_INDEX
#define GL_STENCIL_INDEX 0x1901
#endif

static const char *vs = "attribute vec4 a; void main(){ gl_Position = a; }";
static const char *fs = "uniform mediump vec4 u; void main()"
                        "{ gl_FragColor = u; }";

#define RED   0xff0000u
#define GREEN 0x00ff00u
#define BLUE  0x0000ffu

static GLuint prog;
static GLint loc_u, loc_a;
static int fails;

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = glCreateShader(type);

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   return s;
}

/* the colour at (x, y), 0x00rrggbb */
static unsigned
rgb_at(GLint x, GLint y)
{
   unsigned char px[4] = {0};

   glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   return px[0] << 16 | px[1] << 8 | px[2];
}

static void
check_rgb(const char *what, GLint x, GLint y, unsigned want)
{
   unsigned got = rgb_at(x, y);

   printf("  %-46s %s (got %06x, want %06x)\n", what,
          got == want ? "ok" : "MISMATCH", got, want);
   if (got != want)
      fails++;
}

/* a quad over the left half (x < 0) or the whole framebuffer, at depth z */
static void
quad(int half, float depth, unsigned rgb)
{
   float pos[16] = {-1, -1, depth, 1, 1, -1, depth, 1,
                    -1, 1, depth, 1,  1, 1, depth, 1};

   if (half) {
      pos[4] = 0;
      pos[12] = 0;
   }
   glUseProgram(prog);
   glUniform4f(loc_u, ((rgb >> 16) & 0xff) / 255.0f,
               ((rgb >> 8) & 0xff) / 255.0f, (rgb & 0xff) / 255.0f, 1);
   glVertexAttribPointer(loc_a, 4, GL_FLOAT, GL_FALSE, 0, pos);
   glEnableVertexAttribArray(loc_a);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

int
main(void)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint major, minor, n;
   GLuint fbo, cb, db, sb;
   GLint st;
   float depth = -1;
   unsigned char stencil = 0xee;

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
   glViewport(0, 0, SZ, SZ);
   prog = glCreateProgram();
   glAttachShader(prog, shader(GL_VERTEX_SHADER, vs));
   glAttachShader(prog, shader(GL_FRAGMENT_SHADER, fs));
   glBindAttribLocation(prog, 0, "a");
   glLinkProgram(prog);
   loc_a = glGetAttribLocation(prog, "a");
   loc_u = glGetUniformLocation(prog, "u");

   /* the two renderbuffers, separate */
   glGenFramebuffers(1, &fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glGenRenderbuffers(1, &cb);
   glBindRenderbuffer(GL_RENDERBUFFER, cb);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8_OES, SZ, SZ);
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
   printf("  depth16 + stencil8 FBO: %#x (complete %#x)\n", st,
          GL_FRAMEBUFFER_COMPLETE);
   printf("  %-46s %s\n", "framebuffer complete",
          st == GL_FRAMEBUFFER_COMPLETE ? "ok" : "MISMATCH");
   if (st != GL_FRAMEBUFFER_COMPLETE) {
      fails++;
      printf("sgx_d16s8: %d failed\n", fails);
      return 1;
   }

   /* A: the cleared stencil reaches the ISP (EQUAL 0x3c lets a draw through) */
   glClearColor(0, 0, 0, 1);
   glClearDepthf(0.75f);
   glClearStencil(0x3c);
   glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
   glEnable(GL_STENCIL_TEST);
   glStencilFunc(GL_EQUAL, 0x3c, 0xff);
   glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
   quad(1, 0.0f, RED);
   glDisable(GL_STENCIL_TEST);
   check_rgb("cleared stencil 0x3c passes (left)", SZ / 4, SZ / 2, RED);
   check_rgb("... and only there", 3 * SZ / 4, SZ / 2, 0);

   /* B: the stencil a draw writes is what the next test compares against,
    * with a glReadPixels in between (which resolves the pair) */
   glClearColor(0, 0, 0, 1);
   glClear(GL_COLOR_BUFFER_BIT);
   glClearStencil(0);
   glClear(GL_STENCIL_BUFFER_BIT);
   glEnable(GL_STENCIL_TEST);
   glStencilFunc(GL_ALWAYS, 0x5a, 0xff);
   glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
   glStencilMask(0xff);
   glColorMask(0, 0, 0, 0);
   quad(0, 0.1f, 0);
   glColorMask(1, 1, 1, 1);
   check_rgb("nothing drawn while colour was masked", SZ / 2, SZ / 2, 0);
   glStencilFunc(GL_EQUAL, 0x5a, 0xff);
   glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
   quad(1, 0.05f, RED);               /* left half, stencil 0x5a: passes */
   glStencilFunc(GL_EQUAL, 0x3c, 0xff);
   quad(0, 0.05f, BLUE);              /* whole, stencil is 0x5a: rejected */
   glDisable(GL_STENCIL_TEST);
   check_rgb("stencil 0x5a written by a draw passes EQUAL", SZ / 4, SZ / 2,
             RED);
   check_rgb("stencil 0x3c there fails EQUAL", 3 * SZ / 4, SZ / 2, 0);

   /* C: drawing still lands after the resolve */
   glClearColor(0, 0, 0, 1);
   glClear(GL_COLOR_BUFFER_BIT);
   quad(0, 0.0f, GREEN);
   check_rgb("a draw after the readbacks lands", SZ / 2, SZ / 2, GREEN);

   /* informational: both of these behave the same with a single Z24S8
    * attachment on the library before this change */
   glGetError();
   glReadPixels(SZ / 2, SZ / 2, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &depth);
   glReadPixels(SZ / 2, SZ / 2, 1, 1, GL_STENCIL_INDEX, GL_UNSIGNED_BYTE,
                &stencil);
   printf("  (glReadPixels of the attachments: depth %.3f, stencil %#x, "
          "err %#x)\n", depth, stencil, glGetError());

   glClearColor(0, 0, 0, 1);
   glClearDepthf(0.75f);
   glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
   glEnable(GL_DEPTH_TEST);
   glDepthFunc(GL_LESS);
   quad(0, 0.5f, BLUE);
   glDisable(GL_DEPTH_TEST);
   printf("  (GL_DEPTH_TEST against a cleared 0.75, draw 0.5: %06x)\n",
          rgb_at(SZ / 2, SZ / 2));

   printf("sgx_d16s8: %d failed\n", fails);
   return fails ? 1 : 0;
}
