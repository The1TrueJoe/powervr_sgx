/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * Uploads of the 32-bit word texture formats (R32F, RG32F, RGBA32F, R32UI,
 * RGBA32UI, and R16F, which the driver widens to F32 words): what a
 * glTexSubImage2D of a whole level costs, and a check of every word.
 *
 * Timed: each frame uploads all of level 0, then draws a 16x16 quad that
 * texelFetches it; glFinish at the end.  Prints ms a frame.
 *
 * With -a, no timing: uploads pattern 0 into all of the level, pattern 1
 * into a box that crosses tile edges, and with -m pattern 2 into all of
 * level 1 of a mipmapped texture.  After each it reads every word back,
 * a channel at a time (level 1 reads 0 wrong without -m): a texelFetch's floatBitsToUint (or the uint) as the
 * four bytes of an RGBA8 target.
 *
 *   sgx_floatup [-f r32f|rg32f|rgba32f|r32ui|rgba32ui|r16f] [-z size|WxH]
 *               [-s seconds] [-m] [-a]
 *
 * Prints "N of M words wrong: PASS|FAIL" with -a; exit 0 on PASS.
 */
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

struct fmt {
   const char *name;
   GLenum ifmt, f, type;
   unsigned n;     /* channels */
   bool uint, half;
};

static const struct fmt fmts[] = {
   {"r32f", GL_R32F, GL_RED, GL_FLOAT, 1, false, false},
   {"rg32f", GL_RG32F, GL_RG, GL_FLOAT, 2, false, false},
   {"rgba32f", GL_RGBA32F, GL_RGBA, GL_FLOAT, 4, false, false},
   {"r32ui", GL_R32UI, GL_RED_INTEGER, GL_UNSIGNED_INT, 1, true, false},
   {"rgba32ui", GL_RGBA32UI, GL_RGBA_INTEGER, GL_UNSIGNED_INT, 4, true, false},
   {"r16f", GL_R16F, GL_RED, GL_HALF_FLOAT, 1, false, true},
};

static const struct fmt *fm;
static int tw = 256, th = 256;

static uint32_t
hash(unsigned k, unsigned x, unsigned y, unsigned c)
{
   uint32_t v = x * 0x9e3779b1u ^ y * 0x85ebca77u ^ c * 0xc2b2ae3du ^
                k * 0x27d4eb2fu;

   v ^= v >> 15;
   v *= 0x2c1b3c6du;
   return v ^ v >> 12;
}

/* the value of word (x, y, c) of pattern k, as the texel's 32 bits after
 * the driver stores it (a half: its value as an F32) */
static uint32_t
want(unsigned k, unsigned x, unsigned y, unsigned c)
{
   uint32_t h = hash(k, x, y, c);
   float f;

   if (fm->uint)
      return h;
   /* exact in F32 (and in F16: 11 bits) */
   f = fm->half ? (float)(h & 0x7ff) / 8.0f : (float)(h & 0xfffff) / 1024.0f;
   memcpy(&h, &f, 4);
   return h;
}

static uint16_t
to_half(float f)
{
   /* f is (h & 0x7ff) / 8: 0 or a normal half */
   uint32_t b;
   int e;

   if (f == 0.0f)
      return 0;
   memcpy(&b, &f, 4);
   e = (int)(b >> 23 & 0xff) - 127 + 15;
   return (uint16_t)(e << 10 | (b >> 13 & 0x3ff));
}

/* pattern k's texels of the box, in the upload's format */
static void *
texels(unsigned k, int x0, int y0, int w, int h)
{
   unsigned sz = fm->half ? 2 : 4;
   uint8_t *p = malloc((size_t)w * h * fm->n * sz), *o = p;

   for (int y = y0; y < y0 + h; y++)
      for (int x = x0; x < x0 + w; x++)
         for (unsigned c = 0; c < fm->n; c++, o += sz) {
            uint32_t v = want(k, x, y, c);

            if (fm->half) {
               float f;
               uint16_t hv;

               memcpy(&f, &v, 4);
               hv = to_half(f);
               memcpy(o, &hv, 2);
            } else {
               memcpy(o, &v, 4);
            }
         }
   return p;
}

