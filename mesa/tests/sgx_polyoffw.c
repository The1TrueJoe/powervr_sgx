/*
 * Copyright © 2026 servidorjarvis1-svg
 * SPDX-License-Identifier: MIT
 */

/*
 * The constant term of a polygon offset is units * r of window depth whatever
 * the w: GL 2.0 §3.5.4 adds it after the divide by w, so a triangle at
 * z = 0.5 with a w of 1, 1.5 and 2 per vertex takes the same offset.  The
 * SGX545's ISP adds it to z before its own divide instead, so a pixel got
 * units * r / w: with one unit the second draw of dEQP's pair is rejected at
 * w = 1 and drawn at w = 1.5 (the offset falls under one depth unit), which
 * is functional.polygon_offset.{default,fixed16}_displacement_with_units.
 *
 * The driver emulates the term in the vertex program (z += units * r * w,
 * sgx_program.c lower_poly_offset) and leaves the ISP's units at 0.
 *
 *   sgx_polyoffw   exit 0 when every offset pair draws nothing
 *
 * zig cc -target x86-linux-gnu.2.36 -isystem <root>/usr/include \
 *   -o sgx_polyoffw sgx_polyoffw.c \
 *   <root>/usr/lib/i386-linux-gnu/libEGL.so.1 \
 *   <root>/usr/lib/i386-linux-gnu/libGLESv2.so.2
 */
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <stdio.h>
#include <stdlib.h>

#define SZ 256

/* dEQP's pair: one triangle, the depth written at (0, 0) with GL_ALWAYS, then
 * the same triangle with the offset and GL_EQUAL: nothing may be drawn */
static int
poly_pair(GLuint p, const float tri[3][4], float units)
{
   static unsigned char px[SZ * SZ * 4];
   int n = 0;

   glClearColor(0, 0, 0, 1);
   glClearDepthf(1.0f);
   glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
   glUseProgram(p);
   glEnable(GL_DEPTH_TEST);
   glEnable(GL_POLYGON_OFFSET_FILL);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, tri);
   glDepthFunc(GL_ALWAYS);
   glPolygonOffset(0, 0);
   glColorMask(0, 0, 0, 0);
   glDrawArrays(GL_TRIANGLES, 0, 3);
   glDepthFunc(GL_EQUAL);
   glPolygonOffset(0, units);
   glColorMask(1, 1, 1, 1);
   glDrawArrays(GL_TRIANGLES, 0, 3);
   glDisable(GL_POLYGON_OFFSET_FILL);
   glDisable(GL_DEPTH_TEST);
   glFinish();
   glReadPixels(0, 0, SZ, SZ, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (int i = 0; i < SZ * SZ; i++)
      n += px[4 * i + 1] > 128;
   return n;
}

/* a plain draw of the triangle, no depth test: how much of the target it
 * covers (the rest of the test is only meaningful if this is not 0) */
static int
plain(GLuint p, const float tri[3][4])
{
   static unsigned char px[SZ * SZ * 4];
   int n = 0;

   glClearColor(0, 0, 0, 1);
   glClear(GL_COLOR_BUFFER_BIT);
   glUseProgram(p);
   glDisable(GL_DEPTH_TEST);
   glDisable(GL_POLYGON_OFFSET_FILL);
   glColorMask(1, 1, 1, 1);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, tri);
   glDrawArrays(GL_TRIANGLES, 0, 3);
   glFinish();
   glReadPixels(0, 0, SZ, SZ, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (int i = 0; i < SZ * SZ; i++)
      n += px[4 * i + 1] > 128;
   return n;
}

