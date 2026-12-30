/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_msfbo_es3: OpenGL ES 3.0 multisampled framebuffer objects, a check and a timing.
 *
 * On the SGX544 a 4x render keeps 2 x 2 samples a pixel in the tile and per-sample depth in its
 * ZLS buffer; the color is resolved by the end-of-tile emit, so the target holds one color a
 * pixel (docs/porting/cores/sgx544-a31.md "Multisampling (4x)"). The kernel makes such renders
 * only with sgx544_msaa on.
 *
 *   sgx_msfbo_es3 check   GL_MAX_SAMPLES, the sample counts glGetInternalformativ gives for
 *                         RGBA8 and DEPTH24_STENCIL8, a complete 4x FBO, and a slanted edge drawn
 *                         at 4x and resolved by glBlitFramebuffer: every pixel 0, 255 or a step
 *                         between, some between at 4x (none at 1x), and a red quad behind the
 *                         triangle that per-sample depth keeps out of its covered samples (red +
 *                         green 255 at every pixel within MS_TOL); exit 0 when all hold
 *   sgx_msfbo_es3 cost    the time of a frame, waited for: a clear and MS_DRAWS full quads with
 *                         depth (nearest last), blitted into a 1x FBO by glBlitFramebuffer (at 4x
 *                         the resolve; at 1x the same copy, so the two columns match), at
 *                         MS_SIZE_SMALL and MS_SIZE_LARGE a side, 1x and 4x, with the depth stored,
 *                         invalidated before the resolve, or not attached. Prints one MSCOST line a
 *                         variant; never fails. "cost noresolve": the same without the resolve
 *   sgx_msfbo_es3 blitcost  the time of one glBlitFramebuffer of MS_SIZE_LARGE a side into a 1x
 *                         renderbuffer, waited for, from a rendered renderbuffer and from an uploaded
 *                         texture, beside a clear and a quad of the destination alone; never fails
 *   sgx_msfbo_es3 texcost   the time of a full quad of MS_SIZE_LARGE a side reading a texture once a
 *                         pixel by texture() and by texelFetch(); never fails
 *
 * Run with EGL_PLATFORM=surfaceless.
 *
 * zig cc -target arm-linux-musleabihf -mcpu=cortex_a8 -O2 -I<mesa armhf install>/usr/include \
 *   -o sgx_msfbo_es3 mesa/tests/sgx_msfbo_es3.c -L<mesa armhf install>/usr/lib -lEGL -lGLESv2
 */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MS_SAMPLES 4
#define MS_CHECK_SIZE 64
#define MS_SIZE_SMALL 256
#define MS_SIZE_LARGE 1024
#define MS_DRAWS 8
#define MS_WARMUP 3
#define MS_FRAMES 20
#define MS_FULL 255
#define MS_TOL 3
#define MS_CHANNELS 4
#define MS_FRONT_DEPTH 0.9f
#define MS_DEPTH_STEP 0.1f
#define MS_US_PER_S 1e6
#define MS_US_PER_NS 1e-3

enum ms_depth { MS_DEPTH_STORED, MS_DEPTH_INVALIDATED, MS_DEPTH_NONE, MS_DEPTH_MODES };
static const char *const ms_depth_name[MS_DEPTH_MODES] = {"depth stored", "depth invalidated",
                                                         "no depth"};

static const char *vs = "#version 300 es\n"
                        "in vec4 a; uniform float z; void main(){ gl_Position = vec4(a.xy, z, 1.0); }";
static const char *fs = "#version 300 es\n"
                        "precision mediump float; uniform vec4 u; out vec4 frag;"
                        " void main(){ frag = u; }";
static GLint loc_z, loc_u;
/* cost: resolve each frame into a 1x FBO (false: "cost noresolve", the 4x render alone) */
static bool cost_resolve = true;

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = glCreateShader(type);

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   return s;
}

static void
draw(const float *xy, unsigned verts, float z, float r, float g, float b)
{
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, xy);
   glEnableVertexAttribArray(0);
   glUniform1f(loc_z, z);
   glUniform4f(loc_u, r, g, b, 1.0f);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, verts);
}

