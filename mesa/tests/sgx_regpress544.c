/*
 * SPDX-License-Identifier: MIT
 * Copyright © 2026 Andrew Haines
 */

/*
 * sgx_regpress544: pixel programs under register pressure on the SGX544: how
 * a large register window compares with spilling, and how throughput depends
 * on the window itself.
 *
 * Two kinds of fragment shader, both reading one vec4 varying v (one DOUTI):
 *
 * - pressure (p*, t*, r*): N vec4 temporaries t0..t(N-1), each made from the
 *   one before it and v (so none can be made again from v alone), then a
 *   dependent chain of adds into acc that uses every t once (pass 0) and then
 *   every t again (passes 1..P-1). Every t is live from the end of pass 0 to
 *   its use in pass 1, so the program needs about 4N + 6 temporaries however
 *   it is scheduled. t* also read one texture at a coordinate made from
 *   t(N-1) (a dependent read) and multiply acc by it between the passes.
 * - chain (w*): one vec4 t carried through 8 steps of the same kind, so the
 *   program stays small (its own window 16; 20 with one read, 28 with four:
 *   our compiler gives no smaller), then 0, 1 or 4 dependent reads of a
 *   1024 x 1024 (4 MiB) repeating texture, nearest or linear, at coordinates
 *   from t scaled 32 to 44 times, so that neighboring pixels land about 6
 *   to 13 texels apart (little cache reuse between them); each read is mixed
 *   into the result.
 *
 * Each measurement draws a full-screen quad into a W x H pbuffer for F frames
 * (glClear, glDrawArrays, glFinish, a CLOCK_MONOTONIC time around the three),
 * after a few warm-up frames, then checks seven pixels against a CPU
 * reference. GPU time comes from the module's job-timing ring
 * (/sys/kernel/debug/dri/N/pvrsgx_job_times with job_timing=1; the probe turns
 * job_timing on itself when it can): the bank 0 timer's delta of every render
 * job of the timed frames (every job, when a module labels none of them
 * render). Without the ring the GPU fields read n/a and the wall time is the
 * measurement.
 *
 * With SGX_DEBUG=draw the probe sends the driver's stderr to a file (dbg=FILE,
 * default /tmp/sgx_regpress544-dbg.txt) and reads the window, temporaries,
 * pa, DOUTIs, spilled dwords and pixel control word of each measurement from
 * it.
 *
 * windows=LO:HI:STEP sweeps the pixel window with the program unchanged:
 * the driver's SGX_FS_WINDOW_EXTRA (read at every draw) pads the window to
 * each size in turn (LO above HI: from HI down); sizes below the program's
 * own window (temporaries plus pa) are skipped. It needs SGX_DEBUG=draw,
 * which gives the program's own size and shows the window and control word
 * each point really ran with. The window table also changes the control
 * word's low bits (b22-24 and b13-16) at 24, 32 and 48: bits=N puts N in
 * b22-24 for every draw instead (through SGX_FS_PCTL_CLEAR and
 * SGX_FS_PCTL_OR), to tell the window from those bits.
 *
 *   sgx_regpress544 [VARIANT|GROUP...] [frames=F] [size=WxH] [passes=P]
 *                   [warmup=N] [budget=SECONDS] [windows=LO:HI:STEP]
 *                   [bits=N] [steps=K] [perf] [dbg=FILE|-] [notime]
 *   sgx_regpress544 --list
 *   sgx_regpress544 --dump DIR [passes=P] [VARIANT|GROUP...]
 *
 * GROUP is spill (the default), window, stock or occ. --dump writes each
 * variant's DIR/NAME.vert and DIR/NAME.frag and draws nothing (for a compile
 * on the PC). Each measurement prints one RESULT line and one CSV line (the
 * fields of the CSVHEAD line printed first):
 *
 *   RESULT name=w window_req=40 window=40 extra=32 temps=4 pa=4 ...
 *          wall_ms_med=... gpu_ms_frame=... jobs=200 correct=yes maxerr=0
 *
 * occ (sgx544-timing.md): the timing model's probes. ad is a dependent ALU chain on one
 * vec4, ai four independent chains of the same length, m1/m4 the chain then 1 or 4
 * dependent reads scattered over the 4 MiB texture (cache misses), h1/h4 the same reads
 * with their coordinates inside a texel or two (hits). Their steps add a constant, so the
 * compiler has nothing to hoist and the window stays at 8 to 16; steps=K sets the length.
 * The pctl window, the DOUTU count or the compiler's count are padded from outside, one
 * process a point (the driver reads SGX_FS_WINDOW_EXTRA, SGX_FS_DOUTU_TEMPS_EXTRA and
 * SGX_FS_PCTL_OR/CLEAR when the context is made). With job_timing=2, perf sums the timed
 * render jobs' counter deltas (pvrsgx_perf_counters) into one PERF line per bank.
 *
 * Run with EGL_PLATFORM=surfaceless on the open driver.
 */

#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>

/* bit helpers (no <linux/bits.h> here) */
#define BIT_U32(n)                (1u << (n))
#define GENMASK_U32(hi, lo)       ((~0u >> (31 - (hi))) & ~(BIT_U32(lo) - 1u))
#define FIELD_PREP_U32(mask, val) (((uint32_t)(val) << __builtin_ctz(mask)) & (mask))

/* the draw */
#define DEFAULT_WIDTH_PX          1024
#define DEFAULT_HEIGHT_PX         768
#define MAX_SIDE_PX               2048
#define DEFAULT_FRAMES            200
#define MAX_FRAMES                10000
#define DEFAULT_WARMUP_FRAMES     3
#define DEFAULT_PASSES            2
#define MIN_PASSES                2
#define MAX_PASSES                16
#define DEFAULT_BUDGET_S          60
#define QUAD_VERTS                4
#define QUAD_COMPONENTS           2
#define VEC4_COMPONENTS           4
#define NS_PER_MS                 1000000.0
#define NS_PER_S                  1000000000LL
#define MS_PER_S                  1000.0

/* the shaders' coefficients (see the header comment): t0 = v * A0 + T0_BIAS,
 * ti = t(i-1).swizzle * Ai + v.swizzle * Bi with Ai + Bi < 1, so every t
 * stays in [0, 1) for v in [0, 1] */
#define COEF_A_BASE               0.40f
#define COEF_A_STEP               0.05f
#define COEF_A_PERIOD             5
#define COEF_B_BASE               0.25f
#define COEF_B_STEP               0.05f
#define COEF_B_PERIOD             3
#define T0_BIAS                   0.05f
#define ACC_INIT_SCALE            0.05f
/* acc's weights: pass 0 adds FIRST_PASS_WEIGHT / N of each t, the later
 * passes REST_PASS_WEIGHT / N between them, so acc stays under 1 and each
 * reloaded t moves the result by REST_PASS_WEIGHT / N of its value */
#define FIRST_PASS_WEIGHT         0.10f
#define REST_PASS_WEIGHT          0.80f
#define SWIZZLES                  4
#define T_SWIZZLE_STEP            1
#define V_SWIZZLE_STEP            2
#define FLOAT_LITERAL_DIGITS      8
#define MAX_COEFS                 64

/* the chain variants: K steps on one vec4 (W_ALU_STEPS alone, about the
 * instructions of p24; W_TEX_STEPS before the reads), then each read mixed in
 * as acc * MIX_KEEP + texel * MIX_TEXEL at the coordinate t.<pair> *
 * (SCALE_BASE + k * SCALE_STEP) + OFFSET_STEP * (k + 1) */
#define W_ALU_STEPS               8
#define W_TEX_STEPS               8
/* the occ group's chains: OCC_STEPS steps unless steps=K; ILP_CHAINS chains in ai */
#define OCC_STEPS                 16
#define ILP_CHAINS                4
#define ILP_MIX                   0.25f
/* the hit reads' coordinate scale: t in [0, 1) spans about one texel of the 1024 */
#define HIT_SCALE                 0.0009765625f
/* the pure steps' coefficients as uniforms, so that NIR cannot fold steps together */
#define PURE_UNIFORMS_SRC         "uniform highp float ua[5];\nuniform highp float ub[3];\n"
#define PURE_UA_NAME              "ua"
#define PURE_UB_NAME              "ub"
#define MAX_READS                 4
#define READ_SCALE_BASE           32.0f
#define READ_SCALE_STEP           4.0f
#define READ_OFFSET_STEP          0.125f
#define MIX_KEEP                  0.5f
#define MIX_TEXEL                 0.5f

/* the pressure t* variants' texture: texel (i, j) = (i / 2, j / 2, 255 - i / 2,
 * 255 - j / 2), clamped, nearest, so a coordinate that lands on the
 * neighboring texel moves a channel by at most one step */
#define TEX_SIDE_PX               256
#define TEX_GRADIENT_DIVISOR      2
#define TEX_UNIT                  0
#define COLOR_MAX                 255
#define COLOR_MAX_F               255.0f
/* the chain variants' texture: 1024 x 1024 (4 MiB), repeating; every channel a
 * triangle wave of period 1024 texels (255 at 0, 0 at 512), so it is
 * continuous across the wrap and a neighboring texel differs by at most one
 * step */
