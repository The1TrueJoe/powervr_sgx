/*
 * Copyright © 2026 servidorjarvis1-svg
 * SPDX-License-Identifier: MIT
 */

/*
 * depth-cube-pot probe v2 (reuses and fixes cube-plane-faces' v6).
 * Distinct constant per face and per mip level, read at each face centre.
 * Control: RGBA8 POT 8x8 and NPOT 7x7, exact on all six centres with both
 * samplers.  Depth: D16, D24S8, D32F POT 32x32 and 8x8, with a NEAREST
 * (no mipmap -> cube0 copy) and a NEAREST_MIPMAP_NEAREST (chain) sampler.
 *
 * GLES3 has no textureLod(samplerCubeShadow, ...): depth uses texture()
 * with GL_TEXTURE_BASE_LEVEL = l so the implicit LOD 0 selects level l.
 * A sampler with no mip filter reads level 0 (cube0), so its expected
 * value is value(face, 0) at every row.
 *
 * zig cc -target x86-linux-gnu.2.36 -O2 -isystem <rootfs>/usr/include -o ... \
 *   ... <rootfs>/usr/lib/i386-linux-gnu/libEGL.so.1 \
 *       <rootfs>/usr/lib/i386-linux-gnu/libGLESv2.so.2 -lm
 */
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 64
#define H 64

static const char *VS =
   "#version 300 es\n"
   "in vec2 a;\n"
   "void main(){ gl_Position = vec4(a, 0.0, 1.0); }\n";
static const char *FS_F =
   "#version 300 es\nprecision highp float;\n"
   "out vec4 o;\nuniform samplerCube s;\nuniform vec3 d;\nuniform float l;\n"
   "void main(){ o = vec4(textureLod(s, d, l).rgb, 1.0); }\n";
static const char *FS_K =
   "#version 300 es\nprecision highp float;\n"
   "out vec4 o;\nuniform float k;\n"
   "void main(){ o = vec4(k, 0.0, 0.0, 1.0); }\n";
static const char *FS_D =
   "#version 300 es\nprecision highp float;\n"
   "out vec4 o;\nuniform highp samplerCubeShadow s;\nuniform vec3 d;\n"
   "uniform float ref;\n"
   "void main(){ float v = texture(s, vec4(d, ref)); o = vec4(v,v,v,1.0); }\n";

static int fails, control_fails;

static GLuint
prog(const char *fs)
{
   GLuint p = glCreateProgram();
   const char *src[2] = {VS, fs};
   GLenum ty[2] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER};

   for (int i = 0; i < 2; i++) {
      GLuint s = glCreateShader(ty[i]);
      GLint ok;
      glShaderSource(s, 1, &src[i], NULL);
      glCompileShader(s);
      glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
      if (!ok) {
         char l[4096];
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
      char l[4096];
      glGetProgramInfoLog(p, sizeof l, NULL, l);
      printf("link: %s\n", l);
   }
   return p;
}

static void
quad(void)
{
   const float v[] = {-1, -1, 1, -1, -1, 1, -1, 1, 1, -1, 1, 1};
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, v);
   glDrawArrays(GL_TRIANGLES, 0, 6);
}

static void
read4(unsigned char p[4])
{
   glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, p);
}

static const float dirs[6][3] = {
   {1, 0.1f, 0.1f}, {-1, 0.1f, 0.1f}, {0.1f, 1, 0.1f},
   {0.1f, -1, 0.1f}, {0.1f, 0.1f, 1}, {0.1f, 0.1f, -1}
};
static const char *fn[6] = {"+X", "-X", "+Y", "-Y", "+Z", "-Z"};

static int
value(int face, int level)
{
   return face * 16 + level * 4 + 1;   /* 1..101 */
}

struct fmt {
   const char *name;
   GLenum ifmt, fmt, type;
   int bps;
   GLuint p;
   bool depth;
   const int *sizes;
   int nsizes;
};

static void
fill(int face, int level, int n, const struct fmt *f, void *buf)
{
   int v = value(face, level);

   if (f->depth) {
      if (f->type == GL_UNSIGNED_SHORT) {
         unsigned short s = (unsigned short)((v * 65535) / 255);
         for (int k = 0; k < n * n; k++)
            memcpy((char *)buf + 2 * k, &s, 2);
      } else if (f->type == GL_UNSIGNED_INT_24_8) {
         unsigned int w = ((unsigned int)(v * 0xffffff / 255)) << 8;
         for (int k = 0; k < n * n; k++)
            memcpy((char *)buf + 4 * k, &w, 4);
      } else {
         float fl = v / 255.0f;
         for (int k = 0; k < n * n; k++)
            memcpy((char *)buf + 4 * k, &fl, 4);
      }
   } else {
      unsigned char b[4] = {(unsigned char)v, (unsigned char)v,
                            (unsigned char)v, 255};
      for (int k = 0; k < n * n; k++)
         memcpy((char *)buf + 4 * k, b, 4);
   }
}