static const float full_quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};

/* an FBO of n x n with RGBA8 and (unless MS_DEPTH_NONE) DEPTH24_STENCIL8 renderbuffers of that
 * many samples; 0 when it is not complete */
static GLuint
make_fbo(unsigned n, unsigned samples, enum ms_depth depth, GLuint rb[2])
{
   GLuint fbo;

   glGenFramebuffers(1, &fbo);
   glGenRenderbuffers(2, rb);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glBindRenderbuffer(GL_RENDERBUFFER, rb[0]);
   glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, GL_RGBA8, n, n);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb[0]);
   if (depth != MS_DEPTH_NONE) {
      glBindRenderbuffer(GL_RENDERBUFFER, rb[1]);
      glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, GL_DEPTH24_STENCIL8, n, n);
      glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER,
                                rb[1]);
   }
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      glDeleteFramebuffers(1, &fbo);
      glDeleteRenderbuffers(2, rb);
      return 0;
   }
   return fbo;
}

static void
free_fbo(GLuint fbo, GLuint rb[2])
{
   glBindFramebuffer(GL_FRAMEBUFFER, 0);
   glDeleteFramebuffers(1, &fbo);
   glDeleteRenderbuffers(2, rb);
}

static void
resolve(GLuint src, GLuint dst, unsigned n)
{
   glBindFramebuffer(GL_READ_FRAMEBUFFER, src);
   glBindFramebuffer(GL_DRAW_FRAMEBUFFER, dst);
   glBlitFramebuffer(0, 0, n, n, 0, 0, n, n, GL_COLOR_BUFFER_BIT, GL_NEAREST);
   glBindFramebuffer(GL_FRAMEBUFFER, src);
}

/* the slanted-edge check at that many samples: how many pixels are wrong; *between gets how many
 * pixels are neither 0 nor full in green */
