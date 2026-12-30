/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_fdepth544: a pixel program's own depth (gl_FragDepth) on the SGX544, written by depthf
 * (docs/porting/cores/usse2-isa.md "Writing pixel depth"). An ES 3.0 context on a surfaceless
 * display, a CHECK_W x CHECK_H target with a depth buffer of the format given (16, 24 or 32f):
 *
 *   check [FORMAT]   each case clears depth to 1, draws a quad at window depth 0.5 whose program
 *         writes gl_FragDepth (depth test ALWAYS, green), then a flat red quad at 0.5 under LESS:
 *         red where the written depth is above 0.5. Then the depth buffer itself, sampled as a
 *         texture (the driver's CPU read of a depth target, SGX_DEPTH_RT_TEXTURE) and drawn as
 *         color (its value in red and green, 16 bits), is compared with what was written, read
 *         before the red quad. A last case draws, over the constant case, a red quad at 0.5 whose
 *         program writes 0.2 under LESS: it covers everything when the test takes the written depth.
 *         Cases: a ramp from gl_FragCoord.x; the ramp with the top quarter discarded (keeps the
 *         clear, so red over it, and depth 0.5 after the red); the ramp from a varying; a ramp
 *         from -0.5 to 1.5 (clamped to [0, 1]); a constant 0.25. (The varying case's blue is a quarter
 *         of the varying, printed with each case's color row.)
 *   es2   an ES 2.0 context: GL_EXT_frag_depth is in the extension string, and gl_FragDepthEXT (a
 *         ramp from a varying, with the top quarter discarded) passes the color check above.
 *   time MODE [FRAMES [QUADS [SIDE]]]   the ms a frame of QUADS full-target quads at one depth
 *         under LEQUAL, over a SIDE x SIDE target with a 24-bit depth buffer: MODE 0 a flat color
 *         (opaque: the ISP shades only the last), 1 the same writing gl_FragDepth =
 *         gl_FragCoord.z (the same depth, by depthf, pass type 5), 2 a discard never taken
 *         (punch-through, for comparison).
 *
 * Exit 0 when nothing is wrong. Built and run as sgx_e3probe544.c.
 */

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CHECK_W          128
#define CHECK_H          64
#define DISCARD_ROW      48.0f  /* the discard case drops rows above this */
#define MIDDLE_SKIP      2      /* columns either side of a ramp's 0.5 left out */
#define PIXEL_BYTES      4
#define RED_BYTE         0
#define GREEN_BYTE       1
#define BYTE_HIGH        200
#define BYTE_LOW         50
#define DEPTH_BITS_READ  16     /* the depth drawn as color: high byte red, low byte green */
#define BYTE_MAX         255.0f
#define DEPTH_TOLERANCE  (4.0f / 65536.0f) /* a 16-bit buffer's step, and the read's rounding */
#define TIME_FRAMES      100
#define TIME_QUADS       8
#define TIME_SIDE        512
#define QUAD_VERTS       6
#define POS_FLOATS       2
#define NS_PER_S         1e9
#define NS_PER_MS        1e6

enum fd_case {
   FD_CASE_RAMP,
   FD_CASE_RAMP_DISCARD,
   FD_CASE_VARYING,
   FD_CASE_CLAMP,
   FD_CASE_CONST,
   FD_CASES
};

static const char *const case_name[FD_CASES] = {"fragcoord ramp", "ramp + discard top", "varying ramp",
                                                "ramp -0.5..1.5 (clamped)", "constant 0.25"};

#define CONST_DEPTH 0.25f

static const char *const vs_src = "#version 300 es\n"
                                  "in vec2 a_pos;\n"
                                  "out float r;\n"
                                  "void main() {\n"
                                  "   r = a_pos.x * 0.5 + 0.5;\n"
                                  "   gl_Position = vec4(a_pos, 0.0, 1.0);\n"
                                  "}\n";

static const char *const fs_case[FD_CASES] = {
   "#version 300 es\nprecision highp float;\nout vec4 c;\nin float r;\n"
   "void main() {\n   c = vec4(0.0, 1.0, 0.0, 1.0);\n   gl_FragDepth = gl_FragCoord.x / 128.0;\n}\n",
   "#version 300 es\nprecision highp float;\nout vec4 c;\nin float r;\n"
   "void main() {\n   if (gl_FragCoord.y > 48.0) discard;\n   c = vec4(0.0, 1.0, 0.0, 1.0);\n"
   "   gl_FragDepth = gl_FragCoord.x / 128.0;\n}\n",
   "#version 300 es\nprecision highp float;\nout vec4 c;\nin float r;\n"
   "void main() {\n   c = vec4(0.0, 1.0, r * 0.25, 1.0);\n   gl_FragDepth = r;\n}\n",
   "#version 300 es\nprecision highp float;\nout vec4 c;\nin float r;\n"
   "void main() {\n   c = vec4(0.0, 1.0, 0.0, 1.0);\n   gl_FragDepth = r * 2.0 - 0.5;\n}\n",
   "#version 300 es\nprecision highp float;\nout vec4 c;\nin float r;\n"
   "void main() {\n   c = vec4(0.0, 1.0, 0.0, 1.0);\n   gl_FragDepth = 0.25;\n}\n",
};

static const char *const fs_red = "#version 300 es\nprecision highp float;\nout vec4 c;\n"
                                  "void main() { c = vec4(1.0, 0.0, 0.0, 1.0); }\n";

/* a red quad (at 0.5) that writes depth 0.2 */
static const char *const fs_red_written = "#version 300 es\nprecision highp float;\nout vec4 c;\n"
                                          "void main() { c = vec4(1.0, 0.0, 0.0, 1.0); gl_FragDepth = 0.2; }\n";

/* the depth texture's value as 16 bits, high byte in red */
static const char *const fs_show = "#version 300 es\nprecision highp float;\nout vec4 c;\n"
                                   "uniform highp sampler2D d;\n"
                                   "void main() {\n"
                                   "   float v = texelFetch(d, ivec2(gl_FragCoord.xy), 0).r;\n"
                                   "   float n = floor(v * 65535.0 + 0.5);\n"
                                   "   c = vec4(floor(n / 256.0) / 255.0, mod(n, 256.0) / 255.0, 0.0, 1.0);\n"
                                   "}\n";

static void
fail(const char *what)
{
   printf("%s failed (GL %#x, EGL %#x)\n", what, glGetError(), eglGetError());
   exit(2);
}

static GLuint
shader(GLenum kind, const char *src)
{
   GLuint s = glCreateShader(kind);
   GLint ok = 0;
   char log[1024] = "";

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      glGetShaderInfoLog(s, sizeof(log), NULL, log);
      printf("compile: %s\n%s\n", log, src);
      exit(2);
   }
   return s;
}

static GLuint
program(const char *vs, const char *fs)
{
   GLuint p = glCreateProgram();
   GLint ok = 0;
   char log[1024] = "";

   glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
   glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   glBindAttribLocation(p, 0, "a_pos");
   glLinkProgram(p);
   glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      glGetProgramInfoLog(p, sizeof(log), NULL, log);
      printf("link: %s\n", log);
      exit(2);
   }
   return p;
}

