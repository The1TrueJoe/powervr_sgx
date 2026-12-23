/* sgx_linebench: what a frame of lines costs: n 1-pixel lines a frame in
 * buffer objects, drawn as one of
 *
 *   lines   GL_LINES, 2n vertices
 *   strip   GL_LINE_STRIP, a walk of n + 1 vertices (each shared by two
 *           lines)
 *   loop    GL_LINE_LOOP, the same walk closed
 *
 * through a GLSL 1.30 program with a uniform transform, a few times a
 * frame.  A tenth of the lines start within half a pixel of the left or
 * bottom edge, where the SGX545 drops a line unless the vertex program
 * moves it (sgx_draw.c line_clamp: SGX_DEBUG=nolineclamp, lineends).
 * -i draws through 32-bit indices.
 *
 * Prints milliseconds and CPU milliseconds a frame, and a hash of the last
 * frame (the same for any path that draws the same pixels).
 *
 *   sgx_linebench [-s lines|strip|loop] [-c lines a frame] [-l draws a
 *                 frame] [-n frames] [-w width -h height] [-i]
 *
 * Surfaceless EGL, desktop GL (compatibility) on a pbuffer.
 */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <dlfcn.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define GL_ARRAY_BUFFER_         0x8892
#define GL_ELEMENT_ARRAY_BUFFER_ 0x8893
#define GL_STATIC_DRAW_          0x88E4
#define GL_FRAGMENT_SHADER_      0x8B30
#define GL_VERTEX_SHADER_        0x8B31
#define GL_COMPILE_STATUS_       0x8B81
#define GL_LINK_STATUS_          0x8B82

typedef char GLchar_;
typedef ptrdiff_t GLsizeiptr_;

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
   X(const GLubyte *, glGetString, (GLenum))                                                        \
   X(GLenum, glGetError, (void))                                                                   \
   X(void, glViewport, (GLint, GLint, GLsizei, GLsizei))                                           \
   X(void, glClearColor, (GLfloat, GLfloat, GLfloat, GLfloat))                                     \
   X(void, glClear, (GLbitfield))                                                                  \
   X(void, glEnable, (GLenum))                                                                     \
   X(void, glBlendFunc, (GLenum, GLenum))                                                          \
   X(void, glFinish, (void))                                                                       \
   X(void, glReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *))                 \
   X(void, glDrawElements, (GLenum, GLsizei, GLenum, const void *))                                \
   X(void, glDrawArrays, (GLenum, GLint, GLsizei))                                                 \
   X(void, glGenBuffers, (GLsizei, GLuint *))                                                      \
   X(void, glBindBuffer, (GLenum, GLuint))                                                         \
   X(void, glBufferData, (GLenum, GLsizeiptr_, const void *, GLenum))                              \
   X(GLuint, glCreateShader, (GLenum))                                                             \
   X(void, glShaderSource, (GLuint, GLsizei, const GLchar_ *const *, const GLint *))               \
   X(void, glCompileShader, (GLuint))                                                              \
   X(void, glGetShaderiv, (GLuint, GLenum, GLint *))                                               \
   X(void, glGetShaderInfoLog, (GLuint, GLsizei, GLsizei *, GLchar_ *))                            \
   X(GLuint, glCreateProgram, (void))                                                              \
   X(void, glAttachShader, (GLuint, GLuint))                                                       \
   X(void, glBindAttribLocation, (GLuint, GLuint, const GLchar_ *))                                \
   X(void, glLinkProgram, (GLuint))                                                                \
   X(void, glGetProgramiv, (GLuint, GLenum, GLint *))                                              \
   X(void, glGetProgramInfoLog, (GLuint, GLsizei, GLsizei *, GLchar_ *))                           \
   X(void, glUseProgram, (GLuint))                                                                 \
   X(GLint, glGetUniformLocation, (GLuint, const GLchar_ *))                                       \
   X(void, glUniform4f, (GLint, GLfloat, GLfloat, GLfloat, GLfloat))                               \
   X(void, glEnableVertexAttribArray, (GLuint))                                                    \
   X(void, glVertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *))

#define DECL(r, n, a) static r(*p_##n) a;
EGLF(DECL)
GLF(DECL)

static double clk(clockid_t id)
{
   struct timespec t;
   clock_gettime(id, &t);
   return t.tv_sec + t.tv_nsec * 1e-9;
}

