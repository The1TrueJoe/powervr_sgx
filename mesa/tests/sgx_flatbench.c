/* sgx_flatbench: what a flat varying costs a draw: an indexed grid mesh
 * (side x side vertices, in buffer objects) drawn several times a frame
 * with one of three GLSL 1.30 programs:
 *
 *   smooth  the varying interpolated (the baseline)
 *   own     flat, from an input of its own (sgx_draw.c flat_draw)
 *   mixed   flat, from the position's input (SGX_DEBUG=flatmixed: the
 *           vertex program twice and flat_draw; else interpolated)
 *
 * -p stores the vertices in a scrambled order (the indices follow), so a
 * triangle's corners are far apart in the buffer: flat_draw's zero-copy
 * pieces can't hold them and it gathers.
 *
 * Prints milliseconds and CPU milliseconds a draw, and a hash of the last
 * frame (the same for any path that draws the same thing).
 *
 *   sgx_flatbench [-s smooth|own|mixed] [-g grid side] [-l draws a frame]
 *                 [-n frames] [-w width -h height] [-p]
 *
 * Surfaceless EGL, desktop GL (compatibility) on a pbuffer.
 * zig cc -target x86_64-linux-gnu.2.36 -O2 -I<mesa include> -o sgx_flatbench sgx_flatbench.c -ldl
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

int main(int argc, char **argv)
{
   const char *mode = "mixed";
   int side = 100, passes = 4, frames = 100, w = 512, h = 512, c, scramble = 0;

   while ((c = getopt(argc, argv, "s:g:l:n:w:h:p")) != -1) {
      switch (c) {
      case 's': mode = optarg; break;
      case 'g': side = atoi(optarg); break;
      case 'l': passes = atoi(optarg); break;
      case 'n': frames = atoi(optarg); break;
      case 'w': w = atoi(optarg); break;
      case 'h': h = atoi(optarg); break;
      case 'p': scramble = 1; break;
      default: return 2;
      }
   }
   /* the varying's qualifier and the vertex shader's value of it */
   const char *qual, *value;
   if (!strcmp(mode, "smooth"))
      qual = "smooth", value = "pos.x * 0.5 + 0.5";
   else if (!strcmp(mode, "own"))
      qual = "flat", value = "id";
   else if (!strcmp(mode, "mixed"))
      qual = "flat", value = "pos.x * 0.5 + 0.5";
   else
      return 2;
   if (side < 2 || side > 1024 || passes < 1 || frames < 1)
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

   char vs[512], fs[256];
   snprintf(vs, sizeof(vs),
            "#version 130\n"
            "in vec2 pos;\n"
            "in float id;\n"
            "%s out float v;\n"
            "void main()\n"
            "{\n"
            "   gl_Position = vec4(pos, 0.0, 1.0);\n"
            "   v = %s;\n"
            "}\n",
            qual, value);
   snprintf(fs, sizeof(fs),
            "#version 130\n"
            "%s in float v;\n"
            "void main()\n"
            "{\n"
            "   gl_FragColor = vec4(v, 1.0 - v, 0.5, 1.0) * 0.25;\n"
            "}\n",
            qual);
   GLuint prog = p_glCreateProgram();
   GLint ok = 0;
   p_glAttachShader(prog, shader(GL_VERTEX_SHADER_, vs));
   p_glAttachShader(prog, shader(GL_FRAGMENT_SHADER_, fs));
   p_glBindAttribLocation(prog, 0, "pos");
   p_glBindAttribLocation(prog, 1, "id");
   p_glLinkProgram(prog);
   p_glGetProgramiv(prog, GL_LINK_STATUS_, &ok);
   if (!ok) {
      char log[1024] = "";
      p_glGetProgramInfoLog(prog, sizeof(log), NULL, log);
      return printf("link: %s\n", log), 1;
   }
   p_glUseProgram(prog);

   /* the grid over the target: x, y, id a vertex; two triangles a cell */
   size_t nv = (size_t)side * side, ni = (size_t)(side - 1) * (side - 1) * 6;
   float *vtx = malloc(nv * 3 * sizeof(float));
   unsigned *idx = malloc(ni * sizeof(unsigned));
   unsigned *at = malloc(nv * sizeof(unsigned)); /* where vertex v is stored */
   if (!vtx || !idx || !at)
      return 1;
   for (size_t v = 0; v < nv; v++)
      at[v] = (unsigned)v;
   /* (a fixed Fisher-Yates shuffle: the same order every run) */
   for (size_t v = nv - 1, r = 12345; scramble && v > 0; v--) {
      r = r * 1103515245 + 12345;
      size_t j = (r >> 8) % (v + 1);
      unsigned t = at[v];
      at[v] = at[j];
      at[j] = t;
   }
   for (int y = 0; y < side; y++) {
      for (int x = 0; x < side; x++) {
         float *p = vtx + (size_t)at[(size_t)y * side + x] * 3;
         p[0] = -1 + 2.0f * x / (side - 1);
         p[1] = -1 + 2.0f * y / (side - 1);
         p[2] = (float)((x * 7 + y * 13) % 64) / 64;
      }
   }
   size_t k = 0;
   for (int y = 0; y + 1 < side; y++) {
      for (int x = 0; x + 1 < side; x++) {
         unsigned a = y * side + x, b = a + 1, c2 = a + side, d2 = c2 + 1;
         idx[k++] = at[a], idx[k++] = at[b], idx[k++] = at[d2];
         idx[k++] = at[a], idx[k++] = at[d2], idx[k++] = at[c2];
      }
   }
   free(at);
   GLuint bo[2];
   p_glGenBuffers(2, bo);
   p_glBindBuffer(GL_ARRAY_BUFFER_, bo[0]);
   p_glBufferData(GL_ARRAY_BUFFER_, nv * 3 * sizeof(float), vtx, GL_STATIC_DRAW_);
   p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER_, bo[1]);
   p_glBufferData(GL_ELEMENT_ARRAY_BUFFER_, ni * sizeof(unsigned), idx, GL_STATIC_DRAW_);
   free(vtx);
   free(idx);
   p_glEnableVertexAttribArray(0);
   p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 12, (void *)0);
   p_glEnableVertexAttribArray(1);
   p_glVertexAttribPointer(1, 1, GL_FLOAT, GL_FALSE, 12, (void *)8);
   printf("%s: %d x %d grid%s, %zu vertices, %zu triangles, indexed; %dx%d, %d draws a frame\n",
          mode, side, side, scramble ? " (scrambled)" : "", nv, ni / 3, w, h, passes);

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
      for (int l = 0; l < passes; l++)
         p_glDrawElements(GL_TRIANGLES, (GLsizei)ni, GL_UNSIGNED_INT, (void *)0);
      p_glFinish();
   }
   double tt = clk(CLOCK_MONOTONIC) - t0, ct = clk(CLOCK_PROCESS_CPUTIME_ID) - c0;
   unsigned char px[4] = {0};
   p_glReadPixels(w / 3, h / 3, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   /* the whole frame's FNV-1a */
   unsigned char *img = malloc((size_t)w * h * 4);
   uint32_t hash = 2166136261u;
   if (img) {
      p_glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, img);
      for (size_t i = 0; i < (size_t)w * h * 4; i++)
         hash = (hash ^ img[i]) * 16777619u;
      free(img);
   }
   printf("%.3f ms a draw, %.3f CPU ms a draw, %.2f ms a frame, pixel (%d, %d) %u %u %u %u, "
          "frame hash %08x, err 0x%x\n",
          1000 * tt / frames / passes, 1000 * ct / frames / passes, 1000 * tt / frames, w / 3,
          h / 3, px[0], px[1], px[2], px[3], hash, p_glGetError());
   return 0;
}
