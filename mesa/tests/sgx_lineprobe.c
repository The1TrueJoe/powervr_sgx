/* sgx_lineprobe: which pixels a line covers, against GL's diamond-exit
 * rule.  A 16x16 RGBA8 target, one line at a time in white over black, at
 * every 1/16-pixel offset:
 *   H   horizontal across the target at y = 8 + f/16: the rows it covers
 *       (GL: floor(y), a tie at f = 0)
 *   V   vertical at x = 8 + f/16: the columns
 *   E   horizontal at a row's center from x = 4 + f/16 to 11 + f/16, left
 *       to right, and R right to left: the columns (GL: a pixel whose
 *       diamond the segment leaves, right corner i + 1 in (xa, xb], left
 *       corner i in [xb, xa))
 *   W   H at width 2: the rows (GL: the two whose centers are within 1)
 *   D   45 degrees from (2 + f/16, 2) to (14 + f/16, 14): the pixel count
 *   T   a triangle pair 1 pixel high centered on y = 8 + f/16 (the control:
 *       rows whose centers it holds, GL's triangle rule)
 *   P   a triangle in polygon mode GL_LINE: the pixel count
 *   C   corners: at each of the target's corners, a line e in from both
 *       edges (e = 1, 4, 8, 12 sixteenths), 4 pixels long, along the edge
 *       (h), down it (v) and inward at 45 degrees (d), against the same
 *       line moved 8 pixels inward: the two must light the same pattern
 *       (any rule that doesn't depend on position does)
 *   S   viewport sizes: a w x w viewport (w = 2, 4, 8) at the target's
 *       corner and 6 pixels in, a line along its bottom row e in from its
 *       corner to e in from the other side (glcts transform_feedback's
 *       draw at w = 2), then its left column; the pixels lit, which must
 *       be w both places
 *   M   random 1-pixel lines, half of them from within half a pixel of
 *       the left or bottom edge, against GL's diamond-exit rule computed
 *       here: as drawn, and with each window coordinate in [0, 0.5)
 *       moved to each -t target first (a clamp a vertex program could do;
 *       0.5 by default).  Counts off by 2 or more break GL's allowance
 *       for other line rules (the count within 1 of the diamond rule's)
 *   K   glcts transform_feedback's 2x2 square of lines e in from its
 *       edges, as drawn and moved to each target
 *   -b  M and K also with the clamp knowing both ends: a line's minor
 *       coordinate in [0, 0.5) reflected to 1 - v, its major ones as they
 *       are
 *   Q   wide lines (2 and 3) along the bottom edge at y = k/16, against
 *       the same moved 8 rows up
 *   O   lines from outside the target into the half-pixel strips
 * Prints each case and a match count against GL for H, V, E, R, W and T.
 *
 *   sgx_lineprobe [-v] [-b] [-t target]...   (-v: every case, not only the
 *   mismatches)
 *
 * Surfaceless EGL, desktop GL (compatibility) on a pbuffer.  The driver's
 * probe knobs (sgx/line-probe) are environment variables the caller sets.
 */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <dlfcn.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define GL_ARRAY_BUFFER_      0x8892
#define GL_STREAM_DRAW_       0x88E0
#define GL_FRAGMENT_SHADER_   0x8B30
#define GL_VERTEX_SHADER_     0x8B31
#define GL_COMPILE_STATUS_    0x8B81
#define GL_LINK_STATUS_       0x8B82
#define GL_FRAMEBUFFER_       0x8D40
#define GL_RENDERBUFFER_      0x8D41
#define GL_COLOR_ATTACHMENT0_ 0x8CE0
#define GL_FRAMEBUFFER_COMPLETE_ 0x8CD5
#define GL_RGBA8_             0x8058

typedef char GLchar_;
typedef ptrdiff_t GLsizeiptr_;

#define EGLF(X)                                                                                    \
   X(EGLDisplay, eglGetPlatformDisplay, (EGLenum, void *, const EGLAttrib *))                     \
   X(EGLBoolean, eglInitialize, (EGLDisplay, EGLint *, EGLint *))                                 \
   X(EGLBoolean, eglBindAPI, (EGLenum))                                                            \
   X(EGLBoolean, eglChooseConfig, (EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *))    \
   X(EGLContext, eglCreateContext, (EGLDisplay, EGLConfig, EGLContext, const EGLint *))           \
   X(EGLSurface, eglCreatePbufferSurface, (EGLDisplay, EGLConfig, const EGLint *))                \
   X(EGLBoolean, eglMakeCurrent, (EGLDisplay, EGLSurface, EGLSurface, EGLContext))                \
   X(void *, eglGetProcAddress, (const char *))
