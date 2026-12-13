/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * Loops whose trip count differs between neighboring pixels.
 *
 * Each pixel runs a loop n times, where n depends on its position, and
 * writes the count it reached as red (and n as green). A pattern passes when
 * every pixel's count is its own n. When it doesn't, the counts and the map
 * of the first 32x8 pixels show what a branch does when its pixels disagree
 * (ISA.md, "A divergent branch": every pixel of a 2x2 quad follows one of
 * them). The compiler runs a loop with a bound to that bound for the whole
 * quad, so each pixel stops counting at its own n; `noquadloops` in
 * SGX_COMPILER_DEBUG turns that off. A loop without one (`while`) runs until
 * none of the quad's pixels does (`noanyloops` turns that off). The vs- shapes run the loop in the
 * vertex shader, one point per pixel.
 *
 * `sgx_divloop d` prints dFdx and dFdy of a value distinct at each pixel of
 * a 2x2 quad instead, to show which pixels a derivative reads.
 *
 *   SGX_DEBUG=hangabort EGL_PLATFORM=surfaceless LD_LIBRARY_PATH=<lib> \
 *     ./sgx_divloop [pattern | d] [shape]
 *
 * A pattern of -1 runs them all; a shape name runs that shape alone.
 */

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 64
#define H 64

static const char *vs =
   "#version 300 es\n"
   "layout(location = 0) in vec4 a;\n"
   "void main() { gl_Position = a; }\n";

/* n(x, y) for each pattern */
#define NFUNC                                                                 \
   "int nof(int x, int y) {\n"                                                \
   "   if (pat == 0) return (x & 3) + 1;\n"                                   \
   "   if (pat == 1) return x == y ? 8 : 1;\n"                                \
   "   if (pat == 2) return x == y ? 1 : 8;\n"                                \
   "   if (pat == 3) return (x >> 3 & 1) != 0 ? 8 : 1;\n"                     \
   "   if (pat == 4) return (y >> 2 & 1) != 0 ? 8 : 1;\n"                     \
   "   if (pat == 5) return (x & 1) != 0 ? 8 : 1;\n"                          \
   "   if (pat == 6) return (y & 1) != 0 ? 8 : 1;\n"                          \
   "   return ((x & 15) == 0 && (y & 3) == 0) ? 8 : 1;\n"                     \
   "}\n"

/* the loops: each adds 1 to a, n times */
static const struct {
   const char *name, *loop;
   int vertex; /* run in the vertex shader, one point per pixel */
} shapes[] = {
   {"for", "for (int i = 0; i < n; i++) a += 1.0;", 0},
   /* a break in the middle of an endless loop */
   {"break",
    "int i = 0; while (true) { a += 1.0; i++; if (i >= n) break; }", 0},
   /* a constant bound and a break */
   {"bound",
    "for (int i = 0; i < 16; i++) { if (i >= n) break; a += 1.0; }", 0},
   /* a discard no pixel reaches while it runs */
   {"kill",
    "for (int i = 0; i < 16; i++) { if (i >= n) break; a += 1.0;"
    " if (i >= 7 && n < 8) discard; }", 0},
   /* no bound the compiler knows (zero is 0, but a uniform): the loop runs
    * until none of the quad's pixels does */
   {"while", "int m = n ^ zero, i = 0; while (i < m) { a += 1.0; i++; }", 0},
   {"vs-for", "for (int i = 0; i < n; i++) a += 1.0;", 1},
   {"vs-bound",
    "for (int i = 0; i < 16; i++) { if (i >= n) break; a += 1.0; }", 1},
   {"vs-while", "int m = n ^ zero, i = 0; while (i < m) { a += 1.0; i++; }",
    1},
};

static const char *fs_tmpl =
   "#version 300 es\n"
   "precision highp float;\n"
   "precision highp int;\n"
   "uniform int pat, zero;\n"
   "out vec4 c;\n" NFUNC
   "void main() {\n"
   "   ivec2 p = ivec2(gl_FragCoord.xy);\n"
   "   int n = nof(p.x, p.y);\n"
   "   float a = 0.0;\n"
   "   %s\n"
   "   c = vec4(a / 255.0, float(n) / 255.0, 0.0, 1.0);\n"
   "}\n";

