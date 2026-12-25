/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_quad544: one frame of N screen-covering quads on the SGX544, to find
 * the frame size at which a frame stops drawing or the GPU resets
 * (docs/log/entries/2026-12-17-2230-sgx544-glmark2-resets.md). A glmark2 effect2d or pulsar frame at
 * 800 x 600 is 1 or 5 draws over the whole target, and resets; this probe
 * grows the number of quads, and so the draws, vertices, indices and the
 * TA's binned objects and tile streams, one step at a time.
 *
 *   sgx_quad544 [quads] [draws|single|wide] [size=WxH] [frames=F]
 *
 * quads is the number of quads covering the target in a grid (default 64).
 * draws gives each quad its own glDrawElements (the per-frame draw count,
 * as glmark2's pulsar does); single puts all quads in one glDrawElements
 * (the same geometry and binned objects without the draw count). wide is
 * draws whose each draw also names vertex 0 in a degenerate triangle, so
 * the driver copies every vertex from the first up to its quad's: the
 * frame's vertex data grows as the square of the quads (about 64 MB at
 * 1000), past what one render's rings hold, so the frame is split into
 * renders that load the target. size is
 * the pbuffer target, 800x600 by default (glmark2's window). frames is how
 * many frames are rendered and waited for (default 1).
 *
 * Prints ms a frame, glGetError, the reset status, and the color of three
 * pixels: the center, the first quad's cell and the last quad's cell. A
 * frame is drawn in red on a blue clear. Then the whole target is read back
 * and every quad's cell center checked: the number of quads not drawn, and
 * the first and last of them; and the cells no quad covers (a part-filled
 * last row) must stay the clear's blue.
 *
 * Exit 0 when every frame finished with no GL error or reset, every quad's
 * cell is red and every uncovered cell blue; 1 otherwise.
 *
 * Build (armhf, musl):
 *   zig cc -target arm-linux-musleabihf -mcpu=cortex_a8 -O2 \
 *     -I<mesa armhf install>/usr/include mesa/tests/sgx_quad544.c \
 *     -L<mesa armhf install>/usr/lib -lEGL -lGLESv2 -o sgx_quad544
 * Run with EGL_PLATFORM=surfaceless (or the default display):
 *   sgx_quad544 256 draws
 */

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* EGL_PLATFORM_SURFACELESS_MESA: the surfaceless platform's enum value
 * (EGL/eglext.h's EGL_PLATFORM_SURFACELESS_MESA). */
#define PROBE_EGL_PLATFORM_SURFACELESS_MESA 0x31DD
#define PROBE_QUADS_DEFAULT 64u
#define PROBE_QUADS_MAX 4096u
#define PROBE_TARGET_W_DEFAULT 800u
#define PROBE_TARGET_H_DEFAULT 600u
#define PROBE_TARGET_PX_MAX 2048u
#define PROBE_FRAMES_DEFAULT 1u
#define PROBE_FRAMES_MAX 16u
#define PROBE_VERTICES_PER_QUAD 4u
#define PROBE_INDICES_PER_QUAD 6u
/* wide: the quad's two triangles, then a degenerate one naming vertex 0 */
#define PROBE_INDICES_PER_WIDE_QUAD 9u
#define PROBE_WIDE_FIRST_VERTEX 0u
#define PROBE_VERTEX_FLOATS 7u /* x, y, z, r, g, b, a */
#define PROBE_INDEX_BYTES 2u
#define PROBE_VERTEX_Z 0.0f
#define PROBE_COLOR_R 1.0f
#define PROBE_COLOR_G 0.0f
#define PROBE_COLOR_B 0.0f
#define PROBE_COLOR_A 1.0f
#define PROBE_CLEAR_R 0.0f
#define PROBE_CLEAR_G 0.0f
#define PROBE_CLEAR_B 1.0f
#define PROBE_CLEAR_A 1.0f
#define PROBE_PIXEL_TOL 2
#define PROBE_WANT_RED_R 255
#define PROBE_WANT_RED_G 0
#define PROBE_WANT_RED_B 0
#define PROBE_WANT_BLUE_R 0
#define PROBE_WANT_BLUE_G 0
#define PROBE_WANT_BLUE_B 255
#define PROBE_RGBA_BYTES 4u
/* a cell's center, as a fraction of the cell */
#define PROBE_CELL_CENTER 0.5
#define PROBE_GL_CONTEXT_LOST 0x0507 /* GL_CONTEXT_LOST (robustness) */
#define PROBE_MS_PER_SEC 1000.0

static const char vs_src[] =
   "attribute vec3 a_pos;\n"
   "attribute vec4 a_col;\n"
   "varying vec4 v_col;\n"
   "void main() { gl_Position = vec4(a_pos, 1.0); v_col = a_col; }\n";
static const char fs_src[] =
   "precision mediump float;\n"
   "varying vec4 v_col;\n"
   "void main() { gl_FragColor = v_col; }\n";

static GLuint
compile_shader(GLenum type, const char *src)
{
   GLuint s = glCreateShader(type);
   GLint ok = 0;

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      char log[512];

      glGetShaderInfoLog(s, sizeof(log), NULL, log);
      fprintf(stderr, "sgx_quad544: shader compile failed: %s\n", log);
      glDeleteShader(s);
      return 0;
   }
   return s;
}

static GLuint
make_program(void)
{
   GLuint vs = compile_shader(GL_VERTEX_SHADER, vs_src);
   GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fs_src);
   GLuint p;
   GLint ok = 0;

   if (!vs || !fs)
      return 0;
   p = glCreateProgram();
   glAttachShader(p, vs);
   glAttachShader(p, fs);
   glBindAttribLocation(p, 0, "a_pos");
   glBindAttribLocation(p, 1, "a_col");
   glLinkProgram(p);
   glGetProgramiv(p, GL_LINK_STATUS, &ok);
   glDeleteShader(vs);
   glDeleteShader(fs);
   if (!ok) {
      char log[512];

      glGetProgramInfoLog(p, sizeof(log), NULL, log);
      fprintf(stderr, "sgx_quad544: program link failed: %s\n", log);
      glDeleteProgram(p);
      return 0;
   }
   return p;
}

