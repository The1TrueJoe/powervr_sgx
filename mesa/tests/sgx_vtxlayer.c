/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * Which layer a vertex shader's 2D array sample reads, its layer from a
 * vertex attribute (sgx_program.c lower_tex_array).  Two 4x4x8 RGBA8 arrays,
 * every layer one color, A's and B's distinct.  Points, one a pixel, each
 * with its own z: textureLod(t, vec3(.5, .5, z), 0) in the vertex shader,
 * the color passed flat.  Draw 1 samples A into the left half, draw 2 binds
 * B to the same unit and samples it into the right half (as dEQP-GLES3
 * texture.vertex.2d_array draws its four cells).  Each pixel is checked
 * against floor(z + 0.5) clamped, and a wrong one is named: the other
 * texture, another layer, or neither; "earlier" counts the ones whose layer
 * is that of one of the three vertices before.
 *
 *   sgx_vtxlayer [points-per-draw]
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>

#define W 128
#define H 64
#define L 8

static const char *vs =
   "#version 300 es\n"
   "in highp vec2 p;\n"
   "in highp float z;\n"
   "uniform highp sampler2DArray t;\n"
   "flat out mediump vec4 c;\n"
   "void main() { c = textureLod(t, vec3(0.5, 0.5, z), 0.0);\n"
   "  gl_Position = vec4(p, 0.0, 1.0); gl_PointSize = 1.0; }\n";
static const char *fs =
   "#version 300 es\n"
   "flat in mediump vec4 c;\n"
   "out mediump vec4 o;\n"
   "void main() { o = c; }\n";

static unsigned
color(int tex, int l)
{
   return tex ? 0xff000000u | (unsigned)(200 - 20 * l) << 16 | 40u << 8 | (unsigned)(10 + 30 * l)
              : 0xff000000u | (unsigned)(20 + 25 * l) << 16 | (unsigned)(250 - 25 * l) << 8 | 90u;
}

int
main(int argc, char **argv)
{
   int n = argc > 1 ? atoi(argv[1]) : 64 * 64;
   if (n > 64 * 64)
      n = 64 * 64;
   EGLDisplay dp = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   eglInitialize(dp, NULL, NULL);
   eglBindAPI(EGL_OPENGL_ES_API);
   /* (a surfaceless display has no window surface: EGL_SURFACE_TYPE 0, as
    * sgx_texarray's) */
   const EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE, 0,
                        EGL_NONE};
   EGLConfig cfg;
   EGLint nc = 0;
   eglChooseConfig(dp, ca, &cfg, 1, &nc);
   const EGLint xa[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE};
   EGLContext ctx = eglCreateContext(dp, cfg, EGL_NO_CONTEXT, xa);
   if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dp, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
      fprintf(stderr, "no ES 3.0 context (EGL error 0x%x, %d configs)\n", eglGetError(), nc);
      return 1;
   }

   GLuint fb, ct, tx[2];
   glGenFramebuffers(1, &fb);
   glBindFramebuffer(GL_FRAMEBUFFER, fb);
   glGenTextures(1, &ct);
   glBindTexture(GL_TEXTURE_2D, ct);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ct, 0);

   glGenTextures(2, tx);
   for (int k = 0; k < 2; k++) {
      unsigned px[4 * 4 * L];
      for (int i = 0; i < 4 * 4 * L; i++)
         px[i] = color(k, i / 16);
      glBindTexture(GL_TEXTURE_2D_ARRAY, tx[k]);
      glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8, 4, 4, L, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
      glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   }

   GLuint p = glCreateProgram();
   const char *src[2] = {vs, fs};
   for (int i = 0; i < 2; i++) {
      GLuint s = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
      glShaderSource(s, 1, &src[i], NULL);
      glCompileShader(s);
      glAttachShader(p, s);
   }
   glBindAttribLocation(p, 0, "p");
   glBindAttribLocation(p, 1, "z");
   glLinkProgram(p);
   GLint ok;
   glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      fprintf(stderr, "link failed\n");
      return 1;
   }
   glUseProgram(p);
   glUniform1i(glGetUniformLocation(p, "t"), 0);

   /* z: dEQP's min transform's layers (16.8 x / 127 - 2.4 over a 127 grid),
    * its mag one's (3.2 x / 127 + 6.4), then a sweep around every .5 */
   /* one allocation, positions then layers: where two allocations land depends on the driver's
    * own ones before, and two client arrays close together are copied as one span, so
    * driver-diff saw the same values laid out in another order (mesa/tests/driver-diff) */
   float *pos = malloc(n * 3 * sizeof(float)), *z = pos + 2 * n;
   for (int i = 0; i < n; i++) {
      if (i < 128)
         z[i] = 16.8f * (float)i / 127.0f - 2.4f;
      else if (i < 256)
         z[i] = 3.2f * (float)(i - 128) / 127.0f + 6.4f;
      else {
         int j = i - 256, k = j / 64, d = j % 64 - 32;
         z[i] = (float)(k % 10) - 0.5f + (float)d * 1e-6f;
         if (k >= 10)
            z[i] = -1.0f + 10.0f * (float)(j - 640) / (float)(n - 896);
      }
      pos[2 * i] = ((float)(i % 64) + 0.5f) / 64.0f * 2.0f - 1.0f;
      pos[2 * i + 1] = ((float)(i / 64) + 0.5f) / 64.0f * 2.0f - 1.0f;
   }
   glEnableVertexAttribArray(0);
   glEnableVertexAttribArray(1);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, pos);
   glVertexAttribPointer(1, 1, GL_FLOAT, GL_FALSE, 0, z);

   glClearColor(0, 0, 0, 0);
   glClear(GL_COLOR_BUFFER_BIT);
   for (int k = 0; k < 2; k++) {
      glBindTexture(GL_TEXTURE_2D_ARRAY, tx[k]);
      glViewport(64 * k, 0, 64, 64);
      glDrawArrays(GL_POINTS, 0, n);
   }
   unsigned *out = malloc(W * H * 4);
   glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, out);

   int bad[2] = {0}, other_tex = 0, other_layer = 0, none = 0, earlier = 0;
   for (int k = 0; k < 2; k++) {
      for (int i = 0; i < n; i++) {
         int x = 64 * k + i % 64, y = i / 64;
         int l = (int)floorf(z[i] + 0.5f);
         l = l < 0 ? 0 : l > L - 1 ? L - 1 : l;
         unsigned got = out[y * W + x], want = color(k, l);
         if (got == want)
            continue;
         bad[k]++;
         const char *what = "neither";
         int gl_ = -1;
         for (int m = 0; m < L; m++) {
            if (got == color(!k, m)) {
               what = "other texture";
               gl_ = m;
               other_tex++;
            }
            if (got == color(k, m)) {
               what = "other layer";
               gl_ = m;
               other_layer++;
            }
         }
         if (gl_ < 0)
            none++;
         for (int j = i - 1; j >= 0 && j >= i - 3; j--) {
            int e = (int)floorf(z[j] + 0.5f);
            if (gl_ >= 0 && gl_ == (e < 0 ? 0 : e > L - 1 ? L - 1 : e)) {
               earlier++;
               break;
            }
         }
         if (bad[k] <= 12)
            printf("draw %d point %d z %.9g: want layer %d %08x, got %08x (%s %d)\n", k, i,
                   z[i], l, want, got, what, gl_);
      }
   }
   printf("result: draw 0 %d wrong, draw 1 %d wrong of %d (other texture %d, other layer %d, "
          "neither %d; earlier %d)\n",
          bad[0], bad[1], n, other_tex, other_layer, none, earlier);
   return bad[0] || bad[1];
}
