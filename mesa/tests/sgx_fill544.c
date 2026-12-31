/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_fill544: the SGX544's 3D time for one full-target render, by what the
 * render does: clear or load the target, then nothing, a flat color, a
 * linear or twiddled texture, a compositor's opaque (RGBX) or blended
 * window. It separates the per-tile cost (the background, the end of tile
 * and its store) from the per-pixel cost (the pixel program, its sample) and
 * the load's read of the target, at a compositor's size, on one core or both.
 *
 *   sgx_fill544 [size=WxH] [frames=N] [cores=2,1] [only=v1,v2,...] [jt=PATH]
 *
 * size is the pbuffer target (2048x1536 by default, the panel). frames is the
 * frames timed per variant (each its own render, glFinish after it) after
 * PROBE_WARMUP_FRAMES untimed ones. cores is the SGX544_CORES values each
 * variant runs at (read by the winsys each frame: 1 is one region array, the
 * TA on core 0 and core 1's 3D idle). only picks variants by name.
 *
 * After each variant the job ring (debugfs pvrsgx_job_times, jt= its path;
 * the module's job_timing=2 fills the core columns) is read, and the jobs
 * past the last one seen give the medians printed:
 *   3d_us    kick to completion (ktime)
 *   tick_us  bank 0's SGX_CR_TIMER over the same (PROBE_TIMER_HZ)
 *   ta_us    the TA's start to end (0 for a render with no TA)
 *   c0_us, c1_us  the core banks' timer (job_timing=2; a core that isn't
 *            clocked doesn't count)
 * and wall_ms, glFinish to glFinish, and the center pixel as a sanity check.
 *
 * Variants (clear: glClear first; load: none, so the background loads the
 * target; a quad covers the whole target unless named otherwise):
 *   clear          the clear alone (no draw)
 *   clear-tri      the clear and one small triangle
 *   load-tri       one small triangle on the loaded target
 *   flat           a uniform color (a compositor's solid view)
 *   flat-load
 *   tex            a linear texture (single level, sampled in place)
 *   tex-load
 *   rgbx           the compositor's RGBX program: vec4(t.rgb, 1.0) * alpha
 *   rgbx-load      (a full-screen opaque client on a compositor)
 *   tex-twi        a mipmapped (twiddled) texture, 2048 square, v to 0.75
 *   blend-load     the texture, blended over the loaded target
 *   win-load       an 800x600 blended window on the loaded target
 *
 * Build (armhf, musl):
 *   zig cc -target arm-linux-musleabihf -mcpu=cortex_a8 -O2 \
 *     -I<mesa armhf install>/usr/include mesa/tests/sgx_fill544.c \
 *     -L<mesa armhf install>/usr/lib -lEGL -lGLESv2 -o sgx_fill544
 * Run as root (debugfs) with no compositor:
 *   EGL_PLATFORM=surfaceless sgx_fill544 frames=20 cores=2,1
 *
 * Exit 0 when every variant ran with no GL error; 1 otherwise.
 */

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <glob.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PROBE_EGL_PLATFORM_SURFACELESS_MESA 0x31DD
#define PROBE_TARGET_W_DEFAULT 2048u
#define PROBE_TARGET_H_DEFAULT 1536u
#define PROBE_TARGET_PX_MAX 2048u
#define PROBE_FRAMES_DEFAULT 20u
#define PROBE_FRAMES_MAX 200u
#define PROBE_WARMUP_FRAMES 3u
#define PROBE_CORES_MAX 4u
#define PROBE_RGBA_BYTES 4u
#define PROBE_JT_GLOB "/sys/kernel/debug/dri/*/pvrsgx_job_times"
#define PROBE_JT_LINE_MAX 512u
#define PROBE_JT_JOBS_MAX 1024u
/* SGX_CR_TIMER: 300 MHz / 16 (pvrsgx_gputime.c, timer_cal) */
#define PROBE_TIMER_HZ 18750000.0
#define PROBE_US_PER_S 1000000.0
#define PROBE_NS_PER_US 1000.0
#define PROBE_MS_PER_S 1000.0
#define PROBE_NS_PER_S 1000000000.0
/* the twiddled source: a power-of-two square with its mip chain, sampled to this v */
#define PROBE_TWI_SIZE_PX 2048u
#define PROBE_TWI_V_MAX 0.75f
/* the window of win-load, centered */
#define PROBE_WIN_W_PX 800u
#define PROBE_WIN_H_PX 600u
/* the small triangle of *-tri, in pixels from the target's corner */
#define PROBE_TRI_PX 32.0f
#define PROBE_VERTS_QUAD 6u
#define PROBE_VERTS_TRI 3u
#define PROBE_VERTEX_FLOATS 4u /* x, y, u, v */
#define PROBE_CLEAR_R 0.0f
#define PROBE_CLEAR_G 0.0f
#define PROBE_CLEAR_B 1.0f
#define PROBE_CLEAR_A 1.0f
/* the flat color and the view's alpha (1.0: the compositor's opaque view) */
#define PROBE_FLAT_R 1.0f
#define PROBE_FLAT_G 0.5f
#define PROBE_FLAT_B 0.0f
#define PROBE_FLAT_A 1.0f
#define PROBE_VIEW_ALPHA 1.0f
/* the source textures' pattern: a byte per channel from the texel's position */
#define PROBE_PATTERN_X_SHIFT 0u
#define PROBE_PATTERN_Y_SHIFT 3u
#define PROBE_PATTERN_ALPHA 0x80u
#define PROBE_BYTE_MASK 0xffu
#define PROBE_ARGS_MAX 8
#define PROBE_CORES_ARG_BYTES 8u
/* job ring columns (pvrsgx_gputime_job_times_show) */
#define PROBE_JT_COLUMNS 17
#define PROBE_ENV_CORES "SGX544_CORES"

static const char vs_src[] =
   "attribute vec2 a_pos;\n"
   "attribute vec2 a_uv;\n"
   "varying highp vec2 v_texcoord;\n"
   "void main() { gl_Position = vec4(a_pos, 0.0, 1.0); v_texcoord = a_uv; }\n";
/* the compositor's programs, as its renderer writes them for one view */
static const char fs_solid[] =
   "precision mediump float;\n"
   "uniform vec4 unicolor;\n"
   "uniform float view_alpha;\n"
   "void main() { vec4 c = unicolor; c *= view_alpha; gl_FragColor = c; }\n";
static const char fs_rgba[] =
   "precision mediump float;\n"
   "varying highp vec2 v_texcoord;\n"
   "uniform sampler2D tex;\n"
   "uniform float view_alpha;\n"
   "void main() { vec4 c = texture2D(tex, v_texcoord); c *= view_alpha; gl_FragColor = c; }\n";
static const char fs_rgbx[] =
   "precision mediump float;\n"
   "varying highp vec2 v_texcoord;\n"
   "uniform sampler2D tex;\n"
   "uniform float view_alpha;\n"
   "void main() {\n"
   "   vec4 c = texture2D(tex, v_texcoord);\n"
   "   c = vec4(c.rgb, 1.0);\n"
   "   c *= view_alpha;\n"
   "   gl_FragColor = c;\n"
   "}\n";

enum probe_prog { PROG_NONE, PROG_SOLID, PROG_RGBA, PROG_RGBX, PROG_COUNT };
enum probe_geom { GEOM_NONE, GEOM_QUAD, GEOM_TRI, GEOM_WIN };
enum probe_src { SRC_NONE, SRC_LIN, SRC_TWI };

struct probe_variant {
   const char *name;
   int clear;
   enum probe_geom geom;
   enum probe_prog prog;
   enum probe_src src;
   int blend;
};

static const struct probe_variant variants[] = {
   {"clear", 1, GEOM_NONE, PROG_NONE, SRC_NONE, 0},
   {"clear-tri", 1, GEOM_TRI, PROG_SOLID, SRC_NONE, 0},
   {"load-tri", 0, GEOM_TRI, PROG_SOLID, SRC_NONE, 0},
   {"flat", 1, GEOM_QUAD, PROG_SOLID, SRC_NONE, 0},
   {"flat-load", 0, GEOM_QUAD, PROG_SOLID, SRC_NONE, 0},
   {"tex", 1, GEOM_QUAD, PROG_RGBA, SRC_LIN, 0},
   {"tex-load", 0, GEOM_QUAD, PROG_RGBA, SRC_LIN, 0},
   {"rgbx", 1, GEOM_QUAD, PROG_RGBX, SRC_LIN, 0},
   {"rgbx-load", 0, GEOM_QUAD, PROG_RGBX, SRC_LIN, 0},
   {"tex-twi", 1, GEOM_QUAD, PROG_RGBA, SRC_TWI, 0},
   {"blend-load", 0, GEOM_QUAD, PROG_RGBA, SRC_LIN, 1},
   {"win-load", 0, GEOM_WIN, PROG_RGBA, SRC_LIN, 1},
};
#define PROBE_VARIANTS (sizeof(variants) / sizeof(variants[0]))

struct probe_job {
   unsigned long long id, kick_ns, end_ns, ta_start_ns, ta_end_ns;
   unsigned ticks0, ticks_c0, ticks_c1;
};

static double
now_ms(void)
{
   struct timespec ts;

   clock_gettime(CLOCK_MONOTONIC, &ts);
   return ts.tv_sec * PROBE_MS_PER_S + ts.tv_nsec * PROBE_MS_PER_S / PROBE_NS_PER_S;
}

static GLuint
compile_shader(GLenum type, const char *src)
{
   GLuint s = glCreateShader(type);
   GLint ok = 0;

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      char log[PROBE_JT_LINE_MAX];

      glGetShaderInfoLog(s, sizeof(log), NULL, log);
      fprintf(stderr, "sgx_fill544: shader compile failed: %s\n", log);
      return 0;
   }
   return s;
}

static GLuint
make_program(const char *fs_src)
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
   glBindAttribLocation(p, 1, "a_uv");
   glLinkProgram(p);
   glGetProgramiv(p, GL_LINK_STATUS, &ok);
   return ok ? p : 0;
}

/* the source pattern: every texel different enough that a wrong address shows */
static unsigned char *
pattern(unsigned w, unsigned h)
{
   unsigned char *px = malloc((size_t)w * h * PROBE_RGBA_BYTES);

   if (!px)
      return NULL;
   for (unsigned y = 0; y < h; y++)
      for (unsigned x = 0; x < w; x++) {
         unsigned char *p = px + ((size_t)y * w + x) * PROBE_RGBA_BYTES;

         p[0] = (unsigned char)((x >> PROBE_PATTERN_X_SHIFT) & PROBE_BYTE_MASK);
         p[1] = (unsigned char)((y >> PROBE_PATTERN_Y_SHIFT) & PROBE_BYTE_MASK);
         p[2] = (unsigned char)((x ^ y) & PROBE_BYTE_MASK);
         p[3] = PROBE_PATTERN_ALPHA;
      }
   return px;
}

static GLuint
make_texture(unsigned w, unsigned h, int mipmapped)
{
   unsigned char *px = pattern(w, h);
   GLuint t;

   if (!px)
      return 0;
   glGenTextures(1, &t);
   glBindTexture(GL_TEXTURE_2D, t);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)w, (GLsizei)h, 0, GL_RGBA,
                GL_UNSIGNED_BYTE, px);
   free(px);
   if (mipmapped)
      glGenerateMipmap(GL_TEXTURE_2D);
   /* a compositor's sampling: nearest, clamped (one level read, LOD 0 here) */
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                   mipmapped ? GL_NEAREST_MIPMAP_NEAREST : GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   return t;
}

