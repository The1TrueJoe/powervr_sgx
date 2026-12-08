/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * Big draws of a capturing vertex program with no capture on: paused, then
 * ended.  The driver points such a program's stores at its scratch buffer
 * (sgx_draw.c xfb_idle), every vertex at the same place.  Checks that they
 * wrote nowhere else: 64 vertex buffers drawn before (their device copies
 * resident) draw the same after, and the capture buffer holds only what was
 * captured around the pause.  Prints PASS or the first mismatches; exit 0
 * on PASS.
 *
 *   sgx_xfbidle [-n]   -n: nothing captured before the pause
 *
 * zig cc -target x86_64-linux-gnu.2.36 -I<mesa include> -o sgx_xfbidle
 * sgx_xfbidle.c -lEGL -lGLESv2
 */
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 64
#define H 64
#define NSENT 64
#define SENT_BYTES 65536
#define BIG 100000
#define XFB_BYTES 4096

static int fails;

static GLuint
prog(const char *vs, const char *fs, const char *xfb)
{
   const char *src[2] = {vs, fs};
   GLenum type[2] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER};
   GLuint p = glCreateProgram();
   char log[1024];
   GLint ok;

   for (int i = 0; i < 2; i++) {
      GLuint s = glCreateShader(type[i]);
      glShaderSource(s, 1, &src[i], NULL);
      glCompileShader(s);
      glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
      if (!ok) {
         glGetShaderInfoLog(s, sizeof(log), NULL, log);
         fprintf(stderr, "shader: %s\n", log);
         exit(2);
      }
      glAttachShader(p, s);
   }
   glBindAttribLocation(p, 0, "pos");
   glBindAttribLocation(p, 1, "col");
   if (xfb)
      glTransformFeedbackVaryings(p, 1, &xfb, GL_INTERLEAVED_ATTRIBS);
   glLinkProgram(p);
   glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      glGetProgramInfoLog(p, sizeof(log), NULL, log);
      fprintf(stderr, "link: %s\n", log);
      exit(2);
   }
   return p;
}

static void
color_of(int i, uint8_t c[4])
{
   c[0] = (uint8_t)(i * 4), c[1] = (uint8_t)(255 - i * 4);
   c[2] = (uint8_t)(i * 37), c[3] = 255;
}

/* each sentinel buffer: a full-screen quad in its own color, the rest of its
 * 64 KB a pattern; drawn and read back */
static void
check_sentinels(GLuint qprog, const GLuint *sent, const char *when)
{
   int bad = 0;

   glUseProgram(qprog);
   for (int i = 0; i < NSENT; i++) {
      uint8_t want[4], px[4 * W * H];

      color_of(i, want);
      glClearColor(0, 0, 0, 0);
      glClear(GL_COLOR_BUFFER_BIT);
      glBindBuffer(GL_ARRAY_BUFFER, sent[i]);
      glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 32, (void *)0);
      glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 32, (void *)16);
      glEnableVertexAttribArray(0);
      glEnableVertexAttribArray(1);
      glDrawArrays(GL_TRIANGLES, 0, 6);
      glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
      for (int p = 0; p < W * H; p++) {
         int d = 0;
         for (int k = 0; k < 4; k++)
            d = d > abs(px[4 * p + k] - want[k]) ? d : abs(px[4 * p + k] - want[k]);
         if (d > 1) {
            if (bad++ < 4)
               printf("%s: sentinel %d pixel %d: %d %d %d %d, want %d %d %d %d\n",
                      when, i, p, px[4 * p], px[4 * p + 1], px[4 * p + 2],
                      px[4 * p + 3], want[0], want[1], want[2], want[3]);
            break;
         }
      }
   }
   printf("%s: %d of %d sentinel buffers wrong\n", when, bad, NSENT);
   fails += bad;
}

