/*
 * Copyright © 2026 servidorjarvis1-svg
 * SPDX-License-Identifier: MIT
 */

/* What the polygon offset does on the SGX545, for the two mechanisms dEQP's
 * polygon_offset.{default,fixed16}_factor_1_slope and _result_depth_clamp
 * compare against: the ISP's slope term (its scale, its sign, whether the
 * biased depth clamps to [0, 1]) and the vertex program's units term (whether
 * it pushes geometry out of the clip volume).
 *
 *   sgx_polyslope   exit 0 when every probe agrees with GL
 *
 * A ramp quad with z = x has window depth px / V over a V-pixel viewport, so
 * its slope is 1/V per pixel and a factor F biases by F/V.  With V = 40,
 * clear c and GL_LESS the boundary column is c*V - F, so the pixels drawn
 * (columns * V) give the bias back directly:
 *
 *   scale:    clear 0.9, LESS, F = 10 -> 26 cols (bias 0.10*... 0.25)
 *   clamp:    clear 1.0, EQUAL, F = 20 (bias 0.5):
 *               800 = clamped to 1.0, 40 = unclamped, 0 = wrapped
 *   sign:     clear 0.5, F = 40 (bias 1.0): LESS/GREATER = 0/1600 (right),
 *             1600/0 (wrapped negative), 800/800 (term not applied)
 *
 * The units term is added to z in the vertex program (z += units * r * w),
 * before the hardware's clip: a quad sitting on the far plane (z = w) with a
 * positive units offset leaves the clip volume and is clipped away whole, so
 * nothing is drawn where GL draws it at the clamped depth.
 *
 * zig cc -target x86-linux-gnu.2.36 -isystem <root>/usr/include \
 *   -o sgx_polyslope sgx_polyslope.c \
 *   <root>/usr/lib/i386-linux-gnu/libEGL.so.1 \
 *   <root>/usr/lib/i386-linux-gnu/libGLESv2.so.2
 */
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <stdio.h>
#include <stdlib.h>

#define SZ 256

static unsigned char px[SZ * SZ * 4];

static const char *vs = "attribute vec4 a_pos; void main(){ gl_Position = a_pos; }";
static const char *fs = "precision mediump float; void main(){ gl_FragColor = vec4(0.0,1.0,0.0,1.0); }";

/* z = x: window depth px / vp over a vp-pixel viewport, slope 1/vp per pixel */
static const float ramp[4][4] = {
   {-1, -1, -1, 1}, {1, -1, 1, 1}, {-1, 1, -1, 1}, {1, 1, 1, 1},
};
/* dEQP's factor_1_slope triangle0: slope 1.0 in window coordinates */
static const float deqp0[3][4] = {
   {-1, -1, -200, 1}, {-1, 1, -200, 1}, {1, -1, 200, 1},
};
static const float onfar[4][4] = {
   {-1, -1, 1, 1}, {1, -1, 1, 1}, {-1, 1, 1, 1}, {1, 1, 1, 1},
};
static const float onnear[4][4] = {
   {-1, -1, -1, 1}, {1, -1, -1, 1}, {-1, 1, -1, 1}, {1, 1, -1, 1},
};
static const float flat0[4][4] = {
   {-1, -1, 0, 1}, {1, -1, 0, 1}, {-1, 1, 0, 1}, {1, 1, 0, 1},
};

static GLuint prog;

static int count_green(int v)
{
   int n = 0;
   glFinish();
   glReadPixels(0, 0, v, v, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (int i = 0; i < v * v; i++)
      n += px[4 * i + 1] > 128 && px[4 * i] < 64;
   return n;
}

/* clear, draw once, count the green pixels; viewport v x v */
static int run(int v, const float *verts, int nv, GLenum mode, float cf, float cu,
               GLenum func, float clear)
{
   glViewport(0, 0, v, v);
   glUseProgram(prog);
   glEnable(GL_DEPTH_TEST);
   glDepthFunc(func);
   glEnable(GL_POLYGON_OFFSET_FILL);
   glPolygonOffset(cf, cu);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, verts);
   glClearColor(0, 0, 0, 1);
   glClearDepthf(clear);
   glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
   glDrawArrays(mode, 0, nv);
   glDisable(GL_POLYGON_OFFSET_FILL);
   glDisable(GL_DEPTH_TEST);
   return count_green(v);
}

/* store the depth an offset gives at z = 0 (window 0.5), then probe it back
 * with a full quad at window depth 0.5 + delta and GL_EQUAL: how many pixels
 * hold exactly that depth */
