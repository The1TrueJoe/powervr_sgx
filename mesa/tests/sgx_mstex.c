/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 *
 * Multisample textures (ARB_texture_multisample, docs/GL3.md): a 4-sample
 * RGBA8 texture rendered into and read back a sample at a time with
 * texelFetch.  The driver renders one supersampled, sample s of pixel (x, y)
 * at (x + 0.25 + 0.5 (s & 1), y + 0.25 + 0.5 (s >> 1)).  Cases:
 *
 *   positions        GL_SAMPLE_POSITION: that ordered grid for the texture,
 *                    the hardware's rotated grid for a 4x renderbuffer
 *   size             textureSize of the sampler2DMS is the texture's
 *   coverage         a slanted triangle: each sample is green exactly when
 *                    its position is inside (samples within 0.02 px of an
 *                    edge skipped), and some pixels are partly covered
 *   resolve          that texture blitted into a 1-sample buffer: each
 *                    pixel's green is its covered samples / 4
 *   fragcoord        fract(gl_FragCoord.xy) is the sample's offset
 *   derivatives      dFdx(gl_FragCoord.x) and dFdy(gl_FragCoord.y) are 1
 *   sample mask      glSampleMaski(0, 9): samples 0 and 3 drawn, 1 and 2 not
 *
 *   sgx_mstex        prints PASS/FAIL per case, exit 0 when all pass
 *   sgx_mstex bench [frames]
 *                    the triangle drawn into a 1024x600 multisample texture
 *                    and resolved, repeated: prints frames per second
 *
 * GL and EGL through libEGL.so.1 (glvnd) and eglGetProcAddress:
 * zig cc -target x86_64-linux-gnu.2.36 -I<mesa include> -o sgx_mstex
 * sgx_mstex.c -ldl
 */
#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#define EGL_EGL_PROTOTYPES 0
#define GL_GLEXT_PROTOTYPES 1
#include <EGL/egl.h>
#include <GL/gl.h>
#include <GL/glext.h>

static PFNEGLGETPROCADDRESSPROC gpa;

static void *
L(const char *n)
{
   void *p = (void *)gpa(n);
   if (!p) {
      fprintf(stderr, "no %s\n", n);
      exit(2);
   }
   return p;
}
#define G(n) static __typeof__(&n) n##_
#define GET(n) n##_ = L(#n)

G(glClearColor);
G(glClear);
G(glViewport);
G(glEnable);
G(glDisable);
G(glDrawArrays);
G(glReadPixels);
G(glGetIntegerv);
G(glGetString);
G(glGetStringi);
G(glGetError);
G(glGenFramebuffers);
G(glBindFramebuffer);
G(glGenRenderbuffers);
G(glBindRenderbuffer);
G(glRenderbufferStorage);
G(glRenderbufferStorageMultisample);
G(glFramebufferRenderbuffer);
G(glFramebufferTexture2D);
G(glCheckFramebufferStatus);
G(glBlitFramebuffer);
G(glGenTextures);
G(glBindTexture);
G(glTexImage2DMultisample);
G(glGetMultisamplefv);
G(glSampleMaski);
G(glCreateShader);
G(glShaderSource);
G(glCompileShader);
G(glGetShaderiv);
G(glGetShaderInfoLog);
G(glCreateProgram);
G(glAttachShader);
G(glBindAttribLocation);
G(glBindFragDataLocation);
G(glLinkProgram);
G(glGetProgramiv);
G(glGetProgramInfoLog);
G(glUseProgram);
G(glGetUniformLocation);
G(glUniform1i);
G(glUniform4f);
G(glVertexAttribPointer);
G(glEnableVertexAttribArray);
G(glFinish);

#define W 64
#define H 64

static int failures;

static void
check(const char *name, int ok, const char *detail)
{
   printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", name, detail ? ": " : "",
          detail ? detail : "");
   failures += !ok;
}

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = glCreateShader_(type);
   GLint ok = 0;
   char log[1024];

   glShaderSource_(s, 1, &src, NULL);
   glCompileShader_(s);
   glGetShaderiv_(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      glGetShaderInfoLog_(s, sizeof(log), NULL, log);
      fprintf(stderr, "shader: %s\n", log);
      exit(2);
   }
   return s;
}

