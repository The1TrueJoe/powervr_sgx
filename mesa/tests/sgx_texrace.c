/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_texrace: a texture changed while renders that sample it are still queued: every frame must
 * show its own version. Each frame changes the texture, draws it over an FBO of its own with a
 * heavy program (TAPS samples spread over the texture, "layers" blended draws with alpha 1, which
 * the hardware can't drop) and flushes; after "flight" frames all of them are read back, and each
 * pixel is compared with its frame's color. A wrong pixel that has another frame's color is
 * counted apart: the texture was rewritten under the render.
 *
 *   sgx_texrace MODE [tex=N] [target=N] [frames=N] [flight=N] [layers=N] [clamp] [mips] [finish]
 *                  [clear] [norender] [close]
 *
 * MODE: sub      glTexSubImage2D of the whole texture
 *       image    glTexImage2D
 *       partial  glTexSubImage2D of one of CELLS x CELLS cells a frame; each cell keeps its color
 *       shared   as sub, the frames drawn in turns by two contexts that share the texture
 *       inframe  INFRAME_UPDATES updates a frame, a column of the target drawn after each
 *       freed    as inframe, each update a new texture, deleted once its column is drawn: what the
 *                frame being recorded reads must not be given to the next one
 *       cube     the six faces' level 0 of a mipmapped cube map, sampled without mipmapping
 *       render   a new texture a frame, uploaded to, then rendered into: its left half gets a color of
 *                its own (clear: the whole of it another one before that); the rest keeps the upload
 *       both     as sub, the left half of the target drawn with CLAMP_TO_EDGE and the right with REPEAT:
 *                one texture sampled in its rows and through its copy
 *       vertex   as sub, the texture read by the vertex program alone (vertex texture fetch)
 *       depth    as sub, a depth texture
 *       depthrt  a depth texture that a render of each frame's writes
 *       units    UNITS textures changed a frame, one a unit, and a cell of the target for each: every unit's
 *                reads are in the one program, the cell's weights pick its own
 *       vunits   as units, read by the vertex program
 * norender: in mode render, the driver was told to have no memory for what it renders into
 *   (SGX_ROWS544_FAIL=<tex>): the renders are left out and the whole texture keeps the upload.
 * flight: 1 to FLIGHT_MAX frames before the read-back (how many the driver queues: SGX_SLOTS).
 * clamp: CLAMP_TO_EDGE, not REPEAT: the SGX544 driver samples such a texture of one level in its rows,
 *   any other 2D one through a twiddled copy. mips: every level, sampled NEAREST_MIPMAP_NEAREST,
 *   glGenerateMipmap after each change.
 * close: the display is closed at the end (the context released, eglTerminate), not left to the exit.
 * finish: glFinish before each change, which must pass whatever the driver does: the control.
 *
 * Prints wrong frames and pixels, the ms a frame of the texture calls alone, and the ms a frame (the change, the draw and the flush, and the
 * wait for the last, without the read-back); exit 0 when every pixel of every frame is right.
 *
 * Build: zig cc -target arm-linux-musleabihf -mcpu=cortex_a8 -O2 -I<mesa>/include sgx_texrace.c
 *   -L<lib> -lEGL -lGLESv2 -o sgx_texrace. Run with EGL_PLATFORM=surfaceless.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>

#define TEX_PX_DEFAULT    512
#define TARGET_PX_DEFAULT 1024
#define FRAMES_DEFAULT    48
#define FLIGHT_DEFAULT    4
#define FLIGHT_MAX        8
#define LAYERS_DEFAULT    6
#define CELLS             4
#define INFRAME_UPDATES   8
#define UNITS             (CELLS * CELLS)
#define UNITS_SRC_BYTES   2048
#define CUBE_FACES        6
#define RENDER_VERSIONS   3     /* mode render's a frame: the upload, the clear, the left half */
#define HALVES            2
#define CONTEXTS_MAX      2
#define QUAD_VERTS        4
#define RGBA_BYTES        4
#define TOLERANCE         1     /* a channel's, for the average of the taps */
#define MAX_PX            2048
#define EXIT_SETUP        2

enum mode { MODE_SUB, MODE_IMAGE, MODE_PARTIAL, MODE_SHARED, MODE_INFRAME, MODE_CUBE, MODE_FREED,
            MODE_RENDER, MODE_BOTH, MODE_VERTEX, MODE_DEPTH, MODE_DEPTHRT, MODE_UNITS, MODE_VUNITS, N_MODES };
static const char *const mode_names[N_MODES] = {"sub", "image", "partial", "shared", "inframe", "cube", "freed",
                                                 "render", "both", "vertex", "depth", "depthrt", "units", "vunits"};

static const char vs_src[] =
   "attribute vec4 a;\n"
   "varying vec2 v;\n"
   "void main() { gl_Position = vec4(a.xy, 0.0, 1.0); v = a.zw; }\n";
/* the same color from anywhere in the texture */
static const char fs_whole_src[] =
   "precision highp float;\n"
   "varying vec2 v;\n"
   "uniform sampler2D s;\n"
   "void main() {\n"
   "   vec4 c = texture2D(s, v) + texture2D(s, v.yx);\n"
   "   c += texture2D(s, 1.0 - v) + texture2D(s, vec2(1.0 - v.y, v.x));\n"
   "   gl_FragColor = vec4(c.rgb * 0.25, 1.0);\n"
   "}\n";
/* each cell its own: the taps at one place */
static const char fs_cells_src[] =
   "precision highp float;\n"
   "varying vec2 v;\n"
   "uniform sampler2D s;\n"
   "void main() { gl_FragColor = vec4(texture2D(s, v).rgb, 1.0); }\n";
static const char fs_cube_src[] =
   "precision highp float;\n"
   "varying vec2 v;\n"
   "uniform samplerCube s;\n"
   "void main() {\n"
   "   vec2 p = v * 2.0 - 1.0;\n"
   "   vec4 c = textureCube(s, vec3(1.0, p)) + textureCube(s, vec3(p, 1.0));\n"
   "   c += textureCube(s, vec3(-1.0, p)) + textureCube(s, vec3(p, -1.0));\n"
   "   gl_FragColor = vec4(c.rgb * 0.25, 1.0);\n"
   "}\n";

/* the same four taps in the vertex program */
static const char vs_fetch_src[] =
   "attribute vec4 a;\n"
   "uniform sampler2D s;\n"
   "varying vec4 c;\n"
   "void main() {\n"
   "   vec2 v = a.zw;\n"
   "   gl_Position = vec4(a.xy, 0.0, 1.0);\n"
   "   c = texture2D(s, v) + texture2D(s, v.yx);\n"
   "   c += texture2D(s, 1.0 - v) + texture2D(s, vec2(1.0 - v.y, v.x));\n"
   "   c *= 0.25;\n"
   "}\n";
static const char fs_vertex_src[] =
   "precision highp float;\n"
   "varying vec4 c;\n"
   "void main() { gl_FragColor = vec4(c.rgb, 1.0); }\n";
/* a depth texture: its depth as a grey */
static const char fs_depth_src[] =
   "precision highp float;\n"
   "varying vec2 v;\n"
   "uniform sampler2D s;\n"
   "void main() {\n"
   "   float d = texture2D(s, v).r + texture2D(s, v.yx).r;\n"
   "   d += texture2D(s, 1.0 - v).r + texture2D(s, vec2(1.0 - v.y, v.x)).r;\n"
   "   gl_FragColor = vec4(vec3(d * 0.25), 1.0);\n"
   "}\n";
/* what writes it (depthrt): the quad at the depth in a.z */
static const char vs_z_src[] =
   "attribute vec4 a;\n"
   "void main() { gl_Position = vec4(a.xyz, 1.0); }\n";
static const char fs_z_src[] =
   "precision mediump float;\n"
   "void main() { gl_FragColor = vec4(1.0); }\n";

static EGLDisplay dpy;
static EGLContext ctxs[CONTEXTS_MAX];
static unsigned tex_px = TEX_PX_DEFAULT, target_px = TARGET_PX_DEFAULT;
static unsigned frames = FRAMES_DEFAULT, flight = FLIGHT_DEFAULT, layers = LAYERS_DEFAULT;
static bool finish_first, clamp, mips, clear_first, no_render, close_display;
static enum mode mode;
static double upload_ms; /* in the texture calls */
static uint8_t *texels, *pixels;
static GLuint tex, tex_fbo, unit_tex[UNITS];
static GLint weights_loc;
static GLuint fbos[CONTEXTS_MAX][FLIGHT_MAX];
static GLuint prog, z_prog, z_fbo; /* (the depth texture's own render: depthrt) */

static bool
mode_depth(void)
{
   return mode == MODE_DEPTH || mode == MODE_DEPTHRT;
}

static bool
mode_units(void)
{
   return mode == MODE_UNITS || mode == MODE_VUNITS;
}

static double
now_ms(void)
{
   struct timespec t;

   clock_gettime(CLOCK_MONOTONIC, &t);
   return t.tv_sec * 1e3 + t.tv_nsec * 1e-6;
}

/* version i's color: no two of 256 running ones alike, and neighbors far apart */
static void
color(unsigned i, uint8_t c[RGBA_BYTES])
{
   c[0] = (uint8_t)(i * 97 + 13);
   c[1] = (uint8_t)(i * 59 + 101);
   c[2] = (uint8_t)(i * 31 + 200);
   if (mode_depth())
      c[1] = c[2] = c[0]; /* a grey */
   c[3] = 0xff;
}

static void
fill(unsigned i, unsigned n)
{
   uint8_t c[RGBA_BYTES];

   color(i, c);
   if (mode_depth())
      c[3] = c[0]; /* a GL_UNSIGNED_INT depth of c[0] / 255 */
   for (unsigned k = 0; k < n; k++)
      memcpy(texels + k * RGBA_BYTES, c, RGBA_BYTES);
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
      char log[1024] = "";

      glGetShaderInfoLog(s, sizeof(log), NULL, log);
      printf("shader: %s\n", log);
      exit(EXIT_SETUP);
   }
   return s;
}

