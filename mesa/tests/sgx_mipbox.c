/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * glGenerateMipmap through the CPU blit (issue #131): random texels, every
 * level read back with glGetTexImage.  A level exactly half the one above in
 * both directions, in an 8-bit UNORM linear format, must be its exact 2x2
 * box (each byte the average of four, an exact half to even).  sRGB levels
 * must stay within 1 of the box of the decoded texels (the float path), and
 * other levels (odd sizes, 2x1 -> 1x1) within 1 of a bilinear sample of the
 * level above.  Luminance formats aren't render targets: st/mesa builds their
 * levels itself (truncating), so they only need to be within 1 of the box.
 * It prints the time of a 512x512 upload plus its mipmaps.
 *
 *   sgx_mipbox [case...]
 *
 * zig cc -target x86_64-linux-gnu.2.36 -I<mesa include> -o sgx_mipbox
 * sgx_mipbox.c -ldl -lm
 */
#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#define EGL_EGL_PROTOTYPES 0
#define GL_GLEXT_PROTOTYPES 1
#include <EGL/egl.h>
#include <GL/gl.h>
#include <GL/glext.h>

#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))

static PFNEGLGETPROCADDRESSPROC gpa;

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
#define G(n) static __typeof__(&n) n##_
#define GET(n) n##_ = L(#n)

G(glGenTextures);
G(glBindTexture);
G(glTexImage2D);
G(glTexParameteri);
G(glGenerateMipmap);
G(glGetTexImage);
G(glGetTexLevelParameteriv);
G(glPixelStorei);
G(glFinish);
G(glGetError);
G(glGetString);

struct tcase {
   const char *name;
   GLenum internal, format;
   unsigned bpp, w, h;
   int srgb, loose;
};

static const struct tcase cases[] = {
   {"rgba8", GL_RGBA8, GL_RGBA, 4, 128, 128, 0},
   {"bgra8", GL_RGBA8, GL_BGRA, 4, 128, 128, 0},
   {"rgba8_wide", GL_RGBA8, GL_RGBA, 4, 64, 16, 0},
   {"rgba8_odd", GL_RGBA8, GL_RGBA, 4, 37, 23, 0},
   {"rgb8", GL_RGB8, GL_RGB, 3, 64, 64, 0},
   {"l8", GL_LUMINANCE8, GL_LUMINANCE, 1, 64, 64, 0, 1},
   {"la8", GL_LUMINANCE8_ALPHA8, GL_LUMINANCE_ALPHA, 2, 64, 64, 0, 1},
   {"srgb8_a8", GL_SRGB8_ALPHA8, GL_RGBA, 4, 64, 64, 1},
};

static double
now_ms(void)
{
   struct timespec t;

   clock_gettime(CLOCK_MONOTONIC, &t);
   return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static float
s2l(unsigned v)
{
   float c = v / 255.0f;

   return c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f);
}

static unsigned
l2s(float l)
{
   float c = l <= 0.0031308f ? l * 12.92f : 1.055f * powf(l, 1 / 2.4f) - 0.055f;

   return (unsigned)lrintf(fminf(fmaxf(c, 0), 1) * 255);
}

/* level n against level n - 1 (as read back): the number of bad bytes */
static unsigned
check_level(const struct tcase *c, const uint8_t *up, unsigned uw,
            unsigned uh, const uint8_t *lv, unsigned w, unsigned h)
{
   int half = uw == 2 * w && uh == 2 * h, exact = !c->srgb && !c->loose && half;
   unsigned bad = 0, bpp = c->bpp;

   for (unsigned y = 0; y < h; y++) {
      for (unsigned x = 0; x < w; x++) {
         /* the 2x2 (or 2x1, 1x2) block above, clamped to the level */
         unsigned x0 = MIN(2 * x, uw - 1), x1 = MIN(2 * x + 1, uw - 1);
         unsigned y0 = MIN(2 * y, uh - 1), y1 = MIN(2 * y + 1, uh - 1);

         for (unsigned k = 0; k < bpp; k++) {
            unsigned a = up[(y0 * uw + x0) * bpp + k],
                     b = up[(y0 * uw + x1) * bpp + k],
                     d = up[(y1 * uw + x0) * bpp + k],
                     e = up[(y1 * uw + x1) * bpp + k];
            unsigned got = lv[(y * w + x) * bpp + k], want;
            int tol = 1;

            if (exact) {
               unsigned s = a + b + d + e;

               want = (s + 1 + ((s >> 2) & 1)) >> 2;
               tol = 0;
            } else if (c->srgb && k < 3) {
               want = l2s((s2l(a) + s2l(b) + s2l(d) + s2l(e)) / 4);
            } else if (half) {
               want = (unsigned)lrintf((a + b + d + e) / 4.0f);
            } else {
               /* not exactly half: a bilinear sample at the texel's centre */
               float fx = (x + 0.5f) * uw / w - 0.5f,
                     fy = (y + 0.5f) * uh / h - 0.5f;
               int sx0 = fx < 0 ? 0 : (int)fx, sy0 = fy < 0 ? 0 : (int)fy;
               int sx1 = MIN(sx0 + 1, (int)uw - 1),
                   sy1 = MIN(sy0 + 1, (int)uh - 1);
               float ax = fminf(fmaxf(fx - sx0, 0), 1),
                     ay = fminf(fmaxf(fy - sy0, 0), 1);
               float t0 = up[(sy0 * uw + sx0) * bpp + k] * (1 - ax) +
                          up[(sy0 * uw + sx1) * bpp + k] * ax;
               float t1 = up[(sy1 * uw + sx0) * bpp + k] * (1 - ax) +
                          up[(sy1 * uw + sx1) * bpp + k] * ax;

               want = (unsigned)lrintf(t0 * (1 - ay) + t1 * ay);
            }
            if (abs((int)got - (int)want) > tol) {
               if (bad < 3)
                  printf("  %s %ux%u (%u,%u)[%u]: got %u want %u\n", c->name,
                         w, h, x, y, k, got, want);
               bad++;
            }
         }
      }
   }
   return bad;
}

static int
run(const struct tcase *c)
{
   unsigned w = c->w, h = c->h, uw, uh, levels = 0, bad = 0;
   uint8_t *img = malloc(w * h * c->bpp), *up, *lv;
   GLuint t;

   srand(1311);
   for (unsigned i = 0; i < w * h * c->bpp; i++)
      img[i] = rand() & 0xff;
   glGenTextures_(1, &t);
   glBindTexture_(GL_TEXTURE_2D, t);
   glPixelStorei_(GL_UNPACK_ALIGNMENT, 1);
   glPixelStorei_(GL_PACK_ALIGNMENT, 1);
   glTexImage2D_(GL_TEXTURE_2D, 0, c->internal, w, h, 0, c->format,
                 GL_UNSIGNED_BYTE, img);
   glTexParameteri_(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                    GL_LINEAR_MIPMAP_LINEAR);
   glGenerateMipmap_(GL_TEXTURE_2D);
   up = malloc(w * h * c->bpp);
   lv = malloc(w * h * c->bpp);
   glGetTexImage_(GL_TEXTURE_2D, 0, c->format, GL_UNSIGNED_BYTE, up);
   if (memcmp(up, img, w * h * c->bpp)) {
      printf("%s: level 0 changed\n", c->name);
      bad++;
   }
   uw = w;
   uh = h;
   for (unsigned l = 1; uw > 1 || uh > 1; l++) {
      unsigned lw = uw > 1 ? uw / 2 : 1, lh = uh > 1 ? uh / 2 : 1;
      GLint gw = 0, gh = 0;

      glGetTexLevelParameteriv_(GL_TEXTURE_2D, l, GL_TEXTURE_WIDTH, &gw);
      glGetTexLevelParameteriv_(GL_TEXTURE_2D, l, GL_TEXTURE_HEIGHT, &gh);
      if ((unsigned)gw != lw || (unsigned)gh != lh) {
         printf("%s: level %u is %dx%d, not %ux%u\n", c->name, l, gw, gh, lw,
                lh);
         bad++;
         break;
      }
      glGetTexImage_(GL_TEXTURE_2D, l, c->format, GL_UNSIGNED_BYTE, lv);
      bad += check_level(c, up, uw, uh, lv, lw, lh);
      memcpy(up, lv, lw * lh * c->bpp);
      uw = lw;
      uh = lh;
      levels++;
   }
   if (glGetError_() != GL_NO_ERROR) {
      printf("%s: GL error\n", c->name);
      bad++;
   }
   printf("%s %s: %ux%u, %u levels, %u bad bytes\n", bad ? "FAIL" : "PASS",
          c->name, w, h, levels, bad);
   free(img);
   free(up);
   free(lv);
   return !!bad;
}

/* the issue's figure: a 512x512 upload plus its mipmaps */
static void
bench(GLenum format)
{
   const unsigned n = 512;
   uint8_t *img = malloc(n * n * 4);
   double best = 1e9;
   GLuint t;

   for (unsigned i = 0; i < n * n * 4; i++)
      img[i] = i * 2654435761u >> 24;
   glGenTextures_(1, &t);
   glBindTexture_(GL_TEXTURE_2D, t);
   for (int r = 0; r < 5; r++) {
      uint8_t px[4];
      double t0 = now_ms();

      glTexImage2D_(GL_TEXTURE_2D, 0, GL_RGBA8, n, n, 0, format,
                    GL_UNSIGNED_BYTE, img);
      glGenerateMipmap_(GL_TEXTURE_2D);
      /* waits for the levels */
      glGetTexImage_(GL_TEXTURE_2D, 9, format, GL_UNSIGNED_BYTE, px);
      best = fmin(best, now_ms() - t0);
   }
   printf("bench %s 512x512 upload + mipmaps: %.1f ms (best of 5)\n",
          format == GL_BGRA ? "bgra" : "rgba", best);
   free(img);
}

int
main(int argc, char **argv)
{
   void *egl = dlopen("libEGL.so.1", RTLD_NOW);
   if (!egl)
      return 2;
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
   if (!initialize(d, NULL, NULL))
      return 2;
   bindapi(EGL_OPENGL_API);
   EGLint ca[] = {EGL_SURFACE_TYPE,    EGL_PBUFFER_BIT, EGL_RED_SIZE, 8,
                  EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,  EGL_NONE};
   EGLConfig cfg;
   EGLint n = 0;
   if (!chooseconfig(d, ca, &cfg, 1, &n) || !n)
      return 2;
   EGLint sa[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
   EGLSurface s = createpbuffer(d, cfg, sa);
   EGLContext c = createcontext(d, cfg, EGL_NO_CONTEXT, NULL);
   if (!s || !c || !makecurrent(d, s, s, c))
      return 2;
   GET(glGenTextures);
   GET(glBindTexture);
   GET(glTexImage2D);
   GET(glTexParameteri);
   GET(glGenerateMipmap);
   GET(glGetTexImage);
   GET(glGetTexLevelParameteriv);
   GET(glPixelStorei);
   GET(glFinish);
   GET(glGetError);
   GET(glGetString);
   printf("renderer: %s\n", glGetString_(GL_RENDERER));

   int fails = 0, ran = 0;

   for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
      int want = argc < 2;

      for (int a = 1; a < argc; a++)
         want |= !strcmp(argv[a], cases[i].name);
      if (want) {
         fails += run(&cases[i]);
         ran++;
      }
   }
   if (argc < 2) {
      bench(GL_BGRA);
      bench(GL_RGBA);
   }
   printf("%s: %d of %d cases failed\n", fails ? "FAIL" : "PASS", fails, ran);
   return !!fails;
}
