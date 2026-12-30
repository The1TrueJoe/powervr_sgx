/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_seam544: the NPOT REPEAT seam on the SGX544 (sgx544-a31.md "A repeated NPOT texture does not
 * wrap its last tap"): which texels a LINEAR read takes beside a wrap, and what the driver's
 * padding fill (SGX_NPOT_PAD) changes. A surfaceless EGL context, desktop OpenGL 2.1, one case a run:
 *
 *   probe   for each of 17x13, 63x57, 64x57 (one axis a power of two) and 100x75, without mipmaps and
 *           with them (LINEAR_MIPMAP_NEAREST), three reads: plain (texture2D at the varying: the
 *           PDS's sample), dep (at the varying plus a uniform: the program's smp) and bias (a
 *           uniform bias: smp); each with REPEAT, CLAMP_TO_EDGE and MIRRORED_REPEAT; magnified
 *           ("mag"), minified at level 0 ("min", no mipmaps) or at levels 1 and 2 ("l1", "l2"); along
 *           s and along t. Every pixel of the 64 x 64 target is a read near or across a wrap (the
 *           rows are a fraction of a texel apart), against GL's filter worked out here.
 *   cost    the time of a frame that uploads a 1500 x 1000 NPOT image with REPEAT and draws with it
 *           ("upload"), that uploads its column 0 alone ("col0"), and that fills 1024 x 1024 with it
 *           ("fill"): what SGX_NPOT_PAD=1 costs against 0. Never fails.
 *   decider which pixel of a 2 x 2 takes a branch for all four, and which way the derivatives point from
 *           it: the corner BAND's one-sided band (SGX_NPOT_BAND) must assume. Prints DECIDER (a framebuffer
 *           object) and DECIDER-WINSYS (the pbuffer) lines, each with the SGX_NPOT_BAND that fits; fails
 *           unless one place decides every 2 x 2, the derivatives name their pixels, and the two agree.
 *
 * The probe's texels: R holds a code of the column, G of the row, B the level (LEVEL_STEP each),
 * A 255. Column 0's code is CODE_FIRST, the last column's CODE_LAST, the others a ramp between. With
 * SGX_NPOT_PAD=2 the driver marks the padding (sgx_tex544.h SGX544_PAD_MARK_*): R and B by the
 * padding column, G by the padding row, A 0. Each wrong pixel is matched against the texel pairs a
 * sampler might have taken, and named by them:
 *   WRAPS        (in a name with another) one tap the right one
 *   LAST-AGAIN   past the last texel's center, the last texel with itself (or clamped to it: the two
 *                give the same value)
 *   FIRST-AGAIN  before the first texel's center, the first texel with itself
 *   PAD-NEXT     the first padding column (row): the tap past the last texel is not wrapped and
 *                reads the padding. SGX_NPOT_PAD=1 puts column 0 there, so this is what it fixes
 *   PAD-END      the last padding column (row): the tap before the first texel wraps at the padded size
 *   PAD-MID      another padding column (row)
 *   OTHER        none of them
 * With SGX_NPOT_PAD=0 the padding holds the last texel, so LAST-AGAIN and PAD-NEXT look the same (both
 * names are given); with 1 the first padding column holds the first texel. Run it with 2 to tell
 * them apart, then with 1 to see the fix: every REPEAT line 0 wrong; CLAMP and MIRROR lines must stay
 * 0 wrong (a clamped or mirrored tap that read the first padding column would now be wrong).
 *
 * Prints a SIZE line a texture, a SUMMARY a wrap, the RESULT line, then a line a draw (a run on the tablet
 * keeps the first 80 lines); exit 0 when every read is right.
 *
 * Build (armhf, musl, against an -Dopengl=true Mesa):
 *   zig cc -target arm-linux-musleabihf -mcpu=cortex_a8 -O2 \
 *     -I<mesa armhf install>/usr/include mesa/tests/sgx_seam544.c \
 *     -L<mesa armhf install>/usr/lib -lEGL -lm -o sgx_seam544
 * Run with EGL_PLATFORM=surfaceless:
 *   SGX_NPOT_PAD=0|1|2 sgx_seam544 probe|cost|decider
 * Since the program filters such axes itself (SGX_NPOT_WRAP, default on) every line must be 0 wrong;
 * SGX_NPOT_WRAP=0 shows the sampler's fault again, and SGX_NPOT_CHAIN=0 the old mipmap layout.
 */

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SM_EGL_PLATFORM_SURFACELESS 0x31DD /* EGL_PLATFORM_SURFACELESS_MESA */
#define SM_PX           64u                /* the target's side */
#define SM_CHANNELS     4u
#define SM_FULL         255
/* the texel codes: column 0, the last column, the ramp between, a level's blue */
#define CODE_FIRST      0
#define CODE_LAST       128
#define CODE_RAMP_LO    24
#define CODE_RAMP_HI    104
#define LEVEL_STEP      40
/* the driver's padding marks (sgx_tex544.h SGX544_PAD_MARK_*) and SGX_NPOT_PAD's modes */
#define MARK_NEXT       0xff
#define MARK_END        0xc0
#define MARK_MID        0xe0
#define MARK_ALPHA      0x00
#define PAD_ENV         "SGX_NPOT_PAD"
/* the driver's switches of the program's own filter (sgx544-a31.md "The program filters a repeated NPOT
 * axis itself") and of the chain's layout, printed for the log */
#define WRAP_ENV        "SGX_NPOT_WRAP"
#define CHAIN_ENV       "SGX_NPOT_CHAIN"
#define BAND_ENV        "SGX_NPOT_BAND"
#define LEAN_ENV        "SGX_NPOT_LEAN"
#define PAD_MODE_LAST   0
#define PAD_MODE_WRAP   1
#define PAD_MODE_MARK   2
/* how far from the worked-out value a channel may be (of 255): the sampler's weights are in 64ths of
 * codes at most CODE_LAST apart, and a pair matches within PAIR_TOL at a weight a 64th either way */
#define SM_TOL          3
#define PAIR_TOL        2
#define WEIGHT_STEPS    64
#define WEIGHT_SLACK    1
/* the reads' spans, in level-0 texels over the target's width, and the rows' drift (in texels of the
 * level read) from the top row to the bottom one */