static GLuint
program(const char *vs, const char *fs)
{
   GLuint p = glCreateProgram();
   GLint ok = 0;

   glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
   glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   glBindAttribLocation(p, 0, "a");
   glLinkProgram(p);
   glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      printf("link failed\n");
      exit(EXIT_SETUP);
   }
   return p;
}

/* units: the program that reads every unit, in its fragment or its vertex shader */
static GLuint
units_program(void)
{
   const bool vertex = mode == MODE_VUNITS;
   char src[UNITS_SRC_BYTES];
   int n = snprintf(src, sizeof(src), "%suniform sampler2D s[%d];\nuniform vec4 w[%d];\n%s",
                    vertex ? "attribute vec4 a;\nvarying vec4 c;\n" : "precision highp float;\nvarying vec2 v;\n",
                    UNITS, UNITS / 4,
                    vertex ? "void main() {\n   vec2 v = a.zw;\n   gl_Position = vec4(a.xy, 0.0, 1.0);\n   c = vec4(0.0);\n"
                           : "void main() {\n   vec4 c = vec4(0.0);\n");

   for (unsigned u = 0; u < UNITS; u++)
      n += snprintf(src + n, sizeof(src) - n, "   c += texture2D(s[%u], v) * w[%u].%c;\n", u, u / 4, "xyzw"[u % 4]);
   snprintf(src + n, sizeof(src) - n, vertex ? "}\n" : "   gl_FragColor = vec4(c.rgb, 1.0);\n}\n");
   return vertex ? program(src, fs_vertex_src) : program(vs_src, src);
}

