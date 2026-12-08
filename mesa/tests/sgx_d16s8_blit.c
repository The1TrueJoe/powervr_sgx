/*
 * Copyright © 2026 servidorjarvis1-svg
 * SPDX-License-Identifier: MIT
 */

/*
 * A depth renderbuffer and a stencil renderbuffer of one FBO are combined
 * into one Z24_UNORM_S8_UINT resource in st (mesa/patches/0010): the pair is
 * copied in when the framebuffer is bound and back out before anything reads
 * the attachments, and draws and clears go to the combined resource.
 *
 * A glBlitFramebuffer that writes the depth or the stencil attachment
 * directly, behind the combined resource's back, must mark the combined copy
 * stale so it is copied in again before the next draw: otherwise the draw
 * tests the depth or stencil from before the copy, which is what the combined
 * resource still holds from the bind.
 *
 * A desktop GL context, not ES: ES 3.0's framebuffer completeness rule
 * ("depth and stencil attachments, if present, are the same image") makes the
 * pair incomplete there, so this code is reachable from GL 2.1/3.0 (glamor's
 * GLX, for one) and not from an ES 3.0 context.  The context is created
 * through EGL with EGL_OPENGL_API (the tablet has no libGL); the entry points
 * are the ones libGLESv2 exports, which dispatch through whatever context is
 * current, so they are declared here with their core names.
 *
 * Each case renders a known depth or stencil into a source, blits it into the
 * attachment of the pair, and then draws with the depth or stencil test: the
 * draw must be rejected or accepted by the value that was just copied.  The
 * control next to each case draws against a value the combined resource
 * already has and must go the other way, so a case that passes does not pass
 * because the test harness never draws.
 *
 *   sgx_d16s8_blit   exit 0 when every case sees the copied depth/stencil
 *
 * zig cc -target x86-linux-gnu.2.36 -O2 -isystem <root>/usr/include \
 *   -o sgx_d16s8_blit sgx_d16s8_blit.c \
 *   <root>/usr/lib/i386-linux-gnu/libEGL.so.1 \
 *   <root>/usr/lib/i386-linux-gnu/libGLESv2.so.2
 */
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <stdio.h>

/* core names: libGLESv2 exports them, the ES 2.0 headers only the EXT ones */
GL_APICALL void GL_APIENTRY glGenFramebuffers(GLsizei n, GLuint *ids);
GL_APICALL void GL_APIENTRY glBindFramebuffer(GLenum target, GLuint fb);
GL_APICALL void GL_APIENTRY glFramebufferRenderbuffer(GLenum target,
                                                      GLenum attachment,
                                                      GLenum rbtarget,
                                                      GLuint rb);
GL_APICALL GLenum GL_APIENTRY glCheckFramebufferStatus(GLenum target);
GL_APICALL void GL_APIENTRY glGenRenderbuffers(GLsizei n, GLuint *ids);
GL_APICALL void GL_APIENTRY glBindRenderbuffer(GLenum target, GLuint rb);
GL_APICALL void GL_APIENTRY glRenderbufferStorage(GLenum target, GLenum fmt,
                                                  GLsizei w, GLsizei h);
GL_APICALL void GL_APIENTRY glBlitFramebuffer(GLint srcX0, GLint srcY0,
                                              GLint srcX1, GLint srcY1,
                                              GLint dstX0, GLint dstY0,
                                              GLint dstX1, GLint dstY1,
                                              GLbitfield mask, GLenum filter);

#ifndef GL_RGBA8
#define GL_RGBA8 0x8058
#endif
#ifndef GL_READ_FRAMEBUFFER
#define GL_READ_FRAMEBUFFER 0x8CA8
#endif
#ifndef GL_DRAW_FRAMEBUFFER
#define GL_DRAW_FRAMEBUFFER 0x8CA9
#endif

#define SZ 64

#define RED   0xff0000u
#define GREEN 0x00ff00u
#define BLUE  0x0000ffu

static const char *vs =
   "#version 120\n"
   "attribute vec4 a;\n"
   "void main() { gl_Position = a; }\n";
static const char *fs =
   "#version 120\n"
   "uniform vec4 u;\n"
   "void main() { gl_FragColor = u; }\n";