#define SPAN_MAG        3.0f
#define LOD_MIN         0.75f /* min, l1: level 0 minified, or level 1 by NEAREST mip */
#define LOD_L2          1.75f
#define ROW_DRIFT       1.0f
#define LEVELS_MAX      8u
#define NAMES_MAX       8u    /* the distinct names of a draw's wrong pixels, counted */
#define NAME_CHARS      48u
#define EXAMPLE_CHARS   160u
#define LOG_CHARS       512u
/* cost */
#define COST_W          1500u
#define COST_H          1000u
#define COST_FILL_PX    1024u
#define COST_WARMUP     3u
#define COST_FRAMES     20u
#define US_PER_S        1e6
#define NS_PER_US       1e3

#define SM_FUNCS(X)                                                                            \
   X(const GLubyte *, glGetString, (GLenum))                                                   \
   X(GLenum, glGetError, (void))                                                               \
   X(void, glViewport, (GLint, GLint, GLsizei, GLsizei))                                       \
   X(void, glClearColor, (GLfloat, GLfloat, GLfloat, GLfloat))                                 \
   X(void, glClear, (GLbitfield))                                                              \
   X(void, glFinish, (void))                                                                   \
   X(void, glReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *))             \
   X(void, glPixelStorei, (GLenum, GLint))                                                     \
   X(void, glGenTextures, (GLsizei, GLuint *))                                                 \
   X(void, glDeleteTextures, (GLsizei, const GLuint *))                                        \
   X(void, glBindTexture, (GLenum, GLuint))                                                    \
   X(void, glTexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum,       \
                          const void *))                                                       \
   X(void, glTexSubImage2D, (GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum,    \
                             const void *))                                                    \
   X(void, glTexParameteri, (GLenum, GLenum, GLint))                                           \
   X(void, glGenFramebuffers, (GLsizei, GLuint *))                                             \
   X(void, glDeleteFramebuffers, (GLsizei, const GLuint *))                                    \
   X(void, glBindFramebuffer, (GLenum, GLuint))                                                \
   X(void, glFramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint))                    \
   X(GLenum, glCheckFramebufferStatus, (GLenum))                                               \
   X(GLuint, glCreateShader, (GLenum))                                                         \
   X(void, glShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *))            \
   X(void, glCompileShader, (GLuint))                                                          \
   X(void, glGetShaderiv, (GLuint, GLenum, GLint *))                                           \
   X(void, glGetShaderInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))                         \
   X(GLuint, glCreateProgram, (void))                                                          \
   X(void, glAttachShader, (GLuint, GLuint))                                                   \
   X(void, glBindAttribLocation, (GLuint, GLuint, const GLchar *))                             \
   X(void, glLinkProgram, (GLuint))                                                            \
   X(void, glGetProgramiv, (GLuint, GLenum, GLint *))                                          \
   X(void, glGetProgramInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))                        \
   X(void, glUseProgram, (GLuint))                                                             \
   X(GLint, glGetUniformLocation, (GLuint, const GLchar *))                                    \
   X(void, glUniform1i, (GLint, GLint))                                                        \
   X(void, glUniform1f, (GLint, GLfloat))                                                      \
   X(void, glUniform2f, (GLint, GLfloat, GLfloat))                                             \
   X(void, glVertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *))   \
   X(void, glEnableVertexAttribArray, (GLuint))                                                \
   X(void, glDrawArrays, (GLenum, GLint, GLsizei))

#define SM_DECL(ret, name, args) static ret(*p_##name) args;
SM_FUNCS(SM_DECL)

static int bad;     /* wrong reads and failed steps */
/* the probe's line a draw, printed after the RESULT line (a run keeps the first lines of the output) */
static FILE *detail;
static char *detail_buf;
static size_t detail_len;
static int pad_mode; /* SGX_NPOT_PAD as the driver reads it */

static void
load_funcs(void)
{
#define SM_LOAD(ret, name, args)                                                               \
   p_##name = (ret(*) args)eglGetProcAddress(#name);                                           \
   if (!p_##name) {                                                                            \
      fprintf(stderr, "no %s\n", #name);                                                       \
      exit(2);                                                                                 \
   }
   SM_FUNCS(SM_LOAD)
}

static int
context(void)
{
   PFNEGLGETPLATFORMDISPLAYEXTPROC gpd =
      (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
   EGLDisplay dpy = gpd ? gpd(SM_EGL_PLATFORM_SURFACELESS, EGL_DEFAULT_DISPLAY, NULL) : EGL_NO_DISPLAY;
   const EGLint cfg_attr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
                              EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                              EGL_NONE};
   const EGLint pb_attr[] = {EGL_WIDTH, SM_PX, EGL_HEIGHT, SM_PX, EGL_NONE};
   EGLConfig cfg;
   EGLint n = 0;

   if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, NULL, NULL) || !eglBindAPI(EGL_OPENGL_API) ||
       !eglChooseConfig(dpy, cfg_attr, &cfg, 1, &n) || !n) {
      fprintf(stderr, "no surfaceless config\n");
      return 0;
   }
   EGLSurface s = eglCreatePbufferSurface(dpy, cfg, pb_attr);
   EGLContext c = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, NULL);

   if (s == EGL_NO_SURFACE || c == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, s, s, c)) {
      fprintf(stderr, "no GL context (0x%x)\n", eglGetError());
      return 0;
   }
   load_funcs();
   return 1;
}

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = p_glCreateShader(type);
   GLint ok = 0;
   char log[LOG_CHARS];

   p_glShaderSource(s, 1, &src, NULL);
   p_glCompileShader(s);
   p_glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      p_glGetShaderInfoLog(s, sizeof(log), NULL, log);
      printf("compile: %s\n", log);
      bad++;
   }
   return s;
}

/* ---- the reads ---- */

enum sm_kind { SM_PLAIN, SM_DEP, SM_BIAS, SM_KINDS };
static const char *const kind_names[SM_KINDS] = {"plain", "dep", "bias"};

