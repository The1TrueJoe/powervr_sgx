/*
 * Copyright © 2026 servidorjarvis1-svg
 * SPDX-License-Identifier: MIT
 */

/*
 * Whether every level of a mip chain reads the texels that level holds, every
 * texel of it, 2D and cube.
 *
 * Each (format, target, level) is built twice from the same texel data: the
 * chain, and that level alone (last level 0).  Both are sampled at a viewport
 * of the level's side, so the derivatives ask for LOD l and every texel is one
 * pixel.  Texel (x, y) of level l holds 37 * (l + 1) + x + y * s, a level id
 * and a texel id in one byte, so a read names the level and the texel it came
 * from; the byte formats are checked against that value, the packed 16-bit
 * ones against the same level uploaded alone (their channels are quantised,
 * the pattern does not survive).
 *
 * A cube face's pixel-to-texel map is not the identity (the face is sampled
 * through a 0.9 basis), so it is measured first with an RGBA8 cube whose
 * texels hold their own index and the pattern is applied through it.
 *
 *   sgx_smallmip            every format, 2D and cube, all levels; 0 if ok
 *   sgx_smallmip L8         one format (name as printed)
 *   sgx_smallmip L8 32      another side (default 16)
 *   sgx_smallmip 2d|cube    one target
 *   sgx_smallmip -align4    upload with GL_UNPACK_ALIGNMENT 4 (the GL
 *                           default) instead of 1
 *   sgx_smallmip -shapes    1 B a texel at 2x1, 1x2, 2x2 and 4x2, both
 *                           alignments: the source rows of a 2-texel row
 *                           are 2 bytes and GL wants them 4-aligned
 *
 * gcc -O2 -o sgx_smallmip sgx_smallmip.c -lEGL -lGLESv2 -lm
 */
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PB 64

#ifndef GL_R8_EXT
#define GL_R8_EXT 0x8229
#endif
#ifndef GL_RG8_EXT
#define GL_RG8_EXT 0x822B
#endif
#ifndef GL_RED
#define GL_RED 0x1903
#endif
#ifndef GL_RG
#define GL_RG 0x8227
#endif
#ifndef GL_TEXTURE_MAX_LEVEL
#define GL_TEXTURE_MAX_LEVEL 0x813D
#endif

enum kind {
   K_L8,
   K_A8,
   K_LA88,
   K_R8,
   K_RG8,
   K_565,
   K_4444,
   K_5551,
   K_RGBA8,
};

struct form {
   const char *name;
   GLint ifmt;
   GLenum fmt, type;
   enum kind kind;
};

static const struct form forms[] = {
   {"L8", GL_LUMINANCE, GL_LUMINANCE, GL_UNSIGNED_BYTE, K_L8},
   {"A8", GL_ALPHA, GL_ALPHA, GL_UNSIGNED_BYTE, K_A8},
   {"LA88", GL_LUMINANCE_ALPHA, GL_LUMINANCE_ALPHA, GL_UNSIGNED_BYTE, K_LA88},
   {"R8", GL_R8_EXT, GL_RED, GL_UNSIGNED_BYTE, K_R8},
   {"RG8", GL_RG8_EXT, GL_RG, GL_UNSIGNED_BYTE, K_RG8},
   {"RGB565", GL_RGB, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, K_565},
   {"RGBA4444", GL_RGBA, GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4, K_4444},
   {"RGBA5551", GL_RGBA, GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1, K_5551},
   {"RGBA8", GL_RGBA, GL_RGBA, GL_UNSIGNED_BYTE, K_RGBA8},
};

static int side = 16, only_2d, only_cube, align = 1;
/* pixel -> texel of a face, a level and a face */
static int map[16][6][PB * PB];
static GLuint p2d_rgb, p2d_a, pcube_rgb, pcube_a;

static const char *vs_2d = "attribute vec4 a; varying vec2 t;"
                           "void main(){ t = 0.5 + 0.5 * a.xy;"
                           " gl_Position = a; }";
static const char *vs_cube = "attribute vec4 a; uniform vec3 n, u, v;"
                             "varying vec3 d;"
                             "void main(){ d = n + 0.9 * (u * a.x + v * a.y);"
                             " gl_Position = a; }";
