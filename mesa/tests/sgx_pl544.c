/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_pl544: points and lines on the SGX544, drawn red (or a computed color) over a blue clear
 * in a 64 x 64 pbuffer and read back. GL window coordinates throughout (row 0 at the bottom).
 *
 *   sgx_pl544 CASE ...
 *
 *   pt=S     four points of size S (gl_PointSize from a uniform) centered at (16,16) (48,16)
 *            (16,48) (48,48), plus 0.5 for an odd S: each must cover [c - S/2, c + S/2)
 *            exactly
 *   one=S    one point of size S at (32,32) (plus 0.5 for an odd S): the square cut to the
 *            target, and nothing else
 *   spr=S    one sprite of size S at (32,32), color (gl_PointCoord, 0, 1): the corners and
 *            the center against (i + 0.5) / S (origin top left), within SPR_TOL
 *   ln=W     glLineWidth(W): a horizontal line at y 10.5 from x 4 to 60, a vertical one at x
 *            10.5 from y 20 to 60, a diagonal from (20,20) to (60,60); their pixels and
 *            thickness across them
 *   ls / ll  a line strip / loop over the square (8,8) (56,8) (56,56) (8,56): the pixels on
 *            each of its four edges (a strip has three)
 *   ip       an indexed point list, dEQP's draw_elements.points list (25 indices over 23
 *            vertices, 1-pixel points, one a pixel): how many of its 19 distinct points drew
 *   vp       pt=4 and a line through a viewport of (8,8) 32x32: nothing outside it
 *
 * Prints a map of the target (one character a 2 x 2 cell, the top row first: '#' red, '.'
 * blue, 'o' other) for the pt, ln, ls, ll and vp cases, then one RESULT line per case; exit 0
 * when every case is right.
 *
 * Build (armhf, musl):
 *   zig cc -target arm-linux-musleabihf -mcpu=cortex_a8 -O2 \
 *     -I<mesa armhf install>/usr/include mesa/tests/sgx_pl544.c \
 *     -L<mesa armhf install>/usr/lib -lEGL -lGLESv2 -lm -o sgx_pl544
 * Run with EGL_PLATFORM=surfaceless.
 */

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* EGL_PLATFORM_SURFACELESS_MESA */
#define PL_EGL_PLATFORM_SURFACELESS 0x31DD
#define PL_SIZE_PX     64
#define PL_CHANNELS    4
#define PL_RED         0
#define PL_GREEN       1
#define PL_BLUE        2
#define PL_HALF_BYTE   0x80
#define PL_BYTE_MAX    255.0
#define PL_ATTR_POS    0
#define PL_POS_COMPS   2
#define PL_MAP_CELL    2
#define PL_QUAD_PTS    4
#define PL_QUAD_LO     16.0f
#define PL_QUAD_HI     48.0f
#define PL_CENTRE      32.0f
#define PL_HALF_PX     0.5f
/* sprite colors: the read-back's tolerance in bytes */
#define SPR_TOL        3
/* ln: the three lines */
#define LN_H_Y         10.5f
#define LN_H_X0        4.0f
#define LN_H_X1        60.0f
#define LN_V_X         10.5f
#define LN_V_Y0        20.0f
#define LN_V_Y1        60.0f
#define LN_D_0         20.0f
#define LN_D_1         60.0f
#define LN_PROBE_X     32  /* the column the horizontal line's thickness is read in */
#define LN_PROBE_Y     40  /* the row the vertical line's thickness is read in */
/* ls / ll: the square */
#define SQ_LO          8.0f
#define SQ_HI          56.0f
#define SQ_VERTS       4
#define SQ_EDGE_TOL    1   /* pixels from an edge's line counted as its */
/* ip: dEQP's list (draw_elements.points), its vertices on an 8 x 3 grid */
#define IP_INDICES     25
#define IP_VERTS       23
#define IP_GRID_COLS   8
#define IP_GRID_STEP   7.0f
#define IP_GRID_ORG    4.5f
/* vp: the viewport */
#define VP_X           8
#define VP_Y           8
#define VP_SIZE        32