static unsigned
check_edge(unsigned samples, unsigned *between)
{
   static const float tri[] = {-1, -1, 1, -0.6f, -1, 1};
   GLuint rb[2], rb1[2], fbo = make_fbo(MS_CHECK_SIZE, samples, MS_DEPTH_STORED, rb);
   GLuint one = make_fbo(MS_CHECK_SIZE, 0, MS_DEPTH_NONE, rb1);
   unsigned char *px = malloc(MS_CHECK_SIZE * MS_CHECK_SIZE * MS_CHANNELS);
   unsigned wrong = 0, red = 0, green = 0;

   *between = 0;
   if (!fbo || !one || !px) {
      printf("check %ux: no complete FBO\n", samples);
      free(px);
      return 1;
   }
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glViewport(0, 0, MS_CHECK_SIZE, MS_CHECK_SIZE);
   glClearColor(0, 0, 0, 1);
   glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
   glEnable(GL_DEPTH_TEST);
   glDepthFunc(GL_LESS);
   draw(tri, 3, 0.0f, 0, 1, 0);
   draw(full_quad, 4, 0.5f, 1, 0, 0);
   resolve(fbo, one, MS_CHECK_SIZE);
   glBindFramebuffer(GL_FRAMEBUFFER, one);
   glReadPixels(0, 0, MS_CHECK_SIZE, MS_CHECK_SIZE, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (unsigned i = 0; i < MS_CHECK_SIZE * MS_CHECK_SIZE; i++) {
      const unsigned char *p = px + i * MS_CHANNELS;

      if (abs(p[0] + p[1] - MS_FULL) > MS_TOL || p[2] > MS_TOL)
         wrong++;
      *between += p[1] > MS_TOL && p[1] < MS_FULL - MS_TOL;
      red += p[0] >= MS_FULL - MS_TOL;
      green += p[1] >= MS_FULL - MS_TOL;
   }
   if (!red || !green)
      wrong++;
   printf("check %ux: %u wrong, %u edge pixels between, %u red, %u green\n", samples, wrong,
          *between, red, green);
   glDisable(GL_DEPTH_TEST);
   free(px);
   free_fbo(one, rb1);
   free_fbo(fbo, rb);
   return wrong;
}

static int
case_check(void)
{
   GLint max = 0, nrgba = 0, nzs = 0, srgba[8] = {0}, szs[8] = {0};
   unsigned bad = 0, between1, between4;

   glGetIntegerv(GL_MAX_SAMPLES, &max);
   glGetInternalformativ(GL_RENDERBUFFER, GL_RGBA8, GL_NUM_SAMPLE_COUNTS, 1, &nrgba);
   glGetInternalformativ(GL_RENDERBUFFER, GL_RGBA8, GL_SAMPLES, 8, srgba);
   glGetInternalformativ(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, GL_NUM_SAMPLE_COUNTS, 1, &nzs);
   glGetInternalformativ(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, GL_SAMPLES, 8, szs);
   printf("GL_MAX_SAMPLES %d; RGBA8 %d counts, first %d; DEPTH24_STENCIL8 %d counts, first %d\n",
          max, nrgba, srgba[0], nzs, szs[0]);
   if (max < MS_SAMPLES || nrgba < 1 || srgba[0] < MS_SAMPLES || nzs < 1 || szs[0] < MS_SAMPLES)
      bad++;
   bad += check_edge(0, &between1);
   bad += check_edge(MS_SAMPLES, &between4);
   if (between1 || !between4)
      bad++;
   if (glGetError() != GL_NO_ERROR)
      bad++;
   printf("RESULT %s\n", bad ? "FAIL" : "PASS");
   return !bad;
}

/* the time of a frame in microseconds, or a negative number without a complete FBO */
static double
frame_us(unsigned n, unsigned samples, enum ms_depth depth)
{
   static const GLenum zs[] = {GL_DEPTH_STENCIL_ATTACHMENT};
   struct timespec a, b;
   GLuint rb[2], rb1[2], fbo = make_fbo(n, samples, depth, rb);
   GLuint one = cost_resolve ? make_fbo(n, 0, MS_DEPTH_NONE, rb1) : 0;
   double us = -1.0;

   if (!fbo || (cost_resolve && !one))
      return us;
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glViewport(0, 0, n, n);
   if (depth != MS_DEPTH_NONE) {
      glEnable(GL_DEPTH_TEST);
      glDepthFunc(GL_LESS);
   }
   for (unsigned f = 0; f < MS_WARMUP + MS_FRAMES; f++) {
      if (f == MS_WARMUP) {
         glFinish();
         clock_gettime(CLOCK_MONOTONIC, &a);
      }
      glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
      for (unsigned d = 0; d < MS_DRAWS; d++)
         draw(full_quad, 4, MS_FRONT_DEPTH - MS_DEPTH_STEP * d, d & 1, 1, 0);
      if (depth == MS_DEPTH_INVALIDATED)
         glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, zs);
      if (cost_resolve)
         resolve(fbo, one, n);
      glFinish();
   }
   clock_gettime(CLOCK_MONOTONIC, &b);
   us = ((b.tv_sec - a.tv_sec) * MS_US_PER_S + (b.tv_nsec - a.tv_nsec) * MS_US_PER_NS) /
        MS_FRAMES;
   glDisable(GL_DEPTH_TEST);
   if (one)
      free_fbo(one, rb1);
   free_fbo(fbo, rb);
   return us;
}

static int
case_cost(void)
{
   static const unsigned size[] = {MS_SIZE_SMALL, MS_SIZE_LARGE};

   for (unsigned i = 0; i < sizeof(size) / sizeof(size[0]); i++)
      for (unsigned m = 0; m < MS_DEPTH_MODES; m++) {
         const double one = frame_us(size[i], 0, m), four = frame_us(size[i], MS_SAMPLES, m);

         printf("MSCOST %u x %u, %s: 1x %.1f us, 4x %.1f us, ratio %.2f\n", size[i], size[i],
                ms_depth_name[m], one, four, one > 0 ? four / one : 0.0);
      }
   return 1;
}

/* the time of one glBlitFramebuffer of n x n into a 1x renderbuffer, waited for: from a
 * renderbuffer drawn into (read in place, its rows), from a texture only uploaded (its sampled
 * copy), or none (a clear of the destination alone, the render's own cost) */
