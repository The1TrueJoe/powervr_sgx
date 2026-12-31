/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_stencil544: the stencil test on the SGX544, one case a run, in a 64 x 64 pbuffer with
 * 24-bit depth and 8-bit stencil.
 *
 * GLES2 has no stencil readback, and on the SGX544 the stencil lives within one render (a
 * glReadPixels ends it), so each case reads its stencil as color in the same render: eight
 * additive passes, pass b drawing red (1 << b) / 255 where stencil bit b is set (EQUAL, ref
 * and mask 1 << b), leave red = the stencil value. The cases:
 *
 *   clear      glClearStencil(0x5a): every pixel 0x5a
 *   func       the eight compare functions against a cleared 0x40, ref 0x40 and 0x30:
 *              a pass draws green
 *   ops        the eight zpass ops on 0x81, 0xff and 0x00 (ref 0x33)
 *   depth      sfail, zfail and zpass ops under a LESS depth test
 *   masks      the compare mask and the write mask
 *   twosided   front faces REPLACE 0x11, back faces 0x22 (glStencilFuncSeparate), with
 *              glFrontFace CCW and CW
 *   maskclear  glStencilMask(0x0f) and a clear of 0xff over 0x50: 0x5f
 *   order      a stencil clear, then a color and a depth clear, each its own glClear
 *   midclear   a draw writing depth and stencil, then a color and depth clear: the stencil stays
 *   cmask      glColorMask(0, 0, 0, 0): a draw leaves the color
 *   cmaskp     glColorMask(1, 0, 1, 0) of yellow over blue: red, no green or blue, alpha kept
 *   cmaskb     the same mask with ONE, ONE blending: red and blue add, green and alpha kept
 *
 * Prints each wrong region and one RESULT line; exit 0 when every pixel is right and no GL
 * error was raised.
 *
 * Build (armhf, musl):
 *   zig cc -target arm-linux-musleabihf -mcpu=cortex_a8 -O2 \
 *     -I<mesa armhf install>/usr/include mesa/tests/sgx_stencil544.c \
 *     -L<mesa armhf install>/usr/lib -lEGL -lGLESv2 -o sgx_stencil544
 * Run with EGL_PLATFORM=surfaceless:
 *   sgx_stencil544 CASE
 */

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* EGL_PLATFORM_SURFACELESS_MESA */
#define STC_EGL_PLATFORM_SURFACELESS 0x31DD
#define STC_SIZE_PX      64
#define STC_CHANNELS     4
#define STC_STENCIL_BITS 8
#define STC_DEPTH_BITS   24
#define STC_STRIPS       8                        /* the cases' columns */
#define STC_STRIP_PX     (STC_SIZE_PX / STC_STRIPS)
#define STC_BORDER_PX    1                        /* region edges not checked */
#define STC_REGIONS_MAX  32
#define STC_TOL          1                        /* per channel, of 255 */
/* cmaskb: the tile 0.25, 0.5, 0.375 plus 0.25 in red and blue (bytes 64, 128, 96, then 128, 160) */
#define STC_BLEND_DST_R  0.25f
#define STC_BLEND_DST_G  0.5f
#define STC_BLEND_DST_B  0.375f
#define STC_BLEND_SRC    0.25f
#define STC_BLEND_SUM_R  0x80
#define STC_BLEND_KEPT_G 0x80
#define STC_BLEND_SUM_B  0xa0
#define STC_FULL         0xff
#define STC_RED          0
#define STC_GREEN        1
#define STC_BLUE         2
#define STC_ALPHA        3
#define STC_ATTR_POS     0
#define STC_POS_COMPS    3
#define STC_QUAD_VERTS   6
/* window depth 0.0 and 0.9 as NDC z, and the depth clear between them */
#define STC_Z_NEAR       (-1.0f)
#define STC_Z_FAR        0.8f
#define STC_DEPTH_CLEAR  0.5f

static const char *vs_src =
   "attribute vec3 a_pos;\n"
   "void main() { gl_Position = vec4(a_pos, 1.0); }\n";
static const char *fs_src =
   "precision mediump float;\n"
   "uniform vec4 u_col;\n"
   "void main() { gl_FragColor = u_col; }\n";

static GLint u_col;

/* what a region of the target must read: one channel's value */
struct region {
   unsigned x0, y0, x1, y1;
   unsigned channel;
   unsigned want;
   const char *what;
};

static struct region regions[STC_REGIONS_MAX];
static unsigned n_regions;

