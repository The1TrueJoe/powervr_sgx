/*
 * Copyright © 2026 servidorjarvis1-svg
 * SPDX-License-Identifier: MIT
 */

/*
 * The uniform limits, each reported and then used:
 *  1. GL_MAX_VERTEX_UNIFORM_VECTORS >= 256 and
 *     GL_MAX_FRAGMENT_UNIFORM_VECTORS >= 256 (with their components, 1024
 *     each, in an ES 3.0 context): ES 3.0 asks 224 fragment vectors, GL 3.0
 *     1024 components
 *  2. a fragment program with 256 vec4 uniforms, every one read, so the
 *     linker can't drop any and the 256th is live: the whole fragment
 *     budget.  In an ES 3.0 context the 256th is also read through an index
 *     taken from an attribute, which no linker can fold.
 *  3. a vertex program with 256 vec4, the 256th chosen the same way
 *     (ES 3.0 only: a vertex program has had 384 on this driver all along)
 *
 * The index comes from an attribute, not a uniform and not a literal: a
 * uniform int would be a 257th vector (one over the limit, so a correct
 * driver refuses the program), and a constant index lets the linker keep
 * only the element that is read.  All four components are read back.
 *
 * The driver's ES 3.0 needs the rest of the stack (2D texture arrays,
 * transform feedback), so where no ES 3.0 context can be made the test runs
 * in an ES 2.0 one: the limits and case 2 measure this piece there too, as a
 * fragment program's constants take the same path in both.
 *
 *   SGX_DEBUG=hangabort,glsl130,ubo,xfb EGL_PLATFORM=surfaceless sgx_es3uniforms
 *
 * Before 224 vec4 (and 127 before that) the limit line and the 256-vector
 * program fail; with 256 they pass in both contexts.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>

#define W 16
#define H 16
#define FS_N 256 /* fragment vec4: GL 3.0's 1024 components */

static int fails;

static GLuint
prog(const char *vs, const char *fs, int *linked)
{
   GLuint p = glCreateProgram();
   const char *src[2] = {vs, fs};
   GLenum ty[2] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER};
   GLint ok = 0;

   for (int i = 0; i < 2; i++) {
      GLuint s = glCreateShader(ty[i]);

      glShaderSource(s, 1, &src[i], NULL);
      glCompileShader(s);
      glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
      if (!ok) {
         char l[4096];
         glGetShaderInfoLog(s, sizeof l, NULL, l);
         printf("  compile %s: %.300s\n",
                i == 0 ? "vertex" : "fragment", l);
      }
      glAttachShader(p, s);
   }
   glBindAttribLocation(p, 0, "a");
   glBindAttribLocation(p, 1, "f");
   glLinkProgram(p);
   glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      char l[4096];
      glGetProgramInfoLog(p, sizeof l, NULL, l);
      printf("  link: %.300s\n", l);
   }
   *linked = ok;
   return p;
}

static void
limit(const char *name, GLenum e, GLint want)
{
   GLint v = 0;

   glGetIntegerv(e, &v);
   printf("%-44s %d (>= %d): %s\n", name, v, want, v >= want ? "OK" : "FAIL");
   fails += v < want;
}

/* a quad from an attribute, the index (where the program has one) on
 * another; the centre pixel against want (+-1 a byte) */
static void
draw_check(const char *name, GLuint p, int linked, float f,
           const unsigned char *want)
{
   static const float q[] = {-1, -1, 1, -1, -1, 1, -1, 1, 1, -1, 1, 1};
   unsigned char got[4] = {0, 0, 0, 0};

   if (!linked) {
      printf("%-44s (no program): FAIL\n", name);
      fails++;
      return;
   }
   glUseProgram(p);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, q);
   /* a constant generic attribute: an enabled array would take precedence */
   glVertexAttrib1f(1, f);
   glClear(GL_COLOR_BUFFER_BIT);
   glDrawArrays(GL_TRIANGLES, 0, 6);
   glReadPixels(W / 2, H / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, got);
   int ok = 1;
   for (int c = 0; c < 4; c++)
      ok &= abs(got[c] - want[c]) <= 1;
   printf("%-44s %3d %3d %3d %3d (want %3d %3d %3d %3d): %s\n", name, got[0],
          got[1], got[2], got[3], want[0], want[1], want[2], want[3],
          ok ? "OK" : "FAIL");
   fails += !ok;
}

/* u[0] + u[1] + ... + u[n - 1]: every element live, so the whole array is
 * uploaded and the last of it is in the constants the program loads from
 * memory (the SA block holds a fraction) */
static char *
sum_shader(int n, int es3)
{
   char *s = malloc(n * 16 + 512);
   char *p = s;

   p += sprintf(p, "#version %s\nprecision highp float;\n"
                   "uniform vec4 u[%d];\n",
                es3 ? "300 es" : "100", n);
   p += sprintf(p, es3 ? "out vec4 o;\nvoid main() {\n vec4 t = vec4(0.0);\n"
                       : "void main() {\n vec4 t = vec4(0.0);\n");
   for (int i = 0; i < n; i++)
      p += sprintf(p, " t += u[%d];\n", i);
   sprintf(p, es3 ? " o = t;\n}\n" : " gl_FragColor = t;\n}\n");
   return s;
}

/* the array filled so that only element k is set: the sum is that value */
static void
one_hot(GLuint p, int linked, float *v, int n, int k,
        const unsigned char *want)
{
   if (!linked)
      return; /* draw_check counts the missing program */
   for (int i = 0; i < n * 4; i++)
      v[i] = 0.0f;
   for (int c = 0; c < 4; c++)
      v[k * 4 + c] = want[c] / 255.0f;
   glUseProgram(p);
   GLint loc = glGetUniformLocation(p, "u[0]");

   glUniform4fv(loc, n, v);
   GLenum e = glGetError();

   if (e)
      printf("  upload of %d vec4 at %d: GL error 0x%x\n", n, loc, e);
}

