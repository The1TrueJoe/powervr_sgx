/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * The mip level a cube read picks near each face's corners.  A 64 x 64 cube,
 * every level one solid color on all six faces, NEAREST_MIPMAP_NEAREST and
 * CLAMP_TO_EDGE (dEQP's mipmap read-back).  Each face is drawn as a quad over a
 * V x V viewport whose corners are the face's corners, so every pixel center
 * samples a texel center of level log2(64 / V); the viewport sits at an x and
 * y offset of 0 or 1 pixel, so the 2 x 2 quads straddle its edges differently.
 * For each face, size and offset it prints the level read at every pixel (a
 * digit, top row first), and the pixels whose level is not the expected one.
 * GLES2.
 *
 *   sgx_cubecorner [PPM]      PPM: the last face drawn, its whole frame, top row first
 *
 * PC, over the emulator:   cc -o sgx_cubecorner sgx_cubecorner.c -lEGL -lGLESv2
 *   LD_PRELOAD=libfakegpu-emu.so EGL_PLATFORM=surfaceless ./sgx_cubecorner
 * Tablet (armhf, the musl libraries):  zig cc -target arm-linux-musleabihf
 *   -mcpu=cortex_a8 -I<install>/include -o sgx_cubecorner sgx_cubecorner.c
 *   <install>/lib/libEGL.so.1.0.0 <install>/lib/libGLESv2.so.2.0.0
 */
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FRAME_PX     64
#define TEX_PX       64
#define LEVELS       7         /* 64 down to 1 */
#define FACES        6
#define RGBA_BYTES   4
#define CORNERS      4
#define OFFSETS      2         /* the viewport at 0 or 1 pixel in x and in y */
#define VIEW_ORIGIN  8         /* the viewport's position before its offset */
#define LEVEL_NONE   '?'
#define PPM_MAXVAL   255

/* one color a level, far apart in every channel's top bit */
static const unsigned char col[LEVELS][3] = {{255, 0, 0}, {0, 255, 0}, {0, 0, 255},
                                             {255, 255, 0}, {0, 255, 255},
                                             {255, 0, 255}, {255, 255, 255}};
static const char *face_name[FACES] = {"+X", "-X", "+Y", "-Y", "+Z", "-Z"};
static const int sizes[] = {8, 16, 4};
#define SIZES (sizeof(sizes) / sizeof(sizes[0]))

/* GL's face table (ES 2.0 table 3.21) run backwards: the direction at face coordinates s, t */
static void
face_dir(int f, float s, float t, float d[3])
{
   switch (f) {
   case 0: d[0] = 1;  d[1] = -t; d[2] = -s; break;
   case 1: d[0] = -1; d[1] = -t; d[2] = s;  break;
   case 2: d[0] = s;  d[1] = 1;  d[2] = t;  break;
   case 3: d[0] = s;  d[1] = -1; d[2] = -t; break;
   case 4: d[0] = s;  d[1] = -t; d[2] = 1;  break;
   default: d[0] = -s; d[1] = -t; d[2] = -1; break;
   }
}

static GLuint
program(void)
{
   const char *vs = "attribute vec2 a; attribute vec3 b; varying vec3 d;\n"
                    "void main(){ d = b; gl_Position = vec4(a, 0.0, 1.0); }\n";
   const char *fs = "precision mediump float; uniform samplerCube s; varying vec3 d;\n"
                    "void main(){ gl_FragColor = textureCube(s, d); }\n";
   const char *src[2] = {vs, fs};
   GLenum ty[2] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER};
   GLuint p = glCreateProgram();

   for (int i = 0; i < 2; i++) {
      GLuint sh = glCreateShader(ty[i]);
      GLint ok;

      glShaderSource(sh, 1, &src[i], NULL);
      glCompileShader(sh);
      glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
      if (!ok) {
         char l[1024];

         glGetShaderInfoLog(sh, sizeof l, NULL, l);
         printf("compile: %s\n", l);
      }
      glAttachShader(p, sh);
   }
   glBindAttribLocation(p, 0, "a");
   glBindAttribLocation(p, 1, "b");
   glLinkProgram(p);
   return p;
}

static char
level_of(const unsigned char *px)
{
   for (int l = 0; l < LEVELS; l++)
      if ((px[0] >= 128) == (col[l][0] >= 128) && (px[1] >= 128) == (col[l][1] >= 128) &&
          (px[2] >= 128) == (col[l][2] >= 128))
         return (char)('0' + l);
   return LEVEL_NONE;
}

