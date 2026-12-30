/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_rt4k_544: render targets past 2048 pixels a side on the SGX544 (up to 3072, where the TA's
 * window range ends; a case may ask for more, to see what is lost past it). A surfaceless
 * EGL context, OpenGL ES 3.0. One case a run:
 *
 *   limits [N]    GL_MAX_RENDERBUFFER_SIZE, GL_MAX_TEXTURE_SIZE and GL_MAX_VIEWPORT_DIMS; with N,
 *                 the renderbuffer and viewport must be N and the texture at least that
 *   color WxH    an RGBA8 texture of W x H with a 24-bit depth renderbuffer: cleared, then a quad over
 *                 all of it at depth 0 whose every pixel is its own coordinates (R x & 0xff, G y & 0xff,
 *                 B x >> 8 | y >> 8 << 4), a red quad at depth 0.5 that the depth test must reject
 *                 everywhere, and a green one at depth -0.5 over the box past (W/2, H/2) that must win
 *                 there. Every pixel is read back, in strips; the wrong ones are counted for each
 *                 quadrant and past 2048 on each axis
 *   depth WxH     a depth texture of W x H (GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, the form glmark2's
 *                 shadow scene asks for at twice its canvas), the only attachment of a framebuffer,
 *                 drawn with a depth ramp over the whole target; then sampled NEAREST, one texel a
 *                 pixel, into a 1024 x 1024 color target window by window, the depth as 16 bits in R
 *                 and G, against the ramp. The wrong texels are counted as for color
 *   color0 WxH   color without the depth buffer (no red quad): the color path alone
 *   depthu WxH    depth with each window's offset a uniform added to gl_FragCoord, changed between
 *                 the windows (each window read back before the next)
 *   clear WxH     color's clear alone, every pixel read back: the background object over a big target
 *
 * Prints one RESULT line; exit 0 when every pixel is right and no GL error was raised.
 *
 * Build (armhf, musl, against the Mesa armhf install):
 *   zig cc -target arm-linux-musleabihf -mcpu=cortex_a8 -O2 \
 *     -I<mesa armhf install>/usr/include mesa/tests/sgx_rt4k_544.c \
 *     -L<mesa armhf install>/usr/lib -lEGL -o sgx_rt4k_544
 * Run with EGL_PLATFORM=surfaceless:
 *   sgx_rt4k_544 CASE [ARG]
 */

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define R4_EGL_PLATFORM_SURFACELESS 0x31DD /* EGL_PLATFORM_SURFACELESS_MESA */
#define R4_PBUFFER_PX     16
#define R4_CHANNELS       4
#define R4_OLD_MAX_PX     2048u /* the old limit: what is past it is counted apart */
#define R4_STRIP_ROWS     64u   /* rows read back at a time */
#define R4_WINDOW_PX      1024u /* the depth case's sampling target */
#define R4_WRONG_SHOWN    6     /* wrong pixels printed a check */
#define R4_QUADRANTS      4
/* the coordinate pattern: R x's low byte, G y's, B x's high nibble and y's above it */
#define R4_BYTE_MASK      0xffu
#define R4_BYTE_BITS      8
#define R4_NIBBLE_MASK    0xfu
#define R4_NIBBLE_BITS    4
/* the clear's color and the two quads' (RGBA bytes) */
#define R4_CLEAR_R        0x20u
#define R4_CLEAR_G        0x40u
#define R4_CLEAR_B        0x60u
#define R4_CLEAR_A        0xffu
#define R4_BYTE_MAX       255.0f
/* the depth ramp: d = RAMP_LO + RAMP_SPAN (u + v) / 2 over the target's u, v in 0..1 */
#define R4_RAMP_LO        0.05f
#define R4_RAMP_SPAN      0.9f
/* the depth read back in 16 bits, and how far off a texel may be (24-bit depth, a ramp's interpolation) */
#define R4_DEPTH_UNITS    65535.0
#define R4_DEPTH_SLACK    3
#define R4_RED_DEPTH      0.5f
#define R4_GREEN_DEPTH    (-0.5f)

