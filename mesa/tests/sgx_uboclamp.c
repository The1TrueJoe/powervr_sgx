/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * Uniform block array reads in a loop whose pixels leave at different trips.
 *
 * The block holds a[N] (a[k].x = k + 1) and its buffer is exactly that size.
 * Each pixel sums a[i].x for i below its own n, 1 to N, and writes the sum
 * as red and n as green.
 *
 * - `unrolled` (N = 8): the loop is unrolled into nested ifs, each around a
 *   load. An if left as a branch follows one pixel of its 2x2 quad (ISA.md,
 *   "A divergent branch"), so the compiler must flatten them, which it does
 *   for a load it knows stays inside its array.
 * - `loop` (N = 32, past the unroll limit): the loop runs to its bound for
 *   the whole quad (quad_loops), so a pixel that has left reads a[i] at its
 *   last i, up to a[32], one past the block.
 *
 * The compiler clamps a uniform block load's register offset to the array
 * and then lets every pixel read it; `noubocl` in SGX_COMPILER_DEBUG turns
 * both off (`unrolled` then fails).
 *
 *   SGX_DEBUG=hangabort EGL_PLATFORM=surfaceless LD_LIBRARY_PATH=<lib> \
 *     ./sgx_uboclamp
 */

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <stdio.h>
#include <stdlib.h>

#define W 64
#define H 64

static const char *vs = "#version 300 es\n"
                        "layout(location = 0) in vec4 p;\n"
                        "void main() { gl_Position = p; }\n";

static const char *fs_tmpl =
   "#version 300 es\n"
   "precision highp float;\n"
   "precision highp int;\n"
   "layout(std140) uniform B { vec4 a[%d]; };\n"
   "out vec4 c;\n"
   "void main() {\n"
   "   int x = int(gl_FragCoord.x), y = int(gl_FragCoord.y);\n"
   "   int n = ((x ^ y) & %d) + 1;\n"
   "   float s = 0.0;\n"
   "   for (int i = 0; i < %d; i++) {\n"
   "      if (i >= n)\n"
   "         break;\n"
   "      s += a[i].x;\n"
   "   }\n"
   "   c = vec4(s / 528.0, float(n) / 32.0, 0.0, 1.0);\n"
   "}\n";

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

/* draw shape (n elements) and count the pixels that aren't right */
static int
run(const char *name, int nel)
{
   static char fs[2048];
   static unsigned char px[W * H * 4];
   float a[32][4] = {{0}};
   GLuint ubo, p = glCreateProgram();
   int fails = 0;

   snprintf(fs, sizeof(fs), fs_tmpl, nel, nel - 1, nel);
   glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
   glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   glLinkProgram(p);
   glUseProgram(p);
   for (int k = 0; k < nel; k++)
      a[k][0] = (float)(k + 1);
   glGenBuffers(1, &ubo);
   glBindBuffer(GL_UNIFORM_BUFFER, ubo);
   glBufferData(GL_UNIFORM_BUFFER, nel * 16, a, GL_STATIC_DRAW);
   glBindBufferBase(GL_UNIFORM_BUFFER, 0, ubo);
   glUniformBlockBinding(p, glGetUniformBlockIndex(p, "B"), 0);

   glClearColor(0, 0, 1, 1);
   glClear(GL_COLOR_BUFFER_BIT);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (int yy = 0; yy < H; yy++) {
      for (int xx = 0; xx < W; xx++) {
         const unsigned char *c = px + (yy * W + xx) * 4;
         int nn = ((xx ^ yy) & (nel - 1)) + 1;
         int r = (int)(nn * (nn + 1) / 2 / 528.0 * 255.0 + 0.5);
         int g = (int)(nn / 32.0 * 255.0 + 0.5);

         if (abs(c[0] - r) > 1 || abs(c[1] - g) > 1 || c[2]) {
            if (fails < 4)
               printf("  %s (%d,%d) n %d: got %d %d %d, want %d %d 0\n", name,
                      xx, yy, nn, c[0], c[1], c[2], r, g);
            fails++;
         }
      }
   }
   printf("%-8s %d of %d pixels wrong, gl error %#x\n", name, fails, W * H,
          glGetError());
   glDeleteBuffers(1, &ubo);
   glDeleteProgram(p);
   return fails;
}

int
main(void)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLConfig cfg;
   EGLint n, major, minor;
   GLuint vao, vbo;
   int fails = 0;

   if (!eglInitialize(d, &major, &minor))
      return 2;
   EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE,
                  EGL_PBUFFER_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                  EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
   if (!eglChooseConfig(d, ca, &cfg, 1, &n) || n < 1)
      return 2;
   eglBindAPI(EGL_OPENGL_ES_API);
   EGLint pa[] = {EGL_WIDTH, W, EGL_HEIGHT, H, EGL_NONE};
   EGLint xa[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE};
   EGLSurface s = eglCreatePbufferSurface(d, cfg, pa);
   EGLContext x = eglCreateContext(d, cfg, EGL_NO_CONTEXT, xa);
   if (!s || !x || !eglMakeCurrent(d, s, s, x))
      return 2;

   glGenVertexArrays(1, &vao);
   glBindVertexArray(vao);
   glGenBuffers(1, &vbo);
   glBindBuffer(GL_ARRAY_BUFFER, vbo);
   glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
   glEnableVertexAttribArray(0);
   glViewport(0, 0, W, H);

   fails += run("unrolled", 8);
   fails += run("loop", 32);
   printf("RESULT %s\n", fails ? "FAIL" : "PASS");
   return fails ? 1 : 0;
}
