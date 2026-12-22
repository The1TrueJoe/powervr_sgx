/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * Which texel a NPOT cube's sample reads, level by level (dEQP-GLES3
 * texture.specification.texstorage2d.format.*_cube: a 57x57 depth cube of
 * six levels, where level 1 reads other texels in part of a face).
 *
 * Every texel holds its own number: (level * 6 + face) * 1024 + x * 32 + y
 * (level 0's x and y halved), as a depth of that over 65535.  Each face of
 * each level is drawn into a viewport of the level's size, the direction
 * through each pixel's centre, NEAREST_MIPMAP_NEAREST, and the program
 * writes the number back in red and green.  Per face it counts the pixels
 * that read another level, another face, or another texel of the right
 * face, and maps the first face that has any.  Two ways:
 *
 *   lod:  texture(), the LOD the sampler computes (log2(57 / size)), and
 *         the level GL's NEAREST mip filter picks from it: at a size
 *         that doesn't halve evenly, sometimes the next one
 *   tlod: textureLod() at the level
 *
 *   SGX_DEBUG=hangabort EGL_PLATFORM=surfaceless LD_LIBRARY_PATH=<lib> \
 *     ./sgx_cubelevels [d16 | d24 | d32f | rgba8] [size]
 */

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 64

static const char *vs = "#version 300 es\n"
                        "layout(location = 0) in vec2 a;\n"
                        "void main() { gl_Position = vec4(a, 0.0, 1.0); }\n";
static const char *fs_src =
   "#version 300 es\n"
   "precision highp float;\n"
   "uniform highp samplerCube s;\n"
   "uniform int face, tlod;\n"
   "uniform float n, lod;\n"
   "out vec4 o;\n"
   "void main() {\n"
   "   vec2 c = gl_FragCoord.xy / n * 2.0 - 1.0;\n"
   "   float sc = c.x, tc = c.y;\n"
   "   vec3 d;\n"
   "   if (face == 0) d = vec3(1.0, -tc, -sc);\n"
   "   else if (face == 1) d = vec3(-1.0, -tc, sc);\n"
   "   else if (face == 2) d = vec3(sc, 1.0, tc);\n"
   "   else if (face == 3) d = vec3(sc, -1.0, -tc);\n"
   "   else if (face == 4) d = vec3(sc, -tc, 1.0);\n"
   "   else d = vec3(-sc, -tc, -1.0);\n"
   "   float v = (tlod != 0 ? textureLod(s, d, lod) : texture(s, d)).r;\n"
   "   v = floor(v * 65535.0 + 0.5);\n"
   "   o = vec4(mod(v, 256.0) / 255.0, floor(v / 256.0) / 255.0, 0.0, 1.0);\n"
   "}\n";

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = glCreateShader(type);
   GLint ok;

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      char log[1024] = {0};

      glGetShaderInfoLog(s, sizeof(log), NULL, log);
      printf("compile: %s\n", log);
      exit(2);
   }
   return s;
}

/* the texel number at (x, y) of face f of level l */
static unsigned
texel(unsigned l, unsigned f, unsigned x, unsigned y)
{
   if (!l) {
      x /= 2;
      y /= 2;
   }
   return (l * 6 + f) * 1024 + x * 32 + y;
}

/* the number pixel (x, y) of a w x w draw of face f should read: level l
 * with textureLod, else the level NEAREST_MIPMAP_NEAREST picks at
 * LOD log2(size / w), at the pixel centre's texel there */
static unsigned
expect(unsigned l, unsigned f, unsigned x, unsigned y, bool tl, unsigned size,
       unsigned levels)
{
   unsigned w = size >> l ? size >> l : 1, el = l;

   if (!tl) {
      float lod = log2f((float)size / (float)w);

      el = lod <= 0.5f ? 0 : (unsigned)ceilf(lod + 0.5f) - 1;
      if (el > levels - 1)
         el = levels - 1;
   }
   unsigned ew = size >> el ? size >> el : 1;

   return texel(el, f, (2 * x + 1) * ew / (2 * w), (2 * y + 1) * ew / (2 * w));
}