/* a context's program, state and targets (FBOs aren't shared, programs' state is set once each) */
static void
context_init(unsigned c)
{
   const char *fs = mode == MODE_CUBE      ? fs_cube_src
                    : mode == MODE_PARTIAL || mode == MODE_RENDER ? fs_cells_src
                    : mode == MODE_VERTEX  ? fs_vertex_src
                    : mode_depth()         ? fs_depth_src
                                           : fs_whole_src;

   prog = mode_units() ? units_program() : program(mode == MODE_VERTEX ? vs_fetch_src : vs_src, fs);
   glUseProgram(prog);
   if (mode_units()) {
      GLint samplers[UNITS];

      for (unsigned u = 0; u < UNITS; u++)
         samplers[u] = u;
      glUniform1iv(glGetUniformLocation(prog, "s"), UNITS, samplers);
      weights_loc = glGetUniformLocation(prog, "w");
   } else {
      glUniform1i(glGetUniformLocation(prog, "s"), 0);
   }
   glViewport(0, 0, target_px, target_px);
   glEnableVertexAttribArray(0);
   glEnable(GL_BLEND);
   glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
   glGenFramebuffers(flight, fbos[c]);
   for (unsigned i = 0; i < flight; i++) {
      GLuint rb;

      glGenTextures(1, &rb);
      glBindTexture(GL_TEXTURE_2D, rb);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, target_px, target_px, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      glBindFramebuffer(GL_FRAMEBUFFER, fbos[c][i]);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rb, 0);
      if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
         printf("framebuffer incomplete\n");
         exit(EXIT_SETUP);
      }
   }
}

