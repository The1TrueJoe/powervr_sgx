/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * A depth texture's ZLS copy (sgx_zls_copy_gpu) with the texture bound at a
 * unit other than 0, as a deferred renderer's lighting pass binds it (#646).
 * u_blitter's copy binds unit 0 alone, and its draw once found the depth
 * texture still bound at unit 1, asked for its copy again and recursed until
 * the stack ran out.
 *
 * A 100x60 GL_DEPTH_COMPONENT24 texture (NPOT: not sampled in place, so the
 * GPU copies it) takes a render of depth 0.25 on its left half and 0.75 on
 * its right, then three draws into a 100x60 RGBA8 target:
 *
 *   1 color at unit 0, depth at unit 1, both sampled: red = depth,
 *     green = the color texture's green (0.5)
 *   2 the same after another depth render (0.5 everywhere): red = 0.5
 *   3 depth at unit 1, left bound but only unit 0 sampled: green = 0.5
 *   4 then sampled, after 3's depth render (0.75): red = 0.75
 *
 *   sgx_zlscopy_units   exit 0 when every pixel is within 2 of what it
 *                       should be, 1 when not, 2 without ES3; a crash is
 *                       the bug
 *
 * zig cc -target x86-linux-gnu.2.36 -isystem <root>/usr/include \
 *   -o sgx_zlscopy_units sgx_zlscopy_units.c \
 *   <root>/usr/lib/i386-linux-gnu/libEGL.so.1 \
 *   <root>/usr/lib/i386-linux-gnu/libGLESv2.so.2
 */
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <stdio.h>
#include <stdlib.h>

#define W 100
#define H 60

static const char *vs = "#version 300 es\n"
                        "in vec2 a; out vec2 uv;\n"
                        "uniform float z;\n"
                        "void main(){ uv = a * 0.5 + 0.5;\n"
                        "  gl_Position = vec4(a, z, 1.0); }\n";

static GLuint
prog(const char *fs)
{
   const char *src[2] = {vs, fs};
   GLenum ty[2] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER};
   GLuint p = glCreateProgram();
   GLint ok;

   for (int i = 0; i < 2; i++) {
      GLuint s = glCreateShader(ty[i]);

      glShaderSource(s, 1, &src[i], NULL);
      glCompileShader(s);
      glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
      if (!ok) {
         char l[1024];

         glGetShaderInfoLog(s, sizeof l, NULL, l);
         fprintf(stderr, "shader: %s\n", l);
         exit(2);
      }
      glAttachShader(p, s);
   }
   glBindAttribLocation(p, 0, "a");
   glLinkProgram(p);
   glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      fprintf(stderr, "link failed\n");
      exit(2);
   }
   return p;
}

/* a quad over x0..x1 (clip space) at depth z (window 0.5 z + 0.5) */
static void
quad(GLuint p, float x0, float x1, float z)
{
   const float a[] = {x0, -1, x1, -1, x0, 1, x0, 1, x1, -1, x1, 1};

   glUseProgram(p);
   glUniform1f(glGetUniformLocation(p, "z"), z);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, a);
   glDrawArrays(GL_TRIANGLES, 0, 6);
}

static int
check(const char *name, int want_r_left, int want_r_right, int want_g)
{
   static unsigned char px[W * H * 4];
   int bad = 0, first = -1;

   glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (int i = 0; i < W * H; i++) {
      int x = i % W;
      int wr = x < W / 2 ? want_r_left : want_r_right;

      /* (the column at the split may take either side) */
      if (x == W / 2 - 1 || x == W / 2)
         continue;
      if ((wr >= 0 && abs(px[i * 4] - wr) > 2) ||
          abs(px[i * 4 + 1] - want_g) > 2) {
         bad++;
         if (first < 0)
            first = i;
      }
   }
   printf("%-28s %s, %d of %d pixels differ", name, bad ? "FAIL" : "OK", bad,
          W * H);
   if (first >= 0)
      printf(" (first at %d,%d: %02x %02x)", first % W, first / W,
             px[first * 4], px[first * 4 + 1]);
   printf("\n");
   return bad != 0;
}