/* uv = o + dx * x + dy * y over the target (x, y from 0 to 1) */
static const char *const sm_vs = "attribute vec2 pos;\n"
                                 "uniform vec2 o, dx, dy;\n"
                                 "varying vec2 uv;\n"
                                 "void main() { uv = o + dx * (pos.x * 0.5 + 0.5) + dy * (pos.y * 0.5 + 0.5);"
                                 " gl_Position = vec4(pos, 0.0, 1.0); }\n";
static const char *const sm_fs[SM_KINDS] = {
   "uniform sampler2D s;\nvarying vec2 uv;\n"
   "void main() { gl_FragColor = texture2D(s, uv); }\n",
   /* (shift is 0: a coordinate worked out in the program) */
   "uniform sampler2D s;\nuniform vec2 shift;\nvarying vec2 uv;\n"
   "void main() { gl_FragColor = texture2D(s, uv + shift); }\n",
   /* (bias is 0) */
   "uniform sampler2D s;\nuniform float bias;\nvarying vec2 uv;\n"
   "void main() { gl_FragColor = texture2D(s, uv, bias); }\n",
};

static GLuint
program(enum sm_kind k)
{
   GLuint p = p_glCreateProgram();
   GLint ok = 0;
   char log[LOG_CHARS];

   p_glAttachShader(p, shader(GL_VERTEX_SHADER, sm_vs));
   p_glAttachShader(p, shader(GL_FRAGMENT_SHADER, sm_fs[k]));
   p_glBindAttribLocation(p, 0, "pos");
   p_glLinkProgram(p);
   p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      p_glGetProgramInfoLog(p, sizeof(log), NULL, log);
      printf("link: %s\n", log);
      bad++;
   }
   return p;
}

static void
quad(void)
{
   static const float q[] = {-1, -1, 1, -1, -1, 1, 1, 1};

   p_glEnableVertexAttribArray(0);
   p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, q);
   p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

/* ---- the texels ---- */

static unsigned
level_size(unsigned n, unsigned l)
{
   return n >> l ? n >> l : 1u;
}

static unsigned
pot(unsigned n)
{
   unsigned p = 1;

   while (p < n)
      p *= 2;
   return p;
}

/* the code of column (row) i of n */
static int
code(unsigned i, unsigned n)
{
   if (i == 0)
      return CODE_FIRST;
   if (i == n - 1)
      return CODE_LAST;
   return CODE_RAMP_LO + (int)((i - 1) * (CODE_RAMP_HI - CODE_RAMP_LO) / (n > 3 ? n - 3 : 1));
}

static void
upload_levels(unsigned w, unsigned h, unsigned levels)
{
   unsigned char *t = malloc((size_t)w * h * SM_CHANNELS);

   for (unsigned l = 0; l < levels; l++) {
      const unsigned lw = level_size(w, l), lh = level_size(h, l);

      for (unsigned y = 0; y < lh; y++)
         for (unsigned x = 0; x < lw; x++) {
            unsigned char *c = t + ((size_t)y * lw + x) * SM_CHANNELS;

            c[0] = (unsigned char)code(x, lw);
            c[1] = (unsigned char)code(y, lh);
            c[2] = (unsigned char)(l * LEVEL_STEP);
            c[3] = SM_FULL;
         }
      p_glTexImage2D(GL_TEXTURE_2D, l, GL_RGBA, lw, lh, 0, GL_RGBA, GL_UNSIGNED_BYTE, t);
   }
   free(t);
}

/* ---- the reference and the names ---- */

/* the texel of tap index i (any integer) of an axis of n, as the wrap has it */
static int
wrap_index(GLenum wrap, int i, int n)
{
   if (wrap == GL_CLAMP_TO_EDGE)
      return i < 0 ? 0 : i >= n ? n - 1 : i;
   if (wrap == GL_MIRRORED_REPEAT) {
      int m = ((i % (2 * n)) + 2 * n) % (2 * n);

      return m < n ? m : 2 * n - 1 - m;
   }
   return ((i % n) + n) % n;
}

/* a texel a tap might have read: its axis code and alpha */
struct tap {
   const char *name;
   int code, alpha;
};

/* what padding column (row) i of n real ones padded to p holds on the axis, in this pad mode */
static struct tap
pad_tap(const char *name, unsigned i, unsigned n, unsigned p)
{
   struct tap t = {name, CODE_LAST, SM_FULL};

   if (pad_mode == PAD_MODE_MARK) {
      t.code = i == n ? MARK_NEXT : i == p - 1 ? MARK_END : MARK_MID;
      t.alpha = MARK_ALPHA;
   } else if (pad_mode == PAD_MODE_WRAP && i == n) {
      t.code = CODE_FIRST;
   }
   return t;
}

/* the 6-bit lerp of the sampler (sgx544-a31.md "NPOT linear filtering is a fixed-point lerp") */
static int
lerp6(int a, int b, int w)
{
   return (a * (WEIGHT_STEPS - w) + b * w + WEIGHT_STEPS / 2) / WEIGHT_STEPS;
}

/* the names of the pairs of taps that give what was read at weight w (64ths), joined by '|' */
static void
name_pair(const struct tap *first, unsigned nf, const struct tap *second, unsigned ns, int w, int got,
          int got_alpha, char *out)
{
   out[0] = 0;
   for (unsigned i = 0; i < nf; i++)
      for (unsigned j = 0; j < ns; j++) {
         int match = 0;

         /* (the right pair was judged already: wrong) */
         if (!strcmp(first[i].name, "WRAPS") && !strcmp(second[j].name, "WRAPS"))
            continue;
         for (int ww = w - WEIGHT_SLACK; ww <= w + WEIGHT_SLACK && !match; ww++) {
            const int k = ww < 0 ? 0 : ww > WEIGHT_STEPS ? WEIGHT_STEPS : ww;

            match = abs(lerp6(first[i].code, second[j].code, k) - got) <= PAIR_TOL &&
                    abs(lerp6(first[i].alpha, second[j].alpha, k) - got_alpha) <= PAIR_TOL;
         }
         if (!match)
            continue;
         /* the name of the pair is the name of its tap that is not the right one */
         const char *n = strcmp(first[i].name, "WRAPS") ? first[i].name : second[j].name;

         if (!strstr(out, n) && strlen(out) + strlen(n) + 2 < NAME_CHARS) {
            if (out[0])
               strcat(out, "|");
            strcat(out, n);
         }
      }
   if (!out[0])
      strcpy(out, "OTHER");
}

