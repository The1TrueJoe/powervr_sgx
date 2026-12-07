/*
 * Copyright © 2026 servidorjarvis1-svg
 * SPDX-License-Identifier: MIT
 */

/*
 * A cube map sampled from the vertex shader with an explicit LOD
 * (textureCubeLod), and the filter the warm side of LOD 0 takes.
 *
 * dEQP-GLES2's vertex cube cases that fail on the SGX545 (with
 * SGX_DEBUG=hangabort,vtf,glsl130) are the ones whose min filter is a
 * mipmap one and whose mag filter is LINEAR: the magnification half of
 * the image (LOD < 0 in the reference) comes out as if the min filter
 * had been used.  This probe answers two questions:
 *
 *  1. Does a vertex shader's explicit LOD reach a cube sample?  A 16x16
 *     RGBA8 cube, level L one solid colour (red, green, blue, yellow,
 *     cyan), NEAREST_MIPMAP_NEAREST; the shader samples (0, 0, 1) at L
 *     and the colour read back names the level the TPU took.  Every
 *     pixel is the same colour (the direction is a uniform: all the
 *     quad's vertices sample the same point), so one readback says it.
 *
 *  2. At LOD < 0 (magnification) with MIN a mipmap filter and MAG
 *     LINEAR, does a cube take MAG?  A 16x16 level 0 split down the
 *     middle (red | blue) sampled at the seam (x = 0, s = 0.5): LINEAR
 *     gives (127, 0, 127), NEAREST one of the two halves.  A 2D texture
 *     with the same numbers is the control (its vertex case passes in
 *     dEQP).
 *
 *   sgx_vtfcubelod
 *
 * zig cc -target x86-linux-gnu.2.36 -isystem <root>/usr/include -o sgx_vtfcubelod
 * sgx_vtfcubelod.c <root>/usr/lib/i386-linux-gnu/libEGL.so.1
 * <root>/usr/lib/i386-linux-gnu/libGLESv2.so.2
 */
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 16
#define LEVELS 5

static const unsigned char lvl[LEVELS][3] = {{255, 0, 0},
                                             {0, 255, 0},
                                             {0, 0, 255},
                                             {255, 255, 0},
                                             {0, 255, 255}};
static const char *lvlname[LEVELS] = {"0 red", "1 green", "2 blue", "3 yellow",
                                      "4 cyan"};

static GLuint
prog(const char *vs, const char *fs)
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

/* the vertex shader every probe uses: one uniform direction, one LOD */
static const char *cube_vs =
   "attribute vec2 a; uniform samplerCube s; uniform vec3 d;"
   " uniform float lod; varying mediump vec4 c;\n"
   "void main(){ c = textureCubeLod(s, d, lod);"
   " gl_Position = vec4(a, 0.0, 1.0); }\n";
static const char *tex2d_vs =
   "attribute vec2 a; uniform sampler2D s; uniform vec2 d;"
   " uniform float lod; varying mediump vec4 c;\n"
   "void main(){ c = texture2DLod(s, d, lod);"
   " gl_Position = vec4(a, 0.0, 1.0); }\n";
static const char *fs =
   "varying mediump vec4 c;\nvoid main(){ gl_FragColor = c; }\n";

static void
draw(GLuint p, float lod, unsigned char px[4])
{
   glUseProgram(p);
   glUniform1i(glGetUniformLocation(p, "s"), 0);
   glUniform1f(glGetUniformLocation(p, "lod"), lod);
   glViewport(0, 0, W, W);
   glClearColor(0, 0, 0, 0);
   glClear(GL_COLOR_BUFFER_BIT);
   glDrawArrays(GL_TRIANGLES, 0, 6);
   glReadPixels(W / 2, W / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
}

/* a 16x16 cube whose levels 0..4 are the colours of lvl[] */
static GLuint
cube_levels(void)
{
   static unsigned char buf[W * W * 4];
   GLuint t;

   glGenTextures(1, &t);
   glBindTexture(GL_TEXTURE_CUBE_MAP, t);
   for (int l = 0; l < LEVELS; l++) {
      int sz = W >> l;

      for (int i = 0; i < sz * sz; i++) {
         memcpy(buf + 4 * i, lvl[(l + 0) % LEVELS], 3);
         buf[4 * i + 3] = 255;
      }
      for (int f = 0; f < 6; f++)
         glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, l, GL_RGBA, sz, sz,
                      0, GL_RGBA, GL_UNSIGNED_BYTE, buf);
   }
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER,
                   GL_NEAREST_MIPMAP_NEAREST);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   return t;
}