static GLuint
program(void)
{
   static const char *vs =
      "#version 300 es\nin vec2 p; void main(){ gl_Position = vec4(p, 0, 1); }\n";
   char fs[512];
   GLuint pr = glCreateProgram(), s;
   const char *src[1];
   GLint ok;

   snprintf(fs, sizeof(fs),
            "#version 300 es\nprecision highp float; precision highp int;\n"
            "uniform highp %s t; uniform int c, lod; out vec4 o;\n"
            "void main(){ uvec4 v = %s(texelFetch(t, ivec2(gl_FragCoord.xy), "
            "lod));\n uint w = c == 0 ? v.x : c == 1 ? v.y : c == 2 ? v.z : v.w;\n"
            " o = vec4((uvec4(w) >> uvec4(0u, 8u, 16u, 24u)) & 0xffu) / 255.0; }\n",
            fm->uint ? "usampler2D" : "sampler2D",
            fm->uint ? "uvec4" : "floatBitsToUint");
   s = glCreateShader(GL_VERTEX_SHADER);
   src[0] = vs;
   glShaderSource(s, 1, src, NULL);
   glCompileShader(s);
   glAttachShader(pr, s);
   s = glCreateShader(GL_FRAGMENT_SHADER);
   src[0] = fs;
   glShaderSource(s, 1, src, NULL);
   glCompileShader(s);
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      char log[1024];

      glGetShaderInfoLog(s, sizeof(log), NULL, log);
      fprintf(stderr, "fragment shader: %s\n", log);
      exit(2);
   }
   glAttachShader(pr, s);
   glBindAttribLocation(pr, 0, "p");
   glLinkProgram(pr);
   glUseProgram(pr);
   return pr;
}

static void
quad(void)
{
   static const float v[] = {-1, -1, 1, -1, -1, 1, 1, 1};

   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, v);
   glEnableVertexAttribArray(0);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

/* every word of level lod against pattern k, box (bx, by, bw, bh) of
 * pattern kb over it (bw 0: none) */
static int
check(GLuint pr, int lod, unsigned k, int bx, int by, int bw, int bh,
      unsigned kb, int *words, const char *what)
{
   int w = tw >> lod ? tw >> lod : 1, h = th >> lod ? th >> lod : 1, bad = 0;
   uint8_t *px = malloc((size_t)w * h * 4);

   glViewport(0, 0, w, h);
   glUniform1i(glGetUniformLocation(pr, "lod"), lod);
   for (unsigned c = 0; c < fm->n; c++) {
      glUniform1i(glGetUniformLocation(pr, "c"), (int)c);
      quad();
      glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
      for (int y = 0; y < h; y++)
         for (int x = 0; x < w; x++) {
            const uint8_t *q = px + ((size_t)y * w + x) * 4;
            uint32_t got = q[0] | q[1] << 8 | q[2] << 16 | (uint32_t)q[3] << 24;
            bool in = bw && x >= bx && x < bx + bw && y >= by && y < by + bh;
            uint32_t e = in ? want(kb, x, y, c) : want(k, x, y, c);

            (*words)++;
            if (got != e) {
               if (bad < 5)
                  fprintf(stderr, "%s: (%d,%d) c%u: %08x, want %08x\n", what,
                          x, y, c, got, e);
               bad++;
            }
         }
   }
   free(px);
   return bad;
}