static GLenum
tex_target(void)
{
   return mode == MODE_CUBE ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;
}

static void
texture_params(void)
{
   glTexParameteri(tex_target(), GL_TEXTURE_MIN_FILTER, mips ? GL_NEAREST_MIPMAP_NEAREST : GL_NEAREST);
   glTexParameteri(tex_target(), GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glTexParameteri(tex_target(), GL_TEXTURE_WRAP_S, clamp || mode == MODE_CUBE ? GL_CLAMP_TO_EDGE : GL_REPEAT);
   glTexParameteri(tex_target(), GL_TEXTURE_WRAP_T, clamp || mode == MODE_CUBE ? GL_CLAMP_TO_EDGE : GL_REPEAT);
}

/* the upload's format and type */
static GLenum
tex_format(void)
{
   return mode_depth() ? GL_DEPTH_COMPONENT : GL_RGBA;
}

static GLenum
tex_type(void)
{
   return mode_depth() ? GL_UNSIGNED_INT : GL_UNSIGNED_BYTE;
}

/* depthrt: the depth texture's framebuffer, with a color buffer of its own */
static void
z_init(void)
{
   GLuint col;

   z_prog = program(vs_z_src, fs_z_src);
   glUseProgram(prog);
   glGenTextures(1, &col);
   glBindTexture(GL_TEXTURE_2D, col);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tex_px, tex_px, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glGenFramebuffers(1, &z_fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, z_fbo);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, col, 0);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, tex, 0);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      printf("depth framebuffer incomplete\n");
      exit(EXIT_SETUP);
   }
   glDepthFunc(GL_ALWAYS);
}

static void
texture_init(void)
{
   fill(0, tex_px * tex_px);
   glGenTextures(1, &tex);
   glBindTexture(tex_target(), tex);
   /* Mesa gives a texture a mip chain by the filter it has when its level 0 comes: set first, a 2D one
    * has the one level it uses; set after, the cube map keeps its chain */
   if (mode != MODE_CUBE)
      texture_params();
   if (mode == MODE_CUBE) {
      for (unsigned f = 0; f < CUBE_FACES; f++)
         for (unsigned l = 0; tex_px >> l; l++)
            glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, l, GL_RGBA, tex_px >> l, tex_px >> l, 0,
                         GL_RGBA, GL_UNSIGNED_BYTE, texels);
   } else {
      glTexImage2D(GL_TEXTURE_2D, 0, tex_format(), tex_px, tex_px, 0, tex_format(), tex_type(), texels);
   }
   if (mode == MODE_CUBE)
      texture_params();
   if (mips)
      glGenerateMipmap(GL_TEXTURE_2D);
}

static void
units_init(void)
{
   fill(0, tex_px * tex_px);
   glGenTextures(UNITS, unit_tex);
   for (unsigned u = 0; u < UNITS; u++) {
      glActiveTexture(GL_TEXTURE0 + u);
      glBindTexture(GL_TEXTURE_2D, unit_tex[u]);
      texture_params();
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tex_px, tex_px, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels);
   }
}

