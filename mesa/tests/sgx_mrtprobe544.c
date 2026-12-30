/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_mrtprobe544: renders for the winsys's SGX544_PROBE_* tools (sgx_frame544_rec.c), the
 * several-color-target probes of sgx544-a31.md "Several color targets". It makes
 * 1 + extra W x H RGBA textures, each an FBO, and clears them in turn, the extra ones first
 * (latest last: RT5 .. RT2 to the probed render) and target A last, then reads every one back
 * and prints each one's most common 32-bit words (0xAARRGGBB, the BGRA8888 word the
 * programs write) with their counts. The probed render is A's clear: run with
 * SGX544_PROBE_FROM set to the render number this program prints for A (every render's
 * number is in the winsys's log when SGX544_PROBE_FROM is set at all).
 *
 *   sgx_mrtprobe544 [extra=N (1-4, default 1)] [size=WxH (default 64x64)]
 *   sgx_mrtprobe544 depth [z2=<f> (default DEPTH_TRI2)] [split]
 *
 * "depth" is the depth-output probe (D1): into a W x H RGBA target with a 16-bit depth buffer
 * cleared to blue and 1.0, under GL_LESS with depth writes, a red triangle (0,0) (W,0) (0,H) at
 * window depth DEPTH_TRI1 whose program discards on a uniform named fsw_0 (1.0: never), so
 * SGX_FS_WORDS can put hand-written words in its place, then a green triangle (0,0) (W,0) (W,H)
 * at DEPTH_TRI2 over it, in the same render. Prints the red, green and blue pixels: where both
 * cover, green unless the first wrote a depth below DEPTH_TRI2 (or z2=). "split" draws the
 * second triangle in a render of its own, so the first's depth goes through the depth buffer.
 *
 * The extra targets start as GREY_N (0x80808000 | N), A as the clear color CLEAR_A_ARGB,
 * so a target no emit reached keeps its clear's word.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>

#define EXTRA_DEFAULT  1u
#define EXTRA_MAX      4u
#define SIZE_DEFAULT   64u
#define SIZE_MAX_PX    256u
#define TOP_WORDS      4u
#define GREY_ARGB      0x80808000u /* | the extra target's number */
#define CLEAR_A_ARGB   0xff00ff00u /* green: A's clear when no probe replaced it */
#define CHAN_MAX       255.0f
#define DEPTH_TRI1     0.5f /* window depth: ndc 2z - 1 under the default range */
#define DEPTH_TRI2     0.3f
#define DEPTH_CLEAR    1.0f
#define RGBA_RED       0xffff0000u
#define RGBA_GREEN     0xff00ff00u
#define RGBA_BLUE      0xff0000ffu
#define FSW_KEEP       1.0f /* fsw_0 at or above 0: the discard never fires */

static const char vs_src[] = "attribute vec4 a_pos;\nvoid main() { gl_Position = a_pos; }\n";
static const char fs1_src[] =
   "precision mediump float;\nuniform float fsw_0;\n"
   "void main() { if (fsw_0 < 0.0) discard; gl_FragColor = vec4(1.0, 0.0, 0.0, 1.0); }\n";
static const char fs2_src[] =
   "precision mediump float;\nvoid main() { gl_FragColor = vec4(0.0, 1.0, 0.0, 1.0); }\n";

static GLuint
program(const char *fs)
{
   const char *src[2] = {vs_src, fs};
   GLuint p = glCreateProgram();

   for (unsigned k = 0; k < 2; k++) {
      GLuint sh = glCreateShader(k ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
      GLint ok = 0;

      glShaderSource(sh, 1, &src[k], NULL);
      glCompileShader(sh);
      glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
      if (!ok)
         fprintf(stderr, "sgx_mrtprobe544: a shader did not compile\n");
      glAttachShader(p, sh);
   }
   glBindAttribLocation(p, 0, "a_pos");
   glLinkProgram(p);
   return p;
}

/* D1: the two triangles, and the colors they leave */
static float depth_tri2 = DEPTH_TRI2;
static bool depth_split;

static int
depth_probe(unsigned w, unsigned h)
{
   static uint8_t px[SIZE_MAX_PX * SIZE_MAX_PX * 4];
   const float z1 = 2 * DEPTH_TRI1 - 1, z2 = 2 * depth_tri2 - 1;
   const GLfloat tri1[3][4] = {{-1, -1, z1, 1}, {1, -1, z1, 1}, {-1, 1, z1, 1}};
   const GLfloat tri2[3][4] = {{-1, -1, z2, 1}, {1, -1, z2, 1}, {1, 1, z2, 1}};
   GLuint tex, rb, fbo, p1 = program(fs1_src), p2 = program(fs2_src);
   unsigned red = 0, green = 0, blue = 0, other = 0;

   glGenTextures(1, &tex);
   glBindTexture(GL_TEXTURE_2D, tex);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)w, (GLsizei)h, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                NULL);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glGenRenderbuffers(1, &rb);
   glBindRenderbuffer(GL_RENDERBUFFER, rb);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, (GLsizei)w, (GLsizei)h);
   glGenFramebuffers(1, &fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, rb);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      fprintf(stderr, "sgx_mrtprobe544: the depth target is not complete\n");
      return 2;
   }
   glViewport(0, 0, (GLsizei)w, (GLsizei)h);
   glClearColor(0, 0, 1, 1);
   glClearDepthf(DEPTH_CLEAR);
   glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
   glEnable(GL_DEPTH_TEST);
   glDepthFunc(GL_LESS);
   glDepthMask(GL_TRUE);
   glEnableVertexAttribArray(0);
   glUseProgram(p1);
   glUniform1f(glGetUniformLocation(p1, "fsw_0"), FSW_KEEP);
   glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, tri1);
   glDrawArrays(GL_TRIANGLES, 0, 3);
   /* split: the second triangle in a render of its own, the first's depth stored and loaded */
   if (depth_split)
      glFinish();
   glUseProgram(p2);
   glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, tri2);
   glDrawArrays(GL_TRIANGLES, 0, 3);
   glFinish();
   glReadPixels(0, 0, (GLsizei)w, (GLsizei)h, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (unsigned i = 0; i < w * h; i++) {
      const uint8_t *q = px + 4 * i;
      const uint32_t c = (uint32_t)q[3] << 24 | (uint32_t)q[0] << 16 | (uint32_t)q[1] << 8 | q[2];

      red += c == RGBA_RED;
      green += c == RGBA_GREEN;
      blue += c == RGBA_BLUE;
      other += c != RGBA_RED && c != RGBA_GREEN && c != RGBA_BLUE;
   }
   printf("depth: red %u green %u blue %u other %u (both cover about %u: green there unless the "
          "first triangle wrote a depth below %.2f)\n", red, green, blue, other, w * h / 4,
          depth_tri2);
   return glGetError() == GL_NO_ERROR ? 0 : 1;
}

