/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * Client arrays in zero-copy draws (issue #131): attributes that share or
 * sit next to each other's bytes go into one block.  Each case draws an 8x8
 * grid of triangles from four client arrays (position, normal, BGRA color,
 * texture coordinate) into a GLSL program that reads every component, and
 * must give exactly the pixels of the same bytes in a buffer object:
 *
 *   s3d        one 36-byte interleaved vertex, attributes in memory order
 *   s3d_elts   the same, glDrawElements from vertex 100 on (client indices)
 *   reversed   interleaved, attribute 0 last in the vertex
 *   planar     four arrays back to back in one allocation
 *   gap        planar with 60 bytes between the arrays
 *   odd        a color array 2 bytes off the position array's 4-byte grid
 *   far        position and normal in one allocation, color and coordinate
 *              in another
 *
 *   sgx_zc_interleave [case...]
 *
 * Run it with and without SGX_DEBUG=nozerocopy.  With SGX_DEBUG=draw, the
 * "zero-copy draw ... (N vertices, M blocks)" lines give each draw's blocks.
 *
 * zig cc -target x86_64-linux-gnu.2.36 -I<mesa include> -o sgx_zc_interleave
 * sgx_zc_interleave.c -ldl
 */
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define EGL_EGL_PROTOTYPES 0
#define GL_GLEXT_PROTOTYPES 1
#include <EGL/egl.h>
#include <GL/gl.h>
#include <GL/glext.h>

#define S 64
#define GRID 8
#define NV (GRID * GRID * 6)          /* the triangle list */
#define NG ((GRID + 1) * (GRID + 1)) /* the indexed grid's vertices */
#define FIRST 100                    /* the indexed grid's first vertex */
#define NMAX (FIRST + NG > NV ? FIRST + NG : NV)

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
G(glDrawArrays);
G(glDrawElements);
G(glGenBuffers);
G(glBindBuffer);
G(glBufferData);
G(glCreateShader);
G(glShaderSource);
G(glCompileShader);
G(glGetShaderiv);
G(glGetShaderInfoLog);
G(glCreateProgram);
G(glAttachShader);
G(glBindAttribLocation);
G(glLinkProgram);
G(glGetProgramiv);
G(glUseProgram);
G(glVertexAttribPointer);
G(glEnableVertexAttribArray);

/* attribute: 0 position (3 float), 1 normal (3 float), 2 color (BGRA
 * ubyte), 3 texture coordinate (2 float) */
static const unsigned asize[4] = {12, 12, 4, 8};

struct layout {
   const char *name;
   /* each attribute's region (0, 1), offset in it and stride */
   unsigned region[4], offset[4], stride[4];
   int indexed;
};

#define PL(gap) (NMAX * 12 + (gap))
static const struct layout layouts[] = {
   {"s3d", {0, 0, 0, 0}, {0, 12, 24, 28}, {36, 36, 36, 36}, 0},
   {"s3d_elts", {0, 0, 0, 0}, {0, 12, 24, 28}, {36, 36, 36, 36}, 1},
   {"reversed", {0, 0, 0, 0}, {24, 12, 8, 0}, {36, 36, 36, 36}, 0},
   {"planar",
    {0, 0, 0, 0},
    {0, PL(0), 2 * PL(0), 2 * PL(0) + NMAX * 4},
    {12, 12, 4, 8},
    0},
   {"gap",
    {0, 0, 0, 0},
    {0, PL(60), 2 * PL(60), 2 * PL(60) + NMAX * 4 + 60},
    {12, 12, 4, 8},
    0},
   {"odd",
    {0, 0, 0, 0},
    {0, NMAX * 16 + 8, NMAX * 12 + 2, NMAX * 28 + 8},
    {12, 12, 4, 8},
    1},
   {"far", {0, 0, 1, 1}, {0, NMAX * 12, 0, NMAX * 4}, {12, 12, 4, 8}, 0},
};

#define REGION_BYTES (NMAX * 36 + 1024)
#define VBO_REGION1 (REGION_BYTES + 4096)

static GLuint prog;
static uint8_t ref[S * S * 4], got[S * S * 4];

static void
compile(GLuint p, GLenum type, const char *src)
{
   GLuint s = glCreateShader_(type);
   GLint ok = 0;

   glShaderSource_(s, 1, &src, NULL);
   glCompileShader_(s);
   glGetShaderiv_(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      char log[1024] = "";
      glGetShaderInfoLog_(s, sizeof(log), NULL, log);
      printf("shader: %s\n", log);
      exit(2);
   }
   glAttachShader_(p, s);
}

/* one vertex's attributes, from its grid position */
static void
vertex(unsigned v, float gx, float gy, uint8_t *mem[2], const struct layout *l)
{
   float pos[3] = {gx * 2 - 1, gy * 2 - 1, 0.25f * (v % 3)};
   float nrm[3] = {(v * 37 % 100) / 50.0f - 1, (v * 53 % 100) / 50.0f - 1,
                   (v * 71 % 100) / 100.0f};
   uint8_t col[4] = {v * 29, v * 61 + 7, v * 97 + 13, 255 - v * 11};
   float tc[2] = {gx, (v * 13 % 64) / 64.0f};
   const void *src[4] = {pos, nrm, col, tc};

   for (unsigned a = 0; a < 4; a++)
      memcpy(mem[l->region[a]] + l->offset[a] + (size_t)v * l->stride[a],
             src[a], asize[a]);
}

static void
fill(uint8_t *mem[2], const struct layout *l)
{
   if (l->indexed) {
      for (unsigned y = 0; y <= GRID; y++)
         for (unsigned x = 0; x <= GRID; x++)
            vertex(FIRST + y * (GRID + 1) + x, (float)x / GRID,
                   (float)y / GRID, mem, l);
      return;
   }
   for (unsigned c = 0, v = 0; c < GRID * GRID; c++) {
      static const unsigned corner[6][2] = {{0, 0}, {1, 0}, {0, 1},
                                            {0, 1}, {1, 0}, {1, 1}};
      for (unsigned k = 0; k < 6; k++, v++)
         vertex(v, (float)(c % GRID + corner[k][0]) / GRID,
                (float)(c / GRID + corner[k][1]) / GRID, mem, l);
   }
}

static void
draw(const struct layout *l, const uint8_t *base[2], const GLushort *elts)
{
   static const GLint comps[4] = {3, 3, GL_BGRA, 2};
   static const GLenum types[4] = {GL_FLOAT, GL_FLOAT, GL_UNSIGNED_BYTE,
                                   GL_FLOAT};

   glClearColor_(0, 0, 0, 0);
   glClear_(GL_COLOR_BUFFER_BIT);
   for (unsigned a = 0; a < 4; a++) {
      glVertexAttribPointer_(a, comps[a], types[a], a == 2, l->stride[a],
                             base[l->region[a]] + l->offset[a]);
      glEnableVertexAttribArray_(a);
   }
   if (l->indexed)
      glDrawElements_(GL_TRIANGLES, GRID * GRID * 6, GL_UNSIGNED_SHORT, elts);
   else
      glDrawArrays_(GL_TRIANGLES, 0, NV);
}

static int
run(const struct layout *l)
{
   uint8_t *mem[2] = {calloc(1, REGION_BYTES), calloc(1, REGION_BYTES)};
   uint8_t *vbo_mem = calloc(1, VBO_REGION1 + REGION_BYTES);
   GLushort elts[GRID * GRID * 6];
   GLuint vbo;
   unsigned bad = 0, maxd = 0;

   for (unsigned c = 0, i = 0; c < GRID * GRID; c++) {
      unsigned v = FIRST + c / GRID * (GRID + 1) + c % GRID;
      const unsigned q[6] = {v, v + 1, v + GRID + 1, v + GRID + 1, v + 1,
                             v + GRID + 2};
      for (unsigned k = 0; k < 6; k++)
         elts[i++] = q[k];
   }
   fill(mem, l);
   memcpy(vbo_mem, mem[0], REGION_BYTES);
   memcpy(vbo_mem + VBO_REGION1, mem[1], REGION_BYTES);

   /* the reference: the same bytes in a buffer object */
   const uint8_t *vbase[2] = {(const uint8_t *)0,
                              (const uint8_t *)(uintptr_t)VBO_REGION1};
   glGenBuffers_(1, &vbo);
   glBindBuffer_(GL_ARRAY_BUFFER, vbo);
   glBufferData_(GL_ARRAY_BUFFER, VBO_REGION1 + REGION_BYTES, vbo_mem,
                 GL_STATIC_DRAW);
   draw(l, vbase, elts);
   glReadPixels_(0, 0, S, S, GL_RGBA, GL_UNSIGNED_BYTE, ref);
   glBindBuffer_(GL_ARRAY_BUFFER, 0);

   const uint8_t *cbase[2] = {mem[0], mem[1]};
   draw(l, cbase, elts);
   glReadPixels_(0, 0, S, S, GL_RGBA, GL_UNSIGNED_BYTE, got);

   unsigned lit = 0;
   for (unsigned i = 0; i < S * S * 4; i++) {
      unsigned d = abs((int)got[i] - (int)ref[i]);
      if (d) {
         if (!bad)
            printf("  %s: pixel %u byte %u: client %u, VBO %u\n", l->name,
                   i / 4, i % 4, got[i], ref[i]);
         bad++;
      }
      maxd = d > maxd ? d : maxd;
      lit += (i % 4 == 3) && ref[i];
   }
   if (glGetError_() != GL_NO_ERROR) {
      printf("  %s: GL error\n", l->name);
      bad++;
   }
   if (lit < S * S / 2) {
      printf("  %s: only %u pixels drawn\n", l->name, lit);
      bad++;
   }
   printf("%s %s: %u bytes differ (max %u)\n", bad ? "FAIL" : "PASS", l->name,
          bad, maxd);
   free(mem[0]);
   free(mem[1]);
   free(vbo_mem);
   return !!bad;
}

int
main(int argc, char **argv)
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
   EGLint sa[] = {EGL_WIDTH, S, EGL_HEIGHT, S, EGL_NONE};
   EGLSurface s = createpbuffer(d, cfg, sa);
   EGLContext c = createcontext(d, cfg, EGL_NO_CONTEXT, NULL);
   if (!s || !c || !makecurrent(d, s, s, c))
      return 2;
   GET(glClearColor);
   GET(glClear);
   GET(glReadPixels);
   GET(glGetError);
   GET(glGetString);
   GET(glDrawArrays);
   GET(glDrawElements);
   GET(glGenBuffers);
   GET(glBindBuffer);
   GET(glBufferData);
   GET(glCreateShader);
   GET(glShaderSource);
   GET(glCompileShader);
   GET(glGetShaderiv);
   GET(glGetShaderInfoLog);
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
               "GL_ARB_vertex_array_bgra")) {
      printf("SKIP: no GL_ARB_vertex_array_bgra\n");
      return 0;
   }

   GLint ok = 0;
   prog = glCreateProgram_();
   compile(prog, GL_VERTEX_SHADER,
           "#version 120\n"
           "attribute vec3 p, n;\nattribute vec4 col;\nattribute vec2 tc;\n"
           "varying vec4 c;\n"
           "void main() {\n"
           "   gl_Position = vec4(p.xy, p.z * 0.5, 1.0);\n"
           "   c = 0.5 * col + 0.25 * vec4(tc, n.z, 1.0) +\n"
           "       0.125 * vec4(n.xy + 1.0, tc.x, n.z);\n"
           "}\n");
   compile(prog, GL_FRAGMENT_SHADER,
           "#version 120\nvarying vec4 c;\n"
           "void main() { gl_FragColor = c; }\n");
   glBindAttribLocation_(prog, 0, "p");
   glBindAttribLocation_(prog, 1, "n");
   glBindAttribLocation_(prog, 2, "col");
   glBindAttribLocation_(prog, 3, "tc");
   glLinkProgram_(prog);
   glGetProgramiv_(prog, GL_LINK_STATUS, &ok);
   if (!ok) {
      printf("link failed\n");
      return 2;
   }
   glUseProgram_(prog);

   int fails = 0, ran = 0;
   for (unsigned i = 0; i < sizeof(layouts) / sizeof(layouts[0]); i++) {
      int want = argc < 2;

      for (int a = 1; a < argc; a++)
         want |= !strcmp(argv[a], layouts[i].name);
      if (want) {
         fails += run(&layouts[i]);
         ran++;
      }
   }
   printf("%s: %d of %d cases failed\n", fails ? "FAIL" : "PASS", fails, ran);
   return !!fails;
}