#define R4_FUNCS(X)                                                                            \
   X(const GLubyte *, glGetString, (GLenum))                                                   \
   X(GLenum, glGetError, (void))                                                               \
   X(void, glGetIntegerv, (GLenum, GLint *))                                                   \
   X(void, glViewport, (GLint, GLint, GLsizei, GLsizei))                                       \
   X(void, glClearColor, (GLfloat, GLfloat, GLfloat, GLfloat))                                 \
   X(void, glClearDepthf, (GLfloat))                                                           \
   X(void, glClear, (GLbitfield))                                                              \
   X(void, glEnable, (GLenum))                                                                 \
   X(void, glDisable, (GLenum))                                                                \
   X(void, glDepthFunc, (GLenum))                                                              \
   X(void, glFinish, (void))                                                                   \
   X(void, glReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *))             \
   X(void, glPixelStorei, (GLenum, GLint))                                                     \
   X(void, glGenTextures, (GLsizei, GLuint *))                                                 \
   X(void, glDeleteTextures, (GLsizei, const GLuint *))                                        \
   X(void, glBindTexture, (GLenum, GLuint))                                                    \
   X(void, glTexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum,       \
                          const void *))                                                       \
   X(void, glTexParameteri, (GLenum, GLenum, GLint))                                           \
   X(void, glGenFramebuffers, (GLsizei, GLuint *))                                             \
   X(void, glDeleteFramebuffers, (GLsizei, const GLuint *))                                    \
   X(void, glBindFramebuffer, (GLenum, GLuint))                                                \
   X(void, glFramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint))                    \
   X(void, glFramebufferRenderbuffer, (GLenum, GLenum, GLenum, GLuint))                        \
   X(GLenum, glCheckFramebufferStatus, (GLenum))                                               \
   X(void, glGenRenderbuffers, (GLsizei, GLuint *))                                            \
   X(void, glDeleteRenderbuffers, (GLsizei, const GLuint *))                                   \
   X(void, glBindRenderbuffer, (GLenum, GLuint))                                               \
   X(void, glRenderbufferStorage, (GLenum, GLenum, GLsizei, GLsizei))                          \
   X(GLuint, glCreateShader, (GLenum))                                                         \
   X(void, glShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *))            \
   X(void, glCompileShader, (GLuint))                                                          \
   X(void, glGetShaderiv, (GLuint, GLenum, GLint *))                                           \
   X(void, glGetShaderInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))                         \
   X(GLuint, glCreateProgram, (void))                                                          \
   X(void, glAttachShader, (GLuint, GLuint))                                                   \
   X(void, glBindAttribLocation, (GLuint, GLuint, const GLchar *))                             \
   X(void, glLinkProgram, (GLuint))                                                            \
   X(void, glGetProgramiv, (GLuint, GLenum, GLint *))                                          \
   X(void, glGetProgramInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))                        \
   X(void, glUseProgram, (GLuint))                                                             \
   X(GLint, glGetUniformLocation, (GLuint, const GLchar *))                                    \
   X(void, glUniform1i, (GLint, GLint))                                                        \
   X(void, glUniform2f, (GLint, GLfloat, GLfloat))                                             \
   X(void, glUniform4f, (GLint, GLfloat, GLfloat, GLfloat, GLfloat))                           \
   X(void, glVertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *))   \
   X(void, glEnableVertexAttribArray, (GLuint))                                                \
   X(void, glDrawArrays, (GLenum, GLint, GLsizei))

#define R4_DECL(ret, name, args) static ret(*p_##name) args;
R4_FUNCS(R4_DECL)

static int bad; /* wrong pixels and failed checks */