#define GLF(X)                                                                                     \
   X(const GLubyte *, glGetString, (GLenum))                                                        \
   X(GLenum, glGetError, (void))                                                                   \
   X(void, glViewport, (GLint, GLint, GLsizei, GLsizei))                                           \
   X(void, glClearColor, (GLfloat, GLfloat, GLfloat, GLfloat))                                     \
   X(void, glClear, (GLbitfield))                                                                  \
   X(void, glLineWidth, (GLfloat))                                                                 \
   X(void, glPolygonMode, (GLenum, GLenum))                                                        \
   X(void, glReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *))                 \
   X(void, glDrawArrays, (GLenum, GLint, GLsizei))                                                 \
   X(void, glGenBuffers, (GLsizei, GLuint *))                                                      \
   X(void, glBindBuffer, (GLenum, GLuint))                                                         \
   X(void, glBufferData, (GLenum, GLsizeiptr_, const void *, GLenum))                              \
   X(GLuint, glCreateShader, (GLenum))                                                             \
   X(void, glShaderSource, (GLuint, GLsizei, const GLchar_ *const *, const GLint *))               \
   X(void, glCompileShader, (GLuint))                                                              \
   X(void, glGetShaderiv, (GLuint, GLenum, GLint *))                                               \
   X(GLuint, glCreateProgram, (void))                                                              \
   X(void, glAttachShader, (GLuint, GLuint))                                                       \
   X(void, glBindAttribLocation, (GLuint, GLuint, const GLchar_ *))                                \
   X(void, glLinkProgram, (GLuint))                                                                \
   X(void, glGetProgramiv, (GLuint, GLenum, GLint *))                                              \
   X(void, glUseProgram, (GLuint))                                                                 \
   X(void, glEnableVertexAttribArray, (GLuint))                                                    \
   X(void, glVertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *))       \
   X(void, glGenFramebuffers, (GLsizei, GLuint *))                                                 \
   X(void, glBindFramebuffer, (GLenum, GLuint))                                                    \
   X(void, glGenRenderbuffers, (GLsizei, GLuint *))                                                \
   X(void, glBindRenderbuffer, (GLenum, GLuint))                                                   \
   X(void, glRenderbufferStorage, (GLenum, GLenum, GLsizei, GLsizei))                              \
   X(void, glFramebufferRenderbuffer, (GLenum, GLenum, GLenum, GLuint))                            \
   X(GLenum, glCheckFramebufferStatus, (GLenum))

#define DECL(r, n, a) static r(*p_##n) a;
EGLF(DECL)
GLF(DECL)

#define N 16
#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))
#define MAX2(a, b) ((a) > (b) ? (a) : (b))
#define MIN2(a, b) ((a) < (b) ? (a) : (b))

static uint8_t px[N][N][4];
static int verbose, cases, matches;

static GLuint shader(GLenum kind, const char *src)
{
   GLuint s = p_glCreateShader(kind);
   GLint ok = 0;

   p_glShaderSource(s, 1, &src, NULL);
   p_glCompileShader(s);
   p_glGetShaderiv(s, GL_COMPILE_STATUS_, &ok);
   if (!ok) {
      printf("compile failed\n");
      exit(1);
   }
   return s;
}

/* window coordinates (pixels, y up) to the vertex buffer, then draw */
static void draw(GLenum mode, const float *win, int n)
{
   float v[32];

   for (int i = 0; i < 2 * n; i++)
      v[i] = win[i] * (2.0f / N) - 1.0f;
   p_glBufferData(GL_ARRAY_BUFFER_, (GLsizeiptr_)(sizeof(float) * 2 * n), v, GL_STREAM_DRAW_);
   p_glClear(GL_COLOR_BUFFER_BIT);
   p_glDrawArrays(mode, 0, n);
   p_glReadPixels(0, 0, N, N, GL_RGBA, GL_UNSIGNED_BYTE, px);
}

static int lit(int x, int y) { return px[y][x][0] > 127; }

