/*
 * Copyright © 2026 servidorjarvis1-svg
 * SPDX-License-Identifier: MIT
 */

/*
 * 2D texture arrays (SGX_DEBUG=glsl130, an ES 3.0 context): a layer a 2D
 * texture at a layer stride, the program moving the texture state's address
 * to the layer (sgx_program.c lower_tex_array).  Read back from a 64x64 RGBA8
 * FBO:
 *  1. the layer from a uniform, NEAREST and LINEAR (layers never blend);
 *     clamped below 0 and past the last, rounded to nearest
 *  2. the layer per pixel, from a varying (four columns, four layers)
 *  3. texelFetch
 *  4. textureSize
 *  5. a mipmapped array, textureLod level 1
 *  6. rendered into one layer (glFramebufferTextureLayer), the others kept
 *  7. NPOT layers (linear layout)
 *  8. 64 layers: the last one
 *  9. sampler2DArrayShadow: the depth of a DEPTH_COMPONENT32F array's layer
 * 10. the layer changing inside a 2x2 quad (floor(x / 3)): the texture
 *     state is read once a quad, so each pixel of it must still get its own
 *     layer; every pixel of the 64x64 target checked
 * 11. a sample in the vertex shader (SGX_DEBUG=glsl130,vtf): four quads,
 *     each one's layer in its vertices; the layer must reach the sample, not
 *     stay on the first (the driver lowers vertex array samples too)
 * 12. R32F array at REPEAT and MIRRORED_REPEAT: s and t wrapped in the
 *     program (the TPU clamps a strided word), the layer only clamped
 * 13. the same on a DEPTH_COMPONENT32F array, sampled without a compare
 * 14. an sRGB array with LINEAR: decoded, then mixed, of the named layer
 * 15. an array of 32x32 with two levels: LOD 0, LOD 3 and an implicit LOD
 *     of 3 all read the levels it has, never past a layer's chain
 * 16. an NPOT array (57x44, 5 layers, 6 levels): textureLod at levels 0, 2
 *     and 3, on layers 2 and 4, all read their own level and layer
 * 17. an RGBA32F array: a 32-bit word a texel, a channel a plane, a plane a
 *     layer stack; every channel of every layer by texture() and texelFetch
 *
 *   MESA_GLES_VERSION_OVERRIDE=3.0 SGX_DEBUG=glsl130,vtf sgx_texarray
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>

#define W 64
#define H 64

static int fails;

static GLuint
prog(const char *fs)
{
   static const char *vs = "#version 300 es\n"
                           "in vec2 a;\nout vec2 uv;\n"
                           "void main() { uv = a * 0.5 + 0.5;"
                           " gl_Position = vec4(a, 0.0, 1.0); }\n";
   GLuint p = glCreateProgram();
   const char *src[2] = {vs, fs};
   GLenum ty[2] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER};

   for (int i = 0; i < 2; i++) {
      GLuint s = glCreateShader(ty[i]);
      GLint ok;

      glShaderSource(s, 1, &src[i], NULL);
      glCompileShader(s);
      glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
      if (!ok) {
         char l[2048];
         glGetShaderInfoLog(s, sizeof l, NULL, l);
         printf("compile: %s\n", l);
      }
      glAttachShader(p, s);
   }
   glBindAttribLocation(p, 0, "a");
   glLinkProgram(p);
   GLint ok;
   glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      char l[2048];
      glGetProgramInfoLog(p, sizeof l, NULL, l);
      printf("link: %s\n", l);
   }
   return p;
}

/* a program from its own vertex and fragment sources ("a" is attribute 0) */
static GLuint
prog2(const char *vs, const char *fs)
{
   GLuint p = glCreateProgram();
   const char *src[2] = {vs, fs};
   GLenum ty[2] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER};

   for (int i = 0; i < 2; i++) {
      GLuint s = glCreateShader(ty[i]);
      GLint ok;

      glShaderSource(s, 1, &src[i], NULL);
      glCompileShader(s);
      glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
      if (!ok) {
         char l[2048];
         glGetShaderInfoLog(s, sizeof l, NULL, l);
         printf("compile: %s\n", l);
      }
      glAttachShader(p, s);
   }
   glBindAttribLocation(p, 0, "a");
   glLinkProgram(p);
   GLint ok;
   glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      char l[2048];
      glGetProgramInfoLog(p, sizeof l, NULL, l);
      printf("link: %s\n", l);
   }
   return p;
}

