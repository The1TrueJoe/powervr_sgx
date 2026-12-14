/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_fbonarrow: a full-target quad into small RGBA8 FBOs (#360: on the
 * SGX530 a 64x4 target timed out and its tiles past the first two weren't
 * drawn).  A highp varying carries the pixel's position into its color;
 * every pixel is read back and checked, and the wrong ones are counted per
 * 16x16 tile.  The readback's time is printed (a GPU reset shows as a long
 * one).  Exit 0 when every pixel is right.
 *
 *   sgx_fbonarrow [WxH[,WxH...]]   (default 64x4,4x64,32x4,64x16)
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>

static const char *vs_src = "attribute vec2 p;\n"
                            "varying highp vec2 v;\n"
                            "void main() { v = p * 0.5 + 0.5; gl_Position = vec4(p, 0.0, 1.0); }\n";
static const char *fs_src = "precision highp float;\n"
                            "varying highp vec2 v;\n"
                            "void main() { gl_FragColor = vec4(v.x, v.y, 0.25, 1.0); }\n";

static GLuint
program(void)
{
   const char *src[2] = {vs_src, fs_src};
   GLenum type[2] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER};
   GLuint p = glCreateProgram();
   GLint ok;

   for (int i = 0; i < 2; i++) {
      GLuint s = glCreateShader(type[i]);

      glShaderSource(s, 1, &src[i], NULL);
      glCompileShader(s);
      glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
      if (!ok) {
         char log[512];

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

static double
now_ms(void)
{
   struct timespec t;

   clock_gettime(CLOCK_MONOTONIC, &t);
   return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

/* one target: 0 when every pixel is right */
static int
run(int w, int h)
{
   static const GLfloat quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
   unsigned char *px = malloc((size_t)w * h * 4);
   int tx = (w + 15) / 16, ty = (h + 15) / 16, bad = 0;
   int *tbad = calloc((size_t)tx * ty, sizeof(int));
   GLuint tex, fbo;

   if (!px || !tbad)
      exit(2);
   glGenTextures(1, &tex);
   glBindTexture(GL_TEXTURE_2D, tex);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   glGenFramebuffers(1, &fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      printf("%dx%d: FBO incomplete\n", w, h);
      return 1;
   }
   glViewport(0, 0, w, h);
   glClearColor(1, 0, 1, 1);
   glClear(GL_COLOR_BUFFER_BIT);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
   glEnableVertexAttribArray(0);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

   double t0 = now_ms();
   glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
   double ms = now_ms() - t0;

   /* the pixel center's position, 0..1, in red and green (GL rows) */
   for (int y = 0; y < h; y++)
      for (int x = 0; x < w; x++) {
         const unsigned char *p = px + 4 * ((size_t)y * w + x);
         int r = (int)((x + 0.5f) / w * 255.0f + 0.5f), g = (int)((y + 0.5f) / h * 255.0f + 0.5f);

         if (abs(p[0] - r) > 2 || abs(p[1] - g) > 2 || abs(p[2] - 64) > 2 || p[3] != 255) {
            if (!bad)
               printf("  first wrong (%d,%d): %d %d %d %d, want %d %d 64 255\n", x, y, p[0], p[1],
                      p[2], p[3], r, g);
            bad++;
            tbad[(y / 16) * tx + x / 16]++;
         }
      }
   printf("%dx%d: %d wrong, readback %.1f ms, GL error %#x\n", w, h, bad, ms, glGetError());
   for (int j = 0; bad && j < ty; j++) {
      printf("  tiles row %d:", j);
      for (int i = 0; i < tx; i++)
         printf(" %d", tbad[j * tx + i]);
      printf("\n");
   }
   glBindFramebuffer(GL_FRAMEBUFFER, 0);
   glDeleteFramebuffers(1, &fbo);
   glDeleteTextures(1, &tex);
   free(px);
   free(tbad);
   return bad != 0;
}

int
main(int argc, char **argv)
{
   static const EGLint cattr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                                  EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                                  EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
   static const EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   static const EGLint pb_attr[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
   char list[256] = "64x4,4x64,32x4,64x16";
   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLConfig cfg;
   EGLint n = 0;
   EGLSurface surf;
   EGLContext ctx;
   int fails = 0;

   if (argc > 1)
      snprintf(list, sizeof(list), "%s", argv[1]);
   setvbuf(stdout, NULL, _IONBF, 0);
   if (!eglInitialize(dpy, NULL, NULL) || !eglChooseConfig(dpy, cattr, &cfg, 1, &n) || !n) {
      printf("no EGL config: %#x\n", eglGetError());
      return 2;
   }
   surf = eglCreatePbufferSurface(dpy, cfg, pb_attr);
   ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
   if (!surf || !ctx || !eglMakeCurrent(dpy, surf, surf, ctx)) {
      printf("no context: %#x\n", eglGetError());
      return 2;
   }
   printf("%s\n", (const char *)glGetString(GL_RENDERER));
   glUseProgram(program());
   for (char *tok = strtok(list, ","); tok; tok = strtok(NULL, ",")) {
      int w, h;

      if (sscanf(tok, "%dx%d", &w, &h) != 2 || w < 1 || h < 1) {
         printf("bad size %s\n", tok);
         return 2;
      }
      fails += run(w, h);
   }
   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglTerminate(dpy);
   return fails != 0;
}