static void
expect(unsigned x0, unsigned y0, unsigned x1, unsigned y1, unsigned channel, unsigned want,
       const char *what)
{
   if (n_regions < STC_REGIONS_MAX)
      regions[n_regions++] = (struct region){x0, y0, x1, y1, channel, want, what};
}

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = glCreateShader(type);
   GLint ok = 0;

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      char log[512];

      glGetShaderInfoLog(s, sizeof(log), NULL, log);
      fprintf(stderr, "sgx_stencil544: shader: %s\n", log);
      exit(1);
   }
   return s;
}

static float
ndc(unsigned px)
{
   return 2.0f * (float)px / STC_SIZE_PX - 1.0f;
}

/* a rectangle of pixels (y up, GL's window coordinates) at NDC z, its two triangles wound
 * counter-clockwise (ccw) or clockwise in window coordinates */
static void
rect(unsigned x0, unsigned y0, unsigned x1, unsigned y1, float z, int ccw)
{
   float a = ndc(x0), b = ndc(y0), c = ndc(x1), d = ndc(y1);
   float v[STC_QUAD_VERTS][STC_POS_COMPS] = {
      {a, b, z}, {c, b, z}, {c, d, z}, {a, b, z}, {c, d, z}, {a, d, z},
   };

   if (!ccw) {
      /* each triangle's second and third vertices swapped */
      for (unsigned t = 0; t < 2; t++) {
         float s[STC_POS_COMPS];

         memcpy(s, v[3 * t + 1], sizeof(s));
         memcpy(v[3 * t + 1], v[3 * t + 2], sizeof(s));
         memcpy(v[3 * t + 2], s, sizeof(s));
      }
   }
   glVertexAttribPointer(STC_ATTR_POS, STC_POS_COMPS, GL_FLOAT, GL_FALSE, 0, v);
   glDrawArrays(GL_TRIANGLES, 0, STC_QUAD_VERTS);
}

static void
color(float r, float g, float b, float a)
{
   glUniform4f(u_col, r, g, b, a);
}

/* the stencil as red: eight additive passes, bit b's where it is set */
static void
dump_stencil(void)
{
   glDisable(GL_DEPTH_TEST);
   glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
   glStencilMask(0);
   glEnable(GL_STENCIL_TEST);
   glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
   glEnable(GL_BLEND);
   glBlendFunc(GL_ONE, GL_ONE);
   for (unsigned b = 0; b < STC_STENCIL_BITS; b++) {
      glStencilFunc(GL_EQUAL, 1 << b, 1 << b);
      color((float)(1u << b) / STC_FULL, 0, 0, 0);
      rect(0, 0, STC_SIZE_PX, STC_SIZE_PX, 0, 1);
   }
   glDisable(GL_BLEND);
   glStencilMask(STC_FULL);
}

static void
clear_all(unsigned stencil)
{
   glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
   glStencilMask(STC_FULL);
   glDepthMask(GL_TRUE);
   glClearColor(0, 0, 0, 0);
   glClearDepthf(STC_DEPTH_CLEAR);
   glClearStencil((GLint)stencil);
   glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
}

/* the stencil of every pixel of a strip */
static void
expect_strip(unsigned k, unsigned y0, unsigned y1, unsigned want, const char *what)
{
   expect(k * STC_STRIP_PX, y0, (k + 1) * STC_STRIP_PX, y1, STC_RED, want, what);
}

