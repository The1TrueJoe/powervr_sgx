/* sgx_xfbcap: glcts KHR-GL30 transform_feedback.capture_vertex_* step by
 * step, saying which check fails (the test logs nothing).  A GLSL 1.30
 * vertex program writes n - 4 components of vec4 outputs (component i holds
 * i) and gl_Position, from gl_VertexID (or, with -a, from an attribute);
 * each of seven primitive types is drawn from client-memory indices into a
 * 2x2 R32F target while capturing, interleaved (or separate with -s), with
 * the buffers bound by BindBufferBase, BindBufferRange and
 * BindBufferOffsetEXT.  For each: the four pixels (0.5 expected), the
 * primitives written, and the first captured component that is wrong.
 *
 * -o turns GL_POLYGON_OFFSET_FILL on with 10^6 units (about 0.1 of clip z
 * here): the captured position must still be the program's, z exactly 0.
 *
 *   sgx_xfbcap [-n components] [-s] [-a] [-o]
 *
 * Surfaceless EGL, desktop GL (compatibility) on a pbuffer.
 */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <dlfcn.h>
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define GL_ARRAY_BUFFER_                          0x8892
#define GL_STATIC_DRAW_                           0x88E4
#define GL_DYNAMIC_READ_                          0x88E9
#define GL_READ_ONLY_                             0x88B8
#define GL_FRAGMENT_SHADER_                       0x8B30
#define GL_VERTEX_SHADER_                         0x8B31
#define GL_COMPILE_STATUS_                        0x8B81
#define GL_LINK_STATUS_                           0x8B82
#define GL_TRANSFORM_FEEDBACK_BUFFER_             0x8C8E
#define GL_INTERLEAVED_ATTRIBS_                   0x8C8C
#define GL_SEPARATE_ATTRIBS_                      0x8C8D
#define GL_MAX_TF_INTERLEAVED_COMPONENTS_         0x8C8A
#define GL_MAX_TF_SEPARATE_ATTRIBS_               0x8C8B
#define GL_MAX_VARYING_COMPONENTS_                0x8B4B
#define GL_TF_PRIMITIVES_WRITTEN_                 0x8C88
#define GL_QUERY_RESULT_                          0x8866
#define GL_FRAMEBUFFER_                           0x8D40
#define GL_RENDERBUFFER_                          0x8D41
#define GL_COLOR_ATTACHMENT0_                     0x8CE0
#define GL_FRAMEBUFFER_COMPLETE_                  0x8CD5
#define GL_R32F_                                  0x822E

typedef char GLchar_;
typedef ptrdiff_t GLsizeiptr_;
typedef ptrdiff_t GLintptr_;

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
   X(void, glGetIntegerv, (GLenum, GLint *))                                                       \
   X(void, glViewport, (GLint, GLint, GLsizei, GLsizei))                                           \
   X(void, glClearColor, (GLfloat, GLfloat, GLfloat, GLfloat))                                     \
   X(void, glClear, (GLbitfield))                                                                  \
   X(void, glFinish, (void))                                                                       \
   X(void, glReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *))                 \
   X(void, glDrawElements, (GLenum, GLsizei, GLenum, const void *))                                \
   X(void, glGenBuffers, (GLsizei, GLuint *))                                                      \
   X(void, glBindBuffer, (GLenum, GLuint))                                                         \
   X(void, glBufferData, (GLenum, GLsizeiptr_, const void *, GLenum))                              \
   X(void *, glMapBuffer, (GLenum, GLenum))                                                        \
   X(GLboolean, glUnmapBuffer, (GLenum))                                                           \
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
   X(void, glEnable, (GLenum))                                                                     \
   X(void, glPolygonOffset, (GLfloat, GLfloat))                                                    \
   X(void, glEnableVertexAttribArray, (GLuint))                                                    \
   X(void, glVertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *))       \
   X(void, glGenVertexArrays, (GLsizei, GLuint *))                                                 \
   X(void, glBindVertexArray, (GLuint))                                                            \
   X(void, glGenFramebuffers, (GLsizei, GLuint *))                                                 \
   X(void, glBindFramebuffer, (GLenum, GLuint))                                                    \
   X(void, glGenRenderbuffers, (GLsizei, GLuint *))                                                \
   X(void, glBindRenderbuffer, (GLenum, GLuint))                                                   \
   X(void, glRenderbufferStorage, (GLenum, GLenum, GLsizei, GLsizei))                              \
   X(void, glFramebufferRenderbuffer, (GLenum, GLenum, GLenum, GLuint))                            \
   X(GLenum, glCheckFramebufferStatus, (GLenum))                                                   \
   X(void, glTransformFeedbackVaryings, (GLuint, GLsizei, const GLchar_ *const *, GLenum))         \
   X(void, glBeginTransformFeedback, (GLenum))                                                     \
   X(void, glEndTransformFeedback, (void))                                                         \
   X(void, glBindBufferBase, (GLenum, GLuint, GLuint))                                             \
   X(void, glBindBufferRange, (GLenum, GLuint, GLuint, GLintptr_, GLsizeiptr_))                    \
   X(void, glBindBufferOffsetEXT, (GLenum, GLuint, GLuint, GLintptr_))                             \
   X(void, glGenQueries, (GLsizei, GLuint *))                                                      \
   X(void, glBeginQuery, (GLenum, GLuint))                                                         \
   X(void, glEndQuery, (GLenum))                                                                   \
   X(void, glGetQueryObjectuiv, (GLuint, GLenum, GLuint *))