struct count {
   uint32_t word;
   unsigned n;
};

static void
clear_argb(uint32_t argb)
{
   glClearColor((float)(argb >> 16 & 0xff) / CHAN_MAX, (float)(argb >> 8 & 0xff) / CHAN_MAX,
                (float)(argb & 0xff) / CHAN_MAX, (float)(argb >> 24) / CHAN_MAX);
   glClear(GL_COLOR_BUFFER_BIT);
}

static int
by_count(const void *a, const void *b)
{
   const struct count *x = a, *y = b;

   return x->n < y->n ? 1 : x->n > y->n ? -1 : 0;
}

/* the bound framebuffer's words as 0xAARRGGBB, and the commonest */
static void
report(const char *name, unsigned w, unsigned h)
{
   static uint8_t px[SIZE_MAX_PX * SIZE_MAX_PX * 4];
   static struct count c[SIZE_MAX_PX * SIZE_MAX_PX];
   unsigned nc = 0;

   glReadPixels(0, 0, (GLsizei)w, (GLsizei)h, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (unsigned i = 0; i < w * h; i++) {
      const uint8_t *p = px + 4 * i;
      const uint32_t word = (uint32_t)p[3] << 24 | (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
      unsigned k;

      for (k = 0; k < nc && c[k].word != word; k++)
         ;
      if (k == nc)
         c[nc++] = (struct count){word, 0};
      c[k].n++;
   }
   qsort(c, nc, sizeof(c[0]), by_count);
   printf("%s: %u words:", name, nc);
   for (unsigned k = 0; k < nc && k < TOP_WORDS; k++)
      printf(" %08x x%u", c[k].word, c[k].n);
   /* the first row's first two words and the middle pixel's */
   const uint8_t *m = px + 4 * (h / 2 * w + w / 2);
   printf(" | mid %02x%02x%02x%02x\n", m[3], m[0], m[1], m[2]);
}

int
main(int argc, char **argv)
{
   static const EGLint cattr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                                  EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                                  EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
   static const EGLint xattr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   unsigned extra = EXTRA_DEFAULT, w = SIZE_DEFAULT, h = SIZE_DEFAULT;
   GLuint tex[EXTRA_MAX + 1], fbo[EXTRA_MAX + 1];
   EGLConfig cfg;
   EGLint nc = 0;

   bool depth = false;

   for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "depth"))
         depth = true;
      else if (!strncmp(argv[i], "z2=", 3))
         depth_tri2 = strtof(argv[i] + 3, NULL);
      else if (!strcmp(argv[i], "split"))
         depth_split = true;
      else if (!strncmp(argv[i], "extra=", 6))
         extra = (unsigned)atoi(argv[i] + 6);
      else if (!strncmp(argv[i], "size=", 5))
         sscanf(argv[i] + 5, "%ux%u", &w, &h);
   }
   if (!extra || extra > EXTRA_MAX || !w || !h || w > SIZE_MAX_PX || h > SIZE_MAX_PX) {
      fprintf(stderr, "usage: sgx_mrtprobe544 [extra=1-4] [size=WxH (to 256)]\n");
      return 2;
   }
   const EGLint sattr[] = {EGL_WIDTH, (EGLint)w, EGL_HEIGHT, (EGLint)h, EGL_NONE};
   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);

   if (!eglInitialize(dpy, NULL, NULL) || !eglChooseConfig(dpy, cattr, &cfg, 1, &nc) || !nc) {
      fprintf(stderr, "sgx_mrtprobe544: no EGL config\n");
      return 2;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   EGLSurface surf = eglCreatePbufferSurface(dpy, cfg, sattr);
   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xattr);

   if (!surf || !ctx || !eglMakeCurrent(dpy, surf, surf, ctx)) {
      fprintf(stderr, "sgx_mrtprobe544: no context\n");
      return 2;
   }
   if (depth)
      return depth_probe(w, h);
   glGenTextures((GLsizei)(extra + 1), tex);
   glGenFramebuffers((GLsizei)(extra + 1), fbo);
   for (unsigned t = 0; t <= extra; t++) {
      glBindTexture(GL_TEXTURE_2D, tex[t]);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)w, (GLsizei)h, 0, GL_RGBA,
                   GL_UNSIGNED_BYTE, NULL);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      glBindFramebuffer(GL_FRAMEBUFFER, fbo[t]);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex[t], 0);
      if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
         fprintf(stderr, "sgx_mrtprobe544: target %u is not complete\n", t);
         return 2;
      }
   }
   glViewport(0, 0, (GLsizei)w, (GLsizei)h);
   /* the extra targets, RT5 first (t = extra) .. RT2 last (t = 1), each its own render */
   for (unsigned t = extra; t >= 1; t--) {
      glBindFramebuffer(GL_FRAMEBUFFER, fbo[t]);
      clear_argb(GREY_ARGB | t);
      glFinish();
      printf("target RT%u cleared to %08x\n", t + 1, GREY_ARGB | t);
   }
   glBindFramebuffer(GL_FRAMEBUFFER, fbo[0]);
   clear_argb(CLEAR_A_ARGB);
   glFinish();
   printf("target A cleared (the probed render)\n");
   fflush(stdout);
   for (unsigned t = 0; t <= extra; t++) {
      char name[8];

      glBindFramebuffer(GL_FRAMEBUFFER, fbo[t]);
      snprintf(name, sizeof(name), t ? "RT%u" : "A", t + 1);
      report(name, w, h);
   }
   return glGetError() == GL_NO_ERROR ? 0 : 1;
}