static void
load_funcs(void)
{
#define R4_LOAD(ret, name, args)                                                               \
   p_##name = (ret(*) args)eglGetProcAddress(#name);                                           \
   if (!p_##name) {                                                                            \
      fprintf(stderr, "no %s\n", #name);                                                       \
      exit(2);                                                                                 \
   }
   R4_FUNCS(R4_LOAD)
}

static int
context(void)
{
   PFNEGLGETPLATFORMDISPLAYEXTPROC gpd =
      (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
   EGLDisplay dpy = gpd ? gpd(R4_EGL_PLATFORM_SURFACELESS, EGL_DEFAULT_DISPLAY, NULL) : EGL_NO_DISPLAY;
   const EGLint cfg_attr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                              EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                              EGL_NONE};
   const EGLint pb_attr[] = {EGL_WIDTH, R4_PBUFFER_PX, EGL_HEIGHT, R4_PBUFFER_PX, EGL_NONE};
   const EGLint es3_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
   EGLConfig cfg;
   EGLint n = 0;

   if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, NULL, NULL) || !eglBindAPI(EGL_OPENGL_ES_API) ||
       !eglChooseConfig(dpy, cfg_attr, &cfg, 1, &n) || !n) {
      fprintf(stderr, "no surfaceless config\n");
      return 0;
   }
   EGLSurface s = eglCreatePbufferSurface(dpy, cfg, pb_attr);
   EGLContext c = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, es3_attr);

   if (s == EGL_NO_SURFACE || c == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, s, s, c)) {
      fprintf(stderr, "no GL context (0x%x)\n", eglGetError());
      return 0;
   }
   load_funcs();
   return 1;
}

static void
gl_check(const char *what)
{
   GLenum e = p_glGetError();

   if (e != GL_NO_ERROR) {
      printf("GL error 0x%x at %s\n", e, what);
      bad++;
   }
}

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = p_glCreateShader(type);
   GLint ok = 0;
   char log[1024];

   p_glShaderSource(s, 1, &src, NULL);
   p_glCompileShader(s);
   p_glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      p_glGetShaderInfoLog(s, sizeof(log), NULL, log);
      printf("compile failed: %s\n", log);
      exit(2);
   }
   return s;
}

static GLuint
program(const char *vs, const char *fs)
{
   GLuint p = p_glCreateProgram();
   GLint ok = 0;
   char log[1024];

   p_glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
   p_glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   p_glBindAttribLocation(p, 0, "pos");
   p_glBindAttribLocation(p, 1, "tc");
   p_glLinkProgram(p);
   p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      p_glGetProgramInfoLog(p, sizeof(log), NULL, log);
      printf("link failed: %s\n", log);
      exit(2);
   }
   return p;
}

/* a quad of two triangles from (x0, y0) to (x1, y1) in clip space, at clip depth z (or a ramp) */
static void
quad(float x0, float y0, float x1, float y1, float z)
{
   const float v[] = {x0, y0, z, x1, y0, z, x0, y1, z, x1, y0, z, x1, y1, z, x0, y1, z};

   p_glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, v);
   p_glEnableVertexAttribArray(0);
   p_glDrawArrays(GL_TRIANGLES, 0, 6);
}

/* the depth ramp's clip z at a corner (u, v in 0..1): linear in the window, as the target's depth is */
static float
ramp_depth(float u, float v)
{
   return R4_RAMP_LO + R4_RAMP_SPAN * (u + v) / 2.0f;
}

static void
ramp_quad(void)
{
   const float z00 = 2.0f * ramp_depth(0, 0) - 1.0f, z10 = 2.0f * ramp_depth(1, 0) - 1.0f,
               z01 = 2.0f * ramp_depth(0, 1) - 1.0f, z11 = 2.0f * ramp_depth(1, 1) - 1.0f;
   const float v[] = {-1, -1, z00, 1, -1, z10, -1, 1, z01, 1, -1, z10, 1, 1, z11, -1, 1, z01};

   p_glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, v);
   p_glEnableVertexAttribArray(0);
   p_glDrawArrays(GL_TRIANGLES, 0, 6);
}

