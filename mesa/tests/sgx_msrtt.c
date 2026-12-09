/*
 * Copyright © 2026 servidorjarvis1-svg
 * SPDX-License-Identifier: MIT
 *
 * GL_EXT_multisampled_render_to_texture (docs/STATE.md "Multisampling (4x)"):
 * a 1-sample texture attached with glFramebufferTexture2DMultisampleEXT is
 * rendered 4x, and the PBE resolves each tile into the texture as it stores
 * it, so the texture (and glReadPixels of the framebuffer) holds the resolved
 * pixels.  A GLES2 context: the extension is ES2's (extensions_table.h).
 * Cases:
 *
 *   readpixels 1x1    the dEQP case's shape: a 1x1 RGBA texture with a 4x
 *                     depth renderbuffer, clear magenta, glReadPixels reads
 *                     it back resolved (255, 0, 255, 0)
 *   colour WxH        a green triangle with slanted edges over black: every
 *                     pixel is 0, ff or one of the quarter steps (1/4, 2/4,
 *                     3/4 of the green, as the DDK's ms4 capture) and the
 *                     three steps are all present
 *   sample WxH        the same render, then the texture sampled by a 1-sample
 *                     framebuffer: the sampled pixels are the read-back ones
 *                     (the resolve landed in the texture, not a 4x buffer)
 *   load WxH          a 1-sample pass first (blue, green left half), then the
 *                     texture attached 4x and a red right half cleared: the
 *                     left half keeps its old pixels, which a 4x tile loaded
 *                     from a 1-sample texture must replicate
 *
 *   sgx_msrtt         prints PASS/FAIL per case, exit 0 when all pass
 *
 * GL and EGL through libEGL.so.1 (glvnd) and eglGetProcAddress:
 * zig cc -target x86-linux-gnu.2.36 -I<mesa include> -o sgx_msrtt
 * sgx_msrtt.c -ldl
 */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define EGL_EGL_PROTOTYPES 0
#define GL_GLEXT_PROTOTYPES 0
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

static PFNEGLGETPROCADDRESSPROC gpa;

typedef void (*fn)(void);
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

static PFNGLFRAMEBUFFERTEXTURE2DMULTISAMPLEEXTPROC
   glFramebufferTexture2DMultisampleEXT_;
static PFNGLRENDERBUFFERSTORAGEMULTISAMPLEEXTPROC
   glRenderbufferStorageMultisampleEXT_;

static int failures;

static void
check(const char *name, int ok, const char *detail)
{
   printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", name, detail ? ": " : "",
          detail ? detail : "");
   failures += !ok;
}

static int
near(int v, int want)
{
   return v >= want - 1 && v <= want + 1;
}

static GLuint
compile(GLenum type, const char *src)
{
   GLuint s = glCreateShader(type);
   GLint ok = 0;
   char log[512];

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      glGetShaderInfoLog(s, sizeof(log), NULL, log);
      fprintf(stderr, "shader: %s\n", log);
   }
   return s;
}

static GLuint
program(const char *vs, const char *fs, const char *attr)
{
   GLuint p = glCreateProgram(), v = compile(GL_VERTEX_SHADER, vs),
          f = compile(GL_FRAGMENT_SHADER, fs);
   GLint ok = 0;

   glAttachShader(p, v);
   glAttachShader(p, f);
   glBindAttribLocation(p, 0, attr);
   glLinkProgram(p);
   glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok)
      fprintf(stderr, "link failed\n");
   return p;
}

#define VS_POS                                                              \
   "attribute vec2 pos;\n"                                                  \
   "uniform float z;\n"                                                     \
   "void main() { gl_Position = vec4(pos, z, 1.0); }\n"
#define FS_COLOUR                                                           \
   "precision mediump float;\n"                                             \
   "uniform vec4 colour;\n"                                                 \
   "void main() { gl_FragColor = colour; }\n"
#define VS_TEX                                                              \
   "attribute vec2 pos;\n"                                                  \
   "varying vec2 uv;\n"                                                     \
   "void main() { uv = pos * 0.5 + 0.5;\n"                                  \
   "              gl_Position = vec4(pos, 0.0, 1.0); }\n"
#define FS_TEX                                                              \
   "precision mediump float;\n"                                             \
   "varying vec2 uv;\n"                                                     \
   "uniform sampler2D tex;\n"                                               \
   "void main() { gl_FragColor = texture2D(tex, uv); }\n"
