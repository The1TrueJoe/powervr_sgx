/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_tex4k_544: textures past 2048 texels a side (up to 4096, T1's 12 bits) sampled by the SGX544,
 * which renders into nothing past 2048. A surfaceless EGL context, desktop OpenGL 2.1, or OpenGL ES 2
 * for a case whose name starts with "es" (a compositor's calls: GL_BGRA_EXT, GL_UNPACK_ROW_LENGTH_EXT).
 * One case a run:
 *
 *   limits      GL_MAX_TEXTURE_SIZE 4096, GL_MAX_RENDERBUFFER_SIZE and GL_MAX_VIEWPORT_DIMS 2048; a 4096
 *               renderbuffer refused (GL_INVALID_VALUE); a framebuffer of a 4096 x 16 texture incomplete,
 *               of a 2048 x 16 one complete; level 1 (2048 x 8) of a 4096 x 16 mipmap complete, cleared
 *               and drawn into, read back
 *   WxH         a BGRA texture of W x H (2486x1594, 4096x16, 16x4096, 4096x4096), each texel its own
 *               coordinates, sampled one texel a pixel into targets of at most 1024 x 1024 and read
 *               back: every texel, NEAREST, clamped (sampled where its rows lie) and repeated one period
 *               on (its twiddled copy); then a sub-image across x 2048 and the rows around 1024, from a
 *               wider client array (GL_UNPACK_ROW_LENGTH, SKIP_PIXELS, SKIP_ROWS), between a draw that
 *               must see the old texels and one that must see the new ones; every texel again
 *   laWxH       the same of a GL_LUMINANCE_ALPHA texture (no render target: twiddled in its own memory)
 *   mipWxH      a BGRA mipmap of every level to 1 x 1 (13 for 4096), each level its own coordinates and
 *               level, every texel of every level read at its own level of detail
 *   esWxH       WxH in OpenGL ES 2 as a compositor makes it: glTexImage2D(GL_BGRA_EXT) with no data, then
 *               the image as sub-images; and a mediump program as well
 *
 * A texel of a BGRA image holds R = x & 0xff, G = y & 0xff, B = x >> 8 | y >> 8 << 4 and A from the
 * level, so a wrong texel says which one it was: each check prints its count of wrong texels, the
 * first few with the texel they came from, how many fall past 2048 on each axis, and the commonest
 * offset between the texel wanted and the one read (the probe: "got = want - 2048,0" is a top bit
 * the sampler drops). A texture GL_OUT_OF_MEMORY refuses is skipped and said.
 *
 * Prints one RESULT line; exit 0 when every texel is right and no GL error was raised.
 *
 * Build (armhf, musl, against an -Dopengl=true Mesa):
 *   zig cc -target arm-linux-musleabihf -mcpu=cortex_a8 -O2 \
 *     -I<mesa armhf install>/usr/include mesa/tests/sgx_tex4k_544.c \
 *     -L<mesa armhf install>/usr/lib -lEGL -o sgx_tex4k_544
 * Run with EGL_PLATFORM=surfaceless:
 *   sgx_tex4k_544 CASE
 */

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define T4_EGL_PLATFORM_SURFACELESS 0x31DD /* EGL_PLATFORM_SURFACELESS_MESA */
#define T4_PBUFFER_PX     16
#define T4_CHANNELS       4
#define T4_TILE_MAX_PX    1024u /* a target's side: under the 2048 a render target may have */
#define T4_TEX_MAX        4096  /* what GL_MAX_TEXTURE_SIZE must say */
#define T4_RT_MAX         2048  /* GL_MAX_RENDERBUFFER_SIZE and GL_MAX_VIEWPORT_DIMS */
#define T4_TOP_BIT_PX     2048u /* the old limit: each side's top bit past it */
#define T4_THIN_PX        16
#define T4_LEVELS_MAX     13
#define T4_WRONG_SHOWN    4     /* wrong texels printed a check */
#define T4_OFFSETS_KEPT   8     /* offsets between wanted and read texels counted a check */
/* the pattern: R x's low byte, G y's, B x's high nibble and y's above it, A the level */
#define T4_BYTE_MASK      0xffu
#define T4_BYTE_BITS      8
#define T4_NIBBLE_MASK    0xfu
#define T4_NIBBLE_BITS    4
#define T4_ALPHA_TOP      0xffu
#define T4_ALPHA_LEVEL_STEP 16u
/* the sub-image: its texels' red inverted and alpha this */
#define T4_SUB_ALPHA      0x80u
#define T4_SUB_W          300u
#define T4_SUB_H          400u
#define T4_SUB_BEFORE_PX  48u /* how far before 2048 (or a quarter in) it starts */
#define T4_SUB_ROWS_AT    1024u
#define T4_CLIENT_EXTRA_PX 64u /* the client array's rows are this much wider than the box */
/* the luminance-alpha pattern: both bytes mixed with both high parts, so a dropped top bit shows */
#define T4_LA_MIX_XL      7u
#define T4_LA_MIX_YL      13u
#define T4_LA_MIX_YA      11u
#define T4_LA_MIX_XA      3u
#define T4_LA_BYTES       2
/* GL_EXT_texture_format_BGRA8888 and GL_EXT_unpack_subimage (the desktop values) */
#define T4_GL_BGRA_EXT    0x80E1
#define T4_UNPACK_ROW_LENGTH_EXT  0x0CF2
#define T4_UNPACK_SKIP_ROWS_EXT   0x0CF3
#define T4_UNPACK_SKIP_PIXELS_EXT 0x0CF4

#define T4_FUNCS(X)                                                                            \
   X(const GLubyte *, glGetString, (GLenum))                                                   \
   X(GLenum, glGetError, (void))                                                               \
   X(void, glGetIntegerv, (GLenum, GLint *))                                                   \
   X(void, glViewport, (GLint, GLint, GLsizei, GLsizei))                                       \
   X(void, glClearColor, (GLfloat, GLfloat, GLfloat, GLfloat))                                 \
   X(void, glClear, (GLbitfield))                                                              \
   X(void, glFinish, (void))                                                                   \
   X(void, glReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *))             \
   X(void, glPixelStorei, (GLenum, GLint))                                                     \
   X(void, glGenTextures, (GLsizei, GLuint *))                                                 \
   X(void, glDeleteTextures, (GLsizei, const GLuint *))                                        \
   X(void, glBindTexture, (GLenum, GLuint))                                                    \
   X(void, glTexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum,       \
                          const void *))                                                       \
   X(void, glTexSubImage2D, (GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum,    \
                             const void *))                                                    \
   X(void, glTexParameteri, (GLenum, GLenum, GLint))                                           \
   X(void, glGenFramebuffers, (GLsizei, GLuint *))                                             \
   X(void, glDeleteFramebuffers, (GLsizei, const GLuint *))                                    \
   X(void, glBindFramebuffer, (GLenum, GLuint))                                                \
   X(void, glFramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint))                    \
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
   X(void, glVertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *))   \
   X(void, glEnableVertexAttribArray, (GLuint))                                                \
   X(void, glDrawArrays, (GLenum, GLint, GLsizei))

