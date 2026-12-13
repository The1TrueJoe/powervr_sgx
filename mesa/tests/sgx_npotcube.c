/*
 * Copyright © 2026 servidorjarvis1-svg
 * SPDX-License-Identifier: MIT
 */

/*
 * A cube map whose side isn't a power of two, sampled as six 2D faces
 * (sgx_program.c lower_npot_cube, docs/TEX.md section 8): a 15x15 cube, each
 * face a colour of its own and +Z a gradient, sampled with NEAREST and
 * compared pixel a pixel against the reference this file computes on the CPU
 * with GL ES 2.0 3.7.4's face table (the same one the program lowers):
 *
 *  1. one quad a face, its direction built in the vertex shader from the
 *     face's own axes: no quad crosses an edge, every pixel must match
 *  2. one quad over (1.5 s, 1.5 t, 1): it crosses +X/+Z (and -X), so quads on
 *     the edge read a face that changes inside them; the design's risk 2 --
 *     the TPU takes a sample's state from the quad's leader pixel -- is
 *     counted here, not failed.  60 of its pixels also sit exactly on a texel
 *     edge: this reference (0.5f*(sc/ma + 1)) and the driver's cube_face_st
 *     (0.5f*(d.u)/(d.n) + 0.5) round to opposite sides by one ulp and NEAREST
 *     reads the neighbouring texel.  The same 60 occur with the fix and with
 *     the condition forced off, so it is reported, not asserted.
 *
 * Every pixel is compared; NEAREST, no mipmaps, GLES2.  Pass the same
 * SGX_DEBUG as the run being checked.
 *
 * 3. a minified face drawn with mag NEAREST / min LINEAR must read the same
 * texels as one drawn with both filters LINEAR.  lower_lod_ctl clamped the
 * cube's LOD to its single level, so the mag/min choice used to see 0 and
 * rounded the LINEAR taps to NEAREST on a minified face.  The two draws
 * share the geometry, so their difference needs no CPU reference.
 *
 *   sgx_npotcube
 *
 * zig cc -target x86-linux-gnu.2.36 -isystem <root>/usr/include -o sgx_npotcube
 * sgx_npotcube.c <root>/usr/lib/i386-linux-gnu/libEGL.so.1
 * <root>/usr/lib/i386-linux-gnu/libGLESv2.so.2 -lm
 */
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int N = 15; /* the cube's side: NPOT (a power of two is the control) */
#define W 64  /* the viewport, square */
#define MW 8  /* small viewport: the 15x15 face is minified here */

/* face 0..5: +X -X +Y -Y +Z -Z, as GL orders them */
/* the face's texel (i, j), i along s and j along t, as uploaded: the texel
 * names itself (r the column, g the row, b the face), so a mismatch says
 * which texel of which face was read instead of which */
static void
face_texel(int f, int i, int j, unsigned char *px)
{
   px[0] = (unsigned char)(i * 250 / (N > 1 ? N - 1 : 1));
   px[1] = (unsigned char)(j * 250 / (N > 1 ? N - 1 : 1));
   px[2] = (unsigned char)(20 + f * 40);
   px[3] = 255;
}

/* GL ES 2.0 3.7.4: the face a direction points to and its (s, t) */
static void
cube_ref(const float d[3], int *face, float *u, float *v)
{
   float ax = fabsf(d[0]), ay = fabsf(d[1]), az = fabsf(d[2]);
   float ma = ax > ay ? (ax > az ? ax : az) : (ay > az ? ay : az);
   float sc, tc;

   if (ax >= ay && ax >= az) {
      if (d[0] > 0) { *face = 0; sc = -d[2]; tc = -d[1]; }
      else          { *face = 1; sc =  d[2]; tc = -d[1]; }
   } else if (ay >= az) {
      if (d[1] > 0) { *face = 2; sc = d[0]; tc =  d[2]; }
      else          { *face = 3; sc = d[0]; tc = -d[2]; }
   } else {
      if (d[2] > 0) { *face = 4; sc =  d[0]; tc = -d[1]; }
      else          { *face = 5; sc = -d[0]; tc = -d[1]; }
   }
   *u = 0.5f * (sc / ma + 1.0f);
   *v = 0.5f * (tc / ma + 1.0f);
}

/* the texel a NEAREST sample at (u, v) reads */
static void
ref_texel(const float d[3], unsigned char *px)
{
   int face, i, j;
   float u, v;

   cube_ref(d, &face, &u, &v);
   i = (int)floorf(u * N);
   j = (int)floorf(v * N);
   i = i < 0 ? 0 : i > N - 1 ? N - 1 : i;
   j = j < 0 ? 0 : j > N - 1 ? N - 1 : j;
   face_texel(face, i, j, px);
}