/* a point at the center of pixel (x, y) for vertex y * W + x */
static const char *vs_tmpl =
   "#version 300 es\n"
   "precision highp float;\n"
   "precision highp int;\n"
   "uniform int pat, zero;\n"
   "flat out vec2 cv;\n" NFUNC
   "void main() {\n"
   "   int x = gl_VertexID %% 64, y = gl_VertexID / 64;\n"
   "   int n = nof(x, y);\n"
   "   float a = 0.0;\n"
   "   %s\n"
   "   cv = vec2(a, float(n)) / 255.0;\n"
   "   gl_Position = vec4((vec2(x, y) + 0.5) / 32.0 - 1.0, 0.0, 1.0);\n"
   "   gl_PointSize = 1.0;\n"
   "}\n";

static const char *fs_point =
   "#version 300 es\n"
   "precision highp float;\n"
   "flat in vec2 cv;\n"
   "out vec4 c;\n"
   "void main() { c = vec4(cv, 0.0, 1.0); }\n";

/* per-pixel derivatives: v = a distinct value per pixel; r = dFdx(v),
 * g = dFdy(v) (offset by 128), b = v */
static const char *fs_deriv =
   "#version 300 es\n"
   "precision highp float;\n"
   "out vec4 c;\n"
   "void main() {\n"
   "   ivec2 p = ivec2(gl_FragCoord.xy);\n"
   "   float v = float((p.x & 1) * 3 + (p.y & 1) * 17 + (p.x & p.y & 1) * 29 + (p.x >> 1 & 1) * 41 + (p.y >> 1 & 1) * 83);\n"
   "   c = vec4((dFdx(v) + 128.0) / 255.0, (dFdy(v) + 128.0) / 255.0, v / 255.0, 1.0);\n"
   "}\n";

static void
deriv(void)
{
   static unsigned char px[W * H * 4];

   glClearColor(0, 0, 0, 1);
   glClear(GL_COLOR_BUFFER_BIT);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
   /* the 4x4 pixels at (8..11, 8..11), GL y up: v, dx, dy */
   for (int y = 11; y >= 8; y--) {
      printf("  y%-2d", y);
      for (int x = 8; x < 12; x++) {
         unsigned char *q = &px[(y * W + x) * 4];
         printf("  v%3d dx%4d dy%4d", q[2], q[0] - 128, q[1] - 128);
      }
      printf("\n");
   }
}

static const float quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = glCreateShader(type);
   GLint ok;

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      char log[1024] = {0};

      glGetShaderInfoLog(s, sizeof(log), NULL, log);
      printf("compile: %s\n", log);
      exit(2);
   }
   return s;
}

static GLuint
program(const char *v, const char *fs)
{
   GLuint p = glCreateProgram();
   GLint ok;

   glAttachShader(p, shader(GL_VERTEX_SHADER, v));
   glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   glLinkProgram(p);
   glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      char log[1024] = {0};

      glGetProgramInfoLog(p, sizeof(log), NULL, log);
      printf("link: %s\n", log);
      exit(2);
   }
   return p;
}

/* draw one pattern; print the (n, count) pairs, and a map of the top-left
 * 32x8 pixels' counts; return the number of wrong pixels */
