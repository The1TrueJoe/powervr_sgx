/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_npotlevels: every level of a mipmapped 2D texture or 2D array read back a texel a pixel, as
 * dEQP-GLES3's texture.specification cases check an upload: a draw of the level's size, whose LOD
 * is the level's, NEAREST_MIPMAP_NEAREST. Texel (x, y) of level l of layer z holds the bytes
 * (x, y, l, z), so a wrong pixel names the texel it got.
 *
 *   sgx_npotlevels W H LAYERS [clamp|repeat]     (LAYERS 0: a 2D texture)
 *
 * Prints a WRONG line a wrong pixel (P_PRINTED_MAX a level) and RESULT n wrong, exit 0 when n is 0.
 * Built and run as sgx_e3probe544.c says.
 */

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define P_CHANNELS    4u
#define P_SIDE_MAX    256u /* the largest texture side and the target's side */
#define P_PRINTED_MAX 8u
#define P_LOG_BYTES   1024u
#define P_EXIT_VAL_WRONG 1
#define P_EXIT_VAL_USAGE 2

static uint8_t texels[P_SIDE_MAX * P_SIDE_MAX * P_CHANNELS], got[P_SIDE_MAX * P_SIDE_MAX * P_CHANNELS];

static GLuint
shader(GLenum kind, const char *src)
{
   GLuint s = glCreateShader(kind);
   GLint ok = 0;
   char log[P_LOG_BYTES];

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      glGetShaderInfoLog(s, sizeof(log), NULL, log);
      fprintf(stderr, "shader: %s\n", log);
      exit(P_EXIT_VAL_USAGE);
   }
   return s;
}

static unsigned
minify(unsigned n, unsigned l)
{
   return n >> l ? n >> l : 1;
}

int
main(int argc, char **argv)
{
   if (argc < 4) {
      fprintf(stderr, "usage: sgx_npotlevels W H LAYERS [clamp|repeat]\n");
      return P_EXIT_VAL_USAGE;
   }
   const unsigned w = atoi(argv[1]), h = atoi(argv[2]), layers = atoi(argv[3]);
   const GLenum wrap = argc > 4 && !strcmp(argv[4], "repeat") ? GL_REPEAT : GL_CLAMP_TO_EDGE;
   const GLenum target = layers ? GL_TEXTURE_2D_ARRAY : GL_TEXTURE_2D;
   unsigned levels = 1, wrong = 0;

   if (!w || !h || w > P_SIDE_MAX || h > P_SIDE_MAX)
      return P_EXIT_VAL_USAGE;
   while ((w | h) >> levels)
      levels++;

   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   const EGLint want[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                          EGL_RED_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
   const EGLint version[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
   EGLConfig cfg;
   EGLint n = 0;

   if (!eglInitialize(d, NULL, NULL) || !eglChooseConfig(d, want, &cfg, 1, &n) || !n)
      return P_EXIT_VAL_USAGE;
   EGLContext c = eglCreateContext(d, cfg, EGL_NO_CONTEXT, version);
   if (!eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, c))
      return P_EXIT_VAL_USAGE;

   GLuint prog = glCreateProgram(), tex, fbo, rb;

   glAttachShader(prog, shader(GL_VERTEX_SHADER,
                               "#version 300 es\n"
                               "uniform float z; out highp vec3 v;\n"
                               "void main() { vec2 p = vec2(gl_VertexID & 1, gl_VertexID >> 1);\n"
                               "  v = vec3(p, z); gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }\n"));
   glAttachShader(prog, shader(GL_FRAGMENT_SHADER,
                               layers ? "#version 300 es\nprecision highp float;\n"
                                        "uniform highp sampler2DArray s; in highp vec3 v; out vec4 o;\n"
                                        "void main() { o = texture(s, v); }\n"
                                      : "#version 300 es\nprecision highp float;\n"
                                        "uniform highp sampler2D s; in highp vec3 v; out vec4 o;\n"
                                        "void main() { o = texture(s, v.xy); }\n"));
   glLinkProgram(prog);
   glUseProgram(prog);
   glGenRenderbuffers(1, &rb);
   glBindRenderbuffer(GL_RENDERBUFFER, rb);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, P_SIDE_MAX, P_SIDE_MAX);
   glGenFramebuffers(1, &fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);

   glGenTextures(1, &tex);
   glBindTexture(target, tex);
   glTexParameteri(target, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
   glTexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glTexParameteri(target, GL_TEXTURE_WRAP_S, wrap);
   glTexParameteri(target, GL_TEXTURE_WRAP_T, wrap);
   if (layers)
      glTexStorage3D(target, levels, GL_RGBA8, w, h, layers);
   else
      glTexStorage2D(target, levels, GL_RGBA8, w, h);
   for (unsigned l = 0; l < levels; l++) {
      const unsigned lw = minify(w, l), lh = minify(h, l);

      for (unsigned z = 0; z < (layers ? layers : 1); z++) {
         for (unsigned i = 0; i < lw * lh; i++) {
            const uint8_t t[P_CHANNELS] = {i % lw, i / lw, l, z};

            memcpy(texels + P_CHANNELS * i, t, sizeof(t));
         }
         if (layers)
            glTexSubImage3D(target, l, 0, 0, z, lw, lh, 1, GL_RGBA, GL_UNSIGNED_BYTE, texels);
         else
            glTexSubImage2D(target, l, 0, 0, lw, lh, GL_RGBA, GL_UNSIGNED_BYTE, texels);
      }
   }
   for (unsigned z = 0; z < (layers ? layers : 1); z++) {
      glUniform1f(glGetUniformLocation(prog, "z"), z);
      for (unsigned l = 0; l < levels; l++) {
         const unsigned lw = minify(w, l), lh = minify(h, l);
         /* the level GL's LOD picks, and the texel at the pixel's center there: a level's one row can
          * be so much smaller than the first level's that the next one is nearer (57 x 13's 7 x 1) */
         const float lod = log2f(fmaxf((float)w / lw, (float)h / lh));
         const unsigned near = lod > 0.0f ? ceilf(lod + 0.5f) - 1.0f : 0, at = near < levels ? near : levels - 1;
         const unsigned aw = minify(w, at), ah = minify(h, at);
         unsigned bad = 0;

         glViewport(0, 0, lw, lh);
         glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
         glReadPixels(0, 0, lw, lh, GL_RGBA, GL_UNSIGNED_BYTE, got);
         for (unsigned i = 0; i < lw * lh; i++) {
            const uint8_t t[P_CHANNELS] = {(2 * (i % lw) + 1) * aw / (2 * lw),
                                           (2 * (i / lw) + 1) * ah / (2 * lh), at, z}, *g = got + P_CHANNELS * i;

            if (memcmp(g, t, sizeof(t)) && bad++ < P_PRINTED_MAX)
               printf("WRONG layer %u level %u (%u x %u) pixel %u,%u: texel %u,%u of level %u layer %u\n", z, l,
                      lw, lh, i % lw, i / lw, g[0], g[1], g[2], g[3]);
         }
         wrong += bad;
      }
   }
   printf("RESULT %u wrong of %ux%u, %u layers, %u levels, error %#x\n", wrong, w, h, layers, levels,
          glGetError());
   return wrong ? P_EXIT_VAL_WRONG : 0;
}
