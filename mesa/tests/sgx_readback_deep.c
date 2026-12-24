/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * A readback behind a render longer than the driver's wait.
 *
 * The render is a pile of full-screen layers in one pbuffer frame (no swap
 * or flush between them), each a slow shader blended as ONE,
 * ONE_MINUS_SRC_ALPHA with alpha 1, so the tiles shade every layer and each
 * replaces the last. Every layer but the top one writes red, the top one
 * green. The test times a layer first, then piles up about 4 s of them and
 * reads one pixel back: it must be green. A readback that stops waiting
 * before the render ends (2 s once) decodes texels from before it.
 *
 *   SGX_DEBUG=hangabort EGL_PLATFORM=surfaceless LD_LIBRARY_PATH=<lib> \
 *     ./sgx_readback_deep
 */

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define W 720
#define H 480
#define RENDER_MS 4000.0 /* under the kernel's five 2 s job timeouts */

static const char *vs = "#version 300 es\n"
                        "layout(location = 0) in vec4 p;\n"
                        "void main() { gl_Position = p; }\n";

/* n trips of a dependent chain; step(2.0, a) is 0 but not to the compiler */
static const char *fs = "#version 300 es\n"
                        "precision highp float;\n"
                        "uniform int n;\n"
                        "uniform vec3 col;\n"
                        "out vec4 c;\n"
                        "void main() {\n"
                        "   float a = gl_FragCoord.x * 0.001;\n"
                        "   for (int i = 0; i < n; i++)\n"
                        "      a = fract(a * 1.0001 + 0.1);\n"
                        "   c = vec4(col, 1.0) + vec4(0.0, 0.0, 0.0, step(2.0, a));\n"
                        "}\n";

static const float quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};

static double
now_ms(void)
{
   struct timespec t;

   clock_gettime(CLOCK_MONOTONIC, &t);
   return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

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

int
main(void)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLConfig cfg;
   EGLint n, major, minor;
   GLuint vao, vbo, p;
   unsigned char px[4];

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
   p = glCreateProgram();
   glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
   glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   glLinkProgram(p);
   glUseProgram(p);
   glUniform1i(glGetUniformLocation(p, "n"), 64);
   GLint col = glGetUniformLocation(p, "col");

   /* a layer's time: 10 renders of one, each read back */
   glUniform3f(col, 1, 0, 0);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   double t0 = now_ms();
   for (int i = 0; i < 10; i++) {
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   }
   double layer = (now_ms() - t0) / 10;
   int layers = layer > 0 ? (int)(RENDER_MS / layer) + 1 : 2000;

   if (layers > 2000)
      layers = 2000;
   if (layers < 2)
      layers = 2;

   /* the pile, then the readback */
   glEnable(GL_BLEND);
   glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
   t0 = now_ms();
   for (int i = 0; i < layers; i++) {
      if (i == layers - 1)
         glUniform3f(col, 0, 1, 0);
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   }
   double t1 = now_ms();
   glReadPixels(W / 2, H / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   double t2 = now_ms();
   int ok = px[0] < 2 && px[1] > 253 && px[2] < 2;

   printf("%.2f ms a layer, %d layers recorded in %.0f ms, readback %.0f ms: "
          "%d %d %d %d (want 0 255 0 255), gl error %#x\n",
          layer, layers, t1 - t0, t2 - t1, px[0], px[1], px[2], px[3],
          glGetError());
   printf("RESULT %s\n", ok ? "PASS" : "FAIL");
   return ok ? 0 : 1;
}