#define T4_DECL(ret, name, args) static ret(*p_##name) args;
T4_FUNCS(T4_DECL)

static int es;        /* an OpenGL ES 2 context */
static int bad;       /* wrong texels and failed checks */
static unsigned char *px; /* a target's read-back */

static void
load_funcs(void)
{
#define T4_LOAD(ret, name, args)                                                               \
   p_##name = (ret(*) args)eglGetProcAddress(#name);                                           \
   if (!p_##name) {                                                                            \
      fprintf(stderr, "no %s\n", #name);                                                       \
      exit(2);                                                                                 \
   }
   T4_FUNCS(T4_LOAD)
}

static int
context(void)
{
   PFNEGLGETPLATFORMDISPLAYEXTPROC gpd =
      (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
   EGLDisplay dpy = gpd ? gpd(T4_EGL_PLATFORM_SURFACELESS, EGL_DEFAULT_DISPLAY, NULL) : EGL_NO_DISPLAY;
   const EGLint cfg_attr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                              es ? EGL_OPENGL_ES2_BIT : EGL_OPENGL_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                              EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
   const EGLint pb_attr[] = {EGL_WIDTH, T4_PBUFFER_PX, EGL_HEIGHT, T4_PBUFFER_PX, EGL_NONE};
   const EGLint es2_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   EGLConfig cfg;
   EGLint n = 0;

   if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, NULL, NULL) ||
       !eglBindAPI(es ? EGL_OPENGL_ES_API : EGL_OPENGL_API) || !eglChooseConfig(dpy, cfg_attr, &cfg, 1, &n) ||
       !n) {
      fprintf(stderr, "no surfaceless config\n");
      return 0;
   }
   EGLSurface s = eglCreatePbufferSurface(dpy, cfg, pb_attr);
   EGLContext c = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, es ? es2_attr : NULL);

   if (s == EGL_NO_SURFACE || c == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, s, s, c)) {
      fprintf(stderr, "no GL context (0x%x)\n", eglGetError());
      return 0;
   }
   load_funcs();
   return 1;
}

static int
has_ext(const char *name)
{
   const char *ext = (const char *)p_glGetString(GL_EXTENSIONS);
   size_t l = strlen(name);

   for (const char *p = ext ? strstr(ext, name) : NULL; p; p = strstr(p + l, name))
      if ((p == ext || p[-1] == ' ') && (!p[l] || p[l] == ' '))
         return 1;
   return 0;
}

/* ---- the patterns ---- */

enum t4_kind { T4_BGRA, T4_LA };

