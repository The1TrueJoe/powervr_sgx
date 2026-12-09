/*
 * Copyright © 2026 servidorjarvis1-svg
 * SPDX-License-Identifier: MIT
 */

/*
 * A GPU blit clipped by the scissor must leave the context's scissor intact.
 *
 * st clips a blit to the draw framebuffer's clip box (its bounds intersected
 * with the scissor; main/blit.c: blit.scissor_enable) and hands the clipped
 * rect to the driver.  Since #233 the SGX GPU blit takes that path; the
 * blitter sets the pipe scissor to the rect and restores what save_scissor
 * gave it.  With {0} saved (sgx_state.c, sgx_blit_gpu before the fix), later
 * draws of the context, until st re-sends the scissor, are clipped to nothing
 * while GL_SCISSOR_TEST is still on, so the pixels the blit wrote stay on
 * screen and the application's next draw disappears.  The fix saves ctx->scissor instead.
 *
 * Each run does two sequences, identical except for the blit's clip:
 *
 *  control: glScissor(0,0,64,64), blit 64x64 -> 64x64, draw green.
 *           The blit is not clipped, so the blitter never touches the pipe
 *           scissor; the draw must paint all 4096 pixels green in both the
 *           base and the fixed driver.  This checks the harness (GPU blit,
 *           program, vertex array, draw, readback).
 *
 *  case:    glScissor(0,0,32,64), same blit, same draw, no glScissor in
 *           between.  The blit is clipped to the left half, the blitter
 *           restores its saved scissor, and the draw must paint those 2048
 *           pixels green.  The base restores {0} instead and paints none.
 *           Each width is used twice: st/mesa only sends a scissor to the
 *           driver when its cached value changes, so the first use masks the
 *           {0} left behind by the blitter and the second one exposes it.
 *
 * Exit 0 when both sequences give the expected pixel counts.
 *
 *   SGX_DEBUG=hangabort EGL_PLATFORM=surfaceless \
 *     LD_LIBRARY_PATH=<lib>:/root/deqp/glvnd \
 *     LIBGL_DRIVERS_PATH=<lib>/dri GBM_BACKENDS_PATH=<lib>/gbm \
 *     ./sgx_blitscissor
 *
 * zig cc -target x86-linux-gnu.2.36 -O2 -isystem <root>/usr/include \
 *   -o sgx_blitscissor sgx_blitscissor.c \
 *   <root>/usr/lib/i386-linux-gnu/libEGL.so.1 \
 *   <root>/usr/lib/i386-linux-gnu/libGLESv2.so.2 -lm
 */
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#define W 64
#define H 64
#define HALF (W * H / 2)
#define ALL (W * H)

static const char *vs =
   "#version 300 es\n"
   "layout(location = 0) in vec4 a;\n"
   "void main() { gl_Position = a; }\n";
static const char *fs =
   "#version 300 es\n"
   "precision highp float;\n"
   "uniform vec4 u;\n"
   "out vec4 c;\n"
   "void main() { c = u; }\n";

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = glCreateShader(type);
   GLint ok = 0;

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      char log[512] = {0};

      glGetShaderInfoLog(s, sizeof(log), NULL, log);
      printf("shader: %s\n", log);
   }
   return s;
}

static GLuint
texture(void)
{
   GLuint t;

   glGenTextures(1, &t);
   glBindTexture(GL_TEXTURE_2D, t);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_RGBA,
                GL_UNSIGNED_BYTE, NULL);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   return t;
}

static GLuint
fbo(GLuint tex)
{
   GLuint f;

   glGenFramebuffers(1, &f);
   glBindFramebuffer(GL_FRAMEBUFFER, f);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                          GL_TEXTURE_2D, tex, 0);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
      printf("FBO incomplete: %#x\n", glCheckFramebufferStatus(GL_FRAMEBUFFER));
   return f;
}

static void
fill(GLuint f, float r, float g, float b)
{
   glBindFramebuffer(GL_FRAMEBUFFER, f);
   glDisable(GL_SCISSOR_TEST);
   glClearColor(r, g, b, 1.0f);
   glClear(GL_COLOR_BUFFER_BIT);
}

struct counts {
   int red, green, black, other;
};

static struct counts
read_fbo(GLuint f)
{
   unsigned char px[ALL * 4] = {0};
   struct counts c = {0};

   glBindFramebuffer(GL_READ_FRAMEBUFFER, f);
   glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (int i = 0; i < ALL * 4; i += 4) {
      if (px[i] > 128 && px[i + 1] < 128 && px[i + 2] < 128)
         c.red++;
      else if (px[i] < 128 && px[i + 1] > 128 && px[i + 2] < 128)
         c.green++;
      else if (px[i] < 128 && px[i + 1] < 128 && px[i + 2] < 128)
         c.black++;
      else
         c.other++;
   }
   return c;
}