static void
quad(GLuint prog)
{
   static const GLfloat v[] = {-1, -1, 1, -1, -1, 1, 1, 1};

   glUseProgram(prog);
   glBindBuffer(GL_ARRAY_BUFFER, 0);
   glVertexAttribPointer(0, POS_FLOATS, GL_FLOAT, GL_FALSE, 0, v);
   glEnableVertexAttribArray(0);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static double
now(void)
{
   struct timespec t;

   clock_gettime(CLOCK_MONOTONIC, &t);
   return t.tv_sec * NS_PER_S + t.tv_nsec;
}

/* the depth a case writes at pixel (x, y), clamped; whether the red quad at 0.5 (LESS) covers it */
static float
case_depth(enum fd_case k, unsigned x, unsigned y, bool *red)
{
   const float fx = (x + 0.5f) / CHECK_W;
   float d = k == FD_CASE_CONST ? CONST_DEPTH : k == FD_CASE_CLAMP ? fx * 2.0f - 0.5f : fx;

   d = fminf(fmaxf(d, 0.0f), 1.0f);
   if (k == FD_CASE_RAMP_DISCARD && y + 0.5f > DISCARD_ROW)
      d = 1.0f; /* the clear's */
   *red = d > 0.5f;
   return d;
}

/* columns near a ramp's 0.5 (or 0 and 1 for the clamped one) are left out */
static bool
case_skip(enum fd_case k, unsigned x)
{
   if (k == FD_CASE_CONST)
      return false;
   if (k == FD_CASE_CLAMP)
      return abs((int)x - CHECK_W / 2) <= MIDDLE_SKIP || abs((int)x - CHECK_W / 4) <= MIDDLE_SKIP ||
             abs((int)x - 3 * CHECK_W / 4) <= MIDDLE_SKIP;
   return abs((int)x - CHECK_W / 2) <= MIDDLE_SKIP;
}

static bool
is_red(const uint8_t *p)
{
   return p[RED_BYTE] > BYTE_HIGH && p[GREEN_BYTE] < BYTE_LOW;
}

static bool
is_green(const uint8_t *p)
{
   return p[GREEN_BYTE] > BYTE_HIGH && p[RED_BYTE] < BYTE_LOW;
}

/* the depth target drawn as color into fbo, read back to d[] */
static void
read_depth(GLuint fbo, GLuint tex, GLuint show, float *d)
{
   static uint8_t px[CHECK_W * CHECK_H * PIXEL_BYTES];

   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glDisable(GL_DEPTH_TEST);
   glActiveTexture(GL_TEXTURE0);
   glBindTexture(GL_TEXTURE_2D, tex);
   glUseProgram(show);
   glUniform1i(glGetUniformLocation(show, "d"), 0);
   quad(show);
   glReadPixels(0, 0, CHECK_W, CHECK_H, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (unsigned i = 0; i < CHECK_W * CHECK_H; i++)
      d[i] = (px[PIXEL_BYTES * i + RED_BYTE] * 256.0f + px[PIXEL_BYTES * i + GREEN_BYTE]) / 65535.0f;
}

static int
check(GLenum format)
{
   static uint8_t px[CHECK_W * CHECK_H * PIXEL_BYTES];
   static float depth[CHECK_W * CHECK_H];
   const GLuint red = program(vs_src, fs_red), show = program(vs_src, fs_show);
   const GLuint red_written = program(vs_src, fs_red_written);
   GLuint fbo[2], tex[2];
   int failures = 0;

   glGenFramebuffers(2, fbo);
   glGenTextures(2, tex);
   glBindTexture(GL_TEXTURE_2D, tex[0]);
   glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, CHECK_W, CHECK_H);
   glBindTexture(GL_TEXTURE_2D, tex[1]);
   glTexStorage2D(GL_TEXTURE_2D, 1, format, CHECK_W, CHECK_H);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo[0]);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex[0], 0);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, tex[1], 0);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
      fail("framebuffer");
   /* the depth shown as color, in a target of its own */
   glBindFramebuffer(GL_FRAMEBUFFER, fbo[1]);
   GLuint rb;
   glGenRenderbuffers(1, &rb);
   glBindRenderbuffer(GL_RENDERBUFFER, rb);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, CHECK_W, CHECK_H);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
      fail("show framebuffer");
   glViewport(0, 0, CHECK_W, CHECK_H);
   for (unsigned k = 0; k < FD_CASES; k++) {
      const GLuint prog = program(vs_src, fs_case[k]);
      unsigned cok = 0, ctot = 0, dok = 0, dtot = 0;
      float worst = 0.0f, row8[4];

      glBindFramebuffer(GL_FRAMEBUFFER, fbo[0]);
      glClearColor(0, 0, 0, 1);
      glClearDepthf(1.0f);
      glDepthMask(GL_TRUE);
      glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
      glEnable(GL_DEPTH_TEST);
      glDepthFunc(GL_ALWAYS);
      quad(prog);
      /* what was written, before anything else draws */
      read_depth(fbo[1], tex[1], show, depth);
      for (unsigned i = 0; i < 4; i++)
         row8[i] = depth[8 * CHECK_W + i * CHECK_W / 4];
      for (unsigned y = 0; y < CHECK_H; y++)
         for (unsigned x = 0; x < CHECK_W; x++) {
            bool want_red;
            const float want = case_depth(k, x, y, &want_red), got = depth[y * CHECK_W + x];

            if (case_skip(k, x))
               continue;
            dtot++;
            worst = fmaxf(worst, fabsf(got - want));
            dok += fabsf(got - want) <= DEPTH_TOLERANCE;
         }
      /* then the red quad at 0.5 under LESS */
      glBindFramebuffer(GL_FRAMEBUFFER, fbo[0]);
      glEnable(GL_DEPTH_TEST);
      glDepthFunc(GL_LESS);
      quad(red);
      glDisable(GL_DEPTH_TEST);
      glReadPixels(0, 0, CHECK_W, CHECK_H, GL_RGBA, GL_UNSIGNED_BYTE, px);
      for (unsigned y = 0; y < CHECK_H; y++)
         for (unsigned x = 0; x < CHECK_W; x++) {
            const uint8_t *p = px + PIXEL_BYTES * (y * CHECK_W + x);
            bool want_red;

            case_depth(k, x, y, &want_red);
            if (case_skip(k, x))
               continue;
            ctot++;
            cok += want_red ? is_red(p) : is_green(p);
         }
      const bool pass = cok == ctot && dok == dtot;
      failures += !pass;
      printf("%s %s: color %u/%u, depth read back %u/%u (worst %.6f); row 8 x 0/32/64/96: %.4f %.4f %.4f "
             "%.4f\n",
             pass ? "PASS" : "FAIL", case_name[k], cok, ctot, dok, dtot, worst, row8[0], row8[1], row8[2],
             row8[3]);
      glDeleteProgram(prog);
   }
   /* the test uses the depth a program writes, not the interpolated one: over the constant case's
    * 0.25, a red quad at 0.5 that writes RED_WRITTEN_DEPTH (below) under LESS covers everything */
   {
      unsigned cok = 0;

      glBindFramebuffer(GL_FRAMEBUFFER, fbo[0]);
      glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
      glEnable(GL_DEPTH_TEST);
      glDepthFunc(GL_ALWAYS);
      const GLuint prog = program(vs_src, fs_case[FD_CASE_CONST]);
      quad(prog);
      glDepthFunc(GL_LESS);
      quad(red_written);
      glDisable(GL_DEPTH_TEST);
      glReadPixels(0, 0, CHECK_W, CHECK_H, GL_RGBA, GL_UNSIGNED_BYTE, px);
      for (unsigned i = 0; i < CHECK_W * CHECK_H; i++)
         cok += is_red(px + PIXEL_BYTES * i);
      read_depth(fbo[1], tex[1], show, depth);
      failures += cok != CHECK_W * CHECK_H;
      printf("%s depth test by the written depth (0.2 over 0.25, interpolated 0.5): red %u/%u, depth %.4f\n",
             cok == CHECK_W * CHECK_H ? "PASS" : "FAIL", cok, CHECK_W * CHECK_H, depth[8 * CHECK_W + 8]);
      glDeleteProgram(prog);
   }
   if (glGetError())
      failures++;
   printf("RESULT %d failed\n", failures);
   return failures != 0;
}