int
main(int argc, char **argv)
{
   int nocap = argc > 1 && !strcmp(argv[1], "-n");
   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   const EGLint cattr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                           EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                           EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
                           EGL_ALPHA_SIZE, 8, EGL_NONE};
   const EGLint sattr[] = {EGL_WIDTH, W, EGL_HEIGHT, H, EGL_NONE};
   const EGLint es3[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE};
   EGLConfig cfg;
   EGLint n;

   if (!eglInitialize(dpy, NULL, NULL) || !eglBindAPI(EGL_OPENGL_ES_API) ||
       !eglChooseConfig(dpy, cattr, &cfg, 1, &n) || n < 1) {
      fprintf(stderr, "EGL setup failed\n");
      return 2;
   }
   EGLSurface surf = eglCreatePbufferSurface(dpy, cfg, sattr);
   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, es3);
   if (!surf || !ctx || !eglMakeCurrent(dpy, surf, surf, ctx)) {
      fprintf(stderr, "no context (0x%x)\n", eglGetError());
      return 2;
   }
   glViewport(0, 0, W, H);

   GLuint qprog = prog("#version 300 es\n"
                       "in vec4 pos; in vec4 col; out vec4 c;\n"
                       "void main() { c = col; gl_Position = pos; }\n",
                       "#version 300 es\nprecision mediump float;\n"
                       "in vec4 c; out vec4 o;\nvoid main() { o = c; }\n",
                       NULL);
   /* the capture: v = pos * 2 + 1 */
   GLuint pprog = prog("#version 300 es\n"
                       "in vec4 pos; out vec4 v;\n"
                       "void main() { v = pos * 2.0 + 1.0; gl_Position = pos;"
                       " gl_PointSize = 1.0; }\n",
                       "#version 300 es\nprecision mediump float;\n"
                       "in vec4 v; out vec4 o;\nvoid main() { o = v * 0.0 + 0.5; }\n",
                       "v");
   GLuint vao, small, big, xbuf, tfo, sent[NSENT];

   glGenVertexArrays(1, &vao);
   glBindVertexArray(vao);

   /* small: 3 points, value k for point k (k = 1, 2, 3) */
   float sv[12];
   for (int k = 0; k < 3; k++)
      for (int c = 0; c < 4; c++)
         sv[4 * k + c] = (float)(k + 1) * (c == 3 ? 1.0f : 0.1f);
   glGenBuffers(1, &small);
   glBindBuffer(GL_ARRAY_BUFFER, small);
   glBufferData(GL_ARRAY_BUFFER, sizeof(sv), sv, GL_STATIC_DRAW);

   /* big: BIG vertices over the screen */
   float *bv = malloc(BIG * 16);
   for (int i = 0; i < BIG; i++) {
      bv[4 * i] = (float)(i % 317) / 158.0f - 1.0f;
      bv[4 * i + 1] = (float)(i % 251) / 125.0f - 1.0f;
      bv[4 * i + 2] = 0.0f;
      bv[4 * i + 3] = 1.0f;
   }
   glGenBuffers(1, &big);
   glBindBuffer(GL_ARRAY_BUFFER, big);
   glBufferData(GL_ARRAY_BUFFER, BIG * 16, bv, GL_STATIC_DRAW);
   free(bv);

   /* the capture buffer, all 0xab */
   uint8_t *fill = malloc(XFB_BYTES);
   memset(fill, 0xab, XFB_BYTES);
   glGenBuffers(1, &xbuf);
   glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, xbuf);
   glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, XFB_BYTES, fill, GL_DYNAMIC_READ);
   free(fill);
   glGenTransformFeedbacks(1, &tfo);
   glBindTransformFeedback(GL_TRANSFORM_FEEDBACK, tfo);
   glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, xbuf);