enum ms_blit_src { MS_BLIT_RENDERED, MS_BLIT_UPLOADED, MS_BLIT_CLEAR, MS_BLIT_SRCS };
static const char *const ms_blit_name[MS_BLIT_SRCS] = {"from a rendered buffer",
                                                      "from an uploaded texture",
                                                      "a clear alone"};

static double
blit_us(unsigned n, enum ms_blit_src s)
{
   struct timespec a, b;
   GLuint rb[2], rbs[2], dst = make_fbo(n, 0, MS_DEPTH_NONE, rb), src = 0, tex = 0;
   unsigned char *px = calloc((size_t)n * n, MS_CHANNELS);

   if (!dst || !px) {
      free(px);
      return -1.0;
   }
   if (s == MS_BLIT_RENDERED) {
      src = make_fbo(n, 0, MS_DEPTH_NONE, rbs);
      glBindFramebuffer(GL_FRAMEBUFFER, src);
      glViewport(0, 0, n, n);
      glClear(GL_COLOR_BUFFER_BIT);
      draw(full_quad, 4, 0.0f, 0, 1, 0);
   } else if (s == MS_BLIT_UPLOADED) {
      glGenTextures(1, &tex);
      glBindTexture(GL_TEXTURE_2D, tex);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, n, n, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glGenFramebuffers(1, &src);
      glBindFramebuffer(GL_FRAMEBUFFER, src);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
   }
   glFinish();
   for (unsigned f = 0; f < MS_WARMUP + MS_FRAMES; f++) {
      if (f == MS_WARMUP) {
         glFinish();
         clock_gettime(CLOCK_MONOTONIC, &a);
      }
      if (s == MS_BLIT_CLEAR) {
         glBindFramebuffer(GL_FRAMEBUFFER, dst);
         glClear(GL_COLOR_BUFFER_BIT);
         draw(full_quad, 4, 0.0f, 0, 0, 1);
      } else
         resolve(src, dst, n);
      glFinish();
   }
   clock_gettime(CLOCK_MONOTONIC, &b);
   glBindFramebuffer(GL_FRAMEBUFFER, 0);
   if (s == MS_BLIT_RENDERED)
      free_fbo(src, rbs);
   else if (src)
      glDeleteFramebuffers(1, &src);
   if (tex)
      glDeleteTextures(1, &tex);
   free_fbo(dst, rb);
   free(px);
   return ((b.tv_sec - a.tv_sec) * MS_US_PER_S + (b.tv_nsec - a.tv_nsec) * MS_US_PER_NS) /
          MS_FRAMES;
}

static int
case_blitcost(void)
{
   for (unsigned s = 0; s < MS_BLIT_SRCS; s++)
      printf("BLITCOST %u x %u, %s: %.1f us\n", MS_SIZE_LARGE, MS_SIZE_LARGE, ms_blit_name[s],
             blit_us(MS_SIZE_LARGE, s));
   return 1;
}

/* the time of a full quad of MS_SIZE_LARGE a side into a 1x renderbuffer reading a texture of
 * that size once a pixel, waited for: by texture() at the pixel's center, and by texelFetch() (the
 * form u_blitter's same-size blit takes) */
static const char *fs_tex = "#version 300 es\n"
                            "precision mediump float; uniform sampler2D s; uniform vec2 inv; out vec4 frag;"
                            " void main(){ frag = texture(s, gl_FragCoord.xy * inv); }";
static const char *fs_txf = "#version 300 es\n"
                            "precision mediump float; uniform sampler2D s; out vec4 frag;"
                            " void main(){ frag = texelFetch(s, ivec2(gl_FragCoord.xy), 0); }";

