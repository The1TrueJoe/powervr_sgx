/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * Seamless cube maps (docs/GL3.md H8): an ES 3.0 context filters a cube map
 * across its faces, an ES 2.0 one within a face.
 *
 * A 16x16 RGBA8 cube with mipmaps, each face one colour (+X red, -Z blue,
 * the others black), LINEAR_MIPMAP_LINEAR and LINEAR. One pixel samples +X
 * a quarter texel from its edge with -Z, LOD 0:
 *  - ES 3.0: a quarter of -Z's texels, blue about 64;
 *  - ES 2.0: +X's alone, blue 0.
 * Then a cube-heavy draw for the cost: a 256x256 target, four textureCube a
 * pixel at LOD about 1.5, 100 draws blended (each one shaded), ms a draw.
 *
 *   EGL_PLATFORM=surfaceless SGX_DEBUG=glsl130,ubo,xfb sgx_cubeseam   (ES 3.0)
 *   EGL_PLATFORM=surfaceless sgx_cubeseam                             (ES 2.0)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>

#define W 256
#define H 256
#define S 16

static GLuint
program(const char *vs, const char *fs)
{
   GLuint p = glCreateProgram();
   const char *src[2] = {vs, fs};
   GLenum type[2] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER};

   for (int i = 0; i < 2; i++) {
      GLuint s = glCreateShader(type[i]);
      GLint ok = 0;

      glShaderSource(s, 1, &src[i], NULL);
      glCompileShader(s);
      glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
      if (!ok) {
         char log[512];
         glGetShaderInfoLog(s, sizeof(log), NULL, log);
         printf("shader: %s\n", log);
         exit(1);
      }
      glAttachShader(p, s);
   }
   glBindAttribLocation(p, 0, "pos");
   glLinkProgram(p);
   return p;
}

static const char *vs_src =
   "attribute vec2 pos;\n"
   "varying vec2 v;\n"
   "void main() { v = pos; gl_Position = vec4(pos, 0.0, 1.0); }\n";

/* one direction for the whole quad: +X, s = 0.984 (a quarter texel of the
 * 16 from the -Z edge), t = 0.5 */
static const char *fs_edge =
   "precision highp float;\n"
   "uniform samplerCube s;\n"
   "void main() { gl_FragColor = textureCube(s, vec3(1.0, 0.0, -0.96875)); }\n";

/* four samples a pixel, the direction sweeping the cube, LOD about 1.5 */
static const char *fs_heavy =
   "precision highp float;\n"
   "uniform samplerCube s;\n"
   "varying vec2 v;\n"
   "void main() {\n"
   "  vec3 d = vec3(1.0, v * 2.5);\n"
   "  gl_FragColor = 0.25 * (textureCube(s, d) + textureCube(s, d.zxy) +\n"
   "                         textureCube(s, -d) + textureCube(s, d.yzx));\n"
   "}\n";

static double
now_ms(void)
{
   struct timespec t;

   clock_gettime(CLOCK_MONOTONIC, &t);
   return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

int
main(void)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint maj, min, n = 0;
   EGLConfig cfg;

   if (!eglInitialize(d, &maj, &min)) {
      printf("eglInitialize failed\n");
      return 1;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   /* (a surfaceless display has no window surface) */
   const EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                        EGL_SURFACE_TYPE, 0, EGL_NONE};
   eglChooseConfig(d, ca, &cfg, 1, &n);
   const EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   EGLContext c = eglCreateContext(d, cfg, EGL_NO_CONTEXT, xa);
   if (c == EGL_NO_CONTEXT || !eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, c)) {
      printf("no context 0x%x\n", eglGetError());
      return 1;
   }
   const char *ver = (const char *)glGetString(GL_VERSION);
   int es3 = strstr(ver, "ES 3") != NULL;
   printf("%s\n", ver);

   GLuint fb, ct, tex;
   glGenTextures(1, &ct);
   glBindTexture(GL_TEXTURE_2D, ct);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                NULL);
   glGenFramebuffers(1, &fb);
   glBindFramebuffer(GL_FRAMEBUFFER, fb);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                          ct, 0);

   /* the cube: +X red, -Z blue, the rest black, every level */
   glGenTextures(1, &tex);
   glBindTexture(GL_TEXTURE_CUBE_MAP, tex);
   for (int f = 0; f < 6; f++) {
      for (int l = 0, sz = S; sz; l++, sz >>= 1) {
         unsigned char *px = calloc(sz * sz, 4);
         for (int i = 0; i < sz * sz; i++) {
            px[4 * i + 0] = f == 0 ? 255 : 0;
            px[4 * i + 2] = f == 5 ? 255 : 0;
            px[4 * i + 3] = 255;
         }
         glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, l, GL_RGBA, sz, sz,
                      0, GL_RGBA, GL_UNSIGNED_BYTE, px);
         free(px);
      }
   }
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER,
                   GL_LINEAR_MIPMAP_LINEAR);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

   static const float quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
   glEnableVertexAttribArray(0);
   glViewport(0, 0, W, H);

   /* the edge sample */
   int fails = 0;
   glUseProgram(program(vs_src, fs_edge));
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   unsigned char p[4];
   glReadPixels(W / 2, H / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, p);
   int seam = p[2] >= 40 && p[2] <= 90 && p[0] >= 160;
   int flat = p[2] <= 8 && p[0] >= 240;
   int ok = es3 ? seam : flat;
   printf("edge texel %3u %3u %3u %3u: %s (%s)\n", p[0], p[1], p[2], p[3],
          seam ? "across the edge" : flat ? "within the face" : "neither",
          ok ? "OK" : "FAIL");
   fails += !ok;

   /* the cost */
   glUseProgram(program(vs_src, fs_heavy));
   /* (blended: hidden surface removal would shade the last quad alone) */
   glEnable(GL_BLEND);
   glBlendFunc(GL_ONE, GL_ONE);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   glFinish();
   double t0 = now_ms();
   for (int i = 0; i < 100; i++)
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   glFinish();
   printf("heavy: %.2f ms a draw (%dx%d, 4 cube samples a pixel)\n",
          (now_ms() - t0) / 100, W, H);
   printf("GL error 0x%x\nresult: %d failed\n", glGetError(), fails);
   return fails != 0;
}
