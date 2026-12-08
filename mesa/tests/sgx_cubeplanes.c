/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * Cube maps of the planar float formats (issue #187): RGBA, RGB and
 * LUMINANCE_ALPHA half floats (OES_texture_half_float, F32 planes on the
 * device) and RGBA and LUMINANCE floats (OES_texture_float), each texel of
 * each face and level a value of its own.  Every texel of every face and
 * level is drawn at its centre, NEAREST_MIPMAP_NEAREST in a viewport of the
 * level's size, and read back; then level 0 with NEAREST and no mipmaps
 * (the level-0 copy), and a 16x16 face magnified 4x with LINEAR (four taps
 * in the shader; where the format's _linear extension is offered), whose
 * interior is checked against a bilinear filter on the CPU.  Sizes 8 (packed faces), 16 and 64.  GLES2; float textures need
 * the native integers (off with SGX_DEBUG=noglsl130).
 *
 *   sgx_cubeplanes
 *
 * zig cc -target x86_64-linux-gnu.2.36 -isystem <root>/usr/include -o
 * sgx_cubeplanes sgx_cubeplanes.c -lm <libEGL.so.1> <libGLESv2.so.2>
 */
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 64

/* a face's outward axis n and the axes its s and t run along: direction
 * n + (2s - 1) u + (2t - 1) v (GL's cube face table) */
static const float face_axes[6][3][3] = {
   {{1, 0, 0}, {0, 0, -1}, {0, -1, 0}},  /* +X */
   {{-1, 0, 0}, {0, 0, 1}, {0, -1, 0}},  /* -X */
   {{0, 1, 0}, {1, 0, 0}, {0, 0, 1}},    /* +Y */
   {{0, -1, 0}, {1, 0, 0}, {0, 0, -1}},  /* -Y */
   {{0, 0, 1}, {1, 0, 0}, {0, -1, 0}},   /* +Z */
   {{0, 0, -1}, {-1, 0, 0}, {0, -1, 0}}, /* -Z */
};

/* channel c of texel (x, y) of face f, level l, as a byte */
static unsigned
texel(unsigned x, unsigned y, unsigned f, unsigned l, unsigned c)
{
   switch (c) {
   case 0:
      return (x * 13 + y * 7 + f * 41 + l * 101) & 255;
   case 1:
      return (y * 5 + x * 3 + f * 23 + l * 67 + 17) & 255;
   case 2:
      return (x ^ y ^ f << 5 ^ l << 2) & 255;
   default:
      return 255 - ((x + y + f + l) & 127);
   }
}

static const struct fmt {
   const char *name;
   GLenum format, type;
   unsigned comps;
   /* the RGBA read back: channel c from source component src[c], -1 for 0,
    * -2 for 1 */
   int src[4];
} fmts[] = {
   {"rgba16f", GL_RGBA, GL_HALF_FLOAT_OES, 4, {0, 1, 2, 3}},
   {"rgb16f", GL_RGB, GL_HALF_FLOAT_OES, 3, {0, 1, 2, -2}},
   {"la16f", GL_LUMINANCE_ALPHA, GL_HALF_FLOAT_OES, 2, {0, 0, 0, 1}},
   {"rgba32f", GL_RGBA, GL_FLOAT, 4, {0, 1, 2, 3}},
   {"l32f", GL_LUMINANCE, GL_FLOAT, 1, {0, 0, 0, -2}},
};

static uint16_t
half(float f)
{
   /* values in [0, 1], 10-bit mantissas: exact enough for a byte */
   union {
      float f;
      uint32_t u;
   } v = {f};
   uint32_t e = (v.u >> 23) & 255, m = v.u & 0x7fffff;

   if (!v.u)
      return 0;
   if (e < 113) /* a denormal half */
      return (uint16_t)((m | 0x800000) >> (126 - e));
   return (uint16_t)((e - 112) << 10 | m >> 13);
}

/* the expected byte of channel c of texel (x, y, f, l) read back */
static unsigned
expect(const struct fmt *fm, unsigned x, unsigned y, unsigned f, unsigned l,
       unsigned c)
{
   int s = fm->src[c];

   return s == -1 ? 0 : s == -2 ? 255 : texel(x, y, f, l, s);
}

static void
upload(const struct fmt *fm, unsigned size, unsigned levels)
{
   void *buf = malloc((size_t)size * size * 4 * 4);

   for (unsigned l = 0; l < levels; l++) {
      unsigned sz = size >> l;

      for (unsigned f = 0; f < 6; f++) {
         for (unsigned y = 0; y < sz; y++)
            for (unsigned x = 0; x < sz; x++)
               for (unsigned c = 0; c < fm->comps; c++) {
                  float v = texel(x, y, f, l, c) / 255.0f;
                  size_t i = ((size_t)y * sz + x) * fm->comps + c;

                  if (fm->type == GL_FLOAT)
                     ((float *)buf)[i] = v;
                  else
                     ((uint16_t *)buf)[i] = half(v);
               }
         glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, l, fm->format, sz,
                      sz, 0, fm->format, fm->type, buf);
      }
   }
   free(buf);
}

static GLuint
prog(void)
{
   const char *vs = "attribute vec2 a; varying vec2 st;\n"
                    "void main(){ st = a * 0.5 + 0.5;"
                    " gl_Position = vec4(a, 0.0, 1.0); }\n";
   const char *fs =
      "precision mediump float; uniform samplerCube s;"
      " uniform vec3 n, u, v; varying vec2 st;\n"
      "void main(){ gl_FragColor = textureCube(s, n + (st.x * 2.0 - 1.0) * u"
      " + (st.y * 2.0 - 1.0) * v); }\n";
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
         char l[1024];
         glGetShaderInfoLog(s, sizeof l, NULL, l);
         printf("compile: %s\n", l);
      }
      glAttachShader(p, s);
   }
   glBindAttribLocation(p, 0, "a");
   glLinkProgram(p);
   return p;
}