#define BIGTEX_SIDE_PX            1024
#define BIGTEX_HALF_PX            (BIGTEX_SIDE_PX / 2)
#define BIGTEX_CH2_J_STEP         1
#define BIGTEX_CH3_J_STEP         2

/* the check */
#define ALU_COLOR_TOL             1
#define TEX_COLOR_TOL             2
#define CHECK_POINTS              7
#define BYTE_ROUND                0.5f
#define TEXEL_CENTER              0.5f

/* the pixel window (the driver's sgx544_words.h): fours of registers up to 96,
 * pa at least the pixel task's two; b22-24 of the pixel control word */
#define PCTL_WINDOW_REGS_PER_UNIT 4
#define PCTL_WINDOW_REGS_MAX      96
#define PIXEL_TASK_PA_REGS        2
#define SGX544_PCTL_B22_24_MASK   GENMASK_U32(24, 22)
#define PCTL_B22_24_VAL_MAX       7
#define BITS_TABLE                (-1) /* bits= not given: the window table's */
#define ENV_WINDOW_EXTRA          "SGX_FS_WINDOW_EXTRA"
#define ENV_PCTL_OR               "SGX_FS_PCTL_OR"
#define ENV_PCTL_CLEAR            "SGX_FS_PCTL_CLEAR"

/* the job-timing ring */
#define RING_GLOB                 "/sys/kernel/debug/dri/*/pvrsgx_job_times"
#define TIMER_CAL_GLOB            "/sys/kernel/debug/dri/*/pvrsgx_timer_cal"
#define JOB_TIMING_PARAM          "/sys/module/powervr_sgx/parameters/job_timing"
#define RING_KIND_RENDER          "render"
#define RING_KIND_NULL            "null"
#define RING_KIND_RENDER_3D       "render3d"
#define PERF_GLOB                 "/sys/kernel/debug/dri/*/pvrsgx_perf_counters"
#define PERF_WORDS                46
#define PERF_BANKS                3
#define PERF_LINE_CHARS           1024
#define RING_FIELDS               19
#define RING_POLL_FRAMES          64
#define MAX_JOBS_PER_FRAME        4
#define RING_KIND_CHARS           16
#define DEFAULT_TIMER_HZ          18750000.0 /* core clock / 16 at 300 MHz */
#define TIMER_CAL_BANK            "bank0"

/* the driver's debug output */
#define DEFAULT_DBG_PATH          "/tmp/sgx_regpress544-dbg.txt"
#define DBG_LINE_CHARS            1024
#define DBG_DECLARES              "pixel program declares "
#define DBG_SPILLS                "pixel program spills "
#define DBG_WINDOW                "pixel window "
#define DBG_CONTROL_WORD          "control word 0x"
#define DBG_PCTL_FORCED           "pixel control word 0x"
#define HEX_BASE                  16

#define SHADER_SRC_CHARS          32768
#define LINE_CHARS                256
#define LOG_CHARS                 2048
#define STAT_UNKNOWN              (-1)

enum variant_kind {
   KIND_PRESSURE,
   KIND_CHAIN,
   KIND_ILP,
};

enum variant_group {
   GROUP_SPILL,
   GROUP_WINDOW,
   GROUP_STOCK,
   GROUP_OCC,
};

static const char *const group_names[] = {
   [GROUP_SPILL] = "spill",
   [GROUP_WINDOW] = "window",
   [GROUP_STOCK] = "stock",
   [GROUP_OCC] = "occ",
};
#define N_GROUPS (sizeof(group_names) / sizeof(group_names[0]))

struct variant {
   const char *name;
   enum variant_kind kind;
   enum variant_group group;
   unsigned n;      /* pressure: vec4 temporaries; chain: steps */
   unsigned reads;  /* texture reads */
   int linear;      /* chain reads: linear, else nearest */
   int hit;         /* chain reads: coordinates within a texel or two (cache hits) */
   int pure;        /* chain and ILP steps add a constant, not v (nothing to hoist) */
   const char *what;
};

/*
 * spill: N chosen with a PC compile (sgx_pcrepro, the window to 96, native integers
 * off), where the program takes about 4N + 6 temporaries (24 at N = 4) and 4
 * pa (4N + 12 and 6 pa with the texture), so that each lands on a window that
 * has run with one DOUTI: the names are the temporaries at the default window.
 * p24 fits a window of 28 as well: the control. With SGX_FS_WINDOW_MAX=28
 * every other one spills.
 * window: the chain variants for windows=, and p24 (its window from 28 up).
 * stock: pressure from N = 3 to 14 (about 18 to 62 temporaries on ours), for
 * the stock driver, whose compiler picks its own window and spilling.
 */
static const struct variant variants[] = {
   {"p24", KIND_PRESSURE, GROUP_SPILL, 4, 0, 0, 0, 0, "24 temporaries + 4 pa, window 28 (control)"},
   {"p30", KIND_PRESSURE, GROUP_SPILL, 6, 0, 0, 0, 0, "30 temporaries + 4 pa, window 36"},
   {"p38", KIND_PRESSURE, GROUP_SPILL, 8, 0, 0, 0, 0, "38 temporaries + 4 pa, window 44"},
   {"p50", KIND_PRESSURE, GROUP_SPILL, 11, 0, 0, 0, 0, "50 temporaries + 4 pa, window 56"},
   {"t28", KIND_PRESSURE, GROUP_SPILL, 4, 1, 0, 0, 0, "p24 + a dependent read: 28 + 6 pa, window 36"},
   {"t36", KIND_PRESSURE, GROUP_SPILL, 6, 1, 0, 0, 0, "p30 + a dependent read: 36 + 6 pa, window 44"},
   {"w", KIND_CHAIN, GROUP_WINDOW, W_ALU_STEPS, 0, 0, 0, 0, "an 8-step ALU chain on one vec4 (window 16)"},
   {"w1n", KIND_CHAIN, GROUP_WINDOW, W_TEX_STEPS, 1, 0, 0, 0, "8 steps, 1 dependent read, nearest (window 20)"},
   {"w1l", KIND_CHAIN, GROUP_WINDOW, W_TEX_STEPS, 1, 1, 0, 0, "8 steps, 1 dependent read, linear (window 20)"},
   {"w4n", KIND_CHAIN, GROUP_WINDOW, W_TEX_STEPS, 4, 0, 0, 0, "8 steps, 4 dependent reads, nearest (window 28)"},
   {"w4l", KIND_CHAIN, GROUP_WINDOW, W_TEX_STEPS, 4, 1, 0, 0, "8 steps, 4 dependent reads, linear (window 28)"},
   {"r03", KIND_PRESSURE, GROUP_STOCK, 3, 0, 0, 0, 0, "pressure N = 3"},
   {"r04", KIND_PRESSURE, GROUP_STOCK, 4, 0, 0, 0, 0, "pressure N = 4 (p24)"},
   {"r05", KIND_PRESSURE, GROUP_STOCK, 5, 0, 0, 0, 0, "pressure N = 5"},
   {"r06", KIND_PRESSURE, GROUP_STOCK, 6, 0, 0, 0, 0, "pressure N = 6 (p30)"},
   {"r07", KIND_PRESSURE, GROUP_STOCK, 7, 0, 0, 0, 0, "pressure N = 7"},
   {"r08", KIND_PRESSURE, GROUP_STOCK, 8, 0, 0, 0, 0, "pressure N = 8 (p38)"},
   {"r09", KIND_PRESSURE, GROUP_STOCK, 9, 0, 0, 0, 0, "pressure N = 9"},
   {"r10", KIND_PRESSURE, GROUP_STOCK, 10, 0, 0, 0, 0, "pressure N = 10"},
   {"r11", KIND_PRESSURE, GROUP_STOCK, 11, 0, 0, 0, 0, "pressure N = 11 (p50)"},
   {"r12", KIND_PRESSURE, GROUP_STOCK, 12, 0, 0, 0, 0, "pressure N = 12"},
   {"r13", KIND_PRESSURE, GROUP_STOCK, 13, 0, 0, 0, 0, "pressure N = 13"},
   {"r14", KIND_PRESSURE, GROUP_STOCK, 14, 0, 0, 0, 0, "pressure N = 14"},
   /* occ: the timing model's probes (sgx544-timing.md), steps=K sets the chain length */
   {"ad", KIND_CHAIN, GROUP_OCC, OCC_STEPS, 0, 0, 0, 1, "a dependent ALU chain on one vec4"},
   {"ai", KIND_ILP, GROUP_OCC, OCC_STEPS, 0, 0, 0, 1, "four independent ALU chains of the same length"},
   {"m1", KIND_CHAIN, GROUP_OCC, OCC_STEPS, 1, 0, 0, 1, "the chain, then 1 dependent read, nearest, scattered (misses)"},
   {"m4", KIND_CHAIN, GROUP_OCC, OCC_STEPS, 4, 0, 0, 1, "the chain, then 4 dependent reads, nearest, scattered (misses)"},
   {"h1", KIND_CHAIN, GROUP_OCC, OCC_STEPS, 1, 0, 1, 1, "the chain, then 1 dependent read, nearest, within a texel (hits)"},
   {"h4", KIND_CHAIN, GROUP_OCC, OCC_STEPS, 4, 0, 1, 1, "the chain, then 4 dependent reads, nearest, within a texel (hits)"},
};
#define N_VARIANTS (sizeof(variants) / sizeof(variants[0]))
/* the p24 entry, which the window group also takes */
#define P24_NAME "p24"