#define FS_DEPTH                                                            \
   "precision mediump float;\n"                                             \
   "varying vec2 uv;\n"                                                     \
   "uniform sampler2D tex;\n"                                               \
   "void main() { gl_FragColor = vec4(texture2D(tex, uv).r, 0.0, 0.0, 1.0); }\n"

/* a 1-sample RGBA8 texture of w x h */
static GLuint
tex(int w, int h)
{
   GLuint t;

   glGenTextures(1, &t);
   glBindTexture(GL_TEXTURE_2D, t);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA,
                GL_UNSIGNED_BYTE, NULL);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   return t;
}

/* the texture attached to f, with a depth renderbuffer of samples samples */
static GLuint
msrtt_fbo(int w, int h, GLuint t, int samples, int depth, GLuint *depth_rb)
{
   GLuint f;

   glGenFramebuffers(1, &f);
   glBindFramebuffer(GL_FRAMEBUFFER, f);
   glFramebufferTexture2DMultisampleEXT_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                         GL_TEXTURE_2D, t, 0, samples);
   if (depth) {
      glGenRenderbuffers(1, depth_rb);
      glBindRenderbuffer(GL_RENDERBUFFER, *depth_rb);
      glRenderbufferStorageMultisampleEXT_(GL_RENDERBUFFER, samples,
                                           GL_DEPTH24_STENCIL8_OES, w, h);
      glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                GL_RENDERBUFFER, *depth_rb);
   }
   return f;
}

static void
draw(GLuint prog, const GLfloat *verts, int n)
{
   glUseProgram(prog);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, verts);
   glEnableVertexAttribArray(0);
   glDrawArrays(GL_TRIANGLES, 0, n);
   glDisableVertexAttribArray(0);
}

/* a green triangle with shallow, steep and mixed edges over black */
static void
triangle(int w, int h, GLuint prog)
{
   const GLfloat tri[] = {2 * 0.1f - 1,  2 * 0.1f - 1,  2 * 0.9f - 1,
                          2 * 0.23f - 1, 2 * 0.47f - 1, 2 * 0.9f - 1};

   glViewport(0, 0, w, h);
   glClearColor(0, 0, 0, 1);
   glClear(GL_COLOR_BUFFER_BIT);
   glUseProgram(prog);
   glUniform4f(glGetUniformLocation(prog, "colour"), 0, 1, 0, 1);
   glUniform1f(glGetUniformLocation(prog, "z"), 0.0f);
   draw(prog, tri, 3);
}

/* the quarter steps of the resolve over the pixels read back */
static int
resolved(const unsigned char *px, int w, int h, long *pure0, long *pure1,
         long q[3], long *bad)
{
   *pure0 = *pure1 = q[0] = q[1] = q[2] = *bad = 0;
   for (long i = 0; i < (long)w * h; i++) {
      int r = px[4 * i], g = px[4 * i + 1], b = px[4 * i + 2];

      if (r || b)
         (*bad)++;
      else if (g == 0)
         (*pure0)++;
      else if (g >= 254)
         (*pure1)++;
      else if (near(g, 64) || near(g, 63))
         q[0]++;
      else if (near(g, 128) || near(g, 127))
         q[1]++;
      else if (near(g, 191) || near(g, 192))
         q[2]++;
      else
         (*bad)++;
   }
   return !*bad && *pure0 && *pure1 && q[0] && q[1] && q[2];
}

/* the dEQP case: 1x1 texture, 4x depth renderbuffer, clear, read one pixel */
static void
readpixels_1x1(void)
{
   GLuint t = tex(1, 1), rb = 0;
   GLuint f = msrtt_fbo(1, 1, t, 4, 1, &rb);
   unsigned char px[4] = {0, 1, 0, 1};
   GLint samples = 0;
   char detail[128];

   glGetIntegerv(GL_SAMPLES, &samples);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      snprintf(detail, sizeof(detail), "incomplete (0x%x)",
               glCheckFramebufferStatus(GL_FRAMEBUFFER));
      check("readpixels 1x1", 0, detail);
      return;
   }
   glViewport(0, 0, 1, 1);
   glClearColor(1, 0, 1, 0);
   glClear(GL_COLOR_BUFFER_BIT);
   glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   snprintf(detail, sizeof(detail), "GL_SAMPLES %d read %d,%d,%d,%d", samples,
            px[0], px[1], px[2], px[3]);
   check("readpixels 1x1",
         px[0] == 255 && px[1] == 0 && px[2] == 255 && px[3] == 0 &&
            samples == 4,
         detail);
   glBindFramebuffer(GL_FRAMEBUFFER, 0);
   glDeleteFramebuffers(1, &f);
   glDeleteRenderbuffers(1, &rb);
   glDeleteTextures(1, &t);
}