/* ---- counting ---- */

struct r4_count {
   unsigned long wrong, quad[R4_QUADRANTS], past_x, past_y, shown;
};

static void
count_wrong(struct r4_count *c, unsigned w, unsigned h, unsigned x, unsigned y, const uint8_t *got,
            const uint8_t *want)
{
   c->wrong++;
   c->quad[(x >= w / 2) + 2 * (y >= h / 2)]++;
   c->past_x += x >= R4_OLD_MAX_PX;
   c->past_y += y >= R4_OLD_MAX_PX;
   if (c->shown++ < R4_WRONG_SHOWN)
      printf("  (%u, %u): got %02x %02x %02x %02x, want %02x %02x %02x %02x\n", x, y, got[0], got[1],
             got[2], got[3], want[0], want[1], want[2], want[3]);
}

static void
report(const char *what, unsigned w, unsigned h, const struct r4_count *c)
{
   printf("%s %ux%u: %lu wrong; quadrants %lu %lu %lu %lu; past %u in x %lu, in y %lu\n", what, w, h,
          c->wrong, c->quad[0], c->quad[1], c->quad[2], c->quad[3], R4_OLD_MAX_PX, c->past_x, c->past_y);
   bad += c->wrong != 0;
}

static int
parse_size(const char *a, unsigned *w, unsigned *h)
{
   return a && sscanf(a, "%ux%u", w, h) == 2 && *w && *h;
}

static int
fbo_complete(const char *what)
{
   GLenum st = p_glCheckFramebufferStatus(GL_FRAMEBUFFER);

   if (st != GL_FRAMEBUFFER_COMPLETE) {
      printf("%s: framebuffer status 0x%x\n", what, st);
      bad++;
      return 0;
   }
   return 1;
}

/* ---- the cases ---- */

static void
case_limits(const char *arg)
{
   GLint rb = 0, tex = 0, vp[2] = {0, 0};

   p_glGetIntegerv(GL_MAX_RENDERBUFFER_SIZE, &rb);
   p_glGetIntegerv(GL_MAX_TEXTURE_SIZE, &tex);
   p_glGetIntegerv(GL_MAX_VIEWPORT_DIMS, vp);
   printf("GL_MAX_RENDERBUFFER_SIZE %d GL_MAX_TEXTURE_SIZE %d GL_MAX_VIEWPORT_DIMS %d %d\n", rb, tex, vp[0],
          vp[1]);
   if (arg) {
      const int want = atoi(arg);

      bad += rb != want || tex < want || vp[0] != want || vp[1] != want;
   }
}

static const char *pattern_vs = "#version 300 es\n"
                                "in vec3 pos;\n"
                                "void main() { gl_Position = vec4(pos, 1.0); }\n";
static const char *pattern_fs =
   "#version 300 es\n"
   "precision highp float;\n"
   "precision highp int;\n"
   "uniform vec4 solid; /* a >= 0: this color, else the coordinate pattern */\n"
   "out vec4 o;\n"
   "void main() {\n"
   "   if (solid.a >= 0.0) { o = solid; return; }\n"
   "   uint x = uint(gl_FragCoord.x), y = uint(gl_FragCoord.y);\n"
   "   o = vec4(float(x & 255u), float(y & 255u), float((x >> 8u) | ((y >> 8u) << 4u)), 255.0) / 255.0;\n"
   "}\n";

static void
pattern_want(unsigned x, unsigned y, uint8_t *c)
{
   c[0] = x & R4_BYTE_MASK;
   c[1] = y & R4_BYTE_MASK;
   c[2] = ((x >> R4_BYTE_BITS) & R4_NIBBLE_MASK) | ((y >> R4_BYTE_BITS) & R4_NIBBLE_MASK) << R4_NIBBLE_BITS;
   c[3] = R4_BYTE_MASK;
}