static const char *vs_src =
   "attribute vec2 a_pos;\n"
   "uniform float u_size;\n"
   "void main() { gl_Position = vec4(a_pos, 0.0, 1.0); gl_PointSize = u_size; }\n";
static const char *fs_red =
   "precision mediump float;\n"
   "void main() { gl_FragColor = vec4(1.0, 0.0, 0.0, 1.0); }\n";
static const char *fs_spr =
   "precision mediump float;\n"
   "void main() { gl_FragColor = vec4(gl_PointCoord, 0.0, 1.0); }\n";

static unsigned char px[PL_SIZE_PX * PL_SIZE_PX * PL_CHANNELS];
static GLuint prog_red, prog_spr;

static GLuint
build(const char *fs)
{
   GLuint p = glCreateProgram(), s[2];
   const char *src[2] = {vs_src, fs};
   GLint ok;

   for (int k = 0; k < 2; k++) {
      s[k] = glCreateShader(k ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
      glShaderSource(s[k], 1, &src[k], NULL);
      glCompileShader(s[k]);
      glAttachShader(p, s[k]);
   }
   glBindAttribLocation(p, PL_ATTR_POS, "a_pos");
   glLinkProgram(p);
   glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      fprintf(stderr, "link failed\n");
      exit(2);
   }
   return p;
}

/* window x/y to clip coordinates over the whole target */
static float
ndc(float w)
{
   return 2.0f * w / PL_SIZE_PX - 1.0f;
}

static void
clear_target(void)
{
   glViewport(0, 0, PL_SIZE_PX, PL_SIZE_PX);
   glClearColor(0, 0, 1, 1);
   glClear(GL_COLOR_BUFFER_BIT);
}

/* n window-coordinate vertices (x, y pairs) drawn as mode with program p and size */
static void
draw(GLenum mode, const float *win, unsigned n, GLuint p, float size, const GLushort *idx,
     unsigned n_idx)
{
   float *v = malloc(n * PL_POS_COMPS * sizeof(float));

   for (unsigned k = 0; k < n * PL_POS_COMPS; k++)
      v[k] = ndc(win[k]);
   glUseProgram(p);
   glUniform1f(glGetUniformLocation(p, "u_size"), size);
   glVertexAttribPointer(PL_ATTR_POS, PL_POS_COMPS, GL_FLOAT, GL_FALSE, 0, v);
   glEnableVertexAttribArray(PL_ATTR_POS);
   if (idx)
      glDrawElements(mode, n_idx, GL_UNSIGNED_SHORT, idx);
   else
      glDrawArrays(mode, 0, n);
   free(v);
}

static void
read_back(void)
{
   glFinish();
   glReadPixels(0, 0, PL_SIZE_PX, PL_SIZE_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);
}

static const unsigned char *
at(int x, int y)
{
   return &px[(y * PL_SIZE_PX + x) * PL_CHANNELS];
}

static int
is_red(int x, int y)
{
   const unsigned char *c = at(x, y);

   return c[PL_RED] > PL_HALF_BYTE && c[PL_BLUE] < PL_HALF_BYTE;
}

static int
is_blue(int x, int y)
{
   const unsigned char *c = at(x, y);

   return c[PL_RED] < PL_HALF_BYTE && c[PL_GREEN] < PL_HALF_BYTE && c[PL_BLUE] > PL_HALF_BYTE;
}

static void
map(void)
{
   for (int y = PL_SIZE_PX - PL_MAP_CELL; y >= 0; y -= PL_MAP_CELL) {
      char line[PL_SIZE_PX / PL_MAP_CELL + 1];

      for (int x = 0; x < PL_SIZE_PX; x += PL_MAP_CELL) {
         int r = 0, b = 0;

         for (int j = 0; j < PL_MAP_CELL; j++)
            for (int i = 0; i < PL_MAP_CELL; i++) {
               r += is_red(x + i, y + j);
               b += is_blue(x + i, y + j);
            }
         line[x / PL_MAP_CELL] = r ? '#' : b == PL_MAP_CELL * PL_MAP_CELL ? '.' : 'o';
      }
      line[PL_SIZE_PX / PL_MAP_CELL] = 0;
      printf("  %s\n", line);
   }
}