static GLuint
cube(const struct fmt *f, int s, GLenum minfilter, unsigned base, bool only0)
{
   GLuint t;
   int levels = 0;

   for (int n = s; n >= 1; n >>= 1)
      levels++;
   glGenTextures(1, &t);
   glBindTexture(GL_TEXTURE_CUBE_MAP, t);
   for (int l = 0; l < (only0 ? 1 : levels); l++) {
      int n = s >> l;
      void *buf = calloc((size_t)n * n * f->bps, 1);

      for (int face = 0; face < 6; face++) {
         fill(face, l, n, f, buf);
         glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + face, l, f->ifmt,
                      n, n, 0, f->fmt, f->type, buf);
      }
      free(buf);
   }
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, minfilter);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_BASE_LEVEL, base);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAX_LEVEL, only0 ? 0 : levels - 1);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_COMPARE_MODE,
                   f->depth ? GL_COMPARE_REF_TO_TEXTURE : GL_NONE);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
   return t;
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
   printf("GL_VERSION %s\n", glGetString(GL_VERSION));

   GLuint fb, ct;
   glGenFramebuffers(1, &fb);
   glBindFramebuffer(GL_FRAMEBUFFER, fb);
   glGenTextures(1, &ct);
   glBindTexture(GL_TEXTURE_2D, ct);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_RGBA,
                GL_UNSIGNED_BYTE, NULL);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ct, 0);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
      printf("FBO INCOMPLETE\n");
   glViewport(0, 0, W, H);

   static const int sz_ctrl[] = {8, 7};
   static const int sz_depth[] = {32, 8};
   struct fmt fs[] = {
      {"RGBA8", GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4, 0, 0, sz_ctrl, 2},
      {"D16", GL_DEPTH_COMPONENT16, GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT,
                                            2, 0, 1, sz_depth, 2},
      {"D24S8", GL_DEPTH24_STENCIL8, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8,
                                            4, 0, 1, sz_depth, 2},
      {"D32F", GL_DEPTH_COMPONENT32F, GL_DEPTH_COMPONENT, GL_FLOAT,
                                            4, 0, 1, sz_depth, 2},
   };
   GLuint pf = prog(FS_F), pd = prog(FS_D), pk = prog(FS_K);

   printf("DIRECT COLOUR CONTROL:");
   glUseProgram(pk);
   for (int i = 0; i < 6; i++) {
      unsigned char p[4] = {0, 0, 0, 0};
      int v = value(i, 0);
      glUniform1f(glGetUniformLocation(pk, "k"), v / 255.0f);
      quad();
      read4(p);
      printf(" %d=(%d,%d,%d,%d)/%d", v, p[0], p[1], p[2], p[3], v);
      if (p[0] != v) { fails++; control_fails++; }
   }
   printf("\n");

   for (unsigned i = 0; i < sizeof(fs) / sizeof(fs[0]); i++) {
      struct fmt *f = &fs[i];

      f->p = f->depth ? pd : pf;
      glUseProgram(f->p);
      glUniform1i(glGetUniformLocation(f->p, "s"), 0);
      glActiveTexture(GL_TEXTURE0);

      for (int si = 0; si < f->nsizes; si++) {
         int size = f->sizes[si];
         int levels = 0;
         for (int nn = size; nn >= 1; nn >>= 1)
            levels++;

         for (int mode = 0; mode < 3; mode++) {
            GLenum minf = mode == 1 ? GL_NEAREST_MIPMAP_NEAREST : GL_NEAREST;
            /* Only a mipmapped sampler can select a level > 0 */
            int nlev = mode == 1 ? levels : 1;

            for (int l = 0; l < nlev; l++) {
               unsigned base = mode == 1 && f->depth ? (unsigned)l : 0;
               int want_level = mode == 1 ? l : 0;
               GLuint t = cube(f, size, minf, base, mode == 2);
               int row_fails = 0;

               glBindTexture(GL_TEXTURE_CUBE_MAP, t);
               printf("%-6s %2d%s %-24s L%d:", f->name, size,
                      size == 7 ? " NPOT" : " POT ",
                      mode == 2 ? "ONELEVEL" :
                      mode ? "NEAREST_MIPMAP_NEAREST" : "NEAREST", l);
               for (int face = 0; face < 6; face++) {
                  int want = value(face, want_level);
                  unsigned char p[4] = {0, 0, 0, 0};

                  glUniform3fv(glGetUniformLocation(f->p, "d"), 1, dirs[face]);
                  if (!f->depth)
                     glUniform1f(glGetUniformLocation(f->p, "l"), (float)l);
                  if (f->depth) {
                     int got;
                     unsigned char q[4] = {0, 0, 0, 0};
                     glUniform1f(glGetUniformLocation(f->p, "ref"),
                                 (want - 0.5f) / 255.0f);
                     quad(); read4(p);
                     glUniform1f(glGetUniformLocation(f->p, "ref"),
                                 (want + 0.5f) / 255.0f);
                     quad(); read4(q);
                     got = (p[0] > 127 && q[0] < 128) ? want : -1;
                     printf(" %s=%d(%d,%d)/%d", fn[face], got, p[0], q[0], want);
                     if (got != want) { fails++; row_fails++; }
                  } else {
                     quad(); read4(p);
                     printf(" %s=%d/%d", fn[face], p[0], want);
                     if (p[0] != (unsigned char)want) {
                        fails++; row_fails++; control_fails++;
                     }
                  }
               }
               printf(" | row %d\n", row_fails ? 0 : 1);
               glDeleteTextures(1, &t);
            }
         }
      }
   }
   GLenum e = glGetError();
   printf("GL error 0x%x; result %d failed (%d control)\n", e, fails, control_fails);
   printf("%s\n", control_fails ? "CONTROL INVALID" : "CONTROL OK");
   return fails || e != GL_NO_ERROR;
}