#define DECL(r, n, a) static r(*p_##n) a;
EGLF(DECL)
GLF(DECL)

static GLuint shader(GLenum kind, const char *src)
{
   GLuint s = p_glCreateShader(kind);
   GLint ok = 0;
   char log[2048] = "";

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

#define EPS 0.0625f

int main(int argc, char **argv)
{
   int n = 0, separate = 0, attr = 0, offset = 0, c;

   while ((c = getopt(argc, argv, "n:sao")) != -1) {
      switch (c) {
      case 'n': n = atoi(optarg); break;
      case 's': separate = 1; break;
      case 'a': attr = 1; break;
      case 'o': offset = 1; break;
      default: return 2;
      }
   }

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
   EGLint at[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                  EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE};
   EGLConfig cfg;
   EGLint nc = 0;
   p_eglChooseConfig(d, at, &cfg, 1, &nc);
   if (!nc)
      return printf("no config\n"), 1;
   EGLint pa[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
   EGLSurface s = p_eglCreatePbufferSurface(d, cfg, pa);
   EGLContext ctx = p_eglCreateContext(d, cfg, EGL_NO_CONTEXT, NULL);
   if (!ctx || !p_eglMakeCurrent(d, s, s, ctx))
      return printf("no context\n"), 1;
   if (!p_glTransformFeedbackVaryings || !p_glBeginTransformFeedback)
      return printf("no transform feedback\n"), 1;
   printf("%s / %s\n", p_glGetString(GL_RENDERER), p_glGetString(GL_VERSION));

   /* the test's component count */
   GLint maxi = 0, maxs = 0, maxv = 0;
   p_glGetIntegerv(GL_MAX_TF_INTERLEAVED_COMPONENTS_, &maxi);
   p_glGetIntegerv(GL_MAX_TF_SEPARATE_ATTRIBS_, &maxs);
   p_glGetIntegerv(GL_MAX_VARYING_COMPONENTS_, &maxv);
   int want = separate ? maxs * 4 : maxi;
   if (want > maxv)
      want = maxv;
   printf("MAX_TRANSFORM_FEEDBACK_INTERLEAVED_COMPONENTS %d, _SEPARATE_ATTRIBS %d, "
          "MAX_VARYING_COMPONENTS %d: the test's %d components\n",
          maxi, maxs, maxv, want);
   if (!n)
      n = want;
   int nv = n / 4; /* vec4 outputs with gl_Position */
   if (nv < 1 || nv > 64)
      return printf("bad -n\n"), 2;

   /* the vertex program */
   size_t vl = 4096 + (size_t)nv * 96;
   char *vs = malloc(vl), *p = vs;
   p += sprintf(p, "#version 130\n%s", attr ? "in vec4 pos;\n" : "");
   for (int i = 0; i + 1 < nv; i++)
      p += sprintf(p, "out vec4 result_%d;\n", i);
   p += sprintf(p, "void main()\n{\n");
   for (int i = 0; i + 1 < nv; i++)
      p += sprintf(p, "   result_%d = vec4(%d.0, %d.0, %d.0, %d.0);\n", i, 4 * i, 4 * i + 1,
                   4 * i + 2, 4 * i + 3);
   if (attr) {
      p += sprintf(p, "   gl_Position = pos;\n}\n");
   } else {
      p += sprintf(p,
                   "   vec4 position = vec4(0.0);\n"
                   "   switch (gl_VertexID) {\n"
                   "   case 0: position = vec4(-1.0 + %g, 1.0 - %g, 0.0, 1.0); break;\n"
                   "   case 1: position = vec4(1.0 - %g, 1.0 - %g, 0.0, 1.0); break;\n"
                   "   case 2: position = vec4(-1.0 + %g, -1.0 + %g, 0.0, 1.0); break;\n"
                   "   case 3: position = vec4(1.0 - %g, -1.0 + %g, 0.0, 1.0); break;\n"
                   "   }\n"
                   "   gl_Position = position;\n}\n",
                   EPS, EPS, EPS, EPS, EPS, EPS, EPS, EPS);
   }
   const char *fs = "#version 130\nout vec4 color;\nvoid main()\n{\n   color = vec4(0.5);\n}\n";
   GLuint prog = p_glCreateProgram();
   p_glAttachShader(prog, shader(GL_VERTEX_SHADER_, vs));
   p_glAttachShader(prog, shader(GL_FRAGMENT_SHADER_, fs));
   if (attr)
      p_glBindAttribLocation(prog, 0, "pos");
   char **names = calloc(nv, sizeof(char *));
   for (int i = 0; i + 1 < nv; i++) {
      names[i] = malloc(16);
      snprintf(names[i], 16, "result_%d", i);
   }
   names[nv - 1] = "gl_Position";
   p_glTransformFeedbackVaryings(prog, nv, (const GLchar_ *const *)names,
                                 separate ? GL_SEPARATE_ATTRIBS_ : GL_INTERLEAVED_ATTRIBS_);
   p_glLinkProgram(prog);
   GLint ok = 0;
   p_glGetProgramiv(prog, GL_LINK_STATUS_, &ok);
   if (!ok) {
      char log[2048] = "";
      p_glGetProgramInfoLog(prog, sizeof(log), NULL, log);
      return printf("link failed: %s\n", log), 1;
   }
   p_glUseProgram(prog);
   printf("%d vec4 outputs (%d components) %s, positions from %s\n", nv, nv * 4,
          separate ? "separate" : "interleaved", attr ? "an attribute" : "gl_VertexID");

   /* the 2x2 R32F target */
   GLuint fb, rb;
   p_glClearColor(0, 0, 0, 1);
   p_glGenFramebuffers(1, &fb);
   p_glGenRenderbuffers(1, &rb);
   p_glBindFramebuffer(GL_FRAMEBUFFER_, fb);
   p_glBindRenderbuffer(GL_RENDERBUFFER_, rb);
   p_glRenderbufferStorage(GL_RENDERBUFFER_, GL_R32F_, 2, 2);
   p_glFramebufferRenderbuffer(GL_FRAMEBUFFER_, GL_COLOR_ATTACHMENT0_, GL_RENDERBUFFER_, rb);
   if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER_) != GL_FRAMEBUFFER_COMPLETE_)
      return printf("R32F target incomplete\n"), 1;
   p_glViewport(0, 0, 2, 2);
   if (offset) {
      p_glEnable(0x8037 /* GL_POLYGON_OFFSET_FILL */);
      p_glPolygonOffset(0.0f, 1000000.0f);
      printf("polygon offset fill on, 10^6 units\n");
   }

   GLuint vao;
   p_glGenVertexArrays(1, &vao);
   p_glBindVertexArray(vao);
   static const float corners[4][4] = {{-1 + EPS, 1 - EPS, 0, 1},
                                       {1 - EPS, 1 - EPS, 0, 1},
                                       {-1 + EPS, -1 + EPS, 0, 1},
                                       {1 - EPS, -1 + EPS, 0, 1}};
   if (attr) {
      GLuint vb;
      p_glGenBuffers(1, &vb);
      p_glBindBuffer(GL_ARRAY_BUFFER_, vb);
      p_glBufferData(GL_ARRAY_BUFFER_, sizeof(corners), corners, GL_STATIC_DRAW_);
      p_glEnableVertexAttribArray(0);
      p_glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, (void *)0);
   }

   /* the capture buffers: 8 vertices at most */
   int nbuf = separate ? nv : 1;
   GLuint *buf = calloc(nbuf, sizeof(GLuint));
   GLsizeiptr_ bytes = (GLsizeiptr_)(separate ? 4 : nv * 4) * 8 * sizeof(float);
   p_glGenBuffers(nbuf, buf);
   for (int b = 0; b < nbuf; b++) {
      p_glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER_, buf[b]);
      p_glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER_, bytes, NULL, GL_DYNAMIC_READ_);
   }
   GLuint q;
   p_glGenQueries(1, &q);

   static const GLuint idx[7][6] = {{0, 1, 2, 3}, {0, 1, 2, 3}, {0, 1, 3, 2}, {0, 1, 3, 2},
                                    {2, 0, 1, 2, 1, 3}, {0, 1, 2, 3}, {2, 0, 1, 3}};
   static const GLenum prim[7] = {GL_POINTS, GL_LINES, GL_LINE_LOOP, GL_LINE_STRIP,
                                  GL_TRIANGLES, GL_TRIANGLE_STRIP, GL_TRIANGLE_FAN};
   static const char *pname[7] = {"points", "lines", "line_loop", "line_strip",
                                  "triangles", "triangle_strip", "triangle_fan"};
   static const GLenum xprim[7] = {GL_POINTS, GL_LINES, GL_LINES, GL_LINES,
                                   GL_TRIANGLES, GL_TRIANGLES, GL_TRIANGLES};
   static const int count[7] = {4, 4, 4, 4, 6, 4, 4};
   static const int verts[7] = {4, 4, 8, 6, 6, 6, 6}, prims[7] = {4, 2, 4, 3, 2, 2, 2};
   static const char *bname[3] = {"BindBufferBase", "BindBufferRange", "BindBufferOffsetEXT"};
   int fails = 0;

   for (int bc = 0; bc < 3; bc++) {
      if (bc == 2 && !p_glBindBufferOffsetEXT) {
         printf("%s: not there\n", bname[bc]);
         continue;
      }
      for (int b = 0; b < nbuf; b++) {
         if (bc == 0)
            p_glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER_, b, buf[b]);
         else if (bc == 1)
            p_glBindBufferRange(GL_TRANSFORM_FEEDBACK_BUFFER_, b, buf[b], 0, bytes);
         else
            p_glBindBufferOffsetEXT(GL_TRANSFORM_FEEDBACK_BUFFER_, b, buf[b], 0);
      }
      for (int pc = 0; pc < 7; pc++) {
         /* (stale values from the last case are told apart from new ones) */
         for (int b = 0; b < nbuf; b++) {
            p_glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER_, buf[b]);
            float *z = p_glMapBuffer(GL_TRANSFORM_FEEDBACK_BUFFER_, 0x88B9 /* WRITE_ONLY */);
            if (z)
               for (size_t i = 0; i < (size_t)bytes / 4; i++)
                  z[i] = -999.0f;
            p_glUnmapBuffer(GL_TRANSFORM_FEEDBACK_BUFFER_);
         }
         p_glClear(GL_COLOR_BUFFER_BIT);
         p_glBeginQuery(GL_TF_PRIMITIVES_WRITTEN_, q);
         p_glBeginTransformFeedback(xprim[pc]);
         p_glDrawElements(prim[pc], count[pc], GL_UNSIGNED_INT, idx[pc]);
         p_glEndTransformFeedback();
         p_glEndQuery(GL_TF_PRIMITIVES_WRITTEN_);
         GLenum err = p_glGetError();
         GLuint written = 0;
         p_glGetQueryObjectuiv(q, GL_QUERY_RESULT_, &written);
         float px[4] = {0};
         p_glReadPixels(0, 0, 2, 2, GL_RED, GL_FLOAT, px);
         int pix_ok = 1;
         for (int i = 0; i < 4; i++)
            pix_ok &= fabsf(px[i] - 0.5f) <= 0.0625f;

         /* the capture: vertex j's component i is i, the last four the
          * position (|x|, |y| 1 - EPS, z 0, w 1) */
         char bad[160] = "";
         for (int j = 0; j < verts[pc] && !bad[0]; j++) {
            for (int i = 0; i < nv * 4 && !bad[0]; i++) {
               int o = i / 4, comp = i % 4;
               int b = separate ? o : 0;
               p_glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER_, buf[b]);
               float *r = p_glMapBuffer(GL_TRANSFORM_FEEDBACK_BUFFER_, GL_READ_ONLY_);
               if (!r) {
                  snprintf(bad, sizeof(bad), "map failed");
                  break;
               }
               float v = separate ? r[j * 4 + comp] : r[j * nv * 4 + i];
               p_glUnmapBuffer(GL_TRANSFORM_FEEDBACK_BUFFER_);
               float want;
               if (o + 1 < nv) {
                  want = (float)i;
                  if (fabsf(v - want) > 0.125f)
                     snprintf(bad, sizeof(bad), "vertex %d component %d: %g, not %g", j, i, v, want);
               } else {
                  float w = comp < 2 ? 1 - EPS : comp == 2 ? 0 : 1;
                  if (fabsf((comp < 2 ? fabsf(v) : v) - w) > (comp == 2 && offset ? 0.0f : 0.125f))
                     snprintf(bad, sizeof(bad), "vertex %d position.%c: %g", j, "xyzw"[comp], v);
               }
            }
         }
         int ok2 = pix_ok && !bad[0] && written == (GLuint)prims[pc] && !err;
         fails += !ok2;
         printf("%-19s %-14s %s: pixels %.3f %.3f %.3f %.3f%s, written %u (of %d), %s%s, err 0x%x\n",
                bname[bc], pname[pc], ok2 ? "ok  " : "FAIL", px[0], px[1], px[2], px[3],
                pix_ok ? "" : " (bad)", written, prims[pc], bad[0] ? "capture: " : "capture ok",
                bad, err);
      }
   }
   printf("%d of %d cases fail\n", fails, 21);
   return fails != 0;
}