static void
case_color(const char *arg, int clear_only, int no_depth)
{
   unsigned w, h;
   GLuint tex, rb, fb;
   struct r4_count c = {0};
   uint8_t *strip, want[R4_CHANNELS];

   if (!parse_size(arg, &w, &h)) {
      printf("color WxH\n");
      exit(2);
   }
   p_glGenTextures(1, &tex);
   p_glBindTexture(GL_TEXTURE_2D, tex);
   p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   p_glGenRenderbuffers(1, &rb);
   p_glGenFramebuffers(1, &fb);
   p_glBindFramebuffer(GL_FRAMEBUFFER, fb);
   p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
   if (!no_depth) {
      p_glBindRenderbuffer(GL_RENDERBUFFER, rb);
      p_glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, w, h);
      p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, rb);
   }
   gl_check("color set-up");
   if (!fbo_complete("color"))
      return;
   p_glViewport(0, 0, w, h);
   p_glClearColor(R4_CLEAR_R / R4_BYTE_MAX, R4_CLEAR_G / R4_BYTE_MAX, R4_CLEAR_B / R4_BYTE_MAX,
                  R4_CLEAR_A / R4_BYTE_MAX);
   p_glClearDepthf(1.0f);
   p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
   if (!clear_only) {
      GLuint prog = program(pattern_vs, pattern_fs);
      GLint solid = p_glGetUniformLocation(prog, "solid");

      p_glUseProgram(prog);
      if (!no_depth) {
         p_glEnable(GL_DEPTH_TEST);
         p_glDepthFunc(GL_LESS);
      }
      p_glUniform4f(solid, 0, 0, 0, -1);
      quad(-1, -1, 1, 1, 0.0f);
      p_glUniform4f(solid, 1, 0, 0, 1);
      if (!no_depth)
         quad(-1, -1, 1, 1, R4_RED_DEPTH);
      p_glUniform4f(solid, 0, 1, 0, 1);
      quad(0, 0, 1, 1, R4_GREEN_DEPTH);
   }
   gl_check("color draws");
   p_glFinish();
   strip = malloc((size_t)w * R4_STRIP_ROWS * R4_CHANNELS);
   if (!strip)
      exit(2);
   p_glPixelStorei(GL_PACK_ALIGNMENT, 1);
   for (unsigned y0 = 0; y0 < h; y0 += R4_STRIP_ROWS) {
      const unsigned rows = h - y0 < R4_STRIP_ROWS ? h - y0 : R4_STRIP_ROWS;

      p_glReadPixels(0, y0, w, rows, GL_RGBA, GL_UNSIGNED_BYTE, strip);
      for (unsigned r = 0; r < rows; r++)
         for (unsigned x = 0; x < w; x++) {
            const unsigned y = y0 + r;
            const uint8_t *got = strip + ((size_t)r * w + x) * R4_CHANNELS;

            if (clear_only) {
               want[0] = R4_CLEAR_R, want[1] = R4_CLEAR_G, want[2] = R4_CLEAR_B, want[3] = R4_CLEAR_A;
            } else if (x >= w / 2 && y >= h / 2) {
               want[0] = 0, want[1] = R4_BYTE_MASK, want[2] = 0, want[3] = R4_BYTE_MASK;
            } else {
               pattern_want(x, y, want);
            }
            if (memcmp(got, want, R4_CHANNELS))
               count_wrong(&c, w, h, x, y, got, want);
         }
   }
   free(strip);
   gl_check("color read-back");
   report(clear_only ? "clear" : "color", w, h, &c);
   p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
   p_glDeleteFramebuffers(1, &fb);
   p_glDeleteRenderbuffers(1, &rb);
   p_glDeleteTextures(1, &tex);
}

static const char *depth_fs = "#version 300 es\n"
                              "precision highp float;\n"
                              "out vec4 o;\n"
                              "void main() { o = vec4(1.0); }\n";
