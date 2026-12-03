/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_tricheck: GLES2 triangles into a pbuffer, every pixel read back and
 * compared with a CPU rasterization: pixel centres, vertices at 1/16 pixel,
 * and a centre exactly on an edge drawn by the top-left rule (y down), as
 * the SGX530 does.  A wrong pixel next to a triangle's edge is counted
 * apart, as an edge pixel; it fails too.  A blended (Gouraud) colour
 * may be off by SGX_TRICHECK_TOL (default 2) a channel, and the largest
 * difference is printed.  Exit 0 when no pixel fails.
 *
 *   sgx_tricheck [W H [SCENE[,SCENE...]]]   (default 64 64, every scene but
 *                                             tris, in this order)
 *
 * Scenes, each over a clear:
 *   full     two triangles over the whole target, a uniform colour
 *   blit     one triangle, (4,4) (20,60) (60,20) (pixels, y down)
 *   slant    one triangle with slanted edges and fractional vertices
 *   half     one right triangle with a vertical and a horizontal edge
 *   rect     a rectangle of two triangles
 *   overlap  the rectangle, then another over part of it
 *   strip    the rectangle as an indexed strip, from buffer objects
 *   gouraud  blit's triangle, its vertices red, green and blue (a varying)
 *   gquad    two triangles over the whole target, a colour per corner
 *   gmix     the rectangle in red, then a blended triangle over part of it
 *   ties     triangles with edges through pixel centres: a left, a right,
 *            a top and a bottom one, and slanted ones, in both windings
 *   many     48 small triangles in a grid, then 8 over tile 0 (more objects
 *            than a page holds; more entries than a stream block holds)
 *            (SGX_TRICHECK_MANY=1: the grid only, 2: the 8 only)
 * The scenes run in the order named, and may repeat (a frame after a scene
 * that made the GPU reset must still be right).  By name only:
 *   tris     the triangles in SGX_TRICHECK_TRIS="x0,y0,x1,y1,x2,y2;..."
 *            (pixels, y down), red over blue, in order
 * SGX_TRICHECK_MAP=1 prints a map of the wrong pixels.  SGX_TRICHECK_RULE
 * sets what a centre on an edge is: 0 inside, 1 the top-left rule (the
 * default), 2 outside.
 */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>

static int W = 64, H = 64;
static const char *cur; /* the scene being run */
static int tol = 2;     /* a blended pixel's allowed difference a channel */
static uint32_t *cov;   /* what covers each pixel (GL rows): a flat colour,
                           or a blended triangle's id; edges are where it
                           changes */
static unsigned next_id = 1u << 31;

#define MAX2I(a, b) ((a) > (b) ? (a) : (b))
#define CLAMPF(v) ((v) < 0.0f ? 0.0f : (v) > 255.0f ? 255.0f : (v))

static const unsigned char blue[4] = {0, 0, 255, 255}, red[4] = {255, 0, 0, 255},
                           green[4] = {0, 255, 0, 255}, grey[4] = {51, 102, 153, 255};

static const char *vs_src = "attribute vec2 p;\n"
                            "void main() { gl_Position = vec4(p, 0.0, 1.0); }\n";
static const char *fs_uniform_src = "precision mediump float;\n"
                                    "uniform vec4 c;\n"
                                    "void main() { gl_FragColor = c; }\n";
static const char *fs_const_src = "precision mediump float;\n"
                                  "void main() { gl_FragColor = vec4(0.0, 1.0, 0.0, 1.0); }\n";
static const char *vs_col_src = "attribute vec2 p;\n"
                                "attribute vec4 col;\n"
                                "varying vec4 v;\n"
                                "void main() { v = col; gl_Position = vec4(p, 0.0, 1.0); }\n";
static const char *fs_varying_src = "precision mediump float;\n"
                                    "varying vec4 v;\n"
                                    "void main() { gl_FragColor = v; }\n";

