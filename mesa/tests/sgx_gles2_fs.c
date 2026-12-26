/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_gles2_fs: one full-frame draw per kind of fragment program, each read
 * back on a 32x32 pbuffer: the color expected, the color at the center and
 * how many pixels hold it. A varying alone, a constant, a uniform alone,
 * arithmetic on a varying, a uniform in arithmetic, a uniform compared (as
 * dEQP's shader cases end), and a texture scaled and biased by uniforms (as
 * dEQP's texture cases draw). With an argument, only the cases whose
 * number is in it run ("25" runs 2 and 5).
 *
 *   EGL_PLATFORM=surfaceless ./sgx_gles2_fs [cases]
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>

#define W 32
#define H 32

static const char *vs =
   "attribute vec2 pos;\n"
   "varying vec4 v;\n"
   "void main() { v = vec4(0.5, 0.25, 0.75, 1.0); gl_Position = vec4(pos, 0.0, 1.0); }\n";

static const struct fcase {
   const char *name, *fs;
   unsigned char want[4];
} cases[] = {
   {"varying alone", "varying mediump vec4 v;\nvoid main() { gl_FragColor = v; }\n",
    {128, 64, 191, 255}},
   {"constant", "void main() { gl_FragColor = vec4(0.0, 1.0, 0.0, 1.0); }\n", {0, 255, 0, 255}},
   {"uniform alone", "uniform mediump vec4 u;\nvoid main() { gl_FragColor = u; }\n",
    {255, 128, 64, 255}},
   {"varying arithmetic",
    "varying mediump vec4 v;\nvoid main() { gl_FragColor = vec4(v.x, v.x, v.x, 1.0); }\n",
    {128, 128, 128, 255}},
   {"uniform arithmetic",
    "uniform mediump vec4 u;\nvarying mediump vec4 v;\n"
    "void main() { gl_FragColor = u * v.x; }\n",
    {128, 64, 32, 128}},
   {"uniform compared",
    "precision mediump float;\nuniform float r;\n"
    "void main() { const float c = 10.0; bool ok = abs(c - r) <= 0.5;\n"
    "  gl_FragColor = vec4(ok, ok, ok, 1.0); }\n",
    {255, 255, 255, 255}},
   {"texture scaled",
    "precision mediump float;\nuniform sampler2D s;\nuniform vec4 sc, bi;\n"
    "void main() { gl_FragColor = texture2D(s, vec2(0.5)) * sc + bi; }\n",
    {128, 64, 191, 255}},
};

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = glCreateShader(type);
   GLint ok = 0;

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      char log[1024] = "";

      glGetShaderInfoLog(s, sizeof(log), NULL, log);
      printf("compile: %s\n", log);
      exit(2);
   }
   return s;
}

static int
near(const unsigned char *a, const unsigned char *b)
{
   for (int i = 0; i < 4; i++)
      if (abs(a[i] - b[i]) > 2)
         return 0;
   return 1;
}

int
main(int argc, char **argv)
{
   static const GLfloat quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
   static const EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE,
                               EGL_PBUFFER_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                               EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
   static const EGLint pa[] = {EGL_WIDTH, W, EGL_HEIGHT, H, EGL_NONE};
   static const EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   /* the texture: 2x2, every texel (0.5, 0.25, 0.75, 1) times 2, less 0.5 */
   static const unsigned char tex[4][4] = {
      {255, 191, 255, 255}, {255, 191, 255, 255}, {255, 191, 255, 255}, {255, 191, 255, 255}};
   static unsigned char px[W * H * 4];
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint major, minor, n = 0;
   EGLConfig cfg;
   EGLSurface s;
   EGLContext x;
   GLuint vsh, t;
   int bad = 0;

   setvbuf(stdout, NULL, _IONBF, 0);
   if (!eglInitialize(d, &major, &minor) || !eglChooseConfig(d, ca, &cfg, 1, &n) || n < 1) {
      printf("EGL: 0x%x\n", eglGetError());
      return 2;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   s = eglCreatePbufferSurface(d, cfg, pa);
   x = eglCreateContext(d, cfg, EGL_NO_CONTEXT, xa);
   if (s == EGL_NO_SURFACE || x == EGL_NO_CONTEXT || !eglMakeCurrent(d, s, s, x)) {
      printf("context: 0x%x\n", eglGetError());
      return 2;
   }
   vsh = shader(GL_VERTEX_SHADER, vs);
   glGenTextures(1, &t);
   glBindTexture(GL_TEXTURE_2D, t);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, tex);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glViewport(0, 0, W, H);

   for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
      const struct fcase *c = &cases[i];
      const unsigned char *m = px + ((H / 2) * W + W / 2) * 4;
      GLuint p = glCreateProgram();
      GLint loc;
      int same = 0;

      if (argc > 1 && !strchr(argv[1], '0' + i))
         continue;
      glAttachShader(p, vsh);
      glAttachShader(p, shader(GL_FRAGMENT_SHADER, c->fs));
      glBindAttribLocation(p, 0, "pos");
      glLinkProgram(p);
      glUseProgram(p);
      if ((loc = glGetUniformLocation(p, "u")) >= 0)
         glUniform4f(loc, 1.0f, 0.5f, 0.25f, 1.0f);
      if ((loc = glGetUniformLocation(p, "r")) >= 0)
         glUniform1f(loc, 10.0f);
      if ((loc = glGetUniformLocation(p, "s")) >= 0)
         glUniform1i(loc, 0);
      if ((loc = glGetUniformLocation(p, "sc")) >= 0)
         glUniform4f(loc, 0.5f, 0.5f, 0.5f, 0.5f);
      if ((loc = glGetUniformLocation(p, "bi")) >= 0)
         glUniform4f(loc, 0.0f, -0.125f, 0.25f, 0.5f);
      glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
      glEnableVertexAttribArray(0);
      glClearColor(1, 0, 1, 0);
      glClear(GL_COLOR_BUFFER_BIT);
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
      for (int k = 0; k < W * H; k++)
         same += !memcmp(px + k * 4, m, 4);
      printf("%u %-18s want %02x%02x%02x%02x center %02x%02x%02x%02x (%d of %d px) %s\n", i,
             c->name, c->want[0], c->want[1], c->want[2], c->want[3], m[0], m[1], m[2], m[3],
             same, W * H, near(m, c->want) && same == W * H ? "ok" : "WRONG");
      bad += !(near(m, c->want) && same == W * H);
      glDeleteProgram(p);
   }
   printf("RESULT %s\n", bad ? "FAIL" : "PASS");
   eglTerminate(d);
   return bad ? 1 : 0;
}
