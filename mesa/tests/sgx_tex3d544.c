/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 *
 * 3D textures too large for one image of the SGX544's sampler, which are on several pages
 * (sgx544_tex_slice_grid). Every texel's color says where it is, and a pixel program compares what
 * it reads with that:
 *
 *   sgx_tex3d544 [W H D [LEVELS]]   (256 256 256, all levels)
 */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SIDE       256 /* the target's */
#define BYTES      4
#define DEFAULT_N  256
#define GREEN      0xff00ff00u
#define LOG_BYTES  2000
#define SRC_BYTES  3000

static const char vs[] = "#version 300 es\nin vec4 p;\nvoid main() { gl_Position = p; }\n";

/* what every program has: the size of the level read and a texel's color */
static const char head[] =
   "#version 300 es\n"
   "precision highp float; precision highp int; precision highp sampler3D;\n"
   "uniform sampler3D t; uniform ivec3 n; uniform int lod; uniform float z;\n"
   "out vec4 c;\n"
   "vec4 texel(ivec3 p) { return vec4(p.x & 255, p.y & 255, p.z & 255, 16 * lod + 7) / 255.0; }\n"
   "bool same(vec4 a, vec4 b, float e) { return all(lessThan(abs(a - b), vec4(e / 255.0))); }\n"
   "void main() {\n"
   "   ivec2 at = ivec2(gl_FragCoord.xy);\n"
   "   ivec3 p;\n";
static const char tail[] = "   c = ok ? vec4(0, 1, 0, 1) : vec4(1, 0, 0, 1);\n}\n";

static const struct {
   const char *name, *body;
   GLenum filter;
} form[] = {
   {"fetch, a slice a pixel",
    "   p = ivec3(at.x * 7, at.y, at.x + at.y * 3 + int(z)) % n;\n"
    "   bool ok = same(texelFetch(t, p, lod), texel(p), 0.5);\n", GL_NEAREST},
   {"nearest, one slice",
    "   p = ivec3(at, int(z)) % n;\n"
    "   bool ok = same(textureLod(t, (vec3(p) + 0.5) / vec3(n), float(lod)), texel(p), 0.5);\n",
    GL_NEAREST},
   {"nearest, a slice a pixel",
    "   p = ivec3(at.y, at.x, at.x * 5 + at.y + int(z)) % n;\n"
    "   bool ok = same(textureLod(t, (vec3(p) + 0.5) / vec3(n), float(lod)), texel(p), 0.5);\n",
    GL_NEAREST},
   /* half way to the next slice: the mean of the two */
   {"linear, two slices",
    "   p = ivec3(at, at.x + int(z)) % n; p.z = min(p.z, max(n.z - 2, 0));\n"
    "   vec4 want = texel(p); if (n.z > 1) want.b += 0.5 / 255.0;\n"
    "   bool ok = same(textureLod(t, (vec3(p) + vec3(0.5, 0.5, n.z > 1 ? 1.0 : 0.5)) / vec3(n), float(lod)),"
    " want, 1.5);\n", GL_LINEAR},
};

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = glCreateShader(type);
   GLint ok;
   char log[LOG_BYTES];

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      glGetShaderInfoLog(s, sizeof(log), NULL, log);
      printf("FAIL compile: %s\n", log);
      exit(1);
   }
   return s;
}

static int
max2(int a, int b)
{
   return a > b ? a : b;
}

