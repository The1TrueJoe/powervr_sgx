/*
 * SPDX-License-Identifier: MIT
 * Copyright © 2026 Andrew Haines
 *
 * What each of the SGX544's texture format codes reads, and whether LINEAR filters it. A 4 x 4
 * half-float RGBA texture (NEAREST, its texels 8 bytes) has bytes of ours, and SGX_TEX_PROBE makes
 * the driver read it with another code, in the unit's F32 return. Every channel of every texel is
 * drawn as 24 bits, over three ranges, and read back. A channel is then looked for as a bit field of
 * the texel: every size, offset and width, as unorm, snorm, unsigned, signed and the floats. The
 * bytes are drawn three times: a hash, halves in [-4, 4) and floats in [-4, 4).
 *
 *   sgx_fmt544 [select=N] [raw] CODE... (hex; the program asks for the SGX544 driver)
 *
 * One line a code and channel: the field, or "none", and after it what LINEAR gives half way between
 * two texels of a row: their mean, the nearer one, or something else. "raw" prints the values too.
 */
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

#define PLATFORM_SURFACELESS 0x31DD
#define SIDE        4u /* texels a side */
#define TEXELS      (SIDE * SIDE)
#define CARRIER     8u /* bytes of the texel it is uploaded as */
#define CHANNELS    4u
#define CONTENTS    3u /* a hash, halves, floats */
#define RANGES      3u
#define RGBA        4u
#define SIZES       4u /* texels of 1, 2, 4 and 8 bytes */
#define BITS_A_BYTE 8u
#define MIN_SEEN    6u /* values a field must explain in each of the contents that has them */
#define CODE_MAX    32u
#define STEPS_24BIT 16777216.0
#define MEAN_TOL    (1.0 / 64.0)

/* a value v is drawn as v / (2 range) + 1/2 */
static const double range[RANGES] = {4.5, 131072.0, 8589934592.0};

enum kind { UNORM, SNORM, UINT, SINT, HALF, FLOAT, UF11, UF10, UNORM_REP, SHARED9, UNORM_HALF, KINDS };
static const char *const kind_name[KINDS] = {"unorm", "snorm", "uint", "sint", "half", "float",
                                             "ufloat11", "ufloat10",
                                             "unorm by 8 bits ", "shared exponent ", "unorm by a half "};
#define HALF_BITS 11 /* a half's significant bits */
#define SHARED_EXP_SHIFT 27u /* a 32-bit texel's exponent, over three mantissas of 9 bits */
#define SHARED_EXP_BIAS  24  /* 15 and the mantissa's 9 bits */

static const char *const vs_src =
   "attribute vec2 p;\n"
   "varying highp vec2 at;\n"
   "void main() { at = p * 0.5 + 0.5; gl_Position = vec4(p, 0.0, 1.0); }\n";
/* pixel (x, y): texel x, channel y */
static const char *const fs_src =
   "precision highp float;\n"
   "varying highp vec2 at;\n"
   "uniform sampler2D t;\n"
   "uniform vec4 which;\n"
   "uniform float scale, shift;\n"
   "void main() {\n"
   "   float i = floor(at.x * 16.0), y = floor(i / 4.0);\n"
   "   vec4 c = texture2D(t, vec2(i - 4.0 * y + 0.5 + shift, y + 0.5) / 4.0);\n"
   "   float u = dot(c, which) * scale + 0.5;\n"
   "   vec4 o = vec4(0.0);\n"
   "   if (u >= 0.0 && u < 1.0) {\n"
   "      u *= 256.0; o.x = floor(u); u = (u - o.x) * 256.0;\n"
   "      o.y = floor(u); o.z = floor((u - o.y) * 256.0); o.w = 255.0;\n"
   "   }\n"
   "   gl_FragColor = o / 255.0;\n"
   "}\n";

static GLint u_which, u_scale, u_shift;

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = glCreateShader(type);
   GLint ok;
   char log[512];

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      glGetShaderInfoLog(s, sizeof(log), NULL, log);
      fprintf(stderr, "sgx_fmt544: %s\n", log);
      exit(1);
   }
   return s;
}