static GLuint
program(const char *fs)
{
   static const char *vs = "#version 130\n"
                           "in vec2 p;\n"
                           "void main() { gl_Position = vec4(p, 0.0, 1.0); }\n";
   GLuint p = glCreateProgram_();
   GLint ok = 0;
   char log[1024];

   glAttachShader_(p, shader(GL_VERTEX_SHADER, vs));
   glAttachShader_(p, shader(GL_FRAGMENT_SHADER, fs));
   glBindAttribLocation_(p, 0, "p");
   glBindFragDataLocation_(p, 0, "o");
   glLinkProgram_(p);
   glGetProgramiv_(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      glGetProgramInfoLog_(p, sizeof(log), NULL, log);
      fprintf(stderr, "link: %s\n", log);
      exit(2);
   }
   return p;
}

/* the triangle, NDC, and the full quad */
static const GLfloat tri[] = {-0.8f, -0.8f, 0.8f, -0.55f, -0.06f, 0.8f};
static const GLfloat quad[] = {-1, -1, 1, -1, -1, 1, -1, 1, 1, -1, 1, 1};

static void
draw(const GLfloat *v, int n)
{
   glVertexAttribPointer_(0, 2, GL_FLOAT, GL_FALSE, 0, v);
   glEnableVertexAttribArray_(0);
   glDrawArrays_(GL_TRIANGLES, 0, n);
}

/* the window position's side of each triangle edge: 1 inside, 0 outside,
 * -1 within 0.02 px of an edge */
static int
inside(float x, float y, int w, int h)
{
   float vx[3], vy[3];
   int in = 1;

   for (int i = 0; i < 3; i++) {
      vx[i] = (tri[2 * i] + 1) * 0.5f * w;
      vy[i] = (tri[2 * i + 1] + 1) * 0.5f * h;
   }
   for (int i = 0; i < 3; i++) {
      int j = (i + 1) % 3;
      float ex = vx[j] - vx[i], ey = vy[j] - vy[i];
      float e = ex * (y - vy[i]) - ey * (x - vx[i]);
      float d = e / sqrtf(ex * ex + ey * ey);

      if (fabsf(d) < 0.02f)
         return -1;
      if (d < 0) /* counter-clockwise: inside is left of every edge */
         in = 0;
   }
   return in;
}

static GLuint ms_fbo, ms_tex, ss_fbo, read_prog, draw_prog;

/* sample s of every texel (mode 0) or textureSize (mode 1), RGBA8 */
static void
fetch(int s, int mode, unsigned char *px)
{
   glBindFramebuffer_(GL_FRAMEBUFFER, ss_fbo);
   glViewport_(0, 0, W, H);
   glUseProgram_(read_prog);
   glBindTexture_(GL_TEXTURE_2D_MULTISAMPLE, ms_tex);
   glUniform1i_(glGetUniformLocation_(read_prog, "t"), 0);
   glUniform1i_(glGetUniformLocation_(read_prog, "s"), s);
   glUniform1i_(glGetUniformLocation_(read_prog, "mode"), mode);
   draw(quad, 6);
   glReadPixels_(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
}

static void
ms_draw(int mode, const GLfloat *c, const GLfloat *v, int n)
{
   glBindFramebuffer_(GL_FRAMEBUFFER, ms_fbo);
   glViewport_(0, 0, W, H);
   glClearColor_(0, 0, 0, 1);
   glClear_(GL_COLOR_BUFFER_BIT);
   glUseProgram_(draw_prog);
   glUniform1i_(glGetUniformLocation_(draw_prog, "mode"), mode);
   glUniform4f_(glGetUniformLocation_(draw_prog, "c"), c[0], c[1], c[2], c[3]);
   draw(v, n);
}

static int
near(int v, int want, int tol)
{
   return v >= want - tol && v <= want + tol;
}

static const GLfloat green[4] = {0, 1, 0, 1}, red[4] = {1, 0, 0, 1};

static void
positions(void)
{
   char detail[160];
   GLfloat p[2];
   int bad = 0;

   glBindFramebuffer_(GL_FRAMEBUFFER, ms_fbo);
   for (int s = 0; s < 4; s++) {
      glGetMultisamplefv_(GL_SAMPLE_POSITION, s, p);
      bad += fabsf(p[0] - (0.25f + 0.5f * (s & 1))) > 0.01f ||
             fabsf(p[1] - (0.25f + 0.5f * (s >> 1))) > 0.01f;
   }
   snprintf(detail, sizeof(detail), "sample 3 at (%.3f, %.3f)", p[0], p[1]);
   check("positions texture", !bad, detail);

   /* a 4x renderbuffer's: the rotated grid, as before */
   static const float rot[4][2] = {{6, 2}, {14, 6}, {2, 10}, {10, 14}};
   GLuint f, rb;

   glGenFramebuffers_(1, &f);
   glBindFramebuffer_(GL_FRAMEBUFFER, f);
   glGenRenderbuffers_(1, &rb);
   glBindRenderbuffer_(GL_RENDERBUFFER, rb);
   glRenderbufferStorageMultisample_(GL_RENDERBUFFER, 4, GL_RGBA8, W, H);
   glFramebufferRenderbuffer_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                              GL_RENDERBUFFER, rb);
   bad = 0;
   for (int s = 0; s < 4; s++) {
      glGetMultisamplefv_(GL_SAMPLE_POSITION, s, p);
      bad += fabsf(p[0] - rot[s][0] / 16) > 0.01f ||
             fabsf(p[1] - rot[s][1] / 16) > 0.01f;
   }
   snprintf(detail, sizeof(detail), "sample 3 at (%.3f, %.3f)", p[0], p[1]);
   check("positions renderbuffer", !bad, detail);
}

