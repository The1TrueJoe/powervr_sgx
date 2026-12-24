/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * A shadow map rendered and sampled every frame, the way a game's shadow pass
 * uses a depth texture: the cost of a depth texture a render stores into and
 * the next render samples, and a check of what it samples.
 *
 * Each frame renders a tilted plane into an S x S depth texture (depth only,
 * cleared to 1 first), its depth 0.1 + f % 10 * 0.02 + 0.5 * (0.75 u +
 * 0.25 v) at texel (u, v), then a full-window quad into the 256 x 256 window
 * that samples it at the same (u, v): with shadow2D (LEQUAL against 0.5,
 * white where the plane is at 0.5 or beyond) or, with -p, the depth itself
 * as gray.  With -u the plane is uploaded into the texture with
 * glTexSubImage2D instead of rendered: the cost of a depth upload a draw
 * samples.
 *
 * With -a, no timing: a check of every texel through an upload, a render
 * into the texture and an upload again.  It uploads a pattern, reads it
 * back, draws a quad of depth 0.25 into the middle with no clear, reads it
 * back, uploads a second pattern into a box across the quad's edge, and
 * reads it back once more: the upload outside the quad, 0.25 inside, the
 * second upload in its box.  Each read is a texelFetch of every texel into
 * an RGBA8 target, 24 bits of depth a texel.
 *
 *   sgx_shadowbench [-s seconds] [-z size|WxH] [-f 16|24|24s8|32f] [-p] [-l]
 *                   [-u] [-a]
 *     -s  timed run length (default 3)
 *     -z  shadow map size (default 512), or width x height
 *     -f  depth format (default 16)
 *     -p  sample the depth (sampler2D), not the compare
 *     -l  LINEAR, not NEAREST
 *     -u  upload the depth, not render it
 *     -a  upload, render into and upload again, checking every texel
 *
 * Before and after the timed run, 20 frames are each read back at 16 x 16
 * points away from the compare's edge.  Prints the frame time and
 * "N of M probes wrong: PASS|FAIL", exit 0 on PASS.
 */
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define W 256

static GLuint caster, lit, u_base;
static GLuint fbo, tex;
static int probes, wrong, tw = 512, th = 512;
static bool plain, linear, upload, attach;
static const char *fmt_name;
static GLenum dfmt, dtype;
static void *img[10]; /* -u: the plane of each f % 10 */

static GLuint
mk_prog(const char *vs, const char *fs)
{
   GLuint p = glCreateProgram();

   for (int i = 0; i < 2; i++) {
      GLuint s = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
      GLint ok;

      glShaderSource(s, 1, i ? &fs : &vs, NULL);
      glCompileShader(s);
      glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
      if (!ok) {
         char log[512];

         glGetShaderInfoLog(s, sizeof(log), NULL, log);
         fprintf(stderr, "shader %d did not compile: %s\n", i, log);
         exit(2);
      }
      glAttachShader(p, s);
   }
   glBindAttribLocation(p, 0, "a_pos");
   glLinkProgram(p);
   return p;
}

static double
now(void)
{
   struct timespec t;

   clock_gettime(CLOCK_MONOTONIC, &t);
   return t.tv_sec + t.tv_nsec * 1e-9;
}

/* the plane's depth at (u, v) in frame f */
static float
depth_at(int f, float u, float v)
{
   return 0.1f + (f % 10) * 0.02f + 0.5f * (0.75f * u + 0.25f * v);
}

/* the plane of frame f at texel centers, in the upload's format */
static void *
plane_image(int f)
{
   size_t n = (size_t)tw * th;
   uint32_t *w = malloc(n * 4);
   uint16_t *h = (uint16_t *)w;

   for (int y = 0; y < th; y++)
      for (int x = 0; x < tw; x++) {
         double d = depth_at(f, (x + 0.5f) / tw, (y + 0.5f) / th);
         size_t i = (size_t)y * tw + x;

         if (dtype == GL_UNSIGNED_SHORT)
            h[i] = (uint16_t)lround(d * 65535.0);
         else if (dtype == GL_UNSIGNED_INT)
            w[i] = (uint32_t)llround(d * 4294967295.0);
         else if (dtype == GL_UNSIGNED_INT_24_8)
            w[i] = (uint32_t)lround(d * 16777215.0) << 8;
         else
            ((float *)w)[i] = (float)d;
      }
   return w;
}

