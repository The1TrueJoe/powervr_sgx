/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_packblend: blending, color masks and two color buffers of the formats whose texel the pixel program
 * packs on the SGX544 (RGB10_A2, R11F_G11F_B10F, R16F, RG16F, RGBA16F). A target is cleared to one color and
 * a quad of another drawn over it with each pair of factors, then read back and compared with the blend
 * worked out here. RGBA16F is drawn a pass a word, and its red and green's DST_ALPHA is in the other word.
 *
 * Prints a line a failure and a total; exits 1 for any. Built and run as sgx_e3probe544.c says.
 */

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define P_SIDE     48u /* the target's: past one 32-pixel tile */
#define P_CHANNELS 4u
#define P_BUFFERS  2u
#define P_BITS10   10u /* a color channel of RGB10_A2 */
#define P_MAX10    1023u
#define P_MAX2     3.0f /* its alpha's */
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

static const float dst_color[P_CHANNELS] = {0.25f, 0.5f, 0.75f, 2.0f / 3.0f};
static const float src_color[P_CHANNELS] = {0.5f, 0.125f, 0.25f, 1.0f / 3.0f};
static const float const_color[P_CHANNELS] = {0.25f, 0.75f, 0.5f, 0.5f};

static const struct {
   const char *name;
   GLenum internal;
   unsigned channels;
   bool alpha, floats;
   float error; /* the most a channel may be off */
} formats[] = {
   {"RGB10_A2", GL_RGB10_A2, 4, true, false, 1.5f / P_MAX10},
   {"R11F_G11F_B10F", GL_R11F_G11F_B10F, 3, false, true, 1.0f / 32.0f},
   {"R16F", GL_R16F, 1, false, true, 1.0f / 512.0f},
   {"RG16F", GL_RG16F, 2, false, true, 1.0f / 512.0f},
   {"RGBA16F", GL_RGBA16F, 4, true, true, 1.0f / 512.0f},
};
/* (two bits of alpha) */
#define P_A2_ERROR (0.5f / P_MAX2 + 0.01f)

static const struct {
   const char *name;
   GLenum factor;
} factors[] = {
   {"ZERO", GL_ZERO},
   {"ONE", GL_ONE},
   {"SRC_COLOR", GL_SRC_COLOR},
   {"ONE_MINUS_SRC_COLOR", GL_ONE_MINUS_SRC_COLOR},
   {"DST_COLOR", GL_DST_COLOR},
   {"ONE_MINUS_DST_COLOR", GL_ONE_MINUS_DST_COLOR},
   {"SRC_ALPHA", GL_SRC_ALPHA},
   {"ONE_MINUS_SRC_ALPHA", GL_ONE_MINUS_SRC_ALPHA},
   {"DST_ALPHA", GL_DST_ALPHA},
   {"ONE_MINUS_DST_ALPHA", GL_ONE_MINUS_DST_ALPHA},
   {"CONSTANT_COLOR", GL_CONSTANT_COLOR},
   {"ONE_MINUS_CONSTANT_ALPHA", GL_ONE_MINUS_CONSTANT_ALPHA},
   {"SRC_ALPHA_SATURATE", GL_SRC_ALPHA_SATURATE},
};

static float
factor_of(GLenum f, unsigned c, const float *s, const float *d)
{
   const unsigned a = P_CHANNELS - 1;

   switch (f) {
   case GL_ZERO: return 0.0f;
   case GL_ONE: return 1.0f;
   case GL_SRC_COLOR: return s[c];
   case GL_ONE_MINUS_SRC_COLOR: return 1.0f - s[c];
   case GL_DST_COLOR: return d[c];
   case GL_ONE_MINUS_DST_COLOR: return 1.0f - d[c];
   case GL_SRC_ALPHA: return s[a];
   case GL_ONE_MINUS_SRC_ALPHA: return 1.0f - s[a];
   case GL_DST_ALPHA: return d[a];
   case GL_ONE_MINUS_DST_ALPHA: return 1.0f - d[a];
   case GL_CONSTANT_COLOR: return const_color[c];
   case GL_ONE_MINUS_CONSTANT_ALPHA: return 1.0f - const_color[a];
   case GL_SRC_ALPHA_SATURATE: return c == a ? 1.0f : fminf(s[a], 1.0f - d[a]);
   default: return NAN;
   }
}