static void
check(const char *name, int x, int y, int r, int g, int b, int a, int tol)
{
   unsigned char p[4];
   int e[4] = {r, g, b, a};
   int ok = 1;

   glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, p);
   for (int c = 0; c < 4; c++)
      if (e[c] >= 0 && abs(p[c] - e[c]) > tol)
         ok = 0;
   printf("%-44s (%2d,%2d) got %3u %3u %3u %3u want %3d %3d %3d %3d: %s\n",
          name, x, y, p[0], p[1], p[2], p[3], r, g, b, a, ok ? "OK" : "FAIL");
   fails += !ok;
}

static void
quad(void)
{
   static const float v[] = {-1, -1, 1, -1, -1, 1, -1, 1, 1, -1, 1, 1};

   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, v);
   glDrawArrays(GL_TRIANGLES, 0, 6);
}

/* layer l's colour */
static void
lc(int l, unsigned char *c)
{
   c[0] = (l * 37 + 20) & 0xff;
   c[1] = (l * 91 + 200) & 0xff;
   c[2] = (l * 53) & 0xff;
   c[3] = 255;
}

static GLuint
array_tex(int w, int h, int layers, int levels)
{
   GLuint t;
   unsigned char *px = malloc((size_t)w * h * 4);

   glGenTextures(1, &t);
   glBindTexture(GL_TEXTURE_2D_ARRAY, t);
   glTexStorage3D(GL_TEXTURE_2D_ARRAY, levels, GL_RGBA8, w, h, layers);
   for (int lv = 0; lv < levels; lv++) {
      int lw = w >> lv ? w >> lv : 1, lh = h >> lv ? h >> lv : 1;
      for (int l = 0; l < layers; l++) {
         unsigned char c[4];
         lc(l + 16 * lv, c);
         for (int i = 0; i < lw * lh; i++)
            memcpy(px + 4 * i, c, 4);
         glTexSubImage3D(GL_TEXTURE_2D_ARRAY, lv, 0, 0, l, lw, lh, 1, GL_RGBA,
                         GL_UNSIGNED_BYTE, px);
      }
   }
   free(px);
   glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER,
                   levels > 1 ? GL_NEAREST_MIPMAP_NEAREST : GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   return t;
}

static void
want_layer(const char *name, int x, int y, int l)
{
   unsigned char c[4];
   lc(l, c);
   check(name, x, y, c[0], c[1], c[2], 255, 1);
}

/* the sample coordinate at pixel (px, py): the fragment program's uv there
 * is ((px + 0.5) / W, (py + 0.5) / H), so this is the offset that makes it
 * (u, v) exactly (uv * oscale + ooff, oscale (1, 1)) */
static void
uv_at(GLint loc, int px, int py, float u, float v)
{
   glUniform2f(loc, u - (px + 0.5f) / W, v - (py + 0.5f) / H);
}

/* one channel of a float sample, as the readback's unorm8 */
static void
check_r(const char *name, int x, int y, float want, int tol)
{
   check(name, x, y, (int)(want * 255.0f + 0.5f), -1, -1, -1, tol);
}

/* a program reading a float sample's r: o = vec4(texture(s, vec3(uv, z)).r,
 * 0, 0, 1), its coordinate uv * oscale + ooff so a pixel's is set exactly */
static GLuint
prog_r(const char *sample)
{
   char fs[1024];

   snprintf(fs, sizeof fs,
            "#version 300 es\nprecision highp float;\n"
            "uniform highp sampler2DArray s;\nuniform float z;\n"
            "uniform vec2 oscale, ooff;\nin vec2 uv;\nout vec4 o;\n"
            "void main() { o = vec4((%s).r, 0.0, 0.0, 1.0); }\n",
            sample);
   return prog2("#version 300 es\nprecision highp float;\n"
                "in vec2 a;\nout vec2 uv;\n"
                "void main() { uv = a * 0.5 + 0.5;"
                " gl_Position = vec4(a, 0.0, 1.0); }\n",
                fs);
}