static const char *const swizzle_names[SWIZZLES] = {"xyzw", "yzwx", "zwxy", "wxyz"};
/* the chain reads' coordinate pairs, and their components in t */
static const char *const read_pairs[MAX_READS] = {"xy", "zw", "yx", "wz"};
static const unsigned read_pair_comps[MAX_READS][2] = {{0, 1}, {2, 3}, {1, 0}, {3, 2}};

/* the check's sample points, as fractions of the width and height */
static const float check_points[CHECK_POINTS][2] = {
   {0.5f, 0.5f}, {0.1f, 0.1f}, {0.9f, 0.1f}, {0.1f, 0.9f},
   {0.9f, 0.9f}, {0.3f, 0.7f}, {0.7f, 0.3f},
};

static const char vs_src[] =
   "attribute highp vec2 a_pos;\n"
   "varying highp vec4 v;\n"
   "void main()\n"
   "{\n"
   "    gl_Position = vec4(a_pos, 0.0, 1.0);\n"
   "    highp vec2 uv = a_pos * 0.5 + 0.5;\n"
   "    v = vec4(uv, 1.0 - uv);\n"
   "}\n";

static FILE *out_err; /* the original stderr while the driver's goes to a file */

struct coefs {
   unsigned n, passes;
   float a[MAX_COEFS], b[MAX_COEFS];
   float w_first, w_rest, t0_bias, acc_init;
   float scale[MAX_READS], offset[MAX_READS], keep, texel, ilp_mix;
   char a_txt[MAX_COEFS][LINE_CHARS], b_txt[MAX_COEFS][LINE_CHARS];
   char w_first_txt[LINE_CHARS], w_rest_txt[LINE_CHARS];
   char t0_bias_txt[LINE_CHARS], acc_init_txt[LINE_CHARS];
   char scale_txt[MAX_READS][LINE_CHARS], offset_txt[MAX_READS][LINE_CHARS];
   char keep_txt[LINE_CHARS], texel_txt[LINE_CHARS], ilp_mix_txt[LINE_CHARS];
};

/* a literal the shader and the reference both use: printed, then read back */
static float
literal(float x, char *txt)
{
   snprintf(txt, LINE_CHARS, "%.*f", FLOAT_LITERAL_DIGITS, x);
   return strtof(txt, NULL);
}

static void
make_coefs(struct coefs *c, unsigned n, unsigned passes, int hit)
{
   c->n = n;
   c->passes = passes;
   for (unsigned i = 0; i < MAX_COEFS; i++) { /* all: the pure uniforms read the first few */
      c->a[i] = literal(COEF_A_BASE + COEF_A_STEP * (float)(i % COEF_A_PERIOD), c->a_txt[i]);
      c->b[i] = literal(COEF_B_BASE + COEF_B_STEP * (float)(i % COEF_B_PERIOD), c->b_txt[i]);
   }
   c->w_first = literal(FIRST_PASS_WEIGHT / (float)n, c->w_first_txt);
   c->w_rest = literal(REST_PASS_WEIGHT / ((float)n * (float)(passes - 1)), c->w_rest_txt);
   c->t0_bias = literal(T0_BIAS, c->t0_bias_txt);
   c->acc_init = literal(ACC_INIT_SCALE, c->acc_init_txt);
   for (unsigned k = 0; k < MAX_READS; k++) {
      c->scale[k] = literal(hit ? HIT_SCALE : READ_SCALE_BASE + READ_SCALE_STEP * (float)k,
                            c->scale_txt[k]);
      c->offset[k] = literal(READ_OFFSET_STEP * (float)(k + 1), c->offset_txt[k]);
   }
   c->keep = literal(MIX_KEEP, c->keep_txt);
   c->texel = literal(MIX_TEXEL, c->texel_txt);
   c->ilp_mix = literal(ILP_MIX, c->ilp_mix_txt);
}

static void __attribute__((format(printf, 3, 4)))
append(char *buf, size_t *len, const char *fmt, ...)
{
   va_list ap;
   int n;

   if (*len >= SHADER_SRC_CHARS)
      return;
   va_start(ap, fmt);
   n = vsnprintf(buf + *len, SHADER_SRC_CHARS - *len, fmt, ap);
   va_end(ap);
   if (n > 0)
      *len += (size_t)n;
}

static unsigned
t_rotation(unsigned i)
{
   return (i * T_SWIZZLE_STEP) % SWIZZLES;
}

static unsigned
v_rotation(unsigned i)
{
   return (i * V_SWIZZLE_STEP + 1) % SWIZZLES;
}

static int
make_fs_pressure(const struct variant *va, const struct coefs *c, char *buf)
{
   size_t len = 0;

   append(buf, &len, "precision highp float;\n");
   append(buf, &len, "varying highp vec4 v;\n");
   if (va->reads)
      append(buf, &len, "uniform sampler2D u_tex;\n");
   append(buf, &len, "void main()\n{\n");
   append(buf, &len, "    vec4 t0 = v * %s + %s;\n", c->a_txt[0], c->t0_bias_txt);
   for (unsigned i = 1; i < c->n; i++)
      append(buf, &len, "    vec4 t%u = t%u.%s * %s + v.%s * %s;\n", i, i - 1,
             swizzle_names[t_rotation(i)], c->a_txt[i], swizzle_names[v_rotation(i)],
             c->b_txt[i]);
   append(buf, &len, "    vec4 acc = v * %s;\n", c->acc_init_txt);
   if (va->reads)
      append(buf, &len, "    vec4 s = texture2D(u_tex, t%u.xy);\n", c->n - 1);
   for (unsigned p = 0; p < c->passes; p++) {
      for (unsigned i = 0; i < c->n; i++)
         append(buf, &len, "    acc = acc + t%u * %s;\n", i, p ? c->w_rest_txt : c->w_first_txt);
      if (p == 0 && va->reads)
         append(buf, &len, "    acc = acc * s;\n");
   }
   append(buf, &len, "    gl_FragColor = acc;\n}\n");
   return len < SHADER_SRC_CHARS ? 0 : -1;
}

static int
make_fs_chain(const struct variant *va, const struct coefs *c, char *buf)
{
   size_t len = 0;

   append(buf, &len, "precision highp float;\n");
   append(buf, &len, "varying highp vec4 v;\n");
   if (va->reads)
      append(buf, &len, "uniform sampler2D u_tex;\n");
   if (va->pure)
      append(buf, &len, PURE_UNIFORMS_SRC);
   append(buf, &len, "void main()\n{\n");
   append(buf, &len, "    vec4 t = v * %s + %s;\n", c->a_txt[0], c->t0_bias_txt);
   for (unsigned i = 1; i < c->n; i++) {
      if (va->pure)
         append(buf, &len, "    t = t.%s * ua[%u] + ub[%u];\n", swizzle_names[t_rotation(i)],
                i % COEF_A_PERIOD, i % COEF_B_PERIOD);
      else
         append(buf, &len, "    t = t.%s * %s + v.%s * %s;\n", swizzle_names[t_rotation(i)],
                c->a_txt[i], swizzle_names[v_rotation(i)], c->b_txt[i]);
   }
   append(buf, &len, "    vec4 acc = t;\n");
   for (unsigned k = 0; k < va->reads; k++)
      append(buf, &len, "    acc = acc * %s + texture2D(u_tex, t.%s * %s + %s) * %s;\n",
             c->keep_txt, read_pairs[k], c->scale_txt[k], c->offset_txt[k], c->texel_txt);
   append(buf, &len, "    gl_FragColor = acc;\n}\n");
   return len < SHADER_SRC_CHARS ? 0 : -1;
}

/* ILP_CHAINS chains like the chain variant's, chain j reading v rotated by j */
static int
make_fs_ilp(const struct variant *va, const struct coefs *c, char *buf)
{
   size_t len = 0;

   append(buf, &len, "precision highp float;\n");
   append(buf, &len, "varying highp vec4 v;\n");
   if (va->pure)
      append(buf, &len, PURE_UNIFORMS_SRC);
   append(buf, &len, "void main()\n{\n");
   for (unsigned j = 0; j < ILP_CHAINS; j++)
      append(buf, &len, "    vec4 t%u = v.%s * %s + %s;\n", j, swizzle_names[j % SWIZZLES],
             c->a_txt[0], c->t0_bias_txt);
   for (unsigned i = 1; i < c->n; i++)
      for (unsigned j = 0; j < ILP_CHAINS; j++) {
         if (va->pure)
            append(buf, &len, "    t%u = t%u.%s * ua[%u] + ub[%u];\n", j, j,
                   swizzle_names[t_rotation(i)], i % COEF_A_PERIOD, i % COEF_B_PERIOD);
         else
            append(buf, &len, "    t%u = t%u.%s * %s + v.%s * %s;\n", j, j,
                   swizzle_names[t_rotation(i)], c->a_txt[i],
                   swizzle_names[(v_rotation(i) + j) % SWIZZLES], c->b_txt[i]);
      }
   append(buf, &len, "    gl_FragColor = (t0 + t1 + t2 + t3) * %s;\n}\n", c->ilp_mix_txt);
   return len < SHADER_SRC_CHARS ? 0 : -1;
}

