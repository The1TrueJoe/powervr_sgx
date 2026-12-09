/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_drawcpu: the CPU a draw costs when every draw changes state, as
 * glamor's do (#36): each draw a textured quad with its own program (of
 * two), texture (of eight), colour uniform, blend state and four vertices
 * streamed into a buffer, into one of sixteen small FBOs, switched every
 * K draws. Frames of N draws, each ending with a one-pixel read.
 *
 *   sgx_drawcpu [-s SECONDS] [-n DRAWS] [-k SWITCH] [-p]
 *
 *   -k 0 never switches FBO: the draws' own cost, without target switches
 *   -p   prints nothing but the result line (for perf record)
 *
 * Prints draws a second and the process's CPU and wall µs a draw.
 *
 * zig cc -target x86_64-linux-gnu.2.36 -O2 -I<mesa include> -o sgx_drawcpu
 * sgx_drawcpu.c -lEGL -lGLESv2
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>

#define NFBO 16
#define NTEX 8

static const char *vs =
   "attribute vec2 p; attribute vec2 t; varying vec2 v;\n"
   "void main() { v = t; gl_Position = vec4(p, 0.0, 1.0); }\n";
static const char *fs[2] = {
   "precision mediump float; uniform sampler2D s; uniform vec4 c; varying vec2 v;\n"
   "void main() { gl_FragColor = texture2D(s, v) * c; }\n",
   "precision mediump float; uniform sampler2D s; uniform vec4 c; varying vec2 v;\n"
   "void main() { vec4 x = texture2D(s, v); gl_FragColor = vec4(x.rgb * c.a, x.a); }\n",
};

static double
now(clockid_t id)
{
   struct timespec t;

   clock_gettime(id, &t);
   return t.tv_sec + t.tv_nsec * 1e-9;
}

static GLuint
program(const char *f)
{
   GLuint p = glCreateProgram(), s;

   s = glCreateShader(GL_VERTEX_SHADER);
   glShaderSource(s, 1, &vs, NULL);
   glCompileShader(s);
   glAttachShader(p, s);
   s = glCreateShader(GL_FRAGMENT_SHADER);
   glShaderSource(s, 1, &f, NULL);
   glCompileShader(s);
   glAttachShader(p, s);
   glBindAttribLocation(p, 0, "p");
   glBindAttribLocation(p, 1, "t");
   glLinkProgram(p);
   return p;
}

int
main(int argc, char **argv)
{
   double secs = 5;
   int n = 500, k = 3, quiet = 0, o;
   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint nc = 0;
   EGLConfig cfg;
   static const EGLint cattr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                                  EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                                  EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
   static const EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   static const EGLint pb_attr[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
   GLuint prog[2], tex[NTEX], fbo[NFBO], vbo;
   GLint loc_c[2], loc_s[2];
   unsigned char px[4], *texels;
   long draws = 0, frames = 0;
   double t0, c0, t1, c1;

   while ((o = getopt(argc, argv, "s:n:k:p")) != -1) {
      switch (o) {
      case 's': secs = atof(optarg); break;
      case 'n': n = atoi(optarg); break;
      case 'k': k = atoi(optarg); break;
      case 'p': quiet = 1; break;
      default:
         fprintf(stderr, "sgx_drawcpu [-s SECONDS] [-n DRAWS] [-k SWITCH] [-p]\n");
         return 2;
      }
   }
   if (!eglInitialize(dpy, NULL, NULL) || !eglChooseConfig(dpy, cattr, &cfg, 1, &nc) || !nc) {
      printf("no EGL config: %#x\n", eglGetError());
      return 2;
   }
   EGLSurface surf = eglCreatePbufferSurface(dpy, cfg, pb_attr);
   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);

   if (!surf || !ctx || !eglMakeCurrent(dpy, surf, surf, ctx)) {
      printf("no context: %#x\n", eglGetError());
      return 2;
   }
   if (!quiet)
      printf("%s: %d draws a frame, FBO switch every %d\n",
             (const char *)glGetString(GL_RENDERER), n, k);

   for (int i = 0; i < 2; i++) {
      prog[i] = program(fs[i]);
      loc_c[i] = glGetUniformLocation(prog[i], "c");
      loc_s[i] = glGetUniformLocation(prog[i], "s");
      glUseProgram(prog[i]);
      glUniform1i(loc_s[i], 0);
   }
   texels = malloc(64 * 64 * 4);
   glGenTextures(NTEX, tex);
   for (int i = 0; i < NTEX; i++) {
      memset(texels, 32 * i, 64 * 64 * 4);
      glBindTexture(GL_TEXTURE_2D, tex[i]);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   }
   free(texels);
   glGenFramebuffers(NFBO, fbo);
   for (int i = 0; i < NFBO; i++) {
      GLuint t;

      glGenTextures(1, &t);
      glBindTexture(GL_TEXTURE_2D, t);
      /* sizes a few apart, as pixmaps are: under the cache's 32 sets */
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 128 + 8 * i, 64 + 4 * i, 0, GL_RGBA,
                   GL_UNSIGNED_BYTE, NULL);
      glBindFramebuffer(GL_FRAMEBUFFER, fbo[i]);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t, 0);
      glClear(GL_COLOR_BUFFER_BIT);
   }
   glGenBuffers(1, &vbo);
   glBindBuffer(GL_ARRAY_BUFFER, vbo);
   glEnableVertexAttribArray(0);
   glEnableVertexAttribArray(1);
   glFinish();

   t0 = now(CLOCK_MONOTONIC);
   c0 = now(CLOCK_PROCESS_CPUTIME_ID);
   int f = 0;
   do {
      for (int d = 0; d < n; d++, draws++) {
         int p = d & 1;
         float x = (d % 13) / 13.0f * 1.6f - 0.9f, y = (d % 7) / 7.0f * 1.6f - 0.9f;
         GLfloat v[16] = {x, y, 0, 0, x + 0.2f, y, 1, 0, x, y + 0.2f, 0, 1,
                          x + 0.2f, y + 0.2f, 1, 1};

         if (k && d % k == 0) {
            f = (f + 1) % NFBO;
            glBindFramebuffer(GL_FRAMEBUFFER, fbo[f]);
            glViewport(0, 0, 128 + 8 * f, 64 + 4 * f);
         }
         glUseProgram(prog[p]);
         glBindTexture(GL_TEXTURE_2D, tex[d % NTEX]);
         glUniform4f(loc_c[p], 1.0f, 0.5f, (d % 5) / 5.0f, 1.0f);
         if (d % 3) {
            glEnable(GL_BLEND);
            glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
         } else {
            glDisable(GL_BLEND);
         }
         glBufferData(GL_ARRAY_BUFFER, sizeof(v), v, GL_STREAM_DRAW);
         glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, (void *)0);
         glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, (void *)8);
         glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      }
      glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
      frames++;
   } while (now(CLOCK_MONOTONIC) - t0 < secs);
   t1 = now(CLOCK_MONOTONIC);
   c1 = now(CLOCK_PROCESS_CPUTIME_ID);

   printf("sgx_drawcpu n %d k %d: %ld frames, %ld draws, %.0f draws/s; CPU %.1f us a draw, "
          "wall %.1f us a draw; GL error %#x\n",
          n, k, frames, draws, draws / (t1 - t0), (c1 - c0) * 1e6 / draws,
          (t1 - t0) * 1e6 / draws, glGetError());
   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglTerminate(dpy);
   return 0;
}
