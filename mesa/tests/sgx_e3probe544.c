/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_e3probe544: what the SGX544 gives for the special values and volume wraps behind a set of
 * dEQP-GLES3 cases that failed on the board while a model of the core passed them. An ES 3.0
 * context on a surfaceless display, one case a run:
 *
 *   alu   a vertex program's fract, floor, ceil, inversesqrt, dot, normalize and the volume
 *         filter's wrap chain (sgx_nir.c slice_wrap: m = 2 fract(x / 2), min(m, 2 - m), the
 *         clamp to [0.5, size - 0.5], the snap to a texel center) on chosen inputs (infinities,
 *         values just under whole numbers, negative fractions), captured with transform feedback.
 *         An ALU line an input: its bits, each output's bits and the C library's; RESULT counts
 *         the outputs that differ (NaN against NaN agrees, and a finite result within
 *         P_ALU_ULPS). The sizes are uniforms, as a program's secondary constants.
 *   tex   RGBA8 volumes whose texel (x, y, z) is the bytes (x, y, z, 255), drawn one slice at a time
 *         into a target of the slice's size, each pixel reading at its texel's center: plain, one
 *         period on (s + 1: REPEAT the same texel, MIRRORED_REPEAT the mirrored one) and mirrored
 *         back (-s), with each of NEAREST and LINEAR for both filters and the three wraps. A TEX
 *         line a draw: the pixels not the texel GL names, the first of them, and how far off they
 *         are along x and y (a histogram of got - want), and the columns and rows they are in.
 *
 * Prints RESULT n wrong, exit 0 when n is 0.
 *
 * Build (armhf, musl):
 *   zig cc -target arm-linux-musleabihf -mcpu=cortex_a8 -O2 \
 *     -I<mesa armhf install>/usr/include mesa/tests/sgx_e3probe544.c \
 *     -L<mesa armhf install>/usr/lib -lEGL -lGLESv2 -lm -o sgx_e3probe544
 * Run with EGL_PLATFORM=surfaceless: sgx_e3probe544 alu|tex
 */

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define P_ALU_OUTPUTS     12u   /* the vertex program's captured floats */
#define P_ALU_VECS        3u    /* in vec4s */
#define P_ALU_UNWRITTEN   -12345.0f /* the capture buffer's fill */
#define P_ALU_ULPS        4     /* a result this close to the C library's agrees (rsq, normalize) */
#define P_ALU_TARGET      16u   /* the framebuffer object's side */
#define P_ALU_INPUTS_STEP 3u    /* a triangle's vertices */
#define P_ALU_Y           1.5f  /* normalize's and dot's second component */
#define P_TILE_SIZE       63.0f /* the wrap chain's size (dEQP's 63 x 57 x 67 volume's width) */
#define P_TILE_HALF       0.5f  /* a texel's center */
#define P_CHANNELS        4u
#define P_TEXEL_ALPHA     255u
#define P_SLICES_PROBED   5u    /* 0, 1, the middle, the last two */
#define P_DIFF_RANGE      4     /* the histogram's -4 .. 4 */
#define P_DIFF_BINS       (2 * P_DIFF_RANGE + 1)
#define P_FIRST_WRONG_MAX 8u    /* wrong pixels printed a draw */
#define P_SIDE_MAX        64u   /* the largest volume side probed */
#define P_LOG_BYTES       1024u /* a compile or link log */
#define P_LINE_BYTES      2048u /* an ALU line */
#define P_FIRST_BYTES     1024u /* a TEX line's first wrong pixels */
#define P_ARRAY_LEN(a)    (sizeof(a) / sizeof((a)[0]))

enum p_shift { P_SHIFT_PLAIN, P_SHIFT_PERIOD, P_SHIFT_NEGATED, P_SHIFTS };
static const char *const p_shift_name[P_SHIFTS] = {"plain", "s+1", "-s"};

static int p_wrong;

static uint32_t
bits(float f)
{
   uint32_t u;

   memcpy(&u, &f, sizeof(u));
   return u;
}

static GLuint
shader(GLenum kind, const char *src)
{
   GLuint s = glCreateShader(kind);
   GLint ok = 0;
   char log[P_LOG_BYTES];

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      glGetShaderInfoLog(s, sizeof(log), NULL, log);
      printf("compile: %s\n", log);
      exit(2);
   }
   return s;
}

