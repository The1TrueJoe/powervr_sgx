/*
 * SPDX-License-Identifier: MIT
 * Copyright © 2026 Andrew Haines
 *
 * varysum: one GLES2 draw whose pixel program reads its varyings only through
 * additions, negations and products by constants, the arithmetic the SGX544's
 * fragment layout moves into the vertex program (sgx_vary_sum.c). For
 * check.sh, which runs the programs the driver made on the simulator: the
 * vertex program passes its two attributes on as v0 and v1, and the case names
 * what the pixel program makes of them.
 *
 *   varysum CASE    CASE: sum (v0 + v1), lin ((v0 - v1) * 0.5 + 0.25) or
 *                   neg (1.0 - v0)
 *
 * EGL_PLATFORM=surfaceless, a pbuffer. Exit 0 when the draw was made.
 */
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <stdio.h>
#include <string.h>

#define VARYSUM_TARGET_PX   16
#define VARYSUM_VERTS       3
#define VARYSUM_VEC4_COMPS  4
#define VARYSUM_LOG_BYTES   1024
/* the attribute locations, which check.sh reads as pa4 (a0) and pa8 (a1) */
#define VARYSUM_ATTR_POS    0
#define VARYSUM_ATTR_A0     1
#define VARYSUM_ATTR_A1     2

static const char varysum_vs[] =
   "attribute vec4 a_pos;\n"
   "attribute vec4 a0;\n"
   "attribute vec4 a1;\n"
   "varying vec4 v0;\n"
   "varying vec4 v1;\n"
   "void main() { gl_Position = a_pos; v0 = a0; v1 = a1; }\n";

static const struct {
   const char *name, *fs;
} varysum_cases[] = {
   {"sum", "precision highp float;\nvarying vec4 v0;\nvarying vec4 v1;\n"
           "void main() { gl_FragColor = v0 + v1; }\n"},
   {"lin", "precision highp float;\nvarying vec4 v0;\nvarying vec4 v1;\n"
           "void main() { gl_FragColor = (v0 - v1) * 0.5 + 0.25; }\n"},
   {"neg", "precision highp float;\nvarying vec4 v0;\nvarying vec4 v1;\n"
           "void main() { gl_FragColor = 1.0 - v0; }\n"},
};

/* the same at every vertex, so the pixel program's inputs are the vertex program's outputs
 * (check.sh's VARYSUM_A0 and VARYSUM_A1) */
static const float varysum_a0[VARYSUM_VEC4_COMPS] = {0.2f, 0.4f, 0.6f, 0.8f};
static const float varysum_a1[VARYSUM_VEC4_COMPS] = {0.1f, 0.3f, 0.05f, 0.15f};
static const float varysum_pos[VARYSUM_VERTS][VARYSUM_VEC4_COMPS] = {
   {-1.0f, -1.0f, 0.0f, 1.0f}, {3.0f, -1.0f, 0.0f, 1.0f}, {-1.0f, 3.0f, 0.0f, 1.0f}};

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = glCreateShader(type);
   GLint ok = 0;
   char log[VARYSUM_LOG_BYTES];

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      glGetShaderInfoLog(s, sizeof(log), NULL, log);
      fprintf(stderr, "varysum: shader: %s\n", log);
   }
   return s;
}

int
main(int argc, char **argv)
{
   const char *fs = NULL;
   float a0[VARYSUM_VERTS][VARYSUM_VEC4_COMPS], a1[VARYSUM_VERTS][VARYSUM_VEC4_COMPS];
   static const EGLint cfg_attr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                                     EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_NONE};
   static const EGLint pb_attr[] = {EGL_WIDTH, VARYSUM_TARGET_PX, EGL_HEIGHT, VARYSUM_TARGET_PX,
                                    EGL_NONE};
   static const EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   EGLConfig cfg;
   EGLint n = 0;

   for (unsigned i = 0; argc > 1 && i < sizeof(varysum_cases) / sizeof(varysum_cases[0]); i++)
      if (!strcmp(argv[1], varysum_cases[i].name))
         fs = varysum_cases[i].fs;
   if (!fs) {
      fprintf(stderr, "usage: varysum sum|lin|neg\n");
      return 2;
   }
   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   if (!eglInitialize(dpy, NULL, NULL) || !eglChooseConfig(dpy, cfg_attr, &cfg, 1, &n) || !n) {
      fprintf(stderr, "varysum: no EGL config\n");
      return 1;
   }
   EGLSurface surf = eglCreatePbufferSurface(dpy, cfg, pb_attr);
   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
   if (surf == EGL_NO_SURFACE || ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, surf, surf, ctx)) {
      fprintf(stderr, "varysum: no context\n");
      return 1;
   }
   GLuint p = glCreateProgram();
   glAttachShader(p, shader(GL_VERTEX_SHADER, varysum_vs));
   glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   glBindAttribLocation(p, VARYSUM_ATTR_POS, "a_pos");
   glBindAttribLocation(p, VARYSUM_ATTR_A0, "a0");
   glBindAttribLocation(p, VARYSUM_ATTR_A1, "a1");
   glLinkProgram(p);
   GLint ok = 0;
   glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      fprintf(stderr, "varysum: link failed\n");
      return 1;
   }
   glUseProgram(p);
   for (unsigned v = 0; v < VARYSUM_VERTS; v++) {
      memcpy(a0[v], varysum_a0, sizeof(varysum_a0));
      memcpy(a1[v], varysum_a1, sizeof(varysum_a1));
   }
   glVertexAttribPointer(VARYSUM_ATTR_POS, VARYSUM_VEC4_COMPS, GL_FLOAT, GL_FALSE, 0, varysum_pos);
   glVertexAttribPointer(VARYSUM_ATTR_A0, VARYSUM_VEC4_COMPS, GL_FLOAT, GL_FALSE, 0, a0);
   glVertexAttribPointer(VARYSUM_ATTR_A1, VARYSUM_VEC4_COMPS, GL_FLOAT, GL_FALSE, 0, a1);
   glEnableVertexAttribArray(VARYSUM_ATTR_POS);
   glEnableVertexAttribArray(VARYSUM_ATTR_A0);
   glEnableVertexAttribArray(VARYSUM_ATTR_A1);
   glViewport(0, 0, VARYSUM_TARGET_PX, VARYSUM_TARGET_PX);
   glDrawArrays(GL_TRIANGLES, 0, VARYSUM_VERTS);
   glFinish();
   GLenum err = glGetError();
   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglTerminate(dpy);
   if (err != GL_NO_ERROR) {
      fprintf(stderr, "varysum: GL error 0x%x\n", err);
      return 1;
   }
   return 0;
}