static void
run_colour(int w, int h, int with_sample)
{
   GLuint t = tex(w, h), rb = 0;
   GLuint f = msrtt_fbo(w, h, t, 4, 1, &rb);
   GLuint prog = program(VS_POS, FS_COLOUR, "pos");
   unsigned char *px = malloc((size_t)w * h * 4);
   long pure0, pure1, q[3], bad;
   char name[64], detail[192];
   GLint samples = 0;

   snprintf(name, sizeof(name), "%s %dx%d",
            with_sample ? "sample" : "colour", w, h);
   glGetIntegerv(GL_SAMPLES, &samples);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE ||
       samples != 4) {
      snprintf(detail, sizeof(detail),
               "4x framebuffer incomplete (GL_SAMPLES %d)", samples);
      check(name, 0, detail);
      free(px);
      return;
   }
   triangle(w, h, prog);
   glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
   GLenum err = glGetError();
   int ok = resolved(px, w, h, &pure0, &pure1, q, &bad);
   snprintf(detail, sizeof(detail),
            "outside %ld inside %ld quarters %ld/%ld/%ld other %ld glerror %#x",
            pure0, pure1, q[0], q[1], q[2], bad, err);
   check(name, ok && !err, detail);

   if (with_sample && ok) {
      /* the texture sampled by a 1-sample framebuffer: the same pixels */
      const GLfloat quad[] = {-1, -1, 1, -1, -1, 1, 1, -1, 1, 1, -1, 1};
      GLuint st = tex(w, h), srb = 0, sf;
      GLuint sp = program(VS_TEX, FS_TEX, "pos");
      unsigned char *spx = malloc((size_t)w * h * 4);
      long diff = 0;

      glGenFramebuffers(1, &sf);
      glBindFramebuffer(GL_FRAMEBUFFER, sf);
      glGenRenderbuffers(1, &srb);
      glBindRenderbuffer(GL_RENDERBUFFER, srb);
      glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8_OES, w, h);
      glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                GL_RENDERBUFFER, srb);
      glViewport(0, 0, w, h);
      glClearColor(1, 1, 1, 1);
      glClear(GL_COLOR_BUFFER_BIT);
      glUseProgram(sp);
      glActiveTexture(GL_TEXTURE0);
      glBindTexture(GL_TEXTURE_2D, t);
      glUniform1i(glGetUniformLocation(sp, "tex"), 0);
      draw(sp, quad, 6);
      glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, spx);
      for (long i = 0; i < (long)w * h; i++)
         if (memcmp(px + 4 * i, spx + 4 * i, 4))
            diff++;
      snprintf(detail, sizeof(detail),
               "sampled pixels differing %ld glerror %#x", diff, glGetError());
      check("sample of the texture", !diff, detail);
      free(spx);
      glBindFramebuffer(GL_FRAMEBUFFER, 0);
      glDeleteFramebuffers(1, &sf);
      glDeleteRenderbuffers(1, &srb);
      glDeleteTextures(1, &st);
      glDeleteProgram(sp);
   }
   glBindFramebuffer(GL_FRAMEBUFFER, 0);
   glDeleteFramebuffers(1, &f);
   glDeleteRenderbuffers(1, &rb);
   glDeleteTextures(1, &t);
   glDeleteProgram(prog);
   free(px);
}

/* a 1-sample depth texture attached 4x: the store leaves the resolved depth
 * in it (sample 0), which a later pass samples */