static int
log2i(int n)
{
   int l = 0;

   while ((1 << (l + 1)) <= n)
      l++;
   return l;
}

int
main(int argc, char **argv)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint ca[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                  EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_NONE};
   EGLint pa[] = {EGL_WIDTH, FRAME_PX, EGL_HEIGHT, FRAME_PX, EGL_NONE};
   EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   EGLConfig c;
   EGLint n;
   static unsigned char buf[TEX_PX * TEX_PX * RGBA_BYTES];
   static unsigned char px[FRAME_PX * FRAME_PX * RGBA_BYTES];
   unsigned views = 0, off_level = 0;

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

   GLuint t;
   glGenTextures(1, &t);
   glBindTexture(GL_TEXTURE_CUBE_MAP, t);
   for (int l = 0; l < LEVELS; l++) {
      int sz = TEX_PX >> l;

      for (int i = 0; i < sz * sz; i++) {
         memcpy(buf + RGBA_BYTES * i, col[l], 3);
         buf[RGBA_BYTES * i + 3] = 255;
      }
      for (int f = 0; f < FACES; f++)
         glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, l, GL_RGBA, sz, sz, 0, GL_RGBA,
                      GL_UNSIGNED_BYTE, buf);
   }
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

   GLuint p = program();
   glUseProgram(p);
   glUniform1i(glGetUniformLocation(p, "s"), 0);
   /* the quad as a strip: (-1,-1) (1,-1) (-1,1) (1,1); s along x, t along y as GL's window has them */
   static const float q[CORNERS * 2] = {-1, -1, 1, -1, -1, 1, 1, 1};
   float dir[CORNERS * 3];
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, q);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 0, dir);
   glEnableVertexAttribArray(1);

   for (unsigned si = 0; si < SIZES; si++) {
      int v = sizes[si], want = log2i(TEX_PX / v);

      for (int oy = 0; oy < OFFSETS; oy++)
         for (int ox = 0; ox < OFFSETS; ox++)
            for (int f = 0; f < FACES; f++) {
               int vx = VIEW_ORIGIN + ox, vy = VIEW_ORIGIN + oy, bad = 0;
               char row[FRAME_PX + 1];

               for (int k = 0; k < CORNERS; k++)
                  face_dir(f, q[2 * k], q[2 * k + 1], &dir[3 * k]);
               glViewport(vx, vy, v, v);
               glClearColor(0, 0, 0, 1);
               glClear(GL_COLOR_BUFFER_BIT);
               glDrawArrays(GL_TRIANGLE_STRIP, 0, CORNERS);
               glReadPixels(0, 0, FRAME_PX, FRAME_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);
               printf("== face %s size %d offset %d,%d (level %d expected)\n", face_name[f], v, ox,
                      oy, want);
               for (int yy = v - 1; yy >= 0; yy--) {
                  for (int xx = 0; xx < v; xx++) {
                     char l = level_of(&px[RGBA_BYTES * ((vy + yy) * FRAME_PX + vx + xx)]);

                     row[xx] = l;
                     if (l != '0' + want) {
                        bad++;
                     }
                  }
                  row[v] = 0;
                  printf("   %s\n", row);
               }
               for (int yy = 0; yy < v; yy++)
                  for (int xx = 0; xx < v; xx++) {
                     char l = level_of(&px[RGBA_BYTES * ((vy + yy) * FRAME_PX + vx + xx)]);

                     if (l != '0' + want)
                        printf("   OFF x %d y %d (GL, from the viewport's lower left): level %c\n",
                               xx, yy, l);
                  }
               views++;
               off_level += bad != 0;
            }
   }
   printf("views %u, with a pixel off its level %u\n", views, off_level);

   if (argc > 1) {
      FILE *fp = fopen(argv[1], "wb");

      if (fp) {
         fprintf(fp, "P6\n%d %d\n%d\n", FRAME_PX, FRAME_PX, PPM_MAXVAL);
         for (int yy = FRAME_PX - 1; yy >= 0; yy--)
            for (int xx = 0; xx < FRAME_PX; xx++)
               fwrite(&px[RGBA_BYTES * (yy * FRAME_PX + xx)], 1, 3, fp);
         fclose(fp);
      }
   }
   GLenum e = glGetError();
   printf("GL error 0x%x\n", e);
   return e != GL_NO_ERROR;
}