static double
now_ms(void)
{
   struct timespec t;

   clock_gettime(CLOCK_MONOTONIC, &t);
   return t.tv_sec * PROBE_MS_PER_SEC + t.tv_nsec / 1e6;
}

/* Read one pixel and say whether it is the quads' red. */
static int
read_red(GLint x, GLint y, unsigned char px[4])
{
   int ok = 1;

   glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   if (abs((int)px[0] - PROBE_WANT_RED_R) > PROBE_PIXEL_TOL ||
       abs((int)px[1] - PROBE_WANT_RED_G) > PROBE_PIXEL_TOL ||
       abs((int)px[2] - PROBE_WANT_RED_B) > PROBE_PIXEL_TOL)
      ok = 0;
   return ok;
}

/* whether a read-back pixel is the color wanted, within the tolerance */
static int
px_is(const unsigned char *px, int r, int g, int b)
{
   return abs((int)px[0] - r) <= PROBE_PIXEL_TOL && abs((int)px[1] - g) <= PROBE_PIXEL_TOL &&
          abs((int)px[2] - b) <= PROBE_PIXEL_TOL;
}

/* the pixel at a grid cell's center, in a w x h read-back */
static const unsigned char *
cell_px(const unsigned char *all, unsigned w, unsigned h, unsigned cols, unsigned rows,
        unsigned col, unsigned row)
{
   unsigned x = (unsigned)(((double)col + PROBE_CELL_CENTER) * w / cols);
   unsigned y = (unsigned)(((double)row + PROBE_CELL_CENTER) * h / rows);

   return all + ((size_t)y * w + x) * PROBE_RGBA_BYTES;
}

/* Every quad's cell center red, every cell no quad covers blue: the quads
 * missing (and the first and last of them, or -1), the uncovered cells
 * wrong. 0 when the read-back fails. */