static GLuint
program2(const char *vs, const char *fs)
{
   const char *src[2] = {vs, fs};
   GLenum type[2] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER};
   GLuint p = glCreateProgram();
   char log[512];
   GLint ok;

   for (int i = 0; i < 2; i++) {
      GLuint s = glCreateShader(type[i]);

      glShaderSource(s, 1, &src[i], NULL);
      glCompileShader(s);
      glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
      if (!ok) {
         glGetShaderInfoLog(s, sizeof(log), NULL, log);
         printf("shader: %s\n", log);
         exit(2);
      }
      glAttachShader(p, s);
   }
   glBindAttribLocation(p, 0, "p");
   glBindAttribLocation(p, 1, "col");
   glLinkProgram(p);
   glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      printf("link failed\n");
      exit(2);
   }
   return p;
}

static GLuint
program(const char *fs)
{
   return program2(vs_src, fs);
}

/* pixels, y down, to NDC */
static float
nx(float x)
{
   return 2.0f * x / W - 1.0f;
}

static float
ny(float y)
{
   return 1.0f - 2.0f * y / H;
}

/* a pixel centre exactly on an edge (SGX_TRICHECK_RULE): 0 inside, 1 the
 * top-left rule (y down: on a top or a left edge), 2 outside */
static int rule = 1;

/* is (px, py) inside the triangle (pixels, y down, either winding) */
static int
inside(const float t[3][2], float px, float py)
{
   float area = (t[1][0] - t[0][0]) * (t[2][1] - t[0][1]) -
                (t[2][0] - t[0][0]) * (t[1][1] - t[0][1]);
   int o[3] = {0, area > 0 ? 1 : 2, area > 0 ? 2 : 1}; /* clockwise on screen */

   if (area == 0)
      return 0;
   for (int i = 0; i < 3; i++) {
      const float *a = t[o[i]], *b = t[o[(i + 1) % 3]];
      float dx = b[0] - a[0], dy = b[1] - a[1];
      float e = dx * (py - a[1]) - dy * (px - a[0]);

      if (e < 0)
         return 0;
      if (e == 0 && (rule == 2 || (rule == 1 && !((dy == 0 && dx > 0) || dy < 0))))
         return 0;
   }
   return 1;
}

/* a vertex as the GPU takes it: 1/16 pixel */
static void
snap(float d[3][2], const float t[3][2])
{
   for (int i = 0; i < 3; i++)
      for (int k = 0; k < 2; k++)
         d[i][k] = roundf(t[i][k] * 16.0f) / 16.0f;
}

/* the expected image, in GL's rows (bottom first) as glReadPixels returns them */
static void
fill(unsigned char *want, const float t0[3][2], const unsigned char c[4])
{
   float t[3][2];

   snap(t, t0);
   uint32_t id = c[0] | c[1] << 8 | c[2] << 16 | (uint32_t)c[3] << 24;

   for (int y = 0; y < H; y++)
      for (int x = 0; x < W; x++)
         if (inside(t, x + 0.5f, y + 0.5f)) {
            memcpy(want + 4 * ((H - 1 - y) * W + x), c, 4);
            cov[(H - 1 - y) * W + x] = id;
         }
}

/* a triangle blending its vertices' colours (screen-space barycentrics at
 * pixel centres) */
static void
fill_blend(unsigned char *want, const float t0[3][2], const unsigned char c[3][4])
{
   float t[3][2];

   snap(t, t0);
   float d = (t[1][0] - t[0][0]) * (t[2][1] - t[0][1]) -
             (t[2][0] - t[0][0]) * (t[1][1] - t[0][1]);
   uint32_t id = next_id++;

   for (int y = 0; y < H; y++)
      for (int x = 0; x < W; x++) {
         float px = x + 0.5f, py = y + 0.5f, l[3];
         unsigned char *w = want + 4 * ((H - 1 - y) * W + x);

         if (!inside(t, px, py))
            continue;
         l[1] = ((px - t[0][0]) * (t[2][1] - t[0][1]) - (t[2][0] - t[0][0]) * (py - t[0][1])) / d;
         l[2] = ((t[1][0] - t[0][0]) * (py - t[0][1]) - (px - t[0][0]) * (t[1][1] - t[0][1])) / d;
         l[0] = 1.0f - l[1] - l[2];
         for (int k = 0; k < 4; k++) {
            float v = l[0] * c[0][k] + l[1] * c[1][k] + l[2] * c[2][k];

            w[k] = (unsigned char)CLAMPF(v + 0.5f);
         }
         cov[(H - 1 - y) * W + x] = id;
      }
}