#define DRAW_P(buf, mode, count)                                       \
   do {                                                                \
      glBindBuffer(GL_ARRAY_BUFFER, buf);                              \
      glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 16, (void *)0);  \
      glEnableVertexAttribArray(0);                                    \
      glDisableVertexAttribArray(1);                                   \
      glDrawArrays(mode, 0, count);                                    \
   } while (0)

   /* 3 captured, then paused: a small draw first (the driver's scratch
    * buffer made before the sentinels) */
   glUseProgram(pprog);
   glBeginTransformFeedback(GL_POINTS);
   if (!nocap)
      DRAW_P(small, GL_POINTS, 3);
   glPauseTransformFeedback();
   DRAW_P(small, GL_POINTS, 3);
   glFinish();

   /* the sentinels, made and drawn (device copies resident) */
   glGenBuffers(NSENT, sent);
   for (int i = 0; i < NSENT; i++) {
      static float s[SENT_BYTES / 4];
      static const float q[6][2] = {{-1, -1}, {1, -1}, {1, 1},
                                    {-1, -1}, {1, 1}, {-1, 1}};
      uint8_t c[4];

      color_of(i, c);
      for (unsigned k = 0; k < SENT_BYTES / 4; k++)
         s[k] = (float)(k * 7 + i) / 1000.0f;
      for (int v = 0; v < 6; v++) {
         float *o = s + 8 * v;
         o[0] = q[v][0], o[1] = q[v][1], o[2] = 0, o[3] = 1;
         for (int k = 0; k < 4; k++)
            o[4 + k] = c[k] / 255.0f;
      }
      glBindBuffer(GL_ARRAY_BUFFER, sent[i]);
      glBufferData(GL_ARRAY_BUFFER, SENT_BYTES, s, GL_STATIC_DRAW);
   }
   check_sentinels(qprog, sent, "before");

   /* paused: BIG points, then BIG / 3 triangles */
   glUseProgram(pprog);
   DRAW_P(big, GL_POINTS, BIG);
   DRAW_P(big, GL_TRIANGLES, BIG / 3 * 3);
   glFinish();
   check_sentinels(qprog, sent, "paused");

   /* 3 more captured, then ended; then BIG points with no capture begun */
   glUseProgram(pprog);
   glResumeTransformFeedback();
   DRAW_P(small, GL_POINTS, 3);
   glEndTransformFeedback();
   DRAW_P(big, GL_POINTS, BIG);
   DRAW_P(big, GL_TRIANGLES, BIG / 3 * 3);
   glFinish();
   check_sentinels(qprog, sent, "ended");

   /* the capture buffer: points 1-3 twice, then 0xab to the end */
   glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, xbuf);
   const uint8_t *m = glMapBufferRange(GL_TRANSFORM_FEEDBACK_BUFFER, 0,
                                       XFB_BYTES, GL_MAP_READ_BIT);
   int bad = 0;
   if (!m) {
      printf("capture buffer: no map (0x%x)\n", glGetError());
      bad = 1;
   } else {
      int ncap = nocap ? 3 : 6;
      for (int k = 0; k < ncap; k++) {
         float want[4], got[4];
         for (int c = 0; c < 4; c++)
            want[c] = sv[4 * (k % 3) + c] * 2.0f + 1.0f;
         memcpy(got, m + 16 * k, 16);
         for (int c = 0; c < 4; c++)
            if (got[c] < want[c] - 1e-4f || got[c] > want[c] + 1e-4f) {
               if (bad++ < 4)
                  printf("capture %d.%d: %f, want %f\n", k, c, got[c], want[c]);
            }
      }
      for (int b = 16 * ncap; b < XFB_BYTES; b++)
         if (m[b] != 0xab) {
            if (bad++ < 8)
               printf("capture buffer byte %d: 0x%02x, want 0xab\n", b, m[b]);
         }
      glUnmapBuffer(GL_TRANSFORM_FEEDBACK_BUFFER);
   }
   printf("capture buffer: %d wrong\n", bad);
   fails += bad;
   if (glGetError())
      printf("GL error\n"), fails++;
   printf("%s\n", fails ? "FAIL" : "PASS");
   eglTerminate(dpy);
   return fails ? 1 : 0;
}