int
main(int argc, char **argv)
{
   int n[3] = {DEFAULT_N, DEFAULT_N, DEFAULT_N}, levels = 0, bad = 0;
   GLint limit = 0;
   GLuint tex, rb, fb;
   static uint32_t px[SIDE * SIDE];
   static const EGLint ctx_attr[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE};
   static const float tri[] = {-1, -1, 0, 1, 3, -1, 0, 1, -1, 3, 0, 1};
   EGLDisplay d = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
   EGLConfig cfg;
   EGLint got;

   for (int i = 0; i < 3 && argc > i + 1; i++)
      n[i] = atoi(argv[i + 1]);
   for (int m = max2(n[0], max2(n[1], n[2])); m; m >>= 1)
      levels++;
   if (argc > 4)
      levels = atoi(argv[4]);
   if (!eglInitialize(d, NULL, NULL) || !eglBindAPI(EGL_OPENGL_ES_API) ||
       !eglChooseConfig(d, (EGLint[]){EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, 0, EGL_NONE},
                        &cfg, 1, &got) || !got)
      return printf("FAIL EGL\n"), 1;
   EGLContext c = eglCreateContext(d, cfg, EGL_NO_CONTEXT, ctx_attr);
   if (!c || !eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, c))
      return printf("FAIL context\n"), 1;
   glGetIntegerv(GL_MAX_3D_TEXTURE_SIZE, &limit);
   printf("GL_MAX_3D_TEXTURE_SIZE %d, texture %d x %d x %d, %d levels\n", limit, n[0], n[1], n[2], levels);

   glGenRenderbuffers(1, &rb);
   glBindRenderbuffer(GL_RENDERBUFFER, rb);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, SIDE, SIDE);
   glGenFramebuffers(1, &fb);
   glBindFramebuffer(GL_FRAMEBUFFER, fb);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
   glViewport(0, 0, SIDE, SIDE);

   glGenTextures(1, &tex);
   glBindTexture(GL_TEXTURE_3D, tex);
   glTexStorage3D(GL_TEXTURE_3D, levels, GL_RGBA8, n[0], n[1], n[2]);
   if (glGetError())
      return printf("FAIL no storage\n"), 1;
   uint8_t *slice = malloc((size_t)n[0] * n[1] * BYTES);
   for (int l = 0; l < levels; l++) {
      const int w = max2(n[0] >> l, 1), h = max2(n[1] >> l, 1), depth = max2(n[2] >> l, 1);

      for (int z = 0; z < depth; z++) {
         for (int i = 0; i < w * h; i++) {
            slice[i * BYTES + 0] = i % w;
            slice[i * BYTES + 1] = i / w;
            slice[i * BYTES + 2] = z;
            slice[i * BYTES + 3] = 16 * l + 7;
         }
         glTexSubImage3D(GL_TEXTURE_3D, l, 0, 0, z, w, h, 1, GL_RGBA, GL_UNSIGNED_BYTE, slice);
      }
   }
   free(slice);
   if (glGetError())
      return printf("FAIL the upload\n"), 1;
   glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, tri);

   for (unsigned f = 0; f < sizeof(form) / sizeof(form[0]); f++) {
      char fs[SRC_BYTES], log[LOG_BYTES];
      GLuint p = glCreateProgram();
      GLint ok;
      int wrong = 0;

      snprintf(fs, sizeof(fs), "%s%s%s", head, form[f].body, tail);
      glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
      glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
      glBindAttribLocation(p, 0, "p");
      glLinkProgram(p);
      glGetProgramiv(p, GL_LINK_STATUS, &ok);
      if (!ok) {
         glGetProgramInfoLog(p, sizeof(log), NULL, log);
         return printf("FAIL link: %s\n", log), 1;
      }
      glUseProgram(p);
      glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, form[f].filter);
      glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER,
                      levels == 1                     ? form[f].filter
                      : form[f].filter == GL_NEAREST ? GL_NEAREST_MIPMAP_NEAREST
                                                      : GL_LINEAR_MIPMAP_NEAREST);
      for (int l = 0; l < levels; l++) {
         const int size[3] = {max2(n[0] >> l, 1), max2(n[1] >> l, 1), max2(n[2] >> l, 1)};

         glUniform3iv(glGetUniformLocation(p, "n"), 1, size);
         glUniform1i(glGetUniformLocation(p, "lod"), l);
         /* four slices spread over the depth, the last among them */
         for (int k = 1; k <= 4; k++) {
            glUniform1f(glGetUniformLocation(p, "z"), (float)(size[2] * k / 4 - (size[2] >= 4)));
            glClear(GL_COLOR_BUFFER_BIT);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glReadPixels(0, 0, SIDE, SIDE, GL_RGBA, GL_UNSIGNED_BYTE, px);
            for (int i = 0; i < SIDE * SIDE; i++)
               wrong += px[i] != GREEN;
         }
      }
      bad += wrong || glGetError();
      printf("%s %s: %d of %d pixels wrong\n", wrong ? "FAIL" : "PASS", form[f].name, wrong,
             SIDE * SIDE * 4 * levels);
   }
   return bad != 0;
}