/* what texel (x, y) of a level holds, as the sampler returns it (R, G, B, A); sub: the sub-image's */
static void
texel(enum t4_kind k, unsigned level, unsigned x, unsigned y, int sub, unsigned char out[T4_CHANNELS])
{
   const unsigned xh = x >> T4_BYTE_BITS, yh = y >> T4_BYTE_BITS;

   if (k == T4_LA) {
      unsigned char l = (unsigned char)(x + T4_LA_MIX_XL * xh + T4_LA_MIX_YL * yh);
      unsigned char a = (unsigned char)(y + T4_LA_MIX_YA * yh + T4_LA_MIX_XA * xh);

      if (sub)
         l = (unsigned char)~l, a = T4_SUB_ALPHA;
      out[0] = out[1] = out[2] = l;
      out[3] = a;
      return;
   }
   out[0] = (unsigned char)(x & T4_BYTE_MASK);
   out[1] = (unsigned char)(y & T4_BYTE_MASK);
   out[2] = (unsigned char)((xh & T4_NIBBLE_MASK) | (yh & T4_NIBBLE_MASK) << T4_NIBBLE_BITS);
   out[3] = (unsigned char)(T4_ALPHA_TOP - T4_ALPHA_LEVEL_STEP * level);
   if (sub)
      out[0] = (unsigned char)~out[0], out[3] = T4_SUB_ALPHA;
}

/* the texel a BGRA read came from, from its bytes (R, G, B, A) */
static void
texel_of(const unsigned char *p, int *x, int *y)
{
   *x = p[0] | (p[2] & T4_NIBBLE_MASK) << T4_BYTE_BITS;
   *y = p[1] | (p[2] >> T4_NIBBLE_BITS) << T4_BYTE_BITS;
}

static unsigned
texel_bytes(enum t4_kind k)
{
   return k == T4_LA ? T4_LA_BYTES : T4_CHANNELS;
}

/* the rows of the box x0..x0+w, y0..y0+h of a level in memory order, rows stride texels apart */
static void
fill(enum t4_kind k, unsigned level, unsigned x0, unsigned y0, unsigned w, unsigned h, int sub,
     unsigned char *mem, unsigned stride)
{
   const unsigned tb = texel_bytes(k);

   for (unsigned y = 0; y < h; y++) {
      unsigned char *row = mem + (size_t)y * stride * tb;

      for (unsigned x = 0; x < w; x++) {
         unsigned char t[T4_CHANNELS];

         texel(k, level, x0 + x, y0 + y, sub, t);
         if (k == T4_LA) {
            row[x * tb] = t[0];
            row[x * tb + 1] = t[3];
         } else { /* B, G, R, A in memory */
            row[x * tb] = t[2];
            row[x * tb + 1] = t[1];
            row[x * tb + 2] = t[0];
            row[x * tb + 3] = t[3];
         }
      }
   }
}

/* ---- drawing ---- */

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = p_glCreateShader(type);
   GLint ok = 0;
   char log[512];

   p_glShaderSource(s, 1, &src, NULL);
   p_glCompileShader(s);
   p_glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      p_glGetShaderInfoLog(s, sizeof(log), NULL, log);
      printf("compile: %s\n", log);
      bad++;
   }
   return s;
}

/* a program that writes what it samples at its coordinate; mediump: a compositor's precision */
static GLuint
program(int mediump)
{
   static const char *vs = "attribute vec2 pos;\n"
                           "attribute vec2 tc;\n"
                           "varying vec2 v;\n"
                           "void main() { v = tc; gl_Position = vec4(pos, 0.0, 1.0); }\n";
   const char *fs = mediump ? "#ifdef GL_ES\nprecision mediump float;\n#endif\n"
                              "uniform sampler2D s;\nvarying vec2 v;\n"
                              "void main() { gl_FragColor = texture2D(s, v); }\n"
                            : "#ifdef GL_ES\nprecision highp float;\n#endif\n"
                              "uniform sampler2D s;\nvarying vec2 v;\n"
                              "void main() { gl_FragColor = texture2D(s, v); }\n";
   GLuint p = p_glCreateProgram();
   GLint ok = 0;
   char log[512];

   p_glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
   p_glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   p_glBindAttribLocation(p, 0, "pos");
   p_glBindAttribLocation(p, 1, "tc");
   p_glLinkProgram(p);
   p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      p_glGetProgramInfoLog(p, sizeof(log), NULL, log);
      printf("link: %s\n", log);
      bad++;
      return 0;
   }
   p_glUseProgram(p);
   p_glUniform1i(p_glGetUniformLocation(p, "s"), 0);
   return p;
}

/* a target of w x h (an RGBA texture's framebuffer); 0 if it is not complete */
static GLuint
target(unsigned w, unsigned h, GLuint *tex)
{
   GLuint fb;

   p_glGenTextures(1, tex);
   p_glBindTexture(GL_TEXTURE_2D, *tex);
   p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   p_glGenFramebuffers(1, &fb);
   p_glBindFramebuffer(GL_FRAMEBUFFER, fb);
   p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, *tex, 0);
   if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      printf("a %u x %u target is not complete\n", w, h);
      bad++;
      return 0;
   }
   return fb;
}