/* the counts of a draw's names */
struct names {
   char name[NAMES_MAX][NAME_CHARS];
   unsigned count[NAMES_MAX], n;
};

static void
names_add(struct names *ns, const char *name)
{
   for (unsigned i = 0; i < ns->n; i++)
      if (!strcmp(ns->name[i], name)) {
         ns->count[i]++;
         return;
      }
   if (ns->n < NAMES_MAX) {
      strcpy(ns->name[ns->n], name);
      ns->count[ns->n++] = 1;
   }
}

/* a wrap's totals over all its draws: wrong pixels by name, and by read kind */
static struct names totals[3];
static unsigned total_wrong[3][SM_KINDS], total_judged[3][SM_KINDS];

static unsigned
wrap_slot(GLenum wrap)
{
   return wrap == GL_REPEAT ? 0 : wrap == GL_CLAMP_TO_EDGE ? 1 : 2;
}

static const char *
wrap_name(GLenum wrap)
{
   return wrap == GL_REPEAT ? "repeat" : wrap == GL_CLAMP_TO_EDGE ? "clamp" : "mirror";
}

/* ---- the probe ---- */

struct read_case {
   const char *name;
   int mip;     /* 0: without mipmaps only, 1: with them only, -1: both */
   float lod;   /* < 0: magnified */
   unsigned level;
};

static const struct read_case read_cases[] = {
   {"mag", -1, -1.0f, 0},
   {"min", 0, LOD_MIN, 0},
   {"l1", 1, LOD_MIN, 1},
   {"l2", 1, LOD_L2, 2},
};

/* one draw: the axis (0 s, 1 t) of a w x h texture read as rc says, every pixel judged */
static void
probe_draw(GLuint prog, enum sm_kind kind, unsigned w, unsigned h, int mip, GLenum wrap,
           const struct read_case *rc, unsigned axis, unsigned char *px)
{
   const unsigned n0 = axis ? h : w, m0 = axis ? w : h;
   const unsigned l = rc->level, n = level_size(n0, l), m = level_size(m0, l), p = pot(n);
   /* level-0 texels over the width, as periods */
   const float texels = rc->lod < 0.0f ? SPAN_MAG : SM_PX * exp2f(rc->lod);
   const float span = texels / n0, from = 1.0f - span / 2.0f;
   const float drift = ROW_DRIFT / n, still = (m / 2 + 0.5f) / m;
   unsigned judged = 0, wrong = 0, right_side = 0, left_side = 0, inner = 0, other_level = 0;
   struct names ns = {0};
   char example[EXAMPLE_CHARS] = "";

   if (n < 2)
      return;
   p_glUniform2f(p_glGetUniformLocation(prog, "o"), axis ? still : from, axis ? from : still);
   p_glUniform2f(p_glGetUniformLocation(prog, "dx"), axis ? 0.0f : span, axis ? span : 0.0f);
   p_glUniform2f(p_glGetUniformLocation(prog, "dy"), axis ? 0.0f : drift, axis ? drift : 0.0f);
   p_glClear(GL_COLOR_BUFFER_BIT);
   quad();
   p_glReadPixels(0, 0, SM_PX, SM_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);

   for (unsigned y = 0; y < SM_PX; y++)
      for (unsigned x = 0; x < SM_PX; x++) {
         const unsigned char *c = px + ((size_t)y * SM_PX + x) * SM_CHANNELS;
         const double u = from + span * (x + 0.5) / SM_PX + drift * (y + 0.5) / SM_PX;
         const double pos = u * n, pm = pos - floor(u) * n;
         const int k = (int)floor(pos - 0.5);
         const double frac = pos - 0.5 - k;
         const int w6 = (int)floor(frac * WEIGHT_STEPS);
         const int a = code(wrap_index(wrap, k, n), n), b = code(wrap_index(wrap, k + 1, n), n);
         const int want = lerp6(a, b, w6), got = c[axis], got_alpha = c[3];
         const int side = pm >= n - 0.5 ? 1 : pm < 0.5 ? -1 : 0;

         judged++;
         if (got_alpha == SM_FULL && abs(c[2] - (int)(l * LEVEL_STEP)) > SM_TOL)
            other_level++;
         if (abs(got - want) <= SM_TOL && got_alpha == SM_FULL)
            continue;
         wrong++;
         right_side += side > 0;
         left_side += side < 0;
         inner += side == 0;

         /* the pairs a sampler might have read */
         struct tap first[6], second[7];
         unsigned nf = 0, nsec = 0;
         char name[NAME_CHARS];

         first[nf++] = (struct tap){"WRAPS", a, SM_FULL};
         second[nsec++] = (struct tap){"WRAPS", b, SM_FULL};
         if (side > 0) {
            second[nsec++] = (struct tap){"LAST-AGAIN", CODE_LAST, SM_FULL};
         } else if (side < 0) {
            first[nf++] = (struct tap){"FIRST-AGAIN", CODE_FIRST, SM_FULL};
         }
         if (p > n) {
            const struct tap pn = pad_tap("PAD-NEXT", n, n, p), pe = pad_tap("PAD-END", p - 1, n, p);
            const struct tap pmid = pad_tap("PAD-MID", n + 1, n, p);

            second[nsec++] = pn;
            first[nf++] = pe;
            if (p - 1 > n) {
               second[nsec++] = pe;
               first[nf++] = pn;
            }
            if (p - 1 > n + 1) {
               second[nsec++] = pmid;
               first[nf++] = pmid;
            }
         }
         name_pair(first, nf, second, nsec, w6, got, got_alpha, name);
         names_add(&ns, name);
         names_add(&totals[wrap_slot(wrap)], name);
         if (!example[0])
            snprintf(example, sizeof(example), "px (%u,%u) at texel %.3f: %d a %d for %d (taps %d,%d w %d/64)",
                     x, y, pm, got, got_alpha, want, wrap_index(wrap, k, n), wrap_index(wrap, k + 1, n), w6);
      }

   total_wrong[wrap_slot(wrap)][kind] += wrong;
   total_judged[wrap_slot(wrap)][kind] += judged;
   bad += wrong != 0;
   fprintf(detail, "seam %ux%u %s %s %s %s %c (level %ux%u, padded %u): %u of %u wrong", w, h, mip ? "mip" : "nomip",
          kind_names[kind], wrap_name(wrap), rc->name, axis ? 't' : 's', axis ? m : n, axis ? n : m, p, wrong,
          judged);
   if (wrong) {
      fprintf(detail, " (past the last center %u, before the first %u, elsewhere %u)", right_side, left_side, inner);
      for (unsigned i = 0; i < ns.n; i++)
         fprintf(detail, " %s x%u", ns.name[i], ns.count[i]);
      fprintf(detail, "; e.g. %s", example);
   }
   if (other_level)
      fprintf(detail, " [%u read another level]", other_level);
   fprintf(detail, "\n");
}

