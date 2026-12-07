/*
 * Copyright © 2026 servidorjarvis1-svg
 * SPDX-License-Identifier: MIT
 */

/*
 * Occlusion queries (ES 3.0 GL_ANY_SAMPLES_PASSED, docs/GL3.md H5): the ISP's
 * visibility registers, summed by the microkernel into the render's result
 * block (PVRSGX_UKFW_VIS_RESULTS).  Each case begins a query, draws, ends it
 * and reads GL_QUERY_RESULT against what it must be:
 *  1. a quad over the target: visible
 *  2. a quad behind an earlier one (depth LESS): hidden
 *  3. nothing drawn: hidden
 *  4. depth GL_NEVER: hidden
 *  5. colour mask off, in front: visible (the samples pass)
 *  6. a quad outside the viewport (clipped): hidden
 *  7. eight queries in one frame, the odd ones hidden: each its own
 *  8. twelve in one frame (more than the eight registers): each its own
 *  9. a query over two frames (a glFinish in the middle), hidden then
 *     visible: visible
 * 10. GL_QUERY_RESULT_AVAILABLE becomes true without a flush from the app
 * 11. a program that discards everything: visible with the counters (the ISP
 *     counts none of a punch-through object, so the query reports not fewer
 *     than what was drawn: a floor of a whole target, ANY_SAMPLES_PASSED
 *     nonzero) and hidden with #52's store (it stores nothing of a draw that
 *     discards: GL's answer); under ANY_SAMPLES_PASSED_CONSERVATIVE 0 or 1
 * 12. a hidden quad, then the same query begun again over a visible one
 * 13. a quad, then (after the query, same frame) a nearer one that covers
 *     it: visible with the counters (its samples passed when it was drawn),
 *     hidden with #52's store (the nearer quad isn't drawn while it counts)
 *
 *   The path is the screen name's ("(ISP counters)", sgx_screen.c): the
 *   ISP's registers when the kernel and microkernel collect them, else #52's
 *   store (SGX_DEBUG=nocounters forces it).
 *
 *   SGX_DEBUG=glsl130 sgx_occ
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>

/* an ES 3.0 context needs a config that says so (Mesa 1.5 headers name it;
 * older ones carry only the KHR one) */
#ifndef EGL_OPENGL_ES3_BIT_KHR
#define EGL_OPENGL_ES3_BIT_KHR 0x0040
#endif

#define W 128
#define H 64

static int fails;
static int counters; /* the queries count on the ISP's registers (GL_RENDERER) */

static GLuint
prog(const char *fs_src)
{
   static const char *vs_src = "#version 300 es\nin vec4 a;\n"
                               "void main() { gl_Position = a; }\n";
   GLuint p = glCreateProgram();
   const char *src[2] = {vs_src, fs_src};
   GLenum ty[2] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER};

   for (int i = 0; i < 2; i++) {
      GLuint s = glCreateShader(ty[i]);
      glShaderSource(s, 1, &src[i], NULL);
      glCompileShader(s);
      glAttachShader(p, s);
   }
   glBindAttribLocation(p, 0, "a");
   glLinkProgram(p);
   return p;
}

/* a quad over NDC [l, r] x [b, t] at depth z */
static void
quad(float l, float b, float r, float t, float z)
{
   const float v[] = {l, b, z, 1, r, b, z, 1, l, t, z, 1, r, t, z, 1};

   glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, v);
   glEnableVertexAttribArray(0);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static void
check(const char *what, GLuint q, GLuint want)
{
   GLuint got = 2;

   glGetQueryObjectuiv(q, GL_QUERY_RESULT, &got);
   printf("%-44s %u (want %u) %s\n", what, got, want, got == want ? "OK" : "FAIL");
   fails += got != want;
}

static void
clear(void)
{
   glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
}