/* face f into a vw x vw viewport, read back */
static void
draw_face(GLuint p, unsigned f, int vw, unsigned char *px)
{
   glUniform3fv(glGetUniformLocation(p, "n"), 1, face_axes[f][0]);
   glUniform3fv(glGetUniformLocation(p, "u"), 1, face_axes[f][1]);
   glUniform3fv(glGetUniformLocation(p, "v"), 1, face_axes[f][2]);
   glViewport(0, 0, vw, vw);
   glClearColor(0, 0, 0, 0);
   glClear(GL_COLOR_BUFFER_BIT);
   glDrawArrays(GL_TRIANGLES, 0, 6);
   glReadPixels(0, 0, vw, vw, GL_RGBA, GL_UNSIGNED_BYTE, px);
}

static int
near(unsigned a, unsigned b, unsigned tol)
{
   return a > b ? a - b <= tol : b - a <= tol;
}

/* each texel of each face of levels 0..levels-1 at its centre */
static int
check_nearest(GLuint p, const struct fmt *fm, unsigned size, unsigned levels,
              const char *what)
{
   static unsigned char px[W * W * 4];
   int bad = 0, total = 0;

   for (unsigned l = 0; l < levels; l++) {
      unsigned sz = size >> l;

      for (unsigned f = 0; f < 6; f++) {
         draw_face(p, f, sz, px);
         for (unsigned y = 0; y < sz; y++)
            for (unsigned x = 0; x < sz; x++) {
               const unsigned char *o = px + 4 * (y * sz + x);
               int ok = 1;

               for (unsigned c = 0; c < 4; c++)
                  ok &= near(o[c], expect(fm, x, y, f, l, c), 1);
               if (!ok && bad < 4)
                  printf("  %s %ux%u level %u face %u (%u, %u): %u %u %u %u,"
                         " want %u %u %u %u\n",
                         fm->name, size, size, l, f, x, y, o[0], o[1], o[2],
                         o[3], expect(fm, x, y, f, l, 0),
                         expect(fm, x, y, f, l, 1), expect(fm, x, y, f, l, 2),
                         expect(fm, x, y, f, l, 3));
               bad += !ok;
               total++;
            }
      }
   }
   printf("%-8s %2ux%-2u %-22s %5d texels, %d wrong: %s\n", fm->name, size,
          size, what, total, bad, bad ? "FAIL" : "OK");
   return bad != 0;
}

/* level 0 of a size x size cube magnified to W x W, LINEAR: the pixels
 * whose four texels are on the face, against a bilinear filter */
