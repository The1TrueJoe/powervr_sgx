/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_clip544: one triangle given in clip coordinates, drawn red over a blue clear in a
 * 256 x 256 pbuffer and checked pixel by pixel against the triangle clipped on the CPU (in
 * double: the six planes of the clip volume, then the divide and the viewport). It probes how
 * the SGX544's TA clips vertices far outside the clip volume (dEQP-GLES2's
 * clipping.triangle_vertex puts them 20,000-30,000 times out), past z, and near w = 0.
 *
 *   sgx_clip544 [vp=X,Y,W,H:]x0,y0,z0,w0/x1,y1,z1,w1/x2,y2,z2,w2 ...
 *
 * Each argument is one run (a fresh clear, one draw, a read-back). A pixel whose center is
 * more than CLIP_EDGE_TOL_PX from every edge of the clipped polygon must be red; one more
 * than that outside any edge must be blue; the rest are not checked. Prints the counts, a
 * map of the target (one character a CLIP_MAP_CELL_X x CLIP_MAP_CELL_Y cell, row 0 at the
 * top of the image: '#' red as expected, '.' blue as expected, 'M' red missing, 'X' red
 * extra, '/' both kinds), and one RESULT line per run; exit 0 when every run is right.
 *
 * Build (armhf, musl):
 *   zig cc -target arm-linux-musleabihf -mcpu=cortex_a8 -O2 \
 *     -I<mesa armhf install>/usr/include mesa/tests/sgx_clip544.c \
 *     -L<mesa armhf install>/usr/lib -lEGL -lGLESv2 -lm -o sgx_clip544
 * Run with EGL_PLATFORM=surfaceless.
 */

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* EGL_PLATFORM_SURFACELESS_MESA */
#define CLIP_EGL_PLATFORM_SURFACELESS 0x31DD
#define CLIP_SIZE_PX      256
#define CLIP_CHANNELS     4
#define CLIP_RED          0
#define CLIP_BLUE         2
#define CLIP_HALF_BYTE    0x80
#define CLIP_ATTR_POS     0
#define CLIP_POS_COMPS    4
#define CLIP_TRI_VERTS    3
#define CLIP_VP_FIELDS    4
/* the clipped polygon: a triangle cut by six planes has at most 3 + 6 vertices */
#define CLIP_PLANES       6
#define CLIP_POLY_MAX     (CLIP_TRI_VERTS + CLIP_PLANES)
/* pixels this close to an edge (in pixels, from the center) are not checked */
#define CLIP_EDGE_TOL_PX  1.0
#define CLIP_MAP_CELL_X   4
#define CLIP_MAP_CELL_Y   8
#define CLIP_PIXEL_CENTRE 0.5

static const char *vs_src =
   "attribute vec4 a_pos;\n"
   "void main() { gl_Position = a_pos; }\n";
static const char *fs_src =
   "precision mediump float;\n"
   "void main() { gl_FragColor = vec4(1.0, 0.0, 0.0, 1.0); }\n";

struct v4 {
   double c[CLIP_POS_COMPS];
};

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
      fprintf(stderr, "sgx_clip544: shader: %s\n", log);
      exit(1);
   }
   return s;
}

/* plane p's distance: w + x, w - x, w + y, w - y, w + z, w - z (inside when >= 0) */
static double
plane_dist(const struct v4 *v, unsigned p)
{
   double s = (p & 1) ? -1.0 : 1.0;

   return v->c[3] + s * v->c[p / 2];
}

/* Sutherland-Hodgman over the six planes; returns the vertex count */
static unsigned
clip_poly(struct v4 *poly, unsigned n)
{
   struct v4 out[CLIP_POLY_MAX * 2];

   for (unsigned p = 0; p < CLIP_PLANES && n; p++) {
      unsigned m = 0;

      for (unsigned i = 0; i < n; i++) {
         const struct v4 *a = &poly[i], *b = &poly[(i + 1) % n];
         double da = plane_dist(a, p), db = plane_dist(b, p);

         if (da >= 0)
            out[m++] = *a;
         if ((da >= 0) != (db >= 0)) {
            double t = da / (da - db);

            for (unsigned k = 0; k < CLIP_POS_COMPS; k++)
               out[m].c[k] = a->c[k] + t * (b->c[k] - a->c[k]);
            m++;
         }
      }
      n = m < CLIP_POLY_MAX ? m : CLIP_POLY_MAX;
      memcpy(poly, out, n * sizeof(*poly));
   }
   return n;
}