static int
case_probe(void)
{
   static const struct {
      unsigned w, h;
   } sizes[] = {{17, 13}, {63, 57}, {64, 57}, {100, 75}};
   static const GLenum wraps[] = {GL_REPEAT, GL_CLAMP_TO_EDGE, GL_MIRRORED_REPEAT};
   unsigned char *px = malloc(SM_PX * SM_PX * SM_CHANNELS);
   GLuint prog[SM_KINDS], tex;

   for (unsigned k = 0; k < SM_KINDS; k++) {
      prog[k] = program(k);
      p_glUseProgram(prog[k]);
      p_glUniform1i(p_glGetUniformLocation(prog[k], "s"), 0);
      if (k == SM_DEP)
         p_glUniform2f(p_glGetUniformLocation(prog[k], "shift"), 0.0f, 0.0f);
      if (k == SM_BIAS)
         p_glUniform1f(p_glGetUniformLocation(prog[k], "bias"), 0.0f);
   }
   p_glViewport(0, 0, SM_PX, SM_PX);
   p_glClearColor(0, 0, 0, 0);
   for (unsigned si = 0; si < sizeof(sizes) / sizeof(sizes[0]); si++)
      for (int mip = 0; mip <= 1; mip++) {
         const unsigned w = sizes[si].w, h = sizes[si].h;
         unsigned levels = 1, before[3][SM_KINDS];

         memcpy(before, total_wrong, sizeof(before));
         while (mip && (level_size(w, levels - 1) > 1 || level_size(h, levels - 1) > 1) && levels < LEVELS_MAX)
            levels++;
         p_glGenTextures(1, &tex);
         p_glBindTexture(GL_TEXTURE_2D, tex);
         upload_levels(w, h, levels);
         p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, levels - 1);
         p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, mip ? GL_LINEAR_MIPMAP_NEAREST : GL_LINEAR);
         p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
         for (unsigned wi = 0; wi < sizeof(wraps) / sizeof(wraps[0]); wi++) {
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wraps[wi]);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wraps[wi]);
            for (unsigned k = 0; k < SM_KINDS; k++) {
               p_glUseProgram(prog[k]);
               for (unsigned ri = 0; ri < sizeof(read_cases) / sizeof(read_cases[0]); ri++) {
                  const struct read_case *rc = &read_cases[ri];

                  if (rc->mip >= 0 && rc->mip != mip)
                     continue;
                  for (unsigned axis = 0; axis < 2; axis++)
                     probe_draw(prog[k], k, w, h, mip, wraps[wi], rc, axis, px);
               }
            }
         }
         p_glDeleteTextures(1, &tex);
         /* this texture's wrong pixels, by wrap and read */
         printf("SIZE %ux%u %s (wrong pixels plain/dep/bias):", w, h, mip ? "mip" : "nomip");
         for (unsigned s = 0; s < 3; s++)
            printf(" %s %u/%u/%u%s", s == 0 ? "repeat" : s == 1 ? "clamp" : "mirror",
                   total_wrong[s][SM_PLAIN] - before[s][SM_PLAIN], total_wrong[s][SM_DEP] - before[s][SM_DEP],
                   total_wrong[s][SM_BIAS] - before[s][SM_BIAS], s < 2 ? "," : "\n");
      }
   for (unsigned s = 0; s < 3; s++) {
      const GLenum wrap = s == 0 ? GL_REPEAT : s == 1 ? GL_CLAMP_TO_EDGE : GL_MIRRORED_REPEAT;

      printf("SUMMARY %s SGX_NPOT_PAD=%d:", wrap_name(wrap), pad_mode);
      for (unsigned k = 0; k < SM_KINDS; k++)
         printf(" %s %u of %u wrong;", kind_names[k], total_wrong[s][k], total_judged[s][k]);
      for (unsigned i = 0; i < totals[s].n; i++)
         printf(" %s x%u", totals[s].name[i], totals[s].count[i]);
      printf("\n");
   }
   free(px);
   return 1;
}

/* ---- decider: which pixel of a 2 x 2 takes a branch for all four, and the derivatives' direction ----
 *
 * BAND's one-sided band (SGX_NPOT_BAND, sgx_compiler.h) widens the band only toward the other three pixels
 * of the 2 x 2, as seen from the one whose test takes the branch for all four (ISA.md "A divergent
 * branch"), in the program's own derivatives (fdsx, fdsy). Two draws over a 64 x 64 target find both:
 *
 *   branch  every pixel's test is true at one place of its 2 x 2 alone (pick: 0 even x even y, 1 odd x
 *           even y, 2 even x odd y, 3 odd x odd y, of gl_FragCoord) and a read of a white texel inside the
 *           branch: the deciding place is the one pick that lights all four pixels of every 2 x 2; with any
 *           other pick none is lit. A branch taken per pixel lights one pixel of four (BRANCH PER PIXEL), and
 *           anything else is UNCLEAR.
 *   derivs  v = 2^place at each pixel, so dFdx(v) and dFdy(v) (red and green, as d + 8 in 16ths) name the
 *           two pixels each is the difference of, in order. Their places and the decider's give where the
 *           other three pixels lie: at +dFdx or -dFdx along the row (dsdx_sign), +dFdy or -dFdy along the
 *           column (dsdy_sign).
 *
 * Into a framebuffer object, where GL's y and dFdy are the hardware's own (Mesa turns them over for a
 * window system surface alone): the line DECIDER, and the SGX_NPOT_BAND that fits (ONE_SIDED plus the
 * corner's bits). Then the same into the pbuffer (y turned over: its line DECIDER-WINSYS names the corner
 * in GL's y and must come to the same SGX_NPOT_BAND). The 2 x 2s on the quad's diagonal, split between its
 * two triangles, are counted apart (EDGE: what an uncovered deciding pixel does); the rest decide. */