/* the whole target's quad, or column i of n */
static void
quad(GLfloat v[QUAD_VERTS][4], unsigned i, unsigned n)
{
   GLfloat x0 = 2.0f * i / n - 1.0f, x1 = 2.0f * (i + 1) / n - 1.0f;
   const GLfloat q[QUAD_VERTS][4] = {{x0, -1, 0, 0}, {x1, -1, 1, 0}, {x0, 1, 0, 1}, {x1, 1, 1, 1}};

   memcpy(v, q, sizeof(q));
}

static void
draw(const GLfloat v[QUAD_VERTS][4])
{
   glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, v);
   for (unsigned k = 0; k < layers; k++)
      glDrawArrays(GL_TRIANGLE_STRIP, 0, QUAD_VERTS);
}

/* version i's depth over the whole depth texture */
static void
z_draw(unsigned i)
{
   uint8_t c[RGBA_BYTES];
   GLfloat v[QUAD_VERTS][4];

   color(i, c);
   quad(v, 0, 1);
   for (unsigned k = 0; k < QUAD_VERTS; k++)
      v[k][2] = c[0] * 2.0f / 255.0f - 1.0f;
   glBindFramebuffer(GL_FRAMEBUFFER, z_fbo);
   glViewport(0, 0, tex_px, tex_px);
   glEnable(GL_DEPTH_TEST);
   glUseProgram(z_prog);
   glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, v);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, QUAD_VERTS);
   glUseProgram(prog);
   glDisable(GL_DEPTH_TEST);
   glViewport(0, 0, target_px, target_px);
}

/* the version cell c shows after frame f's change (frame f writes version f + 1 to cell f) */
static unsigned
cell_version(unsigned c, unsigned f)
{
   const unsigned n = CELLS * CELLS;

   return f >= c ? (f - c) / n * n + c + 1 : 0;
}

/* the version pixel (x, y) of frame f must show */
static unsigned
want_version(unsigned x, unsigned y, unsigned f)
{
   if (mode == MODE_PARTIAL)
      return cell_version(y * CELLS / target_px * CELLS + x * CELLS / target_px, f);
   if (mode_units())
      return f * UNITS + y * CELLS / target_px * CELLS + x * CELLS / target_px + 1;
   if (mode == MODE_INFRAME || mode == MODE_FREED)
      return f * INFRAME_UPDATES + x * INFRAME_UPDATES / target_px + 1;
   if (mode == MODE_RENDER) {
      const unsigned upload = f * RENDER_VERSIONS + 1;

      if (no_render)
         return upload;
      return x < target_px / HALVES ? upload + 2 : clear_first ? upload + 1 : upload;
   }
   return f + 1;
}

static bool
same(const uint8_t *p, unsigned version)
{
   uint8_t c[RGBA_BYTES];

   color(version, c);
   for (unsigned k = 0; k < 3; k++)
      if (abs(p[k] - c[k]) > TOLERANCE)
         return false;
   return true;
}

/* the bound framebuffer cleared to version i's color */
static void
clear_to(unsigned i)
{
   uint8_t c[RGBA_BYTES];

   color(i, c);
   glClearColor(c[0] / 255.0f, c[1] / 255.0f, c[2] / 255.0f, 1.0f);
   glClear(GL_COLOR_BUFFER_BIT);
}

/* mode render's texture of frame f */
static void
render_into_new(unsigned f)
{
   const unsigned upload = f * RENDER_VERSIONS + 1;
   double t;

   fill(upload, tex_px * tex_px);
   glDeleteTextures(1, &tex);
   glGenTextures(1, &tex);
   glBindTexture(GL_TEXTURE_2D, tex);
   texture_params();
   t = now_ms();
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tex_px, tex_px, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels);
   upload_ms += now_ms() - t;
   if (!tex_fbo)
      glGenFramebuffers(1, &tex_fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, tex_fbo);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
   if (clear_first)
      clear_to(upload + 1);
   glEnable(GL_SCISSOR_TEST);
   glScissor(0, 0, tex_px / HALVES, tex_px);
   clear_to(upload + 2);
   glDisable(GL_SCISSOR_TEST);
}