/* the texels x0..x0+w, y0..y0+h of a level lw x lh, one a pixel, into the bound w x h target, from
 * the texture on unit 0; period: how many whole periods on the coordinates are (a repeat's) */
static void
draw_box(unsigned lw, unsigned lh, unsigned x0, unsigned y0, unsigned w, unsigned h, float period)
{
   const float u0 = (float)x0 / lw + period, u1 = (float)(x0 + w) / lw + period;
   const float v0 = (float)y0 / lh + period, v1 = (float)(y0 + h) / lh + period;
   const float pos[8] = {-1, -1, 1, -1, -1, 1, 1, 1};
   const float tc[8] = {u0, v0, u1, v0, u0, v1, u1, v1};

   p_glViewport(0, 0, w, h);
   p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, pos);
   p_glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 0, tc);
   p_glEnableVertexAttribArray(0);
   p_glEnableVertexAttribArray(1);
   p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

/* one check's tally */
struct tally {
   unsigned long texels, wrong, past_x, past_y;
   unsigned long drop_x, drop_y; /* read the texel 2048 before on that axis: its top bit dropped */
   unsigned shown;
   struct {
      int dx, dy;
      unsigned long n;
   } off[T4_OFFSETS_KEPT];
   unsigned n_off;
};

static void
tally_wrong(struct tally *t, enum t4_kind k, unsigned level, unsigned x, unsigned y, const unsigned char *got,
            const unsigned char *want)
{
   t->wrong++;
   t->past_x += x >= T4_TOP_BIT_PX;
   t->past_y += y >= T4_TOP_BIT_PX;
   if (k != T4_BGRA) {
      if (t->shown++ < T4_WRONG_SHOWN)
         printf("  level %u texel (%u,%u): %02x %02x %02x %02x, want %02x %02x %02x %02x\n", level, x, y, got[0],
                got[1], got[2], got[3], want[0], want[1], want[2], want[3]);
      return;
   }
   int gx, gy;

   texel_of(got, &gx, &gy);
   t->drop_x += x >= T4_TOP_BIT_PX && gx == (int)(x - T4_TOP_BIT_PX) && gy == (int)y;
   t->drop_y += y >= T4_TOP_BIT_PX && gy == (int)(y - T4_TOP_BIT_PX) && gx == (int)x;
   if (t->shown++ < T4_WRONG_SHOWN)
      printf("  level %u texel (%u,%u): read (%d,%d) level %d (%02x %02x %02x %02x), want %02x %02x %02x %02x\n",
             level, x, y, gx, gy, (int)(T4_ALPHA_TOP - got[3]) / (int)T4_ALPHA_LEVEL_STEP, got[0], got[1],
             got[2], got[3], want[0], want[1], want[2], want[3]);
   for (unsigned i = 0; i < t->n_off; i++)
      if (t->off[i].dx == gx - (int)x && t->off[i].dy == gy - (int)y) {
         t->off[i].n++;
         return;
      }
   if (t->n_off < T4_OFFSETS_KEPT)
      t->off[t->n_off].dx = gx - (int)x, t->off[t->n_off].dy = gy - (int)y, t->off[t->n_off++].n = 1;
}

static void
tally_print(const char *what, const struct tally *t)
{
   unsigned best = 0;

   for (unsigned i = 1; i < t->n_off; i++)
      if (t->off[i].n > t->off[best].n)
         best = i;
   if (!t->wrong) {
      printf("CHECK %s: %lu texels, 0 wrong\n", what, t->texels);
      return;
   }
   printf("CHECK %s: %lu texels, %lu WRONG (%lu past x 2048, %lu past y 2048)", what, t->texels, t->wrong,
          t->past_x, t->past_y);
   if (t->n_off)
      printf(", commonest: read = want %+d,%+d (%lu)", t->off[best].dx, t->off[best].dy, t->off[best].n);
   if (t->drop_x || t->drop_y)
      printf(", TOP BIT DROPPED: x %lu, y %lu", t->drop_x, t->drop_y);
   printf("\n");
   bad++;
}

/* the read-back of a w x h target holding texels x0.., y0.. of level: each against the pattern, the
 * sub-image's where sub_w is not 0 */
static void
check_box(struct tally *t, enum t4_kind k, unsigned level, unsigned x0, unsigned y0, unsigned w, unsigned h,
          unsigned sx0, unsigned sy0, unsigned sub_w, unsigned sub_h)
{
   p_glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (unsigned y = 0; y < h; y++)
      for (unsigned x = 0; x < w; x++) {
         const unsigned tx = x0 + x, ty = y0 + y;
         const int sub = sub_w && tx >= sx0 && tx < sx0 + sub_w && ty >= sy0 && ty < sy0 + sub_h;
         const unsigned char *got = px + ((size_t)y * w + x) * T4_CHANNELS;
         unsigned char want[T4_CHANNELS];

         texel(k, level, tx, ty, sub, want);
         t->texels++;
         if (memcmp(got, want, T4_CHANNELS))
            tally_wrong(t, k, level, tx, ty, got, want);
      }
}

