/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * Vertices rewritten through a persistent map between draws (issue #72):
 * wined3d with GL_ARB_buffer_storage keeps its vertex and index buffers
 * mapped for good and writes each draw's data into them, with no GL call
 * between the write and the draw.  A buffer like that, mapped over a second
 * ago, looked unchanged to the driver's vertex cache, which then served the
 * vertices it gathered on an earlier draw.
 *
 * For each way of mapping (coherent; explicit flush), and for glDrawArrays
 * and glDrawElements with the indices in a mapped buffer too: a full-view
 * quad in one color, drawn after the buffer is over a second old, then
 * rewritten in place in a second and a third color, each drawn and read
 * back.
 *
 *   sgx_persistvbo        PASS, FAIL or SKIP (no GL_ARB_buffer_storage)
 *
 * Surfaceless EGL, desktop GL on a pbuffer.
 */
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#define EGL_EGL_PROTOTYPES 0
#define GL_GLEXT_PROTOTYPES 1
#include <EGL/egl.h>
#include <GL/gl.h>
#include <GL/glext.h>

#define W 64
#define H 64
#define NV 6 /* two triangles */

static PFNEGLGETPROCADDRESSPROC gpa;

static void *
L(const char *n)
{
   void *p = (void *)gpa(n);
   if (!p) {
      fprintf(stderr, "no %s\n", n);
      exit(2);
   }
   return p;
}
#define G(n) static __typeof__(&n) n##_
#define GET(n) n##_ = L(#n)
G(glClearColor);
G(glClear);
G(glReadPixels);
G(glGetError);
G(glGetString);
G(glFinish);
G(glViewport);
G(glDrawArrays);
G(glDrawElements);
G(glGenBuffers);
G(glDeleteBuffers);
G(glBindBuffer);
G(glBufferStorage);
G(glMapBufferRange);
G(glFlushMappedBufferRange);
G(glUnmapBuffer);
G(glCreateShader);
G(glShaderSource);
G(glCompileShader);
G(glGetShaderiv);
G(glCreateProgram);
G(glAttachShader);
G(glBindAttribLocation);
G(glLinkProgram);
G(glGetProgramiv);
G(glUseProgram);
G(glVertexAttribPointer);
G(glEnableVertexAttribArray);

static void
shader(GLuint prog, GLenum type, const char *src)
{
   GLuint s = glCreateShader_(type);
   GLint ok = 0;
   glShaderSource_(s, 1, &src, NULL);
   glCompileShader_(s);
   glGetShaderiv_(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      fprintf(stderr, "shader did not compile\n");
      exit(2);
   }
   glAttachShader_(prog, s);
}

struct vert {
   float p[2], col[4];
};

/* the quad over the whole view in col: as listed (arrays) or reversed, so
 * the indices change with the vertices (elements) */
static void
write_quad(struct vert *v, uint16_t *ix, const float col[4])
{
   static const float c[NV][2] = {{-1, -1}, {1, -1}, {1, 1},
                                  {-1, -1}, {1, 1},  {-1, 1}};

   for (int k = 0; k < NV; k++) {
      int at = ix ? NV - 1 - k : k;

      memcpy(v[at].p, c[k], sizeof(c[k]));
      memcpy(v[at].col, col, 16);
      if (ix)
         ix[k] = at;
   }
}

static int
probe(const char *what, const float col[4])
{
   static const int at[][2] = {{W / 2, H / 2}, {2, 2}, {W - 3, H - 3}};
   uint8_t px[4];

   for (unsigned i = 0; i < sizeof(at) / sizeof(at[0]); i++) {
      glReadPixels_(at[i][0], at[i][1], 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
      for (int c = 0; c < 4; c++)
         if (abs(px[c] - (int)(col[c] * 255.0f + 0.5f)) > 2) {
            printf("FAIL: %s: %d,%d is %u,%u,%u,%u, expected "
                   "%.0f,%.0f,%.0f,%.0f\n",
                   what, at[i][0], at[i][1], px[0], px[1], px[2], px[3],
                   col[0] * 255, col[1] * 255, col[2] * 255, col[3] * 255);
            return 1;
         }
   }
   return 0;
}

/* one case: coherent or explicitly flushed; arrays or elements */
static int
run(int coherent, int elements)
{
   static const float cols[][4] = {
      {1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1}};
   GLbitfield fl = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT |
                   (coherent ? GL_MAP_COHERENT_BIT : 0);
   GLbitfield mfl = fl | (coherent ? 0 : GL_MAP_FLUSH_EXPLICIT_BIT);
   char what[64];
   GLuint b[2];
   struct vert *v;
   uint16_t *ix = NULL;
   int fail = 0;

   glGenBuffers_(2, b);
   glBindBuffer_(GL_ARRAY_BUFFER, b[0]);
   glBufferStorage_(GL_ARRAY_BUFFER, sizeof(struct vert) * NV, NULL, fl);
   v = glMapBufferRange_(GL_ARRAY_BUFFER, 0, sizeof(struct vert) * NV, mfl);
   if (elements) {
      glBindBuffer_(GL_ELEMENT_ARRAY_BUFFER, b[1]);
      glBufferStorage_(GL_ELEMENT_ARRAY_BUFFER, 2 * NV, NULL, fl);
      ix = glMapBufferRange_(GL_ELEMENT_ARRAY_BUFFER, 0, 2 * NV, mfl);
   }
   if (!v || (elements && !ix)) {
      printf("FAIL: persistent map\n");
      return 1;
   }
   glVertexAttribPointer_(0, 2, GL_FLOAT, GL_FALSE, sizeof(struct vert),
                          (void *)0);
   glVertexAttribPointer_(1, 4, GL_FLOAT, GL_FALSE, sizeof(struct vert),
                          (void *)8);

   for (unsigned i = 0; i < 3; i++) {
      write_quad(v, ix, cols[i]);
      if (!coherent) {
         glFlushMappedBufferRange_(GL_ARRAY_BUFFER, 0,
                                   sizeof(struct vert) * NV);
         if (elements)
            glFlushMappedBufferRange_(GL_ELEMENT_ARRAY_BUFFER, 0, 2 * NV);
      }
      /* the first color drawn once the buffers are over a second old,
       * when the vertex cache takes a draw from them */
      if (!i)
         usleep(1200000);
      glClear_(GL_COLOR_BUFFER_BIT);
      if (elements)
         glDrawElements_(GL_TRIANGLES, NV, GL_UNSIGNED_SHORT, (void *)0);
      else
         glDrawArrays_(GL_TRIANGLES, 0, NV);
      snprintf(what, sizeof(what), "%s, %s, color %u",
               coherent ? "coherent" : "flush explicit",
               elements ? "elements" : "arrays", i);
      fail |= probe(what, cols[i]);
      /* the next write may land while the GPU reads this one: wait */
      glFinish_();
   }
   if (elements)
      glUnmapBuffer_(GL_ELEMENT_ARRAY_BUFFER);
   glUnmapBuffer_(GL_ARRAY_BUFFER);
   glDeleteBuffers_(2, b);
   return fail;
}

int
main(void)
{
   void *egl = dlopen("libEGL.so.1", RTLD_NOW);
   if (!egl)
      return 2;
   gpa = (PFNEGLGETPROCADDRESSPROC)dlsym(egl, "eglGetProcAddress");
   PFNEGLGETDISPLAYPROC getdisplay = (void *)dlsym(egl, "eglGetDisplay");
   PFNEGLINITIALIZEPROC initialize = (void *)dlsym(egl, "eglInitialize");
   PFNEGLBINDAPIPROC bindapi = (void *)dlsym(egl, "eglBindAPI");
   PFNEGLCHOOSECONFIGPROC chooseconfig = (void *)dlsym(egl, "eglChooseConfig");
   PFNEGLCREATECONTEXTPROC createcontext =
      (void *)dlsym(egl, "eglCreateContext");
   PFNEGLCREATEPBUFFERSURFACEPROC createpbuffer =
      (void *)dlsym(egl, "eglCreatePbufferSurface");
   PFNEGLMAKECURRENTPROC makecurrent = (void *)dlsym(egl, "eglMakeCurrent");
   EGLDisplay d = getdisplay(EGL_DEFAULT_DISPLAY);
   if (!initialize(d, NULL, NULL))
      return 2;
   bindapi(EGL_OPENGL_API);
   EGLint ca[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RED_SIZE,
                  8,                EGL_ALPHA_SIZE,  8,
                  EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_NONE};
   EGLConfig cfg;
   EGLint n = 0;
   if (!chooseconfig(d, ca, &cfg, 1, &n) || !n)
      return 2;
   EGLint sa[] = {EGL_WIDTH, W, EGL_HEIGHT, H, EGL_NONE};
   EGLSurface s = createpbuffer(d, cfg, sa);
   EGLContext cx = createcontext(d, cfg, EGL_NO_CONTEXT, NULL);
   if (!s || !cx || !makecurrent(d, s, s, cx))
      return 2;
   GET(glClearColor);
   GET(glClear);
   GET(glReadPixels);
   GET(glGetError);
   GET(glGetString);
   GET(glFinish);
   GET(glViewport);
   GET(glDrawArrays);
   GET(glDrawElements);
   GET(glGenBuffers);
   GET(glDeleteBuffers);
   GET(glBindBuffer);
   GET(glMapBufferRange);
   GET(glFlushMappedBufferRange);
   GET(glUnmapBuffer);
   GET(glCreateShader);
   GET(glShaderSource);
   GET(glCompileShader);
   GET(glGetShaderiv);
   GET(glCreateProgram);
   GET(glAttachShader);
   GET(glBindAttribLocation);
   GET(glLinkProgram);
   GET(glGetProgramiv);
   GET(glUseProgram);
   GET(glVertexAttribPointer);
   GET(glEnableVertexAttribArray);
   printf("renderer: %s\n", glGetString_(GL_RENDERER));
   if (!strstr((const char *)glGetString_(GL_EXTENSIONS),
               "GL_ARB_buffer_storage")) {
      printf("SKIP: no GL_ARB_buffer_storage\n");
      return 0;
   }
   GET(glBufferStorage);

   GLuint prog = glCreateProgram_();
   GLint ok = 0;
   shader(prog, GL_VERTEX_SHADER,
          "#version 120\n"
          "attribute vec2 p;\nattribute vec4 col;\nvarying vec4 c;\n"
          "void main() { c = col; gl_Position = vec4(p, 0.0, 1.0); }\n");
   shader(prog, GL_FRAGMENT_SHADER,
          "#version 120\nvarying vec4 c;\nvoid main() { gl_FragColor = c; }\n");
   glBindAttribLocation_(prog, 0, "p");
   glBindAttribLocation_(prog, 1, "col");
   glLinkProgram_(prog);
   glGetProgramiv_(prog, GL_LINK_STATUS, &ok);
   if (!ok)
      return printf("FAIL: link\n"), 1;
   glUseProgram_(prog);
   glViewport_(0, 0, W, H);
   glClearColor_(0.5f, 0.5f, 0.5f, 1.0f);
   glEnableVertexAttribArray_(0);
   glEnableVertexAttribArray_(1);

   int fail = 0;
   for (int coherent = 1; coherent >= 0; coherent--)
      for (int elements = 0; elements < 2; elements++)
         fail |= run(coherent, elements);
   if (glGetError_() != GL_NO_ERROR)
      fail = printf("FAIL: GL error\n");
   printf("%s\n", fail ? "FAIL" : "PASS");
   return fail;
}