int
main(void)
{
   static const struct {
      const char *name;
      float w[3];
      int zw; /* the z as 0.5 * w, so the depth is 0.5 everywhere */
      float units;
      int want; /* 1: the second draw must paint (the control) */
   } row[] = {
      {"control, no offset", {1, 1.5f, 2}, 0, 0.0f, 1},
      {"w 1 1 1, +1", {1, 1, 1}, 0, 1.0f, 0},
      {"w 1 1.5 2, +1", {1, 1.5f, 2}, 0, 1.0f, 0},
      {"w 1 1.5 2, -1", {1, 1.5f, 2}, 0, -1.0f, 0},
      {"w 2 1.5 1, +1", {2, 1.5f, 1}, 0, 1.0f, 0},
      {"z = 0.5w, w 1 1.5 2, +1", {1, 1.5f, 2}, 1, 1.0f, 0},
      {"z = 0.5w, w 1 1 1, +1", {1, 1, 1}, 1, 1.0f, 0},
   };
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint major, minor, n, cfg_n;
   EGLConfig c;
   int fails = 0;
   const char *vs = "attribute vec4 a_pos; void main()"
                    "{ gl_Position = a_pos; }";
   const char *fs = "precision mediump float; void main()"
                    "{ gl_FragColor = vec4(0.0, 1.0, 0.0, 1.0); }";

   if (!eglInitialize(d, &major, &minor)) {
      printf("no EGL\n");
      return 2;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                  EGL_SURFACE_TYPE,    EGL_PBUFFER_BIT,
                  EGL_DEPTH_SIZE,      24,
                  EGL_NONE};

   if (!eglChooseConfig(d, ca, &c, 1, &cfg_n) || cfg_n < 1) {
      printf("no config\n");
      return 2;
   }
   EGLint pa[] = {EGL_WIDTH, SZ, EGL_HEIGHT, SZ, EGL_NONE};
   EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   EGLSurface sf = eglCreatePbufferSurface(d, c, pa);
   EGLContext x = eglCreateContext(d, c, EGL_NO_CONTEXT, xa);
   GLuint p, s;

   if (!sf || !x || !eglMakeCurrent(d, sf, sf, x)) {
      printf("no surface or context (%#x)\n", eglGetError());
      return 2;
   }
   p = glCreateProgram();
   for (n = 0; n < 2; n++) {
      s = glCreateShader(n ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
      glShaderSource(s, 1, n ? &fs : &vs, NULL);
      glCompileShader(s);
      glAttachShader(p, s);
   }
   glBindAttribLocation(p, 0, "a_pos");
   glLinkProgram(p);
   {
      GLint linked = 0;

      glGetProgramiv(p, GL_LINK_STATUS, &linked);
      if (!linked) {
         char log[1024];

         glGetProgramInfoLog(p, sizeof log, NULL, log);
         printf("no program: %s\n", log);
         return 2;
      }
   }
   glUseProgram(p);
   glViewport(0, 0, SZ, SZ);
   printf("sgx_polyoffw: one triangle, a w per vertex, the offset pair\n");
   {
      const float flat[3][4] = {{-0.9f, -0.9f, 0.5f, 1},
                                {0.9f, -0.9f, 0.5f, 1},
                                {-0.9f, 0.9f, 0.5f, 1}};
      int n = plain(p, (const float(*)[4])flat);

      printf("  sanity: the triangle covers %d px %s\n", n,
             n ? "ok" : "NOTHING DRAWN");
      if (!n)
         return 2;
   }
   for (unsigned i = 0; i < sizeof(row) / sizeof(*row); i++) {
      float tri[3][4] = {{-0.9f, -0.9f, 0.5f * (row[i].zw ? row[i].w[0] : 1),
                          row[i].w[0]},
                         {0.9f, -0.9f, 0.5f * (row[i].zw ? row[i].w[1] : 1),
                          row[i].w[1]},
                         {-0.9f, 0.9f, 0.5f * (row[i].zw ? row[i].w[2] : 1),
                          row[i].w[2]}};
      int got = poly_pair(p, (const float(*)[4])tri, row[i].units);
      int ok = (got > 0) == row[i].want;

      printf("  %-24s units %2.0f -> %6d px %s\n", row[i].name, row[i].units,
             got, !ok ? "FAIL" : row[i].want ? "ok (drawn)" : "ok");
      fails += !ok;
   }
   printf("result: %d failed\n", fails);
   return fails != 0;
}
