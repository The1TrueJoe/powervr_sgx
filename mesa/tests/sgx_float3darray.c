/*
 * Copyright © 2026 servidorjarvis1-svg
 * SPDX-License-Identifier: MIT
 */

/*
 * F32-word ("float plane") textures filtered in the shader on a volume and
 * on a 2D array (mesa/src/gallium/drivers/sgx/sgx_program.c
 * lower_plane_filter / lower_srgb_filter):
 *
 *  - a RGBA16F 3D volume sampled with LINEAR (one level and the two-level
 *    mip blend) must mix its eight texels, as the RGBA8 control does;
 *  - a RGBA16F 2D array's LOD comes from s and t alone: a layer coordinate
 *    that changes across the quad must not pick a higher mip level (the
 *    RGBA8 control reads level 0);
 *  - a RGBA16F 2D array in GLES 3.0 magnifies only at LOD 0 and below:
 *    at LOD 0.25 a LINEAR-magnifier / NEAREST_MIPMAP_NEAREST sampler reads
 *    the nearest texel of level 0 (the RGBA8 control does);
 *  - a dependent 3D volume sample with a literal textureLod(s, c, 0.0)
 *    reads level 0 (its RGBA8 control with the LOD from a uniform passes;
 *    the SGX545 used to read level 1 from a hardware-constant LOD slot).
 *
 * Every test has its RGBA8 control in the same run; a failing control
 * invalidates the run (exit 2).
 *
 * zig cc -target x86-linux-gnu.2.36 -isystem <root>/usr/include \
 *   -o sgx_float3darray sgx_float3darray.c \
 *   <root>/usr/lib/i386-linux-gnu/libEGL.so.1 \
 *   <root>/usr/lib/i386-linux-gnu/libGLESv2.so.2 -lm
 */
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 64
#define H 64
#define TOL 5

static int fails, checks, ctrl_fails, ctrl_checks;

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = glCreateShader(type);
   GLint ok = 0;
   char log[1024];

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      glGetShaderInfoLog(s, sizeof log, NULL, log);
      printf("compile: %s\n", log);
   }
   return ok ? s : 0;
}

static GLuint
program(const char *fs)
{
   static const char *vs =
      "#version 300 es\n"
      "layout(location=0) in vec2 pos;\n"
      "uniform vec2 origin, span;\n"
      "uniform float layer0, layerSpan;\n"
      "out vec2 uv;\n"
      "out float vlay;\n"
      "void main() {\n"
      "   vec2 t = pos * 0.5 + 0.5;\n"
      "   uv = origin + t * span;\n"
      "   vlay = layer0 + t.x * layerSpan;\n"
      "   gl_Position = vec4(pos, 0.0, 1.0);\n"
      "}\n";
   GLuint p = glCreateProgram(), a = shader(GL_VERTEX_SHADER, vs),
          b = shader(GL_FRAGMENT_SHADER, fs);
   GLint ok = 0;

   if (!a || !b)
      return 0;
   glAttachShader(p, a);
   glAttachShader(p, b);
   glLinkProgram(p);
   glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      char log[1024];

      glGetProgramInfoLog(p, sizeof log, NULL, log);
      printf("link: %s\n", log);
      return 0;
   }
   return p;
}

static const float quad[8] = {-1, -1, 1, -1, -1, 1, 1, 1};

