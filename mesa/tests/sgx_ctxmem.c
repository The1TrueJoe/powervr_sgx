/* SPDX-License-Identifier: MIT */
/* Copyright © 2026 Joseph Telaak */
/* sgx_ctxmem: the memory a GPU context holds (#358). Each display of a
 * process is its own screen and GPU context: piglit's
 * glx-multithread-clearbuffer opens 16, and at ~124 MB of frame rings each
 * filled a 1.7 GB board. -n GBM devices, each on a render-node fd of its
 * own, are opened one after another and kept; each draws -f frames (a clear
 * and a triangle into a 64x64 texture, glFlush between: every frame slot
 * used). Then the last one draws a frame of one draw of 60,000 vertices from
 * client memory, the covering triangle last, and a frame of -d one-row
 * draws, each its own colour, so a growing ring takes more chunks mid-frame;
 * both are checked by their pixels.
 *
 *   sgx_ctxmem [-n displays] [-f frames] [-d draws] [-m MiB]
 *
 * Prints the system's Shmem and the process's drm-total after each display,
 * and FAILs when a display took more than -m MiB (24 by default) or a pixel
 * is wrong. SGX_CTXMEM_NODE names the node (default /dev/dri/renderD128).
 *
 * zig cc -target x86_64-linux-gnu.2.36 -O2 -I<mesa include> -o sgx_ctxmem sgx_ctxmem.c -ldl
 */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define S       64 /* the target, S x S */
#define BIG     60000
#define MAX_DPY 32

#define EGLF(X)                                                                \
   X(EGLDisplay, eglGetPlatformDisplay, (EGLenum, void *, const EGLAttrib *)) \
   X(EGLBoolean, eglInitialize, (EGLDisplay, EGLint *, EGLint *))             \
   X(EGLBoolean, eglBindAPI, (EGLenum))                                        \
   X(EGLBoolean, eglChooseConfig,                                              \
     (EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *))              \
   X(EGLContext, eglCreateContext,                                             \
     (EGLDisplay, EGLConfig, EGLContext, const EGLint *))                      \
   X(EGLBoolean, eglMakeCurrent,                                               \
     (EGLDisplay, EGLSurface, EGLSurface, EGLContext))
#define GLF(X)                                                                 \
   X(void, glGenTextures, (GLsizei, GLuint *))                                 \
   X(void, glBindTexture, (GLenum, GLuint))                                    \
   X(void, glTexImage2D,                                                       \
     (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum,           \
      const void *))                                                           \
   X(void, glTexParameteri, (GLenum, GLenum, GLint))                           \
   X(void, glGenFramebuffers, (GLsizei, GLuint *))                             \
   X(void, glBindFramebuffer, (GLenum, GLuint))                                \
   X(void, glFramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint))    \
   X(GLenum, glCheckFramebufferStatus, (GLenum))                               \
   X(void, glViewport, (GLint, GLint, GLsizei, GLsizei))                       \
   X(void, glClearColor, (GLfloat, GLfloat, GLfloat, GLfloat))                 \
   X(void, glClear, (GLbitfield))                                              \
   X(GLuint, glCreateShader, (GLenum))                                         \
   X(void, glShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *)) \
   X(void, glCompileShader, (GLuint))                                          \
   X(GLuint, glCreateProgram, (void))                                          \
   X(void, glAttachShader, (GLuint, GLuint))                                   \
   X(void, glBindAttribLocation, (GLuint, GLuint, const GLchar *))             \
   X(void, glLinkProgram, (GLuint))                                            \
   X(void, glGetProgramiv, (GLuint, GLenum, GLint *))                          \
   X(void, glUseProgram, (GLuint))                                             \
   X(GLint, glGetUniformLocation, (GLuint, const GLchar *))                    \
   X(void, glUniform4f, (GLint, GLfloat, GLfloat, GLfloat, GLfloat))           \
   X(void, glEnableVertexAttribArray, (GLuint))                                \
   X(void, glVertexAttribPointer,                                              \
     (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *))                \
   X(void, glDrawArrays, (GLenum, GLint, GLsizei))                             \
   X(void, glReadPixels,                                                       \
     (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *))                 \
   X(void, glFlush, (void))                                                    \
   X(void, glFinish, (void))                                                   \
   X(GLenum, glGetError, (void))
#define DECL(r, n, a) static r(*p_##n) a;
EGLF(DECL)
GLF(DECL)
#undef DECL

struct gbm_device;

static long
shmem_kb(void)
{
   char line[256];
   long v = -1;
   FILE *f = fopen("/proc/meminfo", "r");

   while (f && fgets(line, sizeof(line), f))
      if (!strncmp(line, "Shmem:", 6))
         v = strtol(line + 6, NULL, 10);
   if (f)
      fclose(f);
   return v;
}