static const char *fs2d_rgb =
   "precision mediump float; uniform sampler2D s; varying vec2 t;"
   "void main(){ vec4 c = texture2D(s, t);"
   " gl_FragColor = vec4(c.r, c.g, c.b, 1.0); }";
static const char *fs2d_a =
   "precision mediump float; uniform sampler2D s; varying vec2 t;"
   "void main(){ vec4 c = texture2D(s, t);"
   " gl_FragColor = vec4(c.a, c.a, c.a, 1.0); }";
static const char *fscube_rgb =
   "precision mediump float; uniform samplerCube s; varying vec3 d;"
   "void main(){ vec4 c = textureCube(s, d);"
   " gl_FragColor = vec4(c.r, c.g, c.b, 1.0); }";
static const char *fscube_a =
   "precision mediump float; uniform samplerCube s; varying vec3 d;"
   "void main(){ vec4 c = textureCube(s, d);"
   " gl_FragColor = vec4(c.a, c.a, c.a, 1.0); }";

static const float quad[16] = {-1, -1, 0, 1, 1, -1, 0, 1,
                               -1, 1, 0, 1, 1, 1,  0, 1};
static const float basis[6][3][3] = {
   {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}},   {{-1, 0, 0}, {0, 1, 0}, {0, 0, 1}},
   {{0, 1, 0}, {1, 0, 0}, {0, 0, 1}},   {{0, -1, 0}, {1, 0, 0}, {0, 0, 1}},
   {{0, 0, 1}, {1, 0, 0}, {0, 1, 0}},   {{0, 0, -1}, {1, 0, 0}, {0, 1, 0}}};

static int
val8(int l, int i)
{
   return (37 * (l + 1) + i) & 0xff;
}

static unsigned
kind_cbpp(enum kind k)
{
   switch (k) {
   case K_L8:
   case K_A8:
   case K_R8:
      return 1;
   case K_RGBA8:
      return 4;
   default:
      return 2;
   }
}

/* the source rows are padded to GL_UNPACK_ALIGNMENT: a 2-texel row of a
 * 1-byte format is 2 bytes and GL starts the next one on a 4-byte
 * boundary when the alignment is 4 (the default) */
static unsigned
row_stride(int s, unsigned cbpp, int a)
{
   return (unsigned)((s * cbpp + a - 1) / a * a);
}

static void
fill_level(uint8_t *buf, enum kind k, int s, int l, unsigned stride)
{
   for (int i = 0; i < s * s; i++) {
      int v = val8(l, i);
      uint8_t *p = buf + (size_t)(i / s) * stride +
                   (size_t)(i % s) * kind_cbpp(k);

      switch (k) {
      case K_L8:
      case K_A8:
      case K_R8:
         p[0] = (uint8_t)v;
         break;
      case K_RG8:
      case K_LA88:
         p[0] = (uint8_t)v;
         p[1] = (uint8_t)(255 - v);
         break;
      case K_565: {
         unsigned u = (unsigned)((l + 1) << 11) | (unsigned)(i & 63) << 5 |
                      (unsigned)((i >> 6) & 31);

         p[0] = u & 0xff;
         p[1] = u >> 8;
         break;
      }
      case K_4444: {
         unsigned u = (unsigned)((l + 1) << 12) | (unsigned)(i & 15) << 8 |
                      (unsigned)((i >> 4) & 15) << 4 | 15u;

         p[0] = u & 0xff;
         p[1] = u >> 8;
         break;
      }
      case K_5551: {
         unsigned u = (unsigned)((l + 1) << 11) | (unsigned)(i & 31) << 6 |
                      (unsigned)((i >> 5) & 31) << 1 | 1u;

         p[0] = u & 0xff;
         p[1] = u >> 8;
         break;
      }
      case K_RGBA8:
         p[0] = (uint8_t)v;
         p[1] = (uint8_t)(255 - v);
         p[2] = (uint8_t)(v >> 1);
         p[3] = 255;
         break;
      }
   }
}

/* what texel i of level l must read as, for the byte formats; 0 when the
 * format is quantised and the level alone is the only rule */