/* the jobs in the ring, oldest first; returns how many (0 with no ring) */
static unsigned
read_jobs(const char *path, struct probe_job *jobs, unsigned max)
{
   char line[PROBE_JT_LINE_MAX];
   unsigned n = 0;
   FILE *f = fopen(path, "r");

   if (!f)
      return 0;
   while (n < max && fgets(line, sizeof(line), f)) {
      struct probe_job j;
      char kind[PROBE_JT_LINE_MAX];
      unsigned long long client, submit, queued, run;
      unsigned cores, tx, ty, kicks;

      if (line[0] == '#')
         continue;
      if (sscanf(line, "%llu %s %llu %u %u %u %u %llu %llu %llu %llu %llu %llu %llu %u %u %u",
                 &j.id, kind, &client, &cores, &tx, &ty, &kicks, &submit, &queued, &run,
                 &j.ta_start_ns, &j.ta_end_ns, &j.kick_ns, &j.end_ns, &j.ticks0, &j.ticks_c0,
                 &j.ticks_c1) != PROBE_JT_COLUMNS)
         continue;
      if (strncmp(kind, "render", strlen("render")))
         continue;
      jobs[n++] = j;
   }
   fclose(f);
   return n;
}

static int
cmp_double(const void *a, const void *b)
{
   double x = *(const double *)a, y = *(const double *)b;

   return x < y ? -1 : x > y;
}