static void
coverage(unsigned char *px)
{
   char detail[160];
   static unsigned char got[4][W * H];
   int bad = 0, partial = 0, skipped = 0, res_bad = 0, res_n = 0;

   ms_draw(0, green, tri, 3);
   for (int s = 0; s < 4; s++) {
      fetch(s, 0, px);
      for (int i = 0; i < W * H; i++) {
         int x = i % W, y = i / W;
         int in = inside(x + 0.25f + 0.5f * (s & 1), y + 0.25f + 0.5f * (s >> 1),
                         W, H);

         got[s][i] = px[4 * i + 1];
         if (in < 0) {
            skipped++;
            continue;
         }
         bad += !near(px[4 * i + 1], in ? 255 : 0, 1) || px[4 * i] > 1;
      }
   }
   for (int i = 0; i < W * H; i++) {
      int n = (got[0][i] > 127) + (got[1][i] > 127) + (got[2][i] > 127) +
              (got[3][i] > 127);

      partial += n > 0 && n < 4;
   }
   snprintf(detail, sizeof(detail),
            "%d samples wrong, %d partly covered pixels, %d samples skipped",
            bad, partial, skipped);
   check("coverage", !bad && partial > 20, detail);

   /* the resolve: the box filter of each pixel's samples */
   glBindFramebuffer_(GL_READ_FRAMEBUFFER, ms_fbo);
   glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, ss_fbo);
   glBlitFramebuffer_(0, 0, W, H, 0, 0, W, H, GL_COLOR_BUFFER_BIT, GL_NEAREST);
   glBindFramebuffer_(GL_FRAMEBUFFER, ss_fbo);
   glReadPixels_(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (int i = 0; i < W * H; i++) {
      int x = i % W, y = i / W, n = 0, skip = 0;

      for (int s = 0; s < 4; s++) {
         int in = inside(x + 0.25f + 0.5f * (s & 1), y + 0.25f + 0.5f * (s >> 1),
                         W, H);

         skip |= in < 0;
         n += in > 0;
      }
      if (skip)
         continue;
      res_n += n > 0 && n < 4;
      res_bad += !near(px[4 * i + 1], (n * 255 + 2) / 4, 2);
   }
   snprintf(detail, sizeof(detail), "%d pixels wrong, %d partly covered", res_bad,
            res_n);
   check("resolve", !res_bad && res_n > 20, detail);
}