static int
expected(const struct form *f, int l, int i, uint8_t o[4])
{
   int v = val8(l, i);

   switch (f->kind) {
   case K_L8:
      o[0] = o[1] = o[2] = (uint8_t)v, o[3] = 255;
      return 1;
   case K_A8:
      o[0] = o[1] = o[2] = 0, o[3] = (uint8_t)v;
      return 1;
   case K_LA88:
      o[0] = o[1] = o[2] = (uint8_t)v, o[3] = (uint8_t)(255 - v);
      return 1;
   case K_R8:
      o[0] = (uint8_t)v, o[1] = o[2] = 0, o[3] = 255;
      return 1;
   case K_RG8:
      o[0] = (uint8_t)v, o[1] = (uint8_t)(255 - v), o[2] = 0, o[3] = 255;
      return 1;
   case K_RGBA8:
      o[0] = (uint8_t)v, o[1] = (uint8_t)(255 - v), o[2] = (uint8_t)(v >> 1),
      o[3] = 255;
      return 1;
   default:
      return 0;
   }
}

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = glCreateShader(type);

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   GLint ok = 0;

   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      char log[512];

      glGetShaderInfoLog(s, sizeof log, NULL, log);
      fprintf(stderr, "compile: %s\n", log);
      exit(2);
   }
   return s;
}

static GLuint
prog(const char *vs, const char *fs)
{
   GLuint p = glCreateProgram();

   glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
   glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   glBindAttribLocation(p, 0, "a");
   glLinkProgram(p);
   return p;
}

static void
upload(GLuint t, GLenum target, const struct form *f, int at, int l, int s,
       int faces)
{
   static uint8_t buf[PB * PB * 4];

   glBindTexture(target, t);
   glPixelStorei(GL_UNPACK_ALIGNMENT, align);
   for (int face = 0; face < faces; face++) {
      GLenum tgt = target == GL_TEXTURE_CUBE_MAP
                      ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + face
                      : target;

      memset(buf, 0, sizeof buf);
      fill_level(buf, f->kind, s, l, row_stride(s, kind_cbpp(f->kind), align));
      glTexImage2D(tgt, at, f->ifmt, s, s, 0, f->fmt, f->type, buf);
   }
}

static void
upload_alone(GLuint t, GLenum target, const struct form *f, int l, int s,
             int faces)
{
   upload(t, target, f, 0, l, s, faces);
   glBindTexture(target, t);
   glTexParameteri(target, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glTexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glTexParameteri(target, GL_TEXTURE_MAX_LEVEL, 0);
}

static void
upload_chain(GLuint t, GLenum target, const struct form *f, int levels, int s0,
             int faces)
{
   int s = s0;

   for (int l = 0; l < levels; l++) {
      upload(t, target, f, l, l, s, faces);
      s = s > 1 ? s / 2 : 1;
   }
   glBindTexture(target, t);
   glTexParameteri(target, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
   glTexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glTexParameteri(target, GL_TEXTURE_MAX_LEVEL, levels - 1);
}

static void
draw_read(GLuint p, int cube, int face, int vp, uint8_t *px)
{
   glUseProgram(p);
   if (cube) {
      glUniform3f(glGetUniformLocation(p, "n"), basis[face][0][0],
                  basis[face][0][1], basis[face][0][2]);
      glUniform3f(glGetUniformLocation(p, "u"), basis[face][1][0],
                  basis[face][1][1], basis[face][1][2]);
      glUniform3f(glGetUniformLocation(p, "v"), basis[face][2][0],
                  basis[face][2][1], basis[face][2][2]);
   }
   glViewport(0, 0, vp, vp);
   glClear(GL_COLOR_BUFFER_BIT);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   glFinish();
   glReadPixels(0, 0, vp, vp, GL_RGBA, GL_UNSIGNED_BYTE, px);
}

static void
sample(GLuint t, int cube, int face, int vp, uint8_t *px)
{
   static uint8_t rgb[PB * PB * 4], alp[PB * PB * 4];

   glBindTexture(cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D, t);
   draw_read(cube ? pcube_rgb : p2d_rgb, cube, face, vp, rgb);
   glBindTexture(cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D, t);
   draw_read(cube ? pcube_a : p2d_a, cube, face, vp, alp);
   for (int i = 0; i < vp * vp; i++) {
      px[4 * i] = rgb[4 * i];
      px[4 * i + 1] = rgb[4 * i + 1];
      px[4 * i + 2] = rgb[4 * i + 2];
      px[4 * i + 3] = alp[4 * i];
   }
}

/* a 2D sample at a w x h viewport: every texel of it */
static void
sample_rect(GLuint t, int w, int h, uint8_t *px)
{
   static uint8_t rgb[PB * PB * 4], alp[PB * PB * 4];

   glBindTexture(GL_TEXTURE_2D, t);
   glUseProgram(p2d_rgb);
   glViewport(0, 0, w, h);
   glClear(GL_COLOR_BUFFER_BIT);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   glFinish();
   glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgb);
   glBindTexture(GL_TEXTURE_2D, t);
   glUseProgram(p2d_a);
   glViewport(0, 0, w, h);
   glClear(GL_COLOR_BUFFER_BIT);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   glFinish();
   glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, alp);
   for (int i = 0; i < w * h; i++) {
      px[4 * i] = rgb[4 * i];
      px[4 * i + 1] = rgb[4 * i + 1];
      px[4 * i + 2] = rgb[4 * i + 2];
      px[4 * i + 3] = alp[4 * i];
   }
}