/* (the window's texture coordinates as a vertex attribute; depthu's form, a uniform offset, read every
 * window as the first one on the A31, 2026-12-28) */
static const char *sample_vs = "#version 300 es\n"
                               "in vec3 pos;\n"
                               "in vec2 tc;\n"
                               "out highp vec2 uv;\n"
                               "void main() { gl_Position = vec4(pos, 1.0); uv = tc; }\n";
static const char *sample_fs =
   "#version 300 es\n"
   "precision highp float;\n"
   "uniform highp sampler2D depth;\n"
   "in highp vec2 uv;\n"
   "out vec4 o;\n"
   "void main() {\n"
   "   float d = texture(depth, uv).r * 65535.0 + 0.5;\n"
   "   float hi = floor(d / 256.0);\n"
   "   o = vec4(hi, floor(d - hi * 256.0), 0.0, 255.0) / 255.0;\n"
   "}\n";

/* depthu's: the window's offset a uniform, changed between the windows' draws (each read back before
 * the next) */
static const char *sample_u_fs =
   "#version 300 es\n"
   "precision highp float;\n"
   "uniform highp sampler2D depth;\n"
   "uniform vec2 offset, size;\n"
   "out vec4 o;\n"
   "void main() {\n"
   "   float d = texture(depth, (offset + gl_FragCoord.xy) / size).r * 65535.0 + 0.5;\n"
   "   float hi = floor(d / 256.0);\n"
   "   o = vec4(hi, floor(d - hi * 256.0), 0.0, 255.0) / 255.0;\n"
   "}\n";

/* the window of the texture from (wx, wy), R4_WINDOW_PX a side, over the whole sampling target */
static void
sample_quad(unsigned wx, unsigned wy, unsigned w, unsigned h)
{
   const float u0 = (float)wx / w, v0 = (float)wy / h, u1 = (float)(wx + R4_WINDOW_PX) / w,
               v1 = (float)(wy + R4_WINDOW_PX) / h;
   const float v[] = {-1, -1, 0, 1, -1, 0, -1, 1, 0, 1, -1, 0, 1, 1, 0, -1, 1, 0};
   const float t[] = {u0, v0, u1, v0, u0, v1, u1, v0, u1, v1, u0, v1};

   p_glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, v);
   p_glEnableVertexAttribArray(0);
   p_glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 0, t);
   p_glEnableVertexAttribArray(1);
   p_glDrawArrays(GL_TRIANGLES, 0, 6);
}

