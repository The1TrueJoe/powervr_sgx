/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_rtsets: more render-target sets than the kernel gives one file.
 * Three GLES2 contexts on one display (so one file), each rendering into
 * 30 FBOs of sizes no other FBO has: a clear, then a quad over the right
 * half, then two pixels read back.  The contexts' 90 sets pass the
 * kernel's 64 a file, so sets it refuses must give back older ones and no
 * render may go missing.  Rounds for about 5 s; run with SGX_DEBUG=stats
 * to see the sets made and given back.  Exit 0 when every pixel is right.
 *
 *   sgx_rtsets [CONTEXTS [FBOS]]   (default 3 30)
 *
 * zig cc -target x86_64-linux-gnu.2.36 -I<mesa include> -o sgx_rtsets
 * sgx_rtsets.c -lEGL -lGLESv2
 */

#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>

#define MAX_CTX 8
#define MAX_FBO 64

static const char *vs = "attribute vec2 p; void main() { gl_Position = vec4(p, 0.0, 1.0); }";
static const char *fs = "precision mediump float; uniform vec4 c; void main() { gl_FragColor = c; }";

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = glCreateShader(type);

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   return s;
}

static double
now(void)
{
   struct timespec t;

   clock_gettime(CLOCK_MONOTONIC, &t);
   return t.tv_sec + t.tv_nsec * 1e-9;
}

/* a colour no other (context, FBO, round, part) has, as bytes */
static void
colour(unsigned c, unsigned f, unsigned r, unsigned part, unsigned char k[4])
{
   k[0] = (unsigned char)(c * 32 + part * 16);
   k[1] = (unsigned char)(f * 4);
   k[2] = (unsigned char)(r * 8);
   k[3] = 255;
}

static int
right(const unsigned char *p, const unsigned char *k)
{
   return abs(p[0] - k[0]) <= 1 && abs(p[1] - k[1]) <= 1 && abs(p[2] - k[2]) <= 1 &&
          abs(p[3] - k[3]) <= 1;
}

int
main(int argc, char **argv)
{
   int nc = argc > 1 ? atoi(argv[1]) : 3, nf = argc > 2 ? atoi(argv[2]) : 30;
   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint n = 0;
   EGLConfig cfg;
   static const EGLint cattr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                                  EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                                  EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
   static const EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   static const EGLint pb_attr[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
   static const GLfloat quad[] = {0, -1, 1, -1, 0, 1, 1, 1};
   EGLSurface surf[MAX_CTX];
   EGLContext ctx[MAX_CTX];
   GLuint fbo[MAX_CTX][MAX_FBO], prog[MAX_CTX];
   GLint loc[MAX_CTX];
   unsigned rounds = 0, bad = 0, renders = 0;
   double t0;

   setvbuf(stdout, NULL, _IONBF, 0);
   if (nc < 1 || nc > MAX_CTX || nf < 1 || nf > MAX_FBO) {
      printf("1 to %d contexts, 1 to %d FBOs\n", MAX_CTX, MAX_FBO);
      return 2;
   }
   if (!eglInitialize(dpy, NULL, NULL) || !eglChooseConfig(dpy, cattr, &cfg, 1, &n) || !n) {
      printf("no EGL config: %#x\n", eglGetError());
      return 2;
   }
   for (int c = 0; c < nc; c++) {
      surf[c] = eglCreatePbufferSurface(dpy, cfg, pb_attr);
      ctx[c] = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
      if (!surf[c] || !ctx[c] || !eglMakeCurrent(dpy, surf[c], surf[c], ctx[c])) {
         printf("no context %d: %#x\n", c, eglGetError());
         return 2;
      }
      prog[c] = glCreateProgram();
      glAttachShader(prog[c], shader(GL_VERTEX_SHADER, vs));
      glAttachShader(prog[c], shader(GL_FRAGMENT_SHADER, fs));
      glBindAttribLocation(prog[c], 0, "p");
      glLinkProgram(prog[c]);
      glUseProgram(prog[c]);
      loc[c] = glGetUniformLocation(prog[c], "c");
      glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
      glEnableVertexAttribArray(0);
      for (int f = 0; f < nf; f++) {
         GLuint tex;

         glGenTextures(1, &tex);
         glBindTexture(GL_TEXTURE_2D, tex);
         /* a size no other FBO of any context has */
         glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 20 + 6 * f, 20 + 10 * c, 0, GL_RGBA,
                      GL_UNSIGNED_BYTE, NULL);
         glGenFramebuffers(1, &fbo[c][f]);
         glBindFramebuffer(GL_FRAMEBUFFER, fbo[c][f]);
         glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
         if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            printf("FBO %d/%d incomplete\n", c, f);
            return 2;
         }
      }
   }
   printf("%s: %d contexts x %d FBOs\n", (const char *)glGetString(GL_RENDERER), nc, nf);

   t0 = now();
   while (now() - t0 < 5.0) {
      for (int c = 0; c < nc; c++) {
         eglMakeCurrent(dpy, surf[c], surf[c], ctx[c]);
         for (int f = 0; f < nf; f++) {
            int w = 20 + 6 * f, h = 20 + 10 * c;
            unsigned char clear[4], fill[4], px[2][4];

            colour(c, f, rounds % 32, 0, clear);
            colour(c, f, rounds % 32, 1, fill);
            glBindFramebuffer(GL_FRAMEBUFFER, fbo[c][f]);
            glViewport(0, 0, w, h);
            glClearColor(clear[0] / 255.0f, clear[1] / 255.0f, clear[2] / 255.0f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            glUniform4f(loc[c], fill[0] / 255.0f, fill[1] / 255.0f, fill[2] / 255.0f, 1.0f);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            glReadPixels(1, h / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px[0]);
            glReadPixels(w - 2, h / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px[1]);
            renders++;
            if (!right(px[0], clear) || !right(px[1], fill)) {
               if (bad++ < 10)
                  printf("round %u context %d FBO %d (%dx%d): left %02x%02x%02x%02x, want "
                         "%02x%02x%02x%02x; right %02x%02x%02x%02x, want %02x%02x%02x%02x\n",
                         rounds, c, f, w, h, px[0][0], px[0][1], px[0][2], px[0][3],
                         clear[0], clear[1], clear[2], clear[3], px[1][0], px[1][1],
                         px[1][2], px[1][3], fill[0], fill[1], fill[2], fill[3]);
            }
         }
      }
      rounds++;
   }
   printf("%u rounds, %u renders, %u wrong, GL error %#x\n", rounds, renders, bad, glGetError());
   for (int c = 0; c < nc; c++) {
      eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
      eglDestroyContext(dpy, ctx[c]);
      eglDestroySurface(dpy, surf[c]);
   }
   eglTerminate(dpy);
   printf("%s\n", bad ? "FAIL" : "PASS");
   return bad ? 1 : 0;
}