static int
count_red(int x0, int y0, int x1, int y1)
{
   int n = 0;

   for (int y = y0; y < y1; y++)
      for (int x = x0; x < x1; x++)
         n += x >= 0 && y >= 0 && x < PL_SIZE_PX && y < PL_SIZE_PX && is_red(x, y);
   return n;
}

/* pt=S */
static int
case_pt(float s)
{
   float half = fmodf(s, 2.0f) >= 1.0f ? PL_HALF_PX : 0.0f;
   float c[PL_QUAD_PTS * PL_POS_COMPS] = {
      PL_QUAD_LO + half, PL_QUAD_LO + half, PL_QUAD_HI + half, PL_QUAD_LO + half,
      PL_QUAD_LO + half, PL_QUAD_HI + half, PL_QUAD_HI + half, PL_QUAD_HI + half,
   };
   int bad = 0, total;

   clear_target();
   draw(GL_POINTS, c, PL_QUAD_PTS, prog_red, s, NULL, 0);
   read_back();
   map();
   total = count_red(0, 0, PL_SIZE_PX, PL_SIZE_PX);
   for (unsigned k = 0; k < PL_QUAD_PTS; k++) {
      int x0 = (int)ceilf(c[2 * k] - s / 2 - PL_HALF_PX), y0 = (int)ceilf(c[2 * k + 1] - s / 2 - PL_HALF_PX);
      int n = (int)floorf(s);
      /* the square cut to the target */
      int cx0 = x0 < 0 ? 0 : x0, cy0 = y0 < 0 ? 0 : y0;
      int cx1 = x0 + n > PL_SIZE_PX ? PL_SIZE_PX : x0 + n;
      int cy1 = y0 + n > PL_SIZE_PX ? PL_SIZE_PX : y0 + n;
      int want = (cx1 - cx0) * (cy1 - cy0);
      int got = count_red(x0, y0, x0 + n, y0 + n);
      /* its bounding box among the red pixels of its quadrant */
      int qx = k & 1 ? PL_SIZE_PX / 2 : 0, qy = k & 2 ? PL_SIZE_PX / 2 : 0;
      int bx0 = PL_SIZE_PX, by0 = PL_SIZE_PX, bx1 = -1, by1 = -1;

      for (int y = qy; y < qy + PL_SIZE_PX / 2; y++)
         for (int x = qx; x < qx + PL_SIZE_PX / 2; x++)
            if (is_red(x, y)) {
               bx0 = x < bx0 ? x : bx0;
               by0 = y < by0 ? y : by0;
               bx1 = x > bx1 ? x : bx1;
               by1 = y > by1 ? y : by1;
            }
      printf("  point %u at (%.1f,%.1f): %d of %d in [%d,%d)x[%d,%d); its red box x %d-%d y %d-%d\n",
             k, c[2 * k], c[2 * k + 1], got, want, x0, x0 + n, y0, y0 + n, bx0, bx1, by0, by1);
      bad |= got != want;
   }
   /* the union of the four squares, cut to the target (they overlap past 32) */
   int want_total = 0;
   for (int y = 0; y < PL_SIZE_PX; y++)
      for (int x = 0; x < PL_SIZE_PX; x++) {
         int in = 0;
         for (unsigned k = 0; k < PL_QUAD_PTS; k++) {
            int x0 = (int)ceilf(c[2 * k] - s / 2 - PL_HALF_PX);
            int y0 = (int)ceilf(c[2 * k + 1] - s / 2 - PL_HALF_PX), n = (int)floorf(s);
            in |= x >= x0 && x < x0 + n && y >= y0 && y < y0 + n;
         }
         want_total += in;
      }
   bad |= total != want_total;
   printf("RESULT pt=%g %s (red %d, want %d)\n", s, bad ? "FAIL" : "PASS", total, want_total);
   return bad;
}

