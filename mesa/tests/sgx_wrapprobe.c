/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/* sgx_wrapprobe: which texel an integer texture's NEAREST sample returns
 * across and past its edges.  A W x H texture, texel (x, y) holding
 * (1 + x, 1 + y, 50, 60), is sampled at every texel center from -pad to
 * W + pad - 1 on each axis (a pixel each) with one wrap mode, and each
 * pixel's texel printed against the one GL's wrap picks.  Several modes
 * (-m repeat,clamp,...) are drawn one after another into tiles of one frame,
 * the sampler changed between the draws, as piglit's texwrap does; with -v
 * the coordinate comes from glTexCoord through gl_TexCoord[0] (texwrap's
 * way), not from the pixel's position.  border: CLAMP_TO_BORDER, its color
 * (99, 98, 97, 96).  -x picks the shader around the sample:
 *   offset  texwrap's: if (use_offset) textureOffset(...) else texture(...),
 *           the uniform false
 *   branch  the same with texture() on both arms
 *   size    no branch; textureSize(tex, 0) read beside the sample
 *
 * The 16- and 32-bit formats are planar (a dependent smp a channel pair or
 * channel), so -x branch puts a dependent sample first in the else arm, at
 * the branch's target (sgx_program.c insert_samples).  On the SGX545 every
 * mode and format matches with and without -x (2026-12-22); before the
 * driver moved branches onto the samples at their target, -x offset and
 * -x branch read stale texels.
 *
 *   sgx_wrapprobe [-f rgba32ui|rgb32ui|rg32ui|la32ui|rgba16ui|rgb16ui|
 *                     rgba16i|rgb16i|la16i|rgba8ui]
 *                 [-m clamp|repeat|mirror|border[,...]] [-v]
 *                 [-x offset|branch|size]
 *                 [-W width] [-H height] [-p pad]
 *
 * Exits 0 when every pixel matches.  Surfaceless EGL, desktop GL
 * (compatibility) on a pbuffer.
 * zig cc -target x86_64-linux-gnu.2.36 -O2 -I<mesa include> -o sgx_wrapprobe sgx_wrapprobe.c -ldl
 */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <dlfcn.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define GL_FRAGMENT_SHADER_ 0x8B30
#define GL_VERTEX_SHADER_   0x8B31
#define GL_COMPILE_STATUS_  0x8B81
#define GL_LINK_STATUS_     0x8B82
#define GL_RGBA_INTEGER_    0x8D99
#define GL_CLAMP_TO_EDGE_   0x812F
#define GL_MIRRORED_REPEAT_ 0x8370
#define GL_CLAMP_TO_BORDER_ 0x812D
#define GL_TEXTURE_BORDER_COLOR_ 0x1004

typedef char GLchar_;

#define EGLF(X)                                                                                    \
   X(EGLDisplay, eglGetPlatformDisplay, (EGLenum, void *, const EGLAttrib *))                     \
   X(EGLBoolean, eglInitialize, (EGLDisplay, EGLint *, EGLint *))                                 \
   X(EGLBoolean, eglBindAPI, (EGLenum))                                                            \
   X(EGLBoolean, eglChooseConfig, (EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *))    \
   X(EGLContext, eglCreateContext, (EGLDisplay, EGLConfig, EGLContext, const EGLint *))           \
   X(EGLSurface, eglCreatePbufferSurface, (EGLDisplay, EGLConfig, const EGLint *))                \
   X(EGLBoolean, eglMakeCurrent, (EGLDisplay, EGLSurface, EGLSurface, EGLContext))                \
   X(void *, eglGetProcAddress, (const char *))