static void
draw(GLuint prog, float ox, float oy, float sx, float sy, float l0,
     float lspan)
{
   glUseProgram(prog);
   glUniform2f(glGetUniformLocation(prog, "origin"), ox, oy);
   glUniform2f(glGetUniformLocation(prog, "span"), sx, sy);
   glUniform1f(glGetUniformLocation(prog, "layer0"), l0);
   glUniform1f(glGetUniformLocation(prog, "layerSpan"), lspan);
   glClear(GL_COLOR_BUFFER_BIT);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static unsigned char px[W * H * 4];

static void
readback(void)
{
   glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
}

static void
report(const char *name, int bad, int ctrl)
{
   if (ctrl) {
      ctrl_checks++;
      ctrl_fails += bad;
   } else {
      checks++;
      fails += bad;
   }
   printf("%-34s %s\n", name,
          bad ? (ctrl ? "FAIL (control!)" : "FAIL") : "ok");
}

/* ---- RGBA16F helpers ---------------------------------------------------- */

static void
make_tex3d(GLenum fmt, int n, int levels)
{
   int bytes = fmt == GL_RGBA16F ? 4 : 4;
   unsigned char *b8 = malloc((size_t)n * n * n * 4);
   float *f32 = malloc((size_t)n * n * n * 4 * sizeof(float));
   GLuint t;

   glGenTextures(1, &t);
   glBindTexture(GL_TEXTURE_3D, t);
   for (int l = 0; l < levels; l++) {
      int m = n >> l;

      if (m < 1) m = 1;
      for (int z = 0; z < m; z++)
         for (int y = 0; y < m; y++)
            for (int x = 0; x < m; x++) {
               size_t i = ((size_t)z * m * m + (size_t)y * m + x) * 4;

               if (fmt == GL_RGBA16F) {
                  f32[i + 0] = x / 8.0f;
                  f32[i + 1] = y / 8.0f;
                  f32[i + 2] = z / 8.0f;
                  f32[i + 3] = (l + 1) / 8.0f;
               } else {
                  b8[i + 0] = x * 32;
                  b8[i + 1] = y * 32;
                  b8[i + 2] = z * 32;
                  b8[i + 3] = (l + 1) * 32;
               }
            }
      glTexImage3D(GL_TEXTURE_3D, l, fmt, m, m, m, 0, GL_RGBA,
                   fmt == GL_RGBA16F ? GL_FLOAT : GL_UNSIGNED_BYTE,
                   fmt == GL_RGBA16F ? (void *)f32 : (void *)b8);
   }
   (void)bytes;
   free(b8);
   free(f32);
}

static void
filter3d(GLuint t, GLenum minf, GLenum magf)
{
   glBindTexture(GL_TEXTURE_3D, t);
   glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, minf);
   glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, magf);
   glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAX_LEVEL, 3);
}

static void
make_tex_array(GLenum fmt, int w, int h, int layers, int levels, int kind)
{
   /* kind 0: level 0 checker in x, upper levels 1; kind 1: constant per
    * level (l+1)/4 in R, layer/4 in G */
   unsigned char *b8 = malloc((size_t)w * h * layers * 4);
   float *f32 = malloc((size_t)w * h * layers * 4 * sizeof(float));
   GLuint t;

   glGenTextures(1, &t);
   glBindTexture(GL_TEXTURE_2D_ARRAY, t);
   for (int l = 0; l < levels; l++) {
      int mw = w >> l, mh = h >> l;

      if (mw < 1) mw = 1;
      if (mh < 1) mh = 1;
      memset(b8, 0, (size_t)mw * mh * layers * 4);
      memset(f32, 0, (size_t)mw * mh * layers * 4 * sizeof(float));
      for (int z = 0; z < layers; z++)
         for (int y = 0; y < mh; y++)
            for (int x = 0; x < mw; x++) {
               size_t i = (((size_t)z * mh + y) * mw + x) * 4;

               if (kind == 0) {
                  if (l == 0) {
                     if (fmt == GL_RGBA16F) {
                        f32[i + 0] = (x & 1) ? 0.5f : 0.0f;
                        f32[i + 3] = 1.0f;
                     } else {
                        b8[i + 0] = (x & 1) ? 128 : 0;
                        b8[i + 3] = 255;
                     }
                  } else {
                     if (fmt == GL_RGBA16F) {
                        f32[i + 0] = 1.0f;
                        f32[i + 3] = 1.0f;
                     } else {
                        b8[i + 0] = 255;
                        b8[i + 3] = 255;
                     }
                  }
               } else {
                  if (fmt == GL_RGBA16F) {
                     f32[i + 0] = (l + 1) / 4.0f;
                     f32[i + 1] = z / 4.0f;
                     f32[i + 3] = 1.0f;
                  } else {
                     b8[i + 0] = (l + 1) * 64;
                     b8[i + 1] = z * 64;
                     b8[i + 3] = 255;
                  }
               }
            }
      glTexImage3D(GL_TEXTURE_2D_ARRAY, l, fmt, mw, mh, layers, 0, GL_RGBA,
                   fmt == GL_RGBA16F ? GL_FLOAT : GL_UNSIGNED_BYTE,
                   fmt == GL_RGBA16F ? (void *)f32 : (void *)b8);
   }
   free(b8);
   free(f32);
}

static void
filter_array(GLuint t, int levels, GLenum minf, GLenum magf)
{
   glBindTexture(GL_TEXTURE_2D_ARRAY, t);
   glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, minf);
   glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, magf);
   glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_LEVEL, levels - 1);
}