static void
run_depth(int w, int h)
{
   const GLfloat quad[] = {-1, -1, 1, -1, -1, 1, 1, -1, 1, 1, -1, 1};
   const GLfloat left[] = {-1, -1, 0, -1, -1, 1, 0, -1, 0, 1, -1, 1};
   const GLfloat right[] = {0, -1, 1, -1, 0, 1, 1, -1, 1, 1, 0, 1};
   /* window depth 0.25 and 0.65: NDC z -0.5 and 0.3 */
   const GLfloat zl = -0.5f, zr = 0.3f;
   GLuint dt, ct = tex(w, h), f, srb = 0, sf;
   GLuint prog = program(VS_POS, FS_COLOUR, "pos");
   GLuint dp = program(VS_TEX, FS_DEPTH, "pos");
   unsigned char *px = malloc((size_t)w * h * 4);
   GLint samples = 0;
   long l = 0, r = 0, other = 0;
   int want_l = (int)(0.25f * 255 + 0.5f), want_r = (int)(0.65f * 255 + 0.5f);
   char detail[192];

   glGenTextures(1, &dt);
   glBindTexture(GL_TEXTURE_2D, dt);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT, w, h, 0,
                GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, NULL);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   glGenFramebuffers(1, &f);
   glBindFramebuffer(GL_FRAMEBUFFER, f);
   glFramebufferTexture2DMultisampleEXT_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                         GL_TEXTURE_2D, ct, 0, 4);
   glFramebufferTexture2DMultisampleEXT_(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                         GL_TEXTURE_2D, dt, 0, 4);
   glGetIntegerv(GL_SAMPLES, &samples);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE ||
       samples != 4) {
      snprintf(detail, sizeof(detail),
               "depth 4x framebuffer incomplete (GL_SAMPLES %d, 0x%x)",
               samples, glCheckFramebufferStatus(GL_FRAMEBUFFER));
      check("depth 4x over a 1-sample texture", 0, detail);
      return;
   }
   glViewport(0, 0, w, h);
   glClearColor(0, 0, 0, 1);
   glClearDepthf(0.9f);
   glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
   glEnable(GL_DEPTH_TEST);
   glDepthFunc(GL_LESS);
   glUseProgram(prog);
   glUniform4f(glGetUniformLocation(prog, "colour"), 1, 1, 1, 1);
   glUniform1f(glGetUniformLocation(prog, "z"), zl);
   draw(prog, left, 6);
   glUniform1f(glGetUniformLocation(prog, "z"), zr);
   draw(prog, right, 6);
   glDisable(GL_DEPTH_TEST);
   glBindFramebuffer(GL_FRAMEBUFFER, 0);
   glDeleteFramebuffers(1, &f);

   /* the depth texture sampled by a 1-sample framebuffer */
   glGenFramebuffers(1, &sf);
   glBindFramebuffer(GL_FRAMEBUFFER, sf);
   glGenRenderbuffers(1, &srb);
   glBindRenderbuffer(GL_RENDERBUFFER, srb);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8_OES, w, h);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                             GL_RENDERBUFFER, srb);
   glViewport(0, 0, w, h);
   glClearColor(0, 0, 0, 1);
   glClear(GL_COLOR_BUFFER_BIT);
   glUseProgram(dp);
   glActiveTexture(GL_TEXTURE0);
   glBindTexture(GL_TEXTURE_2D, dt);
   glUniform1i(glGetUniformLocation(dp, "tex"), 0);
   draw(dp, quad, 6);
   glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
   GLenum err = glGetError();
   for (int y = 0; y < h; y++)
      for (int x = 0; x < w; x++) {
         int v = px[4 * ((size_t)y * w + x)];

         if (x < w / 2 - 1)
            l += v >= want_l - 2 && v <= want_l + 2;
         else if (x > w / 2)
            r += v >= want_r - 2 && v <= want_r + 2;
         else
            continue;
         if (!((x < w / 2 - 1 && v >= want_l - 2 && v <= want_l + 2) ||
               (x > w / 2 && v >= want_r - 2 && v <= want_r + 2)))
            other++;
      }
   snprintf(detail, sizeof(detail),
            "left %ld/%d near %d, right %ld/%d near %d, other %ld, "
            "glerror %#x",
            l, (w / 2 - 1) * h, want_l, r, (w - w / 2 - 1) * h, want_r, other,
            err);
   check("depth 4x over a 1-sample texture",
         !err && l == (long)(w / 2 - 1) * h && r == (long)(w - w / 2 - 1) * h,
         detail);
   glBindFramebuffer(GL_FRAMEBUFFER, 0);
   glDeleteFramebuffers(1, &sf);
   glDeleteRenderbuffers(1, &srb);
   glDeleteTextures(1, &ct);
   glDeleteTextures(1, &dt);
   glDeleteProgram(prog);
   glDeleteProgram(dp);
   free(px);
}