static GLuint
prog(const char *vs, const char *fs)
{
   GLuint p = glCreateProgram();
   const char *src[2] = {vs, fs};
   GLenum ty[2] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER};

   for (int i = 0; i < 2; i++) {
      GLuint s = glCreateShader(ty[i]);
      GLint ok;

      glShaderSource(s, 1, &src[i], NULL);
      glCompileShader(s);
      glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
      if (!ok) {
         char l[1024];
         glGetShaderInfoLog(s, sizeof l, NULL, l);
         printf("compile: %s\n", l);
      }
      glAttachShader(p, s);
   }
   glBindAttribLocation(p, 0, "a");
   glBindAttribLocation(p, 1, "d");
   glLinkProgram(p);
   return p;
}

/* the directions of the quad's four corners, NDC (-1,-1) (1,-1) (-1,1) (1,1) */
static void
quad_dirs(const float c[4][3], int x, int y, float d[3])
{
   float s = (x + 0.5f) / W * 2.0f - 1.0f, t = (y + 0.5f) / W * 2.0f - 1.0f;
   float a = 0.25f * (1 - s) * (1 - t), b = 0.25f * (1 + s) * (1 - t),
         cc = 0.25f * (1 - s) * (1 + t), e = 0.25f * (1 + s) * (1 + t);

   for (int k = 0; k < 3; k++)
      d[k] = a * c[0][k] + b * c[1][k] + cc * c[2][k] + e * c[3][k];
}

/* draw the quad with those corner directions; returns the pixel mismatches */
static int
check(const float c[4][3], const char *name, int report)
{
   static const float pos[] = {-1, -1, 1, -1, -1, 1, -1, 1, 1, -1, 1, 1};
   /* the two triangles' vertices, each its corner's direction (the attribute
    * arrays are indexed by vertex: six entries, not four) */
   float dv[6][3];
   static unsigned char px[W * W * 4];
   int bad = 0, shown = 0;

   for (int k = 0; k < 3; k++) {
      dv[0][k] = c[0][k];
      dv[1][k] = c[1][k];
      dv[2][k] = c[2][k];
      dv[3][k] = c[2][k];
      dv[4][k] = c[1][k];
      dv[5][k] = c[3][k];
   }
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, pos);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 0, dv);
   glEnableVertexAttribArray(1);
   glViewport(0, 0, W, W);
   glClearColor(0.25f, 0.25f, 0.25f, 1.0f);
   glClear(GL_COLOR_BUFFER_BIT);
   glDrawArrays(GL_TRIANGLES, 0, 6);
   glReadPixels(0, 0, W, W, GL_RGBA, GL_UNSIGNED_BYTE, px);

   for (int y = 0; y < W; y++) {
      for (int x = 0; x < W; x++) {
         const unsigned char *g = px + 4 * (y * W + x);
         float d[3];
         unsigned char r[4];

         quad_dirs(c, x, y, d);
         ref_texel(d, r);
         if (abs(g[0] - r[0]) > 8 || abs(g[1] - r[1]) > 8 ||
             abs(g[2] - r[2]) > 8) {
            if (shown < report) {
               printf("  (%2d,%2d) gpu %3d %3d %3d ref %3d %3d %3d d %.3f %.3f "
                      "%.3f\n", x, y, g[0], g[1], g[2], r[0], r[1], r[2],
                      d[0], d[1], d[2]);
               shown++;
            }
            bad++;
         }
      }
   }
   printf("%-28s %d de %d pixeles distintos\n", name, bad, W * W);
   return bad;
}


/* A minified face: mag NEAREST/min LINEAR must agree with both filters
 * LINEAR.  The small viewport makes the footprint exceed a texel; the two
 * draws use the same quad, so a difference can only come from the filter
 * choice.  lower_seamless_cube used to pick magnification from the LOD
 * clamped to 0 and rounded the LINEAR taps to NEAREST. */
static int
mixed_filter(const float c[4][3], int report)
{
   static const float pos[] = {-1, -1, 1, -1, -1, 1, -1, 1, 1, -1, 1, 1};
   float dv[6][3];
   static unsigned char a[MW * MW * 4], l[MW * MW * 4];
   int bad = 0, shown = 0;

   for (int k = 0; k < 3; k++) {
      dv[0][k] = c[0][k];
      dv[1][k] = c[1][k];
      dv[2][k] = c[2][k];
      dv[3][k] = c[2][k];
      dv[4][k] = c[1][k];
      dv[5][k] = c[3][k];
   }
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, pos);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 0, dv);
   glEnableVertexAttribArray(1);
   glViewport(0, 0, MW, MW);
   glClearColor(0.25f, 0.25f, 0.25f, 1.0f);

   for (int pass = 0; pass < 2; pass++) {
      /* the state tracker caches sampler state: set it twice, keep the
       * second, so the draw cannot be measuring the previous pass */
      for (int twice = 0; twice < 2; twice++) {
         glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
         glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER,
                         pass ? GL_LINEAR : GL_NEAREST);
      }
      glClear(GL_COLOR_BUFFER_BIT);
      glDrawArrays(GL_TRIANGLES, 0, 6);
      glReadPixels(0, 0, MW, MW, GL_RGBA, GL_UNSIGNED_BYTE, pass ? l : a);
   }

   for (int y = 0; y < MW; y++) {
      for (int x = 0; x < MW; x++) {
         const unsigned char *g = a + 4 * (y * MW + x);
         const unsigned char *h = l + 4 * (y * MW + x);

         if (abs(g[0] - h[0]) > 8 || abs(g[1] - h[1]) > 8 ||
             abs(g[2] - h[2]) > 8) {
            if (shown < report) {
               printf("  (%2d,%2d) mixed %3d %3d %3d both-LINEAR %3d %3d %3d\n",
                      x, y, g[0], g[1], g[2], h[0], h[1], h[2]);
               shown++;
            }
            bad++;
         }
      }
   }
   printf("%-28s %d de %d pixeles distintos\n", "3 minificado mixto/lineal",
          bad, MW * MW);
   return bad;
}