static GLuint shader(GLenum kind, const char *src)
{
   GLuint s = p_glCreateShader(kind);
   GLint ok = 0;
   char log[1024] = "";

   p_glShaderSource(s, 1, &src, NULL);
   p_glCompileShader(s);
   p_glGetShaderiv(s, GL_COMPILE_STATUS_, &ok);
   if (!ok) {
      p_glGetShaderInfoLog(s, sizeof(log), NULL, log);
      printf("compile: %s\n", log);
      exit(1);
   }
   return s;
}

static uint32_t rng = 12345;

static float rnd(float a, float b)
{
   rng = rng * 1103515245u + 12345u;
   return a + (b - a) * ((rng >> 8) & 0xffff) / 65536.0f;
}

int main(int argc, char **argv)
{
   const char *mode = "lines";
   int count = 4000, passes = 2, frames = 100, w = 512, h = 512, c, indexed = 0;

   while ((c = getopt(argc, argv, "s:c:l:n:w:h:i")) != -1) {
      switch (c) {
      case 's': mode = optarg; break;
      case 'c': count = atoi(optarg); break;
      case 'l': passes = atoi(optarg); break;
      case 'n': frames = atoi(optarg); break;
      case 'w': w = atoi(optarg); break;
      case 'h': h = atoi(optarg); break;
      case 'i': indexed = 1; break;
      default: return 2;
      }
   }
   GLenum prim;
   if (!strcmp(mode, "lines"))
      prim = GL_LINES;
   else if (!strcmp(mode, "strip"))
      prim = GL_LINE_STRIP;
   else if (!strcmp(mode, "loop"))
      prim = GL_LINE_LOOP;
   else
      return 2;
   if (count < 1 || count > 1 << 20 || passes < 1 || frames < 1 || w < 2 || h < 2)
      return 2;

   void *e = dlopen("libEGL.so.1", RTLD_NOW | RTLD_GLOBAL);
   void *g = dlopen("libOpenGL.so.0", RTLD_NOW | RTLD_GLOBAL);
   if (!g)
      g = dlopen("libGL.so.1", RTLD_NOW | RTLD_GLOBAL);
   if (!e || !g)
      return printf("no libEGL/libOpenGL\n"), 1;
#define LE(r, n, a) p_##n = dlsym(e, #n);
   EGLF(LE)
#define LG(r, n, a)                                                                                \
   p_##n = dlsym(g, #n);                                                                           \
   if (!p_##n)                                                                                     \
      p_##n = p_eglGetProcAddress(#n);
   GLF(LG)

   EGLDisplay d = p_eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
   if (!p_eglInitialize(d, NULL, NULL))
      return printf("no EGL\n"), 1;
   p_eglBindAPI(EGL_OPENGL_API);
   EGLint attr[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                    EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE};
   EGLConfig cfg;
   EGLint n = 0;
   p_eglChooseConfig(d, attr, &cfg, 1, &n);
   if (!n)
      return printf("no config\n"), 1;
   EGLint pa[] = {EGL_WIDTH, w, EGL_HEIGHT, h, EGL_NONE};
   EGLSurface s = p_eglCreatePbufferSurface(d, cfg, pa);
   EGLContext ctx = p_eglCreateContext(d, cfg, EGL_NO_CONTEXT, NULL);
   if (!ctx || !p_eglMakeCurrent(d, s, s, ctx))
      return printf("no context\n"), 1;
   if (!p_glCreateShader || !p_glGenBuffers)
      return printf("no GL 2.0\n"), 1;
   printf("%s / %s\n", p_glGetString(GL_RENDERER), p_glGetString(GL_VERSION));

   static const char *vs = "#version 130\n"
                           "uniform vec4 xf;\n"
                           "in vec2 pos;\n"
                           "out vec3 col;\n"
                           "void main()\n"
                           "{\n"
                           "   gl_Position = vec4(pos * xf.xy + xf.zw, 0.0, 1.0);\n"
                           "   col = vec3(pos * 0.5 + 0.5, 0.5);\n"
                           "}\n";
   static const char *fs = "#version 130\n"
                           "in vec3 col;\n"
                           "void main()\n"
                           "{\n"
                           "   gl_FragColor = vec4(col, 1.0) * 0.25;\n"
                           "}\n";
   GLuint prog = p_glCreateProgram();
   GLint ok = 0;
   p_glAttachShader(prog, shader(GL_VERTEX_SHADER_, vs));
   p_glAttachShader(prog, shader(GL_FRAGMENT_SHADER_, fs));
   p_glBindAttribLocation(prog, 0, "pos");
   p_glLinkProgram(prog);
   p_glGetProgramiv(prog, GL_LINK_STATUS_, &ok);
   if (!ok) {
      char log[1024] = "";
      p_glGetProgramInfoLog(prog, sizeof(log), NULL, log);
      return printf("link: %s\n", log), 1;
   }
   p_glUseProgram(prog);
   p_glUniform4f(p_glGetUniformLocation(prog, "xf"), 1.0f, 1.0f, 0.0f, 0.0f);

   /* the vertices in NDC: a line's ends, or the walk's steps of up to a
    * tenth of the target; a tenth from within half a pixel of an edge */
   size_t nv = prim == GL_LINES ? (size_t)count * 2 : (size_t)count + 1;
   float *vtx = malloc(nv * 2 * sizeof(float));
   unsigned *idx = malloc(nv * sizeof(unsigned));
   if (!vtx || !idx)
      return 1;
   float hx = 1.0f / w, hy = 1.0f / h; /* half a pixel in NDC */
   for (size_t v = 0; v < nv; v++) {
      float *p = vtx + v * 2;
      if (prim == GL_LINES || v == 0) {
         p[0] = rnd(-1, 1);
         p[1] = rnd(-1, 1);
      } else {
         p[0] = p[-2] + rnd(-0.2f, 0.2f);
         p[1] = p[-1] + rnd(-0.2f, 0.2f);
         p[0] = p[0] < -1 ? -2 - p[0] : p[0] > 1 ? 2 - p[0] : p[0];
         p[1] = p[1] < -1 ? -2 - p[1] : p[1] > 1 ? 2 - p[1] : p[1];
      }
      if (v % 20 == 0)
         p[0] = -1 + rnd(0, hx);
      if (v % 20 == 10)
         p[1] = -1 + rnd(0, hy);
      idx[v] = (unsigned)v;
   }
   GLuint bo[2];
   p_glGenBuffers(2, bo);
   p_glBindBuffer(GL_ARRAY_BUFFER_, bo[0]);
   p_glBufferData(GL_ARRAY_BUFFER_, nv * 2 * sizeof(float), vtx, GL_STATIC_DRAW_);
   p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER_, bo[1]);
   p_glBufferData(GL_ELEMENT_ARRAY_BUFFER_, nv * sizeof(unsigned), idx, GL_STATIC_DRAW_);
   free(vtx);
   free(idx);
   p_glEnableVertexAttribArray(0);
   p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
   printf("%s: %d lines, %zu vertices%s; %dx%d, %d draws a frame\n", mode, count, nv,
          indexed ? ", indexed" : "", w, h, passes);

   p_glViewport(0, 0, w, h);
   p_glClearColor(0, 0, 0, 1);
   p_glEnable(GL_BLEND);
   p_glBlendFunc(GL_ONE, GL_ONE);
   double t0 = 0, c0 = 0;
   int warm = frames > 10 ? 5 : 1;
   for (int fr = 0; fr < frames + warm; fr++) {
      if (fr == warm) {
         t0 = clk(CLOCK_MONOTONIC);
         c0 = clk(CLOCK_PROCESS_CPUTIME_ID);
      }
      p_glClear(GL_COLOR_BUFFER_BIT);
      for (int l = 0; l < passes; l++) {
         if (indexed)
            p_glDrawElements(prim, (GLsizei)nv, GL_UNSIGNED_INT, (void *)0);
         else
            p_glDrawArrays(prim, 0, (GLsizei)nv);
      }
      p_glFinish();
   }
   double tt = clk(CLOCK_MONOTONIC) - t0, ct = clk(CLOCK_PROCESS_CPUTIME_ID) - c0;
   /* the whole frame's FNV-1a, and the pixels lit in its bottom row and
    * left column (the lines from the strips) */
   unsigned char *img = malloc((size_t)w * h * 4);
   uint32_t hash = 2166136261u;
   int row0 = 0, col0 = 0;
   if (img) {
      p_glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, img);
      for (size_t i = 0; i < (size_t)w * h * 4; i++)
         hash = (hash ^ img[i]) * 16777619u;
      for (int x = 0; x < w; x++)
         row0 += img[(size_t)x * 4] || img[(size_t)x * 4 + 1];
      for (int y = 0; y < h; y++)
         col0 += img[(size_t)y * w * 4] || img[(size_t)y * w * 4 + 1];
      free(img);
   }
   printf("%.3f ms a frame, %.3f CPU ms a frame, bottom row %d lit, left column %d lit, "
          "frame hash %08x, err 0x%x\n",
          1000 * tt / frames, 1000 * ct / frames, row0, col0, hash, p_glGetError());
   return 0;
}