static GLuint
shader(GLenum kind, const char *src)
{
   GLuint s = glCreateShader(kind);
   GLint ok = 0;
   char log[1024];

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      glGetShaderInfoLog(s, sizeof(log), NULL, log);
      fprintf(stderr, "shader: %s\n", log);
      exit(2);
   }
   return s;
}

/* the read framebuffer's pixels against want, in the channels the format has: 0 or 1 failure */
static unsigned
check(unsigned f, const float *want, const char *what)
{
   static float px[P_SIDE * P_SIDE * P_CHANNELS];
   static GLuint packed[P_SIDE * P_SIDE];

   if (formats[f].floats) {
      glReadPixels(0, 0, P_SIDE, P_SIDE, GL_RGBA, GL_FLOAT, px);
   } else {
      glReadPixels(0, 0, P_SIDE, P_SIDE, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV, packed);
      for (unsigned i = 0; i < P_SIDE * P_SIDE; i++)
         for (unsigned c = 0; c < P_CHANNELS; c++)
            px[i * P_CHANNELS + c] = c < 3 ? (packed[i] >> (P_BITS10 * c) & P_MAX10) / (float)P_MAX10
                                                   : (packed[i] >> (P_BITS10 * 3)) / P_MAX2;
   }
   for (unsigned i = 0; i < P_SIDE * P_SIDE; i++) {
      for (unsigned c = 0; c < formats[f].channels; c++) {
         const float w = formats[f].floats ? want[c] : fminf(fmaxf(want[c], 0.0f), 1.0f);
         const float e = c == 3 && !formats[f].floats ? P_A2_ERROR : formats[f].error;
         const float *g = &px[i * P_CHANNELS];

         if (!(fabsf(g[c] - w) <= e)) {
            printf("FAIL %s %s: pixel %u,%u channel %u is %f, not %f\n", formats[f].name, what, i % P_SIDE,
                   i / P_SIDE, c, g[c], w);
            return 1;
         }
      }
   }
   return 0;
}