static int
run(const char *arg)
{
   int vp[CLIP_VP_FIELDS] = {0, 0, CLIP_SIZE_PX, CLIP_SIZE_PX};
   const char *s = arg;
   float attr[CLIP_TRI_VERTS][CLIP_POS_COMPS];
   struct v4 poly[CLIP_POLY_MAX];

   if (!strncmp(s, "vp=", 3)) {
      if (sscanf(s + 3, "%d,%d,%d,%d", &vp[0], &vp[1], &vp[2], &vp[3]) != CLIP_VP_FIELDS ||
          !(s = strchr(s, ':'))) {
         fprintf(stderr, "sgx_clip544: bad viewport in %s\n", arg);
         return 1;
      }
      s++;
   }
   for (unsigned i = 0; i < CLIP_TRI_VERTS; i++) {
      if (sscanf(s, "%f,%f,%f,%f", &attr[i][0], &attr[i][1], &attr[i][2], &attr[i][3]) !=
          CLIP_POS_COMPS) {
         fprintf(stderr, "sgx_clip544: bad vertex %u in %s\n", i, arg);
         return 1;
      }
      for (unsigned k = 0; k < CLIP_POS_COMPS; k++)
         poly[i].c[k] = attr[i][k];
      s = strchr(s, '/');
      if (i + 1 < CLIP_TRI_VERTS && !s++) {
         fprintf(stderr, "sgx_clip544: three vertices wanted in %s\n", arg);
         return 1;
      }
   }

   /* the draw */
   glViewport(0, 0, CLIP_SIZE_PX, CLIP_SIZE_PX);
   glClearColor(0.0f, 0.0f, 1.0f, 1.0f);
   glClear(GL_COLOR_BUFFER_BIT);
   glViewport(vp[0], vp[1], vp[2], vp[3]);
   glVertexAttribPointer(CLIP_ATTR_POS, CLIP_POS_COMPS, GL_FLOAT, GL_FALSE, 0, attr);
   glDrawArrays(GL_TRIANGLES, 0, CLIP_TRI_VERTS);

   static unsigned char px[CLIP_SIZE_PX * CLIP_SIZE_PX * CLIP_CHANNELS];

   glReadPixels(0, 0, CLIP_SIZE_PX, CLIP_SIZE_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);
   GLenum err = glGetError();

   /* the expected polygon in window coordinates */
   unsigned n = clip_poly(poly, CLIP_TRI_VERTS);
   double wx[CLIP_POLY_MAX], wy[CLIP_POLY_MAX], area = 0;

   for (unsigned i = 0; i < n; i++) {
      double rw = 1.0 / poly[i].c[3];

      wx[i] = vp[0] + (poly[i].c[0] * rw + 1.0) * vp[2] / 2.0;
      wy[i] = vp[1] + (poly[i].c[1] * rw + 1.0) * vp[3] / 2.0;
   }
   for (unsigned i = 0; i < n; i++)
      area += wx[i] * wy[(i + 1) % n] - wx[(i + 1) % n] * wy[i];
   double sgn = area < 0 ? -1.0 : 1.0;

   unsigned want_in = 0, got_in = 0, missing = 0, extra = 0, other = 0;
   static char map[CLIP_SIZE_PX / CLIP_MAP_CELL_Y][CLIP_SIZE_PX / CLIP_MAP_CELL_X];

   memset(map, '.', sizeof(map));
   for (unsigned y = 0; y < CLIP_SIZE_PX; y++)
      for (unsigned x = 0; x < CLIP_SIZE_PX; x++) {
         const unsigned char *p = &px[(y * CLIP_SIZE_PX + x) * CLIP_CHANNELS];
         int red = p[CLIP_RED] >= CLIP_HALF_BYTE && p[CLIP_BLUE] < CLIP_HALF_BYTE;
         int blue = p[CLIP_BLUE] >= CLIP_HALF_BYTE && p[CLIP_RED] < CLIP_HALF_BYTE;
         double cx = x + CLIP_PIXEL_CENTRE, cy = y + CLIP_PIXEL_CENTRE, dmin = HUGE_VAL;

         for (unsigned i = 0; i < n && fabs(area) > 0; i++) {
            unsigned j = (i + 1) % n;
            double ex = wx[j] - wx[i], ey = wy[j] - wy[i], len = hypot(ex, ey);
            double d = len > 0 ? sgn * (ex * (cy - wy[i]) - ey * (cx - wx[i])) / len : HUGE_VAL;

            dmin = d < dmin ? d : dmin;
         }
         if (n < CLIP_TRI_VERTS || !(fabs(area) > 0))
            dmin = -HUGE_VAL;
         got_in += red;
         if (!red && !blue)
            other++;
         char *m = &map[(CLIP_SIZE_PX - 1 - y) / CLIP_MAP_CELL_Y][x / CLIP_MAP_CELL_X];

         if (dmin > CLIP_EDGE_TOL_PX) {
            want_in++;
            if (!red) {
               missing++;
               *m = *m == 'X' || *m == '/' ? '/' : 'M';
            } else if (*m == '.')
               *m = '#';
         } else if (dmin < -CLIP_EDGE_TOL_PX && red) {
            extra++;
            *m = *m == 'M' || *m == '/' ? '/' : 'X';
         } else if (red && *m == '.')
            *m = '#';
      }
   printf("-- %s\n", arg);
   printf("clipped polygon: %u vertices, area %.1f px:", n, fabs(area) / 2);
   for (unsigned i = 0; i < n; i++)
      printf(" (%.2f,%.2f)", wx[i], wy[i]);
   printf("\n");
   if (missing || extra)
      for (unsigned r = 0; r < CLIP_SIZE_PX / CLIP_MAP_CELL_Y; r++)
         printf("  %.*s\n", CLIP_SIZE_PX / CLIP_MAP_CELL_X, map[r]);
   printf("RESULT test=clip544 want_in=%u red=%u missing=%u extra=%u neither=%u gl_error=0x%x "
          "ok=%s\n",
          want_in, got_in, missing, extra, other, err,
          !missing && !extra && err == GL_NO_ERROR ? "yes" : "no");
   return missing || extra || err != GL_NO_ERROR;
}