static GLuint prog;
static GLint loc_u, loc_a;
static int fails;

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = glCreateShader(type);
   GLint ok;

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      char log[512];

      glGetShaderInfoLog(s, sizeof(log), NULL, log);
      printf("shader: %s\n", log);
   }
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

   printf("  %-52s %s (got %06x, want %06x)\n", what,
          got == want ? "ok" : "MISMATCH", got, want);
   if (got != want)
      fails++;
}

/*
 * A quad over the left half (x < 0) or the whole framebuffer.  z is clip
 * space: the window depth is (z + 1) / 2 with the default depth range, so
 * z = 0 draws at 0.5.
 */
static void
quad(int half, float z, unsigned rgb)
{
   float pos[16] = {-1, -1, z, 1, 1, -1, z, 1,
                    -1, 1, z, 1,  1, 1, z, 1};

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

static GLuint
make_rb(GLenum fmt)
{
   GLuint rb;

   glGenRenderbuffers(1, &rb);
   glBindRenderbuffer(GL_RENDERBUFFER, rb);
   glRenderbufferStorage(GL_RENDERBUFFER, fmt, SZ, SZ);
   return rb;
}

static GLuint
make_fbo(GLuint cb, GLuint db, GLuint sb)
{
   GLuint f;

   glGenFramebuffers(1, &f);
   glBindFramebuffer(GL_FRAMEBUFFER, f);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                             GL_RENDERBUFFER, cb);
   if (db)
      glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                GL_RENDERBUFFER, db);
   if (sb)
      glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT,
                                GL_RENDERBUFFER, sb);
   return f;
}

/* colour only: the depth and stencil of the pair must survive it */
static void
clear_color(void)
{
   glDepthMask(GL_FALSE);
   glClearColor(0, 0, 0, 1);
   glClear(GL_COLOR_BUFFER_BIT);
   glDepthMask(GL_TRUE);
}