int
main(void)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   const EGLint want[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                          EGL_RED_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
   const EGLint version[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
   EGLConfig cfg;
   EGLint n = 0;
   unsigned fails = 0, runs = 0;

   if (!eglInitialize(d, NULL, NULL) || !eglChooseConfig(d, want, &cfg, 1, &n) || !n)
      return 2;
   EGLContext c = eglCreateContext(d, cfg, EGL_NO_CONTEXT, version);
   if (!eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, c))
      return 2;

   GLuint prog = glCreateProgram(), fbo;

   glAttachShader(prog, shader(GL_VERTEX_SHADER,
                               "#version 300 es\n"
                               "void main() { vec2 p = vec2(gl_VertexID & 1, gl_VertexID >> 1) * 2.0 - 1.0;\n"
                               "  gl_Position = vec4(p, 0.0, 1.0); }\n"));
   glAttachShader(prog, shader(GL_FRAGMENT_SHADER,
                               "#version 300 es\nprecision highp float;\nuniform vec4 s;\n"
                               "layout(location = 0) out vec4 o; layout(location = 1) out vec4 o1;\n"
                               "void main() { o = s; o1 = s; }\n"));
   glLinkProgram(prog);
   glUseProgram(prog);
   glUniform4fv(glGetUniformLocation(prog, "s"), 1, src_color);
   glGenFramebuffers(1, &fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glViewport(0, 0, P_SIDE, P_SIDE);
   glBlendColor(const_color[0], const_color[1], const_color[2], const_color[3]);
   for (unsigned f = 0; f < ARRAY_SIZE(formats); f++) {
      /* the second of another word count, so the draw's passes differ from buffer to buffer */
      const unsigned f2 = (f + 1) % ARRAY_SIZE(formats);
      const unsigned fs[P_BUFFERS] = {f, f2};
      static const GLenum bufs[P_BUFFERS] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
      GLuint tex[P_BUFFERS];

      glGenTextures(P_BUFFERS, tex);
      for (unsigned b = 0; b < P_BUFFERS; b++) {
         glBindTexture(GL_TEXTURE_2D, tex[b]);
         glTexStorage2D(GL_TEXTURE_2D, 1, formats[fs[b]].internal, P_SIDE, P_SIDE);
         glFramebufferTexture2D(GL_FRAMEBUFFER, bufs[b], GL_TEXTURE_2D, b ? 0 : tex[b], 0);
      }
      glDrawBuffers(1, bufs);
      if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
         printf("FAIL %s: not a target\n", formats[f].name);
         fails++;
         continue;
      }
      float dst[P_CHANNELS];

      memcpy(dst, dst_color, sizeof(dst));
      if (!formats[f].alpha)
         dst[P_CHANNELS - 1] = 1.0f; /* what a format without alpha has there */
      for (unsigned sf = 0; sf < ARRAY_SIZE(factors); sf++) {
         for (unsigned df = 0; df < ARRAY_SIZE(factors); df++) {
            float w[P_CHANNELS];
            char what[96];

            for (unsigned k = 0; k < P_CHANNELS; k++)
               w[k] = src_color[k] * factor_of(factors[sf].factor, k, src_color, dst) +
                      dst[k] * factor_of(factors[df].factor, k, src_color, dst);
            snprintf(what, sizeof(what), "%s, %s", factors[sf].name, factors[df].name);
            glDisable(GL_BLEND);
            glClearBufferfv(GL_COLOR, 0, dst_color);
            glEnable(GL_BLEND);
            glBlendFunc(factors[sf].factor, factors[df].factor);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            fails += check(f, w, what);
            runs++;
         }
      }
      /* each color mask: a draw's, then a clear's */
      glDisable(GL_BLEND);
      for (unsigned clear = 0; clear < 2; clear++) {
         for (unsigned m = 0; m < 1u << P_CHANNELS; m++) {
            float w[P_CHANNELS];
            char what[96];

            for (unsigned k = 0; k < P_CHANNELS; k++)
               w[k] = m >> k & 1 ? src_color[k] : dst_color[k];
            snprintf(what, sizeof(what), "mask %#x, a %s", m, clear ? "clear" : "draw");
            glClearBufferfv(GL_COLOR, 0, dst_color);
            glColorMask(m & 1, m >> 1 & 1, m >> 2 & 1, m >> 3 & 1);
            if (clear)
               glClearBufferfv(GL_COLOR, 0, src_color);
            else
               glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            glColorMask(1, 1, 1, 1);
            fails += check(f, w, what);
            runs++;
         }
      }
      /* two buffers of different formats, blended */
      glFramebufferTexture2D(GL_FRAMEBUFFER, bufs[1], GL_TEXTURE_2D, tex[1], 0);
      glDrawBuffers(P_BUFFERS, bufs);
      for (unsigned b = 0; b < P_BUFFERS; b++)
         glClearBufferfv(GL_COLOR, b, dst_color);
      glEnable(GL_BLEND);
      glBlendFunc(GL_DST_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      for (unsigned b = 0; b < P_BUFFERS; b++) {
         float w[P_CHANNELS], bd[P_CHANNELS];

         memcpy(bd, dst_color, sizeof(bd));
         if (!formats[fs[b]].alpha)
            bd[P_CHANNELS - 1] = 1.0f;
         for (unsigned k = 0; k < P_CHANNELS; k++)
            w[k] = src_color[k] * bd[P_CHANNELS - 1] + bd[k] * (1.0f - src_color[P_CHANNELS - 1]);
         glReadBuffer(bufs[b]);
         fails += check(fs[b], w, b ? "second of two buffers" : "first of two buffers");
         runs++;
      }
      glReadBuffer(bufs[0]);
      glFramebufferTexture2D(GL_FRAMEBUFFER, bufs[1], GL_TEXTURE_2D, 0, 0);
      glDisable(GL_BLEND);
      glDeleteTextures(P_BUFFERS, tex);
   }
   printf("%u checks, %u failed, GL error %#x\n", runs, fails, glGetError());
   return fails != 0;
}
