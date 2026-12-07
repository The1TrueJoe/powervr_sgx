/*
 * Copyright © 2026 servidorjarvis1-svg
 * SPDX-License-Identifier: MIT
 */

/*
 * GL_EXT_debug_marker in an ES2 context: the extension in GL_EXTENSIONS, the
 * three entry points in the dispatch, and the calls themselves (dEQP-GLES2
 * debug_marker's three cases, without the dEQP tree):
 *
 *   1  the extension string names it
 *   2  glInsertEventMarkerEXT, glPushGroupMarkerEXT, glPopGroupMarkerEXT
 *      resolve through eglGetProcAddress
 *   3  the calls with a length, a NULL marker, a negative length and 0
 *      leave GL_NO_ERROR (the spec's "invalid" case: no error either way)
 *   4  1000 mixed calls leave GL_NO_ERROR (the "random" case)
 *   5  a quad drawn after them still renders white (no state is touched)
 *
 *   sgx_dbgmarker
 *
 * zig cc -target x86_64-linux-gnu.2.36 -I<mesa include> -o sgx_dbgmarker
 * sgx_dbgmarker.c -ldl
 */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define EGL_EGL_PROTOTYPES 0
#define GL_GLEXT_PROTOTYPES 1
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

#define S 64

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
G(glViewport);
G(glReadPixels);
G(glGetString);
G(glFinish);
G(glGetError);
G(glCreateShader);
G(glShaderSource);
G(glCompileShader);
G(glCreateProgram);
G(glAttachShader);
G(glLinkProgram);
G(glGetProgramiv);
G(glUseProgram);
G(glBindAttribLocation);
G(glVertexAttribPointer);
G(glEnableVertexAttribArray);
G(glDrawArrays);