static void
frame_draw(unsigned f)
{
   const unsigned c = mode == MODE_SHARED ? f % CONTEXTS_MAX : 0;
   double t;
   GLfloat v[QUAD_VERTS][4];

   if (mode == MODE_SHARED) {
      eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctxs[c]);
      glBindTexture(GL_TEXTURE_2D, tex);
   }
   if (finish_first)
      glFinish();
   if (mode == MODE_RENDER)
      render_into_new(f);
   if (mode == MODE_DEPTHRT)
      z_draw(f + 1);
   glBindFramebuffer(GL_FRAMEBUFFER, fbos[c][f % flight]);
   glClear(GL_COLOR_BUFFER_BIT);
   switch (mode) {
   case MODE_SUB:
   case MODE_SHARED:
   case MODE_BOTH:
   case MODE_VERTEX:
   case MODE_DEPTH:
      fill(f + 1, tex_px * tex_px);
      t = now_ms();
      glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, tex_px, tex_px, tex_format(), tex_type(), texels);
      upload_ms += now_ms() - t;
      break;
   case MODE_IMAGE:
      fill(f + 1, tex_px * tex_px);
      t = now_ms();
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tex_px, tex_px, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels);
      upload_ms += now_ms() - t;
      break;
   case MODE_PARTIAL: {
      const unsigned cell = f % (CELLS * CELLS), px = tex_px / CELLS;

      fill(f + 1, px * px);
      t = now_ms();
      glTexSubImage2D(GL_TEXTURE_2D, 0, cell % CELLS * px, cell / CELLS * px, px, px, GL_RGBA,
                      GL_UNSIGNED_BYTE, texels);
      upload_ms += now_ms() - t;
      break;
   }
   case MODE_CUBE:
      fill(f + 1, tex_px * tex_px);
      for (unsigned i = 0; i < CUBE_FACES; i++)
         glTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + i, 0, 0, 0, tex_px, tex_px, GL_RGBA,
                         GL_UNSIGNED_BYTE, texels);
      break;
   case MODE_FREED:
      for (unsigned i = 0; i < INFRAME_UPDATES; i++) {
         fill(f * INFRAME_UPDATES + i + 1, tex_px * tex_px);
         glDeleteTextures(1, &tex);
         glGenTextures(1, &tex);
         glBindTexture(GL_TEXTURE_2D, tex);
         texture_params();
         glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tex_px, tex_px, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels);
         quad(v, i, INFRAME_UPDATES);
         draw(v);
      }
      glFlush();
      return;
   case MODE_UNITS:
   case MODE_VUNITS:
      for (unsigned u = 0; u < UNITS; u++) {
         fill(f * UNITS + u + 1, tex_px * tex_px);
         glActiveTexture(GL_TEXTURE0 + u);
         t = now_ms();
         glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, tex_px, tex_px, GL_RGBA, GL_UNSIGNED_BYTE, texels);
         upload_ms += now_ms() - t;
      }
      for (unsigned u = 0; u < UNITS; u++) {
         const unsigned row = u / CELLS;
         GLfloat w[UNITS] = {0};

         w[u] = 1;
         glUniform4fv(weights_loc, UNITS / 4, w);
         quad(v, u % CELLS, CELLS);
         for (unsigned k = 0; k < QUAD_VERTS; k++)
            v[k][1] = 2.0f * (row + (k >= QUAD_VERTS / 2)) / CELLS - 1.0f;
         draw(v);
      }
      glFlush();
      return;
   case MODE_INFRAME:
      for (unsigned i = 0; i < INFRAME_UPDATES; i++) {
         fill(f * INFRAME_UPDATES + i + 1, tex_px * tex_px);
         glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, tex_px, tex_px, GL_RGBA, GL_UNSIGNED_BYTE, texels);
         quad(v, i, INFRAME_UPDATES);
         draw(v);
      }
      glFlush();
      return;
   default:
      break;
   }
   if (mips)
      glGenerateMipmap(GL_TEXTURE_2D);
   if (mode == MODE_BOTH) {
      for (unsigned i = 0; i < HALVES; i++) {
         clamp = !i;
         texture_params();
         quad(v, i, HALVES);
         draw(v);
      }
   } else {
      quad(v, 0, 1);
      draw(v);
   }
   glFlush();
}