static int
make_fs(const struct variant *va, const struct coefs *c, char *buf)
{
   if (va->kind == KIND_ILP)
      return make_fs_ilp(va, c, buf);
   return va->kind == KIND_CHAIN ? make_fs_chain(va, c, buf) : make_fs_pressure(va, c, buf);
}

/* ---- textures and the CPU reference */

/* the pressure texture's texel: nearest, clamped */
static void
tex_texel(float u, float w, float out[VEC4_COMPONENTS])
{
   int i = (int)floorf(u * (float)TEX_SIDE_PX);
   int j = (int)floorf(w * (float)TEX_SIDE_PX);

   if (i < 0)
      i = 0;
   if (i >= TEX_SIDE_PX)
      i = TEX_SIDE_PX - 1;
   if (j < 0)
      j = 0;
   if (j >= TEX_SIDE_PX)
      j = TEX_SIDE_PX - 1;
   out[0] = (float)(i / TEX_GRADIENT_DIVISOR) / COLOR_MAX_F;
   out[1] = (float)(j / TEX_GRADIENT_DIVISOR) / COLOR_MAX_F;
   out[2] = (float)(COLOR_MAX - i / TEX_GRADIENT_DIVISOR) / COLOR_MAX_F;
   out[3] = (float)(COLOR_MAX - j / TEX_GRADIENT_DIVISOR) / COLOR_MAX_F;
}

static void
make_texture(unsigned char *px)
{
   for (unsigned j = 0; j < TEX_SIDE_PX; j++) {
      for (unsigned i = 0; i < TEX_SIDE_PX; i++) {
         unsigned char *t = px + (j * TEX_SIDE_PX + i) * VEC4_COMPONENTS;

         t[0] = (unsigned char)(i / TEX_GRADIENT_DIVISOR);
         t[1] = (unsigned char)(j / TEX_GRADIENT_DIVISOR);
         t[2] = (unsigned char)(COLOR_MAX - i / TEX_GRADIENT_DIVISOR);
         t[3] = (unsigned char)(COLOR_MAX - j / TEX_GRADIENT_DIVISOR);
      }
   }
}

/* the big texture's triangle wave at texel x (any integer, wrapped) */
static unsigned char
tri(int x)
{
   int m = x & (BIGTEX_SIDE_PX - 1);
   int d = abs(m - BIGTEX_HALF_PX); /* 0..BIGTEX_HALF_PX */

   return (unsigned char)(d * COLOR_MAX / BIGTEX_HALF_PX);
}

static void
big_texel_bytes(int i, int j, unsigned char out[VEC4_COMPONENTS])
{
   out[0] = tri(i);
   out[1] = tri(j);
   out[2] = tri(i + BIGTEX_CH2_J_STEP * j);
   out[3] = tri(i + BIGTEX_CH3_J_STEP * j);
}

static unsigned char *
make_big_texture(void)
{
   unsigned char *px = malloc((size_t)BIGTEX_SIDE_PX * BIGTEX_SIDE_PX * VEC4_COMPONENTS);

   if (!px)
      return NULL;
   for (int j = 0; j < BIGTEX_SIDE_PX; j++)
      for (int i = 0; i < BIGTEX_SIDE_PX; i++)
         big_texel_bytes(i, j, px + ((size_t)j * BIGTEX_SIDE_PX + i) * VEC4_COMPONENTS);
   return px;
}

/* the big texture sampled at (u, w), repeating, nearest or linear */
static void
big_sample(float u, float w, int linear, float out[VEC4_COMPONENTS])
{
   unsigned char a[VEC4_COMPONENTS], b[VEC4_COMPONENTS], c[VEC4_COMPONENTS],
      d[VEC4_COMPONENTS];

   if (!linear) {
      big_texel_bytes((int)floorf(u * (float)BIGTEX_SIDE_PX),
                      (int)floorf(w * (float)BIGTEX_SIDE_PX), a);
      for (unsigned k = 0; k < VEC4_COMPONENTS; k++)
         out[k] = (float)a[k] / COLOR_MAX_F;
      return;
   }
   float x = u * (float)BIGTEX_SIDE_PX - TEXEL_CENTER;
   float y = w * (float)BIGTEX_SIDE_PX - TEXEL_CENTER;
   int i0 = (int)floorf(x), j0 = (int)floorf(y);
   float fx = x - (float)i0, fy = y - (float)j0;

   big_texel_bytes(i0, j0, a);
   big_texel_bytes(i0 + 1, j0, b);
   big_texel_bytes(i0, j0 + 1, c);
   big_texel_bytes(i0 + 1, j0 + 1, d);
   for (unsigned k = 0; k < VEC4_COMPONENTS; k++) {
      float top = (float)a[k] + ((float)b[k] - (float)a[k]) * fx;
      float bot = (float)c[k] + ((float)d[k] - (float)c[k]) * fx;

      out[k] = (top + (bot - top) * fy) / COLOR_MAX_F;
   }
}

static void
chain_t_rot(const struct coefs *c, const float v[VEC4_COMPONENTS], unsigned steps,
            unsigned rot, int pure, float t[VEC4_COMPONENTS])
{
   float prev[VEC4_COMPONENTS];

   for (unsigned k = 0; k < VEC4_COMPONENTS; k++)
      t[k] = v[(k + rot) % SWIZZLES] * c->a[0] + c->t0_bias;
   for (unsigned i = 1; i < steps; i++) {
      memcpy(prev, t, sizeof(prev));
      for (unsigned k = 0; k < VEC4_COMPONENTS; k++)
         t[k] = prev[(k + t_rotation(i)) % SWIZZLES] * c->a[i] +
                (pure ? c->b[i] : v[(k + v_rotation(i) + rot) % SWIZZLES] * c->b[i]);
   }
}

static void
chain_t(const struct coefs *c, const float v[VEC4_COMPONENTS], unsigned steps,
        float t[VEC4_COMPONENTS])
{
   chain_t_rot(c, v, steps, 0, 0, t);
}

/* the shader on the CPU, for the pixel whose center is at (u, w) in [0, 1] */
static void
reference(const struct variant *va, const struct coefs *c, float u, float w,
          unsigned char out[VEC4_COMPONENTS])
{
   float v[VEC4_COMPONENTS] = {u, w, 1.0f - u, 1.0f - w};
   float acc[VEC4_COMPONENTS], s[VEC4_COMPONENTS];

   if (va->kind == KIND_ILP) {
      float t[VEC4_COMPONENTS];

      memset(acc, 0, sizeof(acc));
      for (unsigned j = 0; j < ILP_CHAINS; j++) {
         chain_t_rot(c, v, c->n, j, va->pure, t);
         for (unsigned k = 0; k < VEC4_COMPONENTS; k++)
            acc[k] += t[k];
      }
      for (unsigned k = 0; k < VEC4_COMPONENTS; k++)
         acc[k] *= c->ilp_mix;
   } else if (va->kind == KIND_CHAIN) {
      float t[VEC4_COMPONENTS];

      chain_t_rot(c, v, c->n, 0, va->pure, t);
      memcpy(acc, t, sizeof(acc));
      for (unsigned r = 0; r < va->reads; r++) {
         big_sample(t[read_pair_comps[r][0]] * c->scale[r] + c->offset[r],
                    t[read_pair_comps[r][1]] * c->scale[r] + c->offset[r], va->linear, s);
         for (unsigned k = 0; k < VEC4_COMPONENTS; k++)
            acc[k] = acc[k] * c->keep + s[k] * c->texel;
      }
   } else {
      float t[MAX_COEFS][VEC4_COMPONENTS];

      for (unsigned i = 0; i < c->n; i++)
         chain_t(c, v, i + 1, t[i]);
      for (unsigned k = 0; k < VEC4_COMPONENTS; k++)
         acc[k] = v[k] * c->acc_init;
      if (va->reads)
         tex_texel(t[c->n - 1][0], t[c->n - 1][1], s);
      for (unsigned p = 0; p < c->passes; p++) {
         for (unsigned i = 0; i < c->n; i++)
            for (unsigned k = 0; k < VEC4_COMPONENTS; k++)
               acc[k] = acc[k] + t[i][k] * (p ? c->w_rest : c->w_first);
         if (p == 0 && va->reads)
            for (unsigned k = 0; k < VEC4_COMPONENTS; k++)
               acc[k] *= s[k];
      }
   }
   for (unsigned k = 0; k < VEC4_COMPONENTS; k++) {
      float x = acc[k] < 0.0f ? 0.0f : acc[k] > 1.0f ? 1.0f : acc[k];

      out[k] = (unsigned char)(x * COLOR_MAX_F + BYTE_ROUND);
   }
}