static double
median(double *v, unsigned n)
{
   if (!n)
      return 0.0;
   qsort(v, n, sizeof(*v), cmp_double);
   return v[n / 2];
}

static unsigned long long
last_id(const char *path, struct probe_job *jobs)
{
   unsigned n = read_jobs(path, jobs, PROBE_JT_JOBS_MAX);

   return n ? jobs[n - 1].id : 0;
}

/* a quad of the target in clip space, x0..x1, y0..y1, texture u to umax, v to vmax */
static void
quad(float *v, float x0, float y0, float x1, float y1, float umax, float vmax)
{
   const float c[PROBE_VERTS_QUAD][PROBE_VERTEX_FLOATS] = {
      {x0, y0, 0, 0}, {x1, y0, umax, 0}, {x0, y1, 0, vmax},
      {x0, y1, 0, vmax}, {x1, y0, umax, 0}, {x1, y1, umax, vmax},
   };

   memcpy(v, c, sizeof(c));
}

int
main(int argc, char **argv)
{
   unsigned w = PROBE_TARGET_W_DEFAULT, h = PROBE_TARGET_H_DEFAULT;
   unsigned frames = PROBE_FRAMES_DEFAULT;
   unsigned cores[PROBE_CORES_MAX] = {2, 1}, n_cores = 2;
   const char *only = NULL;
   char jt[PROBE_JT_LINE_MAX] = "";
   static struct probe_job jobs[PROBE_JT_JOBS_MAX];
   EGLDisplay dpy;
   EGLConfig cfg;
   EGLSurface surf;
   EGLContext ctx;
   EGLint nc, major, minor;
   GLuint progs[PROG_COUNT] = {0}, tex_lin, tex_twi, vbo;
   int failed = 0;

   for (int a = 1; a < argc && a <= PROBE_ARGS_MAX; a++) {
      const char *s = argv[a];

      if (!strncmp(s, "size=", strlen("size="))) {
         if (sscanf(s + strlen("size="), "%ux%u", &w, &h) != 2 || !w || !h ||
             w > PROBE_TARGET_PX_MAX || h > PROBE_TARGET_PX_MAX) {
            fprintf(stderr, "sgx_fill544: bad size '%s'\n", s);
            return 2;
         }
      } else if (!strncmp(s, "frames=", strlen("frames="))) {
         frames = (unsigned)atoi(s + strlen("frames="));
         if (!frames || frames > PROBE_FRAMES_MAX) {
            fprintf(stderr, "sgx_fill544: frames 1..%u\n", PROBE_FRAMES_MAX);
            return 2;
         }
      } else if (!strncmp(s, "cores=", strlen("cores="))) {
         const char *p = s + strlen("cores=");

         n_cores = 0;
         while (*p && n_cores < PROBE_CORES_MAX) {
            cores[n_cores++] = (unsigned)strtoul(p, (char **)&p, 10);
            if (*p == ',')
               p++;
         }
      } else if (!strncmp(s, "only=", strlen("only="))) {
         only = s + strlen("only=");
      } else if (!strncmp(s, "jt=", strlen("jt="))) {
         snprintf(jt, sizeof(jt), "%s", s + strlen("jt="));
      } else {
         fprintf(stderr, "sgx_fill544: usage: sgx_fill544 [size=WxH] [frames=N] [cores=2,1] "
                         "[only=a,b] [jt=PATH]\n");
         return 2;
      }
   }
   if (!jt[0]) {
      glob_t g;

      if (!glob(PROBE_JT_GLOB, 0, NULL, &g) && g.gl_pathc)
         snprintf(jt, sizeof(jt), "%s", g.gl_pathv[0]);
      globfree(&g);
   }
   if (!jt[0])
      fprintf(stderr, "sgx_fill544: no job ring (%s): wall times only\n", PROBE_JT_GLOB);

   {
      PFNEGLGETPLATFORMDISPLAYEXTPROC gpd = (PFNEGLGETPLATFORMDISPLAYEXTPROC)
         eglGetProcAddress("eglGetPlatformDisplayEXT");
      static const EGLint cattr[] = {
         EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
         EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE,
      };
      EGLint sattr[] = {EGL_WIDTH, (EGLint)w, EGL_HEIGHT, (EGLint)h, EGL_NONE};
      static const EGLint xattr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};

      dpy = gpd ? gpd(PROBE_EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL)
                : eglGetDisplay(EGL_DEFAULT_DISPLAY);
      if (!dpy || !eglInitialize(dpy, &major, &minor) ||
          !eglChooseConfig(dpy, cattr, &cfg, 1, &nc) || !nc) {
         fprintf(stderr, "sgx_fill544: no EGL display or config\n");
         return 2;
      }
      eglBindAPI(EGL_OPENGL_ES_API);
      surf = eglCreatePbufferSurface(dpy, cfg, sattr);
      ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xattr);
      if (!surf || !ctx || !eglMakeCurrent(dpy, surf, surf, ctx)) {
         fprintf(stderr, "sgx_fill544: no context\n");
         return 2;
      }
   }
   glDisable(GL_DITHER);
   glDisable(GL_DEPTH_TEST);
   glDisable(GL_CULL_FACE);
   glViewport(0, 0, (GLsizei)w, (GLsizei)h);
   progs[PROG_SOLID] = make_program(fs_solid);
   progs[PROG_RGBA] = make_program(fs_rgba);
   progs[PROG_RGBX] = make_program(fs_rgbx);
   tex_lin = make_texture(w, h, 0);
   tex_twi = make_texture(PROBE_TWI_SIZE_PX, PROBE_TWI_SIZE_PX, 1);
   if (!progs[PROG_SOLID] || !progs[PROG_RGBA] || !progs[PROG_RGBX] || !tex_lin || !tex_twi) {
      fprintf(stderr, "sgx_fill544: no program or texture\n");
      return 2;
   }
   glGenBuffers(1, &vbo);
   glBindBuffer(GL_ARRAY_BUFFER, vbo);
   glEnableVertexAttribArray(0);
   glEnableVertexAttribArray(1);

   printf("# sgx_fill544 %ux%u, %u frames a variant after %u, ring %s\n", w, h, frames,
          PROBE_WARMUP_FRAMES, jt[0] ? jt : "none");
   printf("# variant cores jobs 3d_us tick_us ta_us c0_us c1_us wall_ms center\n");
   for (unsigned ci = 0; ci < n_cores; ci++) {
      char cv[PROBE_CORES_ARG_BYTES];

      snprintf(cv, sizeof(cv), "%u", cores[ci]);
      setenv(PROBE_ENV_CORES, cv, 1);
      for (unsigned vi = 0; vi < PROBE_VARIANTS; vi++) {
         const struct probe_variant *v = &variants[vi];
         float verts[PROBE_VERTS_QUAD * PROBE_VERTEX_FLOATS];
         unsigned n_verts = PROBE_VERTS_QUAD;
         double t3d[PROBE_JT_JOBS_MAX], tick[PROBE_JT_JOBS_MAX], tta[PROBE_JT_JOBS_MAX];
         double tc0[PROBE_JT_JOBS_MAX], tc1[PROBE_JT_JOBS_MAX], wall[PROBE_FRAMES_MAX];
         unsigned long long since;
         unsigned n, k = 0;
         unsigned char center[PROBE_RGBA_BYTES] = {0};
         GLenum err;

         if (only && !strstr(only, v->name))
            continue;
         if (v->geom == GEOM_TRI) {
            const float tx = -1.0f + 2.0f * PROBE_TRI_PX / (float)w;
            const float ty = -1.0f + 2.0f * PROBE_TRI_PX / (float)h;
            const float t[PROBE_VERTS_TRI][PROBE_VERTEX_FLOATS] = {
               {-1, -1, 0, 0}, {tx, -1, 1, 0}, {-1, ty, 0, 1},
            };

            memcpy(verts, t, sizeof(t));
            n_verts = PROBE_VERTS_TRI;
         } else if (v->geom == GEOM_WIN) {
            const float hx = (float)PROBE_WIN_W_PX / (float)w, hy = (float)PROBE_WIN_H_PX / (float)h;

            quad(verts, -hx, -hy, hx, hy, 1.0f, 1.0f);
         } else {
            quad(verts, -1, -1, 1, 1, 1.0f, v->src == SRC_TWI ? PROBE_TWI_V_MAX : 1.0f);
         }
         glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(n_verts * PROBE_VERTEX_FLOATS * sizeof(float)),
                      verts, GL_STATIC_DRAW);
         glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, PROBE_VERTEX_FLOATS * sizeof(float),
                               (void *)0);
         glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, PROBE_VERTEX_FLOATS * sizeof(float),
                               (void *)(2 * sizeof(float)));
         if (v->prog != PROG_NONE) {
            GLuint p = progs[v->prog];

            glUseProgram(p);
            glUniform1f(glGetUniformLocation(p, "view_alpha"), PROBE_VIEW_ALPHA);
            if (v->prog == PROG_SOLID)
               glUniform4f(glGetUniformLocation(p, "unicolor"), PROBE_FLAT_R, PROBE_FLAT_G,
                           PROBE_FLAT_B, PROBE_FLAT_A);
            else
               glUniform1i(glGetUniformLocation(p, "tex"), 0);
         }
         glBindTexture(GL_TEXTURE_2D, v->src == SRC_TWI ? tex_twi : tex_lin);
         if (v->blend) {
            glEnable(GL_BLEND);
            glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
         } else {
            glDisable(GL_BLEND);
         }
         glClearColor(PROBE_CLEAR_R, PROBE_CLEAR_G, PROBE_CLEAR_B, PROBE_CLEAR_A);
         since = 0;
         for (unsigned f = 0; f < PROBE_WARMUP_FRAMES + frames; f++) {
            double t0;

            if (f == PROBE_WARMUP_FRAMES) {
               glFinish();
               since = jt[0] ? last_id(jt, jobs) : 0;
            }
            t0 = now_ms();
            if (v->clear)
               glClear(GL_COLOR_BUFFER_BIT);
            if (v->geom != GEOM_NONE)
               glDrawArrays(GL_TRIANGLES, 0, (GLsizei)n_verts);
            glFinish();
            if (f >= PROBE_WARMUP_FRAMES)
               wall[f - PROBE_WARMUP_FRAMES] = now_ms() - t0;
         }
         glReadPixels((GLint)(w / 2), (GLint)(h / 2), 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, center);
         err = glGetError();
         failed |= err != GL_NO_ERROR;
         n = jt[0] ? read_jobs(jt, jobs, PROBE_JT_JOBS_MAX) : 0;
         for (unsigned i = 0; i < n; i++) {
            const struct probe_job *j = &jobs[i];

            if (j->id <= since || k >= frames)
               continue;
            t3d[k] = (double)(j->end_ns - j->kick_ns) / PROBE_NS_PER_US;
            tick[k] = j->ticks0 * PROBE_US_PER_S / PROBE_TIMER_HZ;
            tta[k] = j->ta_end_ns ? (double)(j->ta_end_ns - j->ta_start_ns) / PROBE_NS_PER_US : 0;
            tc0[k] = j->ticks_c0 * PROBE_US_PER_S / PROBE_TIMER_HZ;
            tc1[k] = j->ticks_c1 * PROBE_US_PER_S / PROBE_TIMER_HZ;
            k++;
         }
         printf("%-10s %u %3u %8.1f %8.1f %7.1f %8.1f %8.1f %7.2f %02x%02x%02x%02x%s\n", v->name,
                cores[ci], k, median(t3d, k), median(tick, k), median(tta, k), median(tc0, k),
                median(tc1, k), median(wall, frames), center[0], center[1], center[2], center[3],
                err != GL_NO_ERROR ? " GL-ERROR" : "");
         fflush(stdout);
      }
   }
   unsetenv(PROBE_ENV_CORES);
   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglTerminate(dpy);
   return failed;
}