/* the rows (columns with col) lit anywhere, as a set string, and as a mask */
static uint32_t lines_lit(int col, char *buf)
{
   uint32_t m = 0;

   for (int a = 0; a < N; a++)
      for (int b = 0; b < N; b++)
         if (col ? lit(a, b) : lit(b, a))
            m |= 1u << a;
   buf[0] = 0;
   for (int a = 0; a < N; a++)
      if (m >> a & 1)
         sprintf(buf + strlen(buf), "%s%d", buf[0] ? "," : "", a);
   if (!m)
      strcpy(buf, "-");
   return m;
}

static int count_lit(void)
{
   int c = 0;

   for (int y = 0; y < N; y++)
      for (int x = 0; x < N; x++)
         c += lit(x, y);
   return c;
}

static void report(const char *t, int f, uint32_t got, uint32_t want, int tie, const char *s)
{
   char w[64] = "";
   int ok = got == want;

   for (int a = 0; a < N; a++)
      if (want >> a & 1)
         sprintf(w + strlen(w), "%s%d", w[0] ? "," : "", a);
   if (!w[0])
      strcpy(w, "-");
   if (!tie) {
      cases++;
      matches += ok;
   }
   if (verbose || (!ok && !tie))
      printf("%s f=%2d/16: %-12s GL %-12s%s\n", t, f, s, w, tie ? " (tie)" : ok ? "" : "  DIFF");
}

/* the lit pixels of this frame moved by (dx, dy), against those of `ref` */
static int same_moved(const uint8_t (*ref)[N][4], int dx, int dy)
{
   for (int y = 0; y < N; y++)
      for (int x = 0; x < N; x++) {
         int a = ref[y][x][0] > 127, xx = x - dx, yy = y - dy;
         int b = xx >= 0 && yy >= 0 && xx < N && yy < N && lit(xx, yy);
         if (a != b)
            return 0;
      }
   return 1;
}

static void corners(void)
{
   static uint8_t ref[N][N][4];
   static const char *cn[4] = {"x0y0", "x1y0", "x0y1", "x1y1"};
   static const char *kn[3] = {"h", "v", "d"};
   int ok = 0, all = 0;

   for (int c = 0; c < 4; c++) {
      int sx = c & 1 ? -1 : 1, sy = c & 2 ? -1 : 1; /* inward */
      float cx = c & 1 ? N : 0, cy = c & 2 ? N : 0;

      for (int k = 0; k < 3; k++)
         for (int ei = 0; ei < 4; ei++) {
            static const float es[4] = {1, 4, 8, 12};
            float e = es[ei] / 16.0f, x0 = cx + sx * e, y0 = cy + sy * e;
            float x1 = x0 + (k != 1 ? sx * 4.0f : 0), y1 = y0 + (k != 0 ? sy * 4.0f : 0);
            float mv[] = {x0 + sx * 8, y0 + sy * 8, x1 + sx * 8, y1 + sy * 8};
            float at[] = {x0, y0, x1, y1};

            draw(GL_LINES, mv, 2);
            memcpy(ref, px, sizeof(px));
            int nref = count_lit();
            draw(GL_LINES, at, 2);
            int same = same_moved((const uint8_t (*)[N][4])ref, sx * 8, sy * 8);
            all++;
            ok += same;
            if (verbose || !same)
               printf("C %s %s e=%2d/16: %d pixels, moved in %d%s\n", cn[c], kn[k],
                      (int)es[ei], count_lit(), nref, same ? "" : "  DIFF");
         }
   }
   printf("C: %d of %d corner lines as their moved copies\n", ok, all);
   cases += all;
   matches += ok;
}

/* a line in window coordinates of a w x w viewport at (vx, vy) */
static void draw_vp(int vx, int vy, int w, const float *win)
{
   float v[4];

   for (int i = 0; i < 4; i++)
      v[i] = (win[i] - (i & 1 ? vy : vx)) * (2.0f / w) - 1.0f;
   p_glViewport(vx, vy, w, w);
   p_glBufferData(GL_ARRAY_BUFFER_, (GLsizeiptr_)sizeof(v), v, GL_STREAM_DRAW_);
   p_glClear(GL_COLOR_BUFFER_BIT);
   p_glDrawArrays(GL_LINES, 0, 2);
   p_glReadPixels(0, 0, N, N, GL_RGBA, GL_UNSIGNED_BYTE, px);
   p_glViewport(0, 0, N, N);
}

