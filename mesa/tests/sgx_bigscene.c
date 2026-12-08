/* SPDX-License-Identifier: MIT */
/* Copyright © 2026 Joseph Telaak */
/* sgx_bigscene: frames whose geometry doesn't fit the parameter buffer, so the
 * TA runs out of pages mid-scene and the microkernel must render part of it
 * to go on (docs/UKERNEL.md "Out of memory"). A Luanti world at a long view
 * range is such a frame (issue #5: about 490,000 vertices and 734,000
 * indices a frame). Each frame is that many small quads, indexed, with a
 * texture coordinate and a colour per vertex, scattered over a 1024x600
 * target with a depth buffer, in draws of 1000 quads.
 *
 *   sgx_bigscene [quads a frame] [frames]
 *
 * Prints ms a frame and the GL reset status after each frame, and checks the
 * pixel at the centre against a full-target quad drawn last, nearest. A
 * frame the GPU never finishes is a job timeout in the kernel's log.
 *
 * Surfaceless EGL, OpenGL ES 2.0 on a pbuffer.
 * zig cc -target x86_64-linux-gnu.2.36 -O2 -I<mesa include> -o sgx_bigscene sgx_bigscene.c -ldl
 */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define EGLF(X)                                                                                    \
   X(EGLDisplay, eglGetPlatformDisplay, (EGLenum, void *, const EGLAttrib *))                     \
   X(EGLBoolean, eglInitialize, (EGLDisplay, EGLint *, EGLint *))                                 \
   X(EGLBoolean, eglBindAPI, (EGLenum))                                                            \
   X(EGLBoolean, eglChooseConfig, (EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *))    \
   X(EGLContext, eglCreateContext, (EGLDisplay, EGLConfig, EGLContext, const EGLint *))           \
   X(EGLSurface, eglCreatePbufferSurface, (EGLDisplay, EGLConfig, const EGLint *))                \
   X(EGLBoolean, eglMakeCurrent, (EGLDisplay, EGLSurface, EGLSurface, EGLContext))                \
   X(void *, eglGetProcAddress, (const char *))
#define GLF(X)                                                                                     \
   X(void, glViewport, (GLint, GLint, GLsizei, GLsizei))                                           \
   X(void, glClearColor, (GLfloat, GLfloat, GLfloat, GLfloat))                                     \
   X(void, glClear, (GLbitfield))                                                                  \
   X(void, glEnable, (GLenum))                                                                     \
   X(GLuint, glCreateShader, (GLenum))                                                             \
   X(void, glShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *))                \
   X(void, glCompileShader, (GLuint))                                                              \
   X(GLuint, glCreateProgram, (void))                                                              \
   X(void, glAttachShader, (GLuint, GLuint))                                                       \
   X(void, glBindAttribLocation, (GLuint, GLuint, const GLchar *))                                 \
   X(void, glLinkProgram, (GLuint))                                                                \
   X(void, glUseProgram, (GLuint))                                                                 \
   X(void, glGetProgramiv, (GLuint, GLenum, GLint *))                                              \
   X(void, glGenBuffers, (GLsizei, GLuint *))                                                      \
   X(void, glBindBuffer, (GLenum, GLuint))                                                         \
   X(void, glBufferData, (GLenum, GLsizeiptr, const void *, GLenum))                               \
   X(void, glVertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *))       \
   X(void, glEnableVertexAttribArray, (GLuint))                                                    \
   X(void, glDrawElements, (GLenum, GLsizei, GLenum, const void *))                                \
   X(void, glDrawArrays, (GLenum, GLint, GLsizei))                                                 \
   X(void, glReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *))                 \
   X(void, glFinish, (void))                                                                       \
   X(GLenum, glGetError, (void))

#define DECL(r, n, a) static r(*p_##n) a;
EGLF(DECL)
GLF(DECL)
static GLenum (*p_glGetGraphicsResetStatusEXT)(void);

#define W 1024
#define H 600
#define CHUNK 1000 /* quads a draw: 4000 vertices, under 16-bit indices */

struct vtx {
   float x, y, z, u, v;
   uint8_t c[4];
};