/* the texel's place in memory: the coordinates' bits interleaved, y lowest */
static unsigned
twiddle(unsigned x, unsigned y)
{
   return (y & 1) | (x & 1) << 1 | (y & 2) << 1 | (x & 2) << 2;
}

static uint16_t
half_of(float f)
{
   /* (exact for the small multiples of 1/256 used here) */
   uint32_t b;

   memcpy(&b, &f, 4);
   if (!(b & 0x7fffffffu))
      return b >> 16;
   return (b >> 16 & 0x8000u) | ((b >> 23 & 0xffu) - 127 + 15) << 10 | (b >> 13 & 0x3ffu);
}

/* an unsigned small float of 5 exponent bits, or a signed half; NaN when it is no number */
static double
small_float(uint32_t v, unsigned mant, bool sign)
{
   unsigned e = v >> mant & 31, m = v & ((1u << mant) - 1);
   double r = e == 31 ? NAN : e ? ldexp(1.0 + ldexp(m, -(int)mant), (int)e - 15) : ldexp(m, -14 - (int)mant);

   return sign && v >> (mant + 5) & 1 ? -r : r;
}

static double
field(const uint8_t *m, unsigned size, unsigned texel, unsigned off, unsigned width, enum kind k)
{
   uint64_t w = 0;

   memcpy(&w, m + texel * size, size);
   w >>= off;
   w &= width == 64 ? ~0ull : (1ull << width) - 1;
   const int64_t s = w >> (width - 1) & 1 ? (int64_t)w - (int64_t)(1ull << width) : (int64_t)w;

   switch (k) {
   case UNORM: return (double)w / (double)((1ull << width) - 1);
   case SNORM: return fmax(-1.0, (double)s / (double)((1ull << (width - 1)) - 1));
   case UINT:  return (double)w;
   case UNORM_REP: { /* the field's bits repeated down to 8 */
      unsigned v = 0;

      for (int at = 8 - (int)width; at > -(int)width; at -= (int)width)
         v |= at >= 0 ? (unsigned)w << at : (unsigned)w >> -at;
      return v / 255.0;
   }
   case UNORM_HALF: {
      int e;
      const double m = frexp((double)w / (double)((1ull << width) - 1), &e);

      return ldexp(nearbyint(ldexp(m, HALF_BITS)), e - HALF_BITS);
   }
   case SHARED9: {
      uint32_t all;

      memcpy(&all, m + texel * size, 4);
      return ldexp((double)w, (int)(all >> SHARED_EXP_SHIFT) - SHARED_EXP_BIAS);
   }
   case SINT:  return (double)s;
   case HALF:  return small_float((uint32_t)w, 10, true);
   case UF11:  return small_float((uint32_t)w, 6, false);
   case UF10:  return small_float((uint32_t)w, 5, false);
   case FLOAT: {
      uint32_t b = (uint32_t)w;
      float f;

      memcpy(&f, &b, 4);
      return isfinite(f) ? f : NAN;
   }
   default: return NAN;
   }
}

static bool
kind_has(enum kind k, unsigned width, unsigned size)
{
   switch (k) {
   case UNORM_REP: return width >= 2 && width <= 7;
   case SHARED9:   return width == 9 && size == 4;
   case UNORM_HALF: return width >= 2 && width <= 10;
   case HALF:  return width == 16;
   case FLOAT: return width == 32;
   case UF11:  return width == 11;
   case UF10:  return width == 10;
   case SNORM:
   case SINT:  return width >= 2;
   default:    return true;
   }
}