static void
clear_to(unsigned char *want, const unsigned char c[4])
{
   for (int i = 0; i < W * H; i++)
      memcpy(want + 4 * i, c, 4), cov[i] = 0;
   glClearColor(c[0] / 255.0f, c[1] / 255.0f, c[2] / 255.0f, c[3] / 255.0f);
   glClear(GL_COLOR_BUFFER_BIT);
}

static void
draw_tris(const float (*t)[3][2], int n)
{
   float v[192][2];

   n = n < 64 ? n : 64;
   for (int i = 0; i < n; i++)
      for (int k = 0; k < 3; k++)
         v[3 * i + k][0] = nx(t[i][k][0]), v[3 * i + k][1] = ny(t[i][k][1]);
   glBindBuffer(GL_ARRAY_BUFFER, 0);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, v);
   glEnableVertexAttribArray(0);
   glDrawArrays(GL_TRIANGLES, 0, 3 * n);
}

/* triangles with a colour per vertex, through the varying program */
static void
draw_blend(const float (*t)[3][2], const unsigned char (*c)[3][4], int n)
{
   float v[48][2], col[48][4];

   for (int i = 0; i < n && i < 16; i++)
      for (int k = 0; k < 3; k++) {
         v[3 * i + k][0] = nx(t[i][k][0]), v[3 * i + k][1] = ny(t[i][k][1]);
         for (int j = 0; j < 4; j++)
            col[3 * i + k][j] = c[i][k][j] / 255.0f;
      }
   glBindBuffer(GL_ARRAY_BUFFER, 0);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, v);
   glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 0, col);
   glEnableVertexAttribArray(0);
   glEnableVertexAttribArray(1);
   glDrawArrays(GL_TRIANGLES, 0, 3 * n);
   glDisableVertexAttribArray(1);
}

/* a wrong pixel is an edge pixel when a 4-neighbour is expected covered by
 * something else */
static int
on_edge(const unsigned char *want, int x, int y)
{
   static const int d[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};

   (void)want;
   for (int i = 0; i < 4; i++) {
      int u = x + d[i][0], v = y + d[i][1];

      if (u >= 0 && v >= 0 && u < W && v < H && cov[v * W + u] != cov[y * W + x])
         return 1;
   }
   return 0;
}

/* how far a pixel is from what's wanted: 0 when exact; a blended pixel
 * within tol counts as right */
static int
pixel_diff(const unsigned char *p, const unsigned char *w, int i, int *max)
{
   int d = 0;

   for (int k = 0; k < 4; k++)
      d = MAX2I(d, abs(p[k] - w[k]));
   if (d && cov[i] >= 1u << 31 && d <= tol) {
      *max = MAX2I(*max, d);
      return 0;
   }
   return d;
}

