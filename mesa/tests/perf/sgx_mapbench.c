/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_mapbench: a Direct3D stream buffer under Wine without buffer storage
 * (#417): each draw maps a whole 512 KB vertex buffer, unsynchronized,
 * writes its quad's four vertices at the next free spot and unmaps it.
 * Frames of N draws, each ending with a one-pixel read.
 *
 *   sgx_mapbench [-s SECONDS] [-n DRAWS] [-m MODE]
 *
 *   -m map       the whole buffer mapped, as above (default)
 *   -m flush     the same with GL_MAP_FLUSH_EXPLICIT_BIT, the quad flushed
 *   -m range     only the quad's 64 bytes mapped
 *   -m subdata   glBufferSubData of the quad's 64 bytes
 *
 * Prints draws a second and the process's CPU and wall µs a draw.
 *
 * zig cc -target x86_64-linux-gnu.2.36 -O2 -I<mesa include> -o sgx_mapbench
 * sgx_mapbench.c -lEGL -lGLESv2
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

#define BUF (512 * 1024)
#define QUAD 64 /* four vertices of x, y, u, v floats */

typedef void *(*map_fn)(GLenum, GLintptr, GLsizeiptr, GLbitfield);
typedef void (*flush_fn)(GLenum, GLintptr, GLsizeiptr);
typedef GLboolean (*unmap_fn)(GLenum);

static const char *vs =
   "attribute vec2 p; attribute vec2 t; varying vec2 v;\n"
   "void main() { v = t; gl_Position = vec4(p, 0.0, 1.0); }\n";
static const char *fs =
   "precision mediump float; varying vec2 v;\n"
   "void main() { gl_FragColor = vec4(v, 0.5, 1.0); }\n";

static double
now(clockid_t id)
{
   struct timespec t;

   clock_gettime(id, &t);
   return t.tv_sec + t.tv_nsec * 1e-9;
}

static void *
proc(const char *core, const char *ext)
{
   void *f = (void *)eglGetProcAddress(core);

   return f ? f : (void *)eglGetProcAddress(ext);
}

int
main(int argc, char **argv)
{
   double secs = 5;
   int n = 100, opt;
   const char *mode = "map";
   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint nc = 0;
   EGLConfig cfg;
   static const EGLint cattr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                                  EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                                  EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
   static const EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   static const EGLint pb_attr[] = {EGL_WIDTH, 64, EGL_HEIGHT, 64, EGL_NONE};

   while ((opt = getopt(argc, argv, "s:n:m:")) != -1) {
      if (opt == 's')
         secs = atof(optarg);
      else if (opt == 'n')
         n = atoi(optarg);
      else if (opt == 'm')
         mode = optarg;
      else {
         fprintf(stderr, "usage: %s [-s SECONDS] [-n DRAWS] [-m map|flush|range|subdata]\n",
                 argv[0]);
         return 2;
      }
   }
   int m = !strcmp(mode, "map") ? 0 : !strcmp(mode, "flush") ? 1
         : !strcmp(mode, "range") ? 2 : !strcmp(mode, "subdata") ? 3 : -1;
   if (m < 0 || n < 1) {
      fprintf(stderr, "bad mode or count\n");
      return 2;
   }

   if (!eglInitialize(dpy, NULL, NULL) || !eglChooseConfig(dpy, cattr, &cfg, 1, &nc) || !nc) {
      printf("no EGL config: %#x\n", eglGetError());
      return 1;
   }
   EGLSurface surf = eglCreatePbufferSurface(dpy, cfg, pb_attr);
   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);

   if (!surf || !ctx || !eglMakeCurrent(dpy, surf, surf, ctx)) {
      printf("no context: %#x\n", eglGetError());
      return 1;
   }
   map_fn map = (map_fn)proc("glMapBufferRange", "glMapBufferRangeEXT");
   flush_fn flush =
      (flush_fn)proc("glFlushMappedBufferRange", "glFlushMappedBufferRangeEXT");
   unmap_fn unmap = (unmap_fn)proc("glUnmapBuffer", "glUnmapBufferOES");

   if (m != 3 && (!map || !flush || !unmap ||
                  !strstr((const char *)glGetString(GL_EXTENSIONS),
                          "GL_EXT_map_buffer_range"))) {
      printf("no GL_EXT_map_buffer_range\n");
      return 1;
   }

   GLuint p = glCreateProgram(), s, vbo;
   s = glCreateShader(GL_VERTEX_SHADER);
   glShaderSource(s, 1, &vs, NULL);
   glCompileShader(s);
   glAttachShader(p, s);
   s = glCreateShader(GL_FRAGMENT_SHADER);
   glShaderSource(s, 1, &fs, NULL);
   glCompileShader(s);
   glAttachShader(p, s);
   glBindAttribLocation(p, 0, "p");
   glBindAttribLocation(p, 1, "t");
   glLinkProgram(p);
   glUseProgram(p);

   glGenBuffers(1, &vbo);
   glBindBuffer(GL_ARRAY_BUFFER, vbo);
   glBufferData(GL_ARRAY_BUFFER, BUF, NULL, GL_DYNAMIC_DRAW);
   glEnableVertexAttribArray(0);
   glEnableVertexAttribArray(1);
   glViewport(0, 0, 64, 64);

   unsigned off = 0, draws = 0, k = 0;
   uint8_t px[4];
   double w0 = now(CLOCK_MONOTONIC), c0 = now(CLOCK_PROCESS_CPUTIME_ID), w;

   do {
      for (int i = 0; i < n; i++, k++) {
         float x = (k % 8) / 4.0f - 1, y = (k / 8 % 8) / 4.0f - 1;
         float q[16] = {x, y, 0, 0, x + 0.25f, y, 1, 0,
                        x, y + 0.25f, 0, 1, x + 0.25f, y + 0.25f, 1, 1};

         if (off + QUAD > BUF)
            off = 0;
         if (m == 3) {
            glBufferSubData(GL_ARRAY_BUFFER, off, QUAD, q);
         } else {
            GLbitfield fl = GL_MAP_WRITE_BIT_EXT | GL_MAP_UNSYNCHRONIZED_BIT_EXT;
            GLintptr base = m == 2 ? off : 0;
            uint8_t *ptr;

            if (m == 1)
               fl |= GL_MAP_FLUSH_EXPLICIT_BIT_EXT;
            ptr = map(GL_ARRAY_BUFFER, base, m == 2 ? QUAD : BUF, fl);
            if (!ptr) {
               printf("map failed: %#x\n", glGetError());
               return 1;
            }
            memcpy(ptr + off - base, q, QUAD);
            if (m == 1)
               flush(GL_ARRAY_BUFFER, off, QUAD);
            unmap(GL_ARRAY_BUFFER);
         }
         glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, (void *)(uintptr_t)off);
         glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16,
                               (void *)(uintptr_t)(off + 8));
         glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
         off += QUAD;
         draws++;
      }
      glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
      w = now(CLOCK_MONOTONIC) - w0;
   } while (w < secs);
   double c = now(CLOCK_PROCESS_CPUTIME_ID) - c0;

   printf("%s: %.0f draws/s, %.1f us CPU, %.1f us wall a draw (%u draws), "
          "pixel %u %u %u %u, error %#x\n",
          mode, draws / w, c * 1e6 / draws, w * 1e6 / draws, draws, px[0], px[1],
          px[2], px[3], glGetError());
   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglTerminate(dpy);
   return 0;
}