#define DC_PLACES       4u   /* pixels of a 2 x 2 */
#define DC_QUAD_PX      2u
#define DC_QUADS        (SM_PX / DC_QUAD_PX)
#define DC_PLACE_X_BIT  1u   /* a place's odd x */
#define DC_PLACE_Y_BIT  2u   /* ... odd y */
#define DC_LIT          128  /* red at or above: the branch's white read */
#define DC_D_BIAS       8.0f /* dFdx(v) + 8 over 16, v up to 8 */
#define DC_D_STEPS      16.0f
#define DC_BAND_ONE_SIDED 1u /* sgx_compiler.h SGX_NPOT_BAND_ONE_SIDED, and its corner's bits */
#define DC_BAND_NEG_X   1u
#define DC_BAND_NEG_Y   2u

static const char *const dc_vs = "attribute vec2 pos;\n"
                                 "void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n";
static const char *const dc_fs_branch =
   "uniform sampler2D s;\nuniform float pick;\n"
   "void main() {\n"
   "   vec2 p = mod(floor(gl_FragCoord.xy), 2.0);\n"
   "   float place = p.x + 2.0 * p.y;\n"
   "   vec4 c = vec4(0.0);\n"
   /* (a read in the branch keeps it a branch: the compiler flattens arithmetic alone) */
   "   if (abs(place - pick) < 0.5)\n"
   "      c = texture2D(s, gl_FragCoord.xy / 64.0);\n"
   "   gl_FragColor = vec4(c.r, place / 3.0, 0.0, 1.0);\n"
   "}\n";
static const char *const dc_fs_derivs = "void main() {\n"
                                        "   vec2 p = mod(floor(gl_FragCoord.xy), 2.0);\n"
                                        "   float v = exp2(p.x + 2.0 * p.y);\n"
                                        "   gl_FragColor = vec4((dFdx(v) + 8.0) / 16.0, (dFdy(v) + 8.0) / 16.0,"
                                        " 0.0, 1.0);\n"
                                        "}\n";

static GLuint
dc_program(const char *fs)
{
   GLuint p = p_glCreateProgram();
   GLint ok = 0;
   char log[LOG_CHARS];

   p_glAttachShader(p, shader(GL_VERTEX_SHADER, dc_vs));
   p_glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   p_glBindAttribLocation(p, 0, "pos");
   p_glLinkProgram(p);
   p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      p_glGetProgramInfoLog(p, sizeof(log), NULL, log);
      printf("link: %s\n", log);
      bad++;
   }
   return p;
}

/* a 2 x 2 (qx, qy) on the quad's diagonal, its pixels in both triangles */
static int
dc_edge(unsigned qx, unsigned qy)
{
   return qx + qy == DC_QUADS - 1;
}

/* the pixel at place k of 2 x 2 (qx, qy) of px */
static const unsigned char *
dc_pixel(const unsigned char *px, unsigned qx, unsigned qy, unsigned k)
{
   const unsigned x = qx * DC_QUAD_PX + (k & DC_PLACE_X_BIT ? 1 : 0);
   const unsigned y = qy * DC_QUAD_PX + (k & DC_PLACE_Y_BIT ? 1 : 0);

   return px + ((size_t)y * SM_PX + x) * SM_CHANNELS;
}

/* the ordered places (a, b) with 2^a - 2^b == d, or 0 */
static int
dc_pair(int d, unsigned *a, unsigned *b)
{
   for (unsigned i = 0; i < DC_PLACES; i++)
      for (unsigned j = 0; j < DC_PLACES; j++)
         if (i != j && (1 << i) - (1 << j) == d) {
            *a = i;
            *b = j;
            return 1;
         }
   return 0;
}

static int
dc_decode(unsigned char c)
{
   return (int)lroundf(c * DC_D_STEPS / SM_FULL - DC_D_BIAS);
}

