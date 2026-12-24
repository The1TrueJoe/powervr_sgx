/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * PROBE (not for merging): GL 3.2's depth clamp and multisample textures.
 *
 *   SGX_PROBE_MTE=hex sgx_probe32 dclamp
 *      16x16 cells of a 64x64 FBO, each one quad at a clip z, colored
 *      (gl_FragCoord.z / 2, 1, 0, 1); blue = nothing drawn.  Prints each
 *      cell's center pixel (and two for the ramp).
 *   SGX_PROBE_PBE=D,P,C SGX_PROBE_DUMP=file sgx_probe32 ms
 *      a 72x40 4x RGBA8 renderbuffer, cleared (0, 0, 0x40, 0xff), then a
 *      triangle colored (x, y, 0x80, 0xff) from gl_FragCoord, resolved by
 *      glBlitFramebuffer (the driver dumps the 4x buffer's memory first)
 *
 * EGL_PLATFORM=surfaceless, an ES 3.0 context.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>

static GLuint
program(const char *fs)
{
   static const char *vs = "#version 300 es\n"
                           "in vec4 p;\n"
                           "void main() { gl_Position = p; }\n";
   GLuint p = glCreateProgram();
   const char *src[2] = {vs, fs};
   GLenum type[2] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER};

   for (int i = 0; i < 2; i++) {
      GLuint s = glCreateShader(type[i]);
      GLint ok;
      char log[512];

      glShaderSource(s, 1, &src[i], NULL);
      glCompileShader(s);
      glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
      if (!ok) {
         glGetShaderInfoLog(s, sizeof(log), NULL, log);
         printf("compile: %s\n", log);
         exit(1);
      }
      glAttachShader(p, s);
   }
   glBindAttribLocation(p, 0, "p");
   glLinkProgram(p);
   glUseProgram(p);
   return p;
}

/* a quad over the viewport, z from z0 (left) to z1 (right), w 1 */
static void
quad(float z0, float z1)
{
   const GLfloat v[] = {-1, -1, z0, 1, 1, -1, z1, 1, -1, 1, z0, 1,
                        -1, 1,  z0, 1, 1, -1, z1, 1, 1,  1, z1, 1};

   glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, v);
   glEnableVertexAttribArray(0);
   glDrawArrays(GL_TRIANGLES, 0, 6);
}

static void
cell(int i)
{
   glViewport((i % 4) * 16, (i / 4) * 16, 16, 16);
   glScissor((i % 4) * 16, (i / 4) * 16, 16, 16);
}

static void
px(const char *name, int i, int dx)
{
   GLubyte c[4];

   glReadPixels((i % 4) * 16 + dx, (i / 4) * 16 + 8, 1, 1, GL_RGBA,
                GL_UNSIGNED_BYTE, c);
   printf("%-28s %02x %02x %02x %02x%s\n", name, c[0], c[1], c[2], c[3],
          c[2] == 0xff ? "  (not drawn)" : "");
}

static int
dclamp(void)
{
   GLuint fb, rb[2];

   glGenFramebuffers(1, &fb);
   glBindFramebuffer(GL_FRAMEBUFFER, fb);
   glGenRenderbuffers(2, rb);
   glBindRenderbuffer(GL_RENDERBUFFER, rb[0]);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, 64, 64);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                             GL_RENDERBUFFER, rb[0]);
   glBindRenderbuffer(GL_RENDERBUFFER, rb[1]);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, 64, 64);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                             GL_RENDERBUFFER, rb[1]);
   program("#version 300 es\n"
           "precision highp float;\n"
           "out vec4 c;\n"
           "void main() { c = vec4(gl_FragCoord.z * 0.5, 1.0, 0.0, 1.0); }\n");
   glClearColor(0, 0, 1, 1);
   glClearDepthf(1);
   glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
   glEnable(GL_SCISSOR_TEST);
   /* cells 6 and 7 compare against depth 0 */
   for (int i = 6; i < 8; i++) {
      cell(i);
      glClearDepthf(0);
      glClear(GL_DEPTH_BUFFER_BIT);
   }

   cell(0), quad(0.5f, 0.5f);
   cell(1), quad(1.5f, 1.5f);
   cell(2), quad(-1.5f, -1.5f);
   cell(3), quad(-0.5f, 1.5f);
   glEnable(GL_DEPTH_TEST);
   glDepthFunc(GL_LEQUAL);
   cell(4), quad(1.5f, 1.5f);
   glDepthFunc(GL_GREATER);
   cell(5), quad(1.5f, 1.5f);
   glDepthFunc(GL_GEQUAL);
   cell(6), quad(-1.5f, -1.5f);
   glDepthFunc(GL_LESS);
   cell(7), quad(-1.5f, -1.5f);
   glDisable(GL_DEPTH_TEST);
   glDepthRangef(0.25f, 0.75f);
   cell(8), quad(1.5f, 1.5f);
   cell(9), quad(-1.5f, -1.5f);
   cell(10), quad(0.5f, 0.5f);
   glDepthRangef(0, 1);
   /* a ramp from z 1.5 to 3.5: wholly past the far plane */
   cell(11), quad(1.5f, 3.5f);
   glFinish();

   px("0 z 0.5", 0, 8);
   px("1 z 1.5", 1, 8);
   px("2 z -1.5", 2, 8);
   px("3 ramp -0.5..1.5 left", 3, 2);
   px("3 ramp -0.5..1.5 right", 3, 14);
   px("4 z 1.5 LEQUAL 1.0", 4, 8);
   px("5 z 1.5 GREATER 1.0", 5, 8);
   px("6 z -1.5 GEQUAL 0.0", 6, 8);
   px("7 z -1.5 LESS 0.0", 7, 8);
   px("8 z 1.5 range .25-.75", 8, 8);
   px("9 z -1.5 range .25-.75", 9, 8);
   px("10 z 0.5 range .25-.75", 10, 8);
   px("11 ramp 1.5..3.5 left", 11, 2);
   px("11 ramp 1.5..3.5 right", 11, 14);
   return 0;
}