static void viewports(void)
{
   static const float es[4] = {1, 4, 8, 12};
   int ok = 0, all = 0;

   for (int w = 2; w <= 8; w *= 2)
      for (int at = 0; at <= 6; at += 6)
         for (int k = 0; k < 2; k++)
            for (int ei = 0; ei < 4; ei++) {
               float e = es[ei] / 16.0f;
               float h[] = {at + e, at + e, at + w - e, at + e};
               float v[] = {at + e, at + e, at + e, at + w - e};

               draw_vp(at, at, w, k ? v : h);
               int n = count_lit();
               all++;
               ok += n == w;
               if (verbose || n != w)
                  printf("S w=%d at %d %s e=%2d/16: %d pixels (%d)%s\n", w, at, k ? "v" : "h",
                         (int)es[ei], n, w, n == w ? "" : "  DIFF");
            }
   printf("S: %d of %d viewport lines light their row or column\n", ok, all);
   cases += all;
   matches += ok;
}

/* GL's diamond-exit rule: pixel (i, j) holds a fragment when the segment
 * meets its diamond |x - i - 1/2| + |y - j - 1/2| < 1/2 and doesn't end in
 * it */
static void gl_line(float x0, float y0, float x1, float y1, uint8_t m[N][N])
{
   int i0 = MAX2((int)floorf(fminf(x0, x1)) - 1, 0), i1 = MIN2((int)floorf(fmaxf(x0, x1)) + 1, N - 1);
   int j0 = MAX2((int)floorf(fminf(y0, y1)) - 1, 0), j1 = MIN2((int)floorf(fmaxf(y0, y1)) + 1, N - 1);

   memset(m, 0, N * N);
   for (int j = j0; j <= j1; j++)
      for (int i = i0; i <= i1; i++) {
         float cx = i + 0.5f, cy = j + 0.5f;

         if (fabsf(x1 - cx) + fabsf(y1 - cy) < 0.5f)
            continue;
         for (int k = 0; k <= 4096; k++) {
            float t = k / 4096.0f, x = x0 + t * (x1 - x0), y = y0 + t * (y1 - y0);

            if (fabsf(x - cx) + fabsf(y - cy) < 0.5f) {
               m[j][i] = 1;
               break;
            }
         }
      }
}

/* pixels of this frame unlike m */
static int unlike(uint8_t m[N][N])
{
   int d = 0;

   for (int j = 0; j < N; j++)
      for (int i = 0; i < N; i++)
         d += lit(i, j) != m[j][i];
   return d;
}

static unsigned rng = 12345;
static float rnd(float a, float b)
{
   rng = rng * 1103515245u + 12345u;
   return a + (b - a) * ((rng >> 8) & 0xffff) / 65536.0f;
}

/* the clamp's targets (-t, repeated): a coordinate in [0, 0.5) moves there */
static float tgt[8] = {0.5f};
static int ntgt = 1;

static float clamp_to(float v, float t) { return v >= 0.0f && v < 0.5f ? t : v; }

/* the clamp knowing both ends (-b): a line's minor coordinate in [0, 0.5)
 * reflected to 1 - v, its major ones as they are; d: x0 y0 x1 y1 */
static int both_ends;

static void reflect_minor(float *d)
{
   int m = fabsf(d[2] - d[0]) >= fabsf(d[3] - d[1]) ? 1 : 0; /* the minor axis */

   for (int e = 0; e < 2; e++)
      if (d[e * 2 + m] >= 0.0f && d[e * 2 + m] < 0.5f)
         d[e * 2 + m] = 1.0f - d[e * 2 + m];
}

