/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_tricheck: GLES2 triangles into a pbuffer, every pixel read back and
 * compared with a CPU rasterization (pixel centres, no centre on an edge).
 * Exit 0 when all are right.
 *
 *   sgx_tricheck [W H [SCENE]]   (default 64 64, all scenes)
 *
 * Scenes, each over a clear:
 *   rect      two triangles, a rectangle on pixel edges, a uniform colour
 *   overlap   a second rectangle over the first, a constant colour (draw order)
 *   slant     one triangle with slanted edges
 *   strip     a triangle strip of four triangles, indexed from a buffer object
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>

static int W = 64, H = 64;
static const char *only; /* one scene, or NULL: all */

static int
scene(const char *name)
{
   return !only || !strcmp(only, name);
}

static const char *vs_src = "attribute vec2 p;\n"
                            "void main() { gl_Position = vec4(p, 0.0, 1.0); }\n";
static const char *fs_uniform_src = "precision mediump float;\n"
                                    "uniform vec4 c;\n"
                                    "void main() { gl_FragColor = c; }\n";
static const char *fs_const_src = "precision mediump float;\n"
                                  "void main() { gl_FragColor = vec4(0.0, 1.0, 0.0, 1.0); }\n";

static GLuint
program(const char *fs)
{
   const char *src[2] = {vs_src, fs};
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
   glLinkProgram(p);
   glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      printf("link failed\n");
      exit(2);
   }
   return p;
}

/* window x, y (pixels, y up) to NDC */
static float
nx(float x)
{
   return 2.0f * x / W - 1.0f;
}

static float
ny(float y)
{
   return 2.0f * y / H - 1.0f;
}

/* is (px, py) inside the triangle (window coordinates, either winding) */
static int
inside(const float t[3][2], float px, float py)
{
   int pos = 0, neg = 0;

   for (int i = 0; i < 3; i++) {
      const float *a = t[i], *b = t[(i + 1) % 3];
      float e = (b[0] - a[0]) * (py - a[1]) - (b[1] - a[1]) * (px - a[0]);

      pos |= e > 0, neg |= e < 0;
   }
   return !(pos && neg);
}

static void
fill(unsigned char *want, const float t[3][2], const unsigned char c[4])
{
   for (int y = 0; y < H; y++)
      for (int x = 0; x < W; x++)
         if (inside(t, x + 0.5f, y + 0.5f))
            memcpy(want + 4 * (y * W + x), c, 4);
}

static void
draw_tris(const float (*t)[3][2], int n)
{
   float v[64][2];

   for (int i = 0; i < n; i++)
      for (int k = 0; k < 3; k++)
         v[3 * i + k][0] = nx(t[i][k][0]), v[3 * i + k][1] = ny(t[i][k][1]);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, v);
   glEnableVertexAttribArray(0);
   glDrawArrays(GL_TRIANGLES, 0, 3 * n);
}

static int
check(const char *name, const unsigned char *want, unsigned char *px)
{
   int bad = 0, first = -1;

   glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (int i = 0; i < W * H; i++)
      if (memcmp(px + 4 * i, want + 4 * i, 4)) {
         if (first < 0)
            first = i;
         bad++;
      }
   printf("%-8s %d/%d pixels right", name, W * H - bad, W * H);
   if (first >= 0)
      printf(", first wrong (%d,%d) %02x%02x%02x%02x want %02x%02x%02x%02x", first % W,
             first / W, px[4 * first], px[4 * first + 1], px[4 * first + 2],
             px[4 * first + 3], want[4 * first], want[4 * first + 1], want[4 * first + 2],
             want[4 * first + 3]);
   printf(", GL error %#x\n", glGetError());
   if (bad && getenv("SGX_TRICHECK_MAP")) { /* the values read, most common first */
      unsigned vals[8] = {0}, cnts[8] = {0}, nv = 0;

      for (int i = 0; i < W * H; i++) {
         unsigned v = (unsigned)px[4 * i] << 24 | px[4 * i + 1] << 16 | px[4 * i + 2] << 8 |
                      px[4 * i + 3], k = 0;

         while (k < nv && vals[k] != v)
            k++;
         if (k == nv && nv < 8)
            vals[nv++] = v;
         if (k < nv)
            cnts[k]++;
      }
      for (unsigned k = 0; k < nv; k++)
         printf("  %08x x%u\n", vals[k], cnts[k]);
   }
   if (bad && getenv("SGX_TRICHECK_MAP")) /* a pixel a character, top row first */
      for (int y = H - 1; y >= 0; y--) {
         for (int x = 0; x < W; x++) {
            const unsigned char *p = px + 4 * (y * W + x), *w = want + 4 * (y * W + x);

            if (getenv("SGX_TRICHECK_PIC")) /* the image itself: R G B by the larger channel */
               putchar(!(p[0] | p[1] | p[2]) ? '0' : p[0] > p[1] && p[0] > p[2] ? 'R'
                       : p[1] > p[2] ? 'G' : 'B');
            else
               putchar(!memcmp(p, w, 4) ? '.' : p[0] | p[1] | p[2] ? 'x' : '0');
         }
         putchar('\n');
      }
   return bad;
}

