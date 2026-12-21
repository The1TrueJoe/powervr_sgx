/*
 * Copyright © 2026 servidorjarvis1-svg
 * SPDX-License-Identifier: MIT
 */

/*
 * SRC_ALPHA_SATURATE as the destination blend factor.
 *
 * GL defines the factor as min(A_s, 1 - A_d) on the RGB channels and 1 on
 * alpha (Table 4.1; dEQP-GLES3 fragment_ops.blend assumes the same on both
 * the src and dst sides).  The sop2 epilogue already computes that; the
 * constant-colour epilogue (sopwm) builds the destination product as
 * `sopwm r1, Y, o0 [c1=zero c2=Fd]`, and with the factor reading the tile
 * Y was o0, so src1 and src2 were both the tile: min(A_d, 1 - A_d).  The
 * reverse_subtract equations with the factor on either side also land in
 * the sopwm form (the swapped sop2 cannot express asat).
 *
 * Each case draws a full-target quad (the destination), then blends a
 * second quad with a constant colour and every factor combination; the
 * pixel is checked against the formula above.  The first four cases are
 * the failure; the rest are controls of the same epilogue.
 *
 *   EGL_PLATFORM=surfaceless SGX_DEBUG=hangabort sgx_blend_sat
 *
 * zig cc -target x86-linux-gnu.2.36 -O2 -rdynamic \
 *   -isystem <root>/usr/include -o sgx_blend_sat \
 *   mesa/tests/sgx_blend_sat.c <root>/usr/lib/i386-linux-gnu/libEGL.so.1 \
 *   <root>/usr/lib/i386-linux-gnu/libGLESv2.so.2 -lm -ldl
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>

#define W 16
#define H 16

static const float src_c[4] = {0.25f, 0.5f, 1.0f, 0.9f};
static const float dst_c[4] = {1.0f, 0.5f, 0.25f, 0.4f};
static const float bcol[4] = {0.2f, 0.4f, 0.6f, 0.8f};

static GLuint
make_prog(void)
{
   static const char *vs = "#version 300 es\n"
                           "in vec2 a;\n"
                           "void main() { gl_Position = vec4(a, 0.0, 1.0); }\n";
   static const char *fs = "#version 300 es\n"
                           "precision highp float;\n"
                           "uniform vec4 c;\n"
                           "out vec4 o;\n"
                           "void main() { o = c; }\n";
   const char *src[2] = {vs, fs};
   GLenum type[2] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER};
   GLuint p = glCreateProgram();

   for (int i = 0; i < 2; i++) {
      GLuint s = glCreateShader(type[i]);
      GLint ok;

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
   glBindAttribLocation(p, 0, "a");
   glLinkProgram(p);
   return p;
}

/* a factor's value for output channel c: color factors read that channel
 * (alpha for c == 3), alpha factors always read alpha */
static float
fac(GLenum f, int c, const float *s, const float *d)
{
   int al = c == 3;
   float sc = al ? s[3] : s[c], dc = al ? d[3] : d[c], bc = al ? bcol[3] : bcol[c];

   switch (f) {
   case GL_ZERO: return 0;
   case GL_ONE: return 1;
   case GL_SRC_COLOR: return sc;
   case GL_ONE_MINUS_SRC_COLOR: return 1 - sc;
   case GL_DST_COLOR: return dc;
   case GL_ONE_MINUS_DST_COLOR: return 1 - dc;
   case GL_SRC_ALPHA: return s[3];
   case GL_ONE_MINUS_SRC_ALPHA: return 1 - s[3];
   case GL_DST_ALPHA: return d[3];
   case GL_ONE_MINUS_DST_ALPHA: return 1 - d[3];
   case GL_CONSTANT_COLOR: return bc;
   case GL_ONE_MINUS_CONSTANT_COLOR: return 1 - bc;
   case GL_CONSTANT_ALPHA: return bcol[3];
   case GL_ONE_MINUS_CONSTANT_ALPHA: return 1 - bcol[3];
   case GL_SRC_ALPHA_SATURATE: return al ? 1.0f : fminf(s[3], 1 - d[3]);
   default: exit(2);
   }
}

static unsigned char
u8(float v)
{
   v = v < 0 ? 0 : v > 1 ? 1 : v;
   return (unsigned char)(v * 255.0f + 0.5f);
}

struct cas {
   const char *name;
   GLenum eq, s, d;
};

