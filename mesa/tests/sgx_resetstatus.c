/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * The reset status a robust context reads after glFinish (#406).
 *
 *   EGL_PLATFORM=surfaceless LD_LIBRARY_PATH=<lib> ./sgx_resetstatus [-r [draws]]
 *
 * Always: a frame drawn, finished and read back, then the status asked for
 * 100 times; each must be GL_NO_ERROR.
 * -r: then one render longer than the kernel's job timeouts (draws quads, each
 * sampling an NPOT cube twice; default 2000, about one timeout reset), finished
 * and read back. The status asked for right after must be a reset, before any
 * later submit. This resets the GPU once: run it only on a board where that's
 * allowed.
 *
 * Exit status: 0 pass, 1 fail, 2 can't run (no robust ES 3.0 context).
 */

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
/* after gl3.h, which defines GL_APIENTRY */
#include <GLES2/gl2ext.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 512
#define H 512
#define CUBE 57

static const char *vs = "#version 300 es\n"
                        "layout(location = 0) in vec2 a;\n"
                        "out vec3 d;\n"
                        "void main() {\n"
                        "   d = vec3(a, 1.0 - 0.5 * a.x * a.y);\n"
                        "   gl_Position = vec4(a, 0.0, 1.0);\n"
                        "}\n";

static const char *fs = "#version 300 es\n"
                        "precision highp float;\n"
                        "uniform samplerCube s;\n"
                        "in vec3 d;\n"
                        "out vec4 o;\n"
                        "void main() { o = texture(s, d) + 0.5 * texture(s, d.zyx); }\n";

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
      char log[1024];

      glGetShaderInfoLog(s, sizeof(log), NULL, log);
      printf("compile failed: %s\n", log);
      exit(2);
   }
   return s;
}

/* a mipmapped NPOT cube, the slow sampling path */
static void
cube(void)
{
   static uint8_t px[CUBE * CUBE * 4];

   for (int f = 0; f < 6; f++)
      for (int sz = CUBE, lv = 0; sz >= 1; sz /= 2, lv++) {
         for (int i = 0; i < sz * sz; i++) {
            px[i * 4 + 0] = (uint8_t)(i * 7);
            px[i * 4 + 1] = (uint8_t)(f * 40 + lv * 20);
            px[i * 4 + 2] = (uint8_t)(i >> 3);
            px[i * 4 + 3] = 255;
         }
         glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, lv, GL_RGBA8, sz, sz, 0, GL_RGBA,
                      GL_UNSIGNED_BYTE, px);
      }
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
}

int
main(int argc, char **argv)
{
   int reset = argc > 1 && !strcmp(argv[1], "-r");
   int draws = reset && argc > 2 ? atoi(argv[2]) : 2000;
   static uint8_t px[W * H * 4];
   PFNGLGETGRAPHICSRESETSTATUSEXTPROC status;
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLConfig cfg;
   EGLint n, major, minor;
   GLuint prog, tex, rt, fbo, vao, vbo;
   GLenum rs;
   int fail = 0;

   if ((argc > 1 && !reset) || draws < 1) {
      printf("usage: %s [-r [draws]]\n", argv[0]);
      return 2;
   }
   if (!eglInitialize(d, &major, &minor)) {
      printf("no EGL (%#x)\n", eglGetError());
      return 2;
   }
   EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                  EGL_RED_SIZE,        8,                   EGL_NONE};
   EGLint pa[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
   EGLint xa[] = {EGL_CONTEXT_MAJOR_VERSION,
                  3,
                  EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY,
                  EGL_LOSE_CONTEXT_ON_RESET,
                  EGL_NONE};
   if (!eglChooseConfig(d, ca, &cfg, 1, &n) || n < 1) {
      printf("no ES3 config (%#x)\n", eglGetError());
      return 2;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   EGLSurface s = eglCreatePbufferSurface(d, cfg, pa);
   EGLContext x = eglCreateContext(d, cfg, EGL_NO_CONTEXT, xa);
   status = (PFNGLGETGRAPHICSRESETSTATUSEXTPROC)eglGetProcAddress("glGetGraphicsResetStatusEXT");
   if (!s || !x || !eglMakeCurrent(d, s, s, x) || !status) {
      printf("no robust ES 3.0 context (%#x)\n", eglGetError());
      return 2;
   }
   printf("renderer: %s\n", (const char *)glGetString(GL_RENDERER));

   prog = glCreateProgram();
   glAttachShader(prog, shader(GL_VERTEX_SHADER, vs));
   glAttachShader(prog, shader(GL_FRAGMENT_SHADER, fs));
   glLinkProgram(prog);
   glUseProgram(prog);
   glGenTextures(1, &tex);
   glBindTexture(GL_TEXTURE_CUBE_MAP, tex);
   cube();
   glGenTextures(1, &rt);
   glBindTexture(GL_TEXTURE_2D, rt);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   glGenFramebuffers(1, &fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rt, 0);
   glGenVertexArrays(1, &vao);
   glBindVertexArray(vao);
   glGenBuffers(1, &vbo);
   glBindBuffer(GL_ARRAY_BUFFER, vbo);
   glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
   glEnableVertexAttribArray(0);
   glViewport(0, 0, W, H);

   /* no reset: every status query says none */
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   glFinish();
   glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (int i = 0; i < 100; i++) {
      rs = status();
      if (rs != GL_NO_ERROR) {
         printf("FAIL: query %d without a reset says %#x\n", i, rs);
         return 1;
      }
   }
   printf("no reset: 100 queries GL_NO_ERROR, error %#x\n", glGetError());
   if (!reset)
      return 0;

   /* a render past the job timeouts: its reset reported at once */
   for (int i = 0; i < draws; i++)
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   glFinish();
   glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
   rs = status();
   fail = rs != GL_GUILTY_CONTEXT_RESET_EXT && rs != GL_UNKNOWN_CONTEXT_RESET_EXT;
   printf("%s: %d draws, status after glFinish %#x (want %#x guilty)\n", fail ? "FAIL" : "pass",
          draws, rs, GL_GUILTY_CONTEXT_RESET_EXT);
   return fail;
}
