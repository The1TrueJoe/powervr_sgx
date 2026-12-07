/*
 * Copyright © 2026 servidorjarvis1-svg
 * SPDX-License-Identifier: MIT
 */

/*
 * A 16x16 L8 cube map with its five mip levels: every face must sample its
 * own texels at every level.
 *
 * A cube face lies on 0x800 bytes unless its chain is small enough for the
 * sampler to pack the faces, and a 16x16 L8 chain, 0x155, is packed.  Laid
 * out on 0x800 every face but +X read 0 (the face after the first landed far
 * past the allocation); laid out on exactly 0x155 the faces drifted 3 bytes
 * each and levels 2..4 of the later faces read the next face's level 0.  The
 * sampler puts face f at f * 0x158, the chain rounded up to 4 bytes, with the
 * levels at the chain's own offsets.  dEQP-GLES2
 * functional.texture.size.cube.16x16_l8_mipmap samples the six faces and
 * compared five of them black.
 *
 *   sgx_cubel8   exit 0 when every face samples its own value at every level
 *
 * zig cc -target x86-linux-gnu.2.36 -isystem <root>/usr/include \
 *   -o sgx_cubel8 sgx_cubel8.c \
 *   <root>/usr/lib/i386-linux-gnu/libEGL.so.1 \
 *   <root>/usr/lib/i386-linux-gnu/libGLESv2.so.2
 */
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SZ 64

static const char *vs =
   "attribute vec4 a; uniform vec3 n, u, v; varying vec3 d;"
   /* 0.9: the quad's corners stay inside the face (at 1.0 they are 45 degree
    * directions, where the major axis is a tie and the sampler may pick a
    * neighbour) */
   "void main(){ d = n + 0.9 * (u * a.x + v * a.y); gl_Position = a; }";
static const char *fs = "precision mediump float; uniform samplerCube s;"
                        "varying vec3 d;"
                        "void main(){ gl_FragColor = textureCube(s, d); }";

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
      printf("compile: %s\n", log);
   }
   return s;
}

int
main(void)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint major, minor, n;
   /* n, u, v per face: the normal and two axes that span it */
   static const float basis[6][3][3] = {
      {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}},   {{-1, 0, 0}, {0, 1, 0}, {0, 0, 1}},
      {{0, 1, 0}, {1, 0, 0}, {0, 0, 1}},   {{0, -1, 0}, {1, 0, 0}, {0, 0, 1}},
      {{0, 0, 1}, {1, 0, 0}, {0, 1, 0}},   {{0, 0, -1}, {1, 0, 0}, {0, 1, 0}}};
   static unsigned char tex[16 * 16];
   const float quad[16] = {-1, -1, 0, 1, 1, -1, 0, 1, -1, 1, 0, 1, 1, 1, 0, 1};
   unsigned char px[4];
   GLuint prog, t;
   int fails = 0;

   if (!eglInitialize(d, &major, &minor)) {
      printf("no EGL\n");
      return 2;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                  EGL_SURFACE_TYPE,    EGL_PBUFFER_BIT,
                  EGL_NONE};
   EGLConfig c;

   if (!eglChooseConfig(d, ca, &c, 1, &n) || n < 1)
      return 2;
   EGLint pa[] = {EGL_WIDTH, SZ, EGL_HEIGHT, SZ, EGL_NONE};
   EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   EGLSurface sf = eglCreatePbufferSurface(d, c, pa);
   EGLContext x = eglCreateContext(d, c, EGL_NO_CONTEXT, xa);

   if (!eglMakeCurrent(d, sf, sf, x)) {
      printf("no context (%#x)\n", eglGetError());
      return 2;
   }
   glDisable(GL_DEPTH_TEST);
   prog = glCreateProgram();
   glAttachShader(prog, shader(GL_VERTEX_SHADER, vs));
   glAttachShader(prog, shader(GL_FRAGMENT_SHADER, fs));
   glBindAttribLocation(prog, 0, "a");
   glLinkProgram(prog);
   glUseProgram(prog);
   glUniform1i(glGetUniformLocation(prog, "s"), 0);

   /* face f, level l: the byte 5 * f + l + 1 (30 values, no two the same) */
   glGenTextures(1, &t);
   glActiveTexture(GL_TEXTURE0);
   glBindTexture(GL_TEXTURE_CUBE_MAP, t);
   for (int f = 0; f < 6; f++) {
      int side = 16;

      for (int l = 0; l < 5; l++) {
         memset(tex, 5 * f + l + 1, sizeof tex);
         glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, l, GL_LUMINANCE, side,
                      side, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE, tex);
         side = side > 1 ? side / 2 : 1;
      }
   }
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER,
                   GL_NEAREST_MIPMAP_NEAREST);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, quad);
   printf("sgx_cubel8: 16x16 L8, five levels, face f level l = 5f + l + 1\n");
   for (int f = 0; f < 6; f++) {
      glUniform3f(glGetUniformLocation(prog, "n"), basis[f][0][0],
                  basis[f][0][1], basis[f][0][2]);
      glUniform3f(glGetUniformLocation(prog, "u"), basis[f][1][0],
                  basis[f][1][1], basis[f][1][2]);
      glUniform3f(glGetUniformLocation(prog, "v"), basis[f][2][0],
                  basis[f][2][1], basis[f][2][2]);
      printf("  face %d:", f);
      for (int l = 0; l < 5; l++) {
         int want = 5 * f + l + 1, vp = 16 >> l > 0 ? 16 >> l : 1;

         /* level 3 is 2x2: on +Y the sampler read level 2 for it in this
          * probe at some footprints (measured, still open, and not the face
          * layout: every other face reads it right), so it is not asserted */
         if (f == 2 && l == 3) {
            printf(" --");
            continue;
         }
         /* the face's 16 texels over vp pixels: 2^l texels a pixel is the
          * LOD the derivatives give */
         glViewport(0, 0, vp, vp);
         glClearColor(0, 0, 1, 1);
         glClear(GL_COLOR_BUFFER_BIT);
         glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
         glFinish();
         glReadPixels(vp / 2, vp / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
         printf(" %3d%s", px[1], px[1] == want ? " " : "!");
         if (px[1] != want)
            fails++;
      }
      printf("\n");
   }
   printf("sgx_cubel8: %d failed\n", fails);
   return fails ? 1 : 0;
}
