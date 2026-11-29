/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * GL_BGRA unsigned byte vertex colors (PIPE_FORMAT_B8G8R8A8_UNORM, issue
 * #102), as Irrlicht sends them: a 36-byte vertex (position, normal, BGRA
 * color, texture coordinate).  Each case draws a 64x64 quad of four
 * differently colored corners, smooth shaded, and must give the same pixels
 * (each byte within 1) as the same draw with float colors:
 *
 *   ff_*      fixed function, glColorPointer(GL_BGRA, GL_UNSIGNED_BYTE)
 *   glsl_*    glVertexAttribPointer(GL_BGRA, GL_UNSIGNED_BYTE, normalized)
 *             into a GLSL 1.20 program that passes the color on
 *   swz_*     the same with a program that reads only z and x
 *             (vec4(c.z, 0.5, c.x, 1.0)), and blue_* one that reads only z
 *   *_client  from a client array, *_vbo from a buffer object;
 *   *_elts    the same through glDrawElements (indexed, the per-index fetch)
 *
 *   sgx_bgra_vertex [case...]
 *
 * Run it with and without SGX_DEBUG=nozerocopy (the gather).  With
 * SGX_DEBUG=draw, "zero-copy draw" lines show the draws that took zero-copy.
 *
 * zig cc -target x86_64-linux-gnu.2.36 -I<mesa include> -o sgx_bgra_vertex
 * sgx_bgra_vertex.c -ldl
 */
#include <dlfcn.h>
#include <stddef.h>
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
G(glFinish);
G(glGetError);
G(glGetString);
G(glVertexPointer);
G(glColorPointer);
G(glEnableClientState);
G(glDisableClientState);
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
G(glDisableVertexAttribArray);

/* Irrlicht's S3DVertex */
struct vtx {
   float pos[3], normal[3];
   uint8_t bgra[4];
   float tc[2];
};

/* the float colors' twin */
struct fvtx {
   float pos[3];
   float rgba[4];
};

/* corners, as a strip; red and blue differ in every corner */
static const float corner[4][2] = {{-1, -1}, {1, -1}, {-1, 1}, {1, 1}};
static const uint8_t rgba8[4][4] = {
   {255, 0, 0, 255}, {0, 0, 255, 255}, {200, 30, 90, 255}, {17, 240, 128, 255}};
static const GLushort elts[6] = {0, 1, 2, 2, 1, 3};

static struct vtx bv[4];
static struct fvtx fv[4];
static GLuint bvbo, fvbo, glsl_prog, swz_prog, blue_prog;

static GLuint
program(const char *vs)
{
   const char *fs =
      "#version 120\nvarying vec4 c;\nvoid main() { gl_FragColor = c; }\n";
   GLuint p = glCreateProgram_();
   GLuint v = glCreateShader_(GL_VERTEX_SHADER),
          f = glCreateShader_(GL_FRAGMENT_SHADER);
   GLint ok = 0;

   glShaderSource_(v, 1, &vs, NULL);
   glCompileShader_(v);
   glGetShaderiv_(v, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      char log[1024] = "";
      glGetShaderInfoLog_(v, sizeof(log), NULL, log);
      printf("vs: %s\n", log);
      exit(2);
   }
   glShaderSource_(f, 1, &fs, NULL);
   glCompileShader_(f);
   glAttachShader_(p, v);
   glAttachShader_(p, f);
   glBindAttribLocation_(p, 0, "p");
   glBindAttribLocation_(p, 1, "col");
   glLinkProgram_(p);
   glGetProgramiv_(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      printf("link failed\n");
      exit(2);
   }
   return p;
}

static void
draw(int elements)
{
   if (elements)
      glDrawElements_(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, elts);
   else
      glDrawArrays_(GL_TRIANGLE_STRIP, 0, 4);
}

/* the quad into px: bgra (else float colors), through prog (0: fixed
 * function), from a buffer object or a client array */