/* one target (fb 0: the pbuffer, flip: its y is turned over); returns the SGX_NPOT_BAND it fits, or -1 */
static int
dc_run(const char *tag, GLuint fb, int flip, GLuint prog_branch, GLuint prog_derivs, unsigned char *px)
{
   unsigned all4[DC_PLACES] = {0}, none[DC_PLACES] = {0}, own[DC_PLACES] = {0}, other[DC_PLACES] = {0};
   unsigned edge_all4[DC_PLACES] = {0}, edge_quads = 0, quads = 0;
   int decider = -1;

   p_glBindFramebuffer(GL_FRAMEBUFFER, fb);
   p_glViewport(0, 0, SM_PX, SM_PX);
   p_glUseProgram(prog_branch);
   p_glUniform1i(p_glGetUniformLocation(prog_branch, "s"), 0);
   for (unsigned pick = 0; pick < DC_PLACES; pick++) {
      p_glUniform1f(p_glGetUniformLocation(prog_branch, "pick"), (float)pick);
      p_glClear(GL_COLOR_BUFFER_BIT);
      quad();
      p_glReadPixels(0, 0, SM_PX, SM_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);
      for (unsigned qy = 0; qy < DC_QUADS; qy++)
         for (unsigned qx = 0; qx < DC_QUADS; qx++) {
            unsigned lit = 0, lit_own = 0;

            for (unsigned k = 0; k < DC_PLACES; k++) {
               const int on = dc_pixel(px, qx, qy, k)[0] >= DC_LIT;

               lit += on;
               lit_own += on && k == pick;
            }
            if (dc_edge(qx, qy)) {
               edge_quads += !pick;
               edge_all4[pick] += lit == DC_PLACES;
               continue;
            }
            quads += !pick;
            all4[pick] += lit == DC_PLACES;
            none[pick] += lit == 0;
            own[pick] += lit == 1 && lit_own;
            other[pick] += lit != DC_PLACES && lit != 0 && !(lit == 1 && lit_own);
         }
      fprintf(detail, "%s branch pick %u (%s x, %s y): all four lit in %u of %u 2 x 2s, none %u, its own pixel alone %u, "
                      "other %u; on the diagonal all four in %u of %u\n",
              tag, pick, pick & DC_PLACE_X_BIT ? "odd" : "even", pick & DC_PLACE_Y_BIT ? "odd" : "even", all4[pick],
              quads, none[pick], own[pick], other[pick], edge_all4[pick], edge_quads);
   }
   unsigned deciders = 0, per_pixel = 0;

   for (unsigned k = 0; k < DC_PLACES; k++) {
      if (all4[k] == quads)
         deciders++, decider = k;
      per_pixel += own[k] == quads;
   }
   int clean = deciders == 1;

   for (unsigned k = 0; k < DC_PLACES && clean; k++)
      clean = (int)k == decider || none[k] == quads;
   if (!clean) {
      printf("%s UNCLEAR: %s (all four lit by pick 0 1 2 3: %u %u %u %u of %u; none: %u %u %u %u)\n", tag,
             per_pixel == DC_PLACES ? "BRANCH PER PIXEL, the branch was not one per 2 x 2 (flattened?)"
                                    : "no one place decides",
             all4[0], all4[1], all4[2], all4[3], quads, none[0], none[1], none[2], none[3]);
      bad++;
      return -1;
   }

   /* the derivatives */
   p_glUseProgram(prog_derivs);
   p_glClear(GL_COLOR_BUFFER_BIT);
   quad();
   p_glReadPixels(0, 0, SM_PX, SM_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);
   const unsigned char *first = dc_pixel(px, 0, 0, 0);
   unsigned differ = 0;

   for (unsigned qy = 0; qy < DC_QUADS; qy++)
      for (unsigned qx = 0; qx < DC_QUADS; qx++)
         for (unsigned k = 0; k < DC_PLACES && !dc_edge(qx, qy); k++) {
            const unsigned char *c = dc_pixel(px, qx, qy, k);

            differ += c[0] != first[0] || c[1] != first[1];
         }
   const int ddx = dc_decode(first[0]), ddy = dc_decode(first[1]);
   unsigned xa, xb, ya, yb;

   if (differ || !dc_pair(ddx, &xa, &xb) || !dc_pair(ddy, &ya, &yb) ||
       (xa & DC_PLACE_Y_BIT) != (xb & DC_PLACE_Y_BIT) || (xa & DC_PLACE_X_BIT) == (xb & DC_PLACE_X_BIT) ||
       (ya & DC_PLACE_X_BIT) != (yb & DC_PLACE_X_BIT) || (ya & DC_PLACE_Y_BIT) == (yb & DC_PLACE_Y_BIT)) {
      printf("%s UNCLEAR: decider %u, but dFdx %d dFdy %d (red %u green %u), %u pixels with other values\n", tag,
             decider, ddx, ddy, first[0], first[1], differ);
      bad++;
      return -1;
   }
   /* the other column from the decider's, and dFdx's direction (place a less place b), in x; so in y */
   const int to_x = decider & DC_PLACE_X_BIT ? -1 : 1, dir_x = (xa & DC_PLACE_X_BIT ? 1 : 0) - (xb & DC_PLACE_X_BIT ? 1 : 0);
   const int to_y = decider & DC_PLACE_Y_BIT ? -1 : 1, dir_y = (ya & DC_PLACE_Y_BIT ? 1 : 0) - (yb & DC_PLACE_Y_BIT ? 1 : 0);
   const int sx = to_x * dir_x, sy = to_y * dir_y;
   /* the hardware's dFdy is GL's turned over on a window system surface */
   const int raw_sy = flip ? -sy : sy;
   const int band = DC_BAND_ONE_SIDED + (sx < 0 ? DC_BAND_NEG_X : 0) + (raw_sy < 0 ? DC_BAND_NEG_Y : 0);

   printf("%s corner=x%uy%u (%s x, %s y of gl_FragCoord) dsdx_sign=%+d dsdy_sign=%+d dFdx=p%u-p%u dFdy=p%u-p%u "
          "derivatives start at the decider: %s; SGX_NPOT_BAND=%d\n",
          tag, decider & DC_PLACE_X_BIT ? 1 : 0, decider & DC_PLACE_Y_BIT ? 1 : 0,
          decider & DC_PLACE_X_BIT ? "odd" : "even", decider & DC_PLACE_Y_BIT ? "odd" : "even", sx, sy, xa, xb, ya,
          yb, flip ? "n/a, y turned over" : (int)xb == decider && (int)yb == decider ? "yes" : "no", band);
   fprintf(detail, "%s the diagonal's 2 x 2s lit whole by the decider's pick: %u of %u\n", tag, edge_all4[decider],
           edge_quads);
   return band;
}

static int
case_decider(void)
{
   static const unsigned char white[SM_CHANNELS] = {SM_FULL, SM_FULL, SM_FULL, SM_FULL};
   unsigned char *px = malloc(SM_PX * SM_PX * SM_CHANNELS);
   const GLuint pb = dc_program(dc_fs_branch), pd = dc_program(dc_fs_derivs);
   GLuint tex, rt, fb;

   if (!px)
      return 0;
   p_glGenTextures(1, &tex);
   p_glBindTexture(GL_TEXTURE_2D, tex);
   p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   p_glGenTextures(1, &rt);
   p_glBindTexture(GL_TEXTURE_2D, rt);
   p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, SM_PX, SM_PX, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   p_glGenFramebuffers(1, &fb);
   p_glBindFramebuffer(GL_FRAMEBUFFER, fb);
   p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rt, 0);
   if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      printf("decider: the 64 x 64 target is incomplete\n");
      bad++;
   }
   p_glBindTexture(GL_TEXTURE_2D, tex);
   p_glClearColor(0, 0, 0, 0);
   const int band = dc_run("DECIDER", fb, 0, pb, pd, px);
   const int winsys = dc_run("DECIDER-WINSYS", 0, 1, pb, pd, px);

   if (band < 0 || winsys != band) {
      printf("DECIDER %s\n", band < 0 ? "UNCLEAR" : "WINSYS DISAGREES: the corner and y's turn do not fit together");
      bad++;
   }
   p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
   p_glDeleteFramebuffers(1, &fb);
   p_glDeleteTextures(1, &rt);
   p_glDeleteTextures(1, &tex);
   free(px);
   return 1;
}