static int store_probe(float cu, float delta)
{
   float quad[4][4] = {
      {-1, -1, 0, 1}, {1, -1, 0, 1}, {-1, 1, 0, 1}, {1, 1, 0, 1},
   };
   int n, i;
   int v = 40;
   glViewport(0, 0, v, v);
   glUseProgram(prog);
   glEnable(GL_DEPTH_TEST);
   glEnable(GL_POLYGON_OFFSET_FILL);
   glEnableVertexAttribArray(0);
   glClearColor(0, 0, 0, 1);
   glClearDepthf(1.0f);
   glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
   glDepthFunc(GL_ALWAYS);
   glPolygonOffset(0, cu);
   glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, flat0);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   /* the writer's own colour would count as drawn pixels: black it out, the
    * depth kept */
   glDepthMask(GL_FALSE);
   glClearColor(0, 0, 0, 1);
   glClear(GL_COLOR_BUFFER_BIT);
   glDepthMask(GL_TRUE);
   glDepthFunc(GL_EQUAL);
   glPolygonOffset(0, 0);
   for (i = 0; i < 4; i++)
      quad[i][2] = 2.0f * delta; /* window 0.5 + delta <-> clip 2*delta */
   glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, quad);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   glDisable(GL_POLYGON_OFFSET_FILL);
   glDisable(GL_DEPTH_TEST);
   n = count_green(v);
   return n;
}

