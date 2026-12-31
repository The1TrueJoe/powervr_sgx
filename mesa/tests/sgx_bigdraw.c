/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_bigdraw: one glDrawArrays(GL_TRIANGLES) of VERTS vertices from a vertex buffer: a grid of
 * small triangles over an FBO, each vertex with a color of its own. Past 65,535 vertices the
 * driver draws it in pieces (draw_split). Prints the ms a frame (the draw, a flush and the wait for
 * it, without the read-back) and a checksum of the pixels, so that two runs (SGX_SPLIT_VFETCH=0
 * and the default) can be compared.
 *
 *   sgx_bigdraw VERTS [frames=N]
 *
 * Prints "RESULT verts=V frames=N ms=M crc=C". Build as sgx_texsweep.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>

#define TARGET_PX        256
#define FRAMES_DEFAULT   20
#define TRI_VERTS        3
#define POS_COMPS        2
#define COLOR_COMPS     4
#define VERT_FLOATS      (POS_COMPS + COLOR_COMPS)
#define GRID_CELL_TRIS   2
#define CRC_SEED         2166136261u
#define CRC_PRIME        16777619u
#define NS_PER_MS        1000000.0
#define COLOR_STEPS     251u

static const char *vs_src =
   "attribute vec2 pos; attribute vec4 col; varying vec4 v;\n"
   "void main() { gl_Position = vec4(pos, 0.0, 1.0); v = col; }\n";
static const char *fs_src =
   "precision mediump float; varying vec4 v;\n"
   "void main() { gl_FragColor = v; }\n";

static double
now_ms(void)
{
   struct timespec t;

   clock_gettime(CLOCK_MONOTONIC, &t);
   return t.tv_sec * 1000.0 + t.tv_nsec / NS_PER_MS;
}

int
main(int argc, char **argv)
{
   static const EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   static const EGLint cfg_attr[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE,
                                     EGL_PBUFFER_BIT, EGL_NONE};
   static uint8_t pixels[TARGET_PX * TARGET_PX * 4];
   unsigned verts, frames = FRAMES_DEFAULT;
   EGLConfig cfg;
   EGLint n = 0;

   if (argc < 2 || !(verts = (unsigned)strtoul(argv[1], NULL, 0))) {
      fprintf(stderr, "usage: sgx_bigdraw VERTS [frames=N]\n");
      return 2;
   }
   for (int a = 2; a < argc; a++)
      if (!strncmp(argv[a], "frames=", 7))
         frames = (unsigned)strtoul(argv[a] + 7, NULL, 0);
   verts -= verts % TRI_VERTS;

   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   if (!eglInitialize(dpy, NULL, NULL) || !eglChooseConfig(dpy, cfg_attr, &cfg, 1, &n) || !n)
      return 3;
   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
   if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx))
      return 3;

   /* the grid: cells of two triangles, as many cells a side as the triangles need */
   unsigned tris = verts / TRI_VERTS, cells = (tris + GRID_CELL_TRIS - 1) / GRID_CELL_TRIS, side = 1;
   while (side * side < cells)
      side++;
   float *v = malloc((size_t)verts * VERT_FLOATS * sizeof(float));
   if (!v)
      return 4;
   for (unsigned t = 0; t < tris; t++) {
      unsigned cell = t / GRID_CELL_TRIS, x = cell % side, y = cell / side;
      float x0 = -1.0f + 2.0f * x / side, x1 = -1.0f + 2.0f * (x + 1) / side;
      float y0 = -1.0f + 2.0f * y / side, y1 = -1.0f + 2.0f * (y + 1) / side;
      const float lower[TRI_VERTS][POS_COMPS] = {{x0, y0}, {x1, y0}, {x1, y1}};
      const float upper[TRI_VERTS][POS_COMPS] = {{x0, y0}, {x1, y1}, {x0, y1}};
      const float (*p)[POS_COMPS] = t % GRID_CELL_TRIS ? upper : lower;

      for (unsigned k = 0; k < TRI_VERTS; k++) {
         unsigned i = t * TRI_VERTS + k;
         float *o = v + (size_t)i * VERT_FLOATS;

         o[0] = p[k][0];
         o[1] = p[k][1];
         o[2] = (float)(i % COLOR_STEPS) / COLOR_STEPS;
         o[3] = (float)(i / COLOR_STEPS % COLOR_STEPS) / COLOR_STEPS;
         o[4] = (float)(t % COLOR_STEPS) / COLOR_STEPS;
         o[5] = 1.0f;
      }
   }

   GLuint fbo, ct, vb, vs = glCreateShader(GL_VERTEX_SHADER), fs = glCreateShader(GL_FRAGMENT_SHADER);
   GLuint prog = glCreateProgram();
   GLint ok = 0;
   glShaderSource(vs, 1, &vs_src, NULL);
   glCompileShader(vs);
   glShaderSource(fs, 1, &fs_src, NULL);
   glCompileShader(fs);
   glAttachShader(prog, vs);
   glAttachShader(prog, fs);
   glBindAttribLocation(prog, 0, "pos");
   glBindAttribLocation(prog, 1, "col");
   glLinkProgram(prog);
   glGetProgramiv(prog, GL_LINK_STATUS, &ok);
   if (!ok)
      return 5;
   glUseProgram(prog);
   glGenTextures(1, &ct);
   glBindTexture(GL_TEXTURE_2D, ct);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, TARGET_PX, TARGET_PX, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   glGenFramebuffers(1, &fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ct, 0);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
      return 6;
   glViewport(0, 0, TARGET_PX, TARGET_PX);
   glGenBuffers(1, &vb);
   glBindBuffer(GL_ARRAY_BUFFER, vb);
   glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)verts * VERT_FLOATS * sizeof(float), v, GL_STATIC_DRAW);
   glVertexAttribPointer(0, POS_COMPS, GL_FLOAT, GL_FALSE, VERT_FLOATS * sizeof(float), (void *)0);
   glVertexAttribPointer(1, COLOR_COMPS, GL_FLOAT, GL_FALSE, VERT_FLOATS * sizeof(float),
                         (void *)(POS_COMPS * sizeof(float)));
   glEnableVertexAttribArray(0);
   glEnableVertexAttribArray(1);

   /* one frame first, untimed: the programs compiled and the buffer's device copy made */
   glClearColor(0, 0, 0, 0);
   glClear(GL_COLOR_BUFFER_BIT);
   glDrawArrays(GL_TRIANGLES, 0, (GLsizei)verts);
   glFinish();
   double t0 = now_ms();
   for (unsigned f = 0; f < frames; f++) {
      glClear(GL_COLOR_BUFFER_BIT);
      glDrawArrays(GL_TRIANGLES, 0, (GLsizei)verts);
      glFinish();
   }
   double ms = (now_ms() - t0) / (frames ? frames : 1);
   glReadPixels(0, 0, TARGET_PX, TARGET_PX, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
   uint32_t crc = CRC_SEED;
   for (unsigned i = 0; i < sizeof(pixels); i++)
      crc = (crc ^ pixels[i]) * CRC_PRIME;
   printf("RESULT verts=%u frames=%u ms=%.2f crc=%08x glerror=0x%x\n", verts, frames, ms, crc,
          glGetError());
   free(v);
   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglTerminate(dpy);
   return 0;
}