int
main(void)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLConfig c;
   EGLint n = 0;

   if (!eglInitialize(d, NULL, NULL)) {
      fprintf(stderr, "eglInitialize failed\n");
      return 2;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE,
                  EGL_PBUFFER_BIT, EGL_NONE};
   EGLint pa[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
   EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
   if (!eglChooseConfig(d, ca, &c, 1, &n) || n < 1) {
      fprintf(stderr, "no ES3 config\n");
      return 2;
   }
   EGLSurface sf = eglCreatePbufferSurface(d, c, pa);
   EGLContext x = eglCreateContext(d, c, EGL_NO_CONTEXT, xa);
   if (x == EGL_NO_CONTEXT || !eglMakeCurrent(d, sf, sf, x)) {
      fprintf(stderr, "no ES3 context (0x%x)\n", eglGetError());
      return 2;
   }
   printf("%s, %s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION));

   /* the depth texture, its FBO (a color buffer too: what a G-buffer has) */
   GLuint dt, ct, src, rb, fbz, fbo;
   glGenTextures(1, &dt);
   glBindTexture(GL_TEXTURE_2D, dt);
   glTexStorage2D(GL_TEXTURE_2D, 1, GL_DEPTH_COMPONENT24, W, H);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glGenRenderbuffers(1, &rb);
   glBindRenderbuffer(GL_RENDERBUFFER, rb);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, W, H);
   glGenFramebuffers(1, &fbz);
   glBindFramebuffer(GL_FRAMEBUFFER, fbz);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                             GL_RENDERBUFFER, rb);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D,
                          dt, 0);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      fprintf(stderr, "depth FBO incomplete\n");
      return 2;
   }

   /* the color texture at unit 0: green 0.5 */
   static unsigned char g[W * H * 4];
   for (int i = 0; i < W * H; i++) {
      g[i * 4 + 1] = 128;
      g[i * 4 + 3] = 255;
   }
   glGenTextures(1, &src);
   glBindTexture(GL_TEXTURE_2D, src);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                g);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

   /* the target the lighting draws go into */
   glGenTextures(1, &ct);
   glBindTexture(GL_TEXTURE_2D, ct);
   glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, W, H);
   glGenFramebuffers(1, &fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                          ct, 0);

   GLuint fill = prog("#version 300 es\nprecision highp float;\n"
                      "out vec4 o; void main(){ o = vec4(1.0); }\n");
   GLuint both = prog("#version 300 es\nprecision highp float;\n"
                      "uniform sampler2D c; uniform sampler2D d;\n"
                      "in vec2 uv; out vec4 o;\n"
                      "void main(){ o = vec4(texture(d, uv).r,\n"
                      "  texture(c, uv).g, 0.0, 1.0); }\n");
   GLuint one = prog("#version 300 es\nprecision highp float;\n"
                     "uniform sampler2D c; in vec2 uv; out vec4 o;\n"
                     "void main(){ o = vec4(0.0, texture(c, uv).g, 0.0, 1.0); }\n");
   glUseProgram(both);
   glUniform1i(glGetUniformLocation(both, "c"), 0);
   glUniform1i(glGetUniformLocation(both, "d"), 1);
   glUseProgram(one);
   glUniform1i(glGetUniformLocation(one, "c"), 0);

   glViewport(0, 0, W, H);
   glActiveTexture(GL_TEXTURE0);
   glBindTexture(GL_TEXTURE_2D, src);
   glActiveTexture(GL_TEXTURE1);
   glBindTexture(GL_TEXTURE_2D, dt);
   int fails = 0;

   /* the depth render: window depth 0.25 left, 0.75 right */
   glBindFramebuffer(GL_FRAMEBUFFER, fbz);
   glEnable(GL_DEPTH_TEST);
   glDepthFunc(GL_ALWAYS);
   glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
   quad(fill, -1, 0, -0.5f);
   quad(fill, 0, 1, 0.5f);
   glDisable(GL_DEPTH_TEST);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glClear(GL_COLOR_BUFFER_BIT);
   quad(both, -1, 1, 0);
   fails += check("1 depth at unit 1", 64, 191, 128);

   /* again, a newer depth: the copy runs again */
   glBindFramebuffer(GL_FRAMEBUFFER, fbz);
   glEnable(GL_DEPTH_TEST);
   quad(fill, -1, 1, 0);
   glDisable(GL_DEPTH_TEST);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glClear(GL_COLOR_BUFFER_BIT);
   quad(both, -1, 1, 0);
   fails += check("2 newer depth at unit 1", 128, 128, 128);

   /* bound at unit 1, not sampled */
   glBindFramebuffer(GL_FRAMEBUFFER, fbz);
   glEnable(GL_DEPTH_TEST);
   quad(fill, -1, 1, 0.5f);
   glDisable(GL_DEPTH_TEST);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glClear(GL_COLOR_BUFFER_BIT);
   quad(one, -1, 1, 0);
   fails += check("3 depth bound, unsampled", 0, 0, 128);
   /* then sampled: what 3 left uncopied is copied now */
   glClear(GL_COLOR_BUFFER_BIT);
   quad(both, -1, 1, 0);
   fails += check("4 then sampled", 191, 191, 128);

   printf("glGetError 0x%x\nresult: %d failed\n", glGetError(), fails);
   return fails ? 1 : 0;
}