/* every texel's channel ch, NaN where no range holds it; its step in step[] */
static void
read_channel(unsigned ch, float shift, double out[TEXELS], double step[TEXELS])
{
   uint8_t px[TEXELS * RGBA];
   GLfloat which[CHANNELS] = {0};

   which[ch] = 1.0f;
   for (unsigned i = 0; i < TEXELS; i++)
      out[i] = NAN;
   glUniform4fv(u_which, 1, which);
   glUniform1f(u_shift, shift);
   for (unsigned r = 0; r < RANGES; r++) {
      glUniform1f(u_scale, (float)(1.0 / (2.0 * range[r])));
      glClear(GL_COLOR_BUFFER_BIT);
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      glReadPixels(0, 0, TEXELS, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
      for (unsigned i = 0; i < TEXELS; i++) {
         const uint8_t *p = px + i * RGBA;

         if (p[3] != 255 || !isnan(out[i]))
            continue;
         out[i] = ((p[0] * 65536.0 + p[1] * 256.0 + p[2]) / STEPS_24BIT - 0.5) * 2.0 * range[r];
         step[i] = 2.0 * range[r] * 4.0 / STEPS_24BIT;
      }
   }
}

int
main(int argc, char **argv)
{
   static uint8_t mem[CONTENTS][TEXELS * CARRIER];
   static double got[CONTENTS][CHANNELS][TEXELS], step[CONTENTS][CHANNELS][TEXELS];
   static double lin[CHANNELS][TEXELS], lstep[CHANNELS][TEXELS];
   static const float quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
   static const EGLint cattr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
      EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
   static const EGLint sattr[] = {EGL_WIDTH, 64, EGL_HEIGHT, 64, EGL_NONE};
   static const EGLint xattr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   PFNEGLGETPLATFORMDISPLAYEXTPROC gpd =
      (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
   EGLDisplay dpy = gpd ? gpd(PLATFORM_SURFACELESS, EGL_DEFAULT_DISPLAY, NULL) : EGL_NO_DISPLAY;
   EGLConfig cfg;
   EGLint nc = 0;
   GLuint prog, tex[CONTENTS];
   unsigned select = 0;
   bool raw = false;

   if (!dpy || !eglInitialize(dpy, NULL, NULL) || !eglChooseConfig(dpy, cattr, &cfg, 1, &nc) || !nc)
      return fprintf(stderr, "sgx_fmt544: no display or config\n"), 1;
   eglBindAPI(EGL_OPENGL_ES_API);
   EGLSurface surf = eglCreatePbufferSurface(dpy, cfg, sattr);
   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xattr);
   if (!eglMakeCurrent(dpy, surf, surf, ctx))
      return fprintf(stderr, "sgx_fmt544: no context\n"), 1;
   prog = glCreateProgram();
   glAttachShader(prog, shader(GL_VERTEX_SHADER, vs_src));
   glAttachShader(prog, shader(GL_FRAGMENT_SHADER, fs_src));
   glBindAttribLocation(prog, 0, "p");
   glLinkProgram(prog);
   glUseProgram(prog);
   u_which = glGetUniformLocation(prog, "which");
   u_scale = glGetUniformLocation(prog, "scale");
   u_shift = glGetUniformLocation(prog, "shift");
   glUniform1i(glGetUniformLocation(prog, "t"), 0);

   uint32_t h = 0x9e3779b9u;
   for (unsigned b = 0; b < TEXELS * CARRIER; b++) {
      h = (h ^ h >> 15) * 0x85ebca6bu + b;
      mem[0][b] = (uint8_t)(h >> 11);
   }
   for (unsigned k = 0; k < TEXELS * CARRIER / 2; k++) {
      h = (h ^ h >> 15) * 0x85ebca6bu + k;
      const uint16_t v = half_of(((int)(h >> 9 & 2047) - 1024) / 256.0f);
      memcpy(mem[1] + 2 * k, &v, 2);
   }
   for (unsigned k = 0; k < TEXELS * CARRIER / 4; k++) {
      h = (h ^ h >> 15) * 0x85ebca6bu + k;
      const float v = ((int)(h >> 9 & 65535) - 32768) / 8192.0f;
      memcpy(mem[2] + 4 * k, &v, 4);
   }
   glGenTextures(CONTENTS, tex);
   for (unsigned c = 0; c < CONTENTS; c++) {
      uint8_t up[TEXELS * CARRIER];

      for (unsigned i = 0; i < TEXELS; i++)
         memcpy(up + i * CARRIER, mem[c] + twiddle(i % SIDE, i / SIDE) * CARRIER, CARRIER);
      glBindTexture(GL_TEXTURE_2D, tex[c]);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, SIDE, SIDE, 0, GL_RGBA, GL_HALF_FLOAT_OES, up);
   }
   glViewport(0, 0, TEXELS, 1);
   glClearColor(0, 0, 0, 0);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
   glEnableVertexAttribArray(0);
   if (glGetError())
      return fprintf(stderr, "sgx_fmt544: the half-float texture was refused\n"), 1;

   for (int a = 1; a < argc; a++) {
      char env[32];

      if (sscanf(argv[a], "select=%u", &select) == 1)
         continue;
      if (!strcmp(argv[a], "raw")) {
         raw = true;
         continue;
      }
      const unsigned code = (unsigned)strtoul(argv[a], NULL, 16);

      if (code >= CODE_MAX)
         continue;
      snprintf(env, sizeof(env), "%x,%x,0", code, select);
      setenv("SGX_TEX_PROBE", env, 1);
      for (unsigned c = 0; c < CONTENTS; c++) {
         glBindTexture(GL_TEXTURE_2D, tex[c]);
         for (unsigned ch = 0; ch < CHANNELS; ch++)
            read_channel(ch, 0.0f, got[c][ch], step[c][ch]);
      }
      /* LINEAR, on the halves: small steps of every field */
      snprintf(env, sizeof(env), "%x,%x,1", code, select);
      setenv("SGX_TEX_PROBE", env, 1);
      glBindTexture(GL_TEXTURE_2D, tex[1]);
      for (unsigned ch = 0; ch < CHANNELS; ch++)
         read_channel(ch, 0.5f, lin[ch], lstep[ch]);

      for (unsigned ch = 0; ch < CHANNELS; ch++) {
         unsigned shown = 0, means = 0, nears = 0, pairs = 0, holes = 0;
         bool same = true;

         printf("code %02x select %u channel %u:", code, select, ch);
         for (unsigned c = 0; c < CONTENTS; c++)
            for (unsigned i = 0; i < TEXELS; i++) {
               holes += isnan(got[c][ch][i]);
               same &= got[c][ch][i] == got[0][ch][0];
            }
         if (same) {
            printf(" always %g\n", got[0][ch][0]);
            continue;
         }
         for (unsigned sz = 0; sz < SIZES; sz++)
            for (unsigned k = 0; k < KINDS; k++)
               for (unsigned width = 1; width <= 32; width++)
                  for (unsigned off = 0; off + width <= (BITS_A_BYTE << sz); off++) {
                     bool ok = kind_has((enum kind)k, width, 1u << sz);
                     unsigned all = 0;

                     for (unsigned c = 0; ok && c < CONTENTS; c++)
                        for (unsigned i = 0; ok && i < TEXELS; i++) {
                           double v = field(mem[c], 1u << sz, twiddle(i % SIDE, i / SIDE), off, width,
                                            (enum kind)k);

                           if (isnan(v) || isnan(got[c][ch][i]))
                              continue;
                           all++;
                           ok = fabs(v - got[c][ch][i]) <= step[c][ch][i] + fabs(v) * 1e-6;
                        }
                     if (ok && all >= 2 * TEXELS + MIN_SEEN && shown++ < 4)
                        printf(" %s%u at bit %u of %u bytes;", kind_name[k], width, off, 1u << sz);
                  }
         if (!shown)
            printf(" none;");
         for (unsigned i = 0; i < TEXELS; i++) {
            if (i % SIDE == SIDE - 1)
               continue;
            const double p = got[1][ch][i], q = got[1][ch][i + 1], l = lin[ch][i], d = fabs(p - q);

            if (isnan(p) || isnan(q) || isnan(l) || d < 64.0 * lstep[ch][i])
               continue;
            pairs++;
            means += fabs(l - (p + q) / 2) <= d * MEAN_TOL;
            nears += fabs(l - p) <= d * MEAN_TOL || fabs(l - q) <= d * MEAN_TOL;
         }
         printf(" linear: %u means and %u nearest of %u; %u values out of range\n", means, nears, pairs, holes);
         for (unsigned c = 0; raw && c < CONTENTS; c++) {
            printf("  raw %u:", c);
            for (unsigned i = 0; i < TEXELS; i++)
               printf(" %.9g", got[c][ch][i]);
            printf("\n");
         }
      }
      fflush(stdout);
   }
   printf("glGetError 0x%x\n", glGetError());
   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglDestroyContext(dpy, ctx);
   eglTerminate(dpy);
   return 0;
}