int
main(void)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint maj, min;

   if (!eglInitialize(d, &maj, &min)) {
      printf("eglInitialize failed\n");
      return 1;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   /* SURFACE_TYPE 0: surfaceless, and the config has to allow it */
   const EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                        EGL_SURFACE_TYPE, 0, EGL_NONE};
   EGLConfig cfg;
   EGLint n = 0;
   eglChooseConfig(d, ca, &cfg, 1, &n);
   const EGLint xa3[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE};
   EGLContext c = eglCreateContext(d, cfg, EGL_NO_CONTEXT, xa3);
   int es3 = 1;

   if (c == EGL_NO_CONTEXT ||
       !eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, c)) {
      const EGLint xa2[] = {EGL_CONTEXT_MAJOR_VERSION, 2, EGL_NONE};
      es3 = 0;
      eglGetError();
      c = eglCreateContext(d, cfg, EGL_NO_CONTEXT, xa2);
      if (c == EGL_NO_CONTEXT ||
          !eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, c)) {
         printf("no context 0x%x\n", eglGetError());
         return 1;
      }
   }
   printf("%s (ES 3.0 cases %s)\n", glGetString(GL_VERSION),
          es3 ? "run" : "skipped");

   /* 1 */
   limit("1 MAX_VERTEX_UNIFORM_VECTORS", GL_MAX_VERTEX_UNIFORM_VECTORS, 256);
   limit("1 MAX_FRAGMENT_UNIFORM_VECTORS", GL_MAX_FRAGMENT_UNIFORM_VECTORS,
         FS_N);
   if (es3) {
      limit("1 MAX_VERTEX_UNIFORM_COMPONENTS",
            GL_MAX_VERTEX_UNIFORM_COMPONENTS, 1024);
      limit("1 MAX_FRAGMENT_UNIFORM_COMPONENTS",
            GL_MAX_FRAGMENT_UNIFORM_COMPONENTS, FS_N * 4);
   }

   GLuint ct, fb;
   glGenTextures(1, &ct);
   glBindTexture(GL_TEXTURE_2D, ct);
   if (es3)
      glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, W, H);
   else
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, W, H, 0, GL_RGBA,
                   GL_UNSIGNED_BYTE, NULL);
   glGenFramebuffers(1, &fb);
   glBindFramebuffer(GL_FRAMEBUFFER, fb);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                          ct, 0);
   glViewport(0, 0, W, H);
   glClearColor(0, 0, 0, 1);

   static const char *vs_plain =
      "#version 100\nattribute vec2 a;\n"
      "void main() { gl_Position = vec4(a, 0.0, 1.0); }\n";
   static const char *vs_plain3 =
      "#version 300 es\nin vec2 a;\n"
      "void main() { gl_Position = vec4(a, 0.0, 1.0); }\n";
   static const char *vs_f =
      "#version 300 es\nin vec2 a;\nin float f;\nout float fi;\n"
      "void main() { fi = f; gl_Position = vec4(a, 0.0, 1.0); }\n";
   static const char *vs_idx =
      "#version 300 es\nin vec2 a;\nin float f;\nuniform vec4 u[256];\n"
      "out vec4 c;\n"
      "void main() { c = u[int(f + 0.5)]; gl_Position = vec4(a, 0.0, 1.0); }\n";
   static const char *fs_c =
      "#version 300 es\nprecision highp float;\n"
      "in vec4 c;\nout vec4 o;\nvoid main() { o = c; }\n";

   /* 2a, 2b: all 256 read, either end hot: the whole fragment budget */
   {
      char *fs = sum_shader(FS_N, es3);
      int linked;
      GLuint p = prog(es3 ? vs_plain3 : vs_plain, fs, &linked);
      float *v = calloc(FS_N * 4, sizeof(float));
      static const unsigned char want[4] = {32, 64, 128, 255};

      one_hot(p, linked, v, FS_N, FS_N - 1, want);
      draw_check("2a fragment 256 vec4, u[255]", p, linked, 0.0f, want);
      one_hot(p, linked, v, FS_N, 0, want);
      draw_check("2b fragment 256 vec4, u[0]", p, linked, 0.0f, want);
      free(v);
      free(fs);
   }
   /* 2c: u[255], one of the 256 the limit allows, chosen from an attribute */
   if (es3) {
      static const char *fs =
         "#version 300 es\nprecision highp float;\nuniform vec4 u[256];\n"
         "in float fi;\nout vec4 o;\nvoid main() { o = u[int(fi + 0.5)]; }\n";
      int linked;
      GLuint p = prog(vs_f, fs, &linked);
      float *v = calloc(FS_N * 4, sizeof(float));
      static const unsigned char want[4] = {32, 64, 128, 255};

      one_hot(p, linked, v, FS_N, FS_N - 1, want);
      draw_check("2c fragment u[255] of 256, indexed", p, linked, 255.0f,
                 want);
      free(v);
   }
   /* 3: the vertex program's 256, the 256th chosen the same way */
   if (es3) {
      int linked;
      GLuint p = prog(vs_idx, fs_c, &linked);
      float *v = calloc(256 * 4, sizeof(float));
      static const unsigned char want[4] = {200, 100, 50, 255};

      one_hot(p, linked, v, 256, 255, want);
      draw_check("3 vertex program, u[255] of 256", p, linked, 255.0f, want);
      free(v);
   }

   GLenum e = glGetError();
   printf("GL error 0x%x\n", e);
   printf("result: %d failed\n", fails + (e != 0));
   return fails || e;
}