static int
check_linear(GLuint p, const struct fmt *fm, unsigned size)
{
   static unsigned char px[W * W * 4];
   int bad = 0, total = 0;

   for (unsigned f = 0; f < 6; f++) {
      draw_face(p, f, W, px);
      for (unsigned y = 0; y < W; y++)
         for (unsigned x = 0; x < W; x++) {
            float u = (x + 0.5f) * size / W - 0.5f,
                  v = (y + 0.5f) * size / W - 0.5f;
            unsigned x0 = (unsigned)floorf(u), y0 = (unsigned)floorf(v);
            float fx = u - x0, fy = v - y0;
            const unsigned char *o = px + 4 * (y * W + x);
            int ok = 1;

            if (u < 0 || v < 0 || x0 + 1 >= size || y0 + 1 >= size)
               continue;
            for (unsigned c = 0; c < 4; c++) {
               float e = (expect(fm, x0, y0, f, 0, c) * (1 - fx) +
                          expect(fm, x0 + 1, y0, f, 0, c) * fx) *
                            (1 - fy) +
                         (expect(fm, x0, y0 + 1, f, 0, c) * (1 - fx) +
                          expect(fm, x0 + 1, y0 + 1, f, 0, c) * fx) *
                            fy;

               ok &= fabsf(o[c] - e) <= 2.0f;
            }
            if (!ok && bad < 4)
               printf("  %s linear face %u pixel (%u, %u): %u %u %u %u\n",
                      fm->name, f, x, y, o[0], o[1], o[2], o[3]);
            bad += !ok;
            total++;
         }
   }
   printf("%-8s %2ux%-2u %-22s %5d pixels, %d wrong: %s\n", fm->name, size,
          size, "LINEAR, magnified", total, bad, bad ? "FAIL" : "OK");
   return bad != 0;
}

int
main(void)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint ca[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                  EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_ALPHA_SIZE, 8,
                  EGL_NONE};
   EGLint pa[] = {EGL_WIDTH, W, EGL_HEIGHT, W, EGL_NONE};
   EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   EGLConfig c;
   EGLint n;

   if (!eglInitialize(d, NULL, NULL)) {
      printf("eglInitialize failed\n");
      return 1;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   eglChooseConfig(d, ca, &c, 1, &n);
   EGLSurface s = eglCreatePbufferSurface(d, c, pa);
   EGLContext x = eglCreateContext(d, c, EGL_NO_CONTEXT, xa);
   if (!eglMakeCurrent(d, s, s, x)) {
      printf("no context 0x%x\n", eglGetError());
      return 1;
   }
   const char *ext = (const char *)glGetString(GL_EXTENSIONS);
   int has_half = ext && strstr(ext, "GL_OES_texture_half_float");
   int has_float = ext && strstr(ext, "GL_OES_texture_float");
   int has_half_linear = ext && strstr(ext, "GL_OES_texture_half_float_linear");
   int has_float_linear = ext && strstr(ext, "GL_OES_texture_float_linear");

   static const float q[] = {-1, -1, 1, -1, -1, 1, -1, 1, 1, -1, 1, 1};
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, q);
   glEnableVertexAttribArray(0);
   GLuint p = prog();
   glUseProgram(p);
   glUniform1i(glGetUniformLocation(p, "s"), 0);

   static const unsigned sizes[] = {8, 16, 64};
   int fails = 0, runs = 0;

   for (unsigned k = 0; k < sizeof(fmts) / sizeof(fmts[0]); k++) {
      const struct fmt *fm = &fmts[k];

      if (!(fm->type == GL_FLOAT ? has_float : has_half)) {
         printf("%-8s skipped: no %s\n", fm->name,
                fm->type == GL_FLOAT ? "OES_texture_float"
                                     : "OES_texture_half_float");
         continue;
      }
      for (unsigned z = 0; z < sizeof(sizes) / sizeof(sizes[0]); z++) {
         unsigned size = sizes[z], levels = 0;
         GLuint t;

         while (size >> levels)
            levels++;
         glGenTextures(1, &t);
         glBindTexture(GL_TEXTURE_CUBE_MAP, t);
         upload(fm, size, levels);
         if (glGetError() != GL_NO_ERROR) {
            printf("%-8s %2ux%-2u upload failed: FAIL\n", fm->name, size,
                   size);
            fails++;
            glDeleteTextures(1, &t);
            continue;
         }
         glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER,
                         GL_NEAREST_MIPMAP_NEAREST);
         glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER,
                         GL_NEAREST);
         fails += check_nearest(p, fm, size, levels, "levels, nearest mip");
         glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER,
                         GL_NEAREST);
         fails += check_nearest(p, fm, size, 1, "level 0, no mipmaps");
         runs += 2;
         /* (LINEAR on a float32 texture is NEAREST without
          * OES_texture_float_linear, which the driver doesn't offer) */
         if (size == 16 &&
             (fm->type == GL_FLOAT ? has_float_linear : has_half_linear)) {
            glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER,
                            GL_LINEAR);
            glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER,
                            GL_LINEAR);
            fails += check_linear(p, fm, size);
            runs++;
         }
         glDeleteTextures(1, &t);
      }
   }
   GLenum e = glGetError();
   printf("GL error 0x%x\n", e);
   printf("result: %d of %d failed\n", fails + (e != GL_NO_ERROR), runs);
   return fails || e != GL_NO_ERROR || !runs;
}