static GLuint
program(const char *vs, const char *fs, const char *const *xfb, unsigned n_xfb)
{
   GLuint p = glCreateProgram();
   GLint ok = 0;
   char log[P_LOG_BYTES];

   glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
   glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   if (n_xfb)
      glTransformFeedbackVaryings(p, n_xfb, xfb, GL_INTERLEAVED_ATTRIBS);
   glLinkProgram(p);
   glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      glGetProgramInfoLog(p, sizeof(log), NULL, log);
      printf("link: %s\n", log);
      exit(2);
   }
   return p;
}

/* the volume filter's wrap chain in C, as sgx_nir.c slice_wrap builds it for MIRRORED_REPEAT */
static float
mirror_c(float x)
{
   float m = 2.0f * (x * 0.5f - floorf(x * 0.5f));

   return fminf(m, 2.0f - m);
}

static float
clamp_tile(float c)
{
   return fminf(fmaxf(c * P_TILE_SIZE, P_TILE_HALF), P_TILE_SIZE - P_TILE_HALF);
}

static void
alu_want(float x, float o[P_ALU_OUTPUTS])
{
   const float d = x * x + P_ALU_Y * P_ALU_Y, rq = 1.0f / sqrtf(d);
   const float c = mirror_c(x), r = x - floorf(x);

   o[0] = x - floorf(x);
   o[1] = floorf(x);
   o[2] = ceilf(x);
   o[3] = 1.0f / sqrtf(x);
   o[4] = d;
   o[5] = x * rq;
   o[6] = P_ALU_Y * rq;
   o[7] = c;
   o[8] = clamp_tile(c);
   o[9] = floorf(clamp_tile(c)) + P_TILE_HALF;
   o[10] = clamp_tile(r);
   o[11] = floorf(clamp_tile(r)) + P_TILE_HALF;
}