static double
read_us(unsigned n, const char *fsrc, bool rendered)
{
   struct timespec a, b;
   GLuint rb[2], dst = make_fbo(n, 0, MS_DEPTH_NONE, rb), tex, p = glCreateProgram();
   unsigned char *px = calloc((size_t)n * n, MS_CHANNELS);
   GLint prev = 0;

   glGetIntegerv(GL_CURRENT_PROGRAM, &prev);
   glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
   glAttachShader(p, shader(GL_FRAGMENT_SHADER, fsrc));
   glBindAttribLocation(p, 0, "a");
   glLinkProgram(p);
   glUseProgram(p);
   glUniform1i(glGetUniformLocation(p, "s"), 0);
   glUniform2f(glGetUniformLocation(p, "inv"), 1.0f / n, 1.0f / n);
   glGenTextures(1, &tex);
   glBindTexture(GL_TEXTURE_2D, tex);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, n, n, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   if (rendered) {
      GLuint f;

      glGenFramebuffers(1, &f);
      glBindFramebuffer(GL_FRAMEBUFFER, f);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
      glViewport(0, 0, n, n);
      glClear(GL_COLOR_BUFFER_BIT);
      glFinish();
      glBindFramebuffer(GL_FRAMEBUFFER, 0);
      glDeleteFramebuffers(1, &f);
   }
   glBindFramebuffer(GL_FRAMEBUFFER, dst);
   glViewport(0, 0, n, n);
   for (unsigned f = 0; f < MS_WARMUP + MS_FRAMES; f++) {
      if (f == MS_WARMUP) {
         glFinish();
         clock_gettime(CLOCK_MONOTONIC, &a);
      }
      glClear(GL_COLOR_BUFFER_BIT);
      glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, full_quad);
      glEnableVertexAttribArray(0);
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      glFinish();
   }
   clock_gettime(CLOCK_MONOTONIC, &b);
   glUseProgram(prev);
   glDeleteProgram(p);
   glDeleteTextures(1, &tex);
   free_fbo(dst, rb);
   free(px);
   return ((b.tv_sec - a.tv_sec) * MS_US_PER_S + (b.tv_nsec - a.tv_nsec) * MS_US_PER_NS) /
          MS_FRAMES;
}

static int
case_texcost(void)
{
   for (unsigned r = 0; r < 2; r++)
      printf("TEXCOST %u x %u, %s texture: texture() %.1f us, texelFetch() %.1f us\n",
             MS_SIZE_LARGE, MS_SIZE_LARGE, r ? "a rendered" : "an uploaded",
             read_us(MS_SIZE_LARGE, fs_tex, r), read_us(MS_SIZE_LARGE, fs_txf, r));
   return 1;
}

int
main(int argc, char **argv)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint major, minor, n;
   EGLConfig c;
   EGLContext x;
   GLuint prog;
   int ok;

   if (argc < 2 || (strcmp(argv[1], "check") && strcmp(argv[1], "cost") && strcmp(argv[1], "blitcost") &&
                    strcmp(argv[1], "texcost"))) {
      fprintf(stderr, "usage: sgx_msfbo_es3 check|cost [noresolve]|blitcost|texcost\n");
      return 2;
   }
   if (!eglInitialize(d, &major, &minor)) {
      printf("no EGL\n");
      return 2;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   {
      EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                     EGL_NONE};
      EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};

      if (!eglChooseConfig(d, ca, &c, 1, &n) || n < 1) {
         printf("no ES3 config\n");
         return 2;
      }
      x = eglCreateContext(d, c, EGL_NO_CONTEXT, xa);
   }
   if (!eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, x)) {
      printf("no ES3 context (%#x)\n", eglGetError());
      return 2;
   }
   printf("GL_VERSION: %s\n", (const char *)glGetString(GL_VERSION));
   prog = glCreateProgram();
   glAttachShader(prog, shader(GL_VERTEX_SHADER, vs));
   glAttachShader(prog, shader(GL_FRAGMENT_SHADER, fs));
   glBindAttribLocation(prog, 0, "a");
   glLinkProgram(prog);
   glUseProgram(prog);
   loc_z = glGetUniformLocation(prog, "z");
   loc_u = glGetUniformLocation(prog, "u");
   cost_resolve = argc < 3 || strcmp(argv[2], "noresolve");
   ok = !strcmp(argv[1], "check") ? case_check() : !strcmp(argv[1], "cost") ? case_cost() : !strcmp(argv[1], "blitcost") ? case_blitcost() : case_texcost();
   eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglTerminate(d);
   return ok ? 0 : 1;
}