/* level 0 red | blue down the middle, levels 1..4 solid green; the same
 * data as a 2D texture too (out2d), for the control */
static GLuint
cube_seam(GLuint *out2d)
{
   static unsigned char buf[W * W * 4];
   GLuint t, t2;

   for (int y = 0; y < W; y++)
      for (int x = 0; x < W; x++) {
         unsigned char *p = buf + 4 * (y * W + x);

         p[0] = x < W / 2 ? 255 : 0;
         p[1] = 0;
         p[2] = x < W / 2 ? 0 : 255;
         p[3] = 255;
      }
   glGenTextures(1, &t);
   glBindTexture(GL_TEXTURE_CUBE_MAP, t);
   for (int f = 0; f < 6; f++)
      glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, GL_RGBA, W, W, 0,
                   GL_RGBA, GL_UNSIGNED_BYTE, buf);
   for (int l = 1, sz = W >> 1; l < LEVELS; l++, sz >>= 1) {
      for (int i = 0; i < sz * sz; i++) {
         buf[4 * i] = 0;
         buf[4 * i + 1] = 255;
         buf[4 * i + 2] = 0;
         buf[4 * i + 3] = 255;
      }
      for (int f = 0; f < 6; f++)
         glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, l, GL_RGBA, sz, sz,
                      0, GL_RGBA, GL_UNSIGNED_BYTE, buf);
   }
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER,
                   GL_NEAREST_MIPMAP_NEAREST);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

   /* the same as a 2D texture, level 0 only in colour, with mips */
   for (int y = 0; y < W; y++)
      for (int x = 0; x < W; x++) {
         unsigned char *p = buf + 4 * (y * W + x);

         p[0] = x < W / 2 ? 255 : 0;
         p[1] = 0;
         p[2] = x < W / 2 ? 0 : 255;
         p[3] = 255;
      }
   glGenTextures(1, &t2);
   glBindTexture(GL_TEXTURE_2D, t2);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, W, W, 0, GL_RGBA,
                GL_UNSIGNED_BYTE, buf);
   for (int l = 1, sz = W >> 1; l < LEVELS; l++, sz >>= 1) {
      for (int i = 0; i < sz * sz; i++) {
         buf[4 * i] = 0;
         buf[4 * i + 1] = 255;
         buf[4 * i + 2] = 0;
         buf[4 * i + 3] = 255;
      }
      glTexImage2D(GL_TEXTURE_2D, l, GL_RGBA, sz, sz, 0, GL_RGBA,
                   GL_UNSIGNED_BYTE, buf);
   }
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                   GL_NEAREST_MIPMAP_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
   *out2d = t2;
   return t;
}

/* 4. the same ladder on a 256 cube with the nine levels dEQP's
 * texturecubelod samples (LINEAR_MIPMAP_NEAREST, mag LINEAR): the colours are
 * one a level, so the colour read back names the level */
#define W6 32
#define BIG 256
#define BIGLEVELS 9
static GLuint
cube_big(void)
{
   static unsigned char buf[BIG * BIG * 4];
   GLuint t;

   glGenTextures(1, &t);
   glBindTexture(GL_TEXTURE_CUBE_MAP, t);
   for (int l = 0; l < BIGLEVELS; l++) {
      int sz = BIG >> l;

      for (int i = 0; i < sz * sz; i++) {
         buf[4 * i] = 8 + 27 * l;
         buf[4 * i + 1] = 255 - 27 * l;
         buf[4 * i + 2] = 4 + 13 * l;
         buf[4 * i + 3] = 255;
      }
      for (int f = 0; f < 6; f++)
         glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, l, GL_RGBA, sz, sz, 0,
                      GL_RGBA, GL_UNSIGNED_BYTE, buf);
   }
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER,
                   GL_LINEAR_MIPMAP_NEAREST);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
   return t;
}