int
main(int argc, char **argv)
{
   unsigned bad_frames = 0, other_frames = 0;
   unsigned long bad_px = 0, other_px = 0;
   double ms = 0;
   EGLConfig cfg;
   EGLint n = 0;

   mode = N_MODES;
   for (unsigned m = 0; argc > 1 && m < N_MODES; m++)
      if (!strcmp(argv[1], mode_names[m]))
         mode = m;
   if (mode == N_MODES) {
      printf("usage: sgx_texrace sub|image|partial|shared|inframe|cube|freed|render|both|vertex|depth|depthrt|units|vunits "
             "[tex=N] [target=N] [frames=N] [flight=N] [layers=N] [clamp] [mips] [finish] [clear] [norender] [close]\n");
      return EXIT_SETUP;
   }
   for (int i = 2; i < argc; i++) {
      if (sscanf(argv[i], "tex=%u", &tex_px) == 1 || sscanf(argv[i], "target=%u", &target_px) == 1 ||
          sscanf(argv[i], "frames=%u", &frames) == 1 || sscanf(argv[i], "flight=%u", &flight) == 1 ||
          sscanf(argv[i], "layers=%u", &layers) == 1)
         continue;
      if (!strcmp(argv[i], "finish")) {
         finish_first = true;
         continue;
      }
      if (!strcmp(argv[i], "clamp")) {
         clamp = true;
         continue;
      }
      if (!strcmp(argv[i], "mips")) {
         mips = true;
         continue;
      }
      if (!strcmp(argv[i], "clear")) {
         clear_first = true;
         continue;
      }
      if (!strcmp(argv[i], "close")) {
         close_display = true;
         continue;
      }
      if (!strcmp(argv[i], "norender")) {
         no_render = true;
         continue;
      }
      printf("unknown argument %s\n", argv[i]);
      return EXIT_SETUP;
   }
   if (tex_px < CELLS || tex_px > MAX_PX || target_px < INFRAME_UPDATES || target_px > MAX_PX ||
       !frames || !flight || flight > FLIGHT_MAX || !layers ||
       (mips && mode != MODE_SUB && mode != MODE_IMAGE && mode != MODE_PARTIAL && mode != MODE_SHARED)) {
      printf("a size or count out of range\n");
      return EXIT_SETUP;
   }
   texels = malloc((size_t)tex_px * tex_px * RGBA_BYTES);
   pixels = malloc((size_t)target_px * target_px * RGBA_BYTES);

   dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   const EGLint ca[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE};
   const EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};

   if (!texels || !pixels || !eglInitialize(dpy, NULL, NULL) || !eglBindAPI(EGL_OPENGL_ES_API) ||
       !eglChooseConfig(dpy, ca, &cfg, 1, &n) || !n) {
      printf("no display or config\n");
      return EXIT_SETUP;
   }
   for (unsigned c = 0; c < (mode == MODE_SHARED ? CONTEXTS_MAX : 1u); c++) {
      ctxs[c] = eglCreateContext(dpy, cfg, c ? ctxs[0] : EGL_NO_CONTEXT, xa);
      if (!ctxs[c] || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctxs[c])) {
         printf("no context %u\n", c);
         return EXIT_SETUP;
      }
      context_init(c);
      if (!c) {
         GLint vertex_units = 0, units = 0;

         glGetIntegerv(GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS, &vertex_units);
         glGetIntegerv(GL_MAX_TEXTURE_IMAGE_UNITS, &units);
         if ((mode == MODE_VERTEX && !vertex_units) || (mode == MODE_VUNITS && vertex_units < UNITS) ||
             (mode == MODE_UNITS && units < UNITS) ||
             (mode_depth() && !strstr((const char *)glGetString(GL_EXTENSIONS), "GL_OES_depth_texture"))) {
            printf("not supported\n");
            return EXIT_SETUP;
         }
         if (mode_units())
            units_init();
         else
            texture_init();
         if (mode == MODE_DEPTHRT)
            z_init();
         glFinish();
      }
   }
   /* the targets' own memory is made by their first render, not in the frames timed below */
   for (unsigned c = 0; c < (mode == MODE_SHARED ? CONTEXTS_MAX : 1u); c++) {
      eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctxs[c]);
      for (unsigned f = 0; f < flight; f++) {
         glBindFramebuffer(GL_FRAMEBUFFER, fbos[c][f]);
         glClear(GL_COLOR_BUFFER_BIT);
      }
      glFinish();
   }
   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctxs[0]);
   if (!mode_units())
      glBindTexture(tex_target(), tex);

   for (unsigned f0 = 0; f0 < frames; f0 += flight) {
      const unsigned f1 = f0 + flight < frames ? f0 + flight : frames;
      double t = now_ms();

      for (unsigned f = f0; f < f1; f++)
         frame_draw(f);
      glFinish();
      ms += now_ms() - t;
      for (unsigned f = f0; f < f1; f++) {
         const unsigned c = mode == MODE_SHARED ? f % CONTEXTS_MAX : 0;
         const unsigned last = want_version(target_px - 1, target_px - 1, f1 - 1);
         unsigned long bad = 0, other = 0;
         uint8_t seen[RGBA_BYTES] = {0}; /* the last wrong pixel, what it should be and the verdict */
         unsigned seen_want = 0, good_want = ~0u;
         uint8_t good[RGBA_BYTES] = {0};
         bool seen_valid = false, seen_other = false;

         if (mode == MODE_SHARED)
            eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctxs[c]);
         glBindFramebuffer(GL_FRAMEBUFFER, fbos[c][f % flight]);
         glReadPixels(0, 0, target_px, target_px, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
         for (unsigned y = 0; y < target_px; y++)
            for (unsigned x = 0; x < target_px; x++) {
               const uint8_t *p = pixels + ((size_t)y * target_px + x) * RGBA_BYTES;
               const unsigned want = want_version(x, y, f);

               if (want != good_want) {
                  color(want, good);
                  good_want = want;
               }
               if (!memcmp(p, good, RGBA_BYTES) || same(p, want))
                  continue;
               if (!bad && bad_frames < FLIGHT_MAX)
                  printf("  frame %u: pixel (%u, %u) is %u %u %u\n", f, x, y, p[0], p[1], p[2]);
               bad++;
               if (seen_valid && seen_want == want && !memcmp(seen, p, RGBA_BYTES)) {
                  other += seen_other;
                  continue;
               }
               const unsigned from =
                  want > FLIGHT_MAX * INFRAME_UPDATES ? want - FLIGHT_MAX * INFRAME_UPDATES : 0;

               seen_other = false;
               for (unsigned v = from; v <= last + CELLS * CELLS && !seen_other; v++)
                  seen_other = v != want && same(p, v);
               memcpy(seen, p, RGBA_BYTES);
               seen_want = want;
               seen_valid = true;
               other += seen_other;
            }
         bad_px += bad;
         other_px += other;
         bad_frames += bad != 0;
         other_frames += other != 0;
      }
   }
   const GLenum err = glGetError();

   printf("RESULT texrace %s tex=%u target=%u flight=%u layers=%u%s%s%s%s%s: %s: %u of %u frames wrong, %lu pixels, "
          "%lu of them another version's (%u frames); %.2f ms/frame; uploads %.3f ms; gl error %#x\n",
          mode_names[mode], tex_px, target_px, flight, layers, clamp ? " clamp" : "", mips ? " mips" : "", finish_first ? " finish" : "",
          clear_first ? " clear" : "", no_render ? " norender" : "",
          bad_frames || err ? "FAIL" : "PASS", bad_frames, frames, bad_px, other_px, other_frames, ms / frames,
          upload_ms / frames, err);
   if (close_display) {
      eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
      eglTerminate(dpy);
   }
   return bad_frames || err;
}