/* The same sequence in both cases; only the scissor's width changes. */
static struct counts
run(GLuint src_fbo, GLuint dst_fbo, GLuint prog, GLuint vao, int width,
    bool diag)
{
   struct counts c;

   fill(src_fbo, 1.0f, 0.0f, 0.0f);
   fill(dst_fbo, 0.0f, 0.0f, 0.0f);
   glViewport(0, 0, W, H);
   glBindFramebuffer(GL_FRAMEBUFFER, dst_fbo);
   glEnable(GL_SCISSOR_TEST);
   glScissor(0, 0, width, H);

   glBindFramebuffer(GL_READ_FRAMEBUFFER, src_fbo);
   glBlitFramebuffer(0, 0, W, H, 0, 0, W, H, GL_COLOR_BUFFER_BIT, GL_NEAREST);

   if (diag) {
      struct counts before = read_fbo(dst_fbo);

      printf("after_blit: red=%d green=%d black=%d other=%d\n",
             before.red, before.green, before.black, before.other);
      glBindFramebuffer(GL_FRAMEBUFFER, dst_fbo);
   }

   /* No glScissor here: the draw must inherit the context's scissor. */
   glUseProgram(prog);
   glBindVertexArray(vao);
   glUniform4f(glGetUniformLocation(prog, "u"), 0.0f, 1.0f, 0.0f, 1.0f);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

   c = read_fbo(dst_fbo);
   glDisable(GL_SCISSOR_TEST);
   return c;
}

int
main(void)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint major, minor, n;
   EGLConfig cfg;
   GLuint prog, vao, vbo, src, dst, src_fbo, dst_fbo;
   struct counts ctrl, bug;
   const char *version, *renderer;
   GLint ok = 0;
   int fails = 0;
   float quad[8] = {-1, -1, 1, -1, -1, 1, 1, 1};

   if (!eglInitialize(d, &major, &minor)) {
      printf("no EGL (%#x)\n", eglGetError());
      return 2;
   }
   EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                  EGL_SURFACE_TYPE,    EGL_PBUFFER_BIT,
                  EGL_RED_SIZE,        8,
                  EGL_GREEN_SIZE,      8,
                  EGL_BLUE_SIZE,       8,
                  EGL_ALPHA_SIZE,      8,
                  EGL_NONE};
   if (!eglChooseConfig(d, ca, &cfg, 1, &n) || n < 1) {
      printf("no ES3 config (%#x)\n", eglGetError());
      return 2;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   EGLint pa[] = {EGL_WIDTH, W, EGL_HEIGHT, H, EGL_NONE};
   EGLint xa[] = {EGL_CONTEXT_MAJOR_VERSION, 3,
                  EGL_CONTEXT_MINOR_VERSION, 0, EGL_NONE};
   EGLSurface s = eglCreatePbufferSurface(d, cfg, pa);
   EGLContext x = eglCreateContext(d, cfg, EGL_NO_CONTEXT, xa);

   if (!s || !x || !eglMakeCurrent(d, s, s, x)) {
      printf("no context (%#x)\n", eglGetError());
      return 2;
   }
   version = (const char *)glGetString(GL_VERSION);
   renderer = (const char *)glGetString(GL_RENDERER);
   printf("version: %s\nrenderer: %s\n", version ? version : "?",
          renderer ? renderer : "?");

   prog = glCreateProgram();
   glAttachShader(prog, shader(GL_VERTEX_SHADER, vs));
   glAttachShader(prog, shader(GL_FRAGMENT_SHADER, fs));
   glLinkProgram(prog);
   glGetProgramiv(prog, GL_LINK_STATUS, &ok);
   if (!ok) {
      char log[512] = {0};

      glGetProgramInfoLog(prog, sizeof(log), NULL, log);
      printf("link: %s\n", log);
      return 2;
   }
   glGenVertexArrays(1, &vao);
   glBindVertexArray(vao);
   glGenBuffers(1, &vbo);
   glBindBuffer(GL_ARRAY_BUFFER, vbo);
   glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
   glEnableVertexAttribArray(0);
   glDisable(GL_DEPTH_TEST);
   glDisable(GL_BLEND);

   src = texture();
   dst = texture();
   src_fbo = fbo(src);
   dst_fbo = fbo(dst);

   /* Warm each scissor value once: st/mesa only re-emits a scissor to the
    * driver when its cached value changes.  The clipped blit hides {0} in
    * the driver on a first use of the rectangle; the second use is the
    * one that paints nothing. */
   (void)run(src_fbo, dst_fbo, prog, vao, W, false);
   ctrl = run(src_fbo, dst_fbo, prog, vao, W, false);
   printf("control: red=%d green=%d black=%d other=%d "
          "(want green=%d)\n", ctrl.red, ctrl.green, ctrl.black,
          ctrl.other, ALL);
   if (ctrl.green != ALL)
      fails++;

   (void)run(src_fbo, dst_fbo, prog, vao, W / 2, true);
   bug = run(src_fbo, dst_fbo, prog, vao, W / 2, false);
   printf("case:    red=%d green=%d black=%d other=%d "
          "(want green=%d, red=0)\n", bug.red, bug.green, bug.black,
          bug.other, HALF);
   if (bug.green != HALF || bug.red != 0)
      fails++;

   printf("gl error: %#x\n", glGetError());
   printf("RESULT %s (control=%s case=%s)\n", fails ? "FAIL" : "PASS",
          ctrl.green == ALL ? "PASS" : "FAIL",
          bug.green == HALF && bug.red == 0 ? "PASS" : "FAIL");
   return fails ? 1 : 0;
}