int
main(int argc, char **argv)
{
   PFNEGLGETPLATFORMDISPLAYEXTPROC gpd =
      (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
   EGLDisplay dpy = gpd ? gpd(CLIP_EGL_PLATFORM_SURFACELESS, EGL_DEFAULT_DISPLAY, NULL)
                        : eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint major, minor, nc = 0;
   EGLConfig cfg;
   static const EGLint cattr[] = {
      EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
      EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE,
   };
   static const EGLint sattr[] = {EGL_WIDTH, CLIP_SIZE_PX, EGL_HEIGHT, CLIP_SIZE_PX, EGL_NONE};
   static const EGLint xattr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};

   if (argc < 2) {
      fprintf(stderr, "usage: sgx_clip544 [vp=X,Y,W,H:]x,y,z,w/x,y,z,w/x,y,z,w ...\n");
      return 2;
   }
   if (!dpy || !eglInitialize(dpy, &major, &minor) ||
       !eglChooseConfig(dpy, cattr, &cfg, 1, &nc) || !nc) {
      fprintf(stderr, "sgx_clip544: no EGL display or config\n");
      return 1;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   EGLSurface surf = eglCreatePbufferSurface(dpy, cfg, sattr);
   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xattr);

   if (!surf || !ctx || !eglMakeCurrent(dpy, surf, surf, ctx)) {
      fprintf(stderr, "sgx_clip544: no context\n");
      return 1;
   }
   GLuint prog = glCreateProgram();

   glAttachShader(prog, shader(GL_VERTEX_SHADER, vs_src));
   glAttachShader(prog, shader(GL_FRAGMENT_SHADER, fs_src));
   glBindAttribLocation(prog, CLIP_ATTR_POS, "a_pos");
   glLinkProgram(prog);
   glUseProgram(prog);
   glEnableVertexAttribArray(CLIP_ATTR_POS);

   int bad = 0;

   for (int i = 1; i < argc; i++)
      bad |= run(argv[i]);
   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglDestroyContext(dpy, ctx);
   eglDestroySurface(dpy, surf);
   eglTerminate(dpy);
   return bad;
}