static const char *const es2_vs = "attribute vec2 a_pos;\nvarying float r;\n"
                                  "void main() { r = a_pos.x * 0.5 + 0.5; gl_Position = vec4(a_pos, 0.0, 1.0); }\n";
static const char *const es2_fs = "#extension GL_EXT_frag_depth : require\nprecision highp float;\nvarying float r;\n"
                                  "void main() {\n   if (gl_FragCoord.y > 48.0) discard;\n"
                                  "   gl_FragColor = vec4(0.0, 1.0, 0.0, 1.0);\n   gl_FragDepthEXT = r;\n}\n";
static const char *const es2_red = "precision mediump float;\nvoid main() { gl_FragColor = vec4(1.0, 0.0, 0.0, 1.0); }\n";

static int
es2_check(void)
{
   static uint8_t px[CHECK_W * CHECK_H * PIXEL_BYTES];
   const char *ext = (const char *)glGetString(GL_EXTENSIONS);
   GLuint fbo, rb[2];
   unsigned cok = 0, ctot = 0;

   if (!ext || !strstr(ext, "GL_EXT_frag_depth")) {
      printf("FAIL es2: GL_EXT_frag_depth is not in the extension string\nRESULT 1 failed\n");
      return 1;
   }
   glGenFramebuffers(1, &fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glGenRenderbuffers(2, rb);
   glBindRenderbuffer(GL_RENDERBUFFER, rb[0]);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA4, CHECK_W, CHECK_H);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb[0]);
   glBindRenderbuffer(GL_RENDERBUFFER, rb[1]);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, CHECK_W, CHECK_H);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, rb[1]);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
      fail("es2 framebuffer");
   glViewport(0, 0, CHECK_W, CHECK_H);
   glClearColor(0, 0, 0, 1);
   glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
   glEnable(GL_DEPTH_TEST);
   glDepthFunc(GL_ALWAYS);
   quad(program(es2_vs, es2_fs));
   glDepthFunc(GL_LESS);
   quad(program(es2_vs, es2_red));
   glReadPixels(0, 0, CHECK_W, CHECK_H, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (unsigned y = 0; y < CHECK_H; y++)
      for (unsigned x = 0; x < CHECK_W; x++) {
         const uint8_t *p = px + PIXEL_BYTES * (y * CHECK_W + x);
         bool want_red;

         case_depth(FD_CASE_RAMP_DISCARD, x, y, &want_red);
         if (abs((int)x - CHECK_W / 2) <= MIDDLE_SKIP)
            continue;
         ctot++;
         cok += want_red ? p[RED_BYTE] > BYTE_HIGH && p[GREEN_BYTE] < BYTE_LOW
                         : p[GREEN_BYTE] > BYTE_HIGH && p[RED_BYTE] < BYTE_LOW;
      }
   printf("%s es2 gl_FragDepthEXT varying ramp + discard: color %u/%u\n", cok == ctot ? "PASS" : "FAIL",
          cok, ctot);
   printf("RESULT %d failed\n", cok != ctot || glGetError());
   return cok != ctot;
}

