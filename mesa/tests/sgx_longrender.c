/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * One long render pass (#375): n full-screen quads into a 512x512 RGBA8
 * texture, each sampling a mipmapped RGBA8 cube twice, then one glFinish.
 * The whole frame is one render, so its 3D time grows with n while the TA's
 * stays small. Prints the render's time, a hash of the frame and the reset
 * status, so a job timeout shows as a lost frame.
 *
 *   EGL_PLATFORM=surfaceless LD_LIBRARY_PATH=<lib> \
 *     ./sgx_longrender [draws [cube size [lod [renders]]]]
 *
 * draws defaults to 300, the cube to 57 (NPOT; 64 is the cheaper POT case),
 * lod 0 samples with texture() and 1 with textureLod() at 1.6 and 2.4.
 * renders (default 1) repeats the frame, each with its own glFinish.
 *
 * A render still drawing gets up to five job timeouts (2 s each by default),
 * so a frame over about 10 s resets the GPU. Keep a board's resets few:
 * 2000 draws on the 57 cube is one reset a frame. Its glFinish then reports
 * the reset (#406): reset 0x8253, the context lost, exit status 1.
 */

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define W 512
#define H 512

static const char *vs =
   "#version 300 es\n"
   "layout(location = 0) in vec2 a;\n"
   "out vec3 d;\n"
   "void main() {\n"
   "   d = vec3(a, 1.0 - 0.5 * a.x * a.y);\n"
   "   gl_Position = vec4(a, 0.0, 1.0);\n"
   "}\n";

static const char *fs_tex =
   "#version 300 es\n"
   "precision highp float;\n"
   "uniform samplerCube s;\n"
   "in vec3 d;\n"
   "out vec4 o;\n"
   "void main() { o = texture(s, d) + 0.5 * texture(s, d.zyx); }\n";

static const char *fs_lod =
   "#version 300 es\n"
   "precision highp float;\n"
   "uniform samplerCube s;\n"
   "in vec3 d;\n"
   "out vec4 o;\n"
   "void main() { o = textureLod(s, d, 1.6) + 0.5 * textureLod(s, d.zyx, 2.4); }\n";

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

/* Each face and level its own pattern, so a wrong level or face shows in the hash. */
static void
cube(int size)
{
   uint8_t *px = malloc((size_t)size * size * 4);

   for (int f = 0; f < 6; f++) {
      int lv = 0;

      for (int sz = size; sz >= 1; sz /= 2, lv++) {
         for (int y = 0; y < sz; y++)
            for (int x = 0; x < sz; x++) {
               uint8_t *p = px + ((size_t)y * sz + x) * 4;

               p[0] = (uint8_t)(x * 255 / (sz > 1 ? sz - 1 : 1));
               p[1] = (uint8_t)(y * 255 / (sz > 1 ? sz - 1 : 1));
               p[2] = (uint8_t)(f * 40 + lv * 20);
               p[3] = ((x ^ y) & 1) ? 255 : 128;
            }
         glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, lv, GL_RGBA8, sz, sz, 0,
                      GL_RGBA, GL_UNSIGNED_BYTE, px);
         if (sz == 1)
            break;
      }
   }
   free(px);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

static double
ms_since(const struct timespec *a)
{
   struct timespec b;

   clock_gettime(CLOCK_MONOTONIC, &b);
   return (b.tv_sec - a->tv_sec) * 1e3 + (b.tv_nsec - a->tv_nsec) / 1e6;
}

int
main(int argc, char **argv)
{
   int draws = argc > 1 ? atoi(argv[1]) : 300;
   int size = argc > 2 ? atoi(argv[2]) : 57;
   int lod = argc > 3 ? atoi(argv[3]) : 0;
   int renders = argc > 4 ? atoi(argv[4]) : 1;
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   PFNGLGETGRAPHICSRESETSTATUSEXTPROC reset_status;
   static uint8_t px[W * H * 4];
   EGLConfig cfg;
   EGLint n, major, minor;
   GLuint vao, vbo, prog, tex, rt, fbo;
   int lost = 0;

   if (draws < 1 || size < 1 || renders < 1) {
      printf("usage: %s [draws [cube size [lod [renders]]]]\n", argv[0]);
      return 2;
   }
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
   EGLint pa[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
   /* A robust context, if there is one, to read the reset status. */
   EGLint xr[] = {EGL_CONTEXT_MAJOR_VERSION, 3,
                  EGL_CONTEXT_MINOR_VERSION, 0,
                  EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY,
                  EGL_LOSE_CONTEXT_ON_RESET,
                  EGL_NONE};
   EGLint xa[] = {EGL_CONTEXT_MAJOR_VERSION, 3,
                  EGL_CONTEXT_MINOR_VERSION, 0, EGL_NONE};
   EGLSurface s = eglCreatePbufferSurface(d, cfg, pa);
   EGLContext x = eglCreateContext(d, cfg, EGL_NO_CONTEXT, xr);

   if (!x)
      x = eglCreateContext(d, cfg, EGL_NO_CONTEXT, xa);
   if (!s || !x || !eglMakeCurrent(d, s, s, x)) {
      printf("no context (%#x)\n", eglGetError());
      return 2;
   }
   reset_status = (PFNGLGETGRAPHICSRESETSTATUSEXTPROC)
      eglGetProcAddress("glGetGraphicsResetStatusEXT");
   printf("renderer: %s, %s\n", (const char *)glGetString(GL_RENDERER),
          (const char *)glGetString(GL_VERSION));
   printf("%d draws, %dx%d cube, %s, %d render%s\n", draws, size, size,
          lod ? "textureLod" : "texture", renders, renders > 1 ? "s" : "");

   prog = glCreateProgram();
   glAttachShader(prog, shader(GL_VERTEX_SHADER, vs));
   glAttachShader(prog, shader(GL_FRAGMENT_SHADER, lod ? fs_lod : fs_tex));
   glLinkProgram(prog);
   glUseProgram(prog);
   glUniform1i(glGetUniformLocation(prog, "s"), 0);

   glGenTextures(1, &tex);
   glBindTexture(GL_TEXTURE_CUBE_MAP, tex);
   cube(size);

   glGenTextures(1, &rt);
   glBindTexture(GL_TEXTURE_2D, rt);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glGenFramebuffers(1, &fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rt, 0);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      printf("FBO incomplete\n");
      return 2;
   }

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
   /* The texture uploads and the setup finish before the timed render. */
   glFinish();

   for (int r = 0; r < renders && !lost; r++) {
      struct timespec t0;
      uint32_t h = 2166136261u;
      GLenum err, rs;
      double ms;

      clock_gettime(CLOCK_MONOTONIC, &t0);
      glClearColor(0, 0, 0, 1);
      glClear(GL_COLOR_BUFFER_BIT);
      for (int i = 0; i < draws; i++)
         glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      glFinish();
      ms = ms_since(&t0);

      glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
      for (size_t i = 0; i < sizeof(px); i++)
         h = (h ^ px[i]) * 16777619u;
      err = glGetError();
      rs = reset_status ? reset_status() : GL_NO_ERROR;
      lost = rs != GL_NO_ERROR;
      printf("render %d: %.1f ms (%.2f ms a draw), hash %08x, error %#x, reset %#x%s\n",
             r, ms, ms / draws, h, err, rs, lost ? " (context lost)" : "");
   }
   return lost ? 1 : 0;
}