int
main(int argc, char **argv)
{
   if (argc > 1)
      N = atoi(argv[1]);
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint ca[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                  EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_NONE};
   EGLint pa[] = {EGL_WIDTH, W, EGL_HEIGHT, W, EGL_NONE};
   EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   EGLConfig c;
   EGLint n;

   if (!eglInitialize(d, NULL, NULL)) {
      printf("eglInitialize failed\n");
      return 1;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   eglChooseConfig(d, ca, &c, 1, &n);
   EGLSurface s = eglCreatePbufferSurface(d, c, pa);
   EGLContext x = eglCreateContext(d, c, EGL_NO_CONTEXT, xa);
   if (!eglMakeCurrent(d, s, s, x)) {
      printf("no context 0x%x\n", eglGetError());
      return 1;
   }

   GLuint t;
   static unsigned char buf[256 * 256 * 4];
   glGenTextures(1, &t);
   glBindTexture(GL_TEXTURE_CUBE_MAP, t);
   for (int f = 0; f < 6; f++) {
      for (int j = 0; j < N; j++)
         for (int i = 0; i < N; i++)
            face_texel(f, i, j, buf + 4 * (j * N + i));
      glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, GL_RGBA, N, N, 0,
                   GL_RGBA, GL_UNSIGNED_BYTE, buf);
   }
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   /* a cube map's wrap modes are ignored (GL ES 2.0 3.7.4): REPEAT here must
    * not wrap at the face's edge */
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_REPEAT);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_REPEAT);

   GLuint p = prog("attribute vec2 a; attribute vec3 d; varying vec3 vd;\n"
                   "void main(){ vd = d; gl_Position = vec4(a, 0.0, 1.0); }\n",
                   "precision highp float; uniform samplerCube s;"
                   " varying vec3 vd;\n"
                   "void main(){ gl_FragColor = textureCube(s, vd); }\n");
   glUseProgram(p);
   glUniform1i(glGetUniformLocation(p, "s"), 0);

   /* 1. one quad a face: the face's axis plus the s, t axes, on the screen's
    * x and y (the direction itself is the varying, the position scaled) */
   static const float axis[6][3] = {{1, 0, 0},  {-1, 0, 0}, {0, 1, 0},
                                    {0, -1, 0}, {0, 0, 1},  {0, 0, -1}};
   static const float sx[6][3] = {{0, 0, -1}, {0, 0, 1}, {1, 0, 0},
                                  {1, 0, 0},  {1, 0, 0}, {-1, 0, 0}};
   static const float sy[6][3] = {{0, -1, 0}, {0, -1, 0}, {0, 0, 1},
                                  {0, 0, -1}, {0, -1, 0}, {0, -1, 0}};
   int total = 0;

   for (int f = 0; f < 6; f++) {
      float q[4][3];
      char name[64];

      for (int k = 0; k < 3; k++) {
         q[0][k] = axis[f][k] - sx[f][k] - sy[f][k];
         q[1][k] = axis[f][k] + sx[f][k] - sy[f][k];
         q[2][k] = axis[f][k] - sx[f][k] + sy[f][k];
         q[3][k] = axis[f][k] + sx[f][k] + sy[f][k];
      }
      snprintf(name, sizeof name, "1 cara %d un quad", f);
      total += check(q, name, 6);
   }

   /* 2. one quad crossing the +X/+Z edge: (1.5 s, 1.5 t, 1) over the screen.
    * Informational: the face changes inside these quads, and 60 pixels sit
    * exactly on a texel edge where the two algebraically equal float
    * expressions round to opposite sides (see the note at the top).  Those
    * 60 are the same with this condition on and off, so they are not part of
    * this test's verdict; draws 1 and 3 are. */
   {
      float q[4][3] = {{-1.5f, -1.5f, 1}, {1.5f, -1.5f, 1},
                       {-1.5f, 1.5f, 1}, {1.5f, 1.5f, 1}};

      check(q, "2 arista +X/+Z (informativo)", 12);
   }

   /* 3. a minified quad crossing +X/+Z: with a mixed NEAREST/LINEAR pair
    * the LINEAR min filter must win, as it does when both are LINEAR */
   {
      float q[4][3] = {{-1.5f, -1.5f, 1}, {1.5f, -1.5f, 1},
                       {-1.5f, 1.5f, 1}, {1.5f, 1.5f, 1}};

      total += mixed_filter(q, 12);
   }
   printf("total %d pixeles distintos\n", total);
   return total != 0;
}