static void
render(int bgra, GLuint prog, int vbo, int elements, uint8_t *px)
{
   const void *pos, *col;
   GLsizei stride;

   glClearColor_(0, 0, 0, 0);
   glClear_(GL_COLOR_BUFFER_BIT);
   glBindBuffer_(GL_ARRAY_BUFFER, vbo ? (bgra ? bvbo : fvbo) : 0);
   /* (a buffer object's offsets as pointers) */
   if (bgra) {
      uintptr_t b = vbo ? 0 : (uintptr_t)bv;
      stride = sizeof(struct vtx);
      pos = (const void *)(b + offsetof(struct vtx, pos));
      col = (const void *)(b + offsetof(struct vtx, bgra));
   } else {
      uintptr_t b = vbo ? 0 : (uintptr_t)fv;
      stride = sizeof(struct fvtx);
      pos = (const void *)(b + offsetof(struct fvtx, pos));
      col = (const void *)(b + offsetof(struct fvtx, rgba));
   }
   glUseProgram_(prog);
   if (prog) {
      glVertexAttribPointer_(0, 3, GL_FLOAT, GL_FALSE, stride, pos);
      if (bgra)
         glVertexAttribPointer_(1, GL_BGRA, GL_UNSIGNED_BYTE, GL_TRUE, stride,
                                col);
      else
         glVertexAttribPointer_(1, 4, GL_FLOAT, GL_FALSE, stride, col);
      glEnableVertexAttribArray_(0);
      glEnableVertexAttribArray_(1);
      draw(elements);
      glDisableVertexAttribArray_(0);
      glDisableVertexAttribArray_(1);
   } else {
      glVertexPointer_(3, GL_FLOAT, stride, pos);
      if (bgra)
         glColorPointer_(GL_BGRA, GL_UNSIGNED_BYTE, stride, col);
      else
         glColorPointer_(4, GL_FLOAT, stride, col);
      glEnableClientState_(GL_VERTEX_ARRAY);
      glEnableClientState_(GL_COLOR_ARRAY);
      draw(elements);
      glDisableClientState_(GL_VERTEX_ARRAY);
      glDisableClientState_(GL_COLOR_ARRAY);
   }
   glUseProgram_(0);
   glBindBuffer_(GL_ARRAY_BUFFER, 0);
   glFinish_();
   glReadPixels_(0, 0, S, S, GL_RGBA, GL_UNSIGNED_BYTE, px);
}

static int
run(const char *name)
{
   static uint8_t want[S * S * 4], got[S * S * 4];
   GLuint prog;
   int vbo = !!strstr(name, "_vbo"), elements = !!strstr(name, "_elts");
   unsigned bad = 0, maxd = 0, at = 0;

   if (!strncmp(name, "ff_", 3))
      prog = 0;
   else if (!strncmp(name, "glsl_", 5))
      prog = glsl_prog;
   else if (!strncmp(name, "swz_", 4))
      prog = swz_prog;
   else if (!strncmp(name, "blue_", 5))
      prog = blue_prog;
   else {
      printf("no case %s\n", name);
      return 1;
   }
   render(0, prog, vbo, elements, want);
   render(1, prog, vbo, elements, got);
   for (unsigned i = 0; i < sizeof(got); i++) {
      unsigned d = abs((int)got[i] - (int)want[i]);
      if (d > 1 && !bad++)
         at = i;
      if (d > maxd)
         maxd = d;
   }
   GLenum err = glGetError_();
   int ok = !bad && !err;
   if (bad)
      printf("%s %s: %u bytes off (max %u), first at (%u, %u) got "
             "%u,%u,%u,%u want %u,%u,%u,%u\n",
             "FAIL", name, bad, maxd, at / 4 % S, at / 4 / S, got[at & ~3u],
             got[(at & ~3u) + 1], got[(at & ~3u) + 2], got[(at & ~3u) + 3],
             want[at & ~3u], want[(at & ~3u) + 1], want[(at & ~3u) + 2],
             want[(at & ~3u) + 3]);
   else
      printf("%s %s: max diff %u, centre %u,%u,%u,%u%s\n", ok ? "PASS" : "FAIL",
             name, maxd, got[4 * (S / 2 * S + S / 2)],
             got[4 * (S / 2 * S + S / 2) + 1], got[4 * (S / 2 * S + S / 2) + 2],
             got[4 * (S / 2 * S + S / 2) + 3], err ? " (GL error)" : "");
   return !ok;
}