static void model(void)
{
   static uint8_t m[N][N];
   int bad[10] = {0}, gone[10] = {0}, off[10] = {0}, cnt[10] = {0}, n = 200;

   for (int l = 0; l < n; l++) {
      float c[4] = {rnd(0.5f, 15.5f), rnd(0.5f, 15.5f), rnd(0.5f, 15.5f), rnd(0.5f, 15.5f)};

      /* half from the strips: an endpoint's x or y, or both of one axis */
      if (l % 2) {
         int w = (l / 2) % 4;
         if (w == 0) c[1] = rnd(0, 0.5f);
         if (w == 1) c[0] = rnd(0, 0.5f);
         if (w == 2) c[1] = rnd(0, 0.5f), c[3] = rnd(0, 0.5f);
         if (w == 3) c[0] = rnd(0, 0.5f), c[2] = rnd(0, 0.5f);
      }
      gl_line(c[0], c[1], c[2], c[3], m);
      int want = 0;
      for (int j = 0; j < N; j++)
         for (int i = 0; i < N; i++)
            want += m[j][i];
      for (int k = 0; k <= ntgt + both_ends; k++) {
         float d[4];

         for (int i = 0; i < 4; i++)
            d[i] = k && k <= ntgt ? clamp_to(c[i], tgt[k - 1]) : c[i];
         if (k > ntgt)
            reflect_minor(d);
         draw(GL_LINES, d, 2);
         int u = unlike(m), got = count_lit();

         bad[k] += u != 0;
         off[k] += u;
         gone[k] += got == 0 && want > 0;
         cnt[k] += abs(got - want) > 1;
         if (verbose ? u > 0 : u > 1)
            printf("M%s (%.3f,%.3f)-(%.3f,%.3f): %d pixels, GL %d, %d unlike\n",
                   k > ntgt ? " both" : k ? " clamped" : "", c[0], c[1], c[2], c[3], got, want, u);
      }
   }
   printf("M: %d lines; as drawn %d unlike GL (%d pixels, %d lost whole, %d counts off by 2+)",
          n, bad[0], off[0], gone[0], cnt[0]);
   for (int k = 1; k <= ntgt; k++)
      printf("; to %g: %d unlike (%d pixels, %d lost whole, %d counts off by 2+)", tgt[k - 1],
             bad[k], off[k], gone[k], cnt[k]);
   if (both_ends)
      printf("; both ends: %d unlike (%d pixels, %d lost whole, %d counts off by 2+)",
             bad[ntgt + 1], off[ntgt + 1], gone[ntgt + 1], cnt[ntgt + 1]);
   printf("\n");
}

/* K: the glcts transform_feedback draw, a 2x2 square at the target's corner
 * with its sides e in from its edges (e = 1, 4 sixteenths), each side a
 * line of its own, then the four as a strip and a loop, its vertices moved
 * by each clamp target; the pixels lit, which must be all 4 */
static void square(void)
{
   for (int k = 0; k <= ntgt + both_ends; k++)
      for (int ei = 0; ei < 2; ei++) {
         float e = ei ? 0.25f : 0.0625f, a = e, b = 2 - e;
         float v[5][2] = {{a, a}, {b, a}, {b, b}, {a, b}, {a, a}};
         float d[10];
         int lit[3] = {0}, side = 0;

         for (int i = 0; i < 5; i++)
            for (int j = 0; j < 2; j++)
               d[i * 2 + j] = k && k <= ntgt ? clamp_to(v[i][j], tgt[k - 1]) : v[i][j];
         if (k > ntgt) {
            /* each side its own line, so its own ends: no strip or loop */
            float s4[16];

            for (int i = 0; i < 4; i++) {
               memcpy(s4 + i * 4, d + i * 2, 4 * sizeof(float));
               reflect_minor(s4 + i * 4);
               draw(GL_LINES, s4 + i * 4, 2);
               side += count_lit() == 2;
            }
            draw(GL_LINES, s4, 8);
            printf("K both ends e=%2d/16: %d of 4 sides light 2, all four sides %d\n",
                   (int)(e * 16), side, count_lit());
            continue;
         }
         for (int i = 0; i < 4; i++) {
            draw(GL_LINES, d + i * 2, 2);
            side += count_lit() == 2;
         }
         draw(GL_LINE_STRIP, d, 5);
         lit[1] = count_lit();
         draw(GL_LINE_LOOP, d, 4);
         lit[2] = count_lit();
         if (k)
            printf("K to %g", tgt[k - 1]);
         else
            printf("K as drawn");
         printf(" e=%2d/16: %d of 4 sides light 2, strip %d, loop %d\n", (int)(e * 16), side,
                lit[1], lit[2]);
      }
}

