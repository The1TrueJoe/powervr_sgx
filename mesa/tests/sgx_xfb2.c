/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * ARB_transform_feedback2 in a desktop GL 3.1 context (surfaceless EGL):
 * a transform feedback object captures points interleaved with a float
 * (20-byte records), paused for a draw in between, then the capture is
 * drawn with glDrawTransformFeedback into an 8x8 framebuffer, one pixel
 * a captured point.  The buffer past the capture holds a point at pixel
 * (7, 7), so drawing more than the captured vertices lights it.
 *  1. the extension and ARB_transform_feedback_instanced are there
 *  2. capture 3, pause, a draw of 3 not captured, resume, capture 3:
 *     the buffer holds the six, TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN 6
 *  3. glDrawTransformFeedback: those six pixels and no others
 *  4. glDrawTransformFeedbackInstanced, 2 instances: twelve pixels
 *  5. a new capture into the same object starts again: 2 points, 2 pixels
 *  6. a capture with no draw: nothing drawn
 *
 * WebGL 2 on desktop GL below 4.0 needs the extension (Firefox
 * "transform_feedback2").
 *
 *   sgx_xfb2        exit 0: all as above
 *
 * gcc -o sgx_xfb2 sgx_xfb2.c -lEGL -lGL
 */
#define GL_GLEXT_PROTOTYPES
#include <stdio.h>
#include <string.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>

#define N     8
#define REC   5 /* floats a record: vec4 pos, float pad */
#define SLOTS 16

static int fails;

/* pixel (x, y)'s center in clip space */
#define PX(x, y) (2.0f * (x) + 1.0f) / N - 1.0f, (2.0f * (y) + 1.0f) / N - 1.0f

/* 0-2 captured, 3-5 drawn while paused, 6-8 captured after the resume */
static const float src[] = {
   PX(0, 0), PX(2, 0), PX(4, 0), PX(1, 5), PX(3, 5),
   PX(5, 5), PX(0, 2), PX(2, 2), PX(4, 2),
};
static const int want6[][2] = {{0, 0}, {2, 0}, {4, 0}, {0, 2}, {2, 2}, {4, 2}};

static int
has_ext(const char *e)
{
   GLint n = 0;

   glGetIntegerv(GL_NUM_EXTENSIONS, &n);
   for (int i = 0; i < n; i++)
      if (!strcmp((const char *)glGetStringi(GL_EXTENSIONS, i), e))
         return 1;
   return 0;
}

static GLuint
prog(const char *vs, const char *fs, int capture)
{
   static const char *vars[] = {"pos", "pad"};
   const char *s[2] = {vs, fs};
   GLuint pr = glCreateProgram();
   GLint ok = 0;

   for (int i = 0; i < 2; i++) {
      GLuint sh;

      if (!s[i])
         continue;
      sh = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
      glShaderSource(sh, 1, &s[i], NULL);
      glCompileShader(sh);
      glAttachShader(pr, sh);
      glDeleteShader(sh);
   }
   if (capture)
      glTransformFeedbackVaryings(pr, 2, vars, GL_INTERLEAVED_ATTRIBS);
   glBindAttribLocation(pr, 0, "p");
   glLinkProgram(pr);
   glGetProgramiv(pr, GL_LINK_STATUS, &ok);
   if (!ok) {
      char log[512] = "";

      glGetProgramInfoLog(pr, sizeof(log), NULL, log);
      printf("FAIL: link: %s\n", log);
      fails++;
   }
   return pr;
}

/* the lit pixels as a bit mask (bit y * N + x); their count */
static int
lit(unsigned long long *mask)
{
   unsigned char px[N * N * 4];
   int n = 0;

   glReadPixels(0, 0, N, N, GL_RGBA, GL_UNSIGNED_BYTE, px);
   *mask = 0;
   for (int i = 0; i < N * N; i++)
      if (px[i * 4] > 128) {
         *mask |= 1ull << i;
         n++;
      }
   return n;
}

static unsigned long long
mask_of(const int (*p)[2], int n, int dx)
{
   unsigned long long m = 0;

   for (int i = 0; i < n; i++)
      m |= 1ull << (p[i][1] * N + p[i][0] + dx);
   return m;
}