/* every texel of a level lw x lh of the bound texture, through the bound target fbw x fbh */
static void
check_level(const char *what, enum t4_kind k, unsigned level, unsigned lw, unsigned lh, float period,
            unsigned sx0, unsigned sy0, unsigned sub_w, unsigned sub_h, GLuint tex, GLuint fb, unsigned fbw,
            unsigned fbh)
{
   struct tally t = {0};

   for (unsigned y0 = 0; y0 < lh; y0 += fbh)
      for (unsigned x0 = 0; x0 < lw; x0 += fbw) {
         const unsigned w = lw - x0 < fbw ? lw - x0 : fbw, h = lh - y0 < fbh ? lh - y0 : fbh;

         p_glBindFramebuffer(GL_FRAMEBUFFER, fb);
         p_glBindTexture(GL_TEXTURE_2D, tex);
         p_glClearColor(0, 0, 0, 0);
         p_glClear(GL_COLOR_BUFFER_BIT);
         draw_box(lw, lh, x0, y0, w, h, period);
         check_box(&t, k, level, x0, y0, w, h, sx0, sy0, sub_w, sub_h);
      }
   tally_print(what, &t);
}

static void
wraps(GLenum wrap, GLenum min_filter)
{
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, min_filter);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
}

/* glTexImage2D of a level, said and 0 if out of memory */
static int
upload(enum t4_kind k, unsigned level, unsigned w, unsigned h, const void *data)
{
   const GLenum fmt = k == T4_LA ? GL_LUMINANCE_ALPHA : es ? T4_GL_BGRA_EXT : GL_BGRA;
   const GLint ifmt = k == T4_LA ? GL_LUMINANCE_ALPHA : es ? T4_GL_BGRA_EXT : GL_RGBA8;
   GLenum e;

   p_glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
   p_glTexImage2D(GL_TEXTURE_2D, level, ifmt, w, h, 0, fmt, GL_UNSIGNED_BYTE, data);
   e = p_glGetError();
   if (e == GL_OUT_OF_MEMORY) {
      printf("SKIP %u x %u level %u: GL_OUT_OF_MEMORY\n", w, h, level);
      return 0;
   }
   if (e != GL_NO_ERROR) {
      printf("glTexImage2D %u x %u level %u: GL error 0x%x\n", w, h, level, e);
      bad++;
      return 0;
   }
   return 1;
}

/* the sub-image of level 0, from a client array wider than it (row length, skipped pixels and rows) */
static void
sub_image(enum t4_kind k, unsigned sx0, unsigned sy0, unsigned sw, unsigned sh)
{
   const unsigned tb = texel_bytes(k), skip = T4_CLIENT_EXTRA_PX / 2;
   const unsigned row = sw + T4_CLIENT_EXTRA_PX;
   unsigned char *client = calloc((size_t)row * (sh + skip) * tb, 1);
   const GLenum fmt = k == T4_LA ? GL_LUMINANCE_ALPHA : es ? T4_GL_BGRA_EXT : GL_BGRA;

   if (!client) {
      printf("no memory for the sub-image\n");
      bad++;
      return;
   }
   fill(k, 0, sx0, sy0, sw, sh, 1, client + ((size_t)skip * row + skip) * tb, row);
   p_glPixelStorei(T4_UNPACK_ROW_LENGTH_EXT, row);
   p_glPixelStorei(T4_UNPACK_SKIP_PIXELS_EXT, skip);
   p_glPixelStorei(T4_UNPACK_SKIP_ROWS_EXT, skip);
   p_glTexSubImage2D(GL_TEXTURE_2D, 0, sx0, sy0, sw, sh, fmt, GL_UNSIGNED_BYTE, client);
   p_glPixelStorei(T4_UNPACK_ROW_LENGTH_EXT, 0);
   p_glPixelStorei(T4_UNPACK_SKIP_PIXELS_EXT, 0);
   p_glPixelStorei(T4_UNPACK_SKIP_ROWS_EXT, 0);
   free(client);
}

static unsigned
tile_side(unsigned n)
{
   return n < T4_TILE_MAX_PX ? n : T4_TILE_MAX_PX;
}

/* where a w-wide side's sub-image starts: before its top bit's texel, or a quarter in */
static unsigned
sub_start(unsigned n, unsigned at, unsigned span)
{
   unsigned s = n > at ? at - T4_SUB_BEFORE_PX : n / 4;

   return s + span > n ? (n > span ? n - span : 0) : s;
}