static int
check(const char *name, const unsigned char *want, unsigned char *px)
{
   int bad = 0, edge = 0, first = -1, max = 0;

   glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (int i = 0; i < W * H; i++) {
      if (!pixel_diff(px + 4 * i, want + 4 * i, i, &max))
         continue;
      if (first < 0)
         first = i;
      if (on_edge(want, i % W, i / W))
         edge++;
      else
         bad++;
   }
   printf("%-8s %d/%d pixels right, %d edge pixels differ", name, W * H - bad - edge, W * H,
          edge);
   if (max)
      printf(", blended within %d", max);
   if (first >= 0)
      printf(", first wrong (%d,%d) %02x%02x%02x%02x want %02x%02x%02x%02x", first % W,
             first / W, px[4 * first], px[4 * first + 1], px[4 * first + 2],
             px[4 * first + 3], want[4 * first], want[4 * first + 1], want[4 * first + 2],
             want[4 * first + 3]);
   printf(", GL error %#x: %s\n", glGetError(), bad || edge ? "FAIL" : "ok");
   if ((bad || edge) && getenv("SGX_TRICHECK_MAP")) {
      for (int y = H - 1; y >= 0; y--) { /* top row first: . right, x wrong */
         for (int x = 0; x < W; x++) {
            const unsigned char *p = px + 4 * (y * W + x), *w = want + 4 * (y * W + x);

            int m = 0;

            /* an edge pixel: + drawn where nothing was wanted, - not drawn */
            putchar(!pixel_diff(p, w, y * W + x, &m) ? '.'
                    : !on_edge(want, x, y)           ? 'x'
                    : cov[y * W + x]                 ? '-'
                                                     : '+');
         }
         putchar('\n');
      }
   }
   return bad + edge;
}

static int
scene(const char *name)
{
   return !strcmp(cur, name);
}