/* ---- CPU reference: trilinear at one level of an 8-cube ramp -------------- */

static void
ref_texel3(int l, int x, int y, int z, int fmt, double out[4])
{
   int m = 8 >> l;
   double v[4];

   if (fmt == GL_RGBA16F) {
      v[0] = x / 8.0, v[1] = y / 8.0, v[2] = z / 8.0, v[3] = (l + 1) / 8.0;
   } else {
      v[0] = x * 32 / 255.0, v[1] = y * 32 / 255.0, v[2] = z * 32 / 255.0,
      v[3] = (l + 1) * 32 / 255.0;
   }
   (void)m;
   memcpy(out, v, sizeof v);
}

static void
ref_trilinear(int l, const double c[3], int fmt, double out[4])
{
   int m = 8 >> l;
   int i0[3];
   double f[3];

   if (m < 1) m = 1;
   for (int a = 0; a < 3; a++) {
      double u = c[a] * m - 0.5;

      i0[a] = (int)floor(u);
      f[a] = u - i0[a];
   }
   memset(out, 0, 4 * sizeof(double));
   for (int dz = 0; dz < 2; dz++)
      for (int dy = 0; dy < 2; dy++)
         for (int dx = 0; dx < 2; dx++) {
            int ix = i0[0] + dx, iy = i0[1] + dy, iz = i0[2] + dz;
            double w = (dx ? f[0] : 1 - f[0]) * (dy ? f[1] : 1 - f[1]) *
                       (dz ? f[2] : 1 - f[2]);
            double v[4];

            if (ix < 0) ix = 0;
            if (ix > m - 1) ix = m - 1;
            if (iy < 0) iy = 0;
            if (iy > m - 1) iy = m - 1;
            if (iz < 0) iz = 0;
            if (iz > m - 1) iz = m - 1;
            ref_texel3(l, ix, iy, iz, fmt, v);
            for (int k = 0; k < 4; k++)
               out[k] += w * v[k];
         }
}

static void
ref_mip(const double c[3], double lod, int fmt, double out[4])
{
   double a[4], b[4];
   int l0 = (int)floor(lod);
   double w = lod - l0;

   if (l0 < 0) l0 = 0;
   if (l0 > 3) l0 = 3;
   if (l0 + 1 > 3) l0 = 2; /* test LODs stay below the top level */
   ref_trilinear(l0, c, fmt, a);
   ref_trilinear(l0 + 1, c, fmt, b);
   for (int k = 0; k < 4; k++)
      out[k] = a[k] * (1 - w) + b[k] * w;
}