static int
ms(void)
{
   GLuint fb[2], rb[2];
   GLubyte c[4];

   glGenFramebuffers(2, fb);
   glGenRenderbuffers(2, rb);
   glBindFramebuffer(GL_FRAMEBUFFER, fb[0]);
   glBindRenderbuffer(GL_RENDERBUFFER, rb[0]);
   glRenderbufferStorageMultisample(GL_RENDERBUFFER, 4, GL_RGBA8, 72, 40);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                             GL_RENDERBUFFER, rb[0]);
   glBindFramebuffer(GL_FRAMEBUFFER, fb[1]);
   glBindRenderbuffer(GL_RENDERBUFFER, rb[1]);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, 72, 40);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                             GL_RENDERBUFFER, rb[1]);
   glBindFramebuffer(GL_FRAMEBUFFER, fb[0]);
   printf("status %#x\n", glCheckFramebufferStatus(GL_FRAMEBUFFER));
   program("#version 300 es\n"
           "precision highp float;\n"
           "out vec4 c;\n"
           "void main() { c = vec4(floor(gl_FragCoord.xy) / 255.0,"
           " 128.0 / 255.0, 1.0); }\n");
   glViewport(0, 0, 72, 40);
   glClearColor(0, 0, 0.25f, 1);
   glClear(GL_COLOR_BUFFER_BIT);
   /* slanted edges: x from 4 to 68, y from 2 to 38 */
   const GLfloat v[] = {-0.89f, -0.9f, 0, 1, 0.89f, -0.6f, 0, 1,
                        -0.2f,  0.9f,  0, 1};
   glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, v);
   glEnableVertexAttribArray(0);
   glDrawArrays(GL_TRIANGLES, 0, 3);
   glBindFramebuffer(GL_READ_FRAMEBUFFER, fb[0]);
   glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fb[1]);
   glBlitFramebuffer(0, 0, 72, 40, 0, 0, 72, 40, GL_COLOR_BUFFER_BIT,
                     GL_NEAREST);
   glBindFramebuffer(GL_FRAMEBUFFER, fb[1]);
   glReadPixels(36, 20, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, c);
   printf("resolved (36,20) %02x %02x %02x %02x, error %#x\n", c[0], c[1],
          c[2], c[3], glGetError());
   return 0;
}

int
main(int argc, char **argv)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint maj, min, n = 0;
   EGLConfig cfg;

   if (argc < 2 || !eglInitialize(d, &maj, &min)) {
      printf("usage: sgx_probe32 dclamp|ms\n");
      return 1;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   const EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                        EGL_SURFACE_TYPE, 0, EGL_NONE};
   eglChooseConfig(d, ca, &cfg, 1, &n);
   const EGLint xa[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE};
   EGLContext c = eglCreateContext(d, cfg, EGL_NO_CONTEXT, xa);
   if (c == EGL_NO_CONTEXT ||
       !eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, c)) {
      printf("no ES 3.0 context %#x\n", eglGetError());
      return 1;
   }
   if (!strcmp(argv[1], "dclamp"))
      return dclamp();
   if (!strcmp(argv[1], "ms"))
      return ms();
   return 1;
}
