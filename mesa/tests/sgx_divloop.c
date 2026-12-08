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
 * them, so patterns 3 and 4 pass and the others fail today).
 *
 * `sgx_divloop d` prints dFdx and dFdy of a value distinct at each pixel of
 * a 2x2 quad instead, to show which pixels a derivative reads.
 *
 *   SGX_DEBUG=hangabort EGL_PLATFORM=surfaceless LD_LIBRARY_PATH=<lib> \
 *     ./sgx_divloop [pattern | d]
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

/* shape 0: for (i < n) */
static const char *fs_for =
   "#version 300 es\n"
   "precision highp float;\n"
   "precision highp int;\n"
   "uniform int pat;\n"
   "out vec4 c;\n" NFUNC
   "void main() {\n"
   "   ivec2 p = ivec2(gl_FragCoord.xy);\n"
   "   int n = nof(p.x, p.y);\n"
   "   float a = 0.0;\n"
   "   for (int i = 0; i < n; i++)\n"
   "      a += 1.0;\n"
   "   c = vec4(a / 255.0, float(n) / 255.0, 0.0, 1.0);\n"
   "}\n";

/* shape 1: a break in the middle of an endless loop */
static const char *fs_brk =
   "#version 300 es\n"
   "precision highp float;\n"
   "precision highp int;\n"
   "uniform int pat;\n"
   "out vec4 c;\n" NFUNC
   "void main() {\n"
   "   ivec2 p = ivec2(gl_FragCoord.xy);\n"
   "   int n = nof(p.x, p.y);\n"
   "   float a = 0.0;\n"
   "   int i = 0;\n"
   "   while (true) {\n"
   "      a += 1.0;\n"
   "      i++;\n"
   "      if (i >= n)\n"
   "         break;\n"
   "   }\n"
   "   c = vec4(a / 255.0, float(n) / 255.0, 0.0, 1.0);\n"
   "}\n";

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
program(const char *fs)
{
   GLuint p = glCreateProgram();
   GLint ok;

   glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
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
run(GLuint prog, const char *shape, int pat)
{
   static unsigned char px[W * H * 4];
   int hist[256][256];
   int wrong = 0;

   glUseProgram(prog);
   glUniform1i(glGetUniformLocation(prog, "pat"), pat);
   glClearColor(0, 0, 1, 1);
   glClear(GL_COLOR_BUFFER_BIT);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);

   memset(hist, 0, sizeof(hist));
   for (int i = 0; i < W * H; i++) {
      hist[px[i * 4 + 1]][px[i * 4]]++;
      wrong += px[i * 4] != px[i * 4 + 1] || px[i * 4 + 1] == 0;
   }
   printf("%s pattern %d: %d wrong of %d;", shape, pat, wrong, W * H);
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
      glUseProgram(program(fs_deriv));
      deriv();
      return 0;
   }
   GLuint pf = program(fs_for), pb = program(fs_brk);
   for (int p = 0; p < 8; p++) {
      if (only >= 0 && p != only)
         continue;
      fails += run(pf, "for", p) != 0;
      fails += run(pb, "break", p) != 0;
   }
   printf("gl error: %#x\n", glGetError());
   printf("RESULT %s\n", fails ? "FAIL" : "PASS");
   return fails ? 1 : 0;
}