static int
case_size(enum t4_kind k, unsigned w, unsigned h)
{
   const unsigned fbw = tile_side(w), fbh = tile_side(h);
   const unsigned sw = w < T4_SUB_W ? w : T4_SUB_W, sh = h < T4_SUB_H ? h : T4_SUB_H;
   const unsigned sx0 = sub_start(w, T4_TOP_BIT_PX, sw), sy0 = sub_start(h, T4_SUB_ROWS_AT, sh);
   /* (OpenGL ES 2 repeats an NPOT texture with GL_OES_texture_npot only) */
   const int repeat = !es || ((w & (w - 1)) == 0 && (h & (h - 1)) == 0) || has_ext("GL_OES_texture_npot");
   unsigned char *mem;
   GLuint tex, fbt, fb, fbt2, fb2;
   char what[96];

   if (!program(0))
      return 0;
   fb = target(fbw, fbh, &fbt);
   fb2 = target(fbw, fbh, &fbt2);
   if (!fb || !fb2)
      return 0;
   p_glGenTextures(1, &tex);
   p_glBindTexture(GL_TEXTURE_2D, tex);
   wraps(GL_CLAMP_TO_EDGE, GL_NEAREST);
   if (es && k == T4_BGRA) {
      /* a compositor's: the storage first, then the image as sub-images (whole rows here) */
      if (!upload(k, 0, w, h, NULL))
         return !bad;
      mem = malloc((size_t)w * h * texel_bytes(k));
      if (!mem) {
         printf("SKIP %u x %u: no client memory\n", w, h);
         return 1;
      }
      fill(k, 0, 0, 0, w, h, 0, mem, w);
      p_glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
      p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h / 2, T4_GL_BGRA_EXT, GL_UNSIGNED_BYTE, mem);
      p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, h / 2, w, h - h / 2, T4_GL_BGRA_EXT, GL_UNSIGNED_BYTE,
                        mem + (size_t)w * (h / 2) * texel_bytes(k));
   } else {
      mem = malloc((size_t)w * h * texel_bytes(k));
      if (!mem) {
         printf("SKIP %u x %u: no client memory\n", w, h);
         return 1;
      }
      fill(k, 0, 0, 0, w, h, 0, mem, w);
      if (!upload(k, 0, w, h, mem)) {
         free(mem);
         return !bad;
      }
   }
   free(mem);
   printf("%s %u x %u: sub-image %u,%u %u x %u, targets %u x %u\n", k == T4_LA ? "luminance-alpha" : "BGRA", w,
          h, sx0, sy0, sw, sh, fbw, fbh);

   snprintf(what, sizeof(what), "%ux%u clamp", w, h);
   check_level(what, k, 0, w, h, 0.0f, 0, 0, 0, 0, tex, fb, fbw, fbh);
   if (repeat) {
      wraps(GL_REPEAT, GL_NEAREST);
      snprintf(what, sizeof(what), "%ux%u repeat", w, h);
      check_level(what, k, 0, w, h, 1.0f, 0, 0, 0, 0, tex, fb, fbw, fbh);
      wraps(GL_CLAMP_TO_EDGE, GL_NEAREST);
   }

   /* a draw of the box before the sub-image and one after, neither read back in between */
   {
      const unsigned bw = sw < fbw ? sw : fbw, bh = sh < fbh ? sh : fbh;
      struct tally before = {0}, after = {0};

      p_glBindFramebuffer(GL_FRAMEBUFFER, fb);
      p_glClear(GL_COLOR_BUFFER_BIT);
      draw_box(w, h, sx0, sy0, bw, bh, 0.0f);
      sub_image(k, sx0, sy0, sw, sh);
      p_glBindFramebuffer(GL_FRAMEBUFFER, fb2);
      p_glClear(GL_COLOR_BUFFER_BIT);
      draw_box(w, h, sx0, sy0, bw, bh, 0.0f);
      p_glBindFramebuffer(GL_FRAMEBUFFER, fb);
      check_box(&before, k, 0, sx0, sy0, bw, bh, 0, 0, 0, 0);
      snprintf(what, sizeof(what), "%ux%u drawn before the sub-image", w, h);
      tally_print(what, &before);
      p_glBindFramebuffer(GL_FRAMEBUFFER, fb2);
      check_box(&after, k, 0, sx0, sy0, bw, bh, sx0, sy0, sw, sh);
      snprintf(what, sizeof(what), "%ux%u drawn after it", w, h);
      tally_print(what, &after);
   }
   snprintf(what, sizeof(what), "%ux%u clamp, sub-image", w, h);
   check_level(what, k, 0, w, h, 0.0f, sx0, sy0, sw, sh, tex, fb, fbw, fbh);
   if (repeat) {
      wraps(GL_REPEAT, GL_NEAREST);
      snprintf(what, sizeof(what), "%ux%u repeat, sub-image", w, h);
      check_level(what, k, 0, w, h, 1.0f, sx0, sy0, sw, sh, tex, fb, fbw, fbh);
      wraps(GL_CLAMP_TO_EDGE, GL_NEAREST);
   }
   if (es && program(1)) {
      snprintf(what, sizeof(what), "%ux%u clamp, sub-image, mediump", w, h);
      check_level(what, k, 0, w, h, 0.0f, sx0, sy0, sw, sh, tex, fb, fbw, fbh);
   }
   p_glDeleteTextures(1, &tex);
   p_glDeleteFramebuffers(1, &fb);
   p_glDeleteFramebuffers(1, &fb2);
   p_glDeleteTextures(1, &fbt);
   p_glDeleteTextures(1, &fbt2);
   return 1;
}