/* ---- cost ---- */

static double
now_us(void)
{
   struct timespec ts;

   clock_gettime(CLOCK_MONOTONIC, &ts);
   return ts.tv_sec * US_PER_S + ts.tv_nsec / NS_PER_US;
}

static int
cmp_double(const void *a, const void *b)
{
   const double x = *(const double *)a, y = *(const double *)b;

   return x < y ? -1 : x > y;
}

/* the median time of COST_FRAMES frames of one kind, after COST_WARMUP */
static double
cost_frames(const char *which, GLuint fb_big, unsigned char *img, unsigned char *col)
{
   double t[COST_FRAMES];

   for (unsigned f = 0; f < COST_WARMUP + COST_FRAMES; f++) {
      const double t0 = now_us();

      img[f % COST_W * SM_CHANNELS] ^= 1; /* new bytes each frame */
      if (!strcmp(which, "upload")) {
         p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, COST_W, COST_H, GL_RGBA, GL_UNSIGNED_BYTE, img);
      } else if (!strcmp(which, "col0")) {
         col[0] ^= 1;
         p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, COST_H, GL_RGBA, GL_UNSIGNED_BYTE, col);
      }
      if (!strcmp(which, "fill")) {
         p_glBindFramebuffer(GL_FRAMEBUFFER, fb_big);
         p_glViewport(0, 0, COST_FILL_PX, COST_FILL_PX);
      } else {
         p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
         p_glViewport(0, 0, SM_PX, SM_PX);
      }
      quad();
      p_glFinish();
      if (f >= COST_WARMUP)
         t[f - COST_WARMUP] = now_us() - t0;
   }
   qsort(t, COST_FRAMES, sizeof(t[0]), cmp_double);
   return t[COST_FRAMES / 2];
}

static int
case_cost(void)
{
   unsigned char *img = malloc((size_t)COST_W * COST_H * SM_CHANNELS), *col = malloc(COST_H * SM_CHANNELS);
   GLuint prog = program(SM_PLAIN), tex, rt, fb;

   if (!img || !col)
      return 0;
   for (size_t i = 0; i < (size_t)COST_W * COST_H * SM_CHANNELS; i++)
      img[i] = (unsigned char)(i * 7 + i / 13);
   memset(col, SM_FULL / 2, COST_H * SM_CHANNELS);
   p_glUseProgram(prog);
   p_glUniform1i(p_glGetUniformLocation(prog, "s"), 0);
   /* two periods over the target, so the wrap is read */
   p_glUniform2f(p_glGetUniformLocation(prog, "o"), 0.25f, 0.25f);
   p_glUniform2f(p_glGetUniformLocation(prog, "dx"), 2.0f, 0.0f);
   p_glUniform2f(p_glGetUniformLocation(prog, "dy"), 0.0f, 2.0f);

   p_glGenTextures(1, &rt);
   p_glBindTexture(GL_TEXTURE_2D, rt);
   p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, COST_FILL_PX, COST_FILL_PX, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   p_glGenFramebuffers(1, &fb);
   p_glBindFramebuffer(GL_FRAMEBUFFER, fb);
   p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rt, 0);
   if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      printf("cost: the 1024 x 1024 target is incomplete\n");
      bad++;
   }
   p_glBindFramebuffer(GL_FRAMEBUFFER, 0);

   p_glGenTextures(1, &tex);
   p_glBindTexture(GL_TEXTURE_2D, tex);
   p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, COST_W, COST_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, img);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);

   const double up = cost_frames("upload", fb, img, col);
   const double c0 = cost_frames("col0", fb, img, col);
   const double fill = cost_frames("fill", fb, img, col);

   printf("COST SGX_NPOT_PAD=%d %ux%u repeat: upload %.0f us, col0 %.0f us, fill %ux%u %.0f us (medians of %u)\n",
          pad_mode, COST_W, COST_H, up, c0, COST_FILL_PX, COST_FILL_PX, fill, COST_FRAMES);
   p_glDeleteTextures(1, &tex);
   p_glDeleteTextures(1, &rt);
   p_glDeleteFramebuffers(1, &fb);
   free(img);
   free(col);
   return 1;
}

int
main(int argc, char **argv)
{
   const char *c = argc > 1 ? argv[1] : "probe";
   const char *pm = getenv(PAD_ENV);
   int ran = 0, cost = 0;
   GLenum err;

   pad_mode = pm ? atoi(pm) : PAD_MODE_LAST;
   if (pad_mode != PAD_MODE_WRAP && pad_mode != PAD_MODE_MARK)
      pad_mode = PAD_MODE_LAST;
   if (!context())
      return 2;
   printf("GL_RENDERER %s, GL_VERSION %s, SGX_NPOT_PAD=%d SGX_NPOT_WRAP=%s SGX_NPOT_CHAIN=%s SGX_NPOT_BAND=%s "
          "SGX_NPOT_LEAN=%s\n",
          (const char *)p_glGetString(GL_RENDERER), (const char *)p_glGetString(GL_VERSION), pad_mode,
          getenv(WRAP_ENV) ? getenv(WRAP_ENV) : "default", getenv(CHAIN_ENV) ? getenv(CHAIN_ENV) : "default",
          getenv(BAND_ENV) ? getenv(BAND_ENV) : "default", getenv(LEAN_ENV) ? getenv(LEAN_ENV) : "default");
   detail = open_memstream(&detail_buf, &detail_len);
   if (!detail)
      return 2;
   if (!strcmp(c, "probe"))
      ran = case_probe();
   else if (!strcmp(c, "cost"))
      ran = cost = case_cost();
   else if (!strcmp(c, "decider"))
      ran = case_decider();
   else {
      fprintf(stderr, "cases: probe cost decider\n");
      return 2;
   }
   err = p_glGetError();
   if (err != GL_NO_ERROR)
      printf("GL error 0x%x\n", err);
   /* (cost never fails on its timings) */
   const int ok = ran && (cost || !bad) && err == GL_NO_ERROR;

   printf("RESULT %s %s\n", c, ok ? "pass" : "FAIL");
   fclose(detail);
   fputs(detail_buf, stdout);
   free(detail_buf);
   return ok ? 0 : 1;
}