int
main(int argc, char **argv)
{
   const char *fname = "r32f";
   double secs = 3;
   bool all = false, mip = false;
   int o;
   EGLDisplay dpy;
   EGLConfig cfg;
   EGLint n;
   static const EGLint cattr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                                  EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                                  EGL_NONE};
   static const EGLint sattr[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
   static const EGLint xattr[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
   GLuint tex, ctex, fbo, pr;
   void *p0, *p1;

   while ((o = getopt(argc, argv, "f:z:s:ma")) != -1) {
      switch (o) {
      case 'f': fname = optarg; break;
      case 'z':
         if (sscanf(optarg, "%dx%d", &tw, &th) != 2)
            tw = th = atoi(optarg);
         break;
      case 's': secs = atof(optarg); break;
      case 'm': mip = true; break;
      case 'a': all = true; break;
      default: return 2;
      }
   }
   for (unsigned i = 0; i < sizeof(fmts) / sizeof(fmts[0]); i++)
      if (!strcmp(fname, fmts[i].name))
         fm = &fmts[i];
   if (!fm || tw < 1 || th < 1) {
      fprintf(stderr, "format or size?\n");
      return 2;
   }
   dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   if (!eglInitialize(dpy, NULL, NULL) ||
       !eglChooseConfig(dpy, cattr, &cfg, 1, &n) || !n) {
      fprintf(stderr, "no EGL\n");
      return 2;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   if (!eglMakeCurrent(dpy, eglCreatePbufferSurface(dpy, cfg, sattr),
                       eglCreatePbufferSurface(dpy, cfg, sattr),
                       eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xattr))) {
      fprintf(stderr, "no context\n");
      return 2;
   }
   pr = program();
   glUniform1i(glGetUniformLocation(pr, "t"), 0);
   /* the read target: RGBA8, the level's size */
   glGenTextures(1, &ctex);
   glBindTexture(GL_TEXTURE_2D, ctex);
   glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, tw, th);
   glGenFramebuffers(1, &fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                          ctex, 0);
   glGenTextures(1, &tex);
   glBindTexture(GL_TEXTURE_2D, tex);
   {
      int levels = 1;

      while (mip && (tw >> levels || th >> levels))
         levels++;
      glTexStorage2D(GL_TEXTURE_2D, levels, fm->ifmt, tw, th);
   }
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                   mip ? GL_NEAREST_MIPMAP_NEAREST : GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
   p0 = texels(0, 0, 0, tw, th);
   p1 = texels(1, 0, 0, tw, th);

   if (all) {
      int bx = tw / 8 + 3, by = th / 8 + 5, bw = tw / 2 + 1, bh = th / 4 + 3;
      int words = 0, b0, b1, b2 = 0;
      void *pb;

      bx = bx < tw ? bx : 0;
      by = by < th ? by : 0;
      bw = bx + bw <= tw ? bw : tw - bx;
      bh = by + bh <= th ? bh : th - by;
      pb = texels(1, bx, by, bw, bh);
      glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, tw, th, fm->f, fm->type, p0);
      b0 = check(pr, 0, 0, 0, 0, 0, 0, 0, &words, "uploaded");
      glTexSubImage2D(GL_TEXTURE_2D, 0, bx, by, bw, bh, fm->f, fm->type, pb);
      b1 = check(pr, 0, 0, bx, by, bw, bh, 1, &words, "box");
      if (mip && (tw > 1 || th > 1)) {
         int w1 = tw > 1 ? tw / 2 : 1, h1 = th > 1 ? th / 2 : 1;
         void *p2 = texels(2, 0, 0, w1, h1);

         glTexSubImage2D(GL_TEXTURE_2D, 1, 0, 0, w1, h1, fm->f, fm->type, p2);
         b2 = check(pr, 1, 2, 0, 0, 0, 0, 0, &words, "level 1");
         free(p2);
      }
      free(pb);
      printf("sgx_floatup: %dx%d %s%s upload, box, level 1: %d, %d, %d of %d "
             "words wrong, GL error %#x: %s\n",
             tw, th, fm->name, mip ? " mipmapped" : "", b0, b1, b2, words,
             glGetError(), b0 + b1 + b2 ? "FAIL" : "PASS");
      return b0 + b1 + b2 ? 1 : 0;
   }

   {
      struct timespec a, b;
      int frames = 0;
      double dt;

      glViewport(0, 0, 16, 16);
      glUniform1i(glGetUniformLocation(pr, "c"), 0);
      glUniform1i(glGetUniformLocation(pr, "lod"), 0);
      glFinish();
      clock_gettime(CLOCK_MONOTONIC, &a);
      do {
         glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, tw, th, fm->f, fm->type,
                         frames & 1 ? p1 : p0);
         quad();
         frames++;
         if (frames % 8 == 0)
            glFinish();
         clock_gettime(CLOCK_MONOTONIC, &b);
         dt = b.tv_sec - a.tv_sec + (b.tv_nsec - a.tv_nsec) * 1e-9;
      } while (dt < secs);
      glFinish();
      clock_gettime(CLOCK_MONOTONIC, &b);
      dt = b.tv_sec - a.tv_sec + (b.tv_nsec - a.tv_nsec) * 1e-9;
      printf("sgx_floatup: %dx%d %s uploaded: %.3f ms a frame over %d frames, "
             "GL error %#x\n",
             tw, th, fm->name, dt * 1e3 / frames, frames, glGetError());
   }
   return 0;
}