#define GLF(X)                                                                                     \
   X(const GLubyte *, glGetString, (GLenum))                                                        \
   X(GLenum, glGetError, (void))                                                                   \
   X(void, glViewport, (GLint, GLint, GLsizei, GLsizei))                                           \
   X(void, glClearColor, (GLfloat, GLfloat, GLfloat, GLfloat))                                     \
   X(void, glClear, (GLbitfield))                                                                  \
   X(void, glFinish, (void))                                                                       \
   X(void, glReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *))                 \
   X(void, glRectf, (GLfloat, GLfloat, GLfloat, GLfloat))                                          \
   X(void, glPixelStorei, (GLenum, GLint))                                                         \
   X(void, glGenTextures, (GLsizei, GLuint *))                                                     \
   X(void, glBindTexture, (GLenum, GLuint))                                                        \
   X(void, glTexParameteri, (GLenum, GLenum, GLint))                                               \
   X(void, glTexImage2D,                                                                           \
     (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *))                \
   X(GLuint, glCreateShader, (GLenum))                                                             \
   X(void, glShaderSource, (GLuint, GLsizei, const GLchar_ *const *, const GLint *))               \
   X(void, glCompileShader, (GLuint))                                                              \
   X(void, glGetShaderiv, (GLuint, GLenum, GLint *))                                               \
   X(void, glGetShaderInfoLog, (GLuint, GLsizei, GLsizei *, GLchar_ *))                            \
   X(GLuint, glCreateProgram, (void))                                                              \
   X(void, glAttachShader, (GLuint, GLuint))                                                       \
   X(void, glLinkProgram, (GLuint))                                                                \
   X(void, glGetProgramiv, (GLuint, GLenum, GLint *))                                              \
   X(void, glGetProgramInfoLog, (GLuint, GLsizei, GLsizei *, GLchar_ *))                           \
   X(void, glUseProgram, (GLuint))                                                                 \
   X(GLint, glGetUniformLocation, (GLuint, const GLchar_ *))                                       \
   X(void, glUniform1i, (GLint, GLint))                                                            \
   X(void, glUniform2f, (GLint, GLfloat, GLfloat))                                                 \
   X(void, glUniform1f, (GLint, GLfloat))                                                          \
   X(void, glTexParameterIuiv, (GLenum, GLenum, const GLuint *))                                   \
   X(void, glTexParameterIiv, (GLenum, GLenum, const GLint *))                                     \
   X(void, glBegin, (GLenum))                                                                      \
   X(void, glEnd, (void))                                                                          \
   X(void, glTexCoord2f, (GLfloat, GLfloat))                                                       \
   X(void, glVertex2f, (GLfloat, GLfloat))

#define DECL(r, n, a) static r(*p_##n) a;
EGLF(DECL)
GLF(DECL)

static const struct {
   const char *name;
   GLenum internal;
   int sint, channels; /* channels the sample returns (L, A for LA) */
} formats[] = {
   {"rgba32ui", 0x8D70, 0, 4}, {"rgb32ui", 0x8D71, 0, 3}, {"rg32ui", 0x823C, 0, 2},
   {"la32ui", 0x8D75, 0, 2},   {"rgba16ui", 0x8D76, 0, 4}, {"rgb16ui", 0x8D77, 0, 3},
   {"rgba16i", 0x8D88, 1, 4},  {"rgb16i", 0x8D89, 1, 3},   {"la16i", 0x8D8D, 1, 2},
   {"rgba8ui", 0x8D7C, 0, 4},
};

static GLuint shader(GLenum kind, const char *src)
{
   GLuint s = p_glCreateShader(kind);
   GLint ok = 0;
   char log[1024] = "";

   p_glShaderSource(s, 1, &src, NULL);
   p_glCompileShader(s);
   p_glGetShaderiv(s, GL_COMPILE_STATUS_, &ok);
   if (!ok) {
      p_glGetShaderInfoLog(s, sizeof(log), NULL, log);
      printf("compile: %s\n", log);
      exit(1);
   }
   return s;
}

/* the texel GL's wrap picks for texel-center position p of n (-1: the
 * border) */
static int wrap(const char *m, int p, int n)
{
   if (!strcmp(m, "border"))
      return p < 0 || p >= n ? -1 : p;
   if (!strcmp(m, "repeat"))
      return ((p % n) + n) % n;
   if (!strcmp(m, "mirror")) {
      int q = ((p % (2 * n)) + 2 * n) % (2 * n);
      return q < n ? q : 2 * n - 1 - q;
   }
   return p < 0 ? 0 : p >= n ? n - 1 : p;
}