static const char *vs_src = "attribute vec3 pos; attribute vec2 uv; attribute vec4 col;\n"
                            "varying vec2 v_uv; varying vec4 v_col;\n"
                            "void main() { v_uv = uv; v_col = col; gl_Position = vec4(pos, 1.0); }\n";
static const char *fs_src = "precision mediump float; varying vec2 v_uv; varying vec4 v_col;\n"
                            "void main() { gl_FragColor = v_col * vec4(v_uv, 1.0, 1.0); }\n";

static double now(void)
{
   struct timespec t;

   clock_gettime(CLOCK_MONOTONIC, &t);
   return t.tv_sec + t.tv_nsec * 1e-9;
}

static unsigned rnd(unsigned *s)
{
   *s = *s * 1103515245u + 12345u;
   return *s >> 8;
}

int main(int argc, char **argv)
{
   int quads = argc > 1 ? atoi(argv[1]) : 120000, frames = argc > 2 ? atoi(argv[2]) : 3;
   int chunks = (quads + CHUNK - 1) / CHUNK;

   void *egl = dlopen("libEGL.so.1", RTLD_NOW), *gles = dlopen("libGLESv2.so.2", RTLD_NOW);
   if (!egl || !gles) {
      fprintf(stderr, "dlopen: %s\n", dlerror());
      return 1;
   }
#define LOADE(r, n, a) p_##n = (r(*) a)dlsym(egl, #n);
   EGLF(LOADE)
#define LOADG(r, n, a) p_##n = (r(*) a)dlsym(gles, #n);
   GLF(LOADG)
   p_glGetGraphicsResetStatusEXT =
      (GLenum(*)(void))p_eglGetProcAddress("glGetGraphicsResetStatusEXT");

   EGLDisplay d = p_eglGetPlatformDisplay(0x31DD /* EGL_PLATFORM_SURFACELESS_MESA */,
                                        EGL_DEFAULT_DISPLAY, NULL);
   EGLint maj, min, nc;
   EGLConfig cfg;
   const EGLint ca[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                        EGL_RED_SIZE, 8, EGL_DEPTH_SIZE, 24, EGL_NONE};
   const EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   const EGLint pa[] = {EGL_WIDTH, W, EGL_HEIGHT, H, EGL_NONE};

   if (!p_eglInitialize(d, &maj, &min) || !p_eglBindAPI(EGL_OPENGL_ES_API) ||
       !p_eglChooseConfig(d, ca, &cfg, 1, &nc) || nc < 1) {
      fprintf(stderr, "EGL setup failed\n");
      return 1;
   }
   EGLContext c = p_eglCreateContext(d, cfg, EGL_NO_CONTEXT, xa);
   EGLSurface s = p_eglCreatePbufferSurface(d, cfg, pa);
   if (!p_eglMakeCurrent(d, s, s, c)) {
      fprintf(stderr, "eglMakeCurrent failed\n");
      return 1;
   }

   GLuint vs = p_glCreateShader(GL_VERTEX_SHADER), fs = p_glCreateShader(GL_FRAGMENT_SHADER),
          prog = p_glCreateProgram();
   GLint ok;
   p_glShaderSource(vs, 1, &vs_src, NULL);
   p_glCompileShader(vs);
   p_glShaderSource(fs, 1, &fs_src, NULL);
   p_glCompileShader(fs);
   p_glAttachShader(prog, vs);
   p_glAttachShader(prog, fs);
   p_glBindAttribLocation(prog, 0, "pos");
   p_glBindAttribLocation(prog, 1, "uv");
   p_glBindAttribLocation(prog, 2, "col");
   p_glLinkProgram(prog);
   p_glGetProgramiv(prog, GL_LINK_STATUS, &ok);
   if (!ok) {
      fprintf(stderr, "link failed\n");
      return 1;
   }
   p_glUseProgram(prog);

   /* one vertex and index buffer per chunk, as a game's mesh buffers */
   GLuint *vb = calloc(chunks, sizeof(*vb)), ib, full;
   struct vtx *v = malloc(CHUNK * 4 * sizeof(*v));
   uint16_t *idx = malloc(CHUNK * 6 * sizeof(*idx));
   unsigned seed = 1;

   for (int q = 0; q < CHUNK; q++) {
      static const uint16_t k[6] = {0, 1, 2, 2, 1, 3};
      for (int i = 0; i < 6; i++)
         idx[q * 6 + i] = q * 4 + k[i];
   }
   p_glGenBuffers(1, &ib);
   p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ib);
   p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, CHUNK * 6 * sizeof(*idx), idx, GL_STATIC_DRAW);
   p_glGenBuffers(chunks, vb);
   for (int ch = 0; ch < chunks; ch++) {
      for (int q = 0; q < CHUNK; q++) {
         /* 8x8 pixels, anywhere, at a depth behind the last quad */
         float x = (rnd(&seed) % (W - 8)) * 2.0f / W - 1, y = (rnd(&seed) % (H - 8)) * 2.0f / H - 1;
         float z = 0.5f * (rnd(&seed) % 1000) / 1000.0f;
         for (int i = 0; i < 4; i++) {
            struct vtx *p = &v[q * 4 + i];
            p->x = x + (i & 1) * 16.0f / W;
            p->y = y + (i >> 1) * 16.0f / H;
            p->z = z;
            p->u = i & 1;
            p->v = i >> 1;
            p->c[0] = rnd(&seed);
            p->c[1] = rnd(&seed);
            p->c[2] = rnd(&seed);
            p->c[3] = 255;
         }
      }
      p_glBindBuffer(GL_ARRAY_BUFFER, vb[ch]);
      p_glBufferData(GL_ARRAY_BUFFER, CHUNK * 4 * sizeof(*v), v, GL_STATIC_DRAW);
   }
   static const struct vtx fq[4] = {{-1, -1, -0.5f, 1, 1, {0, 255, 0, 255}},
                                    {1, -1, -0.5f, 1, 1, {0, 255, 0, 255}},
                                    {-1, 1, -0.5f, 1, 1, {0, 255, 0, 255}},
                                    {1, 1, -0.5f, 1, 1, {0, 255, 0, 255}}};
   p_glGenBuffers(1, &full);
   p_glBindBuffer(GL_ARRAY_BUFFER, full);
   p_glBufferData(GL_ARRAY_BUFFER, sizeof(fq), fq, GL_STATIC_DRAW);
   for (int a = 0; a < 3; a++)
      p_glEnableVertexAttribArray(a);
   p_glViewport(0, 0, W, H);
   p_glEnable(GL_DEPTH_TEST);
   p_glClearColor(0, 0, 0.5f, 1);
   printf("%d quads a frame: %d vertices, %d indices, %d draws\n", chunks * CHUNK,
          chunks * CHUNK * 4, chunks * CHUNK * 6, chunks + 1);

   int fail = 0;
   for (int f = 0; f < frames; f++) {
      double t0 = now();
      uint8_t px[4] = {0};

      p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
      for (int ch = 0; ch < chunks; ch++) {
         p_glBindBuffer(GL_ARRAY_BUFFER, vb[ch]);
         p_glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(struct vtx), (void *)0);
         p_glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(struct vtx), (void *)12);
         p_glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(struct vtx), (void *)20);
         p_glDrawElements(GL_TRIANGLES, CHUNK * 6, GL_UNSIGNED_SHORT, 0);
      }
      p_glBindBuffer(GL_ARRAY_BUFFER, full);
      p_glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(struct vtx), (void *)0);
      p_glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(struct vtx), (void *)12);
      p_glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(struct vtx), (void *)20);
      p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      p_glReadPixels(W / 2, H / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
      GLenum reset = p_glGetGraphicsResetStatusEXT ? p_glGetGraphicsResetStatusEXT() : 0;
      int good = px[0] < 8 && px[1] > 247 && px[2] < 8 && !reset;
      printf("frame %d: %.0f ms, centre %d,%d,%d, reset 0x%x, %s\n", f, (now() - t0) * 1e3,
             px[0], px[1], px[2], reset, good ? "ok" : "BAD");
      fflush(stdout);
      if (!good) {
         fail = 1;
         break;
      }
   }
   printf("GL error 0x%x\n%s\n", p_glGetError(), fail ? "FAIL" : "PASS");
   return fail;
}