static int
timed(int mode, int frames, int quads, int side)
{
   static const char *const fs_mode[] = {
      "#version 300 es\nprecision highp float;\nout vec4 c;\nin float r;\n"
      "void main() { c = vec4(r, 0.5, 0.25, 1.0); }\n",
      "#version 300 es\nprecision highp float;\nout vec4 c;\nin float r;\n"
      "void main() { c = vec4(r, 0.5, 0.25, 1.0); gl_FragDepth = gl_FragCoord.z; }\n",
      "#version 300 es\nprecision highp float;\nout vec4 c;\nin float r;\n"
      "void main() { if (r > 2.0) discard; c = vec4(r, 0.5, 0.25, 1.0); }\n",
   };
   static const char *const mode_name[] = {"flat", "fragdepth", "discard"};
   const int n = quads * QUAD_VERTS;
   GLfloat *pos = malloc(n * POS_FLOATS * sizeof(GLfloat));
   static const GLfloat corner[QUAD_VERTS][POS_FLOATS] = {{-1, -1}, {1, -1}, {-1, 1}, {-1, 1}, {1, -1}, {1, 1}};
   uint8_t px[PIXEL_BYTES];
   GLuint fbo, rb[2], buffer;

   if (mode < 0 || mode > 2)
      mode = 0;
   for (int i = 0; i < n; i++)
      memcpy(pos + i * POS_FLOATS, corner[i % QUAD_VERTS], sizeof(corner[0]));
   glGenFramebuffers(1, &fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glGenRenderbuffers(2, rb);
   glBindRenderbuffer(GL_RENDERBUFFER, rb[0]);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, side, side);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb[0]);
   glBindRenderbuffer(GL_RENDERBUFFER, rb[1]);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, side, side);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, rb[1]);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
      fail("framebuffer");
   glViewport(0, 0, side, side);
   glUseProgram(program(vs_src, fs_mode[mode]));
   glGenBuffers(1, &buffer);
   glBindBuffer(GL_ARRAY_BUFFER, buffer);
   glBufferData(GL_ARRAY_BUFFER, n * POS_FLOATS * sizeof(GLfloat), pos, GL_STATIC_DRAW);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, POS_FLOATS, GL_FLOAT, GL_FALSE, 0, NULL);
   glEnable(GL_DEPTH_TEST);
   glDepthFunc(GL_LEQUAL);
   glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
   double t0 = 0.0;
   for (int frame = -1; frame < frames; frame++) {
      if (!frame)
         t0 = now(); /* (the first compiles the programs) */
      glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
      glDrawArrays(GL_TRIANGLES, 0, n);
      if (frame < 0 || frame == frames - 1)
         glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
      else
         glFlush();
   }
   printf("TIME %s quads %d side %d: %.3f ms a frame\n", mode_name[mode], quads, side,
          (now() - t0) / NS_PER_MS / frames);
   free(pos);
   return glGetError() != 0;
}