int main(int argc, char **argv)
{
   const char *fmt = "rgba32ui";
   char modes[128] = "clamp";
   int tw = 4, th = 4, pad = 2, c, fi = -1, vary = 0;
   const char *shape = "";

   while ((c = getopt(argc, argv, "f:m:W:H:p:vx:")) != -1) {
      switch (c) {
      case 'f': fmt = optarg; break;
      case 'm': snprintf(modes, sizeof(modes), "%s", optarg); break;
      case 'v': vary = 1; break;
      case 'x': shape = optarg; break;
      case 'W': tw = atoi(optarg); break;
      case 'H': th = atoi(optarg); break;
      case 'p': pad = atoi(optarg); break;
      default: return 2;
      }
   }
   for (unsigned i = 0; i < sizeof(formats) / sizeof(formats[0]); i++)
      if (!strcmp(fmt, formats[i].name))
         fi = i;
   if (fi < 0 || tw < 1 || th < 1 || tw > 64 || th > 64 || pad < 0 || pad > 8)
      return 2;
   char label[128];
   snprintf(label, sizeof(label), "%s", modes);
   const char *mode[8];
   GLenum gwrap[8];
   int nm = 0;
   for (char *t = strtok(modes, ","); t && nm < 8; t = strtok(NULL, ",")) {
      mode[nm] = t;
      gwrap[nm] = !strcmp(t, "repeat")   ? GL_REPEAT
                  : !strcmp(t, "mirror") ? GL_MIRRORED_REPEAT_
                  : !strcmp(t, "clamp")  ? GL_CLAMP_TO_EDGE_
                  : !strcmp(t, "border") ? GL_CLAMP_TO_BORDER_
                                         : 0;
      if (!gwrap[nm++])
         return 2;
   }
   if (!nm)
      return 2;
   /* a tile a mode, side by side */
   int w1 = tw + 2 * pad, h = th + 2 * pad, w = w1 * nm;

   void *e = dlopen("libEGL.so.1", RTLD_NOW | RTLD_GLOBAL);
   void *g = dlopen("libOpenGL.so.0", RTLD_NOW | RTLD_GLOBAL);
   if (!g)
      g = dlopen("libGL.so.1", RTLD_NOW | RTLD_GLOBAL);
   if (!e || !g)
      return printf("no libEGL/libOpenGL\n"), 1;
#define LE(r, n, a) p_##n = dlsym(e, #n);
   EGLF(LE)
#define LG(r, n, a)                                                                                \
   p_##n = dlsym(g, #n);                                                                           \
   if (!p_##n)                                                                                     \
      p_##n = p_eglGetProcAddress(#n);
   GLF(LG)

   EGLDisplay d = p_eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
   if (!p_eglInitialize(d, NULL, NULL))
      return printf("no EGL\n"), 1;
   p_eglBindAPI(EGL_OPENGL_API);
   EGLint attr[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                    EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                    EGL_NONE};
   EGLConfig cfg;
   EGLint n = 0;
   p_eglChooseConfig(d, attr, &cfg, 1, &n);
   if (!n)
      return printf("no config\n"), 1;
   EGLint pa[] = {EGL_WIDTH, w, EGL_HEIGHT, h, EGL_NONE};
   EGLSurface s = p_eglCreatePbufferSurface(d, cfg, pa);
   EGLContext ctx = p_eglCreateContext(d, cfg, EGL_NO_CONTEXT, NULL);
   if (!ctx || !p_eglMakeCurrent(d, s, s, ctx))
      return printf("no context\n"), 1;
   printf("%s / %s; %s %dx%d %s%s%s%s\n", p_glGetString(GL_RENDERER),
          p_glGetString(GL_VERSION), fmt, tw, th, label, vary ? ", varying" : "",
          *shape ? ", shape " : "", shape);

   char fs[1024];
   snprintf(fs, sizeof(fs),
            "#version 130\n"
            "uniform %csampler2D tex;\n"
            "uniform vec2 tsz;\n"
            "uniform vec2 org;\n"
            "uniform float pad;\n"
            "uniform bool use_offset;\n"
            "void main()\n"
            "{\n"
            "   vec2 p = floor(gl_FragCoord.xy) - org - pad;\n"
            "   vec2 c = %s;\n"
            "%s"
            "}\n",
            formats[fi].sint ? 'i' : 'u', vary ? "gl_TexCoord[0].xy" : "(p + 0.5) / tsz",
            !strcmp(shape, "offset")
               ? "   if (use_offset)\n"
                 "      gl_FragColor = vec4(textureOffset(tex, c, ivec2(-3, 3))) / 255.0;\n"
                 "   else\n"
                 "      gl_FragColor = vec4(texture(tex, c)) / 255.0;\n"
            : !strcmp(shape, "branch")
               ? "   if (use_offset)\n"
                 "      gl_FragColor = vec4(texture(tex, c * 0.5)) / 255.0;\n"
                 "   else\n"
                 "      gl_FragColor = vec4(texture(tex, c)) / 255.0;\n"
            : !strcmp(shape, "size")
               ? "   gl_FragColor = vec4(texture(tex, c)) / 255.0 +\n"
                 "                  (textureSize(tex, 0).x == 999 ? vec4(1.0) : vec4(0.0));\n"
               : "   gl_FragColor = vec4(texture(tex, c)) / 255.0;\n");
   GLuint prog = p_glCreateProgram();
   GLint ok = 0;
   p_glAttachShader(prog, shader(GL_FRAGMENT_SHADER_, fs));
   p_glLinkProgram(prog);
   p_glGetProgramiv(prog, GL_LINK_STATUS_, &ok);
   if (!ok) {
      char log[1024] = "";
      p_glGetProgramInfoLog(prog, sizeof(log), NULL, log);
      return printf("link: %s\n", log), 1;
   }
   p_glUseProgram(prog);

   unsigned *texels = malloc((size_t)tw * th * 4 * sizeof(unsigned));
   for (int y = 0; y < th; y++)
      for (int x = 0; x < tw; x++) {
         unsigned *t = texels + 4 * (y * tw + x);
         t[0] = 1 + x, t[1] = 1 + y, t[2] = 50, t[3] = 60;
      }
   GLuint tex;
   p_glGenTextures(1, &tex);
   p_glBindTexture(GL_TEXTURE_2D, tex);
   p_glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
   p_glTexImage2D(GL_TEXTURE_2D, 0, formats[fi].internal, tw, th, 0, GL_RGBA_INTEGER_,
                  GL_UNSIGNED_INT, texels);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   GLuint ub[4] = {99, 98, 97, 96};
   if (formats[fi].sint)
      p_glTexParameterIiv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR_, (const GLint *)ub);
   else
      p_glTexParameterIuiv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR_, ub);
   p_glUniform1i(p_glGetUniformLocation(prog, "tex"), 0);
   p_glUniform2f(p_glGetUniformLocation(prog, "tsz"), (float)tw, (float)th);
   p_glUniform1f(p_glGetUniformLocation(prog, "pad"), (float)pad);
   GLenum err = p_glGetError();
   if (err)
      return printf("setup error 0x%x\n", err), 1;

   p_glViewport(0, 0, w, h);
   p_glClearColor(1, 1, 1, 1);
   p_glClear(GL_COLOR_BUFFER_BIT);
   GLint org = p_glGetUniformLocation(prog, "org");
   for (int i = 0; i < nm; i++) {
      p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, gwrap[i]);
      p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, gwrap[i]);
      p_glViewport(i * w1, 0, w1, h);
      if (org >= 0)
         p_glUniform2f(org, (float)(i * w1), 0.0f);
      /* the tile's texel centers: -pad .. size + pad - 1, edge to edge */
      float s0 = -(float)pad / tw, s1 = 1.0f + (float)pad / tw;
      float t0 = -(float)pad / th, t1 = 1.0f + (float)pad / th;
      p_glBegin(GL_QUADS);
      p_glTexCoord2f(s0, t0), p_glVertex2f(-1, -1);
      p_glTexCoord2f(s1, t0), p_glVertex2f(1, -1);
      p_glTexCoord2f(s1, t1), p_glVertex2f(1, 1);
      p_glTexCoord2f(s0, t1), p_glVertex2f(-1, 1);
      p_glEnd();
   }
   p_glFinish();
   unsigned char *px = malloc((size_t)w * h * 4);
   p_glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);

   /* a row a line, top row first: each pixel "x,y" of the texel read
    * (its R - 1, G - 1), "*" where it isn't GL's, "?" where B or A is off */
   int bad = 0, nc = formats[fi].channels;
   for (int py = h - 1; py >= 0; py--) {
      printf("t%+3d:", py - pad);
      for (int pxi = 0; pxi < w; pxi++) {
         const unsigned char *p = px + 4 * (py * w + pxi);
         const char *mn = mode[pxi / w1];
         int ex = wrap(mn, pxi % w1 - pad, tw), ey = wrap(mn, py - pad, th);
         /* what the format returns of (1 + x, 1 + y, 50, 60): LA's L is R,
          * its A the fourth; a channel it lacks reads 0 (alpha 1); the
          * border its color whole */
         int want[4] = {1 + ex, 1 + ey, 50, 60};
         /* (the border through the format: RGB's alpha 1, RG's blue 0 too,
          * LA's L its red) */
         if (ex < 0 || ey < 0) {
            for (int k = 0; k < 4; k++)
               want[k] = (int)ub[k];
            if (!strcmp(fmt, "la32ui") || !strcmp(fmt, "la16i"))
               want[1] = want[2] = want[0];
            else {
               for (int k = nc; k < 3; k++)
                  want[k] = 0;
               if (nc < 4)
                  want[3] = 1;
            }
         } else if (!strcmp(fmt, "la32ui") || !strcmp(fmt, "la16i"))
            want[1] = want[2] = 1 + ex, want[3] = 60;
         else {
            for (int k = nc; k < 3; k++)
               want[k] = 0;
            if (nc < 4)
               want[3] = 1;
         }
         int m = 0, side = 0;
         for (int k = 0; k < 4; k++)
            if (p[k] != want[k])
               m |= k < 2 ? 1 : 2;
         side = m & 1 ? '*' : m & 2 ? '?' : ' ';
         if (pxi && pxi % w1 == 0)
            printf(" |");
         printf(" %2d,%-2d%c", p[0] - 1, p[1] - 1, side);
         bad += m != 0;
      }
      printf("\n");
   }
   printf("%d of %d pixels off; B,A at the corner %d,%d\n", bad, w * h, px[2], px[3]);
   return bad != 0;
}
