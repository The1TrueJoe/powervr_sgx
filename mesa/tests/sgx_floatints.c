/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * Integer and boolean uniforms of a GLSL ES 1.00 program, which runs its
 * integers as floats (#336).
 *
 * st uploads such uniforms as integer words, a boolean's true as ~0, and the
 * driver turns them into the floats the program reads: an integer's value,
 * a boolean's 1.0 or 0.0.  Each check below sets one bit of the pixel when
 * it fails:
 *
 *   1  bool and bvec3 uniforms against literals and against another bvec3
 *      uniform (dEQP's reference compare)
 *   2  int and ivec2 uniforms, negative and past 2^15
 *   4  s[i] of a struct array mixing float, int and bool members, i a
 *      uniform: each member's words converted by its own type
 *   8  arithmetic on an int uniform
 *
 * The draw runs once for each i, then once more into an RGB565 FBO.  That
 * variant packs its colour with integer ops, so it keeps native integers: the
 * check fails if the driver says it compiled a program that did not compile
 * (an integer-as-float attempt it then redid with native integers).  Run it with and without
 * SGX_DEBUG=nativeints (every program on native integers):
 *
 *   SGX_DEBUG=hangabort EGL_PLATFORM=surfaceless LD_LIBRARY_PATH=<lib> \
 *     ./sgx_floatints
 */

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define W 16
#define H 16

static const char *vs =
   "attribute vec4 a;\n"
   "void main() { gl_Position = a; }\n";

static const char *fs =
   "precision mediump float;\n"
   "struct S { float f; int i; bool b; vec2 v; };\n"
   "uniform bool ub;\n"
   "uniform bvec3 ubv, uref;\n"
   "uniform int ui;\n"
   "uniform ivec2 uiv;\n"
   "uniform S s[3];\n"
   "uniform int idx;\n"
   "void main() {\n"
   "   float bad = 0.0;\n"
   "   if (!ub || !all(equal(ubv, bvec3(true, false, true))) ||\n"
   "       !all(equal(ubv, uref)) || ubv != uref)\n"
   "      bad += 1.0;\n"
   "   if (ui != -7 || uiv != ivec2(3, 40000))\n"
   "      bad += 2.0;\n"
   "   S e = s[idx];\n"
   "   if (e.f != float(idx) + 0.5 || e.i != idx * 10 - 5 ||\n"
   "       e.b != (idx != 1) || e.v != vec2(float(idx), -1.0))\n"
   "      bad += 4.0;\n"
   "   if (float(ui) * 0.5 != -3.5 || ui * 3 + 1 != -20)\n"
   "      bad += 8.0;\n"
   "   gl_FragColor = vec4(bad / 255.0, bad == 0.0 ? 1.0 : 0.0, 0.0, 1.0);\n"
   "}\n";

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = glCreateShader(type);
   GLint ok;
   char log[1024];

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      glGetShaderInfoLog(s, sizeof log, NULL, log);
      fprintf(stderr, "compile: %s\n", log);
      exit(2);
   }
   return s;
}

int
main(void)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint n, ca[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   EGLint cfa[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                   EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_NONE};
   EGLint sa[] = {EGL_WIDTH, W, EGL_HEIGHT, H, EGL_NONE};
   EGLConfig cfg;

   if (!eglInitialize(d, NULL, NULL) ||
       !eglChooseConfig(d, cfa, &cfg, 1, &n) || n < 1) {
      fprintf(stderr, "no EGL config\n");
      return 2;
   }
   EGLSurface surf = eglCreatePbufferSurface(d, cfg, sa);
   EGLContext ctx = eglCreateContext(d, cfg, EGL_NO_CONTEXT, ca);
   if (!eglMakeCurrent(d, surf, surf, ctx)) {
      fprintf(stderr, "no context\n");
      return 2;
   }

   GLuint p = glCreateProgram();
   glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
   glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   glBindAttribLocation(p, 0, "a");
   glLinkProgram(p);
   GLint ok;
   glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      fprintf(stderr, "link failed\n");
      return 2;
   }
   glUseProgram(p);

   glUniform1i(glGetUniformLocation(p, "ub"), 1);
   glUniform3i(glGetUniformLocation(p, "ubv"), 1, 0, 1);
   glUniform3i(glGetUniformLocation(p, "uref"), 1, 0, 1);
   glUniform1i(glGetUniformLocation(p, "ui"), -7);
   glUniform2i(glGetUniformLocation(p, "uiv"), 3, 40000);
   for (int i = 0; i < 3; i++) {
      char name[32];

      snprintf(name, sizeof name, "s[%d].f", i);
      glUniform1f(glGetUniformLocation(p, name), i + 0.5f);
      snprintf(name, sizeof name, "s[%d].i", i);
      glUniform1i(glGetUniformLocation(p, name), i * 10 - 5);
      snprintf(name, sizeof name, "s[%d].b", i);
      glUniform1i(glGetUniformLocation(p, name), i != 1);
      snprintf(name, sizeof name, "s[%d].v", i);
      glUniform2f(glGetUniformLocation(p, name), (float)i, -1.0f);
   }

   static const float quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
   glEnableVertexAttribArray(0);
   glViewport(0, 0, W, H);

   int fails = 0;
   for (int i = 0; i < 3; i++) {
      unsigned char px[4];

      glUniform1i(glGetUniformLocation(p, "idx"), i);
      glClearColor(0, 0, 1, 1);
      glClear(GL_COLOR_BUFFER_BIT);
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      glReadPixels(W / 2, H / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
      int pass = px[0] == 0 && px[1] == 255 && px[2] == 0;
      printf("i=%d: %s (checks failed %#x, pixel %u %u %u)\n", i,
             pass ? "pass" : "FAIL", px[0], px[0], px[1], px[2]);
      fails += !pass;
   }

   /* the RGB565 colour buffer's variant, the driver's stderr captured */
   GLuint fb, rb;
   FILE *log = tmpfile();
   int err = dup(2);
   char text[4096] = "";
   unsigned char px[4];

   glGenFramebuffers(1, &fb);
   glGenRenderbuffers(1, &rb);
   glBindFramebuffer(GL_FRAMEBUFFER, fb);
   glBindRenderbuffer(GL_RENDERBUFFER, rb);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_RGB565, W, H);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
   glUniform1i(glGetUniformLocation(p, "idx"), 2);
   fflush(stderr);
   if (log)
      dup2(fileno(log), 2);
   glClear(GL_COLOR_BUFFER_BIT);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   glReadPixels(W / 2, H / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   fflush(stderr);
   dup2(err, 2);
   if (log) {
      rewind(log);
      text[fread(text, 1, sizeof text - 1, log)] = 0;
      fclose(log);
   }
   fputs(text, stderr);
   int pass = px[0] == 0 && px[1] == 255 && px[2] == 0 &&
              !strstr(text, "did not compile");
   printf("rgb565: %s (pixel %u %u %u%s)\n", pass ? "pass" : "FAIL", px[0],
          px[1], px[2], strstr(text, "did not compile") ? ", a compile failed" : "");
   fails += !pass;

   printf("%s\n", fails ? "FAIL" : "PASS");
   return fails ? 1 : 0;
}