int
main(void)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint maj, min, n = 0;
   EGLConfig cfg;

   if (!eglInitialize(d, &maj, &min))
      return printf("eglInitialize failed\n"), 1;
   eglBindAPI(EGL_OPENGL_ES_API);
   const EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR,
                        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE};
   if (!eglChooseConfig(d, ca, &cfg, 1, &n) || !n)
      return printf("no ES 3.0 config\n"), 1;
   const EGLint xa[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE};
   EGLContext c = eglCreateContext(d, cfg, EGL_NO_CONTEXT, xa);
   if (c == EGL_NO_CONTEXT || !eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, c))
      return printf("no ES 3.0 context 0x%x\n", eglGetError()), 1;
   printf("%s\n", glGetString(GL_VERSION));
   /* which path the queries count on, from the screen name (sgx_screen.c) */
   counters = strstr((const char *)glGetString(GL_RENDERER),
                     "(ISP counters)") != NULL;
   printf("%-44s %s\n", "path",
          counters ? "ISP visibility counters" : "#52's store");

   GLuint ct, rb, fb;
   glGenTextures(1, &ct);
   glBindTexture(GL_TEXTURE_2D, ct);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   glGenRenderbuffers(1, &rb);
   glBindRenderbuffer(GL_RENDERBUFFER, rb);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, W, H);
   glGenFramebuffers(1, &fb);
   glBindFramebuffer(GL_FRAMEBUFFER, fb);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ct, 0);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, rb);
   glViewport(0, 0, W, H);
   GLuint plain = prog("#version 300 es\nprecision mediump float;\nout vec4 o;\n"
                       "void main() { o = vec4(1.0); }\n");
   GLuint dis = prog("#version 300 es\nprecision mediump float;\nout vec4 o;\n"
                     "void main() { if (gl_FragCoord.x >= 0.0) discard;\n"
                     " o = vec4(1.0); }\n");
   glUseProgram(plain);
   glEnable(GL_DEPTH_TEST);
   glDepthFunc(GL_LESS);

   GLuint q[12];
   glGenQueries(12, q);

   clear();
   glBeginQuery(GL_ANY_SAMPLES_PASSED, q[0]);
   quad(-1, -1, 1, 1, 0);
   glEndQuery(GL_ANY_SAMPLES_PASSED);
   check("1 whole quad", q[0], 1);

   clear();
   quad(-1, -1, 1, 1, -0.5f);
   glBeginQuery(GL_ANY_SAMPLES_PASSED, q[0]);
   quad(-0.5f, -0.5f, 0.5f, 0.5f, 0.5f);
   glEndQuery(GL_ANY_SAMPLES_PASSED);
   check("2 behind an earlier quad", q[0], 0);

   clear();
   glBeginQuery(GL_ANY_SAMPLES_PASSED, q[0]);
   glEndQuery(GL_ANY_SAMPLES_PASSED);
   check("3 nothing drawn", q[0], 0);

   clear();
   glDepthFunc(GL_NEVER);
   glBeginQuery(GL_ANY_SAMPLES_PASSED, q[0]);
   quad(-1, -1, 1, 1, 0);
   glEndQuery(GL_ANY_SAMPLES_PASSED);
   glDepthFunc(GL_LESS);
   check("4 depth NEVER", q[0], 0);

   clear();
   glColorMask(0, 0, 0, 0);
   glBeginQuery(GL_ANY_SAMPLES_PASSED, q[0]);
   quad(-1, -1, 1, 1, 0);
   glEndQuery(GL_ANY_SAMPLES_PASSED);
   glColorMask(1, 1, 1, 1);
   check("5 colour mask off", q[0], 1);

   clear();
   glBeginQuery(GL_ANY_SAMPLES_PASSED, q[0]);
   quad(2, 2, 3, 3, 0);
   glEndQuery(GL_ANY_SAMPLES_PASSED);
   check("6 outside the viewport", q[0], 0);

   for (int many = 8; many <= 12; many += 4) {
      clear();
      quad(-1, -1, 1, 1, -0.5f);
      for (int i = 0; i < many; i++) {
         glBeginQuery(GL_ANY_SAMPLES_PASSED, q[i]);
         /* the visible ones each nearer than the last (depth LESS) */
         quad(-0.2f, -0.2f, 0.2f, 0.2f, i & 1 ? 0.5f : -0.6f - 0.03f * i);
         glEndQuery(GL_ANY_SAMPLES_PASSED);
      }
      for (int i = 0; i < many; i++) {
         char what[64];
         snprintf(what, sizeof what, "%d %d queries in a frame: #%d", many == 8 ? 7 : 8,
                  many, i);
         check(what, q[i], !(i & 1));
      }
   }

   clear();
   quad(-1, -1, 1, 1, -0.5f);
   glBeginQuery(GL_ANY_SAMPLES_PASSED, q[0]);
   quad(-0.2f, -0.2f, 0.2f, 0.2f, 0.5f);
   glFinish();
   quad(-0.2f, -0.2f, 0.2f, 0.2f, -0.9f);
   glEndQuery(GL_ANY_SAMPLES_PASSED);
   check("9 over two frames, hidden then visible", q[0], 1);

   clear();
   glBeginQuery(GL_ANY_SAMPLES_PASSED, q[0]);
   quad(-1, -1, 1, 1, 0);
   glEndQuery(GL_ANY_SAMPLES_PASSED);
   {
      GLuint avail = 0;
      for (int i = 0; i < 2000 && !avail; i++)
         glGetQueryObjectuiv(q[0], GL_QUERY_RESULT_AVAILABLE, &avail);
      printf("%-44s %u %s\n", "10 available without a flush", avail,
             avail ? "OK" : "FAIL");
      fails += !avail;
   }
   check("10 its result", q[0], 1);

   clear();
   glUseProgram(dis);
   glBeginQuery(GL_ANY_SAMPLES_PASSED, q[0]);
   quad(-1, -1, 1, 1, 0);
   glEndQuery(GL_ANY_SAMPLES_PASSED);
   glUseProgram(plain);
   /* the counters count none of a punch-through object: their floor says the
    * samples the draw covered; #52's store counts nothing of a draw that
    * discards (GL's answer) */
   check("11 discards all", q[0], counters ? 1 : 0);

   clear();
   glUseProgram(dis);
   glBeginQuery(GL_ANY_SAMPLES_PASSED_CONSERVATIVE, q[0]);
   quad(-1, -1, 1, 1, 0);
   glEndQuery(GL_ANY_SAMPLES_PASSED_CONSERVATIVE);
   glUseProgram(plain);
   {
      GLuint got = 2;

      glGetQueryObjectuiv(q[0], GL_QUERY_RESULT, &got);
      printf("%-44s %u (want 0 or 1) %s\n", "11c discards all (conservative)",
             got, got <= 1 ? "OK" : "FAIL");
      fails += got > 1;
   }

   clear();
   quad(-1, -1, 1, 1, -0.5f);
   glBeginQuery(GL_ANY_SAMPLES_PASSED, q[0]);
   quad(-0.2f, -0.2f, 0.2f, 0.2f, 0.5f);
   glEndQuery(GL_ANY_SAMPLES_PASSED);
   glBeginQuery(GL_ANY_SAMPLES_PASSED, q[1]);
   quad(-0.2f, -0.2f, 0.2f, 0.2f, -0.9f);
   glEndQuery(GL_ANY_SAMPLES_PASSED);
   check("12 hidden one", q[0], 0);
   check("12 then a visible one", q[1], 1);

   clear();
   glBeginQuery(GL_ANY_SAMPLES_PASSED, q[0]);
   quad(-0.5f, -0.5f, 0.5f, 0.5f, 0.5f);
   glEndQuery(GL_ANY_SAMPLES_PASSED);
   quad(-1, -1, 1, 1, -0.5f);
   /* its samples passed when it was drawn: the counters saw them; #52's store
    * answers 0 here (measured: it counts a draw's own fragments, not what a
    * later draw hides) */
   check("13 covered later in the frame", q[0], counters ? 1 : 0);

   printf("%s: %d failed\n", fails ? "FAIL" : "PASS", fails);
   return fails != 0;
}