static int
run_case(const char *name)
{
   static const GLenum funcs[STC_STRIPS] = {GL_NEVER, GL_LESS, GL_EQUAL, GL_LEQUAL,
                                            GL_GREATER, GL_NOTEQUAL, GL_GEQUAL, GL_ALWAYS};
   static const GLenum ops[STC_STRIPS] = {GL_KEEP, GL_ZERO, GL_REPLACE, GL_INCR,
                                          GL_DECR, GL_INVERT, GL_INCR_WRAP, GL_DECR_WRAP};
   const unsigned third = STC_SIZE_PX / 3, half = STC_SIZE_PX / 2;

   if (!strcmp(name, "clear")) {
      clear_all(0x5a);
      dump_stencil();
      expect(0, 0, STC_SIZE_PX, STC_SIZE_PX, STC_RED, 0x5a, "cleared 0x5a");
   } else if (!strcmp(name, "func")) {
      /* stencil 0x40; top row ref 0x40, bottom ref 0x30: ref OP stencil */
      static const unsigned pass40[STC_STRIPS] = {0, 0, 1, 1, 0, 0, 1, 1};
      static const unsigned pass30[STC_STRIPS] = {0, 1, 0, 1, 0, 1, 0, 1};

      clear_all(0x40);
      glEnable(GL_STENCIL_TEST);
      glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
      color(0, 1, 0, 1);
      for (unsigned k = 0; k < STC_STRIPS; k++) {
         glStencilFunc(funcs[k], 0x40, STC_FULL);
         rect(k * STC_STRIP_PX, half, (k + 1) * STC_STRIP_PX, STC_SIZE_PX, 0, 1);
         glStencilFunc(funcs[k], 0x30, STC_FULL);
         rect(k * STC_STRIP_PX, 0, (k + 1) * STC_STRIP_PX, half, 0, 1);
         expect(k * STC_STRIP_PX, half, (k + 1) * STC_STRIP_PX, STC_SIZE_PX, STC_GREEN,
                pass40[k] ? STC_FULL : 0, "func, ref 0x40");
         expect(k * STC_STRIP_PX, 0, (k + 1) * STC_STRIP_PX, half, STC_GREEN,
                pass30[k] ? STC_FULL : 0, "func, ref 0x30");
      }
   } else if (!strcmp(name, "ops")) {
      static const unsigned want81[STC_STRIPS] = {0x81, 0, 0x33, 0x82, 0x80, 0x7e, 0x82, 0x80};
      static const unsigned wantff[STC_STRIPS] = {0xff, 0, 0x33, 0xff, 0xfe, 0x00, 0x00, 0xfe};
      static const unsigned want00[STC_STRIPS] = {0x00, 0, 0x33, 0x01, 0x00, 0xff, 0x01, 0xff};

      clear_all(0x81);
      glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
      glEnable(GL_STENCIL_TEST);
      /* the middle row 0xff, the bottom 0x00 */
      glStencilFunc(GL_ALWAYS, 0xff, STC_FULL);
      glStencilOp(GL_REPLACE, GL_REPLACE, GL_REPLACE);
      rect(0, third, STC_SIZE_PX, 2 * third, 0, 1);
      glStencilFunc(GL_ALWAYS, 0x00, STC_FULL);
      rect(0, 0, STC_SIZE_PX, third, 0, 1);
      glStencilFunc(GL_ALWAYS, 0x33, STC_FULL);
      for (unsigned k = 0; k < STC_STRIPS; k++) {
         glStencilOp(GL_KEEP, GL_KEEP, ops[k]);
         rect(k * STC_STRIP_PX, 0, (k + 1) * STC_STRIP_PX, STC_SIZE_PX, 0, 1);
         expect_strip(k, 2 * third, STC_SIZE_PX, want81[k], "zpass op on 0x81");
         expect_strip(k, third, 2 * third, wantff[k], "zpass op on 0xff");
         expect_strip(k, 0, third, want00[k], "zpass op on 0x00");
      }
      dump_stencil();
   } else if (!strcmp(name, "depth")) {
      /* stencil 0x10, depth 0.5, LESS: sfail INCR, zfail DECR, zpass INVERT */
      clear_all(0x10);
      glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
      glEnable(GL_STENCIL_TEST);
      glEnable(GL_DEPTH_TEST);
      glDepthFunc(GL_LESS);
      glDepthMask(GL_FALSE);
      glStencilOp(GL_INCR, GL_DECR, GL_INVERT);
      glStencilFunc(GL_NEVER, 0x10, STC_FULL);
      rect(0 * STC_STRIP_PX, 0, 1 * STC_STRIP_PX, STC_SIZE_PX, STC_Z_NEAR, 1);
      glStencilFunc(GL_ALWAYS, 0x10, STC_FULL);
      rect(1 * STC_STRIP_PX, 0, 2 * STC_STRIP_PX, STC_SIZE_PX, STC_Z_FAR, 1);
      rect(2 * STC_STRIP_PX, 0, 3 * STC_STRIP_PX, STC_SIZE_PX, STC_Z_NEAR, 1);
      glStencilFunc(GL_EQUAL, 0x10, STC_FULL);
      rect(3 * STC_STRIP_PX, 0, 4 * STC_STRIP_PX, STC_SIZE_PX, STC_Z_FAR, 1);
      rect(4 * STC_STRIP_PX, 0, 5 * STC_STRIP_PX, STC_SIZE_PX, STC_Z_NEAR, 1);
      glStencilFunc(GL_NOTEQUAL, 0x10, STC_FULL);
      rect(5 * STC_STRIP_PX, 0, 6 * STC_STRIP_PX, STC_SIZE_PX, STC_Z_FAR, 1);
      expect_strip(0, 0, STC_SIZE_PX, 0x11, "sfail INCR");
      expect_strip(1, 0, STC_SIZE_PX, 0x0f, "zfail DECR");
      expect_strip(2, 0, STC_SIZE_PX, 0xef, "zpass INVERT");
      expect_strip(3, 0, STC_SIZE_PX, 0x0f, "EQUAL, zfail DECR");
      expect_strip(4, 0, STC_SIZE_PX, 0xef, "EQUAL, zpass INVERT");
      expect_strip(5, 0, STC_SIZE_PX, 0x11, "NOTEQUAL, sfail INCR over zfail");
      expect_strip(6, 0, STC_SIZE_PX, 0x10, "not drawn");
      dump_stencil();
   } else if (!strcmp(name, "masks")) {
      clear_all(0x5a);
      glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
      glEnable(GL_STENCIL_TEST);
      glStencilOp(GL_KEEP, GL_KEEP, GL_INCR);
      glStencilFunc(GL_EQUAL, 0x0a, 0x0f);
      rect(0 * STC_STRIP_PX, 0, 1 * STC_STRIP_PX, STC_SIZE_PX, 0, 1);
      glStencilFunc(GL_EQUAL, 0x5a, 0xf0);
      rect(1 * STC_STRIP_PX, 0, 2 * STC_STRIP_PX, STC_SIZE_PX, 0, 1);
      glStencilFunc(GL_EQUAL, 0x0b, 0x0f);
      rect(2 * STC_STRIP_PX, 0, 3 * STC_STRIP_PX, STC_SIZE_PX, 0, 1);
      glStencilFunc(GL_ALWAYS, 0xa5, STC_FULL);
      glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
      glStencilMask(0x0f);
      rect(3 * STC_STRIP_PX, 0, 4 * STC_STRIP_PX, STC_SIZE_PX, 0, 1);
      glStencilOp(GL_KEEP, GL_KEEP, GL_INVERT);
      glStencilMask(0xf0);
      rect(4 * STC_STRIP_PX, 0, 5 * STC_STRIP_PX, STC_SIZE_PX, 0, 1);
      glStencilMask(STC_FULL);
      expect_strip(0, 0, STC_SIZE_PX, 0x5b, "compare mask 0x0f, pass");
      expect_strip(1, 0, STC_SIZE_PX, 0x5b, "compare mask 0xf0, pass");
      expect_strip(2, 0, STC_SIZE_PX, 0x5a, "compare mask 0x0f, fail");
      expect_strip(3, 0, STC_SIZE_PX, 0x55, "write mask 0x0f, REPLACE 0xa5");
      expect_strip(4, 0, STC_SIZE_PX, 0xaa, "write mask 0xf0, INVERT");
      dump_stencil();
   } else if (!strcmp(name, "twosided")) {
      clear_all(0);
      glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
      glEnable(GL_STENCIL_TEST);
      glStencilOpSeparate(GL_FRONT_AND_BACK, GL_KEEP, GL_KEEP, GL_REPLACE);
      glStencilFuncSeparate(GL_FRONT, GL_ALWAYS, 0x11, STC_FULL);
      glStencilFuncSeparate(GL_BACK, GL_ALWAYS, 0x22, STC_FULL);
      /* top: front CCW; bottom: front CW. Left counter-clockwise, right clockwise */
      glFrontFace(GL_CCW);
      rect(0, half, half, STC_SIZE_PX, 0, 1);
      rect(half, half, STC_SIZE_PX, STC_SIZE_PX, 0, 0);
      glFrontFace(GL_CW);
      rect(0, 0, half, half, 0, 1);
      rect(half, 0, STC_SIZE_PX, half, 0, 0);
      glFrontFace(GL_CCW);
      expect(0, half, half, STC_SIZE_PX, STC_RED, 0x11, "CCW, front CCW");
      expect(half, half, STC_SIZE_PX, STC_SIZE_PX, STC_RED, 0x22, "CW, front CCW");
      expect(0, 0, half, half, STC_RED, 0x22, "CCW, front CW");
      expect(half, 0, STC_SIZE_PX, half, STC_RED, 0x11, "CW, front CW");
      dump_stencil();
   } else if (!strcmp(name, "maskclear")) {
      clear_all(0x50);
      glStencilMask(0x0f);
      glClearStencil(0xff);
      glClear(GL_STENCIL_BUFFER_BIT);
      glStencilMask(STC_FULL);
      dump_stencil();
      expect(0, 0, STC_SIZE_PX, STC_SIZE_PX, STC_RED, 0x5f, "masked clear 0x0f of 0xff over 0x50");
   } else if (!strcmp(name, "order")) {
      glStencilMask(STC_FULL);
      glClearStencil(0x3c);
      glClear(GL_STENCIL_BUFFER_BIT);
      glClearColor(0, 0, 0, 0);
      glClear(GL_COLOR_BUFFER_BIT);
      glClearDepthf(STC_DEPTH_CLEAR);
      glClear(GL_DEPTH_BUFFER_BIT);
      dump_stencil();
      expect(0, 0, STC_SIZE_PX, STC_SIZE_PX, STC_RED, 0x3c, "stencil, then color and depth clears");
   } else if (!strcmp(name, "midclear")) {
      glStencilMask(STC_FULL);
      glClearStencil(0x3c);
      glClear(GL_STENCIL_BUFFER_BIT);
      glEnable(GL_DEPTH_TEST);
      glDepthFunc(GL_ALWAYS);
      glEnable(GL_STENCIL_TEST);
      glStencilFunc(GL_ALWAYS, 0x5a, STC_FULL);
      glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
      color(0, 1, 0, 1);
      rect(0, 0, STC_SIZE_PX / 2, STC_SIZE_PX, 0, 1);
      glDisable(GL_STENCIL_TEST);
      glDisable(GL_DEPTH_TEST);
      glClearColor(0, 0, 0, 0);
      glClearDepthf(STC_DEPTH_CLEAR);
      glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
      dump_stencil();
      expect(0, 0, STC_SIZE_PX / 2, STC_SIZE_PX, STC_RED, 0x5a, "a draw's stencil, then a clear");
      expect(STC_SIZE_PX / 2, 0, STC_SIZE_PX, STC_SIZE_PX, STC_RED, 0x3c,
             "the stencil clear, then a clear");
   } else if (!strcmp(name, "cmask")) {
      glClearColor(0, 0, 1, 1);
      glClear(GL_COLOR_BUFFER_BIT);
      glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
      color(0, 1, 0, 1);
      rect(0, 0, STC_SIZE_PX, STC_SIZE_PX, 0, 1);
      glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
      expect(0, 0, STC_SIZE_PX, STC_SIZE_PX, STC_GREEN, 0, "color mask 0: green");
      expect(0, 0, STC_SIZE_PX, STC_SIZE_PX, STC_BLUE, STC_FULL, "color mask 0: blue");
   } else if (!strcmp(name, "cmaskp")) {
      glClearColor(0, 0, 1, 1);
      glClear(GL_COLOR_BUFFER_BIT);
      glColorMask(GL_TRUE, GL_FALSE, GL_TRUE, GL_FALSE);
      color(1, 1, 0, 0);
      rect(0, 0, STC_SIZE_PX, STC_SIZE_PX, 0, 1);
      glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
      expect(0, 0, STC_SIZE_PX, STC_SIZE_PX, STC_RED, STC_FULL, "color mask R_B_: red");
      expect(0, 0, STC_SIZE_PX, STC_SIZE_PX, STC_GREEN, 0, "color mask R_B_: green");
      expect(0, 0, STC_SIZE_PX, STC_SIZE_PX, STC_BLUE, 0, "color mask R_B_: blue");
      expect(0, 0, STC_SIZE_PX, STC_SIZE_PX, STC_ALPHA, STC_FULL, "color mask R_B_: alpha");
   } else if (!strcmp(name, "cmaskb")) {
      glClearColor(STC_BLEND_DST_R, STC_BLEND_DST_G, STC_BLEND_DST_B, 1);
      glClear(GL_COLOR_BUFFER_BIT);
      glEnable(GL_BLEND);
      glBlendFunc(GL_ONE, GL_ONE);
      glColorMask(GL_TRUE, GL_FALSE, GL_TRUE, GL_FALSE);
      color(STC_BLEND_SRC, STC_BLEND_SRC, STC_BLEND_SRC, STC_BLEND_SRC);
      rect(0, 0, STC_SIZE_PX, STC_SIZE_PX, 0, 1);
      glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
      glDisable(GL_BLEND);
      expect(0, 0, STC_SIZE_PX, STC_SIZE_PX, STC_RED, STC_BLEND_SUM_R, "blend, mask R_B_: red");
      expect(0, 0, STC_SIZE_PX, STC_SIZE_PX, STC_GREEN, STC_BLEND_KEPT_G, "blend, mask R_B_: green");
      expect(0, 0, STC_SIZE_PX, STC_SIZE_PX, STC_BLUE, STC_BLEND_SUM_B, "blend, mask R_B_: blue");
      expect(0, 0, STC_SIZE_PX, STC_SIZE_PX, STC_ALPHA, STC_FULL, "blend, mask R_B_: alpha");
   } else {
      fprintf(stderr, "sgx_stencil544: unknown case %s\n", name);
      return -1;
   }
   return 0;
}