static void
case_depth(const char *arg, int uniform_offset)
{
   unsigned w, h;
   GLuint dtex, ctex, dfb, cfb, prog;
   struct r4_count c = {0};
   uint8_t *win;

   if (!parse_size(arg, &w, &h)) {
      printf("depth WxH\n");
      exit(2);
   }
   p_glGenTextures(1, &dtex);
   p_glBindTexture(GL_TEXTURE_2D, dtex);
   p_glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT, w, h, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, NULL);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   p_glGenFramebuffers(1, &dfb);
   p_glBindFramebuffer(GL_FRAMEBUFFER, dfb);
   p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, dtex, 0);
   gl_check("depth set-up");
   if (!fbo_complete("depth"))
      return;
   p_glViewport(0, 0, w, h);
   p_glClearDepthf(1.0f);
   p_glClear(GL_DEPTH_BUFFER_BIT);
   prog = program(pattern_vs, depth_fs);
   p_glUseProgram(prog);
   p_glEnable(GL_DEPTH_TEST);
   p_glDepthFunc(GL_LESS);
   ramp_quad();
   p_glDisable(GL_DEPTH_TEST);
   gl_check("depth pass");

   /* the sampling pass, one window of the texture at a time */
   p_glGenTextures(1, &ctex);
   p_glBindTexture(GL_TEXTURE_2D, ctex);
   p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, R4_WINDOW_PX, R4_WINDOW_PX, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   p_glGenFramebuffers(1, &cfb);
   p_glBindFramebuffer(GL_FRAMEBUFFER, cfb);
   p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ctex, 0);
   if (!fbo_complete("sampling"))
      return;
   prog = uniform_offset ? program(pattern_vs, sample_u_fs) : program(sample_vs, sample_fs);
   p_glUseProgram(prog);
   p_glBindTexture(GL_TEXTURE_2D, dtex);
   p_glUniform1i(p_glGetUniformLocation(prog, "depth"), 0);
   if (uniform_offset)
      p_glUniform2f(p_glGetUniformLocation(prog, "size"), w, h);
   p_glViewport(0, 0, R4_WINDOW_PX, R4_WINDOW_PX);
   p_glPixelStorei(GL_PACK_ALIGNMENT, 1);
   win = malloc((size_t)R4_WINDOW_PX * R4_WINDOW_PX * R4_CHANNELS);
   if (!win)
      exit(2);
   for (unsigned wy = 0; wy < h; wy += R4_WINDOW_PX)
      for (unsigned wx = 0; wx < w; wx += R4_WINDOW_PX) {
         const unsigned ww = w - wx < R4_WINDOW_PX ? w - wx : R4_WINDOW_PX;
         const unsigned wh = h - wy < R4_WINDOW_PX ? h - wy : R4_WINDOW_PX;

         if (uniform_offset) {
            p_glUniform2f(p_glGetUniformLocation(prog, "offset"), wx, wy);
            quad(-1, -1, 1, 1, 0.0f);
         } else {
            sample_quad(wx, wy, w, h);
         }
         p_glReadPixels(0, 0, ww, wh, GL_RGBA, GL_UNSIGNED_BYTE, win);
         for (unsigned y = 0; y < wh; y++)
            for (unsigned x = 0; x < ww; x++) {
               const uint8_t *got = win + ((size_t)y * ww + x) * R4_CHANNELS;
               const unsigned tx = wx + x, ty = wy + y;
               const double d = ramp_depth((tx + 0.5f) / w, (ty + 0.5f) / h);
               const long want16 = (long)(d * R4_DEPTH_UNITS + 0.5);
               const long got16 = (long)got[0] << R4_BYTE_BITS | got[1];
               uint8_t want[R4_CHANNELS] = {(uint8_t)(want16 >> R4_BYTE_BITS), (uint8_t)(want16 & R4_BYTE_MASK),
                                            0, R4_BYTE_MASK};

               if (labs(got16 - want16) > R4_DEPTH_SLACK)
                  count_wrong(&c, w, h, tx, ty, got, want);
            }
      }
   free(win);
   gl_check("depth sampling");
   report("depth", w, h, &c);
   p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
   p_glDeleteFramebuffers(1, &cfb);
   p_glDeleteFramebuffers(1, &dfb);
   p_glDeleteTextures(1, &ctex);
   p_glDeleteTextures(1, &dtex);
}

int
main(int argc, char **argv)
{
   const char *c = argc > 1 ? argv[1] : "limits";
   const char *a = argc > 2 ? argv[2] : NULL;

   if (!context())
      return 2;
   printf("GL_RENDERER %s\n", (const char *)p_glGetString(GL_RENDERER));
   if (!strcmp(c, "limits"))
      case_limits(a);
   else if (!strcmp(c, "color"))
      case_color(a, 0, 0);
   else if (!strcmp(c, "color0"))
      case_color(a, 0, 1);
   else if (!strcmp(c, "clear"))
      case_color(a, 1, 0);
   else if (!strcmp(c, "depth"))
      case_depth(a, 0);
   else if (!strcmp(c, "depthu"))
      case_depth(a, 1);
   else {
      printf("cases: limits [N], color WxH, color0 WxH, clear WxH, depth WxH, depthu WxH\n");
      return 2;
   }
   gl_check("the end");
   printf("RESULT %s %s: %s\n", c, a ? a : "", bad ? "FAIL" : "PASS");
   return bad ? 1 : 0;
}
