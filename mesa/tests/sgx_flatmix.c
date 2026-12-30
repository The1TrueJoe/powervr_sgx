/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_flatmix: a flat and a smooth output of one attribute. The driver gives such a vertex program a second
 * copy of the attribute, taken from each primitive's last vertex (sgx_program.c copy_flat_inputs). A strip of
 * two triangles is drawn with a value a vertex, from arrays and from a buffer: the red is flat, the last
 * vertex's in every pixel of its triangle, and the green goes from vertex to vertex.
 *
 * Exits 1 for a wrong pixel. Built and run as sgx_e3probe544.c says.
 */

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define P_SIDE     64
#define P_CHANNELS 4
#define P_VERTS    4
#define P_ERROR    1.5f /* of 255 */

/* the strip: bottom left, bottom right, top left, top right */
static const GLfloat verts[P_VERTS][3] = {{-1, -1, 0.0f}, {1, -1, 0.25f}, {-1, 1, 0.5f}, {1, 1, 1.0f}};

static GLuint
shader(GLenum kind, const char *src)
{
   GLuint s = glCreateShader(kind);
   GLint ok = 0;

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok)
      exit(2);
   return s;
}

int
main(void)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   const EGLint want[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                          EGL_RED_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
   const EGLint version[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
   static uint8_t px[P_SIDE * P_SIDE * P_CHANNELS];
   EGLConfig cfg;
   EGLint n = 0;
   unsigned bad = 0;

   if (!eglInitialize(d, NULL, NULL) || !eglChooseConfig(d, want, &cfg, 1, &n) || !n)
      return 2;
   EGLContext c = eglCreateContext(d, cfg, EGL_NO_CONTEXT, version);
   if (!eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, c))
      return 2;

   GLuint prog = glCreateProgram(), fbo, rb, vbo;

   glAttachShader(prog, shader(GL_VERTEX_SHADER,
                               "#version 300 es\nlayout(location = 0) in vec3 a; flat out highp float f;\n"
                               "out highp float s; void main() { gl_Position = vec4(a.xy, 0.0, 1.0);\n"
                               "  f = a.z; s = a.z; }\n"));
   glAttachShader(prog, shader(GL_FRAGMENT_SHADER,
                               "#version 300 es\nprecision highp float; flat in float f; in float s;\n"
                               "out vec4 o; void main() { o = vec4(f, s, 0.0, 1.0); }\n"));
   glLinkProgram(prog);
   glUseProgram(prog);
   glGenRenderbuffers(1, &rb);
   glBindRenderbuffer(GL_RENDERBUFFER, rb);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, P_SIDE, P_SIDE);
   glGenFramebuffers(1, &fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
   glViewport(0, 0, P_SIDE, P_SIDE);
   glEnableVertexAttribArray(0);
   glGenBuffers(1, &vbo);
   for (unsigned buffer = 0; buffer < 2; buffer++) {
      unsigned wrong = 0;

      if (buffer) {
         glBindBuffer(GL_ARRAY_BUFFER, vbo);
         glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
      }
      glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, buffer ? NULL : verts);
      glClear(GL_COLOR_BUFFER_BIT);
      glDrawArrays(GL_TRIANGLE_STRIP, 0, P_VERTS);
      glReadPixels(0, 0, P_SIDE, P_SIDE, GL_RGBA, GL_UNSIGNED_BYTE, px);
      for (unsigned y = 0; y < P_SIDE; y++) {
         for (unsigned x = 0; x < P_SIDE; x++) {
            const float u = (x + 0.5f) / P_SIDE, v = (y + 0.5f) / P_SIDE;
            const uint8_t *g = &px[(y * P_SIDE + x) * P_CHANNELS];

            if (x + y == P_SIDE - 1)
               continue; /* the shared edge */
            const int upper = x + y >= P_SIDE;
            const float f = verts[upper ? 3 : 2][2];
            const float s = upper ? verts[3][2] + (1 - u) * (verts[2][2] - verts[3][2]) +
                                       (1 - v) * (verts[1][2] - verts[3][2])
                                  : verts[0][2] + u * (verts[1][2] - verts[0][2]) + v * (verts[2][2] - verts[0][2]);

            if (fabsf(g[0] - f * 255) > P_ERROR || fabsf(g[1] - s * 255) > P_ERROR) {
               if (!wrong++)
                  printf("%u,%u: %u %u, not %.1f %.1f\n", x, y, g[0], g[1], f * 255, s * 255);
            }
         }
      }
      printf("%s: %u wrong pixels\n", buffer ? "a buffer" : "arrays", wrong);
      bad += wrong;
   }
   printf("GL error %#x\n", glGetError());
   return bad != 0;
}