/* ---- the job-timing ring */

struct ring {
   char path[LINE_CHARS];
   int ok;
   unsigned long long last_id;
   double timer_hz;
};

struct jobs {
   double *ticks, *ns;
   unsigned n, cap;
   unsigned long long first_id, last_id; /* render jobs: the first and last job's id */
};

static int
glob_first(const char *pattern, char *out)
{
   glob_t g;
   int found = 0;

   if (glob(pattern, 0, NULL, &g) == 0 && g.gl_pathc > 0) {
      snprintf(out, LINE_CHARS, "%s", g.gl_pathv[0]);
      found = 1;
   }
   globfree(&g);
   return found;
}

/* job_timing on, when the module has it and it is off */
static void
job_timing_on(void)
{
   char val[LINE_CHARS] = "";
   FILE *f = fopen(JOB_TIMING_PARAM, "r");

   if (!f) {
      printf("job timing: no %s (a module without the timing ring)\n", JOB_TIMING_PARAM);
      return;
   }
   if (!fgets(val, sizeof(val), f))
      val[0] = 0;
   fclose(f);
   if (val[0] == 'Y' || (val[0] >= '1' && val[0] <= '9'))
      return; /* on already, at any level (job_timing=2 also samples the counters) */
   f = fopen(JOB_TIMING_PARAM, "w");
   if (!f || fputs("1\n", f) < 0 || fclose(f) != 0) {
      printf("job timing: could not turn %s on (%s)\n", JOB_TIMING_PARAM, strerror(errno));
      return;
   }
   printf("job timing: turned on\n");
}

static double
timer_hz_read(void)
{
   char path[LINE_CHARS], line[LINE_CHARS], name[LINE_CHARS];
   unsigned long long hz = 0;
   FILE *f;

   if (!glob_first(TIMER_CAL_GLOB, path) || !(f = fopen(path, "r")))
      return DEFAULT_TIMER_HZ;
   while (fgets(line, sizeof(line), f)) {
      const char *p = strstr(line, "ticks/s ");

      if (sscanf(line, "%255s", name) == 1 && !strcmp(name, TIMER_CAL_BANK) && p)
         hz = strtoull(p + strlen("ticks/s "), NULL, 10);
   }
   fclose(f);
   return hz ? (double)hz : DEFAULT_TIMER_HZ;
}

static void
jobs_add(struct jobs *j, double ticks, double ns)
{
   if (!j || j->n >= j->cap)
      return;
   j->ticks[j->n] = ticks;
   j->ns[j->n] = ns;
   j->n++;
}

/* every job past ring->last_id: render jobs to render, every job but the null
 * ones to any (either may be NULL: skipped) */
static void
ring_collect(struct ring *r, struct jobs *render, struct jobs *any)
{
   char line[LINE_CHARS];
   FILE *f;

   if (!r->ok || !(f = fopen(r->path, "r")))
      return;
   while (fgets(line, sizeof(line), f)) {
      unsigned long long id, client, sub_ns, q_ns, run_ns, tas_ns, tae_ns, kick_ns, end_ns;
      unsigned long long init_ns, sig_ns;
      unsigned cores, tx, ty, tk, d0, dc0, dc1;
      char kind[RING_KIND_CHARS];

      if (line[0] == '#')
         continue;
      /* id kind client cores tiles_x tiles_y ta_kicks submit queued run ta_start ta_end
       * kick end ticks_bank0 ticks_core0 ticks_core1 init signal */
      if (sscanf(line, "%llu %15s %llu %u %u %u %u %llu %llu %llu %llu %llu %llu %llu %u %u %u "
                 "%llu %llu", &id, kind, &client, &cores, &tx, &ty, &tk, &sub_ns, &q_ns,
                 &run_ns, &tas_ns, &tae_ns, &kick_ns, &end_ns, &d0, &dc0, &dc1, &init_ns,
                 &sig_ns) != RING_FIELDS)
         continue;
      if (id <= r->last_id)
         continue;
      r->last_id = id;
      double dns = end_ns >= kick_ns ? (double)(end_ns - kick_ns) : 0.0;

      if (!strcmp(kind, RING_KIND_RENDER) || !strcmp(kind, RING_KIND_RENDER_3D)) {
         jobs_add(render, (double)d0, dns);
         if (render && render->n == 1)
            render->first_id = id;
         if (render)
            render->last_id = id;
      }
      if (strcmp(kind, RING_KIND_NULL))
         jobs_add(any, (double)d0, dns);
   }
   fclose(f);
}

static void
ring_open(struct ring *r)
{
   memset(r, 0, sizeof(*r));
   r->timer_hz = DEFAULT_TIMER_HZ;
   job_timing_on();
   if (!glob_first(RING_GLOB, r->path)) {
      printf("job timing: no %s; GPU fields will read n/a\n", RING_GLOB);
      return;
   }
   r->ok = 1;
   r->timer_hz = timer_hz_read();
   ring_collect(r, NULL, NULL); /* skip what is already there */
   printf("job timing: %s, timer %.0f ticks/s\n", r->path, r->timer_hz);
}

/* the timed render jobs' perf counter deltas, summed per bank (job_timing=2; the module's
 * pvrsgx_perf_counters): one PERF line per bank with the words that moved */
static void
perf_report(const char *name, int window, const struct jobs *render)
{
   static const char *const bank_names[PERF_BANKS] = {"bank0", "core0", "core1"};
   unsigned long long sum[PERF_BANKS][PERF_WORDS] = {{0}};
   unsigned offs[PERF_WORDS] = {0};
   char path[LINE_CHARS], line[PERF_LINE_CHARS];
   unsigned jobs = 0;
   int take = 0;
   FILE *f;

   if (!render->n || !glob_first(PERF_GLOB, path) || !(f = fopen(path, "r"))) {
      printf("PERF name=%s window=%d none\n", name, window);
      return;
   }
   while (fgets(line, sizeof(line), f)) {
      unsigned long long id;
      char kind[RING_KIND_CHARS], bank[RING_KIND_CHARS];

      if (!strncmp(line, "# words:", strlen("# words:"))) {
         char *p = line + strlen("# words:");

         for (unsigned w = 0; w < PERF_WORDS; w++)
            offs[w] = (unsigned)strtoul(p, &p, HEX_BASE);
         continue;
      }
      if (sscanf(line, "job %llu %15s", &id, kind) == 2) {
         take = id >= render->first_id && id <= render->last_id &&
                (!strcmp(kind, RING_KIND_RENDER) || !strcmp(kind, RING_KIND_RENDER_3D));
         jobs += take;
         continue;
      }
      if (!take || sscanf(line, " %15s", bank) != 1)
         continue;
      for (unsigned b = 0; b < PERF_BANKS; b++) {
         char *p;

         if (strcmp(bank, bank_names[b]))
            continue;
         p = strstr(line, bank) + strlen(bank);
         for (unsigned w = 0; w < PERF_WORDS; w++)
            sum[b][w] += strtoul(p, &p, HEX_BASE);
      }
   }
   fclose(f);
   for (unsigned b = 0; b < PERF_BANKS; b++) {
      printf("PERF name=%s window=%d bank=%s jobs=%u", name, window, bank_names[b], jobs);
      for (unsigned w = 0; w < PERF_WORDS; w++)
         if (sum[b][w])
            printf(" 0x%04x=%llu", offs[w], sum[b][w]);
      printf("\n");
   }
}

/* ---- the driver's debug output */

struct dbg {
   int fd;          /* the file fd 2 now writes to, or -1 */
   off_t off;       /* where the current measurement's output starts */
   char path[LINE_CHARS];
};

struct prog_stats {
   int decl_temps, decl_pa, spill_dwords;
   int window, temps, pa, doutis;
   long pctl;       /* the last draw's pixel control word, or STAT_UNKNOWN */
};

static void
dbg_open(struct dbg *d, const char *path)
{
   int saved;

   d->fd = -1;
   d->off = 0;
   out_err = stderr;
   if (!path || !strcmp(path, "-") || !getenv("SGX_DEBUG"))
      return;
   snprintf(d->path, sizeof(d->path), "%s", path);
   d->fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
   if (d->fd < 0) {
      fprintf(stderr, "sgx_regpress544: cannot open %s: %s\n", path, strerror(errno));
      return;
   }
   saved = dup(STDERR_FILENO);
   if (saved < 0 || !(out_err = fdopen(saved, "w"))) {
      out_err = stderr;
      close(d->fd);
      d->fd = -1;
      return;
   }
   fflush(stderr);
   dup2(d->fd, STDERR_FILENO);
   printf("driver debug output: %s\n", path);
}

static void
dbg_mark(struct dbg *d)
{
   if (d->fd < 0)
      return;
   fflush(stderr);
   d->off = lseek(d->fd, 0, SEEK_END);
}

static int
int_after(const char *line, const char *key, const char *fmt, int *a, int *b, int *c, int *e)
{
   const char *p = strstr(line, key);

   if (!p)
      return 0;
   return sscanf(p + strlen(key), fmt, a, b, c, e);
}