/* the process's drm-total-* over its DRM fds, in KiB */
static long
drm_kb(void)
{
   DIR *d = opendir("/proc/self/fdinfo");
   struct dirent *e;
   long sum = 0;

   while (d && (e = readdir(d))) {
      char path[64], line[256];
      FILE *f;

      snprintf(path, sizeof(path), "/proc/self/fdinfo/%s", e->d_name);
      if (!(f = fopen(path, "r")))
         continue;
      while (fgets(line, sizeof(line), f)) {
         char *c = strchr(line, ':');

         if (!c || strncmp(line, "drm-total-", 10))
            continue;
         long v = strtol(c + 1, &c, 10);
         while (*c == ' ')
            c++;
         if (!strncmp(c, "MiB", 3))
            v *= 1024;
         else if (strncmp(c, "KiB", 3))
            v /= 1024;
         sum += v;
      }
      fclose(f);
   }
   if (d)
      closedir(d);
   return sum;
}

static GLint u_color;

/* a context on a GBM device of its own, current, drawing into an S x S
 * texture */
static bool
open_display(struct gbm_device *(*create)(int), const char *node)
{
   int fd = open(node, O_RDWR | O_CLOEXEC);
   struct gbm_device *gbm = fd >= 0 ? create(fd) : NULL;
   EGLDisplay d = gbm ? p_eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, gbm, NULL)
                      : EGL_NO_DISPLAY;

   if (d == EGL_NO_DISPLAY || !p_eglInitialize(d, NULL, NULL)) {
      fprintf(stderr, "no EGL display on %s\n", node);
      return false;
   }
   p_eglBindAPI(EGL_OPENGL_ES_API);
   const EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE};
   const EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   EGLConfig cfg;
   EGLint n = 0;
   EGLContext c = p_eglChooseConfig(d, ca, &cfg, 1, &n) && n
                     ? p_eglCreateContext(d, cfg, EGL_NO_CONTEXT, xa)
                     : EGL_NO_CONTEXT;

   if (c == EGL_NO_CONTEXT ||
       !p_eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, c)) {
      fprintf(stderr, "no surfaceless ES 2.0 context\n");
      return false;
   }

   GLuint tex, fb;
   p_glGenTextures(1, &tex);
   p_glBindTexture(GL_TEXTURE_2D, tex);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, S, S, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                  NULL);
   p_glGenFramebuffers(1, &fb);
   p_glBindFramebuffer(GL_FRAMEBUFFER, fb);
   p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                            tex, 0);
   if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      fprintf(stderr, "framebuffer incomplete\n");
      return false;
   }
   p_glViewport(0, 0, S, S);

   static const char *vs = "attribute vec4 p; void main() { gl_Position = p; }";
   static const char *fs =
      "precision mediump float; uniform vec4 c; void main() { gl_FragColor = c; }";
   GLuint prog = p_glCreateProgram(), sh;
   GLint ok = 0;

   sh = p_glCreateShader(GL_VERTEX_SHADER);
   p_glShaderSource(sh, 1, &vs, NULL);
   p_glCompileShader(sh);
   p_glAttachShader(prog, sh);
   sh = p_glCreateShader(GL_FRAGMENT_SHADER);
   p_glShaderSource(sh, 1, &fs, NULL);
   p_glCompileShader(sh);
   p_glAttachShader(prog, sh);
   p_glBindAttribLocation(prog, 0, "p");
   p_glLinkProgram(prog);
   p_glGetProgramiv(prog, GL_LINK_STATUS, &ok);
   if (!ok) {
      fprintf(stderr, "program didn't link\n");
      return false;
   }
   p_glUseProgram(prog);
   u_color = p_glGetUniformLocation(prog, "c");
   p_glEnableVertexAttribArray(0);
   return true;
}

static void
draw(const float *v, int count, float r, float g, float b)
{
   p_glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, v);
   p_glUniform4f(u_color, r, g, b, 1);
   p_glDrawArrays(GL_TRIANGLES, 0, count);
}

static const float cover[] = {-1, -1, 0, 1, 3, -1, 0, 1, -1, 3, 0, 1};

static bool
near(uint8_t a, float want)
{
   int w = (int)(want * 255 + 0.5f);
   return a >= w - 2 && a <= w + 2;
}

