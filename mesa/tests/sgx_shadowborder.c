/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * CLAMP_TO_BORDER on a depth texture (EXT_texture_border_clamp, ES 3.0):
 * past the edge a sample returns the border's depth (its red), and a compare
 * tests the reference against it, not against the edge texel.
 *
 * A 16x16 depth texture of 0.5, border depth 0.25, drawn over a 64x64
 * pbuffer with coordinates from -0.5 to 1.5: the middle 32x32 pixels are
 * inside, the rest past the edge on one axis or both. Pixels within two of
 * the edge are left out (LINEAR mixes the two there).
 *
 *   compare: sampler2DShadow, each function at references 0.1, 0.375 and
 *            0.75 (no ties), so inside is func(ref, 0.5), outside
 *            func(ref, 0.25)
 *   plain:   sampler2D, (0.5, 0, 0, 1) inside, (0.25, 0, 0, 1) outside, and
 *            again under the texture swizzle (A, R, 1, G): (1, d, 1, 0)
 *
 * each with NEAREST and LINEAR filters.
 *
 *   SGX_DEBUG=hangabort EGL_PLATFORM=surfaceless LD_LIBRARY_PATH=<lib> \
 *     ./sgx_shadowborder [d16 | d24 | d32f]
 */

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 64
#define H 64
#define T 16

#define GL_CLAMP_TO_BORDER_EXT 0x812D
#define GL_TEXTURE_BORDER_COLOR_EXT 0x1004

static const char *vs = "#version 300 es\n"
                        "layout(location = 0) in vec2 a;\n"
                        "out vec2 uv;\n"
                        "void main() {\n"
                        "   uv = a + 0.5;\n"
                        "   gl_Position = vec4(a, 0.0, 1.0);\n"
                        "}\n";
static const char *fs_cmp = "#version 300 es\n"
                            "precision highp float;\n"
                            "uniform highp sampler2DShadow s;\n"
                            "uniform float ref;\n"
                            "in vec2 uv;\n"
                            "out vec4 o;\n"
                            "void main() { o = vec4(texture(s, vec3(uv, ref))); }\n";
static const char *fs_plain = "#version 300 es\n"
                              "precision highp float;\n"
                              "uniform highp sampler2D s;\n"
                              "in vec2 uv;\n"
                              "out vec4 o;\n"
                              "void main() { o = texture(s, uv); }\n";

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

static GLuint
program(const char *fs)
{
   GLuint p = glCreateProgram();
   GLint ok;

   glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
   glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   glLinkProgram(p);
   glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      char log[1024] = {0};

      glGetProgramInfoLog(p, sizeof(log), NULL, log);
      printf("link: %s\n", log);
      exit(2);
   }
   return p;
}

/* 1 inside, 0 outside, -1 too near the edge to tell */
static int
where(int x, int y)
{
   int c[2] = {x, y};
   int in = 1;

   for (int i = 0; i < 2; i++) {
      /* pixel x's coordinate is (x + 0.5) / 32 - 0.5: inside for 16..47 */
      if (c[i] >= 14 && c[i] <= 17)
         return -1;
      if (c[i] >= 46 && c[i] <= 49)
         return -1;
      if (c[i] < 16 || c[i] >= 48)
         in = 0;
   }
   return in;
}

static int
pass(GLenum func, float ref, float d)
{
   switch (func) {
   case GL_NEVER: return 0;
   case GL_LESS: return ref < d;
   case GL_EQUAL: return ref == d;
   case GL_LEQUAL: return ref <= d;
   case GL_GREATER: return ref > d;
   case GL_NOTEQUAL: return ref != d;
   case GL_GEQUAL: return ref >= d;
   default: return 1;
   }
}

/* draws, reads, and counts the pixels whose RGBA isn't want[in] (to 2/255) */
static int
check(const float want[2][4], int *first)
{
   static unsigned char px[W * H * 4];
   int wrong = 0;

   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (int y = 0; y < H; y++) {
      for (int x = 0; x < W; x++) {
         int in = where(x, y), bad = 0;

         if (in < 0)
            continue;
         for (int c = 0; c < 4; c++) {
            int e = (int)(want[in][c] * 255.0f + 0.5f);
            int g = px[(y * W + x) * 4 + c];

            bad |= g < e - 2 || g > e + 2;
         }
         if (bad && *first) {
            const unsigned char *p = &px[(y * W + x) * 4];

            printf("    first at (%d,%d) %s: %d %d %d %d, want %.0f %.0f %.0f %.0f\n",
                   x, y, in ? "inside" : "outside", p[0], p[1], p[2], p[3],
                   want[in][0] * 255, want[in][1] * 255, want[in][2] * 255,
                   want[in][3] * 255);
            *first = 0;
         }
         wrong += bad;
      }
   }
   return wrong;
}