/* the texel of a face that pixel p reads: an RGBA8 cube of side s one level,
 * texel i holding i in R */
static void
build_map(GLuint t, int face, int s, int *map)
{
   static uint8_t buf[PB * PB * 4], px[PB * PB * 4];

   glBindTexture(GL_TEXTURE_CUBE_MAP, t);
   for (int i = 0; i < s * s; i++) {
      buf[4 * i] = (uint8_t)i;
      buf[4 * i + 1] = (uint8_t)(255 - i);
      buf[4 * i + 2] = 0;
      buf[4 * i + 3] = 255;
   }
   for (int f = 0; f < 6; f++)
      glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, GL_RGBA, s, s, 0,
                   GL_RGBA, GL_UNSIGNED_BYTE, buf);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAX_LEVEL, 0);
   sample(t, 1, face, s, px);
   for (int i = 0; i < s * s; i++)
      map[i] = px[4 * i];
}

/* the (level, texel) pairs a read value matches, as text */
static void
matches(const uint8_t *all, const int *ss, int levels, int face, int texels,
        const uint8_t *p, char *out, size_t len)
{
   int shown = 0;

   out[0] = 0;
   for (int l = 0; l < levels && shown < 3; l++)
      for (int i = 0; i < ss[l] * ss[l] && shown < 3; i++) {
         const uint8_t *q =
            all + ((size_t)(face * levels + l) * texels + i) * 4;

         if (memcmp(p, q, 4))
            continue;
         shown++;
         snprintf(out + strlen(out), len - strlen(out), "%sL%d texel %d",
                  shown > 1 ? " / " : "", l, i);
      }
   if (!shown)
      snprintf(out, len, "no level's texel");
}

