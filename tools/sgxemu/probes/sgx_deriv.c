/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * What dFdx and dFdy give on each pixel of a 2 x 2 quad: the sign, which pixels
 * are paired, and whether a quad's two rows (or columns) get a value each
 * (fine) or one between them (coarse).  A FRAME_PX x FRAME_PX pbuffer is drawn
 * four times, each time writing one derivative of a known function of
 * gl_FragCoord, highp, as (OUT_ZERO + 2 d) / 255 in red, so the byte is OUT_ZERO + 2 d:
 *
 *   dx_xy  dFdx(x * y)   y of the pixel's own row (fine) or of one row of its quad (coarse)
 *   dy_xy  dFdy(x * y)   x of the pixel's own column, or of one column; its sign
 *   dx_xx  dFdx(x * x)   2 x + 1 of the quad's left pixel: which columns pair, and the sign
 *   dy_yy  dFdy(y * y)   the same for rows
 *
 * (x, y) are window coordinates, pixel centers at n + 0.5, so the exact values are
 * half-integers for dx_xy and dy_xy and integers for the others.  For each pass it
 * prints 2 d for the frame's lower-left WINDOW_PX x WINDOW_PX pixels (GL rows, top
 * row first), then the counts of pixels whose d is the fine value, the value of the
 * quad's other row or column, and neither.  GLES2 with OES_standard_derivatives, or
 * with "es3" an ES 3.0 context and GLSL ES 3.00 (our SGX544 driver gives dFdx there:
 * SGX_ES3=1 MESA_GLES_VERSION_OVERRIDE=3.0).
 *
 *   sgx_deriv [es3] [PPM]      PPM: the last pass's frame, top row first
 *
 * PC, over the emulator:   cc -o sgx_deriv sgx_deriv.c -lEGL -lGLESv2
 *   LD_PRELOAD=libfakegpu-emu.so EGL_PLATFORM=surfaceless ./sgx_deriv
 * Tablet (armhf, the musl libraries):  zig cc -target arm-linux-musleabihf
 *   -mcpu=cortex_a8 -I<install>/include -o sgx_deriv sgx_deriv.c
 *   <install>/lib/libEGL.so.1.0.0 <install>/lib/libGLESv2.so.2.0.0
 */
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <stdio.h>
#include <string.h>

#define FRAME_PX      32
#define WINDOW_PX     8          /* the pixels printed in full */
#define RGBA_BYTES    4
#define CORNERS       4
#define OUT_ZERO      128        /* the red byte for d = 0; 2 d from -128 to 127 */
#define OUT_ZERO_S    "128.0"
#define BYTE_MAX_S    "255.0"
#define PPM_MAXVAL    255

enum pass { DX_XY, DY_XY, DX_XX, DY_YY, PASSES };

static const char *pass_name[PASSES] = {"dx_xy", "dy_xy", "dx_xx", "dy_yy"};
static const char *pass_expr[PASSES] = {"dFdx(p.x * p.y)", "dFdy(p.x * p.y)", "dFdx(p.x * p.x)",
                                        "dFdy(p.y * p.y)"};

static int es3;

static GLuint
program(enum pass ps)
{
   static char fs[1024];
   const char *vs = "attribute vec2 a;\n"
                    "void main(){ gl_Position = vec4(a, 0.0, 1.0); }\n";
   const char *src[2] = {vs, fs};
   GLenum ty[2] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER};
   GLuint p = glCreateProgram();

   const char *vs3 = "#version 300 es\nin vec2 a;\n"
                     "void main(){ gl_Position = vec4(a, 0.0, 1.0); }\n";

   if (es3) {
      src[0] = vs3;
      snprintf(fs, sizeof fs,
               "#version 300 es\nprecision highp float; out vec4 o;\n"
               "void main(){ vec2 p = gl_FragCoord.xy; float d = %s;\n"
               "  o = vec4((" OUT_ZERO_S " + 2.0 * d) / " BYTE_MAX_S ", 0.0, 0.0, 1.0); }\n",
               pass_expr[ps]);
   } else
   snprintf(fs, sizeof fs,
            "#extension GL_OES_standard_derivatives : enable\n"
            "#ifdef GL_FRAGMENT_PRECISION_HIGH\nprecision highp float;\n#else\n"
            "precision mediump float;\n#endif\n"
            "void main(){ vec2 p = gl_FragCoord.xy; float d = %s;\n"
            "  gl_FragColor = vec4((" OUT_ZERO_S " + 2.0 * d) / " BYTE_MAX_S ", 0.0, 0.0, 1.0); }\n",
            pass_expr[ps]);
   for (int i = 0; i < 2; i++) {
      GLuint sh = glCreateShader(ty[i]);
      GLint ok;

      glShaderSource(sh, 1, &src[i], NULL);
      glCompileShader(sh);
      glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
      if (!ok) {
         char l[1024];

         glGetShaderInfoLog(sh, sizeof l, NULL, l);
         printf("compile: %s\n", l);
      }
      glAttachShader(p, sh);
   }
   glBindAttribLocation(p, 0, "a");
   glLinkProgram(p);
   return p;
}