int
main(int argc, char **argv)
{
   const char *fmt = argc > 1 ? argv[1] : "d24";
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLConfig cfg;
   EGLint n, major, minor;
   int fails = 0;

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
   EGLint pa[] = {EGL_WIDTH, W, EGL_HEIGHT, H, EGL_NONE};
   EGLint xa[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 0,
                  EGL_NONE};
   EGLSurface s = eglCreatePbufferSurface(d, cfg, pa);
   EGLContext x = eglCreateContext(d, cfg, EGL_NO_CONTEXT, xa);

   if (!s || !x || !eglMakeCurrent(d, s, s, x)) {
      printf("no context (%#x)\n", eglGetError());
      return 2;
   }
   const char *ext = (const char *)glGetString(GL_EXTENSIONS);

   printf("renderer: %s, %s\n", (const char *)glGetString(GL_RENDERER),
          (const char *)glGetString(GL_VERSION));
   if (!ext || (!strstr(ext, "GL_EXT_texture_border_clamp") &&
                !strstr(ext, "GL_OES_texture_border_clamp"))) {
      printf("no EXT_texture_border_clamp\n");
      return 2;
   }

   /* the texture: 0.5 everywhere */
   static unsigned short d16[T * T];
   static unsigned d24[T * T];
   static float d32[T * T];
   GLuint tex, vao, vbo;

   for (int i = 0; i < T * T; i++) {
      d16[i] = 0x8000;
      d24[i] = 0x80000000u;
      d32[i] = 0.5f;
   }
   glGenTextures(1, &tex);
   glBindTexture(GL_TEXTURE_2D, tex);
   if (!strcmp(fmt, "d16"))
      glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT16, T, T, 0,
                   GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT, d16);
   else if (!strcmp(fmt, "d32f"))
      glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, T, T, 0,
                   GL_DEPTH_COMPONENT, GL_FLOAT, d32);
   else
      glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, T, T, 0,
                   GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, d24);
   const float border[4] = {0.25f, 0.75f, 0.0f, 0.0f};
   const float tx = 0.5f, bd = 0.25f;

   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_BORDER_EXT);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_BORDER_EXT);
   glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR_EXT, border);

   static const float quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};

   glGenVertexArrays(1, &vao);
   glBindVertexArray(vao);
   glGenBuffers(1, &vbo);
   glBindBuffer(GL_ARRAY_BUFFER, vbo);
   glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
   glEnableVertexAttribArray(0);
   glViewport(0, 0, W, H);

   static const GLenum filt[2] = {GL_NEAREST, GL_LINEAR};
   static const GLenum funcs[8] = {GL_NEVER,   GL_LESS,    GL_EQUAL,
                                   GL_LEQUAL,  GL_GREATER, GL_NOTEQUAL,
                                   GL_GEQUAL,  GL_ALWAYS};
   static const char *fname[8] = {"never",   "less",     "equal",  "lequal",
                                  "greater", "notequal", "gequal", "always"};
   static const float refs[3] = {0.1f, 0.375f, 0.75f};
   GLuint pc = program(fs_cmp), pp = program(fs_plain);

   for (int f = 0; f < 2; f++) {
      const char *fn = f ? "linear" : "nearest";

      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filt[f]);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filt[f]);
      /* (the plain samples below leave a swizzle on) */
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, GL_RED);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_G, GL_GREEN);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, GL_BLUE);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A, GL_ALPHA);

      /* compares */
      glUseProgram(pc);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE,
                      GL_COMPARE_REF_TO_TEXTURE);
      for (int i = 0; i < 8; i++) {
         int wrong = 0, first = 1;

         glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, funcs[i]);
         for (int r = 0; r < 3; r++) {
            float want[2][4];

            for (int in = 0; in < 2; in++) {
               float v = pass(funcs[i], refs[r], in ? tx : bd);

               want[in][0] = want[in][1] = want[in][2] = want[in][3] = v;
            }
            glUniform1f(glGetUniformLocation(pc, "ref"), refs[r]);
            wrong += check(want, &first);
         }
         printf("%s %s compare %-8s: %d wrong\n", fmt, fn, fname[i], wrong);
         fails += wrong != 0;
      }

      /* plain samples, without and with a texture swizzle */
      glUseProgram(pp);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_NONE);
      for (int sw = 0; sw < 2; sw++) {
         float want[2][4];
         int first = 1;

         for (int in = 0; in < 2; in++) {
            float dv = in ? tx : bd;

            if (sw) {
               want[in][0] = 1.0f;
               want[in][1] = dv;
               want[in][2] = 1.0f;
               want[in][3] = 0.0f;
            } else {
               want[in][0] = dv;
               want[in][1] = want[in][2] = 0.0f;
               want[in][3] = 1.0f;
            }
         }
         glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R,
                         sw ? GL_ALPHA : GL_RED);
         glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_G,
                         sw ? GL_RED : GL_GREEN);
         glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B,
                         sw ? GL_ONE : GL_BLUE);
         glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A,
                         sw ? GL_GREEN : GL_ALPHA);
         int wrong = check(want, &first);

         printf("%s %s plain%s: %d wrong\n", fmt, fn, sw ? " swizzled" : "",
                wrong);
         fails += wrong != 0;
      }
   }
   printf("gl error: %#x\n", glGetError());
   printf("RESULT %s\n", fails ? "FAIL" : "PASS");
   return fails != 0;
}
