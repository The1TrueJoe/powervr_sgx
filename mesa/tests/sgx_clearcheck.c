/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_clearcheck: glClear a GLES2 pbuffer to a few colours and read every
 * pixel back.  Exit 0 when all are right.
 *
 *   sgx_clearcheck [W H]   (default 64 64)
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>

static const float colours[][4] = {
   {0.0f, 1.0f, 0.0f, 1.0f},
   {1.0f, 0.0f, 0.0f, 1.0f},
   {0.2f, 0.4f, 0.6f, 0.8f},
};

static unsigned char
u8(float f)
{
   return (unsigned char)(f * 255.0f + 0.5f);
}

int
main(int argc, char **argv)
{
   int w = argc > 2 ? atoi(argv[1]) : 64, h = argc > 2 ? atoi(argv[2]) : 64;
   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint n = 0;
   EGLConfig cfg;
   static const EGLint cattr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                                  EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                                  EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
   static const EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   EGLint pb_attr[] = {EGL_WIDTH, w, EGL_HEIGHT, h, EGL_NONE};
   EGLSurface surf;
   EGLContext ctx;
   unsigned char *px = malloc((size_t)w * h * 4);
   int bad_total = 0;

   setvbuf(stdout, NULL, _IONBF, 0);
   if (!px || !eglInitialize(dpy, NULL, NULL) ||
       !eglChooseConfig(dpy, cattr, &cfg, 1, &n) || !n) {
      printf("no EGL config: %#x\n", eglGetError());
      return 2;
   }
   surf = eglCreatePbufferSurface(dpy, cfg, pb_attr);
   ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
   if (!surf || !ctx || !eglMakeCurrent(dpy, surf, surf, ctx)) {
      printf("no context: %#x\n", eglGetError());
      return 2;
   }
   printf("%s, %dx%d\n", (const char *)glGetString(GL_RENDERER), w, h);

   for (unsigned c = 0; c < sizeof(colours) / sizeof(colours[0]); c++) {
      const float *k = colours[c];
      unsigned char want[4] = {u8(k[0]), u8(k[1]), u8(k[2]), u8(k[3])};
      int bad = 0, first = -1;

      glClearColor(k[0], k[1], k[2], k[3]);
      glClear(GL_COLOR_BUFFER_BIT);
      glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
      for (int i = 0; i < w * h; i++) {
         const unsigned char *p = px + 4 * i;

         if (abs(p[0] - want[0]) > 1 || abs(p[1] - want[1]) > 1 ||
             abs(p[2] - want[2]) > 1 || abs(p[3] - want[3]) > 1) {
            if (first < 0)
               first = i;
            bad++;
         }
      }
      printf("clear %u (%02x%02x%02x%02x): %d/%d pixels right", c, want[0], want[1],
             want[2], want[3], w * h - bad, w * h);
      if (first >= 0)
         printf(", first wrong (%d,%d) %02x%02x%02x%02x", first % w, first / w,
                px[4 * first], px[4 * first + 1], px[4 * first + 2], px[4 * first + 3]);
      printf(", GL error %#x\n", glGetError());
      if (bad && getenv("SGX_CLEARCHECK_MAP")) /* a tile of 16x16 a character: . right, x wrong */
         for (int ty = 0; ty < (h + 15) / 16; ty++) {
            for (int tx = 0; tx < (w + 15) / 16; tx++) {
               int ok = 1;

               for (int y = ty * 16; y < ty * 16 + 16 && y < h; y++)
                  for (int x = tx * 16; x < tx * 16 + 16 && x < w; x++)
                     ok &= !memcmp(px + 4 * (y * w + x), want, 4);
               putchar(ok ? '.' : 'x');
            }
            putchar('\n');
         }
      if (bad && getenv("SGX_CLEARCHECK_ROWS")) { /* right pixels per row (GL's, bottom first) */
         for (int y = 0; y < h; y++) {
            int ok = 0;

            for (int x = 0; x < w; x++)
               ok += !memcmp(px + 4 * (y * w + x), want, 4);
            printf("%d%c", ok, y % 16 == 15 ? '\n' : ' ');
         }
         printf("\nrow 0: ");
         for (int x = 0; x < w && x < 24; x++)
            printf("%02x%02x%02x%02x ", px[4 * x], px[4 * x + 1], px[4 * x + 2], px[4 * x + 3]);
         printf("\n");
      }
      bad_total += bad;
   }
   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglTerminate(dpy);
   printf("%s\n", bad_total ? "FAIL" : "PASS");
   return bad_total ? 1 : 0;
}