/* one=S: one point of size S at the target's center (plus 0.5 for an odd S): the square
 * [c - S/2, c + S/2) cut to the target, and nothing else */
static int
case_one(float s)
{
   float half = fmodf(s, 2.0f) >= 1.0f ? PL_HALF_PX : 0.0f;
   float c[PL_POS_COMPS] = {PL_CENTRE + half, PL_CENTRE + half};
   int n = (int)floorf(s), x0 = (int)ceilf(c[0] - s / 2 - PL_HALF_PX);
   int lo = x0 < 0 ? 0 : x0, hi = x0 + n > PL_SIZE_PX ? PL_SIZE_PX : x0 + n;
   int want = (hi - lo) * (hi - lo), got, total;

   clear_target();
   draw(GL_POINTS, c, 1, prog_red, s, NULL, 0);
   read_back();
   got = count_red(lo, lo, hi, hi);
   total = count_red(0, 0, PL_SIZE_PX, PL_SIZE_PX);
   printf("RESULT one=%g %s (%d of %d in [%d,%d)^2, %d red in all)\n", s,
          got == want && total == want ? "PASS" : "FAIL", got, want, lo, hi, total);
   return got != want || total != want;
}

/* spr=S */
static int
case_spr(float s)
{
   float c[PL_POS_COMPS] = {PL_CENTRE, PL_CENTRE};
   int n = (int)s, x0 = (int)(PL_CENTRE - s / 2), y0 = (int)(PL_CENTRE - s / 2), bad = 0;
   /* pixel (i, j) of the sprite from its left and its top: (i + 0.5) / S, (j + 0.5) / S */
   const int pick[][2] = {{0, 0}, {n - 1, 0}, {0, n - 1}, {n - 1, n - 1}, {n / 2, n / 2}};

   clear_target();
   draw(GL_POINTS, c, 1, prog_spr, s, NULL, 0);
   read_back();
   for (unsigned k = 0; k < sizeof(pick) / sizeof(pick[0]); k++) {
      int i = pick[k][0], j = pick[k][1];
      int x = x0 + i, y = y0 + (n - 1 - j); /* j from the top */
      const unsigned char *p = at(x, y);
      int wr = (int)lround(PL_BYTE_MAX * (i + 0.5) / s), wg = (int)lround(PL_BYTE_MAX * (j + 0.5) / s);
      int ok = abs(p[PL_RED] - wr) <= SPR_TOL && abs(p[PL_GREEN] - wg) <= SPR_TOL;

      printf("  sprite pixel (%d,%d) from the top left, window (%d,%d): r %d g %d b %d (want r %d g %d) %s\n",
             i, j, x, y, p[PL_RED], p[PL_GREEN], p[PL_BLUE], wr, wg, ok ? "ok" : "WRONG");
      bad |= !ok;
   }
   printf("RESULT spr=%g %s\n", s, bad ? "FAIL" : "PASS");
   return bad;
}

/* the thickness of the run of red pixels across column x (vertical: row y) */
static int
thickness(int x, int y, int vertical)
{
   int n = 0;

   for (int k = 0; k < PL_SIZE_PX; k++)
      n += vertical ? is_red(k, y) : is_red(x, k);
   return n;
}