int
main(void)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint major, minor, n;
   EGLConfig c;
   GLuint dst, srcd, srcs;
   GLuint cb, db, sb, cbd, dbd, cbs, sbs;
   const char *renderer, *version;

   if (!eglInitialize(d, &major, &minor)) {
      printf("no EGL\n");
      return 2;
   }
   EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
                  EGL_SURFACE_TYPE,    EGL_PBUFFER_BIT,
                  EGL_NONE};

   if (!eglChooseConfig(d, ca, &c, 1, &n) || n < 1) {
      printf("no desktop GL config\n");
      return 2;
   }
   /* a desktop GL 2.1 context: ES 3.0 would refuse the pair */
   eglBindAPI(EGL_OPENGL_API);
   EGLint pa[] = {EGL_WIDTH, SZ, EGL_HEIGHT, SZ, EGL_NONE};
   EGLint xa[] = {EGL_CONTEXT_MAJOR_VERSION, 2,
                  EGL_CONTEXT_MINOR_VERSION, 1, EGL_NONE};
   EGLSurface sf = eglCreatePbufferSurface(d, c, pa);
   EGLContext x = eglCreateContext(d, c, EGL_NO_CONTEXT, xa);

   if (!eglMakeCurrent(d, sf, sf, x)) {
      printf("no context (%#x)\n", eglGetError());
      return 2;
   }
   renderer = (const char *)glGetString(GL_RENDERER);
   version = (const char *)glGetString(GL_VERSION);
   printf("renderer: %s\nversion: %s\n", renderer ? renderer : "?",
          version ? version : "?");

   glViewport(0, 0, SZ, SZ);
   prog = glCreateProgram();
   glAttachShader(prog, shader(GL_VERTEX_SHADER, vs));
   glAttachShader(prog, shader(GL_FRAGMENT_SHADER, fs));
   glBindAttribLocation(prog, 0, "a");
   glLinkProgram(prog);
   loc_a = glGetAttribLocation(prog, "a");
   loc_u = glGetUniformLocation(prog, "u");

   cb = make_rb(GL_RGBA8);
   db = make_rb(GL_DEPTH_COMPONENT16);
   sb = make_rb(GL_STENCIL_INDEX8);
   dst = make_fbo(cb, db, sb);
   printf("  depth16 + stencil8 FBO: %#x (complete %#x)\n",
          glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      printf("sgx_d16s8_blit: framebuffer incomplete\n");
      return 1;
   }

   /* the sources: one depth-only, one stencil-only */
   cbd = make_rb(GL_RGBA8);
   dbd = make_rb(GL_DEPTH_COMPONENT16);
   srcd = make_fbo(cbd, dbd, 0);
   cbs = make_rb(GL_RGBA8);
   sbs = make_rb(GL_STENCIL_INDEX8);
   srcs = make_fbo(cbs, 0, sbs);

   glDisable(GL_SCISSOR_TEST);
   glDisable(GL_STENCIL_TEST);
   glDisable(GL_DEPTH_TEST);

   /*
    * The sources are filled before the pair is bound: binding one of them as
    * the draw framebuffer would unbind (and resolve) the pair, and the point
    * of the test is a write into an attachment while the pair stays bound.
    */
   glBindFramebuffer(GL_FRAMEBUFFER, srcd);
   glClearDepthf(0.25f);
   glClear(GL_DEPTH_BUFFER_BIT);
   glBindFramebuffer(GL_FRAMEBUFFER, srcs);
   glClearStencil(0x3c);
   glClear(GL_STENCIL_BUFFER_BIT);

   /*
    * control: with no depth of its own the pair's combined resource holds
    * 1.0, so a draw at window depth 0.5 passes.  Everything below assumes
    * this draw works.
    */
   glBindFramebuffer(GL_FRAMEBUFFER, dst);
   glClearColor(0, 0, 0, 1);
   glClearDepthf(1.0f);
   glClearStencil(0);
   glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
   glEnable(GL_DEPTH_TEST);
   glDepthFunc(GL_LESS);
   quad(0, 0.0f, RED);
   glDisable(GL_DEPTH_TEST);
   check_rgb("control: a draw at 0.5 passes against depth 1.0",
             SZ / 2, SZ / 2, RED);

   /*
    * 1. glBlitFramebuffer into the depth attachment, with the pair still the
    *    draw framebuffer: 0.25 there must reject a draw at 0.5
    */
   glClearDepthf(1.0f);
   glClear(GL_DEPTH_BUFFER_BIT);
   glBindFramebuffer(GL_READ_FRAMEBUFFER, srcd);
   glBlitFramebuffer(0, 0, SZ, SZ, 0, 0, SZ, SZ, GL_DEPTH_BUFFER_BIT,
                     GL_NEAREST);
   glBindFramebuffer(GL_READ_FRAMEBUFFER, dst);
   clear_color();
   glEnable(GL_DEPTH_TEST);
   glDepthFunc(GL_LESS);
   quad(0, 0.0f, RED);
   glDisable(GL_DEPTH_TEST);
   check_rgb("blit: depth 0.25 rejects a draw at 0.5",
             SZ / 2, SZ / 2, 0);
   /* control: 0.2 must pass against the same 0.25 */
   clear_color();
   glEnable(GL_DEPTH_TEST);
   quad(0, -0.6f, GREEN);
   glDisable(GL_DEPTH_TEST);
   check_rgb("blit: control, 0.2 passes against that 0.25",
             SZ / 2, SZ / 2, GREEN);

   /*
    * 2. glBlitFramebuffer into the stencil attachment: 0x3c there must pass
    *    an EQUAL 0x3c draw
    */
   glClearStencil(0x11);
   glClear(GL_STENCIL_BUFFER_BIT);
   /* control: the combined already has 0x11 */
   clear_color();
   glEnable(GL_STENCIL_TEST);
   glStencilFunc(GL_EQUAL, 0x11, 0xff);
   glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
   quad(0, 0.0f, RED);
   glDisable(GL_STENCIL_TEST);
   check_rgb("stencil control: 0x11 in the pair passes EQUAL 0x11",
             SZ / 2, SZ / 2, RED);
   clear_color();
   glBindFramebuffer(GL_READ_FRAMEBUFFER, srcs);
   glBlitFramebuffer(0, 0, SZ, SZ, 0, 0, SZ, SZ, GL_STENCIL_BUFFER_BIT,
                     GL_NEAREST);
   glBindFramebuffer(GL_READ_FRAMEBUFFER, dst);
   clear_color();
   glEnable(GL_STENCIL_TEST);
   glStencilFunc(GL_EQUAL, 0x3c, 0xff);
   quad(0, 0.0f, RED);
   glDisable(GL_STENCIL_TEST);
   check_rgb("blit: stencil 0x3c passes EQUAL 0x3c",
             SZ / 2, SZ / 2, RED);

   printf("sgx_d16s8_blit: %d failed (GL error %#x)\n", fails, glGetError());
   return fails ? 1 : 0;
}