static void wide(void)
{
   static uint8_t ref[N][N][4];
   int ok = 0, all = 0;

   for (int w = 2; w <= 3; w++) {
      p_glLineWidth((float)w);
      for (int k = 1; k <= 40; k++) {
         float y = k / 16.0f, a[] = {2.25f, y, 13.75f, y}, b[] = {2.25f, y + 8, 13.75f, y + 8};

         draw(GL_LINES, b, 2);
         memcpy(ref, px, sizeof(px));
         draw(GL_LINES, a, 2);
         /* rows the moved copy lights below row 8 are the ones cut off here */
         int same = 1;
         for (int j = 0; j < N; j++)
            for (int i = 0; i < N; i++) {
               int r = j + 8 < N && ref[j + 8][i][0] > 127;
               if (r != lit(i, j))
                  same = 0;
            }
         all++;
         ok += same;
         if (verbose || !same)
            printf("Q w=%d y=%2d/16: %d pixels%s\n", w, k, count_lit(), same ? "" : "  DIFF");
      }
   }
   p_glLineWidth(1.0f);
   printf("Q: %d of %d wide lines along the edge as their moved copies\n", ok, all);
   cases += all;
   matches += ok;
}

static void outside(void)
{
   static uint8_t m[N][N];
   static const float l[][4] = {
      {-3, 0.25f, 10, 0.25f}, {-3, 0.25f, 10, 0.4f}, {0.25f, -3, 0.25f, 10},
      {-3, -3, 0.25f, 10}, {-3, 0.1f, 20, 0.45f}, {-3, 0.75f, 10, 0.75f},
      {-3, 0.25f, 10, 3.25f}, {10, 0.25f, -3, 0.25f}};

   for (unsigned i = 0; i < ARRAY_LEN(l); i++) {
      gl_line(l[i][0], l[i][1], l[i][2], l[i][3], m);
      draw(GL_LINES, l[i], 2);
      printf("O (%g,%g)-(%g,%g): %d pixels, %d unlike GL\n", l[i][0], l[i][1], l[i][2], l[i][3],
             count_lit(), unlike(m));
   }
}