/* twice the derivative a pixel's red byte stands for */
static int
twice_d(const unsigned char *px)
{
   return (int)px[0] - OUT_ZERO;
}

/* twice the fine value at pixel (x, y), and twice the value the quad's other row/column has */
static void
expected(enum pass ps, int x, int y, int *fine, int *other)
{
   int ox = x ^ 1, oy = y ^ 1;           /* the quad's other column and row */

   /* twice a center n + 0.5 is 2 n + 1 */
   switch (ps) {
   case DX_XY: *fine = 2 * y + 1; *other = 2 * oy + 1; break;
   case DY_XY: *fine = 2 * x + 1; *other = 2 * ox + 1; break;
   case DX_XX: *fine = 2 * (2 * (x & ~1) + 2); *other = -*fine; break;   /* right less left */
   default:    *fine = 2 * (2 * (y & ~1) + 2); *other = -*fine; break;
   }
}

int
main(int argc, char **argv)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint ca[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                  EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_NONE};
   EGLint pa[] = {EGL_WIDTH, FRAME_PX, EGL_HEIGHT, FRAME_PX, EGL_NONE};
   EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   const char *ppm = NULL;
   EGLConfig c;
   EGLint n;
   static unsigned char px[FRAME_PX * FRAME_PX * RGBA_BYTES];
   static const float q[CORNERS * 2] = {-1, -1, 1, -1, -1, 1, 1, 1};
   const char *ext;

   for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "es3"))
         es3 = 1;
      else
         ppm = argv[i];
   }
   if (es3)
      xa[1] = 3;
   if (!eglInitialize(d, NULL, NULL)) {
      printf("eglInitialize failed\n");
      return 1;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   eglChooseConfig(d, ca, &c, 1, &n);
   EGLSurface s = eglCreatePbufferSurface(d, c, pa);
   EGLContext x = eglCreateContext(d, c, EGL_NO_CONTEXT, xa);
   if (!eglMakeCurrent(d, s, s, x)) {
      printf("no context 0x%x\n", eglGetError());
      return 1;
   }
   ext = (const char *)glGetString(GL_EXTENSIONS);
   printf("%s, OES_standard_derivatives %s\n", glGetString(GL_VERSION),
          ext && strstr(ext, "GL_OES_standard_derivatives") ? "yes" : "NO");
   glViewport(0, 0, FRAME_PX, FRAME_PX);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, q);
   glEnableVertexAttribArray(0);

   for (int ps = 0; ps < PASSES; ps++) {
      GLuint p = program((enum pass)ps);
      unsigned nfine = 0, nother = 0, nneither = 0;

      glUseProgram(p);
      glClearColor(0, 0, 0, 1);
      glClear(GL_COLOR_BUFFER_BIT);
      glDrawArrays(GL_TRIANGLE_STRIP, 0, CORNERS);
      glReadPixels(0, 0, FRAME_PX, FRAME_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);
      printf("== %s %s: 2d, GL rows %d..0\n", pass_name[ps], pass_expr[ps], WINDOW_PX - 1);
      for (int yy = WINDOW_PX - 1; yy >= 0; yy--) {
         printf("  ");
         for (int xx = 0; xx < WINDOW_PX; xx++)
            printf(" %4d", twice_d(&px[RGBA_BYTES * (yy * FRAME_PX + xx)]));
         printf("\n");
      }
      for (int yy = 0; yy < FRAME_PX; yy++)
         for (int xx = 0; xx < FRAME_PX; xx++) {
            int v = twice_d(&px[RGBA_BYTES * (yy * FRAME_PX + xx)]), fine, other;

            expected((enum pass)ps, xx, yy, &fine, &other);
            if (v == fine)
               nfine++;
            else if (v == other)
               nother++;
            else
               nneither++;
         }
      printf("%s fine %u other %u neither %u\n", pass_name[ps], nfine, nother, nneither);
      glDeleteProgram(p);
   }

   if (ppm) {
      FILE *fp = fopen(ppm, "wb");

      if (fp) {
         fprintf(fp, "P6\n%d %d\n%d\n", FRAME_PX, FRAME_PX, PPM_MAXVAL);
         for (int yy = FRAME_PX - 1; yy >= 0; yy--)
            for (int xx = 0; xx < FRAME_PX; xx++)
               fwrite(&px[RGBA_BYTES * (yy * FRAME_PX + xx)], 1, 3, fp);
         fclose(fp);
      }
   }
   GLenum e = glGetError();
   printf("GL error 0x%x\n", e);
   return e != GL_NO_ERROR;
}