int
main(int argc, char **argv)
{
   static const EGLint cattr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                                  EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                                  EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
   static const EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   static const unsigned char blue[4] = {0, 0, 255, 255}, red[4] = {255, 0, 0, 255},
                              green[4] = {0, 255, 0, 255}, grey[4] = {51, 102, 153, 255};
   EGLDisplay dpy;
   EGLConfig cfg;
   EGLint n = 0;
   EGLSurface surf;
   EGLContext ctx;
   unsigned char *px, *want;
   GLuint pu, pc;
   int bad = 0;

   if (argc > 2)
      W = atoi(argv[1]), H = atoi(argv[2]);
   if (argc > 3)
      only = argv[3];
   EGLint pb_attr[] = {EGL_WIDTH, W, EGL_HEIGHT, H, EGL_NONE};

   setvbuf(stdout, NULL, _IONBF, 0);
   px = malloc((size_t)W * H * 4);
   want = malloc((size_t)W * H * 4);
   dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   if (!px || !want || !eglInitialize(dpy, NULL, NULL) ||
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

   /* the rectangle (8..40) x (16..48), scaled to the target */
   float x0 = W / 8.0f, x1 = W * 5 / 8.0f, y0 = H / 4.0f, y1 = H * 3 / 4.0f;
   const float rect[2][3][2] = {{{x0, y0}, {x1, y0}, {x0, y1}}, {{x1, y0}, {x1, y1}, {x0, y1}}};
   float u0 = W / 2.0f, u1 = W * 7 / 8.0f, v0 = H / 8.0f, v1 = H / 2.0f;
   const float over[2][3][2] = {{{u0, v0}, {u1, v0}, {u0, v1}}, {{u1, v0}, {u1, v1}, {u0, v1}}};
   const float slant[1][3][2] = {{{W * 0.1f + 0.25f, H * 0.15f + 0.3f},
                                  {W * 0.9f - 0.2f, H * 0.35f + 0.15f},
                                  {W * 0.45f + 0.35f, H * 0.9f - 0.1f}}};

   /* bring-up scenes, only by name: the whole target as two triangles, and
    * the rectangle's first triangle alone */
   /* bring-up: one triangle from SGX_TRICHECK_TRI="x0,y0,x1,y1,x2,y2" (pixels,
    * y down), red over blue */
   if (only && !strcmp(only, "tri") && getenv("SGX_TRICHECK_TRI")) {
      float c[6] = {0};
      float t[1][3][2];

      sscanf(getenv("SGX_TRICHECK_TRI"), "%f,%f,%f,%f,%f,%f", &c[0], &c[1], &c[2], &c[3],
             &c[4], &c[5]);
      for (int i = 0; i < 3; i++)
         t[0][i][0] = c[2 * i], t[0][i][1] = H - c[2 * i + 1];
      for (int i = 0; i < W * H; i++)
         memcpy(want + 4 * i, blue, 4);
      fill(want, t[0], red);
      glClearColor(0, 0, 1, 1);
      glClear(GL_COLOR_BUFFER_BIT);
      glUseProgram(pu);
      glUniform4f(glGetUniformLocation(pu, "c"), 1, 0, 0, 1);
      draw_tris((const float(*)[3][2])t, 1);
      bad += check("tri", want, px);
   }
   /* bring-up: triangles from SGX_TRICHECK_TRIS="x0,y0,x1,y1,x2,y2;..." (pixels,
    * y down), red over blue, in order */
   if (only && !strcmp(only, "tris") && getenv("SGX_TRICHECK_TRIS")) {
      float t[16][3][2];
      int n = 0;
      const char *q = getenv("SGX_TRICHECK_TRIS");

      while (n < 16 && *q) {
         float c[6];

         if (sscanf(q, "%f,%f,%f,%f,%f,%f", &c[0], &c[1], &c[2], &c[3], &c[4], &c[5]) != 6)
            break;
         for (int i = 0; i < 3; i++)
            t[n][i][0] = c[2 * i], t[n][i][1] = H - c[2 * i + 1];
         n++;
         q = strchr(q, ';');
         if (!q)
            break;
         q++;
      }
      for (int i = 0; i < W * H; i++)
         memcpy(want + 4 * i, blue, 4);
      for (int i = 0; i < n; i++)
         fill(want, t[i], red);
      glClearColor(0, 0, 1, 1);
      glClear(GL_COLOR_BUFFER_BIT);
      glUseProgram(pu);
      glUniform4f(glGetUniformLocation(pu, "c"), 1, 0, 0, 1);
      draw_tris((const float(*)[3][2])t, n);
      bad += check("tris", want, px);
   }
   if (only && (!strcmp(only, "full") || !strcmp(only, "half") || !strcmp(only, "blit"))) {
      const float full[2][3][2] = {{{0, 0}, {W, 0}, {0, H}}, {{W, 0}, {W, H}, {0, H}}};
      /* powervr_sgx_blit -H's triangle: (4,4) (20,60) (60,20), y down */
      const float blit[1][3][2] = {{{4, H - 4}, {20, H - 60}, {60, H - 20}}};
      int n = !strcmp(only, "full") ? 2 : 1;
      const float(*t)[3][2] = n == 2 ? full : !strcmp(only, "blit") ? blit : rect;

      for (int i = 0; i < W * H; i++)
         memcpy(want + 4 * i, blue, 4);
      for (int i = 0; i < n; i++)
         fill(want, t[i], red);
      glClearColor(0, 0, 1, 1);
      glClear(GL_COLOR_BUFFER_BIT);
      glUseProgram(pu);
      glUniform4f(glGetUniformLocation(pu, "c"), 1, 0, 0, 1);
      draw_tris(t, n);
      bad += check(only, want, px);
   }

   /* rect */
   if (scene("rect")) {
   for (int i = 0; i < W * H; i++)
      memcpy(want + 4 * i, blue, 4);
   fill(want, rect[0], red), fill(want, rect[1], red);
   glClearColor(0, 0, 1, 1);
   glClear(GL_COLOR_BUFFER_BIT);
   glUseProgram(pu);
   glUniform4f(glGetUniformLocation(pu, "c"), 1, 0, 0, 1);
   draw_tris(rect, 2);
   bad += check("rect", want, px);
   }

   /* overlap: the rectangle, then another over it in green */
   if (scene("overlap")) {
   for (int i = 0; i < W * H; i++)
      memcpy(want + 4 * i, blue, 4);
   fill(want, rect[0], red), fill(want, rect[1], red);
   glClearColor(0, 0, 1, 1);
   fill(want, over[0], green), fill(want, over[1], green);
   glClear(GL_COLOR_BUFFER_BIT);
   glUseProgram(pu);
   glUniform4f(glGetUniformLocation(pu, "c"), 1, 0, 0, 1);
   draw_tris(rect, 2);
   glUseProgram(pc);
   draw_tris(over, 2);
   bad += check("overlap", want, px);
   }

   /* slant */
   if (scene("slant")) {
   for (int i = 0; i < W * H; i++)
      memcpy(want + 4 * i, grey, 4);
   fill(want, slant[0], red);
   glClearColor(0.2f, 0.4f, 0.6f, 1);
   glClear(GL_COLOR_BUFFER_BIT);
   glUseProgram(pu);
   glUniform4f(glGetUniformLocation(pu, "c"), 1, 0, 0, 1);
   draw_tris(slant, 1);
   bad += check("slant", want, px);
   }

   /* strip: the rectangle as a strip of four triangles, indexed from buffer
    * objects */
   if (scene("strip")) {
      float v[6][2] = {{x0, y0}, {x0, y1}, {(x0 + x1) / 2, y0},
                       {(x0 + x1) / 2, y1}, {x1, y0}, {x1, y1}};
      static const GLushort idx[6] = {0, 1, 2, 3, 4, 5};
      GLuint b[2];

      for (int i = 0; i < 6; i++)
         v[i][0] = nx(v[i][0]), v[i][1] = ny(v[i][1]);
      for (int i = 0; i < W * H; i++)
         memcpy(want + 4 * i, grey, 4);
      fill(want, rect[0], green), fill(want, rect[1], green);
      glGenBuffers(2, b);
      glBindBuffer(GL_ARRAY_BUFFER, b[0]);
      glBufferData(GL_ARRAY_BUFFER, sizeof(v), v, GL_STATIC_DRAW);
      glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, b[1]);
      glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
      glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
      glEnableVertexAttribArray(0);
      glClearColor(0.2f, 0.4f, 0.6f, 1);
      glClear(GL_COLOR_BUFFER_BIT);
      glUseProgram(pc);
      glDrawElements(GL_TRIANGLE_STRIP, 6, GL_UNSIGNED_SHORT, NULL);
      bad += check("strip", want, px);
   }

   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglTerminate(dpy);
   printf("%s\n", bad ? "FAIL" : "PASS");
   return bad ? 1 : 0;
}
