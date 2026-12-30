/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * glGenerateMipmap of a texture drawn on the GPU, then sampled through its whole chain
 * (glmark2 terrain's renderer textures): the SGX544 makes the levels with GPU blits that read the
 * level before in place (sgx_state.c blit_mip_step) and the twiddled copy the sampler reads with a
 * GPU pass (sgx_tex544_gpu_shadow). For each size:
 *  1. level 0 drawn with a pattern of its own in every channel (gl_FragCoord), glGenerateMipmap;
 *  2. every level read back (attached to a framebuffer: its rows) and checked against the 2x2 box of
 *     the level before, read back the same way, within MIP_TOLERANCE (power-of-two sizes; GL leaves
 *     the filter open, the CPU's and the GPU's differ by their rounding);
 *  3. every level drawn with NEAREST_MIPMAP_NEAREST into a target of its size, so each pixel reads
 *     one texel of that level from the sampled copy, and checked against the rows read back: exact.
 * Prints a checksum of every level's rows, to compare a run with SGX_RT_LEVEL_INPLACE=0 (the CPU
 * blits) or SGX_RT_GPU_SHADOW=0 (the CPU's copy) against the default.
 * GLES2, run with EGL_PLATFORM=surfaceless.
 *
 *   sgx_rtmip544
 */
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PBUFFER_SIZE 16
#define MIP_TOLERANCE 1
#define BYTES_PER_PIXEL 4
#define BAD_PRINT_MAX 4
#define PATTERN_PASSES 2
#define PATTERN_SHIFT 37
#define FNV_OFFSET 2166136261u
#define FNV_PRIME 16777619u
/* GL's NEAREST_MIPMAP_* choice: magnified up to lambda 0.5, then the level nearest lambda */
#define LOD_MAG_LIMIT 0.5f
#define LOD_NEAREST_HALF 0.5f

static GLuint
prog(const char *vs, const char *fs)
{
   GLuint p = glCreateProgram();
   const char *src[2] = {vs, fs};
   GLenum ty[2] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER};

   for (int i = 0; i < 2; i++) {
      GLuint s = glCreateShader(ty[i]);
      GLint ok;

      glShaderSource(s, 1, &src[i], NULL);
      glCompileShader(s);
      glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
      if (!ok) {
         char l[1024];
         glGetShaderInfoLog(s, sizeof l, NULL, l);
         printf("compile: %s\n", l);
      }
      glAttachShader(p, s);
      glDeleteShader(s);
   }
   glBindAttribLocation(p, 0, "a");
   glLinkProgram(p);
   return p;
}

static const char vs_quad[] = "attribute vec2 a; varying vec2 uv;\n"
                              "void main(){ uv = a * 0.5 + 0.5;"
                              " gl_Position = vec4(a, 0.0, 1.0); }\n";
/* every channel its own function of the pixel, so a texel at another place or level shows */
static const char fs_pattern[] =
   "precision highp float; uniform float o;\n"
   "void main(){ vec2 p = floor(gl_FragCoord.xy) + o;\n"
   " gl_FragColor = vec4(mod(p.x * 13.0 + p.y * 7.0, 256.0), mod(p.y * 5.0 + p.x * 3.0 + 17.0, 256.0),\n"
   "   mod(p.x * p.y + p.x, 256.0), 255.0 - mod(p.x + p.y * 2.0, 128.0)) / 255.0; }\n";
static const char fs_sample[] = "precision mediump float; uniform sampler2D s; varying vec2 uv;\n"
                                "void main(){ gl_FragColor = texture2D(s, uv); }\n";

static unsigned
dim(unsigned n, unsigned l)
{
   return n >> l ? n >> l : 1;
}

static unsigned
levels_of(unsigned w, unsigned h)
{
   unsigned n = 1;

   while (dim(w, n - 1) > 1 || dim(h, n - 1) > 1)
      n++;
   return n;
}

/* GL's NEAREST_MIPMAP_* level for a w x h texture drawn a texel a pixel of a vw x vh target:
 * lambda = log2 of the larger scale */
static unsigned
gl_level(unsigned w, unsigned h, unsigned vw, unsigned vh, unsigned n)
{
   float l = log2f(fmaxf((float)w / vw, (float)h / vh));
   unsigned k = l <= LOD_MAG_LIMIT ? 0 : (unsigned)ceilf(l + LOD_NEAREST_HALF) - 1;

   return k < n ? k : n - 1;
}