int
main(int argc, char **argv)
{
   static const char *all[] = {
      "ff_client",   "ff_vbo",     "ff_client_elts",   "ff_vbo_elts",
      "glsl_client", "glsl_vbo",   "glsl_client_elts", "glsl_vbo_elts",
      "swz_client",  "swz_vbo",    "blue_client",      "blue_vbo"};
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
   EGLint ca[] = {EGL_SURFACE_TYPE,
                  EGL_PBUFFER_BIT,
                  EGL_RED_SIZE,
                  8,
                  EGL_ALPHA_SIZE,
                  8,
                  EGL_RENDERABLE_TYPE,
                  EGL_OPENGL_BIT,
                  EGL_NONE};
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
   GET(glViewport);
   GET(glReadPixels);
   GET(glFinish);
   GET(glGetError);
   GET(glGetString);
   GET(glVertexPointer);
   GET(glColorPointer);
   GET(glEnableClientState);
   GET(glDisableClientState);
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
   GET(glDisableVertexAttribArray);
   printf("renderer: %s\n", glGetString_(GL_RENDERER));
   if (!strstr((const char *)glGetString_(GL_EXTENSIONS),
               "GL_ARB_vertex_array_bgra")) {
      printf("SKIP: no GL_ARB_vertex_array_bgra\n");
      return 0;
   }

   for (unsigned i = 0; i < 4; i++) {
      bv[i].pos[0] = fv[i].pos[0] = corner[i][0];
      bv[i].pos[1] = fv[i].pos[1] = corner[i][1];
      bv[i].normal[2] = 1;
      bv[i].bgra[0] = rgba8[i][2];
      bv[i].bgra[1] = rgba8[i][1];
      bv[i].bgra[2] = rgba8[i][0];
      bv[i].bgra[3] = rgba8[i][3];
      bv[i].tc[0] = (corner[i][0] + 1) / 2;
      bv[i].tc[1] = (corner[i][1] + 1) / 2;
      for (unsigned k = 0; k < 4; k++)
         fv[i].rgba[k] = rgba8[i][k] / 255.0f;
   }
   glGenBuffers_(1, &bvbo);
   glBindBuffer_(GL_ARRAY_BUFFER, bvbo);
   glBufferData_(GL_ARRAY_BUFFER, sizeof(bv), bv, GL_STATIC_DRAW);
   glGenBuffers_(1, &fvbo);
   glBindBuffer_(GL_ARRAY_BUFFER, fvbo);
   glBufferData_(GL_ARRAY_BUFFER, sizeof(fv), fv, GL_STATIC_DRAW);
   glBindBuffer_(GL_ARRAY_BUFFER, 0);
   glsl_prog = program("#version 120\nattribute vec4 p;\nattribute vec4 col;\n"
                       "varying vec4 c;\n"
                       "void main() { gl_Position = p; c = col; }\n");
   swz_prog = program("#version 120\nattribute vec4 p;\nattribute vec4 col;\n"
                      "varying vec4 c;\nvoid main() { gl_Position = p; "
                      "c = vec4(col.z, 0.5, col.x, 1.0); }\n");
   blue_prog = program("#version 120\nattribute vec4 p;\nattribute vec4 col;\n"
                       "varying vec4 c;\n"
                       "void main() { gl_Position = p; c = vec4(col.z); }\n");
   glViewport_(0, 0, S, S);

   int fails = 0;
   if (argc > 1)
      for (int i = 1; i < argc; i++)
         fails += run(argv[i]);
   else
      for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]); i++)
         fails += run(all[i]);
   printf("%s: %d failed\n", fails ? "FAIL" : "PASS", fails);
   return !!fails;
}