int main(int argc, char **argv)
{
   int c, user_t = 0;

   while ((c = getopt(argc, argv, "vbt:")) != -1) {
      if (c == 'v')
         verbose = 1;
      else if (c == 'b')
         both_ends = 1;
      else if (c == 't' && (!user_t || ntgt < 8)) {
         ntgt = user_t ? ntgt : 0;
         user_t = 1;
         tgt[ntgt++] = (float)atof(optarg);
      }
      else
         return 2;
   }
   void *e = dlopen("libEGL.so.1", RTLD_NOW | RTLD_GLOBAL);
   void *g = dlopen("libOpenGL.so.0", RTLD_NOW | RTLD_GLOBAL);
   if (!g)
      g = dlopen("libGL.so.1", RTLD_NOW | RTLD_GLOBAL);
   if (!e || !g)
      return printf("no libEGL/libOpenGL\n"), 1;
#define LE(r, n, a) p_##n = dlsym(e, #n);
   EGLF(LE)
#define LG(r, n, a)                                                                                \
   p_##n = dlsym(g, #n);                                                                           \
   if (!p_##n)                                                                                     \
      p_##n = p_eglGetProcAddress(#n);
   GLF(LG)

   EGLDisplay d = p_eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
   if (!p_eglInitialize(d, NULL, NULL))
      return printf("no EGL\n"), 1;
   p_eglBindAPI(EGL_OPENGL_API);
   EGLint at[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                  EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE};
   EGLConfig cfg;
   EGLint nc = 0;
   p_eglChooseConfig(d, at, &cfg, 1, &nc);
   if (!nc)
      return printf("no config\n"), 1;
   EGLint pa[] = {EGL_WIDTH, N, EGL_HEIGHT, N, EGL_NONE};
   EGLSurface s = p_eglCreatePbufferSurface(d, cfg, pa);
   EGLContext ctx = p_eglCreateContext(d, cfg, EGL_NO_CONTEXT, NULL);
   if (!ctx || !p_eglMakeCurrent(d, s, s, ctx))
      return printf("no context\n"), 1;
   printf("%s / %s\n", p_glGetString(GL_RENDERER), p_glGetString(GL_VERSION));

   GLuint prog = p_glCreateProgram();
   GLint ok = 0;
   p_glAttachShader(prog, shader(GL_VERTEX_SHADER_, "#version 130\nin vec2 pos;\n"
                                                    "void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n"));
   p_glAttachShader(prog, shader(GL_FRAGMENT_SHADER_, "#version 130\n"
                                                      "void main() { gl_FragColor = vec4(1.0); }\n"));
   p_glBindAttribLocation(prog, 0, "pos");
   p_glLinkProgram(prog);
   p_glGetProgramiv(prog, GL_LINK_STATUS_, &ok);
   if (!ok)
      return printf("link failed\n"), 1;
   p_glUseProgram(prog);

   GLuint fb, rb, vb;
   p_glGenFramebuffers(1, &fb);
   p_glGenRenderbuffers(1, &rb);
   p_glBindFramebuffer(GL_FRAMEBUFFER_, fb);
   p_glBindRenderbuffer(GL_RENDERBUFFER_, rb);
   p_glRenderbufferStorage(GL_RENDERBUFFER_, GL_RGBA8_, N, N);
   p_glFramebufferRenderbuffer(GL_FRAMEBUFFER_, GL_COLOR_ATTACHMENT0_, GL_RENDERBUFFER_, rb);
   if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER_) != GL_FRAMEBUFFER_COMPLETE_)
      return printf("target incomplete\n"), 1;
   p_glViewport(0, 0, N, N);
   p_glClearColor(0, 0, 0, 1);
   p_glGenBuffers(1, &vb);
   p_glBindBuffer(GL_ARRAY_BUFFER_, vb);
   p_glEnableVertexAttribArray(0);
   p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, (void *)0);

   char buf[64];
   for (int f = 0; f < 16; f++) {
      float o = f / 16.0f, y = 8 + o, x = 8 + o;
      int tie = f == 0;

      float h[] = {0.25f, y, 15.75f, y};
      draw(GL_LINES, h, 2);
      report("H", f, lines_lit(0, buf), tie ? 0 : 1u << 8, tie, buf);

      float v[] = {x, 0.25f, x, 15.75f};
      draw(GL_LINES, v, 2);
      report("V", f, lines_lit(1, buf), tie ? 0 : 1u << 8, tie, buf);

      /* endpoints: row 8's center, both directions */
      float xa = 4 + o, xb = 11 + o;
      uint32_t we = 0, wr = 0;
      for (int i = 0; i < N; i++) {
         if (i + 1 > xa && i + 1 <= xb)
            we |= 1u << i;
         if (i >= xa && i < xb)
            wr |= 1u << i;
      }
      float ea[] = {xa, 8.5f, xb, 8.5f};
      draw(GL_LINES, ea, 2);
      report("E", f, lines_lit(1, buf), we, 0, buf);
      float ra[] = {xb, 8.5f, xa, 8.5f};
      draw(GL_LINES, ra, 2);
      report("R", f, lines_lit(1, buf), wr, 0, buf);

      /* width 2: the rows whose centers are within 1 of y */
      uint32_t ww = 0;
      for (int j = 0; j < N; j++)
         if (fabsf(j + 0.5f - y) < 1.0f)
            ww |= 1u << j;
      p_glLineWidth(2.0f);
      draw(GL_LINES, h, 2);
      p_glLineWidth(1.0f);
      report("W", f, lines_lit(0, buf), ww, f == 8, buf);

      /* the control: a 1-pixel-high band of two triangles */
      float t[] = {0.25f, y - 0.5f, 15.75f, y - 0.5f, 0.25f, y + 0.5f,
                   15.75f, y - 0.5f, 15.75f, y + 0.5f, 0.25f, y + 0.5f};
      draw(GL_TRIANGLES, t, 6);
      report("T", f, lines_lit(0, buf), 1u << 8, tie, buf);

      float dg[] = {2 + o, 2, 14 + o, 14};
      draw(GL_LINES, dg, 2);
      int nd = count_lit();
      if (verbose)
         printf("D f=%2d/16: %d pixels (GL about 12)\n", f, nd);
   }
   corners();
   viewports();
   model();
   square();
   wide();
   outside();
   p_glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
   float tri[] = {2.25f, 2.25f, 13.75f, 2.25f, 2.25f, 13.75f};
   draw(GL_TRIANGLES, tri, 3);
   printf("P: %d pixels, bottom row %d, left column %d lit\n", count_lit(),
          (int)(lines_lit(0, buf) & 1u << 2 ? 1 : 0), (int)(lines_lit(1, buf) & 1u << 2 ? 1 : 0));
   p_glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
   printf("%d of %d cases as GL, err 0x%x\n", matches, cases, p_glGetError());
   return matches != cases;
}