static int
is_pot(unsigned v)
{
   return (v & (v - 1)) == 0;
}

static void
read_level(GLuint fb, GLuint t, unsigned l, unsigned lw, unsigned lh, uint8_t *px)
{
   glBindFramebuffer(GL_FRAMEBUFFER, fb);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t, l);
   glReadPixels(0, 0, lw, lh, GL_RGBA, GL_UNSIGNED_BYTE, px);
}

/* the 2x2 (or 2x1 / 1x2) box of level l-1 (pw x ph) at texel (x, y) of level l, channel c */
static unsigned
box(const uint8_t *prev, unsigned pw, unsigned ph, unsigned x, unsigned y, unsigned c)
{
   unsigned x0 = pw > 1 ? 2 * x : x, y0 = ph > 1 ? 2 * y : y;
   unsigned x1 = pw > 1 ? x0 + 1 : x0, y1 = ph > 1 ? y0 + 1 : y0;
   unsigned s = prev[BYTES_PER_PIXEL * (y0 * pw + x0) + c] + prev[BYTES_PER_PIXEL * (y0 * pw + x1) + c] +
                prev[BYTES_PER_PIXEL * (y1 * pw + x0) + c] + prev[BYTES_PER_PIXEL * (y1 * pw + x1) + c];

   return (s + 2) / 4;
}

static int
check(unsigned w, unsigned h, GLuint p_pattern, GLuint p_sample)
{
   unsigned n = levels_of(w, h);
   size_t sz = (size_t)w * h * BYTES_PER_PIXEL;
   uint8_t *rows = malloc(sz), *prev = malloc(sz), *drawn = malloc(sz);
   GLuint t, out, fb;
   int mip_bad = 0, sample_bad = 0, printed = 0;
   unsigned mip_max = 0;
   uint32_t sum = FNV_OFFSET;

   glGenTextures(1, &t);
   glBindTexture(GL_TEXTURE_2D, t);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   glGenFramebuffers(1, &fb);
   glBindFramebuffer(GL_FRAMEBUFFER, fb);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t, 0);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      printf("%4ux%-4u incomplete framebuffer\n", w, h);
      return 1;
   }
   /* twice: the first glGenerateMipmap may give the texture its levels' storage anew (st), the
    * second is a frame's like glmark2's, the case the GPU serves; another pattern each time */
   for (unsigned pass = 0; pass < PATTERN_PASSES; pass++) {
      glBindFramebuffer(GL_FRAMEBUFFER, fb);
      glViewport(0, 0, w, h);
      glUseProgram(p_pattern);
      glUniform1f(glGetUniformLocation(p_pattern, "o"), (float)(pass * PATTERN_SHIFT));
      glDrawArrays(GL_TRIANGLES, 0, 6);
      glBindFramebuffer(GL_FRAMEBUFFER, 0);
      glGenerateMipmap(GL_TEXTURE_2D);
   }

   /* the target the levels are drawn into, one texture of level 0's size */
   glGenTextures(1, &out);
   glBindTexture(GL_TEXTURE_2D, out);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);

   for (unsigned l = 0; l < n; l++) {
      unsigned lw = dim(w, l), lh = dim(h, l);

      read_level(fb, t, l, lw, lh, rows);
      for (size_t i = 0; i < (size_t)lw * lh * BYTES_PER_PIXEL; i++)
         sum = (sum ^ rows[i]) * FNV_PRIME;
      if (l && is_pot(w) && is_pot(h)) {
         unsigned pw = dim(w, l - 1), ph = dim(h, l - 1);

         for (unsigned y = 0; y < lh; y++)
            for (unsigned x = 0; x < lw; x++)
               for (unsigned c = 0; c < BYTES_PER_PIXEL; c++) {
                  unsigned e = box(prev, pw, ph, x, y, c), o = rows[BYTES_PER_PIXEL * (y * lw + x) + c];
                  unsigned d = o > e ? o - e : e - o;

                  mip_max = d > mip_max ? d : mip_max;
                  mip_bad += d > MIP_TOLERANCE;
               }
      }
      /* the level drawn 1:1 from the sampled copy (an NPOT level GL draws from another: its
       * minified size is not the scale; not compared) */
      if (gl_level(w, h, lw, lh, n) != l) {
         memcpy(prev, rows, (size_t)lw * lh * BYTES_PER_PIXEL);
         continue;
      }
      glBindFramebuffer(GL_FRAMEBUFFER, fb);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, out, 0);
      glViewport(0, 0, lw, lh);
      glBindTexture(GL_TEXTURE_2D, t);
      glUseProgram(p_sample);
      glDrawArrays(GL_TRIANGLES, 0, 6);
      glReadPixels(0, 0, lw, lh, GL_RGBA, GL_UNSIGNED_BYTE, drawn);
      for (unsigned i = 0; i < lw * lh; i++)
         if (memcmp(drawn + BYTES_PER_PIXEL * i, rows + BYTES_PER_PIXEL * i, BYTES_PER_PIXEL)) {
            if (printed++ < BAD_PRINT_MAX)
               printf("  %ux%u level %u (%u, %u): sampled %u %u %u %u, rows %u %u %u %u\n", w, h, l,
                      i % lw, i / lw, drawn[4 * i], drawn[4 * i + 1], drawn[4 * i + 2], drawn[4 * i + 3],
                      rows[4 * i], rows[4 * i + 1], rows[4 * i + 2], rows[4 * i + 3]);
            sample_bad++;
         }
      memcpy(prev, rows, (size_t)lw * lh * BYTES_PER_PIXEL);
   }
   printf("%4ux%-4u %2u levels: mipmap off the box by up to %u (%d over %d), sampled vs rows %d wrong, "
          "rows checksum %08x: %s\n",
          w, h, n, mip_max, mip_bad, MIP_TOLERANCE, sample_bad, sum, mip_bad || sample_bad ? "FAIL" : "OK");
   glBindFramebuffer(GL_FRAMEBUFFER, 0);
   glDeleteFramebuffers(1, &fb);
   glDeleteTextures(1, &t);
   glDeleteTextures(1, &out);
   free(rows);
   free(prev);
   free(drawn);
   return mip_bad || sample_bad;
}