static void
case_alu(void)
{
   static const char *vs =
      "#version 300 es\n"
      "in highp float x;\n"
      "uniform highp float y, size, half_texel;\n"
      "out highp vec4 o0, o1, o2;\n"
      "highp float tile(highp float c) { return min(max(c * size, half_texel), size - half_texel); }\n"
      "void main() {\n"
      "  highp vec2 v = vec2(x, y);\n"
      "  highp vec2 n = normalize(v);\n"
      "  highp float m = 2.0 * fract(x * 0.5);\n"
      "  highp float c = min(m, 2.0 - m);\n"
      "  o0 = vec4(fract(x), floor(x), ceil(x), inversesqrt(x));\n"
      "  o1 = vec4(dot(v, v), n, c);\n"
      "  o2 = vec4(tile(c), floor(tile(c)) + half_texel, tile(fract(x)), floor(tile(fract(x))) + half_texel);\n"
      "  /* (a triangle of some area: not culled) */\n"
      "  gl_Position = vec4(float(gl_VertexID % 3 == 1) * 0.5, float(gl_VertexID % 3 == 2) * 0.5, 0.0, 1.0);\n"
      "}\n";
   static const char *fs =
      "#version 300 es\nprecision mediump float;\nout vec4 o;\nvoid main() { o = vec4(1.0); }\n";
   static const char *const names[P_ALU_VECS] = {"o0", "o1", "o2"};
   static const char *const what[P_ALU_OUTPUTS] = {
      "fract", "floor", "ceil", "rsq", "dot", "nrm.x", "nrm.y", "mir", "mclamp", "msnap", "rclamp", "rsnap"};
   const float in[] = {
      INFINITY, -INFINITY, 1e30f, -1e30f, 0.0f, -0.0f, 0.5f, -0.1f, -0.25f, -0.5f, -2.7f, -2.275f,
      0.9f, 0.98f, 0.9841f, 0.99f, 0.995f, 0.9999f, nextafterf(1.0f, 0.0f), 1.0f,
      nextafterf(1.0f, 2.0f), 1.0001f, 1.005f, 1.01f, 1.0159f, 1.02f, 1.5f, 1.98f, 1.99f,
      nextafterf(2.0f, 0.0f), 2.0f, 2.01f, 61.7f, 62.0f, 62.3f, 62.5f, 62.9f, 63.0f, 1e-7f,
      -1e-7f, 3.0f, -3.3f, 7.75f, 1048576.5f, 8388607.5f, 16777215.0f, 0.75f, -62.5f};
   /* (a whole number of triangles: the capture is of triangles, P_ALU_INPUTS_STEP inputs each) */
   const unsigned n = P_ARRAY_LEN(in);
   GLuint p = program(vs, fs, names, P_ALU_VECS), vb, xb, vao;
   float *out;

   /* (a surfaceless context draws nothing without a framebuffer object, captures included) */
   GLuint rt, fb;

   glGenTextures(1, &rt);
   glBindTexture(GL_TEXTURE_2D, rt);
   glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, P_ALU_TARGET, P_ALU_TARGET);
   glGenFramebuffers(1, &fb);
   glBindFramebuffer(GL_FRAMEBUFFER, fb);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rt, 0);
   glViewport(0, 0, P_ALU_TARGET, P_ALU_TARGET);
   glUseProgram(p);
   glUniform1f(glGetUniformLocation(p, "y"), P_ALU_Y);
   glUniform1f(glGetUniformLocation(p, "size"), P_TILE_SIZE);
   glUniform1f(glGetUniformLocation(p, "half_texel"), P_TILE_HALF);
   glGenVertexArrays(1, &vao);
   glBindVertexArray(vao);
   glGenBuffers(1, &vb);
   glBindBuffer(GL_ARRAY_BUFFER, vb);
   glBufferData(GL_ARRAY_BUFFER, sizeof(in), in, GL_STATIC_DRAW);
   GLint xl = glGetAttribLocation(p, "x");
   glVertexAttribPointer(xl, 1, GL_FLOAT, GL_FALSE, 0, 0);
   glEnableVertexAttribArray(xl);
   glGenBuffers(1, &xb);
   glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, xb);
   /* (filled first: a pattern no capture writes) */
   float *fill = malloc(n * P_ALU_OUTPUTS * sizeof(float));

   for (unsigned i = 0; i < n * P_ALU_OUTPUTS; i++)
      fill[i] = P_ALU_UNWRITTEN;
   glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, n * P_ALU_OUTPUTS * sizeof(float), fill, GL_STATIC_READ);
   free(fill);
   glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, xb);
   glEnable(GL_RASTERIZER_DISCARD);
   glBeginTransformFeedback(GL_TRIANGLES);
   glDrawArrays(GL_TRIANGLES, 0, n - n % P_ALU_INPUTS_STEP);
   glEndTransformFeedback();
   glDisable(GL_RASTERIZER_DISCARD);
   out = glMapBufferRange(GL_TRANSFORM_FEEDBACK_BUFFER, 0, n * P_ALU_OUTPUTS * sizeof(float),
                          GL_MAP_READ_BIT);
   if (!out) {
      printf("no capture (GL error 0x%x)\n", glGetError());
      p_wrong++;
      return;
   }
   for (unsigned i = 0; i < n - n % P_ALU_INPUTS_STEP; i++) {
      float w[P_ALU_OUTPUTS];
      char line[P_LINE_BYTES];
      int at = 0, bad = 0;

      alu_want(in[i], w);
      at += snprintf(line + at, sizeof(line) - at, "ALU x %08x (%g):", bits(in[i]), in[i]);
      for (unsigned k = 0; k < P_ALU_OUTPUTS; k++) {
         const float g = out[i * P_ALU_OUTPUTS + k];
         const int64_t ulps = (int64_t)(int32_t)bits(g) - (int32_t)bits(w[k]);
         const bool same = bits(g) == bits(w[k]) || (isnan(g) && isnan(w[k])) ||
                           (isfinite(g) && isfinite(w[k]) && llabs(ulps) <= P_ALU_ULPS);

         bad += !same;
         at += snprintf(line + at, sizeof(line) - at, " %s %08x%s", what[k], bits(g),
                        same ? "" : "!");
         if (!same)
            at += snprintf(line + at, sizeof(line) - at, "(want %08x %g got %g)", bits(w[k]), w[k], g);
      }
      p_wrong += bad;
      printf("%s\n", line);
   }
   glUnmapBuffer(GL_TRANSFORM_FEEDBACK_BUFFER);
}