static int
run(const struct form *f, int cube)
{
   int levels = 1, s0 = side, faces = cube ? 6 : 1, fails = 0;
   uint8_t px[PB * PB * 4];
   int ss[16];
   uint8_t *all;
   GLuint tc, ta, tm;

   for (int s = side; s > 1; s >>= 1)
      levels++;
   for (int l = 0, s = s0; l < levels; l++, s = s > 1 ? s / 2 : 1)
      ss[l] = s;
   all = calloc((size_t)faces * levels * PB * PB, 4);
   if (!all)
      return 1;
   glGenTextures(1, &tc);
   glGenTextures(1, &ta);
   glGenTextures(1, &tm);
   /* the face's pixel-to-texel map, from an exact format */
   if (cube)
      for (int l = 0; l < levels; l++)
         for (int face = 0; face < 6; face++)
            build_map(tm, face, ss[l], map[l][face]);
   else
      for (int l = 0; l < levels; l++)
         for (int face = 0; face < 1; face++)
            for (int i = 0; i < ss[l] * ss[l]; i++)
               map[l][0][i] = i;
   while (glGetError())
      ;
   upload_chain(tc, cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D, f, levels, s0,
                faces);
   if (glGetError()) {
      printf("%-9s %s %2dx%-3d not supported by the driver (GL error)\n",
             f->name, cube ? "cube" : "2D", s0, s0);
      glDeleteTextures(1, &tc);
      glDeleteTextures(1, &ta);
      glDeleteTextures(1, &tm);
      free(all);
      return 0;
   }
   printf("%-9s %s %2dx%d, %d levels, unpack align %d\n", f->name,
          cube ? "cube" : "2D", s0, s0, levels, align);
   /* what every level must return: the level alone */
   for (int l = 0; l < levels; l++) {
      upload_alone(ta, cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D, f, l, ss[l],
                   faces);
      for (int face = 0; face < faces; face++) {
         sample(ta, cube, face, ss[l], px);
         memcpy(all + ((size_t)(face * levels + l) * PB * PB) * 4, px,
                (size_t)ss[l] * ss[l] * 4);
      }
   }
   for (int l = 0; l < levels; l++) {
      int bad = 0, noverdict = 0;

      for (int face = 0; face < faces; face++) {
         const uint8_t *ref = all + ((size_t)(face * levels + l) * PB * PB) * 4;

         sample(tc, cube, face, ss[l], px);
         for (int i = 0; i < ss[l] * ss[l]; i++) {
            char what[128];
            uint8_t want[4];
            int have = expected(f, l, map[l][face][i], want);

            if (!have) {
               /* a quantised format: the level alone is the rule */
               if (!memcmp(px + 4 * i, ref + 4 * i, 4))
                  continue;
               noverdict++;
               bad++;
               matches(all, ss, levels, face, PB * PB, px + 4 * i, what,
                       sizeof what);
               if (bad <= 6)
                  printf("    %sface %d L%d pixel %d: %3d %3d %3d %3d want %3d"
                         " %3d %3d %3d (%s) -> %s\n",
                         cube ? "" : "2D ", face, l, i, px[4 * i],
                         px[4 * i + 1], px[4 * i + 2], px[4 * i + 3],
                         ref[4 * i], ref[4 * i + 1], ref[4 * i + 2],
                         ref[4 * i + 3], "alone", what);
               continue;
            }
            if (!memcmp(px + 4 * i, want, 4))
               continue;
            bad++;
            if (bad <= 6)
               printf("    %sface %d L%d pixel %d (texel %d): %3d %3d %3d %3d"
                      " want %3d %3d %3d %3d\n",
                      cube ? "" : "2D ", face, l, i,
                      map[l][face][i], px[4 * i], px[4 * i + 1],
                      px[4 * i + 2], px[4 * i + 3], want[0], want[1], want[2],
                      want[3]);
         }
      }
      if (ss[l] * ss[l] <= 16) {
         for (int face = 0; face < faces; face++) {
            int ch = f->kind == K_A8 ? 3 : 1;

            sample(tc, cube, face, ss[l], px);
            printf("  L%d %sface %d %dx%d read:", l, cube ? "" : "2D ", face,
                   ss[l], ss[l]);
            for (int i = 0; i < ss[l] * ss[l]; i++) {
               uint8_t want[4];
               int have = expected(f, l, map[l][face][i], want);

               printf(" %d", px[4 * i + ch]);
               if (have)
                  printf("/%d", want[ch]);
            }
            printf("\n");
         }
      }
      if (bad) {
         fails++;
         printf("  L%d (%dx%d, %d texels%s): FAIL %d%s\n", l, ss[l], ss[l],
                ss[l] * ss[l], cube ? " a face" : "", bad,
                noverdict ? " (against the level alone)" : "");
      } else {
         printf("  L%d (%dx%d, %d texels%s): ok\n", l, ss[l], ss[l],
                ss[l] * ss[l], cube ? " a face" : "");
      }
   }
   glDeleteTextures(1, &tc);
   glDeleteTextures(1, &ta);
   glDeleteTextures(1, &tm);
   free(all);
   return fails;
}

