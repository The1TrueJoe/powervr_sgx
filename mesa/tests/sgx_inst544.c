/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_inst544: an instanced draw on the SGX544 (GL_EXT_instanced_arrays).
 * One quad (two triangles, a cell's size) is drawn INST_COUNT times with
 * glDrawArraysInstancedEXT into a 64 x 64 pbuffer cleared to blue: each
 * instance takes its cell's offset and its color from two instanced
 * attributes (divisor 1, the color's divisor 2 in "div2": instances 2k and
 * 2k + 1 share color k), so every instance lands in its own cell of a
 * 4 x 4 grid. "indexed" draws the quad with glDrawElementsInstancedEXT
 * instead. Every cell center is read back and checked against its
 * instance's color, and a cell past the last instance must stay blue.
 *
 * Prints the extension's presence, the cells wrong and one RESULT line;
 * exit 0 when every cell is right and no GL error was raised, 1 otherwise,
 * 2 when the extension is not advertised.
 *
 * Build (armhf, musl):
 *   zig cc -target arm-linux-musleabihf -mcpu=cortex_a8 -O2 \
 *     -I<mesa armhf install>/usr/include mesa/tests/sgx_inst544.c \
 *     -L<mesa armhf install>/usr/lib -lEGL -lGLESv2 -o sgx_inst544
 * Run with EGL_PLATFORM=surfaceless:
 *   sgx_inst544 [indexed] [div2]
 */

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* EGL_PLATFORM_SURFACELESS_MESA */
#define INST_EGL_PLATFORM_SURFACELESS 0x31DD
#define INST_SIZE_PX     64
#define INST_GRID        4                          /* cells a row */
#define INST_CELL_PX     (INST_SIZE_PX / INST_GRID) /* 16 */
#define INST_COUNT       14                         /* the last two cells stay blue */
#define INST_CELLS       (INST_GRID * INST_GRID)
#define INST_QUAD_VERTS  6
#define INST_QUAD_INDICES 6
#define INST_TOL         2                          /* per channel, of 255 */
#define INST_BLUE        0xff
#define INST_ALPHA_ONE   0xff
#define INST_CHANNELS    4
#define INST_POS_COMPS   2
#define INST_COL_COMPS   3
#define INST_DIV_ONE     1u
#define INST_DIV_TWO     2u
#define INST_ATTR_POS    0
#define INST_ATTR_OFS    1
#define INST_ATTR_COL    2
#define INST_COLOR_STEP 17                         /* of 255: instance k's red is 17 * (k + 1) */

static const char *vs_src =
   "attribute vec2 a_pos;\n"
   "attribute vec2 a_ofs;\n"
   "attribute vec3 a_col;\n"
   "varying vec3 v_col;\n"
   "void main() { gl_Position = vec4(a_pos + a_ofs, 0.0, 1.0); v_col = a_col; }\n";
static const char *fs_src =
   "precision mediump float;\n"
   "varying vec3 v_col;\n"
   "void main() { gl_FragColor = vec4(v_col, 1.0); }\n";

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = glCreateShader(type);
   GLint ok = 0;

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      char log[512];

      glGetShaderInfoLog(s, sizeof(log), NULL, log);
      fprintf(stderr, "sgx_inst544: shader: %s\n", log);
      exit(1);
   }
   return s;
}

/* instance k's color (k: the color's own index, after the divisor) */
static void
color_of(unsigned k, unsigned char out[INST_COL_COMPS])
{
   out[0] = (unsigned char)(INST_COLOR_STEP * (k + 1));
   out[1] = (unsigned char)(255 - INST_COLOR_STEP * (k + 1));
   out[2] = 0;
}