static void
check(const char *what, unsigned long long want)
{
   unsigned long long got;
   int n = lit(&got);

   printf("%s: %d pixels, mask %016llx", what, n, got);
   if (got != want) {
      printf(", FAIL: want %016llx", want);
      fails++;
   }
   printf("\n");
}

static void
draw_tf(GLuint dp, GLuint tf, int instances)
{
   glClear(GL_COLOR_BUFFER_BIT);
   glUseProgram(dp);
   if (instances > 1)
      glDrawTransformFeedbackInstanced(GL_POINTS, tf, instances);
   else
      glDrawTransformFeedback(GL_POINTS, tf);
}

int
main(void)
{
   static const EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
                               EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE};
   static const EGLint xa[] = {EGL_CONTEXT_MAJOR_VERSION, 3,
                               EGL_CONTEXT_MINOR_VERSION, 1, EGL_NONE};
   static const char *cap_vs =
      "#version 140\nin vec2 p;\nout vec4 pos;\nout float pad;\n"
      "void main() { pos = vec4(p, 0.0, 1.0); pad = 7.0; gl_Position = pos; }\n";
   static const char *draw_vs =
      "#version 140\nin vec4 p;\nuniform float dx;\n"
      "void main() { gl_Position = p + vec4(float(gl_InstanceID) * dx, 0.0, "
      "0.0, 0.0); }\n";
   static const char *draw_fs =
      "#version 140\nout vec4 c;\nvoid main() { c = vec4(1.0); }\n";
   float fill[SLOTS * REC], rec[SLOTS * REC];
   GLuint cp, dp, vao[2], vb, tb, tf, rb, fb, q;
   GLuint prims = 0;
   EGLDisplay dpy;
   EGLConfig cfg;
   EGLContext x;
   EGLint n;

   dpy = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA,
                               EGL_DEFAULT_DISPLAY, NULL);
   if (!eglInitialize(dpy, NULL, NULL) || !eglBindAPI(EGL_OPENGL_API) ||
       !eglChooseConfig(dpy, ca, &cfg, 1, &n) || n < 1 ||
       (x = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xa)) == EGL_NO_CONTEXT ||
       !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, x)) {
      printf("FAIL: no desktop GL 3.1 context (0x%x)\n", eglGetError());
      return 2;
   }
   printf("%s, %s\n", glGetString(GL_VERSION), glGetString(GL_RENDERER));

   /* 1 */
   if (!has_ext("GL_ARB_transform_feedback2") ||
       !has_ext("GL_ARB_transform_feedback_instanced")) {
      printf("FAIL: no GL_ARB_transform_feedback2 (%d) or _instanced (%d)\n",
             has_ext("GL_ARB_transform_feedback2"),
             has_ext("GL_ARB_transform_feedback_instanced"));
      return 1;
   }

   glGenRenderbuffers(1, &rb);
   glBindRenderbuffer(GL_RENDERBUFFER, rb);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, N, N);
   glGenFramebuffers(1, &fb);
   glBindFramebuffer(GL_FRAMEBUFFER, fb);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                             GL_RENDERBUFFER, rb);
   glViewport(0, 0, N, N);
   glClearColor(0, 0, 0, 1);

   cp = prog(cap_vs, NULL, 1);
   dp = prog(draw_vs, draw_fs, 0);
   if (fails)
      return 1;

   glGenVertexArrays(2, vao);
   glBindVertexArray(vao[0]);
   glGenBuffers(1, &vb);
   glBindBuffer(GL_ARRAY_BUFFER, vb);
   glBufferData(GL_ARRAY_BUFFER, sizeof(src), src, GL_STATIC_DRAW);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
   glEnableVertexAttribArray(0);

   /* every slot a point at pixel (7, 7) until captured over */
   for (int i = 0; i < SLOTS; i++) {
      float *r = &fill[i * REC];

      r[0] = (2.0f * 7 + 1) / N - 1;
      r[1] = r[0];
      r[2] = 0;
      r[3] = 1;
      r[4] = -1;
   }
   glGenBuffers(1, &tb);
   glBindBuffer(GL_ARRAY_BUFFER, tb);
   glBufferData(GL_ARRAY_BUFFER, sizeof(fill), fill, GL_STATIC_DRAW);
   glGenTransformFeedbacks(1, &tf);
   glBindTransformFeedback(GL_TRANSFORM_FEEDBACK, tf);
   glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, tb);

   /* 2 */
   glGenQueries(1, &q);
   glEnable(GL_RASTERIZER_DISCARD);
   glUseProgram(cp);
   glBeginQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN, q);
   glBeginTransformFeedback(GL_POINTS);
   glDrawArrays(GL_POINTS, 0, 3);
   glPauseTransformFeedback();
   glDrawArrays(GL_POINTS, 3, 3);
   glResumeTransformFeedback();
   glDrawArrays(GL_POINTS, 6, 3);
   glEndTransformFeedback();
   glEndQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN);
   glDisable(GL_RASTERIZER_DISCARD);
   glGetQueryObjectuiv(q, GL_QUERY_RESULT, &prims);
   glBindTransformFeedback(GL_TRANSFORM_FEEDBACK, 0);
   glBindBuffer(GL_ARRAY_BUFFER, tb);
   glGetBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(rec), rec);
   {
      int bad = 0;

      for (int i = 0; i < 6; i++) {
         const float *r = &rec[i * REC];
         float wx = (2.0f * want6[i][0] + 1) / N - 1;
         float wy = (2.0f * want6[i][1] + 1) / N - 1;

         if (r[0] != wx || r[1] != wy || r[2] != 0 || r[3] != 1 || r[4] != 7)
            bad++;
      }
      if (rec[6 * REC + 4] != -1)
         bad++;
      printf("capture with a pause: %u primitives, %d records wrong", prims,
             bad);
      if (prims != 6 || bad) {
         printf(", FAIL");
         fails++;
      }
      printf("\n");
   }

   /* the capture as the draw's vertices: vec4 records 20 bytes apart */
   glBindVertexArray(vao[1]);
   glBindBuffer(GL_ARRAY_BUFFER, tb);
   glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, REC * 4, 0);
   glEnableVertexAttribArray(0);
   glUseProgram(dp);
   glUniform1f(glGetUniformLocation(dp, "dx"), 2.0f / N);

   /* 3 */
   draw_tf(dp, tf, 1);
   check("glDrawTransformFeedback", mask_of(want6, 6, 0));
   /* 4 */
   draw_tf(dp, tf, 2);
   check("glDrawTransformFeedbackInstanced x2",
         mask_of(want6, 6, 0) | mask_of(want6, 6, 1));

   /* 5 */
   glBindVertexArray(vao[0]);
   glUseProgram(cp);
   glEnable(GL_RASTERIZER_DISCARD);
   glBindTransformFeedback(GL_TRANSFORM_FEEDBACK, tf);
   glBeginTransformFeedback(GL_POINTS);
   glDrawArrays(GL_POINTS, 3, 2);
   glEndTransformFeedback();
   glDisable(GL_RASTERIZER_DISCARD);
   glBindTransformFeedback(GL_TRANSFORM_FEEDBACK, 0);
   glBindVertexArray(vao[1]);
   draw_tf(dp, tf, 1);
   {
      static const int two[][2] = {{1, 5}, {3, 5}};

      check("a new capture of 2", mask_of(two, 2, 0));
   }

   /* 6 */
   glBindTransformFeedback(GL_TRANSFORM_FEEDBACK, tf);
   glUseProgram(cp);
   glBeginTransformFeedback(GL_POINTS);
   glEndTransformFeedback();
   glBindTransformFeedback(GL_TRANSFORM_FEEDBACK, 0);
   draw_tf(dp, tf, 1);
   check("an empty capture", 0);

   if (glGetError() != GL_NO_ERROR) {
      printf("FAIL: GL error\n");
      fails++;
   }
   printf("%s\n", fails ? "FAIL" : "PASS");
   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglDestroyContext(dpy, x);
   eglTerminate(dpy);
   return fails != 0;
}