int
main(int argc, char **argv)
{
   const char *fmt = argc > 1 ? argv[1] : "d16";
   unsigned size = argc > 2 ? (unsigned)atoi(argv[2]) : 57;
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLConfig cfg;
   EGLint n, major, minor;

   if (!eglInitialize(d, &major, &minor)) {
      printf("no EGL (%#x)\n", eglGetError());
      return 2;
   }
   EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE,
                  EGL_PBUFFER_BIT,     EGL_RED_SIZE,        8,
                  EGL_GREEN_SIZE,      8,                   EGL_BLUE_SIZE,
                  8,                   EGL_ALPHA_SIZE,      8,
                  EGL_NONE};
   if (!eglChooseConfig(d, ca, &cfg, 1, &n) || n < 1) {
      printf("no ES3 config (%#x)\n", eglGetError());
      return 2;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   EGLint pa[] = {EGL_WIDTH, W, EGL_HEIGHT, W, EGL_NONE};
   EGLint xa[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 0,
                  EGL_NONE};
   EGLSurface s = eglCreatePbufferSurface(d, cfg, pa);
   EGLContext x = eglCreateContext(d, cfg, EGL_NO_CONTEXT, xa);

   if (!s || !x || !eglMakeCurrent(d, s, s, x)) {
      printf("no context (%#x)\n", eglGetError());
      return 2;
   }

   GLenum ifmt = GL_DEPTH_COMPONENT16, f = GL_DEPTH_COMPONENT,
          type = GL_UNSIGNED_SHORT;
   unsigned bpp = 2;

   if (!strcmp(fmt, "d24")) {
      ifmt = GL_DEPTH_COMPONENT24;
      type = GL_UNSIGNED_INT;
      bpp = 4;
   } else if (!strcmp(fmt, "d32f")) {
      ifmt = GL_DEPTH_COMPONENT32F;
      type = GL_FLOAT;
      bpp = 4;
   } else if (!strcmp(fmt, "rgba8")) {
      /* a colour cube for comparison: red holds (level * 6 + face) * 7,
       * so only the level and face are checked */
      ifmt = GL_RGBA8;
      f = GL_RGBA;
      type = GL_UNSIGNED_BYTE;
      bpp = 4;
   }
   bool depth = strcmp(fmt, "rgba8");
   unsigned levels = 1;

   while ((size >> levels) >= 1)
      levels++;
   GLuint tex;

   glGenTextures(1, &tex);
   glBindTexture(GL_TEXTURE_CUBE_MAP, tex);
   glTexStorage2D(GL_TEXTURE_CUBE_MAP, levels, ifmt, size, size);
   glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
   for (unsigned l = 0; l < levels; l++) {
      unsigned w = size >> l ? size >> l : 1;
      unsigned char *buf = malloc((size_t)w * w * bpp);

      for (unsigned fc = 0; fc < 6; fc++) {
         for (unsigned yy = 0; yy < w; yy++)
            for (unsigned xx = 0; xx < w; xx++) {
               unsigned v = texel(l, fc, xx, yy);
               void *p = buf + ((size_t)yy * w + xx) * bpp;

               if (!depth) {
                  /* (the number's level and face only: 6 * l + f) */
                  unsigned char c[4] = {(unsigned char)((l * 6 + fc) * 7), 0, 0,
                                        255};
                  memcpy(p, c, 4);
               } else if (type == GL_UNSIGNED_SHORT) {
                  unsigned short u = (unsigned short)v;
                  memcpy(p, &u, 2);
               } else if (type == GL_UNSIGNED_INT) {
                  unsigned u = v * 65537u;
                  memcpy(p, &u, 4);
               } else {
                  float fl = v / 65535.0f;
                  memcpy(p, &fl, 4);
               }
            }
         glTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + fc, l, 0, 0, w, w,
                         f, type, buf);
      }
      free(buf);
   }
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER,
                   GL_NEAREST_MIPMAP_NEAREST);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   if (glGetError())
      printf("GL error after the upload\n");

   GLuint p = glCreateProgram();
   GLint ok;

   glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
   glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs_src));
   glLinkProgram(p);
   glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      printf("link failed\n");
      return 2;
   }
   glUseProgram(p);
   static const float quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
   GLuint vb;

   glGenBuffers(1, &vb);
   glBindBuffer(GL_ARRAY_BUFFER, vb);
   glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
   glEnableVertexAttribArray(0);

   unsigned char px[W * W * 4];
   unsigned bad_total = 0;

   for (int tl = 0; tl < 2; tl++) {
      bool mapped = false;

      for (unsigned l = 0; l < levels; l++) {
         unsigned w = size >> l ? size >> l : 1;

         for (unsigned fc = 0; fc < 6; fc++) {
            unsigned lvl = 0, fac = 0, tx = 0, right = 0;
            char map[W][W + 1];

            glViewport(0, 0, w, w);
            glClearColor(0, 0, 1, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            glUniform1i(glGetUniformLocation(p, "face"), fc);
            glUniform1i(glGetUniformLocation(p, "tlod"), tl);
            glUniform1f(glGetUniformLocation(p, "n"), (float)w);
            glUniform1f(glGetUniformLocation(p, "lod"), (float)l);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            glReadPixels(0, 0, W, W, GL_RGBA, GL_UNSIGNED_BYTE, px);
            for (unsigned yy = 0; yy < w; yy++) {
               for (unsigned xx = 0; xx < w; xx++) {
                  const unsigned char *q = px + (yy * W + xx) * 4;
                  unsigned v = q[0] + 256u * q[1],
                           want = expect(l, fc, xx, yy, tl, size, levels);
                  unsigned got_lf, want_lf = want >> 10;
                  char c = '.';

                  if (!depth) {
                     got_lf = (q[0] + 3) / 7;
                     v = want;
                  } else {
                     got_lf = v >> 10;
                  }
                  if (got_lf / 6 != want_lf / 6) {
                     lvl++;
                     c = '0' + (char)(got_lf / 6 % 10);
                  } else if (got_lf != want_lf) {
                     fac++;
                     c = 'a' + (char)(got_lf % 6);
                  } else if (v != want) {
                     tx++;
                     c = 'x';
                  } else {
                     right++;
                  }
                  map[w - 1 - yy][xx] = c;
               }
            }
            unsigned bad = lvl + fac + tx;

            bad_total += bad;
            printf("%s %s level %u face %u: %u right, %u another level, "
                   "%u another face, %u another texel\n",
                   fmt, tl ? "tlod" : "lod", l, fc, right, lvl, fac, tx);
            if (bad && !mapped && w <= W) {
               mapped = true;
               printf("  (top row first; digit: the level read, a-f: "
                      "the face read, x: another texel)\n");
               for (unsigned yy = 0; yy < w; yy++) {
                  map[yy][w] = 0;
                  printf("  %s\n", map[yy]);
               }
               /* a few wrong pixels with what they read */
               unsigned shown = 0;
               for (unsigned yy = 0; yy < w && shown < 6; yy++)
                  for (unsigned xx = 0; xx < w && shown < 6; xx++) {
                     const unsigned char *q = px + (yy * W + xx) * 4;
                     unsigned v = q[0] + 256u * q[1];

                     if (!depth || v == expect(l, fc, xx, yy, tl, size, levels))
                        continue;
                     printf("  (%u,%u) read level %u face %u texel (%u,%u)\n",
                            xx, yy, (v >> 10) / 6, (v >> 10) % 6,
                            v >> 5 & 31, v & 31);
                     shown++;
                  }
            }
         }
      }
   }
   printf("RESULT %s (%u pixels wrong)\n", bad_total ? "FAIL" : "PASS",
          bad_total);
   return bad_total != 0;
}