int
main(int argc, char **argv)
{
   void *egl = dlopen("libEGL.so.1", RTLD_NOW);
   PFNEGLGETDISPLAYPROC getdisplay;
   PFNEGLINITIALIZEPROC initialize;
   PFNEGLBINDAPIPROC bindapi;
   PFNEGLCHOOSECONFIGPROC chooseconfig;
   PFNEGLCREATECONTEXTPROC createcontext;
   PFNEGLCREATEPBUFFERSURFACEPROC createpbuffer;
   PFNEGLMAKECURRENTPROC makecurrent;
   __typeof__(&glInsertEventMarkerEXT) insert;
   __typeof__(&glPushGroupMarkerEXT) push;
   __typeof__(&glPopGroupMarkerEXT) pop;
   EGLDisplay d;
   EGLConfig cfg;
   EGLSurface s;
   EGLContext c;
   EGLint n = 0;
   const char *ext;
   int fails = 0;

   if (!egl)
      return 2;
   gpa = (PFNEGLGETPROCADDRESSPROC)dlsym(egl, "eglGetProcAddress");
   getdisplay = (void *)dlsym(egl, "eglGetDisplay");
   initialize = (void *)dlsym(egl, "eglInitialize");
   bindapi = (void *)dlsym(egl, "eglBindAPI");
   chooseconfig = (void *)dlsym(egl, "eglChooseConfig");
   createcontext = (void *)dlsym(egl, "eglCreateContext");
   createpbuffer = (void *)dlsym(egl, "eglCreatePbufferSurface");
   makecurrent = (void *)dlsym(egl, "eglMakeCurrent");
   d = getdisplay(EGL_DEFAULT_DISPLAY);
   if (!initialize(d, NULL, NULL))
      return 2;
   bindapi(EGL_OPENGL_ES_API);
   EGLint ca[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RED_SIZE, 8,
                  EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                  EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE};
   if (!chooseconfig(d, ca, &cfg, 1, &n) || !n) {
      printf("FAIL no EGL config\n");
      return 2;
   }
   EGLint sa[] = {EGL_WIDTH, S, EGL_HEIGHT, S, EGL_NONE};
   EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   s = createpbuffer(d, cfg, sa);
   c = createcontext(d, cfg, EGL_NO_CONTEXT, xa);
   if (!s || !c || !makecurrent(d, s, s, c)) {
      printf("FAIL no ES2 context\n");
      return 2;
   }
   GET(glClearColor);
   GET(glClear);
   GET(glViewport);
   GET(glReadPixels);
   GET(glGetString);
   GET(glFinish);
   GET(glGetError);
   GET(glCreateShader);
   GET(glShaderSource);
   GET(glCompileShader);
   GET(glCreateProgram);
   GET(glAttachShader);
   GET(glLinkProgram);
   GET(glGetProgramiv);
   GET(glUseProgram);
   GET(glBindAttribLocation);
   GET(glVertexAttribPointer);
   GET(glEnableVertexAttribArray);
   GET(glDrawArrays);

   printf("renderer: %s\n", glGetString_(GL_RENDERER));
   ext = (const char *)glGetString_(GL_EXTENSIONS);
   int have = ext && strstr(ext, "GL_EXT_debug_marker");
   printf("%s GL_EXT_debug_marker in GL_EXTENSIONS\n", have ? "PASS" : "FAIL");
   fails += !have;

   insert = (void *)gpa("glInsertEventMarkerEXT");
   push = (void *)gpa("glPushGroupMarkerEXT");
   pop = (void *)gpa("glPopGroupMarkerEXT");
   int have_ptrs = insert && push && pop;
   printf("%s entry points: insert %p push %p pop %p\n",
          have_ptrs ? "PASS" : "FAIL", (void *)insert, (void *)push,
          (void *)pop);
   fails += !have_ptrs;
   if (!have_ptrs) {
      printf("FAIL: %d failed\n", fails);
      return 1;
   }

   /* (dEQP's invalid case: nothing here reports an error) */
   push(-1, "foo");
   insert(-1, "foo");
   push(0, NULL);
   insert(0, NULL);
   push(-1, NULL);
   insert(-1, NULL);
   push(3, "abc");
   insert(3, "abc");
   push(0, "null terminated");
   pop();
   pop();
   GLenum e = glGetError_();
   printf("%s invalid arguments: GL error %#x\n", e ? "FAIL" : "PASS", e);
   fails += e != GL_NO_ERROR;

   for (int i = 0; i < 1000; i++) {
      switch (i % 4) {
      case 0: push(i % 7 - 1, i % 3 ? NULL : "group"); break;
      case 1: insert(i % 7 - 1, i % 3 ? NULL : "event"); break;
      default: pop(); break;
      }
   }
   e = glGetError_();
   printf("%s 1000 mixed calls: GL error %#x\n", e ? "FAIL" : "PASS", e);
   fails += e != GL_NO_ERROR;

   /* (a draw afterwards finds the state as it was) */
   {
      static const float v[4][4] = {
         {-1, -1, 0, 1}, {1, -1, 0, 1}, {-1, 1, 0, 1}, {1, 1, 0, 1}};
      static unsigned char px[S * S * 4];
      static const char *vs = "attribute vec4 p;\n"
                              "void main() { gl_Position = p; }\n";
      static const char *fs = "precision mediump float;\n"
                              "void main() { gl_FragColor = vec4(1.0); }\n";
      GLuint vv = glCreateShader_(GL_VERTEX_SHADER);
      GLuint ff = glCreateShader_(GL_FRAGMENT_SHADER);
      GLuint prog;
      GLint ok = 0;
      int white = 0;

      glShaderSource_(vv, 1, &vs, NULL);
      glCompileShader_(vv);
      glShaderSource_(ff, 1, &fs, NULL);
      glCompileShader_(ff);
      prog = glCreateProgram_();
      glAttachShader_(prog, vv);
      glAttachShader_(prog, ff);
      glBindAttribLocation_(prog, 0, "p");
      glLinkProgram_(prog);
      glGetProgramiv_(prog, GL_LINK_STATUS, &ok);
      if (!ok) {
         printf("FAIL link\n");
         return 2;
      }
      glViewport_(0, 0, S, S);
      glClearColor_(0, 0, 0, 0);
      glClear_(GL_COLOR_BUFFER_BIT);
      glUseProgram_(prog);
      glVertexAttribPointer_(0, 4, GL_FLOAT, GL_FALSE, 0, v);
      glEnableVertexAttribArray_(0);
      glDrawArrays_(GL_TRIANGLE_STRIP, 0, 4);
      glFinish_();
      glReadPixels_(0, 0, S, S, GL_RGBA, GL_UNSIGNED_BYTE, px);
      for (int i = 0; i < S * S; i++)
         white += px[4 * i] > 128;
      printf("%s draw after the markers: %d of %d white\n",
             white == S * S ? "PASS" : "FAIL", white, S * S);
      fails += white != S * S;
   }
   printf("%s: %d failed\n", fails ? "FAIL" : "PASS", fails);
   return !!fails;
}
