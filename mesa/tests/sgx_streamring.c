/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * wined3d's vertex streaming (issue #72, a D3D11 game under Wine draws a black
 * window): one 64 MB buffer, glBufferStorage'd MAP_WRITE | PERSISTENT |
 * COHERENT | DYNAMIC_STORAGE | CLIENT_STORAGE and mapped once, WRITE |
 * FLUSH_EXPLICIT | UNSYNCHRONIZED | PERSISTENT | COHERENT.  Each draw writes
 * its vertices further along it, flushes that range, points the attributes at
 * it and draws glDrawElementsBaseVertex from an index buffer glBufferSubData
 * fills.  A frame ends with a fence wait.  The ring wraps every 64 draws.
 *
 * Each frame: four quads, one a quarter of the view, in colors that change
 * every frame; read back and checked.
 *
 *   sgx_streamring [-s step] [-f frames] [-b]
 *     -s  bytes the ring moves on per draw (default 1 MB, as wined3d's flushes)
 *     -f  frames (default 40)
 *     -b  ubyte colors (D3D's), not float
 *
 * Prints PASS, FAIL (the first wrong pixel) or SKIP (no
 * GL_ARB_buffer_storage).  Surfaceless EGL, desktop GL on a pbuffer.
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
#define RING (64u << 20)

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
G(glViewport);
G(glDrawElementsBaseVertex);
G(glGenBuffers);
G(glBindBuffer);
G(glBufferStorage);
G(glBufferSubData);
G(glMapBufferRange);
G(glFlushMappedBufferRange);
G(glFenceSync);
G(glClientWaitSync);
G(glDeleteSync);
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

/* quad q's color in frame f: a channel each from f, never the clear's gray */
static void
color(unsigned f, unsigned q, uint8_t c[4])
{
   c[0] = (q & 1) ? 255 : 0;
   c[1] = (q & 2) ? 255 : 0;
   c[2] = (uint8_t)(32 + (f * 37 + q * 61) % 192);
   c[3] = 255;
}

int
main(int argc, char **argv)
{
   unsigned step = 1u << 20, frames = 40;
   int ubyte = 0, o;

   while ((o = getopt(argc, argv, "s:f:b")) != -1) {
      if (o == 's')
         step = strtoul(optarg, NULL, 0);
      else if (o == 'f')
         frames = strtoul(optarg, NULL, 0);
      else if (o == 'b')
         ubyte = 1;
      else
         return 2;
   }
   step = step < 256 ? 256 : step & ~255u;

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
   GET(glGetString);
   printf("renderer: %s\n", glGetString_(GL_RENDERER));
   if (!strstr((const char *)glGetString_(GL_EXTENSIONS),
               "GL_ARB_buffer_storage")) {
      printf("SKIP: no GL_ARB_buffer_storage\n");
      return 0;
   }
   GET(glClearColor);
   GET(glClear);
   GET(glReadPixels);
   GET(glGetError);
   GET(glViewport);
   GET(glDrawElementsBaseVertex);
   GET(glGenBuffers);
   GET(glBindBuffer);
   GET(glBufferStorage);
   GET(glBufferSubData);
   GET(glMapBufferRange);
   GET(glFlushMappedBufferRange);
   GET(glFenceSync);
   GET(glClientWaitSync);
   GET(glDeleteSync);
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
   glClearColor_(0.125f, 0.125f, 0.125f, 1.0f);
   glEnableVertexAttribArray_(0);
   glEnableVertexAttribArray_(1);

   /* wined3d's streaming buffer, as the trace in #72 created and mapped it */
   GLuint b[2];
   glGenBuffers_(2, b);
   glBindBuffer_(GL_ARRAY_BUFFER, b[0]);
   glBufferStorage_(GL_ARRAY_BUFFER, RING, NULL,
                    GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT |
                       GL_MAP_COHERENT_BIT | GL_DYNAMIC_STORAGE_BIT |
                       GL_CLIENT_STORAGE_BIT);
   uint8_t *ring = glMapBufferRange_(
      GL_ARRAY_BUFFER, 0, RING,
      GL_MAP_WRITE_BIT | GL_MAP_FLUSH_EXPLICIT_BIT |
         GL_MAP_UNSYNCHRONIZED_BIT | GL_MAP_PERSISTENT_BIT |
         GL_MAP_COHERENT_BIT);
   glBindBuffer_(GL_ELEMENT_ARRAY_BUFFER, b[1]);
   glBufferStorage_(GL_ELEMENT_ARRAY_BUFFER, 64, NULL, GL_DYNAMIC_STORAGE_BIT);
   if (!ring)
      return printf("FAIL: persistent map\n"), 1;

   const unsigned vsize = ubyte ? 12 : 24; /* float2 position, color */
   unsigned pos = 0, fail = 0;

   for (unsigned f = 0; f < frames && !fail; f++) {
      glClear_(GL_COLOR_BUFFER_BIT);
      for (unsigned q = 0; q < 4; q++) {
         float x0 = (q & 1) ? 0 : -1, y0 = (q & 2) ? 0 : -1;
         float p[4][2] = {{x0, y0}, {x0 + 1, y0}, {x0 + 1, y0 + 1},
                          {x0, y0 + 1}};
         uint8_t c[4];
         /* reversed, so the indices differ from draw to draw too */
         uint16_t ix[6] = {3, 2, 1, 3, 1, 0};

         color(f, q, c);
         if (pos + step > RING)
            pos = 0;
         for (unsigned v = 0; v < 4; v++) {
            uint8_t *at = ring + pos + (3 - v) * vsize;

            memcpy(at, p[v], 8);
            if (ubyte) {
               memcpy(at + 8, c, 4);
            } else {
               float fc[4];
               for (int k = 0; k < 4; k++)
                  fc[k] = c[k] / 255.0f;
               memcpy(at + 8, fc, 16);
            }
         }
         glFlushMappedBufferRange_(GL_ARRAY_BUFFER, pos, step);
         glVertexAttribPointer_(0, 2, GL_FLOAT, GL_FALSE, vsize,
                                (void *)(uintptr_t)pos);
         glVertexAttribPointer_(1, 4, ubyte ? GL_UNSIGNED_BYTE : GL_FLOAT,
                                ubyte, vsize, (void *)(uintptr_t)(pos + 8));
         glBufferSubData_(GL_ELEMENT_ARRAY_BUFFER, 0, sizeof(ix), ix);
         glDrawElementsBaseVertex_(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, NULL,
                                   0);
         pos += step;
      }
      GLsync sync = glFenceSync_(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
      glClientWaitSync_(sync, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
      glDeleteSync_(sync);
      for (unsigned q = 0; q < 4 && !fail; q++) {
         int x = (q & 1) ? 3 * W / 4 : W / 4, y = (q & 2) ? 3 * H / 4 : H / 4;
         uint8_t px[4], c[4];

         color(f, q, c);
         glReadPixels_(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
         for (int k = 0; k < 4; k++)
            if (abs(px[k] - c[k]) > 2) {
               printf("FAIL: frame %u quad %u: %u,%u,%u,%u, expected "
                      "%u,%u,%u,%u (ring at %u)\n",
                      f, q, px[0], px[1], px[2], px[3], c[0], c[1], c[2],
                      c[3], pos);
               fail = 1;
               break;
            }
      }
   }
   if (glGetError_() != GL_NO_ERROR)
      fail = printf("FAIL: GL error\n");
   printf("%s\n", fail ? "FAIL" : "PASS");
   return fail;
}