static void
pctl_after(const char *line, const char *key, long *pctl)
{
   const char *p = strstr(line, key);

   if (p)
      *pctl = (long)strtoul(p + strlen(key), NULL, HEX_BASE);
}

/* the window, temporaries, pa, DOUTIs, spill and pixel control word of the
 * draws since dbg_mark (the last draw's) */
static void
dbg_stats(struct dbg *d, struct prog_stats *st)
{
   char line[DBG_LINE_CHARS];
   FILE *f;
   int x, y, z, w;

   st->decl_temps = st->decl_pa = st->window = st->temps = st->pa = st->doutis = STAT_UNKNOWN;
   st->spill_dwords = STAT_UNKNOWN;
   st->pctl = STAT_UNKNOWN;
   if (d->fd < 0)
      return;
   fflush(stderr);
   f = fopen(d->path, "r");
   if (!f)
      return;
   if (fseeko(f, d->off, SEEK_SET) != 0) {
      fclose(f);
      return;
   }
   st->spill_dwords = 0;
   while (fgets(line, sizeof(line), f)) {
      if (int_after(line, DBG_DECLARES, "%d temporaries and %d pa", &x, &y, &z, &w) == 2) {
         st->decl_temps = x;
         st->decl_pa = y;
      }
      if (int_after(line, DBG_SPILLS, "%d dwords", &x, &y, &z, &w) == 1)
         st->spill_dwords = x;
      if (int_after(line, DBG_WINDOW, "%d registers (%d temporaries, %d pa, %d DOUTIs",
                    &x, &y, &z, &w) == 4) {
         st->window = x;
         st->temps = y;
         st->pa = z;
         st->doutis = w;
         pctl_after(line, DBG_CONTROL_WORD, &st->pctl);
      }
      /* SGX_FS_PCTL_OR/CLEAR: the word as it went out, logged after the table's */
      pctl_after(line, DBG_PCTL_FORCED, &st->pctl);
   }
   fclose(f);
}

/* ---- GL */

static GLuint
make_shader(GLenum type, const char *src, const char *name)
{
   GLuint sh = glCreateShader(type);
   GLint ok = 0;

   glShaderSource(sh, 1, &src, NULL);
   glCompileShader(sh);
   glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      char log[LOG_CHARS];

      glGetShaderInfoLog(sh, sizeof(log), NULL, log);
      fprintf(out_err, "sgx_regpress544: %s shader compile failed: %s\n", name, log);
      glDeleteShader(sh);
      return 0;
   }
   return sh;
}

static GLuint
make_program(const char *fs, const char *name)
{
   GLuint vsh = make_shader(GL_VERTEX_SHADER, vs_src, name);
   GLuint fsh = make_shader(GL_FRAGMENT_SHADER, fs, name);
   GLuint prog;
   GLint ok = 0;

   if (!vsh || !fsh)
      return 0;
   prog = glCreateProgram();
   glAttachShader(prog, vsh);
   glAttachShader(prog, fsh);
   glBindAttribLocation(prog, 0, "a_pos");
   glLinkProgram(prog);
   glGetProgramiv(prog, GL_LINK_STATUS, &ok);
   glDeleteShader(vsh);
   glDeleteShader(fsh);
   if (!ok) {
      char log[LOG_CHARS];

      glGetProgramInfoLog(prog, sizeof(log), NULL, log);
      fprintf(out_err, "sgx_regpress544: %s program link failed: %s\n", name, log);
      glDeleteProgram(prog);
      return 0;
   }
   return prog;
}

static long long
now_ns(void)
{
   struct timespec ts;

   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (long long)ts.tv_sec * NS_PER_S + ts.tv_nsec;
}

static int
cmp_double(const void *a, const void *b)
{
   double x = *(const double *)a, y = *(const double *)b;

   return x < y ? -1 : x > y;
}

static double
median(double *x, unsigned n)
{
   if (!n)
      return 0.0;
   qsort(x, n, sizeof(*x), cmp_double);
   return n % 2 ? x[n / 2] : (x[n / 2 - 1] + x[n / 2]) / 2.0;
}

static double
sum(const double *x, unsigned n)
{
   double s = 0.0;

   for (unsigned i = 0; i < n; i++)
      s += x[i];
   return s;
}

struct options {
   unsigned width, height, frames, warmup, passes, budget_s;
   unsigned win_lo, win_hi, win_step; /* win_step 0: no sweep */
   int bits;                          /* BITS_TABLE or b22-24's value */
   unsigned steps;                    /* chain and ILP variants' steps (0: the variant's) */
   int perf;                          /* sum the timed jobs' perf counter deltas */
   int timing;
   const char *dbg_path;
};

/* a variant's n: steps= replaces a chain's or the ILP variant's */
static unsigned
variant_n(const struct variant *va, const struct options *o)
{
   return va->kind != KIND_PRESSURE && o->steps ? o->steps : va->n;
}

static void
draw_frame(void)
{
   glClear(GL_COLOR_BUFFER_BIT);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, QUAD_VERTS);
   glFinish();
}

static int
check_pixels(const struct variant *va, const struct coefs *c, const struct options *o,
             int *maxerr)
{
   int tol = va->reads ? TEX_COLOR_TOL : ALU_COLOR_TOL;
   int good = 1;

   *maxerr = 0;
   for (unsigned k = 0; k < CHECK_POINTS; k++) {
      unsigned x = (unsigned)(check_points[k][0] * (float)o->width);
      unsigned y = (unsigned)(check_points[k][1] * (float)o->height);
      unsigned char got[VEC4_COMPONENTS] = {0, 0, 0, 0}, want[VEC4_COMPONENTS];
      int bad = 0;

      reference(va, c, ((float)x + BYTE_ROUND) / (float)o->width,
                ((float)y + BYTE_ROUND) / (float)o->height, want);
      glReadPixels((GLint)x, (GLint)y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, got);
      for (unsigned ch = 0; ch < VEC4_COMPONENTS; ch++) {
         int d = abs((int)got[ch] - (int)want[ch]);

         if (d > *maxerr)
            *maxerr = d;
         if (d > tol)
            bad = 1;
      }
      if (bad) {
         good = 0;
         printf("  %s pixel %u,%u want %u,%u,%u,%u got %u,%u,%u,%u\n", va->name, x, y,
                want[0], want[1], want[2], want[3], got[0], got[1], got[2], got[3]);
      }
   }
   return good;
}

static void
stat_text(int v, char *buf)
{
   if (v == STAT_UNKNOWN)
      snprintf(buf, LINE_CHARS, "?");
   else
      snprintf(buf, LINE_CHARS, "%d", v);
}

/* what one measurement was asked for */
struct point {
   int window_req; /* 0: no sweep */
   int extra;      /* SGX_FS_WINDOW_EXTRA, or -1 when not set */
};

struct buffers {
   double *wall;
   struct jobs render, any;
};

static const char csv_head[] =
   "CSVHEAD,variant,reads,linear,window_req,window,bits,pctl,temps,pa,extra,spill_dwords,"
   "frames,wall_ms_med,gpu_ms_frame,gpu_job_ms_med,jobs,jobkind,correct,maxerr\n";

/* one measurement: warm-up, timed frames, the check, the RESULT and CSV lines */
static int
measure(const struct variant *va, const struct coefs *c, const struct options *o,
        struct ring *ring, struct dbg *dbg, struct buffers *b, const struct point *pt)
{
   struct prog_stats st;
   struct jobs *jb;
   unsigned done;
   long long t_start;
   GLenum err;
   int maxerr = 0, good;
   char s_temps[LINE_CHARS], s_pa[LINE_CHARS], s_dout[LINE_CHARS], s_win[LINE_CHARS],
      s_spill[LINE_CHARS], s_gpu_frame[LINE_CHARS], s_gpu_job[LINE_CHARS],
      s_gpu_ktime[LINE_CHARS], s_pctl[LINE_CHARS];
   const char *jobkind = "none";

   /* the warm-up: the draw-time compile, or the new window's frame record */
   for (unsigned f = 0; f < o->warmup; f++)
      draw_frame();
   dbg_stats(dbg, &st);
   dbg_mark(dbg);

   /* the timed frames */
   ring_collect(ring, NULL, NULL); /* skip the warm-up's jobs */
   b->render.n = b->any.n = 0;
   t_start = now_ns();
   for (done = 0; done < o->frames; done++) {
      long long t0 = now_ns();

      draw_frame();
      b->wall[done] = (double)(now_ns() - t0) / NS_PER_MS;
      if ((done + 1) % RING_POLL_FRAMES == 0)
         ring_collect(ring, &b->render, &b->any);
      if (now_ns() - t_start > (long long)o->budget_s * NS_PER_S) {
         done++;
         printf("  %s: stopped after %u frames (budget %u s)\n", va->name, done, o->budget_s);
         break;
      }
   }
   ring_collect(ring, &b->render, &b->any);
   err = glGetError();