/* a 1-sample pass, then the same texture attached 4x: the load replicates */
static void
run_load(int w, int h)
{
   GLuint t = tex(w, h), f, rb = 0;
   GLuint prog = program(VS_POS, FS_COLOUR, "pos");
   unsigned char *before = malloc((size_t)w * h * 4);
   unsigned char *after = malloc((size_t)w * h * 4);
   char detail[192];
   long gone = 0, red = 0, bad = 0;
   const GLfloat left[] = {-1, -1, 0, -1, -1, 1, 0, -1, 0, 1, -1, 1};

   /* the first pass: a 1-sample texture, blue with a green left half */
   glGenFramebuffers(1, &f);
   glBindFramebuffer(GL_FRAMEBUFFER, f);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                          t, 0);
   glViewport(0, 0, w, h);
   glClearColor(0, 0, 1, 1);
   glClear(GL_COLOR_BUFFER_BIT);
   glUseProgram(prog);
   glUniform4f(glGetUniformLocation(prog, "colour"), 0, 1, 0, 1);
   glUniform1f(glGetUniformLocation(prog, "z"), 0.0f);
   draw(prog, left, 6);
   glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, before);
   glBindFramebuffer(GL_FRAMEBUFFER, 0);
   glDeleteFramebuffers(1, &f);

   /* the second: the texture 4x, a red right half cleared over it */
   f = msrtt_fbo(w, h, t, 4, 0, &rb);
   glViewport(0, 0, w, h);
   glClearColor(1, 0, 0, 1);
   glEnable(GL_SCISSOR_TEST);
   glScissor(w / 2, 0, w / 2, h);
   glClear(GL_COLOR_BUFFER_BIT);
   glDisable(GL_SCISSOR_TEST);
   glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, after);
   for (int y = 0; y < h; y++)
      for (int x = 0; x < w / 2; x++)
         if (memcmp(before + 4 * ((size_t)y * w + x),
                    after + 4 * ((size_t)y * w + x), 4))
            gone++;
   for (int y = 0; y < h; y++)
      for (int x = w / 2; x < w; x++) {
         const unsigned char *p = after + 4 * ((size_t)y * w + x);

         if (p[0] >= 254 && !p[1] && !p[2])
            red++;
         else
            bad++;
      }
   snprintf(detail, sizeof(detail),
            "left pixels changed %ld, right red %ld, right other %ld, "
            "glerror %#x",
            gone, red, bad, glGetError());
   check("load 4x over a 1-sample texture", !bad && gone <= w / 16, detail);
   glBindFramebuffer(GL_FRAMEBUFFER, 0);
   glDeleteFramebuffers(1, &f);
   glDeleteRenderbuffers(1, &rb);
   glDeleteTextures(1, &t);
   glDeleteProgram(prog);
   free(before);
   free(after);
}

int
main(void)
{
   void *egl = dlopen("libEGL.so.1", RTLD_NOW);
   if (!egl) {
      fprintf(stderr, "%s\n", dlerror());
      return 2;
   }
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
   if (!initialize(d, NULL, NULL)) {
      fprintf(stderr, "eglInitialize\n");
      return 2;
   }
   bindapi(EGL_OPENGL_ES_API);
   EGLint ca[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RED_SIZE, 8,
                  EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_RENDERABLE_TYPE,
                  EGL_OPENGL_ES2_BIT, EGL_NONE};
   EGLConfig cfg;
   EGLint n = 0;
   if (!chooseconfig(d, ca, &cfg, 1, &n) || !n) {
      fprintf(stderr, "no config\n");
      return 2;
   }
   EGLint sa[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
   EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   EGLSurface s = createpbuffer(d, cfg, sa);
   EGLContext c = createcontext(d, cfg, EGL_NO_CONTEXT, xa);
   if (!s || !c || !makecurrent(d, s, s, c)) {
      fprintf(stderr, "context\n");
      return 2;
   }
   glFramebufferTexture2DMultisampleEXT_ =
      (PFNGLFRAMEBUFFERTEXTURE2DMULTISAMPLEEXTPROC)L(
         "glFramebufferTexture2DMultisampleEXT");
   glRenderbufferStorageMultisampleEXT_ =
      (PFNGLRENDERBUFFERSTORAGEMULTISAMPLEEXTPROC)L(
         "glRenderbufferStorageMultisampleEXT");

   const char *exts = (const char *)glGetString(GL_EXTENSIONS);
   printf("renderer: %s, EXT_multisampled_render_to_texture %s\n",
          glGetString(GL_RENDERER),
          exts && strstr(exts, "GL_EXT_multisampled_render_to_texture") ? "yes"
                                                                       : "no");
   if (!exts || !strstr(exts, "GL_EXT_multisampled_render_to_texture")) {
      check("extension", 0, "GL_EXT_multisampled_render_to_texture missing");
      return 1;
   }
   readpixels_1x1();
   run_colour(720, 480, 0);
   run_colour(256, 256, 1);
   run_load(256, 256);
   run_depth(256, 256);
   printf("%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
   return failures ? 1 : 0;
}