int main(void)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint major, minor, n, cfg_n;
   EGLConfig c;
   int fails = 0;

   if (!eglInitialize(d, &major, &minor)) {
      printf("no EGL\n");
      return 2;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                  EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                  EGL_DEPTH_SIZE, 24,
                  EGL_NONE};
   if (!eglChooseConfig(d, ca, &c, 1, &cfg_n) || cfg_n < 1) {
      printf("no config\n");
      return 2;
   }
   EGLint pa[] = {EGL_WIDTH, SZ, EGL_HEIGHT, SZ, EGL_NONE};
   EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   EGLSurface sf = eglCreatePbufferSurface(d, c, pa);
   EGLContext x = eglCreateContext(d, c, EGL_NO_CONTEXT, xa);
   if (!sf || !x || !eglMakeCurrent(d, sf, sf, x)) {
      printf("no surface or context (%#x)\n", eglGetError());
      return 2;
   }
   prog = glCreateProgram();
   for (n = 0; n < 2; n++) {
      GLuint s = glCreateShader(n ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
      glShaderSource(s, 1, n ? &fs : &vs, NULL);
      glCompileShader(s);
      glAttachShader(prog, s);
   }
   glBindAttribLocation(prog, 0, "a_pos");
   glLinkProgram(prog);
   {
      GLint linked = 0;
      glGetProgramiv(prog, GL_LINK_STATUS, &linked);
      if (!linked) {
         char log[1024];
         glGetProgramInfoLog(prog, sizeof log, NULL, log);
         printf("no program: %s\n", log);
         return 2;
      }
   }

   printf("sgx_polyslope: slope term scale/sign, the [0,1] clamp, the units clip\n");

   { /* slope scale: V = 40 -> slope 0.025/px, bias = F/40 */
      const int V = 40;
      static const int fs[] = {0, 10, 20, 30, 40, 50, 60, 80, 100};
      int k;
      printf("  ramp V=40 (slope 0.025/px), clear 0.9, LESS:\n");
      for (k = 0; k < (int)(sizeof fs / sizeof fs[0]); k++) {
         int F = fs[k], cols, want, got = run(V, (const float *)ramp, 4,
                                              GL_TRIANGLE_STRIP, (float)F, 0,
                                              GL_LESS, 0.9f);
         cols = got / V;
         want = 36 - F; /* 0.9*40 - F, if the scale is right */
         if (want < 0)
            want = 0;
         printf("    F=%3d -> %4d px = %2d cols, bias %.4f (GL wants %.4f) %s\n",
               F, got, cols, 0.9 - cols / (float)V, F / 40.0,
               cols == want ? "ok" : "WRONG");
         if (cols != want)
            fails++;
      }
   }

   { /* sign and wrap at bias 1.0 (F = 40, V = 40) */
      const int V = 40;
      int less = run(V, (const float *)ramp, 4, GL_TRIANGLE_STRIP, 40, 0,
                     GL_LESS, 0.5f);
      int gre = run(V, (const float *)ramp, 4, GL_TRIANGLE_STRIP, 40, 0,
                    GL_GREATER, 0.5f);
      printf("  bias +1.0 (F=40), clear 0.5: LESS %4d  GREATER %4d"
             " -> %s (GL: 0/1600)\n",
             less, gre,
             (less == 0 && gre == V * V) ? "clamped/saturated, sign right"
             : (less == V * V && gre == 0) ? "WRAPPED to negative"
             : (less == V * V / 2 && gre == V * V / 2) ? "term NOT applied"
             : "mixed");
      if (!(less == 0 && gre == V * V))
         fails++;
   }

   { /* clamp: is the biased depth exactly 1.0? */
      const int V = 40;
      int n20 = run(V, (const float *)ramp, 4, GL_TRIANGLE_STRIP, 20, 0,
                    GL_EQUAL, 1.0f);
      int n40 = run(V, (const float *)ramp, 4, GL_TRIANGLE_STRIP, 40, 0,
                    GL_EQUAL, 1.0f);
      printf("  clear 1.0, EQUAL: F=20 (bias 0.5) %4d, F=40 (bias 1.0) %4d"
             " (800/1600 = clamped to 1.0, ~0 = unclamped or term missing)\n",
             n20, n40);
      if (!(n20 == 800 && n40 == 1600))
         fails++;
   }

   { /* dEQP's own geometry: slope 1.0, factor 10, clear 1.0 */
      int base = run(200, (const float *)deqp0, 3, GL_TRIANGLES, 0, 0,
                     GL_NOTEQUAL, 1.0f);
      int got = run(200, (const float *)deqp0, 3, GL_TRIANGLES, 10, 0,
                    GL_NOTEQUAL, 1.0f);
      int eq = run(200, (const float *)deqp0, 3, GL_TRIANGLES, 10, 0,
                   GL_EQUAL, 1.0f);
      printf("  dEQP slope-1.0 triangle, clear 1.0: no offset NOTEQUAL %5d"
             " (sliver)\n", base);
      printf("    F=10 NOTEQUAL %5d (0 = right), F=10 EQUAL %5d (sliver = clamped)\n",
             got, eq);
      if (got != 0 || eq != base)
         fails++;
   }

   { /* controls: does clear 1.0 equal a fragment at window depth 1.0? */
      static const float onfar0[4][4] = {
         {-1, -1, 1, 1}, {1, -1, 1, 1}, {-1, 1, 1, 1}, {1, 1, 1, 1},
      };
      int ctl = run(40, (const float *)onfar0, 4, GL_TRIANGLE_STRIP, 0, 0,
                    GL_EQUAL, 1.0f);
      printf("  CONTROL quad at window 1.0, clear 1.0, EQUAL: %4d (1600 = the"
             " comparison works at 1.0)\n", ctl);
      if (ctl != 40 * 40)
         fails++;
      /* is the slope term applied at slope 1.0 (dEQP's geometry)? */
      int b1 = run(200, (const float *)deqp0, 3, GL_TRIANGLES, 10, 0,
                   GL_LESS, 0.5f);
      int b2 = run(200, (const float *)deqp0, 3, GL_TRIANGLES, 10, 0,
                   GL_GREATER, 1.0f);
      printf("  dEQP slope-1.0, F=10: LESS vs clear 0.5 -> %4d (0 = the bias"
             " is applied), GREATER vs clear 1.0 -> %4d (0 = clamped or"
             " missing)\n", b1, b2);
   }

   { /* the units term and the clip volume */
      int ctl = run(200, (const float *)onfar, 4, GL_TRIANGLE_STRIP, 0, 0,
                    GL_ALWAYS, 0.5f);
      int far8 = run(200, (const float *)onfar, 4, GL_TRIANGLE_STRIP, 0, 8,
                     GL_ALWAYS, 0.5f);
      int near8 = run(200, (const float *)onnear, 4, GL_TRIANGLE_STRIP, 0, -8,
                      GL_ALWAYS, 0.5f);
      printf("  quad on the far plane, ALWAYS: no offset %5d, units +8 %5d"
             " (40000 = the offset clamps to the plane and it draws)\n", ctl,
             far8);
      printf("  quad on the near plane, ALWAYS, units -8: %5d\n", near8);
      if (ctl != 200 * 200)
         fails++;
      if (far8 != 200 * 200)
         fails++;
      if (near8 != 200 * 200)
         fails++;
   }

   { /* what window depth the units term actually adds at z = 0 (window 0.5) */
      static const struct { float d; const char *what; } cand[] = {
         {0.0f, "0 (control)"},
         {1.0f / 16777216.0f, "+1*2^-24"},
         {2.0f / 16777216.0f, "+2*2^-24"},
         {4.0f / 16777216.0f, "+4*2^-24"},
         {8.0f / 16777216.0f, "+8*2^-24"},
         {16.0f / 16777216.0f, "+16*2^-24"},
         {32.0f / 16777216.0f, "+32*2^-24"},
         {64.0f / 16777216.0f, "+64*2^-24"},
         {128.0f / 16777216.0f, "+128*2^-24"},
         {-8.0f / 16777216.0f, "-8*2^-24"},
         {-32.0f / 16777216.0f, "-32*2^-24"},
      };
      int i;
      printf("  units +8 stored at window 0.5, EQUAL probe:\n");
      for (i = 0; i < (int)(sizeof cand / sizeof cand[0]); i++) {
         int got = store_probe(8.0f, cand[i].d);
         if (got == 40 * 40 || cand[i].d == 0.0f)
            printf("    probe 0.5 %-10s -> %5d %s\n", cand[i].what, got,
                   got == 40 * 40 ? "<- holds" : "");
      }
   }

   printf("result: %d failed\n", fails);
   return fails != 0;
}