   good = check_pixels(va, c, o, &maxerr) && err == GL_NO_ERROR;
   if (err != GL_NO_ERROR)
      printf("  %s: glGetError 0x%x\n", va->name, err);
   if (pt->window_req && st.window != STAT_UNKNOWN && st.window != pt->window_req)
      printf("  %s: asked for a window of %d, ran with %d\n", va->name, pt->window_req,
             st.window);

   stat_text(st.temps, s_temps);
   stat_text(st.pa, s_pa);
   stat_text(st.doutis, s_dout);
   stat_text(st.window, s_win);
   stat_text(st.spill_dwords, s_spill);
   if (st.pctl == STAT_UNKNOWN)
      snprintf(s_pctl, LINE_CHARS, "?");
   else
      snprintf(s_pctl, LINE_CHARS, "0x%08lx", (unsigned long)st.pctl);
   jb = b->render.n ? &b->render : b->any.n ? &b->any : NULL;
   if (jb) {
      jobkind = jb == &b->render ? RING_KIND_RENDER : "any";
      snprintf(s_gpu_frame, LINE_CHARS, "%.3f",
               sum(jb->ticks, jb->n) / ring->timer_hz * MS_PER_S / done);
      snprintf(s_gpu_job, LINE_CHARS, "%.3f", median(jb->ticks, jb->n) / ring->timer_hz * MS_PER_S);
      snprintf(s_gpu_ktime, LINE_CHARS, "%.3f", median(jb->ns, jb->n) / NS_PER_MS);
   } else {
      snprintf(s_gpu_frame, LINE_CHARS, "n/a");
      snprintf(s_gpu_job, LINE_CHARS, "n/a");
      snprintf(s_gpu_ktime, LINE_CHARS, "n/a");
   }
   double wall_med = median(b->wall, done);

   printf("RESULT name=%s n=%u passes=%u reads=%u linear=%d window_req=%d window=%s extra=%d "
          "bits=%d pctl=%s temps=%s pa=%s douti=%s spill_dwords=%s frames=%u size=%ux%u "
          "wall_ms_med=%.3f gpu_ms_frame=%s gpu_job_ms_med=%s ktime_job_ms_med=%s jobs=%u "
          "jobkind=%s correct=%s maxerr=%d\n",
          va->name, variant_n(va, o), o->passes, va->reads, va->linear, pt->window_req, s_win, pt->extra,
          o->bits, s_pctl, s_temps, s_pa, s_dout, s_spill, done, o->width, o->height, wall_med,
          s_gpu_frame, s_gpu_job, s_gpu_ktime, jb ? jb->n : 0, jobkind, good ? "yes" : "no",
          maxerr);
   printf("CSV,%s,%u,%d,%d,%s,%d,%s,%s,%s,%d,%s,%u,%.3f,%s,%s,%u,%s,%s,%d\n", va->name,
          va->reads, va->linear, pt->window_req, s_win, o->bits, s_pctl, s_temps, s_pa,
          pt->extra, s_spill, done, wall_med, s_gpu_frame, s_gpu_job, jb ? jb->n : 0, jobkind,
          good ? "yes" : "no", maxerr);
   if (o->perf)
      perf_report(va->name, st.window, &b->render);
   fflush(stdout);
   return good;
}

static void
set_env_uint(const char *name, unsigned long v, int hex)
{
   char buf[LINE_CHARS];

   snprintf(buf, sizeof(buf), hex ? "0x%lx" : "%lu", v);
   setenv(name, buf, 1);
}

static int
run_variant(const struct variant *va, const struct options *o, struct ring *ring,
            struct dbg *dbg, GLuint tex, GLuint bigtex)
{
   static char fs[SHADER_SRC_CHARS];
   struct coefs c;
   struct buffers b;
   struct point pt = {0, -1};
   unsigned cap = o->frames * MAX_JOBS_PER_FRAME;
   GLuint prog;
   int good = 1;

   memset(&b, 0, sizeof(b));
   b.wall = calloc(o->frames, sizeof(double));
   b.render.ticks = calloc(cap, sizeof(double));
   b.render.ns = calloc(cap, sizeof(double));
   b.any.ticks = calloc(cap, sizeof(double));
   b.any.ns = calloc(cap, sizeof(double));
   b.render.cap = b.any.cap = cap;
   if (!b.wall || !b.render.ticks || !b.render.ns || !b.any.ticks || !b.any.ns) {
      fprintf(out_err, "sgx_regpress544: out of memory\n");
      good = 0;
      goto out;
   }
   make_coefs(&c, variant_n(va, o), o->passes, va->hit);
   if (make_fs(va, &c, fs)) {
      fprintf(out_err, "sgx_regpress544: %s: shader source too long\n", va->name);
      good = 0;
      goto out;
   }
   if (o->bits != BITS_TABLE) {
      set_env_uint(ENV_PCTL_CLEAR, SGX544_PCTL_B22_24_MASK, 1);
      set_env_uint(ENV_PCTL_OR, FIELD_PREP_U32(SGX544_PCTL_B22_24_MASK, o->bits), 1);
   }
   /* from here: the compile's and the warm-up's debug output (the driver
    * compiles at link and again at the first draw) */
   unsetenv(ENV_WINDOW_EXTRA);
   dbg_mark(dbg);
   prog = make_program(fs, va->name);
   if (!prog) {
      printf("RESULT name=%s n=%u compile=failed correct=no\n", va->name, va->n);
      good = 0;
      goto out;
   }
   glUseProgram(prog);
   if (va->pure) {
      glUniform1fv(glGetUniformLocation(prog, PURE_UA_NAME), COEF_A_PERIOD, c.a);
      glUniform1fv(glGetUniformLocation(prog, PURE_UB_NAME), COEF_B_PERIOD, c.b);
   }
   if (va->reads) {
      glActiveTexture(GL_TEXTURE0 + TEX_UNIT);
      if (va->kind == KIND_CHAIN) {
         GLint filter = va->linear ? GL_LINEAR : GL_NEAREST;

         glBindTexture(GL_TEXTURE_2D, bigtex);
         glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
         glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
      } else {
         glBindTexture(GL_TEXTURE_2D, tex);
      }
      glUniform1i(glGetUniformLocation(prog, "u_tex"), TEX_UNIT);
   }
   while (glGetError() != GL_NO_ERROR)
      ;

   if (!o->win_step) {
      good = measure(va, &c, o, ring, dbg, &b, &pt);
   } else {
      struct prog_stats st;
      int used, own;

      /* the program's own window first, at no padding */
      for (unsigned f = 0; f < o->warmup; f++)
         draw_frame();
      dbg_stats(dbg, &st);
      if (st.temps == STAT_UNKNOWN || st.pa == STAT_UNKNOWN) {
         printf("RESULT name=%s windows= needs SGX_DEBUG=draw (no window in the driver's "
                "output) correct=no\n", va->name);
         good = 0;
      } else {
         used = st.temps + (st.pa > PIXEL_TASK_PA_REGS ? st.pa : PIXEL_TASK_PA_REGS);
         own = (used + PCTL_WINDOW_REGS_PER_UNIT - 1) / PCTL_WINDOW_REGS_PER_UNIT *
               PCTL_WINDOW_REGS_PER_UNIT;
         printf("  %s: own window %d (%d temporaries, %d pa)\n", va->name, own, st.temps,
                st.pa);
         /* LO above HI: the same points, largest first */
         int down = o->win_lo > o->win_hi;
         unsigned first = down ? o->win_hi : o->win_lo, last = down ? o->win_lo : o->win_hi;
         unsigned n_points = (last - first) / o->win_step + 1;

         for (unsigned k = 0; k < n_points; k++) {
            unsigned w = down ? last - k * o->win_step : first + k * o->win_step;

            if (w > PCTL_WINDOW_REGS_MAX)
               continue;
            if ((int)w < own) {
               printf("  %s: window %u is below its own %d: skipped\n", va->name, w, own);
               continue;
            }
            pt.window_req = (int)w;
            pt.extra = (int)w - used;
            set_env_uint(ENV_WINDOW_EXTRA, (unsigned long)pt.extra, 0);
            dbg_mark(dbg);
            good &= measure(va, &c, o, ring, dbg, &b, &pt);
         }
      }
      unsetenv(ENV_WINDOW_EXTRA);
   }
   glDeleteProgram(prog);
out:
   if (o->bits != BITS_TABLE) {
      unsetenv(ENV_PCTL_CLEAR);
      unsetenv(ENV_PCTL_OR);
   }
   free(b.wall);
   free(b.render.ticks);
   free(b.render.ns);
   free(b.any.ticks);
   free(b.any.ns);
   return good;
}

static int
is_option(char **argv, int i)
{
   return strchr(argv[i], '=') || argv[i][0] == '-' || !strcmp(argv[i], "notime") ||
          !strcmp(argv[i], "perf") ||
          !strcmp(argv[i - 1], "--dump");
}