static void
frame(int f)
{
   static const float quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};

   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
   if (upload) {
      glBindTexture(GL_TEXTURE_2D, tex);
      glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, tw, th, dfmt, dtype,
                      img[f % 10]);
   } else {
      glBindFramebuffer(GL_FRAMEBUFFER, fbo);
      glViewport(0, 0, tw, th);
      glEnable(GL_DEPTH_TEST);
      glDepthFunc(GL_LESS);
      glClear(GL_DEPTH_BUFFER_BIT);
      glUseProgram(caster);
      glUniform1f(u_base, 0.1f + (f % 10) * 0.02f);
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   }

   glBindFramebuffer(GL_FRAMEBUFFER, 0);
   glViewport(0, 0, W, W);
   glDisable(GL_DEPTH_TEST);
   glUseProgram(lit);
   glBindTexture(GL_TEXTURE_2D, tex);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

/* 16 x 16 points of the window, each against the plane under it */
static void
check(int f)
{
   static unsigned char px[W * W * 4];

   glReadPixels(0, 0, W, W, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (int j = 0; j < 16; j++)
      for (int i = 0; i < 16; i++) {
         int x = i * 16 + 7, y = j * 16 + 7;
         float u = (x + 0.5f) / W, v = (y + 0.5f) / W;
         /* NEAREST reads the texel under (u, v), whose center the plane
          * was rendered (or uploaded) at; LINEAR the plane itself, but at
          * the edge texels, where it clamps */
         if (!linear) {
            u = (floorf(u * tw) + 0.5f) / tw;
            v = (floorf(v * th) + 0.5f) / th;
         } else {
            u = fminf(fmaxf(u, 0.5f / tw), 1.0f - 0.5f / tw);
            v = fminf(fmaxf(v, 0.5f / th), 1.0f - 0.5f / th);
         }
         float d = depth_at(f, u, v);
         int got = px[(y * W + x) * 4];
         int want;

         if (plain) {
            want = (int)lroundf(d * 255.0f);
         } else {
            /* (not near the edge, where a texel either side may win) */
            if (fabsf(d - 0.5f) < 0.02f)
               continue;
            want = d >= 0.5f ? 255 : 0;
         }
         probes++;
         if (abs(got - want) > 2) {
            if (wrong < 8)
               fprintf(stderr, "frame %d (%d, %d): got %d, want %d\n", f, x,
                       y, got, want);
            wrong++;
         }
      }
}

/* -a: texel (x, y) of pattern k, a value the format holds exactly */
static double
pattern(int k, int x, int y)
{
   unsigned h = ((unsigned)x * 7919u + (unsigned)y * 104729u + k * 31u) % 65521u;
   double d = 0.1 + 0.8 * h / 65521.0;

   if (dtype == GL_UNSIGNED_SHORT)
      return lround(d * 65535.0) / 65535.0;
   if (dtype == GL_FLOAT)
      return (float)d;
   return lround(d * 16777215.0) / 16777215.0;
}

static void *
pattern_image(int k, int x0, int y0, int w, int h)
{
   uint32_t *o = malloc((size_t)w * h * 4);

   for (int y = 0; y < h; y++)
      for (int x = 0; x < w; x++) {
         double d = pattern(k, x0 + x, y0 + y);
         size_t i = (size_t)y * w + x;

         if (dtype == GL_UNSIGNED_SHORT)
            ((uint16_t *)o)[i] = (uint16_t)lround(d * 65535.0);
         else if (dtype == GL_UNSIGNED_INT)
            o[i] = (uint32_t)llround(d * 4294967295.0);
         else if (dtype == GL_UNSIGNED_INT_24_8)
            o[i] = (uint32_t)lround(d * 16777215.0) << 8;
         else
            ((float *)o)[i] = (float)d;
      }
   return o;
}

/* every texel against want(x, y); returns the number wrong */
static int
read_all(GLuint fetch, GLuint cfbo, unsigned char *px, const char *what,
         double (*want)(int, int))
{
   /* one unit of the format, and the 24-bit read's rounding */
   double tol = (dtype == GL_UNSIGNED_SHORT ? 1.0 / 65535.0 : 1.0 / 16777215.0) +
                1.0 / 16777215.0;
   int bad = 0;

   glBindFramebuffer(GL_FRAMEBUFFER, cfbo);
   glViewport(0, 0, tw, th);
   glDisable(GL_DEPTH_TEST);
   glUseProgram(fetch);
   glBindTexture(GL_TEXTURE_2D, tex);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   glReadPixels(0, 0, tw, th, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (int y = 0; y < th; y++)
      for (int x = 0; x < tw; x++) {
         const unsigned char *p = px + ((size_t)y * tw + x) * 4;
         double got = (p[0] << 16 | p[1] << 8 | p[2]) / 16777215.0;
         double d = want(x, y);

         probes++;
         if (fabs(got - d) > tol) {
            if (bad < 8)
               fprintf(stderr, "%s (%d, %d): got %.7f, want %.7f\n", what, x,
                       y, got, d);
            bad++;
         }
      }
   return bad;
}

/* the quad drawn into the middle half, and the second upload's box */
static int qx0, qy0, qx1, qy1, bx0, by0, bw, bh;

static bool
in_quad(int x, int y)
{
   return x >= qx0 && x < qx1 && y >= qy0 && y < qy1;
}

static double
want_up(int x, int y)
{
   return pattern(0, x, y);
}

static double
want_drawn(int x, int y)
{
   return in_quad(x, y) ? 0.25 : pattern(0, x, y);
}

static double
want_again(int x, int y)
{
   if (x >= bx0 && x < bx0 + bw && y >= by0 && y < by0 + bh)
      return pattern(1, x, y);
   return want_drawn(x, y);
}

static int
attach_test(void)
{
   static const float quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
   float mid[8];
   GLuint fetch = mk_prog(
      "#version 300 es\nin vec2 a_pos;\n"
      "void main(){ gl_Position = vec4(a_pos, 0.0, 1.0); }\n",
      "#version 300 es\nprecision highp float; precision highp int;\n"
      "uniform highp sampler2D s; out vec4 o;\n"
      "void main(){ float d = texelFetch(s, ivec2(gl_FragCoord.xy), 0).r;\n"
      "  uint u = uint(clamp(d, 0.0, 1.0) * 16777215.0 + 0.5);\n"
      "  o = vec4(float(u >> 16u), float((u >> 8u) & 255u), float(u & 255u),\n"
      "           255.0) / 255.0; }\n");
   GLuint flat = mk_prog(
      "#version 300 es\nin vec2 a_pos;\n"
      "void main(){ gl_Position = vec4(a_pos, -0.5, 1.0); }\n",
      "#version 300 es\nvoid main(){}\n");
   GLuint ctex, cfbo;
   unsigned char *px = malloc((size_t)tw * th * 4);
   int b0, b1, b2;
   void *im;

   glGenTextures(1, &ctex);
   glBindTexture(GL_TEXTURE_2D, ctex);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, tw, th, 0, GL_RGBA,
                GL_UNSIGNED_BYTE, NULL);
   glGenFramebuffers(1, &cfbo);
   glBindFramebuffer(GL_FRAMEBUFFER, cfbo);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                          ctex, 0);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
   qx0 = tw / 4;
   qx1 = tw - tw / 4;
   qy0 = th / 4;
   qy1 = th - th / 4;
   /* the quad's edges on texel edges */
   for (int i = 0; i < 4; i++) {
      mid[2 * i] = 2.0f * (i & 1 ? qx1 : qx0) / tw - 1.0f;
      mid[2 * i + 1] = 2.0f * (i & 2 ? qy1 : qy0) / th - 1.0f;
   }
   bx0 = tw / 8;
   by0 = th / 8;
   bw = tw / 2;
   bh = th / 4;
   if (bw < 1 || bh < 1)
      bw = bh = 1;

   glBindTexture(GL_TEXTURE_2D, tex);
   im = pattern_image(0, 0, 0, tw, th);
   glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, tw, th, dfmt, dtype, im);
   free(im);
   b0 = read_all(fetch, cfbo, px, "uploaded", want_up);

   /* the middle half, depth 0.25, drawn over the upload with no clear */
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glViewport(0, 0, tw, th);
   glEnable(GL_DEPTH_TEST);
   glDepthFunc(GL_ALWAYS);
   glDepthMask(GL_TRUE);
   glUseProgram(flat);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, mid);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
   b1 = read_all(fetch, cfbo, px, "drawn", want_drawn);

   glBindTexture(GL_TEXTURE_2D, tex);
   im = pattern_image(1, bx0, by0, bw, bh);
   glTexSubImage2D(GL_TEXTURE_2D, 0, bx0, by0, bw, bh, dfmt, dtype, im);
   free(im);
   b2 = read_all(fetch, cfbo, px, "uploaded again", want_again);

   wrong = b0 + b1 + b2;
   GLenum e = glGetError();

   printf("sgx_shadowbench: %dx%d depth%s upload, draw, upload: %d, %d, %d "
          "of %d texels wrong, GL error %#x: %s\n",
          tw, th, fmt_name, b0, b1, b2, tw * th, e, wrong || e ? "FAIL" : "PASS");
   free(px);
   return wrong || e ? 1 : 0;
}