/* 7. cross-face bleed at a high LOD: a 256 cube with nine levels, every
 * level of a face one solid colour (face i = a distinct one), sampled near
 * the +Z / +X border.  At level 8 a face is one texel, so a sample inside +Z
 * must be +Z's colour; a colour between the two faces' is the TPU taking the
 * neighbour in, which GLES 2.0's reference does not (it clamps at the face's
 * border: seamlessCubeMap is false for an ES2 context). */
static GLuint
cube_faces(void)
{
   static unsigned char buf[BIG * BIG * 4];
   static const unsigned char fc[6][3] = {{255, 0, 0},     {0, 255, 0},
                                          {0, 0, 255},     {255, 255, 0},
                                          {255, 255, 255}, {0, 0, 0}};
   GLuint t;

   glGenTextures(1, &t);
   glBindTexture(GL_TEXTURE_CUBE_MAP, t);
   for (int l = 0; l < BIGLEVELS; l++) {
      int sz = BIG >> l;

      for (int f = 0; f < 6; f++) {
         for (int i = 0; i < sz * sz; i++) {
            buf[4 * i] = fc[f][0];
            buf[4 * i + 1] = fc[f][1];
            buf[4 * i + 2] = fc[f][2];
            buf[4 * i + 3] = 255;
         }
         glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, l, GL_RGBA, sz, sz, 0,
                      GL_RGBA, GL_UNSIGNED_BYTE, buf);
      }
   }
   /* LINEAR in level (dEQP's sampler): at level 8 a face is one texel, so a
    * sample inside it must be that face's colour if the filter clamps at the
    * face's border, and a mix with the neighbour's if it does not */
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER,
                   GL_LINEAR_MIPMAP_NEAREST);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
   return t;
}

int
main(void)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint ca[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                  EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_NONE};
   EGLint pa[] = {EGL_WIDTH, W, EGL_HEIGHT, W, EGL_NONE};
   EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   EGLConfig c;
   EGLint n;
   static const float q[] = {-1, -1, 1, -1, -1, 1, -1, 1, 1, -1, 1, 1};
   unsigned char px[4];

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
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, q);
   glEnableVertexAttribArray(0);

   GLuint p = prog(cube_vs, fs), p2 = prog(tex2d_vs, fs);
   GLuint tc = cube_levels();
   GLuint t2d, ts = cube_seam(&t2d);
   GLuint lc = glGetUniformLocation(p, "d");
   GLuint l2 = glGetUniformLocation(p2, "d");
   static const struct {
      float lod;
      int level;
   } lad[] = {{0.0f, 0}, {0.5f, 1}, {1.0f, 1}, {1.5f, 2},
              {2.0f, 2}, {3.0f, 3}, {4.0f, 4}, {-1.0f, 0}};
   int fails = 0;

   printf("1. textureCubeLod in the vertex shader, 16x16 cube, one colour a"
          " level\n   (16x16 pixels, direction (0,0,1),"
          " NEAREST_MIPMAP_NEAREST)\n");
   glBindTexture(GL_TEXTURE_CUBE_MAP, tc);
   for (unsigned k = 0; k < sizeof(lad) / sizeof(lad[0]); k++) {
      int got = -1;

      glUseProgram(p);
      glUniform3f(lc, 0.0f, 0.0f, 1.0f);
      draw(p, lad[k].lod, px);
      for (int l = 0; l < LEVELS; l++)
         if (px[0] == lvl[l][0] && px[1] == lvl[l][1] && px[2] == lvl[l][2])
            got = l;
      printf("   L %4.1f: rgb %3d %3d %3d  level %d (%s)  expected %d  %s\n",
             lad[k].lod, px[0], px[1], px[2], got,
             got >= 0 ? lvlname[got] : "?", lad[k].level,
             got == lad[k].level ? "OK" : "FAIL");
      fails += got != lad[k].level;
   }

   printf("2. the seam at LOD < 0, MIN NEAREST_MIPMAP_NEAREST, MAG LINEAR\n"
          "   (red | blue at s = 0.5: LINEAR gives 128 0 128, NEAREST a"
          " half)\n");
   glBindTexture(GL_TEXTURE_CUBE_MAP, ts);