static int
run(GLuint prog, const char *shape, int vertex, int pat)
{
   static unsigned char px[W * H * 4];
   int hist[256][256];
   int wrong = 0;

   glUseProgram(prog);
   glUniform1i(glGetUniformLocation(prog, "pat"), pat);
   glClearColor(0, 0, 1, 1);
   glClear(GL_COLOR_BUFFER_BIT);
   if (vertex) {
      glDisableVertexAttribArray(0);
      glDrawArrays(GL_POINTS, 0, W * H);
      glEnableVertexAttribArray(0);
   } else {
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   }
   glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);

   memset(hist, 0, sizeof(hist));
   for (int i = 0; i < W * H; i++) {
      hist[px[i * 4 + 1]][px[i * 4]]++;
      wrong += px[i * 4] != px[i * 4 + 1] || px[i * 4 + 1] == 0;
   }
   printf("%-8s pattern %d: %d wrong of %d;", shape, pat, wrong, W * H);
   for (int n = 0; n < 256; n++)
      for (int k = 0; k < 256; k++)
         if (hist[n][k])
            printf(" n%d->%d x%d", n, k, hist[n][k]);
   printf("\n");
   if (wrong) {
      for (int y = 0; y < 8; y++) {
         printf("  y%d ", y);
         for (int x = 0; x < 32; x++) {
            int k = px[(y * W + x) * 4], n = px[(y * W + x) * 4 + 1];
            printf("%c", k == n ? '.' : k < 10 ? '0' + k : '+');
         }
         printf("\n");
      }
   }
   return wrong;
}

int
main(int argc, char **argv)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLConfig cfg;
   EGLint n, major, minor;
   GLuint vao, vbo;
   int only = argc > 1 ? atoi(argv[1]) : -1;
   const char *shape = argc > 2 ? argv[2] : NULL;
   int fails = 0;

   if (!eglInitialize(d, &major, &minor)) {
      printf("no EGL (%#x)\n", eglGetError());
      return 2;
   }
   EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                  EGL_SURFACE_TYPE,    EGL_PBUFFER_BIT,
                  EGL_RED_SIZE,        8,
                  EGL_GREEN_SIZE,      8,
                  EGL_BLUE_SIZE,       8,
                  EGL_ALPHA_SIZE,      8,
                  EGL_NONE};
   if (!eglChooseConfig(d, ca, &cfg, 1, &n) || n < 1) {
      printf("no ES3 config (%#x)\n", eglGetError());
      return 2;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   EGLint pa[] = {EGL_WIDTH, W, EGL_HEIGHT, H, EGL_NONE};
   EGLint xa[] = {EGL_CONTEXT_MAJOR_VERSION, 3,
                  EGL_CONTEXT_MINOR_VERSION, 0, EGL_NONE};
   EGLSurface s = eglCreatePbufferSurface(d, cfg, pa);
   EGLContext x = eglCreateContext(d, cfg, EGL_NO_CONTEXT, xa);

   if (!s || !x || !eglMakeCurrent(d, s, s, x)) {
      printf("no context (%#x)\n", eglGetError());
      return 2;
   }
   printf("renderer: %s, %s\n", (const char *)glGetString(GL_RENDERER),
          (const char *)glGetString(GL_VERSION));

   glGenVertexArrays(1, &vao);
   glBindVertexArray(vao);
   glGenBuffers(1, &vbo);
   glBindBuffer(GL_ARRAY_BUFFER, vbo);
   glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
   glEnableVertexAttribArray(0);
   glViewport(0, 0, W, H);
   glDisable(GL_DEPTH_TEST);
   glDisable(GL_BLEND);

   if (argc > 1 && argv[1][0] == 'd') {
      glUseProgram(program(vs, fs_deriv));
      deriv();
      return 0;
   }
   int ns = sizeof(shapes) / sizeof(shapes[0]);
   GLuint progs[sizeof(shapes) / sizeof(shapes[0])];
   for (int k = 0; k < ns; k++) {
      static char src[4096];

      snprintf(src, sizeof(src), shapes[k].vertex ? vs_tmpl : fs_tmpl,
               shapes[k].loop);
      progs[k] = shapes[k].vertex ? program(src, fs_point) : program(vs, src);
   }
   for (int p = 0; p < 8; p++) {
      if (only >= 0 && p != only)
         continue;
      for (int k = 0; k < ns; k++)
         if (!shape || !strcmp(shape, shapes[k].name))
            fails += run(progs[k], shapes[k].name, shapes[k].vertex, p) != 0;
   }
   printf("gl error: %#x\n", glGetError());
   printf("RESULT %s\n", fails ? "FAIL" : "PASS");
   return fails ? 1 : 0;
}