static int
check_cells(unsigned w, unsigned h, unsigned cols, unsigned rows, unsigned quads,
            unsigned *missing, int *first_missing, int *last_missing, unsigned *stray)
{
   unsigned char *all = malloc((size_t)w * h * PROBE_RGBA_BYTES);

   *missing = *stray = 0;
   *first_missing = *last_missing = -1;
   if (!all)
      return 0;
   glReadPixels(0, 0, (GLsizei)w, (GLsizei)h, GL_RGBA, GL_UNSIGNED_BYTE, all);
   for (unsigned c = 0; c < cols * rows; c++) {
      const unsigned char *px = cell_px(all, w, h, cols, rows, c % cols, c / cols);

      if (c >= quads) {
         if (!px_is(px, PROBE_WANT_BLUE_R, PROBE_WANT_BLUE_G, PROBE_WANT_BLUE_B))
            (*stray)++;
      } else if (!px_is(px, PROBE_WANT_RED_R, PROBE_WANT_RED_G, PROBE_WANT_RED_B)) {
         (*missing)++;
         if (*first_missing < 0)
            *first_missing = (int)c;
         *last_missing = (int)c;
      }
   }
   free(all);
   return 1;
}

int
main(int argc, char **argv)
{
   unsigned quads = PROBE_QUADS_DEFAULT, w = PROBE_TARGET_W_DEFAULT,
            h = PROBE_TARGET_H_DEFAULT, frames = PROBE_FRAMES_DEFAULT;
   int single = 0, wide = 0;
   const char *mode_name = "draws";
   unsigned cols, rows, nv, ni, i, per_quad;
   float *verts;
   uint16_t *idx;
   EGLDisplay dpy;
   EGLConfig cfg;
   EGLint nc = 0;
   EGLint major = 0, minor = 0;
   EGLSurface surf;
   EGLContext ctx;
   GLuint prog, vbo, ibo;
   GLint pos_loc, col_loc;
   GLenum (*get_reset_status)(void);
   PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform_display;
   int failed = 0;

   for (int a = 1; a < argc; a++) {
      const char *s = argv[a];

      if (!strcmp(s, "draws")) {
         single = wide = 0;
         mode_name = "draws";
      } else if (!strcmp(s, "single")) {
         single = 1;
         wide = 0;
         mode_name = "single";
      } else if (!strcmp(s, "wide")) {
         single = 0;
         wide = 1;
         mode_name = "wide";
      } else if (!strncmp(s, "size=", 5)) {
         unsigned tw = 0, th = 0;

         if (sscanf(s + 5, "%ux%u", &tw, &th) != 2 || !tw || !th ||
             tw > PROBE_TARGET_PX_MAX || th > PROBE_TARGET_PX_MAX) {
            fprintf(stderr, "sgx_quad544: bad size '%s'\n", s + 5);
            return 2;
         }
         w = tw;
         h = th;
      } else if (!strncmp(s, "frames=", 7)) {
         int f = atoi(s + 7);

         if (f < 1 || f > (int)PROBE_FRAMES_MAX) {
            fprintf(stderr, "sgx_quad544: bad frames '%s'\n", s + 7);
            return 2;
         }
         frames = (unsigned)f;
      } else if (s[0] >= '0' && s[0] <= '9') {
         long q = atol(s);

         if (q < 1 || q > (long)PROBE_QUADS_MAX) {
            fprintf(stderr, "sgx_quad544: quads %ld out of 1..%u\n", q,
                    PROBE_QUADS_MAX);
            return 2;
         }
         quads = (unsigned)q;
      } else {
         fprintf(stderr,
                 "sgx_quad544: usage: sgx_quad544 [quads] [draws|single|wide] "
                 "[size=WxH] [frames=F]\n");
         return 2;
      }
   }

   /* A grid of quads whose cells cover the whole target. */
   cols = (unsigned)ceil(sqrt((double)quads));
   rows = (quads + cols - 1) / cols;
   nv = quads * PROBE_VERTICES_PER_QUAD;
   per_quad = wide ? PROBE_INDICES_PER_WIDE_QUAD : PROBE_INDICES_PER_QUAD;
   ni = quads * per_quad;
   verts = calloc((size_t)nv * PROBE_VERTEX_FLOATS, sizeof(*verts));
   idx = calloc(ni, sizeof(*idx));
   if (!verts || !idx) {
      fprintf(stderr, "sgx_quad544: out of memory\n");
      return 2;
   }
   for (i = 0; i < quads; i++) {
      unsigned col = i % cols, row = i / cols;
      float x0 = -1.0f + 2.0f * (float)col / (float)cols;
      float x1 = -1.0f + 2.0f * (float)(col + 1) / (float)cols;
      float y0 = -1.0f + 2.0f * (float)row / (float)rows;
      float y1 = -1.0f + 2.0f * (float)(row + 1) / (float)rows;
      const float xy[PROBE_VERTICES_PER_QUAD][2] = {
         {x0, y0}, {x1, y0}, {x0, y1}, {x1, y1},
      };
      unsigned v;

      for (v = 0; v < PROBE_VERTICES_PER_QUAD; v++) {
         float *p = verts + ((size_t)i * PROBE_VERTICES_PER_QUAD + v) *
                              PROBE_VERTEX_FLOATS;

         p[0] = xy[v][0];
         p[1] = xy[v][1];
         p[2] = PROBE_VERTEX_Z;
         p[3] = PROBE_COLOR_R;
         p[4] = PROBE_COLOR_G;
         p[5] = PROBE_COLOR_B;
         p[6] = PROBE_COLOR_A;
      }
      {
         uint16_t *q = idx + (size_t)i * per_quad;
         uint16_t b = (uint16_t)(i * PROBE_VERTICES_PER_QUAD);

         q[0] = b; q[1] = (uint16_t)(b + 1); q[2] = (uint16_t)(b + 2);
         q[3] = (uint16_t)(b + 2); q[4] = (uint16_t)(b + 1);
         q[5] = (uint16_t)(b + 3);
         if (wide) {
            /* a triangle of no area naming the first vertex: the draw's
             * vertices run from it */
            q[6] = (uint16_t)PROBE_WIDE_FIRST_VERTEX;
            q[7] = (uint16_t)PROBE_WIDE_FIRST_VERTEX;
            q[8] = b;
         }
      }
   }

   get_platform_display = (PFNEGLGETPLATFORMDISPLAYEXTPROC)
      eglGetProcAddress("eglGetPlatformDisplayEXT");
   dpy = get_platform_display ?
         get_platform_display(PROBE_EGL_PLATFORM_SURFACELESS_MESA,
                              EGL_DEFAULT_DISPLAY, NULL) :
         eglGetDisplay(EGL_DEFAULT_DISPLAY);
   if (!dpy || !eglInitialize(dpy, &major, &minor)) {
      fprintf(stderr, "sgx_quad544: no EGL display\n");
      return 2;
   }
   {
      static const EGLint cattr[] = {
         EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
         EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
         EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
         EGL_ALPHA_SIZE, 8, EGL_NONE,
      };
      EGLint sattr[5] = {EGL_WIDTH, (EGLint)w, EGL_HEIGHT, (EGLint)h,
                         EGL_NONE};
      static const EGLint xattr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};

      if (!eglChooseConfig(dpy, cattr, &cfg, 1, &nc) || !nc) {
         fprintf(stderr, "sgx_quad544: no EGL config\n");
         return 2;
      }
      eglBindAPI(EGL_OPENGL_ES_API);
      surf = eglCreatePbufferSurface(dpy, cfg, sattr);
      ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xattr);
      if (!surf || !ctx || !eglMakeCurrent(dpy, surf, surf, ctx)) {
         fprintf(stderr, "sgx_quad544: no context\n");
         return 2;
      }
   }
   get_reset_status = (GLenum (*)(void))
      eglGetProcAddress("glGetGraphicsResetStatusEXT");

   glDisable(GL_DITHER);
   glDisable(GL_DEPTH_TEST);
   glDisable(GL_CULL_FACE);
   glViewport(0, 0, (GLsizei)w, (GLsizei)h);
   prog = make_program();
   if (!prog) {
      fprintf(stderr, "sgx_quad544: no program\n");
      return 2;
   }
   glUseProgram(prog);
   pos_loc = glGetAttribLocation(prog, "a_pos");
   col_loc = glGetAttribLocation(prog, "a_col");
   glGenBuffers(1, &vbo);
   glBindBuffer(GL_ARRAY_BUFFER, vbo);
   glBufferData(GL_ARRAY_BUFFER,
                (GLsizeiptr)((size_t)nv * PROBE_VERTEX_FLOATS * sizeof(float)),
                verts, GL_STATIC_DRAW);
   glGenBuffers(1, &ibo);
   glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
   glBufferData(GL_ELEMENT_ARRAY_BUFFER,
                (GLsizeiptr)((size_t)ni * PROBE_INDEX_BYTES), idx,
                GL_STATIC_DRAW);
   if (pos_loc >= 0) {
      glEnableVertexAttribArray((GLuint)pos_loc);
      glVertexAttribPointer((GLuint)pos_loc, 3, GL_FLOAT, GL_FALSE,
                            PROBE_VERTEX_FLOATS * sizeof(float), (void *)0);
   }
   if (col_loc >= 0) {
      glEnableVertexAttribArray((GLuint)col_loc);
      glVertexAttribPointer((GLuint)col_loc, 4, GL_FLOAT, GL_FALSE,
                            PROBE_VERTEX_FLOATS * sizeof(float),
                            (void *)(3 * sizeof(float)));
   }
   glClearColor(PROBE_CLEAR_R, PROBE_CLEAR_G, PROBE_CLEAR_B, PROBE_CLEAR_A);
   printf("sgx_quad544: quads=%u mode=%s size=%ux%u frames=%u\n", quads, mode_name, w, h,
          frames);
   for (unsigned f = 0; f < frames; f++) {
      double t0, t_drawn, t1;
      GLenum err, reset = GL_NO_ERROR;
      unsigned char center[4] = {0, 0, 0, 0}, first[4] = {0, 0, 0, 0},
                    last[4] = {0, 0, 0, 0};
      unsigned missing = 0, stray = 0;
      int first_missing = -1, last_missing = -1;
      int first_red, center_red, last_red;
      GLint fx = (GLint)((w / cols) / 2), fy = (GLint)((h / rows) / 2);
      GLint lx = (GLint)(w - (w / cols) / 2 - 1),
           ly = (GLint)(h - (h / rows) / 2 - 1);

      while (glGetError() != GL_NO_ERROR)
         ;
      t0 = now_ms();
      glClear(GL_COLOR_BUFFER_BIT);
      if (single) {
         glDrawElements(GL_TRIANGLES, (GLsizei)ni, GL_UNSIGNED_SHORT,
                        (void *)0);
      } else {
         for (i = 0; i < quads; i++)
            glDrawElements(GL_TRIANGLES, (GLsizei)per_quad,
                           GL_UNSIGNED_SHORT,
                           (void *)((size_t)i * per_quad *
                                    PROBE_INDEX_BYTES));
      }
      t_drawn = now_ms();
      glFinish();
      t1 = now_ms();
      err = glGetError();
      if (get_reset_status)
         reset = get_reset_status();
      if (fx < 0) fx = 0;
      if (fy < 0) fy = 0;
      if (lx < 0) lx = 0;
      if (ly < 0) ly = 0;
      first_red = read_red(fx, fy, first);
      center_red = read_red((GLint)w / 2, (GLint)h / 2, center);
      last_red = read_red(lx, ly, last);
      printf("sgx_quad544: frame %u: %.2f ms, glGetError %#x, reset %#x, "
             "first %u,%u,%u,%u %s, center %u,%u,%u,%u %s, "
             "last %u,%u,%u,%u %s\n",
             f, t1 - t0, err, reset, first[0], first[1], first[2], first[3],
             first_red ? "red" : "not-red", center[0], center[1], center[2],
             center[3], center_red ? "red" : "not-red", last[0], last[1],
             last[2], last[3], last_red ? "red" : "not-red");
      printf("sgx_quad544: frame %u: the draw calls %.2f ms, glFinish %.2f ms\n", f,
             t_drawn - t0, t1 - t_drawn);
      if (!check_cells(w, h, cols, rows, quads, &missing, &first_missing, &last_missing, &stray))
         failed = 1;
      printf("sgx_quad544: frame %u: %u of %u quads not drawn (first %d, last %d), %u "
             "uncovered cells not the clear\n",
             f, missing, quads, first_missing, last_missing, stray);
      if (err != GL_NO_ERROR || reset != GL_NO_ERROR || !first_red ||
          !center_red || missing || stray)
         failed = 1;
      if (err == PROBE_GL_CONTEXT_LOST || reset != GL_NO_ERROR)
         break;
   }
   printf("sgx_quad544: %s\n", failed ? "FAIL" : "PASS");
   glDeleteBuffers(1, &ibo);
   glDeleteBuffers(1, &vbo);
   glDeleteProgram(prog);
   free(idx);
   free(verts);
   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglDestroyContext(dpy, ctx);
   eglDestroySurface(dpy, surf);
   eglTerminate(dpy);
   return failed;
}
