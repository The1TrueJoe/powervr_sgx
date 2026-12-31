/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * Which pixel a 1-px line lights where its long edge passes a pixel center
 * within a few 1/256 px.  GL's line is a parallelogram, half a pixel either
 * side across the minor axis; each line here is placed so that at one test
 * column (x-major) or row (y-major) its lower (left) edge lies DELTA px from
 * the center of pixel P.  With the parallelogram exact, P lights when the
 * edge is at or below the center (DELTA <= 0) and the pixel past it (P + 1)
 * when it is above (DELTA > 0); exactly one of the two lights either way.
 * The lines are x-major and y-major, drawn in both directions, at several
 * slopes, each in its own 16 x 16 cell of a 256 x 256 pbuffer, white on
 * black, GLES2.  For each it prints the pixels lit along the test column or
 * row (P - 1 to P + 2) and what the exact parallelogram lights.
 *
 *   sgx_lineedge [coarse] [PPM]   PPM: the whole frame as a binary PPM, top row first;
 *                                 coarse: DELTA in 1/16 px steps over +-1/2 px;
 *                                 denom=N steps=M: DELTA in 1/N px steps over +-M/N px
 *
 * PC, over the emulator:   cc -o sgx_lineedge sgx_lineedge.c -lEGL -lGLESv2
 *   LD_PRELOAD=libfakegpu-emu.so EGL_PLATFORM=surfaceless ./sgx_lineedge
 * Tablet (armhf, the musl libraries):  zig cc -target arm-linux-musleabihf
 *   -mcpu=cortex_a8 -I<install>/include -o sgx_lineedge sgx_lineedge.c
 *   <install>/lib/libEGL.so.1.0.0 <install>/lib/libGLESv2.so.2.0.0
 */
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FRAME_PX           512
#define CELL_PX            16
#define CELLS_PER_ROW      (FRAME_PX / CELL_PX)
#define CELL_TEST_OFFSET   8     /* the test column (row) and P within a cell */
#define LINE_HALF_LEN_PX   5.3f  /* half the line's length along its major axis */
#define EDGE_HALF_PX       0.5f  /* the parallelogram's half width */
#define PIXEL_CENTER       0.5f
#define DELTA_DENOM_FINE   256   /* DELTA in 1/256 px ... */
#define DELTA_STEPS_FINE   3     /* from -3/256 to +3/256 px */
#define DELTA_DENOM_COARSE 16    /* or, with "coarse", in 1/16 px */
#define DELTA_STEPS_COARSE 8     /* from -1/2 to +1/2 px */
#define SHOW_BEFORE        1     /* pixels shown before P */
#define SHOW_AFTER         2     /* and after it */
#define RGBA_BYTES         4
#define LIT_MIN            128   /* a pixel's red at or above this is lit */
#define NDC_HALF           (FRAME_PX / 2.0f)
#define PPM_MAXVAL         255

enum major { MAJOR_X, MAJOR_Y };

static const float slopes[] = {0.0f, 0.125f, 0.4f, -0.4f, 0.9f, -0.9f};
#define SLOPES (sizeof(slopes) / sizeof(slopes[0]))

static GLuint
program(void)
{
   /* window coordinates in, as given: NDC = p / half - 1 */
   const char *vs = "attribute vec2 p; uniform float halfpx;\n"
                    "void main(){ gl_Position = vec4(p / halfpx - 1.0, 0.0, 1.0); }\n";
   const char *fs = "precision mediump float;\n"
                    "void main(){ gl_FragColor = vec4(1.0); }\n";
   const char *src[2] = {vs, fs};
   GLenum ty[2] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER};
   GLuint p = glCreateProgram();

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
   }
   glBindAttribLocation(p, 0, "p");
   glLinkProgram(p);
   return p;
}

struct line {
   enum major major;
   int reverse;        /* drawn from the high end to the low */
   float slope;        /* minor per major */
   int delta;          /* the edge's distance from P's center, DELTA_UNIT_PX steps */
   int test, p;        /* the test column (row) and P, in pixels */
   float v[4];         /* x0 y0 x1 y1 */
};

static int delta_denom = DELTA_DENOM_FINE, delta_steps = DELTA_STEPS_FINE;

static void
place(struct line *l, unsigned cell)
{
   int cx = (int)(cell % CELLS_PER_ROW) * CELL_PX, cy = (int)(cell / CELLS_PER_ROW) * CELL_PX;
   int test = (l->major == MAJOR_X ? cx : cy) + CELL_TEST_OFFSET;
   int p = (l->major == MAJOR_X ? cy : cx) + CELL_TEST_OFFSET;
   /* the line's minor coordinate at the test pixel's center: its lower edge DELTA from P's center */
   float at = (float)test + PIXEL_CENTER;
   float minor = (float)p + PIXEL_CENTER + EDGE_HALF_PX + (float)l->delta / (float)delta_denom;
   float a0 = at - LINE_HALF_LEN_PX, a1 = at + LINE_HALF_LEN_PX;
   float m0 = minor - LINE_HALF_LEN_PX * l->slope, m1 = minor + LINE_HALF_LEN_PX * l->slope;
   float e[4];

   if (l->major == MAJOR_X) {
      e[0] = a0, e[1] = m0, e[2] = a1, e[3] = m1;
   } else {
      e[0] = m0, e[1] = a0, e[2] = m1, e[3] = a1;
   }
   if (l->reverse) {
      l->v[0] = e[2], l->v[1] = e[3], l->v[2] = e[0], l->v[3] = e[1];
   } else {
      memcpy(l->v, e, sizeof(e));
   }
   l->test = test;
   l->p = p;
}

