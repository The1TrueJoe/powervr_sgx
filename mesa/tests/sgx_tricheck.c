/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_tricheck: GLES2 triangles into a pbuffer, every pixel read back and
 * compared with a CPU rasterization (pixel centres).  A wrong pixel next to a
 * triangle's edge is counted apart, as an edge pixel (the fill rule isn't
 * settled yet); any other wrong pixel fails.  Exit 0 when none does.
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
 * The scenes run in the order named, and may repeat (a frame after a scene
 * that made the GPU reset must still be right).  By name only:
 *   tris     the triangles in SGX_TRICHECK_TRIS="x0,y0,x1,y1,x2,y2;..."
 *            (pixels, y down), red over blue, in order
 * SGX_TRICHECK_MAP=1 prints a map of the wrong pixels.
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>

static int W = 64, H = 64;
static const char *cur; /* the scene being run */

static const unsigned char blue[4] = {0, 0, 255, 255}, red[4] = {255, 0, 0, 255},
                           green[4] = {0, 255, 0, 255}, grey[4] = {51, 102, 153, 255};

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

/* is (px, py) inside the triangle (pixels, y down, either winding) */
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

/* the expected image, in GL's rows (bottom first) as glReadPixels returns them */
static void
fill(unsigned char *want, const float t[3][2], const unsigned char c[4])
{
   for (int y = 0; y < H; y++)
      for (int x = 0; x < W; x++)
         if (inside(t, x + 0.5f, y + 0.5f))
            memcpy(want + 4 * ((H - 1 - y) * W + x), c, 4);
}

static void
clear_to(unsigned char *want, const unsigned char c[4])
{
   for (int i = 0; i < W * H; i++)
      memcpy(want + 4 * i, c, 4);
   glClearColor(c[0] / 255.0f, c[1] / 255.0f, c[2] / 255.0f, c[3] / 255.0f);
   glClear(GL_COLOR_BUFFER_BIT);
}

static void
draw_tris(const float (*t)[3][2], int n)
{
   float v[48][2];

   for (int i = 0; i < n && i < 16; i++)
      for (int k = 0; k < 3; k++)
         v[3 * i + k][0] = nx(t[i][k][0]), v[3 * i + k][1] = ny(t[i][k][1]);
   glBindBuffer(GL_ARRAY_BUFFER, 0);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, v);
   glEnableVertexAttribArray(0);
   glDrawArrays(GL_TRIANGLES, 0, 3 * n);
}

/* a wrong pixel is an edge pixel when a 4-neighbour is expected another colour */
static int
on_edge(const unsigned char *want, int x, int y)
{
   static const int d[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
   const unsigned char *w = want + 4 * (y * W + x);

   for (int i = 0; i < 4; i++) {
      int u = x + d[i][0], v = y + d[i][1];

      if (u >= 0 && v >= 0 && u < W && v < H && memcmp(want + 4 * (v * W + u), w, 4))
         return 1;
   }
   return 0;
}

static int
check(const char *name, const unsigned char *want, unsigned char *px)
{
   int bad = 0, edge = 0, first = -1;

   glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (int i = 0; i < W * H; i++) {
      if (!memcmp(px + 4 * i, want + 4 * i, 4))
         continue;
      if (on_edge(want, i % W, i / W)) {
         edge++;
      } else {
         if (first < 0)
            first = i;
         bad++;
      }
   }
   printf("%-8s %d/%d pixels right, %d edge pixels differ", name, W * H - bad - edge, W * H,
          edge);
   if (first >= 0)
      printf(", first wrong (%d,%d) %02x%02x%02x%02x want %02x%02x%02x%02x", first % W,
             first / W, px[4 * first], px[4 * first + 1], px[4 * first + 2],
             px[4 * first + 3], want[4 * first], want[4 * first + 1], want[4 * first + 2],
             want[4 * first + 3]);
   printf(", GL error %#x: %s\n", glGetError(), bad ? "FAIL" : "ok");
   if ((bad || edge) && getenv("SGX_TRICHECK_MAP")) {
      for (int y = H - 1; y >= 0; y--) { /* top row first: . right, e edge, x wrong */
         for (int x = 0; x < W; x++) {
            const unsigned char *p = px + 4 * (y * W + x), *w = want + 4 * (y * W + x);

            putchar(!memcmp(p, w, 4) ? '.' : on_edge(want, x, y) ? 'e' : 'x');
         }
         putchar('\n');
      }
   }
   return bad;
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
   GLuint pu, pc;
   int bad = 0;

   if (argc > 2)
      W = atoi(argv[1]), H = atoi(argv[2]);
   char list[256] = "full,blit,slant,half,rect,overlap,strip";

   if (argc > 3)
      snprintf(list, sizeof(list), "%s", argv[3]);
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