int
main(int argc, char **argv)
{
   const char *name = argc > 1 ? argv[1] : "clear";
   PFNEGLGETPLATFORMDISPLAYEXTPROC gpd =
      (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
   EGLDisplay dpy = gpd ? gpd(STC_EGL_PLATFORM_SURFACELESS, EGL_DEFAULT_DISPLAY, NULL)
                        : eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint major, minor, nc = 0;
   EGLConfig cfg;
   static const EGLint cattr[] = {
      EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
      EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
      EGL_DEPTH_SIZE, STC_DEPTH_BITS, EGL_STENCIL_SIZE, STC_STENCIL_BITS, EGL_NONE,
   };
   static const EGLint sattr[] = {EGL_WIDTH, STC_SIZE_PX, EGL_HEIGHT, STC_SIZE_PX, EGL_NONE};
   static const EGLint xattr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};

   if (!dpy || !eglInitialize(dpy, &major, &minor) ||
       !eglChooseConfig(dpy, cattr, &cfg, 1, &nc) || !nc) {
      fprintf(stderr, "sgx_stencil544: no EGL display or config\n");
      return 1;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   EGLSurface surf = eglCreatePbufferSurface(dpy, cfg, sattr);
   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xattr);

   if (!surf || !ctx || !eglMakeCurrent(dpy, surf, surf, ctx)) {
      fprintf(stderr, "sgx_stencil544: no context\n");
      return 1;
   }
   GLint sbits = 0;

   glGetIntegerv(GL_STENCIL_BITS, &sbits);
   GLuint prog = glCreateProgram();
   glAttachShader(prog, shader(GL_VERTEX_SHADER, vs_src));
   glAttachShader(prog, shader(GL_FRAGMENT_SHADER, fs_src));
   glBindAttribLocation(prog, STC_ATTR_POS, "a_pos");
   glLinkProgram(prog);
   glUseProgram(prog);
   u_col = glGetUniformLocation(prog, "u_col");
   glEnableVertexAttribArray(STC_ATTR_POS);
   glViewport(0, 0, STC_SIZE_PX, STC_SIZE_PX);
   if (run_case(name))
      return 1;

   unsigned char px[STC_SIZE_PX * STC_SIZE_PX * STC_CHANNELS];

   glReadPixels(0, 0, STC_SIZE_PX, STC_SIZE_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);
   GLenum err = glGetError();
   unsigned wrong = 0, checked = 0;

   for (unsigned r = 0; r < n_regions; r++) {
      const struct region *g = &regions[r];
      unsigned bad = 0, first = 0, fx = 0, fy = 0;

      for (unsigned y = g->y0 + STC_BORDER_PX; y + STC_BORDER_PX < g->y1; y++)
         for (unsigned x = g->x0 + STC_BORDER_PX; x + STC_BORDER_PX < g->x1; x++) {
            unsigned v = px[(y * STC_SIZE_PX + x) * STC_CHANNELS + g->channel];

            checked++;
            if (abs((int)v - (int)g->want) > STC_TOL) {
               if (!bad)
                  first = v, fx = x, fy = y;
               bad++;
            }
         }
      if (bad)
         printf("sgx_stencil544: %s (%u,%u-%u,%u) channel %u: %u pixels wrong, first (%u,%u) "
                "0x%02x, want 0x%02x\n",
                g->what, g->x0, g->y0, g->x1, g->y1, g->channel, bad, fx, fy, first, g->want);
      wrong += bad;
   }
   printf("RESULT test=stencil544 case=%s stencil_bits=%d checked=%u wrong=%u gl_error=0x%x "
          "ok=%s\n",
          name, sbits, checked, wrong, err, !wrong && err == GL_NO_ERROR ? "yes" : "no");
   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglDestroyContext(dpy, ctx);
   eglDestroySurface(dpy, surf);
   eglTerminate(dpy);
   return !wrong && err == GL_NO_ERROR ? 0 : 1;
}