static unsigned
minify(unsigned n, unsigned l)
{
   return n >> l ? n >> l : 1;
}

static int
case_mip(enum t4_kind k, unsigned w, unsigned h)
{
   const unsigned fbw = tile_side(w), fbh = tile_side(h);
   unsigned levels = 1;
   GLuint tex, fbt, fb;
   char what[96];

   while (minify(w, levels - 1) > 1 || minify(h, levels - 1) > 1)
      levels++;
   if (!program(0))
      return 0;
   fb = target(fbw, fbh, &fbt);
   if (!fb)
      return 0;
   p_glGenTextures(1, &tex);
   p_glBindTexture(GL_TEXTURE_2D, tex);
   wraps(GL_CLAMP_TO_EDGE, GL_NEAREST_MIPMAP_NEAREST);
   for (unsigned l = 0; l < levels; l++) {
      const unsigned lw = minify(w, l), lh = minify(h, l);
      unsigned char *mem = malloc((size_t)lw * lh * texel_bytes(k));

      if (!mem) {
         printf("SKIP %u x %u: no client memory\n", w, h);
         return 1;
      }
      fill(k, l, 0, 0, lw, lh, 0, mem, lw);
      if (!upload(k, l, lw, lh, mem)) {
         free(mem);
         return !bad;
      }
      free(mem);
   }
   printf("%s mipmap %u x %u: %u levels\n", k == T4_LA ? "luminance-alpha" : "BGRA", w, h, levels);
   for (unsigned l = 0; l < levels; l++) {
      snprintf(what, sizeof(what), "%ux%u level %u", w, h, l);
      check_level(what, k, l, minify(w, l), minify(h, l), 0.0f, 0, 0, 0, 0, tex, fb, fbw, fbh);
   }
   p_glDeleteTextures(1, &tex);
   p_glDeleteFramebuffers(1, &fb);
   p_glDeleteTextures(1, &fbt);
   return 1;
}

static void
expect_int(const char *what, GLenum pname, int want)
{
   GLint v[2] = {0, 0};

   p_glGetIntegerv(pname, v);
   printf("%s %d", what, v[0]);
   if (v[0] != want) {
      printf(" WRONG, want %d", want);
      bad++;
   }
   printf("\n");
}

static GLenum
fb_status(GLuint tex, unsigned level)
{
   GLuint fb;
   GLenum s;

   p_glGenFramebuffers(1, &fb);
   p_glBindFramebuffer(GL_FRAMEBUFFER, fb);
   p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, level);
   s = p_glCheckFramebufferStatus(GL_FRAMEBUFFER);
   p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
   p_glDeleteFramebuffers(1, &fb);
   return s;
}

