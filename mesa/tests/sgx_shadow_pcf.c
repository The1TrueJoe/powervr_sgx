/*
 * Copyright © 2026 servidorjarvis1-svg
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_shadow_pcf: a depth texture sampled through a sampler2DShadow with a
 * LINEAR filter.  The TPU stores depth as F32 and does not filter it, so the
 * four compares and their bilinear mix are the shader's.  A row of pixels is
 * placed exactly on the boundary between a texel whose depth passes the
 * compare and one whose depth fails it: the value there must be the average
 * of the two compares (0.5), not either one.  NEAREST and a constant colour
 * are controls for the FBO, the readback and the sampler's compare itself.
 * The four taps are opt-in (shadowpcf, docs/GL3.md): without it a LINEAR
 * compare is the nearest texel's and the boundary rows fail.
 *
 *   SGX_DEBUG=hangabort,shadowpcf EGL_PLATFORM=surfaceless ./sgx_shadow_pcf
 *
 * zig cc -target x86-linux-gnu.2.36 -isystem <root>/usr/include -o sgx_shadow_pcf \
 *   sgx_shadow_pcf.c <root>/usr/lib/i386-linux-gnu/libEGL.so.1 \
 *   <root>/usr/lib/i386-linux-gnu/libGLESv2.so.2 -lm
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>

#define W 32
#define H 32

static int fails;

static GLuint
program(const char *fs)
{
   static const char *vs = "#version 300 es\n"
                           "in vec2 a;\n"
                           "void main() { gl_Position = vec4(a, 0.0, 1.0); }\n";
   const char *src[2] = {vs, fs};
   GLenum ty[2] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER};
   GLuint p = glCreateProgram();

   for (int i = 0; i < 2; i++) {
      GLuint s = glCreateShader(ty[i]);
      GLint ok = 0;

      glShaderSource(s, 1, &src[i], NULL);
      glCompileShader(s);
      glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
      if (!ok) {
         char l[1024] = "";
         glGetShaderInfoLog(s, sizeof l, NULL, l);
         printf("compile: %s\n", l);
         fails++;
      }
      glAttachShader(p, s);
   }
   glBindAttribLocation(p, 0, "a");
   glLinkProgram(p);
   GLint ok = 0;
   glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      char l[1024] = "";
      glGetProgramInfoLog(p, sizeof l, NULL, l);
      printf("link: %s\n", l);
      fails++;
   }
   return p;
}

static void
draw(GLuint p)
{
   const float v[] = {-1, -1, 1, -1, -1, 1, -1, 1, 1, -1, 1, 1};

   glUseProgram(p);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, v);
   glDrawArrays(GL_TRIANGLES, 0, 6);
}

static void
check(const char *name, unsigned char *px, int x, int lo, int hi)
{
   int r = px[4 * x];

   if (r < lo || r > hi)
      fails++;
   printf("%-34s x=%2d r=%3u want %3d..%3d: %s\n", name, x, r, lo, hi,
          (r >= lo && r <= hi) ? "OK" : "FAIL");
}

int
main(void)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint maj, min;
   GLuint fb, ct, depth, shadow_p, flat_p, mip_p, depth2, lod_p;
   GLuint mip2_p, depth4;
   uint16_t d16[32 * 64], d0[32 * 16], d1[16 * 8], e0[32 * 16], e1[16 * 8];
   unsigned char px[4 * W];

   if (!eglInitialize(d, &maj, &min)) {
      printf("eglInitialize failed\n");
      return 1;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   const EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                        EGL_SURFACE_TYPE, 0, EGL_NONE};
   EGLConfig cfg;
   EGLint n = 0;

   eglChooseConfig(d, ca, &cfg, 1, &n);
   const EGLint xa3[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE};
   EGLContext c = eglCreateContext(d, cfg, EGL_NO_CONTEXT, xa3);
   if (c == EGL_NO_CONTEXT ||
       !eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, c)) {
      printf("no ES 3.0 context 0x%x\n", eglGetError());
      return 1;
   }
   printf("%s\n", glGetString(GL_VERSION));

   glGenTextures(1, &ct);
   glBindTexture(GL_TEXTURE_2D, ct);
   glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, W, H);
   glGenFramebuffers(1, &fb);
   glBindFramebuffer(GL_FRAMEBUFFER, fb);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ct, 0);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      printf("FBO incomplete\n");
      return 1;
   }
   glViewport(0, 0, W, H);

   shadow_p = program("#version 300 es\n"
                      "precision highp float;\n"
                      "uniform highp sampler2DShadow s;\n"
                      "out vec4 o;\n"
                      "void main() {\n"
                      "  float u = (gl_FragCoord.x + 0.5) / 32.0;\n"
                      "  o = vec4(texture(s, vec3(u, 0.5, 0.5)), 0.0, 0.0, 1.0);\n"
                      "}\n");
   flat_p = program("#version 300 es\n"
                    "precision highp float;\n"
                    "out vec4 o;\n"
                    "void main() { o = vec4(0.5, 0.0, 0.0, 1.0); }\n");

   /* control: the FBO and readback carry a known half-grey */
   glClearColor(0, 0, 0, 1);
   glClear(GL_COLOR_BUFFER_BIT);
   draw(flat_p);
   glReadPixels(0, 16, W, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   check("control flat", px, 15, 120, 135);

   for (int y = 0; y < 64; y++)
      for (int x = 0; x < 32; x++)
         d16[y * 32 + x] = x < 16 ? 0x4000 : 0xc000; /* ~0.25 / ~0.75 */
   glGenTextures(1, &depth);
   glBindTexture(GL_TEXTURE_2D, depth);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT16, 32, 64, 0,
                GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT, d16);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
   glUseProgram(shadow_p);
   glUniform1i(glGetUniformLocation(shadow_p, "s"), 0);
   glActiveTexture(GL_TEXTURE0);
   glBindTexture(GL_TEXTURE_2D, depth);

   /* control: NEAREST is one compare, away from the boundary */
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glClear(GL_COLOR_BUFFER_BIT);
   draw(shadow_p);
   glReadPixels(0, 16, W, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   check("control NEAREST fail", px, 14, 0, 5);
   check("control NEAREST pass", px, 16, 250, 255);

   /* the four-tap average at the exact texel boundary */
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
   glClear(GL_COLOR_BUFFER_BIT);
   draw(shadow_p);
   glReadPixels(0, 16, W, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   printf("LINEAR row:");
   for (int i = 0; i < W; i++)
      printf(" %3u", px[4 * i]);
   printf("\n");
   check("LINEAR tap 15-16", px, 15, 115, 140);
   check("LINEAR left of boundary", px, 14, 0, 5);
   check("LINEAR right of boundary", px, 17, 250, 255);

   /* A mipmapped depth texture takes lower_lod_ctl, not lower_dep_lod:
    * its sample is a txl with the LOD worked out from the derivatives and
    * no ddx/ddy left on it.  With NEAREST_MIPMAP_NEAREST / LINEAR the
    * four taps are only for magnification (LOD <= 0), so the minified
    * sample must keep one compare.  The quad crosses eight texels of
    * level 1 and pixel 4 sits on the passing/failing boundary: one
    * compare gives 0 or 255, four taps give their average (~128). */
   mip_p = program("#version 300 es\n"
                   "precision highp float;\n"
                   "uniform highp sampler2DShadow s;\n"
                   "out vec4 o;\n"
                   "void main() {\n"
                   "  float u = (gl_FragCoord.x - 0.5) / 8.0;\n"
                   "  o = vec4(texture(s, vec3(u, 0.5, 0.5)), 0.0, 0.0, 1.0);\n"
                   "}\n");
   glUseProgram(mip_p);
   glUniform1i(glGetUniformLocation(mip_p, "s"), 0);
   for (int y = 0; y < 16; y++)
      for (int x = 0; x < 32; x++)
         d0[y * 32 + x] = x < 16 ? 0x4000 : 0xc000;
   for (int y = 0; y < 8; y++)
      for (int x = 0; x < 16; x++)
         d1[y * 16 + x] = x < 8 ? 0x4000 : 0xc000;
   glGenTextures(1, &depth2);
   glBindTexture(GL_TEXTURE_2D, depth2);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT16, 32, 16, 0,
                GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT, d0);
   glTexImage2D(GL_TEXTURE_2D, 1, GL_DEPTH_COMPONENT16, 16, 8, 0,
                GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT, d1);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 1);
   glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_LOD, 1.0f);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
   glClear(GL_COLOR_BUFFER_BIT);
   draw(mip_p);
   glReadPixels(0, 8, W, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   printf("NEAREST_MIPMAP_NEAREST row:");
   for (int i = 0; i < 12; i++)
      printf(" %3u", px[4 * i]);
   printf("\n");
   if (px[4 * 4] > 10 && px[4 * 4] < 245) {
      fails++;
      printf("%-34s x= 4 r=%3u want one compare: FAIL\n",
             "mipmap min, one compare", px[4 * 4]);
   } else {
      printf("%-34s x= 4 r=%3u want one compare: OK\n",
             "mipmap min, one compare", px[4 * 4]);
   }
   /* control: the same boundary with LINEAR is the four-tap average */
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
   glClear(GL_COLOR_BUFFER_BIT);
   draw(mip_p);
   glReadPixels(0, 8, W, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   check("mipmap LINEAR, four taps", px, 4, 115, 140);

   /* GL magnifies at LOD <= 0, not at LOD < 0.  A textureLod sample
    * carries an explicit LOD that lower_lod_ctl clamps to MIN_LOD (0
    * here), so LOD 0 exactly must take the LINEAR magnifier's four taps.
    * The quad straddles two texels of level 0: one compare gives 0 or
    * 255, four taps give their average (~128).  With a strict "<" gate
    * this fails; LOD 1 is the control, where both gates keep one compare. */
   lod_p = program("#version 300 es\n"
                   "precision highp float;\n"
                   "uniform highp sampler2DShadow s;\n"
                   "uniform float lod;\n"
                   "uniform float scale;\n"
                   "out vec4 o;\n"
                   "void main() {\n"
                   "  float u = (gl_FragCoord.x + 0.5) / scale;\n"
                   "  o = vec4(textureLod(s, vec3(u, 0.5, 0.5), lod), 0.0, 0.0, 1.0);\n"
                   "}\n");
   glUseProgram(lod_p);
   glUniform1i(glGetUniformLocation(lod_p, "s"), 0);
   glActiveTexture(GL_TEXTURE0);
   glBindTexture(GL_TEXTURE_2D, depth2);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
   glUniform1f(glGetUniformLocation(lod_p, "scale"), 32.0f);
   glUniform1f(glGetUniformLocation(lod_p, "lod"), 0.0f);
   glClear(GL_COLOR_BUFFER_BIT);
   draw(lod_p);
   glReadPixels(0, 8, W, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   printf("textureLod 0 row:");
   for (int i = 12; i < 18; i++)
      printf(" %3u", px[4 * i]);
   printf("\n");
   check("LOD 0 magnifier, four taps", px, 15, 115, 140);

   /* control: the same boundary one level down is minification, so the
    * four taps must not be taken at LOD 1 with either gate. */
   glUniform1f(glGetUniformLocation(lod_p, "scale"), 16.0f);
   glUniform1f(glGetUniformLocation(lod_p, "lod"), 1.0f);
   glClear(GL_COLOR_BUFFER_BIT);
   draw(lod_p);
   glReadPixels(0, 8, W, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   printf("textureLod 1 row:");
   for (int i = 4; i < 10; i++)
      printf(" %3u", px[4 * i]);
   printf("\n");
   if (px[4 * 7] > 10 && px[4 * 7] < 245) {
      fails++;
      printf("%-34s x= 7 r=%3u want one compare: FAIL\n",
             "LOD 1 minifier, one compare", px[4 * 7]);
   } else {
      printf("%-34s x= 7 r=%3u want one compare: OK\n",
             "LOD 1 minifier, one compare", px[4 * 7]);
   }

   /* A mip filter samples two levels or picks one of them, and the TPU can
    * do neither for a shadow depth chain.  Level 0 fails the compare at the
    * coordinate below (0.25 <= 0.5 is false) and level 1 passes it (0.75),
    * so LINEAR between the levels gives 0.5 and NEAREST at LOD 0.6 gives 1.
    * The coordinate is the exact centre of texel 8 of level 0. */
   mip2_p = program("#version 300 es\n"
                    "precision highp float;\n"
                    "uniform highp sampler2DShadow s;\n"
                    "uniform float lod;\n"
                    "out vec4 o;\n"
                    "void main() {\n"
                    "  o = vec4(textureLod(s, vec3(8.5 / 32.0, 0.5, 0.5), lod), 0.0, 0.0, 1.0);\n"
                    "}\n");
   for (int y = 0; y < 16; y++)
      for (int x = 0; x < 32; x++)
         e0[y * 32 + x] = x < 16 ? 0x4000 : 0xc000;
   for (int y = 0; y < 8; y++)
      for (int x = 0; x < 16; x++)
         e1[y * 16 + x] = x < 8 ? 0xc000 : 0x4000;
   glGenTextures(1, &depth4);
   glBindTexture(GL_TEXTURE_2D, depth4);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT16, 32, 16, 0,
                GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT, e0);
   glTexImage2D(GL_TEXTURE_2D, 1, GL_DEPTH_COMPONENT16, 16, 8, 0,
                GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT, e1);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 1);
   glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_LOD, 1.0f);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
   glUseProgram(mip2_p);
   glUniform1i(glGetUniformLocation(mip2_p, "s"), 0);
   glActiveTexture(GL_TEXTURE0);
   glBindTexture(GL_TEXTURE_2D, depth4);

   /* control: the same coordinate at LOD 0 with no mip filter reads level 0
    * and fails the compare, so a constant 0 here is not a readback failure. */
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
   glUniform1f(glGetUniformLocation(mip2_p, "lod"), 0.0f);
   glClear(GL_COLOR_BUFFER_BIT);
   draw(mip2_p);
   glReadPixels(0, 8, W, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   check("mip control, level 0 fails", px, 8, 0, 5);

   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
   glUniform1f(glGetUniformLocation(mip2_p, "lod"), 0.6f);
   glClear(GL_COLOR_BUFFER_BIT);
   draw(mip2_p);
   glReadPixels(0, 8, W, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   printf("NEAREST_MIPMAP_NEAREST row:");
   for (int i = 6; i < 11; i++)
      printf(" %3u", px[4 * i]);
   printf("\n");
   check("mip NEAREST, level 1", px, 8, 250, 255);

   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_LINEAR);
   glUniform1f(glGetUniformLocation(mip2_p, "lod"), 0.5f);
   glClear(GL_COLOR_BUFFER_BIT);
   draw(mip2_p);
   glReadPixels(0, 8, W, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   printf("NEAREST_MIPMAP_LINEAR row:");
   for (int i = 6; i < 11; i++)
      printf(" %3u", px[4 * i]);
   printf("\n");
   check("mip LINEAR, two levels", px, 8, 115, 140);

   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
   glClear(GL_COLOR_BUFFER_BIT);
   draw(mip2_p);
   glReadPixels(0, 8, W, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   printf("LINEAR_MIPMAP_LINEAR row:");
   for (int i = 6; i < 11; i++)
      printf(" %3u", px[4 * i]);
   printf("\n");
   check("mip LINEAR+LINEAR, two levels", px, 8, 115, 140);

   GLenum e = glGetError();
   printf("GL error 0x%x\n", e);
   printf("result: %d failed\n", fails + (e != GL_NO_ERROR));
   return fails || e != GL_NO_ERROR;
}