/* ln=W */
static int
case_ln(float w)
{
   float v[] = {LN_H_X0, LN_H_Y, LN_H_X1, LN_H_Y, LN_V_X, LN_V_Y0, LN_V_X, LN_V_Y1,
                LN_D_0, LN_D_0, LN_D_1, LN_D_1};
   int bad, th, tv, total, want_t = (int)w < 1 ? 1 : (int)w;

   clear_target();
   glLineWidth(w);
   draw(GL_LINES, v, 6, prog_red, 1.0f, NULL, 0);
   glLineWidth(1.0f);
   read_back();
   map();
   th = thickness(LN_PROBE_X, 0, 0);
   tv = thickness(0, LN_PROBE_Y, 1);
   total = count_red(0, 0, PL_SIZE_PX, PL_SIZE_PX);
   /* (column 32 also crosses the diagonal, row 40 too: one each at width 1) */
   printf("  column %d: %d red (the horizontal line and the diagonal); row %d: %d red (the vertical "
          "line and the diagonal); %d red in all\n", LN_PROBE_X, th, LN_PROBE_Y, tv, total);
   printf("  horizontal line's rows at x %d:", LN_PROBE_X);
   for (int y = 0; y < PL_SIZE_PX / 2; y++)
      if (is_red(LN_PROBE_X, y))
         printf(" %d", y);
   printf("\n  vertical line's columns at y %d:", LN_PROBE_Y);
   for (int x = 0; x < PL_SIZE_PX / 4; x++)
      if (is_red(x, LN_PROBE_Y))
         printf(" %d", x);
   printf("\n");
   {
      int h = 0, vv = 0;

      for (int y = 0; y < PL_SIZE_PX / 2; y++)
         h += is_red(LN_PROBE_X, y);
      for (int x = 0; x < PL_SIZE_PX / 4; x++)
         vv += is_red(x, LN_PROBE_Y);
      bad = h != want_t || vv != want_t;
      printf("RESULT ln=%g %s (horizontal %d thick, vertical %d, want %d)\n", w,
             bad ? "FAIL" : "PASS", h, vv, want_t);
   }
   return bad;
}

/* ls / ll */
static int
case_strip(int loop)
{
   float v[SQ_VERTS * PL_POS_COMPS] = {SQ_LO, SQ_LO, SQ_HI, SQ_LO, SQ_HI, SQ_HI, SQ_LO, SQ_HI};
   int e[4], bad = 0;
   const int lo = (int)SQ_LO, hi = (int)SQ_HI;

   clear_target();
   draw(loop ? GL_LINE_LOOP : GL_LINE_STRIP, v, SQ_VERTS, prog_red, 1.0f, NULL, 0);
   read_back();
   map();
   /* bottom, right, top, left: the red pixels within SQ_EDGE_TOL of each, the corners out */
   e[0] = count_red(lo + 2, lo - SQ_EDGE_TOL, hi - 2, lo + SQ_EDGE_TOL);
   e[1] = count_red(hi - SQ_EDGE_TOL, lo + 2, hi + SQ_EDGE_TOL, hi - 2);
   e[2] = count_red(lo + 2, hi - SQ_EDGE_TOL, hi - 2, hi + SQ_EDGE_TOL);
   e[3] = count_red(lo - SQ_EDGE_TOL, lo + 2, lo + SQ_EDGE_TOL, hi - 2);
   for (int k = 0; k < 4; k++) {
      int want = (k == 3 && !loop) ? 0 : hi - lo - 4;

      bad |= e[k] != want;
   }
   printf("RESULT %s %s (edges bottom %d right %d top %d left %d, want %d each%s; red %d)\n",
          loop ? "ll" : "ls", bad ? "FAIL" : "PASS", e[0], e[1], e[2], e[3], hi - lo - 4,
          loop ? "" : ", left 0", count_red(0, 0, PL_SIZE_PX, PL_SIZE_PX));
   return bad;
}