int
main(void)
{
   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint ca[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                  EGL_RED_SIZE,     8,               EGL_ALPHA_SIZE,      8,
                  EGL_NONE};
   EGLint pa[] = {EGL_WIDTH, PBUFFER_SIZE, EGL_HEIGHT, PBUFFER_SIZE, EGL_NONE};
   EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   EGLConfig c;
   EGLint nc;

   if (!eglInitialize(dpy, NULL, NULL)) {
      printf("eglInitialize failed\n");
      return 1;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   eglChooseConfig(dpy, ca, &c, 1, &nc);
   EGLSurface s = eglCreatePbufferSurface(dpy, c, pa);
   EGLContext x = eglCreateContext(dpy, c, EGL_NO_CONTEXT, xa);
   if (!eglMakeCurrent(dpy, s, s, x)) {
      printf("no context 0x%x\n", eglGetError());
      return 1;
   }
   static const float q[] = {-1, -1, 1, -1, -1, 1, -1, 1, 1, -1, 1, 1};
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, q);
   glEnableVertexAttribArray(0);
   GLuint pp = prog("attribute vec2 a; void main(){ gl_Position = vec4(a, 0.0, 1.0); }\n", fs_pattern);
   GLuint ps = prog(vs_quad, fs_sample);
   glUseProgram(ps);
   glUniform1i(glGetUniformLocation(ps, "s"), 0);

   /* square, wide, tall, glmark2 terrain's 2048x1536 renderer textures (a window split in two), a
    * 1-texel-wide tail, and NPOT ones (the CPU's path) */
   static const unsigned sizes[][2] = {{256, 256}, {512, 128}, {64, 256}, {2048, 1536},
                                       {1024, 1},  {512, 512}, {200, 120}, {63, 29}};
   int fails = 0, runs = 0;

   for (unsigned z = 0; z < sizeof(sizes) / sizeof(sizes[0]); z++) {
      fails += check(sizes[z][0], sizes[z][1], pp, ps);
      runs++;
   }
   GLenum e = glGetError();
   printf("GL error 0x%x\n", e);
   printf("result: %d of %d failed\n", fails + (e != GL_NO_ERROR), runs);
   return fails || e != GL_NO_ERROR;
}