static const struct cas cases[] = {
   /* constant-colour epilogue, asat destination: the bug */
   {"add const_color -> asat", GL_FUNC_ADD, GL_CONSTANT_COLOR, GL_SRC_ALPHA_SATURATE},
   {"add const_alpha -> asat", GL_FUNC_ADD, GL_CONSTANT_ALPHA, GL_SRC_ALPHA_SATURATE},
   {"add 1-const_color -> asat", GL_FUNC_ADD, GL_ONE_MINUS_CONSTANT_COLOR, GL_SRC_ALPHA_SATURATE},
   {"subtract const_alpha -> asat", GL_FUNC_SUBTRACT, GL_CONSTANT_ALPHA, GL_SRC_ALPHA_SATURATE},
   /* swapped sop2 cannot carry asat: reverse_subtract goes through sopwm */
   {"reverse_subtract zero -> asat", GL_FUNC_REVERSE_SUBTRACT, GL_ZERO, GL_SRC_ALPHA_SATURATE},
   {"reverse_subtract const_alpha -> asat", GL_FUNC_REVERSE_SUBTRACT, GL_CONSTANT_ALPHA, GL_SRC_ALPHA_SATURATE},
   /* controls: sop2 path, sopwm without asat, sopwm with asat on the src side */
   {"add src_alpha -> 1-src_alpha", GL_FUNC_ADD, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA},
   {"add const_color -> one", GL_FUNC_ADD, GL_CONSTANT_COLOR, GL_ONE},
   {"reverse_subtract zero -> one", GL_FUNC_REVERSE_SUBTRACT, GL_ZERO, GL_ONE},
   {"add asat -> zero", GL_FUNC_ADD, GL_SRC_ALPHA_SATURATE, GL_ZERO},
   {"add asat -> const_color", GL_FUNC_ADD, GL_SRC_ALPHA_SATURATE, GL_CONSTANT_COLOR},
   {"reverse_subtract asat -> const_color", GL_FUNC_REVERSE_SUBTRACT, GL_SRC_ALPHA_SATURATE, GL_CONSTANT_COLOR},
};

int
main(void)
{
   static const EGLint cattr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                                  EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                                  EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                                  EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
   static const EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
   static const EGLint pb_attr[] = {EGL_WIDTH, W, EGL_HEIGHT, H, EGL_NONE};
   static const GLfloat quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLConfig cfg;
   EGLint n = 0;
   EGLSurface surf;
   EGLContext ctx;
   GLuint fbo, tex, prog;
   GLint cloc;
   int fails = 0;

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
   printf("%s %s\n", (const char *)glGetString(GL_RENDERER),
          (const char *)glGetString(GL_VERSION));
   glGenTextures(1, &tex);
   glBindTexture(GL_TEXTURE_2D, tex);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   glGenFramebuffers(1, &fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      printf("FBO incomplete\n");
      return 2;
   }
   prog = make_prog();
   glUseProgram(prog);
   cloc = glGetUniformLocation(prog, "c");
   glViewport(0, 0, W, H);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
   glEnableVertexAttribArray(0);
   glBlendColor(bcol[0], bcol[1], bcol[2], bcol[3]);

   for (unsigned k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
      const struct cas *t = &cases[k];
      unsigned char px[4];
      float s[4], d[4], want[4];
      int bad = 0;

      /* the destination: unblended, quantized to RGBA8 */
      glDisable(GL_BLEND);
      glClearColor(0, 0, 0, 0);
      glClear(GL_COLOR_BUFFER_BIT);
      glUniform4fv(cloc, 1, dst_c);
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      for (int c = 0; c < 4; c++)
         d[c] = u8(dst_c[c]) / 255.0f;

      glEnable(GL_BLEND);
      glBlendEquation(t->eq);
      glBlendFunc(t->s, t->d);
      glUniform4fv(cloc, 1, src_c);
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      glReadPixels(W / 2, H / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);

      /* dEQP's reference: both factors are computed from the shader's
       * colour (float) and the tile (RGBA8), the same formula on either
       * side for SRC_ALPHA_SATURATE */
      for (int c = 0; c < 4; c++)
         s[c] = src_c[c];
      for (int c = 0; c < 4; c++) {
         float fs = fac(t->s, c, s, d), fd = fac(t->d, c, s, d), v;

         if (t->eq == GL_FUNC_ADD)
            v = s[c] * fs + d[c] * fd;
         else if (t->eq == GL_FUNC_SUBTRACT)
            v = s[c] * fs - d[c] * fd;
         else
            v = d[c] * fd - s[c] * fs;
         want[c] = v < 0 ? 0 : v > 1 ? 1 : v;
      }
      for (int c = 0; c < 4; c++) {
         int w = (int)(want[c] * 255.0f + 0.5f);
         if (abs((int)px[c] - w) > 2)
            bad++;
      }
      if (bad) {
         printf("FAIL %-38s got %3u %3u %3u %3u want %3d %3d %3d %3d\n",
                t->name, px[0], px[1], px[2], px[3],
                (int)(want[0] * 255 + 0.5f), (int)(want[1] * 255 + 0.5f),
                (int)(want[2] * 255 + 0.5f), (int)(want[3] * 255 + 0.5f));
         fails++;
      } else {
         printf("pass %-38s %3u %3u %3u %3u\n", t->name, px[0], px[1], px[2], px[3]);
      }
   }
   glDisable(GL_BLEND);
   printf("%d/%d cases failed\n", fails, (int)(sizeof(cases) / sizeof(cases[0])));
   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglTerminate(dpy);
   return fails != 0;
}