/* ip */
static int
case_ip(void)
{
   static const GLushort list[IP_INDICES] = {0,  1,  2,  5,  3,  22, 2,  1,  4,  4,  3,  13, 14,
                                             9,  12, 19, 6,  7,  8,  10, 11, 21, 20, 7,  17};
   float v[IP_VERTS * PL_POS_COMPS];
   int used[IP_VERTS] = {0}, distinct = 0, drew = 0;

   for (unsigned k = 0; k < IP_VERTS; k++) {
      v[2 * k] = IP_GRID_ORG + IP_GRID_STEP * (k % IP_GRID_COLS);
      v[2 * k + 1] = IP_GRID_ORG + IP_GRID_STEP * (k / IP_GRID_COLS);
   }
   for (unsigned k = 0; k < IP_INDICES; k++)
      used[list[k]] = 1;
   clear_target();
   draw(GL_POINTS, v, IP_VERTS, prog_red, 1.0f, list, IP_INDICES);
   read_back();
   printf("  missing:");
   for (unsigned k = 0; k < IP_VERTS; k++) {
      int r = is_red((int)v[2 * k], (int)v[2 * k + 1]);

      distinct += used[k];
      drew += used[k] && r;
      if (used[k] && !r)
         printf(" v%u", k);
      if (!used[k] && r)
         printf(" (v%u drawn, not in the list)", k);
   }
   printf("\nRESULT ip %s (%d of %d distinct points, red %d)\n",
          drew == distinct ? "PASS" : "FAIL", drew, distinct, count_red(0, 0, PL_SIZE_PX, PL_SIZE_PX));
   return drew != distinct;
}

/* vp */
static int
case_vp(void)
{
   /* clip coordinates through the viewport: points at its corners and a line across it */
   float pts[] = {0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 64.0f, 64.0f, 0.0f};
   float line[] = {-16.0f, 32.0f, 80.0f, 32.0f};
   int out, in;

   clear_target();
   glViewport(VP_X, VP_Y, VP_SIZE, VP_SIZE);
   draw(GL_POINTS, pts, 4, prog_red, 8.0f, NULL, 0);
   glLineWidth(3.0f);
   draw(GL_LINES, line, 2, prog_red, 1.0f, NULL, 0);
   glLineWidth(1.0f);
   read_back();
   map();
   in = count_red(VP_X, VP_Y, VP_X + VP_SIZE, VP_Y + VP_SIZE);
   out = count_red(0, 0, PL_SIZE_PX, PL_SIZE_PX) - in;
   printf("RESULT vp %s (red inside the viewport %d, outside %d)\n", out ? "FAIL" : "PASS", in,
          out);
   return out != 0;
}

int
main(int argc, char **argv)
{
   static const EGLint cfg_attr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                                     EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                                     EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
   static const EGLint pb_attr[] = {EGL_WIDTH, PL_SIZE_PX, EGL_HEIGHT, PL_SIZE_PX, EGL_NONE};
   static const EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLConfig cfg;
   EGLint n;
   int bad = 0;
   GLfloat range[2];

   if (!eglInitialize(dpy, NULL, NULL) || !eglChooseConfig(dpy, cfg_attr, &cfg, 1, &n) || !n) {
      fprintf(stderr, "no EGL config\n");
      return 2;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   EGLSurface surf = eglCreatePbufferSurface(dpy, cfg, pb_attr);
   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);

   if (!eglMakeCurrent(dpy, surf, surf, ctx)) {
      fprintf(stderr, "no context\n");
      return 2;
   }
   prog_red = build(fs_red);
   prog_spr = build(fs_spr);
   glGetFloatv(GL_ALIASED_LINE_WIDTH_RANGE, range);
   printf("line widths %g-%g", range[0], range[1]);
   glGetFloatv(GL_ALIASED_POINT_SIZE_RANGE, range);
   printf(", point sizes %g-%g\n", range[0], range[1]);
   for (int a = 1; a < argc; a++) {
      const char *c = argv[a];

      printf("-- %s\n", c);
      if (!strncmp(c, "pt=", 3))
         bad |= case_pt((float)atof(c + 3));
      else if (!strncmp(c, "one=", 4))
         bad |= case_one((float)atof(c + 4));
      else if (!strncmp(c, "spr=", 4))
         bad |= case_spr((float)atof(c + 4));
      else if (!strncmp(c, "ln=", 3))
         bad |= case_ln((float)atof(c + 3));
      else if (!strcmp(c, "ls"))
         bad |= case_strip(0);
      else if (!strcmp(c, "ll"))
         bad |= case_strip(1);
      else if (!strcmp(c, "ip"))
         bad |= case_ip();
      else if (!strcmp(c, "vp"))
         bad |= case_vp();
      else
         printf("unknown case %s\n", c);
   }
   return bad;
}