int
main(void)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint maj, min;

   if (!eglInitialize(d, &maj, &min)) {
      printf("eglInitialize failed\n");
      return 1;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   /* (a surfaceless display has no window surface: a window config there is
    * EGL_BAD_CONFIG, as sgx_es3fmt's EGL_SURFACE_TYPE 0) */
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
   GLint ml = 0;
   glGetIntegerv(GL_MAX_ARRAY_TEXTURE_LAYERS, &ml);
   printf("GL_MAX_ARRAY_TEXTURE_LAYERS %d: %s\n", ml, ml >= 256 ? "OK" : "FAIL");
   fails += ml < 256;

   GLuint ct, fb;
   glGenTextures(1, &ct);
   glBindTexture(GL_TEXTURE_2D, ct);
   glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, W, H);
   glGenFramebuffers(1, &fb);
   glBindFramebuffer(GL_FRAMEBUFFER, fb);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                          ct, 0);
   glViewport(0, 0, W, H);

   GLuint pu = prog("#version 300 es\nprecision highp float;\n"
                    "uniform highp sampler2DArray s;\nuniform float z;\n"
                    "in vec2 uv;\nout vec4 o;\n"
                    "void main() { o = texture(s, vec3(uv, z)); }\n");
   glUseProgram(pu);
   glUniform1i(glGetUniformLocation(pu, "s"), 0);
   GLint zl = glGetUniformLocation(pu, "z");
   array_tex(8, 8, 4, 1);

   /* 1 */
   for (int l = 0; l < 4; l++) {
      char nm[64];
      glUniform1f(zl, (float)l);
      quad();
      snprintf(nm, sizeof nm, "1 layer %d (uniform), NEAREST", l);
      want_layer(nm, 32, 32, l);
   }
   glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
   glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
   glUniform1f(zl, 1.4f);
   quad();
   want_layer("1 z 1.4, LINEAR: layer 1 (no blend)", 32, 32, 1);
   glUniform1f(zl, 1.6f);
   quad();
   want_layer("1 z 1.6: layer 2", 32, 32, 2);
   glUniform1f(zl, -3.0f);
   quad();
   want_layer("1 z -3: layer 0 (clamped)", 32, 32, 0);
   glUniform1f(zl, 9.0f);
   quad();
   want_layer("1 z 9: layer 3 (clamped)", 32, 32, 3);

   /* 2 */
   GLuint pv = prog("#version 300 es\nprecision highp float;\n"
                    "uniform highp sampler2DArray s;\nin vec2 uv;\nout vec4 o;\n"
                    "void main() { o = texture(s, vec3(uv, floor(uv.x * 4.0))); }\n");
   glUseProgram(pv);
   glUniform1i(glGetUniformLocation(pv, "s"), 0);
   quad();
   for (int l = 0; l < 4; l++) {
      char nm[64];
      snprintf(nm, sizeof nm, "2 layer per pixel: column %d", l);
      want_layer(nm, l * 16 + 8, 32, l);
   }

   /* 3 */
   GLuint pf = prog("#version 300 es\nprecision highp float;\n"
                    "uniform highp sampler2DArray s;\nin vec2 uv;\nout vec4 o;\n"
                    "void main() { o = texelFetch(s, ivec3(3, 5, 2), 0); }\n");
   glUseProgram(pf);
   glUniform1i(glGetUniformLocation(pf, "s"), 0);
   quad();
   want_layer("3 texelFetch layer 2", 32, 32, 2);

   /* 4 */
   GLuint ps = prog("#version 300 es\nprecision highp float;\n"
                    "uniform highp sampler2DArray s;\nin vec2 uv;\nout vec4 o;\n"
                    "void main() { ivec3 q = textureSize(s, 0);"
                    " o = vec4(vec3(q) / 255.0, 1.0); }\n");
   glUseProgram(ps);
   glUniform1i(glGetUniformLocation(ps, "s"), 0);
   quad();
   check("4 textureSize (8, 8, 4)", 32, 32, 8, 8, 4, 255, 0);

   /* 5 */
   GLuint tm = array_tex(16, 16, 3, 2);
   GLuint pl = prog("#version 300 es\nprecision highp float;\n"
                    "uniform highp sampler2DArray s;\nin vec2 uv;\nout vec4 o;\n"
                    "void main() { o = textureLod(s, vec3(uv, 2.0), 1.0); }\n");
   glUseProgram(pl);
   glUniform1i(glGetUniformLocation(pl, "s"), 0);
   quad();
   want_layer("5 mipmapped: layer 2, level 1", 32, 32, 2 + 16);
   (void)tm;

   /* 6 */
   {
      GLuint t6 = array_tex(32, 32, 3, 1);
      GLuint f6;
      glGenFramebuffers(1, &f6);
      glBindFramebuffer(GL_FRAMEBUFFER, f6);
      glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, t6, 0, 1);
      GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
      if (st != GL_FRAMEBUFFER_COMPLETE) {
         printf("6 layer FBO status 0x%x: FAIL\n", st);
         fails++;
      } else {
         glViewport(0, 0, 32, 32);
         glClearColor(1.0f, 0.0f, 1.0f, 1.0f);
         glClear(GL_COLOR_BUFFER_BIT);
         glViewport(0, 0, W, H);
         glBindFramebuffer(GL_FRAMEBUFFER, fb);
         glUseProgram(pu);
         glBindTexture(GL_TEXTURE_2D_ARRAY, t6);
         glUniform1f(zl, 1.0f);
         quad();
         check("6a rendered layer 1", 32, 32, 255, 0, 255, 255, 1);
         glUniform1f(zl, 0.0f);
         quad();
         want_layer("6b layer 0 kept", 32, 32, 0);
         glUniform1f(zl, 2.0f);
         quad();
         want_layer("6c layer 2 kept", 32, 32, 2);
      }
      glBindFramebuffer(GL_FRAMEBUFFER, fb);
   }

   /* 7 */
   {
      GLuint t7 = array_tex(6, 5, 3, 1);
      glUseProgram(pu);
      glBindTexture(GL_TEXTURE_2D_ARRAY, t7);
      glUniform1f(zl, 2.0f);
      quad();
      want_layer("7 NPOT 6x5: layer 2", 32, 32, 2);
   }

   /* 8 */
   {
      GLuint t8 = array_tex(16, 16, 64, 1);
      glUseProgram(pu);
      glBindTexture(GL_TEXTURE_2D_ARRAY, t8);
      glUniform1f(zl, 63.0f);
      quad();
      want_layer("8 64 layers: layer 63", 32, 32, 63);
      glUniform1f(zl, 31.0f);
      quad();
      want_layer("8 64 layers: layer 31", 32, 32, 31);
   }

   /* 9 */
   {
      GLuint t9;
      glGenTextures(1, &t9);
      glBindTexture(GL_TEXTURE_2D_ARRAY, t9);
      glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, GL_DEPTH_COMPONENT32F, 8, 8, 3);
      float dz[64];
      for (int l = 0; l < 3; l++) {
         for (int i = 0; i < 64; i++)
            dz[i] = 0.25f * (l + 1);
         glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, l, 8, 8, 1,
                         GL_DEPTH_COMPONENT, GL_FLOAT, dz);
      }
      glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_COMPARE_MODE,
                      GL_COMPARE_REF_TO_TEXTURE);
      glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
      GLuint p9 = prog("#version 300 es\nprecision highp float;\n"
                       "uniform highp sampler2DArrayShadow s;\nin vec2 uv;\n"
                       "out vec4 o;\n"
                       "void main() { o = vec4(texture(s, vec4(uv, 1.0, 0.6)),"
                       " texture(s, vec4(uv, 1.0, 0.4)), 0.0, 1.0); }\n");
      glUseProgram(p9);
      glUniform1i(glGetUniformLocation(p9, "s"), 0);
      quad();
      /* layer 1 holds 0.5: 0.6 <= 0.5 false, 0.4 <= 0.5 true */
      check("9 shadow array: layer 1 (0.5) vs 0.6 / 0.4", 32, 32, 0, 255, 0,
            255, 1);
   }

   /* 10 */
   {
      GLuint t10 = array_tex(4, 4, 8, 1);
      GLuint p10 = prog("#version 300 es\nprecision highp float;\n"
                        "uniform highp sampler2DArray s;\nin vec2 uv;\n"
                        "out vec4 o;\n"
                        "void main() { o = texture(s, vec3(uv,"
                        " mod(floor(gl_FragCoord.x / 3.0), 8.0))); }\n");
      static unsigned char px[W * H * 4];
      int bad = 0, fx = -1, fy = -1;

      glUseProgram(p10);
      glUniform1i(glGetUniformLocation(p10, "s"), 0);
      glBindTexture(GL_TEXTURE_2D_ARRAY, t10);
      quad();
      glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
      for (int y = 0; y < H; y++)
         for (int x = 0; x < W; x++) {
            unsigned char c[4];
            const unsigned char *q = px + 4 * (y * W + x);

            lc((x / 3) % 8, c);
            if (abs(q[0] - c[0]) > 1 || abs(q[1] - c[1]) > 1 ||
                abs(q[2] - c[2]) > 1) {
               if (!bad++)
                  fx = x, fy = y;
            }
         }
      printf("10 layer floor(x / 3) inside a quad: %d of %d pixels wrong"
             " (first at %d,%d): %s\n", bad, W * H, fx, fy,
             bad ? "FAIL" : "OK");
      fails += bad != 0;
   }

   /* 11 the vertex stage: four quads side by side, each vertex carrying
    * (x, y, layer), the sample in the vertex shader */
   {
      GLuint t11 = array_tex(8, 8, 4, 1);
      GLuint p11 = prog2("#version 300 es\nprecision highp float;\n"
                         "uniform highp sampler2DArray s;\nin vec3 a;\n"
                         "out vec4 c;\n"
                         "void main() { gl_Position = vec4(a.xy, 0.0, 1.0);"
                         " c = texture(s, vec3(0.5, 0.5, a.z)); }\n",
                         "#version 300 es\nprecision highp float;\n"
                         "in vec4 c;\nout vec4 o;\n"
                         "void main() { o = c; }\n");
      float v[4 * 6 * 3];
      int k = 0, bad11 = 0;
      GLint vu = 0;

      glGetIntegerv(GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS, &vu);
      if (vu < 1) {
         printf("11 a sample in the vertex shader, layer per vertex: skipped"
                " (no vertex texture units: SGX_DEBUG=vtf)\n");
      } else {
         for (int q = 0; q < 4; q++) {
            float x0 = -1 + q * 0.5f, x1 = x0 + 0.5f;
            float c[6][2] = {{x0, -1}, {x1, -1}, {x0, 1},
                             {x0, 1},  {x1, -1}, {x1, 1}};

            for (int i = 0; i < 6; i++) {
               v[k++] = c[i][0];
               v[k++] = c[i][1];
               v[k++] = (float)q;
            }
         }
         glUseProgram(p11);
         glUniform1i(glGetUniformLocation(p11, "s"), 0);
         glBindTexture(GL_TEXTURE_2D_ARRAY, t11);
         glEnableVertexAttribArray(0);
         glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, v);
         glClearColor(0, 0, 0, 1);
         glClear(GL_COLOR_BUFFER_BIT);
         glDrawArrays(GL_TRIANGLES, 0, 24);
         for (int q = 0; q < 4; q++) {
            unsigned char want[4], got[4];

            lc(q, want);
            glReadPixels(q * 16 + 8, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, got);
            if (abs(got[0] - want[0]) > 1 || abs(got[1] - want[1]) > 1 ||
                abs(got[2] - want[2]) > 1) {
               bad11++;
               printf("11 vertex quad %d: %u %u %u, want %u %u %u\n", q, got[0],
                      got[1], got[2], want[0], want[1], want[2]);
            }
         }
         printf("11 a sample in the vertex shader, layer per vertex: %s\n",
                bad11 ? "FAIL" : "OK");
         fails += bad11 != 0;
         glDisableVertexAttribArray(0);
      }
   }

   /* 12 R32F array with REPEAT and MIRRORED_REPEAT: read strided (T1 layout
    * 6), the TPU clamps it whatever T0's codes say, so the program wraps s
    * and t (lower_word32_wrap); the layer is never wrapped (the array's own
    * clamp to the layers it has) */
   {
      GLuint t12;
      GLuint p12 = prog_r("texture(s, vec3(uv * oscale + ooff, z))");
      float f[4 * 4 * 4];
      GLint zl, oo;

      glGenTextures(1, &t12);
      glBindTexture(GL_TEXTURE_2D_ARRAY, t12);
      glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, GL_R32F, 4, 4, 2);
      /* layer 0: 0.25 x + 0.0625 y, each texel names itself; layer 1: 1 */
      for (int l = 0; l < 2; l++) {
         for (int y = 0; y < 4; y++)
            for (int x = 0; x < 4; x++)
               f[y * 4 + x] = l ? 1.0f : 0.25f * x + 0.0625f * y;
         glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, l, 4, 4, 1, GL_RED,
                         GL_FLOAT, f);
      }
      glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_REPEAT);
      glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_REPEAT);
      glUseProgram(p12);
      glUniform1i(glGetUniformLocation(p12, "s"), 0);
      glUniform2f(glGetUniformLocation(p12, "oscale"), 1.0f, 1.0f);
      zl = glGetUniformLocation(p12, "z");
      oo = glGetUniformLocation(p12, "ooff");
      glUniform1f(zl, 0.0f);
      uv_at(oo, 32, 32, 1.25f, 0.5078125f);
      quad();
      check_r("12a R32F array REPEAT s 1.25: texel 1", 32, 32, 0.375f, 2);
      uv_at(oo, 32, 32, -0.25f, 0.5078125f);
      quad();
      check_r("12b REPEAT s -0.25: texel 3", 32, 32, 0.875f, 2);
      glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S,
                      GL_MIRRORED_REPEAT);
      uv_at(oo, 32, 32, 1.75f, 0.5078125f);
      quad();
      check_r("12c MIRRORED_REPEAT s 1.75: texel 1", 32, 32, 0.375f, 2);
      glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_REPEAT);
      uv_at(oo, 32, 32, 0.5078125f, 0.5078125f);
      glUniform1f(zl, -0.5f);
      quad();
      check_r("12d layer -0.5 clamps to layer 0 (not wrapped)", 32, 32, 0.625f,
              2);
      glUniform1f(zl, 2.5f);
      quad();
      check_r("12e layer 2.5 clamps to layer 1", 32, 32, 1.0f, 2);
      glUniform1f(zl, 0.0f);
      uv_at(oo, 32, 32, 0.5078125f, 1.25f);
      quad();
      check_r("12f REPEAT t 1.25: texel row 1", 32, 32, 0.5625f, 2);
   }

   /* 13 the same on a DEPTH_COMPONENT32F array, sampled without a compare
    * (r is the depth): a word32 texture too */
   {
      GLuint t13;
      GLuint p13 = prog_r("texture(s, vec3(uv * oscale + ooff, z))");
      float f[4 * 4];
      GLint zl, oo;

      glGenTextures(1, &t13);
      glBindTexture(GL_TEXTURE_2D_ARRAY, t13);
      glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, GL_DEPTH_COMPONENT32F, 4, 4, 2);
      for (int y = 0; y < 4; y++)
         for (int x = 0; x < 4; x++)
            f[y * 4 + x] = 0.25f * x + 0.0625f * y;
      for (int l = 0; l < 2; l++)
         glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, l, 4, 4, 1,
                         GL_DEPTH_COMPONENT, GL_FLOAT, f);
      glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_REPEAT);
      glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_REPEAT);
      glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_COMPARE_MODE, GL_NONE);
      glUseProgram(p13);
      glUniform1i(glGetUniformLocation(p13, "s"), 0);
      glUniform2f(glGetUniformLocation(p13, "oscale"), 1.0f, 1.0f);
      zl = glGetUniformLocation(p13, "z");
      oo = glGetUniformLocation(p13, "ooff");
      glUniform1f(zl, 0.0f);
      uv_at(oo, 32, 32, 1.25f, 0.5078125f);
      quad();
      check_r("13a D32F array REPEAT s 1.25: texel 1", 32, 32, 0.375f, 2);
      uv_at(oo, 32, 32, 0.5078125f, 0.5078125f);
      glUniform1f(zl, -0.5f);
      quad();
      check_r("13b D32F layer -0.5 clamps to layer 0", 32, 32, 0.625f, 2);
   }

   /* 14 an sRGB array with LINEAR: GL decodes before it filters, so the
    * program takes four taps at the texels' centres and mixes them
    * (lower_srgb_filter), of the one layer the sample names */
   {
      GLuint t14, p14;
      static const char *fs14 =
         "#version 300 es\nprecision mediump float;\n"
         "uniform mediump sampler2DArray s;\nuniform float z;\n"
         "uniform vec2 oscale, ooff;\nin vec2 uv;\nout vec4 o;\n"
         "void main() { o = texture(s, vec3(uv * oscale + ooff, z)); }\n";
      unsigned char px[2 * 2 * 4];
      GLint zl, oo;

      p14 = prog2("#version 300 es\nprecision highp float;\n"
                  "in vec2 a;\nout vec2 uv;\n"
                  "void main() { uv = a * 0.5 + 0.5;"
                  " gl_Position = vec4(a, 0.0, 1.0); }\n", fs14);
      glGenTextures(1, &t14);
      glBindTexture(GL_TEXTURE_2D_ARRAY, t14);
      glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, GL_SRGB8_ALPHA8, 2, 2, 2);
      for (int l = 0; l < 2; l++) {
         /* layer 0: a black and a white column; layer 1: all white */
         for (int y = 0; y < 2; y++)
            for (int x = 0; x < 2; x++) {
               unsigned char v = (l || x) ? 255 : 0;
               unsigned char *q = px + 4 * (y * 2 + x);

               q[0] = q[1] = q[2] = v;
               q[3] = 255;
            }
         glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, l, 2, 2, 1, GL_RGBA,
                         GL_UNSIGNED_BYTE, px);
      }
      glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      glUseProgram(p14);
      glUniform1i(glGetUniformLocation(p14, "s"), 0);
      glUniform2f(glGetUniformLocation(p14, "oscale"), 1.0f, 1.0f);
      zl = glGetUniformLocation(p14, "z");
      oo = glGetUniformLocation(p14, "ooff");
      glUniform1f(zl, 0.0f);
      uv_at(oo, 32, 32, 0.5f, 0.5f);
      quad();
      /* half way between 0 and 1.0: 0.5, not the decode of 127 / 255 */
      check("14a sRGB array LINEAR: layer 0, decoded then mixed", 32, 32, 128,
            128, 128, 255, 3);
      glUniform1f(zl, 1.0f);
      quad();
      check("14b sRGB array LINEAR: layer 1 (all white)", 32, 32, 255, 255, 255,
            255, 3);
      glUniform1f(zl, 0.0f);
      uv_at(oo, 32, 32, 0.25f, 0.5f);
      quad();
      check("14c sRGB array at texel 0: black", 32, 32, 0, 0, 0, 255, 3);
   }

   /* 15 an array of 32x32 with two levels: the TPU takes the level count
    * from the size, so the levels past its last must be there in every
    * layer (sgx_tex_dev_last, fill_tail: a layer's chain is its own) */
   {
      GLuint t15 = array_tex(32, 32, 2, 2);
      GLuint p15 = prog2("#version 300 es\nprecision highp float;\n"
                         "in vec2 a;\nout vec2 uv;\n"
                         "void main() { uv = a * 0.5 + 0.5;"
                         " gl_Position = vec4(a, 0.0, 1.0); }\n",
                         "#version 300 es\nprecision highp float;\n"
                         "uniform highp sampler2DArray s;\nuniform float z;\n"
                         "uniform float lod;\nuniform vec2 oscale, ooff;\n"
                         "in vec2 uv;\nout vec4 o;\n"
                         "void main() { o = textureLod(s,"
                         " vec3(uv * oscale + ooff, z), lod); }\n");
      GLint zl, lo;
      unsigned char got[4], want[4];
      int bad = 0;

      glBindTexture(GL_TEXTURE_2D_ARRAY, t15);
      glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_LEVEL, 1);
      glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER,
                      GL_NEAREST_MIPMAP_NEAREST);
      glUseProgram(p15);
      glUniform1i(glGetUniformLocation(p15, "s"), 0);
      glUniform2f(glGetUniformLocation(p15, "oscale"), 1.0f, 1.0f);
      glUniform2f(glGetUniformLocation(p15, "ooff"), 0.0f, 0.0f);
      zl = glGetUniformLocation(p15, "z");
      lo = glGetUniformLocation(p15, "lod");
      glUniform1f(zl, 1.0f);
      glUniform1f(lo, 0.0f);
      quad();
      want_layer("15a LOD 0: layer 1, level 0", 32, 32, 1);
      glUniform1f(lo, 3.0f);
      quad();
      want_layer("15b LOD 3, clamped to level 1", 32, 32, 17);
      /* an implicit LOD, as a minified draw takes: 32 texels over 4 pixels */
      {
         GLuint pi =
            prog2("#version 300 es\nprecision highp float;\n"
                  "in vec2 a;\nout vec2 uv;\n"
                  "void main() { uv = a * 0.5 + 0.5;"
                  " gl_Position = vec4(a, 0.0, 1.0); }\n",
                  "#version 300 es\nprecision highp float;\n"
                  "uniform highp sampler2DArray s;\nuniform float z;\n"
                  "in vec2 uv;\nout vec4 o;\n"
                  "void main() { o = texture(s, vec3(uv, z)); }\n");
         GLint zi;

         glUseProgram(pi);
         glUniform1i(glGetUniformLocation(pi, "s"), 0);
         zi = glGetUniformLocation(pi, "z");
         glUniform1f(zi, 1.0f);
         glViewport(0, 0, 4, 4);
         quad();
         glViewport(0, 0, W, H);
         glReadPixels(2, 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, got);
         lc(17, want);
         for (int c = 0; c < 3; c++)
            bad |= abs(got[c] - want[c]) > 1;
         printf("15c implicit LOD 3 (4x4 viewport): %u %u %u want %u %u %u: %s\n",
                got[0], got[1], got[2], want[0], want[1], want[2],
                bad ? "FAIL" : "OK");
         fails += bad != 0;
         glUseProgram(p15);
      }
   }

   /* 16 an NPOT array (57x44, five layers, six levels): its levels are
    * chains of their own, which the TPU can't walk as one (a POT array can't
    * either: T3's depth is 0).  textureLod must name the level, at any layer */
   {
      GLuint t16 = array_tex(57, 44, 5, 6);
      GLuint p16 = prog2("#version 300 es\nprecision highp float;\n"
                         "in vec2 a;\nout vec2 uv;\n"
                         "void main() { uv = a * 0.5 + 0.5;"
                         " gl_Position = vec4(a, 0.0, 1.0); }\n",
                         "#version 300 es\nprecision highp float;\n"
                         "uniform highp sampler2DArray s;\nuniform float z;\n"
                         "uniform float lod;\nin vec2 uv;\nout vec4 o;\n"
                         "void main() { o = textureLod(s, vec3(uv, z), lod); }\n");
      GLint zl, lo;
      unsigned char c[4];

      glBindTexture(GL_TEXTURE_2D_ARRAY, t16);
      glUseProgram(p16);
      glUniform1i(glGetUniformLocation(p16, "s"), 0);
      zl = glGetUniformLocation(p16, "z");
      lo = glGetUniformLocation(p16, "lod");
      glUniform1f(zl, 2.0f);
      glUniform1f(lo, 0.0f);
      quad();
      lc(2, c);
      check("16a NPOT array LOD 0: layer 2", 32, 32, c[0], c[1], c[2], 255, 1);
      glUniform1f(lo, 2.0f);
      quad();
      lc(2 + 16 * 2, c);
      check("16b NPOT array LOD 2: layer 2", 32, 32, c[0], c[1], c[2], 255, 1);
      glUniform1f(zl, 4.0f);
      glUniform1f(lo, 3.0f);
      quad();
      lc(4 + 16 * 3, c);
      check("16c NPOT array LOD 3: layer 4", 32, 32, c[0], c[1], c[2], 255, 1);
   }

   /* 17 an RGBA32F array: a 32-bit word a texel, its channels in a plane each
    * (sgx_tex_raw32: a read a plane, the program moving the state's address
    * on) and a plane a layer stack (face_stride_levels, layer-major).  Every
    * channel of every layer: a plane read as plane 0, or a plane that starts
    * inside layer 0's stack, shows here.  An R32F array (12) is one plane */
   {
      GLuint t17, p17, p17f;
      static const char *vs17 = "#version 300 es\nprecision highp float;\n"
                                "in vec2 a;\nout vec2 uv;\n"
                                "void main() { uv = a * 0.5 + 0.5;"
                                " gl_Position = vec4(a, 0.0, 1.0); }\n";
      static const char *fs17 =
         "#version 300 es\nprecision highp float;\n"
         "uniform highp sampler2DArray s;\nuniform float z;\n"
         "uniform vec2 oscale, ooff;\nin vec2 uv;\nout vec4 o;\n"
         "void main() { o = texture(s, vec3(uv * oscale + ooff, z)); }\n";
      static const char *fs17f =
         "#version 300 es\nprecision highp float;\n"
         "uniform highp sampler2DArray s;\nuniform int layer;\nout vec4 o;\n"
         "void main() { o = texelFetch(s, ivec3(ivec2(gl_FragCoord.xy),"
         " layer), 0); }\n";
      float f[8 * 8 * 4];
      GLint zl, oo, ll;

#define Q(v) ((int)((v) * 255.0f + 0.5f))
      glGenTextures(1, &t17);
      glBindTexture(GL_TEXTURE_2D_ARRAY, t17);
      glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, GL_RGBA32F, 8, 8, 4);
      for (int l = 0; l < 4; l++) {
         for (int y = 0; y < 8; y++)
            for (int x = 0; x < 8; x++) {
               float *t = f + (y * 8 + x) * 4;

               t[0] = (x + 1) / 8.0f;
               t[1] = (y + 1) / 8.0f;
               t[2] = (l + 1) / 4.0f;
               t[3] = 0.5f + l / 8.0f;
            }
         glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, l, 8, 8, 1, GL_RGBA,
                         GL_FLOAT, f);
      }
      glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      p17 = prog2(vs17, fs17);
      glUseProgram(p17);
      glUniform1i(glGetUniformLocation(p17, "s"), 0);
      glUniform2f(glGetUniformLocation(p17, "oscale"), 1.0f, 1.0f);
      zl = glGetUniformLocation(p17, "z");
      oo = glGetUniformLocation(p17, "ooff");
      for (int l = 0; l < 4; l++) {
         char name[64];

         glUniform1f(zl, (float)l); /* the layer is an integer: floor(z + 0.5) */
         uv_at(oo, 32, 32, 2.5f / 8, 5.5f / 8);
         quad();
         snprintf(name, sizeof name, "17a RGBA32F array, layer %d, texel (2,5)",
                  l);
         check(name, 32, 32, Q(3 / 8.0f), Q(6 / 8.0f), Q((l + 1) / 4.0f),
               Q(0.5f + l / 8.0f), 1);
      }
      p17f = prog2(vs17, fs17f);
      glUseProgram(p17f);
      glUniform1i(glGetUniformLocation(p17f, "s"), 0);
      ll = glGetUniformLocation(p17f, "layer");
      glUniform1i(ll, 3);
      quad();
      check("17b RGBA32F array texelFetch, layer 3, texel (6,1)", 6, 1, Q(7 / 8.0f),
            Q(2 / 8.0f), 255, Q(0.875f), 1);
      glUniform1i(ll, 1);
      quad();
      check("17c RGBA32F array texelFetch, layer 1, texel (0,7)", 0, 7, Q(1 / 8.0f),
            Q(8 / 8.0f), Q(2 / 4.0f), Q(0.625f), 1);
#undef Q
   }

   GLenum e = glGetError();
   printf("GL error 0x%x\n", e);
   printf("result: %d failed\n", fails + (e != GL_NO_ERROR));
   return fails || e != GL_NO_ERROR;
}