int
main(int argc, char **argv)
{
   static const EGLint config_attribs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE,
                                           EGL_PBUFFER_BIT, EGL_NONE};
   static const EGLint context_attribs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
   static const EGLint context2_attribs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   const bool es2 = argc > 1 && !strcmp(argv[1], "es2");
   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLConfig config = NULL;
   EGLint n = 0;

   if (!eglInitialize(dpy, NULL, NULL) || !eglBindAPI(EGL_OPENGL_ES_API) ||
       !eglChooseConfig(dpy, config_attribs, &config, 1, &n) || !n)
      fail("EGL");
   EGLContext ctx = eglCreateContext(dpy, config, EGL_NO_CONTEXT, es2 ? context2_attribs : context_attribs);
   if (!ctx || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx))
      fail("context");
   printf("%s\n", glGetString(GL_RENDERER));
   if (es2)
      return es2_check();
   if (argc > 1 && !strcmp(argv[1], "check")) {
      const char *f = argc > 2 ? argv[2] : "24";
      GLenum format = !strcmp(f, "16")    ? GL_DEPTH_COMPONENT16
                      : !strcmp(f, "32f") ? GL_DEPTH_COMPONENT32F
                                          : GL_DEPTH_COMPONENT24;
      return check(format);
   }
   if (argc > 2 && !strcmp(argv[1], "time"))
      return timed(atoi(argv[2]), argc > 3 ? atoi(argv[3]) : TIME_FRAMES,
                   argc > 4 ? atoi(argv[4]) : TIME_QUADS, argc > 5 ? atoi(argv[5]) : TIME_SIDE);
   printf("usage: sgx_fdepth544 check [16|24|32f] | es2 | time MODE [FRAMES [QUADS [SIDE]]]\n");
   return 2;
}