int
main(int argc, char **argv)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint ca[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                  EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_NONE};
   EGLint pa[] = {EGL_WIDTH, FRAME_PX, EGL_HEIGHT, FRAME_PX, EGL_NONE};
   EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   EGLConfig c;
   EGLint n;
   static struct line lines[CELLS_PER_ROW * CELLS_PER_ROW];
   static float verts[CELLS_PER_ROW * CELLS_PER_ROW * 4];
   static unsigned char px[FRAME_PX * FRAME_PX * RGBA_BYTES];
   unsigned nl = 0, as_exact = 0;
   const char *ppm = NULL;

   for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "coarse")) {
         delta_denom = DELTA_DENOM_COARSE;
         delta_steps = DELTA_STEPS_COARSE;
      } else if (!strncmp(argv[i], "denom=", 6)) {
         delta_denom = atoi(argv[i] + 6);
      } else if (!strncmp(argv[i], "steps=", 6)) {
         delta_steps = atoi(argv[i] + 6);
      } else {
         ppm = argv[i];
      }
   }

   if ((unsigned)(2 * delta_steps + 1) * 2 * 2 * SLOPES > CELLS_PER_ROW * CELLS_PER_ROW) {
      printf("too many steps\n");
      return 1;
   }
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

   for (int m = MAJOR_X; m <= MAJOR_Y; m++)
      for (int r = 0; r < 2; r++)
         for (unsigned k = 0; k < SLOPES; k++)
            for (int dl = -delta_steps; dl <= delta_steps; dl++) {
               struct line *l = &lines[nl];

               l->major = (enum major)m;
               l->reverse = r;
               l->slope = slopes[k];
               l->delta = dl;
               place(l, nl);
               memcpy(&verts[nl * 4], l->v, sizeof(l->v));
               nl++;
            }

   GLuint p = program();
   glUseProgram(p);
   glUniform1f(glGetUniformLocation(p, "halfpx"), NDC_HALF);
   glViewport(0, 0, FRAME_PX, FRAME_PX);
   glClearColor(0, 0, 0, 1);
   glClear(GL_COLOR_BUFFER_BIT);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, verts);
   glEnableVertexAttribArray(0);
   glDrawArrays(GL_LINES, 0, (GLsizei)(nl * 2));
   glReadPixels(0, 0, FRAME_PX, FRAME_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);

   printf("# major dir slope delta(1/%dpx) test P | lit at P-1..P+2 | exact | same\n", delta_denom);
   for (unsigned i = 0; i < nl; i++) {
      const struct line *l = &lines[i];
      char lit[SHOW_BEFORE + SHOW_AFTER + 2] = {0};
      char want[sizeof(lit)] = {0};

      for (int k = -SHOW_BEFORE; k <= SHOW_AFTER; k++) {
         int q = l->p + k;
         int xx = l->major == MAJOR_X ? l->test : q, yy = l->major == MAJOR_X ? q : l->test;

         lit[k + SHOW_BEFORE] = px[RGBA_BYTES * (yy * FRAME_PX + xx)] >= LIT_MIN ? '#' : '.';
         /* exact: P when the edge is at or below P's center, P + 1 when above */
         want[k + SHOW_BEFORE] = k == (l->delta <= 0 ? 0 : 1) ? '#' : '.';
      }
      as_exact += strcmp(lit, want) == 0;
      printf("%c %c %6.3f %+d %3d %3d | %s | %s | %s\n", l->major == MAJOR_X ? 'x' : 'y',
             l->reverse ? '-' : '+', l->slope, l->delta, l->test, l->p, lit, want,
             strcmp(lit, want) ? "DIFF" : "ok");
   }
   printf("lines %u, as the exact parallelogram %u\n", nl, as_exact);

   if (ppm) {
      FILE *f = fopen(ppm, "wb");

      if (f) {
         fprintf(f, "P6\n%d %d\n%d\n", FRAME_PX, FRAME_PX, PPM_MAXVAL);
         for (int y = FRAME_PX - 1; y >= 0; y--)
            for (int xx = 0; xx < FRAME_PX; xx++)
               fwrite(&px[RGBA_BYTES * (y * FRAME_PX + xx)], 1, 3, f);
         fclose(f);
      }
   }
   GLenum e = glGetError();
   printf("GL error 0x%x\n", e);
   return e != GL_NO_ERROR;
}
