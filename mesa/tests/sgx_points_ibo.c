/*
 * Copyright © 2026 servidorjarvis1-svg
 * SPDX-License-Identifier: MIT
 */

/*
 * A GL_POINTS draw through a 16-bit index list lost the vertices of some of
 * its entries: dEQP's functional.draw.draw_elements.points.single_attribute
 * (25 points, one 1-pixel point a drawElements, vertices vec2 in a VBO and
 * indices in an IBO) had 5 of its 25 points never rasterized, and which ones
 * followed the index *sequence*: the same indices in ascending order lost
 * none, the list reversed lost 11, a 16-entry prefix of it lost 2, and the
 * DDK's identity list (what glDrawArrays draws with) never lost one.  The
 * vertices are gathered in list order now, and the draw made with that
 * identity list.
 *
 *   sgx_points_ibo   exit 0 when every point of the list draws
 *
 * The geometry is dEQP's: 23 vertices, 25 indices, u_coordScale 2/281.4 so a
 * point lands at window x = 128 + 128 * scale * vx (and y likewise), one
 * 1-pixel point a draw.  Each point's pixel is read back after the draw.
 *
 * zig cc -target x86-linux-gnu.2.36 -isystem <root>/usr/include \
 *   -o sgx_points_ibo sgx_points_ibo.c \
 *   <root>/usr/lib/i386-linux-gnu/libEGL.so.1 \
 *   <root>/usr/lib/i386-linux-gnu/libGLESv2.so.2
 */
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SZ 256
#define SCALE 0.00710732f

/* dEQP's 23 vertices (v0, v14, v15 and v17 are not in its index list) */
static const float verts[23][2] = {
   {0, 0},
   {-73.3226f, 38.1667f},  {86.6951f, 51.1630f},  {-62.8399f, -36.7010f},
   {14.9803f, 51.9526f},   {40.1206f, 100.9110f}, {118.0830f, -82.0560f},
   {-17.0082f, 50.1450f},  {-33.0558f, -96.5134f}, {43.8705f, -53.7136f},
   {-20.8970f, 46.3642f},  {54.2434f, -110.576f}, {111.5630f, 8.12154f},
   {-17.5445f, -102.912f}, {0, 0},                 {0, 0},
   {-47.3448f, -38.6833f}, {0, 0},                 {-9.87717f, -67.9203f},
   {-38.4349f, 3.53838f},  {36.6923f, 73.3389f},  {7.22571f, 15.3334f},
   {119.676f, -21.4852f}};

/* the index list dEQP draws (unsorted, with repeats) */
static const unsigned short indices[25] = {10, 11, 5,  9,  8,  21, 3,  4, 10,
                                           2,  4,  13, 16, 8,  12, 19, 6, 10,
                                           18, 11, 22, 10, 20, 7,  1};

static const char *vs = "attribute highp vec2 a_0;"
                        "uniform highp float u_coordScale;"
                        "varying mediump vec4 v_color;"
                        "void main(void){ gl_PointSize = 1.0;"
                        "  v_color = vec4(1.0);"
                        "  gl_Position = vec4(u_coordScale * a_0.xy, 1.0, 1.0); }";
static const char *fs = "precision mediump float; varying mediump vec4 v_color;"
                        "void main(){ gl_FragColor = v_color; }";

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = glCreateShader(type);

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   return s;
}

static GLuint
program(const char *vsrc, const char *fsrc)
{
   GLuint p = glCreateProgram();

   glAttachShader(p, shader(GL_VERTEX_SHADER, vsrc));
   glAttachShader(p, shader(GL_FRAGMENT_SHADER, fsrc));
   glBindAttribLocation(p, 0, "a_0");
   glLinkProgram(p);
   return p;
}

/* a pixel's green of the point at window (x, y), and whether it is lit */
static int
lit(const unsigned char *px, float cx, float cy)
{
   /* the pixel the centre falls in, as dEQP's reference takes it: its
    * fixed-point position, truncated */
   int x = (int)(cx * 256) >> 8, y = (int)(cy * 256) >> 8;

   return px[4 * (y * SZ + x) + 1] > 100;
}

int
main(void)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint major, minor, n, ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                                   EGL_SURFACE_TYPE,    EGL_PBUFFER_BIT,
                                   EGL_RED_SIZE,        8,
                                   EGL_GREEN_SIZE,      8,
                                   EGL_BLUE_SIZE,       8,
                                   EGL_NONE};
   EGLint pa[] = {EGL_WIDTH, SZ, EGL_HEIGHT, SZ, EGL_NONE};
   EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   EGLConfig c;
   EGLSurface s;
   EGLContext x;
   static unsigned char px[SZ * SZ * 4];
   GLuint p, bo, ib;
   int missing = 0, distinct = 0, seen[25];
   int i;

   if (!eglInitialize(d, &major, &minor) || !eglBindAPI(EGL_OPENGL_ES_API) ||
       !eglChooseConfig(d, ca, &c, 1, &n) || n < 1 ||
       !(s = eglCreatePbufferSurface(d, c, pa)) ||
       !(x = eglCreateContext(d, c, EGL_NO_CONTEXT, xa)) ||
       !eglMakeCurrent(d, s, s, x)) {
      printf("no EGL\n");
      return 2;
   }
   p = program(vs, fs);
   glViewport(0, 0, SZ, SZ);
   glUseProgram(p);
   glUniform1f(glGetUniformLocation(p, "u_coordScale"), SCALE);
   glDisable(GL_DEPTH_TEST);
   glClearColor(0, 0, 0, 1);
   glGenBuffers(1, &bo);
   glBindBuffer(GL_ARRAY_BUFFER, bo);
   glBufferData(GL_ARRAY_BUFFER, sizeof verts, verts, GL_STATIC_DRAW);
   glGenBuffers(1, &ib);
   glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ib);
   glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof indices, indices, GL_STATIC_DRAW);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
   glClear(GL_COLOR_BUFFER_BIT);
   glDrawElements(GL_POINTS, 25, GL_UNSIGNED_SHORT, 0);
   glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
   glBindBuffer(GL_ARRAY_BUFFER, 0);
   glFinish();
   glReadPixels(0, 0, SZ, SZ, GL_RGBA, GL_UNSIGNED_BYTE, px);
   /* every distinct vertex the list names must have its pixel */
   for (i = 0; i < 25; i++)
      seen[i] = 0;
   for (i = 0; i < 25; i++)
      seen[indices[i]] = 1;
   for (i = 0; i < 23; i++) {
      float cx = (SCALE * verts[i][0] * 0.5f + 0.5f) * SZ;
      float cy = (SCALE * verts[i][1] * 0.5f + 0.5f) * SZ;

      if (!seen[i])
         continue;
      distinct++;
      if (!lit(px, cx, cy)) {
         missing++;
         if (missing <= 10)
            printf("  v%d at window (%.3f, %.3f) not drawn\n", i, cx, cy);
      }
   }
   printf("sgx_points_ibo: %d of %d points drawn\n", distinct - missing,
          distinct);
   glDeleteBuffers(1, &bo);
   glDeleteBuffers(1, &ib);
   glDeleteProgram(p);
   return missing ? 1 : 0;
}