int
main(int argc, char **argv)
{
   static const EGLint cattr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                                  EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                                  EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
   static const EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   EGLDisplay dpy;
   EGLConfig cfg;
   EGLint n = 0;
   EGLSurface surf;
   EGLContext ctx;
   unsigned char *px, *want;
   GLuint pu, pc, pv;
   int bad = 0;

   if (argc > 2)
      W = atoi(argv[1]), H = atoi(argv[2]);
   char list[256] = "full,blit,slant,half,rect,overlap,strip,ties,many,gouraud,gquad,gmix";

   if (argc > 3)
      snprintf(list, sizeof(list), "%s", argv[3]);
   EGLint pb_attr[] = {EGL_WIDTH, W, EGL_HEIGHT, H, EGL_NONE};

   setvbuf(stdout, NULL, _IONBF, 0);
   px = malloc((size_t)W * H * 4);
   want = malloc((size_t)W * H * 4);
   cov = calloc((size_t)W * H, sizeof(*cov));
   if (getenv("SGX_TRICHECK_RULE"))
      rule = atoi(getenv("SGX_TRICHECK_RULE"));
   if (getenv("SGX_TRICHECK_TOL"))
      tol = atoi(getenv("SGX_TRICHECK_TOL"));
   dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   if (!px || !want || !cov || !eglInitialize(dpy, NULL, NULL) ||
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
   printf("%s, %dx%d\n", (const char *)glGetString(GL_RENDERER), W, H);
   glViewport(0, 0, W, H);
   pu = program(fs_uniform_src);
   pc = program(fs_const_src);
   pv = program2(vs_col_src, fs_varying_src);
   glUseProgram(pu);
   glUniform4f(glGetUniformLocation(pu, "c"), 1, 0, 0, 1);

   for (char *tok = strtok(list, ","); tok; tok = strtok(NULL, ",")) {
      cur = tok;
      /* (pixels, y down) */
      const float full[2][3][2] = {{{0, 0}, {W, 0}, {0, H}}, {{W, 0}, {W, H}, {0, H}}};
      const float blit[1][3][2] = {{{W / 16.0f, H / 16.0f}, {W * 5 / 16.0f, H * 15 / 16.0f},
                                    {W * 15 / 16.0f, H * 5 / 16.0f}}};
      const float slant[1][3][2] = {{{W * 0.1f + 0.25f, H * 0.85f - 0.3f},
                                     {W * 0.9f - 0.2f, H * 0.65f - 0.15f},
                                     {W * 0.45f + 0.35f, H * 0.1f + 0.1f}}};
      float x0 = W / 8.0f, x1 = W * 5 / 8.0f, y0 = H / 4.0f, y1 = H * 3 / 4.0f;
      const float rect[2][3][2] = {{{x0, y1}, {x1, y1}, {x0, y0}}, {{x1, y1}, {x1, y0}, {x0, y0}}};
      float u0 = W / 2.0f, u1 = W * 7 / 8.0f, v0 = H / 2.0f, v1 = H * 7 / 8.0f;
      const float over[2][3][2] = {{{u0, v1}, {u1, v1}, {u0, v0}}, {{u1, v1}, {u1, v0}, {u0, v0}}};

      if (scene("full")) {
         clear_to(want, blue);
         fill(want, full[0], red), fill(want, full[1], red);
         draw_tris(full, 2);
         bad += check("full", want, px);
      }
      if (scene("blit")) {
         clear_to(want, blue);
         fill(want, blit[0], red);
         draw_tris(blit, 1);
         bad += check("blit", want, px);
      }
      if (scene("slant")) {
         clear_to(want, grey);
         fill(want, slant[0], red);
         draw_tris(slant, 1);
         bad += check("slant", want, px);
      }
      if (scene("half")) {
         clear_to(want, blue);
         fill(want, rect[0], red);
         draw_tris(rect, 1);
         bad += check("half", want, px);
      }
      if (scene("rect")) {
         clear_to(want, blue);
         fill(want, rect[0], red), fill(want, rect[1], red);
         draw_tris(rect, 2);
         bad += check("rect", want, px);
      }
      if (scene("overlap")) { /* the rectangle, then another over it in green */
         clear_to(want, blue);
         fill(want, rect[0], red), fill(want, rect[1], red);
         fill(want, over[0], green), fill(want, over[1], green);
         draw_tris(rect, 2);
         glUseProgram(pc);
         draw_tris(over, 2);
         glUseProgram(pu);
         bad += check("overlap", want, px);
      }
      if (scene("strip")) { /* the rectangle as an indexed strip, from buffer objects */
         float v[6][2] = {{x0, y1}, {x0, y0}, {(x0 + x1) / 2, y1},
                          {(x0 + x1) / 2, y0}, {x1, y1}, {x1, y0}};
         static const GLushort idx[6] = {0, 1, 2, 3, 4, 5};
         GLuint b[2];

         for (int i = 0; i < 6; i++)
            v[i][0] = nx(v[i][0]), v[i][1] = ny(v[i][1]);
         clear_to(want, grey);
         fill(want, rect[0], green), fill(want, rect[1], green);
         glGenBuffers(2, b);
         glBindBuffer(GL_ARRAY_BUFFER, b[0]);
         glBufferData(GL_ARRAY_BUFFER, sizeof(v), v, GL_STATIC_DRAW);
         glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, b[1]);
         glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
         glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
         glEnableVertexAttribArray(0);
         glUseProgram(pc);
         glDrawElements(GL_TRIANGLE_STRIP, 6, GL_UNSIGNED_SHORT, NULL);
         glUseProgram(pu);
         glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
         bad += check("strip", want, px);
      }
      if (scene("gouraud")) {
         static const unsigned char rgb[1][3][4] = {
            {{255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255}}};

         clear_to(want, grey);
         fill_blend(want, blit[0], rgb[0]);
         glUseProgram(pv);
         draw_blend(blit, rgb, 1);
         glUseProgram(pu);
         bad += check("gouraud", want, px);
      }
      if (scene("gquad")) { /* corners: top left red, top right green, bottom
                             * right blue, bottom left white */
         static const unsigned char q[2][3][4] = {
            {{255, 0, 0, 255}, {0, 255, 0, 255}, {255, 255, 255, 255}},
            {{0, 255, 0, 255}, {0, 0, 255, 255}, {255, 255, 255, 255}}};

         clear_to(want, blue);
         fill_blend(want, full[0], q[0]), fill_blend(want, full[1], q[1]);
         glUseProgram(pv);
         draw_blend(full, q, 2);
         glUseProgram(pu);
         bad += check("gquad", want, px);
      }
      if (scene("gmix")) { /* a flat program and the blended one in a tile */
         const float t[1][3][2] = {{{u0, v1}, {u1, v0}, {x0, y0}}};
         static const unsigned char c[1][3][4] = {
            {{255, 255, 0, 255}, {0, 255, 255, 255}, {255, 0, 255, 255}}};

         clear_to(want, blue);
         fill(want, rect[0], red), fill(want, rect[1], red);
         fill_blend(want, t[0], c[0]);
         draw_tris(rect, 2);
         glUseProgram(pv);
         draw_blend(t, c, 1);
         glUseProgram(pu);
         bad += check("gmix", want, px);
      }
      if (scene("ties")) { /* edges through pixel centres (x.5, y.5) */
         float t[8][3][2] = {
            {{4.5f, 2.5f}, {4.5f, 14.5f}, {14.5f, 8.5f}},     /* left edge */
            {{18.5f, 8.5f}, {27.5f, 2.5f}, {27.5f, 14.5f}},   /* right edge */
            {{34.5f, 18.5f}, {46.5f, 18.5f}, {40.5f, 28.5f}}, /* top edge */
            {{50.5f, 20.5f}, {56.5f, 29.5f}, {44.5f, 29.5f}}, /* bottom edge */
         };

         /* the same, 30 pixels lower, in the other winding (all within 60
          * rows: a clipped edge moves off the centres) */
         for (int i = 0; i < 4; i++)
            for (int k = 0; k < 3; k++)
               t[4 + i][k][0] = t[i][2 - k][0], t[4 + i][k][1] = t[i][2 - k][1] + 30;
         clear_to(want, blue);
         for (int i = 0; i < 8; i++)
            fill(want, t[i], red);
         draw_tris((const float(*)[3][2])t, 8);
         bad += check("ties", want, px);
      }
      if (scene("many")) {
         float t[56][3][2];
         int k = 0;

         for (int gy = 0; gy < 6; gy++)
            for (int gx = 0; gx < 8; gx++, k++) {
               float x = gx * W / 8.0f, y = gy * H / 6.0f;

               t[k][0][0] = x + 1, t[k][0][1] = y + 1;
               t[k][1][0] = x + W / 8.0f - 1, t[k][1][1] = y + 1;
               t[k][2][0] = x + 1, t[k][2][1] = y + H / 6.0f - 1;
            }
         for (; k < 56; k++) {
            t[k][0][0] = 0, t[k][0][1] = 0;
            t[k][1][0] = 16, t[k][1][1] = 0;
            t[k][2][0] = 0, t[k][2][1] = 16;
         }
         /* SGX_TRICHECK_MANY: 1 the grid only, 2 the stack only */
         int m = getenv("SGX_TRICHECK_MANY") ? atoi(getenv("SGX_TRICHECK_MANY")) : 0;
         int i0 = m == 2 ? 48 : 0, i1 = m == 1 ? 48 : 56;

         clear_to(want, blue);
         for (int i = i0; i < i1; i++)
            fill(want, t[i], red);
         draw_tris((const float(*)[3][2])t + i0, i1 - i0);
         bad += check("many", want, px);
      }
      if (scene("tris") && getenv("SGX_TRICHECK_TRIS")) {
         float t[16][3][2];
         const char *q = getenv("SGX_TRICHECK_TRIS");
         int k = 0;

         while (k < 16 && *q) {
            float c[6];

            if (sscanf(q, "%f,%f,%f,%f,%f,%f", &c[0], &c[1], &c[2], &c[3], &c[4], &c[5]) != 6)
               break;
            for (int i = 0; i < 3; i++)
               t[k][i][0] = c[2 * i], t[k][i][1] = c[2 * i + 1];
            k++;
            if (!(q = strchr(q, ';')))
               break;
            q++;
         }
         clear_to(want, blue);
         for (int i = 0; i < k; i++)
            fill(want, t[i], red);
         draw_tris((const float(*)[3][2])t, k);
         bad += check("tris", want, px);
      }

   }

   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglTerminate(dpy);
   printf("%s\n", bad ? "FAIL" : "PASS");
   return bad ? 1 : 0;
}