int
main(int argc, char **argv)
{
   double secs = 3.0;
   const char *fmt = fmt_name = "16";
   int o;

   while ((o = getopt(argc, argv, "s:z:f:plua")) != -1) {
      switch (o) {
      case 's': secs = atof(optarg); break;
      case 'z':
         if (sscanf(optarg, "%dx%d", &tw, &th) != 2)
            th = tw = atoi(optarg);
         break;
      case 'f': fmt_name = fmt = optarg; break;
      case 'p': plain = true; break;
      case 'l': linear = true; break;
      case 'u': upload = true; break;
      case 'a': attach = plain = true; break;
      default:
         fprintf(stderr, "usage: %s [-s secs] [-z size|WxH] [-f 16|24|24s8|32f] [-p] [-l] [-u] [-a]\n",
                 argv[0]);
         return 2;
      }
   }

   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLConfig c;
   EGLint n;

   if (!eglInitialize(d, NULL, NULL)) {
      fprintf(stderr, "no EGL\n");
      return 2;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   static const EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                               EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                               EGL_RED_SIZE, 8, EGL_NONE};
   static const EGLint pa[] = {EGL_WIDTH, W, EGL_HEIGHT, W, EGL_NONE};
   static const EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
   if (!eglChooseConfig(d, ca, &c, 1, &n) || n < 1) {
      fprintf(stderr, "no ES3 pbuffer config\n");
      return 2;
   }
   EGLSurface sf = eglCreatePbufferSurface(d, c, pa);
   EGLContext x = eglCreateContext(d, c, EGL_NO_CONTEXT, xa);
   if (!eglMakeCurrent(d, sf, sf, x)) {
      fprintf(stderr, "no ES3 context (%#x)\n", eglGetError());
      return 2;
   }

   caster = mk_prog("#version 300 es\n"
                    "in vec2 a_pos; uniform float u_base;\n"
                    "void main(){ vec2 uv = a_pos * 0.5 + 0.5;\n"
                    "  float d = u_base + 0.5 * (0.75 * uv.x + 0.25 * uv.y);\n"
                    "  gl_Position = vec4(a_pos, 2.0 * d - 1.0, 1.0); }\n",
                    "#version 300 es\nvoid main(){}\n");
   u_base = glGetUniformLocation(caster, "u_base");
   lit = mk_prog("#version 300 es\n"
                 "in vec2 a_pos; out vec2 v_uv;\n"
                 "void main(){ v_uv = a_pos * 0.5 + 0.5;\n"
                 "  gl_Position = vec4(a_pos, 0.0, 1.0); }\n",
                 plain ? "#version 300 es\nprecision highp float;\n"
                         "uniform highp sampler2D s; in vec2 v_uv; out vec4 o;\n"
                         "void main(){ o = vec4(vec3(texture(s, v_uv).r), 1.0); }\n"
                       : "#version 300 es\nprecision highp float;\n"
                         "uniform highp sampler2DShadow s; in vec2 v_uv; out vec4 o;\n"
                         "void main(){ o = vec4(vec3(texture(s, vec3(v_uv, 0.5))), 1.0); }\n");

   GLenum ifmt = GL_DEPTH_COMPONENT16, f = GL_DEPTH_COMPONENT,
          ty = GL_UNSIGNED_SHORT;
   GLenum att = GL_DEPTH_ATTACHMENT;

   if (!strcmp(fmt, "24")) {
      ifmt = GL_DEPTH_COMPONENT24;
      ty = GL_UNSIGNED_INT;
   } else if (!strcmp(fmt, "24s8")) {
      ifmt = GL_DEPTH24_STENCIL8;
      f = GL_DEPTH_STENCIL;
      ty = GL_UNSIGNED_INT_24_8;
      att = GL_DEPTH_STENCIL_ATTACHMENT;
   } else if (!strcmp(fmt, "32f")) {
      ifmt = GL_DEPTH_COMPONENT32F;
      ty = GL_FLOAT;
   }
   glGenTextures(1, &tex);
   glBindTexture(GL_TEXTURE_2D, tex);
   dfmt = f;
   dtype = ty;
   if (tw < 1 || th < 1 || tw > 2048 || th > 2048) {
      fprintf(stderr, "bad size %dx%d\n", tw, th);
      return 2;
   }
   glTexImage2D(GL_TEXTURE_2D, 0, ifmt, tw, th, 0, f, ty, NULL);
   GLint filt = linear ? GL_LINEAR : GL_NEAREST;
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filt);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filt);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   if (!plain) {
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE,
                      GL_COMPARE_REF_TO_TEXTURE);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
   }
   glGenFramebuffers(1, &fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glFramebufferTexture2D(GL_FRAMEBUFFER, att, GL_TEXTURE_2D, tex, 0);
   GLenum none = GL_NONE;
   glDrawBuffers(1, &none);
   glReadBuffer(GL_NONE);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      fprintf(stderr, "shadow framebuffer incomplete\n");
      return 2;
   }
   glEnableVertexAttribArray(0);
   if (attach) {
      int r = attach_test();

      eglTerminate(d);
      return r;
   }
   if (upload)
      for (int i = 0; i < 10; i++)
         img[i] = plane_image(i);

   for (int i = 0; i < 20; i++) {
      frame(i);
      check(i);
   }
   glFinish();
   int frames = 0;
   double t0 = now(), t;

   do {
      frame(frames++);
      if (!(frames & 15))
         glFlush();
   } while ((t = now() - t0) < secs || frames < 20);
   glFinish();
   t = now() - t0;
   for (int i = 0; i < 20; i++) {
      frame(frames + i);
      check(frames + i);
   }

   GLenum e = glGetError();

   printf("sgx_shadowbench: %dx%d depth%s %s %s %s, %d frames in %.2f s: %.3f "
          "ms a frame; %d of %d probes wrong, GL error %#x: %s\n",
          tw, th, fmt, upload ? "uploaded" : "rendered",
          plain ? "sampled" : "compared", linear ? "linear" : "nearest", frames,
          t, 1e3 * t / frames, wrong,
          probes, e, wrong || e ? "FAIL" : "PASS");
   eglTerminate(d);
   return wrong || e ? 1 : 0;
}