int
main(void)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint maj, min, n;
   static const char *fs_arr =
      "#version 300 es\n"
      "precision highp float;\n"
      "in vec2 uv; in float vlay; out vec4 o;\n"
      "uniform highp sampler2DArray s;\n"
      "void main() { o = texture(s, vec3(uv, vlay)); }\n";
   static const char *fs_3d =
      "#version 300 es\n"
      "precision highp float;\n"
      "uniform highp sampler3D s; uniform vec3 c; uniform float lod;\n"
      "out vec4 o;\n"
      "void main() { o = textureLod(s, c, lod); }\n";
   /* a literal explicit LOD on a varying coordinate: a dependent sample with
    * its LOD in the smp's constant source (reads another level on the SGX545
    * unless the compiler materializes it) */
   static const char *fs_3d_c =
      "#version 300 es\n"
      "precision highp float;\n"
      "in vec2 uv; out vec4 o; uniform highp sampler3D s;\n"
      "void main() {\n"
      "   vec3 c = vec3(0.2 + 0.5 * uv.x, 0.3 + 0.4 * uv.y, 0.6);\n"
      "   o = textureLod(s, c, 0.0);\n"
      "}\n";
   /* the same coordinate-dependent sample with the explicit LOD from a
    * uniform: the control for the literal above (a constant LOD that the
    * compiler materializes into a register vs one in a uniform) */
   static const char *fs_3d_cu =
      "#version 300 es\n"
      "precision highp float;\n"
      "in vec2 uv; out vec4 o; uniform highp sampler3D s;\n"
      "uniform float lod;\n"
      "void main() {\n"
      "   vec3 c = vec3(0.2 + 0.5 * uv.x, 0.3 + 0.4 * uv.y, 0.6);\n"
      "   o = textureLod(s, c, lod);\n"
      "}\n";
   GLuint pa, p3, p3c, p3u;

   if (!eglInitialize(d, &maj, &min)) {
      printf("no EGL\n");
      return 2;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                  EGL_SURFACE_TYPE, 0, EGL_NONE};
   EGLConfig cfg;

   if (!eglChooseConfig(d, ca, &cfg, 1, &n) || n < 1) {
      printf("no config\n");
      return 2;
   }
   EGLint cattr[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
   EGLContext ctx = eglCreateContext(d, cfg, EGL_NO_CONTEXT, cattr);

   if (ctx == EGL_NO_CONTEXT ||
       !eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
      printf("no context (%#x)\n", eglGetError());
      return 2;
   }
   printf("%s / %s\n", glGetString(GL_VERSION), glGetString(GL_RENDERER));
   {
      GLuint rt, fb;

      glGenTextures(1, &rt);
      glBindTexture(GL_TEXTURE_2D, rt);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_RGBA,
                   GL_UNSIGNED_BYTE, NULL);
      glGenFramebuffers(1, &fb);
      glBindFramebuffer(GL_FRAMEBUFFER, fb);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                             GL_TEXTURE_2D, rt, 0);
      if (glCheckFramebufferStatus(GL_FRAMEBUFFER) !=
          GL_FRAMEBUFFER_COMPLETE) {
         printf("FBO incomplete\n");
         return 2;
      }
   }
   glViewport(0, 0, W, H);
   glDisable(GL_DEPTH_TEST);
   glDisable(GL_BLEND);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);

   pa = program(fs_arr);
   p3 = program(fs_3d);
   p3c = program(fs_3d_c);
   p3u = program(fs_3d_cu);
   if (!pa || !p3 || !p3c || !p3u)
      return 2;

   /* ---- 1. 2D array, GLES 3.0 magnification cut-off at LOD 0.25 --------- */
   {
      GLuint tf, t8;
      GLint cur = 0;
      const float ox = 0.1234f, oy = 0.27f;
      const float sx = 1.1892071f; /* log2(sx) = 0.25 */

      make_tex_array(GL_RGBA16F, W, H, 4, 7, 0);
      glGetIntegerv(GL_TEXTURE_BINDING_2D_ARRAY, &cur);
      tf = (GLuint)cur;
      make_tex_array(GL_RGBA8, W, H, 4, 7, 0);
      glGetIntegerv(GL_TEXTURE_BINDING_2D_ARRAY, &cur);
      t8 = (GLuint)cur;
      glActiveTexture(GL_TEXTURE0);
      filter_array(tf, 7, GL_NEAREST_MIPMAP_NEAREST, GL_LINEAR);
      glUseProgram(pa);

      glBindTexture(GL_TEXTURE_2D_ARRAY, tf);
      glUniform1i(glGetUniformLocation(pa, "s"), 0);
      draw(pa, ox, oy, sx, 0.0f, 0.0f, 0.0f);
      readback();
      int bad = 0;

      for (int y = 0; y < H; y++)
         for (int x = 0; x < W; x++) {
            float u = ox + (x + 0.5f) / W * sx;
            int ix = (int)floorf(u * W);

            if (ix < 0) ix = 0;
            if (ix > W - 1) ix = W - 1;
            int want = (ix & 1) ? 128 : 0;
            int got = px[(y * W + x) * 4];

            if (abs(got - want) > TOL)
               bad++;
         }
      report("2d_array RGBA16F LOD 0.25", bad, 0);

      filter_array(t8, 7, GL_NEAREST_MIPMAP_NEAREST, GL_LINEAR);
      glBindTexture(GL_TEXTURE_2D_ARRAY, t8);
      draw(pa, ox, oy, sx, 0.0f, 0.0f, 0.0f);
      readback();
      bad = 0;
      for (int y = 0; y < H; y++)
         for (int x = 0; x < W; x++) {
            float u = ox + (x + 0.5f) / W * sx;
            int ix = (int)floorf(u * W);

            if (ix < 0) ix = 0;
            if (ix > W - 1) ix = W - 1;
            int want = (ix & 1) ? 128 : 0;
            int got = px[(y * W + x) * 4];

            if (abs(got - want) > TOL)
               bad++;
         }
      report("2d_array RGBA8 control LOD 0.25", bad, 1);
      glDeleteTextures(1, &tf);
      glDeleteTextures(1, &t8);
   }

   /* ---- 2. 2D array: the layer is not in the LOD ------------------------ */
   {
      GLuint tf, t8;
      GLint cur = 0;

      make_tex_array(GL_RGBA16F, 8, 8, 4, 4, 1);
      glGetIntegerv(GL_TEXTURE_BINDING_2D_ARRAY, &cur);
      tf = (GLuint)cur;
      make_tex_array(GL_RGBA8, 8, 8, 4, 4, 1);
      glGetIntegerv(GL_TEXTURE_BINDING_2D_ARRAY, &cur);
      t8 = (GLuint)cur;
      glActiveTexture(GL_TEXTURE0);
      filter_array(tf, 4, GL_NEAREST_MIPMAP_NEAREST, GL_LINEAR);
      glUseProgram(pa);
      glUniform1i(glGetUniformLocation(pa, "s"), 0);
      glBindTexture(GL_TEXTURE_2D_ARRAY, tf);
      draw(pa, 0.5f, 0.5f, 0.0f, 0.0f, 0.0f, 256.0f);
      readback();
      int bad = 0;

      for (int i = 0; i < W * H; i++) {
         int got = px[i * 4];
         int want = 64; /* level 0: (0+1)/4 = 0.25 -> 64 */

         if (abs(got - want) > TOL)
            bad++;
      }
      report("2d_array RGBA16F layer not in LOD", bad, 0);

      filter_array(t8, 4, GL_NEAREST_MIPMAP_NEAREST, GL_LINEAR);
      glBindTexture(GL_TEXTURE_2D_ARRAY, t8);
      draw(pa, 0.5f, 0.5f, 0.0f, 0.0f, 0.0f, 256.0f);
      readback();
      bad = 0;
      for (int i = 0; i < W * H; i++) {
         int got = px[i * 4];
         int want = 64;

         if (abs(got - want) > TOL)
            bad++;
      }
      report("2d_array RGBA8 control layer LOD", bad, 1);
      (void)cur;
      glDeleteTextures(1, &tf);
      glDeleteTextures(1, &t8);
   }

   /* ---- 3. 3D float volume: LINEAR and mip blend ------------------------ */
   {
      GLuint tf, t8;

      make_tex3d(GL_RGBA16F, 8, 4);
      glGetIntegerv(GL_TEXTURE_BINDING_3D, (GLint *)&tf);
      make_tex3d(GL_RGBA8, 8, 4);
      glGetIntegerv(GL_TEXTURE_BINDING_3D, (GLint *)&t8);
      glActiveTexture(GL_TEXTURE0);
      filter3d(tf, GL_LINEAR_MIPMAP_NEAREST, GL_LINEAR);
      glUseProgram(p3);
      glUniform1i(glGetUniformLocation(p3, "s"), 0);
      {
         const double c[3] = {2.25 / 8, 3.5 / 8, 4.75 / 8};
         double ex[4];

         for (int k = 0; k < 2; k++) {
            double lod = k ? 1.25 : 0.0;
            GLuint t = tf;

            filter3d(t, k ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR_MIPMAP_NEAREST,
                     GL_LINEAR);
            glBindTexture(GL_TEXTURE_3D, t);
            glUniform3f(glGetUniformLocation(p3, "c"), c[0], c[1], c[2]);
            glUniform1f(glGetUniformLocation(p3, "lod"), lod);
            draw(p3, 0, 0, 1, 1, 0, 0);
            readback();
            if (k)
               ref_mip(c, lod, GL_RGBA16F, ex);
            else
               ref_trilinear(0, c, GL_RGBA16F, ex);
            int bad = 0;

            for (int i = 0; i < W * H; i++)
               for (int ch = 0; ch < 4; ch++) {
                  int want = (int)lrint(ex[ch] * 255.0);
                  int got = px[i * 4 + ch];

                  if (abs(got - want) > TOL)
                     bad++;
               }
            report(k ? "3d RGBA16F mip blend LOD 1.25" :
                       "3d RGBA16F LINEAR LOD 0",
                   bad, 0);
         }
         for (int k = 0; k < 2; k++) {
            double lod = k ? 1.25 : 0.0;
            double ex[4];

            filter3d(t8,
                     k ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR_MIPMAP_NEAREST,
                     GL_LINEAR);
            glBindTexture(GL_TEXTURE_3D, t8);
            glUniform3f(glGetUniformLocation(p3, "c"), c[0], c[1], c[2]);
            glUniform1f(glGetUniformLocation(p3, "lod"), lod);
            draw(p3, 0, 0, 1, 1, 0, 0);
            readback();
            if (k)
               ref_mip(c, lod, GL_RGBA8, ex);
            else
               ref_trilinear(0, c, GL_RGBA8, ex);
            int bad = 0;

            for (int i = 0; i < W * H; i++)
               for (int ch = 0; ch < 4; ch++) {
                  int want = (int)lrint(ex[ch] * 255.0);
                  int got = px[i * 4 + ch];

                  if (abs(got - want) > TOL)
                     bad++;
               }
            report(k ? "3d RGBA8 control mip LOD 1.25" :
                       "3d RGBA8 control LINEAR LOD 0",
                   bad, 1);
         }
      }
      glDeleteTextures(1, &tf);
      glDeleteTextures(1, &t8);
   }

   /* ---- 4. literal LOD 0 on a dependent 3D volume sample ---------------- */
   {
      GLuint tf, t8;
      GLint cur = 0;

      make_tex3d(GL_RGBA16F, 8, 4);
      glGetIntegerv(GL_TEXTURE_BINDING_3D, (GLint *)&tf);
      make_tex3d(GL_RGBA8, 8, 4);
      glGetIntegerv(GL_TEXTURE_BINDING_3D, (GLint *)&t8);
      glActiveTexture(GL_TEXTURE0);
      glUseProgram(p3c);
      for (int k = 0; k < 2; k++) {
         GLuint t = k ? t8 : tf;
         double ex[4];
         int bad = 0;

         /* a mipmapped min filter makes the LOD pick the level: with
          * GL_LINEAR (no mipmaps) the sampler always reads level 0 and the
          * literal-LOD bug is invisible */
         filter3d(t, GL_LINEAR_MIPMAP_NEAREST, GL_LINEAR);
         glBindTexture(GL_TEXTURE_3D, t);
         glUniform1i(glGetUniformLocation(p3c, "s"), 0);
         draw(p3c, 0, 0, 1, 1, 0, 0);
         readback();
         for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
               double uvx = (x + 0.5) / W, uvy = (y + 0.5) / H;
               double c[3] = {0.2 + 0.5 * uvx, 0.3 + 0.4 * uvy, 0.6};

               ref_trilinear(0, c, k ? GL_RGBA8 : GL_RGBA16F, ex);
               for (int ch = 0; ch < 4; ch++) {
                  int want = (int)lrint(ex[ch] * 255.0);
                  int got = px[(y * W + x) * 4 + ch];

                  if (abs(got - want) > TOL)
                     bad++;
               }
            }
         /* the RGBA8 volume is the direct txl path (not float planes): a
          * dependent sample with the literal LOD 0 in a hardware constant
          * reads level 1 on the SGX545.  Keep it as the check that bites. */
         report(k ? "3d RGBA8 literal LOD 0" : "3d RGBA16F literal LOD 0",
                bad, 0);
      }
      /* the control: the same RGBA8 volume, coordinate and filter with the
       * explicit LOD from a uniform (the compiler's register path) */
      {
         double ex[4];
         int bad = 0;

         filter3d(t8, GL_LINEAR_MIPMAP_NEAREST, GL_LINEAR);
         glBindTexture(GL_TEXTURE_3D, t8);
         glUseProgram(p3u);
         glUniform1i(glGetUniformLocation(p3u, "s"), 0);
         glUniform1f(glGetUniformLocation(p3u, "lod"), 0.0f);
         draw(p3u, 0, 0, 1, 1, 0, 0);
         readback();
         for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
               double uvx = (x + 0.5) / W, uvy = (y + 0.5) / H;
               double c[3] = {0.2 + 0.5 * uvx, 0.3 + 0.4 * uvy, 0.6};

               ref_trilinear(0, c, GL_RGBA8, ex);
               for (int ch = 0; ch < 4; ch++) {
                  int want = (int)lrint(ex[ch] * 255.0);
                  int got = px[(y * W + x) * 4 + ch];

                  if (abs(got - want) > TOL)
                     bad++;
               }
            }
         report("3d RGBA8 control uniform LOD 0", bad, 1);
      }
      glDeleteTextures(1, &tf);
      glDeleteTextures(1, &t8);
   }

   printf("\nchecks %d, fails %d; controls %d, fails %d; GL error %#x\n",
          checks, fails, ctrl_checks, ctrl_fails, glGetError());
   if (ctrl_fails)
      return 2;
   return fails ? 1 : 0;
}