static int
selected(int argc, char **argv, const struct variant *va)
{
   int any = 0;

   for (int i = 1; i < argc; i++) {
      if (is_option(argv, i))
         continue;
      any = 1;
      if (!strcmp(argv[i], va->name) || !strcmp(argv[i], group_names[va->group]))
         return 1;
      if (!strcmp(argv[i], group_names[GROUP_WINDOW]) && !strcmp(va->name, P24_NAME))
         return 1;
   }
   return !any && va->group == GROUP_SPILL;
}

static int
dump(const char *dir, int argc, char **argv, const struct options *o)
{
   static char fs[SHADER_SRC_CHARS];
   char path[LINE_CHARS];

   mkdir(dir, 0755);
   for (unsigned v = 0; v < N_VARIANTS; v++) {
      const struct variant *va = &variants[v];
      struct coefs c;
      FILE *f;

      if (!selected(argc, argv, va))
         continue;
      make_coefs(&c, variant_n(va, o), o->passes, va->hit);
      if (make_fs(va, &c, fs))
         return 1;
      snprintf(path, sizeof(path), "%s/%s.frag", dir, va->name);
      if (!(f = fopen(path, "w")))
         return 1;
      fputs(fs, f);
      fclose(f);
      snprintf(path, sizeof(path), "%s/%s.vert", dir, va->name);
      if (!(f = fopen(path, "w")))
         return 1;
      fputs(vs_src, f);
      fclose(f);
      printf("%s/%s.{vert,frag}\n", dir, va->name);
   }
   return 0;
}

static int
parse_options(int argc, char **argv, struct options *o)
{
   memset(o, 0, sizeof(*o));
   o->width = DEFAULT_WIDTH_PX;
   o->height = DEFAULT_HEIGHT_PX;
   o->frames = DEFAULT_FRAMES;
   o->warmup = DEFAULT_WARMUP_FRAMES;
   o->passes = DEFAULT_PASSES;
   o->budget_s = DEFAULT_BUDGET_S;
   o->bits = BITS_TABLE;
   o->timing = 1;
   o->dbg_path = DEFAULT_DBG_PATH;
   for (int i = 1; i < argc; i++) {
      const char *a = argv[i];

      if (!strncmp(a, "frames=", strlen("frames=")))
         o->frames = (unsigned)atoi(a + strlen("frames="));
      else if (!strncmp(a, "warmup=", strlen("warmup=")))
         o->warmup = (unsigned)atoi(a + strlen("warmup="));
      else if (!strncmp(a, "passes=", strlen("passes=")))
         o->passes = (unsigned)atoi(a + strlen("passes="));
      else if (!strncmp(a, "budget=", strlen("budget=")))
         o->budget_s = (unsigned)atoi(a + strlen("budget="));
      else if (!strncmp(a, "dbg=", strlen("dbg=")))
         o->dbg_path = a + strlen("dbg=");
      else if (!strncmp(a, "steps=", strlen("steps=")))
         o->steps = (unsigned)atoi(a + strlen("steps="));
      else if (!strcmp(a, "perf"))
         o->perf = 1;
      else if (!strncmp(a, "bits=", strlen("bits=")))
         o->bits = atoi(a + strlen("bits="));
      else if (!strncmp(a, "windows=", strlen("windows="))) {
         if (sscanf(a + strlen("windows="), "%u:%u:%u", &o->win_lo, &o->win_hi,
                    &o->win_step) != 3 || !o->win_step)
            return -1;
      } else if (!strncmp(a, "size=", strlen("size="))) {
         if (sscanf(a + strlen("size="), "%ux%u", &o->width, &o->height) != 2)
            return -1;
      } else if (!strcmp(a, "notime"))
         o->timing = 0;
   }
   if (!o->frames || o->frames > MAX_FRAMES || o->passes < MIN_PASSES || o->passes > MAX_PASSES ||
       !o->width || !o->height || o->width > MAX_SIDE_PX || o->height > MAX_SIDE_PX ||
       (o->bits != BITS_TABLE && (o->bits < 0 || o->bits > PCTL_B22_24_VAL_MAX)) ||
       o->steps > MAX_COEFS)
      return -1;
   return 0;
}

int
main(int argc, char **argv)
{
   static const EGLint cattr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                                  EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                                  EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                                  EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
   static const EGLint xattr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   static const GLfloat quad[QUAD_VERTS * QUAD_COMPONENTS] = {
      -1.0f, -1.0f, 1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f,
   };
   struct options o;
   struct ring ring;
   struct dbg dbg;
   unsigned bad = 0, ran = 0;
   static unsigned char texels[TEX_SIDE_PX * TEX_SIDE_PX * VEC4_COMPONENTS];
   GLuint tex = 0, bigtex = 0;
   int need_big = 0;

   if (parse_options(argc, argv, &o)) {
      fprintf(stderr, "usage: sgx_regpress544 [VARIANT|GROUP...] [frames=F] [size=WxH] "
                      "[passes=P] [warmup=N] [budget=S] [windows=LO:HI:STEP] [bits=N] "
                      "[dbg=FILE|-] [notime] | --list | --dump DIR\n");
      return 2;
   }
   if (argc > 1 && !strcmp(argv[1], "--list")) {
      for (unsigned v = 0; v < N_VARIANTS; v++)
         printf("%-4s %-6s n=%2u reads=%u linear=%d  %s\n", variants[v].name,
                group_names[variants[v].group], variants[v].n, variants[v].reads,
                variants[v].linear, variants[v].what);
      return 0;
   }
   if (argc > 2 && !strcmp(argv[1], "--dump"))
      return dump(argv[2], argc, argv, &o);

   printf("sgx_regpress544: size %ux%u frames %u warmup %u passes %u budget %u s",
          o.width, o.height, o.frames, o.warmup, o.passes, o.budget_s);
   if (o.win_step)
      printf(" windows %u:%u:%u", o.win_lo, o.win_hi, o.win_step);
   if (o.bits != BITS_TABLE)
      printf(" bits %d", o.bits);
   printf("\nenv: SGX_FS_WINDOW_MAX=%s SGX_SPILL_MAX_TEMPS=%s SGX_DEBUG=%s\n",
          getenv("SGX_FS_WINDOW_MAX") ? getenv("SGX_FS_WINDOW_MAX") : "(unset)",
          getenv("SGX_SPILL_MAX_TEMPS") ? getenv("SGX_SPILL_MAX_TEMPS") : "(unset)",
          getenv("SGX_DEBUG") ? getenv("SGX_DEBUG") : "(unset)");
   if (o.timing)
      ring_open(&ring);
   else
      memset(&ring, 0, sizeof(ring));
   fputs(csv_head, stdout);
   fflush(stdout);
   dbg_open(&dbg, o.dbg_path);

   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLConfig cfg;
   EGLint nc = 0;
   const EGLint sattr[] = {EGL_WIDTH, (EGLint)o.width, EGL_HEIGHT, (EGLint)o.height, EGL_NONE};

   if (!eglInitialize(dpy, NULL, NULL) || !eglChooseConfig(dpy, cattr, &cfg, 1, &nc) || !nc) {
      fprintf(out_err, "sgx_regpress544: no EGL config\n");
      return 2;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   EGLSurface surf = eglCreatePbufferSurface(dpy, cfg, sattr);
   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xattr);

   if (surf == EGL_NO_SURFACE || ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, surf, surf, ctx)) {
      fprintf(out_err, "sgx_regpress544: no context\n");
      return 2;
   }
   glDisable(GL_DITHER);
   glDisable(GL_BLEND);
   glDisable(GL_DEPTH_TEST);
   glViewport(0, 0, (GLsizei)o.width, (GLsizei)o.height);
   glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, QUAD_COMPONENTS, GL_FLOAT, GL_FALSE, 0, quad);

   make_texture(texels);
   glGenTextures(1, &tex);
   glBindTexture(GL_TEXTURE_2D, tex);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, TEX_SIDE_PX, TEX_SIDE_PX, 0, GL_RGBA,
                GL_UNSIGNED_BYTE, texels);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

   for (unsigned v = 0; v < N_VARIANTS; v++)
      if (selected(argc, argv, &variants[v]) && variants[v].kind == KIND_CHAIN &&
          variants[v].reads)
         need_big = 1;
   if (need_big) {
      unsigned char *px = make_big_texture();

      if (!px) {
         fprintf(out_err, "sgx_regpress544: out of memory\n");
         return 2;
      }
      glGenTextures(1, &bigtex);
      glBindTexture(GL_TEXTURE_2D, bigtex);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, BIGTEX_SIDE_PX, BIGTEX_SIDE_PX, 0, GL_RGBA,
                   GL_UNSIGNED_BYTE, px);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
      free(px);
   }

   for (unsigned v = 0; v < N_VARIANTS; v++) {
      if (!selected(argc, argv, &variants[v]))
         continue;
      ran++;
      bad += !run_variant(&variants[v], &o, &ring, &dbg, tex, bigtex);
   }

   glDeleteTextures(1, &tex);
   if (bigtex)
      glDeleteTextures(1, &bigtex);
   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglDestroyContext(dpy, ctx);
   eglDestroySurface(dpy, surf);
   eglTerminate(dpy);
   printf("sgx_regpress544: %u of %u variants failed\n", bad, ran);
   return bad ? 1 : 0;
}