/* the texel GL names at coordinate (t + 0.5) / n, shifted, along an axis of n texels */
static int
want_texel(int t, int n, GLenum wrap, enum p_shift shift)
{
   if (shift == P_SHIFT_PLAIN)
      return t;
   if (shift == P_SHIFT_PERIOD)
      return wrap == GL_CLAMP_TO_EDGE ? n - 1 : wrap == GL_REPEAT ? t : n - 1 - t;
   /* -s: CLAMP the first texel, REPEAT the mirror's partner n - 1 - t, MIRROR t again */
   return wrap == GL_CLAMP_TO_EDGE ? 0 : wrap == GL_REPEAT ? n - 1 - t : t;
}

static void
case_tex(void)
{
   static const char *vs = "#version 300 es\nlayout(location = 0) in vec2 a;\n"
                           "void main() { gl_Position = vec4(a, 0.0, 1.0); }\n";
   static const char *fs =
      "#version 300 es\nprecision highp float;\n"
      "uniform highp sampler3D t;\n"
      "uniform vec3 size;\nuniform float slice, period, sign;\n"
      "out vec4 o;\n"
      "void main() {\n"
      "  vec3 c = vec3(gl_FragCoord.xy, slice + 0.5) / size;\n"
      "  o = texture(t, vec3(sign * c.xy + period, c.z));\n"
      "}\n";
   static const unsigned sizes[][3] = {{63, 57, 67}, {17, 13, 5}, {16, 16, 16}};
   static const GLenum filters[] = {GL_NEAREST, GL_LINEAR};
   static const GLenum wraps[] = {GL_CLAMP_TO_EDGE, GL_REPEAT, GL_MIRRORED_REPEAT};
   static const char *const wrap_name[] = {"clamp", "repeat", "mirror"};
   static const float quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
   GLuint p = program(vs, fs, NULL, 0), vb, vao, tex, rt, fb;

   glUseProgram(p);
   glGenVertexArrays(1, &vao);
   glBindVertexArray(vao);
   glGenBuffers(1, &vb);
   glBindBuffer(GL_ARRAY_BUFFER, vb);
   glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
   glEnableVertexAttribArray(0);
   for (unsigned si = 0; si < P_ARRAY_LEN(sizes); si++) {
      const unsigned w = sizes[si][0], h = sizes[si][1], d = sizes[si][2];
      const unsigned slices[P_SLICES_PROBED] = {0, 1, d / 2, d - 2, d - 1};
      uint8_t *texels = malloc((size_t)w * h * d * P_CHANNELS), *px = malloc((size_t)w * h * P_CHANNELS);

      for (unsigned z = 0; z < d; z++)
         for (unsigned y = 0; y < h; y++)
            for (unsigned x = 0; x < w; x++) {
               uint8_t *t = texels + (((size_t)z * h + y) * w + x) * P_CHANNELS;

               t[0] = x, t[1] = y, t[2] = z, t[3] = P_TEXEL_ALPHA;
            }
      glGenTextures(1, &tex);
      glActiveTexture(GL_TEXTURE0);
      glBindTexture(GL_TEXTURE_3D, tex);
      glTexImage3D(GL_TEXTURE_3D, 0, GL_RGBA8, w, h, d, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels);
      glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAX_LEVEL, 0);
      glGenTextures(1, &rt);
      glBindTexture(GL_TEXTURE_2D, rt);
      glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, w, h);
      glGenFramebuffers(1, &fb);
      glBindFramebuffer(GL_FRAMEBUFFER, fb);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rt, 0);
      glViewport(0, 0, w, h);
      glBindTexture(GL_TEXTURE_3D, tex);
      glUniform1i(glGetUniformLocation(p, "t"), 0);
      glUniform3f(glGetUniformLocation(p, "size"), w, h, d);
      for (unsigned mi = 0; mi < P_ARRAY_LEN(filters); mi++)
         for (unsigned gi = 0; gi < P_ARRAY_LEN(filters); gi++)
            for (unsigned wi = 0; wi < P_ARRAY_LEN(wraps); wi++)
               for (unsigned sh = 0; sh < P_SHIFTS; sh++)
                  for (unsigned k = 0; k < P_SLICES_PROBED; k++) {
                     unsigned hist[2][P_DIFF_BINS] = {{0}}, n_bad = 0, z = slices[k];
                     bool bad_x[P_SIDE_MAX] = {false}, bad_y[P_SIDE_MAX] = {false};
                     char first[P_FIRST_BYTES];
                     int at = 0;

                     glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, filters[mi]);
                     glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, filters[gi]);
                     glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_S, wraps[wi]);
                     glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_T, wraps[wi]);
                     glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_R, wraps[wi]);
                     glUniform1f(glGetUniformLocation(p, "slice"), z);
                     glUniform1f(glGetUniformLocation(p, "period"), sh == P_SHIFT_PERIOD ? 1.0f : 0.0f);
                     glUniform1f(glGetUniformLocation(p, "sign"), sh == P_SHIFT_NEGATED ? -1.0f : 1.0f);
                     glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
                     glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
                     first[0] = 0;
                     for (unsigned y = 0; y < h; y++)
                        for (unsigned x = 0; x < w; x++) {
                           const uint8_t *g = px + ((size_t)y * w + x) * P_CHANNELS;
                           const int wx = want_texel(x, w, wraps[wi], sh);
                           const int wy = want_texel(y, h, wraps[wi], sh);

                           if (g[0] == wx && g[1] == wy && g[2] == z && g[3] == P_TEXEL_ALPHA)
                              continue;
                           const int dx = g[0] - wx, dy = g[1] - wy;

                           hist[0][dx < -P_DIFF_RANGE ? 0 : dx > P_DIFF_RANGE ? P_DIFF_BINS - 1 : dx + P_DIFF_RANGE]++;
                           hist[1][dy < -P_DIFF_RANGE ? 0 : dy > P_DIFF_RANGE ? P_DIFF_BINS - 1 : dy + P_DIFF_RANGE]++;
                           bad_x[x] = bad_y[y] = true;
                           if (n_bad++ < P_FIRST_WRONG_MAX)
                              at += snprintf(first + at, sizeof(first) - at,
                                             " (%u,%u) want %d,%d,%u got %u,%u,%u,%u;", x, y, wx, wy, z,
                                             g[0], g[1], g[2], g[3]);
                        }
                     p_wrong += n_bad != 0;
                     printf("TEX %ux%ux%u min %s mag %s %s %s z %u: %u of %u wrong", w, h, d,
                            mi ? "linear" : "nearest", gi ? "linear" : "nearest", wrap_name[wi],
                            p_shift_name[sh], z, n_bad, w * h);
                     if (n_bad) {
                        printf(" dx");
                        for (unsigned b = 0; b < P_DIFF_BINS; b++)
                           printf(" %u", hist[0][b]);
                        printf(" dy");
                        for (unsigned b = 0; b < P_DIFF_BINS; b++)
                           printf(" %u", hist[1][b]);
                        printf("; columns");
                        for (unsigned i = 0; i < w; i++)
                           if (bad_x[i])
                              printf(" %u", i);
                        printf("; rows");
                        for (unsigned i = 0; i < h; i++)
                           if (bad_y[i])
                              printf(" %u", i);
                        printf(";%s", first);
                     }
                     printf("\n");
                  }
      glDeleteFramebuffers(1, &fb);
      glDeleteTextures(1, &rt);
      glDeleteTextures(1, &tex);
      free(texels);
      free(px);
   }
}

int
main(int argc, char **argv)
{
   const char *which = argc > 1 ? argv[1] : "alu";
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint maj, min, n = 0;
   EGLConfig cfg;

   if (!eglInitialize(d, &maj, &min)) {
      printf("eglInitialize failed\n");
      return 2;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   const EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE, 0, EGL_NONE};
   eglChooseConfig(d, ca, &cfg, 1, &n);
   const EGLint xa3[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE};
   EGLContext c = eglCreateContext(d, cfg, EGL_NO_CONTEXT, xa3);
   if (c == EGL_NO_CONTEXT || !eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, c)) {
      printf("no ES 3.0 context 0x%x\n", eglGetError());
      return 2;
   }
   printf("%s\n", glGetString(GL_VERSION));
   if (!strcmp(which, "alu"))
      case_alu();
   else if (!strcmp(which, "tex"))
      case_tex();
   else {
      printf("usage: sgx_e3probe544 alu|tex\n");
      return 2;
   }
   printf("RESULT %d wrong\n", p_wrong);
   return p_wrong != 0;
}