static int
case_limits(void)
{
   GLuint rb, big, small, mip;
   GLenum e, s;
   unsigned levels = 0;

   expect_int("GL_MAX_TEXTURE_SIZE", GL_MAX_TEXTURE_SIZE, T4_TEX_MAX);
   expect_int("GL_MAX_RENDERBUFFER_SIZE", GL_MAX_RENDERBUFFER_SIZE, T4_RT_MAX);
   expect_int("GL_MAX_VIEWPORT_DIMS", GL_MAX_VIEWPORT_DIMS, T4_RT_MAX);
   while (p_glGetError() != GL_NO_ERROR)
      ;
   p_glGenRenderbuffers(1, &rb);
   p_glBindRenderbuffer(GL_RENDERBUFFER, rb);
   p_glRenderbufferStorage(GL_RENDERBUFFER, es ? GL_RGB565 : GL_RGBA8, T4_TEX_MAX, T4_THIN_PX);
   e = p_glGetError();
   printf("a 4096 x 16 renderbuffer: GL error 0x%x%s\n", e, e == GL_INVALID_VALUE ? "" : " WRONG, want 0x501");
   bad += e != GL_INVALID_VALUE;
   p_glDeleteRenderbuffers(1, &rb);

   p_glGenTextures(1, &big);
   p_glBindTexture(GL_TEXTURE_2D, big);
   wraps(GL_CLAMP_TO_EDGE, GL_NEAREST);
   if (!upload(T4_BGRA, 0, T4_TEX_MAX, T4_THIN_PX, NULL))
      return 0;
   s = fb_status(big, 0);
   printf("a 4096 x 16 texture's framebuffer: 0x%x%s\n", s, s != GL_FRAMEBUFFER_COMPLETE ? "" : " WRONG, complete");
   bad += s == GL_FRAMEBUFFER_COMPLETE;
   p_glGenTextures(1, &small);
   p_glBindTexture(GL_TEXTURE_2D, small);
   if (!upload(T4_BGRA, 0, T4_RT_MAX, T4_THIN_PX, NULL))
      return 0;
   s = fb_status(small, 0);
   printf("a 2048 x 16 texture's framebuffer: 0x%x%s\n", s, s == GL_FRAMEBUFFER_COMPLETE ? "" : " WRONG");
   bad += s != GL_FRAMEBUFFER_COMPLETE;

   /* level 1 of a 4096 x 16 mipmap: complete, cleared and drawn into, read back */
   p_glGenTextures(1, &mip);
   p_glBindTexture(GL_TEXTURE_2D, mip);
   wraps(GL_CLAMP_TO_EDGE, GL_NEAREST_MIPMAP_NEAREST);
   for (levels = 0; !levels || minify(T4_TEX_MAX, levels - 1) > 1 || minify(T4_THIN_PX, levels - 1) > 1; levels++)
      if (!upload(T4_BGRA, levels, minify(T4_TEX_MAX, levels), minify(T4_THIN_PX, levels), NULL))
         return 0;
   s = fb_status(mip, 1);
   printf("level 1 (2048 x 8) of a 4096 x 16 mipmap: 0x%x%s\n", s, s == GL_FRAMEBUFFER_COMPLETE ? "" : " WRONG");
   bad += s != GL_FRAMEBUFFER_COMPLETE;
   if (s == GL_FRAMEBUFFER_COMPLETE) {
      const unsigned w = T4_RT_MAX, h = T4_THIN_PX / 2;
      GLuint fb, src;
      struct tally t = {0};
      unsigned char *mem = malloc((size_t)w * h * T4_CHANNELS);

      if (!mem || !program(0))
         return 0;
      /* drawn from a texture of the pattern, then read back */
      fill(T4_BGRA, 1, 0, 0, w, h, 0, mem, w);
      p_glGenTextures(1, &src);
      p_glBindTexture(GL_TEXTURE_2D, src);
      wraps(GL_CLAMP_TO_EDGE, GL_NEAREST);
      upload(T4_BGRA, 0, w, h, mem);
      free(mem);
      p_glGenFramebuffers(1, &fb);
      p_glBindFramebuffer(GL_FRAMEBUFFER, fb);
      p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, mip, 1);
      p_glClearColor(1, 0, 0, 1);
      p_glClear(GL_COLOR_BUFFER_BIT);
      draw_box(w, h, 0, 0, w, h, 0.0f);
      check_box(&t, T4_BGRA, 1, 0, 0, w, h, 0, 0, 0, 0);
      tally_print("level 1 of a 4096 x 16 mipmap drawn into", &t);
      p_glDeleteFramebuffers(1, &fb);
      p_glDeleteTextures(1, &src);
   }
   p_glDeleteTextures(1, &big);
   p_glDeleteTextures(1, &small);
   p_glDeleteTextures(1, &mip);
   return 1;
}

int
main(int argc, char **argv)
{
   const char *c = argc > 1 ? argv[1] : "limits";
   const char *name = c;
   unsigned w = 0, h = 0;
   int ran = 0;
   GLenum err;

   es = !strncmp(c, "es", 2);
   if (es)
      c += 2;
   if (!context())
      return 2;
   px = malloc((size_t)T4_TILE_MAX_PX * T4_TILE_MAX_PX * T4_CHANNELS);
   if (!px)
      return 2;
   printf("GL_RENDERER %s, GL_VERSION %s\n", (const char *)p_glGetString(GL_RENDERER),
          (const char *)p_glGetString(GL_VERSION));
   if (!strcmp(c, "limits"))
      ran = case_limits();
   else if (sscanf(c, "la%ux%u", &w, &h) == 2 && w && h)
      ran = case_size(T4_LA, w, h);
   else if (sscanf(c, "mip%ux%u", &w, &h) == 2 && w && h)
      ran = case_mip(T4_BGRA, w, h);
   else if (sscanf(c, "lamip%ux%u", &w, &h) == 2 && w && h)
      ran = case_mip(T4_LA, w, h);
   else if (sscanf(c, "%ux%u", &w, &h) == 2 && w && h)
      ran = case_size(T4_BGRA, w, h);
   else {
      fprintf(stderr, "cases: limits WxH laWxH mipWxH lamipWxH, each with es in front (OpenGL ES 2)\n");
      return 2;
   }
   err = p_glGetError();
   if (err != GL_NO_ERROR)
      printf("GL error 0x%x\n", err);
   printf("RESULT %s %s\n", name, ran && !bad && err == GL_NO_ERROR ? "pass" : "FAIL");
   return ran && !bad && err == GL_NO_ERROR ? 0 : 1;
}
