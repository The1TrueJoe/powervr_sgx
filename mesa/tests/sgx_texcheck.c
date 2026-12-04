/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_texcheck: a GLES2 quad over a pbuffer, its colour a texture's sample,
 * every pixel read back and compared with the texel it should be (NEAREST).
 * A pixel centre exactly on a texel edge may take the texel on either side
 * (counted apart, as ties); SGX_TEXCHECK_TOL widens that to centres within
 * that many texels of an edge (the coordinates' interpolated precision).
 * SGX_TEXCHECK_MOD=1: the texel times a colour every vertex carries
 * (0.5, 0.75, 1.0, 1.0), kmscube's form (each byte within 1).
 * The texture's texels are each a different colour.  Exit 0 when every pixel
 * is right.
 *
 *   sgx_texcheck [W H [TW TH]]   (default 64 64 16 16)
 *
 * A power-of-two texture is twiddled; one with a side that isn't is stored
 * in rows.
 */

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *vs_src = "attribute vec2 pos;\n"
                            "attribute vec2 tc;\n"
                            "attribute vec4 col;\n"
                            "varying vec2 v;\n"
                            "varying vec4 c;\n"
                            "void main() { v = tc; c = col; gl_Position = vec4(pos, 0.0, 1.0); }\n";
static const char *fs_mod_src = "precision mediump float;\n"
                                "uniform sampler2D s;\n"
                                "varying vec2 v;\n"
                                "varying vec4 c;\n"
                                "void main() { gl_FragColor = c * texture2D(s, v); }\n";
static const char *fs_src = "precision mediump float;\n"
                            "uniform sampler2D s;\n"
                            "varying vec2 v;\n"
                            "void main() { gl_FragColor = texture2D(s, v); }\n";

/* the pixel g is texel t (times colour k, each byte within 1) */
static bool
same(const unsigned char *g, const unsigned char *t, const GLfloat *k)
{
   for (int i = 0; i < 4; i++) {
      int want = k ? (int)(t[i] * k[i] + 0.5f) : t[i];

      if (abs(g[i] - want) > (k ? 1 : 0))
         return false;
   }
   return true;
}

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = glCreateShader(type);
   GLint ok = 0;

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok)
      fprintf(stderr, "shader didn't compile\n");
   return s;
}

int
main(int argc, char **argv)
{
   static const EGLint cattr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                                  EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                                  EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
   static const EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   static const GLfloat quad[] = {-1, -1, 0, 0, 1, -1, 1, 0, -1, 1, 0, 1, 1, 1, 1, 1};
   int W = argc > 2 ? atoi(argv[1]) : 64, H = argc > 2 ? atoi(argv[2]) : 64;
   int TW = argc > 4 ? atoi(argv[3]) : 16, TH = argc > 4 ? atoi(argv[4]) : 16;
   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLConfig cfg;
   EGLint n = 0;
   unsigned char *tex = malloc((size_t)TW * TH * 4), *px = malloc((size_t)W * H * 4);
   int bad = 0, ties = 0, first = -1;
   const int mod = getenv("SGX_TEXCHECK_MOD") ? atoi(getenv("SGX_TEXCHECK_MOD")) : 0;
   static const GLfloat colour[4] = {0.5f, 0.75f, 1.0f, 1.0f};
   double tol = getenv("SGX_TEXCHECK_TOL") ? atof(getenv("SGX_TEXCHECK_TOL")) : 0;

   if (!eglInitialize(dpy, NULL, NULL) || !eglChooseConfig(dpy, cattr, &cfg, 1, &n) || !n)
      return 2;
   EGLint sattr[] = {EGL_WIDTH, W, EGL_HEIGHT, H, EGL_NONE};
   EGLSurface surf = eglCreatePbufferSurface(dpy, cfg, sattr);
   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);

   if (!surf || !ctx || !eglMakeCurrent(dpy, surf, surf, ctx))
      return 2;
   printf("%s, %dx%d, texture %dx%d\n", (const char *)glGetString(GL_RENDERER), W, H, TW,
          TH);

   for (int y = 0; y < TH; y++)
      for (int x = 0; x < TW; x++) {
         unsigned char *t = tex + ((size_t)y * TW + x) * 4;

         t[0] = (unsigned char)(x * 255 / (TW > 1 ? TW - 1 : 1));
         t[1] = (unsigned char)(y * 255 / (TH > 1 ? TH - 1 : 1));
         t[2] = (unsigned char)((x * 7 + y * 13) & 0xff);
         t[3] = 0xff;
      }
   GLuint t;
   glGenTextures(1, &t);
   glBindTexture(GL_TEXTURE_2D, t);
   glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, TW, TH, 0, GL_RGBA, GL_UNSIGNED_BYTE, tex);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

   GLuint p = glCreateProgram();
   glAttachShader(p, shader(GL_VERTEX_SHADER, vs_src));
   glAttachShader(p, shader(GL_FRAGMENT_SHADER, mod ? fs_mod_src : fs_src));
   glBindAttribLocation(p, 0, "pos");
   glBindAttribLocation(p, 1, "tc");
   glBindAttribLocation(p, 2, "col");
   glLinkProgram(p);
   glUseProgram(p);
   glUniform1i(glGetUniformLocation(p, "s"), 0);

   glViewport(0, 0, W, H);
   glClearColor(0, 0, 0, 1);
   glClear(GL_COLOR_BUFFER_BIT);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, quad);
   glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, quad + 2);
   glEnableVertexAttribArray(0);
   glEnableVertexAttribArray(1);
   glVertexAttrib4fv(2, colour);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);

   /* pixel (x, y), y up, samples texel (floor((x + 0.5) * TW / W), the same in y) */
   for (int y = 0; y < H; y++)
      for (int x = 0; x < W; x++) {
         double fx = (x + 0.5) * TW / W, fy = (y + 0.5) * TH / H;
         int tx = (int)fx, ty = (int)fy;
         const unsigned char *g = px + ((size_t)y * W + x) * 4,
                             *w = tex + ((size_t)ty * TW + tx) * 4;
         bool ex = tx > 0 && fx - tx <= tol, ey = ty > 0 && fy - ty <= tol, tie = false;

         /* on an edge: the texel before it is right too */
         for (int dy = 0; dy <= ey && !tie; dy++)
            for (int dx = 0; dx <= ex && !tie; dx++) {
               const unsigned char *a = tex + ((size_t)(ty - dy) * TW + tx - dx) * 4;

               tie = (dx || dy) && same(g, a, mod ? colour : NULL);
            }
         if (tie) {
            ties++;
            continue;
         }
         if (!same(g, w, mod ? colour : NULL)) {
            if (first < 0) {
               first = y * W + x;
               printf("first wrong (%d,%d): %02x%02x%02x%02x want texel (%d,%d) "
                      "%02x%02x%02x%02x\n",
                      x, y, g[0], g[1], g[2], g[3], tx, ty, w[0], w[1], w[2], w[3]);
            }
            bad++;
         }
      }
   printf("tex      %d/%d pixels right (%d ties), GL error %#x: %s\n", W * H - bad, W * H,
          ties, glGetError(), bad ? "FAIL" : "ok");
   return bad != 0;
}