int
main(int argc, char **argv)
{
   int indexed = 0, div2 = 0;

   for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "indexed"))
         indexed = 1;
      else if (!strcmp(argv[i], "div2"))
         div2 = 1;
   }

   PFNEGLGETPLATFORMDISPLAYEXTPROC gpd =
      (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
   EGLDisplay dpy = gpd ? gpd(INST_EGL_PLATFORM_SURFACELESS, EGL_DEFAULT_DISPLAY, NULL)
                        : eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint major, minor, nc = 0;
   EGLConfig cfg;
   static const EGLint cattr[] = {
      EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
      EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE,
   };
   static const EGLint sattr[] = {EGL_WIDTH, INST_SIZE_PX, EGL_HEIGHT, INST_SIZE_PX, EGL_NONE};
   static const EGLint xattr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};

   if (!dpy || !eglInitialize(dpy, &major, &minor) ||
       !eglChooseConfig(dpy, cattr, &cfg, 1, &nc) || !nc) {
      fprintf(stderr, "sgx_inst544: no EGL display or config\n");
      return 1;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   EGLSurface surf = eglCreatePbufferSurface(dpy, cfg, sattr);
   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xattr);

   if (!surf || !ctx || !eglMakeCurrent(dpy, surf, surf, ctx)) {
      fprintf(stderr, "sgx_inst544: no context\n");
      return 1;
   }
   const char *ext = (const char *)glGetString(GL_EXTENSIONS);
   int has = ext && strstr(ext, "GL_EXT_instanced_arrays") != NULL;

   printf("sgx_inst544: GL_EXT_instanced_arrays %s, GL_EXT_draw_instanced %s\n",
          has ? "yes" : "no", ext && strstr(ext, "GL_EXT_draw_instanced") ? "yes" : "no");
   if (!has)
      return 2;
   PFNGLDRAWARRAYSINSTANCEDEXTPROC draw_arrays =
      (PFNGLDRAWARRAYSINSTANCEDEXTPROC)eglGetProcAddress("glDrawArraysInstancedEXT");
   PFNGLDRAWELEMENTSINSTANCEDEXTPROC draw_elements =
      (PFNGLDRAWELEMENTSINSTANCEDEXTPROC)eglGetProcAddress("glDrawElementsInstancedEXT");
   PFNGLVERTEXATTRIBDIVISOREXTPROC divisor =
      (PFNGLVERTEXATTRIBDIVISOREXTPROC)eglGetProcAddress("glVertexAttribDivisorEXT");

   if (!draw_arrays || !draw_elements || !divisor) {
      fprintf(stderr, "sgx_inst544: no entry points\n");
      return 1;
   }

   GLuint prog = glCreateProgram();
   glAttachShader(prog, shader(GL_VERTEX_SHADER, vs_src));
   glAttachShader(prog, shader(GL_FRAGMENT_SHADER, fs_src));
   glBindAttribLocation(prog, INST_ATTR_POS, "a_pos");
   glBindAttribLocation(prog, INST_ATTR_OFS, "a_ofs");
   glBindAttribLocation(prog, INST_ATTR_COL, "a_col");
   glLinkProgram(prog);
   glUseProgram(prog);

   /* the quad at the lower-left cell, in clip coordinates (a cell is 2 / INST_GRID wide) */
   const float c = 2.0f / INST_GRID;
   const float quad[INST_QUAD_VERTS][INST_POS_COMPS] = {
      {-1, -1}, {-1 + c, -1}, {-1, -1 + c}, {-1 + c, -1}, {-1 + c, -1 + c}, {-1, -1 + c},
   };
   static const GLushort idx[INST_QUAD_INDICES] = {0, 1, 2, 3, 4, 5};
   float ofs[INST_COUNT][INST_POS_COMPS];
   unsigned char col[INST_COUNT][INST_COL_COMPS];

   for (unsigned k = 0; k < INST_COUNT; k++) {
      ofs[k][0] = c * (float)(k % INST_GRID);
      ofs[k][1] = c * (float)(k / INST_GRID);
      color_of(k, col[k]);
   }
   GLuint bufs[4];
   glGenBuffers(4, bufs);
   glBindBuffer(GL_ARRAY_BUFFER, bufs[0]);
   glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
   glVertexAttribPointer(INST_ATTR_POS, INST_POS_COMPS, GL_FLOAT, GL_FALSE, 0, 0);
   glBindBuffer(GL_ARRAY_BUFFER, bufs[1]);
   glBufferData(GL_ARRAY_BUFFER, sizeof(ofs), ofs, GL_STATIC_DRAW);
   glVertexAttribPointer(INST_ATTR_OFS, INST_POS_COMPS, GL_FLOAT, GL_FALSE, 0, 0);
   glBindBuffer(GL_ARRAY_BUFFER, bufs[2]);
   glBufferData(GL_ARRAY_BUFFER, sizeof(col), col, GL_STATIC_DRAW);
   glVertexAttribPointer(INST_ATTR_COL, INST_COL_COMPS, GL_UNSIGNED_BYTE, GL_TRUE, 0, 0);
   for (unsigned a = INST_ATTR_POS; a <= INST_ATTR_COL; a++)
      glEnableVertexAttribArray(a);
   divisor(INST_ATTR_OFS, INST_DIV_ONE);
   divisor(INST_ATTR_COL, div2 ? INST_DIV_TWO : INST_DIV_ONE);

   glViewport(0, 0, INST_SIZE_PX, INST_SIZE_PX);
   glClearColor(0, 0, 1, 1);
   glClear(GL_COLOR_BUFFER_BIT);
   if (indexed) {
      glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, bufs[3]);
      glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
      draw_elements(GL_TRIANGLES, INST_QUAD_INDICES, GL_UNSIGNED_SHORT, 0, INST_COUNT);
   } else {
      draw_arrays(GL_TRIANGLES, 0, INST_QUAD_VERTS, INST_COUNT);
   }
   unsigned char px[INST_SIZE_PX * INST_SIZE_PX * INST_CHANNELS];

   glReadPixels(0, 0, INST_SIZE_PX, INST_SIZE_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);
   GLenum err = glGetError();
   unsigned wrong = 0;

   for (unsigned k = 0; k < INST_CELLS; k++) {
      unsigned x = (k % INST_GRID) * INST_CELL_PX + INST_CELL_PX / 2;
      unsigned y = (k / INST_GRID) * INST_CELL_PX + INST_CELL_PX / 2;
      const unsigned char *p = &px[(y * INST_SIZE_PX + x) * INST_CHANNELS];
      unsigned char want[INST_CHANNELS] = {0, 0, INST_BLUE, INST_ALPHA_ONE};

      if (k < INST_COUNT) {
         unsigned char ck[INST_COL_COMPS];

         color_of(div2 ? k / INST_DIV_TWO : k, ck);
         memcpy(want, ck, sizeof(ck));
      }
      int bad = 0;
      for (unsigned ch = 0; ch < INST_CHANNELS; ch++)
         bad |= abs((int)p[ch] - (int)want[ch]) > INST_TOL;
      if (bad) {
         if (wrong < 4)
            printf("sgx_inst544: cell %u: %02x%02x%02x%02x, want %02x%02x%02x%02x\n", k, p[0],
                   p[1], p[2], p[3], want[0], want[1], want[2], want[3]);
         wrong++;
      }
   }
   printf("RESULT test=inst544 mode=%s%s cells=%u wrong=%u gl_error=0x%x ok=%s\n",
          indexed ? "indexed" : "arrays", div2 ? "+div2" : "", INST_CELLS, wrong, err,
          !wrong && err == GL_NO_ERROR ? "yes" : "no");
   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglDestroyContext(dpy, ctx);
   eglDestroySurface(dpy, surf);
   eglTerminate(dpy);
   return !wrong && err == GL_NO_ERROR ? 0 : 1;
}