#define IS_LINEAR(p) ((p)[0] > 100 && (p)[2] > 100)
   draw(p, -2.0f, px);
   printf("   cube L -2.0: %3d %3d %3d  %s (mag: linear)\n", px[0], px[1],
          px[2], IS_LINEAR(px) ? "LINEAR" : "NEAREST");
   int cubemag = IS_LINEAR(px);
   draw(p, 0.3f, px);
   printf("   cube L  0.3: %3d %3d %3d  %s (level 0; ES2 rule: LINEAR)\n",
          px[0], px[1], px[2], IS_LINEAR(px) ? "LINEAR" : "NEAREST");
   int cube03 = IS_LINEAR(px);
   fails += !cube03;
   glBindTexture(GL_TEXTURE_2D, t2d);
   glUseProgram(p2);
   glUniform2f(l2, 0.5f, 0.5f);
   draw(p2, -0.5f, px);
   printf("   2D   L -0.5: %3d %3d %3d  %s (mag: linear, control)\n", px[0],
          px[1], px[2], IS_LINEAR(px) ? "LINEAR" : "NEAREST");
   int twodmag = IS_LINEAR(px);
   fails += !cubemag;
   printf("   cube magnification takes the mag filter: %s (2D: %s)\n",
          cubemag ? "yes" : "NO", twodmag ? "yes" : "NO");

   /* the LOD range the magnification rule covers: the seam texture's level
    * 0 is red | blue (a LINEAR sample at s = 0.5 blends them, a NEAREST one
    * takes a half) and its deeper levels are green (so the colour also says
    * which level was taken) */
   static const float sweep[] = {-0.1f, 0.0f, 0.3f, 0.49f, 0.51f, 0.9f, 1.5f};
   static const int want[] = {1, 1, 1, 1, 0, 0, 0}; /* LINEAR? (GLES2: LOD <= 0.5) */

   printf("3. the seam with an explicit LOD (MIN NEAREST_MIPMAP_NEAREST, MAG"
          " LINEAR):\n   GLES 2.0 magnifies up to LOD 0.5, minifies above\n");
   for (unsigned k = 0; k < sizeof(sweep) / sizeof(sweep[0]); k++) {
      glBindTexture(GL_TEXTURE_CUBE_MAP, ts);
      draw(p, sweep[k], px);
      int lin = IS_LINEAR(px), green = px[1] > 100;

      printf("   L %5.2f: rgb %3d %3d %3d  level %s filter %s  expected %s"
             "  %s\n", sweep[k], px[0], px[1], px[2],
             green ? "1+" : "0", lin ? "LINEAR" : "NEAREST",
             want[k] ? "LINEAR" : "NEAREST", lin == want[k] ? "OK" : "FAIL");
      fails += lin != want[k];
   }

   /* 4. a 256 cube with nine levels, one colour a level, sampled at each
    * level's LOD (the dEQP texturecubelod texture and sampler) */
   GLuint tb = cube_big();

   printf("4. a 256 cube, nine levels, one colour a level"
          " (LINEAR_MIPMAP_NEAREST, mag LINEAR)\n");
   glBindTexture(GL_TEXTURE_CUBE_MAP, tb);
   glUseProgram(p);
   glUniform3f(lc, 0.0f, 0.0f, 1.0f);
   for (int l = 0; l < BIGLEVELS; l++) {
      int got = -1, wr = 8 + 27 * l, wg = 255 - 27 * l, wb = 4 + 13 * l;

      draw(p, (float)l, px);
      for (int k = 0; k < BIGLEVELS; k++)
         if (abs(px[0] - (8 + 27 * k)) <= 2 && abs(px[1] - (255 - 27 * k)) <= 2 &&
             abs(px[2] - (4 + 13 * k)) <= 2)
            got = k;
      printf("   L %d: rgb %3d %3d %3d  level %d (want %d: %3d %3d %3d)  %s\n",
             l, px[0], px[1], px[2], got, l, wr, wg, wb,
             got == l ? "OK" : "FAIL");
      fails += got != l;
   }

   /* The level: ES 2.0 3.7.7 clamps floor(lod + 0.5) and so does the TPU;
    * dEQP's reference takes ceil(lod + 0.5) - 1, which is the same value
    * except at an exact .5, where it takes one level less (the two .5 rows
    * below print the TPU's and the ceiling's). */
   static const struct {
      float lod;
      int level;
   } half[] = {{0.4f, 0}, {0.6f, 1}, {1.4f, 1}, {1.6f, 2}, {2.5f, 3},
               {3.4f, 3}, {5.5f, 6}, {7.6f, 8}, {8.4f, 8}, {-0.5f, 0}};

   printf("5. the level a fractional LOD takes (same cube, floor(lod + 0.5);"
          " dEQP's reference takes one less at an exact .5)\n");
   for (unsigned k = 0; k < sizeof(half) / sizeof(half[0]); k++) {
      int got = -1;

      draw(p, half[k].lod, px);
      for (int j = 0; j < BIGLEVELS; j++)
         if (abs(px[0] - (8 + 27 * j)) <= 2 && abs(px[1] - (255 - 27 * j)) <= 2 &&
             abs(px[2] - (4 + 13 * j)) <= 2)
            got = j;
      printf("   L %4.1f: rgb %3d %3d %3d  level %d  want %d  %s\n",
             half[k].lod, px[0], px[1], px[2], got, half[k].level,
             got == half[k].level ? "OK" : "FAIL");
      fails += got != half[k].level;
   }

   /* 7. cross-face bleed at a high LOD (NEAREST in level) */
   static const struct {
      float x, y, z;
      const char *what;
      int face; /* -1: the tie, either */
   } dirs[] = {{0.0f, 0.0f, 1.0f, "+Z centre", 4},
               {0.98f, 0.0f, 1.0f, "+Z, 2% from +X", 4},
               {0.999f, 0.0f, 1.0f, "+Z, at the +X border", 4},
               {1.0f, 0.0f, 1.0f, "the +Z/+X tie", -1},
               {1.02f, 0.0f, 1.0f, "+X, 2% in", 0}};
   static const unsigned char fcol[6][3] = {{255, 0, 0}, {0, 255, 0},
                                            {0, 0, 255}, {255, 255, 0},
                                            {255, 255, 255}, {0, 0, 0}};
   GLuint tf = cube_faces();

   printf("7. a 256 cube, nine levels, one colour a face, at LOD 8"
          " (LINEAR in level)\n");
   glBindTexture(GL_TEXTURE_CUBE_MAP, tf);
   glUseProgram(p);
   for (unsigned k = 0; k < sizeof(dirs) / sizeof(dirs[0]); k++) {
      int got = -1;

      glUniform3f(lc, dirs[k].x, dirs[k].y, dirs[k].z);
      draw(p, 8.0f, px);
      for (int f = 0; f < 6; f++)
         if (px[0] == fcol[f][0] && px[1] == fcol[f][1] && px[2] == fcol[f][2])
            got = f;
      printf("   %-22s dir (%5.3f %4.1f %5.3f): rgb %3d %3d %3d  %s\n",
             dirs[k].what, dirs[k].x, dirs[k].y, dirs[k].z, px[0], px[1],
             px[2],
             got >= 0 ? "the face itself" : "a mix of the two faces");
      /* (a blend of two faces' colours is the TPU filtering across the
       * face's border, which GLES 2.0 leaves undefined and dEQP's reference
       * does not do: it clamps at the face.  Reported, not asserted) */
   }

   GLenum e = glGetError();
   printf("GL error 0x%x\nresult: %d failed\n", e,
          fails + (e != GL_NO_ERROR));
   return fails || e != GL_NO_ERROR;
}
