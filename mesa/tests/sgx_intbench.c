/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_intbench: the time of a full-target draw whose pixel program does one kind of integer work
 * B_READS times over, for an A/B of the sequences the compiler and driver make of it
 * (SGX_INT_TEXEL_FLOAT=1 converts an integer texel through the generic float path).
 *
 *   sgx_intbench KIND [DRAWS]
 *
 * KIND: u8, s8, u16, s16 or u10 (texels of RGBA8UI, RGBA8I, RG16UI, RG16I, RGB10_A2UI), imul (a varying's
 * integer times 255 and 1000 in turn). Prints "KIND ms_per_draw first-pixel"; the pixel is the same whatever
 * the path. Built and run as sgx_e3probe544.c says.
 */

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define B_SIDE        1024
#define B_TEX_SIDE    64
#define B_READS       "6"
#define B_DRAWS       30
#define B_CHANNELS    4
#define B_LOG_BYTES   1024
#define B_SRC_BYTES   1024
#define B_EXIT_VAL_USAGE 2

static const struct kind {
   const char *name, *sampler, *vec;
   GLenum internal, format, type;
   unsigned bytes;
} kinds[] = {
   {"u8", "usampler2D", "uvec4", GL_RGBA8UI, GL_RGBA_INTEGER, GL_UNSIGNED_BYTE, 4},
   {"s8", "isampler2D", "ivec4", GL_RGBA8I, GL_RGBA_INTEGER, GL_BYTE, 4},
   {"u16", "usampler2D", "uvec4", GL_RG16UI, GL_RG_INTEGER, GL_UNSIGNED_SHORT, 4},
   {"s16", "isampler2D", "ivec4", GL_RG16I, GL_RG_INTEGER, GL_SHORT, 4},
   {"u10", "usampler2D", "uvec4", GL_RGB10_A2UI, GL_RGBA_INTEGER, GL_UNSIGNED_INT_2_10_10_10_REV, 4},
   {"imul", NULL, NULL, 0, 0, 0, 0},
};

static GLuint
shader(GLenum stage, const char *src)
{
   GLuint s = glCreateShader(stage);
   GLint ok = 0;
   char log[B_LOG_BYTES];

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      glGetShaderInfoLog(s, sizeof(log), NULL, log);
      fprintf(stderr, "shader: %s\n", log);
      exit(B_EXIT_VAL_USAGE);
   }
   return s;
}

static double
now_ms(void)
{
   struct timespec t;

   clock_gettime(CLOCK_MONOTONIC, &t);
   return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

int
main(int argc, char **argv)
{
   const struct kind *k = NULL;
   const int draws = argc > 2 ? atoi(argv[2]) : B_DRAWS;
   static uint8_t texels[B_TEX_SIDE * B_TEX_SIDE * B_CHANNELS];
   uint8_t px[B_CHANNELS];
   char src[B_SRC_BYTES];

   for (unsigned i = 0; argc > 1 && i < sizeof(kinds) / sizeof(kinds[0]); i++)
      if (!strcmp(argv[1], kinds[i].name))
         k = &kinds[i];
   if (!k || draws < 1) {
      fprintf(stderr, "usage: sgx_intbench u8|s8|u16|s16|u10|imul [DRAWS]\n");
      return B_EXIT_VAL_USAGE;
   }

   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   const EGLint want[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                          EGL_RED_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
   const EGLint version[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
   EGLConfig cfg;
   EGLint n = 0;

   if (!eglInitialize(d, NULL, NULL) || !eglChooseConfig(d, want, &cfg, 1, &n) || !n)
      return B_EXIT_VAL_USAGE;
   EGLContext c = eglCreateContext(d, cfg, EGL_NO_CONTEXT, version);
   if (!eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, c))
      return B_EXIT_VAL_USAGE;

   if (k->sampler)
      snprintf(src, sizeof(src),
               "#version 300 es\nprecision highp float; precision highp int;\n"
               "uniform highp %s s; in vec2 v; out vec4 o;\n"
               "void main() { %s a = %s(0);\n"
               "  for (int i = 0; i < " B_READS "; i++) a += texture(s, v + float(i) * 0.171875);\n"
               "  o = vec4(a & %s(255)) / 255.0; }\n",
               k->sampler, k->vec, k->vec, k->vec);
   else
      snprintf(src, sizeof(src),
               "#version 300 es\nprecision highp float; precision highp int;\n"
               "in vec2 v; out vec4 o;\n"
               "void main() { ivec2 a = ivec2(v * 1024.0);\n"
               "  for (int i = 0; i < " B_READS "; i++) a = a * ivec2(255, 1000) + a.yx;\n"
               "  o = vec4(a & ivec2(255), 0, 255) / 255.0; }\n");

   GLuint prog = glCreateProgram(), tex, fbo, rb;

   glAttachShader(prog, shader(GL_VERTEX_SHADER,
                               "#version 300 es\n"
                               "out highp vec2 v;\n"
                               "void main() { vec2 p = vec2(gl_VertexID & 1, gl_VertexID >> 1);\n"
                               "  v = p; gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }\n"));
   glAttachShader(prog, shader(GL_FRAGMENT_SHADER, src));
   glLinkProgram(prog);
   glUseProgram(prog);
   glGenRenderbuffers(1, &rb);
   glBindRenderbuffer(GL_RENDERBUFFER, rb);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, B_SIDE, B_SIDE);
   glGenFramebuffers(1, &fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
   glViewport(0, 0, B_SIDE, B_SIDE);
   if (k->sampler) {
      for (unsigned i = 0; i < sizeof(texels); i++)
         texels[i] = i * 37 + (i >> 8);
      glGenTextures(1, &tex);
      glBindTexture(GL_TEXTURE_2D, tex);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      glTexImage2D(GL_TEXTURE_2D, 0, k->internal, B_TEX_SIDE, B_TEX_SIDE, 0, k->format, k->type, texels);
   }

   /* (the first draw compiles) */
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   glFinish();
   const double t0 = now_ms();

   for (int i = 0; i < draws; i++) {
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      glFinish();
   }
   const double ms = (now_ms() - t0) / draws;

   glReadPixels(B_SIDE / 3, B_SIDE / 5, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   printf("%s %.3f ms/draw pixel %u %u %u %u error %#x\n", k->name, ms, px[0], px[1], px[2], px[3], glGetError());
   return 0;
}
