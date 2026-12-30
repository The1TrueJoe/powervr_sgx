/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_vsexec BODY WORD...: what a vertex program makes of some words. BODY is GLSL ES 3.00 that sets the uvec2 o
 * from the uint i (and the vec2 f, i's halves as whole floats); a point a WORD (hexadecimal) is drawn into a
 * pixel of its own of an RG32UI target, o a flat varying, and each pixel is printed beside its word. A @ in
 * BODY is a space.
 *
 *   sgx_vsexec 'o = floatBitsToUint(unpackHalf2x16(i));' 3c00 bc003800
 *
 * Built and run as sgx_e3probe544.c says.
 */

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <stdio.h>
#include <stdlib.h>

#define P_WORDS_MAX 64
#define P_WIDTH     64
#define P_HALF_BITS 16
#define P_HALF_MASK 0xffffu
#define P_UNDRAWN   0xdeadbeefu

static GLuint
shader(GLenum kind, const char *src)
{
   GLuint s = glCreateShader(kind);
   GLint ok = 0;
   char log[1024];

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      glGetShaderInfoLog(s, sizeof(log), NULL, log);
      fprintf(stderr, "shader: %s\n", log);
      exit(2);
   }
   return s;
}

int
main(int argc, char **argv)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   const EGLint want[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE};
   const EGLint version[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
   static char vs[16384];
   static GLuint words[P_WORDS_MAX], got[P_WIDTH][4];
   static GLfloat at[P_WORDS_MAX][4], halves[P_WORDS_MAX][2];
   int count = argc - 2;
   EGLConfig cfg;
   EGLint n = 0;

   if (count < 1 || count > P_WORDS_MAX) {
      fprintf(stderr, "usage: sgx_vsexec BODY WORD...\n");
      return 2;
   }
   if (!eglInitialize(d, NULL, NULL) || !eglChooseConfig(d, want, &cfg, 1, &n) || !n)
      return 2;
   EGLContext c = eglCreateContext(d, cfg, EGL_NO_CONTEXT, version);
   if (!eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, c))
      return 2;
   for (char *b = argv[1]; *b; b++)
      *b = *b == '@' ? ' ' : *b;
   for (int k = 0; k < count; k++) {
      words[k] = (GLuint)strtoul(argv[2 + k], NULL, 16);
      halves[k][0] = words[k] & P_HALF_MASK;
      halves[k][1] = words[k] >> P_HALF_BITS;
      at[k][0] = (k + 0.5f) / P_WIDTH * 2.0f - 1.0f;
      at[k][3] = 1.0f;
   }
   snprintf(vs, sizeof(vs),
            "#version 300 es\nprecision highp float; precision highp int;\n"
            "layout(location = 0) in vec4 p; layout(location = 1) in uint i; layout(location = 2) in vec2 f;\n"
            "flat out uvec2 o;\nvoid main() { gl_Position = p; gl_PointSize = 1.0; %s }\n", argv[1]);

   GLuint prog = glCreateProgram(), fbo, rb;
   GLint ok = 0;

   glAttachShader(prog, shader(GL_VERTEX_SHADER, vs));
   glAttachShader(prog, shader(GL_FRAGMENT_SHADER, "#version 300 es\nprecision highp float; precision highp int;\n"
                                                   "flat in uvec2 o; out uvec2 c; void main() { c = o; }\n"));
   glLinkProgram(prog);
   glGetProgramiv(prog, GL_LINK_STATUS, &ok);
   if (!ok) {
      fprintf(stderr, "the program did not link\n");
      return 2;
   }
   glUseProgram(prog);
   glGenRenderbuffers(1, &rb);
   glBindRenderbuffer(GL_RENDERBUFFER, rb);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_RG32UI, P_WIDTH, 1);
   glGenFramebuffers(1, &fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
   glViewport(0, 0, P_WIDTH, 1);
   glClearBufferuiv(GL_COLOR, 0, (const GLuint[]){P_UNDRAWN, P_UNDRAWN, 0, 0});
   glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, at);
   glVertexAttribIPointer(1, 1, GL_UNSIGNED_INT, 0, words);
   glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, 0, halves);
   for (GLuint a = 0; a < 3; a++)
      glEnableVertexAttribArray(a);
   glDrawArrays(GL_POINTS, 0, count);
   glReadPixels(0, 0, P_WIDTH, 1, GL_RGBA_INTEGER, GL_UNSIGNED_INT, got);
   for (int k = 0; k < count; k++)
      printf("%08x: %08x %08x\n", words[k], got[k][0], got[k][1]);
   printf("GL error %#x\n", glGetError());
   return 0;
}