int
main(int argc, char **argv)
{
   unsigned n_dpy = 8, frames = 12, draws = 4000;
   long max_mb = 24;
   const char *node = getenv("SGX_CTXMEM_NODE") ? getenv("SGX_CTXMEM_NODE")
                                                : "/dev/dri/renderD128";

   for (int i = 1; i + 1 < argc; i += 2) {
      if (!strcmp(argv[i], "-n"))
         n_dpy = atoi(argv[i + 1]);
      else if (!strcmp(argv[i], "-f"))
         frames = atoi(argv[i + 1]);
      else if (!strcmp(argv[i], "-d"))
         draws = atoi(argv[i + 1]);
      else if (!strcmp(argv[i], "-m"))
         max_mb = atol(argv[i + 1]);
   }
   if (!n_dpy || n_dpy > MAX_DPY || draws > S * 1000) {
      fprintf(stderr, "usage: sgx_ctxmem [-n 1-%d] [-f frames] [-d draws] [-m MiB]\n",
              MAX_DPY);
      return 2;
   }

   void *egl = dlopen("libEGL.so.1", RTLD_NOW), *gles = dlopen("libGLESv2.so.2", RTLD_NOW),
        *gbm = dlopen("libgbm.so.1", RTLD_NOW);
   if (!egl || !gles || !gbm) {
      fprintf(stderr, "no libEGL.so.1, libGLESv2.so.2 or libgbm.so.1\n");
      return 2;
   }
   struct gbm_device *(*create)(int) = dlsym(gbm, "gbm_create_device");
#define LOAD_EGL(r, n, a)                                                      \
   if (!(p_##n = (r(*) a)dlsym(egl, #n))) {                                    \
      fprintf(stderr, "no %s\n", #n);                                          \
      return 2;                                                                \
   }
#define LOAD_GL(r, n, a)                                                       \
   if (!(p_##n = (r(*) a)dlsym(gles, #n))) {                                   \
      fprintf(stderr, "no %s\n", #n);                                          \
      return 2;                                                                \
   }
   EGLF(LOAD_EGL)
   GLF(LOAD_GL)

   bool pass = true;
   long shm0 = shmem_kb(), drm0 = drm_kb(), shm = shm0, worst = 0;

   printf("start: Shmem %ld kB\n", shm0);
   for (unsigned i = 0; i < n_dpy; i++) {
      if (!open_display(create, node))
         return 2;
      for (unsigned f = 0; f < frames; f++) {
         static const float tri[] = {-1, -1, 0, 1, 1, -1, 0, 1, 0, 1, 0, 1};
         p_glClearColor(0, 0, f & 1, 1);
         p_glClear(GL_COLOR_BUFFER_BIT);
         draw(tri, 3, 0, 1, 0);
         p_glFlush();
      }
      p_glFinish();
      long now = shmem_kb();
      printf("display %u: Shmem +%ld kB (+%ld kB in all), drm-total %ld kB\n", i,
             now - shm, now - shm0, drm_kb() - drm0);
      if (now - shm > worst)
         worst = now - shm;
      shm = now;
   }

   /* one draw past a 256 KB chunk, the covering triangle at its end */
   float *big = calloc(BIG * 4, sizeof(float));
   uint8_t px[S * S * 4];

   for (int i = 0; i < BIG; i++)
      big[i * 4 + 3] = 1; /* (0, 0, 0, 1) thrice: nothing drawn */
   memcpy(big + (BIG - 3) * 4, cover, sizeof(cover));
   p_glClearColor(0, 0, 0, 1);
   p_glClear(GL_COLOR_BUFFER_BIT);
   draw(big, BIG, 0, 1, 0);
   p_glReadPixels(0, 0, S, S, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (int i = 0; i < S * S && pass; i++)
      if (!near(px[i * 4], 0) || !near(px[i * 4 + 1], 1)) {
         printf("big draw: pixel %d is %02x%02x%02x, want 00ff00\n", i,
                px[i * 4], px[i * 4 + 1], px[i * 4 + 2]);
         pass = false;
      }
   free(big);

   /* many draws: draw k fills row k % S, red (37 k mod 256) / 255; a row
    * ends with the frame's last draw to it */
   p_glClear(GL_COLOR_BUFFER_BIT);
   for (unsigned k = 0; k < draws; k++) {
      float y0 = (float)(k % S) / S * 2 - 1, y1 = y0 + 2.0f / S;
      const float row[] = {-1, y0, 0, 1, 1, y0, 0, 1, -1, y1, 0, 1,
                           1,  y0, 0, 1, 1, y1, 0, 1, -1, y1, 0, 1};
      draw(row, 6, (float)(k * 37 % 256) / 255, 0, 1);
   }
   p_glReadPixels(0, 0, S, S, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (unsigned y = 0; y < S && pass && draws >= S; y++) {
      unsigned k = draws - 1 - ((draws - 1 - y) % S);
      uint8_t *p = px + (y * S + S / 2) * 4;
      if (!near(p[0], (float)(k * 37 % 256) / 255) || !near(p[2], 1)) {
         printf("draws: row %u is %02x%02x%02x, want draw %u's\n", y, p[0], p[1],
                p[2], k);
         pass = false;
      }
   }
   if (p_glGetError() != GL_NO_ERROR) {
      printf("GL error\n");
      pass = false;
   }

   printf("most a display took: %ld kB (limit %ld MiB); after the big frames "
          "Shmem +%ld kB in all\n",
          worst, max_mb, shmem_kb() - shm0);
   if (worst > max_mb * 1024)
      pass = false;
   printf("%s\n", pass ? "PASS" : "FAIL");
   return pass ? 0 : 1;
}
