/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * Whether a line's tie depends on where it is drawn.  sgx_linegrid
 * (emulator probe 13) found every column of lines with all ends on the 1/16 px
 * grid as an exact parallelogram would light them, except where a pixel
 * center lies exactly on an edge; there the same local geometry (the same
 * edges in the same order) lit one pixel in some lines and the other in
 * others.  Here a few such shapes, each drawn in both directions, are drawn
 * again and again at different places: whole-pixel steps within a 32 x 32
 * cell (OFFSETS_X x OFFSETS_Y) and the cells themselves across a 512 x 512
 * pbuffer, so nothing but the position changes.  If the lit pixels change
 * with the position, the hardware's edge arithmetic is relative to some
 * origin (the period says which) and has finite precision.
 *
 *   sgx_linepos [PPM]      PPM: the whole frame as a binary PPM, top row first
 *
 * Output lines: "MAJOR DIR K DELTA16 | A0 M0 | c0 c1 ... c11", as sgx_linegrid's
 * (A0 and M0 the low end in 1/16 px, GL window coordinates), each column's lit
 * minor pixels as offsets from the line's own minor origin (its cell origin plus
 * its offset), '-' for none.
 *
 * PC, over the emulator:   cc -o sgx_linepos sgx_linepos.c -lEGL -lGLESv2
 *   LD_PRELOAD=libfakegpu-emu.so EGL_PLATFORM=surfaceless ./sgx_linepos
 * Tablet (armhf, the musl libraries):  zig cc -target arm-linux-musleabihf
 *   -mcpu=cortex_a8 -I<install>/include -o sgx_linepos sgx_linepos.c
 *   <install>/lib/libEGL.so.1.0.0 <install>/lib/libGLESv2.so.2.0.0
 */
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FRAME_PX          512
#define CELL_PX           32
#define SPAN_PX           16       /* a line's box: its minor origin to 16 px past */
#define OFFSETS_X         7        /* whole-pixel offsets in a cell: 0 to 6 */
#define OFFSETS_Y         3
#define OFFSET_Y_STEP_PX  7        /* 0, 7 and 14 */
#define CELLS_PER_ROW     (FRAME_PX / CELL_PX)
#define SUBPX             16       /* the grid every position lies on: 1/16 px */
#define LINE_LEN_PX       11       /* from one pixel center to another */
#define LINE_START_PX     2        /* the low end's column (row) within its cell */
#define LINE_MID_PX       8        /* the line's minor middle within its cell */
#define EDGE_HALF_SUB     8        /* half a pixel, in 1/16 px */
#define PIXEL_CENTER_SUB  8        /* a pixel's center, in 1/16 px from its corner */
#define COLUMNS           (LINE_LEN_PX + 1)
#define RGBA_BYTES        4
#define LIT_MIN           128      /* a pixel's red at or above this is lit */
#define NDC_HALF          (FRAME_PX / 2.0f)
#define PPM_MAXVAL        255
#define LINES_MAX         (CELLS_PER_ROW * CELLS_PER_ROW)

enum major { MAJOR_X, MAJOR_Y };

/* the shapes (emulator probe 13's lines whose ties differed or agreed): major, k, DELTA */
static const struct { enum major major; int k, delta; } shapes[] = {
   {MAJOR_X, -10, 0}, {MAJOR_X, -2, 0}, {MAJOR_X, -6, 0},
   {MAJOR_X, 7, 0},   {MAJOR_X, 4, 0},  {MAJOR_Y, -5, 0},
};
#define SHAPES (sizeof(shapes) / sizeof(shapes[0]))

static GLuint
program(void)
{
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
   int reverse;    /* drawn from the high end to the low */
   int k;          /* slope k / 16 */
   int delta;      /* in 1/16 px */
   int cx, cy;     /* the line's minor-and-major origin: its cell's plus its offset */
   int a0, m0;     /* the low end, 1/16 px */
};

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
   static struct line lines[LINES_MAX];
   static float verts[LINES_MAX * 4];
   static unsigned char px[FRAME_PX * FRAME_PX * RGBA_BYTES];
   unsigned nl = 0;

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

   for (int oy = 0; oy < OFFSETS_Y; oy++)
      for (int ox = 0; ox < OFFSETS_X; ox++)
         for (unsigned sh = 0; sh < SHAPES; sh++)
            for (int r = 0; r < 2; r++) {
               struct line *l = &lines[nl];
               int m = shapes[sh].major, k = shapes[sh].k, dl = shapes[sh].delta;
               int rise = LINE_LEN_PX * k;
               int a1, m1;
               float *v = &verts[nl * 4];

               if (nl >= LINES_MAX)
                  break;
               l->major = (enum major)m;
               l->reverse = r;
               l->k = k;
               l->delta = dl;
               l->cx = (int)(nl % CELLS_PER_ROW) * CELL_PX + ox;
               l->cy = (int)(nl / CELLS_PER_ROW) * CELL_PX + oy * OFFSET_Y_STEP_PX;
               {
                  int ca0 = m == MAJOR_X ? l->cx : l->cy, cm0 = m == MAJOR_X ? l->cy : l->cx;

                  l->a0 = (ca0 + LINE_START_PX) * SUBPX + PIXEL_CENTER_SUB;
                  l->m0 = (cm0 + LINE_MID_PX) * SUBPX + PIXEL_CENTER_SUB + EDGE_HALF_SUB + dl -
                          (rise / 2 / SUBPX) * SUBPX;
               }
               a1 = l->a0 + LINE_LEN_PX * SUBPX;
               m1 = l->m0 + rise;
               {
                  float e[4];

                  if (m == MAJOR_X) {
                     e[0] = (float)l->a0, e[1] = (float)l->m0, e[2] = (float)a1, e[3] = (float)m1;
                  } else {
                     e[0] = (float)l->m0, e[1] = (float)l->a0, e[2] = (float)m1, e[3] = (float)a1;
                  }
                  for (int i = 0; i < 4; i++)
                     e[i] /= (float)SUBPX;
                  if (r) {
                     v[0] = e[2], v[1] = e[3], v[2] = e[0], v[3] = e[1];
                  } else {
                     memcpy(v, e, sizeof(e));
                  }
               }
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

   printf("# major dir k delta16 | a0 m0 (1/16 px) | lit minor offsets per column (from the line's origin)\n");
   for (unsigned i = 0; i < nl; i++) {
      const struct line *l = &lines[i];
      int first = l->a0 / SUBPX;

      printf("%c %c %+3d %+d | %d %d |", l->major == MAJOR_X ? 'x' : 'y', l->reverse ? '-' : '+',
             l->k, l->delta, l->a0, l->m0);
      for (int j = 0; j < COLUMNS; j++) {
         char cell[SPAN_PX + 1];
         int nlit = 0;

         for (int o = 0; o < SPAN_PX; o++) {
            int xx = l->major == MAJOR_X ? first + j : (l->major == MAJOR_Y ? l->cx + o : 0);
            int yy = l->major == MAJOR_X ? l->cy + o : first + j;

            if (px[RGBA_BYTES * (yy * FRAME_PX + xx)] >= LIT_MIN)
               cell[nlit++] = "0123456789abcdef"[o];
         }
         if (!nlit)
            cell[nlit++] = '-';
         cell[nlit] = 0;
         printf(" %s", cell);
      }
      printf("\n");
   }
   printf("lines %u\n", nl);

   if (argc > 1) {
      FILE *f = fopen(argv[1], "wb");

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