int
main(int argc, char **argv)
{
   void *egl = dlopen("libEGL.so.1", RTLD_NOW);
   if (!egl) {
      fprintf(stderr, "%s\n", dlerror());
      return 2;
   }
   gpa = (PFNEGLGETPROCADDRESSPROC)dlsym(egl, "eglGetProcAddress");
   PFNEGLGETDISPLAYPROC getdisplay = (void *)dlsym(egl, "eglGetDisplay");
   PFNEGLINITIALIZEPROC initialize = (void *)dlsym(egl, "eglInitialize");
   PFNEGLBINDAPIPROC bindapi = (void *)dlsym(egl, "eglBindAPI");
   PFNEGLCHOOSECONFIGPROC chooseconfig = (void *)dlsym(egl, "eglChooseConfig");
   PFNEGLCREATECONTEXTPROC createcontext =
      (void *)dlsym(egl, "eglCreateContext");
   PFNEGLCREATEPBUFFERSURFACEPROC createpbuffer =
      (void *)dlsym(egl, "eglCreatePbufferSurface");
   PFNEGLMAKECURRENTPROC makecurrent = (void *)dlsym(egl, "eglMakeCurrent");

   EGLDisplay d = getdisplay(EGL_DEFAULT_DISPLAY);
   if (!initialize(d, NULL, NULL)) {
      fprintf(stderr, "eglInitialize\n");
      return 2;
   }
   bindapi(EGL_OPENGL_API);
   EGLint ca[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RED_SIZE, 8,
                  EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_RENDERABLE_TYPE,
                  EGL_OPENGL_BIT, EGL_NONE};
   EGLConfig cfg;
   EGLint n = 0;
   if (!chooseconfig(d, ca, &cfg, 1, &n) || !n) {
      fprintf(stderr, "no config\n");
      return 2;
   }
   EGLint sa[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
   EGLSurface s = createpbuffer(d, cfg, sa);
   EGLContext c = createcontext(d, cfg, EGL_NO_CONTEXT, NULL);
   if (!s || !c || !makecurrent(d, s, s, c)) {
      fprintf(stderr, "context\n");
      return 2;
   }
   GET(glGetString);
   GET(glGetStringi);
   GET(glGetIntegerv);

   GLint ne = 0, max = 0, have = 0;
   glGetIntegerv_(GL_NUM_EXTENSIONS, &ne);
   for (GLint i = 0; i < ne; i++)
      have |= !strcmp((const char *)glGetStringi_(GL_EXTENSIONS, i),
                      "GL_ARB_texture_multisample");
   glGetIntegerv_(GL_MAX_COLOR_TEXTURE_SAMPLES, &max);
   printf("renderer: %s, GL %s, GL_MAX_COLOR_TEXTURE_SAMPLES %d\n",
          glGetString_(GL_RENDERER), glGetString_(GL_VERSION), max);
   if (!have || max < 4) {
      check("extension", 0, "no GL_ARB_texture_multisample or fewer than 4 samples");
      return 1;
   }
   GET(glClearColor);
   GET(glClear);
   GET(glViewport);
   GET(glEnable);
   GET(glDisable);
   GET(glDrawArrays);
   GET(glReadPixels);
   GET(glGetError);
   GET(glGenFramebuffers);
   GET(glBindFramebuffer);
   GET(glGenRenderbuffers);
   GET(glBindRenderbuffer);
   GET(glRenderbufferStorage);
   GET(glRenderbufferStorageMultisample);
   GET(glFramebufferRenderbuffer);
   GET(glFramebufferTexture2D);
   GET(glCheckFramebufferStatus);
   GET(glBlitFramebuffer);
   GET(glGenTextures);
   GET(glBindTexture);
   GET(glTexImage2DMultisample);
   GET(glGetMultisamplefv);
   GET(glSampleMaski);
   GET(glCreateShader);
   GET(glShaderSource);
   GET(glCompileShader);
   GET(glGetShaderiv);
   GET(glGetShaderInfoLog);
   GET(glCreateProgram);
   GET(glAttachShader);
   GET(glBindAttribLocation);
   GET(glBindFragDataLocation);
   GET(glLinkProgram);
   GET(glGetProgramiv);
   GET(glGetProgramInfoLog);
   GET(glUseProgram);
   GET(glGetUniformLocation);
   GET(glUniform1i);
   GET(glUniform4f);
   GET(glVertexAttribPointer);
   GET(glEnableVertexAttribArray);
   GET(glFinish);

   draw_prog = program(
      "#version 130\n"
      "uniform vec4 c;\n"
      "uniform int mode;\n"
      "out vec4 o;\n"
      "void main() {\n"
      "   if (mode == 1)\n"
      "      o = vec4(fract(gl_FragCoord.xy), 0.0, 1.0);\n"
      "   else if (mode == 2)\n"
      "      o = vec4(dFdx(gl_FragCoord.x), dFdy(gl_FragCoord.y), 0.0, 2.0) * 0.5;\n"
      "   else\n"
      "      o = c;\n"
      "}\n");
   read_prog = program(
      "#version 130\n"
      "#extension GL_ARB_texture_multisample : require\n"
      "uniform sampler2DMS t;\n"
      "uniform int s, mode;\n"
      "out vec4 o;\n"
      "void main() {\n"
      "   if (mode == 1)\n"
      "      o = vec4(vec2(textureSize(t)) / 255.0, 0.0, 1.0);\n"
      "   else\n"
      "      o = texelFetch(t, ivec2(gl_FragCoord.xy), s);\n"
      "}\n");

   int bw = W, bh = H, bench = argc > 1 && !strcmp(argv[1], "bench");
   if (bench) {
      bw = 1024;
      bh = 600;
   }
   GLint samples = 0;
   GLuint rb;

   glGenTextures_(1, &ms_tex);
   glBindTexture_(GL_TEXTURE_2D_MULTISAMPLE, ms_tex);
   glTexImage2DMultisample_(GL_TEXTURE_2D_MULTISAMPLE, 4, GL_RGBA8, bw, bh, GL_TRUE);
   glGenFramebuffers_(1, &ms_fbo);
   glBindFramebuffer_(GL_FRAMEBUFFER, ms_fbo);
   glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                           GL_TEXTURE_2D_MULTISAMPLE, ms_tex, 0);
   glGetIntegerv_(GL_SAMPLES, &samples);
   if (glCheckFramebufferStatus_(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE ||
       samples != 4) {
      char detail[96];

      snprintf(detail, sizeof(detail), "incomplete (GL_SAMPLES %d, error %#x)",
               samples, glGetError_());
      check("framebuffer", 0, detail);
      return 1;
   }
   glGenFramebuffers_(1, &ss_fbo);
   glBindFramebuffer_(GL_FRAMEBUFFER, ss_fbo);
   glGenRenderbuffers_(1, &rb);
   glBindRenderbuffer_(GL_RENDERBUFFER, rb);
   glRenderbufferStorage_(GL_RENDERBUFFER, GL_RGBA8, bw, bh);
   glFramebufferRenderbuffer_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                              GL_RENDERBUFFER, rb);

   if (bench) {
      int frames = argc > 2 ? atoi(argv[2]) : 200;
      struct timespec t0, t1;

      for (int i = -8; i < frames; i++) {
         if (!i) {
            glFinish_();
            clock_gettime(CLOCK_MONOTONIC, &t0);
         }
         glBindFramebuffer_(GL_FRAMEBUFFER, ms_fbo);
         glViewport_(0, 0, bw, bh);
         glClear_(GL_COLOR_BUFFER_BIT);
         glUseProgram_(draw_prog);
         glUniform1i_(glGetUniformLocation_(draw_prog, "mode"), 0);
         glUniform4f_(glGetUniformLocation_(draw_prog, "c"), 0, 1, 0, 1);
         draw(tri, 3);
         glBindFramebuffer_(GL_READ_FRAMEBUFFER, ms_fbo);
         glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, ss_fbo);
         glBlitFramebuffer_(0, 0, bw, bh, 0, 0, bw, bh, GL_COLOR_BUFFER_BIT,
                            GL_NEAREST);
      }
      glFinish_();
      clock_gettime(CLOCK_MONOTONIC, &t1);
      double sec = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) * 1e-9;
      printf("bench %dx%d texture 4x: %d frames in %.2f s, %.1f fps, glerror %#x\n",
             bw, bh, frames, sec, frames / sec, glGetError_());
      return 0;
   }

   unsigned char *px = malloc(W * H * 4);
   char detail[160];
   int bad;

   positions();

   fetch(0, 1, px);
   snprintf(detail, sizeof(detail), "%dx%d", px[0], px[1]);
   check("size", near(px[0], W, 0) && near(px[1], H, 0), detail);

   coverage(px);

   ms_draw(1, green, quad, 6);
   bad = 0;
   for (int s = 0; s < 4; s++) {
      fetch(s, 0, px);
      for (int i = 0; i < W * H; i++)
         bad += !near(px[4 * i], 64 + 127 * (s & 1), 2) ||
                !near(px[4 * i + 1], 64 + 127 * (s >> 1), 2);
   }
   snprintf(detail, sizeof(detail), "%d samples wrong, texel 0 sample 3 (%d, %d)",
            bad, px[0], px[1]);
   check("fragcoord", !bad, detail);

   ms_draw(2, green, quad, 6);
   bad = 0;
   for (int s = 0; s < 4; s++) {
      fetch(s, 0, px);
      for (int i = 0; i < W * H; i++)
         bad += !near(px[4 * i], 128, 2) || !near(px[4 * i + 1], 128, 2);
   }
   snprintf(detail, sizeof(detail), "%d samples wrong, texel 0 sample 3 (%d, %d)",
            bad, px[0], px[1]);
   check("derivatives", !bad, detail);

   glEnable_(GL_SAMPLE_MASK);
   glSampleMaski_(0, 0x9);
   ms_draw(0, red, quad, 6);
   glDisable_(GL_SAMPLE_MASK);
   bad = 0;
   for (int s = 0; s < 4; s++) {
      int want = s == 0 || s == 3 ? 255 : 0;

      fetch(s, 0, px);
      for (int i = 0; i < W * H; i++)
         bad += !near(px[4 * i], want, 1);
   }
   snprintf(detail, sizeof(detail), "%d samples wrong", bad);
   check("sample mask", !bad, detail);

   GLenum e = glGetError_();
   snprintf(detail, sizeof(detail), "%#x", e);
   check("no GL error", e == GL_NO_ERROR, detail);
   free(px);
   return failures ? 1 : 0;
}
