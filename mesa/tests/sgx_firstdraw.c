/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * The first render after a power-up (sgx_context.c warm_up).  One quad over
 * a 128x128 FBO writes its texture coordinate, vec4(v, 0.5, 1), drawn and
 * read back twice.  Each pixel is checked against ((x + .5) / 128,
 * (y + .5) / 128) to a step and a half, and the wrong ones are counted with
 * their box.  Run it as the boot's first GPU program: without the warm-up
 * the first draw's first tiles come out with other planes there, and the
 * second draw is right.
 *
 *   sgx_firstdraw
 */
#include <stdio.h>
#include <stdlib.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>

#define W 128
#define H 128

static const char *vs =
   "attribute vec2 p; varying mediump vec2 v;\n"
   "void main() { v = p * 0.5 + 0.5; gl_Position = vec4(p, 0.0, 1.0); }\n";
static const char *fs =
   "precision mediump float; varying vec2 v;\n"
   "void main() { gl_FragColor = vec4(v, 0.5, 1.0); }\n";

static int
check(const char *name, const unsigned char *px)
{
   int bad = 0, x0 = W, y0 = H, x1 = -1, y1 = -1;

   for (int y = 0; y < H; y++) {
      for (int x = 0; x < W; x++) {
         const unsigned char *p = px + 4 * (y * W + x);
         float u = (x + 0.5f) / W * 255.0f, v = (y + 0.5f) / H * 255.0f;

         if (abs(p[0] - (int)(u + 0.5f)) > 1 || abs(p[1] - (int)(v + 0.5f)) > 1 ||
             abs(p[2] - 128) > 1 || p[3] != 255) {
            bad++;
            x0 = x < x0 ? x : x0;
            y0 = y < y0 ? y : y0;
            x1 = x > x1 ? x : x1;
            y1 = y > y1 ? y : y1;
         }
      }
   }
   if (bad)
      printf("%s: %d wrong pixels, x %d-%d y %d-%d\n", name, bad, x0, x1, y0, y1);
   else
      printf("%s: right\n", name);
   return bad;
}

int
main(void)
{
   EGLDisplay dp = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint maj, min, nc = 0;
   EGLConfig cfg;

   if (!eglInitialize(dp, &maj, &min))
      return 2;
   eglBindAPI(EGL_OPENGL_ES_API);
   const EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE, 0, EGL_NONE};
   const EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   if (!eglChooseConfig(dp, ca, &cfg, 1, &nc) || !nc) {
      fprintf(stderr, "no ES 2.0 config (EGL error 0x%x)\n", eglGetError());
      return 2;
   }
   EGLContext ctx = eglCreateContext(dp, cfg, EGL_NO_CONTEXT, xa);
   if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dp, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
      fprintf(stderr, "no ES 2.0 context (EGL error 0x%x)\n", eglGetError());
      return 2;
   }

   GLuint fb, ct, vb, p = glCreateProgram();
   glGenFramebuffers(1, &fb);
   glBindFramebuffer(GL_FRAMEBUFFER, fb);
   glGenTextures(1, &ct);
   glBindTexture(GL_TEXTURE_2D, ct);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ct, 0);
   glViewport(0, 0, W, H);

   const char *src[2] = {vs, fs};
   for (int i = 0; i < 2; i++) {
      GLuint sh = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
      glShaderSource(sh, 1, &src[i], NULL);
      glCompileShader(sh);
      glAttachShader(p, sh);
   }
   glBindAttribLocation(p, 0, "p");
   glLinkProgram(p);
   GLint ok;
   glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      fprintf(stderr, "link failed\n");
      return 2;
   }
   glUseProgram(p);

   static const float q[] = {-1, -1, 1, -1, -1, 1, 1, 1};
   glGenBuffers(1, &vb);
   glBindBuffer(GL_ARRAY_BUFFER, vb);
   glBufferData(GL_ARRAY_BUFFER, sizeof(q), q, GL_STATIC_DRAW);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
   glEnableVertexAttribArray(0);

   unsigned char *px = malloc(W * H * 4);
   int bad = 0;
   for (int i = 0; i < 2; i++) {
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
      bad += check(i ? "second draw" : "first draw", px);
   }
   free(px);
   return bad ? 1 : 0;
}