/* 1 byte a texel, the shapes whose source rows are shorter than 4 bytes */
static void
shapes(void)
{
   GLuint t;
   uint8_t px[PB * PB * 4];
   static const int sw[] = {2, 1, 2, 4}, sh[] = {1, 2, 2, 2};

   static const int als[] = {1, 2, 4, 8};

   glGenTextures(1, &t);
   for (unsigned ai = 0; ai < sizeof als / sizeof als[0]; ai++) {
      int a = als[ai];

      for (int k = 0; k < 4; k++) {
         uint8_t buf[16], want[16];
         int bad = 0;
         unsigned st = row_stride(sw[k], 1, a);

         glPixelStorei(GL_UNPACK_ALIGNMENT, a);
         memset(buf, 0, sizeof buf);
         for (int y = 0; y < sh[k]; y++)
            for (int x = 0; x < sw[k]; x++) {
               buf[y * st + x] = (uint8_t)(10 + y * sw[k] + x);
               want[y * sw[k] + x] = (uint8_t)(10 + y * sw[k] + x);
            }
         glBindTexture(GL_TEXTURE_2D, t);
         glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, sw[k], sh[k], 0,
                      GL_LUMINANCE, GL_UNSIGNED_BYTE, buf);
         glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
         glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
         sample_rect(t, sw[k], sh[k], px);
         for (int i = 0; i < sw[k] * sh[k]; i++)
            if (px[4 * i + 1] != want[i])
               bad++;
         printf("  L8 %dx%d unpack align %d: %d of %d texels wrong (read", sw[k],
                sh[k], a, bad, sw[k] * sh[k]);
         for (int i = 0; i < sw[k] * sh[k]; i++)
            printf(" %d", px[4 * i + 1]);
         printf(" want");
         for (int i = 0; i < sw[k] * sh[k]; i++)
            printf(" %d", want[i]);
         printf(")\n");
      }
   }
   glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
   glDeleteTextures(1, &t);
}

int
main(int argc, char **argv)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint major, minor, n;
   const char *pick = NULL;
   int do_shapes = 0, fails = 0, ran = 0;

   for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "2d"))
         only_2d = 1;
      else if (!strcmp(argv[i], "cube"))
         only_cube = 1;
      else if (!strcmp(argv[i], "-align4"))
         align = 4;
      else if (!strcmp(argv[i], "-shapes"))
         do_shapes = 1;
      else if (argv[i][0] >= '0' && argv[i][0] <= '9')
         side = atoi(argv[i]);
      else
         pick = argv[i];
   }
   if (side > PB || side < 2)
      return 2;
   if (!eglInitialize(d, &major, &minor)) {
      printf("no EGL\n");
      return 2;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   {
      EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                     EGL_SURFACE_TYPE,    EGL_PBUFFER_BIT,
                     EGL_NONE};
      EGLConfig c;
      EGLint pa[] = {EGL_WIDTH, PB, EGL_HEIGHT, PB, EGL_NONE};
      EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
      EGLSurface sf;
      EGLContext x;

      if (!eglChooseConfig(d, ca, &c, 1, &n) || n < 1) {
         printf("no config\n");
         return 2;
      }
      sf = eglCreatePbufferSurface(d, c, pa);
      x = eglCreateContext(d, c, EGL_NO_CONTEXT, xa);
      if (!eglMakeCurrent(d, sf, sf, x)) {
         printf("no context (%#x)\n", eglGetError());
         return 2;
      }
   }
   glDisable(GL_DEPTH_TEST);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, quad);
   glClearColor(0, 0, 1, 1);
   p2d_rgb = prog(vs_2d, fs2d_rgb);
   p2d_a = prog(vs_2d, fs2d_a);
   pcube_rgb = prog(vs_cube, fscube_rgb);
   pcube_a = prog(vs_cube, fscube_a);
   glActiveTexture(GL_TEXTURE0);
   printf("sgx_smallmip: every texel of every level against its own value\n");
   if (do_shapes) {
      shapes();
      return 0;
   }
   for (unsigned i = 0; i < sizeof forms / sizeof forms[0]; i++) {
      if (pick && strcmp(pick, forms[i].name))
         continue;
      ran++;
      if (!only_cube)
         fails += run(&forms[i], 0);
      if (!only_2d)
         fails += run(&forms[i], 1);
   }
   if (!ran) {
      printf("no such format; try");
      for (unsigned i = 0; i < sizeof forms / sizeof forms[0]; i++)
         printf(" %s", forms[i].name);
      printf("\n");
      return 2;
   }
   printf("sgx_smallmip: %d level%s wrong\n", fails, fails == 1 ? "" : "s");
   return fails ? 1 : 0;
}
